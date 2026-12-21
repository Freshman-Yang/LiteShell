#include "shell_view/OpenWithManager.h"

#include "common/MediumLaunchBridgeProtocol.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/ShellHooks.h"
#include "shell_view/IconExtractionPipeline.h"

#include <commoncontrols.h>
#include <cwctype>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "shlwapi.lib")

namespace liteshell::shell_view {

namespace {

constexpr size_t kMaxMruEntries = 10;
constexpr size_t kMaxExtensionKeyChars = 64;

struct ScopedComApartment {
    HRESULT hr{E_FAIL};
    explicit ScopedComApartment(
        DWORD coinit = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept
        : hr(::CoInitializeEx(nullptr, coinit)) {}
    ~ScopedComApartment() noexcept {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
};

struct ScopedRegKey {
    HKEY key{nullptr};
    ScopedRegKey() noexcept = default;
    explicit ScopedRegKey(HKEY k) noexcept : key(k) {}
    ~ScopedRegKey() noexcept {
        if (key != nullptr) {
            ::RegCloseKey(key);
        }
    }
    ScopedRegKey(const ScopedRegKey&) = delete;
    ScopedRegKey& operator=(const ScopedRegKey&) = delete;
    ScopedRegKey(ScopedRegKey&& other) noexcept : key(std::exchange(other.key, nullptr)) {}
    ScopedRegKey& operator=(ScopedRegKey&& other) noexcept {
        if (this != &other) {
            if (key != nullptr) {
                ::RegCloseKey(key);
            }
            key = std::exchange(other.key, nullptr);
        }
        return *this;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return key != nullptr; }
};

[[nodiscard]] std::wstring_view TrimWideAndQuotes(std::wstring_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' ||
            sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' ||
            sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::wstring ToLowerWideStr(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 128) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    return out;
}

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = str[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        else if (a >= 128) a = static_cast<wchar_t>(std::towlower(a));
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        else if (b >= 128) b = static_cast<wchar_t>(std::towlower(b));
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EndsWithIgnoreCase(std::wstring_view str, std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return StartsWithIgnoreCase(str.substr(str.size() - suffix.size()), suffix);
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() && StartsWithIgnoreCase(a, b);
}

[[nodiscard]] bool ContainsIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (StartsWithIgnoreCase(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring SanitizeLowerExtension(std::wstring_view raw_ext) {
    std::wstring_view trimmed = TrimWideAndQuotes(raw_ext);
    if (trimmed.empty()) {
        return {};
    }
    std::wstring ext;
    ext.reserve(trimmed.size() + 1);
    if (trimmed.front() != L'.') {
        ext.push_back(L'.');
    }
    for (wchar_t ch : trimmed) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 128) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
        ext.push_back(ch);
    }
    if (ext.size() < 2 || ext.size() > kMaxExtensionKeyChars) {
        return {};
    }
    for (size_t i = 1; i < ext.size(); ++i) {
        const wchar_t ch = ext[i];
        if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':' ||
            ch == L'*' || ch == L'?' || ch == L'"' || ch == L'<' ||
            ch == L'>' || ch == L'|') {
            return {};
        }
    }
    return ext;
}

[[nodiscard]] bool RegularFileExistsOnDisk(std::wstring_view raw_path) {
    if (raw_path.empty()) {
        return false;
    }
    const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(TrimWideAndQuotes(raw_path));
    if (expanded.empty()) {
        return false;
    }
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(expanded);
    const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] std::wstring CleanLocalPath(std::wstring_view raw_path) {
    const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(TrimWideAndQuotes(raw_path));
    std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(expanded);
    for (wchar_t& ch : stripped) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    return stripped;
}

[[nodiscard]] std::wstring ReadRegStringValue(HKEY hkey, const wchar_t* value_name) {
    if (hkey == nullptr) {
        return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) ||
        cb == 0 || cb > 16384) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t) + 1, L'\0');
    if (::RegQueryValueExW(
            hkey,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(buf.data()),
            &cb) != ERROR_SUCCESS) {
        return {};
    }
    const size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) {
        buf.resize(nul);
    }
    if (type == REG_EXPAND_SZ) {
        return os::ProcessLauncher::ExpandEnvStrings(buf);
    }
    return buf;
}

[[nodiscard]] DWORD ReadRegDwordValue(HKEY hkey, const wchar_t* value_name, DWORD fallback = 0) noexcept {
    if (hkey == nullptr) {
        return fallback;
    }
    DWORD type = 0;
    DWORD val = 0;
    DWORD cb = sizeof(DWORD);
    if (::RegQueryValueExW(
            hkey,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&val),
            &cb) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return val;
    }
    return fallback;
}

void WriteRegStringValue(HKEY hkey, const wchar_t* value_name, std::wstring_view val) noexcept {
    if (hkey == nullptr) {
        return;
    }
    const std::wstring str(val);
    const DWORD cb = static_cast<DWORD>((str.size() + 1) * sizeof(wchar_t));
    (void)::RegSetValueExW(
        hkey,
        value_name,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(str.c_str()),
        cb);
}

void WriteRegDwordValue(HKEY hkey, const wchar_t* value_name, DWORD val) noexcept {
    if (hkey == nullptr) {
        return;
    }
    (void)::RegSetValueExW(
        hkey,
        value_name,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&val),
        sizeof(DWORD));
}

[[nodiscard]] bool RegSubkeyExists(HKEY root, const std::wstring& subkey) noexcept {
    if (subkey.empty()) {
        return false;
    }
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey.c_str(), 0, KEY_READ, &hkey) == ERROR_SUCCESS && hkey != nullptr) {
        ::RegCloseKey(hkey);
        return true;
    }
    return false;
}

[[nodiscard]] std::wstring QueryHkcrDefaultString(const std::wstring& subkey) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, subkey.c_str(), 0, KEY_READ, &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return {};
    }
    ScopedRegKey guard(hkey);
    return ReadRegStringValue(guard.key, nullptr);
}

[[nodiscard]] std::wstring ExtractFirstCommandExecutable(std::wstring_view cmd_line) {
    std::wstring_view sv = TrimWideAndQuotes(cmd_line);
    // Re-check raw trimmed command line in case first token was quoted and followed by "%1"
    std::wstring_view raw = cmd_line;
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) {
        raw.remove_prefix(1);
    }
    if (raw.empty()) {
        return {};
    }
    std::wstring token;
    if (raw.front() == L'"') {
        raw.remove_prefix(1);
        const size_t end_q = raw.find(L'"');
        token = std::wstring(end_q == std::wstring_view::npos ? raw : raw.substr(0, end_q));
    } else {
        // Handle unquoted C:\Program Files\...\app.exe %1 by checking .exe boundary first
        const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(raw);
        std::wstring_view exp_sv(expanded);
        size_t pos = 0;
        while (pos < exp_sv.size()) {
            const size_t sp = exp_sv.find(L' ', pos);
            const std::wstring candidate(sp == std::wstring_view::npos ? exp_sv : exp_sv.substr(0, sp));
            if (RegularFileExistsOnDisk(candidate)) {
                return CleanLocalPath(candidate);
            }
            if (sp == std::wstring_view::npos) {
                break;
            }
            pos = sp + 1;
        }
        const size_t first_sp = sv.find_first_of(L" \t");
        token = std::wstring(first_sp == std::wstring_view::npos ? sv : sv.substr(0, first_sp));
    }
    return CleanLocalPath(token);
}

[[nodiscard]] std::wstring ResolveOpenWithListExePath(std::wstring_view exe_name_or_path) {
    std::wstring_view trimmed = TrimWideAndQuotes(exe_name_or_path);
    if (trimmed.empty()) {
        return {};
    }
    if (trimmed.find(L'\\') != std::wstring_view::npos ||
        trimmed.find(L'/') != std::wstring_view::npos ||
        trimmed.find(L':') != std::wstring_view::npos) {
        std::wstring cleaned = CleanLocalPath(trimmed);
        return RegularFileExistsOnDisk(cleaned) ? cleaned : std::wstring{};
    }

    const std::wstring exe_name(trimmed);

    // 1. HKCU / HKCR Applications\<exe>\shell\open\command
    {
        const std::wstring app_cmd_subkey = L"Applications\\" + exe_name + L"\\shell\\open\\command";
        const std::wstring cmd_str = QueryHkcrDefaultString(app_cmd_subkey);
        if (!cmd_str.empty()) {
            std::wstring resolved = ExtractFirstCommandExecutable(cmd_str);
            if (!resolved.empty() && RegularFileExistsOnDisk(resolved)) {
                return resolved;
            }
        }
    }

    // 2. HKCU / HKLM Software\Microsoft\Windows\CurrentVersion\App Paths\<exe>
    {
        const std::wstring app_paths_subkey =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\" + exe_name;
        for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            HKEY hkey = nullptr;
            if (::RegOpenKeyExW(root, app_paths_subkey.c_str(), 0, KEY_READ, &hkey) == ERROR_SUCCESS &&
                hkey != nullptr) {
                ScopedRegKey guard(hkey);
                std::wstring val = CleanLocalPath(ReadRegStringValue(guard.key, nullptr));
                if (!val.empty() && RegularFileExistsOnDisk(val)) {
                    return val;
                }
            }
        }
    }

    // 3. SearchPathW
    wchar_t found[MAX_PATH]{};
    const DWORD len = ::SearchPathW(nullptr, exe_name.c_str(), nullptr, MAX_PATH, found, nullptr);
    if (len > 0 && len < MAX_PATH && RegularFileExistsOnDisk(found)) {
        return CleanLocalPath(std::wstring_view(found, len));
    }

    return {};
}

[[nodiscard]] std::wstring QueryExecutableFriendlyName(const std::wstring& clean_exe_path) {
    DWORD dummy_handle = 0;
    const DWORD info_size = ::GetFileVersionInfoSizeW(clean_exe_path.c_str(), &dummy_handle);
    if (info_size > 0 && info_size <= 4u * 1024u * 1024u) {
        std::vector<uint8_t> ver_buf(info_size);
        if (::GetFileVersionInfoW(clean_exe_path.c_str(), 0, info_size, ver_buf.data()) != FALSE) {
            struct LangAndCodePage {
                WORD language;
                WORD code_page;
            };

            std::vector<std::wstring> prefixes;
            LangAndCodePage* trans = nullptr;
            UINT trans_bytes = 0;
            if (::VerQueryValueW(
                    ver_buf.data(),
                    L"\\VarFileInfo\\Translation",
                    reinterpret_cast<LPVOID*>(&trans),
                    &trans_bytes) != FALSE &&
                trans != nullptr && trans_bytes >= sizeof(LangAndCodePage)) {
                const size_t count = trans_bytes / sizeof(LangAndCodePage);
                for (size_t i = 0; i < count; ++i) {
                    prefixes.push_back(std::format(
                        L"\\StringFileInfo\\{:04x}{:04x}",
                        trans[i].language,
                        trans[i].code_page));
                }
            }
            prefixes.emplace_back(L"\\StringFileInfo\\080404b0");
            prefixes.emplace_back(L"\\StringFileInfo\\040904b0");
            prefixes.emplace_back(L"\\StringFileInfo\\040904e4");

            for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
                for (const auto& prefix : prefixes) {
                    const std::wstring query = prefix + L"\\" + field;
                    LPWSTR val_ptr = nullptr;
                    UINT val_cch = 0;
                    if (::VerQueryValueW(
                            ver_buf.data(),
                            query.c_str(),
                            reinterpret_cast<LPVOID*>(&val_ptr),
                            &val_cch) != FALSE &&
                        val_ptr != nullptr && val_cch > 0) {
                        const std::wstring_view trimmed = TrimWideAndQuotes(val_ptr);
                        if (!trimmed.empty()) {
                            return std::wstring(trimmed);
                        }
                    }
                }
            }
        }
    }

    std::error_code ec;
    std::wstring stem = std::filesystem::path(clean_exe_path).stem().wstring();
    if (!stem.empty()) {
        return stem;
    }
    return clean_exe_path;
}

