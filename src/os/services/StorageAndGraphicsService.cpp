#include "os/pch.h"
#include "os/services/StorageAndGraphicsService.h"
#include "os/system/DriveStorageUtils.h"
#include "os/system/ProcessLauncher.h"

#include <propsys.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winioctl.h>
#include <algorithm>
#include <cwctype>

namespace liteshell::os {

namespace {

// ============================================================================
// RAII & Registry Helpers
// ============================================================================

struct ScopedHKey {
    HKEY h = nullptr;
    ScopedHKey() = default;
    explicit ScopedHKey(HKEY key) : h(key) {}
    ~ScopedHKey() noexcept {
        if (h != nullptr) {
            ::RegCloseKey(h);
        }
    }
    ScopedHKey(const ScopedHKey&) = delete;
    ScopedHKey& operator=(const ScopedHKey&) = delete;
};

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) : h(handle) {}
    ~ScopedHandle() noexcept {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            ::CloseHandle(h);
        }
    }
    [[nodiscard]] bool IsValid() const noexcept {
        return h != INVALID_HANDLE_VALUE && h != nullptr;
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
};

struct ScopedComApartment {
    HRESULT hr = E_FAIL;
    bool initialized = false;
    explicit ScopedComApartment(DWORD flags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept {
        hr = ::CoInitializeEx(nullptr, flags);
        initialized = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComApartment() noexcept {
        if (initialized) {
            ::CoUninitialize();
        }
    }
    ScopedComApartment(const ScopedComApartment&) = delete;
    ScopedComApartment& operator=(const ScopedComApartment&) = delete;
};

[[nodiscard]] std::optional<DWORD> ReadRegDword(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    REGSAM extra_flags = 0) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | extra_flags, &hkey) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    ScopedHKey guard(hkey);
    DWORD type = 0;
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (::RegQueryValueExW(
            hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) != ERROR_SUCCESS ||
        type != REG_DWORD) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] std::optional<std::wstring> ReadRegString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    REGSAM extra_flags = 0) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | extra_flags, &hkey) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    ScopedHKey guard(hkey);
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || cb == 0) {
        return std::nullopt;
    }
    std::wstring buf(cb / sizeof(wchar_t), L'\0');
    if (::RegQueryValueExW(
            hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] LONG WriteRegDword(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD value,
    REGSAM extra_flags = 0) {
    HKEY hkey = nullptr;
    const LONG open_rc = ::RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | extra_flags, nullptr, &hkey, nullptr);
    if (open_rc != ERROR_SUCCESS) {
        return open_rc;
    }
    ScopedHKey guard(hkey);
    return ::RegSetValueExW(
        hkey, value_name, 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value));
}

[[nodiscard]] LONG WriteRegString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    const std::wstring& value,
    REGSAM extra_flags = 0) {
    HKEY hkey = nullptr;
    const LONG open_rc = ::RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | extra_flags, nullptr, &hkey, nullptr);
    if (open_rc != ERROR_SUCCESS) {
        return open_rc;
    }
    ScopedHKey guard(hkey);
    const DWORD cb = static_cast<DWORD>((value.size() + 1u) * sizeof(wchar_t));
    return ::RegSetValueExW(
        hkey, value_name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()), cb);
}

[[nodiscard]] std::wstring ResolveSystem32Path(const wchar_t* relative_name) {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring path(sys_dir, n);
        if (!path.empty() && path.back() != L'\\') {
            path.push_back(L'\\');
        }
        path += relative_name;
        return path;
    }
    return std::wstring(relative_name);
}

[[nodiscard]] std::wstring GetEnvString(const wchar_t* name) {
    DWORD needed = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0 || needed > 32768) {
        return {};
    }
    std::wstring val(needed, L'\0');
    const DWORD written = ::GetEnvironmentVariableW(name, val.data(), needed);
    if (written == 0 || written >= needed) {
        return {};
    }
    val.resize(written);
    return val;
}

[[nodiscard]] bool RunElevatedAndWait(
    const std::wstring& file,
    const std::wstring& params,
    DWORD timeout_ms,
    bool& out_user_cancelled,
    DWORD* out_exit_code = nullptr) {
    out_user_cancelled = false;
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = file.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (::ShellExecuteExW(&sei) == FALSE || sei.hProcess == nullptr) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_CANCELLED) {
            out_user_cancelled = true;
        }
        return false;
    }
    const DWORD wait_rc = ::WaitForSingleObject(sei.hProcess, timeout_ms);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    }
    ::CloseHandle(sei.hProcess);
    if (out_exit_code != nullptr) {
        *out_exit_code = exit_code;
    }
    return wait_rc == WAIT_OBJECT_0 && exit_code == 0;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool StartsWithIgnoreCaseAscii(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCaseAscii(s.substr(0, prefix.size()), prefix);
}

// ============================================================================
// Binary-Compatible D3DKMT Structs (Matches Windows 11 SDK 10.0.26100.0)
// ============================================================================

