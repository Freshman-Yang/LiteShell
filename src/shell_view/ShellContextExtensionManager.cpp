#include "shell_view/ShellContextExtensionManager.h"

#include "common/Constants.h"
#include "common/I18n.h"
#include "common/MediumLaunchBridgeProtocol.h"
#include "common/ShellExtBridgeProtocol.h"
#include "core/render/TextureResourcePool.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/ShellHooks.h"
#include "shell_view/IconExtractionPipeline.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "version.lib")

namespace liteshell::shell_view {

namespace {

constexpr UINT kComCmdFirst = 1;
constexpr UINT kComCmdLast = 0x7FFF;
constexpr uint32_t kMenuIconSizePx = 20;
constexpr int kMaxSubmenuDepth = 3;
constexpr size_t kMaxItemsPerExtension = 40;

// ============================================================================
// String & Registry Helpers
// ============================================================================

[[nodiscard]] std::wstring ToLowerCopy(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

[[nodiscard]] std::wstring ToUpperCopy(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    return out;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view sv) {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] std::wstring CleanMenuMnemonic(std::wstring_view raw) {
    // Strip trailing shortcut tab ("\tCtrl+...") and Win32 '&' mnemonics (preserving "&&" as '&').
    const size_t tab = raw.find(L'\t');
    if (tab != std::wstring_view::npos) {
        raw = raw.substr(0, tab);
    }
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'&') {
            if (i + 1 < raw.size() && raw[i + 1] == L'&') {
                out.push_back(L'&');
                ++i;
            }
            continue;
        }
        out.push_back(raw[i]);
    }
    // Remove common trailing "(X)" mnemonic suffix added by localized CJK menus, e.g. "打开(&O)" -> "打开".
    if (out.size() >= 3 && out.back() == L')') {
        const size_t open_paren = out.rfind(L'(');
        if (open_paren != std::wstring::npos && open_paren + 2 == out.size() - 1) {
            const wchar_t key = out[open_paren + 1];
            if ((key >= L'A' && key <= L'Z') || (key >= L'a' && key <= L'z')) {
                out.erase(open_paren);
            }
        }
    }
    return TrimWhitespace(out);
}

[[nodiscard]] std::wstring ResolveIndirectString(std::wstring_view raw) {
    std::wstring trimmed = TrimWhitespace(raw);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.front() == L'@') {
        wchar_t buf[512]{};
        if (SUCCEEDED(::SHLoadIndirectString(trimmed.c_str(), buf, static_cast<UINT>(std::size(buf)), nullptr)) &&
            buf[0] != L'\0') {
            return TrimWhitespace(buf);
        }
        return {};
    }
    return trimmed;
}

[[nodiscard]] bool FileExistsOnDisk(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] bool LooksLikeGuid(std::wstring_view sv) noexcept {
    if (sv.size() == 38 && sv.front() == L'{' && sv.back() == L'}') {
        return sv[9] == L'-' && sv[14] == L'-' && sv[19] == L'-' && sv[24] == L'-';
    }
    if (sv.size() == 36) {
        return sv[8] == L'-' && sv[13] == L'-' && sv[18] == L'-' && sv[23] == L'-';
    }
    return false;
}

[[nodiscard]] std::wstring NormalizeGuidWithBraces(std::wstring_view sv) {
    std::wstring s = TrimWhitespace(sv);
    if (s.size() == 36 && LooksLikeGuid(s)) {
        s = L"{" + s + L"}";
    }
    if (!LooksLikeGuid(s)) {
        return {};
    }
    return ToUpperCopy(s);
}

[[nodiscard]] bool ParseGuid(std::wstring_view guid_str, CLSID& out_clsid) noexcept {
    const std::wstring normalized = NormalizeGuidWithBraces(guid_str);
    if (normalized.empty()) {
        return false;
    }
    return SUCCEEDED(::CLSIDFromString(normalized.c_str(), &out_clsid));
}

[[nodiscard]] std::wstring ReadRegString(HKEY key, const wchar_t* value_name) {
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t), L'\0');
    if (::RegQueryValueExW(
            key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] std::wstring ReadRegStringSubkey(HKEY root, const std::wstring& subkey, const wchar_t* value_name) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &hkey) != ERROR_SUCCESS || hkey == nullptr) {
        return {};
    }
    std::wstring val = ReadRegString(hkey, value_name);
    ::RegCloseKey(hkey);
    return val;
}

[[nodiscard]] bool RegValueExists(HKEY key, const wchar_t* value_name) noexcept {
    return ::RegQueryValueExW(key, value_name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

[[nodiscard]] std::wstring ExtractLowerExtension(std::wstring_view path) {
    const std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    const size_t slash = clean.find_last_of(L"\\/");
    const size_t dot = clean.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot <= slash) ||
        dot + 1 >= clean.size()) {
        return {};
    }
    return ToLowerCopy(std::wstring_view(clean).substr(dot));
}

[[nodiscard]] std::wstring ExtractParentDir(std::wstring_view path) {
    std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    const size_t sep = clean.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return {};
    }
    if (sep == 2 && clean.size() >= 3 && clean[1] == L':') {
        return clean.substr(0, 3);
    }
    return clean.substr(0, sep);
}

[[nodiscard]] std::wstring ExtractFileBaseName(std::wstring_view path) {
    std::wstring s(path);
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (!s.empty() && s.back() == L'\\') {
        s.pop_back();
    }
    const size_t sep = s.find_last_of(L'\\');
    return (sep != std::wstring::npos) ? s.substr(sep + 1) : s;
}

[[nodiscard]] std::wstring ExtractExecutableFromCommandLine(std::wstring_view raw_cmd) {
    std::wstring s = TrimWhitespace(raw_cmd);
    if (s.empty()) {
        return {};
    }
    std::wstring candidate;
    if (s.front() == L'"') {
        const size_t end_q = s.find(L'"', 1);
        if (end_q != std::wstring::npos && end_q > 1) {
            candidate = s.substr(1, end_q - 1);
        }
    } else {
        const size_t space = s.find(L' ');
        candidate = (space != std::wstring::npos) ? s.substr(0, space) : s;
    }
    if (candidate.empty()) {
        return {};
    }
    return os::ProcessLauncher::ExpandEnvStrings(candidate);
}

[[nodiscard]] std::wstring QueryFileDescription(const std::wstring& file_path) {
    if (!FileExistsOnDisk(file_path)) {
        return {};
    }
    DWORD dummy = 0;
    const DWORD size = ::GetFileVersionInfoSizeW(file_path.c_str(), &dummy);
    if (size == 0 || size > 4 * 1024 * 1024) {
        return {};
    }
    std::vector<BYTE> data(size);
    if (!::GetFileVersionInfoW(file_path.c_str(), 0, size, data.data())) {
        return {};
    }
    struct LangAndCp {
        WORD lang;
        WORD cp;
    };
    LangAndCp* trans = nullptr;
    UINT trans_bytes = 0;
    if (::VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&trans), &trans_bytes) &&
        trans != nullptr && trans_bytes >= sizeof(LangAndCp)) {
        wchar_t subblock[128]{};
        ::swprintf_s(subblock, L"\\StringFileInfo\\%04x%04x\\FileDescription", trans[0].lang, trans[0].cp);
        wchar_t* desc = nullptr;
        UINT desc_len = 0;
        if (::VerQueryValueW(data.data(), subblock, reinterpret_cast<LPVOID*>(&desc), &desc_len) &&
            desc != nullptr && desc_len > 0 && desc[0] != L'\0') {
            return TrimWhitespace(desc);
        }
    }
    return {};
}

// ============================================================================
// Built-in Windows Noise Filters
// ============================================================================

[[nodiscard]] bool IsBuiltInStaticVerbName(std::wstring_view verb_lower, bool is_per_ext_scope) noexcept {
    static constexpr std::wstring_view kGlobalBuiltIns[] = {
        L"open",
        L"explore",
        L"find",
        L"opennewtab",
        L"opennewwindow",
        L"opennewprocess",
        L"openas",
        L"print",
        L"printto",
        L"runas",
        L"runasuser",
        L"pintohome",
        L"pintohomefile",
        L"display",
        L"personalize",
        L"editstickers",
        L"modernproperties",
        L"offlinefileslaunchsynccenter",
        L"removeproperties",
        L"updateencryptionsettings",
        L"updateencryptionsettingswork",
        L"cmd",
        L"powershell",
        L"change-passphrase",
        L"change-pin",
        L"encrypt-bde",
        L"encrypt-bde-elev",
        L"manage-bde",
        L"resume-bde",
        L"resume-bde-elev",
        L"unlock-bde",
        L"manage-bde-auto",
        L"mount",
        L"eject",
        L"format",
        L"sharing",
        L"setdesktopwallpaper",
        L"play",
        L"preview",
        L"new",
    };
    if (verb_lower.starts_with(L".spotlight") || verb_lower.starts_with(L"windows.")) {
        return true;
    }
    if (is_per_ext_scope && (verb_lower == L"edit" || verb_lower == L"opennew" || verb_lower == L"install" ||
                             verb_lower == L"merge" || verb_lower == L"extract" || verb_lower == L"add")) {
        return true;
    }
    for (std::wstring_view b : kGlobalBuiltIns) {
        if (verb_lower == b) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsUnderWindowsSystemDirectory(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    static const std::vector<std::wstring> kSysDirs = []() {
        std::vector<std::wstring> dirs;
        auto add_dir = [&](const std::wstring& raw) {
            if (raw.empty()) {
                return;
            }
            std::wstring s = ToLowerCopy(raw);
            for (wchar_t& ch : s) {
                if (ch == L'/') {
                    ch = L'\\';
                }
            }
            if (!s.empty() && s.back() != L'\\') {
                s.push_back(L'\\');
            }
            dirs.push_back(std::move(s));
        };
        wchar_t buf[MAX_PATH]{};
        if (::GetSystemDirectoryW(buf, MAX_PATH) > 0) {
            add_dir(buf);
        }
        if (::GetSystemWow64DirectoryW(buf, MAX_PATH) > 0) {
            add_dir(buf);
        }
        const std::wstring defender_dir = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles%\\Windows Defender");
        if (!defender_dir.empty() && defender_dir.find(L'%') == std::wstring::npos) {
            add_dir(defender_dir);
        }
        return dirs;
    }();

    std::wstring norm = ToLowerCopy(os::FileSystemUtils::StripExtendedLengthPrefix(path));
    for (wchar_t& ch : norm) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    for (const auto& dir : kSysDirs) {
        if (norm.starts_with(dir)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsBuiltInStaticCommandTarget(const std::wstring& exe_path) noexcept {
    if (exe_path.empty()) {
        return false;
    }
    if (IsUnderWindowsSystemDirectory(exe_path)) {
        return true;
    }
    const std::wstring base = ToLowerCopy(ExtractFileBaseName(exe_path));
    return base == L"liteshell.host.exe" || base == L"explorer.exe" || base == L"cmd.exe" ||
           base == L"powershell.exe";
}

[[nodiscard]] bool IsBuiltInClassicComClsid(std::wstring_view clsid_upper) noexcept {
    static constexpr std::wstring_view kBuiltInClsids[] = {
        L"{09799AFB-AD67-11D1-ABCD-00C04FC30936}", // Open With
        L"{7BA4C740-9E81-11CF-99D3-00AA004AE837}", // SendTo
        L"{D969A300-E7FF-11D0-A93B-00A0C90F2719}", // New
        L"{F3D06E7C-1E45-4A26-847E-F9FCDEE59BE0}", // CopyAsPathMenu
        L"{90AA3A4E-1CBA-4233-B8BB-535773D48449}", // Taskband Pin
        L"{A2A9545D-A0C2-42B4-9708-A0B2BADD77C8}", // Start Menu Pin
        L"{470C0EBD-5D73-4D58-9CED-E91E22E23282}", // Pin to Start Screen
        L"{F81E9010-6EA4-11CE-A7FF-00AA003CA9F6}", // Sharing (ntshrui)
        L"{E2BF9676-5F8F-435C-97EB-11607A5BEDF7}", // ModernSharing
        L"{A470F8CF-A1E8-4F65-8335-227475AA5C46}", // EncryptionMenu
        L"{474C98EE-CF3D-41F5-80E3-4AAB0AB04301}", // Offline Files
        L"{596AB062-B4D2-4215-9F74-E9109B0A8153}", // Previous Versions
        L"{3DAD6C5D-2167-4CAE-9914-F99E41C12CFA}", // Library Location
        L"{0BF754AA-C967-445C-AB3D-D8FDA9BAE7EF}", // DesktopSlideshow
        L"{2854F705-3548-414C-A113-93E27C808C85}", // EnhancedStorageShell
        L"{D6791A63-E7E2-4FEE-BF52-5DED8E86E9B8}", // BitLocker Drive handler
        L"{FBEB8A05-BEEE-4442-804E-409D6C4515E9}", // Shell built-in drive handler
        L"{E88DCCE0-B7B3-11D1-A9F0-00AA0060FA31}", // CompressedFolder (.zip)
        L"{B8CDCB65-B1BF-4B42-9428-1DFDB7EE92AF}", // Compressed (zipped) Folder Menu
        L"{FFE2A43C-56B9-4BF5-9A79-CC6D4285608A}", // ShellImagePreview
        L"{37EA3A21-7493-4208-A011-7F9EA79CE9F5}", // OpenContainingFolderMenu
        L"{00021401-0000-0000-C000-000000000046}", // Shell Link
        L"{1CDB2949-8F65-4355-8456-263E7C208A5D}", // Desktop background built-in
        L"{09A47860-11B0-4DA5-AFA5-26D86198A780}", // Legacy Windows Defender EPP (inactive stub on Win11)
    };
    for (std::wstring_view c : kBuiltInClsids) {
        if (clsid_upper == c) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::unordered_set<std::wstring> CollectSystemDisabledComClsids() {
    std::unordered_set<std::wstring> disabled;

    // 1. Official Windows Shell Extensions\Blocked registry keys (HKLM + HKCU)
    auto read_blocked_values = [&](HKEY root) {
        HKEY key = nullptr;
        if (::RegOpenKeyExW(
                root,
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Shell Extensions\\Blocked",
                0,
                KEY_READ,
                &key) != ERROR_SUCCESS ||
            key == nullptr) {
            return;
        }
        wchar_t val_name[128]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD len = static_cast<DWORD>(std::size(val_name));
            const LSTATUS st = ::RegEnumValueW(key, idx, val_name, &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st == ERROR_SUCCESS && len > 0) {
                const std::wstring clsid = NormalizeGuidWithBraces(std::wstring_view(val_name, len));
                if (!clsid.empty()) {
                    disabled.insert(clsid);
                }
            }
        }
        ::RegCloseKey(key);
    };
    read_blocked_values(HKEY_LOCAL_MACHINE);
    read_blocked_values(HKEY_CURRENT_USER);

    // 2. CLSIDs explicitly disabled via Sysinternals Autoruns (AutorunsDisabled subkeys)
    static constexpr const wchar_t* kAutorunsScopes[] = {
        L"*\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"AllFilesystemObjects\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"Directory\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"Directory\\Background\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"DesktopBackground\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"Folder\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
        L"Drive\\shellex\\ContextMenuHandlers\\AutorunsDisabled",
    };
    for (const wchar_t* scope_path : kAutorunsScopes) {
        HKEY key = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, scope_path, 0, KEY_READ, &key) != ERROR_SUCCESS || key == nullptr) {
            continue;
        }
        wchar_t sub_name[256]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD len = static_cast<DWORD>(std::size(sub_name));
            const LSTATUS st = ::RegEnumKeyExW(key, idx, sub_name, &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st != ERROR_SUCCESS || len == 0) {
                continue;
            }
            const std::wstring name(sub_name, len);
            std::wstring clsid = NormalizeGuidWithBraces(ReadRegStringSubkey(key, name, nullptr));
            if (clsid.empty()) {
                clsid = NormalizeGuidWithBraces(name);
            }
            if (!clsid.empty()) {
                disabled.insert(std::move(clsid));
            }
        }
        ::RegCloseKey(key);
    }

    return disabled;
}

[[nodiscard]] bool IsBuiltInMsixVerbClsid(std::wstring_view clsid_upper) noexcept {
    // LiteShell already has built-in "Open in Terminal".
    return clsid_upper == L"{9F156763-7844-4DC4-B2B1-901F640F5155}";
}

// ============================================================================
// Icon Extraction to CPU PBGRA (Cached, Safe on Any Thread)
// ============================================================================

struct IconSpec {
    std::wstring path;
    int index{0};
    bool has_index{false};
};

[[nodiscard]] IconSpec ParseIconLocationSpec(std::wstring_view raw, std::wstring_view fallback_base_dir) {
    IconSpec spec{};
    std::wstring s = TrimWhitespace(raw);
    if (s.empty()) {
        return spec;
    }
    if (s.front() == L'@') {
        s.erase(s.begin());
    }
    // Split trailing ",index" outside quotes.
    size_t comma = std::wstring::npos;
    bool in_quotes = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'"') {
            in_quotes = !in_quotes;
        } else if (s[i] == L',' && !in_quotes) {
            comma = i;
        }
    }
    if (comma != std::wstring::npos) {
        const std::wstring idx_str = TrimWhitespace(std::wstring_view(s).substr(comma + 1));
        if (!idx_str.empty()) {
            wchar_t* end_ptr = nullptr;
            const long parsed = std::wcstol(idx_str.c_str(), &end_ptr, 10);
            if (end_ptr != idx_str.c_str()) {
                spec.index = static_cast<int>(parsed);
                spec.has_index = true;
            }
        }
        s.resize(comma);
        s = TrimWhitespace(s);
    }
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    s = os::ProcessLauncher::ExpandEnvStrings(s);
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (!s.empty() && !FileExistsOnDisk(s) && !fallback_base_dir.empty()) {
        // Try relative to MSIX package root.
        std::wstring joined(fallback_base_dir);
        if (!joined.empty() && joined.back() != L'\\') {
            joined.push_back(L'\\');
        }
        if (s.front() == L'\\') {
            joined.append(s.substr(1));
        } else {
            joined.append(s);
        }
        if (FileExistsOnDisk(joined)) {
            s = std::move(joined);
        }
    }
    spec.path = std::move(s);
    return spec;
}

[[nodiscard]] std::optional<core::CpuBitmapData> ExtractIconSpecToCpuPixels(
    std::wstring_view raw_spec,
    std::wstring_view fallback_base_dir = {}) {
    const IconSpec spec = ParseIconLocationSpec(raw_spec, fallback_base_dir);
    if (spec.path.empty() || !FileExistsOnDisk(spec.path)) {
        return std::nullopt;
    }

    const std::wstring cache_key = ToLowerCopy(spec.path) + L"#" + std::to_wstring(spec.index);
    static std::mutex s_cache_mtx;
    static std::unordered_map<std::wstring, std::optional<core::CpuBitmapData>> s_cache;
    {
        std::lock_guard lock(s_cache_mtx);
        if (const auto it = s_cache.find(cache_key); it != s_cache.end()) {
            return it->second;
        }
    }

    std::optional<core::CpuBitmapData> decoded;
    const std::wstring ext = ExtractLowerExtension(spec.path);
    if (ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" || ext == L".webp") {
        if (auto res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                std::filesystem::path(spec.path), kMenuIconSizePx, kMenuIconSizePx);
            res.IsOk() && res.Value().IsValid()) {
            decoded = std::move(res.Value());
        }
    } else {
        HICON hicon = nullptr;
        if (ext == L".ico" && !spec.has_index) {
            hicon = static_cast<HICON>(::LoadImageW(
                nullptr,
                spec.path.c_str(),
                IMAGE_ICON,
                static_cast<int>(kMenuIconSizePx),
                static_cast<int>(kMenuIconSizePx),
                LR_LOADFROMFILE | LR_DEFAULTCOLOR));
        }
        if (hicon == nullptr) {
            HICON h_small = nullptr;
            HICON h_large = nullptr;
            if (SUCCEEDED(::SHDefExtractIconW(
                    spec.path.c_str(),
                    spec.index,
                    0,
                    &h_large,
                    &h_small,
                    MAKELONG(32, kMenuIconSizePx)))) {
                hicon = (h_small != nullptr) ? h_small : h_large;
                if (h_large != nullptr && h_large != hicon) {
                    ::DestroyIcon(h_large);
                }
                if (h_small != nullptr && h_small != hicon) {
                    ::DestroyIcon(h_small);
                }
            }
        }
        if (hicon == nullptr) {
            HICON h_small = nullptr;
            HICON h_large = nullptr;
            if (::ExtractIconExW(spec.path.c_str(), spec.index, &h_large, &h_small, 1) > 0) {
                hicon = (h_small != nullptr) ? h_small : h_large;
                if (h_large != nullptr && h_large != hicon) {
                    ::DestroyIcon(h_large);
                }
                if (h_small != nullptr && h_small != hicon) {
                    ::DestroyIcon(h_small);
                }
            }
        }
        if (hicon != nullptr) {
            if (auto res = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, kMenuIconSizePx);
                res.IsOk() && res.Value().IsValid()) {
                decoded = std::move(res.Value());
            }
            ::DestroyIcon(hicon);
        }
    }

    {
        std::lock_guard lock(s_cache_mtx);
        if (s_cache.size() > 512) {
            s_cache.clear();
        }
        s_cache.emplace(cache_key, decoded);
    }
    return decoded;
}