[[nodiscard]] bool LooksLikeLocalFilesystemPath(std::wstring_view sv) noexcept {
    sv = TrimWideAndQuotes(sv);
    if (sv.size() >= 3 && std::iswalpha(sv[0]) != 0 && sv[1] == L':' &&
        (sv[2] == L'\\' || sv[2] == L'/')) {
        return true;
    }
    if (sv.size() >= 2 && sv[0] == L'\\' && sv[1] == L'\\') {
        return true;
    }
    if (sv.find(L'%') != std::wstring_view::npos &&
        (sv.find(L'\\') != std::wstring_view::npos || sv.find(L'/') != std::wstring_view::npos)) {
        return true;
    }
    return false;
}

[[nodiscard]] bool IsInsideWindowsAppsContainer(std::wstring_view path) noexcept {
    return ContainsIgnoreCase(path, L"\\Program Files\\WindowsApps\\") ||
           ContainsIgnoreCase(path, L"/Program Files/WindowsApps/");
}

[[nodiscard]] std::wstring ComputeEntryIdKey(const OpenWithAppEntry& entry) {
    if (entry.kind == OpenWithAppKind::UwpAumid && !entry.aumid.empty()) {
        return L"aumid:" + ToLowerWideStr(TrimWideAndQuotes(entry.aumid));
    }
    if (!entry.exe_or_internal_name.empty()) {
        if (LooksLikeLocalFilesystemPath(entry.exe_or_internal_name)) {
            const std::wstring cleaned = CleanLocalPath(entry.exe_or_internal_name);
            // Canonicalize System32\notepad.exe and Windows\notepad.exe to avoid duplicate Notepad entries
            if (EndsWithIgnoreCase(cleaned, L"\\windows\\system32\\notepad.exe") ||
                EndsWithIgnoreCase(cleaned, L"\\windows\\notepad.exe")) {
                return L"exe:notepad.exe";
            }
            return L"exe:" + ToLowerWideStr(cleaned);
        }
        return L"handler:" + ToLowerWideStr(TrimWideAndQuotes(entry.exe_or_internal_name));
    }
    if (!entry.prog_id.empty()) {
        return L"progid:" + ToLowerWideStr(TrimWideAndQuotes(entry.prog_id));
    }
    return L"ui:" + ToLowerWideStr(TrimWideAndQuotes(entry.ui_name));
}

constexpr std::wstring_view kClsidExecuteUnknown = L"{e44e9428-bdbc-4987-a099-40dc8fd255e7}";
constexpr std::wstring_view kClsidUwpAssocLaunch = L"{4ed3a719-cea8-4bd9-910d-e252f997afc2}";
constexpr std::wstring_view kClsidExecuteFolder = L"{11dbb47c-a525-400b-9e80-a54615a090c0}";
constexpr std::wstring_view kClsidCompressedFolderSearch = L"{a015411a-f97d-4ef3-8425-8a38d022aebc}";

[[nodiscard]] bool IsUnsupportedDelegateClsid(std::wstring_view del_sv) noexcept {
    del_sv = TrimWideAndQuotes(del_sv);
    return EqualsIgnoreCase(del_sv, kClsidExecuteUnknown) ||
           EqualsIgnoreCase(del_sv, kClsidUwpAssocLaunch) ||
           EqualsIgnoreCase(del_sv, kClsidExecuteFolder) ||
           EqualsIgnoreCase(del_sv, kClsidCompressedFolderSearch);
}

[[nodiscard]] bool IsExplorerBinaryPath(std::wstring_view sv) noexcept {
    sv = TrimWideAndQuotes(sv);
    return EqualsIgnoreCase(sv, L"explorer.exe") ||
           EqualsIgnoreCase(sv, L"explorer") ||
           EndsWithIgnoreCase(sv, L"\\explorer.exe") ||
           EndsWithIgnoreCase(sv, L"/explorer.exe");
}

[[nodiscard]] bool IsUnsupportedShellAssocProgId(const std::wstring& prog_id) {
    if (prog_id.empty()) {
        return false;
    }
    for (const wchar_t* sub : {L"\\Application", L"\\Shell\\open"}) {
        HKEY raw_key = nullptr;
        const std::wstring path = prog_id + sub;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, path.c_str(), 0, KEY_READ, &raw_key) == ERROR_SUCCESS &&
            raw_key != nullptr) {
            ScopedRegKey guard(raw_key);
            for (const wchar_t* val_name : {L"AppUserModelID", L"PackageId"}) {
                const std::wstring val = ReadRegStringValue(guard.key, val_name);
                if (ContainsIgnoreCase(val, L"Microsoft.ZuneMusic") ||
                    ContainsIgnoreCase(val, L"Microsoft.ZuneVideo") ||
                    EqualsIgnoreCase(TrimWideAndQuotes(val), L"Microsoft.Windows.Explorer")) {
                    return true;
                }
            }
        }
    }
    for (const wchar_t* cmd_suffix : {L"\\Shell\\open\\command", L"\\shell\\open\\command"}) {
        HKEY raw_cmd = nullptr;
        const std::wstring cmd_path = prog_id + cmd_suffix;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, cmd_path.c_str(), 0, KEY_READ, &raw_cmd) == ERROR_SUCCESS &&
            raw_cmd != nullptr) {
            ScopedRegKey guard(raw_cmd);
            const std::wstring del = ReadRegStringValue(guard.key, L"DelegateExecute");
            if (!del.empty() && IsUnsupportedDelegateClsid(del)) {
                return true;
            }
            break;
        }
    }
    return false;
}

[[nodiscard]] bool ShouldFilterOutAppEntry(const OpenWithAppEntry& entry) {
    if (entry.ui_name.empty() && entry.exe_or_internal_name.empty() && entry.aumid.empty()) {
        return true;
    }

    // 1. Filter Microsoft Store & unsupported pure-UWP / stock Explorer handlers
    for (std::wstring_view field : {
             std::wstring_view(entry.aumid),
             std::wstring_view(entry.exe_or_internal_name),
             std::wstring_view(entry.prog_id),
             std::wstring_view(entry.icon_location)}) {
        if (ContainsIgnoreCase(field, L"ms-windows-store") ||
            ContainsIgnoreCase(field, L"WinStore.App") ||
            ContainsIgnoreCase(field, L"Microsoft.WindowsStore") ||
            ContainsIgnoreCase(field, L"Microsoft.ZuneMusic") ||
            ContainsIgnoreCase(field, L"Microsoft.ZuneVideo")) {
            return true;
        }
    }
    if (entry.kind != OpenWithAppKind::ExePath &&
        !entry.prog_id.empty() &&
        IsUnsupportedShellAssocProgId(entry.prog_id)) {
        return true;
    }
    if (ContainsIgnoreCase(entry.ui_name, L"Microsoft Store") ||
        EqualsIgnoreCase(entry.ui_name, L"在 Microsoft Store 中查找应用") ||
        EqualsIgnoreCase(entry.ui_name, L"在 Microsoft Store 中尋找應用程式") ||
        EqualsIgnoreCase(entry.ui_name, L"Look for an app in the Microsoft Store")) {
        return true;
    }

    // 2. Filter OpenWith.exe / OpenAs_RunDLL / rundll32 shell openas stubs / legacy Explorer handlers
    if (ContainsIgnoreCase(entry.exe_or_internal_name, L"OpenWith.exe") ||
        ContainsIgnoreCase(entry.exe_or_internal_name, L"OpenAs_RunDLL") ||
        ContainsIgnoreCase(entry.prog_id, L"OpenWith.exe") ||
        EqualsIgnoreCase(entry.prog_id, L"Unknown") ||
        EqualsIgnoreCase(entry.aumid, L"Microsoft.Windows.Explorer") ||
        EqualsIgnoreCase(entry.prog_id, L"ArchiveFolder") ||
        EqualsIgnoreCase(entry.prog_id, L"CompressedFolder") ||
        EqualsIgnoreCase(entry.prog_id, L"CABFolder") ||
        EqualsIgnoreCase(entry.prog_id, L"SearchFolder") ||
        EqualsIgnoreCase(entry.prog_id, L"LibraryFolder")) {
        return true;
    }
    if (IsExplorerBinaryPath(entry.exe_or_internal_name) &&
        (entry.kind == OpenWithAppKind::ExePath ||
         (!EqualsIgnoreCase(entry.prog_id, L"Windows.IsoFile") &&
          !EqualsIgnoreCase(entry.prog_id, L"Windows.VhdFile")))) {
        return true;
    }
    if (EndsWithIgnoreCase(entry.exe_or_internal_name, L"\\rundll32.exe") ||
        EndsWithIgnoreCase(entry.exe_or_internal_name, L"/rundll32.exe") ||
        EqualsIgnoreCase(entry.exe_or_internal_name, L"rundll32.exe")) {
        if (entry.prog_id.empty() ||
            ContainsIgnoreCase(entry.ui_name, L"Windows Shell Common") ||
            ContainsIgnoreCase(entry.ui_name, L"Rundll32") ||
            ContainsIgnoreCase(entry.ui_name, L"Microsoft Windows")) {
            return true;
        }
    }

    // 3. Filter ExePath entries whose target binary does not exist on disk
    if (entry.kind == OpenWithAppKind::ExePath) {
        if (entry.exe_or_internal_name.empty() ||
            !RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
            return true;
        }
    } else if (entry.aumid.empty() && LooksLikeLocalFilesystemPath(entry.exe_or_internal_name)) {
        if (!RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
            return true;
        }
    }

    return false;
}

[[nodiscard]] std::optional<OpenWithAppEntry> BuildEntryFromAssocHandler(
    IAssocHandler* handler,
    bool force_recommended) {
    if (handler == nullptr) {
        return std::nullopt;
    }

    OpenWithAppEntry entry{};

    PWSTR raw_ui = nullptr;
    if (SUCCEEDED(handler->GetUIName(&raw_ui)) && raw_ui != nullptr) {
        entry.ui_name = std::wstring(TrimWideAndQuotes(raw_ui));
        ::CoTaskMemFree(raw_ui);
    }

    PWSTR raw_name = nullptr;
    if (SUCCEEDED(handler->GetName(&raw_name)) && raw_name != nullptr) {
        entry.exe_or_internal_name = std::wstring(TrimWideAndQuotes(raw_name));
        ::CoTaskMemFree(raw_name);
    }

    PWSTR raw_icon = nullptr;
    int icon_idx = 0;
    if (SUCCEEDED(handler->GetIconLocation(&raw_icon, &icon_idx)) && raw_icon != nullptr) {
        entry.icon_location = std::wstring(TrimWideAndQuotes(raw_icon));
        entry.icon_index = icon_idx;
        ::CoTaskMemFree(raw_icon);
    }

    entry.is_recommended = force_recommended || (handler->IsRecommended() == S_OK);

    Microsoft::WRL::ComPtr<IObjectWithAppUserModelID> obj_aumid;
    if (SUCCEEDED(handler->QueryInterface(__uuidof(IObjectWithAppUserModelID), &obj_aumid)) &&
        obj_aumid) {
        PWSTR raw_aumid = nullptr;
        if (SUCCEEDED(obj_aumid->GetAppID(&raw_aumid)) && raw_aumid != nullptr) {
            entry.aumid = std::wstring(TrimWideAndQuotes(raw_aumid));
            ::CoTaskMemFree(raw_aumid);
        }
    }

    Microsoft::WRL::ComPtr<IObjectWithProgID> obj_progid;
    if (SUCCEEDED(handler->QueryInterface(__uuidof(IObjectWithProgID), &obj_progid)) &&
        obj_progid) {
        PWSTR raw_progid = nullptr;
        if (SUCCEEDED(obj_progid->GetProgID(&raw_progid)) && raw_progid != nullptr) {
            entry.prog_id = std::wstring(TrimWideAndQuotes(raw_progid));
            ::CoTaskMemFree(raw_progid);
        }
    }

    if (entry.aumid.empty() &&
        entry.exe_or_internal_name.find(L'!') != std::wstring::npos &&
        !LooksLikeLocalFilesystemPath(entry.exe_or_internal_name)) {
        entry.aumid = entry.exe_or_internal_name;
    }

    const bool is_unpackaged_existing_exe =
        !entry.exe_or_internal_name.empty() &&
        entry.exe_or_internal_name.find(L'!') == std::wstring::npos &&
        LooksLikeLocalFilesystemPath(entry.exe_or_internal_name) &&
        !IsInsideWindowsAppsContainer(entry.exe_or_internal_name) &&
        EndsWithIgnoreCase(entry.exe_or_internal_name, L".exe") &&
        RegularFileExistsOnDisk(entry.exe_or_internal_name);

    if (!entry.aumid.empty() && !is_unpackaged_existing_exe) {
        entry.kind = OpenWithAppKind::UwpAumid;
    } else if (is_unpackaged_existing_exe) {
        entry.kind = OpenWithAppKind::ExePath;
        entry.exe_or_internal_name = CleanLocalPath(entry.exe_or_internal_name);
    } else if (!entry.exe_or_internal_name.empty() &&
               LooksLikeLocalFilesystemPath(entry.exe_or_internal_name) &&
               !IsInsideWindowsAppsContainer(entry.exe_or_internal_name) &&
               RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
        entry.kind = OpenWithAppKind::ExePath;
        entry.exe_or_internal_name = CleanLocalPath(entry.exe_or_internal_name);
    } else {
        entry.kind = OpenWithAppKind::AssocHandler;
    }

    if (entry.ui_name.empty() && entry.kind == OpenWithAppKind::ExePath) {
        entry.ui_name = QueryExecutableFriendlyName(entry.exe_or_internal_name);
    }

    entry.id_key = ComputeEntryIdKey(entry);
    if (ShouldFilterOutAppEntry(entry)) {
        return std::nullopt;
    }
    return entry;
}

