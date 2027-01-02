#include "os/pch.h"
#include "os/system/DriveStorageUtils.h"
#include "os/system/FileSystemUtils.h"
#include "common/I18n.h"

#include <algorithm>
#include <array>
#include <cwctype>
#include <dbt.h>
#include <mutex>
#include <oleauto.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shared_mutex>
#include <unordered_set>
#include <vector>
#include <virtdisk.h>
#include <winioctl.h>
#include <wrl/client.h>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "setupapi.lib")

namespace liteshell::os {

namespace {

struct DriveCacheSlot {
    bool populated = false;
    bool seek_penalty_queried = false;
    UINT drive_type = DRIVE_UNKNOWN;
    DriveMediaKind media_kind = DriveMediaKind::FixedLocal;
    DriveSeekPenalty seek_penalty = DriveSeekPenalty::Unknown;
    bool is_virtual_disk = false;
    bool is_ejectable = false;
    bool is_read_only_volume = false;
    DriveBitLockerStatus bitlocker_status = DriveBitLockerStatus::Unknown;
};

struct GlobalDriveCache {
    std::shared_mutex mutex;
    std::array<DriveCacheSlot, 26> slots{};
};

GlobalDriveCache& GetDriveCache() noexcept {
    static GlobalDriveCache cache;
    return cache;
}

[[nodiscard]] uint64_t GetCurrentUtcFileTime() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

[[nodiscard]] std::wstring QueryDevInstId(DEVINST inst) {
    if (inst == 0) {
        return {};
    }
    wchar_t buf[MAX_DEVICE_ID_LEN + 1]{};
    if (::CM_Get_Device_IDW(inst, buf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
        return std::wstring(buf);
    }
    return {};
}

[[nodiscard]] bool IsVirtualBusType(uint32_t bus_type) noexcept {
    // BusTypeVirtual = 14 (0x0E), BusTypeFileBackedVirtual = 15 (0x0F)
    return bus_type == static_cast<uint32_t>(BusTypeVirtual) ||
           bus_type == static_cast<uint32_t>(BusTypeFileBackedVirtual);
}

[[nodiscard]] bool IsRemovableExternalBusType(uint32_t bus_type) noexcept {
    return bus_type == static_cast<uint32_t>(BusTypeUsb) ||
           bus_type == static_cast<uint32_t>(BusTypeSd) ||
           bus_type == static_cast<uint32_t>(BusTypeMmc) ||
           bus_type == static_cast<uint32_t>(BusType1394);
}

[[nodiscard]] std::wstring ExtractLowerExtension(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos || (slash != std::wstring_view::npos && dot < slash)) {
        return {};
    }
    std::wstring ext(path.substr(dot));
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return ext;
}

// ============================================================================
// Dynamic VirtDisk.dll Loader (x64 / ARM64 safe, zero hard import dependency)
// ============================================================================

constexpr GUID kVirtualStorageTypeVendorMicrosoft = {
    0xEC984AEC, 0xA0F9, 0x47E9, {0x90, 0x1F, 0x71, 0x41, 0x5A, 0x66, 0x34, 0x5B}
};

// Custom exit codes for `LiteShell.Host.exe --vdisk-op` (never collide with standard Win32 errors)
constexpr DWORD kVdiskExitSuccessRw = 0u;
constexpr DWORD kVdiskExitSuccessReadOnly = 0x40000001u;
constexpr DWORD kVdiskExitVolumeInUse = 0x40000002u;

struct VirtDiskApi {
    using FnOpenVirtualDisk = DWORD(WINAPI*)(
        PVIRTUAL_STORAGE_TYPE,
        PCWSTR,
        VIRTUAL_DISK_ACCESS_MASK,
        OPEN_VIRTUAL_DISK_FLAG,
        POPEN_VIRTUAL_DISK_PARAMETERS,
        PHANDLE);
    using FnAttachVirtualDisk = DWORD(WINAPI*)(
        HANDLE,
        PSECURITY_DESCRIPTOR,
        ATTACH_VIRTUAL_DISK_FLAG,
        ULONG,
        PATTACH_VIRTUAL_DISK_PARAMETERS,
        LPOVERLAPPED);
    using FnDetachVirtualDisk = DWORD(WINAPI*)(
        HANDLE,
        DETACH_VIRTUAL_DISK_FLAG,
        ULONG);
    using FnGetVirtualDiskPhysicalPath = DWORD(WINAPI*)(
        HANDLE,
        PULONG,
        PWSTR);
    using FnGetStorageDependencyInformation = DWORD(WINAPI*)(
        HANDLE,
        GET_STORAGE_DEPENDENCY_FLAG,
        ULONG,
        PSTORAGE_DEPENDENCY_INFO,
        PULONG);

    HMODULE module = nullptr;
    FnOpenVirtualDisk open_virtual_disk = nullptr;
    FnAttachVirtualDisk attach_virtual_disk = nullptr;
    FnDetachVirtualDisk detach_virtual_disk = nullptr;
    FnGetVirtualDiskPhysicalPath get_virtual_disk_physical_path = nullptr;
    FnGetStorageDependencyInformation get_storage_dependency_info = nullptr;

    VirtDiskApi() noexcept {
        module = ::LoadLibraryExW(L"virtdisk.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module != nullptr) {
            open_virtual_disk = reinterpret_cast<FnOpenVirtualDisk>(
                ::GetProcAddress(module, "OpenVirtualDisk"));
            attach_virtual_disk = reinterpret_cast<FnAttachVirtualDisk>(
                ::GetProcAddress(module, "AttachVirtualDisk"));
            detach_virtual_disk = reinterpret_cast<FnDetachVirtualDisk>(
                ::GetProcAddress(module, "DetachVirtualDisk"));
            get_virtual_disk_physical_path = reinterpret_cast<FnGetVirtualDiskPhysicalPath>(
                ::GetProcAddress(module, "GetVirtualDiskPhysicalPath"));
            get_storage_dependency_info = reinterpret_cast<FnGetStorageDependencyInformation>(
                ::GetProcAddress(module, "GetStorageDependencyInformation"));
        }
    }
};

const VirtDiskApi& GetVirtDiskApi() noexcept {
    static const VirtDiskApi api;
    return api;
}

[[nodiscard]] bool IsCurrentProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    const BOOL ok = ::GetTokenInformation(
        token, TokenElevation, &elev, sizeof(elev), &ret_len);
    ::CloseHandle(token);
    return (ok != FALSE) && (elev.TokenIsElevated != 0);
}

[[nodiscard]] std::wstring GetCurrentExecutablePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(
            nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return {};
        }
        if (len < path.size()) {
            path.resize(len);
            return path;
        }
        if (path.size() >= 32768) {
            return {};
        }
        path.resize(path.size() * 2);
    }
}

[[nodiscard]] std::wstring QuoteWin32CommandLineArg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 4);
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }
    out.push_back(L'"');
    return out;
}

[[nodiscard]] VIRTUAL_STORAGE_TYPE BuildVirtualStorageTypeForExtension(
    std::wstring_view ext_lower) noexcept {
    VIRTUAL_STORAGE_TYPE st{};
    if (ext_lower == L".iso" || ext_lower == L".img") {
        // Explicit Microsoft vendor GUID is required so virtdisk.dll accepts .img optical images.
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
        st.VendorId = kVirtualStorageTypeVendorMicrosoft;
    } else if (ext_lower == L".vhd") {
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
        st.VendorId = kVirtualStorageTypeVendorMicrosoft;
    } else if (ext_lower == L".vhdx") {
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
        st.VendorId = kVirtualStorageTypeVendorMicrosoft;
    } else {
        st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
        st.VendorId = GUID{};
    }
    return st;
}

// Resolves mapped network drive paths (e.g. Z:\foo.vhdx) to UNC (\\server\share\foo.vhdx)
// before crossing a UAC elevation boundary where mapped drives may not be linked.
[[nodiscard]] std::wstring ResolveMappedDriveToUncIfRemote(const std::wstring& path) {
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
        return path;
    }
    const wchar_t upper = static_cast<wchar_t>(std::towupper(path[0]));
    if (upper < L'A' || upper > L'Z') {
        return path;
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    if (::GetDriveTypeW(root) != DRIVE_REMOTE) {
        return path;
    }

    HMODULE hmpr = ::LoadLibraryExW(L"mpr.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hmpr == nullptr) {
        return path;
    }
    using FnWNetGetConnectionW = DWORD(WINAPI*)(LPCWSTR, LPWSTR, LPDWORD);
    const auto fn = reinterpret_cast<FnWNetGetConnectionW>(
        ::GetProcAddress(hmpr, "WNetGetConnectionW"));
    std::wstring resolved = path;
    if (fn != nullptr) {
        const wchar_t local_name[3]{upper, L':', L'\0'};
        DWORD buf_len = 1024;
        std::wstring remote(buf_len, L'\0');
        DWORD rc = fn(local_name, remote.data(), &buf_len);
        if (rc == ERROR_MORE_DATA && buf_len > remote.size() && buf_len <= 32768) {
            remote.resize(buf_len);
            rc = fn(local_name, remote.data(), &buf_len);
        }
        if (rc == NO_ERROR) {
            remote.resize(std::wcslen(remote.c_str()));
            if (!remote.empty()) {
                if (remote.back() == L'\\') {
                    remote.pop_back();
                }
                resolved = remote + path.substr(2);
            }
        }
    }
    ::FreeLibrary(hmpr);
    return resolved;
}

[[nodiscard]] bool ParsePhysicalDiskPath(
    std::wstring_view phys_path,
    DWORD& out_device_type,
    DWORD& out_device_number) noexcept {
    out_device_type = 0;
    out_device_number = MAXDWORD;
    if (phys_path.empty()) {
        return false;
    }

    auto strip_prefix_icase = [](std::wstring_view src, std::wstring_view prefix) -> std::optional<std::wstring_view> {
        if (src.size() <= prefix.size()) {
            return std::nullopt;
        }
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::towlower(src[i]) != std::towlower(prefix[i])) {
                return std::nullopt;
            }
        }
        return src.substr(prefix.size());
    };

    std::optional<std::wstring_view> num_sv;
    if ((num_sv = strip_prefix_icase(phys_path, L"\\\\.\\CDROM")).has_value()) {
        out_device_type = FILE_DEVICE_CD_ROM;
    } else if ((num_sv = strip_prefix_icase(phys_path, L"\\\\.\\PhysicalDrive")).has_value()) {
        out_device_type = FILE_DEVICE_DISK;
    } else {
        return false;
    }

    DWORD parsed = 0;
    bool has_digit = false;
    for (wchar_t ch : *num_sv) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        has_digit = true;
        parsed = parsed * 10u + static_cast<DWORD>(ch - L'0');
    }
    if (!has_digit) {
        return false;
    }
    out_device_number = parsed;
    return true;
}

