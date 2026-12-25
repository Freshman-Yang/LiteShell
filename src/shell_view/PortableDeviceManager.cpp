#include "os/pch.h"
#include "shell_view/PortableDeviceManager.h"

#include "common/Hash.h"
#include "common/Logger.h"

#include <PortableDeviceApi.h>
#include <PortableDevice.h>
#include <PortableDeviceTypes.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace liteshell::shell_view {

namespace {

using Microsoft::WRL::ComPtr;

struct ScopedMtaComInit {
    HRESULT hr = E_FAIL;
    bool initialized = false;

    ScopedMtaComInit() noexcept {
        hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == S_OK || hr == S_FALSE) {
            initialized = true;
        }
    }

    ~ScopedMtaComInit() noexcept {
        if (initialized) {
            ::CoUninitialize();
        }
    }
};

[[nodiscard]] std::wstring ToLowerW(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] bool ContainsCaseInsensitiveW(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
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

[[nodiscard]] std::wstring SanitizeSegmentName(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch == L'\\' || ch == L'/' || ch == L'\0') {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'\t')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t')) {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::wstring SanitizeWin32LocalFileName(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    for (wchar_t ch : raw) {
        if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            out.push_back(L'_');
        } else {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.front() == L' ' || out.front() == L'\t')) {
        out.erase(out.begin());
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t' || out.back() == L'.')) {
        out.pop_back();
    }
    if (out.empty() || out == L"." || out == L"..") {
        return L"_";
    }
    const size_t dot = out.find(L'.');
    const std::wstring base_upper = [&]() {
        std::wstring b = (dot == std::wstring::npos) ? out : out.substr(0, dot);
        for (wchar_t& c : b) {
            if (c >= L'a' && c <= L'z') {
                c = static_cast<wchar_t>(c - L'a' + L'A');
            }
        }
        return b;
    }();
    const bool is_reserved =
        base_upper == L"CON" || base_upper == L"PRN" || base_upper == L"AUX" || base_upper == L"NUL" ||
        (base_upper.size() == 4 &&
         (base_upper.starts_with(L"COM") || base_upper.starts_with(L"LPT")) &&
         base_upper[3] >= L'1' && base_upper[3] <= L'9');
    if (is_reserved) {
        out.insert(out.begin(), L'_');
    }
    return out;
}

// Converts a WPD PnP device interface ID like
//   \\?\usb#vid_2d95&pid_6012&mi_00#6&2f80d1fc&0&0000#{6ac27878-a6fa-4155-ba85-f98f491d4f33}
// into a stable, backslash-free lowercase token:
//   usb#vid_2d95&pid_6012&mi_00#6&2f80d1fc&0&0000
[[nodiscard]] std::wstring DeriveDeviceTokenFromPnpId(std::wstring_view pnp_id) {
    std::wstring_view s = pnp_id;
    if (s.size() >= 4 && s[0] == L'\\' && s[1] == L'\\' && s[2] == L'?' && s[3] == L'\\') {
        s.remove_prefix(4);
    }
    const size_t guid_pos = s.rfind(L"#{");
    if (guid_pos != std::wstring_view::npos && guid_pos > 0) {
        s = s.substr(0, guid_pos);
    }
    std::wstring token;
    token.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch == L'\\' || ch == L'/') {
            token.push_back(L'#');
        } else {
            token.push_back(static_cast<wchar_t>(std::towlower(ch)));
        }
    }
    if (token.empty()) {
        wchar_t buf[32]{};
        std::swprintf(buf, std::size(buf), L"dev_%016llx",
                      static_cast<unsigned long long>(HashNormalizedPathFnv1a64(pnp_id)));
        token = buf;
    }
    return token;
}

// Excludes Windows's WPD-over-mass-storage volume shims (WpdFs: \\?\wpdbusenumroot#... or
// \\?\swd#wpdbusenum#...) so USB flash drives / SD cards with Win32 drive letters never appear twice.
[[nodiscard]] bool IsMassStorageWpdShim(std::wstring_view pnp_id) noexcept {
    return ContainsCaseInsensitiveW(pnp_id, L"wpdbusenum");
}

[[nodiscard]] std::wstring ReadWpdStringProp(
    IPortableDeviceValues* values,
    const PROPERTYKEY& key) {
    if (!values) {
        return {};
    }
    PWSTR str = nullptr;
    if (SUCCEEDED(values->GetStringValue(key, &str)) && str != nullptr) {
        std::wstring result(str);
        ::CoTaskMemFree(str);
        return result;
    }
    return {};
}

[[nodiscard]] uint64_t ReadWpdU64Prop(
    IPortableDeviceValues* values,
    const PROPERTYKEY& key,
    bool* out_ok = nullptr) noexcept {
    if (!values) {
        if (out_ok) *out_ok = false;
        return 0;
    }
    ULONGLONG v = 0;
    if (SUCCEEDED(values->GetUnsignedLargeIntegerValue(key, &v))) {
        if (out_ok) *out_ok = true;
        return static_cast<uint64_t>(v);
    }
    ULONG v32 = 0;
    if (SUCCEEDED(values->GetUnsignedIntegerValue(key, &v32))) {
        if (out_ok) *out_ok = true;
        return static_cast<uint64_t>(v32);
    }
    if (out_ok) *out_ok = false;
    return 0;
}

[[nodiscard]] uint32_t ReadWpdU32Prop(
    IPortableDeviceValues* values,
    const PROPERTYKEY& key,
    bool* out_ok = nullptr) noexcept {
    if (!values) {
        if (out_ok) *out_ok = false;
        return 0;
    }
    ULONG v = 0;
    if (SUCCEEDED(values->GetUnsignedIntegerValue(key, &v))) {
        if (out_ok) *out_ok = true;
        return static_cast<uint32_t>(v);
    }
    if (out_ok) *out_ok = false;
    return 0;
}

[[nodiscard]] bool ReadWpdBoolProp(
    IPortableDeviceValues* values,
    const PROPERTYKEY& key,
    bool default_val) noexcept {
    if (!values) {
        return default_val;
    }
    BOOL v = FALSE;
    if (SUCCEEDED(values->GetBoolValue(key, &v))) {
        return v != FALSE;
    }
    return default_val;
}

[[nodiscard]] uint64_t ReadWpdDateAsFileTime100ns(
    IPortableDeviceValues* values,
    const PROPERTYKEY& key) noexcept {
    if (!values) {
        return 0;
    }
    PROPVARIANT pv;
    ::PropVariantInit(&pv);
    if (FAILED(values->GetValue(key, &pv))) {
        return 0;
    }
    uint64_t result = 0;
    if (pv.vt == VT_DATE) {
        SYSTEMTIME st{};
        if (::VariantTimeToSystemTime(pv.date, &st) != FALSE) {
            FILETIME local_ft{};
            FILETIME utc_ft{};
            if (::SystemTimeToFileTime(&st, &local_ft) != FALSE) {
                if (::LocalFileTimeToFileTime(&local_ft, &utc_ft) != FALSE) {
                    ULARGE_INTEGER ui{};
                    ui.LowPart = utc_ft.dwLowDateTime;
                    ui.HighPart = utc_ft.dwHighDateTime;
                    result = ui.QuadPart;
                }
            }
        }
    } else if (pv.vt == VT_FILETIME) {
        ULARGE_INTEGER ui{};
        ui.LowPart = pv.filetime.dwLowDateTime;
        ui.HighPart = pv.filetime.dwHighDateTime;
        result = ui.QuadPart;
    } else if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
        // Parse basic MTP ISO-8601 "YYYYMMDDTHHMMSS"
        const std::wstring_view sv(pv.pwszVal);
        if (sv.size() >= 15 && sv[8] == L'T') {
            auto parse_digits = [&](size_t off, size_t len) -> WORD {
                WORD acc = 0;
                for (size_t i = 0; i < len && off + i < sv.size(); ++i) {
                    const wchar_t c = sv[off + i];
                    if (c < L'0' || c > L'9') return 0;
                    acc = static_cast<WORD>(acc * 10 + (c - L'0'));
                }
                return acc;
            };
            SYSTEMTIME st{};
            st.wYear = parse_digits(0, 4);
            st.wMonth = parse_digits(4, 2);
            st.wDay = parse_digits(6, 2);
            st.wHour = parse_digits(9, 2);
            st.wMinute = parse_digits(11, 2);
            st.wSecond = parse_digits(13, 2);
            const bool is_utc = (!sv.empty() && (sv.back() == L'Z' || sv.back() == L'z'));
            FILETIME ft{};
            FILETIME utc_ft{};
            if (st.wYear >= 1601 && ::SystemTimeToFileTime(&st, &ft) != FALSE) {
                const bool ok = is_utc
                    ? (utc_ft = ft, true)
                    : (::LocalFileTimeToFileTime(&ft, &utc_ft) != FALSE);
                if (ok) {
                    ULARGE_INTEGER ui{};
                    ui.LowPart = utc_ft.dwLowDateTime;
                    ui.HighPart = utc_ft.dwHighDateTime;
                    result = ui.QuadPart;
                }
            }
        }
    }
    ::PropVariantClear(&pv);
    return result;
}

[[nodiscard]] ComPtr<IPortableDeviceValues> BuildClientInformation(DWORD desired_access) {
    ComPtr<IPortableDeviceValues> client_info;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceValues,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&client_info))) ||
        !client_info) {
        return nullptr;
    }
    (void)client_info->SetStringValue(WPD_CLIENT_NAME, L"LiteShell");
    (void)client_info->SetUnsignedIntegerValue(WPD_CLIENT_MAJOR_VERSION, 1);
    (void)client_info->SetUnsignedIntegerValue(WPD_CLIENT_MINOR_VERSION, 0);
    (void)client_info->SetUnsignedIntegerValue(WPD_CLIENT_REVISION, 0);
    (void)client_info->SetUnsignedIntegerValue(
        WPD_CLIENT_SECURITY_QUALITY_OF_SERVICE, SECURITY_IMPERSONATION);
    if (desired_access != 0) {
        (void)client_info->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, desired_access);
    }
    return client_info;
}

[[nodiscard]] ComPtr<IPortableDevice> OpenPortableDeviceSession(const std::wstring& pnp_device_id) {
    ComPtr<IPortableDevice> dev;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceFTM,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&dev))) ||
        !dev) {
        return nullptr;
    }
    // Try read/write first so file operations work seamlessly; fall back to read-only for PTP/locked devices.
    if (auto ci_rw = BuildClientInformation(GENERIC_READ | GENERIC_WRITE)) {
        if (SUCCEEDED(dev->Open(pnp_device_id.c_str(), ci_rw.Get()))) {
            return dev;
        }
    }
    if (auto ci_ro = BuildClientInformation(GENERIC_READ)) {
        if (SUCCEEDED(dev->Open(pnp_device_id.c_str(), ci_ro.Get()))) {
            return dev;
        }
    }
    return nullptr;
}

// Per-device serialized WPD session + path->object_id cache.
// USB MTP is single-command-at-a-time per device, so serializing per device avoids
// ERROR_BUSY contention while keeping different devices independent.
struct DeviceSessionEntry {
    std::mutex io_mutex;
    // Incremented by foreground browsing/transfer operations so background sidebar probes
    // yield immediately instead of starving interactive MTP commands on the single USB channel.
    std::atomic<uint32_t> foreground_waiters{0};
    std::wstring pnp_device_id;
    ComPtr<IPortableDevice> device;
    // Case-sensitive canonical relative path ("<storage>" or "<storage>\<dir>\<file>") -> WPD object ID
    std::unordered_map<std::wstring, std::wstring> rel_path_to_id;
    // Lowercase canonical storage segment -> read-only flag
    std::unordered_map<std::wstring, bool> storage_read_only;

    void CloseLocked() noexcept {
        if (device) {
            (void)device->Close();
            device.Reset();
        }
        rel_path_to_id.clear();
        storage_read_only.clear();
    }

    [[nodiscard]] IPortableDevice* EnsureOpenLocked() {
        if (device) {
            return device.Get();
        }
        if (pnp_device_id.empty()) {
            return nullptr;
        }
        device = OpenPortableDeviceSession(pnp_device_id);
        return device.Get();
    }
};

