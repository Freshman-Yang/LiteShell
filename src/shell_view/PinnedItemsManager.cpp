#include "shell_view/PinnedItemsManager.h"
#include "shell_view/PortableDeviceManager.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/Win11StartMenuMigrator.h"
#include "ui/controls/MessageDialogWindow.h"

#include <appmodel.h>
#include <commdlg.h>
#include <cwctype>
#include <propkey.h>
#include <propsys.h>
#include <shlobj.h>

namespace liteshell::shell_view {

namespace {

[[nodiscard]] bool EndsWithIgnoreCase(std::wstring_view str, std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    const std::wstring_view tail = str.substr(str.size() - suffix.size());
    for (size_t i = 0; i < suffix.size(); ++i) {
        wchar_t a = tail[i];
        wchar_t b = suffix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = str[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsHostExecutablePath(std::wstring_view path) noexcept {
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return false;
    }
    if (EqualsCaseInsensitiveAsciiW(path, kHostExecutableName)) {
        return true;
    }
    const size_t suffix_len = std::wstring_view(kHostExecutableName).size();
    if (path.size() > suffix_len &&
        (path[path.size() - suffix_len - 1] == L'\\' ||
         path[path.size() - suffix_len - 1] == L'/') &&
        EndsWithIgnoreCase(path, kHostExecutableName)) {
        return true;
    }
    return false;
}

[[nodiscard]] bool IsExplorerExecutablePath(std::wstring_view path) noexcept {
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    return EqualsCaseInsensitiveAsciiW(path, L"explorer.exe") ||
           EndsWithIgnoreCase(path, L"\\explorer.exe") ||
           EndsWithIgnoreCase(path, L"/explorer.exe");
}

[[nodiscard]] bool IsFileManagerAumid(std::wstring_view aumid) noexcept {
    return EqualsCaseInsensitiveAsciiW(aumid, kFileManagerAumid) ||
           EqualsCaseInsensitiveAsciiW(aumid, L"Microsoft.Windows.Explorer");
}

[[nodiscard]] bool IsSettingsTargetOrAumid(std::wstring_view raw) noexcept {
    return EqualsCaseInsensitiveAsciiW(raw, kSettingsAumid) ||
           EqualsCaseInsensitiveAsciiW(raw, kSettingsTargetUri);
}

[[nodiscard]] std::wstring TrimQuotesAndSpaces(std::wstring_view input) {
    while (!input.empty() &&
           (input.front() == L' ' || input.front() == L'\t' || input.front() == L'"')) {
        input.remove_prefix(1);
    }
    while (!input.empty() &&
           (input.back() == L' ' || input.back() == L'\t' || input.back() == L'"')) {
        input.remove_suffix(1);
    }
    return std::wstring(input);
}

[[nodiscard]] std::wstring TryExtractAppsFolderAumid(std::wstring_view candidate) {
    const std::wstring trimmed = TrimQuotesAndSpaces(candidate);
    constexpr std::wstring_view kAppsFolderBackslash = L"shell:AppsFolder\\";
    constexpr std::wstring_view kAppsFolderSlash = L"shell:AppsFolder/";
    if (StartsWithIgnoreCase(trimmed, kAppsFolderBackslash)) {
        return TrimQuotesAndSpaces(
            std::wstring_view(trimmed).substr(kAppsFolderBackslash.size()));
    }
    if (StartsWithIgnoreCase(trimmed, kAppsFolderSlash)) {
        return TrimQuotesAndSpaces(
            std::wstring_view(trimmed).substr(kAppsFolderSlash.size()));
    }
    return {};
}

[[nodiscard]] std::string SanitizeCacheFileStem(std::string_view raw_id) {
    std::string out;
    out.reserve(raw_id.size());
    for (const char ch : raw_id) {
        const bool safe = (ch >= 'a' && ch <= 'z') ||
                          (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') ||
                          ch == '_' || ch == '-';
        if (safe) {
            out.push_back(ch);
        }
    }
    return out;
}

[[nodiscard]] std::wstring ReadWindowTitleNonBlocking(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    wchar_t wnd_title[256]{};
    // InternalGetWindowText reads the kernel window title directly without sending WM_GETTEXT
    // across processes, preventing UI hangs if the target window is frozen/unresponsive.
    const int len = ::InternalGetWindowText(hwnd, wnd_title, static_cast<int>(std::size(wnd_title)));
    if (len > 0 && wnd_title[0] != L'\0') {
        return std::wstring(wnd_title, static_cast<size_t>(len));
    }
    DWORD_PTR result = 0;
    if (::SendMessageTimeoutW(
            hwnd,
            WM_GETTEXT,
            std::size(wnd_title),
            reinterpret_cast<LPARAM>(wnd_title),
            SMTO_ABORTIFHUNG | SMTO_BLOCK,
            60,
            &result) != 0 &&
        wnd_title[0] != L'\0') {
        return wnd_title;
    }
    return {};
}

[[nodiscard]] std::wstring CanonicalizeVirtualShellPath(std::wstring_view raw) {
    constexpr std::wstring_view kClsidFileExplorer = L"::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}";
    constexpr std::wstring_view kClsidExplorerHome = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
    constexpr std::wstring_view kClsidQuickAccess = L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}";
    if (EqualsCaseInsensitiveAsciiW(raw, kClsidThisPc) ||
        EqualsCaseInsensitiveAsciiW(raw, kVirtualPathThisPc) ||
        EqualsCaseInsensitiveAsciiW(raw, kClsidFileExplorer) ||
        EqualsCaseInsensitiveAsciiW(raw, kClsidExplorerHome) ||
        EqualsCaseInsensitiveAsciiW(raw, kClsidQuickAccess)) {
        return std::wstring(kVirtualPathThisPc);
    }
    if (raw == kClsidRecycleBin || raw == kVirtualPathRecycleBin) {
        return std::wstring(kVirtualPathRecycleBin);
    }
    if (raw == kClsidUserFiles || raw == kVirtualPathUserFiles) {
        return std::wstring(kVirtualPathUserFiles);
    }
    if (raw == kClsidNetwork || raw == kVirtualPathNetwork) {
        return std::wstring(kVirtualPathNetwork);
    }
    if (IsLinuxWslPath(raw)) {
        return CanonicalizeLinuxWslPath(raw);
    }
    if (IsUncHostRootPath(raw)) {
        return CanonicalizeUncHostRootPath(raw);
    }
    if (std::wstring canonical_share;
        TryParseUncShareRootPath(raw, nullptr, nullptr, &canonical_share)) {
        return canonical_share;
    }
    if (IsControlPanelVirtualPath(raw)) {
        return std::wstring(kVirtualPathControlPanel);
    }
    if (raw.size() == 2 && std::iswalpha(raw[0]) != 0 && raw[1] == L':') {
        return std::wstring{static_cast<wchar_t>(::towupper(raw[0])), L':', L'\\'};
    }
    return std::wstring(raw);
}

[[nodiscard]] std::wstring ExtractStemDisplayName(std::wstring_view path_or_name) {
    if (path_or_name.empty()) {
        return L"App";
    }
    const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(path_or_name);
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    if (stripped == kVirtualPathThisPc || stripped == kClsidThisPc) {
        return std::wstring(Tr(StringId::DesktopThisPc));
    }
    if (stripped == kVirtualPathRecycleBin || stripped == kClsidRecycleBin) {
        return std::wstring(Tr(StringId::DesktopRecycleBin));
    }
    if (stripped == kVirtualPathUserFiles || stripped == kClsidUserFiles) {
        return std::wstring(Tr(StringId::DesktopUserFolder));
    }
    if (stripped == kVirtualPathNetwork || stripped == kClsidNetwork) {
        return std::wstring(Tr(StringId::DesktopNetwork));
    }
    if (IsLinuxWslRootPath(stripped)) {
        return L"Linux";
    }
    if (IsUncHostRootPath(stripped)) {
        return CanonicalizeUncHostRootPath(stripped);
    }
    if (std::wstring unc_share;
        TryParseUncShareRootPath(stripped, nullptr, &unc_share)) {
        return unc_share;
    }
    if (stripped == kVirtualPathDesktop) {
        return is_en ? L"Desktop" : ZhUiC(L"桌面");
    }
    if (IsControlPanelVirtualPath(stripped) || IsControlPanelExecutablePath(stripped)) {
        return is_en ? L"Control Panel" : ZhUiC(L"控制面板");
    }
    if (IsSettingsTargetOrAumid(stripped)) {
        return std::wstring(TrZhEn(L"设置", L"Settings"));
    }

    // Drive root ("C:" or "C:\" or "C:/")
    if (stripped.size() >= 2 && stripped.size() <= 3 &&
        std::iswalpha(stripped[0]) != 0 && stripped[1] == L':' &&
        (stripped.size() == 2 || stripped[2] == L'\\' || stripped[2] == L'/')) {
        const wchar_t letter = static_cast<wchar_t>(::towupper(stripped[0]));
        const std::wstring root{letter, L':', L'\\'};
        const UINT dtype = ::GetDriveTypeW(root.c_str());
        if (dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE) {
            wchar_t vol_label[MAX_PATH + 1]{};
            if (::GetVolumeInformationW(
                    root.c_str(),
                    vol_label,
                    MAX_PATH,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr,
                    0) != FALSE &&
                vol_label[0] != L'\0') {
                return std::wstring(vol_label) + L" (" + letter + L":)";
            }
        }
        return (is_en ? L"Local Disk (" : ZhUiC(L"本地磁盘 (")) + std::wstring{letter} + L":)";
    }

    std::filesystem::path p(stripped);
    std::wstring ext = p.extension().wstring();
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    const bool strip_ext =
        ext == L".lnk" || ext == L".url" || ext == L".exe" || ext == L".bat" ||
        ext == L".cmd" || ext == L".msi" || ext == L".msc" || ext == L".com";
    if (!strip_ext && !ext.empty()) {
        std::wstring filename = p.filename().wstring();
        if (!filename.empty()) {
            return filename;
        }
    }
    std::wstring stem = p.stem().wstring();
    if (!stem.empty()) {
        return stem;
    }
    std::wstring filename = p.filename().wstring();
    if (!filename.empty()) {
        return filename;
    }
    return stripped;
}

[[nodiscard]] std::wstring QueryWindowProcessPackageAumid(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    UINT32 length = 0;
    LONG rc = ::GetApplicationUserModelId(proc, &length, nullptr);
    std::wstring result;
    if (rc == ERROR_INSUFFICIENT_BUFFER && length > 0) {
        std::vector<wchar_t> buf(length, L'\0');
        if (::GetApplicationUserModelId(proc, &length, buf.data()) == ERROR_SUCCESS) {
            result.assign(buf.data());
        }
    }
    ::CloseHandle(proc);
    return result;
}

[[nodiscard]] std::wstring QueryWindowAumid(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    Microsoft::WRL::ComPtr<IPropertyStore> prop_store;
    if (SUCCEEDED(::SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&prop_store))) && prop_store) {
        PROPVARIANT pv{};
        ::PropVariantInit(&pv);
        std::wstring result;
        if (SUCCEEDED(prop_store->GetValue(PKEY_AppUserModel_ID, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
                result = pv.pwszVal;
            }
        }
        ::PropVariantClear(&pv);
        if (!result.empty()) {
            return result;
        }
    }
    return QueryWindowProcessPackageAumid(hwnd);
}

[[nodiscard]] std::wstring QueryWindowProcessImagePath(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return {};
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return {};
    }
    wchar_t buf[MAX_PATH * 4]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    std::wstring path;
    if (::QueryFullProcessImageNameW(proc, 0, buf, &len) != FALSE && len > 0) {
        path.assign(buf, len);
    }
    ::CloseHandle(proc);
    return path;
}

[[nodiscard]] std::wstring QueryKnownFolderForQuickAccess(const KNOWNFOLDERID& rfid) {
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(rfid, KF_FLAG_DONT_VERIFY, nullptr, &raw_path)) &&
        raw_path != nullptr) {
        std::wstring result(raw_path);
        ::CoTaskMemFree(raw_path);
        return FileSystemUtils::StripExtendedLengthPrefix(result);
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
    }
    return {};
}

