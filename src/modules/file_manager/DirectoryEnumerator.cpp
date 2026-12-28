#include "os/pch.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ZipArchiveReader.h"
#include "shell_view/PortableDeviceManager.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/NativeContextMenuHost.h"
#include <cfapi.h>
#include <cwctype>
#include <knownfolders.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winnetwk.h>

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "mpr.lib")

namespace liteshell::modules::file_manager {

namespace {

struct ProcessExtensionTypeCache {
    std::shared_mutex mutex;
    ContiguousStringArena arena;
    std::unordered_map<std::wstring, std::wstring_view> ext_to_type;
    std::wstring_view directory_type_name;
};

ProcessExtensionTypeCache& GetGlobalTypeCache() {
    static ProcessExtensionTypeCache s_cache;
    return s_cache;
}

struct ProcessDriveLabelCache {
    std::shared_mutex mutex;
    std::array<std::wstring, 26> raw_labels{};
    std::array<bool, 26> populated{};
    std::atomic<bool> refresh_in_flight{false};
};

struct ProcessWslDistroCache {
    std::shared_mutex mutex;
    std::vector<DirectoryEnumerator::WslDistroInfo> distros;
    bool populated = false;
    std::atomic<bool> refresh_in_flight{false};
};

ProcessWslDistroCache& GetGlobalWslDistroCache() {
    static ProcessWslDistroCache s_cache;
    return s_cache;
}

[[nodiscard]] bool ReadRegDwordValue(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD& out_val) noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    DWORD type = 0;
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey,
        value_name,
        RRF_RT_REG_DWORD,
        &type,
        &val,
        &cb);
    if (st == ERROR_SUCCESS && type == REG_DWORD) {
        out_val = val;
        return true;
    }
    return false;
}

[[nodiscard]] bool EnumerateWslDistrosFromRoot(
    const wchar_t* server_root,
    std::vector<DirectoryEnumerator::WslDistroInfo>& out) {
    if (server_root == nullptr || server_root[0] == L'\0') {
        return false;
    }
    std::wstring remote_name(server_root);
    std::wstring provider_name(L"Plan 9 Network Provider");

    NETRESOURCEW nr{};
    nr.dwScope = RESOURCE_GLOBALNET;
    nr.dwType = RESOURCETYPE_DISK;
    nr.dwDisplayType = RESOURCEDISPLAYTYPE_SERVER;
    nr.dwUsage = RESOURCEUSAGE_CONTAINER;
    nr.lpRemoteName = remote_name.data();
    nr.lpProvider = provider_name.data();

    HANDLE hEnum = nullptr;
    const DWORD open_rc = ::WNetOpenEnumW(
        RESOURCE_GLOBALNET,
        RESOURCETYPE_DISK,
        0,
        &nr,
        &hEnum);
    if (open_rc != NO_ERROR || hEnum == nullptr) {
        return false;
    }

    std::vector<uint8_t> buf(16384u);
    std::unordered_set<uint64_t> seen_hashes;
    bool completed_cleanly = false;
    while (true) {
        DWORD count = static_cast<DWORD>(-1);
        DWORD buf_size = static_cast<DWORD>(buf.size());
        const DWORD enum_rc = ::WNetEnumResourceW(hEnum, &count, buf.data(), &buf_size);
        if (enum_rc == ERROR_MORE_DATA && buf_size > buf.size() && buf_size <= (1024u * 1024u)) {
            buf.resize(buf_size);
            continue;
        }
        if (enum_rc == ERROR_NO_MORE_ITEMS) {
            completed_cleanly = true;
            break;
        }
        if (enum_rc != NO_ERROR) {
            break;
        }
        const auto* items = reinterpret_cast<const NETRESOURCEW*>(buf.data());
        for (DWORD i = 0; i < count; ++i) {
            if (items[i].lpRemoteName == nullptr || items[i].lpRemoteName[0] == L'\0') {
                continue;
            }
            std::wstring remote = shell_view::CanonicalizeLinuxWslPath(items[i].lpRemoteName);
            while (remote.size() > 2 && (remote.back() == L'\\' || remote.back() == L'/')) {
                remote.pop_back();
            }
            const size_t sep = remote.find_last_of(L"\\/");
            if (sep == std::wstring::npos || sep + 1 >= remote.size()) {
                continue;
            }
            std::wstring distro_name = remote.substr(sep + 1);
            if (distro_name.empty()) {
                continue;
            }
            const uint64_t h = HashNormalizedPathFnv1a64(remote);
            if (!seen_hashes.insert(h).second) {
                continue;
            }
            out.push_back(DirectoryEnumerator::WslDistroInfo{
                std::move(distro_name),
                std::move(remote),
            });
        }
    }
    ::WNetCloseEnum(hEnum);

    if (!completed_cleanly && out.empty()) {
        return false;
    }

    std::sort(
        out.begin(),
        out.end(),
        [](const DirectoryEnumerator::WslDistroInfo& a,
           const DirectoryEnumerator::WslDistroInfo& b) {
            return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });
    return true;
}

struct ScopedComMtaInit {
    bool initialized = false;
    ScopedComMtaInit() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComMtaInit() noexcept {
        if (initialized) {
            ::CoUninitialize();
        }
    }
    ScopedComMtaInit(const ScopedComMtaInit&) = delete;
    ScopedComMtaInit& operator=(const ScopedComMtaInit&) = delete;
};

struct UncHostShareEntry {
    std::wstring name;
    std::wstring full_path;
};

[[nodiscard]] bool IsUncAuthError(DWORD err) noexcept {
    switch (err) {
    case ERROR_ACCESS_DENIED:
    case ERROR_INVALID_PASSWORD:
    case ERROR_SESSION_CREDENTIAL_CONFLICT:
    case ERROR_NOT_AUTHENTICATED:
    case ERROR_NO_SUCH_LOGON_SESSION:
    case ERROR_LOGON_FAILURE:
    case ERROR_ACCOUNT_RESTRICTION:
    case ERROR_LOGON_TYPE_NOT_GRANTED:
    case ERROR_BAD_USERNAME:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] bool IsUncNotFoundError(DWORD err) noexcept {
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_BAD_NETPATH:
    case ERROR_NO_NET_OR_BAD_PATH:
    case ERROR_BAD_NET_NAME:
    case ERROR_DEV_NOT_EXIST:
    case ERROR_NETWORK_UNREACHABLE:
    case ERROR_HOST_UNREACHABLE:
    case ERROR_NO_NETWORK:
        return true;
    default:
        return false;
    }
}

[[nodiscard]] DWORD EnumerateUncHostSharesOnce(
    const std::wstring& canonical_host,
    const std::function<bool()>& is_cancelled,
    std::vector<UncHostShareEntry>& out_shares) {
    out_shares.clear();
    if (canonical_host.empty()) {
        return ERROR_BAD_PATHNAME;
    }

    std::wstring remote_name = canonical_host;
    NETRESOURCEW nr{};
    nr.dwScope = RESOURCE_GLOBALNET;
    nr.dwType = RESOURCETYPE_ANY;
    nr.dwDisplayType = RESOURCEDISPLAYTYPE_SERVER;
    nr.dwUsage = RESOURCEUSAGE_CONTAINER;
    nr.lpRemoteName = remote_name.data();
    nr.lpProvider = nullptr;

    HANDLE hEnum = nullptr;
    const DWORD open_rc = ::WNetOpenEnumW(
        RESOURCE_GLOBALNET,
        RESOURCETYPE_DISK,
        0,
        &nr,
        &hEnum);
    if (open_rc != NO_ERROR || hEnum == nullptr) {
        return (open_rc == ERROR_NO_MORE_ITEMS) ? NO_ERROR
                                                : (open_rc != NO_ERROR ? open_rc : ERROR_GEN_FAILURE);
    }

    std::vector<uint8_t> buf(16384u);
    std::unordered_set<uint64_t> seen_hashes;
    DWORD final_rc = NO_ERROR;
    while (true) {
        if (is_cancelled && is_cancelled()) {
            final_rc = ERROR_CANCELLED;
            break;
        }
        DWORD count = static_cast<DWORD>(-1);
        DWORD buf_size = static_cast<DWORD>(buf.size());
        const DWORD enum_rc = ::WNetEnumResourceW(hEnum, &count, buf.data(), &buf_size);
        if (enum_rc == ERROR_MORE_DATA && buf_size > buf.size() && buf_size <= (1024u * 1024u)) {
            buf.resize(buf_size);
            continue;
        }
        if (enum_rc == ERROR_NO_MORE_ITEMS) {
            final_rc = NO_ERROR;
            break;
        }
        if (enum_rc != NO_ERROR) {
            final_rc = enum_rc;
            break;
        }
        if (count == 0) {
            final_rc = NO_ERROR;
            break;
        }
        const auto* items = reinterpret_cast<const NETRESOURCEW*>(buf.data());
        for (DWORD i = 0; i < count; ++i) {
            const NETRESOURCEW& item = items[i];
            if (item.lpRemoteName == nullptr || item.lpRemoteName[0] == L'\0') {
                continue;
            }
            if (item.dwType != RESOURCETYPE_DISK && item.dwType != RESOURCETYPE_ANY) {
                continue;
            }
            if (item.dwDisplayType == RESOURCEDISPLAYTYPE_SHAREADMIN) {
                continue;
            }
            std::wstring share_name;
            if (!shell_view::TryParseUncShareRootPath(item.lpRemoteName, nullptr, &share_name)) {
                continue;
            }
            if (share_name.empty() || share_name.back() == L'$') {
                continue;
            }
            std::wstring full_path = canonical_host;
            full_path.push_back(L'\\');
            full_path.append(share_name);
            const uint64_t h = HashNormalizedPathFnv1a64(full_path);
            if (!seen_hashes.insert(h).second) {
                continue;
            }
            out_shares.push_back(UncHostShareEntry{
                std::move(share_name),
                std::move(full_path),
            });
        }
    }
    ::WNetCloseEnum(hEnum);
    return final_rc;
}

[[nodiscard]] DWORD EnumerateUncHostSharesWithOptionalAuth(
    const std::wstring& canonical_host,
    bool allow_interactive_auth,
    HWND auth_owner_hwnd,
    const std::function<bool()>& is_cancelled,
    std::vector<UncHostShareEntry>& out_shares) {
    os::ScopedThreadErrorMode err_guard{};
    DWORD rc = EnumerateUncHostSharesOnce(canonical_host, is_cancelled, out_shares);
    if (rc == NO_ERROR || !allow_interactive_auth || !IsUncAuthError(rc)) {
        return rc;
    }
    if (is_cancelled && is_cancelled()) {
        return ERROR_CANCELLED;
    }

    // Modern Windows 11 CredUI (CredentialUIBroker) relies on COM; detached worker threads
    // start without COM initialized.
    ScopedComMtaInit com_init{};
    const HWND valid_owner =
        (auth_owner_hwnd != nullptr && ::IsWindow(auth_owner_hwnd) != FALSE)
            ? auth_owner_hwnd
            : nullptr;

    // Standard SMB/Lanman hosts authenticate host-level share enumeration against \\host\IPC$,
    // whereas WebDAV redirector hosts ("\\host@SSL" / "\\host@port") do not expose IPC$.
    // Choosing the matching target first prevents double CredUI prompts under CONNECT_PROMPT.
    const bool looks_like_webdav = (canonical_host.find(L'@') != std::wstring::npos);
    std::wstring primary_target = looks_like_webdav ? canonical_host : (canonical_host + L"\\IPC$");
    std::wstring fallback_target = looks_like_webdav ? (canonical_host + L"\\IPC$") : canonical_host;

    NETRESOURCEW auth_nr{};
    auth_nr.dwType = RESOURCETYPE_ANY;
    auth_nr.lpRemoteName = primary_target.data();
    DWORD auth_rc = ::WNetAddConnection3W(
        valid_owner,
        &auth_nr,
        nullptr,
        nullptr,
        CONNECT_INTERACTIVE | CONNECT_PROMPT);
    if (auth_rc == ERROR_BAD_NET_NAME || auth_rc == ERROR_BAD_DEV_TYPE) {
        auth_nr.lpRemoteName = fallback_target.data();
        auth_rc = ::WNetAddConnection3W(
            valid_owner,
            &auth_nr,
            nullptr,
            nullptr,
            CONNECT_INTERACTIVE | CONNECT_PROMPT);
    }
    if (auth_rc != NO_ERROR) {
        return auth_rc;
    }
    if (is_cancelled && is_cancelled()) {
        return ERROR_CANCELLED;
    }
    return EnumerateUncHostSharesOnce(canonical_host, is_cancelled, out_shares);
}

ProcessDriveLabelCache& GetGlobalDriveLabelCache() {
    static ProcessDriveLabelCache s_drive_cache;
    return s_drive_cache;
}

[[nodiscard]] std::wstring QueryMappedDriveShareLabelFromRegistry(wchar_t upper_letter) {
    wchar_t subkey[32]{};
    std::swprintf(subkey, std::size(subkey), L"Network\\%c", upper_letter);
    wchar_t remote_path[MAX_PATH + 1]{};
    DWORD cb_data = sizeof(remote_path) - sizeof(wchar_t);
    DWORD reg_type = 0;
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            subkey,
            L"RemotePath",
            RRF_RT_REG_SZ,
            &reg_type,
            remote_path,
            &cb_data) == ERROR_SUCCESS &&
        remote_path[0] != L'\0') {
        std::wstring_view sv(remote_path);
        while (!sv.empty() && (sv.back() == L'\\' || sv.back() == L'/')) {
            sv.remove_suffix(1);
        }
        const size_t last_sep = sv.find_last_of(L"\\/");
        if (last_sep != std::wstring_view::npos && last_sep + 1 < sv.size()) {
            return std::wstring(sv.substr(last_sep + 1));
        }
        return std::wstring(sv);
    }
    return {};
}