struct ScopedForegroundPriority {
    DeviceSessionEntry& session;
    explicit ScopedForegroundPriority(DeviceSessionEntry& s) noexcept : session(s) {
        session.foreground_waiters.fetch_add(1, std::memory_order_acq_rel);
    }
    ~ScopedForegroundPriority() noexcept {
        session.foreground_waiters.fetch_sub(1, std::memory_order_acq_rel);
    }
    ScopedForegroundPriority(const ScopedForegroundPriority&) = delete;
    ScopedForegroundPriority& operator=(const ScopedForegroundPriority&) = delete;
};

struct PortableDeviceRegistryState {
    std::mutex cache_mutex;
    std::vector<PortableDeviceInfo> cached_devices;
    std::unordered_map<std::wstring, std::shared_ptr<DeviceSessionEntry>> sessions;
    std::atomic<bool> shutdown{false};

    std::mutex refresh_mutex;
    bool refresh_in_flight = false;
    bool refresh_rerun_requested = false;
    bool refresh_publish_on_change = false;
    core::EventBus* refresh_event_bus = nullptr;
    std::vector<std::pair<core::EventBus*, std::function<void()>>> refresh_callbacks;
};

[[nodiscard]] PortableDeviceRegistryState& GetState() {
    static PortableDeviceRegistryState s_state;
    return s_state;
}

[[nodiscard]] std::shared_ptr<DeviceSessionEntry> AcquireSessionForToken(
    const std::wstring& device_token,
    std::wstring* out_pnp_id = nullptr) {
    auto& state = GetState();
    if (state.shutdown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lk(state.cache_mutex);
    std::wstring pnp_id;
    for (const auto& dev : state.cached_devices) {
        if (dev.device_token == device_token) {
            pnp_id = dev.pnp_device_id;
            break;
        }
    }
    if (pnp_id.empty()) {
        return nullptr;
    }
    if (out_pnp_id != nullptr) {
        *out_pnp_id = pnp_id;
    }
    auto it = state.sessions.find(device_token);
    if (it != state.sessions.end() && it->second) {
        if (it->second->pnp_device_id != pnp_id) {
            std::lock_guard<std::mutex> io_lk(it->second->io_mutex);
            it->second->CloseLocked();
            it->second->pnp_device_id = pnp_id;
        }
        return it->second;
    }
    auto sess = std::make_shared<DeviceSessionEntry>();
    sess->pnp_device_id = pnp_id;
    state.sessions.emplace(device_token, sess);
    return sess;
}

[[nodiscard]] std::wstring JoinRelativeKey(const std::vector<std::wstring>& segments, size_t count) {
    std::wstring out;
    for (size_t i = 0; i < count && i < segments.size(); ++i) {
        if (!out.empty()) {
            out.push_back(L'\\');
        }
        out.append(segments[i]);
    }
    return out;
}

[[nodiscard]] std::wstring BuildFullWpdPath(
    std::wstring_view device_token,
    const std::vector<std::wstring>& parent_segments,
    std::wstring_view leaf_name) {
    std::wstring out(PortableDeviceManager::kPathPrefix);
    out.append(device_token);
    for (const auto& seg : parent_segments) {
        out.push_back(L'\\');
        out.append(seg);
    }
    if (!leaf_name.empty()) {
        out.push_back(L'\\');
        out.append(leaf_name);
    }
    return out;
}

// Enumerates direct storages of WPD_DEVICE_OBJECT_ID under an already-locked session.
[[nodiscard]] bool EnumerateStoragesLocked(
    DeviceSessionEntry& session,
    const std::wstring& device_token,
    IPortableDeviceContent* content,
    IPortableDeviceProperties* props,
    std::vector<PortableDeviceItem>& out_items,
    const std::atomic<uint64_t>* cancel_token = nullptr,
    uint64_t expected_gen = 0) {
    out_items.clear();
    if (!content || !props) {
        return false;
    }
    ComPtr<IEnumPortableDeviceObjectIDs> enumerator;
    const HRESULT hr = content->EnumObjects(0, WPD_DEVICE_OBJECT_ID, nullptr, &enumerator);
    if (FAILED(hr) || !enumerator) {
        return false;
    }

    ComPtr<IPortableDeviceKeyCollection> keys;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceKeyCollection,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&keys))) ||
        !keys) {
        return false;
    }
    (void)keys->Add(WPD_OBJECT_NAME);
    (void)keys->Add(WPD_OBJECT_ORIGINAL_FILE_NAME);
    (void)keys->Add(WPD_OBJECT_CONTENT_TYPE);
    (void)keys->Add(WPD_FUNCTIONAL_OBJECT_CATEGORY);
    (void)keys->Add(WPD_STORAGE_DESCRIPTION);
    (void)keys->Add(WPD_STORAGE_CAPACITY);
    (void)keys->Add(WPD_STORAGE_FREE_SPACE_IN_BYTES);
    (void)keys->Add(WPD_STORAGE_TYPE);
    (void)keys->Add(WPD_STORAGE_FILE_SYSTEM_TYPE);
    (void)keys->Add(WPD_STORAGE_ACCESS_CAPABILITY);

    std::unordered_set<std::wstring> used_names_lower;
    std::array<PWSTR, 32> batch{};
    DWORD fetched = 0;

    while (SUCCEEDED(enumerator->Next(static_cast<DWORD>(batch.size()), batch.data(), &fetched)) &&
           fetched > 0) {
        bool cancelled = false;
        for (DWORD i = 0; i < fetched; ++i) {
            if (!cancelled && cancel_token != nullptr &&
                cancel_token->load(std::memory_order_acquire) != expected_gen) {
                cancelled = true;
            }
            if (!cancelled && batch[i] != nullptr) {
                const std::wstring obj_id(batch[i]);
                ComPtr<IPortableDeviceValues> vals;
                if (SUCCEEDED(props->GetValues(obj_id.c_str(), keys.Get(), &vals)) && vals) {
                    GUID content_type{};
                    GUID func_cat{};
                    (void)vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &content_type);
                    (void)vals->GetGuidValue(WPD_FUNCTIONAL_OBJECT_CATEGORY, &func_cat);

                    if (::IsEqualGUID(content_type, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT) &&
                        ::IsEqualGUID(func_cat, WPD_FUNCTIONAL_CATEGORY_STORAGE)) {
                        std::wstring name = SanitizeSegmentName(
                            ReadWpdStringProp(vals.Get(), WPD_STORAGE_DESCRIPTION));
                        if (name.empty()) {
                            name = SanitizeSegmentName(ReadWpdStringProp(vals.Get(), WPD_OBJECT_NAME));
                        }
                        if (name.empty()) {
                            name = SanitizeSegmentName(
                                ReadWpdStringProp(vals.Get(), WPD_OBJECT_ORIGINAL_FILE_NAME));
                        }
                        if (name.empty()) {
                            name = SanitizeSegmentName(obj_id);
                        }
                        std::wstring lower_name = ToLowerW(name);
                        if (used_names_lower.contains(lower_name)) {
                            name += L" (" + SanitizeSegmentName(obj_id) + L")";
                            lower_name = ToLowerW(name);
                        }
                        used_names_lower.insert(lower_name);

                        const uint32_t storage_type = ReadWpdU32Prop(vals.Get(), WPD_STORAGE_TYPE);
                        const bool is_removable =
                            (storage_type == WPD_STORAGE_TYPE_REMOVABLE_ROM ||
                             storage_type == WPD_STORAGE_TYPE_REMOVABLE_RAM);
                        const uint32_t access_cap =
                            ReadWpdU32Prop(vals.Get(), WPD_STORAGE_ACCESS_CAPABILITY);
                        const bool is_ro =
                            (access_cap == WPD_STORAGE_ACCESS_CAPABILITY_READ_ONLY_WITHOUT_OBJECT_DELETION ||
                             access_cap == WPD_STORAGE_ACCESS_CAPABILITY_READ_ONLY_WITH_OBJECT_DELETION);

                        PortableDeviceItem item{};
                        item.object_id = obj_id;
                        item.name = name;
                        item.full_path = BuildFullWpdPath(device_token, {}, name);
                        item.is_storage = true;
                        item.is_removable_storage = is_removable;
                        item.is_directory = true;
                        item.can_delete = false;
                        item.is_read_only = is_ro;
                        item.storage_capacity_bytes = ReadWpdU64Prop(vals.Get(), WPD_STORAGE_CAPACITY);
                        item.storage_free_bytes =
                            ReadWpdU64Prop(vals.Get(), WPD_STORAGE_FREE_SPACE_IN_BYTES);
                        item.storage_fs_type = ReadWpdStringProp(vals.Get(), WPD_STORAGE_FILE_SYSTEM_TYPE);

                        session.rel_path_to_id[name] = obj_id;
                        session.storage_read_only[lower_name] = is_ro;
                        out_items.push_back(std::move(item));
                    }
                }
            }
            if (batch[i] != nullptr) {
                ::CoTaskMemFree(batch[i]);
                batch[i] = nullptr;
            }
        }
        if (cancelled) {
            return false;
        }
    }
    return true;
}