using D3dkmtHandle = UINT32;
constexpr UINT32 kKmtQaiTypeWddm27Caps = 70u;

struct D3dkmtAdapterInfoLocal {
    D3dkmtHandle hAdapter;
    LUID AdapterLuid;
    ULONG NumOfSources;
    BOOL bPrecisePresentRegionsPreferred;
};

struct D3dkmtEnumAdapters2Local {
    ULONG NumAdapters;
    D3dkmtAdapterInfoLocal* pAdapters;
};

struct D3dkmtQueryAdapterInfoLocal {
    D3dkmtHandle hAdapter;
    UINT32 Type;
    VOID* pPrivateDriverData;
    UINT32 PrivateDriverDataSize;
};

struct D3dkmtCloseAdapterLocal {
    D3dkmtHandle hAdapter;
};

struct D3dkmtWddm27CapsLocal {
    UINT32 Value; // Bit 0: HwSchSupported, Bit 1: HwSchEnabled, Bit 2: HwSchEnabledByDefault
};

using FnD3dkmtEnumAdapters2 = LONG(NTAPI*)(D3dkmtEnumAdapters2Local*);
using FnD3dkmtQueryAdapterInfo = LONG(NTAPI*)(const D3dkmtQueryAdapterInfoLocal*);
using FnD3dkmtCloseAdapter = LONG(NTAPI*)(const D3dkmtCloseAdapterLocal*);

struct HagsProbeResult {
    bool supported{false};
    bool runtime_enabled{false};
    bool default_enabled{false};
};

[[nodiscard]] HagsProbeResult ProbeD3dkmtHagsCaps() noexcept {
    HagsProbeResult res{};
    HMODULE gdi32 = ::GetModuleHandleW(L"gdi32.dll");
    if (gdi32 == nullptr) {
        return res;
    }
    const auto fn_enum = reinterpret_cast<FnD3dkmtEnumAdapters2>(
        ::GetProcAddress(gdi32, "D3DKMTEnumAdapters2"));
    const auto fn_query = reinterpret_cast<FnD3dkmtQueryAdapterInfo>(
        ::GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo"));
    const auto fn_close = reinterpret_cast<FnD3dkmtCloseAdapter>(
        ::GetProcAddress(gdi32, "D3DKMTCloseAdapter"));
    if (!fn_enum || !fn_query || !fn_close) {
        return res;
    }

    D3dkmtEnumAdapters2Local enum_info{};
    enum_info.NumAdapters = 0;
    enum_info.pAdapters = nullptr;
    if (fn_enum(&enum_info) < 0 || enum_info.NumAdapters == 0 || enum_info.NumAdapters > 64) {
        return res;
    }

    std::vector<D3dkmtAdapterInfoLocal> adapters(enum_info.NumAdapters);
    enum_info.pAdapters = adapters.data();
    if (fn_enum(&enum_info) < 0) {
        return res;
    }

    const size_t count = (std::min)(static_cast<size_t>(enum_info.NumAdapters), adapters.size());
    for (size_t i = 0; i < count; ++i) {
        const D3dkmtHandle h = adapters[i].hAdapter;
        if (h == 0) {
            continue;
        }
        D3dkmtWddm27CapsLocal caps{};
        D3dkmtQueryAdapterInfoLocal q{};
        q.hAdapter = h;
        q.Type = kKmtQaiTypeWddm27Caps;
        q.pPrivateDriverData = &caps;
        q.PrivateDriverDataSize = sizeof(caps);
        if (fn_query(&q) >= 0) {
            if ((caps.Value & 0x1u) != 0u) {
                res.supported = true;
                if ((caps.Value & 0x2u) != 0u) {
                    res.runtime_enabled = true;
                }
                if ((caps.Value & 0x4u) != 0u) {
                    res.default_enabled = true;
                }
            }
        }
        D3dkmtCloseAdapterLocal close_arg{h};
        (void)fn_close(&close_arg);
    }
    return res;
}

constexpr wchar_t kGraphicsDriversKey[] = L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers";
constexpr wchar_t kGameBarKey[] = L"Software\\Microsoft\\GameBar";
constexpr wchar_t kDirectXPrefsKey[] = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
constexpr wchar_t kDirectXGlobalSettingsVal[] = L"DirectXUserGlobalSettings";
constexpr wchar_t kStoragePolicyKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\StorageSense\\Parameters\\StoragePolicy";

[[nodiscard]] std::optional<std::wstring> FindSemicolonKvValue(
    std::wstring_view raw,
    std::wstring_view key) {
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t semi = raw.find(L';', pos);
        const std::wstring_view token =
            (semi == std::wstring_view::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
        if (const size_t eq = token.find(L'='); eq != std::wstring_view::npos) {
            if (EqualsIgnoreCaseAscii(token.substr(0, eq), key)) {
                return std::wstring(token.substr(eq + 1));
            }
        }
        if (semi == std::wstring_view::npos) {
            break;
        }
        pos = semi + 1;
    }
    return std::nullopt;
}

[[nodiscard]] std::wstring UpsertSemicolonKvValue(
    std::wstring_view raw,
    std::wstring_view key,
    std::wstring_view new_value) {
    std::wstring out;
    out.reserve(raw.size() + key.size() + new_value.size() + 4);
    bool replaced = false;

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t semi = raw.find(L';', pos);
        const std::wstring_view token =
            (semi == std::wstring_view::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos);
        if (!token.empty()) {
            const size_t eq = token.find(L'=');
            if (eq != std::wstring_view::npos && EqualsIgnoreCaseAscii(token.substr(0, eq), key)) {
                if (!replaced) {
                    out.append(key);
                    out.push_back(L'=');
                    out.append(new_value);
                    out.push_back(L';');
                    replaced = true;
                }
            } else {
                out.append(token);
                out.push_back(L';');
            }
        }
        if (semi == std::wstring_view::npos) {
            break;
        }
        pos = semi + 1;
    }
    if (!replaced) {
        out.append(key);
        out.push_back(L'=');
        out.append(new_value);
        out.push_back(L';');
    }
    return out;
}