[[nodiscard]] std::wstring NormalizePathForKnownFolderMatch(std::wstring_view raw) {
    if (IsLinuxWslPath(raw)) {
        return CanonicalizeLinuxWslPath(raw);
    }
    if (IsUncHostRootPath(raw)) {
        return CanonicalizeUncHostRootPath(raw);
    }
    if (std::wstring canonical_share;
        TryParseUncShareRootPath(raw, nullptr, nullptr, &canonical_share)) {
        return canonical_share;
    }
    std::wstring s = FileSystemUtils::StripExtendedLengthPrefix(TrimQuotesAndSpaces(raw));
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (s.size() == 2 && std::iswalpha(s[0]) != 0 && s[1] == L':') {
        s[0] = static_cast<wchar_t>(::towupper(s[0]));
        s.push_back(L'\\');
    } else if (s.size() >= 3 && std::iswalpha(s[0]) != 0 && s[1] == L':' && s[2] == L'\\') {
        s[0] = static_cast<wchar_t>(::towupper(s[0]));
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

[[nodiscard]] bool IsValidQuickAccessDirectoryTarget(std::wstring_view clean_dir) noexcept {
    if (clean_dir.empty()) {
        return false;
    }
    if (clean_dir == kVirtualPathDesktop ||
        clean_dir == kVirtualPathUserFiles ||
        clean_dir == kClsidUserFiles) {
        return true;
    }
    if (IsLinuxWslRootPath(clean_dir)) {
        return false;
    }
    if (IsLinuxWslDistroRootPath(clean_dir)) {
        // Avoid GetFileAttributesW on UI thread which would cold-boot a stopped WSL2 VM.
        return true;
    }
    if (IsUncHostRootPath(clean_dir) || IsUncShareRootPath(clean_dir)) {
        // Allow pinning UNC hosts and shares to Quick Access with zero UI-thread network I/O.
        return true;
    }
    if (clean_dir.starts_with(L"shell:") ||
        clean_dir.starts_with(L"::{") ||
        IsControlPanelVirtualPath(clean_dir) ||
        PortableDeviceManager::IsPortableDevicePath(clean_dir)) {
        return false;
    }
    const DWORD attrs =
        ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(clean_dir).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

[[nodiscard]] std::wstring CanonicalizeQuickAccessCompareKey(std::wstring_view raw_path) {
    if (IsLinuxWslPath(raw_path)) {
        return CanonicalizeLinuxWslPath(raw_path);
    }
    if (IsUncHostRootPath(raw_path)) {
        return CanonicalizeUncHostRootPath(raw_path);
    }
    if (std::wstring canonical_share;
        TryParseUncShareRootPath(raw_path, nullptr, nullptr, &canonical_share)) {
        return canonical_share;
    }
    if (raw_path.starts_with(L"shell:") || raw_path.starts_with(L"::{")) {
        return CanonicalizeVirtualShellPath(raw_path);
    }
    const std::wstring norm = NormalizePathForKnownFolderMatch(raw_path);
    if (IsLinuxWslPath(norm)) {
        return CanonicalizeLinuxWslPath(norm);
    }
    if (IsUncHostRootPath(norm)) {
        return CanonicalizeUncHostRootPath(norm);
    }
    if (std::wstring canonical_share;
        TryParseUncShareRootPath(norm, nullptr, nullptr, &canonical_share)) {
        return canonical_share;
    }
    if (norm.starts_with(L"shell:") || norm.starts_with(L"::{")) {
        return CanonicalizeVirtualShellPath(norm);
    }
    return norm;
}

[[nodiscard]] bool IsLocalFixedNonRootDirectoryPath(std::wstring_view norm_path) noexcept {
    if (norm_path.size() <= 3 ||
        std::iswalpha(norm_path[0]) == 0 ||
        norm_path[1] != L':' ||
        norm_path[2] != L'\\') {
        return false;
    }
    const wchar_t root[4] = {
        static_cast<wchar_t>(::towupper(norm_path[0])), L':', L'\\', L'\0'};
    return ::GetDriveTypeW(root) == DRIVE_FIXED;
}

[[nodiscard]] bool IsPathInsideRecycleBin(std::wstring_view norm_path) noexcept {
    constexpr std::wstring_view kRecycleSeg = L"\\$recycle.bin";
    if (norm_path.size() < kRecycleSeg.size()) {
        return false;
    }
    for (size_t i = 0; i + kRecycleSeg.size() <= norm_path.size(); ++i) {
        if (::CompareStringOrdinal(
                norm_path.data() + i, static_cast<int>(kRecycleSeg.size()),
                kRecycleSeg.data(), static_cast<int>(kRecycleSeg.size()),
                TRUE) == CSTR_EQUAL) {
            const size_t after = i + kRecycleSeg.size();
            if (after == norm_path.size() || norm_path[after] == L'\\') {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool EqualsPathIgnoreCase(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               a.data(), static_cast<int>(a.size()),
               b.data(), static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] std::string BytesToLowerHex(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2u);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2u] = kHex[(data[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = kHex[data[i] & 0xFu];
    }
    return out;
}

[[nodiscard]] bool DecodeLowerHexBytes(std::string_view hex, uint8_t* out, size_t out_len) noexcept {
    if (hex.size() != out_len * 2u) {
        return false;
    }
    auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; i < out_len; ++i) {
        const int hi = nibble(hex[i * 2u]);
        const int lo = nibble(hex[i * 2u + 1u]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

[[nodiscard]] std::string Uint64ToLowerHex(uint64_t value) {
    return std::format("{:016x}", value);
}

[[nodiscard]] bool ParseUint64Hex(std::string_view hex, uint64_t& out) noexcept {
    if (hex.size() != 16u) {
        return false;
    }
    uint64_t v = 0;
    for (char c : hex) {
        uint64_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint64_t>(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') d = static_cast<uint64_t>(10 + (c - 'A'));
        else return false;
        v = (v << 4) | d;
    }
    out = v;
    return true;
}

[[nodiscard]] bool IsAllowedDirectoryReparsePoint(HANDLE h_dir, DWORD file_attrs) noexcept {
    if ((file_attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return true;
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    if (::GetFileInformationByHandleEx(
            h_dir, FileAttributeTagInfo, &tag_info, sizeof(tag_info)) == FALSE) {
        return false;
    }
    // Allow OneDrive / Cloud Files placeholder directories (real NTFS dirs with stable FileIds)
    // while continuing to reject symlinks, junctions, and directory mount points.
    return (tag_info.ReparseTag & ~static_cast<ULONG>(IO_REPARSE_TAG_CLOUD_MASK)) ==
           static_cast<ULONG>(IO_REPARSE_TAG_CLOUD);
}

[[nodiscard]] bool TryQueryLocalDirectoryFileId(
    std::wstring_view raw_path,
    std::string& out_vol_hex,
    std::string& out_fid_hex) {
    out_vol_hex.clear();
    out_fid_hex.clear();
    const std::wstring norm = NormalizePathForKnownFolderMatch(raw_path);
    if (!IsLocalFixedNonRootDirectoryPath(norm)) {
        return false;
    }

    const std::wstring ext = FileSystemUtils::ToExtendedLengthPath(norm);
    // Open with FILE_FLAG_OPEN_REPARSE_POINT so symlinks/junctions are never dereferenced to a different target.
    HANDLE h_dir = ::CreateFileW(
        ext.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h_dir == INVALID_HANDLE_VALUE) {
        return false;
    }

    FILE_BASIC_INFO basic{};
    FILE_ID_INFO fid{};
    DWORD fs_flags = 0;
    const bool ok =
        (::GetFileInformationByHandleEx(h_dir, FileBasicInfo, &basic, sizeof(basic)) != FALSE) &&
        ((basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) &&
        IsAllowedDirectoryReparsePoint(h_dir, basic.FileAttributes) &&
        (::GetVolumeInformationByHandleW(h_dir, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0) != FALSE) &&
        ((fs_flags & FILE_SUPPORTS_OPEN_BY_FILE_ID) != 0) &&
        (::GetFileInformationByHandleEx(h_dir, FileIdInfo, &fid, sizeof(fid)) != FALSE);
    ::CloseHandle(h_dir);
    if (!ok || fid.VolumeSerialNumber == 0) {
        return false;
    }

    // Verify the directory resides on the same volume as its drive root (exclude directory-mounted volumes).
    const wchar_t root_path[4] = {
        static_cast<wchar_t>(::towupper(norm[0])), L':', L'\\', L'\0'};
    HANDLE h_root = ::CreateFileW(
        root_path,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h_root == INVALID_HANDLE_VALUE) {
        return false;
    }
    FILE_ID_INFO root_fid{};
    const bool same_volume =
        (::GetFileInformationByHandleEx(h_root, FileIdInfo, &root_fid, sizeof(root_fid)) != FALSE) &&
        (root_fid.VolumeSerialNumber == fid.VolumeSerialNumber);
    ::CloseHandle(h_root);
    if (!same_volume) {
        return false;
    }

    out_vol_hex = Uint64ToLowerHex(static_cast<uint64_t>(fid.VolumeSerialNumber));
    out_fid_hex = BytesToLowerHex(fid.FileId.Identifier, sizeof(fid.FileId.Identifier));
    return true;
}

[[nodiscard]] std::optional<std::wstring> TryResolveLocalDirectoryByFileId(
    std::wstring_view hint_path,
    std::string_view expected_vol_hex,
    std::string_view file_id_hex) {
    uint64_t expected_vol = 0;
    FILE_ID_128 target_fid{};
    if (!ParseUint64Hex(expected_vol_hex, expected_vol) ||
        expected_vol == 0 ||
        !DecodeLowerHexBytes(file_id_hex, target_fid.Identifier, sizeof(target_fid.Identifier))) {
        return std::nullopt;
    }

    const std::wstring norm_hint = NormalizePathForKnownFolderMatch(hint_path);
    if (!IsLocalFixedNonRootDirectoryPath(norm_hint)) {
        return std::nullopt;
    }

    const wchar_t root_path[4] = {
        static_cast<wchar_t>(::towupper(norm_hint[0])), L':', L'\\', L'\0'};
    HANDLE h_vol = ::CreateFileW(
        root_path,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (h_vol == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    FILE_ID_INFO vol_info{};
    const bool vol_ok =
        (::GetFileInformationByHandleEx(h_vol, FileIdInfo, &vol_info, sizeof(vol_info)) != FALSE) &&
        (static_cast<uint64_t>(vol_info.VolumeSerialNumber) == expected_vol);
    if (!vol_ok) {
        ::CloseHandle(h_vol);
        return std::nullopt;
    }

    FILE_ID_DESCRIPTOR desc{};
    desc.dwSize = sizeof(desc);
    desc.Type = ExtendedFileIdType;
    desc.ExtendedFileId = target_fid;
    HANDLE h_target = ::OpenFileById(
        h_vol,
        &desc,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    ::CloseHandle(h_vol);
    if (h_target == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    FILE_BASIC_INFO basic{};
    const bool is_dir =
        (::GetFileInformationByHandleEx(h_target, FileBasicInfo, &basic, sizeof(basic)) != FALSE) &&
        ((basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) &&
        IsAllowedDirectoryReparsePoint(h_target, basic.FileAttributes);
    if (!is_dir) {
        ::CloseHandle(h_target);
        return std::nullopt;
    }

    std::wstring buf(1024, L'\0');
    DWORD len = ::GetFinalPathNameByHandleW(
        h_target,
        buf.data(),
        static_cast<DWORD>(buf.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (len >= buf.size() && len <= 32768u) {
        buf.resize(static_cast<size_t>(len) + 1u);
        len = ::GetFinalPathNameByHandleW(
            h_target,
            buf.data(),
            static_cast<DWORD>(buf.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    ::CloseHandle(h_target);

    if (len == 0 || len >= buf.size()) {
        return std::nullopt;
    }
    buf.resize(len);

    std::wstring resolved = NormalizePathForKnownFolderMatch(buf);
    if (!IsLocalFixedNonRootDirectoryPath(resolved) || IsPathInsideRecycleBin(resolved)) {
        return std::nullopt;
    }
    return resolved;
}

void DeduplicateQuickAccessItems(std::vector<core::QuickAccessItem>& items) {
    std::vector<uint64_t> seen_hashes;
    seen_hashes.reserve(items.size());
    std::erase_if(items, [&](const core::QuickAccessItem& qa) {
        const uint64_t h = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(qa.target_path));
        if (std::find(seen_hashes.begin(), seen_hashes.end(), h) != seen_hashes.end()) {
            return true;
        }
        seen_hashes.push_back(h);
        return false;
    });
}

[[nodiscard]] bool ArePinnedAppItemsEquivalent(
    const core::PinnedAppItem& a,
    const core::PinnedAppItem& b) {
    if (a.target.empty() && b.target.empty() && !a.id.empty() && a.id == b.id) {
        return true;
    }
    if (!a.aumid.empty() && !b.aumid.empty() &&
        a.args == b.args &&
        HashNormalizedPathFnv1a64(a.aumid) == HashNormalizedPathFnv1a64(b.aumid)) {
        return true;
    }
    if (!a.target.empty() && !b.target.empty() && a.args == b.args) {
        const uint64_t ha = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(a.target));
        const uint64_t hb = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(b.target));
        if (ha != 0 && ha == hb) {
            return true;
        }
    }
    return false;
}

void EnsureUniquePinnedItemId(
    const core::PinnedConfig& cfg,
    core::PinnedAppItem& item,
    events::PinTargetArea target_area,
    bool allow_same_target_reuse_in_other_area,
    size_t skip_same_area_index = static_cast<size_t>(-1)) {
    if (item.id.empty()) {
        return;
    }
    const auto& same_list = (target_area == events::PinTargetArea::Taskbar)
                                ? cfg.taskbar_items
                                : cfg.start_menu_items;
    const auto& other_list = (target_area == events::PinTargetArea::Taskbar)
                                 ? cfg.start_menu_items
                                 : cfg.taskbar_items;

    auto id_conflicts = [&](std::string_view cand_id) -> bool {
        for (size_t i = 0; i < same_list.size(); ++i) {
            if (i == skip_same_area_index) {
                continue;
            }
            if (same_list[i].id == cand_id) {
                return true;
            }
        }
        for (const auto& other : other_list) {
            if (other.id == cand_id) {
                if (!allow_same_target_reuse_in_other_area || !ArePinnedAppItemsEquivalent(other, item)) {
                    return true;
                }
            }
        }
        return false;
    };

    if (!id_conflicts(item.id)) {
        return;
    }

    const std::string base_id = item.id;
    for (uint32_t suffix = 2; suffix < 10000; ++suffix) {
        std::string candidate = base_id + "_" + std::to_string(suffix);
        if (!id_conflicts(candidate)) {
            item.id = std::move(candidate);
            item.icon_cache = L"cache/icons/" + FileSystemUtils::Utf8ToWide(item.id) + L".png";
            return;
        }
    }
}

void DeduplicatePinnedAppItems(
    std::vector<core::PinnedAppItem>& list,
    std::vector<std::string>& out_removed_ids) {
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].target.empty()) {
            continue;
        }
        const uint64_t target_hash =
            HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(list[i].target));
        if (target_hash == 0) {
            continue;
        }
        for (size_t j = i + 1; j < list.size();) {
            if (!list[j].target.empty() &&
                list[j].args == list[i].args &&
                HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(list[j].target)) == target_hash) {
                out_removed_ids.push_back(list[j].id);
                list.erase(list.begin() + static_cast<ptrdiff_t>(j));
            } else {
                ++j;
            }
        }
    }
}

void InvalidatePinnedIconTextures(
    core::TextureResourcePool* texture_pool,
    std::string_view safe_id,
    const std::filesystem::path& png_path) noexcept {
    if (texture_pool == nullptr) {
        return;
    }
    if (!png_path.empty()) {
        texture_pool->InvalidateBySourcePath(png_path);
    }
    if (!safe_id.empty()) {
        const std::wstring wide_id = FileSystemUtils::Utf8ToWide(safe_id);
        for (uint32_t sz : {0u, 24u, 30u, 32u, 36u, 42u, 45u, 48u, 54u, 60u, 63u, 64u, 72u, 81u, 84u, 90u, 96u, 108u, 120u, 126u, 128u, 144u, 180u, 256u}) {
            const uint64_t key = core::TextureResourcePool::ComputeTextureKey(wide_id, sz);
            texture_pool->InvalidateKey(key);
        }
    }
}

bool SeedDefaultQuickAccessIfEmpty(core::PinnedConfig& cfg) {
    if (cfg.quick_access_initialized || !cfg.quick_access_items.empty()) {
        return false;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    struct DefaultQa {
        const wchar_t* zh;
        const wchar_t* en;
        std::wstring path;
    };
    const std::array<DefaultQa, 6> defaults = {{
        {L"桌面", L"Desktop", std::wstring(kVirtualPathDesktop)},
        {L"下载", L"Downloads", QueryKnownFolderForQuickAccess(FOLDERID_Downloads)},
        {L"文档", L"Documents", QueryKnownFolderForQuickAccess(FOLDERID_Documents)},
        {L"图片", L"Pictures", QueryKnownFolderForQuickAccess(FOLDERID_Pictures)},
        {L"音乐", L"Music", QueryKnownFolderForQuickAccess(FOLDERID_Music)},
        {L"视频", L"Videos", QueryKnownFolderForQuickAccess(FOLDERID_Videos)},
    }};

    for (const auto& d : defaults) {
        if (d.path.empty()) {
            continue;
        }
        core::QuickAccessItem qa{};
        qa.id = ComputeShortHashId(d.path);
        qa.name = is_en ? d.en : ZhUiC(d.zh);
        qa.target_path = d.path;
        if (!d.path.starts_with(L"shell:")) {
            (void)TryQueryLocalDirectoryFileId(d.path, qa.volume_serial, qa.file_id);
        }
        cfg.quick_access_items.push_back(std::move(qa));
    }
    cfg.quick_access_initialized = true;
    return true;
}

} // namespace

PinnedItemsManager::PinnedItemsManager() = default;

PinnedItemsManager::~PinnedItemsManager() {
    Shutdown();
}

bool PinnedItemsManager::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    core::TextureResourcePool* texture_pool,
    IconExtractionPipeline* icon_pipeline) {
    if (config_center == nullptr) {
        return false;
    }

    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    texture_pool_ = texture_pool;
    icon_pipeline_ = icon_pipeline;
    async_lifetime_ = std::make_shared<AsyncLifetime>();

    if (event_bus_ != nullptr) {
        mutation_sub_ = event_bus_->SubscribeScoped<events::RequestPinItemMutationEvent>(
            [this](const events::RequestPinItemMutationEvent& ev) {
                HandlePinMutationEvent(ev);
            });

        config_reload_sub_ = event_bus_->SubscribeScoped<events::ConfigReloadedEvent>(
            [this](const events::ConfigReloadedEvent& ev) {
                if (HasReloadDomain(ev.domainMask, ConfigReloadDomain::Pinned)) {
                    EnsureMissingIconCachesBakedAsync();
                }
            });

        folder_moved_sub_ = event_bus_->SubscribeScoped<events::ShellPathsRenamedOrMovedEvent>(
            [this](const events::ShellPathsRenamedOrMovedEvent& ev) {
                (void)SyncPathsRenamedOrMoved(ev.pairs);
            });
    }

    initialized_.store(true, std::memory_order_release);

    // Repair any legacy pinned entries where in-proc FileManager was saved as LiteShell.Host.exe
    RepairLegacyFileManagerPinnedItems();

    // One-time migration from Windows 11 Start Menu pinned items when Start Menu is empty
    ScheduleOneTimeStartMenuMigrationIfNeeded();

    // Backfill any missing cache/icons/{id}.png files on disk in the background
    // (Note: does NOT upload Start Menu GPU textures at startup).
    EnsureMissingIconCachesBakedAsync();
    return true;
}

void PinnedItemsManager::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
    }
    mutation_sub_.Reset();
    config_reload_sub_.Reset();
    folder_moved_sub_.Reset();
    {
        std::lock_guard lock(file_id_backfill_mutex_);
        file_id_backfill_attempted_hashes_.clear();
    }
}

core::PinnedConfig PinnedItemsManager::GetPinnedConfigSnapshot() const {
    if (config_center_ == nullptr) {
        return {};
    }
    return config_center_->GetPinnedConfig();
}

std::vector<core::PinnedAppItem> PinnedItemsManager::GetStartMenuItems() const {
    return GetPinnedConfigSnapshot().start_menu_items;
}

std::vector<core::PinnedAppItem> PinnedItemsManager::GetTaskbarItems() const {
    return GetPinnedConfigSnapshot().taskbar_items;
}

std::vector<core::QuickAccessItem> PinnedItemsManager::GetQuickAccessItems() const {
    return GetPinnedConfigSnapshot().quick_access_items;
}

bool PinnedItemsManager::IsPinned(
    events::PinTargetArea area,
    std::wstring_view path_or_aumid) const {
    if (path_or_aumid.empty() || config_center_ == nullptr) {
        return false;
    }

    const core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    const std::string raw_utf8 = FileSystemUtils::WideToUtf8(path_or_aumid);
    const std::wstring canon_query = CanonicalizeQuickAccessCompareKey(path_or_aumid);
    const std::string direct_id = ComputeShortHashId(path_or_aumid);
    const std::string canon_id = ComputeShortHashId(canon_query);
    const uint64_t query_hash = HashNormalizedPathFnv1a64(path_or_aumid);
    const uint64_t canon_query_hash = HashNormalizedPathFnv1a64(canon_query);

    auto matches_app_list_in_memory = [&](const std::vector<core::PinnedAppItem>& list) -> bool {
        for (const auto& item : list) {
            // Exact ID lookup always matches; path-derived hash fallback applies only to items without a target path
            // so synced-and-renamed tiles (which keep their original id for icon cache stability) never collide with old paths.
            if (item.id == raw_utf8 ||
                (item.target.empty() && (item.id == direct_id || item.id == canon_id))) {
                return true;
            }
            if (!item.aumid.empty() &&
                HashNormalizedPathFnv1a64(item.aumid) == query_hash) {
                return true;
            }
            if (!item.target.empty()) {
                const std::wstring item_canon = CanonicalizeQuickAccessCompareKey(item.target);
                if (HashNormalizedPathFnv1a64(item.target) == query_hash ||
                    HashNormalizedPathFnv1a64(item_canon) == canon_query_hash) {
                    return true;
                }
            }
        }
        return false;
    };

    if (area == events::PinTargetArea::StartMenu &&
        matches_app_list_in_memory(cfg.start_menu_items)) {
        return true;
    }
    if (area == events::PinTargetArea::Taskbar &&
        matches_app_list_in_memory(cfg.taskbar_items)) {
        return true;
    }
    if (area == events::PinTargetArea::QuickAccess) {
        for (const auto& qa : cfg.quick_access_items) {
            const std::wstring qa_canon = CanonicalizeVirtualShellPath(qa.target_path);
            if (qa.id == raw_utf8 || qa.id == direct_id || qa.id == canon_id ||
                HashNormalizedPathFnv1a64(qa.target_path) == query_hash ||
                HashNormalizedPathFnv1a64(qa_canon) == canon_query_hash) {
                return true;
            }
        }
    }

    // Only unpack .lnk or .url on disk/COM if in-memory match did not succeed
    if (!EndsWithIgnoreCase(path_or_aumid, L".lnk") &&
        !EndsWithIgnoreCase(path_or_aumid, L".url")) {
        return false;
    }

    const core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(path_or_aumid);
    if (unpacked.id.empty()) {
        return false;
    }

    auto matches_unpacked = [&](const std::vector<core::PinnedAppItem>& list) -> bool {
        for (const auto& item : list) {
            if (item.target.empty() && item.id == unpacked.id) {
                return true;
            }
            if (!unpacked.aumid.empty() && !item.aumid.empty() &&
                item.args == unpacked.args &&
                HashNormalizedPathFnv1a64(item.aumid) == HashNormalizedPathFnv1a64(unpacked.aumid)) {
                return true;
            }
            if (!unpacked.target.empty() && !item.target.empty() &&
                item.args == unpacked.args) {
                const std::wstring item_canon = CanonicalizeQuickAccessCompareKey(item.target);
                const std::wstring unpacked_canon = CanonicalizeQuickAccessCompareKey(unpacked.target);
                if (HashNormalizedPathFnv1a64(item_canon) == HashNormalizedPathFnv1a64(unpacked_canon)) {
                    return true;
                }
            }
        }
        return false;
    };

    if (area == events::PinTargetArea::StartMenu) {
        return matches_unpacked(cfg.start_menu_items);
    }
    if (area == events::PinTargetArea::Taskbar) {
        return matches_unpacked(cfg.taskbar_items);
    }
    if (area == events::PinTargetArea::QuickAccess) {
        for (const auto& qa : cfg.quick_access_items) {
            if (qa.id == unpacked.id) {
                return true;
            }
        }
    }
    return false;
}

std::optional<core::PinnedAppItem> PinnedItemsManager::FindPinnedAppById(
    events::PinTargetArea area,
    std::string_view id) const {
    if (id.empty() || config_center_ == nullptr) {
        return std::nullopt;
    }
    const core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    const auto& list = (area == events::PinTargetArea::Taskbar)
                           ? cfg.taskbar_items
                           : cfg.start_menu_items;
    for (const auto& item : list) {
        if (item.id == id) {
            return item;
        }
    }
    return std::nullopt;
}

std::filesystem::path PinnedItemsManager::ResolveCachedIconFullPath(
    const core::PinnedAppItem& item) const {
    if (config_center_ == nullptr) {
        return {};
    }
    const std::filesystem::path icons_dir = config_center_->GetIconsCacheDir();
    if (!item.icon_cache.empty()) {
        // Guard against UNC/WebDAV/path-traversal via edited pinned.toml:
        // always confine cached PNG lookups strictly inside GetIconsCacheDir().
        if (!IconExtractionPipeline::AnalyzePathRemoteCharacteristics(item.icon_cache).is_remote) {
            const std::filesystem::path leaf = std::filesystem::path(item.icon_cache).filename();
            const std::wstring leaf_str = leaf.wstring();
            if (!leaf_str.empty() && leaf_str != L"." && leaf_str != L".." &&
                EndsWithIgnoreCase(leaf_str, L".png")) {
                return icons_dir / leaf;
            }
        }
    }
    const std::string safe_id = SanitizeCacheFileStem(item.id);
    if (!safe_id.empty()) {
        return icons_dir / (safe_id + ".png");
    }
    return {};
}

bool PinnedItemsManager::PinItem(
    events::PinTargetArea area,
    std::wstring_view target_path_or_aumid,
    std::wstring_view custom_display_name) {
    if (target_path_or_aumid.empty() || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();

    if (area == events::PinTargetArea::QuickAccess) {
        (void)SeedDefaultQuickAccessIfEmpty(cfg);
        std::wstring clean_dir = FileSystemUtils::StripExtendedLengthPrefix(target_path_or_aumid);
        if (EndsWithIgnoreCase(clean_dir, L".lnk")) {
            const core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(clean_dir, custom_display_name);
            if (!unpacked.target.empty()) {
                clean_dir = unpacked.target;
            }
        }
        if (IsLinuxWslPath(clean_dir)) {
            clean_dir = CanonicalizeLinuxWslPath(clean_dir);
        }
        if (!IsValidQuickAccessDirectoryTarget(clean_dir)) {
            return false;
        }

        const std::string qa_id = ComputeShortHashId(clean_dir);
        const uint64_t clean_hash = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(clean_dir));
        for (const auto& existing : cfg.quick_access_items) {
            if (existing.id == qa_id ||
                HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(existing.target_path)) == clean_hash) {
                return true; // Already pinned
            }
        }

        core::QuickAccessItem qa{};
        qa.id = qa_id;
        qa.target_path = clean_dir;
        if (auto known_name = TryResolveKnownFolderLocalizedName(clean_dir)) {
            qa.name = std::move(*known_name);
        } else {
            qa.name = ExtractStemDisplayName(clean_dir);
        }
        (void)TryQueryLocalDirectoryFileId(clean_dir, qa.volume_serial, qa.file_id);

        cfg.quick_access_items.push_back(std::move(qa));
        cfg.quick_access_initialized = true;
        if (!config_center_->SavePinnedConfig(cfg)) {
            return false;
        }
        BroadcastPinnedChanged(static_cast<uint32_t>(events::PinTargetArea::QuickAccess));
        return true;
    }

    // Start Menu or Taskbar: perform deep unpacking & decoupling
    core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(target_path_or_aumid, custom_display_name);
    if (unpacked.id.empty()) {
        return false;
    }

    auto& target_list = (area == events::PinTargetArea::Taskbar)
                            ? cfg.taskbar_items
                            : cfg.start_menu_items;
    for (const auto& existing : target_list) {
        if (ArePinnedAppItemsEquivalent(existing, unpacked)) {
            return true; // Already pinned (even if tile was synced/renamed while keeping old id)
        }
    }

    EnsureUniquePinnedItemId(cfg, unpacked, area, true);
    const std::string item_id = unpacked.id;
    const bool is_uwp = (unpacked.type == "uwp_app");
    // Prefer extracting the 256px icon from the original shortcut/path before the user deletes it,
    // except for UWP shortcuts where shell:AppsFolder\<AUMID> avoids grabbing explorer.exe's icon.
    const std::wstring icon_source =
        (unpacked.target == kVirtualPathControlPanel ||
         IsSettingsTargetOrAumid(unpacked.target) ||
         IsSettingsTargetOrAumid(unpacked.aumid))
            ? unpacked.target
            : (is_uwp && !unpacked.aumid.empty()
                   ? unpacked.aumid
                   : (!target_path_or_aumid.empty()
                          ? std::wstring(target_path_or_aumid)
                          : unpacked.target));

    target_list.push_back(std::move(unpacked));
    if (!config_center_->SavePinnedConfig(cfg)) {
        return false;
    }

    const uint32_t area_mask = static_cast<uint32_t>(area);
    BroadcastPinnedChanged(area_mask);
    BakeSingleItemIconAsync(item_id, icon_source, is_uwp, area_mask);
    return true;
}

bool PinnedItemsManager::UnpinItem(
    events::PinTargetArea area,
    std::wstring_view id_or_target_path) {
    if (id_or_target_path.empty() || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    const std::wstring canon_query = CanonicalizeVirtualShellPath(
        FileSystemUtils::StripExtendedLengthPrefix(id_or_target_path));
    const std::string ascii_candidate = FileSystemUtils::WideToUtf8(id_or_target_path);
    const std::string hash_candidate = ComputeShortHashId(id_or_target_path);
    const std::string canon_hash_candidate = ComputeShortHashId(canon_query);

    std::string unpacked_hash_candidate = canon_hash_candidate;
    const core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(id_or_target_path);
    if (!unpacked.id.empty()) {
        unpacked_hash_candidate = unpacked.id;
    }

    if (area == events::PinTargetArea::QuickAccess) {
        const size_t before = cfg.quick_access_items.size();
        std::erase_if(cfg.quick_access_items, [&](const core::QuickAccessItem& qa) {
            const std::wstring qa_canon = CanonicalizeVirtualShellPath(qa.target_path);
            return qa.id == ascii_candidate ||
                   qa.id == hash_candidate ||
                   qa.id == canon_hash_candidate ||
                   qa.id == unpacked_hash_candidate ||
                   HashNormalizedPathFnv1a64(qa_canon) == HashNormalizedPathFnv1a64(canon_query);
        });
        if (cfg.quick_access_items.size() == before) {
            return false;
        }
        cfg.quick_access_initialized = true;
        if (!config_center_->SavePinnedConfig(cfg)) {
            return false;
        }
        BroadcastPinnedChanged(static_cast<uint32_t>(events::PinTargetArea::QuickAccess));
        return true;
    }

    auto& target_list = (area == events::PinTargetArea::Taskbar)
                            ? cfg.taskbar_items
                            : cfg.start_menu_items;
    const uint64_t canon_query_hash =
        HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(id_or_target_path));
    const uint64_t unpacked_target_hash =
        unpacked.target.empty()
            ? 0
            : HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(unpacked.target));
    const uint64_t query_aumid_hash = HashNormalizedPathFnv1a64(id_or_target_path);
    const uint64_t unpacked_aumid_hash =
        unpacked.aumid.empty() ? 0 : HashNormalizedPathFnv1a64(unpacked.aumid);
    std::vector<std::string> removed_ids;
    std::erase_if(target_list, [&](const core::PinnedAppItem& item) {
        const uint64_t item_target_hash =
            item.target.empty()
                ? 0
                : HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(item.target));
        const uint64_t item_aumid_hash =
            item.aumid.empty() ? 0 : HashNormalizedPathFnv1a64(item.aumid);
        const bool match =
            item.id == ascii_candidate ||
            (item.target.empty() &&
             (item.id == hash_candidate ||
              item.id == canon_hash_candidate ||
              item.id == unpacked_hash_candidate)) ||
            (item_target_hash != 0 &&
             item.args == unpacked.args &&
             (item_target_hash == canon_query_hash ||
              (unpacked_target_hash != 0 && item_target_hash == unpacked_target_hash))) ||
            (item_aumid_hash != 0 &&
             item.args == unpacked.args &&
             (item_aumid_hash == query_aumid_hash ||
              (unpacked_aumid_hash != 0 && item_aumid_hash == unpacked_aumid_hash)));
        if (match) {
            removed_ids.push_back(item.id);
        }
        return match;
    });

    if (removed_ids.empty()) {
        return false;
    }

    if (!config_center_->SavePinnedConfig(cfg)) {
        return false;
    }

    for (const auto& rem_id : removed_ids) {
        RemoveOrphanedIconCacheIfUnused(cfg, rem_id);
    }

    BroadcastPinnedChanged(static_cast<uint32_t>(area));
    return true;
}

bool PinnedItemsManager::TogglePinItem(
    events::PinTargetArea area,
    std::wstring_view target_path_or_aumid,
    std::wstring_view custom_display_name) {
    if (IsPinned(area, target_path_or_aumid)) {
        return UnpinItem(area, target_path_or_aumid);
    }
    return PinItem(area, target_path_or_aumid, custom_display_name);
}

bool PinnedItemsManager::PinRunningWindow(
    events::PinTargetArea area,
    HWND hwnd,
    std::wstring_view fallback_title) {
    if (!hwnd || !::IsWindow(hwnd) || config_center_ == nullptr) {
        return false;
    }

    const std::wstring aumid = QueryWindowAumid(hwnd);
    const std::wstring exe_path = QueryWindowProcessImagePath(hwnd);

    std::wstring title(fallback_title);
    if (title.empty()) {
        title = ReadWindowTitleNonBlocking(hwnd);
    }

    if (IsControlPanelAumid(aumid)) {
        return PinItem(area, kVirtualPathControlPanel, ExtractStemDisplayName(kVirtualPathControlPanel));
    }

    if (IsFileManagerAumid(aumid)) {
        return PinItem(area, kVirtualPathThisPc, ExtractStemDisplayName(kVirtualPathThisPc));
    }

    if (IsSettingsTargetOrAumid(aumid)) {
        return PinItem(area, kSettingsTargetUri, ExtractStemDisplayName(kSettingsTargetUri));
    }

    if (IsHostExecutablePath(exe_path)) {
        wchar_t cls_buf[128]{};
        const int cls_len = ::GetClassNameW(hwnd, cls_buf, static_cast<int>(std::size(cls_buf)));
        const std::wstring_view cls(cls_buf, cls_len > 0 ? static_cast<size_t>(cls_len) : 0);
        if (cls.find(L"FileExplorer") != std::wstring_view::npos ||
            cls.find(L"FileManager") != std::wstring_view::npos) {
            return PinItem(area, kVirtualPathThisPc, ExtractStemDisplayName(kVirtualPathThisPc));
        }
        if (cls.find(L"SettingsWnd") != std::wstring_view::npos) {
            return PinItem(area, kSettingsTargetUri, ExtractStemDisplayName(kSettingsTargetUri));
        }
        return false;
    }

    const std::wstring pkg_aumid = QueryWindowProcessPackageAumid(hwnd);
    if (!pkg_aumid.empty()) {
        return PinItem(area, pkg_aumid, title);
    }

    // UWP ApplicationFrameWindow or explicit AUMID without standard Win32 exe
    if (!aumid.empty() &&
        (exe_path.empty() || EndsWithIgnoreCase(exe_path, L"ApplicationFrameHost.exe"))) {
        return PinItem(area, aumid, title);
    }

    if (!exe_path.empty()) {
        if (title.empty()) {
            title = ExtractStemDisplayName(exe_path);
        }
        core::PinnedConfig cfg = config_center_->GetPinnedConfig();
        core::PinnedAppItem item = UnpackAndDecoupleTarget(exe_path, title);
        if (!aumid.empty()) {
            item.aumid = aumid;
        }

        auto& list = (area == events::PinTargetArea::Taskbar)
                         ? cfg.taskbar_items
                         : cfg.start_menu_items;
        for (const auto& existing : list) {
            if (ArePinnedAppItemsEquivalent(existing, item)) {
                return true;
            }
        }

        EnsureUniquePinnedItemId(cfg, item, area, true);
        const std::string item_id = item.id;
        list.push_back(std::move(item));
        if (!config_center_->SavePinnedConfig(cfg)) {
            return false;
        }
        const uint32_t area_mask = static_cast<uint32_t>(area);
        BroadcastPinnedChanged(area_mask);
        BakeSingleItemIconAsync(item_id, exe_path, false, area_mask);
        return true;
    }

    return false;
}

bool PinnedItemsManager::RenamePinnedItem(
    events::PinTargetArea area,
    std::string_view item_id,
    std::wstring_view new_display_name) {
    if (item_id.empty() || new_display_name.empty() || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    bool modified = false;

    if (area == events::PinTargetArea::QuickAccess) {
        for (auto& qa : cfg.quick_access_items) {
            if (qa.id == item_id) {
                qa.name = std::wstring(new_display_name);
                modified = true;
                break;
            }
        }
    } else {
        auto& list = (area == events::PinTargetArea::Taskbar)
                         ? cfg.taskbar_items
                         : cfg.start_menu_items;
        for (auto& item : list) {
            if (item.id == item_id) {
                item.name = std::wstring(new_display_name);
                modified = true;
                break;
            }
        }
    }

    if (!modified || !config_center_->SavePinnedConfig(cfg)) {
        return false;
    }

    BroadcastPinnedChanged(static_cast<uint32_t>(area));
    return true;
}

std::optional<core::PinnedAppItem> PinnedItemsManager::RelocatePinnedItem(
    events::PinTargetArea area,
    std::string_view item_id,
    std::wstring_view new_target_path) {
    if (area == events::PinTargetArea::QuickAccess ||
        item_id.empty() ||
        new_target_path.empty() ||
        config_center_ == nullptr) {
        return std::nullopt;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    auto& list = (area == events::PinTargetArea::Taskbar)
                     ? cfg.taskbar_items
                     : cfg.start_menu_items;

    size_t entry_idx = list.size();
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].id == item_id) {
            entry_idx = i;
            break;
        }
    }
    if (entry_idx >= list.size()) {
        return std::nullopt;
    }
    if (list[entry_idx].type == "uwp_app" || list[entry_idx].type == "uri") {
        return std::nullopt;
    }

    std::wstring resolved_target = NormalizePathForKnownFolderMatch(new_target_path);
    std::wstring icon_source = resolved_target;
    std::wstring resolved_args = list[entry_idx].args;
    std::wstring resolved_working_dir;
    std::wstring resolved_aumid;
    std::optional<bool> resolved_run_as_admin;
    std::wstring resolved_lnk_display_name;
    const bool picked_lnk = EndsWithIgnoreCase(resolved_target, L".lnk");
    if (picked_lnk) {
        const core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(resolved_target);
        if (unpacked.target.empty()) {
            return std::nullopt;
        }
        resolved_target = NormalizePathForKnownFolderMatch(unpacked.target);
        resolved_args = unpacked.args;
        resolved_working_dir = unpacked.working_dir;
        resolved_aumid = unpacked.aumid;
        resolved_run_as_admin = unpacked.run_as_admin;
        resolved_lnk_display_name = unpacked.name;
    }
    if (resolved_target.empty()) {
        return std::nullopt;
    }

    const DWORD attrs =
        ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(resolved_target).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::nullopt;
    }
    const bool target_is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const bool entry_is_folder = (list[entry_idx].type == "folder");
    if (entry_is_folder != target_is_dir) {
        return std::nullopt;
    }

    const uint64_t new_target_hash =
        HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(resolved_target));
    for (size_t j = 0; j < list.size(); ++j) {
        if (j == entry_idx || list[j].target.empty()) {
            continue;
        }
        if (list[j].args == resolved_args &&
            HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(list[j].target)) == new_target_hash) {
            // Target is already pinned: remove the stale duplicate entry and return the existing pin.
            core::PinnedAppItem existing_item = list[j];
            const std::string removed_id = list[entry_idx].id;
            list.erase(list.begin() + static_cast<ptrdiff_t>(entry_idx));
            if (!config_center_->SavePinnedConfig(cfg)) {
                return std::nullopt;
            }
            RemoveOrphanedIconCacheIfUnused(cfg, removed_id);
            return existing_item;
        }
    }

    auto& entry = list[entry_idx];
    const std::wstring old_norm = NormalizePathForKnownFolderMatch(entry.target);
    const std::wstring old_stem = ExtractStemDisplayName(old_norm);
    const std::wstring old_filename =
        old_norm.empty() ? std::wstring{} : std::filesystem::path(old_norm).filename().wstring();

    entry.target = resolved_target;
    entry.args = std::move(resolved_args);
    entry.aumid = std::move(resolved_aumid);
    if (resolved_run_as_admin.has_value()) {
        entry.run_as_admin = *resolved_run_as_admin;
    }
    if (target_is_dir) {
        entry.working_dir.clear();
    } else if (!resolved_working_dir.empty()) {
        entry.working_dir = std::move(resolved_working_dir);
    } else {
        entry.working_dir = ProcessLauncher::ResolveWorkingDirectory(resolved_target, L"");
    }

    if (target_is_dir) {
        if (entry.name.empty() || EqualsPathIgnoreCase(entry.name, old_stem)) {
            if (auto known_name = TryResolveKnownFolderLocalizedName(resolved_target)) {
                entry.name = std::move(*known_name);
            } else {
                entry.name = ExtractStemDisplayName(resolved_target);
            }
        }
    } else if (entry.name.empty() ||
               EqualsPathIgnoreCase(entry.name, old_stem) ||
               EqualsPathIgnoreCase(entry.name, old_filename)) {
        entry.name = (picked_lnk && !resolved_lnk_display_name.empty())
                         ? std::move(resolved_lnk_display_name)
                         : ExtractStemDisplayName(resolved_target);
    }

    // If this item's id is still shared with the other pin area (e.g. Taskbar still pins the old path),
    // allocate a fresh unique id so rebaking cache/icons/{id}.png never clobbers the other area's icon.
    EnsureUniquePinnedItemId(cfg, entry, area, false, entry_idx);

    core::PinnedAppItem updated_copy = entry;
    if (!config_center_->SavePinnedConfig(cfg)) {
        return std::nullopt;
    }

    // Force-rebake the 256px icon cache and invalidate stale GPU textures for the relocated target.
    BakeSingleItemIconAsync(
        updated_copy.id,
        icon_source.empty() ? updated_copy.target : std::move(icon_source),
        false,
        static_cast<uint32_t>(area));
    return updated_copy;
}

bool PinnedItemsManager::ReorderPinnedItem(
    events::PinTargetArea area,
    size_t from_index,
    size_t to_index) {
    if (from_index == to_index || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();

    auto reorder_vec = [from_index, to_index](auto& vec) -> bool {
        if (from_index >= vec.size() || to_index >= vec.size()) {
            return false;
        }
        auto elem = std::move(vec[from_index]);
        vec.erase(vec.begin() + static_cast<ptrdiff_t>(from_index));
        vec.insert(vec.begin() + static_cast<ptrdiff_t>(to_index), std::move(elem));
        return true;
    };

    bool ok = false;
    if (area == events::PinTargetArea::QuickAccess) {
        (void)SeedDefaultQuickAccessIfEmpty(cfg);
        ok = reorder_vec(cfg.quick_access_items);
    } else if (area == events::PinTargetArea::Taskbar) {
        ok = reorder_vec(cfg.taskbar_items);
    } else {
        ok = reorder_vec(cfg.start_menu_items);
    }

    if (!ok || !config_center_->SavePinnedConfig(cfg)) {
        return false;
    }

    BroadcastPinnedChanged(static_cast<uint32_t>(area));
    return true;
}

void PinnedItemsManager::EnsureDefaultQuickAccessSeeded() {
    if (config_center_ == nullptr) {
        return;
    }
    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    if (SeedDefaultQuickAccessIfEmpty(cfg)) {
        (void)config_center_->SavePinnedConfig(cfg);
    }
}

bool PinnedItemsManager::InsertOrMoveQuickAccessItem(
    std::wstring_view folder_path,
    size_t insert_index,
    std::wstring_view custom_display_name) {
    if (folder_path.empty() || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    (void)SeedDefaultQuickAccessIfEmpty(cfg);

    std::wstring clean_dir = FileSystemUtils::StripExtendedLengthPrefix(folder_path);
    if (EndsWithIgnoreCase(clean_dir, L".lnk")) {
        const core::PinnedAppItem unpacked = UnpackAndDecoupleTarget(clean_dir, custom_display_name);
        if (!unpacked.target.empty()) {
            clean_dir = unpacked.target;
        }
    }
    if (IsLinuxWslPath(clean_dir)) {
        clean_dir = CanonicalizeLinuxWslPath(clean_dir);
    }

    const std::string qa_id = ComputeShortHashId(clean_dir);
    const uint64_t clean_hash = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(clean_dir));

    for (size_t old_idx = 0; old_idx < cfg.quick_access_items.size(); ++old_idx) {
        const auto& existing = cfg.quick_access_items[old_idx];
        const uint64_t existing_hash =
            HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(existing.target_path));
        if (existing.id == qa_id || existing_hash == clean_hash) {
            size_t target_idx = (std::min)(insert_index, cfg.quick_access_items.size());
            if (old_idx < target_idx && target_idx > 0) {
                --target_idx;
            }
            if (target_idx == old_idx) {
                return true;
            }
            auto elem = std::move(cfg.quick_access_items[old_idx]);
            cfg.quick_access_items.erase(
                cfg.quick_access_items.begin() + static_cast<ptrdiff_t>(old_idx));
            cfg.quick_access_items.insert(
                cfg.quick_access_items.begin() + static_cast<ptrdiff_t>(target_idx),
                std::move(elem));
            if (!config_center_->SavePinnedConfig(cfg)) {
                return false;
            }
            BroadcastPinnedChanged(static_cast<uint32_t>(events::PinTargetArea::QuickAccess));
            return true;
        }
    }

    // Verify clean_dir is a valid directory or allowed folder virtual path before inserting into Quick Access
    if (!IsValidQuickAccessDirectoryTarget(clean_dir)) {
        return false;
    }

    core::QuickAccessItem qa{};
    qa.id = qa_id;
    qa.target_path = clean_dir;
    if (auto known_name = TryResolveKnownFolderLocalizedName(clean_dir)) {
        qa.name = std::move(*known_name);
    } else {
        qa.name = ExtractStemDisplayName(clean_dir);
    }
    (void)TryQueryLocalDirectoryFileId(clean_dir, qa.volume_serial, qa.file_id);

    const size_t clamped_idx = (std::min)(insert_index, cfg.quick_access_items.size());
    cfg.quick_access_items.insert(
        cfg.quick_access_items.begin() + static_cast<ptrdiff_t>(clamped_idx),
        std::move(qa));
    cfg.quick_access_initialized = true;
    if (!config_center_->SavePinnedConfig(cfg)) {
        return false;
    }
    BroadcastPinnedChanged(static_cast<uint32_t>(events::PinTargetArea::QuickAccess));
    return true;
}

bool PinnedItemsManager::SyncPathsRenamedOrMoved(
    const std::vector<events::ShellPathMovedPair>& pairs) {
    if (config_center_ == nullptr || pairs.empty()) {
        return false;
    }

    struct NormMovePair {
        std::wstring old_norm;
        std::wstring new_norm;
        bool is_directory = true;
    };

    std::vector<NormMovePair> valid_pairs;
    valid_pairs.reserve(pairs.size());
    for (const auto& p : pairs) {
        if (p.old_path.empty() || p.new_path.empty()) {
            continue;
        }
        std::wstring old_norm = NormalizePathForKnownFolderMatch(p.old_path);
        std::wstring new_norm = NormalizePathForKnownFolderMatch(p.new_path);
        if (old_norm.empty() || new_norm.empty() ||
            old_norm == new_norm ||
            IsPathInsideRecycleBin(new_norm)) {
            continue;
        }
        valid_pairs.push_back(NormMovePair{std::move(old_norm), std::move(new_norm), p.is_directory});
    }
    if (valid_pairs.empty()) {
        return false;
    }

    // Pick at most one best matching move pair per path (exact match beats longest directory prefix),
    // preventing O(N*M) repeated normalization and chain-applying multiple pairs within one batch.
    auto find_best_match = [&](const std::wstring& path_norm,
                               bool dir_pairs_only,
                               bool& out_exact,
                               size_t& out_matched_len) -> const NormMovePair* {
        const NormMovePair* best_prefix = nullptr;
        size_t best_prefix_len = 0;
        out_exact = false;
        out_matched_len = 0;
        for (const auto& mp : valid_pairs) {
            if (dir_pairs_only && !mp.is_directory) {
                continue;
            }
            if (ArePathsEqualCaseAware(path_norm, mp.old_norm)) {
                out_exact = true;
                out_matched_len = path_norm.size();
                return &mp;
            }
            size_t matched_len = 0;
            if (mp.is_directory &&
                IsPathEqualOrDescendantCaseAware(path_norm, mp.old_norm, &matched_len) &&
                matched_len < path_norm.size()) {
                if (best_prefix == nullptr || mp.old_norm.size() > best_prefix->old_norm.size()) {
                    best_prefix = &mp;
                    best_prefix_len = matched_len;
                }
            }
        }
        out_matched_len = best_prefix_len;
        return best_prefix;
    };

    auto rebase_matched_path = [](const std::wstring& new_base,
                                  const std::wstring& path_norm,
                                  bool exact,
                                  size_t matched_len) -> std::wstring {
        if (exact) {
            return new_base;
        }
        std::wstring_view tail = std::wstring_view(path_norm).substr(matched_len);
        std::wstring out = new_base;
        if (!out.empty() && !tail.empty() && out.back() != L'\\' && tail.front() != L'\\') {
            out.push_back(L'\\');
        }
        out.append(tail);
        return out;
    };

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    bool any_changed = false;
    std::vector<std::wstring> qa_paths_to_refresh_fid;

    // 1. Quick Access (directories only: exact + longest ancestor prefix)
    if (!cfg.quick_access_items.empty()) {
        bool qa_changed = false;
        for (auto& qa : cfg.quick_access_items) {
            if (qa.target_path.empty() ||
                qa.target_path.starts_with(L"shell:") ||
                qa.target_path.starts_with(L"::{")) {
                continue;
            }
            const std::wstring qa_norm = NormalizePathForKnownFolderMatch(qa.target_path);
            bool exact = false;
            size_t matched_len = 0;
            const NormMovePair* mp = find_best_match(qa_norm, true, exact, matched_len);
            if (mp == nullptr) {
                continue;
            }
            const std::wstring updated_path =
                rebase_matched_path(mp->new_norm, qa_norm, exact, matched_len);
            if (updated_path == qa_norm) {
                continue;
            }
            qa.target_path = updated_path;
            qa.id = ComputeShortHashId(updated_path);
            if (exact) {
                const std::wstring old_stem = ExtractStemDisplayName(mp->old_norm);
                if (qa.name.empty() || EqualsPathIgnoreCase(qa.name, old_stem)) {
                    if (auto known_name = TryResolveKnownFolderLocalizedName(updated_path)) {
                        qa.name = std::move(*known_name);
                    } else {
                        qa.name = ExtractStemDisplayName(updated_path);
                    }
                }
            }
            // Clear stale FileId metadata (e.g. after cross-volume move) and re-query asynchronously if eligible.
            qa.volume_serial.clear();
            qa.file_id.clear();
            if (IsLocalFixedNonRootDirectoryPath(updated_path)) {
                qa_paths_to_refresh_fid.push_back(updated_path);
            }
            qa_changed = true;
        }
        if (qa_changed) {
            DeduplicateQuickAccessItems(cfg.quick_access_items);
            any_changed = true;
        }
    }

    // 2. Start Menu & Taskbar pinned items (folders, files, and portable EXEs; preserves item.id & icon cache)
    std::vector<std::string> dedup_removed_ids;
    auto sync_app_list = [&](std::vector<core::PinnedAppItem>& list) -> bool {
        if (list.empty()) {
            return false;
        }
        bool list_changed = false;
        for (auto& item : list) {
            if (item.type == "uwp_app" || item.type == "uri" ||
                item.target.empty() ||
                item.target.starts_with(L"shell:") ||
                item.target.starts_with(L"::{")) {
                continue;
            }
            bool wd_already_updated = false;
            const std::wstring target_norm = NormalizePathForKnownFolderMatch(item.target);
            bool target_exact = false;
            size_t target_matched_len = 0;
            const NormMovePair* target_mp =
                find_best_match(target_norm, false, target_exact, target_matched_len);
            if (target_mp != nullptr) {
                const std::wstring updated_target =
                    rebase_matched_path(
                        target_mp->new_norm, target_norm, target_exact, target_matched_len);
                if (updated_target != target_norm) {
                    item.target = updated_target;
                    if (target_exact) {
                        const std::wstring old_stem = ExtractStemDisplayName(target_mp->old_norm);
                        const std::wstring old_filename =
                            std::filesystem::path(target_mp->old_norm).filename().wstring();
                        if (!target_mp->is_directory && !item.working_dir.empty()) {
                            const std::wstring old_parent = NormalizePathForKnownFolderMatch(
                                std::filesystem::path(target_mp->old_norm).parent_path().wstring());
                            const std::wstring wd_norm = NormalizePathForKnownFolderMatch(item.working_dir);
                            if (!old_parent.empty() && ArePathsEqualCaseAware(wd_norm, old_parent)) {
                                item.working_dir = NormalizePathForKnownFolderMatch(
                                    std::filesystem::path(updated_target).parent_path().wstring());
                                wd_already_updated = true;
                            }
                        }
                        // Update display name only if user has not custom-renamed the tile.
                        if (item.type == "folder") {
                            if (item.name.empty() || EqualsPathIgnoreCase(item.name, old_stem)) {
                                if (auto known_name = TryResolveKnownFolderLocalizedName(updated_target)) {
                                    item.name = std::move(*known_name);
                                } else {
                                    item.name = ExtractStemDisplayName(updated_target);
                                }
                            }
                        } else if (item.name.empty() ||
                                   EqualsPathIgnoreCase(item.name, old_stem) ||
                                   EqualsPathIgnoreCase(item.name, old_filename)) {
                            item.name = ExtractStemDisplayName(updated_target);
                        }
                    }
                    list_changed = true;
                }
            }

            // Independently synchronize working_dir against moved/renamed directories (only if not
            // already updated by an exact file move in this same batch).
            if (!wd_already_updated &&
                !item.working_dir.empty() &&
                !item.working_dir.starts_with(L"shell:") &&
                !item.working_dir.starts_with(L"::{")) {
                const std::wstring wd_norm = NormalizePathForKnownFolderMatch(item.working_dir);
                bool wd_exact = false;
                size_t wd_matched_len = 0;
                const NormMovePair* wd_mp = find_best_match(wd_norm, true, wd_exact, wd_matched_len);
                if (wd_mp != nullptr) {
                    const std::wstring updated_wd =
                        rebase_matched_path(wd_mp->new_norm, wd_norm, wd_exact, wd_matched_len);
                    if (updated_wd != wd_norm) {
                        item.working_dir = updated_wd;
                        list_changed = true;
                    }
                }
            }
        }
        if (list_changed) {
            DeduplicatePinnedAppItems(list, dedup_removed_ids);
        }
        return list_changed;
    };

    if (sync_app_list(cfg.start_menu_items)) {
        any_changed = true;
    }
    if (sync_app_list(cfg.taskbar_items)) {
        any_changed = true;
    }

    if (!any_changed) {
        return false;
    }

    // ConfigCenter::SavePinnedConfig already publishes PinnedItemsChangedEvent for all visibly changed areas.
    if (!config_center_->SavePinnedConfig(cfg)) {
        return false;
    }
    for (const auto& rem_id : dedup_removed_ids) {
        RemoveOrphanedIconCacheIfUnused(cfg, rem_id);
    }
    if (!qa_paths_to_refresh_fid.empty()) {
        {
            std::lock_guard lock(file_id_backfill_mutex_);
            for (const auto& p : qa_paths_to_refresh_fid) {
                file_id_backfill_attempted_hashes_.erase(
                    HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(p)));
            }
        }
        for (auto& p : qa_paths_to_refresh_fid) {
            ScheduleBackfillQuickAccessFileIdAsync(std::move(p));
        }
    }
    return true;
}

bool PinnedItemsManager::SyncFolderRenamedOrMoved(
    std::wstring_view old_path,
    std::wstring_view new_path) {
    if (old_path.empty() || new_path.empty()) {
        return false;
    }
    events::ShellPathMovedPair pair{};
    pair.old_path.assign(old_path);
    pair.new_path.assign(new_path);
    pair.is_directory = true;
    return SyncPathsRenamedOrMoved({std::move(pair)});
}

void PinnedItemsManager::ScheduleBackfillQuickAccessFileIdAsync(std::wstring norm_dir_path) {
    if (norm_dir_path.empty() ||
        config_center_ == nullptr ||
        thread_pool_ == nullptr ||
        !thread_pool_->IsRunning() ||
        event_bus_ == nullptr ||
        !IsLocalFixedNonRootDirectoryPath(norm_dir_path)) {
        return;
    }
    const auto lifetime = async_lifetime_;
    if (!lifetime) {
        return;
    }
    const uint64_t path_hash =
        HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(norm_dir_path));
    {
        std::lock_guard lock(file_id_backfill_mutex_);
        if (!file_id_backfill_attempted_hashes_.insert(path_hash).second) {
            return;
        }
    }
    thread_pool_->SubmitMta([this, lifetime, path = std::move(norm_dir_path)]() {
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            !initialized_.load(std::memory_order_acquire)) {
            return;
        }
        std::string vol_hex;
        std::string fid_hex;
        if (!TryQueryLocalDirectoryFileId(path, vol_hex, fid_hex)) {
            return;
        }
        if (!lifetime->alive.load(std::memory_order_acquire) || event_bus_ == nullptr) {
            return;
        }
        event_bus_->PostCallbackToMainThread(
            [this, lifetime, path, vol_hex = std::move(vol_hex), fid_hex = std::move(fid_hex)]() mutable {
                if (!lifetime->alive.load(std::memory_order_acquire) ||
                    !initialized_.load(std::memory_order_acquire) ||
                    config_center_ == nullptr) {
                    return;
                }
                core::PinnedConfig cfg = config_center_->GetPinnedConfig();
                const uint64_t target_hash =
                    HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(path));
                bool updated = false;
                for (auto& qa : cfg.quick_access_items) {
                    const uint64_t existing_hash =
                        HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(qa.target_path));
                    if (existing_hash == target_hash) {
                        if (qa.volume_serial != vol_hex || qa.file_id != fid_hex) {
                            qa.volume_serial = vol_hex;
                            qa.file_id = fid_hex;
                            updated = true;
                        }
                        break;
                    }
                }
                if (updated) {
                    // SavePinnedConfig ignores hidden FileId metadata changes when computing UI notifications.
                    (void)config_center_->SavePinnedConfig(cfg);
                }
            });
    });
}

