#include "plugins/launcher/providers/Win32Provider.h"

#include "core/text/PinyinMatcher.h"
#include "os/pch.h"
#include "os/system/ProcessLauncher.h"
#include <KnownFolders.h>
#include <filesystem>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <unordered_map>
#include <unordered_set>

namespace liteshell::plugins::launcher {

using Microsoft::WRL::ComPtr;

namespace {

[[nodiscard]] inline std::wstring_view ExtractFilenameView(std::wstring_view path) noexcept {
    const size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring_view::npos) ? path : path.substr(pos + 1);
}

[[nodiscard]] inline std::wstring_view ExtractStemView(std::wstring_view path) noexcept {
    const std::wstring_view filename = ExtractFilenameView(path);
    const size_t dot = filename.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0) {
        return filename;
    }
    return filename.substr(0, dot);
}

[[nodiscard]] inline std::wstring_view ExtractExtensionView(std::wstring_view path) noexcept {
    const std::wstring_view filename = ExtractFilenameView(path);
    const size_t dot = filename.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0) {
        return {};
    }
    return filename.substr(dot);
}

[[nodiscard]] inline wchar_t ToLowerCharFast(wchar_t c) noexcept {
    if (c < 0x80) {
        return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
    }
    if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3000 && c <= 0x4DBF)) {
        return c;
    }
    return static_cast<wchar_t>(reinterpret_cast<uintptr_t>(
        ::CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(c)))));
}