// ============================================================================
// Internal Catalog Data Structures
// ============================================================================

struct StaticVerbBinding {
    uint32_t scope_mask{0};
    std::wstring reg_key_path; // Relative to HKCR, e.g. "Directory\\shell\\git_shell"
    std::wstring verb_name;
    std::wstring label;
    std::wstring icon_spec;
    std::wstring command_template;
    std::wstring subcommands_value;
    bool has_subcommands_value{false};
    std::wstring extended_subcommands_key;
    std::wstring explorer_command_clsid;
    std::wstring multi_select_model;
    bool is_extended{false};
    std::wstring specific_ext; // Non-empty for per-ext static verbs
};

struct MsixVerbBinding {
    std::wstring clsid_upper;
    std::wstring verb_id;
    std::wstring dll_path; // Optional relative DllPath from PackagedCom
    uint32_t scope_mask{0};
    bool wildcard_file{false};
    std::vector<std::wstring> file_extensions; // Lowercase with dot, e.g. ".png"
};

struct CatalogEntry {
    std::wstring id;
    std::wstring display_name;
    std::wstring detail_hint; // exe/dll basename or package short hint
    ShellExtensionKind kind{ShellExtensionKind::StaticVerb};
    uint32_t scope_mask{0};
    std::vector<std::wstring> file_extensions;

    // Kind-specific payload
    std::vector<StaticVerbBinding> static_bindings;

    std::wstring msix_package_full_name;
    std::wstring msix_package_root_folder;
    std::wstring msix_install_folder;
    std::vector<MsixVerbBinding> msix_verbs;

    std::wstring com_clsid_upper;
    std::wstring com_dll_path;
};

[[nodiscard]] std::wstring FormatScopeSummary(uint32_t scope_mask, const std::vector<std::wstring>& exts) {
    const bool is_en = I18n::IsEnglish();
    std::vector<std::wstring> parts;
    if (!exts.empty()) {
        if (exts.size() <= 3) {
            std::wstring joined;
            for (size_t i = 0; i < exts.size(); ++i) {
                if (i > 0) {
                    joined += L"/";
                }
                joined += exts[i];
            }
            parts.push_back(std::move(joined));
        } else {
            parts.push_back(
                is_en ? (exts[0] + L"/" + exts[1] + L" +" + std::to_wstring(exts.size() - 2))
                      : (exts[0] + L"/" + exts[1] + ZhUiStr(L" 等 ") + std::to_wstring(exts.size()) +
                         ZhUiStr(L" 类文件")));
        }
    } else if (HasScope(scope_mask, ShellExtensionScope::File)) {
        parts.push_back(is_en ? L"Files" : ZhUiStr(L"文件"));
    }
    if (HasScope(scope_mask, ShellExtensionScope::Directory)) {
        parts.push_back(is_en ? L"Folders" : ZhUiStr(L"文件夹"));
    }
    if (HasScope(scope_mask, ShellExtensionScope::DirectoryBackground) ||
        HasScope(scope_mask, ShellExtensionScope::DesktopBackground)) {
        parts.push_back(is_en ? L"Background" : ZhUiStr(L"空白处"));
    }
    if (HasScope(scope_mask, ShellExtensionScope::Drive)) {
        parts.push_back(is_en ? L"Drives" : ZhUiStr(L"驱动器"));
    }

    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out += L" / ";
        }
        out += parts[i];
    }
    return out;
}

[[nodiscard]] std::wstring FormatSourceDetail(const CatalogEntry& e) {
    const bool is_en = I18n::IsEnglish();
    std::wstring kind_label;
    switch (e.kind) {
        case ShellExtensionKind::StaticVerb:
            kind_label = is_en ? L"Static" : ZhUiStr(L"静态命令");
            break;
        case ShellExtensionKind::MsixExplorerCommand:
            kind_label = is_en ? L"Modern" : ZhUiStr(L"现代应用");
            break;
        case ShellExtensionKind::ClassicComHandler:
            kind_label = L"COM";
            break;
    }
    const std::wstring scopes = FormatScopeSummary(e.scope_mask, e.file_extensions);
    std::wstring out = kind_label;
    if (!scopes.empty()) {
        out += L" · ";
        out += scopes;
    }
    if (!e.detail_hint.empty()) {
        out += L" · ";
        out += e.detail_hint;
    }
    return out;
}

// ============================================================================
// Pure-Metadata Discovery: Static Verbs, MSIX Packages, Classic COM Handlers
// ============================================================================

void ScanStaticVerbScope(
    const std::wstring& scope_reg_path,
    uint32_t scope_mask,
    std::wstring_view specific_ext,
    std::unordered_map<std::wstring, CatalogEntry>& entries_by_id) {
    HKEY shell_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, scope_reg_path.c_str(), 0, KEY_READ, &shell_key) != ERROR_SUCCESS ||
        shell_key == nullptr) {
        return;
    }

    const bool is_per_ext = !specific_ext.empty();
    wchar_t sub_name[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(sub_name));
        const LSTATUS st = ::RegEnumKeyExW(shell_key, idx, sub_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || name_len == 0) {
            continue;
        }

        const std::wstring verb_name(sub_name, name_len);
        const std::wstring verb_lower = ToLowerCopy(verb_name);
        if (verb_lower == L"autorunsdisabled" || IsBuiltInStaticVerbName(verb_lower, is_per_ext)) {
            continue;
        }

        HKEY verb_key = nullptr;
        if (::RegOpenKeyExW(shell_key, verb_name.c_str(), 0, KEY_READ, &verb_key) != ERROR_SUCCESS ||
            verb_key == nullptr) {
            continue;
        }

        const bool legacy_disable = RegValueExists(verb_key, L"LegacyDisable");
        const bool prog_only = RegValueExists(verb_key, L"ProgrammaticAccessOnly");
        const bool is_extended = RegValueExists(verb_key, L"Extended");
        if (legacy_disable || prog_only || is_extended) {
            ::RegCloseKey(verb_key);
            continue;
        }

        const bool has_subcommands = RegValueExists(verb_key, L"SubCommands");
        const std::wstring subcommands_val = has_subcommands ? ReadRegString(verb_key, L"SubCommands") : std::wstring{};
        const std::wstring ext_sub_key = ReadRegString(verb_key, L"ExtendedSubCommandsKey");
        const std::wstring exp_cmd_clsid = NormalizeGuidWithBraces(ReadRegString(verb_key, L"ExplorerCommandHandler"));
        const std::wstring cmd_template = ReadRegStringSubkey(verb_key, L"command", nullptr);

        // Require an actual invokable action or submenu.
        if (cmd_template.empty() && !has_subcommands && ext_sub_key.empty() && exp_cmd_clsid.empty()) {
            ::RegCloseKey(verb_key);
            continue;
        }

        const std::wstring cmd_exe = ExtractExecutableFromCommandLine(cmd_template);
        if (IsBuiltInStaticCommandTarget(cmd_exe)) {
            ::RegCloseKey(verb_key);
            continue;
        }
        // Skip broken static commands whose exe does not exist on disk (unless submenu or ExplorerCommandHandler).
        if (!cmd_template.empty() && !has_subcommands && ext_sub_key.empty() && exp_cmd_clsid.empty()) {
            if (!cmd_exe.empty() && !FileExistsOnDisk(cmd_exe)) {
                // Check SearchPathW in case command uses bare filename on PATH.
                wchar_t resolved[MAX_PATH]{};
                if (::SearchPathW(nullptr, cmd_exe.c_str(), nullptr, MAX_PATH, resolved, nullptr) == 0) {
                    ::RegCloseKey(verb_key);
                    continue;
                }
            }
        }

        std::wstring label = ResolveIndirectString(ReadRegString(verb_key, L"MUIVerb"));
        if (label.empty()) {
            label = ResolveIndirectString(ReadRegString(verb_key, nullptr));
        }
        label = CleanMenuMnemonic(label);
        if (label.empty()) {
            label = verb_name;
        }

        std::wstring icon_spec = ReadRegString(verb_key, L"Icon");
        std::wstring multi_model = ToLowerCopy(ReadRegString(verb_key, L"MultiSelectModel"));
        ::RegCloseKey(verb_key);

        StaticVerbBinding binding{};
        binding.scope_mask = scope_mask;
        binding.reg_key_path = scope_reg_path + L"\\" + verb_name;
        binding.verb_name = verb_name;
        binding.label = label;
        binding.icon_spec = std::move(icon_spec);
        binding.command_template = cmd_template;
        binding.subcommands_value = subcommands_val;
        binding.has_subcommands_value = has_subcommands;
        binding.extended_subcommands_key = ext_sub_key;
        binding.explorer_command_clsid = exp_cmd_clsid;
        binding.multi_select_model = std::move(multi_model);
        binding.is_extended = is_extended;
        if (!specific_ext.empty()) {
            binding.specific_ext.assign(specific_ext);
        }

        const std::wstring canonical_id = L"verb:" + verb_lower;
        auto& entry = entries_by_id[canonical_id];
        if (entry.id.empty()) {
            entry.id = canonical_id;
            entry.kind = ShellExtensionKind::StaticVerb;
            entry.display_name = label;
            if (!cmd_exe.empty()) {
                entry.detail_hint = ExtractFileBaseName(cmd_exe);
            }
        }
        entry.scope_mask |= scope_mask;
        if (!specific_ext.empty()) {
            const std::wstring ext_l = ToLowerCopy(specific_ext);
            if (std::find(entry.file_extensions.begin(), entry.file_extensions.end(), ext_l) ==
                entry.file_extensions.end()) {
                entry.file_extensions.push_back(ext_l);
            }
        }
        // Avoid duplicating exact same reg_key_path.
        const bool already_present = std::any_of(
            entry.static_bindings.begin(),
            entry.static_bindings.end(),
            [&](const StaticVerbBinding& b) {
                return ::_wcsicmp(b.reg_key_path.c_str(), binding.reg_key_path.c_str()) == 0;
            });
        if (!already_present) {
            entry.static_bindings.push_back(std::move(binding));
        }
    }

    ::RegCloseKey(shell_key);
}