// ============================================================================
// Storage Media & BitLocker / Device Encryption Probing
// ============================================================================

[[nodiscard]] StorageMediaType ProbeVolumeMediaType(
    wchar_t drive_letter,
    uint32_t bus_type) noexcept {
    // NVMe bus (BusTypeNvme == 17) is always solid-state.
    if (bus_type == 17u) {
        return StorageMediaType::Ssd;
    }
    wchar_t vol_path[8] = {L'\\', L'\\', L'.', L'\\', drive_letter, L':', L'\0'};
    ScopedHandle h(::CreateFileW(
        vol_path,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr));
    if (!h.IsValid()) {
        return StorageMediaType::Unknown;
    }

    STORAGE_PROPERTY_QUERY query{};
    query.PropertyId = StorageDeviceSeekPenaltyProperty;
    query.QueryType = PropertyStandardQuery;
    DEVICE_SEEK_PENALTY_DESCRIPTOR desc{};
    DWORD returned = 0;
    if (::DeviceIoControl(
            h.h,
            IOCTL_STORAGE_QUERY_PROPERTY,
            &query,
            sizeof(query),
            &desc,
            sizeof(desc),
            &returned,
            nullptr) != FALSE &&
        returned >= sizeof(DEVICE_SEEK_PENALTY_DESCRIPTOR)) {
        return desc.IncursSeekPenalty ? StorageMediaType::Hdd : StorageMediaType::Ssd;
    }
    return StorageMediaType::Unknown;
}

[[nodiscard]] VolumeEncryptionStatus ProbeVolumeEncryptionStatus(
    const std::wstring& root_path,
    const PROPERTYKEY& bitlocker_pkey,
    bool has_pkey) noexcept {
    if (!has_pkey) {
        return VolumeEncryptionStatus::Off;
    }
    Microsoft::WRL::ComPtr<IPropertyStore> store;
    const HRESULT hr = ::SHGetPropertyStoreFromParsingName(
        root_path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store));
    if (FAILED(hr) || !store) {
        return VolumeEncryptionStatus::Off;
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    VolumeEncryptionStatus status = VolumeEncryptionStatus::Off;
    if (SUCCEEDED(store->GetValue(bitlocker_pkey, &pv))) {
        int32_t raw_val = 0;
        if (pv.vt == VT_I4) {
            raw_val = pv.lVal;
        } else if (pv.vt == VT_UI4) {
            raw_val = static_cast<int32_t>(pv.ulVal);
        }
        if (raw_val >= 0 && raw_val <= 6) {
            status = static_cast<VolumeEncryptionStatus>(raw_val);
        }
    }
    (void)::PropVariantClear(&pv);
    return status;
}

// ============================================================================
// Safe Directory Scan & Cleanup Helpers (Strictly Skips Reparse Points)
// ============================================================================

struct DirAccum {
    uint64_t bytes{0};
    uint64_t files{0};
};

void AccumulateDirectoryTree(
    const std::wstring& dir_path,
    DirAccum& acc,
    const std::atomic<bool>* cancel_flag,
    const wchar_t* prefix_filter = nullptr,
    const wchar_t* suffix_filter = nullptr,
    bool recurse = true,
    const std::wstring* skip_subdir_name = nullptr) {
    if (dir_path.empty()) {
        return;
    }
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        return;
    }
    std::wstring search = dir_path;
    if (search.back() != L'\\') {
        search.push_back(L'\\');
    }
    search.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = ::FindFirstFileExW(
        search.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            break;
        }
        const std::wstring_view name(fd.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }
        // Never traverse symlinks / junctions / mount points.
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (!recurse) {
                continue;
            }
            if (skip_subdir_name && !skip_subdir_name->empty() &&
                EqualsIgnoreCaseAscii(name, *skip_subdir_name)) {
                continue;
            }
            std::wstring sub = dir_path;
            if (sub.back() != L'\\') {
                sub.push_back(L'\\');
            }
            sub.append(name);
            AccumulateDirectoryTree(sub, acc, cancel_flag, nullptr, nullptr, true, nullptr);
        } else {
            if (prefix_filter && *prefix_filter != L'\0' &&
                !StartsWithIgnoreCaseAscii(name, prefix_filter)) {
                continue;
            }
            if (suffix_filter && *suffix_filter != L'\0') {
                const std::wstring_view sfx(suffix_filter);
                if (name.size() < sfx.size() ||
                    !EqualsIgnoreCaseAscii(name.substr(name.size() - sfx.size()), sfx)) {
                    continue;
                }
            }
            ULARGE_INTEGER sz{};
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            acc.bytes += sz.QuadPart;
            ++acc.files;
        }
    } while (::FindNextFileW(hFind, &fd) != FALSE);

    ::FindClose(hFind);
}

