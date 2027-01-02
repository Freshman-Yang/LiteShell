#include "JumpListReader.h"

#include "common/Hash.h"
#include "common/Logger.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/AppCatalogBridge.h"
#include "shell_view/IconExtractionPipeline.h"

#include <appmodel.h>
#include <cmath>
#include <cstring>
#include <ole2.h>

namespace liteshell::modules::taskbar {

namespace {

constexpr uint32_t kCustomDestVersion = 2u;
constexpr uint32_t kCustomDestFooter = 0xBABFFBABu;
constexpr uint32_t kCatTypeCustom = 0u;
constexpr uint32_t kCatTypeKnown = 1u;
constexpr uint32_t kCatTypeTasks = 2u;

// Standard Windows KNOWNDESTCATEGORY enum values serialized in CustomDestinations kCatTypeKnown
constexpr uint32_t kKnownCategoryFrequent = 1u; // KDC_FREQUENT
constexpr uint32_t kKnownCategoryRecent = 2u;   // KDC_RECENT

constexpr size_t kMaxJumpListFileBytes = 2u * 1024u * 1024u; // 2 MB hard cap
constexpr size_t kMinAutoDestFileBytes = 512u;               // Minimum OLE compound file header
constexpr uint32_t kMaxCategoriesPerFile = 32u;
constexpr uint32_t kMaxRawItemsPerCategory = 64u;
constexpr uint32_t kMaxAutoDestListEntries = 256u;
constexpr size_t kMaxVisibleCustomItems = 6u;
constexpr size_t kMaxVisibleNonTaskItemsTotal = 8u;
constexpr size_t kMaxVisibleTaskItems = 10u;
constexpr size_t kMaxJumpListCacheEntries = 16u;

// Standard Windows property keys used inside CustomDestinations serialized IShellLink objects
// FMTID_AppUserModel = {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}
constexpr PROPERTYKEY kPkeyAppUserModelId = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    5
};
constexpr PROPERTYKEY kPkeyAppUserModelIsDestListSeparator = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    6
};
constexpr PROPERTYKEY kPkeyAppUserModelActivationContext = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    20
};
constexpr PROPERTYKEY kPkeyAppUserModelDisplayName = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    27
};
constexpr PROPERTYKEY kPkeyAppUserModelPackageRelativeLogo = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    29
};
// PKEY_Link_Arguments = {436F2667-14E2-4FEB-B30A-146C53B5B674}, 100
constexpr PROPERTYKEY kPkeyLinkArguments = {
    {0x436F2667, 0x14E2, 0x4FEB, {0xB3, 0x0A, 0x14, 0x6C, 0x53, 0xB5, 0xB6, 0x74}},
    100
};

struct JumpListFileStamp {
    std::wstring path;
    uint64_t size = 0;
    uint64_t write_time_100ns = 0;

    [[nodiscard]] bool Valid() const noexcept {
        return !path.empty();
    }

    [[nodiscard]] bool operator==(const JumpListFileStamp& other) const noexcept {
        return path == other.path && size == other.size &&
               write_time_100ns == other.write_time_100ns;
    }
};

struct CachedJumpListEntry {
    JumpListFileStamp custom_file;
    JumpListFileStamp auto_file;
    uint32_t icon_px = 24;
    bool prefer_dark = true;
    AppJumpList result;
};

std::mutex g_jump_list_mutex;
std::vector<CachedJumpListEntry> g_jump_list_cache;
std::unordered_map<std::wstring, std::wstring> g_pfn_install_path_cache;
bool g_start_menu_exe_map_built = false;
std::unordered_map<std::wstring, std::wstring> g_start_menu_exe_to_aumid;

[[nodiscard]] const std::array<uint64_t, 256>& GetAppIdCrc64Table() noexcept {
    static const std::array<uint64_t, 256> kTable = []() {
        std::array<uint64_t, 256> table{};
        constexpr uint64_t kPoly = 0x92C64265D32139A4ULL;
        for (uint32_t i = 0; i < 256; ++i) {
            uint64_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = (c & 1ULL) ? ((c >> 1) ^ kPoly) : (c >> 1);
            }
            table[i] = c;
        }
        return table;
    }();
    return kTable;
}

