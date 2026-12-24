#include "os/pch.h"
#include "shell_view/CloudSyncRootManager.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"

#include <cfapi.h>
#include <cwctype>
#include <sddl.h>
#include <shlobj.h>
#include <shlwapi.h>

namespace liteshell::shell_view {

namespace {

struct PendingRefreshCallback {
    core::EventBus* event_bus = nullptr;
    std::function<void()> callback;
};

struct GlobalCloudSyncRootCache {
    std::shared_mutex mutex;
    std::vector<CloudSyncRootInfo> roots;
    bool populated = false;
    bool refresh_in_flight = false;
    std::vector<PendingRefreshCallback> pending_callbacks;
};

GlobalCloudSyncRootCache& GetGlobalCloudSyncRootCache() {
    static GlobalCloudSyncRootCache s_cache;
    return s_cache;
}

[[nodiscard]] std::wstring NormalizeSyncPath(std::wstring_view raw_path) {
    std::wstring path = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.erase(path.begin());
    }
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.pop_back();
    }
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

[[nodiscard]] bool PathsEqualInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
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

[[nodiscard]] bool IsPathEqualOrDescendant(
    std::wstring_view candidate,
    std::wstring_view root_path) noexcept {
    if (candidate.empty() || root_path.empty() || candidate.size() < root_path.size()) {
        return false;
    }
    if (::CompareStringOrdinal(
            candidate.data(),
            static_cast<int>(root_path.size()),
            root_path.data(),
            static_cast<int>(root_path.size()),
            TRUE) != CSTR_EQUAL) {
        return false;
    }
    if (candidate.size() == root_path.size()) {
        return true;
    }
    if (root_path.back() == L'\\') {
        return true;
    }
    return candidate[root_path.size()] == L'\\' || candidate[root_path.size()] == L'/';
}

[[nodiscard]] std::wstring ToLowerKey(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

[[nodiscard]] std::wstring QueryCurrentUserSidString() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return {};
    }
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::wstring result;
    if (needed > 0) {
        std::vector<uint8_t> buf(needed);
        if (::GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
            const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
            LPWSTR sid_str = nullptr;
            if (user != nullptr && user->User.Sid != nullptr &&
                ::ConvertSidToStringSidW(user->User.Sid, &sid_str) && sid_str != nullptr) {
                result.assign(sid_str);
                ::LocalFree(sid_str);
            }
        }
    }
    ::CloseHandle(token);
    return result;
}

[[nodiscard]] bool ReadRegStringValue(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    std::wstring& out_val,
    bool expand_env = true,
    REGSAM extra_flags = 0) {
    out_val.clear();
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ | extra_flags, &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LSTATUS st = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
        ::RegCloseKey(hkey);
        return false;
    }
    std::wstring raw(cb / sizeof(wchar_t), L'\0');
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
    REGSAM extra_flags = 0) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ | extra_flags, &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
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
    if (st != ERROR_SUCCESS || type != REG_DWORD) {
        return false;
    }
    out_val = val;
    return true;
}

[[nodiscard]] std::wstring ResolveIndirectResourceString(std::wstring_view raw_resource) {
    if (raw_resource.empty()) {
        return {};
    }
    std::wstring src(raw_resource);
    if (src.find(L'%') != std::wstring::npos) {
        src = os::ProcessLauncher::ExpandEnvStrings(src);
    }
    wchar_t buf[512]{};
    if (SUCCEEDED(::SHLoadIndirectString(src.c_str(), buf, static_cast<UINT>(std::size(buf)), nullptr)) &&
        buf[0] != L'\0') {
        return std::wstring(buf);
    }
    if (!src.starts_with(L'@')) {
        return src;
    }
    return {};
}

struct NamespaceClsidHint {
    bool has_pinned_flag = false;
    bool is_pinned = true;
    uint32_t sort_order = 0xFFFFFFFFu;
};