[[nodiscard]] std::wstring ExtractLowercaseExtension(std::wstring_view file_name, bool is_directory) {
    if (is_directory) {
        return {};
    }
    const size_t dot_pos = file_name.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0 || dot_pos + 1 >= file_name.size()) {
        return {};
    }
    std::wstring ext(file_name.substr(dot_pos));
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return ext;
}

[[nodiscard]] bool IsExecutableExt(std::wstring_view lowercase_ext) noexcept {
    return lowercase_ext == L".exe" ||
           lowercase_ext == L".bat" ||
           lowercase_ext == L".cmd" ||
           lowercase_ext == L".msi" ||
           lowercase_ext == L".com";
}

[[nodiscard]] std::wstring ExtractUncShareRoot(std::wstring_view unc_path) {
    if (unc_path.size() < 3 || unc_path[0] != L'\\' || unc_path[1] != L'\\') {
        return std::wstring(unc_path);
    }
    const size_t server_end = unc_path.find(L'\\', 2);
    if (server_end == std::wstring_view::npos) {
        return std::wstring(unc_path);
    }
    const size_t share_end = unc_path.find(L'\\', server_end + 1);
    if (share_end == std::wstring_view::npos) {
        return std::wstring(unc_path);
    }
    return std::wstring(unc_path.substr(0, share_end));
}

template <typename LifetimePtr>
struct ScopedMtaTaskGuard {
    LifetimePtr token;
    bool entered{false};

    explicit ScopedMtaTaskGuard(LifetimePtr t) noexcept : token(std::move(t)) {
        if (!token) {
            return;
        }
        std::lock_guard<std::mutex> lock(token->task_mutex);
        if (!token->alive.load(std::memory_order_acquire)) {
            entered = false;
            return;
        }
        ++token->active_tasks;
        entered = true;
    }

    ~ScopedMtaTaskGuard() noexcept {
        if (!entered || !token) {
            return;
        }
        std::lock_guard<std::mutex> lock(token->task_mutex);
        if (--token->active_tasks == 0) {
            token->task_cv.notify_all();
        }
    }

    ScopedMtaTaskGuard(const ScopedMtaTaskGuard&) = delete;
    ScopedMtaTaskGuard& operator=(const ScopedMtaTaskGuard&) = delete;
};

} // namespace

// ============================================================================
// ContiguousStringArena Implementation
// ============================================================================

ContiguousStringArena::ContiguousStringArena(size_t initial_slab_chars) noexcept
    : initial_slab_chars_((std::clamp)(initial_slab_chars, kMinSlabChars, kDefaultSlabChars)) {}

std::wstring_view ContiguousStringArena::Allocate(std::wstring_view text) {
    if (text.empty()) {
        static constexpr wchar_t kEmptyStr[] = L"";
        return std::wstring_view(kEmptyStr, 0);
    }

    const size_t required = text.size() + 1; // Include null terminator
    if (slabs_.empty() || (slabs_.back().used + required > slabs_.back().capacity)) {
        const size_t target_cap = slabs_.empty()
            ? initial_slab_chars_
            : (std::min)(slabs_.back().capacity * 4, kDefaultSlabChars);
        const size_t slab_cap = (std::max)(target_cap, required * 2);
        Slab new_slab{};
        new_slab.buffer = std::make_unique<wchar_t[]>(slab_cap);
        new_slab.capacity = slab_cap;
        new_slab.used = 0;
        slabs_.push_back(std::move(new_slab));
    }

    Slab& active = slabs_.back();
    wchar_t* dest = active.buffer.get() + active.used;
    std::char_traits<wchar_t>::copy(dest, text.data(), text.size());
    dest[text.size()] = L'\0';
    active.used += required;
    total_chars_ += required;

    return std::wstring_view(dest, text.size());
}

void ContiguousStringArena::Clear() noexcept {
    slabs_.clear();
    total_chars_ = 0;
}

// ============================================================================
// DirectoryEnumerator Static Helpers & Process-Wide Type Cache
// ============================================================================

std::wstring DirectoryEnumerator::NormalizeDirectoryPath(std::wstring_view raw_path) {
    if (shell_view::IsLinuxWslPath(raw_path)) {
        return shell_view::CanonicalizeLinuxWslPath(raw_path);
    }
    if (shell_view::IsUncHostRootPath(raw_path)) {
        return shell_view::CanonicalizeUncHostRootPath(raw_path);
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(raw_path)) {
        return shell_view::PortableDeviceManager::CanonicalizePath(raw_path);
    }
    std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    for (wchar_t& ch : stripped) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (stripped.size() > 3 && stripped.back() == L'\\') {
        stripped.pop_back();
    }
    if (stripped.size() == 2 && stripped[1] == L':') {
        stripped.push_back(L'\\');
    }
    return stripped;
}

std::wstring_view DirectoryEnumerator::GetCachedExtensionTypeName(
    std::wstring_view lowercase_extension_with_dot,
    bool is_directory) {
    auto& cache = GetGlobalTypeCache();

    if (is_directory) {
        {
            std::shared_lock read_lock(cache.mutex);
            if (!cache.directory_type_name.empty()) {
                return cache.directory_type_name;
            }
        }
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                L"Directory",
                FILE_ATTRIBUTE_DIRECTORY,
                &sfi,
                sizeof(sfi),
                SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) != 0 &&
            sfi.szTypeName[0] != L'\0') {
            std::unique_lock write_lock(cache.mutex);
            if (cache.directory_type_name.empty()) {
                cache.directory_type_name = cache.arena.Allocate(sfi.szTypeName);
            }
            return cache.directory_type_name;
        }
        return TrZhEn(L"文件夹", L"File folder");
    }

    const std::wstring key(lowercase_extension_with_dot);
    {
        std::shared_lock read_lock(cache.mutex);
        const auto it = cache.ext_to_type.find(key);
        if (it != cache.ext_to_type.end()) {
            return it->second;
        }
    }

    SHFILEINFOW sfi{};
    std::wstring dummy_name = key.empty() ? L"File" : (L" dummy" + key);
    if (::SHGetFileInfoW(
            dummy_name.c_str(),
            FILE_ATTRIBUTE_NORMAL,
            &sfi,
            sizeof(sfi),
            SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) != 0 &&
        sfi.szTypeName[0] != L'\0') {
        std::unique_lock write_lock(cache.mutex);
        const auto [it, inserted] = cache.ext_to_type.try_emplace(key, std::wstring_view{});
        if (inserted) {
            it->second = cache.arena.Allocate(sfi.szTypeName);
        }
        return it->second;
    }

    if (key.empty() || key.size() <= 1) {
        return TrZhEn(L"文件", L"File");
    }

    const Language lang = I18n::GetLanguage();
    const wchar_t* lang_tag = (lang == Language::EnUS)
                                  ? L"\x01E"
                                  : ((lang == Language::ZhTW) ? L"\x01T" : L"\x01C");
    const std::wstring fallback_key = std::wstring(lang_tag) + key;
    {
        std::shared_lock read_lock(cache.mutex);
        const auto it = cache.ext_to_type.find(fallback_key);
        if (it != cache.ext_to_type.end()) {
            return it->second;
        }
    }

    std::wstring upper_ext(key.substr(1));
    for (wchar_t& ch : upper_ext) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    const std::wstring resolved =
        I18n::IsEnglish() ? (upper_ext + L" File") : ZhUiStr(upper_ext + L" 文件");

    std::unique_lock write_lock(cache.mutex);
    const auto [it, inserted] = cache.ext_to_type.try_emplace(fallback_key, std::wstring_view{});
    if (inserted) {
        it->second = cache.arena.Allocate(resolved);
    }
    return it->second;
}

std::wstring DirectoryEnumerator::GetCachedDriveDisplayLabel(
    wchar_t drive_letter,
    UINT drive_type) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    if (upper < L'A' || upper > L'Z') {
        return is_en ? L"Local Disk" : ZhUiC(L"本地磁盘");
    }

    if (drive_type == DRIVE_UNKNOWN) {
        const wchar_t root_path[4] = {upper, L':', L'\\', L'\0'};
        drive_type = ::GetDriveTypeW(root_path);
    }

    const size_t slot = static_cast<size_t>(upper - L'A');
    auto& dcache = GetGlobalDriveLabelCache();
    std::wstring base_label;
    bool has_cached = false;
    {
        std::shared_lock read_lock(dcache.mutex);
        if (dcache.populated[slot]) {
            base_label = dcache.raw_labels[slot];
            has_cached = true;
        }
    }

    if (!has_cached && drive_type == DRIVE_REMOTE) {
        base_label = QueryMappedDriveShareLabelFromRegistry(upper);
        std::unique_lock write_lock(dcache.mutex);
        if (!dcache.populated[slot]) {
            dcache.raw_labels[slot] = base_label;
            dcache.populated[slot] = true;
        }
    }

    if (base_label.empty()) {
        if (drive_type == DRIVE_REMOTE) {
            base_label = is_en ? L"Network Drive" : ZhUiC(L"网络驱动器");
        } else if (drive_type == DRIVE_REMOVABLE) {
            base_label = is_en ? L"USB Drive" : ZhUiC(L"可移动磁盘");
        } else if (drive_type == DRIVE_CDROM) {
            base_label = is_en ? L"CD/DVD Drive" : ZhUiC(L"DVD 驱动器");
        } else if (drive_type == DRIVE_RAMDISK) {
            base_label = is_en ? L"RAM Disk" : ZhUiC(L"内存盘");
        } else {
            base_label = is_en ? L"Local Disk" : ZhUiC(L"本地磁盘");
        }
    }

    base_label += L" (";
    base_label.push_back(upper);
    base_label += L":)";
    return base_label;
}

void DirectoryEnumerator::UpdateCachedDriveLabel(
    wchar_t drive_letter,
    std::wstring_view raw_volume_name) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    const size_t slot = static_cast<size_t>(upper - L'A');
    auto& dcache = GetGlobalDriveLabelCache();
    std::unique_lock write_lock(dcache.mutex);
    dcache.raw_labels[slot] = std::wstring(raw_volume_name);
    dcache.populated[slot] = true;
}

void DirectoryEnumerator::InvalidateCachedDriveLabel(wchar_t drive_letter) {
    auto& dcache = GetGlobalDriveLabelCache();
    std::unique_lock write_lock(dcache.mutex);
    if (drive_letter == 0) {
        for (size_t i = 0; i < 26; ++i) {
            dcache.populated[i] = false;
            dcache.raw_labels[i].clear();
        }
        return;
    }
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper >= L'A' && upper <= L'Z') {
        const size_t slot = static_cast<size_t>(upper - L'A');
        dcache.populated[slot] = false;
        dcache.raw_labels[slot].clear();
    }
}

void DirectoryEnumerator::RefreshDriveLabelsAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    std::function<void()> on_updated) {
    if (thread_pool == nullptr || !thread_pool->IsRunning()) {
        return;
    }

    auto& dcache = GetGlobalDriveLabelCache();
    if (dcache.refresh_in_flight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    thread_pool->SubmitMta([event_bus, on_updated = std::move(on_updated)]() mutable {
        auto& cache = GetGlobalDriveLabelCache();
        bool any_changed = false;
        const DWORD drive_mask = ::GetLogicalDrives();

        for (int i = 0; i < 26; ++i) {
            const wchar_t upper = static_cast<wchar_t>(L'A' + i);
            if ((drive_mask & (1u << i)) == 0) {
                std::unique_lock write_lock(cache.mutex);
                if (cache.populated[static_cast<size_t>(i)]) {
                    cache.populated[static_cast<size_t>(i)] = false;
                    cache.raw_labels[static_cast<size_t>(i)].clear();
                    any_changed = true;
                }
                continue;
            }

            const wchar_t root_path[4] = {upper, L':', L'\\', L'\0'};
            const UINT dtype = ::GetDriveTypeW(root_path);
            if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
                continue;
            }

            std::wstring new_raw_label;
            if (dtype == DRIVE_REMOTE) {
                new_raw_label = QueryMappedDriveShareLabelFromRegistry(upper);
            } else {
                // Query local & optical/mounted-ISO volume labels on background thread with popups suppressed.
                os::ScopedThreadErrorMode err_guard{};
                wchar_t vol_name[MAX_PATH + 1]{};
                if (::GetVolumeInformationW(
                        root_path,
                        vol_name,
                        MAX_PATH,
                        nullptr,
                        nullptr,
                        nullptr,
                        nullptr,
                        0) != FALSE &&
                    vol_name[0] != L'\0') {
                    new_raw_label = vol_name;
                }
            }

            {
                std::unique_lock write_lock(cache.mutex);
                const size_t slot = static_cast<size_t>(i);
                if (!cache.populated[slot] || cache.raw_labels[slot] != new_raw_label) {
                    cache.raw_labels[slot] = std::move(new_raw_label);
                    cache.populated[slot] = true;
                    any_changed = true;
                }
            }
        }

        cache.refresh_in_flight.store(false, std::memory_order_release);

        if (any_changed && on_updated) {
            if (event_bus != nullptr && !event_bus->IsMainThread()) {
                event_bus->PostCallbackToMainThread(std::move(on_updated));
            } else {
                on_updated();
            }
        }
    });
}

bool DirectoryEnumerator::IsWslLinuxNamespaceRegistered() noexcept {
    constexpr wchar_t kLinuxClsidSubKey[] =
        L"Software\\Classes\\CLSID\\{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}";
    constexpr wchar_t kPinnedVal[] = L"System.IsPinnedToNameSpaceTree";

    // Respect per-user opt-out first if explicitly set in HKCU.
    DWORD val = 0;
    if (ReadRegDwordValue(HKEY_CURRENT_USER, kLinuxClsidSubKey, kPinnedVal, val)) {
        return val != 0;
    }
    if (ReadRegDwordValue(HKEY_LOCAL_MACHINE, kLinuxClsidSubKey, kPinnedVal, val)) {
        return val != 0;
    }
    // Fallback for legacy WSL1/Lxss installations where CLSID might not be pinned yet.
    HKEY hLxss = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss",
            0,
            KEY_READ,
            &hLxss) == ERROR_SUCCESS &&
        hLxss != nullptr) {
        DWORD subkey_count = 0;
        const bool has_subkeys =
            (::RegQueryInfoKeyW(
                 hLxss, nullptr, nullptr, nullptr, &subkey_count,
                 nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) &&
            (subkey_count > 0);
        ::RegCloseKey(hLxss);
        return has_subkeys;
    }
    return false;
}