[[nodiscard]] std::wstring ExtractPackageFamilyName(std::wstring_view full_name) {
    const size_t first_us = full_name.find(L'_');
    const size_t last_us = full_name.rfind(L'_');
    if (first_us == std::wstring_view::npos || last_us == std::wstring_view::npos || first_us == last_us) {
        return std::wstring(full_name);
    }
    return std::wstring(full_name.substr(0, first_us)) + L"_" + std::wstring(full_name.substr(last_us + 1));
}

[[nodiscard]] std::wstring CleanPackageFallbackName(std::wstring_view full_name) {
    const size_t first_us = full_name.find(L'_');
    std::wstring name = (first_us != std::wstring_view::npos) ? std::wstring(full_name.substr(0, first_us))
                                                              : std::wstring(full_name);
    // Strip leading numeric publisher prefix like "40174MouriNaruto.NanaZip" -> "NanaZip".
    if (!name.empty() && name.front() >= L'0' && name.front() <= L'9') {
        const size_t dot = name.find(L'.');
        if (dot != std::wstring::npos && dot + 1 < name.size()) {
            name = name.substr(dot + 1);
        }
    }
    if (name.starts_with(L"Microsoft.PowerToys.")) {
        name = L"PowerToys " + name.substr(20);
        if (name.ends_with(L"ContextMenu")) {
            name.resize(name.size() - 11);
        }
    } else if (name.starts_with(L"Microsoft.Windows.")) {
        name = name.substr(18);
    } else if (name.starts_with(L"Microsoft.Windows")) {
        name = name.substr(17);
    } else if (name.starts_with(L"Microsoft.")) {
        name = name.substr(10);
    }
    return TrimWhitespace(name);
}

[[nodiscard]] std::wstring ResolvePackageInstallPath(const std::wstring& package_full_name) {
    using GetPackagePathByFullNameFn = LONG(WINAPI*)(PCWSTR, UINT32*, PWSTR);
    static const GetPackagePathByFullNameFn s_fn = []() -> GetPackagePathByFullNameFn {
        if (HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll")) {
            return reinterpret_cast<GetPackagePathByFullNameFn>(
                ::GetProcAddress(k32, "GetPackagePathByFullName"));
        }
        return nullptr;
    }();
    if (s_fn != nullptr) {
        UINT32 len = 0;
        if (s_fn(package_full_name.c_str(), &len, nullptr) == ERROR_INSUFFICIENT_BUFFER && len > 1 && len < 2048) {
            std::wstring path(len, L'\0');
            if (s_fn(package_full_name.c_str(), &len, path.data()) == ERROR_SUCCESS) {
                while (!path.empty() && path.back() == L'\0') {
                    path.pop_back();
                }
                if (!path.empty()) {
                    return path;
                }
            }
        }
    }
    // Fallback to %ProgramFiles%\WindowsApps\<pkg_full_name>.
    std::wstring fallback = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles%\\WindowsApps\\") + package_full_name;
    const DWORD attrs = ::GetFileAttributesW(fallback.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return fallback;
    }
    return {};
}

[[nodiscard]] std::string ExtractXmlAttribute(std::string_view tag, std::string_view attr_name) {
    // Match attr_name="value" (case-insensitive attribute name).
    std::string lower_tag(tag);
    for (char& c : lower_tag) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    std::string needle(attr_name);
    for (char& c : needle) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    needle.push_back('=');

    size_t pos = 0;
    while ((pos = lower_tag.find(needle, pos)) != std::string::npos) {
        if (pos > 0) {
            const char prev = lower_tag[pos - 1];
            if (prev != ' ' && prev != '\t' && prev != '\r' && prev != '\n' && prev != ':') {
                pos += needle.size();
                continue;
            }
        }
        size_t val_start = pos + needle.size();
        while (val_start < tag.size() && (tag[val_start] == ' ' || tag[val_start] == '\t')) {
            ++val_start;
        }
        if (val_start < tag.size() && (tag[val_start] == '"' || tag[val_start] == '\'')) {
            const char quote = tag[val_start++];
            const size_t val_end = tag.find(quote, val_start);
            if (val_end != std::string::npos) {
                return std::string(tag.substr(val_start, val_end - val_start));
            }
        }
        pos += needle.size();
    }
    return {};
}

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::wstring ResolvePackageDisplayName(
    const std::wstring& pkg_full_name,
    const std::wstring& raw_display_name) {
    const std::wstring trimmed = TrimWhitespace(raw_display_name);
    if (!trimmed.empty()) {
        if (trimmed.front() == L'@') {
            std::wstring resolved = ResolveIndirectString(trimmed);
            if (!resolved.empty() && resolved.front() != L'@') {
                return resolved;
            }
        } else if (ToLowerCopy(trimmed).starts_with(L"ms-resource:")) {
            const size_t first_us = pkg_full_name.find(L'_');
            const std::wstring pkg_name =
                (first_us != std::wstring::npos) ? pkg_full_name.substr(0, first_us) : pkg_full_name;
            std::wstring res_key = trimmed.substr(12); // after "ms-resource:"
            while (!res_key.empty() && res_key.front() == L'/') {
                res_key.erase(res_key.begin());
            }
            if (!pkg_name.empty() && !res_key.empty()) {
                auto try_indirect = [&](const std::wstring& uri_path) -> std::wstring {
                    const std::wstring expr = L"@{" + pkg_full_name + L"?ms-resource://" + pkg_name + L"/" + uri_path + L"}";
                    wchar_t buf[512]{};
                    if (SUCCEEDED(::SHLoadIndirectString(expr.c_str(), buf, static_cast<UINT>(std::size(buf)), nullptr)) &&
                        buf[0] != L'\0') {
                        return TrimWhitespace(buf);
                    }
                    return {};
                };
                std::wstring resolved;
                if (res_key.find(L'/') != std::wstring::npos) {
                    resolved = try_indirect(res_key);
                }
                if (resolved.empty()) {
                    resolved = try_indirect(L"Resources/" + res_key);
                }
                if (!resolved.empty() && !ToLowerCopy(resolved).starts_with(L"ms-resource:")) {
                    return resolved;
                }
            }
        } else {
            return trimmed;
        }
    }
    return CleanPackageFallbackName(pkg_full_name);
}

void ScanMsixContextMenus(std::unordered_map<std::wstring, CatalogEntry>& entries_by_id) {
    HKEY pkg_com_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, L"PackagedCom\\Package", 0, KEY_READ, &pkg_com_key) != ERROR_SUCCESS ||
        pkg_com_key == nullptr) {
        return;
    }

    wchar_t pkg_buf[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(pkg_buf));
        const LSTATUS st = ::RegEnumKeyExW(pkg_com_key, idx, pkg_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || name_len == 0) {
            continue;
        }

        const std::wstring pkg_full_name(pkg_buf, name_len);
        const std::wstring install_folder = ResolvePackageInstallPath(pkg_full_name);
        const std::wstring repo_key =
            L"Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\Repository\\Packages\\" +
            pkg_full_name;
        const std::wstring root_folder = ReadRegStringSubkey(HKEY_CLASSES_ROOT, repo_key, L"PackageRootFolder");

        std::wstring manifest_path;
        if (!install_folder.empty() && FileExistsOnDisk(install_folder + L"\\AppxManifest.xml")) {
            manifest_path = install_folder + L"\\AppxManifest.xml";
        } else if (!root_folder.empty() && FileExistsOnDisk(root_folder + L"\\AppxManifest.xml")) {
            manifest_path = root_folder + L"\\AppxManifest.xml";
        }
        if (manifest_path.empty()) {
            continue;
        }

        std::ifstream ifs(std::filesystem::path(manifest_path), std::ios::binary);
        if (!ifs) {
            continue;
        }
        std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (xml.find("FileExplorerContextMenus") == std::string::npos) {
            continue;
        }

        // Parse every <...FileExplorerContextMenus> ... </...FileExplorerContextMenus> section.
        std::unordered_map<std::wstring, MsixVerbBinding> verbs_by_clsid;
        size_t search_pos = 0;
        while (true) {
            const size_t open_marker = xml.find("FileExplorerContextMenus", search_pos);
            if (open_marker == std::string::npos) {
                break;
            }
            const size_t section_start = xml.find('>', open_marker);
            if (section_start == std::string::npos) {
                break;
            }
            const size_t close_marker = xml.find("FileExplorerContextMenus>", section_start + 1);
            if (close_marker == std::string::npos) {
                break;
            }
            const std::string_view section(xml.data() + section_start + 1, close_marker - (section_start + 1));
            search_pos = close_marker + 25;

            uint32_t current_item_scope = 0;
            bool current_item_wildcard_file = false;
            std::wstring current_item_ext;

            size_t tag_pos = 0;
            while (tag_pos < section.size()) {
                const size_t lt = section.find('<', tag_pos);
                if (lt == std::string_view::npos) {
                    break;
                }
                const size_t gt = section.find('>', lt + 1);
                if (gt == std::string_view::npos) {
                    break;
                }
                const std::string_view tag = section.substr(lt + 1, gt - lt - 1);
                tag_pos = gt + 1;

                if (tag.empty() || tag.front() == '!') {
                    continue;
                }
                if (tag.front() == '/') {
                    if (tag.find("ItemType") != std::string_view::npos) {
                        current_item_scope = 0;
                        current_item_wildcard_file = false;
                        current_item_ext.clear();
                    }
                    continue;
                }

                // Extract element local name (after optional namespace prefix ':').
                size_t name_end = 0;
                while (name_end < tag.size() && tag[name_end] != ' ' && tag[name_end] != '\t' &&
                       tag[name_end] != '\r' && tag[name_end] != '\n' && tag[name_end] != '/') {
                    ++name_end;
                }
                std::string_view elem = tag.substr(0, name_end);
                const size_t colon = elem.rfind(':');
                if (colon != std::string_view::npos) {
                    elem = elem.substr(colon + 1);
                }

                if (elem == "ItemType") {
                    current_item_scope = 0;
                    current_item_wildcard_file = false;
                    current_item_ext.clear();
                    const std::string type_val = ExtractXmlAttribute(tag, "Type");
                    const std::wstring type_w = ToLowerCopy(Utf8ToWide(type_val));
                    if (type_w == L"*") {
                        current_item_scope = static_cast<uint32_t>(ShellExtensionScope::File);
                        current_item_wildcard_file = true;
                    } else if (type_w == L"directory") {
                        current_item_scope = static_cast<uint32_t>(ShellExtensionScope::Directory);
                    } else if (type_w == L"directory\\background") {
                        current_item_scope = ShellExtensionScope::DirectoryBackground |
                                             ShellExtensionScope::DesktopBackground;
                    } else if (type_w == L"desktopbackground") {
                        current_item_scope = static_cast<uint32_t>(ShellExtensionScope::DesktopBackground);
                    } else if (type_w == L"drive") {
                        current_item_scope = static_cast<uint32_t>(ShellExtensionScope::Drive);
                    } else if (type_w.size() >= 2 && type_w.front() == L'.') {
                        current_item_scope = static_cast<uint32_t>(ShellExtensionScope::File);
                        current_item_ext = type_w;
                    }
                } else if (elem == "Verb" && current_item_scope != 0) {
                    const std::string clsid_raw = ExtractXmlAttribute(tag, "Clsid");
                    const std::wstring clsid_upper = NormalizeGuidWithBraces(Utf8ToWide(clsid_raw));
                    if (clsid_upper.empty() || IsBuiltInMsixVerbClsid(clsid_upper)) {
                        continue;
                    }
                    auto& verb = verbs_by_clsid[clsid_upper];
                    if (verb.clsid_upper.empty()) {
                        verb.clsid_upper = clsid_upper;
                        verb.verb_id = Utf8ToWide(ExtractXmlAttribute(tag, "Id"));
                        verb.dll_path = ReadRegStringSubkey(
                            HKEY_CLASSES_ROOT,
                            L"PackagedCom\\Package\\" + pkg_full_name + L"\\Class\\" + clsid_upper,
                            L"DllPath");
                    }
                    verb.scope_mask |= current_item_scope;
                    if (current_item_wildcard_file) {
                        verb.wildcard_file = true;
                        verb.file_extensions.clear();
                    } else if (!current_item_ext.empty() && !verb.wildcard_file) {
                        if (std::find(verb.file_extensions.begin(), verb.file_extensions.end(), current_item_ext) ==
                            verb.file_extensions.end()) {
                            verb.file_extensions.push_back(current_item_ext);
                        }
                    }
                }
            }
        }

        if (verbs_by_clsid.empty()) {
            continue;
        }

        const std::wstring family_name = ExtractPackageFamilyName(pkg_full_name);
        const std::wstring canonical_id = L"msix:" + family_name;

        std::wstring display_name = ResolvePackageDisplayName(
            pkg_full_name, ReadRegStringSubkey(HKEY_CLASSES_ROOT, repo_key, L"DisplayName"));

        auto& entry = entries_by_id[canonical_id];
        entry.id = canonical_id;
        entry.kind = ShellExtensionKind::MsixExplorerCommand;
        entry.display_name = std::move(display_name);
        entry.msix_package_full_name = pkg_full_name;
        entry.msix_package_root_folder = root_folder;
        entry.msix_install_folder = install_folder;
        entry.scope_mask = 0;
        entry.file_extensions.clear();
        entry.msix_verbs.clear();

        bool has_wildcard_file = false;
        for (auto& [clsid_key, vb] : verbs_by_clsid) {
            entry.scope_mask |= vb.scope_mask;
            if (HasScope(vb.scope_mask, ShellExtensionScope::File) && vb.file_extensions.empty()) {
                has_wildcard_file = true;
            }
            for (const auto& ext : vb.file_extensions) {
                if (std::find(entry.file_extensions.begin(), entry.file_extensions.end(), ext) ==
                    entry.file_extensions.end()) {
                    entry.file_extensions.push_back(ext);
                }
            }
            entry.msix_verbs.push_back(std::move(vb));
        }
        if (has_wildcard_file) {
            entry.file_extensions.clear();
        }
        std::sort(entry.msix_verbs.begin(), entry.msix_verbs.end(), [](const MsixVerbBinding& a, const MsixVerbBinding& b) {
            return a.verb_id < b.verb_id;
        });
    }

    ::RegCloseKey(pkg_com_key);
}