struct DesktopNamespaceRegistryInfo {
    std::unordered_set<std::wstring> registered_clsids;
    std::unordered_map<std::wstring, NamespaceClsidHint> path_hints;
};

void CollectDesktopNamespaceScope(
    HKEY root_hive,
    const wchar_t* namespace_subkey,
    REGSAM extra_flags,
    DesktopNamespaceRegistryInfo& out_info) {
    HKEY h_ns = nullptr;
    if (::RegOpenKeyExW(
            root_hive,
            namespace_subkey,
            0,
            KEY_READ | extra_flags,
            &h_ns) != ERROR_SUCCESS ||
        h_ns == nullptr) {
        return;
    }

    wchar_t clsid_name[128]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(clsid_name));
        const LSTATUS st = ::RegEnumKeyExW(
            h_ns, idx, clsid_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || name_len == 0) {
            continue;
        }
        if (clsid_name[0] != L'{') {
            continue;
        }

        const std::wstring clsid_str(clsid_name, name_len);
        out_info.registered_clsids.insert(ToLowerKey(clsid_str));

        const std::wstring clsid_key = L"Software\\Classes\\CLSID\\" + clsid_str;
        const std::wstring bag_key = clsid_key + L"\\Instance\\InitPropertyBag";
        const HKEY clsid_hives[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
        const REGSAM clsid_flags[2] = {0, KEY_WOW64_64KEY};

        std::wstring target_path;
        for (int h_idx = 0; h_idx < 2 && target_path.empty(); ++h_idx) {
            if (!ReadRegStringValue(
                    clsid_hives[h_idx],
                    bag_key.c_str(),
                    L"TargetFolderPath",
                    target_path,
                    true,
                    clsid_flags[h_idx])) {
                std::wstring known_guid_str;
                if (ReadRegStringValue(
                        clsid_hives[h_idx],
                        bag_key.c_str(),
                        L"TargetKnownFolder",
                        known_guid_str,
                        false,
                        clsid_flags[h_idx])) {
                    GUID kf_id{};
                    if (SUCCEEDED(::CLSIDFromString(known_guid_str.c_str(), &kf_id))) {
                        PWSTR kf_path = nullptr;
                        if (SUCCEEDED(::SHGetKnownFolderPath(kf_id, KF_FLAG_DONT_VERIFY, nullptr, &kf_path)) &&
                            kf_path != nullptr) {
                            target_path.assign(kf_path);
                            ::CoTaskMemFree(kf_path);
                        }
                    }
                }
            }
        }
        if (target_path.empty()) {
            continue;
        }

        NamespaceClsidHint hint{};
        DWORD pinned_val = 1;
        if (ReadRegDwordValue(HKEY_CURRENT_USER, clsid_key.c_str(), L"System.IsPinnedToNameSpaceTree", pinned_val) ||
            ReadRegDwordValue(
                HKEY_LOCAL_MACHINE,
                clsid_key.c_str(),
                L"System.IsPinnedToNameSpaceTree",
                pinned_val,
                KEY_WOW64_64KEY)) {
            hint.has_pinned_flag = true;
            hint.is_pinned = (pinned_val != 0);
        }
        DWORD sort_val = 0xFFFFFFFFu;
        if (ReadRegDwordValue(HKEY_CURRENT_USER, clsid_key.c_str(), L"SortOrderIndex", sort_val) ||
            ReadRegDwordValue(
                HKEY_LOCAL_MACHINE,
                clsid_key.c_str(),
                L"SortOrderIndex",
                sort_val,
                KEY_WOW64_64KEY)) {
            hint.sort_order = sort_val;
        }

        const std::wstring norm_key = ToLowerKey(NormalizeSyncPath(target_path));
        if (!norm_key.empty()) {
            auto& existing = out_info.path_hints[norm_key];
            if (!existing.has_pinned_flag) {
                existing.has_pinned_flag = hint.has_pinned_flag;
                existing.is_pinned = hint.is_pinned;
            } else if (hint.has_pinned_flag && hint.is_pinned) {
                // Do not let a stale unpinned CLSID clobber an active pinned CLSID for the same root.
                existing.is_pinned = true;
            }
            if (hint.sort_order < existing.sort_order) {
                existing.sort_order = hint.sort_order;
            }
        }
    }

    ::RegCloseKey(h_ns);
}