std::vector<DirectoryEnumerator::WslDistroInfo> DirectoryEnumerator::EnumerateWslDistros() {
    os::ScopedThreadErrorMode err_guard{};
    std::vector<WslDistroInfo> distros;
    bool ok = EnumerateWslDistrosFromRoot(shell_view::kVirtualPathLinux, distros);
    if (!ok || distros.empty()) {
        std::vector<WslDistroInfo> legacy;
        if (EnumerateWslDistrosFromRoot(L"\\\\wsl$", legacy)) {
            ok = true;
            if (!legacy.empty()) {
                distros = std::move(legacy);
            }
        }
    }

    if (ok && IsWslLinuxNamespaceRegistered()) {
        auto& cache = GetGlobalWslDistroCache();
        std::unique_lock write_lock(cache.mutex);
        cache.distros = distros;
        cache.populated = true;
    }
    return distros;
}

std::vector<DirectoryEnumerator::WslDistroInfo> DirectoryEnumerator::GetCachedWslDistros() {
    auto& cache = GetGlobalWslDistroCache();
    std::shared_lock read_lock(cache.mutex);
    return cache.distros;
}

void DirectoryEnumerator::RefreshWslDistrosAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    std::function<void()> on_updated) {
    if (thread_pool == nullptr || !thread_pool->IsRunning()) {
        return;
    }
    auto& cache = GetGlobalWslDistroCache();
    if (!IsWslLinuxNamespaceRegistered()) {
        bool changed = false;
        {
            std::unique_lock write_lock(cache.mutex);
            if (!cache.distros.empty() || !cache.populated) {
                cache.distros.clear();
                cache.populated = true;
                changed = true;
            }
        }
        if (changed && on_updated) {
            if (event_bus != nullptr && !event_bus->IsMainThread()) {
                event_bus->PostCallbackToMainThread(std::move(on_updated));
            } else {
                on_updated();
            }
        }
        return;
    }

    bool expected = false;
    if (!cache.refresh_in_flight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    thread_pool->SubmitMta([event_bus, on_updated = std::move(on_updated)]() mutable {
        auto& c = GetGlobalWslDistroCache();
        os::ScopedThreadErrorMode err_guard{};
        std::vector<WslDistroInfo> fresh;
        bool ok = EnumerateWslDistrosFromRoot(shell_view::kVirtualPathLinux, fresh);
        if (!ok || fresh.empty()) {
            std::vector<WslDistroInfo> legacy;
            if (EnumerateWslDistrosFromRoot(L"\\\\wsl$", legacy)) {
                ok = true;
                if (!legacy.empty()) {
                    fresh = std::move(legacy);
                }
            }
        }

        bool changed = false;
        if (ok) {
            std::unique_lock write_lock(c.mutex);
            if (!c.populated || c.distros != fresh) {
                c.distros = std::move(fresh);
                c.populated = true;
                changed = true;
            }
        }
        c.refresh_in_flight.store(false, std::memory_order_release);

        if (changed && on_updated) {
            if (event_bus != nullptr && !event_bus->IsMainThread()) {
                event_bus->PostCallbackToMainThread(std::move(on_updated));
            } else {
                on_updated();
            }
        }
    });
}

std::wstring DirectoryEnumerator::FormatFileSizeForDisplay(
    uint64_t size_bytes,
    bool is_directory) {
    // Iron Rule: Folder size column is strictly blank (never 0 KB).
    if (is_directory) {
        return {};
    }

    wchar_t buf[64]{};
    constexpr uint64_t kOneKB = 1024ULL;
    constexpr uint64_t kOneMB = 1024ULL * 1024ULL;
    constexpr uint64_t kOneGB = 1024ULL * 1024ULL * 1024ULL;

    if (size_bytes < kOneKB) {
        std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(size_bytes));
    } else if (size_bytes < kOneMB) {
        const uint64_t kb = (size_bytes + 1023ULL) / kOneKB;
        std::swprintf(buf, std::size(buf), L"%llu KB", static_cast<unsigned long long>(kb));
    } else if (size_bytes < kOneGB) {
        const double mb = static_cast<double>(size_bytes) / static_cast<double>(kOneMB);
        std::swprintf(buf, std::size(buf), L"%.1f MB", mb);
    } else {
        const double gb = static_cast<double>(size_bytes) / static_cast<double>(kOneGB);
        std::swprintf(buf, std::size(buf), L"%.2f GB", gb);
    }
    return std::wstring(buf);
}

std::wstring DirectoryEnumerator::FormatFileTimeForDisplay(uint64_t filetime_100ns) {
    if (filetime_100ns == 0) {
        return {};
    }
    FILETIME ft{};
    ft.dwLowDateTime = static_cast<DWORD>(filetime_100ns & 0xFFFFFFFFULL);
    ft.dwHighDateTime = static_cast<DWORD>((filetime_100ns >> 32) & 0xFFFFFFFFULL);

    FILETIME local_ft{};
    SYSTEMTIME st{};
    if (!::FileTimeToLocalFileTime(&ft, &local_ft) ||
        !::FileTimeToSystemTime(&local_ft, &st)) {
        return {};
    }

    wchar_t buf[64]{};
    std::swprintf(
        buf,
        std::size(buf),
        L"%04u/%02u/%02u %02u:%02u",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute);
    return std::wstring(buf);
}

bool DirectoryEnumerator::IsArchiveExtension(std::wstring_view lowercase_ext) noexcept {
    // Reject entering .zip / .7z / .rar as slow zipfldr.dll virtual folders.
    return lowercase_ext == L".zip" ||
           lowercase_ext == L".7z" ||
           lowercase_ext == L".rar";
}

std::wstring DirectoryEnumerator::GetKnownDownloadsPath() {
    struct CachedDownloadsPath {
        std::mutex mutex;
        std::wstring normalized_path;
        uint64_t last_refresh_tick_ms = 0;
        bool initialized = false;
    };
    static CachedDownloadsPath s_cache;
    constexpr uint64_t kRefreshIntervalMs = 5000;

    const uint64_t now_ms = ::GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(s_cache.mutex);
        if (s_cache.initialized && (now_ms - s_cache.last_refresh_tick_ms) < kRefreshIntervalMs) {
            return s_cache.normalized_path;
        }
    }

    std::wstring resolved;
    PWSTR raw = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &raw)) && raw != nullptr) {
        resolved = NormalizeDirectoryPath(raw);
        ::CoTaskMemFree(raw);
    }

    std::lock_guard<std::mutex> lock(s_cache.mutex);
    s_cache.normalized_path = resolved;
    s_cache.last_refresh_tick_ms = now_ms;
    s_cache.initialized = true;
    return s_cache.normalized_path;
}

bool DirectoryEnumerator::IsDownloadsRootPath(std::wstring_view raw_path) {
    if (raw_path.empty()) {
        return false;
    }
    if (::CompareStringOrdinal(
            raw_path.data(),
            static_cast<int>(raw_path.size()),
            L"shell:Downloads",
            -1,
            TRUE) == CSTR_EQUAL) {
        return true;
    }
    const std::wstring downloads = GetKnownDownloadsPath();
    if (downloads.empty()) {
        return false;
    }
    const std::wstring normalized = NormalizeDirectoryPath(raw_path);
    return normalized.size() == downloads.size() &&
           ::CompareStringOrdinal(
               normalized.data(),
               static_cast<int>(normalized.size()),
               downloads.data(),
               static_cast<int>(downloads.size()),
               TRUE) == CSTR_EQUAL;
}

bool DirectoryEnumerator::ShouldSortFoldersFirst(
    std::wstring_view folder_path,
    shell_view::ShellSortField sort_field) {
    if (sort_field == shell_view::ShellSortField::DateAdded) {
        return false;
    }
    if (sort_field == shell_view::ShellSortField::DateModified && IsDownloadsRootPath(folder_path)) {
        return false;
    }
    return true;
}

void DirectoryEnumerator::SortEntryIndices(
    std::span<const DirectoryEntry> entries,
    std::vector<uint32_t>& inout_indices,
    shell_view::ShellSortField sort_field,
    bool ascending,
    bool folders_first) {
    inout_indices.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        inout_indices[i] = static_cast<uint32_t>(i);
    }

    std::sort(inout_indices.begin(), inout_indices.end(), [&](uint32_t idx_a, uint32_t idx_b) {
        const DirectoryEntry& a = entries[idx_a];
        const DirectoryEntry& b = entries[idx_b];

        // Folders first unless chronological timeline mixing is active.
        if (folders_first && a.is_directory != b.is_directory) {
            return a.is_directory;
        }

        int cmp = 0;
        switch (sort_field) {
            case shell_view::ShellSortField::Size:
                if (a.is_directory && b.is_directory) {
                    // When sorting by Size, top folders secondary-sort by Name.
                    cmp = ::StrCmpLogicalW(a.display_name.data(), b.display_name.data());
                    if (cmp == 0) {
                        cmp = ::StrCmpLogicalW(a.raw_name.data(), b.raw_name.data());
                    }
                    if (cmp == 0) {
                        cmp = a.raw_name.compare(b.raw_name);
                    }
                    return cmp < 0;
                }
                if (a.file_size != b.file_size) {
                    cmp = (a.file_size < b.file_size) ? -1 : 1;
                }
                break;

            case shell_view::ShellSortField::DateModified:
                if (a.last_write_time_100ns != b.last_write_time_100ns) {
                    cmp = (a.last_write_time_100ns < b.last_write_time_100ns) ? -1 : 1;
                }
                break;

            case shell_view::ShellSortField::DateAdded:
                if (a.added_time_100ns != b.added_time_100ns) {
                    cmp = (a.added_time_100ns < b.added_time_100ns) ? -1 : 1;
                }
                break;

            case shell_view::ShellSortField::ItemType:
                cmp = ::StrCmpLogicalW(a.type_name.data(), b.type_name.data());
                break;

            case shell_view::ShellSortField::CloudStatus:
                if (a.cloud_sync_state != b.cloud_sync_state) {
                    cmp = (static_cast<uint8_t>(a.cloud_sync_state) < static_cast<uint8_t>(b.cloud_sync_state)) ? -1 : 1;
                }
                break;

            case shell_view::ShellSortField::Location:
                cmp = ::StrCmpLogicalW(
                    a.parent_location.empty() ? L"" : a.parent_location.data(),
                    b.parent_location.empty() ? L"" : b.parent_location.data());
                break;

            case shell_view::ShellSortField::Name:
            default:
                break;
        }

        if (cmp == 0) {
            cmp = ::StrCmpLogicalW(a.display_name.data(), b.display_name.data());
            if (cmp == 0) {
                cmp = ::StrCmpLogicalW(a.raw_name.data(), b.raw_name.data());
            }
            if (cmp == 0) {
                // Deterministic tie-breaker for case-sensitive Linux/WSL siblings (e.g. "Makefile" vs "makefile").
                cmp = a.raw_name.compare(b.raw_name);
            }
        }

        return ascending ? (cmp < 0) : (cmp > 0);
    });
}

// ============================================================================
// DirectoryEnumerator Lifecycle & Asynchronous Operations
// ============================================================================

DirectoryEnumerator::DirectoryEnumerator()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)),
      async_lifetime_(std::make_shared<AsyncLifetimeState>()) {
    watcher_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

DirectoryEnumerator::~DirectoryEnumerator() {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    Shutdown();
    if (watcher_stop_event_ != nullptr) {
        ::CloseHandle(watcher_stop_event_);
        watcher_stop_event_ = nullptr;
    }
}

bool DirectoryEnumerator::Initialize(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    core::ConfigCenter* config_center,
    shell_view::DesktopNamespaceModel* desktop_model) {
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    config_center_ = config_center;
    desktop_model_ = desktop_model;
    alive_token_ = std::make_shared<std::atomic<bool>>(true);
    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        async_lifetime_ = std::make_shared<AsyncLifetimeState>();
    }
    initialized_.store(true, std::memory_order_release);
    return true;
}

void DirectoryEnumerator::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    initialized_.store(false, std::memory_order_release);
    if (const auto lifetime = async_lifetime_) {
        std::unique_lock<std::mutex> lock(lifetime->task_mutex);
        lifetime->alive.store(false, std::memory_order_release);
        lifetime->active_request_token.fetch_add(1, std::memory_order_acq_rel);
        watcher_stop_requested_.store(true, std::memory_order_release);
        if (watcher_stop_event_ != nullptr) {
            ::SetEvent(watcher_stop_event_);
        }
        lifetime->task_cv.wait(lock, [&lifetime]() {
            return lifetime->active_tasks == 0;
        });
    } else {
        watcher_stop_requested_.store(true, std::memory_order_release);
        if (watcher_stop_event_ != nullptr) {
            ::SetEvent(watcher_stop_event_);
        }
    }
    StopWatchingAndCancel();
    {
        std::unique_lock lock(snapshot_mutex_);
        snapshot_ready_cb_ = nullptr;
        current_snapshot_.reset();
    }
    async_lifetime_.reset();
}

void DirectoryEnumerator::SetSnapshotReadyCallback(SnapshotReadyCallback callback) {
    std::unique_lock lock(snapshot_mutex_);
    snapshot_ready_cb_ = std::move(callback);
}

std::shared_ptr<const DirectorySnapshot> DirectoryEnumerator::GetCurrentSnapshot() const {
    std::shared_lock lock(snapshot_mutex_);
    return current_snapshot_;
}

std::wstring DirectoryEnumerator::GetCurrentFolderPath() const {
    std::shared_lock lock(snapshot_mutex_);
    return current_folder_path_;
}

void DirectoryEnumerator::StopWatchingAndCancel() noexcept {
    if (async_lifetime_) {
        async_lifetime_->active_request_token.fetch_add(1, std::memory_order_acq_rel);
    }
    StopDirectoryWatcher();
    std::unique_lock lock(snapshot_mutex_);
    current_snapshot_.reset();
}