// Enumerates immediate children of a WPD folder/storage object ID under an already-locked session.
[[nodiscard]] bool EnumerateChildrenLocked(
    DeviceSessionEntry& session,
    const std::wstring& device_token,
    const std::vector<std::wstring>& parent_segments,
    const std::wstring& parent_obj_id,
    IPortableDeviceContent* content,
    IPortableDeviceProperties* props,
    bool parent_is_read_only,
    std::vector<PortableDeviceItem>& out_items,
    const std::atomic<uint64_t>* cancel_token = nullptr,
    uint64_t expected_gen = 0) {
    out_items.clear();
    if (!content || !props || parent_obj_id.empty()) {
        return false;
    }

    ComPtr<IEnumPortableDeviceObjectIDs> enumerator;
    const HRESULT hr = content->EnumObjects(0, parent_obj_id.c_str(), nullptr, &enumerator);
    if (FAILED(hr) || !enumerator) {
        return false;
    }

    ComPtr<IPortableDeviceKeyCollection> keys;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceKeyCollection,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&keys))) ||
        !keys) {
        return false;
    }
    (void)keys->Add(WPD_OBJECT_NAME);
    (void)keys->Add(WPD_OBJECT_ORIGINAL_FILE_NAME);
    (void)keys->Add(WPD_OBJECT_CONTENT_TYPE);
    (void)keys->Add(WPD_OBJECT_SIZE);
    (void)keys->Add(WPD_OBJECT_DATE_MODIFIED);
    (void)keys->Add(WPD_OBJECT_DATE_CREATED);
    (void)keys->Add(WPD_OBJECT_CAN_DELETE);
    (void)keys->Add(WPD_OBJECT_ISHIDDEN);

    const std::wstring parent_rel_key = JoinRelativeKey(parent_segments, parent_segments.size());
    std::unordered_set<std::wstring> seen_child_keys;
    std::array<PWSTR, 64> batch{};
    DWORD fetched = 0;

    while (SUCCEEDED(enumerator->Next(static_cast<DWORD>(batch.size()), batch.data(), &fetched)) &&
           fetched > 0) {
        bool cancelled = false;
        for (DWORD i = 0; i < fetched; ++i) {
            if (!cancelled && cancel_token != nullptr &&
                cancel_token->load(std::memory_order_acquire) != expected_gen) {
                cancelled = true;
            }
            if (!cancelled && batch[i] != nullptr) {
                const std::wstring obj_id(batch[i]);
                ComPtr<IPortableDeviceValues> vals;
                if (SUCCEEDED(props->GetValues(obj_id.c_str(), keys.Get(), &vals)) && vals) {
                    GUID content_type{};
                    (void)vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &content_type);
                    const bool is_dir = ::IsEqualGUID(content_type, WPD_CONTENT_TYPE_FOLDER) != FALSE;

                    std::wstring name = SanitizeSegmentName(
                        ReadWpdStringProp(vals.Get(), WPD_OBJECT_ORIGINAL_FILE_NAME));
                    if (name.empty()) {
                        name = SanitizeSegmentName(ReadWpdStringProp(vals.Get(), WPD_OBJECT_NAME));
                    }
                    if (!name.empty()) {
                        PortableDeviceItem item{};
                        item.object_id = obj_id;
                        item.name = name;
                        item.full_path = BuildFullWpdPath(device_token, parent_segments, name);
                        item.is_directory = is_dir;
                        item.is_hidden = ReadWpdBoolProp(vals.Get(), WPD_OBJECT_ISHIDDEN, false);
                        item.can_delete = !parent_is_read_only &&
                                          ReadWpdBoolProp(vals.Get(), WPD_OBJECT_CAN_DELETE, true);
                        item.is_read_only = parent_is_read_only;
                        item.size_bytes = is_dir ? 0 : ReadWpdU64Prop(vals.Get(), WPD_OBJECT_SIZE);
                        item.last_write_time_100ns =
                            ReadWpdDateAsFileTime100ns(vals.Get(), WPD_OBJECT_DATE_MODIFIED);
                        item.created_time_100ns =
                            ReadWpdDateAsFileTime100ns(vals.Get(), WPD_OBJECT_DATE_CREATED);
                        if (item.last_write_time_100ns == 0) {
                            item.last_write_time_100ns = item.created_time_100ns;
                        }

                        std::wstring child_key = parent_rel_key;
                        if (!child_key.empty()) {
                            child_key.push_back(L'\\');
                        }
                        child_key.append(name);
                        session.rel_path_to_id[child_key] = obj_id;
                        seen_child_keys.insert(std::move(child_key));

                        out_items.push_back(std::move(item));
                    }
                }
            }
            if (batch[i] != nullptr) {
                ::CoTaskMemFree(batch[i]);
                batch[i] = nullptr;
            }
        }
        if (cancelled) {
            return false;
        }
    }

    // Prune stale cached children (and their descendants) that no longer exist under this parent.
    if (!parent_rel_key.empty()) {
        const std::wstring prefix = parent_rel_key + L"\\";
        for (auto it = session.rel_path_to_id.begin(); it != session.rel_path_to_id.end(); ) {
            if (it->first.starts_with(prefix)) {
                const size_t next_sep = it->first.find(L'\\', prefix.size());
                const std::wstring immediate_key = (next_sep == std::wstring::npos)
                    ? it->first
                    : it->first.substr(0, next_sep);
                if (!seen_child_keys.contains(immediate_key)) {
                    it = session.rel_path_to_id.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
    return true;
}

// Resolves a parsed WPD path to its WPD Object ID, checking the per-session cache first
// and walking uncached segments from WPD_DEVICE_OBJECT_ID as needed.
[[nodiscard]] bool ResolveObjectIdLocked(
    DeviceSessionEntry& session,
    const PortableDeviceParsedPath& parsed,
    IPortableDeviceContent* content,
    IPortableDeviceProperties* props,
    std::wstring& out_obj_id,
    bool* out_storage_read_only = nullptr) {
    out_obj_id.clear();
    if (parsed.is_device_root) {
        out_obj_id = WPD_DEVICE_OBJECT_ID;
        if (out_storage_read_only) *out_storage_read_only = true;
        return true;
    }

    const std::wstring full_rel_key =
        JoinRelativeKey(parsed.segments, parsed.segments.size());
    const std::wstring storage_lower = ToLowerW(parsed.segments.front());
    if (out_storage_read_only) {
        auto ro_it = session.storage_read_only.find(storage_lower);
        *out_storage_read_only = (ro_it != session.storage_read_only.end()) ? ro_it->second : false;
    }

    if (auto it = session.rel_path_to_id.find(full_rel_key); it != session.rel_path_to_id.end()) {
        out_obj_id = it->second;
        return true;
    }

    // Walk segments starting from the deepest cached prefix (or device root).
    size_t start_idx = 0;
    std::wstring cur_obj_id = WPD_DEVICE_OBJECT_ID;
    for (size_t depth = parsed.segments.size(); depth >= 1; --depth) {
        const std::wstring prefix_key = JoinRelativeKey(parsed.segments, depth);
        if (auto it = session.rel_path_to_id.find(prefix_key); it != session.rel_path_to_id.end()) {
            cur_obj_id = it->second;
            start_idx = depth;
            break;
        }
    }

    std::vector<std::wstring> cur_segments(
        parsed.segments.begin(),
        parsed.segments.begin() + static_cast<ptrdiff_t>(start_idx));

    for (size_t idx = start_idx; idx < parsed.segments.size(); ++idx) {
        const std::wstring& target_exact = parsed.segments[idx];
        const std::wstring target_lower = ToLowerW(target_exact);
        std::vector<PortableDeviceItem> children;
        if (idx == 0) {
            if (!EnumerateStoragesLocked(
                    session, parsed.device_token, content, props, children)) {
                return false;
            }
        } else {
            const bool ro =
                session.storage_read_only.contains(storage_lower) &&
                session.storage_read_only[storage_lower];
            if (!EnumerateChildrenLocked(
                    session, parsed.device_token, cur_segments, cur_obj_id, content, props, ro, children)) {
                return false;
            }
        }

        // Prefer exact case-sensitive match (Linux/Android VFS semantics), with case-insensitive
        // fallback so manually typed address bar paths still resolve cleanly.
        const PortableDeviceItem* matched = nullptr;
        for (const auto& item : children) {
            if (item.name == target_exact) {
                matched = &item;
                break;
            }
        }
        if (matched == nullptr) {
            for (const auto& item : children) {
                if (ToLowerW(item.name) == target_lower) {
                    matched = &item;
                    break;
                }
            }
        }
        if (matched == nullptr) {
            return false;
        }
        cur_obj_id = matched->object_id;
        cur_segments.push_back(matched->name);
    }

    if (out_storage_read_only) {
        auto ro_it = session.storage_read_only.find(storage_lower);
        *out_storage_read_only = (ro_it != session.storage_read_only.end()) ? ro_it->second : false;
    }
    out_obj_id = cur_obj_id;
    return !out_obj_id.empty();
}

void ResolveContentTypeAndFormat(
    std::wstring_view filename,
    GUID& out_content_type,
    GUID& out_format) noexcept {
    out_content_type = WPD_CONTENT_TYPE_GENERIC_FILE;
    out_format = WPD_OBJECT_FORMAT_UNSPECIFIED;

    const size_t dot = filename.rfind(L'.');
    if (dot == std::wstring_view::npos) {
        return;
    }
    const std::wstring ext = ToLowerW(filename.substr(dot));
    if (ext == L".jpg" || ext == L".jpeg") {
        out_content_type = WPD_CONTENT_TYPE_IMAGE;
        out_format = WPD_OBJECT_FORMAT_EXIF;
    } else if (ext == L".png") {
        out_content_type = WPD_CONTENT_TYPE_IMAGE;
        out_format = WPD_OBJECT_FORMAT_PNG;
    } else if (ext == L".bmp") {
        out_content_type = WPD_CONTENT_TYPE_IMAGE;
        out_format = WPD_OBJECT_FORMAT_BMP;
    } else if (ext == L".gif") {
        out_content_type = WPD_CONTENT_TYPE_IMAGE;
        out_format = WPD_OBJECT_FORMAT_GIF;
    } else if (ext == L".mp4" || ext == L".m4v" || ext == L".mov") {
        out_content_type = WPD_CONTENT_TYPE_VIDEO;
        out_format = WPD_OBJECT_FORMAT_MP4;
    } else if (ext == L".mp3") {
        out_content_type = WPD_CONTENT_TYPE_AUDIO;
        out_format = WPD_OBJECT_FORMAT_MP3;
    } else if (ext == L".wav") {
        out_content_type = WPD_CONTENT_TYPE_AUDIO;
        out_format = WPD_OBJECT_FORMAT_WAVE;
    } else if (ext == L".txt" || ext == L".log" || ext == L".md" || ext == L".json" || ext == L".xml") {
        out_content_type = WPD_CONTENT_TYPE_DOCUMENT;
        out_format = WPD_OBJECT_FORMAT_TEXT;
    }
}

[[nodiscard]] bool DownloadObjectIdToLocalFile(
    IPortableDeviceContent* content,
    const std::wstring& object_id,
    const std::wstring& local_dest_path,
    DWORD* out_win32_error = nullptr) {
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    if (!content || object_id.empty() || local_dest_path.empty()) {
        return false;
    }
    ComPtr<IPortableDeviceResources> resources;
    if (FAILED(content->Transfer(&resources)) || !resources) {
        return false;
    }
    DWORD optimal_buf = 0;
    ComPtr<IStream> src_stream;
    if (FAILED(resources->GetStream(
            object_id.c_str(),
            WPD_RESOURCE_DEFAULT,
            STGM_READ,
            &optimal_buf,
            &src_stream)) ||
        !src_stream) {
        return false;
    }

    std::error_code ec;
    const std::filesystem::path dest_p(local_dest_path);
    if (dest_p.has_parent_path()) {
        std::filesystem::create_directories(dest_p.parent_path(), ec);
    }

    HANDLE hFile = ::CreateFileW(
        local_dest_path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        if (out_win32_error) *out_win32_error = ::GetLastError();
        return false;
    }

    // Respect driver-reported optimal_buf without raising the request above it.
    const size_t chunk_size = (optimal_buf == 0)
        ? 65536u
        : (std::min)(static_cast<size_t>(optimal_buf), static_cast<size_t>(1024u * 1024u));
    std::vector<uint8_t> buf(chunk_size);
    bool ok = true;
    for (;;) {
        ULONG bytes_read = 0;
        const HRESULT hr = src_stream->Read(buf.data(), static_cast<ULONG>(buf.size()), &bytes_read);
        if (FAILED(hr)) {
            ok = false;
            break;
        }
        if (bytes_read == 0) {
            break;
        }
        DWORD written = 0;
        if (::WriteFile(hFile, buf.data(), bytes_read, &written, nullptr) == FALSE ||
            written != bytes_read) {
            if (out_win32_error) *out_win32_error = ::GetLastError();
            ok = false;
            break;
        }
    }
    ::CloseHandle(hFile);
    if (!ok) {
        ::DeleteFileW(local_dest_path.c_str());
    }
    return ok;
}

[[nodiscard]] bool DownloadSubtreeRecursiveLocked(
    DeviceSessionEntry& session,
    const std::wstring& device_token,
    const std::vector<std::wstring>& cur_segments,
    const std::wstring& obj_id,
    bool is_directory,
    IPortableDeviceContent* content,
    IPortableDeviceProperties* props,
    const std::filesystem::path& local_dest_path) {
    if (!is_directory) {
        return DownloadObjectIdToLocalFile(content, obj_id, local_dest_path.wstring());
    }
    std::error_code ec;
    std::filesystem::create_directories(local_dest_path, ec);

    std::vector<PortableDeviceItem> children;
    if (!EnumerateChildrenLocked(
            session, device_token, cur_segments, obj_id, content, props, false, children)) {
        return false;
    }
    bool all_ok = true;
    for (const auto& child : children) {
        auto child_segs = cur_segments;
        child_segs.push_back(child.name);
        const std::filesystem::path child_dest =
            local_dest_path / SanitizeWin32LocalFileName(child.name);
        if (!DownloadSubtreeRecursiveLocked(
                session,
                device_token,
                child_segs,
                child.object_id,
                child.is_directory,
                content,
                props,
                child_dest)) {
            all_ok = false;
        }
    }
    return all_ok;
}

[[nodiscard]] bool CreateWpdFolderUnderParent(
    IPortableDeviceContent* content,
    const std::wstring& parent_obj_id,
    const std::wstring& folder_name,
    std::wstring& out_new_obj_id) {
    out_new_obj_id.clear();
    if (!content || parent_obj_id.empty() || folder_name.empty()) {
        return false;
    }
    ComPtr<IPortableDeviceValues> props;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceValues,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&props))) ||
        !props) {
        return false;
    }
    (void)props->SetStringValue(WPD_OBJECT_PARENT_ID, parent_obj_id.c_str());
    (void)props->SetStringValue(WPD_OBJECT_NAME, folder_name.c_str());
    (void)props->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, folder_name.c_str());
    (void)props->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, WPD_CONTENT_TYPE_FOLDER);
    (void)props->SetGuidValue(WPD_OBJECT_FORMAT, WPD_OBJECT_FORMAT_PROPERTIES_ONLY);

    PWSTR created_id = nullptr;
    const HRESULT hr = content->CreateObjectWithPropertiesOnly(props.Get(), &created_id);
    if (SUCCEEDED(hr) && created_id != nullptr) {
        out_new_obj_id = created_id;
        ::CoTaskMemFree(created_id);
        return true;
    }
    return SUCCEEDED(hr);
}