[[nodiscard]] bool QueryVolumeDeviceNumber(
    wchar_t drive_letter,
    STORAGE_DEVICE_NUMBER& out_sdn) noexcept {
    out_sdn = {};
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    wchar_t volume_access[16]{};
    std::swprintf(volume_access, std::size(volume_access), L"\\\\.\\%c:", upper);
    HANDLE hvol = ::CreateFileW(
        volume_access,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hvol == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD bytes_returned = 0;
    const BOOL ok = ::DeviceIoControl(
        hvol,
        IOCTL_STORAGE_GET_DEVICE_NUMBER,
        nullptr,
        0,
        &out_sdn,
        sizeof(out_sdn),
        &bytes_returned,
        nullptr);
    ::CloseHandle(hvol);
    const bool is_block_device =
        (out_sdn.DeviceType == FILE_DEVICE_DISK || out_sdn.DeviceType == FILE_DEVICE_CD_ROM);
    return (ok != FALSE) && is_block_device && (out_sdn.DeviceNumber != MAXDWORD);
}

[[nodiscard]] std::vector<wchar_t> FindDriveLettersForDevice(
    DWORD device_type,
    DWORD device_number) {
    std::vector<wchar_t> letters;
    if (device_number == MAXDWORD) {
        return letters;
    }
    ScopedThreadErrorMode err_guard{};
    const DWORD mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        const wchar_t root[4]{letter, L':', L'\\', L'\0'};
        const UINT dt = ::GetDriveTypeW(root);
        if (dt == DRIVE_REMOTE || dt == DRIVE_RAMDISK || dt == DRIVE_UNKNOWN || dt == DRIVE_NO_ROOT_DIR) {
            continue;
        }
        STORAGE_DEVICE_NUMBER sdn{};
        if (QueryVolumeDeviceNumber(letter, sdn) &&
            sdn.DeviceType == device_type &&
            sdn.DeviceNumber == device_number) {
            letters.push_back(letter);
        }
    }
    return letters;
}

[[nodiscard]] std::vector<wchar_t> WaitForDriveLettersForDevice(
    DWORD device_type,
    DWORD device_number,
    DWORD timeout_ms) {
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    std::vector<wchar_t> letters;
    do {
        letters = FindDriveLettersForDevice(device_type, device_number);
        if (!letters.empty()) {
            // Brief settle window so multi-partition VHD/VHDX sibling letters finish appearing.
            if (device_type == FILE_DEVICE_DISK) {
                ::Sleep(120);
                auto settled = FindDriveLettersForDevice(device_type, device_number);
                if (!settled.empty()) {
                    return settled;
                }
            }
            return letters;
        }
        ::Sleep(60);
    } while (::GetTickCount64() < deadline);
    return FindDriveLettersForDevice(device_type, device_number);
}

[[nodiscard]] std::wstring NormalizeVirtualDiskPath(std::wstring_view raw_path) {
    // Preserve \\?\Volume{GUID}\... namespace paths; StripExtendedLengthPrefix would strip \\?\
    // and turn them into bogus relative paths ("Volume{GUID}\...").
    if (raw_path.size() >= 11 &&
        ::_wcsnicmp(raw_path.data(), L"\\\\?\\Volume{", 11) == 0) {
        return std::wstring(raw_path);
    }
    return FileSystemUtils::StripExtendedLengthPrefix(raw_path);
}

[[nodiscard]] std::wstring ToVirtDiskApiPath(const std::wstring& normalized_path) {
    if (normalized_path.empty() || normalized_path.starts_with(L"\\\\?\\")) {
        return normalized_path;
    }
    if (normalized_path.size() >= 248) {
        return FileSystemUtils::ToExtendedLengthPath(normalized_path);
    }
    return normalized_path;
}

class ScopedInFlightMountGuard {
public:
    explicit ScopedInFlightMountGuard(const std::wstring& normalized_path) {
        key_.reserve(normalized_path.size());
        for (wchar_t ch : normalized_path) {
            key_.push_back(ch == L'/' ? L'\\' : static_cast<wchar_t>(std::towlower(ch)));
        }
        std::lock_guard<std::mutex> lock(GetMutex());
        acquired_ = GetActivePaths().insert(key_).second;
    }

    ~ScopedInFlightMountGuard() noexcept {
        if (acquired_) {
            std::lock_guard<std::mutex> lock(GetMutex());
            GetActivePaths().erase(key_);
        }
    }

    ScopedInFlightMountGuard(const ScopedInFlightMountGuard&) = delete;
    ScopedInFlightMountGuard& operator=(const ScopedInFlightMountGuard&) = delete;

    [[nodiscard]] bool Acquired() const noexcept { return acquired_; }

private:
    static std::mutex& GetMutex() noexcept {
        static std::mutex m;
        return m;
    }
    static std::unordered_set<std::wstring>& GetActivePaths() noexcept {
        static std::unordered_set<std::wstring> s;
        return s;
    }

    std::wstring key_;
    bool acquired_ = false;
};

[[nodiscard]] bool IsNetworkRedirectorHostVolume(std::wstring_view host_vol) noexcept {
    while (!host_vol.empty() && host_vol.back() == L'\\') {
        host_vol.remove_suffix(1);
    }
    return (host_vol.size() == 11 && ::_wcsnicmp(host_vol.data(), L"\\Device\\Mup", 11) == 0) ||
           (host_vol.size() == 24 &&
            ::_wcsnicmp(host_vol.data(), L"\\Device\\LanmanRedirector", 24) == 0);
}

[[nodiscard]] std::wstring ConvertMupRelativePathToUnc(std::wstring rel_path) {
    // Strip leading backslashes and any LanmanRedirector session prefix segments
    // (e.g. "\;Z:000000000003e7\server\share\disk.vhdx" or
    //       "\;LanmanRedirector\;Z:000000000003e7\server\share\disk.vhdx").
    while (!rel_path.empty() && rel_path.front() == L'\\') {
        rel_path.erase(rel_path.begin());
    }
    while (!rel_path.empty() && rel_path.front() == L';') {
        const size_t sep = rel_path.find(L'\\');
        if (sep == std::wstring::npos) {
            return {};
        }
        rel_path.erase(0, sep + 1);
        while (!rel_path.empty() && rel_path.front() == L'\\') {
            rel_path.erase(rel_path.begin());
        }
    }
    if (rel_path.empty()) {
        return {};
    }
    return L"\\\\" + rel_path;
}

[[nodiscard]] std::wstring NormalizeHostVolumePrefix(std::wstring host_vol) {
    if (host_vol.empty()) {
        return host_vol;
    }
    // Convert NT device path (\Device\HarddiskVolumeX) to \\?\Volume{...} if returned.
    if (host_vol.size() > 8 && ::_wcsnicmp(host_vol.c_str(), L"\\Device\\", 8) == 0) {
        while (!host_vol.empty() && host_vol.back() == L'\\') {
            host_vol.pop_back();
        }
        wchar_t vol_guid[MAX_PATH]{};
        HANDLE hfind = ::FindFirstVolumeW(vol_guid, static_cast<DWORD>(std::size(vol_guid)));
        if (hfind != INVALID_HANDLE_VALUE) {
            do {
                std::wstring guid_name(vol_guid);
                // Strip leading \\?\ and trailing \ for QueryDosDeviceW
                if (guid_name.size() > 5 && guid_name.starts_with(L"\\\\?\\")) {
                    std::wstring dos_query = guid_name.substr(4);
                    while (!dos_query.empty() && dos_query.back() == L'\\') {
                        dos_query.pop_back();
                    }
                    wchar_t target[MAX_PATH * 2]{};
                    if (::QueryDosDeviceW(
                            dos_query.c_str(),
                            target,
                            static_cast<DWORD>(std::size(target))) != 0) {
                        if (::_wcsicmp(target, host_vol.c_str()) == 0) {
                            host_vol = guid_name;
                            break;
                        }
                    }
                }
            } while (::FindNextVolumeW(hfind, vol_guid, static_cast<DWORD>(std::size(vol_guid))));
            ::FindVolumeClose(hfind);
        }
    }

    // Prefer a standard Win32 drive root (e.g. C:\) when the volume has a mount point,
    // falling back to \\?\Volume{...}\ which virtdisk.dll OpenVirtualDisk also accepts.
    if (host_vol.starts_with(L"\\\\?\\Volume{")) {
        std::wstring vol_with_slash = host_vol;
        if (vol_with_slash.back() != L'\\') {
            vol_with_slash.push_back(L'\\');
        }
        wchar_t mount_paths[512]{};
        DWORD chars_ret = 0;
        if (::GetVolumePathNamesForVolumeNameW(
                vol_with_slash.c_str(),
                mount_paths,
                static_cast<DWORD>(std::size(mount_paths)),
                &chars_ret) != FALSE &&
            mount_paths[0] != L'\0') {
            return std::wstring(mount_paths);
        }
    }
    return host_vol;
}

[[nodiscard]] std::wstring ResolveVirtualDiskBackingImagePath(
    HANDLE hvol_or_disk,
    bool is_disk_handle) {
    const auto& api = GetVirtDiskApi();
    if (api.get_storage_dependency_info == nullptr || hvol_or_disk == INVALID_HANDLE_VALUE) {
        return {};
    }

    const GET_STORAGE_DEPENDENCY_FLAG flags = is_disk_handle
        ? (GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES | GET_STORAGE_DEPENDENCY_FLAG_DISK_HANDLE)
        : GET_STORAGE_DEPENDENCY_FLAG_HOST_VOLUMES;

    ULONG buf_size = 4096;
    std::vector<uint8_t> buffer(buf_size, 0);
    auto* info = reinterpret_cast<PSTORAGE_DEPENDENCY_INFO>(buffer.data());
    info->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;

    DWORD rc = api.get_storage_dependency_info(hvol_or_disk, flags, buf_size, info, &buf_size);
    if (rc == ERROR_INSUFFICIENT_BUFFER && buf_size > buffer.size() && buf_size <= 65536) {
        buffer.assign(buf_size, 0);
        info = reinterpret_cast<PSTORAGE_DEPENDENCY_INFO>(buffer.data());
        info->Version = STORAGE_DEPENDENCY_INFO_VERSION_2;
        rc = api.get_storage_dependency_info(hvol_or_disk, flags, buf_size, info, &buf_size);
    }
    if (rc != ERROR_SUCCESS || info->NumberEntries == 0) {
        return {};
    }

    const auto& entry = info->Version2Entries[0];
    const std::wstring raw_host_vol = (entry.HostVolumeName != nullptr)
        ? std::wstring(entry.HostVolumeName)
        : L"";
    std::wstring rel_path = (entry.DependentVolumeRelativePath != nullptr)
        ? std::wstring(entry.DependentVolumeRelativePath)
        : L"";
    if (rel_path.empty()) {
        return {};
    }

    if (!raw_host_vol.empty() && IsNetworkRedirectorHostVolume(raw_host_vol)) {
        return ConvertMupRelativePathToUnc(std::move(rel_path));
    }

    std::wstring host_vol = !raw_host_vol.empty()
        ? NormalizeHostVolumePrefix(raw_host_vol)
        : L"";

    if (!host_vol.empty()) {
        if (host_vol.back() != L'\\' && !rel_path.empty() && rel_path.front() != L'\\') {
            host_vol.push_back(L'\\');
        } else if (host_vol.back() == L'\\' && !rel_path.empty() && rel_path.front() == L'\\') {
            rel_path.erase(rel_path.begin());
        }
        return host_vol + rel_path;
    }
    return rel_path;
}