[[nodiscard]] constexpr uint64_t HashStringFNV1a(
    std::wstring_view sv, uint64_t basis = 14695981039346656037ULL) noexcept {
    uint64_t hash = basis;
    for (wchar_t c : sv) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] inline uint64_t HashStringCaseInsensitiveFNV1a(
    std::wstring_view sv, uint64_t basis = 14695981039346656037ULL) noexcept {
    uint64_t hash = basis;
    for (wchar_t c : sv) {
        c = ToLowerCharFast(c);
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] inline int FindSubstringCaseInsensitive(
    std::wstring_view text, std::wstring_view pattern) noexcept {
    if (pattern.empty()) {
        return 0;
    }
    if (text.size() < pattern.size()) {
        return -1;
    }
    return ::FindStringOrdinal(
        FIND_FROMSTART,
        text.data(),
        static_cast<int>(text.size()),
        pattern.data(),
        static_cast<int>(pattern.size()),
        TRUE);
}

[[nodiscard]] inline bool EndsWithCaseInsensitive(
    std::wstring_view sv, std::wstring_view suffix) noexcept {
    if (sv.size() < suffix.size()) {
        return false;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               sv.data() + (sv.size() - suffix.size()),
               static_cast<int>(suffix.size()),
               suffix.data(),
               static_cast<int>(suffix.size()),
               TRUE) == 0;
}

[[nodiscard]] inline bool EqualsCaseInsensitive(
    std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == 0;
}

[[nodiscard]] bool IsBlacklistedName(std::wstring_view stem_name) noexcept {
    static constexpr std::wstring_view kNameBlacklist[] = {
        L"uninstall",
        L"卸载",
        L"卸載",
        L"解除安裝",
        L"删除",
        L"刪除",
        L"uninst",
        L"LiteShell",
        L"LiteLauncher",
    };
    for (const auto& kw : kNameBlacklist) {
        if (FindSubstringCaseInsensitive(stem_name, kw) >= 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsBlacklistedTarget(std::wstring_view target_path) noexcept {
    if (target_path.empty()) {
        return false;
    }

    const std::wstring_view filename = ExtractFilenameView(target_path);
    const std::wstring_view ext = ExtractExtensionView(filename);

    if (EqualsCaseInsensitive(filename, L"unins000.exe") ||
        EqualsCaseInsensitive(filename, L"msiexec.exe") ||
        EqualsCaseInsensitive(filename, L"LiteShell.Host.exe") ||
        EqualsCaseInsensitive(filename, L"LiteShell.Watchdog.exe") ||
        EqualsCaseInsensitive(filename, L"LiteShell.UIAccess.exe") ||
        EqualsCaseInsensitive(filename, L"LiteShell.Worker.exe") ||
        EqualsCaseInsensitive(filename, L"LiteLauncher.exe") ||
        FindSubstringCaseInsensitive(filename, L"unins") == 0 ||
        FindSubstringCaseInsensitive(filename, L"uninstall") >= 0) {
        return true;
    }

    if (!ext.empty()) {
        static constexpr std::wstring_view kBlockedExts[] = {
            L".lnk",  L".chm",  L".hlp",  L".pdf",  L".txt",  L".url",  L".html", L".htm",
            L".ini",  L".log",  L".cfg",  L".conf", L".md",   L".json", L".xml",
            L".yaml", L".yml",  L".toml", L".doc",  L".docx", L".xls",  L".xlsx",
            L".ppt",  L".pptx", L".rtf",  L".csv",
        };
        for (const auto& b_ext : kBlockedExts) {
            if (EqualsCaseInsensitive(ext, b_ext)) {
                return true;
            }
        }
    }

    return false;
}

[[nodiscard]] bool IsAuxiliaryNoiseExeStem(std::wstring_view stem_view) noexcept {
    static constexpr std::wstring_view kExactNoiseStems[] = {
        L"crashpad_handler",
        L"crashreporter",
        L"errorreporter",
        L"unitycrashhandler64",
        L"unitycrashhandler32",
        L"cefsharp.browsersubprocess",
        L"qtwebengineprocess",
        L"elevate",
        L"dxsetup",
    };
    for (const auto& noise : kExactNoiseStems) {
        if (EqualsCaseInsensitive(stem_view, noise)) {
            return true;
        }
    }
    if (FindSubstringCaseInsensitive(stem_view, L"vc_redist") == 0 ||
        FindSubstringCaseInsensitive(stem_view, L"vcredist") == 0) {
        return true;
    }
    return false;
}

[[nodiscard]] bool IsGenericOrHostExeName(std::wstring_view stem_view) noexcept {
    static constexpr std::wstring_view kGenericAndHostNames[] = {
        L"app",          L"launcher",     L"config",    L"start",        L"main",
        L"run",          L"console",      L"client",    L"server",       L"update",
        L"updater",      L"helper",       L"setup",     L"install",      L"installer",
        L"daemon",       L"service",      L"gui",       L"ui",           L"loader",
        L"bootstrap",    L"cmd",          L"powershell", L"pwsh",        L"conhost",
        L"rundll32",     L"regsvr32",     L"explorer",  L"wscript",      L"cscript",
        L"mshta",        L"javaw",        L"java",      L"python",       L"pythonw",
        L"node",         L"electron",     L"nw",        L"chrome_proxy", L"msedge_proxy",
    };

    for (const auto& g : kGenericAndHostNames) {
        if (EqualsCaseInsensitive(stem_view, g)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring FormatCustomExeDisplayName(
    std::wstring_view full_path, std::wstring_view stem_view) {
    if (!IsGenericOrHostExeName(stem_view)) {
        return std::wstring(stem_view);
    }

    const size_t last_slash = full_path.find_last_of(L"\\/");
    if (last_slash != std::wstring_view::npos && last_slash > 0) {
        const std::wstring_view parent_path = full_path.substr(0, last_slash);
        std::wstring_view parent_name = ExtractFilenameView(parent_path);

        if (EqualsCaseInsensitive(parent_name, L"bin") ||
            EqualsCaseInsensitive(parent_name, L"x64") ||
            EqualsCaseInsensitive(parent_name, L"x86") ||
            EqualsCaseInsensitive(parent_name, L"win64") ||
            EqualsCaseInsensitive(parent_name, L"win32")) {
            const size_t prev_slash = parent_path.find_last_of(L"\\/");
            if (prev_slash != std::wstring_view::npos && prev_slash > 0) {
                parent_name = ExtractFilenameView(parent_path.substr(0, prev_slash));
            }
        }

        if (!parent_name.empty() && parent_name.back() != L':') {
            std::wstring combined;
            combined.reserve(parent_name.size() + 3 + stem_view.size());
            combined.append(parent_name).append(L" (").append(stem_view).push_back(L')');
            return combined;
        }
    }

    return std::wstring(stem_view);
}

struct DirectoryIdentity {
    DWORD volume_serial = 0;
    uint64_t file_index = 0;

    bool operator==(const DirectoryIdentity& other) const noexcept {
        return volume_serial == other.volume_serial && file_index == other.file_index;
    }
};

struct DirectoryIdentityHasher {
    size_t operator()(const DirectoryIdentity& id) const noexcept {
        const uint64_t h =
            id.file_index ^ (static_cast<uint64_t>(id.volume_serial) * 1099511628211ULL);
        return static_cast<size_t>(h);
    }
};

using VisitedDirSet = std::unordered_set<DirectoryIdentity, DirectoryIdentityHasher>;

[[nodiscard]] bool TryMarkDirectoryVisited(
    const wchar_t* dir_path, VisitedDirSet& visited_dirs) noexcept {
    HANDLE h_dir = ::CreateFileW(
        dir_path,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h_dir == INVALID_HANDLE_VALUE) {
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileInformationByHandle(h_dir, &info) != FALSE;
    ::CloseHandle(h_dir);
    if (!ok) {
        return false;
    }

    const uint64_t file_idx =
        (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    return visited_dirs.insert({info.dwVolumeSerialNumber, file_idx}).second;
}

template <typename Callback>
void TraverseDirectorySafe(
    const std::filesystem::path& root_dir,
    int current_depth,
    int max_depth,
    VisitedDirSet& visited_dirs,
    const std::vector<std::wstring>& skip_dirs,
    bool in_reparse_tree,
    const std::atomic<bool>* alive_flag,
    Callback&& on_file) {
    if (current_depth > max_depth) {
        return;
    }
    if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
        return;
    }

    std::error_code ec;
    std::filesystem::directory_iterator it(
        root_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    std::filesystem::directory_iterator end;
    if (ec) {
        return;
    }

    while (it != end) {
        if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
            break;
        }

        std::error_code entry_ec;
        const auto& entry = *it;

        if (entry.is_directory(entry_ec) && !entry_ec) {
            if (current_depth < max_depth) {
                std::error_code sym_ec;
                const bool is_reparse_dir = entry.is_symlink(sym_ec) && !sym_ec;
                const bool need_identity_check = in_reparse_tree || is_reparse_dir;
                const auto& sub_dir_path = entry.path();
                bool can_enter = true;

                if (!skip_dirs.empty()) {
                    const std::wstring& sub_native = sub_dir_path.native();
                    for (const auto& skip_dir : skip_dirs) {
                        if (EqualsCaseInsensitive(sub_native, skip_dir)) {
                            can_enter = false;
                            break;
                        }
                    }
                }

                if (can_enter && need_identity_check) {
                    can_enter = TryMarkDirectoryVisited(sub_dir_path.c_str(), visited_dirs);
                }

                if (can_enter) {
                    TraverseDirectorySafe(
                        sub_dir_path,
                        current_depth + 1,
                        max_depth,
                        visited_dirs,
                        skip_dirs,
                        need_identity_check,
                        alive_flag,
                        on_file);
                }
            }
        } else if (!entry_ec) {
            on_file(entry.path());
        }

        std::error_code inc_ec;
        it.increment(inc_ec);
        if (inc_ec) {
            break;
        }
    }
}

[[nodiscard]] std::wstring GetKnownFolderPathString(const KNOWNFOLDERID& rfid) {
    PWSTR raw_path = nullptr;
    std::wstring result;
    if (SUCCEEDED(::SHGetKnownFolderPath(rfid, KF_FLAG_DEFAULT, nullptr, &raw_path)) && raw_path) {
        result.assign(raw_path);
    }
    if (raw_path) {
        ::CoTaskMemFree(raw_path);
    }
    return result;
}

[[nodiscard]] std::wstring GetSelfExePathDynamic() {
    std::wstring buffer(MAX_PATH, L'\0');
    for (;;) {
        const DWORD size =
            ::GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (size == 0) {
            return {};
        }
        if (size < buffer.size() - 1) {
            buffer.resize(size);
            return buffer;
        }
        buffer.resize(buffer.size() * 2);
    }
}

[[nodiscard]] bool IsScriptHostExeFilename(std::wstring_view filename) noexcept {
    static constexpr std::wstring_view kScriptHosts[] = {
        L"cmd.exe",
        L"powershell.exe",
        L"pwsh.exe",
        L"wscript.exe",
        L"cscript.exe",
        L"mshta.exe",
    };
    for (const auto& host : kScriptHosts) {
        if (EqualsCaseInsensitive(filename, host)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsScriptFileExtension(std::wstring_view ext) noexcept {
    static constexpr std::wstring_view kScriptExts[] = {
        L".bat", L".cmd", L".ps1", L".vbs", L".vbe",
        L".js",  L".jse", L".wsf", L".wsh", L".hta",
    };
    for (const auto& se : kScriptExts) {
        if (EqualsCaseInsensitive(ext, se)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring NormalizeFilesystemPath(std::wstring_view raw_path) {
    std::wstring res(raw_path);
    while (!res.empty() &&
           (res.back() == L' ' || res.back() == L'\t' || res.back() == L'\r' ||
            res.back() == L'\n' || res.back() == L'"' || res.back() == L'\'')) {
        res.pop_back();
    }
    while (!res.empty() &&
           (res.front() == L' ' || res.front() == L'\t' || res.front() == L'\r' ||
            res.front() == L'\n' || res.front() == L'"' || res.front() == L'\'')) {
        res.erase(res.begin());
    }
    if (res.empty()) {
        return res;
    }
    if (res.find(L'%') != std::wstring::npos) {
        res = os::ProcessLauncher::ExpandEnvStrings(res);
    }
    for (wchar_t& ch : res) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (res.size() > 3 && res.back() == L'\\') {
        res.pop_back();
    }
    if (res.size() == 2 && res[1] == L':') {
        res.push_back(L'\\');
    }
    return res;
}

[[nodiscard]] inline std::wstring_view ExtractParentDirView(
    std::wstring_view normalized_path) noexcept {
    const size_t pos = normalized_path.find_last_of(L"\\/");
    if (pos == std::wstring_view::npos || pos == 0) {
        return {};
    }
    if (pos == 2 && normalized_path[1] == L':') {
        return normalized_path.substr(0, 3);
    }
    return normalized_path.substr(0, pos);
}

[[nodiscard]] inline uint64_t MakeDirStemHash(
    std::wstring_view dir_norm, std::wstring_view stem) noexcept {
    return HashStringCaseInsensitiveFNV1a(
        stem, HashStringFNV1a(L"|", HashStringCaseInsensitiveFNV1a(dir_norm)));
}

[[nodiscard]] bool LooksLikeFilesystemPath(std::wstring_view sv) noexcept {
    if (sv.size() >= 3 &&
        ((sv[0] >= L'A' && sv[0] <= L'Z') || (sv[0] >= L'a' && sv[0] <= L'z')) &&
        sv[1] == L':' &&
        (sv[2] == L'\\' || sv[2] == L'/')) {
        return true;
    }
    return sv.size() >= 2 && sv[0] == L'\\' && sv[1] == L'\\';
}

template <typename Callback>
void ForEachArgPathToken(std::wstring_view args, Callback&& on_token) {
    const size_t n = args.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && (args[i] == L' ' || args[i] == L'\t' || args[i] == L'\r' ||
                         args[i] == L'\n' || args[i] == L';')) {
            ++i;
        }
        if (i >= n) {
            break;
        }
        if (args[i] == L'"' || args[i] == L'\'') {
            const wchar_t quote = args[i];
            while (i < n && args[i] == quote) {
                ++i;
            }
            const size_t start = i;
            while (i < n && args[i] != quote) {
                ++i;
            }
            if (i > start) {
                on_token(args.substr(start, i - start));
            }
            while (i < n && args[i] == quote) {
                ++i;
            }
        } else {
            const size_t start = i;
            while (i < n && args[i] != L' ' && args[i] != L'\t' && args[i] != L'\r' &&
                   args[i] != L'\n' && args[i] != L';' && args[i] != L'"' && args[i] != L'\'') {
                ++i;
            }
            if (i > start) {
                std::wstring_view tok = args.substr(start, i - start);
                if (!LooksLikeFilesystemPath(tok)) {
                    const size_t eq = tok.find(L'=');
                    if (eq != std::wstring_view::npos && eq + 1 < tok.size()) {
                        tok.remove_prefix(eq + 1);
                    }
                }
                if (!tok.empty()) {
                    on_token(tok);
                }
            }
        }
    }
}

[[nodiscard]] std::wstring NormalizeScanRootPath(std::wstring_view raw_path) {
    return NormalizeFilesystemPath(raw_path);
}

// Resolve shortcuts targeting mmc.exe with a .msc snap-in argument (e.g. Hyper-V Manager ->
// mmc.exe "%windir%\System32\virtmgmt.msc") to the actual .msc file so SearchManager neither
// hides them as bare mmc.exe duplicates nor falls back to the generic mmc.exe PE icon, while
// snap-ins already covered by SettingsProvider (e.g. services.msc) still deduplicate cleanly.
[[nodiscard]] std::wstring ResolveMmcSnapinTarget(
    std::wstring_view args_view,
    std::wstring_view mmc_exe_path) {
    std::wstring resolved;
    ForEachArgPathToken(args_view, [&](std::wstring_view raw_tok) {
        if (!resolved.empty() || raw_tok.size() < 5 ||
            raw_tok.front() == L'/' || raw_tok.front() == L'-') {
            return;
        }
        std::wstring candidate = NormalizeFilesystemPath(raw_tok);
        if (!EqualsCaseInsensitive(ExtractExtensionView(candidate), L".msc")) {
            return;
        }
        if (!LooksLikeFilesystemPath(candidate)) {
            if (candidate.find_first_of(L"\\/:") != std::wstring::npos) {
                return;
            }
            const std::wstring_view mmc_dir = ExtractParentDirView(mmc_exe_path);
            if (mmc_dir.empty()) {
                return;
            }
            std::wstring combined;
            combined.reserve(mmc_dir.size() + 1 + candidate.size());
            combined.append(mmc_dir);
            if (!combined.ends_with(L'\\')) {
                combined.push_back(L'\\');
            }
            combined.append(candidate);
            candidate = std::move(combined);
        }
        if (!candidate.starts_with(L"\\\\")) {
            const DWORD attr = ::GetFileAttributesW(candidate.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES &&
                (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                resolved = std::move(candidate);
            }
        }
    });
    return resolved;
}

struct SearchPathConfig {
    std::wstring path;
    int max_depth = 4;
};

[[nodiscard]] std::wstring CleanExplorerArgument(std::wstring_view raw_args) {
    std::wstring_view sv = raw_args;
    auto trim = [](std::wstring_view& s) noexcept {
        while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) {
            s.remove_prefix(1);
        }
        while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) {
            s.remove_suffix(1);
        }
    };
    trim(sv);
    // Strip optional leading /n, or /e, switches used by classic folder shortcuts
    while (sv.size() >= 2 && sv[0] == L'/' &&
           (sv[1] == L'n' || sv[1] == L'N' || sv[1] == L'e' || sv[1] == L'E')) {
        sv.remove_prefix(2);
        trim(sv);
        if (!sv.empty() && sv.front() == L',') {
            sv.remove_prefix(1);
            trim(sv);
        }
    }
    while (!sv.empty() && sv.front() == L'"') {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && sv.back() == L'"') {
        sv.remove_suffix(1);
    }
    trim(sv);
    return os::ProcessLauncher::ExpandEnvStrings(sv);
}

[[nodiscard]] std::wstring ResolveLocalizedShellName(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    wchar_t res_module[MAX_PATH]{};
    int res_id = 0;
    if (FAILED(::SHGetLocalizedName(path.c_str(), res_module, MAX_PATH, &res_id)) ||
        res_module[0] == L'\0') {
        return {};
    }
    const int signed_id = (res_id > 0) ? -res_id : res_id;
    wchar_t indirect[MAX_PATH + 32]{};
    const int written = ::swprintf_s(
        indirect, _countof(indirect), L"@%s,%d", res_module, signed_id);
    if (written <= 0) {
        return {};
    }
    wchar_t localized[MAX_PATH]{};
    if (FAILED(::SHLoadIndirectString(indirect, localized, MAX_PATH, nullptr)) ||
        localized[0] == L'\0') {
        return {};
    }
    return std::wstring(localized);
}

[[nodiscard]] bool DirectoryHasDesktopIni(
    std::wstring_view file_path,
    std::unordered_map<std::wstring, bool>& dir_cache) {
    const size_t slash = file_path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos || slash == 0) {
        return false;
    }
    std::wstring dir(file_path.substr(0, slash));
    if (const auto it = dir_cache.find(dir); it != dir_cache.end()) {
        return it->second;
    }
    std::wstring ini_path = dir;
    ini_path.append(L"\\desktop.ini");
    const DWORD attr = ::GetFileAttributesW(ini_path.c_str());
    const bool has_ini =
        (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
    dir_cache.emplace(std::move(dir), has_ini);
    return has_ini;
}

[[nodiscard]] std::wstring ResolveShellLinkTargetWithFallback(
    IShellLinkW* shell_link,
    std::wstring_view stem_view,
    bool& out_skip_shortcut) {
    out_skip_shortcut = false;
    if (!shell_link) {
        return {};
    }

    wchar_t sz_target[MAX_PATH]{};
    if (SUCCEEDED(shell_link->GetPath(sz_target, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
        sz_target[0] != L'\0') {
        return os::ProcessLauncher::ExpandEnvStrings(sz_target);
    }

    sz_target[0] = L'\0';
    if (SUCCEEDED(shell_link->GetPath(sz_target, MAX_PATH, nullptr, 0)) &&
        sz_target[0] != L'\0') {
        return os::ProcessLauncher::ExpandEnvStrings(sz_target);
    }

    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(shell_link->GetIDList(&pidl)) && pidl != nullptr) {
        PWSTR psz_parsing = nullptr;
        std::wstring parsing_name;
        if (SUCCEEDED(::SHGetNameFromIDList(
                pidl, SIGDN_DESKTOPABSOLUTEPARSING, &psz_parsing)) &&
            psz_parsing != nullptr) {
            parsing_name.assign(psz_parsing);
            ::CoTaskMemFree(psz_parsing);
        }
        ::ILFree(pidl);

        if (!parsing_name.empty()) {
            std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(parsing_name);
            if (LooksLikeFilesystemPath(expanded)) {
                return expanded;
            }
            if (FindSubstringCaseInsensitive(
                    expanded, L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}") >= 0 ||
                FindSubstringCaseInsensitive(
                    expanded, L"{52205FD8-5DFB-447D-801A-D0B52F2E83E1}") >= 0) {
                return L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
            }
        }

        if (EqualsCaseInsensitive(stem_view, L"File Explorer") ||
            EqualsCaseInsensitive(stem_view, L"文件资源管理器") ||
            EqualsCaseInsensitive(stem_view, L"檔案總管")) {
            return L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
        }

        // Pure virtual shell PIDL without filesystem target (e.g. Run.lnk, duplicate
        // Control Panel.lnk, or AppsFolder UWP PIDL already handled by UwpProvider).
        out_skip_shortcut = true;
    }

    return {};
}

} // namespace

std::wstring Win32Provider::ResolveLnkTarget(const std::wstring& lnk_path) {
    if (lnk_path.empty()) {
        return {};
    }

    ComPtr<IShellLinkW> shell_link;
    if (FAILED(::CoCreateInstance(
            CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) ||
        !shell_link) {
        return {};
    }

    ComPtr<IPersistFile> persist_file;
    if (FAILED(shell_link.As(&persist_file)) || !persist_file) {
        return {};
    }
    if (FAILED(persist_file->Load(lnk_path.c_str(), STGM_READ))) {
        return {};
    }

    bool dummy_skip = false;
    std::wstring resolved = ResolveShellLinkTargetWithFallback(
        shell_link.Get(), ExtractStemView(lnk_path), dummy_skip);
    if (!resolved.empty() && resolved.starts_with(L"::{")) {
        return {};
    }
    return resolved;
}

std::vector<SearchItem> Win32Provider::ScanStartMenuApps(
    const std::vector<std::wstring>& custom_paths,
    const std::atomic<bool>* alive_flag) {
    core::LauncherPluginConfig cfg{};
    cfg.custom_paths = custom_paths;
    return ScanUnifiedRoots(core::ResolveEffectiveLauncherScanRoots(cfg), alive_flag);
}

std::vector<SearchItem> Win32Provider::ScanStartMenuAppsConfigured(
    const std::vector<core::LauncherCustomRoot>& custom_roots,
    const std::vector<std::string>& disabled_default_sources,
    const std::atomic<bool>* alive_flag) {
    core::LauncherPluginConfig cfg{};
    cfg.custom_roots = custom_roots;
    cfg.disabled_default_sources = disabled_default_sources;
    return ScanUnifiedRoots(core::ResolveEffectiveLauncherScanRoots(cfg), alive_flag);
}

std::vector<SearchItem> Win32Provider::ScanUnifiedRoots(
    const std::vector<core::LauncherCustomRoot>& scan_roots,
    const std::atomic<bool>* alive_flag) {
    std::vector<SearchItem> items;
    items.reserve(256);

    std::vector<SearchPathConfig> path_configs;
    path_configs.reserve(scan_roots.size());

    for (const auto& raw_root : scan_roots) {
        std::wstring norm = NormalizeScanRootPath(raw_root.path);
        if (norm.empty()) {
            continue;
        }
        const int clamped_depth = std::clamp(raw_root.max_depth, 1, 6);
        bool merged = false;
        for (auto& existing : path_configs) {
            if (EqualsCaseInsensitive(existing.path, norm)) {
                existing.max_depth = (std::max)(existing.max_depth, clamped_depth);
                merged = true;
                break;
            }
        }
        if (!merged) {
            path_configs.push_back(SearchPathConfig{std::move(norm), clamped_depth});
        }
    }

    if (path_configs.empty()) {
        return items;
    }

    std::vector<std::wstring> lnk_candidates;
    std::vector<std::wstring> exe_candidates;
    lnk_candidates.reserve(256);
    exe_candidates.reserve(128);

    std::vector<std::wstring> startup_skip_dirs;
    startup_skip_dirs.reserve(2);
    auto add_startup_skip = [&](const KNOWNFOLDERID& rfid) {
        std::wstring norm = NormalizeScanRootPath(GetKnownFolderPathString(rfid));
        if (!norm.empty()) {
            startup_skip_dirs.push_back(std::move(norm));
        }
    };
    add_startup_skip(FOLDERID_CommonStartup);
    add_startup_skip(FOLDERID_Startup);

    for (const auto& cfg : path_configs) {
        if (cfg.path.empty()) {
            continue;
        }
        if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
            return items;
        }

        VisitedDirSet visited_dirs;
        (void)TryMarkDirectoryVisited(cfg.path.c_str(), visited_dirs);

        TraverseDirectorySafe(
            cfg.path,
            1,
            cfg.max_depth,
            visited_dirs,
            startup_skip_dirs,
            false,
            alive_flag,
            [&](const std::filesystem::path& file_path) {
                const std::wstring& native_path = file_path.native();
                const std::wstring_view path_view(native_path);
                if (EndsWithCaseInsensitive(path_view, L".lnk")) {
                    lnk_candidates.push_back(native_path);
                } else if (EndsWithCaseInsensitive(path_view, L".exe")) {
                    exe_candidates.push_back(native_path);
                }
            });
    }

    const std::wstring self_exe_path = GetSelfExePathDynamic();

    std::unordered_set<uint64_t> seen_target_args_hash;
    seen_target_args_hash.reserve(lnk_candidates.size() + exe_candidates.size());
    std::unordered_set<uint64_t> seen_wrapped_exe_hash;
    std::unordered_set<uint64_t> seen_wrapped_dir_stem;
    std::unordered_map<std::wstring, bool> dir_has_desktop_ini;

    std::wstring public_desktop_dir;
    std::wstring user_desktop_dir;
    bool has_desktop_exe_candidate = false;
    if (!exe_candidates.empty() && !lnk_candidates.empty()) {
        public_desktop_dir =
            NormalizeScanRootPath(GetKnownFolderPathString(FOLDERID_PublicDesktop));
        user_desktop_dir =
            NormalizeScanRootPath(GetKnownFolderPathString(FOLDERID_Desktop));
        for (const std::wstring& exe_path : exe_candidates) {
            const std::wstring_view parent_dir = ExtractParentDirView(exe_path);
            if (!parent_dir.empty() &&
                ((!user_desktop_dir.empty() &&
                  EqualsCaseInsensitive(parent_dir, user_desktop_dir)) ||
                 (!public_desktop_dir.empty() &&
                  EqualsCaseInsensitive(parent_dir, public_desktop_dir)))) {
                has_desktop_exe_candidate = true;
                break;
            }
        }
    }
    std::unordered_set<uint64_t> seen_lnk_identity_hashes;
    if (has_desktop_exe_candidate) {
        seen_lnk_identity_hashes.reserve(lnk_candidates.size() * 2);
    }

    ComPtr<IShellLinkW> shell_link;
    ComPtr<IPersistFile> persist_file;
    if (!lnk_candidates.empty() &&
        SUCCEEDED(::CoCreateInstance(
            CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) &&
        shell_link) {
        (void)shell_link.As(&persist_file);
    }

    // Pass 1: Process .lnk shortcuts first so friendly shortcut display names and launch
    // arguments win deduplication over raw .exe files in the same or nested directories.
    for (const std::wstring& native_path : lnk_candidates) {
        if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
            return items;
        }

        const std::wstring_view path_view(native_path);
        const std::wstring_view stem_view = ExtractStemView(path_view);
        if (stem_view.empty() || IsBlacklistedName(stem_view)) {
            continue;
        }

        std::wstring target_path;
        wchar_t sz_args[INFOTIPSIZE]{};
        std::wstring_view args_view;
        bool skip_shortcut = false;
        bool link_loaded = false;

        if (shell_link && persist_file &&
            SUCCEEDED(persist_file->Load(native_path.c_str(), STGM_READ))) {
            link_loaded = true;
            target_path = ResolveShellLinkTargetWithFallback(
                shell_link.Get(), stem_view, skip_shortcut);
            if (skip_shortcut) {
                continue;
            }

            if (SUCCEEDED(shell_link->GetArguments(sz_args, INFOTIPSIZE)) &&
                sz_args[0] != L'\0') {
                args_view = sz_args;
            }
        }

        if (!target_path.empty()) {
            if (!self_exe_path.empty() &&
                EqualsCaseInsensitive(target_path, self_exe_path)) {
                continue;
            }
            if (IsBlacklistedTarget(target_path)) {
                continue;
            }

            // Filter explorer.exe folder/settings shortcuts; keep bare explorer.exe as File Explorer.
            if (EqualsCaseInsensitive(
                    ExtractFilenameView(target_path), L"explorer.exe")) {
                if (!args_view.empty()) {
                    std::wstring clean_arg = CleanExplorerArgument(args_view);
                    if (FindSubstringCaseInsensitive(clean_arg, L"ms-settings") == 0 ||
                        FindSubstringCaseInsensitive(
                            clean_arg, L"shell:::{2559a1f3") == 0) {
                        continue;
                    }
                    if (!clean_arg.empty() && LooksLikeFilesystemPath(clean_arg) &&
                        !clean_arg.starts_with(L"\\\\")) {
                        const DWORD attr = ::GetFileAttributesW(clean_arg.c_str());
                        if (attr == INVALID_FILE_ATTRIBUTES ||
                            (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            continue;
                        }
                        if (IsBlacklistedTarget(clean_arg)) {
                            continue;
                        }
                    }
                } else {
                    target_path = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
                }
            }

            if (!args_view.empty() &&
                EqualsCaseInsensitive(ExtractFilenameView(target_path), L"mmc.exe")) {
                std::wstring snapin_path = ResolveMmcSnapinTarget(args_view, target_path);
                if (!snapin_path.empty()) {
                    target_path = std::move(snapin_path);
                }
            }

            // Skip dead shortcuts and directory-target shortcuts (matching native Windows AppsFolder).
            if (!target_path.starts_with(L"::{") &&
                LooksLikeFilesystemPath(target_path) &&
                !target_path.starts_with(L"\\\\")) {
                const DWORD target_attr = ::GetFileAttributesW(target_path.c_str());
                if (target_attr == INVALID_FILE_ATTRIBUTES ||
                    (target_attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    continue;
                }
            }
        }

        if (!args_view.empty() &&
            (FindSubstringCaseInsensitive(args_view, L"/x") >= 0 ||
             FindSubstringCaseInsensitive(args_view, L"uninstall") >= 0)) {
            if (FindSubstringCaseInsensitive(target_path, L"msiexec") >= 0) {
                continue;
            }
        }

        uint64_t hash_key = 0;
        if (target_path.empty()) {
            hash_key = HashStringCaseInsensitiveFNV1a(
                path_view, HashStringFNV1a(L"lnk_fallback|"));
        } else {
            hash_key = HashStringCaseInsensitiveFNV1a(
                args_view,
                HashStringFNV1a(L"|", HashStringCaseInsensitiveFNV1a(target_path)));
        }

        if (!seen_target_args_hash.insert(hash_key).second) {
            continue;
        }

        // Script-host / script-file .lnk ownership deduplication against standalone .exe files
        // in Pass 2 (reuses the already-loaded IShellLinkW with zero extra COM or disk I/O).
        const bool is_script_host_target =
            link_loaded && !target_path.empty() &&
            IsScriptHostExeFilename(ExtractFilenameView(target_path));
        const bool is_script_file_target =
            link_loaded && !target_path.empty() &&
            IsScriptFileExtension(ExtractExtensionView(target_path));
        if (is_script_host_target || is_script_file_target) {
            wchar_t sz_icon[MAX_PATH]{};
            int icon_index = 0;
            if (SUCCEEDED(shell_link->GetIconLocation(sz_icon, MAX_PATH, &icon_index)) &&
                sz_icon[0] != L'\0') {
                const std::wstring icon_path = NormalizeFilesystemPath(sz_icon);
                if (LooksLikeFilesystemPath(icon_path) &&
                    EndsWithCaseInsensitive(icon_path, L".exe") &&
                    !IsScriptHostExeFilename(ExtractFilenameView(icon_path))) {
                    const uint64_t icon_exe_hash =
                        HashStringFNV1a(L"|", HashStringCaseInsensitiveFNV1a(icon_path));
                    seen_wrapped_exe_hash.insert(icon_exe_hash);
                }
            }

            auto record_wrapped_dir = [&](std::wstring_view raw_dir) {
                const std::wstring norm_dir = NormalizeFilesystemPath(raw_dir);
                if (!norm_dir.empty() && LooksLikeFilesystemPath(norm_dir)) {
                    seen_wrapped_dir_stem.insert(MakeDirStemHash(norm_dir, stem_view));
                }
            };

            wchar_t sz_workdir[MAX_PATH]{};
            if (SUCCEEDED(shell_link->GetWorkingDirectory(sz_workdir, MAX_PATH)) &&
                sz_workdir[0] != L'\0') {
                record_wrapped_dir(sz_workdir);
            }

            if (is_script_file_target) {
                const std::wstring norm_target = NormalizeFilesystemPath(target_path);
                const std::wstring_view target_dir = ExtractParentDirView(norm_target);
                if (!target_dir.empty()) {
                    seen_wrapped_dir_stem.insert(MakeDirStemHash(target_dir, stem_view));
                }
            }

            if (!args_view.empty()) {
                ForEachArgPathToken(args_view, [&](std::wstring_view raw_tok) {
                    if (raw_tok.size() < 4) {
                        return;
                    }
                    const std::wstring norm_tok = NormalizeFilesystemPath(raw_tok);
                    if (!LooksLikeFilesystemPath(norm_tok)) {
                        return;
                    }
                    const std::wstring_view ext = ExtractExtensionView(norm_tok);
                    if (IsScriptFileExtension(ext) || EqualsCaseInsensitive(ext, L".exe")) {
                        const std::wstring_view dir = ExtractParentDirView(norm_tok);
                        if (!dir.empty()) {
                            seen_wrapped_dir_stem.insert(MakeDirStemHash(dir, stem_view));
                        }
                    }
                });
            }

            const std::wstring_view lnk_parent = ExtractParentDirView(path_view);
            if (!lnk_parent.empty()) {
                record_wrapped_dir(lnk_parent);
            }
        }

        SearchItem item;
        std::wstring localized_name;
        if (DirectoryHasDesktopIni(path_view, dir_has_desktop_ini)) {
            localized_name = ResolveLocalizedShellName(native_path);
        }
        if (!localized_name.empty() && !EqualsCaseInsensitive(localized_name, stem_view)) {
            item.name = std::move(localized_name);
            item.extra_keywords.assign(stem_view);
        } else {
            item.name.assign(stem_view);
        }
        item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
        item.type = AppItemType::Win32;
        item.action_path = native_path;

        if (has_desktop_exe_candidate) {
            seen_lnk_identity_hashes.insert(HashStringCaseInsensitiveFNV1a(stem_view));
            if (!item.name.empty() && !EqualsCaseInsensitive(item.name, stem_view)) {
                seen_lnk_identity_hashes.insert(HashStringCaseInsensitiveFNV1a(item.name));
            }
        }
        if (!target_path.empty() && !target_path.starts_with(L"::{")) {
            const std::wstring_view target_stem = ExtractStemView(target_path);
            if (!target_stem.empty() && !IsGenericOrHostExeName(target_stem)) {
                if (has_desktop_exe_candidate && args_view.empty() &&
                    EndsWithCaseInsensitive(target_path, L".exe")) {
                    seen_lnk_identity_hashes.insert(HashStringCaseInsensitiveFNV1a(target_stem));
                }
                if (!EqualsCaseInsensitive(target_stem, stem_view) &&
                    !EqualsCaseInsensitive(target_stem, item.name)) {
                    if (!item.extra_keywords.empty()) {
                        item.extra_keywords.push_back(L' ');
                    }
                    item.extra_keywords.append(target_stem);
                }
            }
        }

        item.target_exe_path = std::move(target_path);
        items.push_back(std::move(item));
    }

    // Pass 2: Process standalone .exe binaries (automatically skipping any .exe already
    // represented by a .lnk shortcut above, as well as auxiliary crash/redistributable helpers).
    for (const std::wstring& native_path : exe_candidates) {
        if (alive_flag != nullptr && !alive_flag->load(std::memory_order_acquire)) {
            return items;
        }

        const std::wstring_view path_view(native_path);
        const std::wstring_view stem_view = ExtractStemView(path_view);
        if (stem_view.empty()) {
            continue;
        }
        if (!self_exe_path.empty() &&
            EqualsCaseInsensitive(path_view, self_exe_path)) {
            continue;
        }
        if (IsBlacklistedName(stem_view) || IsBlacklistedTarget(path_view) ||
            IsAuxiliaryNoiseExeStem(stem_view)) {
            continue;
        }

        const uint64_t hash_key =
            HashStringFNV1a(L"|", HashStringCaseInsensitiveFNV1a(path_view));
        if (seen_wrapped_exe_hash.contains(hash_key)) {
            continue;
        }
        const std::wstring_view parent_dir = ExtractParentDirView(path_view);
        if (!seen_wrapped_dir_stem.empty() && !parent_dir.empty() &&
            seen_wrapped_dir_stem.contains(MakeDirStemHash(parent_dir, stem_view))) {
            continue;
        }
        // Suppress Desktop stub-launcher .exe files (e.g. Firefox's Desktop\Firefox.exe,
        // a copy of desktop-launcher.exe) when an already-indexed .lnk shortcut already
        // represents the same app by shortcut stem, display name, or no-arg target exe stem.
        // Generic/host exe names (e.g. Setup.exe, Launcher.exe) and standalone portable .exe
        // tools on Desktop without a matching .lnk remain visible.
        if (has_desktop_exe_candidate && !parent_dir.empty() &&
            !IsGenericOrHostExeName(stem_view)) {
            const bool is_desktop_exe =
                (!user_desktop_dir.empty() &&
                 EqualsCaseInsensitive(parent_dir, user_desktop_dir)) ||
                (!public_desktop_dir.empty() &&
                 EqualsCaseInsensitive(parent_dir, public_desktop_dir));
            if (is_desktop_exe &&
                seen_lnk_identity_hashes.contains(HashStringCaseInsensitiveFNV1a(stem_view))) {
                continue;
            }
        }
        if (!seen_target_args_hash.insert(hash_key).second) {
            continue;
        }

        SearchItem item;
        item.name = FormatCustomExeDisplayName(path_view, stem_view);
        item.pinyin = core::PinyinMatcher::GetCamelPinyin(item.name);
        item.type = AppItemType::Win32;
        item.action_path = native_path;

        items.push_back(std::move(item));
    }

    return items;
}

} // namespace liteshell::plugins::launcher