[[nodiscard]] bool UploadSingleLocalFileToParent(
    IPortableDeviceContent* content,
    const std::wstring& parent_obj_id,
    const std::filesystem::path& local_file_path,
    std::wstring& out_new_obj_id) {
    out_new_obj_id.clear();
    if (!content || parent_obj_id.empty()) {
        return false;
    }
    const std::wstring file_name = SanitizeSegmentName(local_file_path.filename().wstring());
    if (file_name.empty()) {
        return false;
    }

    HANDLE hFile = ::CreateFileW(
        local_file_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER file_size{};
    if (::GetFileSizeEx(hFile, &file_size) == FALSE || file_size.QuadPart < 0) {
        ::CloseHandle(hFile);
        return false;
    }

    ComPtr<IPortableDeviceValues> props;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceValues,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&props))) ||
        !props) {
        ::CloseHandle(hFile);
        return false;
    }
    GUID ctype{};
    GUID fmt{};
    ResolveContentTypeAndFormat(file_name, ctype, fmt);
    (void)props->SetStringValue(WPD_OBJECT_PARENT_ID, parent_obj_id.c_str());
    (void)props->SetStringValue(WPD_OBJECT_NAME, file_name.c_str());
    (void)props->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, file_name.c_str());
    (void)props->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, static_cast<ULONGLONG>(file_size.QuadPart));
    (void)props->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, ctype);
    (void)props->SetGuidValue(WPD_OBJECT_FORMAT, fmt);

    DWORD optimal_buf = 262144;
    ComPtr<IStream> temp_stream;
    HRESULT hr = content->CreateObjectWithPropertiesAndData(
        props.Get(),
        &temp_stream,
        &optimal_buf,
        nullptr);
    if (FAILED(hr) || !temp_stream) {
        ::CloseHandle(hFile);
        return false;
    }

    ComPtr<IPortableDeviceDataStream> data_stream;
    hr = temp_stream.As(&data_stream);
    if (FAILED(hr) || !data_stream) {
        ::CloseHandle(hFile);
        return false;
    }

    const size_t chunk_size = (optimal_buf == 0)
        ? 65536u
        : (std::min)(static_cast<size_t>(optimal_buf), static_cast<size_t>(1024u * 1024u));
    std::vector<uint8_t> buf(chunk_size);
    bool write_ok = true;
    for (;;) {
        DWORD bytes_read = 0;
        if (::ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) == FALSE) {
            write_ok = false;
            break;
        }
        if (bytes_read == 0) {
            break;
        }
        ULONG total_written = 0;
        while (total_written < bytes_read) {
            ULONG written = 0;
            const HRESULT wr_hr = data_stream->Write(
                buf.data() + total_written,
                bytes_read - total_written,
                &written);
            if (FAILED(wr_hr) || written == 0) {
                write_ok = false;
                break;
            }
            total_written += written;
        }
        if (!write_ok) {
            break;
        }
    }
    ::CloseHandle(hFile);

    if (!write_ok) {
        (void)data_stream->Revert();
        return false;
    }
    if (FAILED(data_stream->Commit(STGC_DEFAULT))) {
        return false;
    }
    PWSTR created_id = nullptr;
    if (SUCCEEDED(data_stream->GetObjectID(&created_id)) && created_id != nullptr) {
        out_new_obj_id = created_id;
        ::CoTaskMemFree(created_id);
    }
    return true;
}

void UploadLocalPathRecursive(
    DeviceSessionEntry& session,
    const std::wstring& device_token,
    const std::vector<std::wstring>& parent_segments,
    const std::wstring& parent_obj_id,
    IPortableDeviceContent* content,
    IPortableDeviceProperties* props,
    const std::filesystem::path& local_path,
    uint32_t& out_processed,
    uint32_t& out_failed,
    uint32_t depth = 0) {
    constexpr uint32_t kMaxUploadDepth = 64u;
    if (depth >= kMaxUploadDepth) {
        ++out_failed;
        return;
    }

    // Strip redundant trailing separators so .filename() works on "C:\Folder\".
    std::wstring clean_native = local_path.wstring();
    while (clean_native.size() > 3 && (clean_native.back() == L'\\' || clean_native.back() == L'/')) {
        clean_native.pop_back();
    }
    const std::filesystem::path clean_path(clean_native);

    std::error_code ec;
    const auto sym_status = std::filesystem::symlink_status(clean_path, ec);
    if (ec || !std::filesystem::exists(sym_status)) {
        ++out_failed;
        return;
    }
    // Skip symlinks and directory junctions/reparse points to prevent infinite cycles.
    if (std::filesystem::is_symlink(sym_status)) {
        return;
    }
    const DWORD win_attrs = ::GetFileAttributesW(clean_path.c_str());
    const bool is_reparse_dir =
        (win_attrs != INVALID_FILE_ATTRIBUTES) &&
        ((win_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) &&
        ((win_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
    if (is_reparse_dir) {
        return;
    }

    const std::wstring parent_rel_key = JoinRelativeKey(parent_segments, parent_segments.size());

    if (std::filesystem::is_directory(sym_status)) {
        const std::wstring folder_name = SanitizeSegmentName(clean_path.filename().wstring());
        if (folder_name.empty()) {
            ++out_failed;
            return;
        }
        std::wstring folder_obj_id;
        // Check if subfolder already exists so merging local folder into existing device folder works cleanly.
        std::vector<PortableDeviceItem> existing;
        if (EnumerateChildrenLocked(
                session, device_token, parent_segments, parent_obj_id, content, props, false, existing)) {
            const std::wstring target_lower = ToLowerW(folder_name);
            for (const auto& item : existing) {
                if (item.is_directory && item.name == folder_name) {
                    folder_obj_id = item.object_id;
                    break;
                }
            }
            if (folder_obj_id.empty()) {
                for (const auto& item : existing) {
                    if (item.is_directory && ToLowerW(item.name) == target_lower) {
                        folder_obj_id = item.object_id;
                        break;
                    }
                }
            }
        }
        if (folder_obj_id.empty()) {
            if (!CreateWpdFolderUnderParent(content, parent_obj_id, folder_name, folder_obj_id) ||
                folder_obj_id.empty()) {
                ++out_failed;
                return;
            }
            std::wstring key = parent_rel_key;
            if (!key.empty()) key.push_back(L'\\');
            key.append(folder_name);
            session.rel_path_to_id[key] = folder_obj_id;
        }
        ++out_processed;

        auto child_segments = parent_segments;
        child_segments.push_back(folder_name);
        for (const auto& entry : std::filesystem::directory_iterator(
                 clean_path, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            UploadLocalPathRecursive(
                session,
                device_token,
                child_segments,
                folder_obj_id,
                content,
                props,
                entry.path(),
                out_processed,
                out_failed,
                depth + 1);
        }
    } else if (std::filesystem::is_regular_file(sym_status)) {
        std::wstring file_obj_id;
        if (UploadSingleLocalFileToParent(content, parent_obj_id, clean_path, file_obj_id)) {
            ++out_processed;
            if (!file_obj_id.empty()) {
                const std::wstring fname = SanitizeSegmentName(clean_path.filename().wstring());
                std::wstring key = parent_rel_key;
                if (!key.empty()) key.push_back(L'\\');
                key.append(fname);
                session.rel_path_to_id[key] = file_obj_id;
            }
        } else {
            ++out_failed;
        }
    }
}

} // namespace

// ============================================================================
// Pure Path Helpers
// ============================================================================

bool PortableDeviceManager::IsPortableDevicePath(std::wstring_view path) noexcept {
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    if (path.size() < kPathPrefix.size()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(path.substr(0, 4), L"wpd:") &&
           (path[4] == L'\\' || path[4] == L'/');
}

bool PortableDeviceManager::IsPortableDeviceRootPath(std::wstring_view path) noexcept {
    PortableDeviceParsedPath parsed{};
    return TryParsePath(path, parsed) && parsed.is_device_root;
}

bool PortableDeviceManager::TryParsePath(
    std::wstring_view path,
    PortableDeviceParsedPath& out_parsed) {
    out_parsed = {};
    while (!path.empty() && (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (!IsPortableDevicePath(path)) {
        return false;
    }
    path.remove_prefix(4); // "wpd:"
    while (!path.empty() && (path.front() == L'\\' || path.front() == L'/')) {
        path.remove_prefix(1);
    }
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return false;
    }

    size_t pos = 0;
    size_t sep = path.find_first_of(L"\\/", pos);
    const std::wstring_view raw_token =
        (sep == std::wstring_view::npos) ? path : path.substr(0, sep);
    if (raw_token.empty()) {
        return false;
    }
    out_parsed.device_token = ToLowerW(raw_token);

    if (sep != std::wstring_view::npos) {
        pos = sep + 1;
        while (pos < path.size()) {
            while (pos < path.size() && (path[pos] == L'\\' || path[pos] == L'/')) {
                ++pos;
            }
            if (pos >= path.size()) {
                break;
            }
            size_t next_sep = path.find_first_of(L"\\/", pos);
            if (next_sep == std::wstring_view::npos) {
                next_sep = path.size();
            }
            const std::wstring_view seg = path.substr(pos, next_sep - pos);
            if (!seg.empty()) {
                out_parsed.segments.emplace_back(seg);
            }
            pos = next_sep + 1;
        }
    }

    out_parsed.is_device_root = out_parsed.segments.empty();
    out_parsed.is_storage_root = (out_parsed.segments.size() == 1);
    return true;
}

std::wstring PortableDeviceManager::CanonicalizePath(std::wstring_view raw_path) {
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(raw_path, parsed)) {
        return std::wstring(raw_path);
    }
    std::wstring out(kPathPrefix);
    out.append(parsed.device_token);
    for (const auto& seg : parsed.segments) {
        out.push_back(L'\\');
        out.append(seg);
    }
    return out;
}

std::wstring PortableDeviceManager::BuildDeviceRootPath(std::wstring_view device_token) {
    std::wstring out(kPathPrefix);
    out.append(ToLowerW(device_token));
    return out;
}

std::wstring PortableDeviceManager::GetParentPath(std::wstring_view path) {
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(path, parsed)) {
        return {};
    }
    if (parsed.is_device_root) {
        return L"shell:MyComputerFolder";
    }
    parsed.segments.pop_back();
    std::wstring out(kPathPrefix);
    out.append(parsed.device_token);
    for (const auto& seg : parsed.segments) {
        out.push_back(L'\\');
        out.append(seg);
    }
    return out;
}

std::wstring PortableDeviceManager::GetLeafDisplayName(std::wstring_view path) {
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(path, parsed)) {
        return {};
    }
    if (parsed.is_device_root) {
        if (auto info = FindCachedByToken(parsed.device_token); info && !info->friendly_name.empty()) {
            return info->friendly_name;
        }
        return parsed.device_token;
    }
    return parsed.segments.back();
}

std::wstring PortableDeviceManager::BuildDeviceIconRequestPath(std::wstring_view device_token) {
    std::wstring out(kDeviceIconRequestPrefix);
    out.append(ToLowerW(device_token));
    return out;
}

bool PortableDeviceManager::TryParseDeviceIconRequestPath(
    std::wstring_view path,
    std::wstring& out_device_token) {
    out_device_token.clear();
    if (path.size() <= kDeviceIconRequestPrefix.size()) {
        return false;
    }
    if (!EqualsCaseInsensitiveAsciiW(
            path.substr(0, kDeviceIconRequestPrefix.size()),
            kDeviceIconRequestPrefix)) {
        return false;
    }
    out_device_token = ToLowerW(path.substr(kDeviceIconRequestPrefix.size()));
    return !out_device_token.empty();
}

std::wstring PortableDeviceManager::BuildStorageIconRequestPath(bool is_removable) {
    std::wstring out(kStorageIconRequestPrefix);
    out.append(is_removable ? L"removable" : L"fixed");
    return out;
}

bool PortableDeviceManager::TryParseStorageIconRequestPath(
    std::wstring_view path,
    bool& out_is_removable) {
    out_is_removable = false;
    if (path.size() <= kStorageIconRequestPrefix.size()) {
        return false;
    }
    if (!EqualsCaseInsensitiveAsciiW(
            path.substr(0, kStorageIconRequestPrefix.size()),
            kStorageIconRequestPrefix)) {
        return false;
    }
    const std::wstring_view tail = path.substr(kStorageIconRequestPrefix.size());
    out_is_removable = EqualsCaseInsensitiveAsciiW(tail, L"removable");
    return true;
}

// ============================================================================
// Device Enumeration & Cache Management
// ============================================================================

std::vector<PortableDeviceInfo> PortableDeviceManager::EnumerateDevices() {
    std::vector<PortableDeviceInfo> result;
    if (GetState().shutdown.load(std::memory_order_acquire)) {
        return result;
    }

    ScopedMtaComInit com_guard;
    ComPtr<IPortableDeviceManager> mgr;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceManager,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&mgr))) ||
        !mgr) {
        return result;
    }
    (void)mgr->RefreshDeviceList();

    DWORD count = 0;
    if (FAILED(mgr->GetDevices(nullptr, &count)) || count == 0) {
        return result;
    }
    std::vector<PWSTR> raw_ids(count, nullptr);
    if (FAILED(mgr->GetDevices(raw_ids.data(), &count))) {
        for (PWSTR id : raw_ids) {
            if (id) ::CoTaskMemFree(id);
        }
        return result;
    }

    // Snapshot previous metadata so unchanged devices avoid redundant Open() round-trips.
    std::unordered_map<std::wstring, PortableDeviceInfo> prev_by_pnp;
    {
        auto& state = GetState();
        std::lock_guard<std::mutex> lk(state.cache_mutex);
        for (const auto& prev : state.cached_devices) {
            prev_by_pnp.emplace(prev.pnp_device_id, prev);
        }
    }

    auto read_mgr_string = [&](auto fn, PCWSTR pnp_id) -> std::wstring {
        DWORD cch = 0;
        if (FAILED((mgr.Get()->*fn)(pnp_id, nullptr, &cch)) || cch == 0) {
            return {};
        }
        std::wstring buf(cch, L'\0');
        if (FAILED((mgr.Get()->*fn)(pnp_id, buf.data(), &cch))) {
            return {};
        }
        while (!buf.empty() && buf.back() == L'\0') {
            buf.pop_back();
        }
        return buf;
    };

    for (DWORD i = 0; i < count; ++i) {
        if (raw_ids[i] == nullptr) {
            continue;
        }
        const std::wstring pnp_id(raw_ids[i]);
        ::CoTaskMemFree(raw_ids[i]);
        raw_ids[i] = nullptr;

        if (IsMassStorageWpdShim(pnp_id)) {
            continue;
        }

        PortableDeviceInfo info{};
        info.pnp_device_id = pnp_id;
        info.device_token = DeriveDeviceTokenFromPnpId(pnp_id);
        info.root_path = BuildDeviceRootPath(info.device_token);

        std::wstring mgr_friendly = read_mgr_string(&IPortableDeviceManager::GetDeviceFriendlyName, pnp_id.c_str());
        std::wstring mgr_desc = read_mgr_string(&IPortableDeviceManager::GetDeviceDescription, pnp_id.c_str());
        std::wstring mgr_mfg = read_mgr_string(&IPortableDeviceManager::GetDeviceManufacturer, pnp_id.c_str());

        info.manufacturer = mgr_mfg;
        info.friendly_name = !mgr_friendly.empty() ? mgr_friendly : mgr_desc;

        const auto prev_it = prev_by_pnp.find(pnp_id);
        const bool has_prev_metadata =
            (prev_it != prev_by_pnp.end()) &&
            (prev_it->second.device_type != 0 ||
             !prev_it->second.protocol.empty() ||
             !prev_it->second.model.empty());
        if (has_prev_metadata) {
            info.device_type = prev_it->second.device_type;
            info.protocol = prev_it->second.protocol;
            info.model = prev_it->second.model;
            if (info.friendly_name.empty()) {
                info.friendly_name = prev_it->second.friendly_name;
            }
            if (info.manufacturer.empty()) {
                info.manufacturer = prev_it->second.manufacturer;
            }
        } else {
            // Query device type / model / protocol once on first discovery.
            if (ComPtr<IPortableDevice> dev = OpenPortableDeviceSession(pnp_id)) {
                ComPtr<IPortableDeviceContent> content;
                ComPtr<IPortableDeviceProperties> props;
                if (SUCCEEDED(dev->Content(&content)) && content &&
                    SUCCEEDED(content->Properties(&props)) && props) {
                    ComPtr<IPortableDeviceKeyCollection> keys;
                    if (SUCCEEDED(::CoCreateInstance(
                            CLSID_PortableDeviceKeyCollection,
                            nullptr,
                            CLSCTX_INPROC_SERVER,
                            IID_PPV_ARGS(&keys))) &&
                        keys) {
                        (void)keys->Add(WPD_DEVICE_FRIENDLY_NAME);
                        (void)keys->Add(WPD_DEVICE_MANUFACTURER);
                        (void)keys->Add(WPD_DEVICE_MODEL);
                        (void)keys->Add(WPD_DEVICE_TYPE);
                        (void)keys->Add(WPD_DEVICE_PROTOCOL);

                        ComPtr<IPortableDeviceValues> vals;
                        if (SUCCEEDED(props->GetValues(WPD_DEVICE_OBJECT_ID, keys.Get(), &vals)) && vals) {
                            info.device_type = ReadWpdU32Prop(vals.Get(), WPD_DEVICE_TYPE);
                            info.protocol = ReadWpdStringProp(vals.Get(), WPD_DEVICE_PROTOCOL);
                            info.model = ReadWpdStringProp(vals.Get(), WPD_DEVICE_MODEL);
                            if (info.manufacturer.empty()) {
                                info.manufacturer = ReadWpdStringProp(vals.Get(), WPD_DEVICE_MANUFACTURER);
                            }
                            if (info.friendly_name.empty()) {
                                info.friendly_name = ReadWpdStringProp(vals.Get(), WPD_DEVICE_FRIENDLY_NAME);
                            }
                            if (info.friendly_name.empty()) {
                                info.friendly_name = info.model;
                            }
                        }
                    }
                }
                (void)dev->Close();
            }
        }

        if (info.friendly_name.empty()) {
            info.friendly_name = !info.model.empty()
                ? info.model
                : (!info.manufacturer.empty() ? info.manufacturer : L"Portable Device");
        }
        result.push_back(std::move(info));
    }

    std::sort(result.begin(), result.end(), [](const PortableDeviceInfo& a, const PortableDeviceInfo& b) {
        const int cmp = ::CompareStringOrdinal(
            a.friendly_name.c_str(), static_cast<int>(a.friendly_name.size()),
            b.friendly_name.c_str(), static_cast<int>(b.friendly_name.size()),
            TRUE);
        if (cmp != CSTR_EQUAL) {
            return cmp == CSTR_LESS_THAN;
        }
        return a.device_token < b.device_token;
    });

    return result;
}