[[nodiscard]] bool TryResolveVirtualDiskBackingPathForDrive(
    wchar_t drive_letter,
    DWORD device_number,
    UINT drive_type,
    std::wstring& out_path) {
    out_path.clear();

    wchar_t vol_path[16]{};
    std::swprintf(vol_path, std::size(vol_path), L"\\\\.\\%c:", drive_letter);
    HANDLE hvol = ::CreateFileW(
        vol_path,
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (hvol != INVALID_HANDLE_VALUE) {
        out_path = ResolveVirtualDiskBackingImagePath(hvol, false);
        ::CloseHandle(hvol);
        if (!out_path.empty()) {
            return true;
        }
    }

    if (device_number != MAXDWORD) {
        wchar_t phys_path[64]{};
        if (drive_type == DRIVE_CDROM) {
            std::swprintf(phys_path, std::size(phys_path), L"\\\\.\\CdRom%lu", device_number);
        } else {
            std::swprintf(phys_path, std::size(phys_path), L"\\\\.\\PhysicalDrive%lu", device_number);
        }
        HANDLE hdisk = ::CreateFileW(
            phys_path,
            FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (hdisk != INVALID_HANDLE_VALUE) {
            out_path = ResolveVirtualDiskBackingImagePath(hdisk, true);
            ::CloseHandle(hdisk);
            if (!out_path.empty()) {
                return true;
            }
        }
    }

    return false;
}

[[nodiscard]] std::wstring QueryPhysicalPathFromHandle(HANDLE hvdisk) {
    const auto& api = GetVirtDiskApi();
    if (api.get_virtual_disk_physical_path == nullptr || hvdisk == INVALID_HANDLE_VALUE) {
        return {};
    }
    ULONG bytes = 512 * sizeof(wchar_t);
    std::wstring buf(bytes / sizeof(wchar_t), L'\0');
    DWORD rc = api.get_virtual_disk_physical_path(hvdisk, &bytes, buf.data());
    if (rc == ERROR_INSUFFICIENT_BUFFER && bytes > 0 && bytes <= 16384) {
        buf.assign((bytes / sizeof(wchar_t)) + 1, L'\0');
        rc = api.get_virtual_disk_physical_path(hvdisk, &bytes, buf.data());
    }
    if (rc != ERROR_SUCCESS) {
        return {};
    }
    buf.resize(std::wcslen(buf.c_str()));
    return buf;
}

// Works at Medium IL for both ISO/IMG and VHD/VHDX: checks if image_path is already attached
// and returns its physical device path (\\.\CDROMn or \\.\PhysicalDriveN).
[[nodiscard]] std::wstring TryQueryMountedPhysicalPath(
    const std::wstring& image_path,
    std::wstring_view ext_lower) {
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.get_virtual_disk_physical_path == nullptr) {
        return {};
    }

    const std::wstring api_path = ToVirtDiskApiPath(image_path);
    VIRTUAL_STORAGE_TYPE st = BuildVirtualStorageTypeForExtension(ext_lower);
    OPEN_VIRTUAL_DISK_PARAMETERS op{};
    op.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &st,
        api_path.c_str(),
        VIRTUAL_DISK_ACCESS_GET_INFO,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &op,
        &hvdisk);
    if (rc != ERROR_SUCCESS && st.DeviceId != VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN) {
        VIRTUAL_STORAGE_TYPE fallback_st{};
        fallback_st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
        fallback_st.VendorId = GUID{};
        rc = api.open_virtual_disk(
            &fallback_st,
            api_path.c_str(),
            VIRTUAL_DISK_ACCESS_GET_INFO,
            OPEN_VIRTUAL_DISK_FLAG_NONE,
            &op,
            &hvdisk);
    }
    if (rc != ERROR_SUCCESS || hvdisk == INVALID_HANDLE_VALUE) {
        return {};
    }

    std::wstring phys = QueryPhysicalPathFromHandle(hvdisk);
    ::CloseHandle(hvdisk);
    return phys;
}

[[nodiscard]] DWORD TryDetachVirtualDiskByImagePath(const std::wstring& image_path) noexcept {
    if (image_path.empty()) {
        return ERROR_FILE_NOT_FOUND;
    }
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.detach_virtual_disk == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }

    const std::wstring api_path = ToVirtDiskApiPath(image_path);
    const std::wstring ext = ExtractLowerExtension(image_path);
    VIRTUAL_STORAGE_TYPE storage_type = BuildVirtualStorageTypeForExtension(ext);

    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &storage_type,
        api_path.c_str(),
        VIRTUAL_DISK_ACCESS_DETACH,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hvdisk);
    if (rc != ERROR_SUCCESS && storage_type.DeviceId != VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN) {
        VIRTUAL_STORAGE_TYPE unknown_st{};
        unknown_st.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
        unknown_st.VendorId = GUID{};
        rc = api.open_virtual_disk(
            &unknown_st,
            api_path.c_str(),
            VIRTUAL_DISK_ACCESS_DETACH,
            OPEN_VIRTUAL_DISK_FLAG_NONE,
            &open_params,
            &hvdisk);
    }
    if (rc != ERROR_SUCCESS) {
        rc = api.open_virtual_disk(
            &storage_type,
            api_path.c_str(),
            VIRTUAL_DISK_ACCESS_ALL,
            OPEN_VIRTUAL_DISK_FLAG_NONE,
            &open_params,
            &hvdisk);
    }
    if (rc != ERROR_SUCCESS || hvdisk == INVALID_HANDLE_VALUE) {
        return rc;
    }

    rc = api.detach_virtual_disk(hvdisk, DETACH_VIRTUAL_DISK_FLAG_NONE, 0);
    ::CloseHandle(hvdisk);
    return rc;
}

[[nodiscard]] DWORD AttachIsoImageInProcess(
    const std::wstring& image_path,
    std::wstring& out_phys_path) {
    out_phys_path.clear();
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.attach_virtual_disk == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }

    const std::wstring api_path = ToVirtDiskApiPath(image_path);
    VIRTUAL_STORAGE_TYPE storage_type{};
    storage_type.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_ISO;
    storage_type.VendorId = kVirtualStorageTypeVendorMicrosoft;

    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &storage_type,
        api_path.c_str(),
        VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_GET_INFO,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hvdisk);
    if (rc != ERROR_SUCCESS || hvdisk == INVALID_HANDLE_VALUE) {
        return rc;
    }

    ATTACH_VIRTUAL_DISK_PARAMETERS attach_params{};
    attach_params.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
    rc = api.attach_virtual_disk(
        hvdisk,
        nullptr,
        ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME,
        0,
        &attach_params,
        nullptr);
    if (rc == ERROR_SUCCESS) {
        out_phys_path = QueryPhysicalPathFromHandle(hvdisk);
    }
    ::CloseHandle(hvdisk);
    return rc;
}

[[nodiscard]] DWORD AttachVhdImageInProcess(
    const std::wstring& image_path,
    std::wstring_view ext_lower,
    bool& out_mounted_ro,
    std::wstring& out_phys_path) {
    out_mounted_ro = false;
    out_phys_path.clear();
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.attach_virtual_disk == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }

    const std::wstring api_path = ToVirtDiskApiPath(image_path);
    VIRTUAL_STORAGE_TYPE storage_type = BuildVirtualStorageTypeForExtension(ext_lower);
    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;
    ATTACH_VIRTUAL_DISK_PARAMETERS attach_params{};
    attach_params.Version = ATTACH_VIRTUAL_DISK_VERSION_1;

    // 1. Try standard read-write attach first.
    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &storage_type,
        api_path.c_str(),
        VIRTUAL_DISK_ACCESS_ALL,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hvdisk);
    if (rc == ERROR_SUCCESS && hvdisk != INVALID_HANDLE_VALUE) {
        rc = api.attach_virtual_disk(
            hvdisk,
            nullptr,
            ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME,
            0,
            &attach_params,
            nullptr);
        if (rc == ERROR_SUCCESS) {
            out_phys_path = QueryPhysicalPathFromHandle(hvdisk);
            ::CloseHandle(hvdisk);
            return ERROR_SUCCESS;
        }
        ::CloseHandle(hvdisk);
        hvdisk = INVALID_HANDLE_VALUE;
    }

    // 2. If the backing image is read-only (FILE_ATTRIBUTE_READONLY or read-only media/share),
    //    automatically fall back to read-only attach. Do not retry on ERROR_PRIVILEGE_NOT_HELD.
    if (rc == ERROR_ACCESS_DENIED || rc == ERROR_WRITE_PROTECT) {
        DWORD ro_rc = api.open_virtual_disk(
            &storage_type,
            api_path.c_str(),
            VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_GET_INFO,
            OPEN_VIRTUAL_DISK_FLAG_NONE,
            &open_params,
            &hvdisk);
        if (ro_rc == ERROR_SUCCESS && hvdisk != INVALID_HANDLE_VALUE) {
            ro_rc = api.attach_virtual_disk(
                hvdisk,
                nullptr,
                ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME,
                0,
                &attach_params,
                nullptr);
            if (ro_rc == ERROR_SUCCESS) {
                out_mounted_ro = true;
                out_phys_path = QueryPhysicalPathFromHandle(hvdisk);
                ::CloseHandle(hvdisk);
                return ERROR_SUCCESS;
            }
            ::CloseHandle(hvdisk);
            return ro_rc;
        }
    }

    return rc;
}