[[nodiscard]] std::wstring ToUpperInvariant(std::wstring_view input) {
    if (input.empty()) {
        return {};
    }
    const int needed = ::LCMapStringEx(
        LOCALE_NAME_INVARIANT,
        LCMAP_UPPERCASE,
        input.data(),
        static_cast<int>(input.size()),
        nullptr,
        0,
        nullptr,
        nullptr,
        0);
    if (needed <= 0) {
        std::wstring fallback(input);
        ::CharUpperBuffW(fallback.data(), static_cast<DWORD>(fallback.size()));
        return fallback;
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    const int written = ::LCMapStringEx(
        LOCALE_NAME_INVARIANT,
        LCMAP_UPPERCASE,
        input.data(),
        static_cast<int>(input.size()),
        out.data(),
        needed,
        nullptr,
        nullptr,
        0);
    if (written > 0) {
        out.resize(static_cast<size_t>(written));
        return out;
    }
    std::wstring fallback(input);
    ::CharUpperBuffW(fallback.data(), static_cast<DWORD>(fallback.size()));
    return fallback;
}

[[nodiscard]] std::wstring NormalizePathLower(std::wstring_view raw) {
    if (raw.empty()) {
        return {};
    }
    std::wstring s = os::FileSystemUtils::StripExtendedLengthPrefix(raw);
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        } else if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

[[nodiscard]] bool LooksLikeUwpPackageAumid(std::wstring_view aumid) noexcept {
    return !aumid.empty() &&
           aumid.find(L'!') != std::wstring_view::npos &&
           aumid.find(L":\\") == std::wstring_view::npos &&
           !aumid.starts_with(L"\\\\");
}

[[nodiscard]] bool IsSyntheticInternalAumid(std::wstring_view aumid) noexcept {
    return EqualsCaseInsensitiveAsciiW(aumid, kFileManagerAumid) ||
           EqualsCaseInsensitiveAsciiW(aumid, kSettingsAumid);
}

[[nodiscard]] bool IsSafeLocalExistingFile(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    const auto remote = shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(path);
    if (remote.is_remote) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(std::wstring(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] bool IsSafeLocalExistingPath(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    const auto remote = shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(path);
    if (remote.is_remote) {
        return false;
    }
    return ::GetFileAttributesW(std::wstring(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

[[nodiscard]] bool LooksLikeUriTarget(std::wstring_view s) noexcept {
    const size_t colon = s.find(L':');
    if (colon == std::wstring_view::npos || colon < 2 || colon > 24) {
        return false;
    }
    for (size_t i = 0; i < colon; ++i) {
        const wchar_t ch = s[i];
        const bool ok = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                        (i > 0 && ((ch >= L'0' && ch <= L'9') || ch == L'+' || ch == L'-' || ch == L'.'));
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ResolveIndirectString(std::wstring_view raw) {
    if (raw.empty()) {
        return {};
    }
    std::wstring str(raw);
    if (str.front() == L'@') {
        wchar_t buf[512]{};
        if (SUCCEEDED(::SHLoadIndirectString(str.c_str(), buf, static_cast<UINT>(std::size(buf)), nullptr)) &&
            buf[0] != L'\0') {
            str.assign(buf);
        }
    }
    return str;
}

[[nodiscard]] std::wstring StripMenuMnemonicAmpersands(std::wstring_view raw) {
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
    return out;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n')) {
        --end;
    }
    return std::wstring(s.substr(start, end - start));
}

[[nodiscard]] std::wstring GetRecentSubdirectory(std::wstring_view subdir) {
    PWSTR recent_path = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_Recent, KF_FLAG_DEFAULT, nullptr, &recent_path)) ||
        recent_path == nullptr) {
        return {};
    }
    std::wstring dir(recent_path);
    ::CoTaskMemFree(recent_path);
    if (!dir.empty() && dir.back() != L'\\') {
        dir.push_back(L'\\');
    }
    dir.append(subdir);
    if (!dir.empty() && dir.back() != L'\\') {
        dir.push_back(L'\\');
    }
    return dir;
}

// Windows Shell formats CRC64 AppID filenames with %I64x (lowercase hex WITHOUT leading zeros,
// e.g. Notepad 0x0a61657a5e5dfbdc -> "a61657a5e5dfbdc.automaticDestinations-ms").
[[nodiscard]] std::wstring FormatHashHexUnpadded(uint64_t hash) {
    wchar_t buf[20]{};
    std::swprintf(buf, std::size(buf), L"%llx", static_cast<unsigned long long>(hash));
    return std::wstring(buf);
}

[[nodiscard]] std::wstring FormatHashHexPadded(uint64_t hash) {
    wchar_t buf[20]{};
    std::swprintf(buf, std::size(buf), L"%016llx", static_cast<unsigned long long>(hash));
    return std::wstring(buf);
}

[[nodiscard]] bool ReadFileIntoMemory(
    const std::wstring& path,
    size_t min_bytes,
    size_t max_bytes,
    std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (path.empty()) {
        return false;
    }

    // Permissive sharing ensures running applications writing Jump Lists are never blocked.
    wil::unique_hfile file(::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    if (!file.is_valid()) {
        return false;
    }

    LARGE_INTEGER file_size_li{};
    if (::GetFileSizeEx(file.get(), &file_size_li) == FALSE ||
        file_size_li.QuadPart < static_cast<LONGLONG>(min_bytes) ||
        static_cast<uint64_t>(file_size_li.QuadPart) > max_bytes) {
        return false;
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(file_size_li.QuadPart));
    DWORD total_read = 0;
    while (total_read < bytes.size()) {
        DWORD chunk = 0;
        if (::ReadFile(
                file.get(),
                bytes.data() + total_read,
                static_cast<DWORD>(bytes.size() - total_read),
                &chunk,
                nullptr) == FALSE ||
            chunk == 0) {
            return false;
        }
        total_read += chunk;
    }

    out_bytes = std::move(bytes);
    return true;
}

[[nodiscard]] bool ReadExactFromStream(IStream* stm, void* dst, ULONG bytes) noexcept {
    if (stm == nullptr || dst == nullptr) {
        return false;
    }
    ULONG read = 0;
    const HRESULT hr = stm->Read(dst, bytes, &read);
    return SUCCEEDED(hr) && read == bytes;
}

[[nodiscard]] bool ReadUInt32(IStream* stm, uint32_t& out) noexcept {
    return ReadExactFromStream(stm, &out, sizeof(out));
}

[[nodiscard]] bool ReadUInt16(IStream* stm, uint16_t& out) noexcept {
    return ReadExactFromStream(stm, &out, sizeof(out));
}

[[nodiscard]] bool ReadLenPrefixedUnicode(IStream* stm, std::wstring& out) {
    uint16_t char_count = 0;
    if (!ReadUInt16(stm, char_count)) {
        return false;
    }
    if (char_count == 0) {
        out.clear();
        return true;
    }
    if (char_count > 1024u) {
        return false;
    }
    out.resize(char_count);
    return ReadExactFromStream(stm, out.data(), static_cast<ULONG>(char_count) * sizeof(wchar_t));
}

[[nodiscard]] std::wstring GetPropertyString(IPropertyStore* ps, const PROPERTYKEY& key) {
    if (ps == nullptr) {
        return {};
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    std::wstring result;
    if (SUCCEEDED(ps->GetValue(key, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
            result.assign(pv.pwszVal);
        } else if (pv.vt == VT_BSTR && pv.bstrVal != nullptr) {
            result.assign(pv.bstrVal);
        }
    }
    ::PropVariantClear(&pv);
    return result;
}

[[nodiscard]] bool GetPropertyBool(IPropertyStore* ps, const PROPERTYKEY& key) noexcept {
    if (ps == nullptr) {
        return false;
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    bool val = false;
    if (SUCCEEDED(ps->GetValue(key, &pv))) {
        if (pv.vt == VT_BOOL) {
            val = (pv.boolVal != VARIANT_FALSE);
        }
    }
    ::PropVariantClear(&pv);
    return val;
}

[[nodiscard]] std::wstring ResolvePackageInstallPathFromAumid(std::wstring_view aumid) {
    const size_t bang = aumid.find(L'!');
    if (bang == std::wstring_view::npos || bang == 0) {
        return {};
    }
    const std::wstring pfn(aumid.substr(0, bang));
    {
        std::lock_guard<std::mutex> lock(g_jump_list_mutex);
        if (const auto it = g_pfn_install_path_cache.find(pfn); it != g_pfn_install_path_cache.end()) {
            return it->second;
        }
    }

    UINT32 count = 0;
    UINT32 buf_len = 0;
    LONG rc = ::GetPackagesByPackageFamily(pfn.c_str(), &count, nullptr, &buf_len, nullptr);
    std::wstring resolved;
    if (rc == ERROR_INSUFFICIENT_BUFFER && count > 0 && buf_len > 0) {
        std::vector<PWSTR> names(count, nullptr);
        std::vector<wchar_t> buffer(buf_len, L'\0');
        rc = ::GetPackagesByPackageFamily(
            pfn.c_str(), &count, names.data(), &buf_len, buffer.data());
        if (rc == ERROR_SUCCESS && count > 0 && names[0] != nullptr) {
            UINT32 path_len = 0;
            LONG prc = ::GetPackagePathByFullName(names[0], &path_len, nullptr);
            if (prc == ERROR_INSUFFICIENT_BUFFER && path_len > 0) {
                std::wstring path_buf(path_len, L'\0');
                if (::GetPackagePathByFullName(names[0], &path_len, path_buf.data()) == ERROR_SUCCESS) {
                    if (!path_buf.empty() && path_buf.back() == L'\0') {
                        path_buf.pop_back();
                    }
                    resolved = std::move(path_buf);
                }
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_jump_list_mutex);
        if (g_pfn_install_path_cache.size() >= 64) {
            g_pfn_install_path_cache.clear();
        }
        g_pfn_install_path_cache.emplace(pfn, resolved);
    }
    return resolved;
}

[[nodiscard]] std::wstring ResolveQualifiedMrtAssetFile(
    const std::filesystem::path& base_path,
    uint32_t target_px,
    bool prefer_dark_theme) {
    if (base_path.empty()) {
        return {};
    }
    if (IsSafeLocalExistingFile(base_path.wstring())) {
        return base_path.wstring();
    }

    const std::filesystem::path parent = base_path.parent_path();
    const std::wstring stem = base_path.stem().wstring();
    const std::wstring ext = base_path.extension().wstring();
    if (parent.empty() || stem.empty()) {
        return {};
    }

    const std::wstring pattern = (parent / (stem + L".*" + ext)).wstring();
    WIN32_FIND_DATAW fd{};
    HANDLE find = ::FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return {};
    }

    std::wstring best_path;
    int best_score = (std::numeric_limits<int>::min)();
    const uint32_t desired_scale = static_cast<uint32_t>(std::clamp((target_px * 100u + 8u) / 16u, 100u, 400u));

    auto parse_uint_prefix = [](std::wstring_view s) -> uint32_t {
        uint32_t v = 0;
        for (wchar_t ch : s) {
            if (ch < L'0' || ch > L'9') {
                break;
            }
            v = v * 10u + static_cast<uint32_t>(ch - L'0');
        }
        return v;
    };

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        std::wstring fname(fd.cFileName);
        std::wstring lower = fname;
        for (wchar_t& ch : lower) {
            if (ch >= L'A' && ch <= L'Z') {
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
        }
        if (lower.find(L"contrast-") != std::wstring::npos) {
            continue;
        }

        int score = 0;
        const bool has_dark = (lower.find(L"theme-dark") != std::wstring::npos);
        const bool has_light = (lower.find(L"theme-light") != std::wstring::npos);
        if (prefer_dark_theme) {
            if (has_dark) score += 200;
            else if (has_light) score -= 150;
        } else {
            if (has_light) score += 200;
            else if (has_dark) score -= 150;
        }

        if (const size_t pos = lower.find(L"targetsize-"); pos != std::wstring::npos) {
            const uint32_t sz = parse_uint_prefix(std::wstring_view(lower).substr(pos + 11));
            if (sz > 0) {
                const int diff = static_cast<int>(sz) - static_cast<int>(target_px);
                score += (diff >= 0) ? (1000 - diff * 4) : (800 + diff * 8);
            }
        } else if (const size_t scale_pos = lower.find(L"scale-"); scale_pos != std::wstring::npos) {
            const uint32_t sc = parse_uint_prefix(std::wstring_view(lower).substr(scale_pos + 6));
            if (sc > 0) {
                const int diff = static_cast<int>(sc) - static_cast<int>(desired_scale);
                score += (diff >= 0) ? (900 - diff) : (700 + diff * 2);
            }
        } else {
            score += 500;
        }

        if (score > best_score) {
            best_score = score;
            best_path = (parent / fname).wstring();
        }
    } while (::FindNextFileW(find, &fd) != FALSE);

    ::FindClose(find);
    return best_path;
}

[[nodiscard]] std::wstring ResolvePackageLogoUri(
    std::wstring_view raw_logo,
    std::wstring_view app_aumid,
    uint32_t target_icon_px,
    bool prefer_dark_theme) {
    if (raw_logo.empty()) {
        return {};
    }
    const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(raw_logo);
    if (expanded.starts_with(L"ms-appx:///") || expanded.starts_with(L"MS-APPX:///")) {
        const std::wstring install_dir = ResolvePackageInstallPathFromAumid(app_aumid);
        if (install_dir.empty()) {
            return {};
        }
        std::wstring rel(expanded.substr(11));
        for (wchar_t& ch : rel) {
            if (ch == L'/') ch = L'\\';
        }
        while (!rel.empty() && rel.front() == L'\\') {
            rel.erase(rel.begin());
        }
        return ResolveQualifiedMrtAssetFile(
            std::filesystem::path(install_dir) / rel, target_icon_px, prefer_dark_theme);
    }

    if (expanded.starts_with(L"ms-appdata:///local/") ||
        expanded.starts_with(L"MS-APPDATA:///LOCAL/")) {
        const size_t bang = app_aumid.find(L'!');
        if (bang == std::wstring_view::npos || bang == 0) {
            return {};
        }
        PWSTR local_app_data = nullptr;
        if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local_app_data)) ||
            local_app_data == nullptr) {
            return {};
        }
        std::filesystem::path base(local_app_data);
        ::CoTaskMemFree(local_app_data);
        std::wstring rel(expanded.substr(20));
        for (wchar_t& ch : rel) {
            if (ch == L'/') ch = L'\\';
        }
        while (!rel.empty() && rel.front() == L'\\') {
            rel.erase(rel.begin());
        }
        const std::filesystem::path full =
            base / L"Packages" / std::wstring(app_aumid.substr(0, bang)) / L"LocalState" / rel;
        return ResolveQualifiedMrtAssetFile(full, target_icon_px, prefer_dark_theme);
    }

    if (IsSafeLocalExistingFile(expanded)) {
        return expanded;
    }
    return {};
}

[[nodiscard]] std::wstring SynthesizeKnownFolderAutoAppId(std::wstring_view raw_exe_path) {
    if (raw_exe_path.empty()) {
        return {};
    }
    const std::wstring norm_exe = NormalizePathLower(raw_exe_path);
    if (norm_exe.empty()) {
        return {};
    }

    struct KnownFolderMapping {
        KNOWNFOLDERID id;
        const wchar_t* guid_str;
    };
    static const KnownFolderMapping kMappings[] = {
        {FOLDERID_ProgramFilesX64,       L"{6D809377-6AF0-444B-8957-A3773F02200E}"},
        {FOLDERID_ProgramFilesX86,       L"{7C5A40EF-A0FB-4BFC-874A-C0F2E0B9FA8E}"},
        {FOLDERID_ProgramFilesCommonX64, L"{6365D5A7-0F0D-45E5-87F6-0DA56B6A4F7D}"},
        {FOLDERID_ProgramFilesCommonX86, L"{DE974D24-D9C6-4D3E-BF91-F4455120B917}"},
        {FOLDERID_System,                L"{1AC14E77-02E7-4E5D-B744-2EB1AE5198B7}"},
        {FOLDERID_SystemX86,             L"{D65231B0-B2F1-4857-A4CE-A8E7C6EA7D27}"},
        {FOLDERID_Windows,               L"{F38BF404-1D43-42F2-9305-67DE0B28FC23}"},
        {FOLDERID_UserProgramFiles,      L"{5CD7AEE2-2219-4A67-B85D-6C9CE15660CB}"},
        {FOLDERID_LocalAppData,          L"{F1B32785-6FBA-4FCF-9D55-7B8E7F157091}"},
        {FOLDERID_RoamingAppData,        L"{3EB685DB-65F9-4CF6-A03A-E3EF65729F3D}"},
    };

    size_t best_prefix_len = 0;
    const wchar_t* best_guid = nullptr;

    for (const auto& entry : kMappings) {
        PWSTR kf_path = nullptr;
        if (FAILED(::SHGetKnownFolderPath(entry.id, KF_FLAG_DEFAULT, nullptr, &kf_path)) ||
            kf_path == nullptr) {
            continue;
        }
        const std::wstring norm_kf = NormalizePathLower(kf_path);
        ::CoTaskMemFree(kf_path);
        if (norm_kf.empty() || norm_exe.size() <= norm_kf.size()) {
            continue;
        }
        if (norm_exe.starts_with(norm_kf) && norm_exe[norm_kf.size()] == L'\\') {
            if (norm_kf.size() > best_prefix_len) {
                best_prefix_len = norm_kf.size();
                best_guid = entry.guid_str;
            }
        }
    }

    if (best_guid == nullptr) {
        return {};
    }

    const std::wstring clean_orig = os::FileSystemUtils::StripExtendedLengthPrefix(raw_exe_path);
    if (clean_orig.size() <= best_prefix_len) {
        return {};
    }
    return std::wstring(best_guid) + clean_orig.substr(best_prefix_len);
}

[[nodiscard]] std::wstring QueryRegistryAppUserModelId(std::wstring_view exe_path) {
    if (exe_path.empty()) {
        return {};
    }
    const std::wstring filename = std::filesystem::path(exe_path).filename().wstring();
    if (filename.empty()) {
        return {};
    }
    const std::wstring subkey = L"Applications\\" + filename;
    wchar_t buf[256]{};
    DWORD bytes = sizeof(buf);
    const LSTATUS st = ::RegGetValueW(
        HKEY_CLASSES_ROOT,
        subkey.c_str(),
        L"AppUserModelID",
        RRF_RT_REG_SZ,
        nullptr,
        buf,
        &bytes);
    if (st == ERROR_SUCCESS && buf[0] != L'\0') {
        return std::wstring(buf);
    }
    return {};
}

void EnsureStartMenuExeToAumidMapBuiltLocked() {
    if (g_start_menu_exe_map_built) {
        return;
    }
    g_start_menu_exe_map_built = true;

    const KNOWNFOLDERID folders[] = {FOLDERID_Programs, FOLDERID_CommonPrograms};
    for (const auto& fid : folders) {
        PWSTR dir_raw = nullptr;
        if (FAILED(::SHGetKnownFolderPath(fid, KF_FLAG_DEFAULT, nullptr, &dir_raw)) ||
            dir_raw == nullptr) {
            continue;
        }
        std::filesystem::path root(dir_raw);
        ::CoTaskMemFree(dir_raw);

        std::error_code ec;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const std::wstring ext = entry.path().extension().wstring();
            if (!EqualsCaseInsensitiveAsciiW(ext, L".lnk")) {
                continue;
            }
            shell_view::ParsedBinaryLnk parsed{};
            if (!shell_view::IconExtractionPipeline::ParseLnkBinaryInMemory(
                    entry.path().wstring(), parsed)) {
                continue;
            }
            if (parsed.aumid.empty() || parsed.target_path.empty()) {
                continue;
            }
            const std::wstring norm_exe = NormalizePathLower(
                os::ProcessLauncher::ExpandEnvStrings(parsed.target_path));
            if (!norm_exe.empty()) {
                g_start_menu_exe_to_aumid.try_emplace(norm_exe, parsed.aumid);
            }
        }
    }
}

struct ResolvedJumpListFiles {
    std::wstring aumid;
    JumpListFileStamp custom_file;
    JumpListFileStamp auto_file;
};

[[nodiscard]] bool TryStatJumpListFile(
    const std::wstring& path,
    uint64_t min_bytes,
    JumpListFileStamp& out_stamp) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) == FALSE) {
        return false;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    const uint64_t size =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    if (size < min_bytes || size > kMaxJumpListFileBytes) {
        return false;
    }
    const uint64_t wt =
        (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
        static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    out_stamp.path = path;
    out_stamp.size = size;
    out_stamp.write_time_100ns = wt;
    return true;
}

[[nodiscard]] bool TryProbeHashedFile(
    std::wstring_view dir,
    std::wstring_view hash_unpadded,
    std::wstring_view hash_padded,
    std::wstring_view extension,
    uint64_t min_bytes,
    JumpListFileStamp& out_stamp) {
    if (dir.empty()) {
        return false;
    }
    std::wstring path(dir);
    path.append(hash_unpadded);
    path.append(extension);
    if (TryStatJumpListFile(path, min_bytes, out_stamp)) {
        return true;
    }
    if (hash_unpadded != hash_padded) {
        path.assign(dir);
        path.append(hash_padded);
        path.append(extension);
        if (TryStatJumpListFile(path, min_bytes, out_stamp)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool TryProbeAumidFiles(
    std::wstring_view custom_dest_dir,
    std::wstring_view auto_dest_dir,
    std::wstring_view candidate_aumid,
    std::unordered_set<uint64_t>& tested_hashes,
    ResolvedJumpListFiles& out_files) {
    if (candidate_aumid.empty() || IsSyntheticInternalAumid(candidate_aumid)) {
        return false;
    }
    const uint64_t hash = JumpListReader::ComputeAppIdHash(candidate_aumid);
    if (!tested_hashes.insert(hash).second) {
        return false;
    }

    const std::wstring hash_unpadded = FormatHashHexUnpadded(hash);
    const std::wstring hash_padded = FormatHashHexPadded(hash);

    JumpListFileStamp custom_stamp{};
    JumpListFileStamp auto_stamp{};
    const bool has_custom = TryProbeHashedFile(
        custom_dest_dir,
        hash_unpadded,
        hash_padded,
        L".customDestinations-ms",
        13u,
        custom_stamp);
    const bool has_auto = TryProbeHashedFile(
        auto_dest_dir,
        hash_unpadded,
        hash_padded,
        L".automaticDestinations-ms",
        kMinAutoDestFileBytes,
        auto_stamp);

    if (!has_custom && !has_auto) {
        return false;
    }

    out_files.aumid = std::wstring(candidate_aumid);
    out_files.custom_file = std::move(custom_stamp);
    out_files.auto_file = std::move(auto_stamp);
    return true;
}

[[nodiscard]] std::optional<ResolvedJumpListFiles> ResolveJumpListFilesForGroup(
    const TaskbarAppGroup& group,
    const shell_view::AppCatalogBridge* app_catalog) {
    const std::wstring custom_dir = GetRecentSubdirectory(L"CustomDestinations");
    const std::wstring auto_dir = GetRecentSubdirectory(L"AutomaticDestinations");
    if (custom_dir.empty() && auto_dir.empty()) {
        return std::nullopt;
    }

    std::unordered_set<uint64_t> tested_hashes;
    ResolvedJumpListFiles found{};

    // Priority 1: Explicit AUMIDs attached to the group, active window instance, or pinned entry
    if (TryProbeAumidFiles(custom_dir, auto_dir, group.aumid, tested_hashes, found)) {
        return found;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (TryProbeAumidFiles(custom_dir, auto_dir, primary->aumid, tested_hashes, found)) {
            return found;
        }
    }
    if (group.is_pinned &&
        TryProbeAumidFiles(custom_dir, auto_dir, group.pinned_item.aumid, tested_hashes, found)) {
        return found;
    }

    // Resolve best executable path for Win32 fallback candidates
    std::wstring exe_path = group.exe_or_target_path;
    if (exe_path.empty()) {
        if (const auto* primary = group.GetPrimaryInstance(); primary && !primary->exe_path.empty()) {
            exe_path = primary->exe_path;
        } else if (group.is_pinned && !group.pinned_item.target.empty()) {
            exe_path = group.pinned_item.target;
        }
    }
    if (exe_path.empty() || group.is_uwp || LooksLikeUriTarget(exe_path)) {
        return std::nullopt;
    }
    exe_path = os::ProcessLauncher::ExpandEnvStrings(exe_path);

    // Priority 2: Windows automatic KnownFolder-substituted AppID + raw exe path
    if (const std::wstring auto_aumid = SynthesizeKnownFolderAutoAppId(exe_path);
        !auto_aumid.empty() &&
        TryProbeAumidFiles(custom_dir, auto_dir, auto_aumid, tested_hashes, found)) {
        return found;
    }
    if (TryProbeAumidFiles(custom_dir, auto_dir, exe_path, tested_hashes, found)) {
        return found;
    }

    // Priority 3: Registry HKCR\Applications\<exe>\AppUserModelID
    if (const std::wstring reg_aumid = QueryRegistryAppUserModelId(exe_path);
        !reg_aumid.empty() &&
        TryProbeAumidFiles(custom_dir, auto_dir, reg_aumid, tested_hashes, found)) {
        return found;
    }

    // Priority 4: AppCatalogBridge matching Start Menu shortcut -> parse AUMID in memory
    const std::wstring norm_exe = NormalizePathLower(exe_path);
    if (app_catalog != nullptr && !norm_exe.empty()) {
        std::vector<shell_view::CatalogAppEntry> entries;
        bool indexing = false;
        if (app_catalog->QueryInstalledApps(entries, indexing)) {
            for (const auto& entry : entries) {
                if (entry.kind != shell_view::CatalogAppKind::Win32 ||
                    entry.target_exe_path.empty()) {
                    continue;
                }
                if (NormalizePathLower(entry.target_exe_path) != norm_exe) {
                    continue;
                }
                if (EqualsCaseInsensitiveAsciiW(
                        std::filesystem::path(entry.action_path).extension().wstring(), L".lnk")) {
                    shell_view::ParsedBinaryLnk parsed{};
                    if (shell_view::IconExtractionPipeline::ParseLnkBinaryInMemory(
                            entry.action_path, parsed) &&
                        !parsed.aumid.empty() &&
                        TryProbeAumidFiles(custom_dir, auto_dir, parsed.aumid, tested_hashes, found)) {
                        return found;
                    }
                }
            }
        }
    }

    // Priority 5: Lazy one-time Start Menu .lnk AUMID index fallback (handles pinned Win32 apps
    // without stored aumid even before AppCatalogBridge has indexed)
    if (!norm_exe.empty()) {
        std::wstring mapped_aumid;
        {
            std::lock_guard<std::mutex> lock(g_jump_list_mutex);
            EnsureStartMenuExeToAumidMapBuiltLocked();
            if (const auto it = g_start_menu_exe_to_aumid.find(norm_exe);
                it != g_start_menu_exe_to_aumid.end()) {
                mapped_aumid = it->second;
            }
        }
        if (!mapped_aumid.empty() &&
            TryProbeAumidFiles(custom_dir, auto_dir, mapped_aumid, tested_hashes, found)) {
            return found;
        }
    }

    return std::nullopt;
}

[[nodiscard]] std::optional<JumpListEntry> ParseSingleDestinationObject(
    IUnknown* unk,
    std::wstring_view app_aumid,
    bool is_tasks_category,
    uint32_t target_icon_px,
    bool prefer_dark_theme) {
    if (unk == nullptr) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IShellLinkW> link;
    if (FAILED(unk->QueryInterface(IID_PPV_ARGS(&link))) || link == nullptr) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IPropertyStore> ps;
    (void)unk->QueryInterface(IID_PPV_ARGS(&ps));

    if (ps != nullptr && GetPropertyBool(ps.Get(), kPkeyAppUserModelIsDestListSeparator)) {
        JumpListEntry sep{};
        sep.is_separator = true;
        return sep;
    }

    JumpListEntry entry{};

    // Extract title from PKEY_Title (fallback PKEY_AppUserModel_DisplayName)
    std::wstring raw_title = GetPropertyString(ps.Get(), PKEY_Title);
    if (raw_title.empty()) {
        raw_title = GetPropertyString(ps.Get(), kPkeyAppUserModelDisplayName);
    }
    entry.label = TrimWhitespace(StripMenuMnemonicAmpersands(ResolveIndirectString(raw_title)));

    // Extract Win32 IShellLinkW fields
    wchar_t path_buf[MAX_PATH * 4]{};
    if (FAILED(link->GetPath(path_buf, static_cast<int>(std::size(path_buf)), nullptr, SLGP_RAWPATH)) ||
        path_buf[0] == L'\0') {
        path_buf[0] = L'\0';
        (void)link->GetPath(path_buf, static_cast<int>(std::size(path_buf)), nullptr, 0);
    }
    std::wstring win32_path =
        (path_buf[0] != L'\0') ? os::ProcessLauncher::ExpandEnvStrings(path_buf) : std::wstring{};

    std::wstring pidl_display_name;
    std::wstring pidl_target_path;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(link->GetIDList(&pidl)) && pidl != nullptr) {
        PWSTR p_name = nullptr;
        if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &p_name)) && p_name != nullptr) {
            pidl_display_name.assign(p_name);
            ::CoTaskMemFree(p_name);
        }
        if (win32_path.empty()) {
            PWSTR p_fs = nullptr;
            if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &p_fs)) && p_fs != nullptr) {
                pidl_target_path.assign(p_fs);
                ::CoTaskMemFree(p_fs);
            } else {
                PWSTR p_parse = nullptr;
                if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_URL, &p_parse)) && p_parse != nullptr) {
                    pidl_target_path.assign(p_parse);
                    ::CoTaskMemFree(p_parse);
                } else if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &p_parse)) &&
                           p_parse != nullptr) {
                    pidl_target_path.assign(p_parse);
                    ::CoTaskMemFree(p_parse);
                }
            }
        }
        ::CoTaskMemFree(pidl);
    }
    if (win32_path.empty()) {
        win32_path = std::move(pidl_target_path);
    }

    // Check UWP Jump List activation properties
    const std::wstring item_aumid = GetPropertyString(ps.Get(), kPkeyAppUserModelId);
    std::wstring uwp_args = GetPropertyString(ps.Get(), kPkeyAppUserModelActivationContext);
    if (uwp_args.empty()) {
        uwp_args = GetPropertyString(ps.Get(), kPkeyLinkArguments);
    }

    const bool is_uwp_item =
        LooksLikeUwpPackageAumid(item_aumid) &&
        (!uwp_args.empty() || win32_path.empty() || !IsSafeLocalExistingPath(win32_path));

    if (is_uwp_item) {
        entry.uwp_aumid = item_aumid;
        entry.arguments = std::move(uwp_args);
    } else {
        if (win32_path.empty()) {
            return std::nullopt;
        }
        entry.target_path = std::move(win32_path);

        wchar_t args_buf[2048]{};
        if (SUCCEEDED(link->GetArguments(args_buf, static_cast<int>(std::size(args_buf)))) &&
            args_buf[0] != L'\0') {
            entry.arguments.assign(args_buf);
        }

        wchar_t wd_buf[MAX_PATH * 4]{};
        if (SUCCEEDED(link->GetWorkingDirectory(wd_buf, static_cast<int>(std::size(wd_buf)))) &&
            wd_buf[0] != L'\0') {
            entry.working_dir = os::ProcessLauncher::ExpandEnvStrings(wd_buf);
        }

        int show_cmd = SW_SHOWNORMAL;
        if (SUCCEEDED(link->GetShowCmd(&show_cmd)) && show_cmd > 0) {
            entry.show_cmd = show_cmd;
        }

        Microsoft::WRL::ComPtr<IShellLinkDataList> data_list;
        if (SUCCEEDED(link.As(&data_list)) && data_list != nullptr) {
            DWORD flags = 0;
            if (SUCCEEDED(data_list->GetFlags(&flags))) {
                entry.run_as_admin = ((flags & SLDF_RUNAS_USER) != 0);
            }
        }

        // Prune deleted local document/folder shortcuts from non-Tasks categories (e.g. deleted recent files),
        // without touching remote UNC paths, URI targets, or virtual shell CLSID parsing paths.
        if (!is_tasks_category && entry.arguments.empty() &&
            !LooksLikeUriTarget(entry.target_path) && !entry.target_path.starts_with(L"::{")) {
            const auto remote =
                shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(entry.target_path);
            if (!remote.is_remote && !IsSafeLocalExistingPath(entry.target_path)) {
                return std::nullopt;
            }
        }
    }

    // Fallback label when PKEY_Title is absent (e.g. Office/Excel recent files)
    if (entry.label.empty()) {
        if (!pidl_display_name.empty()) {
            entry.label = TrimWhitespace(pidl_display_name);
        } else if (!entry.target_path.empty()) {
            std::filesystem::path p(entry.target_path);
            std::wstring name = p.filename().wstring();
            if (EqualsCaseInsensitiveAsciiW(p.extension().wstring(), L".lnk")) {
                name = p.stem().wstring();
            }
            entry.label = TrimWhitespace(name);
        }
    }
    if (entry.label.empty()) {
        return std::nullopt;
    }

    // Icon resolution: prefer UWP/Packaged logo property if present, else IShellLinkW::GetIconLocation
    const std::wstring pkg_logo = GetPropertyString(ps.Get(), kPkeyAppUserModelPackageRelativeLogo);
    if (!pkg_logo.empty()) {
        const std::wstring logo_aumid = !entry.uwp_aumid.empty() ? entry.uwp_aumid : std::wstring(app_aumid);
        entry.icon_location =
            ResolvePackageLogoUri(pkg_logo, logo_aumid, target_icon_px, prefer_dark_theme);
        entry.icon_index = 0;
    }

    if (entry.icon_location.empty()) {
        wchar_t icon_buf[MAX_PATH * 4]{};
        int icon_idx = 0;
        if (SUCCEEDED(link->GetIconLocation(icon_buf, static_cast<int>(std::size(icon_buf)), &icon_idx)) &&
            icon_buf[0] != L'\0') {
            entry.icon_location = os::ProcessLauncher::ExpandEnvStrings(icon_buf);
            entry.icon_index = icon_idx;
        }
    }

    return entry;
}