void DirectoryEnumerator::NavigateAndEnumerateAsync(
    std::wstring folder_path,
    shell_view::ShellSortField sort_field,
    bool sort_ascending,
    HWND auth_owner_hwnd) {
    const auto alive = alive_token_;
    const auto lifetime = async_lifetime_;
    if (!alive || !alive->load(std::memory_order_acquire) ||
        !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    const uint64_t token =
        lifetime->active_request_token.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::wstring normalized_path = NormalizeDirectoryPath(folder_path);

    {
        std::unique_lock lock(snapshot_mutex_);
        current_folder_path_ = normalized_path;
        current_sort_field_ = sort_field;
        current_sort_ascending_ = sort_ascending;
        if (auth_owner_hwnd != nullptr) {
            last_auth_owner_hwnd_ = auth_owner_hwnd;
        }
    }

    if (shell_view::IsUncHostRootPath(normalized_path)) {
        DispatchUncHostScanAsync(
            alive,
            lifetime,
            token,
            shell_view::CanonicalizeUncHostRootPath(normalized_path),
            sort_field,
            sort_ascending,
            false,
            true,
            auth_owner_hwnd);
        return;
    }

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta([this,
                                 alive,
                                 lifetime,
                                 token,
                                 path = std::move(normalized_path),
                                 sort_field,
                                 sort_ascending,
                                 auth_owner_hwnd]() mutable {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            ScopedMtaTaskGuard task_guard(lifetime);
            if (!task_guard.entered) {
                return;
            }
            if (!alive->load(std::memory_order_acquire) ||
                !lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            ExecuteScanOnMta(
                lifetime,
                token,
                std::move(path),
                sort_field,
                sort_ascending,
                false,
                auth_owner_hwnd);
        });
    } else {
        ExecuteScanOnMta(
            lifetime,
            token,
            std::move(normalized_path),
            sort_field,
            sort_ascending,
            false,
            auth_owner_hwnd);
    }
}

void DirectoryEnumerator::RefreshCurrentDirectoryAsync(bool incremental_watcher_update) {
    const auto alive = alive_token_;
    const auto lifetime = async_lifetime_;
    if (!alive || !alive->load(std::memory_order_acquire) ||
        !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    std::wstring folder_path;
    shell_view::ShellSortField sort_field = shell_view::ShellSortField::Name;
    bool sort_ascending = true;
    HWND auth_owner_hwnd = nullptr;
    {
        std::shared_lock lock(snapshot_mutex_);
        folder_path = current_folder_path_;
        sort_field = current_sort_field_;
        sort_ascending = current_sort_ascending_;
        auth_owner_hwnd = incremental_watcher_update ? nullptr : last_auth_owner_hwnd_;
    }
    if (folder_path.empty()) {
        return;
    }

    const uint64_t token =
        lifetime->active_request_token.fetch_add(1, std::memory_order_acq_rel) + 1;

    if (shell_view::IsUncHostRootPath(folder_path)) {
        DispatchUncHostScanAsync(
            alive,
            lifetime,
            token,
            shell_view::CanonicalizeUncHostRootPath(folder_path),
            sort_field,
            sort_ascending,
            incremental_watcher_update,
            !incremental_watcher_update,
            auth_owner_hwnd);
        return;
    }

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta([this,
                                 alive,
                                 lifetime,
                                 token,
                                 path = std::move(folder_path),
                                 sort_field,
                                 sort_ascending,
                                 incremental_watcher_update,
                                 auth_owner_hwnd]() mutable {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            ScopedMtaTaskGuard task_guard(lifetime);
            if (!task_guard.entered) {
                return;
            }
            if (!alive->load(std::memory_order_acquire) ||
                !lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            ExecuteScanOnMta(
                lifetime,
                token,
                std::move(path),
                sort_field,
                sort_ascending,
                incremental_watcher_update,
                auth_owner_hwnd);
        });
    } else {
        ExecuteScanOnMta(
            lifetime,
            token,
            std::move(folder_path),
            sort_field,
            sort_ascending,
            incremental_watcher_update,
            auth_owner_hwnd);
    }
}

void DirectoryEnumerator::DispatchUncHostScanAsync(
    std::shared_ptr<std::atomic<bool>> alive,
    std::shared_ptr<AsyncLifetimeState> lifetime,
    uint64_t request_token,
    std::wstring canonical_host,
    shell_view::ShellSortField sort_field,
    bool sort_ascending,
    bool is_incremental_update,
    bool allow_interactive_auth,
    HWND auth_owner_hwnd) {
    // Stop any existing physical directory watcher asynchronously without stalling the UI thread.
    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta([this, alive, lifetime, request_token]() {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            ScopedMtaTaskGuard task_guard(lifetime);
            if (!task_guard.entered) {
                return;
            }
            if (!alive->load(std::memory_order_acquire) ||
                !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                return;
            }
            StopDirectoryWatcher();
        });
    } else {
        StopDirectoryWatcher();
    }

    core::EventBus* const ev_bus = event_bus_;
    auto run_unc_scan = [this,
                         alive = std::move(alive),
                         lifetime = std::move(lifetime),
                         ev_bus,
                         request_token,
                         canonical_host = std::move(canonical_host),
                         sort_field,
                         sort_ascending,
                         is_incremental_update,
                         allow_interactive_auth,
                         auth_owner_hwnd]() mutable {
        // NOTE: This runs on a detached worker thread without ScopedMtaTaskGuard so offline
        // hosts or open CredUI prompts never block DirectoryEnumerator::Shutdown() or exhaust
        // the fixed MTA pool. Never dereference `this` on this thread; only touch `this` inside
        // the main-thread callback after verifying `alive` and `lifetime`.
        auto is_cancelled = [&alive, &lifetime, request_token]() noexcept {
            return !alive || !alive->load(std::memory_order_acquire) ||
                   !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                   lifetime->active_request_token.load(std::memory_order_acquire) != request_token;
        };
        if (is_cancelled()) {
            return;
        }

        auto snapshot = std::make_shared<DirectorySnapshot>();
        snapshot->generation_id = request_token;
        snapshot->folder_path = canonical_host;
        snapshot->sort_field = sort_field;
        snapshot->sort_ascending = sort_ascending;
        snapshot->is_incremental_watcher_update = is_incremental_update;
        snapshot->is_read_only_volume = true;

        std::vector<UncHostShareEntry> shares;
        const DWORD rc = EnumerateUncHostSharesWithOptionalAuth(
            canonical_host,
            allow_interactive_auth,
            auth_owner_hwnd,
            is_cancelled,
            shares);

        if (is_cancelled()) {
            return;
        }

        if (rc == NO_ERROR) {
            snapshot->entries.reserve(shares.size());
            const std::wstring_view share_type_label = TrZhEn(L"共享文件夹", L"Network share");
            for (const auto& share : shares) {
                DirectoryEntry entry{};
                entry.id_hash = HashNormalizedPathFnv1a64(share.full_path);
                entry.full_path = snapshot->string_arena.Allocate(share.full_path);
                entry.raw_name = snapshot->string_arena.Allocate(share.name);
                entry.display_name = entry.raw_name;
                entry.type_name = snapshot->string_arena.Allocate(share_type_label);
                entry.file_attributes = FILE_ATTRIBUTE_DIRECTORY;
                entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
                entry.is_directory = true;
                entry.kind = shell_view::ShellItemKind::Directory;
                snapshot->entries.push_back(entry);
            }
            const bool folders_first = (sort_field != shell_view::ShellSortField::DateAdded);
            SortEntryIndices(
                snapshot->entries,
                snapshot->sorted_indices,
                sort_field,
                sort_ascending,
                folders_first);
            snapshot->status =
                snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;
            snapshot->win32_error_code = 0;
        } else {
            snapshot->win32_error_code = static_cast<int32_t>(rc);
            if (rc == ERROR_CANCELLED || IsUncAuthError(rc)) {
                snapshot->status = EnumerationStatus::NetworkAuthRequired;
            } else if (IsUncNotFoundError(rc)) {
                snapshot->status = EnumerationStatus::PathNotFound;
            } else {
                snapshot->status = EnumerationStatus::IoError;
            }
        }

        if (is_cancelled()) {
            return;
        }

        auto deliver_main = [this, alive, lifetime, request_token, snap = std::move(snapshot)]() {
            if (!alive || !alive->load(std::memory_order_acquire) ||
                !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                return;
            }
            SnapshotReadyCallback cb;
            {
                std::unique_lock lock(snapshot_mutex_);
                current_snapshot_ = snap;
                cb = snapshot_ready_cb_;
            }
            if (cb) {
                cb(snap);
            }
        };

        // Synchronize the O(1) EventBus handoff with Shutdown() via lifetime->task_mutex
        // so Shutdown() can never return while a detached thread is touching ev_bus.
        bool posted_async = false;
        {
            std::lock_guard<std::mutex> lock(lifetime->task_mutex);
            if (is_cancelled()) {
                return;
            }
            if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
                ev_bus->PostCallbackToMainThread(std::move(deliver_main));
                posted_async = true;
            }
        }
        if (!posted_async) {
            deliver_main();
        }
    };

    if (ev_bus != nullptr) {
        std::thread(std::move(run_unc_scan)).detach();
    } else {
        run_unc_scan();
    }
}

void DirectoryEnumerator::ResortCurrentSnapshotAsync(
    shell_view::ShellSortField sort_field,
    bool sort_ascending) {
    const auto alive = alive_token_;
    const auto lifetime = async_lifetime_;
    if (!alive || !alive->load(std::memory_order_acquire) ||
        !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    std::shared_ptr<const DirectorySnapshot> base_snapshot;
    {
        std::unique_lock lock(snapshot_mutex_);
        current_sort_field_ = sort_field;
        current_sort_ascending_ = sort_ascending;
        base_snapshot = current_snapshot_;
    }

    if (!base_snapshot) {
        return;
    }

    core::EventBus* const ev_bus = event_bus_;
    const uint64_t token =
        lifetime->active_request_token.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto resort_task = [this, alive, ev_bus, lifetime, token, base_snapshot, sort_field, sort_ascending]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        ScopedMtaTaskGuard task_guard(lifetime);
        if (!task_guard.entered) {
            return;
        }
        if (!alive->load(std::memory_order_acquire) ||
            !lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != token) {
            return;
        }

        // Compute new sorted_indices on MTA worker thread without re-enumerating disk!
        const bool folders_first =
            (sort_field != shell_view::ShellSortField::DateAdded) &&
            !(base_snapshot->is_downloads_root && sort_field == shell_view::ShellSortField::DateModified);
        std::vector<uint32_t> new_indices;
        SortEntryIndices(base_snapshot->entries, new_indices, sort_field, sort_ascending, folders_first);

        if (!alive->load(std::memory_order_acquire) ||
            !lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != token) {
            return;
        }

        // Build a brand-new immutable DirectorySnapshot pinning the root ContiguousStringArena
        // via backing_arena_owner (zero string copies, zero const_cast data race!).
        auto next_snap = std::make_shared<DirectorySnapshot>();
        next_snap->generation_id = token;
        next_snap->folder_path = base_snapshot->folder_path;
        next_snap->status = base_snapshot->status;
        next_snap->win32_error_code = base_snapshot->win32_error_code;
        next_snap->is_search_result = base_snapshot->is_search_result;
        next_snap->is_downloads_root = base_snapshot->is_downloads_root;
        next_snap->is_zip_archive_view = base_snapshot->is_zip_archive_view;
        next_snap->is_portable_device_view = base_snapshot->is_portable_device_view;
        next_snap->is_portable_device_root = base_snapshot->is_portable_device_root;
        next_snap->is_read_only_volume = base_snapshot->is_read_only_volume;
        next_snap->is_cloud_sync_scope = base_snapshot->is_cloud_sync_scope;
        next_snap->cloud_sync_provider_name = base_snapshot->cloud_sync_provider_name;
        next_snap->is_incremental_watcher_update = true;
        next_snap->backing_arena_owner = base_snapshot->backing_arena_owner
            ? base_snapshot->backing_arena_owner
            : base_snapshot;
        next_snap->entries = base_snapshot->entries;
        next_snap->sorted_indices = std::move(new_indices);
        next_snap->sort_field = sort_field;
        next_snap->sort_ascending = sort_ascending;

        std::shared_ptr<const DirectorySnapshot> const_next = std::move(next_snap);
        auto deliver_fn = [this, alive, lifetime, token, snap = std::move(const_next)]() {
            if (!alive || !alive->load(std::memory_order_acquire) ||
                !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != token) {
                return;
            }
            SnapshotReadyCallback cb;
            {
                std::unique_lock lock(snapshot_mutex_);
                current_snapshot_ = snap;
                cb = snapshot_ready_cb_;
            }
            if (cb) {
                cb(snap);
            }
        };

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
            ev_bus->PostCallbackToMainThread(std::move(deliver_fn));
        } else {
            deliver_fn();
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(resort_task));
    } else {
        resort_task();
    }
}