class CandidateAppCollector {
public:
    void Add(OpenWithAppEntry candidate) {
        if (candidate.id_key.empty()) {
            candidate.id_key = ComputeEntryIdKey(candidate);
        }
        if (ShouldFilterOutAppEntry(candidate)) {
            return;
        }

        const std::wstring lower_ui = ToLowerWideStr(TrimWideAndQuotes(candidate.ui_name));
        for (auto& existing : items_) {
            const bool same_key = (existing.id_key == candidate.id_key);
            const bool same_aumid =
                !existing.aumid.empty() && !candidate.aumid.empty() &&
                EqualsIgnoreCase(existing.aumid, candidate.aumid);
            const bool same_ui =
                !lower_ui.empty() &&
                EqualsIgnoreCase(existing.ui_name, candidate.ui_name);

            if (same_key || same_aumid || same_ui) {
                if (existing.prog_id.empty() && !candidate.prog_id.empty()) {
                    existing.prog_id = candidate.prog_id;
                }
                if (existing.aumid.empty() && !candidate.aumid.empty()) {
                    existing.aumid = candidate.aumid;
                }
                if (existing.icon_location.empty() && !candidate.icon_location.empty()) {
                    existing.icon_location = candidate.icon_location;
                    existing.icon_index = candidate.icon_index;
                }
                if (candidate.is_recommended) {
                    existing.is_recommended = true;
                }
                if (candidate.is_current_default) {
                    existing.is_current_default = true;
                }
                return;
            }
        }

        items_.push_back(std::move(candidate));
    }

    [[nodiscard]] bool Empty() const noexcept { return items_.empty(); }
    [[nodiscard]] size_t Size() const noexcept { return items_.size(); }
    [[nodiscard]] std::vector<OpenWithAppEntry> TakeItems() noexcept { return std::move(items_); }

private:
    std::vector<OpenWithAppEntry> items_;
};

[[nodiscard]] OpenWithAppKind ParseRegKindString(std::wstring_view kind_str) noexcept {
    if (EqualsIgnoreCase(kind_str, L"aumid")) {
        return OpenWithAppKind::UwpAumid;
    }
    if (EqualsIgnoreCase(kind_str, L"handler")) {
        return OpenWithAppKind::AssocHandler;
    }
    return OpenWithAppKind::ExePath;
}

[[nodiscard]] const wchar_t* ToRegKindString(OpenWithAppKind kind) noexcept {
    switch (kind) {
        case OpenWithAppKind::UwpAumid:
            return L"aumid";
        case OpenWithAppKind::AssocHandler:
            return L"handler";
        case OpenWithAppKind::ExePath:
        default:
            return L"exe";
    }
}

[[nodiscard]] std::optional<OpenWithAppEntry> ReadLiteShellDefaultOverride(const std::wstring& ext) {
    if (ext.empty()) {
        return std::nullopt;
    }
    const std::wstring subkey = std::wstring(OpenWithManager::kLiteShellAssocRegBase) + L"\\" + ext;
    HKEY raw_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey.c_str(), 0, KEY_READ, &raw_key) != ERROR_SUCCESS ||
        raw_key == nullptr) {
        return std::nullopt;
    }
    ScopedRegKey guard(raw_key);

    const std::wstring target = ReadRegStringValue(guard.key, L"DefaultTarget");
    if (target.empty()) {
        return std::nullopt;
    }

    const std::wstring kind_str = ReadRegStringValue(guard.key, L"DefaultKind");
    OpenWithAppEntry entry{};
    entry.kind = ParseRegKindString(kind_str);
    entry.prog_id = ReadRegStringValue(guard.key, L"DefaultProgId");
    entry.ui_name = ReadRegStringValue(guard.key, L"DefaultUiName");
    entry.icon_location = ReadRegStringValue(guard.key, L"DefaultIconLoc");
    entry.icon_index = static_cast<int>(ReadRegDwordValue(guard.key, L"DefaultIconIndex", 0));

    if (entry.kind == OpenWithAppKind::UwpAumid) {
        entry.aumid = target;
    } else if (entry.kind == OpenWithAppKind::ExePath) {
        entry.exe_or_internal_name = CleanLocalPath(target);
        if (!RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
            return std::nullopt;
        }
        if (entry.ui_name.empty()) {
            entry.ui_name = QueryExecutableFriendlyName(entry.exe_or_internal_name);
        }
        if (entry.icon_location.empty()) {
            entry.icon_location = entry.exe_or_internal_name;
        }
    } else {
        entry.exe_or_internal_name = target;
    }

    if (entry.icon_location.empty() && !entry.prog_id.empty()) {
        entry.icon_location = QueryHkcrDefaultString(entry.prog_id + L"\\DefaultIcon");
    }

    entry.is_current_default = true;
    entry.is_recommended = true;
    entry.id_key = ComputeEntryIdKey(entry);
    if (ShouldFilterOutAppEntry(entry)) {
        return std::nullopt;
    }
    return entry;
}

[[nodiscard]] std::vector<OpenWithAppEntry> ReadLiteShellMruEntries(const std::wstring& ext) {
    std::vector<OpenWithAppEntry> out;
    if (ext.empty()) {
        return out;
    }

    const std::wstring mru_subkey =
        std::wstring(OpenWithManager::kLiteShellAssocRegBase) + L"\\" + ext + L"\\MRU";
    HKEY raw_mru = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, mru_subkey.c_str(), 0, KEY_READ, &raw_mru) != ERROR_SUCCESS ||
        raw_mru == nullptr) {
        return out;
    }
    ScopedRegKey mru_guard(raw_mru);

    for (size_t i = 0; i < kMaxMruEntries; ++i) {
        const std::wstring idx_name = std::to_wstring(i);
        HKEY raw_slot = nullptr;
        if (::RegOpenKeyExW(mru_guard.key, idx_name.c_str(), 0, KEY_READ, &raw_slot) == ERROR_SUCCESS &&
            raw_slot != nullptr) {
            ScopedRegKey slot_guard(raw_slot);
            const std::wstring kind_str = ReadRegStringValue(slot_guard.key, L"Kind");
            const std::wstring target = ReadRegStringValue(slot_guard.key, L"Target");
            const std::wstring internal_name = ReadRegStringValue(slot_guard.key, L"InternalName");
            const std::wstring aumid = ReadRegStringValue(slot_guard.key, L"Aumid");

            OpenWithAppEntry entry{};
            entry.kind = ParseRegKindString(kind_str);
            entry.ui_name = ReadRegStringValue(slot_guard.key, L"UiName");
            entry.prog_id = ReadRegStringValue(slot_guard.key, L"ProgId");
            entry.icon_location = ReadRegStringValue(slot_guard.key, L"IconLoc");
            entry.icon_index = static_cast<int>(ReadRegDwordValue(slot_guard.key, L"IconIndex", 0));
            entry.aumid = aumid;
            entry.exe_or_internal_name = !internal_name.empty() ? internal_name : target;
            if (entry.kind == OpenWithAppKind::UwpAumid && entry.aumid.empty()) {
                entry.aumid = target;
            }
            if (entry.kind == OpenWithAppKind::ExePath) {
                entry.exe_or_internal_name = CleanLocalPath(entry.exe_or_internal_name);
                if (entry.ui_name.empty() && RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
                    entry.ui_name = QueryExecutableFriendlyName(entry.exe_or_internal_name);
                }
                if (entry.icon_location.empty()) {
                    entry.icon_location = entry.exe_or_internal_name;
                }
            }
            entry.is_recommended = true;
            entry.id_key = ComputeEntryIdKey(entry);
            if (!ShouldFilterOutAppEntry(entry)) {
                out.push_back(std::move(entry));
            }
            continue;
        }

        // Also support flat REG_SZ exe path at value "0".."9"
        const std::wstring flat_val = ReadRegStringValue(mru_guard.key, idx_name.c_str());
        if (!flat_val.empty()) {
            if (auto exe_entry = OpenWithManager::CreateEntryFromExecutablePath(flat_val, nullptr, 32)) {
                out.push_back(std::move(*exe_entry));
            }
        }
    }
    return out;
}

void WriteLiteShellMruEntry(const std::wstring& ext, const OpenWithAppEntry& invoked) {
    if (ext.empty()) {
        return;
    }

    std::vector<OpenWithAppEntry> current = ReadLiteShellMruEntries(ext);

    OpenWithAppEntry head = invoked;
    if (head.id_key.empty()) {
        head.id_key = ComputeEntryIdKey(head);
    }

    std::vector<OpenWithAppEntry> updated;
    updated.reserve(kMaxMruEntries);
    updated.push_back(std::move(head));

    for (auto& existing : current) {
        if (updated.size() >= kMaxMruEntries) {
            break;
        }
        if (existing.id_key == updated.front().id_key ||
            (!existing.ui_name.empty() && EqualsIgnoreCase(existing.ui_name, updated.front().ui_name))) {
            continue;
        }
        updated.push_back(std::move(existing));
    }

    const std::wstring mru_subkey =
        std::wstring(OpenWithManager::kLiteShellAssocRegBase) + L"\\" + ext + L"\\MRU";
    HKEY raw_mru = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            mru_subkey.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_READ | KEY_WRITE,
            nullptr,
            &raw_mru,
            nullptr) != ERROR_SUCCESS ||
        raw_mru == nullptr) {
        return;
    }
    ScopedRegKey mru_guard(raw_mru);

    for (size_t i = 0; i < kMaxMruEntries; ++i) {
        const std::wstring idx_name = std::to_wstring(i);
        if (i < updated.size()) {
            HKEY raw_slot = nullptr;
            if (::RegCreateKeyExW(
                    mru_guard.key,
                    idx_name.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_WRITE,
                    nullptr,
                    &raw_slot,
                    nullptr) == ERROR_SUCCESS &&
                raw_slot != nullptr) {
                ScopedRegKey slot_guard(raw_slot);
                const auto& e = updated[i];
                const std::wstring target =
                    (e.kind == OpenWithAppKind::UwpAumid && !e.aumid.empty())
                        ? e.aumid
                        : e.exe_or_internal_name;
                WriteRegStringValue(slot_guard.key, L"Kind", ToRegKindString(e.kind));
                WriteRegStringValue(slot_guard.key, L"Target", target);
                WriteRegStringValue(slot_guard.key, L"InternalName", e.exe_or_internal_name);
                WriteRegStringValue(slot_guard.key, L"Aumid", e.aumid);
                WriteRegStringValue(slot_guard.key, L"UiName", e.ui_name);
                WriteRegStringValue(slot_guard.key, L"ProgId", e.prog_id);
                WriteRegStringValue(slot_guard.key, L"IconLoc", e.icon_location);
                WriteRegDwordValue(slot_guard.key, L"IconIndex", static_cast<DWORD>(e.icon_index));
            }
        } else {
            (void)::RegDeleteKeyW(mru_guard.key, idx_name.c_str());
        }
    }
}