struct AutoDestListRecord {
    uint32_t entry_id = 0;
    float access_count = 0.0f;
    uint64_t last_access_ft = 0;
    int32_t pin_status = -1;
};

template <typename T>
[[nodiscard]] T ReadUnalignedLE(const uint8_t* ptr) noexcept {
    T value{};
    std::memcpy(&value, ptr, sizeof(T));
    return value;
}

class AutomaticDestinationsStore {
public:
    bool LoadFromFile(const std::wstring& path) {
        std::vector<uint8_t> bytes;
        if (!ReadFileIntoMemory(path, kMinAutoDestFileBytes, kMaxJumpListFileBytes, bytes)) {
            return false;
        }

        // Open the OLE Compound File strictly in memory so no handle is held on disk.
        HGLOBAL hglobal = ::GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (hglobal == nullptr) {
            return false;
        }
        void* locked = ::GlobalLock(hglobal);
        if (locked == nullptr) {
            ::GlobalFree(hglobal);
            return false;
        }
        std::memcpy(locked, bytes.data(), bytes.size());
        ::GlobalUnlock(hglobal);

        Microsoft::WRL::ComPtr<ILockBytes> lock_bytes;
        if (FAILED(::CreateILockBytesOnHGlobal(hglobal, TRUE, &lock_bytes)) ||
            lock_bytes == nullptr) {
            ::GlobalFree(hglobal);
            return false;
        }

        Microsoft::WRL::ComPtr<IStorage> storage;
        if (FAILED(::StgOpenStorageOnILockBytes(
                lock_bytes.Get(),
                nullptr,
                STGM_READ | STGM_SHARE_EXCLUSIVE,
                nullptr,
                0,
                &storage)) ||
            storage == nullptr) {
            return false;
        }

        Microsoft::WRL::ComPtr<IStream> dest_list_stm;
        if (FAILED(storage->OpenStream(
                L"DestList", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &dest_list_stm)) ||
            dest_list_stm == nullptr) {
            return false;
        }

        STATSTG st{};
        if (FAILED(dest_list_stm->Stat(&st, STATFLAG_NONAME))) {
            return false;
        }
        const uint64_t stream_len = st.cbSize.QuadPart;
        if (stream_len < 32u || stream_len > kMaxJumpListFileBytes) {
            return false;
        }

        std::vector<uint8_t> dl(static_cast<size_t>(stream_len));
        ULONG total_read = 0;
        while (total_read < dl.size()) {
            ULONG chunk = 0;
            if (FAILED(dest_list_stm->Read(
                    dl.data() + total_read,
                    static_cast<ULONG>(dl.size() - total_read),
                    &chunk)) ||
                chunk == 0) {
                return false;
            }
            total_read += chunk;
        }

        const uint32_t version = ReadUnalignedLE<uint32_t>(dl.data() + 0);
        const uint32_t total_entries = ReadUnalignedLE<uint32_t>(dl.data() + 4);
        if (total_entries == 0 || total_entries > kMaxAutoDestListEntries) {
            return false;
        }

        size_t fixed_entry_bytes = 0;
        size_t trailing_bytes = 0;
        if (version == 1u) {
            fixed_entry_bytes = 112u;
            trailing_bytes = 0u;
        } else if (version >= 3u && version <= 10u) {
            fixed_entry_bytes = 128u;
            trailing_bytes = 4u;
        } else {
            return false;
        }

        std::vector<AutoDestListRecord> parsed_records;
        parsed_records.reserve(total_entries);

        size_t off = 32u;
        for (uint32_t i = 0; i < total_entries; ++i) {
            if (off + fixed_entry_bytes + 2u > dl.size()) {
                break;
            }
            AutoDestListRecord rec{};
            rec.entry_id = ReadUnalignedLE<uint32_t>(dl.data() + off + 88u);
            float raw_access = ReadUnalignedLE<float>(dl.data() + off + 96u);
            rec.access_count = std::isfinite(raw_access) ? raw_access : 0.0f;
            rec.last_access_ft = ReadUnalignedLE<uint64_t>(dl.data() + off + 100u);
            rec.pin_status = ReadUnalignedLE<int32_t>(dl.data() + off + 108u);

            const uint16_t str_chars = ReadUnalignedLE<uint16_t>(dl.data() + off + fixed_entry_bytes);
            const size_t str_bytes = static_cast<size_t>(str_chars) * sizeof(wchar_t);
            const size_t next_off = off + fixed_entry_bytes + 2u + str_bytes + trailing_bytes;
            if (next_off > dl.size()) {
                break;
            }

            parsed_records.push_back(rec);
            off = next_off;
        }

        if (parsed_records.empty()) {
            return false;
        }

        lock_bytes_ = std::move(lock_bytes);
        storage_ = std::move(storage);
        records_ = std::move(parsed_records);
        return true;
    }