std::vector<PortableDeviceInfo> PortableDeviceManager::GetCachedDevices() {
    auto& state = GetState();
    std::lock_guard<std::mutex> lk(state.cache_mutex);
    return state.cached_devices;
}

std::optional<PortableDeviceInfo> PortableDeviceManager::FindCachedByToken(
    std::wstring_view device_token) {
    const std::wstring target = ToLowerW(device_token);
    auto& state = GetState();
    std::lock_guard<std::mutex> lk(state.cache_mutex);
    for (const auto& dev : state.cached_devices) {
        if (dev.device_token == target) {
            return dev;
        }
    }
    return std::nullopt;
}

std::optional<PortableDeviceInfo> PortableDeviceManager::FindCachedByPath(std::wstring_view path) {
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(path, parsed)) {
        return std::nullopt;
    }
    return FindCachedByToken(parsed.device_token);
}

bool PortableDeviceManager::RefreshSyncAndDetectChanges(
    std::vector<std::wstring>* out_changed_tokens) {
    if (out_changed_tokens) {
        out_changed_tokens->clear();
    }
    if (GetState().shutdown.load(std::memory_order_acquire)) {
        return false;
    }

    std::vector<PortableDeviceInfo> fresh = EnumerateDevices();
    std::vector<std::shared_ptr<DeviceSessionEntry>> removed_sessions;
    bool changed = false;

    {
        auto& state = GetState();
        std::lock_guard<std::mutex> lk(state.cache_mutex);

        std::unordered_map<std::wstring, PortableDeviceInfo> old_map;
        for (const auto& d : state.cached_devices) {
            old_map.emplace(d.device_token, d);
        }
        std::unordered_set<std::wstring> new_tokens;
        for (const auto& d : fresh) {
            new_tokens.insert(d.device_token);
            auto it = old_map.find(d.device_token);
            if (it == old_map.end() || !(it->second == d)) {
                changed = true;
                if (out_changed_tokens) {
                    out_changed_tokens->push_back(d.device_token);
                }
            }
        }
        for (const auto& [tok, _] : old_map) {
            if (!new_tokens.contains(tok)) {
                changed = true;
                if (out_changed_tokens) {
                    out_changed_tokens->push_back(tok);
                }
            }
        }

        // Evict sessions for unplugged devices so their WPD handles close immediately.
        for (auto it = state.sessions.begin(); it != state.sessions.end(); ) {
            if (!new_tokens.contains(it->first)) {
                if (it->second) {
                    removed_sessions.push_back(it->second);
                }
                it = state.sessions.erase(it);
            } else {
                ++it;
            }
        }

        if (changed) {
            state.cached_devices = std::move(fresh);
        }
    }

    for (const auto& sess : removed_sessions) {
        std::lock_guard<std::mutex> io_lk(sess->io_mutex);
        sess->CloseLocked();
    }

    return changed;
}

void PortableDeviceManager::RefreshAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    std::function<void()> on_updated,
    bool publish_event_on_change) {
    auto& state = GetState();
    if (!thread_pool || state.shutdown.load(std::memory_order_acquire)) {
        return;
    }

    // Single-flight coalescing gate so bursts of WM_DEVICECHANGE across multiple Explorer windows
    // never spawn parallel EnumerateDevices() calls contending on the same USB device.
    {
        std::lock_guard<std::mutex> lk(state.refresh_mutex);
        if (publish_event_on_change) {
            state.refresh_publish_on_change = true;
        }
        if (event_bus != nullptr) {
            state.refresh_event_bus = event_bus;
        }
        if (on_updated) {
            state.refresh_callbacks.emplace_back(event_bus, std::move(on_updated));
        }
        if (state.refresh_in_flight) {
            state.refresh_rerun_requested = true;
            return;
        }
        state.refresh_in_flight = true;
        state.refresh_rerun_requested = false;
    }

    thread_pool->SubmitMta([]() {
        auto& st = GetState();
        for (;;) {
            if (st.shutdown.load(std::memory_order_acquire)) {
                std::lock_guard<std::mutex> lk(st.refresh_mutex);
                st.refresh_in_flight = false;
                st.refresh_rerun_requested = false;
                st.refresh_callbacks.clear();
                return;
            }

            std::vector<std::wstring> changed_tokens;
            const bool changed = RefreshSyncAndDetectChanges(&changed_tokens);

            bool should_publish = false;
            core::EventBus* publish_bus = nullptr;
            std::vector<std::pair<core::EventBus*, std::function<void()>>> cbs;
            bool rerun = false;
            {
                std::lock_guard<std::mutex> lk(st.refresh_mutex);
                should_publish = st.refresh_publish_on_change;
                publish_bus = st.refresh_event_bus;
                cbs.swap(st.refresh_callbacks);
                rerun = st.refresh_rerun_requested && !st.shutdown.load(std::memory_order_acquire);
                st.refresh_rerun_requested = false;
                if (!rerun) {
                    st.refresh_in_flight = false;
                    st.refresh_publish_on_change = false;
                }
            }

            if (changed && should_publish && publish_bus != nullptr) {
                publish_bus->PostCallbackToMainThread(
                    [publish_bus, tokens = std::move(changed_tokens)]() mutable {
                        publish_bus->Publish(events::ShellPortableDevicesChangedEvent{std::move(tokens)});
                    });
            }
            for (auto& [cb_bus, cb] : cbs) {
                if (!cb) continue;
                if (cb_bus != nullptr) {
                    cb_bus->PostCallbackToMainThread(std::move(cb));
                } else {
                    cb();
                }
            }

            if (!rerun) {
                break;
            }
        }
    });
}