struct CleanAccum {
    uint64_t freed_bytes{0};
    uint64_t skipped_files{0};
};

void CleanDirectoryTree(
    const std::wstring& dir_path,
    CleanAccum& acc,
    const std::atomic<bool>* cancel_flag,
    const wchar_t* prefix_filter = nullptr,
    const wchar_t* suffix_filter = nullptr,
    bool recurse = true,
    bool remove_empty_subdirs = true,
    const std::wstring* skip_subdir_name = nullptr) {
    if (dir_path.empty()) {
        return;
    }
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        return;
    }
    std::wstring search = dir_path;
    if (search.back() != L'\\') {
        search.push_back(L'\\');
    }
    search.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = ::FindFirstFileExW(
        search.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
            break;
        }
        const std::wstring_view name(fd.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            continue;
        }
        std::wstring full = dir_path;
        if (full.back() != L'\\') {
            full.push_back(L'\\');
        }
        full.append(name);

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            if (!recurse) {
                continue;
            }
            if (skip_subdir_name && !skip_subdir_name->empty() &&
                EqualsIgnoreCaseAscii(name, *skip_subdir_name)) {
                continue;
            }
            CleanDirectoryTree(full, acc, cancel_flag, nullptr, nullptr, true, true, nullptr);
            if (remove_empty_subdirs) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
                    (void)::SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                }
                (void)::RemoveDirectoryW(full.c_str());
            }
        } else {
            if (prefix_filter && *prefix_filter != L'\0' &&
                !StartsWithIgnoreCaseAscii(name, prefix_filter)) {
                continue;
            }
            if (suffix_filter && *suffix_filter != L'\0') {
                const std::wstring_view sfx(suffix_filter);
                if (name.size() < sfx.size() ||
                    !EqualsIgnoreCaseAscii(name.substr(name.size() - sfx.size()), sfx)) {
                    continue;
                }
            }
            ULARGE_INTEGER sz{};
            sz.LowPart = fd.nFileSizeLow;
            sz.HighPart = fd.nFileSizeHigh;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
                (void)::SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
            }
            if (::DeleteFileW(full.c_str()) != FALSE) {
                acc.freed_bytes += sz.QuadPart;
            } else {
                ++acc.skipped_files;
            }
        }
    } while (::FindNextFileW(hFind, &fd) != FALSE);

    ::FindClose(hFind);
}

[[nodiscard]] std::wstring GetWindowsDir() {
    wchar_t buf[MAX_PATH]{};
    const UINT n = ::GetWindowsDirectoryW(buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf, n);
    }
    return L"C:\\Windows";
}

[[nodiscard]] std::wstring GetExplorerCacheDir() {
    const std::wstring local = GetEnvString(L"LOCALAPPDATA");
    if (local.empty()) {
        return {};
    }
    return local + L"\\Microsoft\\Windows\\Explorer";
}

[[nodiscard]] std::wstring GetDirectXShaderCacheDir() {
    const std::wstring local = GetEnvString(L"LOCALAPPDATA");
    if (local.empty()) {
        return {};
    }
    return local + L"\\D3DSCache";
}

[[nodiscard]] std::wstring GetWindowsUpdateDownloadDir() {
    return GetWindowsDir() + L"\\SoftwareDistribution\\Download";
}

[[nodiscard]] std::wstring GetDeliveryOptimizationCacheDir() {
    return GetWindowsDir() +
           L"\\ServiceProfiles\\NetworkService\\AppData\\Local\\Microsoft\\Windows\\DeliveryOptimization\\Cache";
}

} // namespace

// ============================================================================
// Graphics & Performance
// ============================================================================