    [[nodiscard]] bool IsLoaded() const noexcept {
        return storage_ != nullptr && !records_.empty();
    }

    [[nodiscard]] JumpListCategory BuildCategory(
        JumpListCategoryKind kind,
        std::wstring_view app_aumid,
        uint32_t target_icon_px,
        bool prefer_dark_theme,
        size_t max_items) const {
        JumpListCategory cat{};
        cat.kind = kind;
        cat.is_tasks = false;
        if (!IsLoaded() || max_items == 0) {
            return cat;
        }

        std::vector<const AutoDestListRecord*> candidates;
        candidates.reserve(records_.size());
        for (const auto& rec : records_) {
            if (kind == JumpListCategoryKind::Pinned) {
                if (rec.pin_status >= 0) {
                    candidates.push_back(&rec);
                }
            } else {
                if (rec.pin_status < 0) {
                    candidates.push_back(&rec);
                }
            }
        }
        if (candidates.empty()) {
            return cat;
        }

        if (kind == JumpListCategoryKind::Pinned) {
            std::stable_sort(
                candidates.begin(),
                candidates.end(),
                [](const AutoDestListRecord* a, const AutoDestListRecord* b) {
                    if (a->pin_status != b->pin_status) {
                        return a->pin_status < b->pin_status;
                    }
                    return a->last_access_ft > b->last_access_ft;
                });
        } else if (kind == JumpListCategoryKind::Frequent) {
            std::stable_sort(
                candidates.begin(),
                candidates.end(),
                [](const AutoDestListRecord* a, const AutoDestListRecord* b) {
                    if (a->access_count != b->access_count) {
                        return a->access_count > b->access_count;
                    }
                    return a->last_access_ft > b->last_access_ft;
                });
        } else {
            // JumpListCategoryKind::Recent
            std::stable_sort(
                candidates.begin(),
                candidates.end(),
                [](const AutoDestListRecord* a, const AutoDestListRecord* b) {
                    return a->last_access_ft > b->last_access_ft;
                });
        }

        for (const AutoDestListRecord* rec : candidates) {
            if (cat.items.size() >= max_items) {
                break;
            }
            wchar_t stream_name[16]{};
            std::swprintf(stream_name, std::size(stream_name), L"%x", rec->entry_id);

            Microsoft::WRL::ComPtr<IStream> link_stm;
            if (FAILED(storage_->OpenStream(
                    stream_name, nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &link_stm)) ||
                link_stm == nullptr) {
                continue;
            }

            Microsoft::WRL::ComPtr<IShellLinkW> link;
            if (FAILED(::CoCreateInstance(
                    CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) ||
                link == nullptr) {
                continue;
            }

            Microsoft::WRL::ComPtr<IPersistStream> persist;
            if (FAILED(link.As(&persist)) || persist == nullptr ||
                FAILED(persist->Load(link_stm.Get()))) {
                continue;
            }

            auto parsed = ParseSingleDestinationObject(
                link.Get(), app_aumid, false, target_icon_px, prefer_dark_theme);
            if (!parsed.has_value() || parsed->is_separator) {
                continue;
            }
            cat.items.push_back(std::move(*parsed));
        }

        return cat;
    }

private:
    Microsoft::WRL::ComPtr<ILockBytes> lock_bytes_;
    Microsoft::WRL::ComPtr<IStorage> storage_;
    std::vector<AutoDestListRecord> records_;
};

[[nodiscard]] AppJumpList ParseResolvedJumpListFiles(
    const ResolvedJumpListFiles& resolved,
    uint32_t target_icon_px,
    bool prefer_dark_theme) {
    AppJumpList out{};
    out.resolved_aumid = resolved.aumid;

    AutomaticDestinationsStore auto_store;
    if (resolved.auto_file.Valid()) {
        (void)auto_store.LoadFromFile(resolved.auto_file.path);
    }

    std::vector<JumpListCategory> custom_cats;
    std::vector<JumpListCategory> task_cats;
    size_t non_task_remaining = kMaxVisibleNonTaskItemsTotal;

    // Pinned items from AutomaticDestinations always appear at the top when present.
    if (auto_store.IsLoaded() && non_task_remaining > 0) {
        const size_t limit = (std::min)(kMaxVisibleCustomItems, non_task_remaining);
        JumpListCategory pinned = auto_store.BuildCategory(
            JumpListCategoryKind::Pinned, resolved.aumid, target_icon_px, prefer_dark_theme, limit);
        if (!pinned.items.empty()) {
            non_task_remaining -= pinned.items.size();
            custom_cats.push_back(std::move(pinned));
        }
    }

    if (!resolved.custom_file.Valid()) {
        // AutomaticDestinations-only app (e.g. Win11 Notepad): show Pinned + Recent.
        if (auto_store.IsLoaded() && non_task_remaining > 0) {
            const size_t limit = (std::min)(kMaxVisibleCustomItems, non_task_remaining);
            JumpListCategory recent = auto_store.BuildCategory(
                JumpListCategoryKind::Recent,
                resolved.aumid,
                target_icon_px,
                prefer_dark_theme,
                limit);
            if (!recent.items.empty()) {
                non_task_remaining -= recent.items.size();
                custom_cats.push_back(std::move(recent));
            }
        }
        out.categories = std::move(custom_cats);
        return out;
    }

    std::vector<uint8_t> bytes;
    if (!ReadFileIntoMemory(resolved.custom_file.path, 13u, kMaxJumpListFileBytes, bytes)) {
        out.categories = std::move(custom_cats);
        return out;
    }

    Microsoft::WRL::ComPtr<IStream> stm;
    stm.Attach(::SHCreateMemStream(bytes.data(), static_cast<UINT>(bytes.size())));
    if (stm == nullptr) {
        out.categories = std::move(custom_cats);
        return out;
    }

    uint32_t version = 0;
    uint32_t cat_count = 0;
    uint32_t reserved = 0;
    if (!ReadUInt32(stm.Get(), version) ||
        !ReadUInt32(stm.Get(), cat_count) ||
        !ReadUInt32(stm.Get(), reserved)) {
        out.categories = std::move(custom_cats);
        return out;
    }
    if (version != kCustomDestVersion || cat_count > kMaxCategoriesPerFile) {
        out.categories = std::move(custom_cats);
        return out;
    }

    bool emitted_recent = false;
    bool emitted_frequent = false;

    for (uint32_t c = 0; c < cat_count; ++c) {
        uint32_t cat_type = 0;
        if (!ReadUInt32(stm.Get(), cat_type)) {
            break;
        }

        if (cat_type == kCatTypeKnown) {
            uint32_t known_id = 0;
            uint32_t footer = 0;
            if (!ReadUInt32(stm.Get(), known_id) || !ReadUInt32(stm.Get(), footer) ||
                footer != kCustomDestFooter) {
                break;
            }
            if (auto_store.IsLoaded() && non_task_remaining > 0) {
                const size_t limit = (std::min)(kMaxVisibleCustomItems, non_task_remaining);
                if (known_id == kKnownCategoryFrequent && !emitted_frequent) {
                    emitted_frequent = true;
                    JumpListCategory freq = auto_store.BuildCategory(
                        JumpListCategoryKind::Frequent,
                        resolved.aumid,
                        target_icon_px,
                        prefer_dark_theme,
                        limit);
                    if (!freq.items.empty()) {
                        non_task_remaining -= freq.items.size();
                        custom_cats.push_back(std::move(freq));
                    }
                } else if (known_id == kKnownCategoryRecent && !emitted_recent) {
                    emitted_recent = true;
                    JumpListCategory recent = auto_store.BuildCategory(
                        JumpListCategoryKind::Recent,
                        resolved.aumid,
                        target_icon_px,
                        prefer_dark_theme,
                        limit);
                    if (!recent.items.empty()) {
                        non_task_remaining -= recent.items.size();
                        custom_cats.push_back(std::move(recent));
                    }
                }
            }
            continue;
        }

        if (cat_type != kCatTypeCustom && cat_type != kCatTypeTasks) {
            break;
        }

        JumpListCategory category{};
        category.is_tasks = (cat_type == kCatTypeTasks);
        category.kind =
            category.is_tasks ? JumpListCategoryKind::Tasks : JumpListCategoryKind::Custom;

        if (cat_type == kCatTypeCustom) {
            std::wstring raw_cat_title;
            if (!ReadLenPrefixedUnicode(stm.Get(), raw_cat_title)) {
                break;
            }
            category.title = TrimWhitespace(ResolveIndirectString(raw_cat_title));
        }

        uint32_t item_count = 0;
        if (!ReadUInt32(stm.Get(), item_count) || item_count > kMaxRawItemsPerCategory) {
            break;
        }

        const size_t max_visible =
            category.is_tasks ? kMaxVisibleTaskItems
                              : (std::min)(kMaxVisibleCustomItems, non_task_remaining);
        size_t non_sep_count = 0;
        bool stream_ok = true;

        for (uint32_t i = 0; i < item_count; ++i) {
            Microsoft::WRL::ComPtr<IUnknown> obj;
            const HRESULT hr = ::OleLoadFromStream(stm.Get(), IID_PPV_ARGS(&obj));
            if (FAILED(hr) || obj == nullptr) {
                stream_ok = false;
                break;
            }

            if (non_sep_count >= max_visible) {
                continue;
            }

            auto parsed = ParseSingleDestinationObject(
                obj.Get(), resolved.aumid, category.is_tasks, target_icon_px, prefer_dark_theme);
            if (!parsed.has_value()) {
                continue;
            }
            if (parsed->is_separator) {
                if (!category.items.empty() && !category.items.back().is_separator) {
                    category.items.push_back(std::move(*parsed));
                }
            } else {
                category.items.push_back(std::move(*parsed));
                ++non_sep_count;
            }
        }

        if (!stream_ok) {
            break;
        }

        uint32_t footer = 0;
        if (!ReadUInt32(stm.Get(), footer) || footer != kCustomDestFooter) {
            break;
        }

        while (!category.items.empty() && category.items.back().is_separator) {
            category.items.pop_back();
        }
        if (!category.items.empty()) {
            if (category.is_tasks) {
                task_cats.push_back(std::move(category));
            } else {
                non_task_remaining -= (std::min)(non_task_remaining, non_sep_count);
                custom_cats.push_back(std::move(category));
            }
        }
    }

    // Windows 11 ergonomic ordering: Pinned / Custom / Known at top, Tasks right above standard actions
    out.categories.reserve(custom_cats.size() + task_cats.size());
    for (auto& cat : custom_cats) {
        out.categories.push_back(std::move(cat));
    }
    for (auto& cat : task_cats) {
        out.categories.push_back(std::move(cat));
    }
    return out;
}

} // namespace