void PortableDeviceManager::Shutdown() noexcept {
    auto& state = GetState();
    state.shutdown.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<DeviceSessionEntry>> sessions_to_close;
    {
        std::lock_guard<std::mutex> lk(state.cache_mutex);
        for (auto& [_, sess] : state.sessions) {
            if (sess) {
                sessions_to_close.push_back(sess);
            }
        }
        state.sessions.clear();
        state.cached_devices.clear();
    }
    for (const auto& sess : sessions_to_close) {
        std::lock_guard<std::mutex> io_lk(sess->io_mutex);
        sess->CloseLocked();
    }

    // Best-effort cleanup of extracted/staged WPD temp directories (silently skips files still open).
    wchar_t temp_dir[MAX_PATH + 1]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (len > 0 && len < MAX_PATH) {
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::path(temp_dir) / L"LiteShell";
        std::filesystem::remove_all(base / L"wpd_open", ec);
        ec.clear();
        std::filesystem::remove_all(base / L"wpd_stage", ec);
    }
}

// ============================================================================
// Browsing & Enumeration
// ============================================================================

bool PortableDeviceManager::ListDirectory(
    std::wstring_view folder_path,
    std::vector<PortableDeviceItem>& out_items,
    bool* out_is_read_only,
    PortableDeviceError* out_error,
    const std::atomic<uint64_t>* cancel_token,
    uint64_t expected_generation) {
    out_items.clear();
    if (out_is_read_only) *out_is_read_only = false;
    if (out_error) *out_error = PortableDeviceError::None;

    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(folder_path, parsed)) {
        if (out_error) *out_error = PortableDeviceError::PathNotFound;
        return false;
    }

    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        // Refresh cache once in case the device was just plugged in.
        (void)RefreshSyncAndDetectChanges(nullptr);
        session = AcquireSessionForToken(parsed.device_token);
        if (!session) {
            if (out_error) *out_error = PortableDeviceError::DeviceNotFound;
            return false;
        }
    }

    ScopedMtaComInit com_guard;
    ScopedForegroundPriority fg_guard(*session);
    std::lock_guard<std::mutex> io_lk(session->io_mutex);

    auto try_list = [&]() -> bool {
        IPortableDevice* dev = session->EnsureOpenLocked();
        if (!dev) {
            if (out_error) *out_error = PortableDeviceError::DeviceNotFound;
            return false;
        }
        ComPtr<IPortableDeviceContent> content;
        ComPtr<IPortableDeviceProperties> props;
        if (FAILED(dev->Content(&content)) || !content ||
            FAILED(content->Properties(&props)) || !props) {
            if (out_error) *out_error = PortableDeviceError::IoError;
            return false;
        }

        if (parsed.is_device_root) {
            if (out_is_read_only) *out_is_read_only = true;
            if (!EnumerateStoragesLocked(
                    *session, parsed.device_token, content.Get(), props.Get(),
                    out_items, cancel_token, expected_generation)) {
                if (cancel_token != nullptr &&
                    cancel_token->load(std::memory_order_acquire) != expected_generation) {
                    if (out_error) *out_error = PortableDeviceError::Cancelled;
                } else {
                    if (out_error) *out_error = PortableDeviceError::IoError;
                }
                return false;
            }
            return true;
        }

        std::wstring target_obj_id;
        bool storage_ro = false;
        if (!ResolveObjectIdLocked(
                *session, parsed, content.Get(), props.Get(), target_obj_id, &storage_ro)) {
            if (out_error) *out_error = PortableDeviceError::PathNotFound;
            return false;
        }
        if (out_is_read_only) *out_is_read_only = storage_ro;

        if (!EnumerateChildrenLocked(
                *session, parsed.device_token, parsed.segments, target_obj_id,
                content.Get(), props.Get(), storage_ro, out_items, cancel_token, expected_generation)) {
            if (cancel_token != nullptr &&
                cancel_token->load(std::memory_order_acquire) != expected_generation) {
                if (out_error) *out_error = PortableDeviceError::Cancelled;
            } else {
                if (out_error) *out_error = PortableDeviceError::IoError;
            }
            return false;
        }
        return true;
    };

    if (try_list()) {
        return true;
    }
    if (out_error && *out_error == PortableDeviceError::Cancelled) {
        return false;
    }

    // Retry once after reopening the session in case the phone switched USB mode or reconnected.
    session->CloseLocked();
    if (out_error) *out_error = PortableDeviceError::None;
    return try_list();
}

bool PortableDeviceManager::ListSubfolders(
    std::wstring_view folder_path,
    std::vector<std::pair<std::wstring, std::wstring>>& out_name_and_paths,
    size_t max_subfolders) {
    out_name_and_paths.clear();
    std::vector<PortableDeviceItem> items;
    if (!ListDirectory(folder_path, items)) {
        return false;
    }
    for (const auto& item : items) {
        if (!item.is_directory) {
            continue;
        }
        out_name_and_paths.emplace_back(item.name, item.full_path);
        if (out_name_and_paths.size() >= max_subfolders) {
            break;
        }
    }
    return true;
}

PortableDeviceProbeResult PortableDeviceManager::ProbeHasSubfolder(
    std::wstring_view folder_path,
    bool show_hidden,
    const std::shared_ptr<std::atomic<bool>>& alive,
    size_t max_entries,
    uint64_t time_budget_ms) {
    if (alive && !alive->load(std::memory_order_acquire)) {
        return PortableDeviceProbeResult::Cancelled;
    }

    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(folder_path, parsed)) {
        return PortableDeviceProbeResult::NoSubfolders;
    }

    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        return PortableDeviceProbeResult::NoSubfolders;
    }

    if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
        return PortableDeviceProbeResult::Indeterminate;
    }

    ScopedMtaComInit com_guard;
    std::unique_lock<std::mutex> io_lk(session->io_mutex, std::try_to_lock);
    if (!io_lk.owns_lock()) {
        if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
            return PortableDeviceProbeResult::Indeterminate;
        }
        io_lk.lock();
    }

    if (alive && !alive->load(std::memory_order_acquire)) {
        return PortableDeviceProbeResult::Cancelled;
    }
    if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
        return PortableDeviceProbeResult::Indeterminate;
    }

    IPortableDevice* dev = session->EnsureOpenLocked();
    if (!dev) {
        return PortableDeviceProbeResult::Indeterminate;
    }
    ComPtr<IPortableDeviceContent> content;
    ComPtr<IPortableDeviceProperties> props;
    if (FAILED(dev->Content(&content)) || !content ||
        FAILED(content->Properties(&props)) || !props) {
        return PortableDeviceProbeResult::Indeterminate;
    }

    const uint64_t start_tick = ::GetTickCount64();

    if (parsed.is_device_root) {
        ComPtr<IEnumPortableDeviceObjectIDs> enumerator;
        if (FAILED(content->EnumObjects(0, WPD_DEVICE_OBJECT_ID, nullptr, &enumerator)) ||
            !enumerator) {
            return PortableDeviceProbeResult::Indeterminate;
        }
        ComPtr<IPortableDeviceKeyCollection> keys;
        if (FAILED(::CoCreateInstance(
                CLSID_PortableDeviceKeyCollection,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&keys))) ||
            !keys) {
            return PortableDeviceProbeResult::Indeterminate;
        }
        (void)keys->Add(WPD_OBJECT_CONTENT_TYPE);
        (void)keys->Add(WPD_FUNCTIONAL_OBJECT_CATEGORY);

        std::array<PWSTR, 32> batch{};
        DWORD fetched = 0;
        PortableDeviceProbeResult result = PortableDeviceProbeResult::NoSubfolders;

        while (SUCCEEDED(enumerator->Next(static_cast<DWORD>(batch.size()), batch.data(), &fetched)) &&
               fetched > 0) {
            bool stop = false;
            for (DWORD i = 0; i < fetched; ++i) {
                if (!stop) {
                    if (alive && !alive->load(std::memory_order_acquire)) {
                        result = PortableDeviceProbeResult::Cancelled;
                        stop = true;
                    } else if (session->foreground_waiters.load(std::memory_order_acquire) > 0 ||
                               (time_budget_ms > 0 &&
                                (::GetTickCount64() - start_tick) >= time_budget_ms)) {
                        result = PortableDeviceProbeResult::Indeterminate;
                        stop = true;
                    } else if (batch[i] != nullptr) {
                        ComPtr<IPortableDeviceValues> vals;
                        if (SUCCEEDED(props->GetValues(batch[i], keys.Get(), &vals)) && vals) {
                            GUID content_type{};
                            GUID func_cat{};
                            (void)vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &content_type);
                            (void)vals->GetGuidValue(WPD_FUNCTIONAL_OBJECT_CATEGORY, &func_cat);
                            if (::IsEqualGUID(content_type, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT) &&
                                ::IsEqualGUID(func_cat, WPD_FUNCTIONAL_CATEGORY_STORAGE)) {
                                result = PortableDeviceProbeResult::HasSubfolders;
                                stop = true;
                            }
                        }
                    }
                }
                if (batch[i] != nullptr) {
                    ::CoTaskMemFree(batch[i]);
                    batch[i] = nullptr;
                }
            }
            if (stop) {
                break;
            }
        }
        return result;
    }

    std::wstring target_obj_id;
    if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), target_obj_id)) {
        return PortableDeviceProbeResult::NoSubfolders;
    }

    if (alive && !alive->load(std::memory_order_acquire)) {
        return PortableDeviceProbeResult::Cancelled;
    }
    if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
        return PortableDeviceProbeResult::Indeterminate;
    }

    ComPtr<IEnumPortableDeviceObjectIDs> enumerator;
    if (FAILED(content->EnumObjects(0, target_obj_id.c_str(), nullptr, &enumerator)) ||
        !enumerator) {
        return PortableDeviceProbeResult::Indeterminate;
    }

    ComPtr<IPortableDeviceKeyCollection> keys;
    if (FAILED(::CoCreateInstance(
            CLSID_PortableDeviceKeyCollection,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&keys))) ||
        !keys) {
        return PortableDeviceProbeResult::Indeterminate;
    }
    (void)keys->Add(WPD_OBJECT_CONTENT_TYPE);
    if (!show_hidden) {
        (void)keys->Add(WPD_OBJECT_ISHIDDEN);
    }

    std::array<PWSTR, 32> batch{};
    DWORD fetched = 0;
    size_t inspected = 0;
    PortableDeviceProbeResult result = PortableDeviceProbeResult::NoSubfolders;

    while (SUCCEEDED(enumerator->Next(static_cast<DWORD>(batch.size()), batch.data(), &fetched)) &&
           fetched > 0) {
        bool stop = false;
        for (DWORD i = 0; i < fetched; ++i) {
            if (!stop) {
                if (alive && !alive->load(std::memory_order_acquire)) {
                    result = PortableDeviceProbeResult::Cancelled;
                    stop = true;
                } else if (session->foreground_waiters.load(std::memory_order_acquire) > 0 ||
                           (time_budget_ms > 0 &&
                            (::GetTickCount64() - start_tick) >= time_budget_ms)) {
                    result = PortableDeviceProbeResult::Indeterminate;
                    stop = true;
                } else if (batch[i] != nullptr) {
                    ComPtr<IPortableDeviceValues> vals;
                    if (SUCCEEDED(props->GetValues(batch[i], keys.Get(), &vals)) && vals) {
                        GUID content_type{};
                        (void)vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &content_type);
                        if (::IsEqualGUID(content_type, WPD_CONTENT_TYPE_FOLDER)) {
                            const bool hidden =
                                !show_hidden && ReadWpdBoolProp(vals.Get(), WPD_OBJECT_ISHIDDEN, false);
                            if (!hidden) {
                                result = PortableDeviceProbeResult::HasSubfolders;
                                stop = true;
                            }
                        }
                    }
                    if (!stop && max_entries > 0 && ++inspected >= max_entries) {
                        result = PortableDeviceProbeResult::Indeterminate;
                        stop = true;
                    }
                }
            }
            if (batch[i] != nullptr) {
                ::CoTaskMemFree(batch[i]);
                batch[i] = nullptr;
            }
        }
        if (stop) {
            break;
        }
    }

    return result;
}