void SyncWindowsExplorerOpenWithList(
    const std::wstring& ext,
    const std::wstring& exe_full_path,
    const std::wstring& ui_name) {
    if (ext.empty() || exe_full_path.empty() || !RegularFileExistsOnDisk(exe_full_path)) {
        return;
    }
    if (IsInsideWindowsAppsContainer(exe_full_path)) {
        return;
    }

    const std::wstring exe_filename = std::filesystem::path(exe_full_path).filename().wstring();
    if (exe_filename.empty() || !EndsWithIgnoreCase(exe_filename, L".exe")) {
        return;
    }

    // Ensure HKCU\Software\Classes\Applications\<exe>\shell\open\command exists for custom portable exes
    const std::wstring hkcr_app_cmd = L"Applications\\" + exe_filename + L"\\shell\\open\\command";
    if (!RegSubkeyExists(HKEY_CLASSES_ROOT, hkcr_app_cmd)) {
        const std::wstring hkcu_app_base = L"Software\\Classes\\Applications\\" + exe_filename;
        HKEY raw_app = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                hkcu_app_base.c_str(),
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_WRITE,
                nullptr,
                &raw_app,
                nullptr) == ERROR_SUCCESS &&
            raw_app != nullptr) {
            ScopedRegKey app_guard(raw_app);
            if (!ui_name.empty()) {
                WriteRegStringValue(app_guard.key, L"FriendlyAppName", ui_name);
            }
        }

        const std::wstring hkcu_cmd_subkey = hkcu_app_base + L"\\shell\\open\\command";
        HKEY raw_cmd = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                hkcu_cmd_subkey.c_str(),
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_WRITE,
                nullptr,
                &raw_cmd,
                nullptr) == ERROR_SUCCESS &&
            raw_cmd != nullptr) {
            ScopedRegKey cmd_guard(raw_cmd);
            const std::wstring cmd_val = L"\"" + exe_full_path + L"\" \"%1\"";
            WriteRegStringValue(cmd_guard.key, nullptr, cmd_val);
        }
    }

    const std::wstring owl_subkey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext + L"\\OpenWithList";
    HKEY raw_owl = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            owl_subkey.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_READ | KEY_WRITE,
            nullptr,
            &raw_owl,
            nullptr) != ERROR_SUCCESS ||
        raw_owl == nullptr) {
        return;
    }
    ScopedRegKey owl_guard(raw_owl);

    const std::wstring existing_mru = ReadRegStringValue(owl_guard.key, L"MRUList");
    std::wstring clean_mru;
    clean_mru.reserve(26);
    for (wchar_t ch : existing_mru) {
        if (ch >= L'a' && ch <= L'z' && clean_mru.find(ch) == std::wstring::npos) {
            clean_mru.push_back(ch);
        }
    }

    wchar_t chosen_slot = L'\0';
    bool used[26]{};
    for (wchar_t slot = L'a'; slot <= L'z'; ++slot) {
        const wchar_t slot_name[2]{slot, L'\0'};
        const std::wstring val = ReadRegStringValue(owl_guard.key, slot_name);
        if (!val.empty()) {
            used[slot - L'a'] = true;
            if (EqualsIgnoreCase(val, exe_filename) || EqualsIgnoreCase(val, exe_full_path)) {
                chosen_slot = slot;
            }
        }
    }

    if (chosen_slot == L'\0') {
        for (wchar_t slot = L'a'; slot <= L'z'; ++slot) {
            if (!used[slot - L'a']) {
                chosen_slot = slot;
                break;
            }
        }
        if (chosen_slot == L'\0') {
            chosen_slot = !clean_mru.empty() ? clean_mru.back() : L'z';
        }
        const wchar_t slot_name[2]{chosen_slot, L'\0'};
        WriteRegStringValue(owl_guard.key, slot_name, exe_filename);
    }

    std::wstring new_mru(1, chosen_slot);
    for (wchar_t ch : clean_mru) {
        if (ch != chosen_slot && new_mru.size() < 26) {
            new_mru.push_back(ch);
        }
    }
    WriteRegStringValue(owl_guard.key, L"MRUList", new_mru);
}

[[nodiscard]] std::vector<OpenWithAppEntry> EnumerateShellHandlers(
    const wchar_t* ext_str,
    ASSOC_FILTER filter,
    bool mark_recommended) {
    std::vector<OpenWithAppEntry> result;
    if (ext_str == nullptr || ext_str[0] == L'\0') {
        return result;
    }
    Microsoft::WRL::ComPtr<IEnumAssocHandlers> enum_handlers;
    if (FAILED(::SHAssocEnumHandlers(ext_str, filter, &enum_handlers)) || !enum_handlers) {
        return result;
    }
    Microsoft::WRL::ComPtr<IAssocHandler> handler;
    ULONG fetched = 0;
    while (enum_handlers->Next(1, &handler, &fetched) == S_OK && fetched == 1 && handler) {
        if (auto entry = BuildEntryFromAssocHandler(handler.Get(), mark_recommended)) {
            if (!mark_recommended) {
                entry->is_recommended = false;
            }
            result.push_back(std::move(*entry));
        }
        handler.Reset();
    }
    return result;
}

[[nodiscard]] std::wstring QueryAssocStringSafe(const std::wstring& ext, ASSOCSTR str_kind) {
    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        wchar_t buf[1024]{};
        DWORD cch = static_cast<DWORD>(std::size(buf));
        const HRESULT hr = ::AssocQueryStringW(
            ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
            str_kind,
            ext.c_str(),
            verb,
            buf,
            &cch);
        if (SUCCEEDED(hr) && buf[0] != L'\0') {
            return std::wstring(TrimWideAndQuotes(buf));
        }
    }
    return {};
}

[[nodiscard]] std::wstring QueryHkcrNamedStringValue(
    const std::wstring& subkey_path,
    const wchar_t* value_name) {
    HKEY raw_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, subkey_path.c_str(), 0, KEY_READ, &raw_key) != ERROR_SUCCESS ||
        raw_key == nullptr) {
        return {};
    }
    ScopedRegKey guard(raw_key);
    return ReadRegStringValue(guard.key, value_name);
}

[[nodiscard]] std::optional<OpenWithAppEntry> ResolveWindowsCurrentDefault(
    const std::wstring& ext,
    const std::vector<OpenWithAppEntry>& recommended_handlers) {
    if (ext.empty()) {
        return std::nullopt;
    }

    const std::wstring def_cmd = QueryAssocStringSafe(ext, ASSOCSTR_COMMAND);
    const std::wstring def_delegate = QueryAssocStringSafe(ext, ASSOCSTR_DELEGATEEXECUTE);
    const bool has_valid_cmd =
        !def_cmd.empty() &&
        !ContainsIgnoreCase(def_cmd, L"OpenWith.exe") &&
        !ContainsIgnoreCase(def_cmd, L"OpenAs_RunDLL");
    const bool has_valid_delegate =
        !def_delegate.empty() &&
        !IsUnsupportedDelegateClsid(def_delegate);
    if (!has_valid_cmd && !has_valid_delegate) {
        return std::nullopt;
    }

    const std::wstring def_exe = CleanLocalPath(QueryAssocStringSafe(ext, ASSOCSTR_EXECUTABLE));
    const std::wstring def_progid = QueryAssocStringSafe(ext, ASSOCSTR_PROGID);
    std::wstring def_aumid;
    if (!def_progid.empty()) {
        def_aumid = QueryHkcrNamedStringValue(def_progid + L"\\Application", L"AppUserModelID");
        if (def_aumid.empty()) {
            def_aumid = QueryHkcrNamedStringValue(def_progid + L"\\Shell\\open", L"AppUserModelID");
        }
    }

    for (const auto& cand : recommended_handlers) {
        const bool match_aumid =
            !def_aumid.empty() && !cand.aumid.empty() && EqualsIgnoreCase(cand.aumid, def_aumid);
        const bool match_progid =
            !def_progid.empty() && !cand.prog_id.empty() && EqualsIgnoreCase(cand.prog_id, def_progid);
        const bool match_exe =
            !def_exe.empty() && !cand.exe_or_internal_name.empty() &&
            EqualsIgnoreCase(CleanLocalPath(cand.exe_or_internal_name), def_exe);
        if (match_aumid || match_progid || match_exe) {
            OpenWithAppEntry copy = cand;
            copy.is_current_default = true;
            copy.is_recommended = true;
            return copy;
        }
    }

    if (!def_aumid.empty() && def_aumid.find(L'!') != std::wstring::npos) {
        OpenWithAppEntry uwp{};
        uwp.kind = OpenWithAppKind::UwpAumid;
        uwp.aumid = def_aumid;
        uwp.prog_id = def_progid;
        uwp.ui_name = QueryAssocStringSafe(ext, ASSOCSTR_FRIENDLYAPPNAME);
        uwp.icon_location = QueryAssocStringSafe(ext, ASSOCSTR_DEFAULTICON);
        uwp.is_current_default = true;
        uwp.is_recommended = true;
        uwp.id_key = ComputeEntryIdKey(uwp);
        if (!uwp.ui_name.empty() && !ShouldFilterOutAppEntry(uwp)) {
            return uwp;
        }
    }

    if (!def_exe.empty() && RegularFileExistsOnDisk(def_exe) && !IsInsideWindowsAppsContainer(def_exe)) {
        // Never synthesize a raw ExePath default entry for Windows Explorer
        if (IsExplorerBinaryPath(def_exe)) {
            return std::nullopt;
        }
        if (auto built = OpenWithManager::CreateEntryFromExecutablePath(def_exe, nullptr, 32)) {
            if (!def_progid.empty()) {
                built->prog_id = def_progid;
            }
            const std::wstring friendly = QueryAssocStringSafe(ext, ASSOCSTR_FRIENDLYAPPNAME);
            if (!friendly.empty()) {
                built->ui_name = friendly;
            }
            built->is_current_default = true;
            built->is_recommended = true;
            if (!ShouldFilterOutAppEntry(*built)) {
                return built;
            }
        }
    }

    return std::nullopt;
}

void AppendExplorerOpenWithListEntries(const std::wstring& ext, CandidateAppCollector& collector) {
    if (ext.empty()) {
        return;
    }
    const std::wstring owl_subkey =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext + L"\\OpenWithList";
    HKEY raw_owl = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, owl_subkey.c_str(), 0, KEY_READ, &raw_owl) != ERROR_SUCCESS ||
        raw_owl == nullptr) {
        return;
    }
    ScopedRegKey owl_guard(raw_owl);

    std::wstring order = ReadRegStringValue(owl_guard.key, L"MRUList");
    for (wchar_t ch = L'a'; ch <= L'z'; ++ch) {
        if (order.find(ch) == std::wstring::npos) {
            order.push_back(ch);
        }
    }

    for (wchar_t ch : order) {
        if (ch < L'a' || ch > L'z') {
            continue;
        }
        const wchar_t val_name[2]{ch, L'\0'};
        const std::wstring exe_token = ReadRegStringValue(owl_guard.key, val_name);
        if (exe_token.empty()) {
            continue;
        }
        const std::wstring resolved_exe = ResolveOpenWithListExePath(exe_token);
        if (!resolved_exe.empty()) {
            if (auto entry = OpenWithManager::CreateEntryFromExecutablePath(resolved_exe, nullptr, 32)) {
                entry->is_recommended = true;
                collector.Add(std::move(*entry));
            }
        }
    }
}