GraphicsSettingsSnapshot QueryGraphicsSettings() {
    GraphicsSettingsSnapshot snap{};

    const HagsProbeResult hags_probe = ProbeD3dkmtHagsCaps();
    snap.hags_supported = hags_probe.supported;
    snap.hags_runtime_enabled = hags_probe.runtime_enabled;

    if (snap.hags_supported) {
        const auto reg_mode = ReadRegDword(
            HKEY_LOCAL_MACHINE, kGraphicsDriversKey, L"HwSchMode", KEY_WOW64_64KEY);
        if (reg_mode.has_value()) {
            snap.hags_enabled = (*reg_mode == 2u);
        } else {
            snap.hags_enabled = hags_probe.runtime_enabled || hags_probe.default_enabled;
        }
        snap.hags_reboot_pending = (snap.hags_enabled != snap.hags_runtime_enabled);
    }

    // Game Mode: Windows 11 defaults to ON when AutoGameModeEnabled is absent.
    const auto gm = ReadRegDword(HKEY_CURRENT_USER, kGameBarKey, L"AutoGameModeEnabled");
    snap.game_mode_enabled = !gm.has_value() || (*gm != 0u);

    // Windowed game optimization: Win11 defaults to ON unless SwapEffectUpgradeEnable=0.
    const auto dx_global = ReadRegString(HKEY_CURRENT_USER, kDirectXPrefsKey, kDirectXGlobalSettingsVal);
    if (dx_global.has_value()) {
        if (const auto v = FindSemicolonKvValue(*dx_global, L"SwapEffectUpgradeEnable"); v.has_value()) {
            snap.windowed_opt_enabled = (*v != L"0");
        }
    }

    return snap;
}

bool SetHagsEnabled(bool enabled, bool& out_user_cancelled) {
    out_user_cancelled = false;
    const DWORD mode_val = enabled ? 2u : 1u;
    const LONG direct_rc = WriteRegDword(
        HKEY_LOCAL_MACHINE, kGraphicsDriversKey, L"HwSchMode", mode_val, KEY_WOW64_64KEY);
    if (direct_rc == ERROR_SUCCESS) {
        return true;
    }
    if (direct_rc != ERROR_ACCESS_DENIED) {
        return false;
    }
    const std::wstring reg_exe = ResolveSystem32Path(L"reg.exe");
    const std::wstring params = std::format(
        L"add \"HKLM\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\" "
        L"/v HwSchMode /t REG_DWORD /d {} /f",
        mode_val);
    return RunElevatedAndWait(reg_exe, params, 30000, out_user_cancelled);
}

bool SetGameModeEnabled(bool enabled) {
    return WriteRegDword(
               HKEY_CURRENT_USER, kGameBarKey, L"AutoGameModeEnabled", enabled ? 1u : 0u) ==
           ERROR_SUCCESS;
}

bool SetWindowedGameOptimizationEnabled(bool enabled) {
    const std::wstring existing =
        ReadRegString(HKEY_CURRENT_USER, kDirectXPrefsKey, kDirectXGlobalSettingsVal)
            .value_or(std::wstring{});
    const std::wstring updated = UpsertSemicolonKvValue(
        existing, L"SwapEffectUpgradeEnable", enabled ? L"1" : L"0");
    return WriteRegString(
               HKEY_CURRENT_USER, kDirectXPrefsKey, kDirectXGlobalSettingsVal, updated) ==
           ERROR_SUCCESS;
}

// ============================================================================
// Storage Volumes & Encryption
// ============================================================================

bool IsBitLockerControlPanelAvailable() {
    const auto edition = ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
        L"EditionID",
        KEY_WOW64_64KEY);
    if (edition.has_value() && StartsWithIgnoreCaseAscii(*edition, L"Core")) {
        return false;
    }
    const std::wstring fvecpl = ResolveSystem32Path(L"fvecpl.dll");
    const DWORD attr = ::GetFileAttributesW(fvecpl.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

StorageOverviewSnapshot QueryStorageOverview() {
    ScopedThreadErrorMode no_err_box;
    ScopedComApartment com;

    StorageOverviewSnapshot snap{};
    snap.bitlocker_cpl_available = IsBitLockerControlPanelAvailable();

    PROPERTYKEY bitlocker_pkey{};
    const bool has_pkey = SUCCEEDED(
        ::PSGetPropertyKeyFromName(L"System.Volume.BitLockerProtection", &bitlocker_pkey));

    const DWORD mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0u) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        std::wstring root;
        root.push_back(letter);
        root += L":\\";

        if (::GetDriveTypeW(root.c_str()) != DRIVE_FIXED) {
            continue;
        }

        const StorageDriveInfo drv = DriveStorageUtils::QueryStorageDriveInfo(letter);
        if (drv.media_kind != DriveMediaKind::FixedLocal) {
            continue;
        }

        ULARGE_INTEGER free_avail{};
        ULARGE_INTEGER total_bytes{};
        ULARGE_INTEGER total_free{};
        if (::GetDiskFreeSpaceExW(
                root.c_str(), &free_avail, &total_bytes, &total_free) == FALSE ||
            total_bytes.QuadPart == 0) {
            continue;
        }

        StorageVolumeInfo vol{};
        vol.drive_letter = letter;
        vol.root_path = root;
        vol.is_system_drive = DriveStorageUtils::IsSystemDriveLetter(letter);
        vol.total_bytes = total_bytes.QuadPart;
        vol.free_bytes = total_free.QuadPart;
        vol.used_bytes = (total_bytes.QuadPart >= total_free.QuadPart)
                             ? (total_bytes.QuadPart - total_free.QuadPart)
                             : 0u;
        vol.used_ratio = static_cast<float>(
            static_cast<double>(vol.used_bytes) / static_cast<double>(vol.total_bytes));

        wchar_t vol_name[MAX_PATH]{};
        wchar_t fs_name[64]{};
        if (::GetVolumeInformationW(
                root.c_str(), vol_name, MAX_PATH, nullptr, nullptr, nullptr, fs_name, 64) != FALSE) {
            vol.label.assign(vol_name);
            vol.file_system.assign(fs_name);
        }

        vol.media_type = ProbeVolumeMediaType(letter, drv.bus_type);
        vol.encryption = ProbeVolumeEncryptionStatus(root, bitlocker_pkey, has_pkey);
        snap.volumes.push_back(std::move(vol));
    }

    // System drive first, then alphabetical order.
    std::sort(
        snap.volumes.begin(),
        snap.volumes.end(),
        [](const StorageVolumeInfo& a, const StorageVolumeInfo& b) {
            if (a.is_system_drive != b.is_system_drive) {
                return a.is_system_drive;
            }
            return a.drive_letter < b.drive_letter;
        });

    return snap;
}