[[nodiscard]] DesktopNamespaceRegistryInfo CollectDesktopNamespaceRegistryInfo() {
    DesktopNamespaceRegistryInfo info;
    CollectDesktopNamespaceScope(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace",
        0,
        info);
    CollectDesktopNamespaceScope(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace",
        KEY_WOW64_64KEY,
        info);
    return info;
}

[[nodiscard]] std::wstring ExtractLeafFolderName(std::wstring_view path) {
    std::wstring trimmed(path);
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t sep = trimmed.find_last_of(L"\\/");
    if (sep != std::wstring::npos && sep + 1 < trimmed.size()) {
        return trimmed.substr(sep + 1);
    }
    return trimmed;
}

} // namespace

bool CloudSyncRootManager::EnsurePlaceholderVisibilityEnabled() noexcept {
    static std::once_flag s_once;
    static bool s_enabled = false;
    std::call_once(s_once, []() noexcept {
        using RtlSetProcessPlaceholderCompatibilityModeFn = CHAR(NTAPI*)(CHAR);
        constexpr CHAR kPhcmExposePlaceholders = 2; // PHCM_EXPOSE_PLACEHOLDERS
        HMODULE h_ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (h_ntdll == nullptr) {
            return;
        }
        auto fn = reinterpret_cast<RtlSetProcessPlaceholderCompatibilityModeFn>(
            ::GetProcAddress(h_ntdll, "RtlSetProcessPlaceholderCompatibilityMode"));
        if (fn == nullptr) {
            return;
        }
        const CHAR prev = fn(kPhcmExposePlaceholders);
        s_enabled = (prev >= 0);
    });
    return s_enabled;
}