[[nodiscard]] bool IsArchiveExt(std::wstring_view ext) noexcept {
    return ext == L".7z" || ext == L".rar" || ext == L".zip" || ext == L".tar" ||
           ext == L".gz" || ext == L".tgz" || ext == L".bz2" || ext == L".tbz2" ||
           ext == L".xz" || ext == L".txz" || ext == L".zst" || ext == L".iso" ||
           ext == L".cab" || ext == L".wim";
}

void AppendArchiveManagerFallbacks(CandidateAppCollector& collector) {
    static constexpr const wchar_t* kCandidatePaths[] = {
        L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\NanaZip.exe",
        L"%ProgramFiles%\\NanaZip\\NanaZip.exe",
        L"%ProgramFiles%\\7-Zip\\7zFM.exe",
        L"%ProgramFiles(x86)%\\7-Zip\\7zFM.exe",
        L"%ProgramFiles%\\Bandizip\\Bandizip.exe",
        L"%ProgramFiles(x86)%\\Bandizip\\Bandizip.exe",
        L"%ProgramFiles%\\WinRAR\\WinRAR.exe",
        L"%ProgramFiles(x86)%\\WinRAR\\WinRAR.exe",
    };

    for (const wchar_t* raw_cand : kCandidatePaths) {
        const std::wstring expanded = CleanLocalPath(raw_cand);
        if (RegularFileExistsOnDisk(expanded)) {
            if (auto entry = OpenWithManager::CreateEntryFromExecutablePath(expanded, nullptr, 32)) {
                entry->is_recommended = true;
                collector.Add(std::move(*entry));
            }
        }
    }

    for (const wchar_t* bin_name : {L"NanaZip.exe", L"7zFM.exe", L"Bandizip.exe", L"WinRAR.exe"}) {
        const std::wstring resolved = ResolveOpenWithListExePath(bin_name);
        if (!resolved.empty()) {
            if (auto entry = OpenWithManager::CreateEntryFromExecutablePath(resolved, nullptr, 32)) {
                entry->is_recommended = true;
                collector.Add(std::move(*entry));
            }
        }
    }
}

[[nodiscard]] Result<core::CpuBitmapData> ConvertShellHBitmapToCpuPixels(
    HBITMAP hbmp,
    uint32_t target_size_px) {
    if (hbmp == nullptr) {
        return Result<core::CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Null HBITMAP");
    }

    auto fac_res = core::RenderEngine::CreateWorkerWicFactory();
    if (fac_res.IsError()) {
        return Result<core::CpuBitmapData>::Err(fac_res.Error());
    }
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory = fac_res.Value();

    auto convert_with_alpha_mode = [&](WICBitmapAlphaChannelOption alpha_opt) -> Result<core::CpuBitmapData> {
        Microsoft::WRL::ComPtr<IWICBitmap> wic_bitmap;
        HRESULT hr = factory->CreateBitmapFromHBITMAP(hbmp, nullptr, alpha_opt, &wic_bitmap);
        if (FAILED(hr) || !wic_bitmap) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"CreateBitmapFromHBITMAP failed", static_cast<int32_t>(hr));
        }

        UINT src_w = 0;
        UINT src_h = 0;
        wic_bitmap->GetSize(&src_w, &src_h);
        if (src_w == 0 || src_h == 0) {
            return Result<core::CpuBitmapData>::Err(ErrorCode::ComError, L"Zero-size HBITMAP");
        }

        const uint32_t out_w = (target_size_px > 0) ? target_size_px : src_w;
        const uint32_t out_h = (target_size_px > 0) ? target_size_px : src_h;

        Microsoft::WRL::ComPtr<IWICBitmapSource> source = wic_bitmap;
        if (out_w != src_w || out_h != src_h) {
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler) {
                if (SUCCEEDED(scaler->Initialize(
                        source.Get(), out_w, out_h, WICBitmapInterpolationModeHighQualityCubic))) {
                    source = scaler;
                }
            }
        }

        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"CreateFormatConverter failed", static_cast<int32_t>(hr));
        }

        hr = converter->Initialize(
            source.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"WICFormatConverter Initialize failed", static_cast<int32_t>(hr));
        }

        core::CpuBitmapData out{};
        out.width = out_w;
        out.height = out_h;
        out.stride = out_w * 4;
        out.pixels_pbgra.resize(static_cast<size_t>(out.stride) * out_h);

        hr = converter->CopyPixels(
            nullptr,
            out.stride,
            static_cast<UINT>(out.pixels_pbgra.size()),
            out.pixels_pbgra.data());
        if (FAILED(hr)) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"CopyPixels failed", static_cast<int32_t>(hr));
        }
        return Result<core::CpuBitmapData>::Ok(std::move(out));
    };

    auto res = convert_with_alpha_mode(WICBitmapUseAlpha);
    if (res.IsOk() && res.Value().IsValid()) {
        bool any_visible_alpha = false;
        const auto& px = res.Value().pixels_pbgra;
        for (size_t i = 3; i < px.size(); i += 4) {
            if (px[i] != 0) {
                any_visible_alpha = true;
                break;
            }
        }
        if (any_visible_alpha) {
            return res;
        }
        // Fallback for 24/32-bit GDI bitmaps whose alpha channel is uninitialized zeros
        if (auto opaque_res = convert_with_alpha_mode(WICBitmapIgnoreAlpha);
            opaque_res.IsOk() && opaque_res.Value().IsValid()) {
            return opaque_res;
        }
    }
    return res;
}

[[nodiscard]] bool SplitIconPathAndTrailingIndex(
    std::wstring_view raw_loc,
    int explicit_index,
    std::wstring& out_path,
    int& out_index) {
    std::wstring_view loc = TrimWideAndQuotes(raw_loc);
    if (loc.empty()) {
        return false;
    }

    out_index = explicit_index;
    if (explicit_index == 0) {
        const size_t comma = loc.rfind(L',');
        if (comma != std::wstring_view::npos && comma + 1 < loc.size()) {
            std::wstring_view tail = TrimWideAndQuotes(loc.substr(comma + 1));
            if (!tail.empty()) {
                size_t pos = (tail.front() == L'-' || tail.front() == L'+') ? 1 : 0;
                bool all_digits = (pos < tail.size());
                for (; pos < tail.size(); ++pos) {
                    if (tail[pos] < L'0' || tail[pos] > L'9') {
                        all_digits = false;
                        break;
                    }
                }
                if (all_digits) {
                    try {
                        out_index = std::stoi(std::wstring(tail));
                        loc = TrimWideAndQuotes(loc.substr(0, comma));
                    } catch (...) {
                    }
                }
            }
        }
    }

    out_path = CleanLocalPath(loc);
    return !out_path.empty();
}

[[nodiscard]] bool IsDirectWicImageExtension(std::wstring_view path) noexcept {
    return EndsWithIgnoreCase(path, L".png") ||
           EndsWithIgnoreCase(path, L".ico") ||
           EndsWithIgnoreCase(path, L".bmp") ||
           EndsWithIgnoreCase(path, L".jpg") ||
           EndsWithIgnoreCase(path, L".jpeg");
}

[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractFromIconLocationString(
    std::wstring_view raw_loc,
    int explicit_icon_index,
    uint32_t size_px) {
    const std::wstring expanded_loc =
        os::ProcessLauncher::ExpandEnvStrings(TrimWideAndQuotes(raw_loc));
    if (expanded_loc.empty()) {
        return std::nullopt;
    }

    if (expanded_loc.front() == L'@') {
        wchar_t resolved_buf[1024]{};
        if (SUCCEEDED(::SHLoadIndirectString(
                expanded_loc.c_str(),
                resolved_buf,
                static_cast<UINT>(std::size(resolved_buf)),
                nullptr)) &&
            resolved_buf[0] != L'\0') {
            const std::wstring resolved_path = CleanLocalPath(resolved_buf);
            if (!resolved_path.empty() && RegularFileExistsOnDisk(resolved_path)) {
                if (IsDirectWicImageExtension(resolved_path)) {
                    auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                        resolved_path, size_px, size_px);
                    if (wic_res.IsOk() && wic_res.Value().IsValid()) {
                        return std::move(wic_res.Value());
                    }
                }
                HICON hicon = nullptr;
                if (SUCCEEDED(::SHDefExtractIconW(
                        resolved_path.c_str(), 0, 0, &hicon, nullptr, size_px)) &&
                    hicon != nullptr) {
                    auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
                    ::DestroyIcon(hicon);
                    if (conv.IsOk() && conv.Value().IsValid()) {
                        return std::move(conv.Value());
                    }
                }
            }
        }

        // Handle @%SystemRoot%\system32\notepad.exe,-469 style indirect icon locations
        std::wstring stripped_path;
        int parsed_idx = explicit_icon_index;
        if (SplitIconPathAndTrailingIndex(
                std::wstring_view(expanded_loc).substr(1),
                explicit_icon_index,
                stripped_path,
                parsed_idx) &&
            RegularFileExistsOnDisk(stripped_path)) {
            HICON hicon = nullptr;
            if (SUCCEEDED(::SHDefExtractIconW(
                    stripped_path.c_str(), parsed_idx, 0, &hicon, nullptr, size_px)) &&
                hicon != nullptr) {
                auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
                ::DestroyIcon(hicon);
                if (conv.IsOk() && conv.Value().IsValid()) {
                    return std::move(conv.Value());
                }
            }
        }
        return std::nullopt;
    }

    std::wstring clean_path;
    int idx = explicit_icon_index;
    if (!SplitIconPathAndTrailingIndex(expanded_loc, explicit_icon_index, clean_path, idx)) {
        return std::nullopt;
    }

    if (idx == 0 && IsDirectWicImageExtension(clean_path) && RegularFileExistsOnDisk(clean_path)) {
        auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
            clean_path, size_px, size_px);
        if (wic_res.IsOk() && wic_res.Value().IsValid()) {
            return std::move(wic_res.Value());
        }
    }

    HICON hicon = nullptr;
    if (SUCCEEDED(::SHDefExtractIconW(clean_path.c_str(), idx, 0, &hicon, nullptr, size_px)) &&
        hicon != nullptr) {
        auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
        ::DestroyIcon(hicon);
        if (conv.IsOk() && conv.Value().IsValid()) {
            return std::move(conv.Value());
        }
    }

    return std::nullopt;
}

