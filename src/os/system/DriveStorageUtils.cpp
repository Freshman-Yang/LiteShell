#include "os/pch.h"
#include "os/system/DriveStorageUtils.h"
#include "os/system/FileSystemUtils.h"

#include <array>
#include <cwctype>
#include <dbt.h>
#include <oleauto.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shared_mutex>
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
    UINT drive_type = DRIVE_UNKNOWN;
    DriveMediaKind media_kind = DriveMediaKind::FixedLocal;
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
            get_storage_dependency_info = reinterpret_cast<FnGetStorageDependencyInformation>(
                ::GetProcAddress(module, "GetStorageDependencyInformation"));
        }
    }
};

const VirtDiskApi& GetVirtDiskApi() noexcept {
    static const VirtDiskApi api;
    return api;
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
    std::wstring host_vol = (entry.HostVolumeName != nullptr) ? std::wstring(entry.HostVolumeName) : L"";
    std::wstring rel_path = (entry.DependentVolumeRelativePath != nullptr)
        ? std::wstring(entry.DependentVolumeRelativePath)
        : L"";
    if (rel_path.empty()) {
        return {};
    }

    // Resolve \Device\HarddiskVolumeX or \\?\Volume{...} to a drive root when possible.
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

[[nodiscard]] DWORD TryDetachVirtualDiskByImagePath(const std::wstring& image_path) noexcept {
    if (image_path.empty()) {
        return ERROR_FILE_NOT_FOUND;
    }
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.detach_virtual_disk == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }

    VIRTUAL_STORAGE_TYPE storage_type{};
    storage_type.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
    storage_type.VendorId = GUID{}; // VIRTUAL_STORAGE_TYPE_VENDOR_UNKNOWN (all-zero GUID)

    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &storage_type,
        image_path.c_str(),
        VIRTUAL_DISK_ACCESS_DETACH,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hvdisk);
    if (rc != ERROR_SUCCESS) {
        rc = api.open_virtual_disk(
            &storage_type,
            image_path.c_str(),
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

[[nodiscard]] DWORD TryAttachVirtualDiskFallback(const std::wstring& image_path) noexcept {
    const auto& api = GetVirtDiskApi();
    if (api.open_virtual_disk == nullptr || api.attach_virtual_disk == nullptr) {
        return ERROR_PROC_NOT_FOUND;
    }

    const std::wstring ext = ExtractLowerExtension(image_path);
    const bool is_iso = (ext == L".iso" || ext == L".img");

    VIRTUAL_STORAGE_TYPE storage_type{};
    storage_type.DeviceId = is_iso
        ? VIRTUAL_STORAGE_TYPE_DEVICE_ISO
        : VIRTUAL_STORAGE_TYPE_DEVICE_UNKNOWN;
    storage_type.VendorId = GUID{}; // VIRTUAL_STORAGE_TYPE_VENDOR_UNKNOWN (all-zero GUID)

    OPEN_VIRTUAL_DISK_PARAMETERS open_params{};
    open_params.Version = OPEN_VIRTUAL_DISK_VERSION_1;

    const VIRTUAL_DISK_ACCESS_MASK access = is_iso
        ? (VIRTUAL_DISK_ACCESS_ATTACH_RO | VIRTUAL_DISK_ACCESS_GET_INFO)
        : VIRTUAL_DISK_ACCESS_ALL;

    HANDLE hvdisk = INVALID_HANDLE_VALUE;
    DWORD rc = api.open_virtual_disk(
        &storage_type,
        image_path.c_str(),
        access,
        OPEN_VIRTUAL_DISK_FLAG_NONE,
        &open_params,
        &hvdisk);
    if (rc != ERROR_SUCCESS || hvdisk == INVALID_HANDLE_VALUE) {
        return rc;
    }

    ATTACH_VIRTUAL_DISK_PARAMETERS attach_params{};
    attach_params.Version = ATTACH_VIRTUAL_DISK_VERSION_1;
    const ATTACH_VIRTUAL_DISK_FLAG attach_flags = is_iso
        ? (ATTACH_VIRTUAL_DISK_FLAG_READ_ONLY | ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME)
        : ATTACH_VIRTUAL_DISK_FLAG_PERMANENT_LIFETIME;

    rc = api.attach_virtual_disk(hvdisk, nullptr, attach_flags, 0, &attach_params, nullptr);
    ::CloseHandle(hvdisk);
    return rc;
}

// Invokes Windows Explorer's native IContextMenu "eject" verb on a drive root ("X:\").
// This handles VHD/VHDX detachment with built-in Windows COM/VDS elevation (UAC) and
// also works as a reliable fallback for mounted ISOs.
[[nodiscard]] HRESULT InvokeShellEjectVerbOnDrive(
    wchar_t drive_letter,
    HWND owner_hwnd) noexcept {
    const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = SUCCEEDED(co_hr);

    HRESULT hr = E_FAIL;
    {
        wchar_t root[4]{drive_letter, L':', L'\\', L'\0'};
        Microsoft::WRL::ComPtr<IShellItem> item;
        hr = ::SHCreateItemFromParsingName(root, nullptr, IID_PPV_ARGS(&item));
        if (SUCCEEDED(hr) && item) {
            Microsoft::WRL::ComPtr<IContextMenu> cm;
            hr = item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&cm));
            if (SUCCEEDED(hr) && cm) {
                HMENU hmenu = ::CreatePopupMenu();
                if (hmenu != nullptr) {
                    hr = cm->QueryContextMenu(hmenu, 0, 1, 0x7FFF, CMF_NORMAL);
                    if (SUCCEEDED(hr)) {
                        CMINVOKECOMMANDINFOEX ici{};
                        ici.cbSize = sizeof(ici);
                        ici.fMask = CMIC_MASK_UNICODE;
                        ici.hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE)
                            ? owner_hwnd
                            : nullptr;
                        ici.lpVerb = "eject";
                        ici.lpVerbW = L"eject";
                        ici.nShow = SW_SHOWNORMAL;
                        hr = cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
                    }
                    ::DestroyMenu(hmenu);
                }
            }
        }
    }

    if (need_uninit) {
        ::CoUninitialize();
    }
    return hr;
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