std::vector<CloudSyncRootInfo> CloudSyncRootManager::EnumerateSyncRoots() {
    (void)EnsurePlaceholderVisibilityEnabled();
    os::ScopedThreadErrorMode err_guard{};
    std::vector<CloudSyncRootInfo> roots;

    const std::wstring user_sid = QueryCurrentUserSidString();
    if (user_sid.empty()) {
        return roots;
    }

    const auto ns_info = CollectDesktopNamespaceRegistryInfo();

    HKEY h_mgr = nullptr;
    constexpr wchar_t kSyncRootMgrKey[] =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\SyncRootManager";
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            kSyncRootMgrKey,
            0,
            KEY_READ | KEY_WOW64_64KEY,
            &h_mgr) != ERROR_SUCCESS ||
        h_mgr == nullptr) {
        return roots;
    }

    std::unordered_map<std::wstring, size_t> path_key_to_index;
    wchar_t subkey_name[512]{};

    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(subkey_name));
        const LSTATUS st = ::RegEnumKeyExW(
            h_mgr, idx, subkey_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || name_len == 0) {
            continue;
        }

        const std::wstring root_id(subkey_name, name_len);
        const std::wstring entry_subkey = std::wstring(kSyncRootMgrKey) + L"\\" + root_id;
        const std::wstring user_roots_subkey = entry_subkey + L"\\UserSyncRoots";

        std::wstring raw_sync_path;
        if (!ReadRegStringValue(
                HKEY_LOCAL_MACHINE,
                user_roots_subkey.c_str(),
                user_sid.c_str(),
                raw_sync_path,
                true,
                KEY_WOW64_64KEY)) {
            continue;
        }

        const std::wstring norm_path = NormalizeSyncPath(raw_sync_path);
        if (norm_path.empty()) {
            continue;
        }

        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(norm_path);
        const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            continue;
        }

        // Verify this directory is a live OS-registered Cloud Filter sync root (zero content hydration).
        CF_SYNC_ROOT_PROVIDER_INFO prov_info{};
        DWORD ret_len = 0;
        const HRESULT cf_hr = ::CfGetSyncRootInfoByPath(
            norm_path.c_str(),
            CF_SYNC_ROOT_INFO_PROVIDER,
            &prov_info,
            sizeof(prov_info),
            &ret_len);
        if (FAILED(cf_hr)) {
            continue;
        }

        // Align navigation pane exposure with native Windows Explorer (allowlist model):
        // A sync root is mounted in the navigation pane only when it has an active
        // Explorer Desktop\NameSpace entry (either via its own NamespaceCLSID or via a
        // Desktop\NameSpace CLSID pointing to this root path). Uninstalled providers such
        // as OneDrive may leave a stale SyncRootManager entry + CFAPI reparse tag on disk
        // after removing their Desktop\NameSpace registration; we still keep the root in
        // the cache for anti-hydration & state classification when browsing that folder,
        // while keeping it out of the navigation pane and nav-pane visibility menus.
        bool is_nav_pane_registered = false;
        bool has_own_pinned_flag = false;
        bool hidden_by_user = false;
        uint32_t sort_order = 0xFFFFFFFFu;

        std::wstring ns_clsid;
        if (ReadRegStringValue(
                HKEY_LOCAL_MACHINE,
                entry_subkey.c_str(),
                L"NamespaceCLSID",
                ns_clsid,
                false,
                KEY_WOW64_64KEY) &&
            !ns_clsid.empty()) {
            if (ns_info.registered_clsids.contains(ToLowerKey(ns_clsid))) {
                is_nav_pane_registered = true;
            }
            const std::wstring clsid_key = L"Software\\Classes\\CLSID\\" + ns_clsid;
            DWORD pinned_val = 1;
            if (ReadRegDwordValue(HKEY_CURRENT_USER, clsid_key.c_str(), L"System.IsPinnedToNameSpaceTree", pinned_val) ||
                ReadRegDwordValue(
                    HKEY_LOCAL_MACHINE,
                    clsid_key.c_str(),
                    L"System.IsPinnedToNameSpaceTree",
                    pinned_val,
                    KEY_WOW64_64KEY)) {
                has_own_pinned_flag = true;
                hidden_by_user = (pinned_val == 0);
            }
            DWORD sort_val = 0xFFFFFFFFu;
            if (ReadRegDwordValue(HKEY_CURRENT_USER, clsid_key.c_str(), L"SortOrderIndex", sort_val) ||
                ReadRegDwordValue(
                    HKEY_LOCAL_MACHINE,
                    clsid_key.c_str(),
                    L"SortOrderIndex",
                    sort_val,
                    KEY_WOW64_64KEY)) {
                sort_order = sort_val;
            }
        }

        const std::wstring lower_path_key = ToLowerKey(norm_path);
        if (const auto hint_it = ns_info.path_hints.find(lower_path_key);
            hint_it != ns_info.path_hints.end()) {
            is_nav_pane_registered = true;
            if (!has_own_pinned_flag && hint_it->second.has_pinned_flag && !hint_it->second.is_pinned) {
                hidden_by_user = true;
            }
            if (sort_order == 0xFFFFFFFFu && hint_it->second.sort_order != 0xFFFFFFFFu) {
                sort_order = hint_it->second.sort_order;
            }
        }

        std::wstring display_res;
        (void)ReadRegStringValue(
            HKEY_LOCAL_MACHINE,
            entry_subkey.c_str(),
            L"DisplayNameResource",
            display_res,
            true,
            KEY_WOW64_64KEY);

        std::wstring display_name = ResolveIndirectResourceString(display_res);
        std::wstring provider_name(prov_info.ProviderName);
        if (display_name.empty()) {
            display_name = !provider_name.empty() ? provider_name : ExtractLeafFolderName(norm_path);
        }

        std::wstring icon_res;
        (void)ReadRegStringValue(
            HKEY_LOCAL_MACHINE,
            entry_subkey.c_str(),
            L"IconResource",
            icon_res,
            true,
            KEY_WOW64_64KEY);

        CloudSyncRootInfo info{};
        info.id = root_id;
        info.root_path = norm_path;
        info.display_name = std::move(display_name);
        info.icon_resource = std::move(icon_res);
        info.provider_name = std::move(provider_name);
        info.provider_status = static_cast<uint32_t>(prov_info.ProviderStatus);
        info.sort_order = sort_order;
        info.is_nav_pane_registered = is_nav_pane_registered;
        info.show_in_nav_pane = is_nav_pane_registered && !hidden_by_user;

        if (const auto existing = path_key_to_index.find(lower_path_key);
            existing != path_key_to_index.end()) {
            // Prefer entry that is actively registered/pinned in nav pane, has an explicit icon_resource, or lower sort_order.
            auto& cur = roots[existing->second];
            const bool combined_nav_registered =
                cur.is_nav_pane_registered || info.is_nav_pane_registered;
            const bool combined_nav_visible = cur.show_in_nav_pane || info.show_in_nav_pane;
            if ((!cur.is_nav_pane_registered && info.is_nav_pane_registered) ||
                (!cur.show_in_nav_pane && info.show_in_nav_pane) ||
                (cur.icon_resource.empty() && !info.icon_resource.empty()) ||
                info.sort_order < cur.sort_order) {
                cur = std::move(info);
            }
            cur.is_nav_pane_registered = combined_nav_registered;
            cur.show_in_nav_pane = combined_nav_visible;
        } else {
            path_key_to_index.emplace(lower_path_key, roots.size());
            roots.push_back(std::move(info));
        }
    }

    ::RegCloseKey(h_mgr);

    std::sort(roots.begin(), roots.end(), [](const CloudSyncRootInfo& a, const CloudSyncRootInfo& b) {
        if (a.sort_order != b.sort_order) {
            return a.sort_order < b.sort_order;
        }
        const int cmp = ::StrCmpLogicalW(a.display_name.c_str(), b.display_name.c_str());
        if (cmp != 0) {
            return cmp < 0;
        }
        return ::CompareStringOrdinal(
                   a.root_path.c_str(), -1, b.root_path.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });

    {
        auto& cache = GetGlobalCloudSyncRootCache();
        std::unique_lock write_lock(cache.mutex);
        cache.roots = roots;
        cache.populated = true;
    }

    return roots;
}