bool DisableVolumeEncryptionElevated(
    wchar_t drive_letter,
    bool& out_user_cancelled,
    std::wstring& out_error) {
    out_user_cancelled = false;
    out_error.clear();

    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        out_error = L"Invalid drive letter";
        return false;
    }

    const std::wstring manage_bde = ResolveSystem32Path(L"manage-bde.exe");
    const std::wstring params = std::format(L"-off {}:", upper);
    DWORD exit_code = 1;
    if (RunElevatedAndWait(manage_bde, params, 60000, out_user_cancelled, &exit_code)) {
        return true;
    }
    if (!out_user_cancelled) {
        out_error = std::format(L"manage-bde failed (exit {})", exit_code);
    }
    return false;
}

// ============================================================================
// Temporary Files Scan & Cleanup
// ============================================================================

TempCleanupScanSnapshot ScanTemporaryFiles(const std::atomic<bool>* cancel_flag) {
    ScopedThreadErrorMode no_err_box;
    TempCleanupScanSnapshot snap{};
    snap.categories.reserve(5);

    auto is_cancelled = [&]() noexcept {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
    };

    // 1. Recycle Bin
    {
        CleanupCategoryEntry e{};
        e.id = CleanupCategoryId::RecycleBin;
        e.default_selected = true;
        SHQUERYRBINFO rb{};
        rb.cbSize = sizeof(rb);
        if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb))) {
            e.bytes = static_cast<uint64_t>((std::max)(0LL, rb.i64Size));
            e.file_count = static_cast<uint64_t>((std::max)(0LL, rb.i64NumItems));
        } else {
            e.scan_succeeded = false;
        }
        snap.total_bytes += e.bytes;
        snap.categories.push_back(e);
    }
    if (is_cancelled()) return snap;

    // 2. User & System Temp Files
    {
        CleanupCategoryEntry e{};
        e.id = CleanupCategoryId::TempFiles;
        e.default_selected = true;
        DirAccum acc{};
        const std::wstring user_temp = GetEnvString(L"TEMP");
        const std::wstring skip_self = L"LiteShell";
        if (!user_temp.empty()) {
            AccumulateDirectoryTree(user_temp, acc, cancel_flag, nullptr, nullptr, true, &skip_self);
        }
        const std::wstring win_temp = GetWindowsDir() + L"\\Temp";
        if (!EqualsIgnoreCaseAscii(user_temp, win_temp)) {
            AccumulateDirectoryTree(win_temp, acc, cancel_flag, nullptr, nullptr, true, nullptr);
        }
        e.bytes = acc.bytes;
        e.file_count = acc.files;
        snap.total_bytes += e.bytes;
        snap.categories.push_back(e);
    }
    if (is_cancelled()) return snap;

    // 3. Thumbnail & Icon Cache
    {
        CleanupCategoryEntry e{};
        e.id = CleanupCategoryId::ThumbnailCache;
        e.default_selected = true;
        DirAccum acc{};
        const std::wstring explorer_dir = GetExplorerCacheDir();
        if (!explorer_dir.empty()) {
            AccumulateDirectoryTree(explorer_dir, acc, cancel_flag, L"thumbcache_", L".db", false);
            AccumulateDirectoryTree(explorer_dir, acc, cancel_flag, L"iconcache_", L".db", false);
        }
        e.bytes = acc.bytes;
        e.file_count = acc.files;
        snap.total_bytes += e.bytes;
        snap.categories.push_back(e);
    }
    if (is_cancelled()) return snap;

    // 4. DirectX Shader Cache
    {
        CleanupCategoryEntry e{};
        e.id = CleanupCategoryId::DirectXShaderCache;
        e.default_selected = true;
        DirAccum acc{};
        const std::wstring d3d_dir = GetDirectXShaderCacheDir();
        if (!d3d_dir.empty()) {
            AccumulateDirectoryTree(d3d_dir, acc, cancel_flag, nullptr, nullptr, true);
        }
        e.bytes = acc.bytes;
        e.file_count = acc.files;
        snap.total_bytes += e.bytes;
        snap.categories.push_back(e);
    }
    if (is_cancelled()) return snap;

    // 5. Windows Update & Delivery Optimization Cache (Elevated cleanup, unchecked by default)
    {
        CleanupCategoryEntry e{};
        e.id = CleanupCategoryId::WindowsUpdateCache;
        e.requires_elevation = true;
        e.default_selected = false;
        DirAccum acc{};
        AccumulateDirectoryTree(GetWindowsUpdateDownloadDir(), acc, cancel_flag, nullptr, nullptr, true);
        AccumulateDirectoryTree(GetDeliveryOptimizationCacheDir(), acc, cancel_flag, nullptr, nullptr, true);
        e.bytes = acc.bytes;
        e.file_count = acc.files;
        snap.total_bytes += e.bytes;
        snap.categories.push_back(e);
    }

    snap.scanned = !is_cancelled();
    return snap;
}