void DirectoryEnumerator::AdoptCachedSnapshotAndWatch(
    std::shared_ptr<const DirectorySnapshot> cached_snapshot) {
    const auto alive = alive_token_;
    const auto lifetime = async_lifetime_;
    if (!alive || !alive->load(std::memory_order_acquire) ||
        !lifetime || !lifetime->alive.load(std::memory_order_acquire) || !cached_snapshot) {
        return;
    }

    const uint64_t token =
        lifetime->active_request_token.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::wstring norm_folder = NormalizeDirectoryPath(cached_snapshot->folder_path);

    {
        std::unique_lock lock(snapshot_mutex_);
        current_snapshot_ = cached_snapshot;
        current_folder_path_ = norm_folder;
        current_sort_field_ = cached_snapshot->sort_field;
        current_sort_ascending_ = cached_snapshot->sort_ascending;
    }

    std::wstring watch_dir = norm_folder;
    if (watch_dir == shell_view::kVirtualPathDesktop ||
        (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(watch_dir))) {
        watch_dir = desktop_model_ != nullptr
            ? desktop_model_->GetPersonalDesktopPath().wstring()
            : std::wstring{};
    } else if (watch_dir.starts_with(L"shell:") ||
               watch_dir.starts_with(L"::{") ||
               shell_view::PortableDeviceManager::IsPortableDevicePath(watch_dir) ||
               shell_view::IsLinuxWslRootPath(watch_dir) ||
               shell_view::IsUncHostRootPath(watch_dir)) {
        watch_dir.clear();
    }

    auto arm_watcher_fn = [this, alive, lifetime, token, watch_dir = std::move(watch_dir)]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        ScopedMtaTaskGuard task_guard(lifetime);
        if (!task_guard.entered) {
            return;
        }
        if (!alive->load(std::memory_order_acquire) ||
            !lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != token) {
            return;
        }
        if (watch_dir.empty()) {
            StopDirectoryWatcher();
        } else {
            StartDirectoryWatcher(watch_dir, token);
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(arm_watcher_fn));
    } else {
        arm_watcher_fn();
    }
}

void DirectoryEnumerator::PopulateDesktopVirtualSnapshot(
    DirectorySnapshot& snapshot,
    bool show_extensions,
    bool show_hidden,
    bool show_super_hidden,
    const std::shared_ptr<AsyncLifetimeState>& lifetime,
    uint64_t request_token) {
    auto append_dir = [&](const std::filesystem::path& dir_path, bool is_public) {
        if (dir_path.empty()) {
            return;
        }
        std::wstring search_pattern = os::FileSystemUtils::ToExtendedLengthPath(dir_path.wstring());
        if (!search_pattern.empty() && search_pattern.back() != L'\\') {
            search_pattern.push_back(L'\\');
        }
        search_pattern.push_back(L'*');

        WIN32_FIND_DATAW fd{};
        HANDLE hFind = ::FindFirstFileExW(
            search_pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            return;
        }

        const std::wstring base_dir = NormalizeDirectoryPath(dir_path.wstring());
        const auto desktop_sync_root =
            !is_public ? shell_view::CloudSyncRootManager::MatchSyncRoot(base_dir) : std::nullopt;
        const bool dir_in_cloud_sync = desktop_sync_root.has_value();
        if (desktop_sync_root.has_value()) {
            snapshot.is_cloud_sync_scope = true;
            snapshot.cloud_sync_provider_name = desktop_sync_root->display_name;
        }
        do {
            const std::wstring_view raw_name(fd.cFileName);
            if (raw_name == L"." || raw_name == L"..") {
                continue;
            }

            const uint32_t attrs = fd.dwFileAttributes;
            if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(raw_name, attrs)) {
                if (!show_super_hidden) {
                    continue;
                }
            } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
                continue;
            }

            const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const std::wstring lower_ext = ExtractLowercaseExtension(raw_name, is_dir);
            const std::wstring disp_name =
                shell_view::DesktopNamespaceModel::ComputeDisplayName(raw_name, is_dir, show_extensions);

            std::wstring full_item_path = base_dir;
            if (!full_item_path.empty() && full_item_path.back() != L'\\') {
                full_item_path.push_back(L'\\');
            }
            full_item_path.append(raw_name);

            const uint64_t size_bytes = is_dir
                ? 0ULL
                : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
            const uint64_t write_time =
                (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                fd.ftLastWriteTime.dwLowDateTime;
            const uint64_t create_time =
                (static_cast<uint64_t>(fd.ftCreationTime.dwHighDateTime) << 32) |
                fd.ftCreationTime.dwLowDateTime;
            const uint64_t added_time = (std::max)(create_time, write_time);

            DirectoryEntry entry{};
            entry.id_hash = HashNormalizedPathFnv1a64(full_item_path);
            entry.full_path = snapshot.string_arena.Allocate(full_item_path);
            entry.raw_name = snapshot.string_arena.Allocate(raw_name);
            entry.display_name = snapshot.string_arena.Allocate(disp_name);
            entry.extension = snapshot.string_arena.Allocate(lower_ext);
            entry.type_name = GetCachedExtensionTypeName(lower_ext, is_dir);
            entry.formatted_date = snapshot.string_arena.Allocate(FormatFileTimeForDisplay(write_time));
            entry.formatted_added_date = (added_time == write_time)
                ? entry.formatted_date
                : snapshot.string_arena.Allocate(FormatFileTimeForDisplay(added_time));
            entry.formatted_size = is_dir
                ? std::wstring_view{}
                : snapshot.string_arena.Allocate(FormatFileSizeForDisplay(size_bytes, false));

            entry.file_size = size_bytes;
            entry.last_write_time_100ns = write_time;
            entry.added_time_100ns = added_time;
            entry.file_attributes = attrs;
            entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
            entry.is_directory = is_dir;
            entry.is_hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
            entry.is_reparse_point = IsNameSurrogateReparsePoint(attrs, fd.dwReserved0);
            entry.is_cloud_placeholder = IsCloudPlaceholderAttributes(attrs);
            entry.cloud_sync_state = shell_view::CloudSyncRootManager::ClassifyCloudSyncState(
                attrs, fd.dwReserved0, dir_in_cloud_sync);
            entry.is_archive = !is_dir && IsArchiveExtension(lower_ext);
            entry.is_shortcut = !is_dir && (lower_ext == L".lnk" || lower_ext == L".url");
            entry.is_executable = !is_dir && IsExecutableExt(lower_ext);
            entry.is_public_desktop = is_public;

            if (is_dir) {
                entry.kind = shell_view::ShellItemKind::Directory;
            } else if (lower_ext == L".lnk") {
                entry.kind = shell_view::ShellItemKind::ShortcutLnk;
            } else if (lower_ext == L".url") {
                entry.kind = shell_view::ShellItemKind::ShortcutUrl;
            } else {
                entry.kind = shell_view::ShellItemKind::File;
            }

            snapshot.entries.push_back(entry);
            if ((snapshot.entries.size() & 63u) == 0u && lifetime &&
                (!lifetime->alive.load(std::memory_order_acquire) ||
                 lifetime->active_request_token.load(std::memory_order_acquire) != request_token)) {
                break;
            }
        } while (::FindNextFileW(hFind, &fd) != FALSE);

        ::FindClose(hFind);
    };

    if (desktop_model_ != nullptr) {
        // Include enabled Desktop system virtual icons (This PC, Recycle Bin,
        // User's Files, Network) using the lightweight virtual-only snapshot (<=5 items)
        // instead of deep-copying 10,000+ physical desktop items.
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const std::wstring sys_folder_type = is_en ? L"System Folder" : ZhUiC(L"系统文件夹");
        const auto virtual_items = desktop_model_->GetVirtualItemsSnapshot();
        for (const auto& vitem : virtual_items) {
            if (!vitem.is_virtual_node) {
                continue;
            }
            std::wstring nav_target = vitem.full_path;
            if (vitem.kind == shell_view::ShellItemKind::VirtualThisPc) {
                nav_target = std::wstring(shell_view::kVirtualPathThisPc);
            } else if (vitem.kind == shell_view::ShellItemKind::VirtualRecycleBin) {
                nav_target = std::wstring(shell_view::kVirtualPathRecycleBin);
            }

            DirectoryEntry ventry{};
            ventry.id_hash = HashNormalizedPathFnv1a64(nav_target);
            ventry.full_path = snapshot.string_arena.Allocate(nav_target);
            ventry.raw_name = snapshot.string_arena.Allocate(vitem.display_name);
            ventry.display_name = ventry.raw_name;
            ventry.extension = std::wstring_view{};
            ventry.type_name = snapshot.string_arena.Allocate(sys_folder_type);
            ventry.formatted_date = std::wstring_view{};
            ventry.formatted_size = std::wstring_view{};
            ventry.visual_name_weight = ComputeVisualLengthWeight(ventry.display_name);
            ventry.kind = vitem.kind;
            ventry.is_directory = true;
            ventry.is_virtual_node = true;
            snapshot.entries.push_back(ventry);
        }

        append_dir(desktop_model_->GetPersonalDesktopPath(), false);
        append_dir(desktop_model_->GetPublicDesktopPath(), true);
    } else {
        PWSTR known_path = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &known_path)) && known_path) {
            append_dir(std::filesystem::path(known_path), false);
            ::CoTaskMemFree(known_path);
        }
        PWSTR pub_path = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_PublicDesktop, 0, nullptr, &pub_path)) && pub_path) {
            append_dir(std::filesystem::path(pub_path), true);
            ::CoTaskMemFree(pub_path);
        }
    }
}