std::vector<CloudSyncRootInfo> CloudSyncRootManager::GetCachedSyncRoots() {
    auto& cache = GetGlobalCloudSyncRootCache();
    std::shared_lock read_lock(cache.mutex);
    return cache.roots;
}

void CloudSyncRootManager::RefreshSyncRootsAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    std::function<void()> on_updated) {
    if (thread_pool == nullptr || !thread_pool->IsRunning()) {
        return;
    }

    auto& cache = GetGlobalCloudSyncRootCache();
    bool should_dispatch = false;
    {
        std::unique_lock write_lock(cache.mutex);
        if (on_updated) {
            cache.pending_callbacks.push_back(PendingRefreshCallback{event_bus, std::move(on_updated)});
        }
        if (!cache.refresh_in_flight) {
            cache.refresh_in_flight = true;
            should_dispatch = true;
        }
    }
    if (!should_dispatch) {
        return;
    }

    thread_pool->SubmitMta([]() {
        auto& c = GetGlobalCloudSyncRootCache();
        std::vector<CloudSyncRootInfo> prev;
        {
            std::shared_lock read_lock(c.mutex);
            prev = c.roots;
        }

        const auto fresh = EnumerateSyncRoots();
        const bool should_notify = !fresh.empty() || (prev != fresh);

        std::vector<PendingRefreshCallback> callbacks;
        {
            std::unique_lock write_lock(c.mutex);
            callbacks.swap(c.pending_callbacks);
            c.refresh_in_flight = false;
        }

        if (!should_notify) {
            return;
        }
        for (auto& pending : callbacks) {
            if (!pending.callback) {
                continue;
            }
            if (pending.event_bus != nullptr && !pending.event_bus->IsMainThread()) {
                pending.event_bus->PostCallbackToMainThread(std::move(pending.callback));
            } else {
                pending.callback();
            }
        }
    });
}