std::wstring PinnedItemsManager::ResolveQuickAccessTargetForOpen(
    std::wstring_view target_path) {
    std::wstring original(target_path);
    if (config_center_ == nullptr || original.empty()) {
        return original;
    }

    const std::wstring norm = NormalizePathForKnownFolderMatch(original);
    if (!IsLocalFixedNonRootDirectoryPath(norm)) {
        return original;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    if (cfg.quick_access_items.empty()) {
        return original;
    }

    const uint64_t target_hash = HashNormalizedPathFnv1a64(CanonicalizeQuickAccessCompareKey(norm));
    size_t match_idx = cfg.quick_access_items.size();
    for (size_t i = 0; i < cfg.quick_access_items.size(); ++i) {
        const uint64_t existing_hash = HashNormalizedPathFnv1a64(
            CanonicalizeQuickAccessCompareKey(cfg.quick_access_items[i].target_path));
        if (existing_hash == target_hash) {
            match_idx = i;
            break;
        }
    }
    if (match_idx >= cfg.quick_access_items.size()) {
        return original;
    }

    auto& qa = cfg.quick_access_items[match_idx];
    const DWORD attrs =
        ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(norm).c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        // Lazily backfill FileId metadata off the UI thread without disrupting UI (deduplicated per session).
        if (qa.volume_serial.empty() || qa.file_id.empty()) {
            ScheduleBackfillQuickAccessFileIdAsync(norm);
        }
        return original;
    }

    if (qa.volume_serial.empty() || qa.file_id.empty()) {
        return original;
    }

    auto resolved = TryResolveLocalDirectoryByFileId(norm, qa.volume_serial, qa.file_id);
    if (!resolved.has_value() || *resolved == norm) {
        return original;
    }

    const std::wstring old_leaf = ExtractStemDisplayName(norm);
    std::wstring healed_path = std::move(*resolved);
    qa.target_path = healed_path;
    qa.id = ComputeShortHashId(healed_path);
    if (qa.name.empty() || EqualsPathIgnoreCase(qa.name, old_leaf)) {
        if (auto known_name = TryResolveKnownFolderLocalizedName(healed_path)) {
            qa.name = std::move(*known_name);
        } else {
            qa.name = ExtractStemDisplayName(healed_path);
        }
    }

    DeduplicateQuickAccessItems(cfg.quick_access_items);
    // SavePinnedConfig automatically publishes PinnedItemsChangedEvent(QuickAccess) once.
    (void)config_center_->SavePinnedConfig(cfg);
    return healed_path;
}

