#pragma once

#include "os/pch.h"

#include <cfgmgr32.h>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace liteshell::os {

// ============================================================================
// ScopedThreadErrorMode: Thread-safe RAII wrapper around ::SetThreadErrorMode
// (Avoids process-wide ::SetErrorMode races and correctly captures lpOldMode.)
// ============================================================================
class ScopedThreadErrorMode {
public:
    explicit ScopedThreadErrorMode(
        DWORD new_mode = SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX) noexcept {
        active_ = (::SetThreadErrorMode(new_mode, &old_mode_) != FALSE);
    }

    ~ScopedThreadErrorMode() noexcept {
        if (active_) {
            (void)::SetThreadErrorMode(old_mode_, nullptr);
        }
    }

    ScopedThreadErrorMode(const ScopedThreadErrorMode&) = delete;
    ScopedThreadErrorMode& operator=(const ScopedThreadErrorMode&) = delete;

private:
    DWORD old_mode_ = 0;
    bool active_ = false;
};

enum class DriveMediaKind : uint8_t {
    FixedLocal = 0,
    RemovableUsb,     // DRIVE_REMOVABLE or DRIVE_FIXED on USB/SD/MMC/1394 bus
    OpticalPhysical,  // Physical DRIVE_CDROM
    OpticalVirtual,   // Virtual DRIVE_CDROM (mounted ISO/IMG or virtual optical bus)
    VirtualDisk,      // Mounted VHD/VHDX (DRIVE_FIXED on virtual bus)
    NetworkRemote,    // DRIVE_REMOTE
    RamDisk,          // DRIVE_RAMDISK
};

enum class DriveBitLockerStatus : uint8_t {
    Unknown = 0,
    Unencrypted = 1,
    Unlocked = 2,   // BitLocker On / Encrypting (unlocked & protected)
    Suspended = 3,  // BitLocker Suspended / Waiting for activation (warning badge)
    Locked = 4,     // BitLocker Locked (requires unlock)
};

struct StorageDriveInfo {
    wchar_t drive_letter = 0;
    UINT drive_type = DRIVE_UNKNOWN;
    DriveMediaKind media_kind = DriveMediaKind::FixedLocal;
    uint32_t bus_type = 0; // STORAGE_BUS_TYPE
    DWORD device_number = MAXDWORD;
    bool is_removable_media = false;
    bool is_virtual_disk = false;      // VHD/VHDX or file-backed virtual ISO
    bool is_ejectable = false;         // Removable, optical, USB fixed, or non-system VHD/VHDX
    bool is_read_only_volume = false;  // DRIVE_CDROM or FILE_READ_ONLY_VOLUME
    std::wstring backing_image_path;   // Resolved backing .vhd/.vhdx/.iso/.img when requested
};

struct DriveEjectVetoDetail {
    uint64_t eject_start_ft = 0;
    std::wstring target_device_instance_id;
    std::wstring disk_device_instance_id;
    uint32_t veto_type = 0;
    std::wstring veto_name;
};

struct DriveEjectResult {
    bool succeeded = false;
    bool is_in_use_error = false;      // True when failure looks like open handles / PnP veto
    bool user_cancelled = false;       // True when user cancelled UAC prompt on VHD detach
    DWORD last_error = ERROR_SUCCESS;
    DriveEjectVetoDetail veto{};
};

class DriveStorageUtils {
public:
    // Extracts an uppercase drive letter ('A'-'Z') from a filesystem path (handles \\?\ prefix).
    [[nodiscard]] static wchar_t TryExtractDriveLetter(std::wstring_view path) noexcept;

    // True when drive_letter matches the Windows system drive (e.g., C:).
    [[nodiscard]] static bool IsSystemDriveLetter(wchar_t drive_letter) noexcept;

    // True for natively mountable Windows disk image extensions: .iso, .img, .vhd, .vhdx.
    [[nodiscard]] static bool IsDiskImageExtension(std::wstring_view ext_lower) noexcept;
    [[nodiscard]] static bool IsVhdImageExtension(std::wstring_view ext_lower) noexcept;
    [[nodiscard]] static bool IsDiskImagePath(std::wstring_view path) noexcept;

    // Queries storage bus, virtual disk status, ejectability, and optional DEVINST / backing image.
    [[nodiscard]] static StorageDriveInfo QueryStorageDriveInfo(
        wchar_t drive_letter,
        DEVINST* out_devinst = nullptr,
        bool resolve_backing_image = false);

    // Queries BitLocker protection status without requiring elevation via Windows Shell
    // System.Volume.BitLockerProtection (plus FVE_E_LOCKED_VOLUME fallback).
    // Safe on worker threads; returns Unencrypted immediately for remote/optical/RAM drives.
    [[nodiscard]] static DriveBitLockerStatus QueryVolumeBitLockerStatus(
        wchar_t drive_letter,
        UINT drive_type = DRIVE_UNKNOWN) noexcept;

    // Updates or queries the cached BitLocker status slot for a drive letter ('A'-'Z').
    static void UpdateCachedBitLockerStatus(
        wchar_t drive_letter,
        DriveBitLockerStatus status) noexcept;
    [[nodiscard]] static DriveBitLockerStatus GetDriveBitLockerStatusCached(
        wchar_t drive_letter) noexcept;

    // Updates the process-wide lightweight drive capability cache (thread-safe).
    static void UpdateCachedDriveInfo(
        wchar_t drive_letter,
        UINT drive_type,
        DriveMediaKind media_kind,
        bool is_virtual_disk,
        bool is_ejectable,
        bool is_read_only_volume) noexcept;

    // Invalidates one drive slot ('A'-'Z') or all slots when drive_letter == 0.
    static void InvalidateCachedDriveInfo(wchar_t drive_letter = 0) noexcept;

    // Fast cached queries (safe to call from UI thread; never blocks on DRIVE_REMOTE).
    [[nodiscard]] static bool IsDriveEjectableCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveVirtualDiskCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static DriveMediaKind GetDriveMediaKindCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveReadOnlyCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsPathOnReadOnlyVolume(std::wstring_view path) noexcept;

    // Mounts an .iso, .img, .vhd, or .vhdx disk image using Windows' native Disc Image Mount
    // handler (explicit SEE_MASK_CLASSNAME so 3rd-party .iso associations never break "Mount"),
    // falling back to virtdisk.dll OpenVirtualDisk + AttachVirtualDisk when needed.
    [[nodiscard]] static bool MountDiskImageSync(
        const std::wstring& image_path,
        HWND owner_hwnd = nullptr,
        DWORD* out_error = nullptr);

    // Unified eject/detach for:
    //  - Mounted VHD/VHDX (virtdisk.dll DetachVirtualDisk -> native Shell IContextMenu "eject" verb)
    //  - Mounted ISO / physical optical drives (IOCTL_STORAGE_EJECT_MEDIA -> virtdisk/Shell fallback)
    //  - Removable USB / SD / USB-SSD enclosures (CM_Request_Device_EjectW -> volume lock/dismount/eject)
    [[nodiscard]] static DriveEjectResult TryEjectOrDetachDrive(
        wchar_t drive_letter,
        HWND owner_hwnd = nullptr);

    // Parses WM_DEVICECHANGE lparam (DEV_BROADCAST_VOLUME). Returns true if lparam was a volume
    // broadcast and populates out_unit_mask & out_is_media_event (DBTF_MEDIA).
    [[nodiscard]] static bool TryParseDeviceChangeVolumeBroadcast(
        LPARAM lparam,
        DWORD& out_unit_mask,
        bool& out_is_media_event) noexcept;
};

} // namespace liteshell::os