TempCleanupExecResult CleanSelectedTemporaryFiles(
    const std::vector<CleanupCategoryId>& selected_categories,
    const std::atomic<bool>* cancel_flag) {
    ScopedThreadErrorMode no_err_box;
    ScopedComApartment com;

    TempCleanupExecResult res{};
    auto has_cat = [&](CleanupCategoryId id) {
        return std::find(selected_categories.begin(), selected_categories.end(), id) !=
               selected_categories.end();
    };
    auto is_cancelled = [&]() noexcept {
        return cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire);
    };

    if (has_cat(CleanupCategoryId::RecycleBin) && !is_cancelled()) {
        SHQUERYRBINFO before{};
        before.cbSize = sizeof(before);
        uint64_t rb_before = 0;
        if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &before))) {
            rb_before = static_cast<uint64_t>((std::max)(0LL, before.i64Size));
        }
        if (rb_before > 0) {
            const HRESULT hr = ::SHEmptyRecycleBinW(
                nullptr,
                nullptr,
                SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
            if (SUCCEEDED(hr)) {
                res.freed_bytes += rb_before;
            }
        }
    }

    if (has_cat(CleanupCategoryId::TempFiles) && !is_cancelled()) {
        CleanAccum acc{};
        const std::wstring user_temp = GetEnvString(L"TEMP");
        const std::wstring skip_self = L"LiteShell";
        if (!user_temp.empty()) {
            CleanDirectoryTree(user_temp, acc, cancel_flag, nullptr, nullptr, true, true, &skip_self);
        }
        const std::wstring win_temp = GetWindowsDir() + L"\\Temp";
        if (!EqualsIgnoreCaseAscii(user_temp, win_temp)) {
            CleanDirectoryTree(win_temp, acc, cancel_flag, nullptr, nullptr, true, true, nullptr);
        }
        res.freed_bytes += acc.freed_bytes;
        res.skipped_files += acc.skipped_files;
    }

    if (has_cat(CleanupCategoryId::ThumbnailCache) && !is_cancelled()) {
        CleanAccum acc{};
        const std::wstring explorer_dir = GetExplorerCacheDir();
        if (!explorer_dir.empty()) {
            CleanDirectoryTree(explorer_dir, acc, cancel_flag, L"thumbcache_", L".db", false, false);
            CleanDirectoryTree(explorer_dir, acc, cancel_flag, L"iconcache_", L".db", false, false);
        }
        res.freed_bytes += acc.freed_bytes;
        res.skipped_files += acc.skipped_files;
    }

    if (has_cat(CleanupCategoryId::DirectXShaderCache) && !is_cancelled()) {
        CleanAccum acc{};
        const std::wstring d3d_dir = GetDirectXShaderCacheDir();
        if (!d3d_dir.empty()) {
            CleanDirectoryTree(d3d_dir, acc, cancel_flag, nullptr, nullptr, true, true);
        }
        res.freed_bytes += acc.freed_bytes;
        res.skipped_files += acc.skipped_files;
    }

    if (has_cat(CleanupCategoryId::WindowsUpdateCache) && !is_cancelled()) {
        DirAccum before_acc{};
        const std::wstring wu_dir = GetWindowsUpdateDownloadDir();
        const std::wstring do_dir = GetDeliveryOptimizationCacheDir();
        AccumulateDirectoryTree(wu_dir, before_acc, cancel_flag, nullptr, nullptr, true);
        AccumulateDirectoryTree(do_dir, before_acc, cancel_flag, nullptr, nullptr, true);

        const std::wstring ps_exe = ResolveSystem32Path(L"WindowsPowerShell\\v1.0\\powershell.exe");
        const std::wstring script =
            L"$ErrorActionPreference='SilentlyContinue';"
            L"$svcs=@('wuauserv','DoSvc');$was=@{};"
            L"foreach($s in $svcs){$o=Get-Service -Name $s;if($o -and $o.Status -eq 'Running'){$was[$s]=$true;Stop-Service -Name $s -Force}};"
            L"$w=[Environment]::GetEnvironmentVariable('WINDIR');"
            L"$dirs=@((Join-Path $w 'SoftwareDistribution\\Download'),(Join-Path $w 'ServiceProfiles\\NetworkService\\AppData\\Local\\Microsoft\\Windows\\DeliveryOptimization\\Cache'));"
            L"foreach($d in $dirs){if(Test-Path -LiteralPath $d){Get-ChildItem -LiteralPath $d -Force | ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force }}};"
            L"foreach($k in $was.Keys){Start-Service -Name $k}";
        const std::wstring params =
            L"-NoProfile -NonInteractive -WindowStyle Hidden -Command \"" + script + L"\"";

        bool cancelled = false;
        DWORD exit_code = 1;
        const bool ok = RunElevatedAndWait(ps_exe, params, 120000, cancelled, &exit_code);
        if (cancelled) {
            res.user_cancelled = true;
            if (selected_categories.size() == 1) {
                res.succeeded = false;
                return res;
            }
        } else if (ok) {
            DirAccum after_acc{};
            AccumulateDirectoryTree(wu_dir, after_acc, cancel_flag, nullptr, nullptr, true);
            AccumulateDirectoryTree(do_dir, after_acc, cancel_flag, nullptr, nullptr, true);
            if (before_acc.bytes > after_acc.bytes) {
                res.freed_bytes += (before_acc.bytes - after_acc.bytes);
            }
        }
    }

    res.succeeded = !is_cancelled();
    return res;
}