bool PinnedItemsManager::SetPinnedItemRunAsAdmin(
    events::PinTargetArea area,
    std::string_view item_id,
    bool run_as_admin) {
    if (item_id.empty() || config_center_ == nullptr) {
        return false;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    auto& list = (area == events::PinTargetArea::Taskbar)
                     ? cfg.taskbar_items
                     : cfg.start_menu_items;
    bool found = false;
    for (auto& item : list) {
        if (item.id == item_id) {
            item.run_as_admin = run_as_admin;
            found = true;
            break;
        }
    }

    if (!found || !config_center_->SavePinnedConfig(cfg)) {
        return false;
    }

    BroadcastPinnedChanged(static_cast<uint32_t>(area));
    return true;
}

bool PinnedItemsManager::LaunchPinnedItem(
    const core::PinnedAppItem& item,
    bool force_admin,
    HMONITOR target_monitor) {
    if (IsControlPanelVirtualPath(item.target) ||
        (IsControlPanelAumid(item.aumid) &&
         (item.target.empty() ||
          EndsWithIgnoreCase(item.target, L"\\explorer.exe") ||
          EndsWithIgnoreCase(item.target, L"/explorer.exe") ||
          EqualsCaseInsensitiveAsciiW(item.target, L"explorer.exe")))) {
        LaunchRequest req{};
        req.kind = LaunchTargetKind::Win32App;
        req.target = L"control.exe";
        req.arguments = item.args;
        req.run_as_admin = force_admin || item.run_as_admin;
        req.target_monitor = target_monitor;
        ProcessLauncher::LaunchAsync(std::move(req));
        return true;
    }

    if (IsSettingsTargetOrAumid(item.aumid) || IsSettingsTargetOrAumid(item.target)) {
        if (event_bus_ != nullptr) {
            HMONITOR resolved_mon = target_monitor;
            if (resolved_mon == nullptr) {
                POINT pt{};
                ::GetCursorPos(&pt);
                resolved_mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            }
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = resolved_mon;
            if (event_bus_->IsMainThread()) {
                event_bus_->Publish(ev);
            } else {
                event_bus_->PostToMainThread(std::move(ev));
            }
            return true;
        }
        return false;
    }

    if (IsFileManagerAumid(item.aumid) || IsHostExecutablePath(item.target)) {
        if (event_bus_ != nullptr) {
            events::RequestNavigateAndSelectEvent nav{};
            if (item.type == "folder" && !item.target.empty() &&
                !IsHostExecutablePath(item.target) && !IsExplorerExecutablePath(item.target)) {
                if (item.target == kVirtualPathUserFiles || item.target == kClsidUserFiles) {
                    nav.folderOrVirtualPath = ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
                } else {
                    nav.folderOrVirtualPath = item.target;
                }
            }
            nav.openInNewTab = true;
            nav.preferredMonitor = target_monitor;
            if (event_bus_->IsMainThread()) {
                event_bus_->Publish(nav);
            } else {
                event_bus_->PostToMainThread(std::move(nav));
            }
            return true;
        }
        return false;
    }

    if (item.type == "folder") {
        if (event_bus_ != nullptr) {
            events::RequestNavigateAndSelectEvent nav{};
            if (item.target == kVirtualPathUserFiles || item.target == kClsidUserFiles) {
                nav.folderOrVirtualPath = ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
            } else {
                nav.folderOrVirtualPath = item.target;
            }
            nav.openInNewTab = true;
            nav.preferredMonitor = target_monitor;
            if (event_bus_->IsMainThread()) {
                event_bus_->Publish(nav);
            } else {
                event_bus_->PostToMainThread(std::move(nav));
            }
            return true;
        }
        return false;
    }

    LaunchRequest req{};
    req.kind = ParseLaunchTargetKind(item.type);
    req.target = (req.kind == LaunchTargetKind::UwpApp && !item.aumid.empty())
                     ? item.aumid
                     : item.target;
    req.arguments = item.args;
    req.working_dir = item.working_dir;
    req.run_as_admin = force_admin || item.run_as_admin;
    req.target_monitor = target_monitor;

    ProcessLauncher::LaunchAsync(std::move(req));
    return true;
}

void PinnedItemsManager::LaunchPinnedItemWithSelfHealing(
    events::PinTargetArea area,
    const core::PinnedAppItem& item,
    bool force_admin,
    HMONITOR target_monitor) {
    if (area == events::PinTargetArea::QuickAccess) {
        (void)LaunchPinnedItem(item, force_admin, target_monitor);
        return;
    }

    if (target_monitor == nullptr) {
        POINT pt{};
        if (::GetCursorPos(&pt) != FALSE) {
            target_monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        }
    }

    auto lifetime = async_lifetime_;
    core::PinnedAppItem item_copy = item;
    core::EventBus* bus = event_bus_;

    auto launch_or_heal = [this, lifetime, area, item_copy = std::move(item_copy), force_admin, target_monitor, bus]() {
        if (lifetime == nullptr || !lifetime->alive.load(std::memory_order_acquire) ||
            !initialized_.load(std::memory_order_acquire)) {
            return;
        }

        const LaunchTargetKind kind = ParseLaunchTargetKind(item_copy.type);
        const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(item_copy.target);
        const bool is_drive_path =
            expanded.size() >= 3 && std::iswalpha(expanded[0]) != 0 &&
            expanded[1] == L':' && (expanded[2] == L'\\' || expanded[2] == L'/');
        const bool is_local_checkable =
            (kind == LaunchTargetKind::Win32App || kind == LaunchTargetKind::FolderPath) &&
            is_drive_path &&
            !IconExtractionPipeline::AnalyzePathRemoteCharacteristics(expanded).is_remote;

        if (is_local_checkable && !ProcessLauncher::TargetExists(item_copy.target, kind)) {
            if (bus != nullptr && !bus->IsMainThread()) {
                bus->PostCallbackToMainThread([this, lifetime, area, item_copy, force_admin]() {
                    if (lifetime != nullptr && lifetime->alive.load(std::memory_order_acquire) &&
                        initialized_.load(std::memory_order_acquire)) {
                        ShowMissingPinnedTargetSelfHealingDialog(area, item_copy, force_admin);
                    }
                });
            } else {
                ShowMissingPinnedTargetSelfHealingDialog(area, item_copy, force_admin);
            }
            return;
        }

        (void)LaunchPinnedItem(item_copy, force_admin, target_monitor);
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(launch_or_heal));
    } else {
        launch_or_heal();
    }
}