// ============================================================================
// File Transfer & Management
// ============================================================================

bool PortableDeviceManager::DownloadFileToLocal(
    std::wstring_view wpd_file_path,
    const std::wstring& local_dest_path,
    PortableDeviceError* out_error) {
    if (out_error) *out_error = PortableDeviceError::None;
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(wpd_file_path, parsed) || parsed.is_device_root || parsed.is_storage_root) {
        if (out_error) *out_error = PortableDeviceError::PathNotFound;
        return false;
    }
    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        if (out_error) *out_error = PortableDeviceError::DeviceNotFound;
        return false;
    }
    ScopedMtaComInit com_guard;
    ScopedForegroundPriority fg_guard(*session);
    std::lock_guard<std::mutex> io_lk(session->io_mutex);

    auto try_download = [&](DWORD& out_win32_err) -> bool {
        out_win32_err = ERROR_SUCCESS;
        IPortableDevice* dev = session->EnsureOpenLocked();
        if (!dev) {
            if (out_error) *out_error = PortableDeviceError::DeviceNotFound;
            return false;
        }
        ComPtr<IPortableDeviceContent> content;
        ComPtr<IPortableDeviceProperties> props;
        if (FAILED(dev->Content(&content)) || !content ||
            FAILED(content->Properties(&props)) || !props) {
            if (out_error) *out_error = PortableDeviceError::IoError;
            return false;
        }
        std::wstring obj_id;
        if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), obj_id)) {
            if (out_error) *out_error = PortableDeviceError::PathNotFound;
            return false;
        }
        if (!DownloadObjectIdToLocalFile(content.Get(), obj_id, local_dest_path, &out_win32_err)) {
            if (out_error) *out_error = PortableDeviceError::IoError;
            return false;
        }
        return true;
    };

    DWORD win32_err = ERROR_SUCCESS;
    if (try_download(win32_err)) {
        return true;
    }
    if (win32_err == ERROR_SHARING_VIOLATION || win32_err == ERROR_ACCESS_DENIED) {
        return false;
    }
    session->CloseLocked();
    if (out_error) *out_error = PortableDeviceError::None;
    return try_download(win32_err);
}

std::wstring PortableDeviceManager::ExtractVirtualFileToTemp(std::wstring_view wpd_file_path) {
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(wpd_file_path, parsed) || parsed.segments.size() < 2) {
        return {};
    }
    wchar_t temp_dir[MAX_PATH + 1]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    const std::wstring canonical = CanonicalizePath(wpd_file_path);
    wchar_t hash_buf[24]{};
    std::swprintf(hash_buf, std::size(hash_buf), L"%016llx",
                  static_cast<unsigned long long>(HashNormalizedPathFnv1a64(canonical)));
    const std::filesystem::path dir =
        std::filesystem::path(temp_dir) / L"LiteShell" / L"wpd_open" / hash_buf;
    const std::wstring safe_name = SanitizeWin32LocalFileName(parsed.segments.back());
    const std::filesystem::path dest = dir / safe_name;

    if (DownloadFileToLocal(canonical, dest.wstring())) {
        return dest.wstring();
    }

    // If the deterministic temp file is already open and locked by a viewer, reuse it if non-empty
    // or extract to a fresh stamped sibling folder so double-clicking still opens cleanly.
    std::error_code ec;
    if (std::filesystem::is_regular_file(dest, ec) && std::filesystem::file_size(dest, ec) > 0 && !ec) {
        return dest.wstring();
    }
    const auto stamp = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path fallback_dest =
        dir / (std::wstring(L"v_") + std::to_wstring(stamp)) / safe_name;
    if (DownloadFileToLocal(canonical, fallback_dest.wstring())) {
        return fallback_dest.wstring();
    }
    return {};
}

std::vector<std::wstring> PortableDeviceManager::ExtractVirtualPathsToTempStage(
    const std::vector<std::wstring>& wpd_paths) {
    std::vector<std::wstring> staged_paths;
    if (wpd_paths.empty()) {
        return staged_paths;
    }
    wchar_t temp_dir[MAX_PATH + 1]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (len == 0 || len >= MAX_PATH) {
        return staged_paths;
    }
    const auto stamp = static_cast<unsigned long long>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    wchar_t stage_name[48]{};
    std::swprintf(stage_name, std::size(stage_name), L"stage_%llu", stamp);
    const std::filesystem::path stage_root =
        std::filesystem::path(temp_dir) / L"LiteShell" / L"wpd_stage" / stage_name;

    std::error_code ec;
    std::filesystem::create_directories(stage_root, ec);

    ScopedMtaComInit com_guard;

    for (const auto& raw_path : wpd_paths) {
        PortableDeviceParsedPath parsed{};
        if (!TryParsePath(raw_path, parsed) || parsed.is_device_root) {
            continue;
        }
        auto session = AcquireSessionForToken(parsed.device_token);
        if (!session) {
            continue;
        }
        ScopedForegroundPriority fg_guard(*session);
        std::lock_guard<std::mutex> io_lk(session->io_mutex);

        auto try_stage_one = [&]() -> bool {
            IPortableDevice* dev = session->EnsureOpenLocked();
            if (!dev) {
                return false;
            }
            ComPtr<IPortableDeviceContent> content;
            ComPtr<IPortableDeviceProperties> props;
            if (FAILED(dev->Content(&content)) || !content ||
                FAILED(content->Properties(&props)) || !props) {
                return false;
            }
            std::wstring obj_id;
            if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), obj_id)) {
                return false;
            }

            // Check whether this object is a folder/storage or a file.
            bool is_dir = parsed.is_storage_root;
            if (!is_dir) {
                ComPtr<IPortableDeviceKeyCollection> keys;
                if (SUCCEEDED(::CoCreateInstance(
                        CLSID_PortableDeviceKeyCollection,
                        nullptr,
                        CLSCTX_INPROC_SERVER,
                        IID_PPV_ARGS(&keys))) &&
                    keys) {
                    (void)keys->Add(WPD_OBJECT_CONTENT_TYPE);
                    ComPtr<IPortableDeviceValues> vals;
                    if (SUCCEEDED(props->GetValues(obj_id.c_str(), keys.Get(), &vals)) && vals) {
                        GUID ct{};
                        if (SUCCEEDED(vals->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &ct))) {
                            is_dir = (::IsEqualGUID(ct, WPD_CONTENT_TYPE_FOLDER) != FALSE ||
                                      ::IsEqualGUID(ct, WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT) != FALSE);
                        }
                    }
                }
            }

            const std::filesystem::path dest_item =
                stage_root / SanitizeWin32LocalFileName(parsed.segments.back());
            if (DownloadSubtreeRecursiveLocked(
                    *session,
                    parsed.device_token,
                    parsed.segments,
                    obj_id,
                    is_dir,
                    content.Get(),
                    props.Get(),
                    dest_item)) {
                staged_paths.push_back(dest_item.wstring());
                return true;
            }
            return false;
        };

        if (!try_stage_one()) {
            session->CloseLocked();
            (void)try_stage_one();
        }
    }
    if (staged_paths.empty()) {
        std::filesystem::remove_all(stage_root, ec);
    }
    return staged_paths;
}

PortableDeviceOpResult PortableDeviceManager::UploadLocalPathsToDirectory(
    const std::vector<std::wstring>& local_paths,
    std::wstring_view wpd_dest_dir_path) {
    PortableDeviceOpResult res{};
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(wpd_dest_dir_path, parsed) || parsed.is_device_root) {
        res.error = PortableDeviceError::ReadOnly;
        return res;
    }
    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        res.error = PortableDeviceError::DeviceNotFound;
        return res;
    }

    ScopedMtaComInit com_guard;
    ScopedForegroundPriority fg_guard(*session);
    std::lock_guard<std::mutex> io_lk(session->io_mutex);

    ComPtr<IPortableDeviceContent> content;
    ComPtr<IPortableDeviceProperties> props;
    std::wstring parent_obj_id;
    bool is_ro = false;
    auto resolve_dest = [&]() -> bool {
        content.Reset();
        props.Reset();
        parent_obj_id.clear();
        is_ro = false;
        IPortableDevice* dev = session->EnsureOpenLocked();
        if (!dev) {
            res.error = PortableDeviceError::DeviceNotFound;
            return false;
        }
        if (FAILED(dev->Content(&content)) || !content ||
            FAILED(content->Properties(&props)) || !props) {
            res.error = PortableDeviceError::IoError;
            return false;
        }
        if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), parent_obj_id, &is_ro)) {
            res.error = PortableDeviceError::PathNotFound;
            return false;
        }
        return true;
    };
    if (!resolve_dest()) {
        session->CloseLocked();
        res.error = PortableDeviceError::None;
        if (!resolve_dest()) {
            return res;
        }
    }
    if (is_ro) {
        res.error = PortableDeviceError::ReadOnly;
        return res;
    }

    for (const auto& lp : local_paths) {
        if (lp.empty() || IsPortableDevicePath(lp)) {
            continue;
        }
        UploadLocalPathRecursive(
            *session,
            parsed.device_token,
            parsed.segments,
            parent_obj_id,
            content.Get(),
            props.Get(),
            std::filesystem::path(lp),
            res.items_processed,
            res.items_failed);
    }

    res.succeeded = (res.items_processed > 0);
    if (!res.succeeded) {
        res.error = PortableDeviceError::IoError;
    }
    return res;
}

PortableDeviceOpResult PortableDeviceManager::CreateFolder(
    std::wstring_view wpd_parent_dir,
    std::wstring_view folder_name) {
    PortableDeviceOpResult res{};
    const std::wstring clean_name = SanitizeSegmentName(folder_name);
    PortableDeviceParsedPath parsed{};
    if (clean_name.empty() || !TryParsePath(wpd_parent_dir, parsed) || parsed.is_device_root) {
        res.error = PortableDeviceError::ReadOnly;
        return res;
    }
    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        res.error = PortableDeviceError::DeviceNotFound;
        return res;
    }

    ScopedMtaComInit com_guard;
    ScopedForegroundPriority fg_guard(*session);
    std::lock_guard<std::mutex> io_lk(session->io_mutex);

    auto try_create = [&]() -> bool {
        res = {};
        IPortableDevice* dev = session->EnsureOpenLocked();
        if (!dev) {
            res.error = PortableDeviceError::DeviceNotFound;
            return false;
        }
        ComPtr<IPortableDeviceContent> content;
        ComPtr<IPortableDeviceProperties> props;
        if (FAILED(dev->Content(&content)) || !content ||
            FAILED(content->Properties(&props)) || !props) {
            res.error = PortableDeviceError::IoError;
            return false;
        }
        std::wstring parent_obj_id;
        bool is_ro = false;
        if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), parent_obj_id, &is_ro)) {
            res.error = PortableDeviceError::PathNotFound;
            return false;
        }
        if (is_ro) {
            res.error = PortableDeviceError::ReadOnly;
            return false;
        }

        // Disambiguate if a sibling with the same name already exists.
        std::vector<PortableDeviceItem> existing;
        (void)EnumerateChildrenLocked(
            *session, parsed.device_token, parsed.segments, parent_obj_id, content.Get(), props.Get(), is_ro, existing);
        std::unordered_set<std::wstring> existing_lower;
        for (const auto& item : existing) {
            existing_lower.insert(ToLowerW(item.name));
        }
        std::wstring final_name = clean_name;
        for (int suffix = 2; existing_lower.contains(ToLowerW(final_name)) && suffix < 1000; ++suffix) {
            final_name = clean_name + L" (" + std::to_wstring(suffix) + L")";
        }

        std::wstring new_obj_id;
        if (!CreateWpdFolderUnderParent(content.Get(), parent_obj_id, final_name, new_obj_id)) {
            res.error = PortableDeviceError::IoError;
            return false;
        }

        const std::wstring parent_key = JoinRelativeKey(parsed.segments, parsed.segments.size());
        std::wstring new_key = parent_key;
        if (!new_key.empty()) new_key.push_back(L'\\');
        new_key.append(final_name);
        if (!new_obj_id.empty()) {
            session->rel_path_to_id[new_key] = new_obj_id;
        }

        res.succeeded = true;
        res.items_processed = 1;
        res.created_or_renamed_path = BuildFullWpdPath(parsed.device_token, parsed.segments, final_name);
        return true;
    };

    if (!try_create() && res.error != PortableDeviceError::ReadOnly) {
        session->CloseLocked();
        (void)try_create();
    }
    return res;
}