void DirectoryEnumerator::ExecuteScanOnMta(
    std::shared_ptr<AsyncLifetimeState> lifetime,
    uint64_t request_token,
    std::wstring folder_path,
    shell_view::ShellSortField sort_field,
    bool sort_ascending,
    bool is_incremental_update,
    HWND auth_owner_hwnd,
    bool allow_interactive_auth) {
    const auto alive = alive_token_;
    if (!alive ||
        !alive->load(std::memory_order_acquire) ||
        !lifetime ||
        !lifetime->alive.load(std::memory_order_acquire) ||
        lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
        return;
    }

    core::EventBus* const ev_bus = event_bus_;
    bool show_extensions = true;
    bool show_hidden = false;
    bool show_super_hidden = false;
    if (config_center_ != nullptr) {
        const auto cfg = config_center_->GetConfig();
        show_extensions = cfg.file_manager.show_file_extensions;
        show_hidden = cfg.file_manager.show_hidden_files;
        show_super_hidden = cfg.file_manager.show_super_hidden_files;
    }

    auto snapshot = std::make_shared<DirectorySnapshot>();
    snapshot->generation_id = request_token;
    snapshot->folder_path = folder_path;
    snapshot->sort_field = sort_field;
    snapshot->sort_ascending = sort_ascending;
    snapshot->is_incremental_watcher_update = is_incremental_update;
    snapshot->is_downloads_root = IsDownloadsRootPath(folder_path);
    if (const auto sync_root = shell_view::CloudSyncRootManager::MatchSyncRoot(folder_path)) {
        snapshot->is_cloud_sync_scope = true;
        snapshot->cloud_sync_provider_name = sync_root->display_name;
    } else if (folder_path.size() >= 2 && folder_path[1] == L':') {
        CF_SYNC_ROOT_PROVIDER_INFO prov_info{};
        DWORD ret_len = 0;
        if (SUCCEEDED(::CfGetSyncRootInfoByPath(
                folder_path.c_str(),
                CF_SYNC_ROOT_INFO_PROVIDER,
                &prov_info,
                sizeof(prov_info),
                &ret_len))) {
            snapshot->is_cloud_sync_scope = true;
            snapshot->cloud_sync_provider_name = prov_info.ProviderName;
            if (shell_view::CloudSyncRootManager::GetCachedSyncRoots().empty()) {
                (void)shell_view::CloudSyncRootManager::EnumerateSyncRoots();
                if (const auto refreshed = shell_view::CloudSyncRootManager::MatchSyncRoot(folder_path)) {
                    snapshot->cloud_sync_provider_name = refreshed->display_name;
                }
            }
        }
    }
    const bool folders_first =
        (sort_field != shell_view::ShellSortField::DateAdded) &&
        !(snapshot->is_downloads_root && sort_field == shell_view::ShellSortField::DateModified);

    auto deliver_to_main = [this, alive, ev_bus, lifetime, request_token](std::shared_ptr<const DirectorySnapshot> snap) {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        auto main_task = [this, alive, lifetime, request_token, snap = std::move(snap)]() {
            if (!alive || !alive->load(std::memory_order_acquire) ||
                !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                return;
            }
            SnapshotReadyCallback cb;
            {
                std::unique_lock lock(snapshot_mutex_);
                current_snapshot_ = snap;
                cb = snapshot_ready_cb_;
            }
            if (cb) {
                cb(snap);
            }
        };
        if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
            ev_bus->PostCallbackToMainThread(std::move(main_task));
        } else {
            main_task();
        }
    };

    // Check if folder_path is the Desktop namespace ("shell:Desktop" or PersonalDesktop)
    const bool is_desktop_ns =
        (folder_path == shell_view::kVirtualPathDesktop) ||
        (desktop_model_ != nullptr && desktop_model_->IsDesktopFolderPath(folder_path));

    if (is_desktop_ns) {
        PopulateDesktopVirtualSnapshot(
            *snapshot, show_extensions, show_hidden, show_super_hidden, lifetime, request_token);
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
            return;
        }
        SortEntryIndices(snapshot->entries, snapshot->sorted_indices, sort_field, sort_ascending, folders_first);
        snapshot->status = snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
            return;
        }
        if (desktop_model_ != nullptr) {
            // DesktopNamespaceModel already watches Personal & Public Desktop with storm coalescing
            // and publishes DesktopNamespaceChangedEvent; avoid running a redundant duplicate watcher.
            StopDirectoryWatcher();
        }
        deliver_to_main(snapshot);
        return;
    }

    // Standard WPD (MTP / PTP) portable device browsing (device root -> storages -> folders/files)
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(folder_path)) {
        StopDirectoryWatcher();
        const std::wstring canonical_wpd = shell_view::PortableDeviceManager::CanonicalizePath(folder_path);
        snapshot->folder_path = canonical_wpd;
        snapshot->is_portable_device_view = true;
        snapshot->is_portable_device_root =
            shell_view::PortableDeviceManager::IsPortableDeviceRootPath(canonical_wpd);
        snapshot->is_cloud_sync_scope = false;
        snapshot->cloud_sync_provider_name.clear();

        std::vector<shell_view::PortableDeviceItem> wpd_items;
        bool is_ro = snapshot->is_portable_device_root;
        shell_view::PortableDeviceError wpd_err = shell_view::PortableDeviceError::None;
        const bool ok = shell_view::PortableDeviceManager::ListDirectory(
            canonical_wpd,
            wpd_items,
            &is_ro,
            &wpd_err,
            &lifetime->active_request_token,
            request_token);

        if (!lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
            return;
        }

        snapshot->is_read_only_volume = is_ro || snapshot->is_portable_device_root;
        if (!ok) {
            switch (wpd_err) {
                case shell_view::PortableDeviceError::Cancelled:
                    snapshot->status = EnumerationStatus::Cancelled;
                    return;
                case shell_view::PortableDeviceError::DeviceNotFound:
                case shell_view::PortableDeviceError::PathNotFound:
                    snapshot->status = EnumerationStatus::PathNotFound;
                    break;
                case shell_view::PortableDeviceError::AccessDenied:
                    snapshot->status = EnumerationStatus::AccessDenied;
                    break;
                default:
                    snapshot->status = EnumerationStatus::IoError;
                    break;
            }
            deliver_to_main(snapshot);
            return;
        }

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        snapshot->entries.reserve(wpd_items.size());
        for (const auto& wi : wpd_items) {
            if (wi.is_hidden && !show_hidden) {
                continue;
            }
            const std::wstring lower_ext = ExtractLowercaseExtension(wi.name, wi.is_directory);
            std::wstring disp_name = wi.name;
            if (!wi.is_directory && !show_extensions && !lower_ext.empty() &&
                wi.name.size() > lower_ext.size()) {
                disp_name = wi.name.substr(0, wi.name.size() - lower_ext.size());
            }

            DirectoryEntry entry{};
            entry.id_hash = HashNormalizedPathFnv1a64(wi.full_path);
            entry.full_path = snapshot->string_arena.Allocate(wi.full_path);
            entry.raw_name = snapshot->string_arena.Allocate(wi.name);
            entry.display_name = snapshot->string_arena.Allocate(disp_name);
            entry.extension = snapshot->string_arena.Allocate(lower_ext);
            if (wi.is_storage) {
                const std::wstring storage_type_str = wi.is_removable_storage
                    ? (is_en ? L"Removable storage" : std::wstring(ZhUiC(L"可移动存储")))
                    : (is_en ? L"Internal storage" : std::wstring(ZhUiC(L"内部存储")));
                entry.type_name = snapshot->string_arena.Allocate(storage_type_str);
                entry.is_storage_volume = true;
                entry.is_removable_storage = wi.is_removable_storage;
                entry.storage_free_bytes = wi.storage_free_bytes;
                entry.storage_total_bytes = wi.storage_capacity_bytes;
                entry.file_size = wi.storage_capacity_bytes;
            } else {
                entry.type_name = GetCachedExtensionTypeName(lower_ext, wi.is_directory);
                entry.formatted_size = wi.is_directory
                    ? std::wstring_view{}
                    : snapshot->string_arena.Allocate(FormatFileSizeForDisplay(wi.size_bytes, false));
                entry.file_size = wi.size_bytes;
            }
            entry.formatted_date = snapshot->string_arena.Allocate(
                FormatFileTimeForDisplay(wi.last_write_time_100ns));
            entry.formatted_added_date = entry.formatted_date;
            entry.last_write_time_100ns = wi.last_write_time_100ns;
            entry.added_time_100ns = (std::max)(wi.created_time_100ns, wi.last_write_time_100ns);
            entry.file_attributes =
                (wi.is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) |
                (wi.is_hidden ? FILE_ATTRIBUTE_HIDDEN : 0u);
            entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
            entry.is_directory = wi.is_directory;
            entry.is_hidden = wi.is_hidden;
            entry.is_archive = !wi.is_directory && IsArchiveExtension(lower_ext);
            entry.is_shortcut = !wi.is_directory && (lower_ext == L".lnk" || lower_ext == L".url");
            entry.is_executable = !wi.is_directory && IsExecutableExt(lower_ext);
            entry.kind = wi.is_directory
                ? shell_view::ShellItemKind::Directory
                : shell_view::ShellItemKind::File;
            snapshot->entries.push_back(entry);
        }
        SortEntryIndices(snapshot->entries, snapshot->sorted_indices, sort_field, sort_ascending, folders_first);
        snapshot->status = snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;
        deliver_to_main(snapshot);
        return;
    }

    // Virtual .zip archive folder browsing (archive root or inner subfolder)
    if (const auto zip_split = ZipArchiveReader::SplitZipVirtualPath(folder_path); zip_split.has_value()) {
        snapshot->is_zip_archive_view = true;
        snapshot->is_cloud_sync_scope = false;
        snapshot->cloud_sync_provider_name.clear();
        std::vector<ZipDirectoryItem> zip_items;
        ZipOpenError zip_err = ZipOpenError::None;
        uint32_t zip_win32_err = 0;
        const bool ok = ZipArchiveReader::ListDirectory(
            zip_split->archive_path,
            zip_split->inner_path,
            zip_items,
            &zip_err,
            &zip_win32_err);
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
            return;
        }
        StopDirectoryWatcher();
        if (!ok) {
            snapshot->win32_error_code = static_cast<int32_t>(zip_win32_err);
            snapshot->is_read_only_volume = true;
            switch (zip_err) {
                case ZipOpenError::InvalidArchive:
                    snapshot->status = EnumerationStatus::InvalidArchive;
                    break;
                case ZipOpenError::FileNotFound:
                    snapshot->status = EnumerationStatus::PathNotFound;
                    break;
                case ZipOpenError::AccessDenied:
                    snapshot->status = EnumerationStatus::AccessDenied;
                    break;
                case ZipOpenError::NotADirectory:
                    snapshot->status = EnumerationStatus::NotADirectory;
                    break;
                default:
                    snapshot->status = EnumerationStatus::IoError;
                    break;
            }
            deliver_to_main(snapshot);
            return;
        }
        snapshot->entries.reserve(zip_items.size());
        std::wstring base_dir = folder_path;
        if (!base_dir.empty() && base_dir.back() != L'\\') {
            base_dir.push_back(L'\\');
        }
        for (const auto& zi : zip_items) {
            const std::wstring full_item_path = base_dir + zi.name;
            const std::wstring lower_ext = ExtractLowercaseExtension(zi.name, zi.is_directory);
            std::wstring disp_name = zi.name;
            if (!zi.is_directory && !show_extensions && !lower_ext.empty() &&
                zi.name.size() > lower_ext.size()) {
                disp_name = zi.name.substr(0, zi.name.size() - lower_ext.size());
            }

            DirectoryEntry entry{};
            entry.id_hash = HashNormalizedPathFnv1a64(full_item_path);
            entry.full_path = snapshot->string_arena.Allocate(full_item_path);
            entry.raw_name = snapshot->string_arena.Allocate(zi.name);
            entry.display_name = snapshot->string_arena.Allocate(disp_name);
            entry.extension = snapshot->string_arena.Allocate(lower_ext);
            entry.type_name = GetCachedExtensionTypeName(lower_ext, zi.is_directory);
            entry.formatted_date = snapshot->string_arena.Allocate(FormatFileTimeForDisplay(zi.last_write_time_100ns));
            entry.formatted_added_date = entry.formatted_date;
            entry.formatted_size = zi.is_directory
                ? std::wstring_view{}
                : snapshot->string_arena.Allocate(FormatFileSizeForDisplay(zi.uncompressed_size, false));
            entry.file_size = zi.uncompressed_size;
            entry.last_write_time_100ns = zi.last_write_time_100ns;
            entry.added_time_100ns = zi.last_write_time_100ns;
            entry.file_attributes = zi.is_directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
            entry.is_directory = zi.is_directory;
            entry.is_archive = !zi.is_directory && IsArchiveExtension(lower_ext);
            entry.is_shortcut = !zi.is_directory && (lower_ext == L".lnk" || lower_ext == L".url");
            entry.is_executable = !zi.is_directory && IsExecutableExt(lower_ext);
            entry.kind = zi.is_directory
                ? shell_view::ShellItemKind::Directory
                : shell_view::ShellItemKind::File;
            snapshot->entries.push_back(entry);
        }
        SortEntryIndices(snapshot->entries, snapshot->sorted_indices, sort_field, sort_ascending, folders_first);
        snapshot->status = snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;
        deliver_to_main(snapshot);
        return;
    }

    // Virtual WSL / Linux root ("\\wsl.localhost") via Plan 9 Network Provider (zero VM wakeup)
    if (shell_view::IsLinuxWslRootPath(folder_path)) {
        StopDirectoryWatcher();
        snapshot->folder_path = std::wstring(shell_view::kVirtualPathLinux);
        snapshot->is_read_only_volume = true;
        const std::vector<WslDistroInfo> distros = EnumerateWslDistros();
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
            return;
        }
        snapshot->entries.reserve(distros.size());
        const std::wstring_view distro_type_label = TrZhEn(L"Linux 发行版", L"Linux distribution");
        for (const auto& distro : distros) {
            DirectoryEntry entry{};
            entry.id_hash = HashNormalizedPathFnv1a64(distro.root_path);
            entry.full_path = snapshot->string_arena.Allocate(distro.root_path);
            entry.raw_name = snapshot->string_arena.Allocate(distro.name);
            entry.display_name = entry.raw_name;
            entry.type_name = snapshot->string_arena.Allocate(distro_type_label);
            // Standard directory attributes; Windows Shell resolves \\wsl.localhost\<Distro>
            // to the native network-share folder icon (imageres.dll,-143) without waking WSL.
            entry.file_attributes = FILE_ATTRIBUTE_DIRECTORY;
            entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
            entry.is_directory = true;
            entry.kind = shell_view::ShellItemKind::Directory;
            snapshot->entries.push_back(entry);
        }
        SortEntryIndices(snapshot->entries, snapshot->sorted_indices, sort_field, sort_ascending, folders_first);
        snapshot->status = snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;
        deliver_to_main(snapshot);
        return;
    }

    // Standard or Extended-Length Physical / UNC Directory Scan
    snapshot->is_read_only_volume = os::DriveStorageUtils::IsPathOnReadOnlyVolume(folder_path);
    os::ScopedThreadErrorMode enum_err_guard{};
    std::wstring extended_dir = os::FileSystemUtils::ToExtendedLengthPath(folder_path);
    if (!extended_dir.empty() && extended_dir.back() != L'\\') {
        extended_dir.push_back(L'\\');
    }
    const std::wstring search_pattern = extended_dir + L"*";

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = ::FindFirstFileExW(
        search_pattern.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);

    if (hFind == INVALID_HANDLE_VALUE) {
        DWORD err = ::GetLastError();

        // Deep-Water Guard 4: SMB/NAS Interactive Credential Authentication
        // (Skip for WSL Plan 9 paths, passive watcher refreshes, and post-auth retries.)
        bool auth_cancelled_or_failed = false;
        if (allow_interactive_auth &&
            !is_incremental_update &&
            shell_view::NativeContextMenuHost::IsNetworkUncPath(folder_path) &&
            !shell_view::IsLinuxWslPath(folder_path) &&
            IsUncAuthError(err)) {
            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                return;
            }
            std::wstring share_root = ExtractUncShareRoot(folder_path);
            if (ev_bus != nullptr) {
                // Offload blocking CredUI onto a detached thread without holding ScopedMtaTaskGuard
                // so closing the window or shutting down while CredUI is open never deadlocks the UI
                // thread in DirectoryEnumerator::Shutdown() or starves the fixed MTA pool.
                StopDirectoryWatcher();
                std::thread([this,
                             alive,
                             lifetime,
                             ev_bus,
                             request_token,
                             folder_path = std::move(folder_path),
                             share_root = std::move(share_root),
                             sort_field,
                             sort_ascending,
                             auth_owner_hwnd]() mutable {
                    ScopedComMtaInit com_init{};
                    os::ScopedThreadErrorMode auth_err_guard{};
                    NETRESOURCEW nr{};
                    nr.dwType = RESOURCETYPE_DISK;
                    nr.lpRemoteName = share_root.data();

                    const HWND valid_owner =
                        (auth_owner_hwnd != nullptr && ::IsWindow(auth_owner_hwnd) != FALSE)
                            ? auth_owner_hwnd
                            : nullptr;
                    const DWORD net_res = ::WNetAddConnection3W(
                        valid_owner,
                        &nr,
                        nullptr,
                        nullptr,
                        CONNECT_INTERACTIVE | CONNECT_PROMPT);

                    auto main_continuation = [this,
                                              alive,
                                              lifetime,
                                              request_token,
                                              folder_path = std::move(folder_path),
                                              sort_field,
                                              sort_ascending,
                                              auth_owner_hwnd,
                                              net_res]() mutable {
                        if (!alive || !alive->load(std::memory_order_acquire) ||
                            !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                            lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                            return;
                        }
                        if (net_res == NO_ERROR) {
                            if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                                thread_pool_->SubmitMta([this,
                                                         alive,
                                                         lifetime,
                                                         request_token,
                                                         path = std::move(folder_path),
                                                         sort_field,
                                                         sort_ascending,
                                                         auth_owner_hwnd]() mutable {
                                    if (!alive || !alive->load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    ScopedMtaTaskGuard task_guard(lifetime);
                                    if (!task_guard.entered) {
                                        return;
                                    }
                                    if (!alive->load(std::memory_order_acquire) ||
                                        !lifetime->alive.load(std::memory_order_acquire) ||
                                        lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                                        return;
                                    }
                                    ExecuteScanOnMta(
                                        lifetime,
                                        request_token,
                                        std::move(path),
                                        sort_field,
                                        sort_ascending,
                                        false,
                                        auth_owner_hwnd,
                                        false);
                                });
                            } else {
                                ExecuteScanOnMta(
                                    lifetime,
                                    request_token,
                                    std::move(folder_path),
                                    sort_field,
                                    sort_ascending,
                                    false,
                                    auth_owner_hwnd,
                                    false);
                            }
                            return;
                        }

                        auto err_snap = std::make_shared<DirectorySnapshot>();
                        err_snap->generation_id = request_token;
                        err_snap->folder_path = std::move(folder_path);
                        err_snap->sort_field = sort_field;
                        err_snap->sort_ascending = sort_ascending;
                        err_snap->is_read_only_volume = true;
                        err_snap->win32_error_code = static_cast<int32_t>(net_res);
                        if (net_res == ERROR_CANCELLED || IsUncAuthError(net_res)) {
                            err_snap->status = EnumerationStatus::NetworkAuthRequired;
                        } else if (IsUncNotFoundError(net_res)) {
                            err_snap->status = EnumerationStatus::PathNotFound;
                        } else {
                            err_snap->status = EnumerationStatus::IoError;
                        }
                        SnapshotReadyCallback cb;
                        {
                            std::unique_lock lock(snapshot_mutex_);
                            current_snapshot_ = err_snap;
                            cb = snapshot_ready_cb_;
                        }
                        if (cb) {
                            cb(err_snap);
                        }
                    };

                    std::lock_guard<std::mutex> lock(lifetime->task_mutex);
                    if (!alive || !alive->load(std::memory_order_acquire) ||
                        !lifetime->alive.load(std::memory_order_acquire) ||
                        lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                        return;
                    }
                    ev_bus->PostCallbackToMainThread(std::move(main_continuation));
                }).detach();
                return;
            }

            NETRESOURCEW nr{};
            nr.dwType = RESOURCETYPE_DISK;
            nr.lpRemoteName = share_root.data();

            const HWND valid_owner =
                (auth_owner_hwnd != nullptr && ::IsWindow(auth_owner_hwnd) != FALSE)
                    ? auth_owner_hwnd
                    : nullptr;
            const DWORD net_res = ::WNetAddConnection3W(
                valid_owner,
                &nr,
                nullptr,
                nullptr,
                CONNECT_INTERACTIVE | CONNECT_PROMPT);
            if (net_res == NO_ERROR) {
                hFind = ::FindFirstFileExW(
                    search_pattern.c_str(),
                    FindExInfoBasic,
                    &fd,
                    FindExSearchNameMatch,
                    nullptr,
                    FIND_FIRST_EX_LARGE_FETCH);
                if (hFind == INVALID_HANDLE_VALUE) {
                    err = ::GetLastError();
                }
            } else {
                err = net_res;
                auth_cancelled_or_failed = (net_res == ERROR_CANCELLED || IsUncAuthError(net_res));
            }
        }

        if (hFind == INVALID_HANDLE_VALUE) {
            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
                return;
            }
            // Empty root directories (e.g. FAT32/exFAT/VHD roots with no "."/".." entries)
            // return ERROR_FILE_NOT_FOUND from FindFirstFileExW("X:\*") even though the
            // directory exists and is accessible.
            if (err == ERROR_FILE_NOT_FOUND) {
                const DWORD dir_attrs = ::GetFileAttributesW(extended_dir.c_str());
                if (dir_attrs != INVALID_FILE_ATTRIBUTES &&
                    (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    snapshot->status = EnumerationStatus::Empty;
                    snapshot->win32_error_code = 0;
                    if (!is_incremental_update) {
                        StartDirectoryWatcher(folder_path, request_token);
                    }
                    deliver_to_main(snapshot);
                    return;
                }
            }
            StopDirectoryWatcher();
            snapshot->win32_error_code = static_cast<int32_t>(err);
            snapshot->is_read_only_volume = true;
            const bool is_network_unc =
                shell_view::NativeContextMenuHost::IsNetworkUncPath(folder_path) &&
                !shell_view::IsLinuxWslPath(folder_path);
            if (auth_cancelled_or_failed || (is_network_unc && IsUncAuthError(err))) {
                snapshot->status = EnumerationStatus::NetworkAuthRequired;
            } else if (err == ERROR_ACCESS_DENIED ||
                       err == ERROR_PRIVILEGE_NOT_HELD ||
                       err == ERROR_LOGON_FAILURE ||
                       err == ERROR_INVALID_PASSWORD) {
                snapshot->status = EnumerationStatus::AccessDenied;
            } else if (err == ERROR_DIRECTORY) {
                snapshot->status = EnumerationStatus::NotADirectory;
            } else if (IsUncNotFoundError(err)) {
                snapshot->status = EnumerationStatus::PathNotFound;
            } else {
                snapshot->status = EnumerationStatus::IoError;
            }
            deliver_to_main(snapshot);
            return;
        }
    }

    const bool is_slow_unc = shell_view::NativeContextMenuHost::IsNetworkUncPath(folder_path);
    const uint64_t scan_start_tick = ::GetTickCount64();
    bool progressive_first_screen_sent = false;

    std::wstring base_prefix = folder_path;
    if (!base_prefix.empty() && base_prefix.back() != L'\\') {
        base_prefix.push_back(L'\\');
    }

    snapshot->entries.reserve(256);

    do {
        if ((snapshot->entries.size() & 0x3Fu) == 0 &&
            (!lifetime->alive.load(std::memory_order_acquire) ||
             lifetime->active_request_token.load(std::memory_order_acquire) != request_token)) {
            ::FindClose(hFind);
            return;
        }

        const std::wstring_view raw_name(fd.cFileName);
        if (raw_name == L"." || raw_name == L"..") {
            continue;
        }

        const uint32_t attrs = fd.dwFileAttributes;
        if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(raw_name, attrs)) {
            if (!show_super_hidden) {
                continue;
            }
        } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
            continue;
        }

        const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring lower_ext = ExtractLowercaseExtension(raw_name, is_dir);
        const std::wstring disp_name =
            shell_view::DesktopNamespaceModel::ComputeDisplayName(raw_name, is_dir, show_extensions);

        std::wstring full_item_path;
        full_item_path.reserve(base_prefix.size() + raw_name.size());
        full_item_path.append(base_prefix);
        full_item_path.append(raw_name);

        const uint64_t size_bytes = is_dir
            ? 0ULL
            : ((static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow);
        const uint64_t write_time =
            (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
            fd.ftLastWriteTime.dwLowDateTime;
        const uint64_t create_time =
            (static_cast<uint64_t>(fd.ftCreationTime.dwHighDateTime) << 32) |
            fd.ftCreationTime.dwLowDateTime;
        const uint64_t added_time = (std::max)(create_time, write_time);

        DirectoryEntry entry{};
        entry.id_hash = HashNormalizedPathFnv1a64(full_item_path);
        entry.full_path = snapshot.get()->string_arena.Allocate(full_item_path);
        entry.raw_name = snapshot.get()->string_arena.Allocate(raw_name);
        entry.display_name = snapshot.get()->string_arena.Allocate(disp_name);
        entry.extension = snapshot.get()->string_arena.Allocate(lower_ext);
        entry.type_name = GetCachedExtensionTypeName(lower_ext, is_dir);
        entry.formatted_date = snapshot.get()->string_arena.Allocate(FormatFileTimeForDisplay(write_time));
        entry.formatted_added_date = (added_time == write_time)
            ? entry.formatted_date
            : snapshot.get()->string_arena.Allocate(FormatFileTimeForDisplay(added_time));
        // Folder size is strictly blank (never 0 KB).
        entry.formatted_size = is_dir
            ? std::wstring_view{}
            : snapshot.get()->string_arena.Allocate(FormatFileSizeForDisplay(size_bytes, false));

        entry.file_size = size_bytes;
        entry.last_write_time_100ns = write_time;
        entry.added_time_100ns = added_time;
        entry.file_attributes = attrs;
        entry.visual_name_weight = ComputeVisualLengthWeight(entry.display_name);
        entry.is_directory = is_dir;
        entry.is_hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
        entry.is_reparse_point = IsNameSurrogateReparsePoint(attrs, fd.dwReserved0);
        entry.is_cloud_placeholder = IsCloudPlaceholderAttributes(attrs);
        entry.cloud_sync_state = shell_view::CloudSyncRootManager::ClassifyCloudSyncState(
            attrs, fd.dwReserved0, snapshot->is_cloud_sync_scope);
        entry.is_archive = !is_dir && IsArchiveExtension(lower_ext);
        entry.is_shortcut = !is_dir && (lower_ext == L".lnk" || lower_ext == L".url");
        entry.is_executable = !is_dir && IsExecutableExt(lower_ext);

        if (is_dir) {
            entry.kind = shell_view::ShellItemKind::Directory;
        } else if (lower_ext == L".lnk") {
            entry.kind = shell_view::ShellItemKind::ShortcutLnk;
        } else if (lower_ext == L".url") {
            entry.kind = shell_view::ShellItemKind::ShortcutUrl;
        } else {
            entry.kind = shell_view::ShellItemKind::File;
        }

        snapshot->entries.push_back(entry);

        // Slow network share >100ms progressive first-screen delivery
        if (is_slow_unc && !is_incremental_update && !progressive_first_screen_sent &&
            snapshot->entries.size() >= 64) {
            const uint64_t elapsed_ms = ::GetTickCount64() - scan_start_tick;
            if (elapsed_ms >= kProgressiveNetworkTimeoutMs) {
                progressive_first_screen_sent = true;
                auto first_screen = std::make_shared<DirectorySnapshot>();
                first_screen->generation_id = request_token;
                first_screen->folder_path = folder_path;
                first_screen->status = EnumerationStatus::Ok;
                first_screen->is_partial_progressive = true;
                first_screen->is_downloads_root = snapshot->is_downloads_root;
                first_screen->is_cloud_sync_scope = snapshot->is_cloud_sync_scope;
                first_screen->cloud_sync_provider_name = snapshot->cloud_sync_provider_name;
                first_screen->sort_field = sort_field;
                first_screen->sort_ascending = sort_ascending;
                first_screen->entries.reserve(snapshot->entries.size());
                for (const auto& src_e : snapshot->entries) {
                    DirectoryEntry cloned = src_e;
                    cloned.full_path = first_screen->string_arena.Allocate(src_e.full_path);
                    cloned.raw_name = first_screen->string_arena.Allocate(src_e.raw_name);
                    cloned.display_name = first_screen->string_arena.Allocate(src_e.display_name);
                    cloned.extension = first_screen->string_arena.Allocate(src_e.extension);
                    cloned.formatted_date = first_screen->string_arena.Allocate(src_e.formatted_date);
                    cloned.formatted_added_date =
                        (src_e.formatted_added_date == src_e.formatted_date)
                            ? cloned.formatted_date
                            : first_screen->string_arena.Allocate(src_e.formatted_added_date);
                    cloned.formatted_size = src_e.is_directory
                        ? std::wstring_view{}
                        : first_screen->string_arena.Allocate(src_e.formatted_size);
                    first_screen->entries.push_back(cloned);
                }
                SortEntryIndices(
                    first_screen->entries,
                    first_screen->sorted_indices,
                    sort_field,
                    sort_ascending,
                    folders_first);
                deliver_to_main(first_screen);
            }
        }
    } while (::FindNextFileW(hFind, &fd) != FALSE);

    ::FindClose(hFind);

    if (!lifetime->alive.load(std::memory_order_acquire) ||
        lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
        return;
    }

    SortEntryIndices(snapshot->entries, snapshot->sorted_indices, sort_field, sort_ascending, folders_first);
    snapshot->status = snapshot->entries.empty() ? EnumerationStatus::Empty : EnumerationStatus::Ok;

    if (!lifetime->alive.load(std::memory_order_acquire) ||
        lifetime->active_request_token.load(std::memory_order_acquire) != request_token) {
        return;
    }

    if (!is_incremental_update) {
        StartDirectoryWatcher(folder_path, request_token);
    }

    deliver_to_main(snapshot);
}