void PinnedItemsManager::ShowMissingPinnedTargetSelfHealingDialog(
    events::PinTargetArea area,
    const core::PinnedAppItem& item,
    bool force_admin) {
    if (missing_target_dialog_open_) {
        return;
    }
    missing_target_dialog_open_ = true;
    struct ScopedDialogFlagReset {
        bool& flag;
        ~ScopedDialogFlagReset() { flag = false; }
    } dialog_guard{missing_target_dialog_open_};

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool is_folder = (item.type == "folder");
    ui::MessageDialogRequest dlg{};
    // Keep modal unowned so transient TOPMOST flyouts/taskbar never own or trap the dialog.
    dlg.owner_hwnd = nullptr;
    dlg.tone = ui::MessageDialogTone::Warning;
    dlg.title = is_en ? L"Target Not Found" : std::wstring(ZhUiC(L"找不到目标项目"));
    dlg.message = is_folder
        ? (is_en
               ? L"The target folder for this pinned shortcut could not be found. It may have been moved, renamed, or deleted."
               : std::wstring(ZhUiC(L"无法找到该固定快捷方式指向的目标文件夹，该文件夹可能已被移动、重命名或删除。")))
        : (is_en
               ? L"The target file for this pinned shortcut could not be found. It may have been moved, renamed, or uninstalled."
               : std::wstring(ZhUiC(L"无法找到该固定快捷方式指向的目标文件，该项目可能已被移动、重命名或卸载。")));
    dlg.detail_box = item.target;
    dlg.detail_monospace = true;
    dlg.buttons = {
        {IDYES, is_en ? L"Unpin" : std::wstring(ZhUiC(L"取消固定")), ui::MessageDialogButtonStyle::Primary},
        {IDNO, is_en ? L"Browse..." : std::wstring(ZhUiC(L"重新定位...")), ui::MessageDialogButtonStyle::Secondary},
        {IDCANCEL, is_en ? L"Keep" : std::wstring(ZhUiC(L"保留")), ui::MessageDialogButtonStyle::Secondary},
    };
    dlg.default_button_id = IDYES;
    dlg.cancel_button_id = IDCANCEL;

    const int choice = ui::MessageDialogWindow::ShowModal(dlg).button_id;

    if (choice == IDYES) {
        (void)UnpinItem(area, FileSystemUtils::Utf8ToWide(item.id));
        return;
    }

    if (choice != IDNO) {
        return;
    }

    std::wstring picked_path;
    if (is_folder) {
        Microsoft::WRL::ComPtr<IFileOpenDialog> folder_dlg;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_FileOpenDialog,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&folder_dlg))) &&
            folder_dlg) {
            DWORD opts = 0;
            if (SUCCEEDED(folder_dlg->GetOptions(&opts))) {
                (void)folder_dlg->SetOptions(
                    opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
            }
            if (SUCCEEDED(folder_dlg->Show(nullptr))) {
                Microsoft::WRL::ComPtr<IShellItem> result_item;
                if (SUCCEEDED(folder_dlg->GetResult(&result_item)) && result_item) {
                    PWSTR raw_path = nullptr;
                    if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &raw_path)) &&
                        raw_path != nullptr) {
                        picked_path.assign(raw_path);
                        ::CoTaskMemFree(raw_path);
                    }
                }
            }
        }
    } else {
        wchar_t file_buf[MAX_PATH * 2]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = nullptr;
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = static_cast<DWORD>(std::size(file_buf));
        const Language cur_lang = I18n::GetLanguage();
        ofn.lpstrFilter = (cur_lang == Language::EnUS)
                              ? L"Applications (*.exe)\0*.exe\0All Files (*.*)\0*.*\0"
                              : ((cur_lang == Language::ZhTW)
                                     ? L"應用程式 (*.exe)\0*.exe\0所有檔案 (*.*)\0*.*\0"
                                     : L"应用程序 (*.exe)\0*.exe\0所有文件 (*.*)\0*.*\0");
        const bool is_exe_target = EndsWithIgnoreCase(item.target, L".exe");
        ofn.nFilterIndex = is_exe_target ? 1 : 2;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR |
                    OFN_EXPLORER | OFN_NODEREFERENCELINKS;

        if (::GetOpenFileNameW(&ofn) != FALSE && file_buf[0] != L'\0') {
            picked_path.assign(file_buf);
        }
    }

    if (picked_path.empty()) {
        return;
    }

    const auto updated_item = RelocatePinnedItem(area, item.id, picked_path);
    if (updated_item.has_value()) {
        (void)LaunchPinnedItem(*updated_item, force_admin);
    } else {
        ui::MessageDialogRequest err_dlg{};
        err_dlg.owner_hwnd = nullptr;
        err_dlg.tone = ui::MessageDialogTone::Warning;
        err_dlg.title = is_en ? L"Relocation Failed" : std::wstring(ZhUiC(L"重新定位失败"));
        err_dlg.message = is_en
            ? L"The selected target is invalid or incompatible with this pinned item."
            : std::wstring(ZhUiC(L"所选目标无效或与该固定项目类型不兼容，未能更新。"));
        err_dlg.detail_box = picked_path;
        err_dlg.detail_monospace = true;
        err_dlg.buttons = {
            {IDOK, is_en ? L"OK" : std::wstring(ZhUiC(L"确定")), ui::MessageDialogButtonStyle::Primary},
        };
        err_dlg.default_button_id = IDOK;
        err_dlg.cancel_button_id = IDOK;
        (void)ui::MessageDialogWindow::ShowModal(err_dlg);
    }
}