[[nodiscard]] bool IsLockOrSharingError(DWORD err) noexcept {
    return err == ERROR_ACCESS_DENIED ||
           err == ERROR_SHARING_VIOLATION ||
           err == ERROR_LOCK_VIOLATION ||
           err == ERROR_BUSY ||
           err == ERROR_DEVICE_IN_USE;
}

// Safely locks & dismounts all sibling volumes of a writable VHD/VHDX before calling
// DetachVirtualDisk so active external writers are never silently surprise-removed.
[[nodiscard]] DWORD SafeDetachVhdInProcess(
    const std::wstring& backing_image_path,
    wchar_t drive_letter) {
    const std::vector<wchar_t> siblings =
        DriveStorageUtils::EnumerateSiblingDriveLettersOnSameDisk(drive_letter);

    struct LockedVol {
        HANDLE handle = INVALID_HANDLE_VALUE;
        bool locked = false;
    };
    std::vector<LockedVol> locked_vols;
    locked_vols.reserve(siblings.size());

    auto cleanup_locks = [&](bool unlock_first) noexcept {
        for (auto& lv : locked_vols) {
            if (lv.handle != INVALID_HANDLE_VALUE) {
                if (unlock_first && lv.locked) {
                    DWORD dummy = 0;
                    (void)::DeviceIoControl(
                        lv.handle, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &dummy, nullptr);
                }
                ::CloseHandle(lv.handle);
                lv.handle = INVALID_HANDLE_VALUE;
            }
        }
        locked_vols.clear();
    };

    for (wchar_t drv : siblings) {
        if (DriveStorageUtils::IsSystemDriveLetter(drv)) {
            cleanup_locks(true);
            return ERROR_ACCESS_DENIED;
        }
        wchar_t vol_access[16]{};
        std::swprintf(vol_access, std::size(vol_access), L"\\\\.\\%c:", drv);
        HANDLE hvol = ::CreateFileW(
            vol_access,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (hvol == INVALID_HANDLE_VALUE) {
            const DWORD open_err = ::GetLastError();
            if (open_err == ERROR_WRITE_PROTECT || open_err == ERROR_ACCESS_DENIED) {
                hvol = ::CreateFileW(
                    vol_access,
                    GENERIC_READ,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
            }
            if (hvol == INVALID_HANDLE_VALUE) {
                const DWORD err2 = ::GetLastError();
                if (IsLockOrSharingError(err2)) {
                    cleanup_locks(true);
                    return kVdiskExitVolumeInUse;
                }
                // Volume may already be offline/raw; skip lock for this letter.
                continue;
            }
        }

        DWORD bytes_ret = 0;
        bool locked = false;
        DWORD lock_err = ERROR_SUCCESS;
        for (int attempt = 0; attempt < 4; ++attempt) {
            if (::DeviceIoControl(
                    hvol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) != FALSE) {
                locked = true;
                break;
            }
            lock_err = ::GetLastError();
            ::Sleep(50);
        }

        if (!locked) {
            ::CloseHandle(hvol);
            if (IsLockOrSharingError(lock_err)) {
                cleanup_locks(true);
                return kVdiskExitVolumeInUse;
            }
            continue;
        }

        locked_vols.push_back(LockedVol{hvol, true});
    }

    // Pass 2: Only dismount once every sibling partition has been locked cleanly.
    for (const auto& lv : locked_vols) {
        DWORD bytes_ret = 0;
        (void)::DeviceIoControl(
            lv.handle, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    }

    const DWORD detach_rc = TryDetachVirtualDiskByImagePath(backing_image_path);
    cleanup_locks(detach_rc != ERROR_SUCCESS);
    return detach_rc;
}

[[nodiscard]] bool RunElevatedSelfVirtualDiskOp(
    const std::wstring& params,
    HWND owner_hwnd,
    DWORD& out_exit_code,
    bool& out_user_cancelled,
    DWORD timeout_ms = 30000) noexcept {
    out_exit_code = ERROR_GEN_FAILURE;
    out_user_cancelled = false;

    const std::wstring exe_path = GetCurrentExecutablePath();
    if (exe_path.empty()) {
        out_exit_code = ERROR_FILE_NOT_FOUND;
        return false;
    }

    const HRESULT co_hr = ::CoInitializeEx(
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = SUCCEEDED(co_hr);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    sei.lpVerb = L"runas";
    sei.lpFile = exe_path.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    const BOOL launched = ::ShellExecuteExW(&sei);
    const DWORD launch_err = launched ? ERROR_SUCCESS : ::GetLastError();

    if (need_uninit) {
        ::CoUninitialize();
    }

    if (launched == FALSE) {
        if (launch_err == ERROR_CANCELLED) {
            out_user_cancelled = true;
        }
        out_exit_code = launch_err;
        return false;
    }

    if (sei.hProcess == nullptr) {
        out_exit_code = ERROR_INVALID_HANDLE;
        return false;
    }

    const DWORD wait_r = ::WaitForSingleObject(sei.hProcess, timeout_ms);
    DWORD exit_code = ERROR_TIMEOUT;
    if (wait_r == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    }
    ::CloseHandle(sei.hProcess);

    out_exit_code = exit_code;
    return (wait_r == WAIT_OBJECT_0);
}

[[nodiscard]] bool WaitUntilDriveLetterRemoved(wchar_t drive_letter, DWORD timeout_ms) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    const DWORD bit = (1u << (upper - L'A'));
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    do {
        if ((::GetLogicalDrives() & bit) == 0) {
            return true;
        }
        ::Sleep(60);
    } while (::GetTickCount64() < deadline);
    return (::GetLogicalDrives() & bit) == 0;
}

[[nodiscard]] DriveEjectResult TryEjectCdRomIoctl(wchar_t drive_letter) noexcept {
    DriveEjectResult res{};
    wchar_t volume_access[16]{};
    std::swprintf(volume_access, std::size(volume_access), L"\\\\.\\%c:", drive_letter);

    HANDLE hvol = ::CreateFileW(
        volume_access,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hvol == INVALID_HANDLE_VALUE) {
        hvol = ::CreateFileW(
            volume_access,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
    }
    if (hvol == INVALID_HANDLE_VALUE) {
        res.last_error = ::GetLastError();
        res.is_in_use_error = IsLockOrSharingError(res.last_error);
        return res;
    }

    DWORD bytes_ret = 0;
    const bool locked = (::DeviceIoControl(
        hvol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) != FALSE);
    DWORD lock_err = locked ? ERROR_SUCCESS : ::GetLastError();
    if (locked) {
        (void)::DeviceIoControl(hvol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    }

    PREVENT_MEDIA_REMOVAL pmr{};
    pmr.PreventMediaRemoval = FALSE;
    (void)::DeviceIoControl(
        hvol, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &bytes_ret, nullptr);

    const BOOL ejected = ::DeviceIoControl(
        hvol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    const DWORD eject_err = ejected ? ERROR_SUCCESS : ::GetLastError();

    if (locked) {
        (void)::DeviceIoControl(hvol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    }
    ::CloseHandle(hvol);

    res.succeeded = (ejected != FALSE);
    res.last_error = eject_err;
    if (!res.succeeded) {
        res.is_in_use_error = (!locked && IsLockOrSharingError(lock_err)) || IsLockOrSharingError(eject_err);
    }
    return res;
}

} // namespace

wchar_t DriveStorageUtils::TryExtractDriveLetter(std::wstring_view path) noexcept {
    if (path.starts_with(L"\\\\?\\UNC\\") || path.starts_with(L"\\\\")) {
        if (!path.starts_with(L"\\\\?\\")) {
            return 0;
        }
        path.remove_prefix(4);
    }
    if (path.size() >= 2 && std::iswalpha(path[0]) != 0 && path[1] == L':') {
        const wchar_t upper = static_cast<wchar_t>(std::towupper(path[0]));
        if (upper >= L'A' && upper <= L'Z') {
            return upper;
        }
    }
    return 0;
}

bool DriveStorageUtils::IsSystemDriveLetter(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetSystemWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const wchar_t sys_letter =
        (len >= 2 && win_dir[1] == L':')
            ? static_cast<wchar_t>(std::towupper(win_dir[0]))
            : L'C';
    return upper == sys_letter;
}

bool DriveStorageUtils::IsDiskImageExtension(std::wstring_view ext_lower) noexcept {
    return ext_lower == L".iso" ||
           ext_lower == L".img" ||
           ext_lower == L".vhd" ||
           ext_lower == L".vhdx";
}

bool DriveStorageUtils::IsVhdImageExtension(std::wstring_view ext_lower) noexcept {
    return ext_lower == L".vhd" || ext_lower == L".vhdx";
}

bool DriveStorageUtils::IsDiskImagePath(std::wstring_view path) noexcept {
    return IsDiskImageExtension(ExtractLowerExtension(path));
}

bool DriveStorageUtils::IsVhdImagePath(std::wstring_view path) noexcept {
    return IsVhdImageExtension(ExtractLowerExtension(path));
}

StorageDriveInfo DriveStorageUtils::QueryStorageDriveInfo(
    wchar_t drive_letter,
    DEVINST* out_devinst,
    bool resolve_backing_image) {
    if (out_devinst != nullptr) {
        *out_devinst = 0;
    }

    StorageDriveInfo info{};
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return info;
    }

    info.drive_letter = upper;
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    info.drive_type = ::GetDriveTypeW(root);
    if (info.drive_type == DRIVE_UNKNOWN || info.drive_type == DRIVE_NO_ROOT_DIR) {
        return info;
    }

    if (info.drive_type == DRIVE_REMOTE) {
        info.media_kind = DriveMediaKind::NetworkRemote;
        return info;
    }
    if (info.drive_type == DRIVE_RAMDISK) {
        info.media_kind = DriveMediaKind::RamDisk;
        info.seek_penalty = DriveSeekPenalty::NoSeekPenalty;
        return info;
    }

    ScopedThreadErrorMode err_guard{};

    const bool is_sys = IsSystemDriveLetter(upper);
    bool is_usb_or_removable_bus = false;
    bool is_subst_drive = false;
    bool has_valid_storage_bus = false;
    bool has_block_device_number = false;
    bool is_fs_only_device = false;
    bool has_valid_disk_extents = false;
    bool has_disk_geometry = false;

    if (!is_sys && (info.drive_type == DRIVE_FIXED || info.drive_type == DRIVE_REMOVABLE)) {
        const wchar_t dos_name[3]{upper, L':', L'\0'};
        wchar_t dos_target[MAX_PATH * 2]{};
        if (::QueryDosDeviceW(dos_name, dos_target, static_cast<DWORD>(std::size(dos_target))) != 0) {
            // `subst` / DefineDosDeviceW directory aliases resolve to `\??\...`
            if (std::wstring_view(dos_target).starts_with(L"\\??\\")) {
                is_subst_drive = true;
            }
        }
    }

    wchar_t volume_access[16]{};
    std::swprintf(volume_access, std::size(volume_access), L"\\\\.\\%c:", upper);

    HANDLE hvol = ::CreateFileW(
        volume_access,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    const DWORD open_vol_err = (hvol == INVALID_HANDLE_VALUE) ? ::GetLastError() : ERROR_SUCCESS;

    STORAGE_DEVICE_NUMBER sdn{};
    BOOL got_sdn = FALSE;
    if (hvol != INVALID_HANDLE_VALUE) {
        STORAGE_PROPERTY_QUERY query{};
        query.PropertyId = StorageDeviceProperty;
        query.QueryType = PropertyStandardQuery;

        uint8_t prop_buf[512]{};
        DWORD bytes_returned = 0;
        if (::DeviceIoControl(
                hvol,
                IOCTL_STORAGE_QUERY_PROPERTY,
                &query,
                sizeof(query),
                prop_buf,
                sizeof(prop_buf),
                &bytes_returned,
                nullptr) &&
            bytes_returned >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            const auto* desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR*>(prop_buf);
            info.bus_type = static_cast<uint32_t>(desc->BusType);
            info.is_removable_media = (desc->RemovableMedia != FALSE);
            if (desc->BusType != BusTypeUnknown) {
                has_valid_storage_bus = true;
            }
            if (IsVirtualBusType(info.bus_type)) {
                info.is_virtual_disk = true;
            }
            if (desc->RemovableMedia || IsRemovableExternalBusType(info.bus_type)) {
                is_usb_or_removable_bus = true;
            }
            if (desc->BusType == BusTypeNvme) {
                info.seek_penalty = DriveSeekPenalty::NoSeekPenalty;
            }
        }

        if (info.seek_penalty == DriveSeekPenalty::Unknown &&
            (info.drive_type == DRIVE_FIXED || info.drive_type == DRIVE_REMOVABLE)) {
            STORAGE_PROPERTY_QUERY seek_query{};
            seek_query.PropertyId = StorageDeviceSeekPenaltyProperty;
            seek_query.QueryType = PropertyStandardQuery;
            DEVICE_SEEK_PENALTY_DESCRIPTOR seek_desc{};
            DWORD seek_bytes = 0;
            if (::DeviceIoControl(
                    hvol,
                    IOCTL_STORAGE_QUERY_PROPERTY,
                    &seek_query,
                    sizeof(seek_query),
                    &seek_desc,
                    sizeof(seek_desc),
                    &seek_bytes,
                    nullptr) &&
                seek_bytes >= sizeof(DEVICE_SEEK_PENALTY_DESCRIPTOR)) {
                info.seek_penalty = seek_desc.IncursSeekPenalty
                    ? DriveSeekPenalty::IncursSeekPenalty
                    : DriveSeekPenalty::NoSeekPenalty;
            }
        }

        got_sdn = ::DeviceIoControl(
            hvol,
            IOCTL_STORAGE_GET_DEVICE_NUMBER,
            nullptr,
            0,
            &sdn,
            sizeof(sdn),
            &bytes_returned,
            nullptr);
        if (got_sdn &&
            (sdn.DeviceType == FILE_DEVICE_DISK || sdn.DeviceType == FILE_DEVICE_CD_ROM) &&
            sdn.DeviceNumber != MAXDWORD) {
            has_block_device_number = true;
        } else if (got_sdn &&
                   (sdn.DeviceType == FILE_DEVICE_DISK_FILE_SYSTEM ||
                    sdn.DeviceType == FILE_DEVICE_NETWORK_FILE_SYSTEM)) {
            is_fs_only_device = true;
        }

        // Only probe disk extents / geometry when the volume lacks a real storage bus,
        // a block device number, and an explicit file-system-only device type (e.g. Dokan/WinFsp/CBFS
        // report FILE_DEVICE_DISK_FILE_SYSTEM; Dokany also implements IOCTL_DISK_GET_DRIVE_GEOMETRY_EX).
        if (!is_sys && !is_subst_drive && !has_valid_storage_bus && !has_block_device_number &&
            !is_fs_only_device &&
            (info.drive_type == DRIVE_FIXED || info.drive_type == DRIVE_REMOVABLE)) {
            alignas(VOLUME_DISK_EXTENTS) uint8_t ext_buf[sizeof(VOLUME_DISK_EXTENTS) + sizeof(DISK_EXTENT) * 4]{};
            DWORD ext_bytes = 0;
            if (::DeviceIoControl(
                    hvol,
                    IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                    nullptr,
                    0,
                    ext_buf,
                    static_cast<DWORD>(sizeof(ext_buf)),
                    &ext_bytes,
                    nullptr) &&
                ext_bytes >= offsetof(VOLUME_DISK_EXTENTS, Extents)) {
                const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(ext_buf);
                const DWORD max_fit = static_cast<DWORD>(
                    (ext_bytes - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT));
                const DWORD count = (std::min)({extents->NumberOfDiskExtents, max_fit, static_cast<DWORD>(4u)});
                for (DWORD ei = 0; ei < count; ++ei) {
                    if (extents->Extents[ei].ExtentLength.QuadPart > 0) {
                        has_valid_disk_extents = true;
                        break;
                    }
                }
            }

            if (!has_valid_disk_extents) {
                DISK_GEOMETRY_EX geom{};
                DWORD geom_bytes = 0;
                if (::DeviceIoControl(
                        hvol,
                        IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                        nullptr,
                        0,
                        &geom,
                        sizeof(geom),
                        &geom_bytes,
                        nullptr) &&
                    geom.DiskSize.QuadPart > 0) {
                    has_disk_geometry = true;
                }
            }
        }

        ::CloseHandle(hvol);
    }

    if (has_block_device_number) {
        info.device_number = sdn.DeviceNumber;
    }

    DWORD fs_flags = 0;
    const bool got_vol_info =
        (info.drive_type != DRIVE_CDROM && !is_subst_drive) &&
        (::GetVolumeInformationW(
             root, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0) != FALSE);
    if (got_vol_info && (fs_flags & FILE_READ_ONLY_VOLUME) != 0) {
        info.is_read_only_volume = true;
    }

    bool is_virtual_fs = false;
    if (!is_sys && (info.drive_type == DRIVE_FIXED || info.drive_type == DRIVE_REMOVABLE)) {
        if (is_subst_drive) {
            is_virtual_fs = true;
        } else if (hvol != INVALID_HANDLE_VALUE) {
            if (!has_valid_storage_bus && !has_block_device_number &&
                (is_fs_only_device || (!has_valid_disk_extents && !has_disk_geometry))) {
                is_virtual_fs = true;
            }
        } else if (got_vol_info && open_vol_err != ERROR_ACCESS_DENIED) {
            // Live mounted volume that exposes no block device path under \\.\X: (e.g. non-volume WinFsp/redirectors).
            is_virtual_fs = true;
        }
    }

    if (info.drive_type == DRIVE_CDROM) {
        info.media_kind = info.is_virtual_disk
            ? DriveMediaKind::OpticalVirtual
            : DriveMediaKind::OpticalPhysical;
        info.seek_penalty = DriveSeekPenalty::IncursSeekPenalty;
        info.is_ejectable = true;
        info.is_read_only_volume = true;
    } else if (is_virtual_fs) {
        info.media_kind = DriveMediaKind::VirtualFileSystem;
        info.is_virtual_filesystem = true;
        info.is_virtual_disk = false;
        info.is_ejectable = false;
    } else if (info.drive_type == DRIVE_REMOVABLE) {
        info.media_kind = DriveMediaKind::RemovableUsb;
        info.is_ejectable = !is_sys;
    } else if (info.is_virtual_disk) {
        info.media_kind = DriveMediaKind::VirtualDisk;
        // Never allow ejecting a Native-VHD-Boot system volume (e.g. C:).
        info.is_ejectable = !is_sys;
    } else if (is_usb_or_removable_bus) {
        info.media_kind = DriveMediaKind::RemovableUsb;
        info.is_ejectable = !is_sys;
    } else {
        info.media_kind = DriveMediaKind::FixedLocal;
        info.is_ejectable = false;
    }

    if (resolve_backing_image && info.is_virtual_disk) {
        (void)TryResolveVirtualDiskBackingPathForDrive(
            upper, info.device_number, info.drive_type, info.backing_image_path);
    }

    if (out_devinst != nullptr && has_block_device_number) {
        const GUID* iface_guid = (sdn.DeviceType == FILE_DEVICE_CD_ROM)
            ? &GUID_DEVINTERFACE_CDROM
            : &GUID_DEVINTERFACE_DISK;
        HDEVINFO dev_info = ::SetupDiGetClassDevsW(
            iface_guid,
            nullptr,
            nullptr,
            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (dev_info != INVALID_HANDLE_VALUE) {
            SP_DEVICE_INTERFACE_DATA if_data{};
            if_data.cbSize = sizeof(if_data);
            for (DWORD member_idx = 0;
                 ::SetupDiEnumDeviceInterfaces(dev_info, nullptr, iface_guid, member_idx, &if_data);
                 ++member_idx) {
                DWORD req_size = 0;
                ::SetupDiGetDeviceInterfaceDetailW(dev_info, &if_data, nullptr, 0, &req_size, nullptr);
                if (req_size == 0 || req_size > 4096) {
                    continue;
                }
                std::vector<uint8_t> detail_buf(req_size, 0);
                auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
                detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

                SP_DEVINFO_DATA dev_data{};
                dev_data.cbSize = sizeof(dev_data);
                if (!::SetupDiGetDeviceInterfaceDetailW(
                        dev_info, &if_data, detail, req_size, nullptr, &dev_data)) {
                    continue;
                }

                HANDLE hdisk = ::CreateFileW(
                    detail->DevicePath,
                    0,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
                if (hdisk != INVALID_HANDLE_VALUE) {
                    STORAGE_DEVICE_NUMBER disk_sdn{};
                    DWORD disk_bytes = 0;
                    const BOOL ok = ::DeviceIoControl(
                        hdisk,
                        IOCTL_STORAGE_GET_DEVICE_NUMBER,
                        nullptr,
                        0,
                        &disk_sdn,
                        sizeof(disk_sdn),
                        &disk_bytes,
                        nullptr);
                    ::CloseHandle(hdisk);
                    if (ok && disk_sdn.DeviceNumber == sdn.DeviceNumber) {
                        *out_devinst = dev_data.DevInst;
                        break;
                    }
                }
            }
            ::SetupDiDestroyDeviceInfoList(dev_info);
        }
    }

    UpdateCachedDriveInfo(
        upper,
        info.drive_type,
        info.media_kind,
        info.is_virtual_disk,
        info.is_ejectable,
        info.is_read_only_volume,
        info.seek_penalty);

    return info;
}

DriveBitLockerStatus DriveStorageUtils::QueryVolumeBitLockerStatus(
    wchar_t drive_letter,
    UINT drive_type) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return DriveBitLockerStatus::Unencrypted;
    }

    const wchar_t root[4] = {upper, L':', L'\\', L'\0'};
    if (drive_type == DRIVE_UNKNOWN) {
        drive_type = ::GetDriveTypeW(root);
    }
    if (drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE) {
        return DriveBitLockerStatus::Unencrypted;
    }
    if (GetDriveMediaKindCached(upper) == DriveMediaKind::VirtualFileSystem) {
        return DriveBitLockerStatus::Unencrypted;
    }

    ScopedThreadErrorMode err_guard{};

    // PKEY_Volume_BitLockerProtection = {2D15A9A1-A556-4189-91AD-027458F11A07}, pid 1717
    // Canonical Windows 11 values (verified via propsys.dll):
    //   1 = On (Unlocked/Protected), 2 = Off, 3 = Encrypting, 4 = Decrypting,
    //   5 = Suspended, 6 = Locked, 7 = Unencryptable, 8 = Waiting for activation.
    static constexpr SHCOLUMNID kPkeyBitLockerProtection = {
        {0x2D15A9A1u, 0xA556u, 0x4189u, {0x91u, 0xADu, 0x02u, 0x74u, 0x58u, 0xF1u, 0x1Au, 0x07u}},
        1717u
    };

    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_uninit = SUCCEEDED(com_hr);

    DriveBitLockerStatus resolved = DriveBitLockerStatus::Unknown;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(::SHParseDisplayName(root, nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
        Microsoft::WRL::ComPtr<IShellFolder2> sf2;
        PCUITEMID_CHILD child_pidl = nullptr;
        if (SUCCEEDED(::SHBindToParent(pidl, IID_PPV_ARGS(&sf2), &child_pidl)) &&
            sf2 && child_pidl != nullptr) {
            VARIANT vt{};
            ::VariantInit(&vt);
            if (SUCCEEDED(sf2->GetDetailsEx(child_pidl, &kPkeyBitLockerProtection, &vt))) {
                int32_t code = -1;
                if (vt.vt == VT_I4) {
                    code = vt.lVal;
                } else if (vt.vt == VT_UI4) {
                    code = static_cast<int32_t>(vt.ulVal);
                } else if (vt.vt == VT_I2) {
                    code = vt.iVal;
                } else if (vt.vt == VT_UI2) {
                    code = vt.uiVal;
                }
                switch (code) {
                    case 1: // BitLocker On (Unlocked)
                    case 3: // Encrypting
                        resolved = DriveBitLockerStatus::Unlocked;
                        break;
                    case 5: // Suspended
                    case 8: // Waiting for activation (common on Win11 Device Encryption)
                        resolved = DriveBitLockerStatus::Suspended;
                        break;
                    case 6: // Locked
                        resolved = DriveBitLockerStatus::Locked;
                        break;
                    case 2: // Off
                    case 4: // Decrypting
                    case 7: // Unencryptable
                        resolved = DriveBitLockerStatus::Unencrypted;
                        break;
                    default:
                        break;
                }
            }
            ::VariantClear(&vt);
        }
        ::CoTaskMemFree(pidl);
    }

    if (com_uninit) {
        ::CoUninitialize();
    }

    if (resolved == DriveBitLockerStatus::Unknown) {
        // Fallback check for locked BitLocker volumes (FVE_E_LOCKED_VOLUME = 0x80310000)
        // in case the Shell property returned 0/empty before MountPoints cache populated.
        DWORD fs_flags = 0;
        if (!::GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0)) {
            if (::GetLastError() == static_cast<DWORD>(0x80310000u)) {
                return DriveBitLockerStatus::Locked;
            }
        }
        return DriveBitLockerStatus::Unencrypted;
    }

    return resolved;
}

void DriveStorageUtils::UpdateCachedBitLockerStatus(
    wchar_t drive_letter,
    DriveBitLockerStatus status) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    auto& cache = GetDriveCache();
    std::unique_lock lock(cache.mutex);
    cache.slots[static_cast<size_t>(upper - L'A')].bitlocker_status = status;
}

DriveBitLockerStatus DriveStorageUtils::GetDriveBitLockerStatusCached(
    wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return DriveBitLockerStatus::Unknown;
    }
    auto& cache = GetDriveCache();
    std::shared_lock lock(cache.mutex);
    return cache.slots[static_cast<size_t>(upper - L'A')].bitlocker_status;
}

void DriveStorageUtils::UpdateCachedDriveInfo(
    wchar_t drive_letter,
    UINT drive_type,
    DriveMediaKind media_kind,
    bool is_virtual_disk,
    bool is_ejectable,
    bool is_read_only_volume,
    DriveSeekPenalty seek_penalty) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    auto& cache = GetDriveCache();
    std::unique_lock lock(cache.mutex);
    auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
    slot.populated = true;
    slot.drive_type = drive_type;
    slot.media_kind = media_kind;
    if (seek_penalty != DriveSeekPenalty::Unknown) {
        slot.seek_penalty = seek_penalty;
        slot.seek_penalty_queried = true;
    }
    slot.is_virtual_disk = is_virtual_disk;
    slot.is_ejectable = is_ejectable;
    slot.is_read_only_volume = is_read_only_volume;
}

void DriveStorageUtils::InvalidateCachedDriveInfo(wchar_t drive_letter) noexcept {
    auto& cache = GetDriveCache();
    std::unique_lock lock(cache.mutex);
    if (drive_letter == 0) {
        for (auto& slot : cache.slots) {
            slot = {};
        }
        return;
    }
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper >= L'A' && upper <= L'Z') {
        cache.slots[static_cast<size_t>(upper - L'A')] = {};
    }
}

bool DriveStorageUtils::IsDriveEjectableCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    {
        auto& cache = GetDriveCache();
        std::shared_lock lock(cache.mutex);
        const auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        if (slot.populated) {
            return slot.is_ejectable;
        }
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_RAMDISK ||
        dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
        return false;
    }
    if (dtype == DRIVE_CDROM) {
        return true;
    }
    if (dtype == DRIVE_REMOVABLE) {
        if (IsSystemDriveLetter(upper)) {
            return false;
        }
        return QueryStorageDriveInfo(upper, nullptr, false).is_ejectable;
    }
    if (dtype == DRIVE_FIXED && IsSystemDriveLetter(upper)) {
        return false;
    }
    // Fast local storage property query (<0.1ms kernel IOCTL) to detect USB SSDs and mounted VHDs.
    return QueryStorageDriveInfo(upper, nullptr, false).is_ejectable;
}

bool DriveStorageUtils::IsDriveVirtualDiskCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    {
        auto& cache = GetDriveCache();
        std::shared_lock lock(cache.mutex);
        const auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        if (slot.populated) {
            return slot.is_virtual_disk;
        }
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_RAMDISK ||
        dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
        return false;
    }
    return QueryStorageDriveInfo(upper, nullptr, false).is_virtual_disk;
}