std::optional<CloudSyncRootInfo> CloudSyncRootManager::MatchSyncRoot(std::wstring_view path) {
    if (path.empty()) {
        return std::nullopt;
    }
    const std::wstring norm = NormalizeSyncPath(path);
    if (norm.empty()) {
        return std::nullopt;
    }

    auto& cache = GetGlobalCloudSyncRootCache();
    std::shared_lock read_lock(cache.mutex);

    const CloudSyncRootInfo* best = nullptr;
    for (const auto& root : cache.roots) {
        if (IsPathEqualOrDescendant(norm, root.root_path)) {
            if (best == nullptr || root.root_path.size() > best->root_path.size()) {
                best = &root;
            }
        }
    }
    if (best != nullptr) {
        return *best;
    }
    return std::nullopt;
}

bool CloudSyncRootManager::IsExactSyncRootPath(
    std::wstring_view path,
    CloudSyncRootInfo* out_info) {
    if (path.empty()) {
        return false;
    }
    const std::wstring norm = NormalizeSyncPath(path);
    if (norm.empty()) {
        return false;
    }

    auto& cache = GetGlobalCloudSyncRootCache();
    std::shared_lock read_lock(cache.mutex);
    for (const auto& root : cache.roots) {
        if (PathsEqualInsensitive(norm, root.root_path)) {
            if (out_info != nullptr) {
                *out_info = root;
            }
            return true;
        }
    }
    return false;
}