void PinnedItemsManager::RequestStartMenuTexturesOnDemand(
    uint32_t target_size_px,
    core::TextureResourcePool::TextureReadyCallback on_each_ready) {
    if (texture_pool_ == nullptr || config_center_ == nullptr) {
        return;
    }

    const auto items = GetStartMenuItems();
    if (items.empty()) {
        return;
    }

    std::vector<std::pair<uint64_t, std::filesystem::path>> batch;
    batch.reserve(items.size());

    for (const auto& item : items) {
        if (EqualsCaseInsensitiveAsciiW(item.target, kVirtualPathRecycleBin) ||
            EqualsCaseInsensitiveAsciiW(item.target, kClsidRecycleBin)) {
            continue; // Recycle Bin renders dynamically based on live empty/full state
        }
        std::filesystem::path png_path = ResolveCachedIconFullPath(item);
        if (png_path.empty()) {
            continue;
        }
        const uint64_t key = core::TextureResourcePool::ComputeTextureKey(
            FileSystemUtils::Utf8ToWide(item.id), target_size_px);
        batch.emplace_back(key, std::move(png_path));
    }

    for (const auto& [key, png_path] : batch) {
        if (key == 0 || png_path.empty() || texture_pool_->FindTexture(key) != nullptr) {
            continue;
        }
        (void)texture_pool_->RequestFileTextureAsync(
            key,
            png_path,
            target_size_px,
            target_size_px,
            core::TextureCacheTier::AppIconLru,
            on_each_ready);
    }
}