bool DriveStorageUtils::IsDriveVirtualFileSystemCached(wchar_t drive_letter) noexcept {
    return GetDriveMediaKindCached(drive_letter) == DriveMediaKind::VirtualFileSystem;
}

bool DriveStorageUtils::IsDriveFormattableCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z' || IsSystemDriveLetter(upper)) {
        return false;
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_CDROM || dtype == DRIVE_RAMDISK ||
        dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
        return false;
    }
    const DriveMediaKind media = GetDriveMediaKindCached(upper);
    if (media == DriveMediaKind::VirtualFileSystem ||
        media == DriveMediaKind::OpticalPhysical ||
        media == DriveMediaKind::OpticalVirtual ||
        media == DriveMediaKind::NetworkRemote ||
        media == DriveMediaKind::RamDisk) {
        return false;
    }
    return !IsDriveReadOnlyCached(upper);
}

DriveMediaKind DriveStorageUtils::GetDriveMediaKindCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return DriveMediaKind::FixedLocal;
    }
    {
        auto& cache = GetDriveCache();
        std::shared_lock lock(cache.mutex);
        const auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        if (slot.populated) {
            return slot.media_kind;
        }
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_REMOTE) return DriveMediaKind::NetworkRemote;
    if (dtype == DRIVE_RAMDISK) return DriveMediaKind::RamDisk;
    if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) return DriveMediaKind::FixedLocal;
    if (dtype == DRIVE_FIXED && IsSystemDriveLetter(upper)) return DriveMediaKind::FixedLocal;
    return QueryStorageDriveInfo(upper, nullptr, false).media_kind;
}