[[nodiscard]] bool IsLockOrSharingError(DWORD err) noexcept {
    return err == ERROR_ACCESS_DENIED ||
           err == ERROR_SHARING_VIOLATION ||
           err == ERROR_LOCK_VIOLATION ||
           err == ERROR_BUSY ||
           err == ERROR_DEVICE_IN_USE;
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
        return info;
    }

    ScopedThreadErrorMode err_guard{};

    bool is_usb_or_removable_bus = false;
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
            if (IsVirtualBusType(info.bus_type)) {
                info.is_virtual_disk = true;
            }
            if (desc->RemovableMedia || IsRemovableExternalBusType(info.bus_type)) {
                is_usb_or_removable_bus = true;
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
        ::CloseHandle(hvol);
    }

    if (got_sdn && sdn.DeviceNumber != MAXDWORD) {
        info.device_number = sdn.DeviceNumber;
    }

    const bool is_sys = IsSystemDriveLetter(upper);
    if (info.drive_type == DRIVE_CDROM) {
        info.media_kind = info.is_virtual_disk
            ? DriveMediaKind::OpticalVirtual
            : DriveMediaKind::OpticalPhysical;
        info.is_ejectable = true;
        info.is_read_only_volume = true;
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

    if (!info.is_read_only_volume) {
        DWORD fs_flags = 0;
        if (::GetVolumeInformationW(
                root, nullptr, 0, nullptr, nullptr, &fs_flags, nullptr, 0) != FALSE) {
            info.is_read_only_volume = ((fs_flags & FILE_READ_ONLY_VOLUME) != 0);
        }
    }

    if (resolve_backing_image && info.is_virtual_disk) {
        (void)TryResolveVirtualDiskBackingPathForDrive(
            upper, info.device_number, info.drive_type, info.backing_image_path);
    }

    if (out_devinst != nullptr && got_sdn && sdn.DeviceNumber != MAXDWORD) {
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
        info.is_read_only_volume);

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
    bool is_read_only_volume) noexcept {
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
        return !IsSystemDriveLetter(upper);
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
    if (dtype == DRIVE_REMOVABLE) return DriveMediaKind::RemovableUsb;
    if (dtype == DRIVE_CDROM) return DriveMediaKind::OpticalPhysical;
    return DriveMediaKind::FixedLocal;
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

bool DriveStorageUtils::MountDiskImageSync(
    const std::wstring& image_path,
    HWND owner_hwnd,
    DWORD* out_error) {
    if (out_error != nullptr) {
        *out_error = ERROR_SUCCESS;
    }
    const std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(image_path);
    if (clean.empty()) {
        if (out_error != nullptr) *out_error = ERROR_INVALID_PARAMETER;
        return false;
    }

    const std::wstring ext = ExtractLowerExtension(clean);
    if (!IsDiskImageExtension(ext)) {
        if (out_error != nullptr) *out_error = ERROR_NOT_SUPPORTED;
        return false;
    }

    const wchar_t* prog_id = IsVhdImageExtension(ext) ? L"Windows.VhdFile" : L"Windows.IsoFile";

    const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = SUCCEEDED(co_hr);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    // Explicitly specify Windows.IsoFile / Windows.VhdFile via SEE_MASK_CLASSNAME so mounting
    // works even when a third-party archiver (7-Zip/WinRAR) owns the .iso UserChoice.
    // Deliberately omit SEE_MASK_FLAG_NO_UI so corrupt-image dialogs and VHD UAC prompts display.
    sei.fMask = SEE_MASK_CLASSNAME | SEE_MASK_NOASYNC;
    sei.hwnd = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    sei.lpVerb = L"mount";
    sei.lpFile = clean.c_str();
    sei.lpClass = prog_id;
    sei.nShow = SW_SHOWNORMAL;

    BOOL ok = ::ShellExecuteExW(&sei);
    DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();

    if (need_uninit) {
        ::CoUninitialize();
    }

    if (ok != FALSE) {
        return true;
    }

    // If user explicitly cancelled UAC on VHD/VHDX, do not fall back or show an error.
    if (err == ERROR_CANCELLED) {
        if (out_error != nullptr) *out_error = err;
        return false;
    }

    // Fallback: direct virtdisk.dll OpenVirtualDisk + AttachVirtualDisk (works for ISO/IMG even
    // if registry ProgIDs were altered, and for VHD/VHDX when elevated).
    const DWORD vdisk_rc = TryAttachVirtualDiskFallback(clean);
    if (vdisk_rc == ERROR_SUCCESS) {
        return true;
    }

    if (out_error != nullptr) {
        *out_error = (err != ERROR_SUCCESS) ? err : vdisk_rc;
    }
    return false;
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
    // ------------------------------------------------------------------------
    if (info.is_virtual_disk && info.drive_type != DRIVE_CDROM) {
        if (IsSystemDriveLetter(upper)) {
            result.last_error = ERROR_ACCESS_DENIED;
            return result;
        }

        // Step 1a: Direct virtdisk.dll DetachVirtualDisk (succeeds cleanly if elevated).
        if (!info.backing_image_path.empty()) {
            const DWORD rc = TryDetachVirtualDiskByImagePath(info.backing_image_path);
            if (rc == ERROR_SUCCESS) {
                InvalidateCachedDriveInfo(upper);
                result.succeeded = true;
                return result;
            }
            result.last_error = rc;
        }

        // Step 1b: Native Windows Shell IContextMenu "eject" verb on X:\.
        // Uses Windows Explorer's built-in VDS/COM elevation moniker for standard users.
        const HRESULT shell_hr = InvokeShellEjectVerbOnDrive(upper, owner_hwnd);
        if (SUCCEEDED(shell_hr) && WaitUntilDriveLetterRemoved(upper, 1800)) {
            InvalidateCachedDriveInfo(upper);
            result.succeeded = true;
            return result;
        }
        if (shell_hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            result.user_cancelled = true;
            result.last_error = ERROR_CANCELLED;
            return result;
        }

        result.is_in_use_error = IsLockOrSharingError(result.last_error) ||
            ((::GetLogicalDrives() & (1u << (upper - L'A'))) != 0 && SUCCEEDED(shell_hr));
        return result;
    }

    // ------------------------------------------------------------------------
    // Case 2: Optical Drives (Physical CD/DVD/BD-ROM & Mounted Virtual ISO)
    // ------------------------------------------------------------------------
    if (info.drive_type == DRIVE_CDROM) {
        DriveEjectResult cd_res = TryEjectCdRomIoctl(upper);
        if (cd_res.succeeded) {
            InvalidateCachedDriveInfo(upper);
            return cd_res;
        }

        // For mounted virtual ISO/IMG: fall back to virtdisk.dll detach, then Shell "eject".
        if (info.is_virtual_disk) {
            if (!info.backing_image_path.empty()) {
                if (TryDetachVirtualDiskByImagePath(info.backing_image_path) == ERROR_SUCCESS) {
                    InvalidateCachedDriveInfo(upper);
                    result.succeeded = true;
                    return result;
                }
            }
            const HRESULT shell_hr = InvokeShellEjectVerbOnDrive(upper, owner_hwnd);
            if (SUCCEEDED(shell_hr) && WaitUntilDriveLetterRemoved(upper, 1500)) {
                InvalidateCachedDriveInfo(upper);
                result.succeeded = true;
                return result;
            }
        }
        return cd_res;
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