void PinnedItemsManager::EnsureMissingIconCachesBakedAsync() {
    if (config_center_ == nullptr) {
        return;
    }

    const core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    const std::filesystem::path icons_dir = config_center_->GetIconsCacheDir();

    struct MissingTask {
        std::string id;
        std::wstring target_or_aumid;
        bool is_uwp = false;
        std::filesystem::path output_png;
        uint32_t area_mask = 0;
    };

    std::vector<MissingTask> missing_tasks;

    auto collect_missing = [&](const std::vector<core::PinnedAppItem>& list, events::PinTargetArea area) {
        for (const auto& item : list) {
            if (item.id.empty()) {
                continue;
            }
            const std::filesystem::path png_path = ResolveCachedIconFullPath(item);
            if (png_path.empty()) {
                continue;
            }
            std::error_code ec;
            if (!std::filesystem::exists(png_path, ec)) {
                MissingTask task{};
                task.id = item.id;
                task.is_uwp = (item.type == "uwp_app");
                task.target_or_aumid = (task.is_uwp && !item.aumid.empty()) ? item.aumid : item.target;
                task.output_png = png_path;
                task.area_mask = static_cast<uint32_t>(area);
                if (!task.target_or_aumid.empty()) {
                    missing_tasks.push_back(std::move(task));
                }
            }
        }
    };

    collect_missing(cfg.start_menu_items, events::PinTargetArea::StartMenu);
    collect_missing(cfg.taskbar_items, events::PinTargetArea::Taskbar);

    if (missing_tasks.empty()) {
        return;
    }

    auto lifetime = async_lifetime_;
    auto worker = [this, lifetime, icons_dir, tasks = std::move(missing_tasks)]() {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        (void)FileSystemUtils::EnsureDirectoryExists(icons_dir);
        uint32_t baked_mask = 0;
        for (const auto& t : tasks) {
            if (!lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            if (IconExtractionPipeline::Bake256PngToCacheFile(
                    t.target_or_aumid, t.is_uwp, t.output_png)
                    .IsOk()) {
                baked_mask |= t.area_mask;
            }
        }
        if (baked_mask != 0 && lifetime->alive.load(std::memory_order_acquire)) {
            BroadcastPinnedChanged(baked_mask);
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
}

std::optional<std::wstring> PinnedItemsManager::TryResolveKnownFolderLocalizedName(
    std::wstring_view folder_path) {
    const std::wstring trimmed = TrimQuotesAndSpaces(folder_path);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(trimmed);
    if (EqualsCaseInsensitiveAsciiW(stripped, kVirtualPathDesktop)) {
        return std::wstring(TrZhEn(L"桌面", L"Desktop"));
    }
    if (StartsWithIgnoreCase(stripped, L"shell:") || stripped.starts_with(L"::{")) {
        return std::nullopt;
    }

    const std::wstring norm_query = NormalizePathForKnownFolderMatch(stripped);
    if (norm_query.size() <= 3) {
        // Never treat bare drive roots (e.g. "D:\") as a localized Known Folder alias.
        return std::nullopt;
    }

    struct KnownFolderEntry {
        std::wstring norm_path;
        uint64_t path_hash = 0;
        std::wstring_view zh_cn;
        std::wstring_view en_us;
    };

    static const std::array<KnownFolderEntry, 6> s_known_folders = []() {
        auto make_entry = [](const KNOWNFOLDERID& rfid,
                             std::wstring_view zh,
                             std::wstring_view en) -> KnownFolderEntry {
            KnownFolderEntry e{};
            e.zh_cn = zh;
            e.en_us = en;
            std::wstring norm =
                NormalizePathForKnownFolderMatch(QueryKnownFolderForQuickAccess(rfid));
            if (norm.size() > 3) {
                e.path_hash = HashNormalizedPathFnv1a64(norm);
                e.norm_path = std::move(norm);
            }
            return e;
        };
        return std::array<KnownFolderEntry, 6>{{
            make_entry(FOLDERID_Desktop, L"桌面", L"Desktop"),
            make_entry(FOLDERID_Downloads, L"下载", L"Downloads"),
            make_entry(FOLDERID_Documents, L"文档", L"Documents"),
            make_entry(FOLDERID_Pictures, L"图片", L"Pictures"),
            make_entry(FOLDERID_Music, L"音乐", L"Music"),
            make_entry(FOLDERID_Videos, L"视频", L"Videos"),
        }};
    }();

    const uint64_t query_hash = HashNormalizedPathFnv1a64(norm_query);
    for (const auto& kf : s_known_folders) {
        if (!kf.norm_path.empty() &&
            kf.path_hash == query_hash &&
            kf.norm_path.size() == norm_query.size() &&
            ::_wcsicmp(kf.norm_path.c_str(), norm_query.c_str()) == 0) {
            return std::wstring(TrZhEn(kf.zh_cn, kf.en_us));
        }
    }
    return std::nullopt;
}

core::PinnedAppItem PinnedItemsManager::UnpackAndDecoupleTarget(
    std::wstring_view raw_path_or_aumid,
    std::wstring_view explicit_display_name) {
    core::PinnedAppItem item{};
    if (raw_path_or_aumid.empty()) {
        return item;
    }

    std::wstring clean_input = TrimQuotesAndSpaces(
        FileSystemUtils::StripExtendedLengthPrefix(raw_path_or_aumid));
    if (clean_input.find(L'%') != std::wstring::npos) {
        clean_input = TrimQuotesAndSpaces(
            FileSystemUtils::StripExtendedLengthPrefix(
                ProcessLauncher::ExpandEnvStrings(clean_input)));
    }
    if (clean_input.empty()) {
        return item;
    }
    item.name = explicit_display_name.empty()
                    ? ExtractStemDisplayName(clean_input)
                    : std::wstring(explicit_display_name);

    if (IsFileManagerAumid(clean_input)) {
        item.type = "folder";
        item.target = std::wstring(kVirtualPathThisPc);
        item.aumid = kFileManagerAumid;
        if (explicit_display_name.empty()) {
            item.name = ExtractStemDisplayName(kVirtualPathThisPc);
        }
        item.id = ComputeShortHashId(item.target);
        item.icon_cache = L"cache/icons/" + FileSystemUtils::Utf8ToWide(item.id) + L".png";
        return item;
    }

    if (IsSettingsTargetOrAumid(clean_input)) {
        item.type = "uri";
        item.target = std::wstring(kSettingsTargetUri);
        item.aumid = kSettingsAumid;
        if (explicit_display_name.empty()) {
            item.name = ExtractStemDisplayName(kSettingsTargetUri);
        }
        item.id = ComputeShortHashId(item.target);
        item.icon_cache = L"cache/icons/" + FileSystemUtils::Utf8ToWide(item.id) + L".png";
        return item;
    }

    // 1. .lnk binary shortcut -> pure in-memory [MS-SHLLINK] unpacking (zero COM / zero SMB touch)
    if (EndsWithIgnoreCase(clean_input, L".lnk")) {
        ParsedBinaryLnk parsed{};
        if (IconExtractionPipeline::ParseLnkBinaryInMemory(clean_input, parsed)) {
            item.target = TrimQuotesAndSpaces(parsed.target_path);
            if (item.target.find(L'%') != std::wstring::npos) {
                item.target = TrimQuotesAndSpaces(ProcessLauncher::ExpandEnvStrings(item.target));
            }
            item.args = parsed.arguments;
            item.working_dir = TrimQuotesAndSpaces(parsed.working_dir);
            if (item.working_dir.find(L'%') != std::wstring::npos) {
                item.working_dir = TrimQuotesAndSpaces(ProcessLauncher::ExpandEnvStrings(item.working_dir));
            }
            item.aumid = parsed.aumid;
            item.run_as_admin = parsed.run_as_admin;
        }

        // Detect UWP shortcuts disguised as "explorer.exe shell:AppsFolder\<AUMID>" or "shell:AppsFolder\<AUMID>"
        if (item.aumid.empty()) {
            const std::wstring direct_apps_aumid = TryExtractAppsFolderAumid(item.target);
            if (!direct_apps_aumid.empty()) {
                item.aumid = direct_apps_aumid;
                item.target.clear();
            } else if (EndsWithIgnoreCase(item.target, L"explorer.exe")) {
                const std::wstring arg_apps_aumid = TryExtractAppsFolderAumid(item.args);
                if (!arg_apps_aumid.empty()) {
                    item.aumid = arg_apps_aumid;
                    item.target.clear();
                    item.args.clear();
                }
            }
        }

        if (item.target.empty() && !item.aumid.empty()) {
            if (IsControlPanelAumid(item.aumid)) {
                item.type = "win32_app";
                item.target = std::wstring(kVirtualPathControlPanel);
                item.aumid = kControlPanelAumid;
            } else if (IsFileManagerAumid(item.aumid)) {
                item.type = "folder";
                item.target = std::wstring(kVirtualPathThisPc);
                item.aumid = kFileManagerAumid;
            } else {
                item.type = "uwp_app";
                item.target = item.aumid;
            }
        } else if (!item.target.empty()) {
            item.target = CanonicalizeVirtualShellPath(item.target);
            if (IsControlPanelVirtualPath(item.target) ||
                (IsControlPanelExecutablePath(item.target) && item.args.empty())) {
                item.type = "win32_app";
                item.target = std::wstring(kVirtualPathControlPanel);
                item.aumid = kControlPanelAumid;
            } else if (StartsWithIgnoreCase(item.target, L"shell:") || item.target.starts_with(L"::{")) {
                item.type = "folder";
                if (item.target == kVirtualPathThisPc || item.target == kClsidThisPc) {
                    item.aumid = kFileManagerAumid;
                }
            } else {
                const bool is_remote =
                    parsed.target_is_remote ||
                    IconExtractionPipeline::AnalyzePathRemoteCharacteristics(item.target).is_remote;
                bool is_dir = (parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (!is_dir && !is_remote && parsed.file_attributes == 0) {
                    const DWORD attrs = ::GetFileAttributesW(
                        FileSystemUtils::ToExtendedLengthPath(item.target).c_str());
                    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        is_dir = true;
                    }
                }
                if (is_dir) {
                    item.type = "folder";
                } else {
                    item.type = "win32_app";
                    if (item.working_dir.empty() && !is_remote) {
                        item.working_dir = ProcessLauncher::ResolveWorkingDirectory(item.target, L"");
                    }
                }
            }
        } else {
            item.type = "win32_app";
            item.target = clean_input;
        }
    }
    // 2. .url internet / Steam shortcut -> bounded 64KB in-memory INI parser (never invokes url.dll)
    else if (EndsWithIgnoreCase(clean_input, L".url")) {
        ParsedUrlShortcut parsed_url{};
        const bool ok = IconExtractionPipeline::ParseUrlFileBounded(clean_input, parsed_url);
        item.type = "uri";
        item.target = (ok && !parsed_url.url.empty()) ? parsed_url.url : clean_input;
    }
    // 3. Check if input is shell:AppsFolder\<AUMID> or virtual shell folder / CLSID
    else if (StartsWithIgnoreCase(clean_input, L"shell:") || clean_input.starts_with(L"::{")) {
        const std::wstring apps_aumid = TryExtractAppsFolderAumid(clean_input);
        if (!apps_aumid.empty()) {
            if (IsControlPanelAumid(apps_aumid)) {
                item.type = "win32_app";
                item.target = std::wstring(kVirtualPathControlPanel);
                item.aumid = kControlPanelAumid;
            } else {
                item.type = "uwp_app";
                item.aumid = apps_aumid;
                item.target = apps_aumid;
            }
        } else {
            const std::wstring canon_virtual = CanonicalizeVirtualShellPath(clean_input);
            item.target = canon_virtual;
            if (IsControlPanelVirtualPath(canon_virtual)) {
                item.type = "win32_app";
                item.target = std::wstring(kVirtualPathControlPanel);
                item.aumid = kControlPanelAumid;
            } else {
                item.type = "folder";
                if (canon_virtual == kVirtualPathThisPc || canon_virtual == kClsidThisPc) {
                    item.aumid = kFileManagerAumid;
                }
            }
        }
    }
    // 4. Check if input is a URI scheme (e.g., "ms-settings:...", "https://...", "steam://..."),
    //    evaluated before UWP '!' check so URLs containing '#!' stay typed as "uri".
    else if (clean_input.find(L':') != std::wstring::npos &&
             clean_input.find(L":\\") == std::wstring::npos &&
             !(clean_input.size() >= 2 && std::iswalpha(clean_input[0]) != 0 && clean_input[1] == L':' &&
               (clean_input.size() == 2 || clean_input[2] == L'/')) &&
             !clean_input.starts_with(L"\\\\") &&
             !clean_input.starts_with(L"//")) {
        item.type = "uri";
        item.target = clean_input;
    }
    // 5. Check if input is a UWP AUMID (contains '!')
    else if (clean_input.find(L'!') != std::wstring::npos &&
             clean_input.find(L":\\") == std::wstring::npos &&
             !clean_input.starts_with(L"\\\\")) {
        item.type = "uwp_app";
        item.aumid = clean_input;
        item.target = clean_input;
    }
    // 6. Physical file or folder on disk (including drive roots like "C:\" or "C:")
    else {
        item.target = CanonicalizeVirtualShellPath(ProcessLauncher::ExpandEnvStrings(clean_input));
        if (IsControlPanelVirtualPath(item.target) ||
            (IsControlPanelExecutablePath(item.target) && item.args.empty())) {
            item.target = std::wstring(kVirtualPathControlPanel);
            item.type = "win32_app";
            item.aumid = kControlPanelAumid;
        } else {
            const bool is_drive_root =
                item.target.size() == 3 && std::iswalpha(item.target[0]) != 0 &&
                item.target[1] == L':' && (item.target[2] == L'\\' || item.target[2] == L'/');
            const bool is_remote =
                IconExtractionPipeline::AnalyzePathRemoteCharacteristics(item.target).is_remote;
            bool is_dir = is_drive_root;
            if (!is_dir && !is_remote) {
                const DWORD attrs = ::GetFileAttributesW(
                    FileSystemUtils::ToExtendedLengthPath(item.target).c_str());
                is_dir = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
            }
            if (is_dir) {
                item.type = "folder";
            } else {
                item.type = "win32_app";
                if (!is_remote) {
                    item.working_dir = ProcessLauncher::ResolveWorkingDirectory(item.target, L"");
                }
            }
        }
    }

    const std::wstring& primary_basis = !item.target.empty() ? item.target : item.aumid;
    const std::wstring hash_basis =
        item.args.empty() ? primary_basis : (primary_basis + L"|" + item.args);
    item.id = ComputeShortHashId(hash_basis);
    item.icon_cache = L"cache/icons/" + FileSystemUtils::Utf8ToWide(item.id) + L".png";
    return item;
}

void PinnedItemsManager::RepairLegacyFileManagerPinnedItems() {
    if (config_center_ == nullptr) {
        return;
    }

    core::PinnedConfig cfg = config_center_->GetPinnedConfig();
    const std::string canonical_id = ComputeShortHashId(kVirtualPathThisPc);
    const std::wstring canonical_icon_cache =
        L"cache/icons/" + FileSystemUtils::Utf8ToWide(canonical_id) + L".png";
    std::vector<std::string> replaced_old_ids;
    bool modified = false;

    auto repair_list = [&](std::vector<core::PinnedAppItem>& list) {
        bool has_canonical = false;
        for (const auto& item : list) {
            if (item.id == canonical_id ||
                (item.type == "folder" &&
                 (item.target == kVirtualPathThisPc || item.target == kClsidThisPc))) {
                has_canonical = true;
                break;
            }
        }

        for (auto it = list.begin(); it != list.end();) {
            const bool is_broken_fm =
                (IsFileManagerAumid(it->aumid) &&
                 (it->type != "folder" ||
                  IsHostExecutablePath(it->target) ||
                  IsExplorerExecutablePath(it->target))) ||
                (IsHostExecutablePath(it->target) && it->args.empty());
            if (!is_broken_fm) {
                ++it;
                continue;
            }

            if (!it->id.empty() && it->id != canonical_id) {
                replaced_old_ids.push_back(it->id);
            }
            modified = true;

            if (has_canonical) {
                it = list.erase(it);
                continue;
            }

            it->id = canonical_id;
            it->type = "folder";
            it->aumid = kFileManagerAumid;
            it->target = std::wstring(kVirtualPathThisPc);
            it->args.clear();
            it->working_dir.clear();
            it->icon_cache = canonical_icon_cache;
            if (it->name.empty() ||
                EqualsCaseInsensitiveAsciiW(it->name, L"LiteShell") ||
                EqualsCaseInsensitiveAsciiW(it->name, L"LiteShell.Host")) {
                it->name = ExtractStemDisplayName(kVirtualPathThisPc);
            }
            has_canonical = true;
            ++it;
        }
    };

    repair_list(cfg.taskbar_items);
    repair_list(cfg.start_menu_items);

    if (!modified) {
        return;
    }

    if (config_center_->SavePinnedConfig(cfg)) {
        for (const auto& old_id : replaced_old_ids) {
            RemoveOrphanedIconCacheIfUnused(cfg, old_id);
        }
    }
}

void PinnedItemsManager::ScheduleOneTimeStartMenuMigrationIfNeeded() {
    if (config_center_ == nullptr) {
        return;
    }

    const std::filesystem::path state_dir = config_center_->GetStateDir();
    if (state_dir.empty()) {
        return;
    }

    const std::filesystem::path sm_flag_path = state_dir / kStartMenuMigratedFlagFileName;
    const std::filesystem::path tb_flag_path = state_dir / kTaskbarMigratedFlagFileName;
    const std::filesystem::path snapshot_path = state_dir / kWin11StartLayoutSnapshotFileName;

    std::error_code ec;
    const bool sm_flag_exists = std::filesystem::exists(sm_flag_path, ec);
    if (sm_flag_exists && std::filesystem::exists(snapshot_path, ec)) {
        std::filesystem::remove(snapshot_path, ec);
    }
    const bool tb_flag_exists = std::filesystem::exists(tb_flag_path, ec);

    const core::PinnedConfig existing_cfg = config_center_->GetPinnedConfig();

    bool need_start_menu = false;
    if (!sm_flag_exists) {
        if (!existing_cfg.start_menu_items.empty()) {
            (void)FileSystemUtils::EnsureDirectoryExists(state_dir);
            (void)FileSystemUtils::WriteTextFileAtomic(sm_flag_path, "1\n");
            if (std::filesystem::exists(snapshot_path, ec)) {
                std::filesystem::remove(snapshot_path, ec);
            }
        } else {
            need_start_menu = true;
        }
    }

    bool need_taskbar = false;
    if (!tb_flag_exists) {
        if (!existing_cfg.taskbar_items.empty()) {
            (void)FileSystemUtils::EnsureDirectoryExists(state_dir);
            (void)FileSystemUtils::WriteTextFileAtomic(tb_flag_path, "1\n");
        } else {
            need_taskbar = true;
        }
    }

    if (!need_start_menu && !need_taskbar) {
        return;
    }

    const std::filesystem::path icons_dir = config_center_->GetIconsCacheDir();
    auto lifetime = async_lifetime_;

    auto worker = [this,
                   lifetime,
                   state_dir,
                   sm_flag_path,
                   tb_flag_path,
                   snapshot_path,
                   icons_dir,
                   need_start_menu,
                   need_taskbar]() {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::vector<MigratedPinnedEntry> migrated_sm;
        if (need_start_menu) {
            migrated_sm = Win11StartMenuMigrator::CollectPinnedItems(snapshot_path);
        }

        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::vector<MigratedPinnedEntry> migrated_tb;
        if (need_taskbar) {
            migrated_tb = Win11StartMenuMigrator::CollectTaskbarPinnedItems();
        }

        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        // Apply both Start Menu and Taskbar migrations in a single atomic SavePinnedConfig
        // to avoid any read-modify-write race on pinned.toml.
        uint32_t saved_area_mask = 0u;
        bool saved_sm = false;
        bool saved_tb = false;
        if (!migrated_sm.empty() || !migrated_tb.empty()) {
            core::PinnedConfig cfg = config_center_->GetPinnedConfig();
            bool modified = false;
            if (need_start_menu && !migrated_sm.empty() && cfg.start_menu_items.empty()) {
                cfg.start_menu_items.reserve(migrated_sm.size());
                for (const auto& entry : migrated_sm) {
                    cfg.start_menu_items.push_back(entry.item);
                }
                saved_sm = true;
                modified = true;
            }
            if (need_taskbar && !migrated_tb.empty() && cfg.taskbar_items.empty()) {
                cfg.taskbar_items.reserve(migrated_tb.size());
                for (const auto& entry : migrated_tb) {
                    cfg.taskbar_items.push_back(entry.item);
                }
                saved_tb = true;
                modified = true;
            }
            if (modified && config_center_->SavePinnedConfig(cfg)) {
                if (saved_sm) {
                    saved_area_mask |= static_cast<uint32_t>(events::PinTargetArea::StartMenu);
                }
                if (saved_tb) {
                    saved_area_mask |= static_cast<uint32_t>(events::PinTargetArea::Taskbar);
                }
            } else {
                saved_sm = false;
                saved_tb = false;
            }
        }

        (void)FileSystemUtils::EnsureDirectoryExists(state_dir);
        if (need_start_menu) {
            (void)FileSystemUtils::WriteTextFileAtomic(sm_flag_path, "1\n");
        }
        if (need_taskbar) {
            (void)FileSystemUtils::WriteTextFileAtomic(tb_flag_path, "1\n");
        }

        if (saved_area_mask == 0u || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        // Notify UI immediately so migrated Taskbar/Start Menu items appear before icon baking finishes.
        BroadcastPinnedChanged(saved_area_mask);

        (void)FileSystemUtils::EnsureDirectoryExists(icons_dir);
        std::unordered_set<std::string> baked_ids;
        bool baked_any = false;

        auto bake_entries = [&](const std::vector<MigratedPinnedEntry>& entries) {
            for (const auto& entry : entries) {
                if (!lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (entry.item.id.empty() || !baked_ids.insert(entry.item.id).second) {
                    continue;
                }
                const std::filesystem::path output_png = ResolveCachedIconFullPath(entry.item);
                if (output_png.empty()) {
                    continue;
                }
                std::error_code f_ec;
                if (std::filesystem::exists(output_png, f_ec)) {
                    continue;
                }

                bool ok = false;
                if (!entry.preferred_icon_source.empty()) {
                    ok = IconExtractionPipeline::Bake256PngToCacheFile(
                             entry.preferred_icon_source,
                             entry.preferred_icon_is_uwp,
                             output_png)
                             .IsOk();
                }
                if (!ok) {
                    const bool fallback_uwp = (entry.item.type == "uwp_app");
                    const std::wstring& fallback_src =
                        (fallback_uwp && !entry.item.aumid.empty()) ? entry.item.aumid : entry.item.target;
                    if (!fallback_src.empty() && fallback_src != entry.preferred_icon_source) {
                        ok = IconExtractionPipeline::Bake256PngToCacheFile(
                                 fallback_src, fallback_uwp, output_png)
                                 .IsOk();
                    }
                }
                if (ok) {
                    baked_any = true;
                }
            }
        };

        if (saved_tb) {
            bake_entries(migrated_tb);
        }
        if (saved_sm) {
            bake_entries(migrated_sm);
        }

        if (baked_any && lifetime->alive.load(std::memory_order_acquire)) {
            BroadcastPinnedChanged(saved_area_mask);
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
}

void PinnedItemsManager::HandlePinMutationEvent(const events::RequestPinItemMutationEvent& ev) {
    switch (ev.action) {
        case events::PinAction::Pin:
            (void)PinItem(ev.area, ev.targetPathOrAumid, ev.displayName);
            break;
        case events::PinAction::Unpin:
            (void)UnpinItem(ev.area, ev.targetPathOrAumid);
            break;
        case events::PinAction::Toggle:
            (void)TogglePinItem(ev.area, ev.targetPathOrAumid, ev.displayName);
            break;
        case events::PinAction::Reorder:
        default:
            break;
    }
}

void PinnedItemsManager::BakeSingleItemIconAsync(
    std::string item_id,
    std::wstring source_for_icon,
    bool is_uwp,
    uint32_t notify_area_mask) {
    const std::string safe_id = SanitizeCacheFileStem(item_id);
    if (config_center_ == nullptr || safe_id.empty() || source_for_icon.empty()) {
        return;
    }

    const std::filesystem::path icons_dir = config_center_->GetIconsCacheDir();
    const std::filesystem::path output_png = icons_dir / (safe_id + ".png");
    auto lifetime = async_lifetime_;

    auto worker = [this, lifetime, safe_id, icons_dir, output_png, source = std::move(source_for_icon), is_uwp, notify_area_mask]() {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        (void)FileSystemUtils::EnsureDirectoryExists(icons_dir);
        if (IconExtractionPipeline::Bake256PngToCacheFile(source, is_uwp, output_png).IsOk()) {
            if (!lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            InvalidatePinnedIconTextures(texture_pool_, safe_id, output_png);
            BroadcastPinnedChanged(notify_area_mask);
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
}

void PinnedItemsManager::RemoveOrphanedIconCacheIfUnused(
    const core::PinnedConfig& cfg,
    std::string_view removed_id) {
    const std::string safe_id = SanitizeCacheFileStem(removed_id);
    if (safe_id.empty() || config_center_ == nullptr) {
        return;
    }

    // Check if the ID is still referenced by Start Menu or Taskbar
    for (const auto& item : cfg.start_menu_items) {
        if (item.id == removed_id || item.id == safe_id) {
            return;
        }
    }
    for (const auto& item : cfg.taskbar_items) {
        if (item.id == removed_id || item.id == safe_id) {
            return;
        }
    }

    const std::filesystem::path png_path =
        config_center_->GetIconsCacheDir() / (safe_id + ".png");
    std::error_code ec;
    std::filesystem::remove(png_path, ec);

    InvalidatePinnedIconTextures(texture_pool_, safe_id, png_path);
}

void PinnedItemsManager::BroadcastPinnedChanged(uint32_t area_mask) {
    if (event_bus_ == nullptr || area_mask == 0) {
        return;
    }
    events::PinnedItemsChangedEvent ev{};
    ev.affectedAreasMask = area_mask;
    if ( event_bus_->IsMainThread()) {
        event_bus_->Publish(ev);
    } else {
        event_bus_->PostToMainThread(std::move(ev));
    }
}

} // namespace liteshell::shell_view