DriveSeekPenalty DriveStorageUtils::GetDriveSeekPenaltyCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return DriveSeekPenalty::Unknown;
    }
    {
        auto& cache = GetDriveCache();
        std::shared_lock lock(cache.mutex);
        const auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        if (slot.seek_penalty_queried) {
            return slot.seek_penalty;
        }
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    DriveSeekPenalty resolved = DriveSeekPenalty::Unknown;
    if (dtype == DRIVE_RAMDISK) {
        resolved = DriveSeekPenalty::NoSeekPenalty;
    } else if (dtype == DRIVE_CDROM) {
        resolved = DriveSeekPenalty::IncursSeekPenalty;
    } else if (dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE) {
        resolved = QueryStorageDriveInfo(upper, nullptr, false).seek_penalty;
    }
    {
        auto& cache = GetDriveCache();
        std::unique_lock lock(cache.mutex);
        auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        slot.seek_penalty = resolved;
        slot.seek_penalty_queried = true;
    }
    return resolved;
}

bool DriveStorageUtils::IsDriveReadOnlyCached(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    {
        auto& cache = GetDriveCache();
        std::shared_lock lock(cache.mutex);
        const auto& slot = cache.slots[static_cast<size_t>(upper - L'A')];
        if (slot.populated) {
            return slot.is_read_only_volume;
        }
    }
    const wchar_t root[4]{upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_CDROM) {
        return true;
    }
    if (dtype == DRIVE_REMOTE || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
        return false;
    }
    ScopedThreadErrorMode err_guard{};
    DWORD fs_flags = 0;
    if (::GetVolumeInformationW(
            root, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0) != FALSE) {
        return (fs_flags & FILE_READ_ONLY_VOLUME) != 0;
    }
    return false;
}