// ============================================================================
// Asynchronous Subfolder Enumeration (for Breadcrumb '>' Chevron Popup)
// ============================================================================

void DirectoryEnumerator::EnumerateSubfoldersAsync(
    std::wstring parent_folder_path,
    SubfolderListCallback on_complete,
    uint32_t timeout_ms,
    size_t max_subfolders) {
    const auto alive = alive_token_;
    const auto lifetime = async_lifetime_;
    if (!on_complete ||
        !alive || !alive->load(std::memory_order_acquire) ||
        !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    core::ConfigCenter* const cfg_center = config_center_;
    core::EventBus* const ev_bus = event_bus_;
    shell_view::DesktopNamespaceModel* const desk_model = desktop_model_;

    // UNC host root ("\\host") breadcrumb '>' chevron: run non-interactive MPR share enumeration
    // on a detached worker so offline hosts never block Shutdown() or starve the MTA pool.
    if (shell_view::IsUncHostRootPath(parent_folder_path)) {
        std::wstring canonical_host = shell_view::CanonicalizeUncHostRootPath(parent_folder_path);
        auto unc_task = [alive,
                         lifetime,
                         ev_bus,
                         parent_path = std::move(parent_folder_path),
                         canonical_host = std::move(canonical_host),
                         cb = std::move(on_complete),
                         timeout_ms,
                         max_subfolders]() mutable {
            const uint64_t start_tick = ::GetTickCount64();
            auto is_cancelled = [&alive, &lifetime, start_tick, timeout_ms]() noexcept {
                return !alive || !alive->load(std::memory_order_acquire) ||
                       !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                       (::GetTickCount64() - start_tick) >= timeout_ms;
            };
            if (is_cancelled()) {
                return;
            }
            std::vector<UncHostShareEntry> shares;
            const DWORD rc = EnumerateUncHostSharesWithOptionalAuth(
                canonical_host,
                false,
                nullptr,
                is_cancelled,
                shares);
            if (!alive || !alive->load(std::memory_order_acquire) ||
                !lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                (::GetTickCount64() - start_tick) > (static_cast<uint64_t>(timeout_ms) + 250u)) {
                return;
            }
            std::vector<std::pair<std::wstring, std::wstring>> subfolders;
            if (rc == NO_ERROR) {
                subfolders.reserve((std::min)(shares.size(), max_subfolders));
                for (const auto& s : shares) {
                    if (subfolders.size() >= max_subfolders) {
                        break;
                    }
                    subfolders.emplace_back(s.name, s.full_path);
                }
                std::sort(subfolders.begin(), subfolders.end(), [](const auto& a, const auto& b) {
                    return ::StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
                });
            }
            auto deliver = [alive,
                            lifetime,
                            parent_path = std::move(parent_path),
                            subfolders = std::move(subfolders),
                            cb = std::move(cb)]() mutable {
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                cb(parent_path, std::move(subfolders));
            };
            bool posted_async = false;
            {
                std::lock_guard<std::mutex> lock(lifetime->task_mutex);
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
                    ev_bus->PostCallbackToMainThread(std::move(deliver));
                    posted_async = true;
                }
            }
            if (!posted_async) {
                deliver();
            }
        };
        if (ev_bus != nullptr) {
            std::thread(std::move(unc_task)).detach();
        } else {
            unc_task();
        }
        return;
    }

    auto task = [alive,
                 lifetime,
                 cfg_center,
                 ev_bus,
                 desk_model,
                 parent_path = std::move(parent_folder_path),
                 cb = std::move(on_complete),
                 timeout_ms,
                 max_subfolders]() mutable {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        ScopedMtaTaskGuard task_guard(lifetime);
        if (!task_guard.entered) {
            return;
        }
        if (!alive->load(std::memory_order_acquire) ||
            !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::vector<std::pair<std::wstring, std::wstring>> subfolders;
        const uint64_t start_tick = ::GetTickCount64();

        bool show_hidden = false;
        bool show_super_hidden = false;
        if (cfg_center != nullptr) {
            const auto cfg = cfg_center->GetConfig();
            show_hidden = cfg.file_manager.show_hidden_files;
            show_super_hidden = cfg.file_manager.show_super_hidden_files;
        }

        if (parent_path == shell_view::kVirtualPathThisPc ||
            parent_path == shell_view::kClsidThisPc) {
            const DWORD drive_mask = ::GetLogicalDrives();
            for (int i = 0; i < 26; ++i) {
                if ((drive_mask & (1u << i)) == 0) {
                    continue;
                }
                const wchar_t letter = static_cast<wchar_t>(L'A' + i);
                wchar_t root_path[4] = {letter, L':', L'\\', L'\0'};
                const UINT dtype = ::GetDriveTypeW(root_path);
                if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
                    continue;
                }
                if (dtype != DRIVE_REMOTE &&
                    (::GetTickCount64() - start_tick) < timeout_ms) {
                    os::ScopedThreadErrorMode err_guard{};
                    wchar_t vol_name[MAX_PATH + 1]{};
                    if (::GetVolumeInformationW(
                            root_path,
                            vol_name,
                            MAX_PATH,
                            nullptr,
                            nullptr,
                            nullptr,
                            nullptr,
                            0) != FALSE &&
                        vol_name[0] != L'\0') {
                        UpdateCachedDriveLabel(letter, vol_name);
                    }
                }
                subfolders.emplace_back(
                    GetCachedDriveDisplayLabel(letter, dtype),
                    std::wstring(root_path));
            }
            for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
                subfolders.emplace_back(wpd.friendly_name, wpd.root_path);
            }
        } else if (shell_view::PortableDeviceManager::IsPortableDevicePath(parent_path)) {
            (void)shell_view::PortableDeviceManager::ListSubfolders(
                parent_path, subfolders, max_subfolders);
        } else if (shell_view::IsLinuxWslRootPath(parent_path)) {
            const std::vector<WslDistroInfo> distros = EnumerateWslDistros();
            for (const auto& d : distros) {
                subfolders.emplace_back(d.name, d.root_path);
            }
        } else {
            std::wstring actual_dir = parent_path;
            if (actual_dir == shell_view::kVirtualPathDesktop && desk_model != nullptr) {
                actual_dir = desk_model->GetPersonalDesktopPath().wstring();
            }
            std::wstring norm_dir = NormalizeDirectoryPath(actual_dir);
            if (const auto zip_split = ZipArchiveReader::SplitZipVirtualPath(norm_dir); zip_split.has_value()) {
                std::vector<ZipDirectoryItem> zip_items;
                if (ZipArchiveReader::ListDirectory(zip_split->archive_path, zip_split->inner_path, zip_items)) {
                    std::wstring base = norm_dir;
                    if (!base.empty() && base.back() != L'\\') {
                        base.push_back(L'\\');
                    }
                    for (const auto& zi : zip_items) {
                        if (zi.is_directory) {
                            subfolders.emplace_back(zi.name, base + zi.name);
                        }
                    }
                }
            } else {
            std::wstring ext_dir = os::FileSystemUtils::ToExtendedLengthPath(norm_dir);
            if (!ext_dir.empty() && ext_dir.back() != L'\\') {
                ext_dir.push_back(L'\\');
            }
            const std::wstring pattern = ext_dir + L"*";

            WIN32_FIND_DATAW fd{};
            HANDLE hFind = ::FindFirstFileExW(
                pattern.c_str(),
                FindExInfoBasic,
                &fd,
                FindExSearchLimitToDirectories,
                nullptr,
                FIND_FIRST_EX_LARGE_FETCH);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (!alive->load(std::memory_order_acquire) ||
                        !lifetime->alive.load(std::memory_order_acquire)) {
                        break;
                    }
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                        continue;
                    }
                    const std::wstring_view name(fd.cFileName);
                    if (name == L"." || name == L"..") {
                        continue;
                    }
                    if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(name, fd.dwFileAttributes)) {
                        if (!show_super_hidden) {
                            continue;
                        }
                    } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
                        continue;
                    }

                    std::wstring full = norm_dir;
                    if (!full.empty() && full.back() != L'\\') {
                        full.push_back(L'\\');
                    }
                    full.append(name);
                    subfolders.emplace_back(std::wstring(name), std::move(full));

                    if (subfolders.size() >= max_subfolders ||
                        (::GetTickCount64() - start_tick) >= timeout_ms) {
                        break;
                    }
                } while (::FindNextFileW(hFind, &fd) != FALSE);
                ::FindClose(hFind);
            }
            }

            std::sort(subfolders.begin(), subfolders.end(), [](const auto& a, const auto& b) {
                return ::StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
            });
        }

        if (!alive->load(std::memory_order_acquire) ||
            !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        auto deliver = [alive,
                        lifetime,
                        parent_path = std::move(parent_path),
                        subfolders = std::move(subfolders),
                        cb = std::move(cb)]() mutable {
            if (!alive || !alive->load(std::memory_order_acquire) ||
                !lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            cb(parent_path, std::move(subfolders));
        };

        if (ev_bus != nullptr && !ev_bus->IsMainThread()) {
            ev_bus->PostCallbackToMainThread(std::move(deliver));
        } else {
            deliver();
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(task));
    } else {
        task();
    }
}