// ============================================================================
// Native Windows Storage Sense Policy (HKCU -> StorageUsage.dll)
// ============================================================================

StorageSenseSettings QueryStorageSenseSettings() {
    StorageSenseSettings s{};
    if (const auto v = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"01"); v.has_value()) {
        s.enabled = (*v != 0u);
    }
    if (const auto v = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"2048"); v.has_value()) {
        const DWORD c = *v;
        s.run_cadence = (c == 1u || c == 7u || c == 30u) ? c : 0u;
    }
    if (const auto v = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"04"); v.has_value()) {
        s.clean_temp_files = (*v != 0u);
    }
    const auto rb_en = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"08");
    const auto rb_days = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"256");
    if (rb_en.has_value()) {
        if (*rb_en == 0u) {
            s.recycle_bin_days = 0u;
        } else {
            const DWORD d = rb_days.value_or(30u);
            s.recycle_bin_days = (d == 1u || d == 14u || d == 30u || d == 60u) ? d : 30u;
        }
    } else if (rb_days.has_value()) {
        const DWORD d = *rb_days;
        s.recycle_bin_days = (d == 0u || d == 1u || d == 14u || d == 30u || d == 60u) ? d : 30u;
    }

    const auto dl_en = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"32");
    const auto dl_days = ReadRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"512");
    if (dl_en.has_value() && *dl_en != 0u) {
        const DWORD d = dl_days.value_or(0u);
        s.downloads_days = (d == 1u || d == 14u || d == 30u || d == 60u) ? d : 0u;
    } else {
        s.downloads_days = 0u;
    }
    return s;
}

bool ApplyStorageSenseSettings(const StorageSenseSettings& settings) {
    bool ok = true;
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"01", settings.enabled ? 1u : 0u) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"2048", settings.run_cadence) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"04", settings.clean_temp_files ? 1u : 0u) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"08", settings.recycle_bin_days > 0u ? 1u : 0u) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"256", settings.recycle_bin_days) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"32", settings.downloads_days > 0u ? 1u : 0u) == ERROR_SUCCESS);
    ok &= (WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"512", settings.downloads_days) == ERROR_SUCCESS);
    (void)WriteRegDword(HKEY_CURRENT_USER, kStoragePolicyKey, L"StoragePoliciesNotified", 1u);
    return ok;
}

// ============================================================================
// Native Storage Tools
// ============================================================================

void LaunchOptimizeDrives() {
    LaunchRequest req{};
    req.target = ResolveSystem32Path(L"dfrgui.exe");
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchDiskCleanup() {
    LaunchRequest req{};
    req.target = ResolveSystem32Path(L"cleanmgr.exe");
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchDiskManagement() {
    LaunchRequest req{};
    req.target = ResolveSystem32Path(L"mmc.exe");
    req.arguments = L"\"" + ResolveSystem32Path(L"diskmgmt.msc") + L"\"";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

void LaunchBitLockerControlPanel() {
    LaunchRequest req{};
    req.target = GetWindowsDir() + L"\\explorer.exe";
    req.arguments = L"shell:::{D9EF8727-CAC2-4e60-809E-86F80A666C91}";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace liteshell::os