[[nodiscard]] bool TryInvokeViaAssocHandlerOnSta(
    const std::wstring& clean_file,
    const std::wstring& ext,
    const OpenWithAppEntry& target_entry) {
    Microsoft::WRL::ComPtr<IShellItem> shell_item;
    if (FAILED(::SHCreateItemFromParsingName(clean_file.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) ||
        !shell_item) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDataObject> data_obj;
    if (FAILED(shell_item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) ||
        !data_obj) {
        return false;
    }

    const wchar_t* query_ext = !ext.empty() ? ext.c_str() : L".txt";
    for (ASSOC_FILTER filter : {ASSOC_FILTER_RECOMMENDED, ASSOC_FILTER_NONE}) {
        Microsoft::WRL::ComPtr<IEnumAssocHandlers> enum_handlers;
        if (FAILED(::SHAssocEnumHandlers(query_ext, filter, &enum_handlers)) || !enum_handlers) {
            continue;
        }
        Microsoft::WRL::ComPtr<IAssocHandler> cand;
        ULONG fetched = 0;
        while (enum_handlers->Next(1, &cand, &fetched) == S_OK && fetched == 1 && cand) {
            std::wstring cand_aumid;
            Microsoft::WRL::ComPtr<IObjectWithAppUserModelID> obj_aumid;
            if (SUCCEEDED(cand->QueryInterface(__uuidof(IObjectWithAppUserModelID), &obj_aumid)) &&
                obj_aumid) {
                PWSTR p = nullptr;
                if (SUCCEEDED(obj_aumid->GetAppID(&p)) && p != nullptr) {
                    cand_aumid = std::wstring(TrimWideAndQuotes(p));
                    ::CoTaskMemFree(p);
                }
            }

            std::wstring cand_internal;
            {
                PWSTR p = nullptr;
                if (SUCCEEDED(cand->GetName(&p)) && p != nullptr) {
                    cand_internal = std::wstring(TrimWideAndQuotes(p));
                    ::CoTaskMemFree(p);
                }
            }

            std::wstring cand_progid;
            Microsoft::WRL::ComPtr<IObjectWithProgID> obj_progid;
            if (SUCCEEDED(cand->QueryInterface(__uuidof(IObjectWithProgID), &obj_progid)) &&
                obj_progid) {
                PWSTR p = nullptr;
                if (SUCCEEDED(obj_progid->GetProgID(&p)) && p != nullptr) {
                    cand_progid = std::wstring(TrimWideAndQuotes(p));
                    ::CoTaskMemFree(p);
                }
            }

            std::wstring cand_ui;
            {
                PWSTR p = nullptr;
                if (SUCCEEDED(cand->GetUIName(&p)) && p != nullptr) {
                    cand_ui = std::wstring(TrimWideAndQuotes(p));
                    ::CoTaskMemFree(p);
                }
            }

            const bool matched_aumid =
                !target_entry.aumid.empty() && !cand_aumid.empty() &&
                EqualsIgnoreCase(cand_aumid, target_entry.aumid);
            const bool matched_internal =
                !target_entry.exe_or_internal_name.empty() && !cand_internal.empty() &&
                EqualsIgnoreCase(cand_internal, target_entry.exe_or_internal_name);
            const bool matched_progid =
                !target_entry.prog_id.empty() && !cand_progid.empty() &&
                EqualsIgnoreCase(cand_progid, target_entry.prog_id);
            const bool matched_ui =
                target_entry.aumid.empty() && target_entry.exe_or_internal_name.empty() &&
                !target_entry.ui_name.empty() && EqualsIgnoreCase(cand_ui, target_entry.ui_name);

            if (matched_aumid || matched_internal || matched_progid || matched_ui) {
                if (SUCCEEDED(cand->Invoke(data_obj.Get()))) {
                    return true;
                }
            }
            cand.Reset();
        }
    }
    return false;
}

[[nodiscard]] bool TryLaunchViaProgIdClass(
    const std::wstring& clean_file,
    const std::wstring& prog_id) noexcept {
    if (clean_file.empty() || prog_id.empty()) {
        return false;
    }

    const std::wstring work_dir =
        os::ProcessLauncher::ResolveWorkingDirectory(clean_file, {});
    const bool attach_folder_site = launch_bridge::IsMediaNeighboringPath(clean_file);
    bool bridge_was_available = false;
    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        uint32_t bridge_pid = 0;
        const auto bridge_status = launch_bridge::TryShellExecuteViaMediumBridge(
            verb,
            clean_file.c_str(),
            nullptr,
            work_dir.empty() ? nullptr : work_dir.c_str(),
            prog_id.c_str(),
            SEE_MASK_CLASSNAME | SEE_MASK_NOCLOSEPROCESS |
                SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC,
            SW_SHOWNORMAL,
            attach_folder_site,
            0,
            true,
            bridge_ok,
            bridge_err,
            bridge_pid);
        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            bridge_was_available = true;
            if (bridge_ok) {
                return true;
            }
        } else {
            break;
        }
    }
    if (bridge_was_available) {
        return false;
    }

    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_CLASSNAME | SEE_MASK_NOCLOSEPROCESS |
                    SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI |
                    SEE_MASK_NOASYNC;
        sei.lpVerb = verb;
        sei.lpClass = prog_id.c_str();
        sei.lpFile = clean_file.c_str();
        sei.lpDirectory = work_dir.empty() ? nullptr : work_dir.c_str();
        sei.nShow = SW_SHOWNORMAL;
        if (::ShellExecuteExW(&sei)) {
            if (sei.hProcess != nullptr) {
                ::CloseHandle(sei.hProcess);
            }
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool TryLaunchWin32ExeWithDocument(
    const std::wstring& exe_path,
    const std::wstring& clean_file) noexcept {
    if (exe_path.empty() || clean_file.empty()) {
        return false;
    }
    const std::wstring expanded_exe = CleanLocalPath(exe_path);
    if (!RegularFileExistsOnDisk(expanded_exe)) {
        return false;
    }

    const std::wstring quoted_doc = L"\"" + clean_file + L"\"";
    const std::wstring work_dir = os::ProcessLauncher::ResolveWorkingDirectory(clean_file, {});

    {
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        uint32_t bridge_pid = 0;
        const auto bridge_status = launch_bridge::TryShellExecuteViaMediumBridge(
            nullptr,
            expanded_exe.c_str(),
            quoted_doc.c_str(),
            work_dir.empty() ? nullptr : work_dir.c_str(),
            nullptr,
            SEE_MASK_NOCLOSEPROCESS | SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI,
            SW_SHOWNORMAL,
            false,
            0,
            true,
            bridge_ok,
            bridge_err,
            bridge_pid);
        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            return bridge_ok;
        }
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = nullptr;
    sei.lpVerb = nullptr;
    sei.lpFile = expanded_exe.c_str();
    sei.lpParameters = quoted_doc.c_str();
    sei.lpDirectory = work_dir.empty() ? nullptr : work_dir.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (!::ShellExecuteExW(&sei)) {
        return false;
    }
    if (sei.hProcess != nullptr) {
        ::CloseHandle(sei.hProcess);
    }
    return true;
}

[[nodiscard]] std::wstring SanitizeProgIdSuffix(std::wstring_view ext_with_dot) {
    std::wstring out;
    for (wchar_t ch : ext_with_dot) {
        if (ch == L'.') {
            continue;
        }
        if ((ch >= L'a' && ch <= L'z') ||
            (ch >= L'0' && ch <= L'9') ||
            ch == L'_' || ch == L'-') {
            out.push_back(ch);
        }
    }
    return out.empty() ? L"file" : out;
}

[[nodiscard]] std::wstring PersistUserAssociationInRegistry(
    const std::wstring& ext,
    const OpenWithAppEntry& entry) {
    if (ext.empty()) {
        return entry.prog_id;
    }

    std::wstring bound_prog_id;
    const bool has_valid_existing_progid =
        !entry.prog_id.empty() &&
        !EqualsIgnoreCase(entry.prog_id, L"Unknown") &&
        !ContainsIgnoreCase(entry.prog_id, L"OpenWith.exe") &&
        RegSubkeyExists(HKEY_CLASSES_ROOT, entry.prog_id);

    const bool existing_progid_has_icon =
        has_valid_existing_progid &&
        RegSubkeyExists(HKEY_CLASSES_ROOT, entry.prog_id + L"\\DefaultIcon");

    if (has_valid_existing_progid &&
        (existing_progid_has_icon || entry.kind != OpenWithAppKind::ExePath)) {
        bound_prog_id = entry.prog_id;
    } else if (entry.kind == OpenWithAppKind::ExePath &&
               !entry.exe_or_internal_name.empty() &&
               RegularFileExistsOnDisk(entry.exe_or_internal_name)) {
        const std::wstring clean_exe = CleanLocalPath(entry.exe_or_internal_name);
        bound_prog_id = L"LiteShell.Assoc." + SanitizeProgIdSuffix(ext);

        const std::wstring prog_base = L"Software\\Classes\\" + bound_prog_id;
        {
            HKEY raw_prog = nullptr;
            if (::RegCreateKeyExW(
                    HKEY_CURRENT_USER,
                    prog_base.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_WRITE,
                    nullptr,
                    &raw_prog,
                    nullptr) == ERROR_SUCCESS &&
                raw_prog != nullptr) {
                ScopedRegKey prog_guard(raw_prog);
                const std::wstring friendly =
                    !entry.ui_name.empty() ? entry.ui_name : (ext.substr(1) + L" File");
                WriteRegStringValue(prog_guard.key, nullptr, friendly);
            }
        }
        {
            const std::wstring icon_sub = prog_base + L"\\DefaultIcon";
            HKEY raw_icon = nullptr;
            if (::RegCreateKeyExW(
                    HKEY_CURRENT_USER,
                    icon_sub.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_WRITE,
                    nullptr,
                    &raw_icon,
                    nullptr) == ERROR_SUCCESS &&
                raw_icon != nullptr) {
                ScopedRegKey icon_guard(raw_icon);
                const std::wstring icon_val = L"\"" + clean_exe + L"\",0";
                WriteRegStringValue(icon_guard.key, nullptr, icon_val);
            }
        }
        {
            const std::wstring cmd_sub = prog_base + L"\\shell\\open\\command";
            HKEY raw_cmd = nullptr;
            if (::RegCreateKeyExW(
                    HKEY_CURRENT_USER,
                    cmd_sub.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_WRITE,
                    nullptr,
                    &raw_cmd,
                    nullptr) == ERROR_SUCCESS &&
                raw_cmd != nullptr) {
                ScopedRegKey cmd_guard(raw_cmd);
                const std::wstring cmd_val = L"\"" + clean_exe + L"\" \"%1\"";
                WriteRegStringValue(cmd_guard.key, nullptr, cmd_val);
            }
        }
    }

    if (!bound_prog_id.empty()) {
        const std::wstring ext_class_sub = L"Software\\Classes\\" + ext;
        HKEY raw_ext_cls = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                ext_class_sub.c_str(),
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_WRITE,
                nullptr,
                &raw_ext_cls,
                nullptr) == ERROR_SUCCESS &&
            raw_ext_cls != nullptr) {
            ScopedRegKey ext_guard(raw_ext_cls);
            WriteRegStringValue(ext_guard.key, nullptr, bound_prog_id);
        }

        const std::wstring ow_progids_sub = ext_class_sub + L"\\OpenWithProgids";
        HKEY raw_owp = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                ow_progids_sub.c_str(),
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_WRITE,
                nullptr,
                &raw_owp,
                nullptr) == ERROR_SUCCESS &&
            raw_owp != nullptr) {
            ScopedRegKey owp_guard(raw_owp);
            WriteRegStringValue(owp_guard.key, bound_prog_id.c_str(), L"");
        }
    }

    const std::wstring ls_sub = std::wstring(OpenWithManager::kLiteShellAssocRegBase) + L"\\" + ext;
    HKEY raw_ls = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            ls_sub.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_WRITE,
            nullptr,
            &raw_ls,
            nullptr) == ERROR_SUCCESS &&
        raw_ls != nullptr) {
        ScopedRegKey ls_guard(raw_ls);
        const std::wstring default_target =
            (entry.kind == OpenWithAppKind::UwpAumid && !entry.aumid.empty())
                ? entry.aumid
                : (!entry.exe_or_internal_name.empty() ? entry.exe_or_internal_name : bound_prog_id);
        const std::wstring effective_prog_id =
            !bound_prog_id.empty() ? bound_prog_id : entry.prog_id;
        const std::wstring effective_icon_loc =
            !entry.icon_location.empty()
                ? entry.icon_location
                : (entry.kind == OpenWithAppKind::ExePath ? entry.exe_or_internal_name : std::wstring{});

        WriteRegStringValue(ls_guard.key, L"DefaultKind", ToRegKindString(entry.kind));
        WriteRegStringValue(ls_guard.key, L"DefaultTarget", default_target);
        WriteRegStringValue(ls_guard.key, L"DefaultProgId", effective_prog_id);
        WriteRegStringValue(ls_guard.key, L"DefaultUiName", entry.ui_name);
        WriteRegStringValue(ls_guard.key, L"DefaultIconLoc", effective_icon_loc);
        WriteRegDwordValue(ls_guard.key, L"DefaultIconIndex", static_cast<DWORD>(entry.icon_index));
    }

    return bound_prog_id;
}