bool DriveStorageUtils::IsPathOnReadOnlyVolume(std::wstring_view path) noexcept {
    const wchar_t letter = TryExtractDriveLetter(path);
    if (letter == 0) {
        return false;
    }
    return IsDriveReadOnlyCached(letter);
}

DiskImageMountResult DriveStorageUtils::MountDiskImageSync(
    const std::wstring& image_path,
    HWND owner_hwnd) {
    DiskImageMountResult result{};

    const std::wstring clean = NormalizeVirtualDiskPath(image_path);
    if (clean.empty()) {
        result.last_error = ERROR_INVALID_PARAMETER;
        return result;
    }

    const std::wstring ext = ExtractLowerExtension(clean);
    if (!IsDiskImageExtension(ext)) {
        result.last_error = ERROR_NOT_SUPPORTED;
        return result;
    }

    const std::wstring attr_path = clean.starts_with(L"\\\\?\\")
        ? clean
        : FileSystemUtils::ToExtendedLengthPath(clean);
    const DWORD attrs = ::GetFileAttributesW(attr_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        result.last_error = ::GetLastError();
        return result;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        result.last_error = ERROR_INVALID_PARAMETER;
        return result;
    }

    ScopedInFlightMountGuard in_flight_guard(clean);
    if (!in_flight_guard.Acquired()) {
        result.user_cancelled = true;
        result.last_error = ERROR_BUSY;
        return result;
    }

    // ------------------------------------------------------------------------
    // Step 1: Already-mounted precheck (works at Medium IL for both ISO & VHD/VHDX)
    // Prevents duplicate virtual CD-ROM mounts and avoids unnecessary UAC prompts.
    // ------------------------------------------------------------------------
    {
        const std::wstring existing_phys = TryQueryMountedPhysicalPath(clean, ext);
        if (!existing_phys.empty()) {
            result.succeeded = true;
            result.already_mounted = true;
            result.mounted_read_only = !IsVhdImageExtension(ext);
            result.physical_path = existing_phys;
            DWORD dev_type = 0;
            DWORD dev_num = MAXDWORD;
            if (ParsePhysicalDiskPath(existing_phys, dev_type, dev_num)) {
                result.drive_letters = FindDriveLettersForDevice(dev_type, dev_num);
            }
            result.has_no_drive_letter = result.drive_letters.empty();
            return result;
        }
    }

    // ------------------------------------------------------------------------
    // Step 2: ISO / IMG — Pure in-process Medium-IL virtdisk.dll mount (zero UAC)
    // ------------------------------------------------------------------------
    if (!IsVhdImageExtension(ext)) {
        std::wstring phys_path;
        const DWORD rc = AttachIsoImageInProcess(clean, phys_path);
        if (rc != ERROR_SUCCESS) {
            result.last_error = rc;
            return result;
        }

        result.succeeded = true;
        result.mounted_read_only = true;
        result.physical_path = phys_path;

        DWORD dev_type = 0;
        DWORD dev_num = MAXDWORD;
        if (ParsePhysicalDiskPath(phys_path, dev_type, dev_num)) {
            result.drive_letters = WaitForDriveLettersForDevice(dev_type, dev_num, 3000);
        }
        result.has_no_drive_letter = result.drive_letters.empty();
        for (wchar_t drv : result.drive_letters) {
            InvalidateCachedDriveInfo(drv);
        }
        return result;
    }

    // ------------------------------------------------------------------------
    // Step 3: VHD / VHDX — Direct virtdisk.dll when elevated, or one-shot
    //         `LiteShell.Host.exe --vdisk-op mount` via UAC when at Medium IL
    // ------------------------------------------------------------------------
    std::wstring phys_path;
    bool mounted_ro = false;
    if (IsCurrentProcessElevated()) {
        const DWORD rc = AttachVhdImageInProcess(clean, ext, mounted_ro, phys_path);
        if (rc != ERROR_SUCCESS) {
            result.last_error = rc;
            return result;
        }
    } else {
        const std::wstring elev_target = ResolveMappedDriveToUncIfRemote(clean);
        const std::wstring params = L"--vdisk-op mount " + QuoteWin32CommandLineArg(elev_target);
        DWORD exit_code = ERROR_GEN_FAILURE;
        bool cancelled = false;
        const bool completed = RunElevatedSelfVirtualDiskOp(
            params, owner_hwnd, exit_code, cancelled, 30000);
        if (cancelled) {
            result.user_cancelled = true;
            result.last_error = ERROR_CANCELLED;
            return result;
        }
        if (!completed || (exit_code != kVdiskExitSuccessRw && exit_code != kVdiskExitSuccessReadOnly)) {
            result.last_error = exit_code;
            return result;
        }
        mounted_ro = (exit_code == kVdiskExitSuccessReadOnly);
        phys_path = TryQueryMountedPhysicalPath(clean, ext);
        if (phys_path.empty() && !elev_target.empty() &&
            ::_wcsicmp(elev_target.c_str(), clean.c_str()) != 0) {
            phys_path = TryQueryMountedPhysicalPath(elev_target, ext);
        }
    }

    result.succeeded = true;
    result.mounted_read_only = mounted_ro;
    result.physical_path = phys_path;

    DWORD dev_type = 0;
    DWORD dev_num = MAXDWORD;
    if (ParsePhysicalDiskPath(phys_path, dev_type, dev_num)) {
        result.drive_letters = WaitForDriveLettersForDevice(dev_type, dev_num, 3500);
    }
    result.has_no_drive_letter = result.drive_letters.empty();
    for (wchar_t drv : result.drive_letters) {
        InvalidateCachedDriveInfo(drv);
    }
    return result;
}

std::wstring DriveStorageUtils::FormatDiskImageMountErrorMessage(
    DWORD win32_error,
    bool is_english) {
    switch (win32_error) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            return is_english
                ? L"Cannot mount image: File not found"
                : std::wstring(ZhUi(L"无法装载镜像：找不到该文件"));
        case ERROR_ACCESS_DENIED:
            return is_english
                ? L"Cannot mount image: Access denied"
                : std::wstring(ZhUi(L"无法装载镜像：拒绝访问"));
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
            return is_english
                ? L"Cannot mount image: File is in use by another program"
                : std::wstring(ZhUi(L"无法装载镜像：文件正被其他程序占用"));
        case ERROR_FILE_CORRUPT:
        case ERROR_DISK_CORRUPT:
        case ERROR_INVALID_DATA:
        case ERROR_VHD_FORMAT_UNKNOWN:
        case ERROR_VHD_FORMAT_UNSUPPORTED_VERSION:
        case ERROR_VHD_SPARSE_HEADER_UNSUPPORTED_VERSION:
        case ERROR_VHD_METADATA_READ_FAILURE:
        case ERROR_VHD_INVALID_TYPE:
        case ERROR_VHD_INVALID_STATE:
            return is_english
                ? L"Cannot mount image: The disc image file is corrupted or unsupported"
                : std::wstring(ZhUi(L"无法装载镜像：镜像文件已损坏或格式不受支持"));
        case ERROR_VIRTDISK_PROVIDER_NOT_FOUND:
        case ERROR_VIRTDISK_UNSUPPORTED_DISK_SECTOR_SIZE:
        case ERROR_NOT_SUPPORTED:
            return is_english
                ? L"Cannot mount image: Unsupported disc image format"
                : std::wstring(ZhUi(L"无法装载镜像：不支持该镜像格式"));
        case ERROR_FILE_SYSTEM_LIMITATION:
        case ERROR_VIRTUAL_DISK_LIMITATION:
            return is_english
                ? L"Cannot mount image: Compressed or encrypted NTFS files cannot be mounted directly"
                : std::wstring(ZhUi(L"无法装载镜像：无法直接装载 NTFS 压缩或加密的镜像文件"));
        case ERROR_PRIVILEGE_NOT_HELD:
            return is_english
                ? L"Cannot mount virtual hard disk: Administrator privileges required"
                : std::wstring(ZhUi(L"无法装载虚拟硬盘：需要管理员权限"));
        default: {
            wchar_t code_buf[32]{};
            std::swprintf(code_buf, std::size(code_buf), L"0x%08lX", win32_error);
            return is_english
                ? (std::wstring(L"Unable to mount disc image (") + code_buf + L")")
                : (std::wstring(ZhUi(L"无法装载磁盘镜像 (")) + code_buf + L")");
        }
    }
}

std::vector<wchar_t> DriveStorageUtils::EnumerateSiblingDriveLettersOnSameDisk(
    wchar_t drive_letter) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return {};
    }
    STORAGE_DEVICE_NUMBER sdn{};
    if (!QueryVolumeDeviceNumber(upper, sdn)) {
        return {upper};
    }
    std::vector<wchar_t> letters = FindDriveLettersForDevice(sdn.DeviceType, sdn.DeviceNumber);
    if (std::find(letters.begin(), letters.end(), upper) == letters.end()) {
        letters.push_back(upper);
        std::sort(letters.begin(), letters.end());
    }
    return letters;
}

int DriveStorageUtils::ExecuteElevatedVirtualDiskOpCommand(
    int argc,
    wchar_t** argv) noexcept {
    try {
        if (argc < 4 || argv == nullptr || argv[1] == nullptr ||
            ::_wcsicmp(argv[1], L"--vdisk-op") != 0 || argv[2] == nullptr || argv[3] == nullptr) {
            return static_cast<int>(ERROR_INVALID_PARAMETER);
        }
        if (!IsCurrentProcessElevated()) {
            return static_cast<int>(ERROR_PRIVILEGE_NOT_HELD);
        }

        const std::wstring_view op(argv[2]);
        const std::wstring image_path = NormalizeVirtualDiskPath(argv[3]);
        const std::wstring ext = ExtractLowerExtension(image_path);
        if (image_path.empty() || !IsDiskImageExtension(ext)) {
            return static_cast<int>(ERROR_INVALID_PARAMETER);
        }

        if (::_wcsicmp(argv[2], L"mount") == 0 && argc == 4) {
            if (!IsVhdImageExtension(ext)) {
                std::wstring phys;
                return static_cast<int>(AttachIsoImageInProcess(image_path, phys));
            }
            bool mounted_ro = false;
            std::wstring phys;
            const DWORD rc = AttachVhdImageInProcess(image_path, ext, mounted_ro, phys);
            if (rc == ERROR_SUCCESS) {
                return static_cast<int>(mounted_ro ? kVdiskExitSuccessReadOnly : kVdiskExitSuccessRw);
            }
            return static_cast<int>(rc);
        }

        if (::_wcsicmp(argv[2], L"detach") == 0 && argc == 5 && argv[4] != nullptr && argv[4][0] != L'\0') {
            const wchar_t drv = static_cast<wchar_t>(std::towupper(argv[4][0]));
            if (drv < L'A' || drv > L'Z' || IsSystemDriveLetter(drv)) {
                return static_cast<int>(ERROR_INVALID_PARAMETER);
            }
            return static_cast<int>(SafeDetachVhdInProcess(image_path, drv));
        }

        (void)op;
        return static_cast<int>(ERROR_INVALID_PARAMETER);
    } catch (...) {
        return static_cast<int>(ERROR_GEN_FAILURE);
    }
}