void ScanClassicComScope(
    const std::wstring& scope_reg_path,
    uint32_t scope_mask,
    std::wstring_view specific_ext,
    const std::unordered_set<std::wstring>& system_disabled_clsids,
    std::unordered_map<std::wstring, CatalogEntry>& entries_by_id) {
    HKEY handlers_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, scope_reg_path.c_str(), 0, KEY_READ, &handlers_key) != ERROR_SUCCESS ||
        handlers_key == nullptr) {
        return;
    }

    wchar_t sub_name[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(sub_name));
        const LSTATUS st = ::RegEnumKeyExW(handlers_key, idx, sub_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || name_len == 0) {
            continue;
        }

        const std::wstring key_name(sub_name, name_len);
        if (ToLowerCopy(key_name) == L"autorunsdisabled") {
            continue;
        }

        const std::wstring def_val = ReadRegStringSubkey(handlers_key, key_name, nullptr);
        std::wstring clsid_upper = NormalizeGuidWithBraces(def_val);
        if (clsid_upper.empty()) {
            clsid_upper = NormalizeGuidWithBraces(key_name);
        }
        if (clsid_upper.empty() || IsBuiltInClassicComClsid(clsid_upper) ||
            system_disabled_clsids.contains(clsid_upper)) {
            continue;
        }

        // Verify InprocServer32 DLL exists on disk and is not a Windows OS system binary.
        std::wstring dll_path = os::ProcessLauncher::ExpandEnvStrings(
            ReadRegStringSubkey(HKEY_CLASSES_ROOT, L"CLSID\\" + clsid_upper + L"\\InprocServer32", nullptr));
        if (dll_path.size() >= 2 && dll_path.front() == L'"' && dll_path.back() == L'"') {
            dll_path = dll_path.substr(1, dll_path.size() - 2);
        }
        if (dll_path.empty() || !FileExistsOnDisk(dll_path) || IsUnderWindowsSystemDirectory(dll_path)) {
            continue;
        }

        const std::wstring canonical_id = L"com:" + clsid_upper;
        auto& entry = entries_by_id[canonical_id];
        if (entry.id.empty()) {
            entry.id = canonical_id;
            entry.kind = ShellExtensionKind::ClassicComHandler;
            entry.com_clsid_upper = clsid_upper;
            entry.com_dll_path = dll_path;
            entry.detail_hint = ExtractFileBaseName(dll_path);

            // Resolve friendly display name.
            std::wstring label;
            const std::wstring clsid_name = TrimWhitespace(
                ReadRegStringSubkey(HKEY_CLASSES_ROOT, L"CLSID\\" + clsid_upper, nullptr));
            const std::wstring file_desc = QueryFileDescription(dll_path);
            if (!file_desc.empty() && file_desc.size() <= 48) {
                label = file_desc;
            } else if (!clsid_name.empty() && !LooksLikeGuid(clsid_name)) {
                label = clsid_name;
            } else if (!LooksLikeGuid(key_name)) {
                label = key_name;
            } else {
                label = entry.detail_hint;
            }
            entry.display_name = std::move(label);
        }

        entry.scope_mask |= scope_mask;
        if (!specific_ext.empty()) {
            const std::wstring ext_l = ToLowerCopy(specific_ext);
            if (std::find(entry.file_extensions.begin(), entry.file_extensions.end(), ext_l) ==
                entry.file_extensions.end()) {
                entry.file_extensions.push_back(ext_l);
            }
        }
    }

    ::RegCloseKey(handlers_key);
}

// ============================================================================
// SEH-Protected COM Invocation Primitives (No C++ Unwindable Objects in __try)
// ============================================================================

void SehSafeRelease(IUnknown* unk) noexcept {
    if (unk == nullptr) {
        return;
    }
    __try {
        unk->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

HRESULT SehCoCreateExplorerCommand(REFCLSID clsid, IExplorerCommand** out_cmd) noexcept {
    *out_cmd = nullptr;
    __try {
        return ::CoCreateInstance(
            clsid,
            nullptr,
            CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
            IID_IExplorerCommand,
            reinterpret_cast<void**>(out_cmd));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_cmd = nullptr;
        return E_FAIL;
    }
}

[[nodiscard]] bool DoesCurrentProcessNeedMediumIlBridge() noexcept {
    static const bool s_needs_bridge = []() noexcept -> bool {
        HANDLE tok = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &tok) == FALSE || tok == nullptr) {
            return false;
        }
        bool needs = false;
        DWORD cb = 0;
        DWORD ui_access = 0;
        if (::GetTokenInformation(tok, TokenUIAccess, &ui_access, sizeof(ui_access), &cb) != FALSE &&
            ui_access != 0) {
            needs = true;
        }
        TOKEN_ELEVATION elev{};
        if (!needs &&
            ::GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &cb) != FALSE &&
            elev.TokenIsElevated != 0) {
            needs = true;
        }
        if (!needs) {
            DWORD needed = 0;
            (void)::GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &needed);
            if (needed > 0) {
                std::vector<BYTE> buf(needed);
                auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
                if (::GetTokenInformation(tok, TokenIntegrityLevel, tml, needed, &needed) != FALSE &&
                    tml->Label.Sid != nullptr) {
                    const PUCHAR count = ::GetSidSubAuthorityCount(tml->Label.Sid);
                    if (count != nullptr && *count > 0) {
                        const DWORD rid = *::GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*count - 1));
                        if (rid > SECURITY_MANDATORY_MEDIUM_RID) {
                            needs = true;
                        }
                    }
                }
            }
        }
        ::CloseHandle(tok);
        return needs;
    }();
    return s_needs_bridge;
}

[[nodiscard]] bool PipeOverlappedWriteExact(
    HANDLE pipe,
    const void* src,
    size_t bytes,
    HANDLE ev,
    ULONGLONG deadline) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(src);
    size_t done = 0;
    while (done < bytes) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        (void)::ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - done, 65536u));
        const BOOL ok = ::WriteFile(pipe, ptr + done, chunk, &wrote, &ov);
        if (ok == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            const DWORD wait_res = ::WaitForSingleObject(ev, static_cast<DWORD>(deadline - now));
            if (wait_res != WAIT_OBJECT_0 ||
                ::GetOverlappedResult(pipe, &ov, &wrote, FALSE) == FALSE) {
                if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                    DWORD ignored = 0;
                    (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                }
                return false;
            }
        }
        if (wrote == 0) {
            return false;
        }
        done += wrote;
    }
    return true;
}

[[nodiscard]] bool PipeOverlappedReadExact(
    HANDLE pipe,
    void* dst,
    size_t bytes,
    HANDLE ev,
    ULONGLONG deadline) noexcept {
    auto* ptr = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < bytes) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        (void)::ResetEvent(ev);
        OVERLAPPED ov{};
        ov.hEvent = ev;
        DWORD got = 0;
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - done, 65536u));
        const BOOL ok = ::ReadFile(pipe, ptr + done, chunk, &got, &ov);
        if (ok == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            const DWORD wait_res = ::WaitForSingleObject(ev, static_cast<DWORD>(deadline - now));
            if (wait_res != WAIT_OBJECT_0 ||
                ::GetOverlappedResult(pipe, &ov, &got, FALSE) == FALSE) {
                if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                    DWORD ignored = 0;
                    (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                }
                return false;
            }
        }
        if (got == 0) {
            return false;
        }
        done += got;
    }
    return true;
}

[[nodiscard]] bool SendWatchdogBridgeFrame(
    const std::vector<uint8_t>& req,
    std::vector<uint8_t>& out_resp,
    DWORD timeout_ms) noexcept {
    out_resp.clear();
    if (req.empty() || req.size() > ext_bridge::kMaxFrameBytes) {
        return false;
    }

    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring pipe_name =
        liteshell::BuildSessionWatchdogExtBridgePipeName(static_cast<uint32_t>(session_id));

    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    while (true) {
        pipe = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD err = ::GetLastError();
        const ULONGLONG now = ::GetTickCount64();
        if (err != ERROR_PIPE_BUSY || now >= deadline) {
            return false;
        }
        const DWORD wait_slice = static_cast<DWORD>((std::min<ULONGLONG>)(deadline - now, 250ULL));
        if (::WaitNamedPipeW(pipe_name.c_str(), wait_slice) == FALSE) {
            return false;
        }
    }

    HANDLE ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        ::CloseHandle(pipe);
        return false;
    }

    bool ok = false;
    const uint32_t req_len = static_cast<uint32_t>(req.size());
    if (PipeOverlappedWriteExact(pipe, &req_len, sizeof(req_len), ev, deadline) &&
        PipeOverlappedWriteExact(pipe, req.data(), req.size(), ev, deadline)) {
        uint32_t resp_len = 0;
        if (PipeOverlappedReadExact(pipe, &resp_len, sizeof(resp_len), ev, deadline) &&
            resp_len >= 8u && resp_len <= ext_bridge::kMaxFrameBytes) {
            out_resp.resize(resp_len);
            if (PipeOverlappedReadExact(pipe, out_resp.data(), resp_len, ev, deadline)) {
                ok = true;
            } else {
                out_resp.clear();
            }
        }
    }

    ::CloseHandle(pipe);
    ::CloseHandle(ev);
    return ok;
}

struct RawExplorerCmdMeta {
    HRESULT title_hr{E_FAIL};
    HRESULT icon_hr{E_FAIL};
    HRESULT state_hr{E_FAIL};
    HRESULT flags_hr{E_FAIL};
    PWSTR title{nullptr};
    PWSTR icon{nullptr};
    EXPCMDSTATE state{ECS_ENABLED};
    EXPCMDFLAGS flags{ECF_DEFAULT};
};

void SehQueryExplorerCommandMeta(
    IExplorerCommand* cmd,
    IShellItemArray* items,
    RawExplorerCmdMeta* out) noexcept {
    __try {
        // Call GetTitle and GetState BEFORE EnumSubCommands (NanaZip etc. populate state here).
        out->title_hr = cmd->GetTitle(items, &out->title);
        out->state_hr = cmd->GetState(items, TRUE, &out->state);
        out->flags_hr = cmd->GetFlags(&out->flags);
        out->icon_hr = cmd->GetIcon(items, &out->icon);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->state_hr = E_FAIL;
        out->state = ECS_HIDDEN;
    }
}

HRESULT SehEnumExplorerSubCommands(
    IExplorerCommand* cmd,
    IEnumExplorerCommand** out_enum) noexcept {
    *out_enum = nullptr;
    __try {
        HRESULT hr = cmd->EnumSubCommands(out_enum);
        if (SUCCEEDED(hr) && *out_enum != nullptr) {
            (void)(*out_enum)->Reset();
        }
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_enum = nullptr;
        return E_FAIL;
    }
}

HRESULT SehEnumNextExplorerCommands(
    IEnumExplorerCommand* en,
    ULONG max_count,
    IExplorerCommand** out_arr,
    ULONG* out_fetched) noexcept {
    *out_fetched = 0;
    __try {
        return en->Next(max_count, out_arr, out_fetched);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_fetched = 0;
        return E_FAIL;
    }
}