CloudSyncState CloudSyncRootManager::ClassifyCloudSyncState(
    uint32_t file_attributes,
    uint32_t reparse_tag,
    bool is_inside_sync_root) noexcept {
    if (file_attributes == INVALID_FILE_ATTRIBUTES) {
        return CloudSyncState::None;
    }

    // CF_PIN_STATE_EXCLUDED: PINNED | UNPINNED both set (e.g. desktop.ini, sync metadata markers).
    if (IsExcludedCloudAttributes(file_attributes)) {
        return CloudSyncState::None;
    }

    CF_PLACEHOLDER_STATE cf_state =
        ::CfGetPlaceholderStateFromAttributeTag(file_attributes, reparse_tag);
    if (cf_state == CF_PLACEHOLDER_STATE_INVALID) {
        cf_state = CF_PLACEHOLDER_STATE_NO_STATES;
    }

    const bool is_placeholder = (cf_state & CF_PLACEHOLDER_STATE_PLACEHOLDER) != 0;
    const bool is_in_sync = (cf_state & CF_PLACEHOLDER_STATE_IN_SYNC) != 0;
    const bool is_partial_cf =
        (cf_state & (CF_PLACEHOLDER_STATE_PARTIAL | CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK)) != 0;
    const bool is_recall_attr =
        (file_attributes & (FILE_ATTRIBUTE_OFFLINE | kAttrRecallOnDataAccess | kAttrRecallOnOpen)) != 0;
    const bool is_unhydrated = is_partial_cf || is_recall_attr;
    const bool is_pinned = (file_attributes & kAttrPinned) != 0;

    if (!is_inside_sync_root && !is_placeholder && !is_unhydrated) {
        return CloudSyncState::None;
    }

    if (is_unhydrated) {
        // Pinned while still partial/recall -> actively hydrating/downloading.
        return is_pinned ? CloudSyncState::SyncPending : CloudSyncState::OnlineOnly;
    }

    if (is_placeholder) {
        if (!is_in_sync) {
            return CloudSyncState::SyncPending;
        }
        return is_pinned ? CloudSyncState::AlwaysAvailable : CloudSyncState::LocallyAvailable;
    }

    // Inside a sync root, regular non-placeholder file/folder:
    // skip OS super-hidden files (hidden + system), otherwise mark as pending initial sync.
    if ((file_attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) ==
        (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) {
        return CloudSyncState::None;
    }
    return CloudSyncState::SyncPending;
}

CloudSyncState CloudSyncRootManager::QueryPathCloudSyncState(
    std::wstring_view path,
    bool is_inside_sync_root) {
    if (path.empty()) {
        return CloudSyncState::None;
    }
    const std::wstring norm = NormalizeSyncPath(path);
    // Bare volume roots ("C:\") cannot carry cloud placeholder tags.
    if (norm.empty() || (norm.size() <= 3 && norm.size() >= 2 && norm[1] == L':')) {
        return CloudSyncState::None;
    }
    (void)EnsurePlaceholderVisibilityEnabled();
    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(norm);

    // Prefer opening an attribute-only reparse handle directly on the target so we read
    // (FileAttributes, ReparseTag) without enumerating its parent directory. On sync roots
    // with PopulationPolicy::Full whose sync provider is not currently running, parent
    // FindFirstFileExW fails with ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING (362), whereas
    // FileAttributeTagInfo succeeds directly from NTFS with zero hydration risk.
    HANDLE h_attr = ::CreateFileW(
        ext_path.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h_attr != INVALID_HANDLE_VALUE) {
        FILE_ATTRIBUTE_TAG_INFO tag_info{};
        const BOOL ok = ::GetFileInformationByHandleEx(
            h_attr, FileAttributeTagInfo, &tag_info, sizeof(tag_info));
        ::CloseHandle(h_attr);
        if (ok != FALSE) {
            return ClassifyCloudSyncState(
                tag_info.FileAttributes, tag_info.ReparseTag, is_inside_sync_root);
        }
    }

    WIN32_FIND_DATAW fd{};
    HANDLE h_find = ::FindFirstFileExW(
        ext_path.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        0);
    if (h_find == INVALID_HANDLE_VALUE) {
        return CloudSyncState::None;
    }
    ::FindClose(h_find);
    return ClassifyCloudSyncState(fd.dwFileAttributes, fd.dwReserved0, is_inside_sync_root);
}

std::wstring CloudSyncRootManager::GetCloudSyncStateLabel(CloudSyncState state) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    switch (state) {
        case CloudSyncState::OnlineOnly:
            return is_en ? L"Available when online" : std::wstring(ZhUiC(L"仅联机可用"));
        case CloudSyncState::SyncPending:
            return is_en ? L"Sync pending" : std::wstring(ZhUiC(L"正在同步"));
        case CloudSyncState::LocallyAvailable:
            return is_en ? L"Available on this device" : std::wstring(ZhUiC(L"本地可用"));
        case CloudSyncState::AlwaysAvailable:
            return is_en ? L"Always available on this device" : std::wstring(ZhUiC(L"始终保留在此设备上"));
        case CloudSyncState::None:
        default:
            return {};
    }
}

bool CloudSyncRootManager::ParseIconResourceLocation(
    std::wstring_view icon_resource,
    std::wstring& out_file_path,
    int& out_icon_index) {
    out_file_path.clear();
    out_icon_index = 0;
    if (icon_resource.empty()) {
        return false;
    }

    std::wstring expanded(icon_resource);
    if (expanded.find(L'%') != std::wstring::npos) {
        expanded = os::ProcessLauncher::ExpandEnvStrings(expanded);
    }
    while (!expanded.empty() && (expanded.front() == L' ' || expanded.front() == L'\t')) {
        expanded.erase(expanded.begin());
    }
    while (!expanded.empty() && (expanded.back() == L' ' || expanded.back() == L'\t')) {
        expanded.pop_back();
    }
    if (expanded.empty()) {
        return false;
    }

    std::vector<wchar_t> mutable_buf(expanded.begin(), expanded.end());
    mutable_buf.push_back(L'\0');
    out_icon_index = ::PathParseIconLocationW(mutable_buf.data());
    out_file_path.assign(mutable_buf.data());
    while (!out_file_path.empty() && out_file_path.front() == L'"') {
        out_file_path.erase(out_file_path.begin());
    }
    while (!out_file_path.empty() && out_file_path.back() == L'"') {
        out_file_path.pop_back();
    }
    return !out_file_path.empty();
}