void AcknowledgeApplicationAssociationToasts(
    const std::wstring& ext,
    std::wstring_view selected_prog_id) noexcept {
    try {
        if (ext.empty() || ext.front() != L'.') {
            return;
        }

        HKEY raw_toasts = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\ApplicationAssociationToasts",
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_QUERY_VALUE | KEY_SET_VALUE,
                nullptr,
                &raw_toasts,
                nullptr) != ERROR_SUCCESS ||
            raw_toasts == nullptr) {
            return;
        }
        ScopedRegKey toasts_guard(raw_toasts);

        auto ensure_toast_ack = [&](std::wstring_view raw_pid) noexcept {
            const std::wstring_view pid = TrimWideAndQuotes(raw_pid);
            if (pid.empty() || pid.size() > 255 ||
                pid.find_first_of(L"\\/") != std::wstring_view::npos ||
                EqualsIgnoreCase(pid, L"Unknown") ||
                ContainsIgnoreCase(pid, L"OpenWith.exe")) {
                return;
            }
            const std::wstring toast_name = std::wstring(pid) + L"_" + ext;
            if (::RegQueryValueExW(
                    toasts_guard.key,
                    toast_name.c_str(),
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr) != ERROR_SUCCESS) {
                WriteRegDwordValue(toasts_guard.key, toast_name.c_str(), 0);
            }
        };

        const std::wstring owp_subkey = ext + L"\\OpenWithProgids";
        HKEY raw_owp = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, owp_subkey.c_str(), 0, KEY_QUERY_VALUE, &raw_owp) == ERROR_SUCCESS &&
            raw_owp != nullptr) {
            ScopedRegKey owp_guard(raw_owp);
            for (DWORD idx = 0; idx < 256; ++idx) {
                wchar_t val_name[260]{};
                DWORD name_cch = static_cast<DWORD>(std::size(val_name));
                const LSTATUS st = ::RegEnumValueW(
                    owp_guard.key,
                    idx,
                    val_name,
                    &name_cch,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr);
                if (st == ERROR_NO_MORE_ITEMS) {
                    break;
                }
                if (st != ERROR_SUCCESS || name_cch == 0) {
                    continue;
                }
                const std::wstring cand(TrimWideAndQuotes(std::wstring_view(val_name, name_cch)));
                if (!cand.empty() && RegSubkeyExists(HKEY_CLASSES_ROOT, cand)) {
                    ensure_toast_ack(cand);
                }
            }
        }

        const std::wstring def_pid = QueryAssocStringSafe(ext, ASSOCSTR_PROGID);
        if (!def_pid.empty() && RegSubkeyExists(HKEY_CLASSES_ROOT, def_pid)) {
            ensure_toast_ack(def_pid);
        }

        const std::wstring sel_pid(TrimWideAndQuotes(selected_prog_id));
        if (!sel_pid.empty() && RegSubkeyExists(HKEY_CLASSES_ROOT, sel_pid)) {
            ensure_toast_ack(sel_pid);
        }
    } catch (...) {
    }
}

} // namespace

std::wstring OpenWithManager::ExtractLowerExtension(std::wstring_view file_path) {
    std::wstring_view p = TrimWideAndQuotes(file_path);
    if (StartsWithIgnoreCase(p, L"\\\\?\\UNC\\")) {
        p.remove_prefix(7);
    } else if (StartsWithIgnoreCase(p, L"\\\\?\\") || StartsWithIgnoreCase(p, L"\\\\.\\")) {
        p.remove_prefix(4);
    }
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) {
        p.remove_suffix(1);
    }
    const size_t sep = p.find_last_of(L"\\/:");
    const std::wstring_view filename =
        (sep == std::wstring_view::npos) ? p : p.substr(sep + 1);
    const size_t dot = filename.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= filename.size()) {
        return {};
    }
    return SanitizeLowerExtension(filename.substr(dot));
}

std::vector<OpenWithAppEntry> OpenWithManager::EnumerateAppsForFile(
    const std::wstring& file_path,
    core::RenderEngine* render_engine,
    uint32_t icon_size_px) {
    ScopedComApartment com_guard;

    const std::wstring clean_file = os::FileSystemUtils::StripExtendedLengthPrefix(
        TrimWideAndQuotes(file_path));
    const std::wstring ext = ExtractLowerExtension(clean_file);

    CandidateAppCollector collector;

    if (!ext.empty()) {
        auto rec_handlers = EnumerateShellHandlers(ext.c_str(), ASSOC_FILTER_RECOMMENDED, true);

        // 1. Current default handler (LiteShell override first, then Windows association)
        if (auto ls_default = ReadLiteShellDefaultOverride(ext)) {
            collector.Add(std::move(*ls_default));
        } else if (auto win_default = ResolveWindowsCurrentDefault(ext, rec_handlers)) {
            collector.Add(std::move(*win_default));
        }

        // 2. LiteShell remembered MRU entries
        for (auto& mru_item : ReadLiteShellMruEntries(ext)) {
            mru_item.is_recommended = true;
            collector.Add(std::move(mru_item));
        }

        // 3. SHAssocEnumHandlers(ASSOC_FILTER_RECOMMENDED)
        for (auto& rec_item : rec_handlers) {
            rec_item.is_recommended = true;
            collector.Add(std::move(rec_item));
        }

        // 4. HKCU Explorer FileExts\<ext>\OpenWithList
        AppendExplorerOpenWithListEntries(ext, collector);

        // Archive manager fallback for archive extensions (.7z, .rar, .zip, etc.)
        if (IsArchiveExt(ext)) {
            AppendArchiveManagerFallbacks(collector);
        }

        // 5. SHAssocEnumHandlers(ASSOC_FILTER_NONE)
        for (auto& other_item : EnumerateShellHandlers(ext.c_str(), ASSOC_FILTER_NONE, false)) {
            other_item.is_recommended = false;
            collector.Add(std::move(other_item));
        }
    }

    // 6. Fallback for extensionless files (e.g. LICENSE) or when zero apps were found so far
    if (ext.empty() || (collector.Empty() && ext != L".txt")) {
        const bool rec_for_txt = ext.empty();
        for (auto& txt_rec : EnumerateShellHandlers(L".txt", ASSOC_FILTER_RECOMMENDED, rec_for_txt)) {
            txt_rec.is_recommended = rec_for_txt;
            collector.Add(std::move(txt_rec));
        }
        for (auto& txt_other : EnumerateShellHandlers(L".txt", ASSOC_FILTER_NONE, false)) {
            txt_other.is_recommended = false;
            collector.Add(std::move(txt_other));
        }
    }

    std::vector<OpenWithAppEntry> items = collector.TakeItems();
    if (render_engine != nullptr && render_engine->IsInitialized()) {
        for (auto& entry : items) {
            entry.bitmap_icon = ExtractAppBitmapIcon(render_engine, entry, icon_size_px);
        }
    }
    return items;
}

std::vector<OpenWithAppEntry> OpenWithManager::EnumerateSubmenuAppsForFile(
    const std::wstring& file_path,
    core::RenderEngine* render_engine,
    size_t max_count,
    uint32_t icon_size_px) {
    if (max_count == 0) {
        return {};
    }

    ScopedComApartment com_guard;

    const std::wstring clean_file = os::FileSystemUtils::StripExtendedLengthPrefix(
        TrimWideAndQuotes(file_path));
    const std::wstring ext = ExtractLowerExtension(clean_file);

    CandidateAppCollector collector;

    if (!ext.empty()) {
        auto rec_handlers = EnumerateShellHandlers(ext.c_str(), ASSOC_FILTER_RECOMMENDED, true);

        if (auto ls_default = ReadLiteShellDefaultOverride(ext)) {
            collector.Add(std::move(*ls_default));
        } else if (auto win_default = ResolveWindowsCurrentDefault(ext, rec_handlers)) {
            collector.Add(std::move(*win_default));
        }

        for (auto& mru_item : ReadLiteShellMruEntries(ext)) {
            mru_item.is_recommended = true;
            collector.Add(std::move(mru_item));
        }

        for (auto& rec_item : rec_handlers) {
            rec_item.is_recommended = true;
            collector.Add(std::move(rec_item));
        }

        AppendExplorerOpenWithListEntries(ext, collector);

        if (IsArchiveExt(ext)) {
            AppendArchiveManagerFallbacks(collector);
        }
    } else {
        for (auto& txt_rec : EnumerateShellHandlers(L".txt", ASSOC_FILTER_RECOMMENDED, true)) {
            txt_rec.is_recommended = true;
            collector.Add(std::move(txt_rec));
        }
    }

    std::vector<OpenWithAppEntry> items = collector.TakeItems();
    if (items.size() > max_count) {
        items.resize(max_count);
    }

    if (render_engine != nullptr && render_engine->IsInitialized()) {
        for (auto& entry : items) {
            entry.bitmap_icon = ExtractAppBitmapIcon(render_engine, entry, icon_size_px);
        }
    }
    return items;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> OpenWithManager::ResolveDefaultAppBitmapIcon(
    const std::wstring& file_path,
    core::RenderEngine* render_engine,
    uint32_t icon_size_px) {
    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return {};
    }

    const std::wstring clean_file = os::FileSystemUtils::StripExtendedLengthPrefix(
        TrimWideAndQuotes(file_path));
    const std::wstring ext = ExtractLowerExtension(clean_file);
    if (ext.empty()) {
        return {};
    }

    ScopedComApartment com_guard;

    if (auto ls_default = ReadLiteShellDefaultOverride(ext)) {
        return ExtractAppBitmapIcon(render_engine, *ls_default, icon_size_px);
    }

    static const std::vector<OpenWithAppEntry> kEmptyHandlers;
    if (auto win_default = ResolveWindowsCurrentDefault(ext, kEmptyHandlers)) {
        return ExtractAppBitmapIcon(render_engine, *win_default, icon_size_px);
    }

    auto rec_handlers = EnumerateShellHandlers(ext.c_str(), ASSOC_FILTER_RECOMMENDED, true);
    if (auto win_default = ResolveWindowsCurrentDefault(ext, rec_handlers)) {
        return ExtractAppBitmapIcon(render_engine, *win_default, icon_size_px);
    }

    return {};
}

std::optional<OpenWithAppEntry> OpenWithManager::CreateEntryFromExecutablePath(
    const std::wstring& exe_path,
    core::RenderEngine* render_engine,
    uint32_t icon_size_px) {
    const std::wstring clean_path = CleanLocalPath(exe_path);
    if (clean_path.empty() || !RegularFileExistsOnDisk(clean_path)) {
        return std::nullopt;
    }

    OpenWithAppEntry entry{};
    entry.kind = OpenWithAppKind::ExePath;
    entry.exe_or_internal_name = clean_path;
    entry.ui_name = QueryExecutableFriendlyName(clean_path);
    entry.icon_location = clean_path;
    entry.icon_index = 0;
    entry.is_recommended = true;
    entry.id_key = ComputeEntryIdKey(entry);

    if (render_engine != nullptr && render_engine->IsInitialized()) {
        entry.bitmap_icon = ExtractAppBitmapIcon(render_engine, entry, icon_size_px);
    }
    return entry;
}