// ============================================================================
// ReadDirectoryChangesW Incremental Directory Watcher (100ms Debounce)
// ============================================================================

void DirectoryEnumerator::StartDirectoryWatcher(
    const std::wstring& physical_folder_path,
    uint64_t watch_token) {
    {
        std::lock_guard lock(watcher_mutex_);
        if (!alive_token_ ||
            !alive_token_->load(std::memory_order_acquire) ||
            !async_lifetime_ ||
            !async_lifetime_->alive.load(std::memory_order_acquire) ||
            async_lifetime_->active_request_token.load(std::memory_order_acquire) != watch_token) {
            return;
        }
        if (watched_path_ == physical_folder_path && watcher_thread_.joinable()) {
            return;
        }
    }
    StopDirectoryWatcher();

    std::lock_guard lock(watcher_mutex_);
    if (!alive_token_ ||
        !alive_token_->load(std::memory_order_acquire) ||
        !async_lifetime_ ||
        !async_lifetime_->alive.load(std::memory_order_acquire) ||
        async_lifetime_->active_request_token.load(std::memory_order_acquire) != watch_token) {
        return;
    }
    watched_path_ = physical_folder_path;
    watcher_stop_requested_.store(false, std::memory_order_release);
    if (watcher_stop_event_ != nullptr) {
        ::ResetEvent(watcher_stop_event_);
    }
    watcher_thread_ = std::thread(
        &DirectoryEnumerator::WatcherThreadLoop,
        this,
        physical_folder_path,
        watch_token);
}

void DirectoryEnumerator::StopDirectoryWatcher() noexcept {
    std::thread to_join;
    {
        std::lock_guard lock(watcher_mutex_);
        watcher_stop_requested_.store(true, std::memory_order_release);
        if (watcher_stop_event_ != nullptr) {
            ::SetEvent(watcher_stop_event_);
        }
        watched_path_.clear();
        if (watcher_thread_.joinable()) {
            to_join = std::move(watcher_thread_);
        }
    }
    if (to_join.joinable()) {
        to_join.join();
    }
}

void DirectoryEnumerator::WatcherThreadLoop(
    std::wstring physical_folder_path,
    uint64_t watch_token) {
    (void)watch_token;
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(physical_folder_path);

    // Open with full FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE
    // so the watched directory can be freely renamed or deleted by other processes or tabs.
    HANDLE hDir = ::CreateFileW(
        ext_path.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (hDir == INVALID_HANDLE_VALUE) {
        return;
    }

    HANDLE hIoEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (hIoEvent == nullptr) {
        ::CloseHandle(hDir);
        return;
    }

    alignas(DWORD) std::array<uint8_t, 65536> change_buf{};
    constexpr DWORD kNotifyFilter =
        FILE_NOTIFY_CHANGE_FILE_NAME |
        FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_ATTRIBUTES |
        FILE_NOTIFY_CHANGE_SIZE |
        FILE_NOTIFY_CHANGE_LAST_WRITE;
    constexpr uint64_t kQuietWindowMs = 150u;
    constexpr DWORD kTrailingDebounceMs = 120u;
    constexpr uint64_t kMaxStormWaitMs = 400u;

    uint64_t last_refresh_tick_ms = 0;
    bool pending_refresh = false;
    uint64_t pending_first_tick_ms = 0;
    uint64_t pending_last_tick_ms = 0;
    OVERLAPPED ov{};
    bool read_armed = false;

    auto trigger_refresh = [&]() {
        if (!pending_refresh) {
            return;
        }
        pending_refresh = false;
        pending_first_tick_ms = 0;
        pending_last_tick_ms = 0;
        last_refresh_tick_ms = ::GetTickCount64();
        if (!watcher_stop_requested_.load(std::memory_order_acquire)) {
            RefreshCurrentDirectoryAsync(true);
        }
    };

    while (!watcher_stop_requested_.load(std::memory_order_acquire)) {
        if (!read_armed) {
            ::ResetEvent(hIoEvent);
            ov = OVERLAPPED{};
            ov.hEvent = hIoEvent;
            DWORD bytes_ignored = 0;
            const BOOL issued = ::ReadDirectoryChangesW(
                hDir,
                change_buf.data(),
                static_cast<DWORD>(change_buf.size()),
                FALSE,
                kNotifyFilter,
                &bytes_ignored,
                &ov,
                nullptr);
            if (!issued) {
                break;
            }
            read_armed = true;
        }

        DWORD timeout_ms = INFINITE;
        if (pending_refresh) {
            const uint64_t now = ::GetTickCount64();
            const uint64_t since_last = (now >= pending_last_tick_ms) ? (now - pending_last_tick_ms) : 0;
            const uint64_t since_first = (now >= pending_first_tick_ms) ? (now - pending_first_tick_ms) : 0;
            const uint64_t rem_trailing = (since_last < kTrailingDebounceMs) ? (kTrailingDebounceMs - since_last) : 0;
            const uint64_t rem_max = (since_first < kMaxStormWaitMs) ? (kMaxStormWaitMs - since_first) : 0;
            timeout_ms = static_cast<DWORD>((std::min)(rem_trailing, rem_max));
        }

        HANDLE wait_handles[2] = {watcher_stop_event_, hIoEvent};
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, timeout_ms);
        if (wait_res == WAIT_TIMEOUT) {
            trigger_refresh();
            continue;
        }
        if (wait_res != WAIT_OBJECT_0 + 1) {
            ::CancelIoEx(hDir, &ov);
            DWORD bytes_ignored = 0;
            ::GetOverlappedResult(hDir, &ov, &bytes_ignored, TRUE);
            read_armed = false;
            break;
        }

        read_armed = false;
        DWORD bytes_returned = 0;
        const BOOL ov_ok = ::GetOverlappedResult(hDir, &ov, &bytes_returned, FALSE);
        const DWORD ov_err = ov_ok ? ERROR_SUCCESS : ::GetLastError();

        if (!ov_ok && ov_err != ERROR_NOTIFY_ENUM_DIR) {
            // Transient error other than buffer overflow; exit only if directory handle became invalid.
            if (ov_err == ERROR_ACCESS_DENIED || ov_err == ERROR_INVALID_HANDLE ||
                ov_err == ERROR_NOTIFY_CLEANUP || ov_err == ERROR_OPERATION_ABORTED) {
                break;
            }
            if (::WaitForSingleObject(watcher_stop_event_, 50) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        // Note: ERROR_NOTIFY_ENUM_DIR or bytes_returned == 0 means kernel buffer overflowed.
        // Never break/kill the watcher! Coalesce via trailing debounce and recover cleanly.
        const bool is_overflow = (!ov_ok && ov_err == ERROR_NOTIFY_ENUM_DIR) || (bytes_returned == 0);
        const uint64_t now_tick = ::GetTickCount64();
        if (!pending_refresh) {
            pending_refresh = true;
            pending_first_tick_ms = now_tick;
        }
        pending_last_tick_ms = now_tick;

        // Instant fast path for isolated single changes when watcher has been quiet;
        // bursts and overflows coalesce through trailing debounce + 400ms max-wait ceiling.
        const bool small_quiet_change =
            !is_overflow &&
            bytes_returned < 1024u &&
            (last_refresh_tick_ms == 0 || (now_tick - last_refresh_tick_ms) >= kQuietWindowMs);
        if (small_quiet_change) {
            trigger_refresh();
        } else if (now_tick >= pending_first_tick_ms &&
                   (now_tick - pending_first_tick_ms) >= kMaxStormWaitMs) {
            trigger_refresh();
        }
    }

    ::CloseHandle(hIoEvent);
    ::CloseHandle(hDir);
}

} // namespace liteshell::modules::file_manager