CloudPinOperationResult CloudSyncRootManager::SetPinStateForPaths(
    std::span<const std::wstring> paths,
    bool always_keep_on_device) {
    os::ScopedThreadErrorMode err_guard{};
    CloudPinOperationResult res{};

    const CF_PIN_STATE desired_pin =
        always_keep_on_device ? CF_PIN_STATE_PINNED : CF_PIN_STATE_UNPINNED;
    const auto cached_roots = GetCachedSyncRoots();

    for (const auto& raw_path : paths) {
        const std::wstring norm = NormalizeSyncPath(raw_path);
        if (norm.empty()) {
            continue;
        }
        if (!cached_roots.empty()) {
            bool in_sync_root = false;
            bool is_exact_root = false;
            for (const auto& root : cached_roots) {
                if (PathsEqualInsensitive(norm, root.root_path)) {
                    is_exact_root = true;
                    break;
                }
                if (IsPathEqualOrDescendant(norm, root.root_path)) {
                    in_sync_root = true;
                }
            }
            if (is_exact_root || !in_sync_root) {
                continue;
            }
        }
        const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(norm);
        const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || IsExcludedCloudAttributes(attrs)) {
            continue;
        }

        const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const CF_SET_PIN_FLAGS pin_flags =
            is_dir ? CF_SET_PIN_FLAG_RECURSE : CF_SET_PIN_FLAG_NONE;

        HANDLE cf_handle = INVALID_HANDLE_VALUE;
        bool opened_with_cf = false;

        // CF_OPEN_FILE_FLAG_FOREGROUND requests FILE_READ_DATA / FILE_LIST_DIRECTORY without
        // FILE_WRITE_DATA or oplock contention, so CfSetPinState succeeds on read-only and open files.
        HRESULT hr = ::CfOpenFileWithOplock(
            ext_path.c_str(),
            CF_OPEN_FILE_FLAG_FOREGROUND,
            &cf_handle);
        if (SUCCEEDED(hr) && cf_handle != INVALID_HANDLE_VALUE && cf_handle != nullptr) {
            opened_with_cf = true;
        } else {
            // Fallback: attribute handle (Microsoft CFAPI docs: attribute/no-access handle is sufficient
            // for CfSetPinState when caller ACL has READ_DATA or WRITE_DAC, with zero hydration risk).
            cf_handle = ::CreateFileW(
                ext_path.c_str(),
                FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                is_dir ? FILE_FLAG_BACKUP_SEMANTICS : FILE_ATTRIBUTE_NORMAL,
                nullptr);
            if (cf_handle == INVALID_HANDLE_VALUE) {
                hr = HRESULT_FROM_WIN32(::GetLastError());
            } else {
                hr = S_OK;
            }
        }

        if (SUCCEEDED(hr) && cf_handle != INVALID_HANDLE_VALUE && cf_handle != nullptr) {
            hr = ::CfSetPinState(cf_handle, desired_pin, pin_flags, nullptr);
            if (opened_with_cf) {
                ::CfCloseHandle(cf_handle);
            } else {
                ::CloseHandle(cf_handle);
            }
        }

        if (SUCCEEDED(hr)) {
            ++res.succeeded;
        } else {
            ++res.failed;
            if (SUCCEEDED(res.first_error)) {
                res.first_error = hr;
            }
        }
    }

    return res;
}

} // namespace liteshell::shell_view