HRESULT SehInvokeExplorerCommand(IExplorerCommand* cmd, IShellItemArray* items) noexcept {
    __try {
        return cmd->Invoke(items, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

HRESULT SehInitAndQueryClassicContextMenu(
    REFCLSID clsid,
    PCIDLIST_ABSOLUTE folder_pidl,
    IDataObject* data_obj,
    HKEY hkey_progid,
    HMENU hmenu,
    UINT qflags,
    IContextMenu** out_cm) noexcept {
    *out_cm = nullptr;
    __try {
        IShellExtInit* ext_init = nullptr;
        HRESULT hr = ::CoCreateInstance(
            clsid,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IShellExtInit,
            reinterpret_cast<void**>(&ext_init));
        if (FAILED(hr) || ext_init == nullptr) {
            return hr;
        }
        hr = ext_init->Initialize(folder_pidl, data_obj, hkey_progid);
        if (FAILED(hr)) {
            ext_init->Release();
            return hr;
        }
        IContextMenu* cm = nullptr;
        hr = ext_init->QueryInterface(IID_IContextMenu, reinterpret_cast<void**>(&cm));
        ext_init->Release();
        if (FAILED(hr) || cm == nullptr) {
            return hr;
        }
        hr = cm->QueryContextMenu(hmenu, 0, kComCmdFirst, kComCmdLast, qflags);
        if (FAILED(hr)) {
            cm->Release();
            return hr;
        }
        *out_cm = cm;
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_cm = nullptr;
        return E_FAIL;
    }
}

void SehNotifyInitMenuPopup(IContextMenu* cm, HMENU sub_menu, UINT pos) noexcept {
    __try {
        IContextMenu3* cm3 = nullptr;
        if (SUCCEEDED(cm->QueryInterface(IID_IContextMenu3, reinterpret_cast<void**>(&cm3))) && cm3 != nullptr) {
            LRESULT lr = 0;
            (void)cm3->HandleMenuMsg2(WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub_menu), MAKELPARAM(pos, FALSE), &lr);
            cm3->Release();
            return;
        }
        IContextMenu2* cm2 = nullptr;
        if (SUCCEEDED(cm->QueryInterface(IID_IContextMenu2, reinterpret_cast<void**>(&cm2))) && cm2 != nullptr) {
            (void)cm2->HandleMenuMsg(WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(sub_menu), MAKELPARAM(pos, FALSE));
            cm2->Release();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool SehGetClassicMenuCommandStringW(
    IContextMenu* cm,
    UINT_PTR cmd_offset,
    UINT flags,
    wchar_t* buf,
    UINT cch) noexcept {
    if (cch == 0) {
        return false;
    }
    buf[0] = L'\0';
    __try {
        return SUCCEEDED(cm->GetCommandString(cmd_offset, flags, nullptr, reinterpret_cast<LPSTR>(buf), cch)) &&
               buf[0] != L'\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        buf[0] = L'\0';
        return false;
    }
}

HRESULT SehInvokeClassicContextMenuCmd(
    IContextMenu* cm,
    HWND owner_hwnd,
    UINT cmd_offset,
    const char* dir_a,
    const wchar_t* dir_w) noexcept {
    __try {
        CMINVOKECOMMANDINFOEX ici{};
        ici.cbSize = sizeof(ici);
        ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_ASYNCOK;
        ici.hwnd = owner_hwnd;
        ici.lpVerb = MAKEINTRESOURCEA(cmd_offset);
        ici.lpVerbW = MAKEINTRESOURCEW(cmd_offset);
        ici.lpDirectory = (dir_a != nullptr && dir_a[0] != '\0') ? dir_a : nullptr;
        ici.lpDirectoryW = (dir_w != nullptr && dir_w[0] != L'\0') ? dir_w : nullptr;
        ici.nShow = SW_SHOWNORMAL;
        return cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

// ============================================================================
// Static Verb Command Expansion & Launch
// ============================================================================

[[nodiscard]] std::wstring QuoteIfNeeded(const std::wstring& value, bool already_quoted) {
    if (already_quoted) {
        return value;
    }
    if (value.find(L' ') != std::wstring::npos || value.find(L'\t') != std::wstring::npos) {
        return L"\"" + value + L"\"";
    }
    return value;
}

[[nodiscard]] std::wstring ExpandStaticVerbCommand(
    std::wstring_view raw_template,
    const std::wstring& primary_path,
    const std::wstring& dir_path) {
    std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(std::wstring(raw_template));
    std::wstring out;
    out.reserve(expanded.size() + primary_path.size() + 32);

    bool in_quotes = false;
    bool replaced_any = false;
    for (size_t i = 0; i < expanded.size(); ++i) {
        const wchar_t ch = expanded[i];
        if (ch == L'"') {
            in_quotes = !in_quotes;
            out.push_back(ch);
            continue;
        }
        if (ch == L'%' && i + 1 < expanded.size()) {
            const wchar_t next = expanded[i + 1];
            if (next == L'1' || next == L'L' || next == L'l') {
                out += QuoteIfNeeded(primary_path, in_quotes);
                replaced_any = true;
                ++i;
                continue;
            }
            if (next == L'V' || next == L'v' || next == L'W' || next == L'w') {
                out += QuoteIfNeeded(dir_path, in_quotes);
                replaced_any = true;
                ++i;
                continue;
            }
            if (next == L'*') {
                out += QuoteIfNeeded(primary_path, in_quotes);
                replaced_any = true;
                ++i;
                continue;
            }
        }
        out.push_back(ch);
    }

    if (!replaced_any && !primary_path.empty()) {
        out += L" \"";
        out += primary_path;
        out += L"\"";
    }
    return out;
}

void LaunchExpandedCommandLine(const std::wstring& cmd_line, const std::wstring& working_dir) {
    if (cmd_line.empty()) {
        return;
    }

    bool skip_local_create_process = false;
    {
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        uint32_t bridge_pid = 0;
        const auto bridge_status = launch_bridge::TryCreateProcessViaMediumBridge(
            cmd_line, working_dir, SW_SHOWNORMAL, bridge_ok, bridge_err, bridge_pid);
        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            if (bridge_ok) {
                return;
            }
            skip_local_create_process = true;
        }
    }

    const wchar_t* cwd = (!working_dir.empty()) ? working_dir.c_str() : nullptr;
    if (!skip_local_create_process) {
        std::wstring mutable_cmd = cmd_line;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_SHOWNORMAL;
        PROCESS_INFORMATION pi{};
        if (::CreateProcessW(
                nullptr,
                mutable_cmd.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_DEFAULT_ERROR_MODE,
                nullptr,
                cwd,
                &si,
                &pi)) {
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
            return;
        }
    }

    // Fallback: split exe + args for ShellExecuteExW (handles UAC/manifest elevation & shell verbs).
    std::wstring exe;
    std::wstring args;
    std::wstring trimmed = TrimWhitespace(cmd_line);
    if (!trimmed.empty() && trimmed.front() == L'"') {
        const size_t q = trimmed.find(L'"', 1);
        if (q != std::wstring::npos) {
            exe = trimmed.substr(1, q - 1);
            args = TrimWhitespace(std::wstring_view(trimmed).substr(q + 1));
        }
    } else {
        const size_t sp = trimmed.find(L' ');
        if (sp != std::wstring::npos) {
            exe = trimmed.substr(0, sp);
            args = TrimWhitespace(std::wstring_view(trimmed).substr(sp + 1));
        } else {
            exe = trimmed;
        }
    }
    if (!exe.empty()) {
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        uint32_t bridge_pid = 0;
        const auto bridge_status = launch_bridge::TryShellExecuteViaMediumBridge(
            L"open",
            exe.c_str(),
            args.empty() ? nullptr : args.c_str(),
            cwd,
            nullptr,
            SEE_MASK_NOASYNC,
            SW_SHOWNORMAL,
            false,
            0,
            true,
            bridge_ok,
            bridge_err,
            bridge_pid);
        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            return;
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOASYNC;
        sei.lpVerb = L"open";
        sei.lpFile = exe.c_str();
        sei.lpParameters = args.empty() ? nullptr : args.c_str();
        sei.lpDirectory = cwd;
        sei.nShow = SW_SHOWNORMAL;
        (void)::ShellExecuteExW(&sei);
    }
}

// ============================================================================
// Intermediate Thread-Neutral Extracted Menu Node (Built on STA, Materialized on UI)
// ============================================================================

enum class ExtractedActionKind : uint8_t {
    None = 0,
    StaticCommand,
    ExplorerCommand,
    ClassicComCommand,
    BridgeExplorerCommand,
};

struct ExtractedMenuNode {
    std::wstring label;
    bool is_separator{false};
    bool is_enabled{true};
    bool is_checked{false};
    bool is_radio_check{false};
    bool has_lazy_bridge_submenu{false};
    std::optional<core::CpuBitmapData> cpu_icon;
    std::vector<ExtractedMenuNode> children;

    ExtractedActionKind action_kind{ExtractedActionKind::None};
    uint64_t sta_session_id{0};
    uint32_t sta_action_id{0};
    std::wstring lazy_icon_base_dir;
    std::wstring static_cmd_line;
    std::wstring static_working_dir;
};

[[nodiscard]] ExtractedMenuNode ConvertBridgeNodeToExtracted(
    const ext_bridge::BridgeMenuNode& bn,
    uint64_t session_id,
    const std::vector<std::wstring>& icon_base_dirs,
    std::wstring_view override_base_dir = {});

void SanitizeExtractedNodes(std::vector<ExtractedMenuNode>& nodes) {
    // Strip leading, trailing, and consecutive separators; drop empty non-separator items.
    std::vector<ExtractedMenuNode> clean;
    clean.reserve(nodes.size());
    for (auto& node : nodes) {
        if (!node.children.empty()) {
            SanitizeExtractedNodes(node.children);
        }
        if (node.is_separator) {
            if (!clean.empty() && !clean.back().is_separator) {
                clean.push_back(std::move(node));
            }
            continue;
        }
        if (node.label.empty()) {
            continue;
        }
        if (node.action_kind == ExtractedActionKind::None && node.children.empty() &&
            !node.has_lazy_bridge_submenu) {
            continue;
        }
        clean.push_back(std::move(node));
    }
    while (!clean.empty() && clean.back().is_separator) {
        clean.pop_back();
    }
    nodes = std::move(clean);
}

// ============================================================================
// Persistent STA COM Host & Session Lifetime Manager
// ============================================================================

struct StaExplorerAction {
    IExplorerCommand* cmd{nullptr};
    IShellItemArray* items{nullptr};
};

struct StaClassicComAction {
    IContextMenu* cm{nullptr};
    UINT cmd_offset{0};
    HWND owner_hwnd{nullptr};
    std::string dir_a;
    std::wstring dir_w;
};

struct StaMenuSession {
    uint64_t session_id{0};
    std::vector<IUnknown*> owned_objects;
    std::unordered_map<uint32_t, StaExplorerAction> explorer_actions;
    std::unordered_map<uint32_t, StaClassicComAction> classic_actions;
    uint32_t next_action_id{1};

    void ReleaseAllOnSta() noexcept {
        explorer_actions.clear();
        classic_actions.clear();
        for (IUnknown* obj : owned_objects) {
            SehSafeRelease(obj);
        }
        owned_objects.clear();
    }
};

} // namespace

struct ShellContextExtensionManager::Impl {
    std::mutex catalog_mtx;
    bool catalog_scanned{false};
    std::vector<CatalogEntry> catalog;
    std::unordered_set<std::wstring> scanned_file_exts;
    std::unordered_set<std::wstring> system_disabled_clsids;

    // Persistent STA thread for COM & MSIX IExplorerCommand (pumps STA COM messages!)
    std::mutex sta_mtx;
    HANDLE sta_wake_event{nullptr};
    std::deque<std::function<void()>> sta_queue;
    bool sta_stop{false};
    std::thread sta_thread;

    // Owned EXCLUSIVELY by the STA thread:
    uint64_t next_session_id{1};
    std::deque<std::unique_ptr<StaMenuSession>> active_sessions;
    std::unordered_set<std::wstring> quarantined_ids;
    std::shared_ptr<std::atomic<bool>> host_callbacks_alive{std::make_shared<std::atomic<bool>>(true)};

    Impl() {
        sta_wake_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        sta_thread = std::thread([this]() { StaThreadMain(); });
    }

    void StopSta() noexcept {
        if (host_callbacks_alive) {
            host_callbacks_alive->store(false, std::memory_order_release);
        }
        {
            std::lock_guard lock(sta_mtx);
            sta_stop = true;
        }
        if (sta_wake_event != nullptr) {
            ::SetEvent(sta_wake_event);
        }
        if (sta_thread.joinable()) {
            sta_thread.join();
        }
        if (sta_wake_event != nullptr) {
            ::CloseHandle(sta_wake_event);
            sta_wake_event = nullptr;
        }
    }

    ~Impl() {
        StopSta();
    }

    void PostToSta(std::function<void()> task) {
        {
            std::lock_guard lock(sta_mtx);
            if (sta_stop) {
                return;
            }
            sta_queue.push_back(std::move(task));
        }
        if (sta_wake_event != nullptr) {
            ::SetEvent(sta_wake_event);
        }
    }

    void PumpStaMessages() noexcept {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }

    void StaThreadMain() {
        (void)::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        // Ensure thread message queue exists before waiting.
        MSG init_msg{};
        ::PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

        while (true) {
            std::function<void()> task;
            bool should_exit = false;
            {
                std::lock_guard lock(sta_mtx);
                if (!sta_queue.empty()) {
                    task = std::move(sta_queue.front());
                    sta_queue.pop_front();
                } else if (sta_stop) {
                    should_exit = true;
                }
            }
            if (should_exit) {
                break;
            }
            if (task) {
                task();
                PumpStaMessages();
                continue;
            }

            if (sta_wake_event != nullptr) {
                (void)::MsgWaitForMultipleObjectsEx(
                    1, &sta_wake_event, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            } else {
                ::Sleep(10);
            }
            PumpStaMessages();
        }

        for (auto& sess : active_sessions) {
            if (sess) {
                sess->ReleaseAllOnSta();
            }
        }
        active_sessions.clear();
        PumpStaMessages();
        ::CoUninitialize();
    }

    void EnsureCatalogScannedLocked(bool force_rescan) {
        if (catalog_scanned && !force_rescan) {
            return;
        }

        system_disabled_clsids = CollectSystemDisabledComClsids();
        std::unordered_map<std::wstring, CatalogEntry> map;

        // 1. Static Registry Verbs across standard shell scopes
        ScanStaticVerbScope(L"*\\shell", static_cast<uint32_t>(ShellExtensionScope::File), {}, map);
        ScanStaticVerbScope(
            L"AllFilesystemObjects\\shell",
            ShellExtensionScope::File | ShellExtensionScope::Directory,
            {},
            map);
        ScanStaticVerbScope(L"Directory\\shell", static_cast<uint32_t>(ShellExtensionScope::Directory), {}, map);
        ScanStaticVerbScope(
            L"Directory\\Background\\shell",
            ShellExtensionScope::DirectoryBackground | ShellExtensionScope::DesktopBackground,
            {},
            map);
        ScanStaticVerbScope(
            L"DesktopBackground\\shell",
            static_cast<uint32_t>(ShellExtensionScope::DesktopBackground),
            {},
            map);
        ScanStaticVerbScope(
            L"Folder\\shell",
            ShellExtensionScope::Directory | ShellExtensionScope::Drive,
            {},
            map);
        ScanStaticVerbScope(L"Drive\\shell", static_cast<uint32_t>(ShellExtensionScope::Drive), {}, map);

        // 2. Win11 Modern MSIX FileExplorerContextMenus
        ScanMsixContextMenus(map);

        // 3. Classic COM ContextMenuHandlers across standard shell scopes
        ScanClassicComScope(
            L"*\\shellex\\ContextMenuHandlers",
            static_cast<uint32_t>(ShellExtensionScope::File),
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"AllFilesystemObjects\\shellex\\ContextMenuHandlers",
            ShellExtensionScope::File | ShellExtensionScope::Directory,
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"Directory\\shellex\\ContextMenuHandlers",
            static_cast<uint32_t>(ShellExtensionScope::Directory),
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"Directory\\Background\\shellex\\ContextMenuHandlers",
            ShellExtensionScope::DirectoryBackground | ShellExtensionScope::DesktopBackground,
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"DesktopBackground\\shellex\\ContextMenuHandlers",
            static_cast<uint32_t>(ShellExtensionScope::DesktopBackground),
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"Folder\\shellex\\ContextMenuHandlers",
            ShellExtensionScope::Directory | ShellExtensionScope::Drive,
            {},
            system_disabled_clsids,
            map);
        ScanClassicComScope(
            L"Drive\\shellex\\ContextMenuHandlers",
            static_cast<uint32_t>(ShellExtensionScope::Drive),
            {},
            system_disabled_clsids,
            map);

        catalog.clear();
        catalog.reserve(map.size());
        for (auto& [id, entry] : map) {
            catalog.push_back(std::move(entry));
        }
        std::sort(catalog.begin(), catalog.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
            if (a.kind != b.kind) {
                return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
            }
            return ::_wcsicmp(a.display_name.c_str(), b.display_name.c_str()) < 0;
        });

        scanned_file_exts.clear();
        catalog_scanned = true;
    }

    void EnsurePerExtensionScannedLocked(const std::wstring& ext_lower) {
        if (ext_lower.empty() || ext_lower.front() != L'.') {
            return;
        }
        if (scanned_file_exts.contains(ext_lower)) {
            return;
        }
        scanned_file_exts.insert(ext_lower);

        std::unordered_map<std::wstring, CatalogEntry> map;
        for (auto& e : catalog) {
            map.emplace(e.id, std::move(e));
        }

        const uint32_t file_scope = static_cast<uint32_t>(ShellExtensionScope::File);
        ScanStaticVerbScope(ext_lower + L"\\shell", file_scope, ext_lower, map);
        ScanClassicComScope(
            ext_lower + L"\\shellex\\ContextMenuHandlers", file_scope, ext_lower, system_disabled_clsids, map);
        ScanStaticVerbScope(L"SystemFileAssociations\\" + ext_lower + L"\\shell", file_scope, ext_lower, map);
        ScanClassicComScope(
            L"SystemFileAssociations\\" + ext_lower + L"\\shellex\\ContextMenuHandlers",
            file_scope,
            ext_lower,
            system_disabled_clsids,
            map);

        const std::wstring prog_id = TrimWhitespace(ReadRegStringSubkey(HKEY_CLASSES_ROOT, ext_lower, nullptr));
        // Skip UWP AppX* ProgIDs (already handled via OpenWithManager / MSIX FileExplorerContextMenus).
        if (!prog_id.empty() && !ToLowerCopy(prog_id).starts_with(L"appx")) {
            ScanStaticVerbScope(prog_id + L"\\shell", file_scope, ext_lower, map);
            ScanClassicComScope(
                prog_id + L"\\shellex\\ContextMenuHandlers", file_scope, ext_lower, system_disabled_clsids, map);
        }

        catalog.clear();
        catalog.reserve(map.size());
        for (auto& [id, entry] : map) {
            catalog.push_back(std::move(entry));
        }
        std::sort(catalog.begin(), catalog.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
            if (a.kind != b.kind) {
                return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
            }
            return ::_wcsicmp(a.display_name.c_str(), b.display_name.c_str()) < 0;
        });
    }

    // ---- Static Verb Extraction ----

    void ExtractStaticSubcommands(
        const std::wstring& parent_key_path,
        const std::wstring& subcommands_val,
        const std::wstring& extended_sub_key,
        const std::wstring& primary_path,
        const std::wstring& dir_path,
        int depth,
        std::vector<ExtractedMenuNode>& out_children) {
        if (depth >= kMaxSubmenuDepth) {
            return;
        }

        auto append_verb_from_key = [&](HKEY parent_hkey, const std::wstring& sub_reg_path, const std::wstring& key_name) {
            HKEY vk = nullptr;
            if (::RegOpenKeyExW(parent_hkey, sub_reg_path.c_str(), 0, KEY_READ, &vk) != ERROR_SUCCESS || vk == nullptr) {
                return;
            }
            if (RegValueExists(vk, L"LegacyDisable") || RegValueExists(vk, L"ProgrammaticAccessOnly")) {
                ::RegCloseKey(vk);
                return;
            }
            std::wstring label = ResolveIndirectString(ReadRegString(vk, L"MUIVerb"));
            if (label.empty()) {
                label = ResolveIndirectString(ReadRegString(vk, nullptr));
            }
            label = CleanMenuMnemonic(label);
            if (label.empty()) {
                label = key_name;
            }
            const std::wstring icon_spec = ReadRegString(vk, L"Icon");
            const std::wstring cmd = ReadRegStringSubkey(vk, L"command", nullptr);
            const bool has_sub = RegValueExists(vk, L"SubCommands");
            const std::wstring sub_val = has_sub ? ReadRegString(vk, L"SubCommands") : std::wstring{};
            const std::wstring ext_sub = ReadRegString(vk, L"ExtendedSubCommandsKey");
            ::RegCloseKey(vk);

            ExtractedMenuNode child{};
            child.label = std::move(label);
            if (!icon_spec.empty()) {
                child.cpu_icon = ExtractIconSpecToCpuPixels(icon_spec);
            } else if (!cmd.empty()) {
                const std::wstring exe = ExtractExecutableFromCommandLine(cmd);
                if (!exe.empty()) {
                    child.cpu_icon = ExtractIconSpecToCpuPixels(exe);
                }
            }

            if (has_sub || !ext_sub.empty()) {
                ExtractStaticSubcommands(
                    sub_reg_path, sub_val, ext_sub, primary_path, dir_path, depth + 1, child.children);
            } else if (!cmd.empty()) {
                child.action_kind = ExtractedActionKind::StaticCommand;
                child.static_cmd_line = ExpandStaticVerbCommand(cmd, primary_path, dir_path);
                child.static_working_dir = dir_path;
            }

            if (child.action_kind != ExtractedActionKind::None || !child.children.empty()) {
                out_children.push_back(std::move(child));
            }
        };

        if (!subcommands_val.empty()) {
            // Semicolon-separated list from CommandStore\shell\<name>
            size_t start = 0;
            while (start < subcommands_val.size() && out_children.size() < kMaxItemsPerExtension) {
                size_t semi = subcommands_val.find(L';', start);
                if (semi == std::wstring::npos) {
                    semi = subcommands_val.size();
                }
                const std::wstring token = TrimWhitespace(std::wstring_view(subcommands_val).substr(start, semi - start));
                start = semi + 1;
                if (token.empty()) {
                    continue;
                }
                if (token == L"|") {
                    ExtractedMenuNode sep{};
                    sep.is_separator = true;
                    out_children.push_back(std::move(sep));
                    continue;
                }
                append_verb_from_key(
                    HKEY_LOCAL_MACHINE,
                    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\CommandStore\\shell\\" + token,
                    token);
            }
            return;
        }

        // Empty SubCommands or ExtendedSubCommandsKey -> enumerate child \shell subkeys
        const std::wstring shell_root = !extended_sub_key.empty()
                                            ? (extended_sub_key + L"\\shell")
                                            : (parent_key_path + L"\\shell");
        HKEY sk = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, shell_root.c_str(), 0, KEY_READ, &sk) != ERROR_SUCCESS || sk == nullptr) {
            return;
        }
        wchar_t name_buf[256]{};
        for (DWORD i = 0; out_children.size() < kMaxItemsPerExtension; ++i) {
            DWORD len = static_cast<DWORD>(std::size(name_buf));
            const LSTATUS st = ::RegEnumKeyExW(sk, i, name_buf, &len, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st != ERROR_SUCCESS || len == 0) {
                continue;
            }
            const std::wstring child_name(name_buf, len);
            append_verb_from_key(HKEY_CLASSES_ROOT, shell_root + L"\\" + child_name, child_name);
        }
        ::RegCloseKey(sk);
    }

    void QueryStaticEntry(
        const CatalogEntry& entry,
        uint32_t required_scope,
        const std::wstring& single_ext_lower,
        const ShellExtensionQueryContext& ctx,
        std::vector<ExtractedMenuNode>& out_nodes) {
        const std::wstring& primary = ctx.paths.front();
        const std::wstring dir_path =
            (ctx.is_background || ctx.all_directories || ctx.is_drive_root) ? primary : ExtractParentDir(primary);

        // Find the most specific matching binding for this scope (avoid duplicates when same verb is on multiple scopes).
        const StaticVerbBinding* chosen = nullptr;
        for (const auto& b : entry.static_bindings) {
            if ((b.scope_mask & required_scope) == 0) {
                continue;
            }
            if (!b.specific_ext.empty() && b.specific_ext != single_ext_lower) {
                continue;
            }
            if (ctx.paths.size() > 1 && b.multi_select_model == L"single") {
                continue;
            }
            // Prefer exact scope match (e.g. Directory\Background over generic, or specific_ext over *).
            if (chosen == nullptr || (!b.specific_ext.empty() && chosen->specific_ext.empty())) {
                chosen = &b;
            }
        }
        if (chosen == nullptr) {
            return;
        }
        // Static verbs with ExplorerCommandHandler only (no command/subcommands) are handled by STA COM path.
        if (chosen->command_template.empty() && !chosen->has_subcommands_value &&
            chosen->extended_subcommands_key.empty()) {
            return;
        }

        ExtractedMenuNode node{};
        node.label = chosen->label;
        if (!chosen->icon_spec.empty()) {
            node.cpu_icon = ExtractIconSpecToCpuPixels(chosen->icon_spec);
        } else if (!chosen->command_template.empty()) {
            const std::wstring exe = ExtractExecutableFromCommandLine(chosen->command_template);
            if (!exe.empty()) {
                node.cpu_icon = ExtractIconSpecToCpuPixels(exe);
            }
        }

        if (chosen->has_subcommands_value || !chosen->extended_subcommands_key.empty()) {
            ExtractStaticSubcommands(
                chosen->reg_key_path,
                chosen->subcommands_value,
                chosen->extended_subcommands_key,
                primary,
                dir_path,
                0,
                node.children);
        } else if (!chosen->command_template.empty()) {
            node.action_kind = ExtractedActionKind::StaticCommand;
            node.static_cmd_line = ExpandStaticVerbCommand(chosen->command_template, primary, dir_path);
            node.static_working_dir = dir_path;
        }

        if (node.action_kind != ExtractedActionKind::None || !node.children.empty()) {
            out_nodes.push_back(std::move(node));
        }
    }

    // ---- STA-Side ExplorerCommand Extraction (MSIX + Static ExplorerCommandHandler) ----

    IExplorerCommand* CreateExplorerCommandOnSta(const std::wstring& clsid_upper) {
        CLSID clsid{};
        if (!ParseGuid(clsid_upper, clsid)) {
            return nullptr;
        }
        IExplorerCommand* cmd = nullptr;
        if (SUCCEEDED(SehCoCreateExplorerCommand(clsid, &cmd)) && cmd != nullptr) {
            return cmd;
        }
        return nullptr;
    }

    void ExtractExplorerCommandNodeOnSta(
        IExplorerCommand* cmd,
        IShellItemArray* items,
        const std::wstring& icon_base_dir,
        StaMenuSession& session,
        int depth,
        std::vector<ExtractedMenuNode>& out_nodes) {
        if (cmd == nullptr || depth > kMaxSubmenuDepth || out_nodes.size() >= kMaxItemsPerExtension) {
            return;
        }

        RawExplorerCmdMeta meta{};
        SehQueryExplorerCommandMeta(cmd, items, &meta);

        std::wstring title;
        if (meta.title != nullptr) {
            title = CleanMenuMnemonic(meta.title);
            ::CoTaskMemFree(meta.title);
            meta.title = nullptr;
        }
        std::wstring icon_spec;
        if (meta.icon != nullptr) {
            icon_spec = meta.icon;
            ::CoTaskMemFree(meta.icon);
            meta.icon = nullptr;
        }

        if (FAILED(meta.state_hr) || (meta.state & ECS_HIDDEN) != 0) {
            return;
        }

        if ((meta.flags & ECF_ISSEPARATOR) != 0) {
            if (depth > 0) {
                ExtractedMenuNode sep{};
                sep.is_separator = true;
                out_nodes.push_back(std::move(sep));
            }
            return;
        }

        if (title.empty()) {
            return;
        }

        ExtractedMenuNode node{};
        node.label = std::move(title);
        node.is_enabled = (meta.state & ECS_DISABLED) == 0;
        if (!icon_spec.empty()) {
            node.cpu_icon = ExtractIconSpecToCpuPixels(icon_spec, icon_base_dir);
        }

        if ((meta.flags & ECF_HASSUBCOMMANDS) != 0 && depth < kMaxSubmenuDepth) {
            IEnumExplorerCommand* en = nullptr;
            if (SUCCEEDED(SehEnumExplorerSubCommands(cmd, &en)) && en != nullptr) {
                IExplorerCommand* batch[16]{};
                ULONG fetched = 0;
                while (node.children.size() < kMaxItemsPerExtension) {
                    fetched = 0;
                    const HRESULT hr = SehEnumNextExplorerCommands(en, 16, batch, &fetched);
                    if (FAILED(hr) || fetched == 0) {
                        break;
                    }
                    for (ULONG i = 0; i < fetched; ++i) {
                        if (batch[i] != nullptr) {
                            session.owned_objects.push_back(batch[i]);
                            ExtractExplorerCommandNodeOnSta(
                                batch[i], items, icon_base_dir, session, depth + 1, node.children);
                        }
                    }
                    if (hr == S_FALSE) {
                        break;
                    }
                }
                SehSafeRelease(en);
            }
        } else {
            const uint32_t action_id = session.next_action_id++;
            session.explorer_actions[action_id] = StaExplorerAction{cmd, items};
            node.action_kind = ExtractedActionKind::ExplorerCommand;
            node.sta_session_id = session.session_id;
            node.sta_action_id = action_id;
        }

        if (node.action_kind != ExtractedActionKind::None || !node.children.empty()) {
            out_nodes.push_back(std::move(node));
        }
    }

    // ---- STA-Side Classic COM HMENU Walk ----

    [[nodiscard]] static bool IsValidMenuHBitmap(HBITMAP hbmp) noexcept {
        if (hbmp == nullptr || hbmp == HBMMENU_CALLBACK) {
            return false;
        }
        // Exclude HBMMENU_SYSTEM (1) .. HBMMENU_POPUP_MINIMIZE (11) pseudo-handles.
        return reinterpret_cast<uintptr_t>(hbmp) > 12u;
    }

    void WalkClassicHMenuOnSta(
        IContextMenu* cm,
        HMENU hmenu,
        const std::wstring& dir_w,
        const std::string& dir_a,
        HWND owner_hwnd,
        StaMenuSession& session,
        int depth,
        std::unordered_map<HBITMAP, std::optional<core::CpuBitmapData>>& hbmp_cache,
        std::vector<ExtractedMenuNode>& out_nodes) {
        if (hmenu == nullptr || depth > kMaxSubmenuDepth) {
            return;
        }
        const int count = ::GetMenuItemCount(hmenu);
        if (count <= 0) {
            return;
        }

        for (int i = 0; i < count && out_nodes.size() < kMaxItemsPerExtension; ++i) {
            wchar_t text_buf[256]{};
            MENUITEMINFOW mii{};
            mii.cbSize = sizeof(mii);
            mii.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_STRING |
                        MIIM_BITMAP | MIIM_CHECKMARKS;
            mii.dwTypeData = text_buf;
            mii.cch = static_cast<UINT>(std::size(text_buf));
            if (!::GetMenuItemInfoW(hmenu, static_cast<UINT>(i), TRUE, &mii)) {
                continue;
            }

            if ((mii.fType & MFT_SEPARATOR) != 0) {
                if (depth > 0) {
                    ExtractedMenuNode sep{};
                    sep.is_separator = true;
                    out_nodes.push_back(std::move(sep));
                }
                continue;
            }

            std::wstring label = CleanMenuMnemonic(text_buf);
            const bool valid_cmd = (mii.wID >= kComCmdFirst && mii.wID <= kComCmdLast);
            if (label.empty() && valid_cmd && mii.hSubMenu == nullptr) {
                // Fallback for owner-drawn items without dwTypeData.
                wchar_t verb_buf[256]{};
                if (SehGetClassicMenuCommandStringW(
                        cm, mii.wID - kComCmdFirst, GCS_HELPTEXTW, verb_buf, static_cast<UINT>(std::size(verb_buf)))) {
                    label = CleanMenuMnemonic(verb_buf);
                }
            }
            if (label.empty()) {
                continue;
            }

            const bool is_checked = (mii.fState & MFS_CHECKED) != 0;
            const bool has_checked_bmp = IsValidMenuHBitmap(mii.hbmpChecked);
            const bool has_unchecked_bmp = IsValidMenuHBitmap(mii.hbmpUnchecked);

            ExtractedMenuNode node{};
            node.label = std::move(label);
            node.is_enabled = (mii.fState & (MFS_DISABLED | MFS_GRAYED)) == 0;
            node.is_checked = is_checked && !has_checked_bmp;
            node.is_radio_check = node.is_checked && ((mii.fType & MFT_RADIOCHECK) != 0);

            // Classic COM handlers provide icons either via MIIM_BITMAP (hbmpItem) or via
            // SetMenuItemBitmaps / MIIM_CHECKMARKS (hbmpUnchecked / hbmpChecked).
            HBITMAP icon_hbmp = nullptr;
            if (IsValidMenuHBitmap(mii.hbmpItem)) {
                icon_hbmp = mii.hbmpItem;
            } else if (is_checked) {
                if (has_checked_bmp) {
                    icon_hbmp = mii.hbmpChecked;
                } else if (has_unchecked_bmp) {
                    icon_hbmp = mii.hbmpUnchecked;
                }
            } else if (has_unchecked_bmp) {
                icon_hbmp = mii.hbmpUnchecked;
            }

            if (icon_hbmp != nullptr) {
                auto [it, inserted] = hbmp_cache.try_emplace(icon_hbmp, std::nullopt);
                if (inserted) {
                    if (auto bmp_res = IconExtractionPipeline::ConvertHBitmapToCpuPixels(
                            icon_hbmp, kMenuIconSizePx, false);
                        bmp_res.IsOk() && bmp_res.Value().IsValid()) {
                        it->second = std::move(bmp_res.Value());
                    }
                }
                if (it->second.has_value()) {
                    node.cpu_icon = it->second;
                }
            }

            if (mii.hSubMenu != nullptr && depth < kMaxSubmenuDepth) {
                if (::GetMenuItemCount(mii.hSubMenu) == 0) {
                    SehNotifyInitMenuPopup(cm, mii.hSubMenu, static_cast<UINT>(i));
                }
                WalkClassicHMenuOnSta(
                    cm, mii.hSubMenu, dir_w, dir_a, owner_hwnd, session, depth + 1, hbmp_cache, node.children);
            } else if (valid_cmd) {
                const uint32_t action_id = session.next_action_id++;
                session.classic_actions[action_id] = StaClassicComAction{
                    cm, mii.wID - kComCmdFirst, owner_hwnd, dir_a, dir_w};
                node.action_kind = ExtractedActionKind::ClassicComCommand;
                node.sta_session_id = session.session_id;
                node.sta_action_id = action_id;
            }

            if (node.action_kind != ExtractedActionKind::None || !node.children.empty()) {
                out_nodes.push_back(std::move(node));
            }
        }
    }

    // ---- Materialize Thread-Neutral Nodes to Fluent D2D PopupMenuItems (UI Thread) ----

    std::vector<ui::PopupMenuItem> MaterializePopupItems(
        std::vector<ExtractedMenuNode>&& nodes,
        core::RenderEngine* render_engine,
        core::EventBus* event_bus,
        DesktopNamespaceModel* desktop_model,
        const std::function<void()>& on_refresh_cb) {
        std::vector<ui::PopupMenuItem> result;
        result.reserve(nodes.size());
        for (auto& node : nodes) {
            if (node.is_separator) {
                result.push_back(ui::PopupMenuItem::Separator());
                continue;
            }

            ui::PopupMenuItem item{};
            item.label = std::move(node.label);
            item.is_enabled = node.is_enabled;
            item.is_checked = node.is_checked;
            item.is_radio_check = node.is_radio_check;
            if (node.cpu_icon.has_value() && render_engine != nullptr &&
                node.cpu_icon->IsValid() && node.cpu_icon->PixelData() != nullptr) {
                if (auto bmp = render_engine->CreateBitmapFromMemory(
                        node.cpu_icon->width,
                        node.cpu_icon->height,
                        node.cpu_icon->stride,
                        node.cpu_icon->PixelData());
                    bmp.IsOk() && bmp.Value()) {
                    item.owned_bitmap_icon = std::move(bmp.Value());
                }
            }

            if (!node.children.empty()) {
                item.submenu_items = MaterializePopupItems(
                    std::move(node.children), render_engine, event_bus, desktop_model, on_refresh_cb);
            } else if (node.has_lazy_bridge_submenu) {
                const uint64_t sid = node.sta_session_id;
                const uint32_t sub_id = node.sta_action_id;
                std::wstring base_dir = std::move(node.lazy_icon_base_dir);
                item.submenu_builder = [this,
                                        sid,
                                        sub_id,
                                        base_dir = std::move(base_dir),
                                        render_engine,
                                        event_bus,
                                        desktop_model,
                                        on_refresh_cb]() -> std::vector<ui::PopupMenuItem> {
                    ext_bridge::QuerySubmenuRequest req{};
                    req.session_id = sid;
                    req.submenu_id = sub_id;
                    req.timeout_ms = 1500u;
                    std::vector<uint8_t> resp_buf;
                    if (!SendWatchdogBridgeFrame(
                            ext_bridge::EncodeQuerySubmenuRequest(req), resp_buf, 1800u)) {
                        return {};
                    }
                    ext_bridge::QuerySubmenuResponse resp{};
                    if (!ext_bridge::DecodeQuerySubmenuResponse(resp_buf.data(), resp_buf.size(), resp)) {
                        return {};
                    }
                    std::vector<ExtractedMenuNode> child_nodes;
                    child_nodes.reserve(resp.nodes.size());
                    for (const auto& bn : resp.nodes) {
                        child_nodes.push_back(
                            ConvertBridgeNodeToExtracted(bn, sid, {}, base_dir));
                    }
                    SanitizeExtractedNodes(child_nodes);
                    return MaterializePopupItems(
                        std::move(child_nodes), render_engine, event_bus, desktop_model, on_refresh_cb);
                };
            } else if (node.action_kind == ExtractedActionKind::StaticCommand) {
                item.on_invoke = [cmd = std::move(node.static_cmd_line),
                                  cwd = std::move(node.static_working_dir)]() {
                    (void)::AllowSetForegroundWindow(ASFW_ANY);
                    (void)os::ShellHooks::NotifyUserLaunchStarted();
                    std::thread([cmd, cwd]() { LaunchExpandedCommandLine(cmd, cwd); }).detach();
                };
            } else if (node.action_kind == ExtractedActionKind::BridgeExplorerCommand) {
                const uint64_t sid = node.sta_session_id;
                const uint32_t aid = node.sta_action_id;
                auto alive = host_callbacks_alive;
                item.on_invoke = [sid, aid, alive, event_bus, desktop_model, on_refresh_cb]() {
                    (void)::AllowSetForegroundWindow(ASFW_ANY);
                    (void)os::ShellHooks::NotifyUserLaunchStarted();
                    std::thread([sid, aid, alive, event_bus, desktop_model, on_refresh_cb]() {
                        ext_bridge::InvokeActionRequest req{};
                        req.session_id = sid;
                        req.action_id = aid;
                        std::vector<uint8_t> resp_buf;
                        (void)SendWatchdogBridgeFrame(
                            ext_bridge::EncodeInvokeActionRequest(req), resp_buf, 3000);
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (desktop_model != nullptr) {
                            desktop_model->RequestRefreshAsync();
                        }
                        if (on_refresh_cb && event_bus != nullptr) {
                            event_bus->PostCallbackToMainThread(on_refresh_cb);
                        }
                    }).detach();
                };
            } else if (node.action_kind == ExtractedActionKind::ExplorerCommand ||
                       node.action_kind == ExtractedActionKind::ClassicComCommand) {
                const auto kind = node.action_kind;
                const uint64_t sid = node.sta_session_id;
                const uint32_t aid = node.sta_action_id;
                auto alive = host_callbacks_alive;
                item.on_invoke = [this, kind, sid, aid, alive, event_bus, desktop_model, on_refresh_cb]() {
                    (void)::AllowSetForegroundWindow(ASFW_ANY);
                    (void)os::ShellHooks::NotifyUserLaunchStarted();
                    PostToSta([this, kind, sid, aid, alive, event_bus, desktop_model, on_refresh_cb]() {
                        StaMenuSession* target_sess = nullptr;
                        for (auto& s : active_sessions) {
                            if (s && s->session_id == sid) {
                                target_sess = s.get();
                                break;
                            }
                        }
                        if (target_sess == nullptr) {
                            return;
                        }
                        if (kind == ExtractedActionKind::ExplorerCommand) {
                            if (const auto it = target_sess->explorer_actions.find(aid);
                                it != target_sess->explorer_actions.end() && it->second.cmd != nullptr) {
                                (void)SehInvokeExplorerCommand(it->second.cmd, it->second.items);
                            }
                        } else if (kind == ExtractedActionKind::ClassicComCommand) {
                            if (const auto it = target_sess->classic_actions.find(aid);
                                it != target_sess->classic_actions.end() && it->second.cm != nullptr) {
                                (void)SehInvokeClassicContextMenuCmd(
                                    it->second.cm,
                                    it->second.owner_hwnd,
                                    it->second.cmd_offset,
                                    it->second.dir_a.c_str(),
                                    it->second.dir_w.c_str());
                            }
                        }
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (desktop_model != nullptr) {
                            desktop_model->RequestRefreshAsync();
                        }
                        if (on_refresh_cb && event_bus != nullptr) {
                            event_bus->PostCallbackToMainThread(on_refresh_cb);
                        }
                    });
                };
            }

            result.push_back(std::move(item));
        }
        return result;
    }
};

// ============================================================================
// ShellContextExtensionManager Public API
// ============================================================================

namespace {
std::atomic<ShellContextExtensionManager*> g_shell_ext_mgr_instance{nullptr};
}

ShellContextExtensionManager& ShellContextExtensionManager::Instance() {
    static ShellContextExtensionManager s_instance;
    g_shell_ext_mgr_instance.store(&s_instance, std::memory_order_release);
    return s_instance;
}

void ShellContextExtensionManager::ShutdownIfInitialized() noexcept {
    if (auto* inst = g_shell_ext_mgr_instance.load(std::memory_order_acquire);
        inst != nullptr && inst->impl_ != nullptr) {
        inst->impl_->StopSta();
    }
}

ShellContextExtensionManager::ShellContextExtensionManager() : impl_(new Impl()) {}

ShellContextExtensionManager::~ShellContextExtensionManager() {
    delete impl_;
    impl_ = nullptr;
}

void ShellContextExtensionManager::RefreshCatalog() {
    std::lock_guard lock(impl_->catalog_mtx);
    impl_->EnsureCatalogScannedLocked(true);
}

void ShellContextExtensionManager::Prewarm() {
    std::lock_guard lock(impl_->catalog_mtx);
    impl_->EnsureCatalogScannedLocked(false);
}

std::vector<ShellContextExtensionDescriptor> ShellContextExtensionManager::GetCatalogSnapshot(bool force_rescan) {
    std::lock_guard lock(impl_->catalog_mtx);
    impl_->EnsureCatalogScannedLocked(force_rescan);

    std::vector<ShellContextExtensionDescriptor> out;
    out.reserve(impl_->catalog.size());
    for (const auto& entry : impl_->catalog) {
        ShellContextExtensionDescriptor desc{};
        desc.id = entry.id;
        desc.display_name = entry.display_name;
        desc.source_detail = FormatSourceDetail(entry);
        desc.kind = entry.kind;
        desc.scope_mask = entry.scope_mask;
        out.push_back(std::move(desc));
    }
    return out;
}

bool ShellContextExtensionManager::IsExtensionBlocked(
    const std::vector<std::wstring>& blocked_ids,
    std::wstring_view ext_id) noexcept {
    for (const auto& b : blocked_ids) {
        if (b.size() == ext_id.size() && ::_wcsicmp(b.c_str(), std::wstring(ext_id).c_str()) == 0) {
            return true;
        }
    }
    return false;
}

void ShellContextExtensionManager::SetExtensionBlocked(
    std::vector<std::wstring>& blocked_ids,
    std::wstring_view ext_id,
    bool blocked) {
    const std::wstring target(ext_id);
    const auto it = std::find_if(blocked_ids.begin(), blocked_ids.end(), [&](const std::wstring& s) {
        return ::_wcsicmp(s.c_str(), target.c_str()) == 0;
    });
    if (blocked) {
        if (it == blocked_ids.end()) {
            blocked_ids.push_back(target);
        }
    } else {
        if (it != blocked_ids.end()) {
            blocked_ids.erase(it);
        }
    }
}

namespace {

[[nodiscard]] bool VerbMatchesSelectionExtensions(
    const std::vector<std::wstring>& verb_exts,
    uint32_t verb_scope_mask,
    uint32_t required_scope,
    const std::vector<std::wstring>& paths,
    const std::wstring& single_ext_lower) {
    if (verb_exts.empty() || !HasScope(required_scope, ShellExtensionScope::File) ||
        HasScope(verb_scope_mask & required_scope, ShellExtensionScope::Directory) ||
        HasScope(verb_scope_mask & required_scope, ShellExtensionScope::DirectoryBackground) ||
        HasScope(verb_scope_mask & required_scope, ShellExtensionScope::DesktopBackground) ||
        HasScope(verb_scope_mask & required_scope, ShellExtensionScope::Drive)) {
        return true;
    }
    if (paths.size() == 1) {
        return !single_ext_lower.empty() &&
               std::find(verb_exts.begin(), verb_exts.end(), single_ext_lower) != verb_exts.end();
    }
    for (const auto& p : paths) {
        const std::wstring ext = ExtractLowerExtension(p);
        if (ext.empty() || std::find(verb_exts.begin(), verb_exts.end(), ext) == verb_exts.end()) {
            return false;
        }
    }
    return !paths.empty();
}

[[nodiscard]] ExtractedMenuNode ConvertBridgeNodeToExtracted(
    const ext_bridge::BridgeMenuNode& bn,
    uint64_t session_id,
    const std::vector<std::wstring>& icon_base_dirs,
    std::wstring_view override_base_dir) {
    ExtractedMenuNode node{};
    node.is_separator = (bn.flags & ext_bridge::kNodeFlagSeparator) != 0;
    node.is_enabled = (bn.flags & ext_bridge::kNodeFlagEnabled) != 0;
    if (!node.is_separator) {
        node.label = CleanMenuMnemonic(bn.label);
        std::wstring_view base_dir = override_base_dir;
        if (base_dir.empty() && bn.caller_tag < icon_base_dirs.size()) {
            base_dir = icon_base_dirs[bn.caller_tag];
        }
        if (!bn.icon_spec.empty()) {
            node.cpu_icon = ExtractIconSpecToCpuPixels(bn.icon_spec, base_dir);
        }
        if ((bn.flags & ext_bridge::kNodeFlagLazySubmenu) != 0) {
            node.has_lazy_bridge_submenu = true;
            node.sta_session_id = session_id;
            node.sta_action_id = bn.action_id;
            node.lazy_icon_base_dir = std::wstring(base_dir);
        } else if ((bn.flags & ext_bridge::kNodeFlagHasAction) != 0) {
            node.action_kind = ExtractedActionKind::BridgeExplorerCommand;
            node.sta_session_id = session_id;
            node.sta_action_id = bn.action_id;
        }
        if (!bn.children.empty()) {
            node.children.reserve(bn.children.size());
            for (const auto& ch : bn.children) {
                node.children.push_back(
                    ConvertBridgeNodeToExtracted(ch, session_id, icon_base_dirs, override_base_dir));
            }
        }
    }
    return node;
}

} // namespace

std::vector<ui::PopupMenuItem> ShellContextExtensionManager::QueryMenuItems(const ShellExtensionQueryContext& ctx) {
    if (!ctx.config.enable_third_party_context_menu || ctx.paths.empty()) {
        return {};
    }
    if (!ctx.is_background && ctx.config.large_selection_threshold > 0 &&
        ctx.paths.size() > ctx.config.large_selection_threshold) {
        return {};
    }

    // Determine effective target scope mask and optional single-file extension.
    uint32_t required_scope = 0;
    std::wstring single_ext_lower;
    if (ctx.is_background) {
        required_scope = ctx.is_desktop_background
                             ? (ShellExtensionScope::DirectoryBackground | ShellExtensionScope::DesktopBackground)
                             : static_cast<uint32_t>(ShellExtensionScope::DirectoryBackground);
    } else if (ctx.is_drive_root) {
        required_scope = static_cast<uint32_t>(ShellExtensionScope::Drive);
    } else if (ctx.all_directories) {
        required_scope = static_cast<uint32_t>(ShellExtensionScope::Directory);
    } else if (ctx.all_files) {
        required_scope = static_cast<uint32_t>(ShellExtensionScope::File);
        if (ctx.paths.size() == 1) {
            single_ext_lower = ExtractLowerExtension(ctx.paths.front());
        }
    } else {
        // Mixed file + directory multi-selection
        required_scope = ShellExtensionScope::File | ShellExtensionScope::Directory;
    }

    // Snapshot matching enabled catalog entries (no DLL loading here).
    std::vector<CatalogEntry> matched_static;
    std::vector<CatalogEntry> matched_sta;
    {
        std::lock_guard lock(impl_->catalog_mtx);
        impl_->EnsureCatalogScannedLocked(false);
        if (!single_ext_lower.empty()) {
            impl_->EnsurePerExtensionScannedLocked(single_ext_lower);
        }

        for (const auto& entry : impl_->catalog) {
            if ((entry.scope_mask & required_scope) == 0) {
                continue;
            }
            if (IsExtensionBlocked(ctx.config.blocked_context_menu_clsids, entry.id)) {
                continue;
            }
            if (!entry.file_extensions.empty() && HasScope(required_scope, ShellExtensionScope::File) &&
                !HasScope(entry.scope_mask & required_scope, ShellExtensionScope::Directory) &&
                !HasScope(entry.scope_mask & required_scope, ShellExtensionScope::DirectoryBackground) &&
                !HasScope(entry.scope_mask & required_scope, ShellExtensionScope::DesktopBackground) &&
                !HasScope(entry.scope_mask & required_scope, ShellExtensionScope::Drive)) {
                // Extension-restricted item: require single file matching one of its extensions (or all selected files match).
                if (ctx.paths.size() == 1) {
                    if (single_ext_lower.empty() ||
                        std::find(entry.file_extensions.begin(), entry.file_extensions.end(), single_ext_lower) ==
                            entry.file_extensions.end()) {
                        continue;
                    }
                } else {
                    bool all_match = true;
                    for (const auto& p : ctx.paths) {
                        const std::wstring ext = ExtractLowerExtension(p);
                        if (ext.empty() ||
                            std::find(entry.file_extensions.begin(), entry.file_extensions.end(), ext) ==
                                entry.file_extensions.end()) {
                            all_match = false;
                            break;
                        }
                    }
                    if (!all_match) {
                        continue;
                    }
                }
            }

            if (entry.kind == ShellExtensionKind::StaticVerb) {
                matched_static.push_back(entry);
                // Check if static verb also carries an ExplorerCommandHandler without static command.
                for (const auto& b : entry.static_bindings) {
                    if ((b.scope_mask & required_scope) != 0 && !b.explorer_command_clsid.empty() &&
                        b.command_template.empty() && !b.has_subcommands_value && b.extended_subcommands_key.empty()) {
                        matched_sta.push_back(entry);
                        break;
                    }
                }
            } else {
                matched_sta.push_back(entry);
            }
        }
    }

    // 1. Collect static registry verbs synchronously (fast, pure registry).
    std::vector<ExtractedMenuNode> extracted_nodes;
    for (const auto& entry : matched_static) {
        impl_->QueryStaticEntry(entry, required_scope, single_ext_lower, ctx, extracted_nodes);
    }

    // 2. Collect MSIX IExplorerCommand & Classic COM handlers.
    //    When Host runs with UIAccess / High IL, route MSIX PackagedCom verbs in a single batch
    //    to Medium-IL LiteShell.Watchdog.exe (CLSCTX_LOCAL_SERVER -> Windows dllhost.exe).
    if (!matched_sta.empty()) {
        // Prioritize lightweight single-verb MSIX extensions ahead of heavy multi-verb suites (e.g. cloud sync).
        std::stable_sort(matched_sta.begin(), matched_sta.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
            const size_t weight_a =
                (a.kind == ShellExtensionKind::MsixExplorerCommand) ? std::max<size_t>(1, a.msix_verbs.size()) : 100;
            const size_t weight_b =
                (b.kind == ShellExtensionKind::MsixExplorerCommand) ? std::max<size_t>(1, b.msix_verbs.size()) : 100;
            return weight_a < weight_b;
        });

        const uint32_t per_ext_timeout_ms = std::clamp(ctx.config.slow_extension_timeout_ms, 80u, 1500u);
        const uint32_t total_wait_ms = std::clamp(per_ext_timeout_ms * 8u, 1200u, 2200u);

        ext_bridge::QueryBatchRequest bridge_req{};
        std::vector<std::wstring> icon_base_dirs;
        std::vector<CatalogEntry> local_sta;
        if (DoesCurrentProcessNeedMediumIlBridge()) {
            bridge_req.timeout_ms = total_wait_ms;
            bridge_req.paths = ctx.paths;
            local_sta.reserve(matched_sta.size());

            for (auto& entry : matched_sta) {
                if (entry.kind == ShellExtensionKind::MsixExplorerCommand) {
                    const uint32_t tag = static_cast<uint32_t>(icon_base_dirs.size());
                    icon_base_dirs.push_back(
                        !entry.msix_package_root_folder.empty() ? entry.msix_package_root_folder
                                                                : entry.msix_install_folder);
                    for (const auto& vb : entry.msix_verbs) {
                        if ((vb.scope_mask & required_scope) == 0) {
                            continue;
                        }
                        if (!VerbMatchesSelectionExtensions(
                                vb.file_extensions, vb.scope_mask, required_scope, ctx.paths, single_ext_lower)) {
                            continue;
                        }
                        bridge_req.verbs.push_back(ext_bridge::QueryVerbRequest{vb.clsid_upper, tag});
                    }
                } else {
                    local_sta.push_back(std::move(entry));
                }
            }
        } else {
            local_sta = std::move(matched_sta);
        }

        // Dispatch in-process STA COM query FIRST so it runs in parallel with the Medium-IL MSIX bridge!
        struct StaQueryResult {
            std::mutex mtx;
            std::condition_variable cv;
            bool done{false};
            std::vector<ExtractedMenuNode> nodes;
        };
        std::shared_ptr<StaQueryResult> result_box;
        const ULONGLONG sta_deadline = ::GetTickCount64() + total_wait_ms;
        if (!local_sta.empty()) {
            result_box = std::make_shared<StaQueryResult>();
            impl_->PostToSta([this,
                              result_box,
                              matched_sta = std::move(local_sta),
                              paths = ctx.paths,
                              is_background = ctx.is_background,
                              is_desktop_bg = ctx.is_desktop_background,
                          is_drive = ctx.is_drive_root,
                          all_dirs = ctx.all_directories,
                          shift_held = ctx.shift_held,
                          owner_hwnd = ctx.owner_hwnd,
                          required_scope,
                          single_ext_lower,
                          per_ext_timeout_ms,
                          sta_deadline]() {
            auto session_ptr = std::make_unique<StaMenuSession>();
            session_ptr->session_id = impl_->next_session_id++;
            StaMenuSession* session = session_ptr.get();

            // Register session immediately so partial results returned on timeout remain invokable!
            impl_->active_sessions.push_back(std::move(session_ptr));
            while (impl_->active_sessions.size() > 3) {
                if (impl_->active_sessions.front()) {
                    impl_->active_sessions.front()->ReleaseAllOnSta();
                }
                impl_->active_sessions.pop_front();
            }

            // Build PIDLs, IShellItemArray, and IDataObject once for all handlers in this query.
            std::vector<PIDLIST_ABSOLUTE> abs_pidls;
            abs_pidls.reserve(paths.size());
            for (const auto& p : paths) {
                PIDLIST_ABSOLUTE pidl = nullptr;
                if (SUCCEEDED(::SHParseDisplayName(p.c_str(), nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
                    abs_pidls.push_back(pidl);
                }
            }

            IShellItemArray* item_array = nullptr;
            if (!abs_pidls.empty()) {
                if (SUCCEEDED(::SHCreateShellItemArrayFromIDLists(
                        static_cast<UINT>(abs_pidls.size()),
                        const_cast<LPCITEMIDLIST*>(reinterpret_cast<PIDLIST_ABSOLUTE*>(abs_pidls.data())),
                        &item_array)) &&
                    item_array != nullptr) {
                    session->owned_objects.push_back(item_array);
                }
            }

            IDataObject* data_obj = nullptr;
            PIDLIST_ABSOLUTE folder_pidl = nullptr;
            std::wstring working_dir_w =
                (is_background || all_dirs || is_drive) ? paths.front() : ExtractParentDir(paths.front());
            if (!working_dir_w.empty()) {
                (void)::SHParseDisplayName(working_dir_w.c_str(), nullptr, &folder_pidl, 0, nullptr);
            }
            if (!is_background && !abs_pidls.empty()) {
                std::vector<PCUITEMID_CHILD> child_pidls;
                child_pidls.reserve(abs_pidls.size());
                for (PIDLIST_ABSOLUTE p : abs_pidls) {
                    child_pidls.push_back(::ILFindLastID(p));
                }
                PIDLIST_ABSOLUTE parent_pidl = ::ILCloneFull(abs_pidls.front());
                if (parent_pidl != nullptr) {
                    if (::ILRemoveLastID(parent_pidl)) {
                        (void)::SHCreateDataObject(
                            parent_pidl,
                            static_cast<UINT>(child_pidls.size()),
                            child_pidls.data(),
                            nullptr,
                            IID_IDataObject,
                            reinterpret_cast<void**>(&data_obj));
                    }
                    ::CoTaskMemFree(parent_pidl);
                }
            }

            std::string working_dir_a;
            if (!working_dir_w.empty()) {
                const int n = ::WideCharToMultiByte(
                    CP_ACP, 0, working_dir_w.c_str(), -1, nullptr, 0, nullptr, nullptr);
                if (n > 1) {
                    working_dir_a.resize(static_cast<size_t>(n - 1));
                    ::WideCharToMultiByte(
                        CP_ACP, 0, working_dir_w.c_str(), -1, working_dir_a.data(), n, nullptr, nullptr);
                }
            }

            HKEY hkey_class = nullptr;
            const wchar_t* class_key_name = L"*";
            if (is_background) {
                class_key_name = is_desktop_bg ? L"DesktopBackground" : L"Directory\\Background";
            } else if (is_drive) {
                class_key_name = L"Drive";
            } else if (all_dirs) {
                class_key_name = L"Directory";
            }
            (void)::RegOpenKeyExW(HKEY_CLASSES_ROOT, class_key_name, 0, KEY_READ, &hkey_class);

            for (const auto& entry : matched_sta) {
                if (impl_->quarantined_ids.contains(entry.id)) {
                    continue;
                }
                const ULONGLONG t0 = ::GetTickCount64();
                if (t0 >= sta_deadline) {
                    break;
                }

                std::vector<ExtractedMenuNode> ext_nodes;
                if (entry.kind == ShellExtensionKind::MsixExplorerCommand) {
                    const std::wstring& icon_base =
                        !entry.msix_package_root_folder.empty() ? entry.msix_package_root_folder
                                                                : entry.msix_install_folder;
                    for (const auto& vb : entry.msix_verbs) {
                        if (::GetTickCount64() >= sta_deadline) {
                            break;
                        }
                        if ((vb.scope_mask & required_scope) == 0) {
                            continue;
                        }
                        if (!VerbMatchesSelectionExtensions(
                                vb.file_extensions, vb.scope_mask, required_scope, paths, single_ext_lower)) {
                            continue;
                        }

                        IExplorerCommand* cmd = impl_->CreateExplorerCommandOnSta(vb.clsid_upper);
                        if (cmd != nullptr) {
                            session->owned_objects.push_back(cmd);
                            impl_->ExtractExplorerCommandNodeOnSta(
                                cmd, item_array, icon_base, *session, 0, ext_nodes);
                        }
                    }
                } else if (entry.kind == ShellExtensionKind::StaticVerb) {
                    for (const auto& b : entry.static_bindings) {
                        if ((b.scope_mask & required_scope) != 0 && !b.explorer_command_clsid.empty()) {
                            IExplorerCommand* cmd = impl_->CreateExplorerCommandOnSta(b.explorer_command_clsid);
                            if (cmd != nullptr) {
                                session->owned_objects.push_back(cmd);
                                impl_->ExtractExplorerCommandNodeOnSta(
                                    cmd, item_array, {}, *session, 0, ext_nodes);
                            }
                            break;
                        }
                    }
                } else if (entry.kind == ShellExtensionKind::ClassicComHandler) {
                    CLSID clsid{};
                    if (ParseGuid(entry.com_clsid_upper, clsid)) {
                        HMENU hmenu = ::CreatePopupMenu();
                        if (hmenu != nullptr) {
                            const UINT qflags = CMF_NORMAL | CMF_EXPLORE | (shift_held ? CMF_EXTENDEDVERBS : 0u);
                            IContextMenu* cm = nullptr;
                            if (SUCCEEDED(SehInitAndQueryClassicContextMenu(
                                    clsid,
                                    folder_pidl,
                                    is_background ? nullptr : data_obj,
                                    hkey_class,
                                    hmenu,
                                    qflags,
                                    &cm)) &&
                                cm != nullptr) {
                                session->owned_objects.push_back(cm);
                                std::unordered_map<HBITMAP, std::optional<core::CpuBitmapData>> hbmp_cache;
                                impl_->WalkClassicHMenuOnSta(
                                    cm,
                                    hmenu,
                                    working_dir_w,
                                    working_dir_a,
                                    owner_hwnd,
                                    *session,
                                    0,
                                    hbmp_cache,
                                    ext_nodes);
                            }
                            ::DestroyMenu(hmenu);
                        }
                    }
                }

                // Publish completed nodes immediately so timeout never discards already-finished extensions.
                if (!ext_nodes.empty()) {
                    std::lock_guard lock(result_box->mtx);
                    for (auto& n : ext_nodes) {
                        result_box->nodes.push_back(std::move(n));
                    }
                }

                // Quarantine extensions that catastrophically stall (> 6x timeout and > 2500ms).
                const ULONGLONG elapsed = ::GetTickCount64() - t0;
                if (elapsed > std::max<ULONGLONG>(2500, static_cast<ULONGLONG>(per_ext_timeout_ms) * 6)) {
                    impl_->quarantined_ids.insert(entry.id);
                }
            }

            if (hkey_class != nullptr) {
                ::RegCloseKey(hkey_class);
            }
            if (data_obj != nullptr) {
                SehSafeRelease(data_obj);
            }
            if (folder_pidl != nullptr) {
                ::CoTaskMemFree(folder_pidl);
            }
            for (PIDLIST_ABSOLUTE p : abs_pidls) {
                ::CoTaskMemFree(p);
            }

            {
                std::lock_guard lock(result_box->mtx);
                result_box->done = true;
            }
            result_box->cv.notify_one();
        });
        }

        // Execute Medium-IL Watchdog MSIX batch concurrently while the STA thread runs local COM handlers.
        if (!bridge_req.verbs.empty()) {
            std::vector<uint8_t> resp_buf;
            if (SendWatchdogBridgeFrame(
                    ext_bridge::EncodeQueryBatchRequest(bridge_req), resp_buf, total_wait_ms + 300u)) {
                ext_bridge::QueryBatchResponse bridge_resp{};
                if (ext_bridge::DecodeQueryBatchResponse(resp_buf.data(), resp_buf.size(), bridge_resp)) {
                    for (const auto& bn : bridge_resp.nodes) {
                        extracted_nodes.push_back(
                            ConvertBridgeNodeToExtracted(bn, bridge_resp.session_id, icon_base_dirs));
                    }
                }
            }
        }

        if (result_box) {
            std::unique_lock lock(result_box->mtx);
            const ULONGLONG now_ms = ::GetTickCount64();
            const ULONGLONG rem_ms = (sta_deadline > now_ms) ? (sta_deadline - now_ms) : 0ULL;
            if (!result_box->done && rem_ms > 0) {
                (void)result_box->cv.wait_for(
                    lock, std::chrono::milliseconds(rem_ms), [&]() { return result_box->done; });
            }
            for (auto& n : result_box->nodes) {
                extracted_nodes.push_back(std::move(n));
            }
        }
    }

    SanitizeExtractedNodes(extracted_nodes);
    return impl_->MaterializePopupItems(
        std::move(extracted_nodes),
        ctx.render_engine,
        ctx.event_bus,
        ctx.desktop_model,
        ctx.on_refresh_cb);
}

} // namespace liteshell::shell_view