namespace {

Result<core::CpuBitmapData> ExtractAppCpuPixelsUncached(
    const OpenWithAppEntry& entry,
    uint32_t clamped_px) {
    ScopedComApartment com_guard;

    // 1. Packaged UWP / MSIX App via shell:AppsFolder\<AUMID>
    if (!entry.aumid.empty()) {
        std::wstring parsing_name = std::wstring(TrimWideAndQuotes(entry.aumid));
        if (!StartsWithIgnoreCase(parsing_name, L"shell:AppsFolder\\")) {
            parsing_name = L"shell:AppsFolder\\" + parsing_name;
        }
        const std::wstring unplated_png =
            IconExtractionPipeline::ResolveUnplatedUwpLogoPath(parsing_name, clamped_px);
        if (!unplated_png.empty()) {
            auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                unplated_png, clamped_px, clamped_px);
            if (wic_res.IsOk() && wic_res.Value().IsValid()) {
                return wic_res;
            }
        }
        Microsoft::WRL::ComPtr<IShellItemImageFactory> image_factory;
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                parsing_name.c_str(), nullptr, IID_PPV_ARGS(&image_factory))) &&
            image_factory) {
            const SIZE sz{static_cast<LONG>(clamped_px), static_cast<LONG>(clamped_px)};
            HBITMAP hbmp = nullptr;
            HRESULT hr = image_factory->GetImage(sz, SIIGBF_BIGGERSIZEOK, &hbmp);
            if (FAILED(hr) || hbmp == nullptr) {
                if (hbmp != nullptr) {
                    ::DeleteObject(hbmp);
                    hbmp = nullptr;
                }
                hr = image_factory->GetImage(sz, SIIGBF_BIGGERSIZEOK | SIIGBF_ICONONLY, &hbmp);
            }
            if (SUCCEEDED(hr) && hbmp != nullptr) {
                auto bmp_res = ConvertShellHBitmapToCpuPixels(hbmp, clamped_px);
                ::DeleteObject(hbmp);
                if (bmp_res.IsOk() && bmp_res.Value().IsValid()) {
                    return bmp_res;
                }
            } else if (hbmp != nullptr) {
                ::DeleteObject(hbmp);
            }
        }
    }

    // 2. Explicit icon_location (@{Package?...}, @path,-id, or path,index)
    if (!entry.icon_location.empty()) {
        if (auto loc_bmp = TryExtractFromIconLocationString(
                entry.icon_location, entry.icon_index, clamped_px)) {
            return Result<core::CpuBitmapData>::Ok(std::move(*loc_bmp));
        }
    }

    // 3. Fallback on exe_or_internal_name if it resolves to an existing file on disk
    if (!entry.exe_or_internal_name.empty() &&
        LooksLikeLocalFilesystemPath(entry.exe_or_internal_name)) {
        const std::wstring clean_exe = CleanLocalPath(entry.exe_or_internal_name);
        if (RegularFileExistsOnDisk(clean_exe)) {
            Microsoft::WRL::ComPtr<IShellItemImageFactory> image_factory;
            if (SUCCEEDED(::SHCreateItemFromParsingName(
                    clean_exe.c_str(), nullptr, IID_PPV_ARGS(&image_factory))) &&
                image_factory) {
                const SIZE sz{static_cast<LONG>(clamped_px), static_cast<LONG>(clamped_px)};
                HBITMAP hbmp = nullptr;
                if (SUCCEEDED(image_factory->GetImage(
                        sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hbmp)) &&
                    hbmp != nullptr) {
                    auto bmp_res = ConvertShellHBitmapToCpuPixels(hbmp, clamped_px);
                    ::DeleteObject(hbmp);
                    if (bmp_res.IsOk() && bmp_res.Value().IsValid()) {
                        return bmp_res;
                    }
                }
            }

            HICON hicon = nullptr;
            if (SUCCEEDED(::SHDefExtractIconW(
                    clean_exe.c_str(), 0, 0, &hicon, nullptr, clamped_px)) &&
                hicon != nullptr) {
                auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, clamped_px);
                ::DestroyIcon(hicon);
                if (conv.IsOk() && conv.Value().IsValid()) {
                    return conv;
                }
            }

            SHFILEINFOW sfi{};
            if (::SHGetFileInfoW(
                    clean_exe.c_str(),
                    FILE_ATTRIBUTE_NORMAL,
                    &sfi,
                    sizeof(sfi),
                    SHGFI_SYSICONINDEX) != 0) {
                auto conv = IconExtractionPipeline::ExtractSystemImageListIconPixels(
                    sfi.iIcon, clamped_px);
                if (conv.IsOk() && conv.Value().IsValid()) {
                    return conv;
                }
            }
        }
    }

    // 4. ProgId DefaultIcon fallback
    if (!entry.prog_id.empty()) {
        const std::wstring prog_icon = QueryHkcrDefaultString(entry.prog_id + L"\\DefaultIcon");
        if (!prog_icon.empty()) {
            if (auto prog_bmp = TryExtractFromIconLocationString(prog_icon, 0, clamped_px)) {
                return Result<core::CpuBitmapData>::Ok(std::move(*prog_bmp));
            }
        }
    }

    return Result<core::CpuBitmapData>::Err(ErrorCode::NotFound, L"Failed to extract app icon");
}

} // namespace

Result<core::CpuBitmapData> OpenWithManager::ExtractAppCpuPixels(
    const OpenWithAppEntry& entry,
    uint32_t size_px) {
    const uint32_t clamped_px = (std::clamp)(size_px, 16u, 256u);
    std::wstring cache_key;
    if (!entry.id_key.empty()) {
        cache_key = entry.id_key;
    } else if (!entry.aumid.empty()) {
        cache_key = L"aumid:" + entry.aumid;
    } else if (!entry.icon_location.empty()) {
        cache_key = L"ico:" + entry.icon_location + L"#" + std::to_wstring(entry.icon_index);
    } else if (!entry.exe_or_internal_name.empty()) {
        cache_key = L"exe:" + entry.exe_or_internal_name;
    } else if (!entry.prog_id.empty()) {
        cache_key = L"prog:" + entry.prog_id;
    }
    if (!cache_key.empty()) {
        cache_key += L"@" + std::to_wstring(clamped_px);
        if (!entry.aumid.empty()) {
            cache_key += IconExtractionPipeline::PreferLightUwpLogos() ? L":L" : L":D";
        }
    }

    static std::mutex s_app_icon_cache_mtx;
    static std::unordered_map<std::wstring, std::optional<core::CpuBitmapData>> s_app_icon_cache;
    if (!cache_key.empty()) {
        std::lock_guard lock(s_app_icon_cache_mtx);
        if (const auto it = s_app_icon_cache.find(cache_key); it != s_app_icon_cache.end()) {
            if (it->second.has_value() && it->second->IsValid()) {
                return Result<core::CpuBitmapData>::Ok(*it->second);
            }
            return Result<core::CpuBitmapData>::Err(ErrorCode::NotFound, L"Cached app icon miss");
        }
    }

    auto res = ExtractAppCpuPixelsUncached(entry, clamped_px);
    if (!cache_key.empty()) {
        std::lock_guard lock(s_app_icon_cache_mtx);
        if (s_app_icon_cache.size() >= 64) {
            s_app_icon_cache.clear();
        }
        if (res.IsOk() && res.Value().IsValid()) {
            s_app_icon_cache.emplace(cache_key, res.Value());
        } else {
            s_app_icon_cache.emplace(cache_key, std::nullopt);
        }
    }
    return res;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> OpenWithManager::ExtractAppBitmapIcon(
    core::RenderEngine* render_engine,
    const OpenWithAppEntry& entry,
    uint32_t size_px) {
    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return nullptr;
    }
    auto cpu_res = ExtractAppCpuPixels(entry, size_px);
    if (cpu_res.IsError() || !cpu_res.Value().IsValid()) {
        return nullptr;
    }
    const auto& cpu = cpu_res.Value();
    auto bmp_res = render_engine->CreateBitmapFromMemory(
        cpu.width,
        cpu.height,
        cpu.stride,
        cpu.PixelData());
    if (bmp_res.IsError() || !bmp_res.Value()) {
        return nullptr;
    }
    return bmp_res.Value();
}

std::optional<core::CpuBitmapData> OpenWithManager::TryExtractOverrideTypeIconPixels(
    std::wstring_view ext_with_dot,
    uint32_t size_px) {
    const std::wstring ext = SanitizeLowerExtension(ext_with_dot);
    if (ext.empty()) {
        return std::nullopt;
    }

    auto override_entry = ReadLiteShellDefaultOverride(ext);
    if (!override_entry.has_value()) {
        return std::nullopt;
    }

    auto cpu_res = ExtractAppCpuPixels(*override_entry, size_px);
    if (cpu_res.IsError() || !cpu_res.Value().IsValid()) {
        return std::nullopt;
    }
    return std::move(cpu_res.Value());
}

void OpenWithManager::InvokeAppForFile(
    const std::wstring& file_path,
    const OpenWithAppEntry& entry,
    bool set_always,
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    IconExtractionPipeline* icon_pipeline) {
    const std::wstring clean_file = os::FileSystemUtils::StripExtendedLengthPrefix(
        TrimWideAndQuotes(file_path));
    if (clean_file.empty()) {
        return;
    }

    const std::wstring ext = ExtractLowerExtension(clean_file);

    // 1. Always record MRU when extension is non-empty
    if (!ext.empty()) {
        WriteLiteShellMruEntry(ext, entry);
        if (entry.kind == OpenWithAppKind::ExePath && !entry.exe_or_internal_name.empty()) {
            SyncWindowsExplorerOpenWithList(
                ext,
                CleanLocalPath(entry.exe_or_internal_name),
                entry.ui_name);
        }
    }

    // 2. Persist user-level default association when "Always" is chosen
    OpenWithAppEntry effective_entry = entry;
    if (set_always && !ext.empty()) {
        const std::wstring bound_prog_id = PersistUserAssociationInRegistry(ext, entry);
        if (!bound_prog_id.empty()) {
            effective_entry.prog_id = bound_prog_id;
        }

        if (icon_pipeline != nullptr) {
            icon_pipeline->InvalidateExtensionIcons(ext);
        }

        if (event_bus != nullptr) {
            if (event_bus->IsMainThread()) {
                event_bus->Publish(events::FileAssociationChangedEvent{ext});
            } else {
                event_bus->PostToMainThread(events::FileAssociationChangedEvent{ext});
            }
        }

        auto notify_assoc_task = [ext, event_bus]() noexcept {
            ::SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
            if (event_bus != nullptr) {
                event_bus->PostToMainThread(events::FileAssociationChangedEvent{ext});
            }
        };

        if (thread_pool != nullptr && thread_pool->IsRunning()) {
            thread_pool->SubmitMta(std::move(notify_assoc_task));
        } else {
            std::thread(std::move(notify_assoc_task)).detach();
        }
    }

    if (!ext.empty()) {
        AcknowledgeApplicationAssociationToasts(ext, effective_entry.prog_id);
    }

    // 3. Launch target file with selected app asynchronously on STA worker
    (void)::AllowSetForegroundWindow(ASFW_ANY);
    (void)os::ShellHooks::NotifyUserLaunchStarted();
    effective_entry.bitmap_icon.Reset();
    auto launch_sta_task = [clean_file, ext, app = std::move(effective_entry)]() noexcept {
        ScopedComApartment com_sta(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ::AllowSetForegroundWindow(ASFW_ANY);

        if (app.kind == OpenWithAppKind::UwpAumid || app.kind == OpenWithAppKind::AssocHandler) {
            if (!app.prog_id.empty() && TryLaunchViaProgIdClass(clean_file, app.prog_id)) {
                return;
            }
            if (TryInvokeViaAssocHandlerOnSta(clean_file, ext, app)) {
                return;
            }
            if (!app.exe_or_internal_name.empty()) {
                (void)TryLaunchWin32ExeWithDocument(app.exe_or_internal_name, clean_file);
            }
            return;
        }

        // OpenWithAppKind::ExePath
        (void)TryLaunchWin32ExeWithDocument(app.exe_or_internal_name, clean_file);
    };

    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(launch_sta_task));
    } else {
        std::thread(std::move(launch_sta_task)).detach();
    }
}

} // namespace liteshell::shell_view