uint64_t JumpListReader::ComputeAppIdHash(std::wstring_view app_id) {
    if (app_id.empty()) {
        return 0;
    }
    const std::wstring upper = ToUpperInvariant(app_id);
    const auto& table = GetAppIdCrc64Table();
    const auto* bytes = reinterpret_cast<const uint8_t*>(upper.data());
    const size_t byte_len = upper.size() * sizeof(wchar_t);

    uint64_t hash = 0xFFFFFFFFFFFFFFFFULL;
    for (size_t i = 0; i < byte_len; ++i) {
        hash = (hash >> 8) ^ table[(hash ^ bytes[i]) & 0xFFu];
    }
    return hash;
}

AppJumpList JumpListReader::QueryForAppGroup(
    const TaskbarAppGroup& group,
    const shell_view::AppCatalogBridge* app_catalog,
    uint32_t target_icon_px,
    bool prefer_dark_theme) {
    const auto resolved = ResolveJumpListFilesForGroup(group, app_catalog);
    if (!resolved.has_value()) {
        return {};
    }

    {
        std::lock_guard<std::mutex> lock(g_jump_list_mutex);
        for (const auto& entry : g_jump_list_cache) {
            if (entry.custom_file == resolved->custom_file &&
                entry.auto_file == resolved->auto_file &&
                entry.icon_px == target_icon_px &&
                entry.prefer_dark == prefer_dark_theme) {
                return entry.result;
            }
        }
    }

    AppJumpList parsed = ParseResolvedJumpListFiles(*resolved, target_icon_px, prefer_dark_theme);

    {
        std::lock_guard<std::mutex> lock(g_jump_list_mutex);
        auto it = std::find_if(
            g_jump_list_cache.begin(),
            g_jump_list_cache.end(),
            [&](const CachedJumpListEntry& e) {
                return e.custom_file.path == resolved->custom_file.path &&
                       e.auto_file.path == resolved->auto_file.path;
            });
        CachedJumpListEntry fresh{};
        fresh.custom_file = resolved->custom_file;
        fresh.auto_file = resolved->auto_file;
        fresh.icon_px = target_icon_px;
        fresh.prefer_dark = prefer_dark_theme;
        fresh.result = parsed;
        if (it != g_jump_list_cache.end()) {
            *it = std::move(fresh);
        } else {
            if (g_jump_list_cache.size() >= kMaxJumpListCacheEntries) {
                g_jump_list_cache.erase(g_jump_list_cache.begin());
            }
            g_jump_list_cache.push_back(std::move(fresh));
        }
    }

    return parsed;
}

void JumpListReader::ClearCache() noexcept {
    std::lock_guard<std::mutex> lock(g_jump_list_mutex);
    g_jump_list_cache.clear();
    g_pfn_install_path_cache.clear();
    g_start_menu_exe_to_aumid.clear();
    g_start_menu_exe_map_built = false;
}

} // namespace liteshell::modules::taskbar