PortableDeviceOpResult PortableDeviceManager::RenameObject(
    std::wstring_view wpd_item_path,
    std::wstring_view new_name) {
    PortableDeviceOpResult res{};
    const std::wstring clean_name = SanitizeSegmentName(new_name);
    PortableDeviceParsedPath parsed{};
    if (clean_name.empty() || !TryParsePath(wpd_item_path, parsed) || parsed.segments.size() < 2) {
        res.error = PortableDeviceError::ReadOnly;
        return res;
    }
    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        res.error = PortableDeviceError::DeviceNotFound;
        return res;
    }

    ScopedMtaComInit com_guard;
    ScopedForegroundPriority fg_guard(*session);
    std::lock_guard<std::mutex> io_lk(session->io_mutex);

    auto try_rename = [&]() -> bool {
        res = {};
        IPortableDevice* dev = session->EnsureOpenLocked();
        if (!dev) {
            res.error = PortableDeviceError::DeviceNotFound;
            return false;
        }
        ComPtr<IPortableDeviceContent> content;
        ComPtr<IPortableDeviceProperties> props;
        if (FAILED(dev->Content(&content)) || !content ||
            FAILED(content->Properties(&props)) || !props) {
            res.error = PortableDeviceError::IoError;
            return false;
        }
        std::wstring obj_id;
        bool is_ro = false;
        if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), obj_id, &is_ro)) {
            res.error = PortableDeviceError::PathNotFound;
            return false;
        }
        if (is_ro) {
            res.error = PortableDeviceError::ReadOnly;
            return false;
        }

        auto try_set_prop = [&](const PROPERTYKEY& key) -> bool {
            ComPtr<IPortableDeviceValues> vals;
            if (FAILED(::CoCreateInstance(
                    CLSID_PortableDeviceValues,
                    nullptr,
                    CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(&vals))) ||
                !vals) {
                return false;
            }
            (void)vals->SetStringValue(key, clean_name.c_str());
            ComPtr<IPortableDeviceValues> results;
            const HRESULT hr = props->SetValues(obj_id.c_str(), vals.Get(), &results);
            if (FAILED(hr)) {
                return false;
            }
            if (results) {
                HRESULT prop_hr = S_OK;
                if (SUCCEEDED(results->GetErrorValue(key, &prop_hr)) && FAILED(prop_hr)) {
                    return false;
                }
            }
            return true;
        };

        bool renamed = try_set_prop(WPD_OBJECT_ORIGINAL_FILE_NAME);
        if (!renamed) {
            renamed = try_set_prop(WPD_OBJECT_NAME);
        }
        if (!renamed) {
            res.error = PortableDeviceError::IoError;
            return false;
        }

        // Update cached relative path keys.
        const std::wstring old_key = JoinRelativeKey(parsed.segments, parsed.segments.size());
        std::vector<std::wstring> parent_segs(parsed.segments.begin(), parsed.segments.end() - 1);
        const std::wstring parent_key = JoinRelativeKey(parent_segs, parent_segs.size());
        std::wstring new_key = parent_key;
        if (!new_key.empty()) new_key.push_back(L'\\');
        new_key.append(clean_name);

        const std::wstring old_prefix = old_key + L"\\";
        for (auto it = session->rel_path_to_id.begin(); it != session->rel_path_to_id.end(); ) {
            if (it->first == old_key || it->first.starts_with(old_prefix)) {
                it = session->rel_path_to_id.erase(it);
            } else {
                ++it;
            }
        }
        session->rel_path_to_id[new_key] = obj_id;

        res.succeeded = true;
        res.items_processed = 1;
        res.created_or_renamed_path = BuildFullWpdPath(parsed.device_token, parent_segs, clean_name);
        return true;
    };

    if (!try_rename() && res.error != PortableDeviceError::ReadOnly) {
        session->CloseLocked();
        (void)try_rename();
    }
    return res;
}

PortableDeviceOpResult PortableDeviceManager::DeleteObjects(
    const std::vector<std::wstring>& wpd_item_paths) {
    PortableDeviceOpResult res{};
    if (wpd_item_paths.empty()) {
        return res;
    }

    // Group target paths by device_token so each device receives one batched Delete call.
    std::unordered_map<std::wstring, std::vector<PortableDeviceParsedPath>> by_device;
    for (const auto& p : wpd_item_paths) {
        PortableDeviceParsedPath parsed{};
        if (TryParsePath(p, parsed) && parsed.segments.size() >= 2) {
            by_device[parsed.device_token].push_back(std::move(parsed));
        }
    }

    ScopedMtaComInit com_guard;

    for (const auto& [token, parsed_list] : by_device) {
        auto session = AcquireSessionForToken(token);
        if (!session) {
            res.items_failed += static_cast<uint32_t>(parsed_list.size());
            continue;
        }
        ScopedForegroundPriority fg_guard(*session);
        std::lock_guard<std::mutex> io_lk(session->io_mutex);

        ComPtr<IPortableDeviceContent> content;
        ComPtr<IPortableDeviceProperties> props;
        auto open_content = [&]() -> bool {
            content.Reset();
            props.Reset();
            IPortableDevice* dev = session->EnsureOpenLocked();
            if (!dev) {
                return false;
            }
            return SUCCEEDED(dev->Content(&content)) && content &&
                   SUCCEEDED(content->Properties(&props)) && props;
        };
        if (!open_content()) {
            session->CloseLocked();
            if (!open_content()) {
                res.items_failed += static_cast<uint32_t>(parsed_list.size());
                continue;
            }
        }

        ComPtr<IPortableDevicePropVariantCollection> ids_to_delete;
        if (FAILED(::CoCreateInstance(
                CLSID_PortableDevicePropVariantCollection,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&ids_to_delete))) ||
            !ids_to_delete) {
            res.items_failed += static_cast<uint32_t>(parsed_list.size());
            continue;
        }

        std::vector<std::wstring> deleted_keys;
        for (const auto& parsed : parsed_list) {
            std::wstring obj_id;
            bool is_ro = false;
            if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), obj_id, &is_ro) ||
                is_ro) {
                ++res.items_failed;
                continue;
            }
            PROPVARIANT pv;
            ::PropVariantInit(&pv);
            pv.vt = VT_LPWSTR;
            const size_t bytes = (obj_id.size() + 1) * sizeof(wchar_t);
            pv.pwszVal = static_cast<LPWSTR>(::CoTaskMemAlloc(bytes));
            if (pv.pwszVal != nullptr) {
                std::memcpy(pv.pwszVal, obj_id.c_str(), bytes);
                (void)ids_to_delete->Add(&pv);
                deleted_keys.push_back(JoinRelativeKey(parsed.segments, parsed.segments.size()));
            }
            ::PropVariantClear(&pv);
        }

        DWORD del_count = 0;
        (void)ids_to_delete->GetCount(&del_count);
        if (del_count == 0) {
            continue;
        }

        auto evict_key = [&](const std::wstring& key) {
            const std::wstring prefix = key + L"\\";
            for (auto it = session->rel_path_to_id.begin(); it != session->rel_path_to_id.end(); ) {
                if (it->first == key || it->first.starts_with(prefix)) {
                    it = session->rel_path_to_id.erase(it);
                } else {
                    ++it;
                }
            }
        };

        ComPtr<IPortableDevicePropVariantCollection> results;
        const HRESULT hr = content->Delete(
            PORTABLE_DEVICE_DELETE_WITH_RECURSION,
            ids_to_delete.Get(),
            &results);
        if (hr == S_OK) {
            res.items_processed += del_count;
            for (const auto& key : deleted_keys) {
                evict_key(key);
            }
        } else if (hr == S_FALSE && results) {
            // S_FALSE indicates one or more objects failed to delete; inspect per-item HRESULTs.
            DWORD result_count = 0;
            (void)results->GetCount(&result_count);
            for (DWORD i = 0; i < del_count; ++i) {
                bool item_ok = false;
                if (i < result_count) {
                    PROPVARIANT pv;
                    ::PropVariantInit(&pv);
                    if (SUCCEEDED(results->GetAt(i, &pv))) {
                        if (pv.vt == VT_ERROR) {
                            item_ok = SUCCEEDED(pv.scode);
                        } else if (pv.vt == VT_I4) {
                            item_ok = SUCCEEDED(static_cast<HRESULT>(pv.lVal));
                        } else if (pv.vt == VT_EMPTY) {
                            item_ok = true;
                        }
                    }
                    ::PropVariantClear(&pv);
                }
                if (item_ok) {
                    ++res.items_processed;
                    if (i < deleted_keys.size()) {
                        evict_key(deleted_keys[i]);
                    }
                } else {
                    ++res.items_failed;
                }
            }
        } else {
            res.items_failed += del_count;
        }
    }

    res.succeeded = (res.items_processed > 0);
    if (!res.succeeded) {
        res.error = PortableDeviceError::IoError;
    }
    return res;
}

bool PortableDeviceManager::ExtractObjectThumbnailBytes(
    std::wstring_view wpd_file_path,
    std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    PortableDeviceParsedPath parsed{};
    if (!TryParsePath(wpd_file_path, parsed) || parsed.segments.size() < 2) {
        return false;
    }
    auto session = AcquireSessionForToken(parsed.device_token);
    if (!session) {
        return false;
    }
    if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
        return false;
    }
    ScopedMtaComInit com_guard;
    std::lock_guard<std::mutex> io_lk(session->io_mutex);
    if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
        return false;
    }

    IPortableDevice* dev = session->EnsureOpenLocked();
    if (!dev) {
        return false;
    }
    ComPtr<IPortableDeviceContent> content;
    ComPtr<IPortableDeviceProperties> props;
    if (FAILED(dev->Content(&content)) || !content ||
        FAILED(content->Properties(&props)) || !props) {
        return false;
    }
    std::wstring obj_id;
    if (!ResolveObjectIdLocked(*session, parsed, content.Get(), props.Get(), obj_id)) {
        return false;
    }
    ComPtr<IPortableDeviceResources> resources;
    if (FAILED(content->Transfer(&resources)) || !resources) {
        return false;
    }

    DWORD optimal_buf = 0;
    ComPtr<IStream> thumb_stream;
    if (FAILED(resources->GetStream(
            obj_id.c_str(),
            WPD_RESOURCE_THUMBNAIL,
            STGM_READ,
            &optimal_buf,
            &thumb_stream)) ||
        !thumb_stream) {
        return false;
    }

    // Cap thumbnail payload at 2 MB to avoid pathological devices returning full images as thumbnail.
    constexpr size_t kMaxThumbBytes = 2u * 1024u * 1024u;
    const size_t chunk_size = (optimal_buf == 0)
        ? 32768u
        : (std::min)(static_cast<size_t>(optimal_buf), static_cast<size_t>(65536u));
    std::vector<uint8_t> buf(chunk_size);
    for (;;) {
        if (session->foreground_waiters.load(std::memory_order_acquire) > 0) {
            out_bytes.clear();
            return false;
        }
        ULONG bytes_read = 0;
        const HRESULT hr = thumb_stream->Read(buf.data(), static_cast<ULONG>(buf.size()), &bytes_read);
        if (FAILED(hr)) {
            out_bytes.clear();
            return false;
        }
        if (bytes_read == 0) {
            break;
        }
        if (out_bytes.size() + bytes_read > kMaxThumbBytes) {
            out_bytes.clear();
            return false;
        }
        out_bytes.insert(out_bytes.end(), buf.data(), buf.data() + bytes_read);
    }
    return !out_bytes.empty();
}

} // namespace liteshell::shell_view