DriveEjectResult DriveStorageUtils::TryEjectOrDetachDrive(
    wchar_t drive_letter,
    HWND owner_hwnd) {
    DriveEjectResult result{};
    result.veto.eject_start_ft = GetCurrentUtcFileTime();

    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        result.last_error = ERROR_INVALID_PARAMETER;
        return result;
    }

    DEVINST devinst = 0;
    const StorageDriveInfo info = QueryStorageDriveInfo(upper, &devinst, true);
    if (info.drive_type == DRIVE_UNKNOWN || info.drive_type == DRIVE_NO_ROOT_DIR) {
        result.succeeded = true;
        return result;
    }

    // ------------------------------------------------------------------------
    // Case 1: Mounted VHD / VHDX Virtual Disk (DRIVE_FIXED + Virtual Bus)
    // Pure Win32 virtdisk.dll + volume lock/dismount (self-elevated via --vdisk-op detach).
    // ------------------------------------------------------------------------
    if (info.is_virtual_disk && info.drive_type != DRIVE_CDROM) {
        if (IsSystemDriveLetter(upper)) {
            result.last_error = ERROR_ACCESS_DENIED;
            return result;
        }
        if (info.backing_image_path.empty()) {
            result.last_error = ERROR_FILE_NOT_FOUND;
            return result;
        }

        const std::vector<wchar_t> siblings = EnumerateSiblingDriveLettersOnSameDisk(upper);
        DWORD detach_rc = ERROR_GEN_FAILURE;

        if (IsCurrentProcessElevated()) {
            detach_rc = SafeDetachVhdInProcess(info.backing_image_path, upper);
        } else {
            const std::wstring elev_target = ResolveMappedDriveToUncIfRemote(info.backing_image_path);
            wchar_t drv_arg[2]{upper, L'\0'};
            const std::wstring params =
                L"--vdisk-op detach " + QuoteWin32CommandLineArg(elev_target) + L" " + drv_arg;
            bool cancelled = false;
            const bool completed = RunElevatedSelfVirtualDiskOp(
                params, owner_hwnd, detach_rc, cancelled, 30000);
            if (cancelled) {
                result.user_cancelled = true;
                result.last_error = ERROR_CANCELLED;
                return result;
            }
            if (!completed) {
                result.last_error = detach_rc;
                return result;
            }
        }

        if (detach_rc == kVdiskExitVolumeInUse) {
            result.last_error = ERROR_DEVICE_IN_USE;
            result.is_in_use_error = true;
            return result;
        }

        if (detach_rc == ERROR_SUCCESS) {
            (void)WaitUntilDriveLetterRemoved(upper, 2000);
            for (wchar_t drv : siblings) {
                InvalidateCachedDriveInfo(drv);
            }
            result.succeeded = true;
            return result;
        }

        result.last_error = detach_rc;
        result.is_in_use_error = IsLockOrSharingError(detach_rc);
        return result;
    }

    // ------------------------------------------------------------------------
    // Case 2: Optical Drives (Mounted Virtual ISO/IMG & Physical CD/DVD/BD-ROM)
    // ------------------------------------------------------------------------
    if (info.drive_type == DRIVE_CDROM) {
        // For mounted virtual ISO/IMG: detach via virtdisk.dll FIRST (works at Medium IL,
        // releases the backing .iso/.img file handle completely and removes the virtual CDROM).
        // Calling IOCTL_STORAGE_EJECT_MEDIA first only ejects media while leaving the ISO attached.
        if (info.is_virtual_disk && !info.backing_image_path.empty()) {
            const DWORD detach_rc = TryDetachVirtualDiskByImagePath(info.backing_image_path);
            if (detach_rc == ERROR_SUCCESS) {
                (void)WaitUntilDriveLetterRemoved(upper, 2000);
                InvalidateCachedDriveInfo(upper);
                result.succeeded = true;
                return result;
            }
            result.last_error = detach_rc;
            result.is_in_use_error = IsLockOrSharingError(detach_rc);
        }

        DriveEjectResult cd_res = TryEjectCdRomIoctl(upper);
        if (cd_res.succeeded) {
            InvalidateCachedDriveInfo(upper);
            return cd_res;
        }
        return (result.last_error != ERROR_SUCCESS) ? result : cd_res;
    }

    // ------------------------------------------------------------------------
    // Case 3: Removable USB / SD / USB-SSD Enclosures (CfgMgr32 + IOCTL Fallback)
    // ------------------------------------------------------------------------
    if (devinst != 0) {
        // Walk up to 3 parent levels to find the removable hub/mass-storage devnode.
        DEVINST target_inst = devinst;
        DEVINST cursor = devinst;
        bool found_removable_ancestor = false;
        for (int depth = 0; depth < 3; ++depth) {
            DEVINST parent_inst = 0;
            if (::CM_Get_Parent(&parent_inst, cursor, 0) != CR_SUCCESS || parent_inst == 0) {
                break;
            }
            if (depth == 0) {
                target_inst = parent_inst;
            }
            ULONG caps = 0;
            ULONG caps_size = sizeof(caps);
            if (::CM_Get_DevNode_Registry_PropertyW(
                    parent_inst, CM_DRP_CAPABILITIES, nullptr, &caps, &caps_size, 0) == CR_SUCCESS &&
                (caps & CM_DEVCAP_REMOVABLE) != 0) {
                target_inst = parent_inst;
                found_removable_ancestor = true;
                break;
            }
            cursor = parent_inst;
        }
        (void)found_removable_ancestor;

        result.veto.target_device_instance_id = QueryDevInstId(target_inst);
        result.veto.disk_device_instance_id = QueryDevInstId(devinst);

        auto record_veto = [&](PNP_VETO_TYPE vt, const wchar_t* vn) {
            if (vt == PNP_VetoTypeUnknown) {
                return;
            }
            result.veto.veto_type = static_cast<uint32_t>(vt);
            if (vn != nullptr && vn[0] != L'\0') {
                result.veto.veto_name = vn;
            }
        };

        for (int attempt = 0; attempt < 3; ++attempt) {
            PNP_VETO_TYPE veto_type = PNP_VetoTypeUnknown;
            wchar_t veto_name[MAX_PATH]{};
            const CONFIGRET cr = ::CM_Request_Device_EjectW(
                target_inst, &veto_type, veto_name, MAX_PATH, 0);
            if (cr == CR_SUCCESS && veto_type == PNP_VetoTypeUnknown) {
                InvalidateCachedDriveInfo(upper);
                result.succeeded = true;
                return result;
            }
            record_veto(veto_type, veto_name);

            if (target_inst != devinst) {
                PNP_VETO_TYPE veto_type_self = PNP_VetoTypeUnknown;
                wchar_t veto_name_self[MAX_PATH]{};
                const CONFIGRET cr_self = ::CM_Request_Device_EjectW(
                    devinst, &veto_type_self, veto_name_self, MAX_PATH, 0);
                if (cr_self == CR_SUCCESS && veto_type_self == PNP_VetoTypeUnknown) {
                    InvalidateCachedDriveInfo(upper);
                    result.succeeded = true;
                    return result;
                }
                record_veto(veto_type_self, veto_name_self);
            }
            ::Sleep(80);
        }
    }

    // Fallback: Volume Lock + Dismount + Storage Eject Media
    wchar_t volume_access[16]{};
    std::swprintf(volume_access, std::size(volume_access), L"\\\\.\\%c:", upper);
    HANDLE hvol = ::CreateFileW(
        volume_access,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hvol == INVALID_HANDLE_VALUE) {
        hvol = ::CreateFileW(
            volume_access,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
    }
    if (hvol == INVALID_HANDLE_VALUE) {
        result.last_error = ::GetLastError();
        result.is_in_use_error = (result.veto.veto_type != 0) || IsLockOrSharingError(result.last_error);
        return result;
    }

    DWORD bytes_ret = 0;
    bool locked = false;
    for (int i = 0; i < 4; ++i) {
        if (::DeviceIoControl(hvol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr)) {
            locked = true;
            break;
        }
        ::Sleep(50);
    }

    if (!locked) {
        result.last_error = ::GetLastError();
        result.is_in_use_error = true;
        ::CloseHandle(hvol);
        return result;
    }

    (void)::DeviceIoControl(hvol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    PREVENT_MEDIA_REMOVAL pmr{};
    pmr.PreventMediaRemoval = FALSE;
    (void)::DeviceIoControl(
        hvol, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof(pmr), nullptr, 0, &bytes_ret, nullptr);
    const BOOL ejected = ::DeviceIoControl(
        hvol, IOCTL_STORAGE_EJECT_MEDIA, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    result.last_error = ejected ? ERROR_SUCCESS : ::GetLastError();
    (void)::DeviceIoControl(hvol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    ::CloseHandle(hvol);

    if (ejected != FALSE) {
        InvalidateCachedDriveInfo(upper);
        result.succeeded = true;
        return result;
    }

    result.is_in_use_error = (result.veto.veto_type != 0) || IsLockOrSharingError(result.last_error);
    return result;
}

bool DriveStorageUtils::TryParseDeviceChangeVolumeBroadcast(
    LPARAM lparam,
    DWORD& out_unit_mask,
    bool& out_is_media_event) noexcept {
    out_unit_mask = 0;
    out_is_media_event = false;
    if (lparam == 0) {
        return false;
    }
    const auto* hdr = reinterpret_cast<const DEV_BROADCAST_HDR*>(lparam);
    if (hdr->dbch_size < sizeof(DEV_BROADCAST_VOLUME) ||
        hdr->dbch_devicetype != DBT_DEVTYP_VOLUME) {
        return false;
    }
    const auto* vol = reinterpret_cast<const DEV_BROADCAST_VOLUME*>(hdr);
    out_unit_mask = vol->dbcv_unitmask;
    out_is_media_event = ((vol->dbcv_flags & DBTF_MEDIA) != 0);
    return true;
}

} // namespace liteshell::os
