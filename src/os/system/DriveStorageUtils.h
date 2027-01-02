#pragma once

#include "os/pch.h"

#include <cfgmgr32.h>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    RemovableUsb,       // DRIVE_REMOVABLE or DRIVE_FIXED on USB/SD/MMC/1394 bus
    OpticalPhysical,    // Physical DRIVE_CDROM
    OpticalVirtual,     // Virtual DRIVE_CDROM (mounted ISO/IMG or virtual optical bus)
    VirtualDisk,        // Mounted VHD/VHDX (DRIVE_FIXED on virtual bus)
    NetworkRemote,      // DRIVE_REMOTE
    RamDisk,            // DRIVE_RAMDISK
    VirtualFileSystem,  // Mounted virtual FS with drive letter (Dokan/WinFsp/CBFS/Google Drive/subst)
};

enum class DriveBitLockerStatus : uint8_t {
    Unknown = 0,
    Unencrypted = 1,
    Unlocked = 2,   // BitLocker On / Encrypting (unlocked & protected)
    Suspended = 3,  // BitLocker Suspended / Waiting for activation (warning badge)
    Locked = 4,     // BitLocker Locked (requires unlock)
};

enum class DriveSeekPenalty : uint8_t {
    Unknown = 0,
    NoSeekPenalty = 1,      // NVMe / SATA SSD / RAM disk (high random I/O concurrency)
    IncursSeekPenalty = 2,  // Mechanical HDD / Optical (keep concurrency low to avoid thrashing)
};

struct StorageDriveInfo {
    wchar_t drive_letter = 0;
    UINT drive_type = DRIVE_UNKNOWN;
    DriveMediaKind media_kind = DriveMediaKind::FixedLocal;
    DriveSeekPenalty seek_penalty = DriveSeekPenalty::Unknown;
    uint32_t bus_type = 0; // STORAGE_BUS_TYPE
    DWORD device_number = MAXDWORD;
    bool is_removable_media = false;
    bool is_virtual_disk = false;       // VHD/VHDX or file-backed virtual ISO
    bool is_virtual_filesystem = false; // Dokan/WinFsp/CBFS/subst virtual filesystem drive
    bool is_ejectable = false;          // Removable, optical, USB fixed, or non-system VHD/VHDX
    bool is_read_only_volume = false;   // DRIVE_CDROM or FILE_READ_ONLY_VOLUME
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

struct DiskImageMountResult {
    bool succeeded = false;
    bool already_mounted = false;      // Image was already attached; existing drive(s) returned
    bool mounted_read_only = false;    // Mounted read-only (ISO/IMG or read-only VHD/VHDX fallback)
    bool user_cancelled = false;       // User cancelled UAC prompt on VHD/VHDX mount
    bool has_no_drive_letter = false;  // Attached cleanly, but no Windows drive letter assigned
    DWORD last_error = ERROR_SUCCESS;
    std::wstring physical_path;        // e.g. \\.\CDROM0 or \\.\PhysicalDrive1
    std::vector<wchar_t> drive_letters; // Uppercase 'A'-'Z' belonging to this virtual disk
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
    [[nodiscard]] static bool IsVhdImagePath(std::wstring_view path) noexcept;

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
        bool is_read_only_volume,
        DriveSeekPenalty seek_penalty = DriveSeekPenalty::Unknown) noexcept;

    // Invalidates one drive slot ('A'-'Z') or all slots when drive_letter == 0.
    static void InvalidateCachedDriveInfo(wchar_t drive_letter = 0) noexcept;

    // Fast cached queries (safe to call from UI thread; never blocks on DRIVE_REMOTE).
    [[nodiscard]] static bool IsDriveEjectableCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveVirtualDiskCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveVirtualFileSystemCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveFormattableCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static DriveMediaKind GetDriveMediaKindCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static DriveSeekPenalty GetDriveSeekPenaltyCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsDriveReadOnlyCached(wchar_t drive_letter) noexcept;
    [[nodiscard]] static bool IsPathOnReadOnlyVolume(std::wstring_view path) noexcept;

    // Mounts an .iso, .img, .vhd, or .vhdx disk image using pure Win32 virtdisk.dll
    // (zero explorer.exe, zero ShellExecuteEx "mount" verb):
    //  - Already-mounted check runs in-process at Medium IL (no duplicate ISO mounts / no redundant UAC).
    //  - .iso / .img attach directly in-process at Medium IL (no UAC).
    //  - .vhd / .vhdx attach directly if elevated, or via one-shot `LiteShell.Host.exe --vdisk-op mount`.
    [[nodiscard]] static DiskImageMountResult MountDiskImageSync(
        const std::wstring& image_path,
        HWND owner_hwnd = nullptr);

    // Formats a localized user-facing error message for a failed disk image mount error code.
    [[nodiscard]] static std::wstring FormatDiskImageMountErrorMessage(
        DWORD win32_error,
        bool is_english);

    // Enumerates all currently mounted uppercase drive letters ('A'-'Z') sharing the same
    // underlying physical/virtual storage device as drive_letter (e.g. multi-partition VHD/VHDX).
    [[nodiscard]] static std::vector<wchar_t> EnumerateSiblingDriveLettersOnSameDisk(
        wchar_t drive_letter);

    // One-shot elevated CLI helper entry point for `LiteShell.Host.exe --vdisk-op <mount|detach> ...`.
    [[nodiscard]] static int ExecuteElevatedVirtualDiskOpCommand(
        int argc,
        wchar_t** argv) noexcept;

    // Unified eject/detach for:
    //  - Mounted VHD/VHDX (lock/dismount sibling volumes + virtdisk.dll DetachVirtualDisk;
    //    self-elevates via `--vdisk-op detach` when running at Medium IL; zero explorer.exe)
    //  - Mounted ISO/IMG (Medium-IL virtdisk.dll DetachVirtualDisk first -> IOCTL fallback)
    //  - Physical optical drives (IOCTL_STORAGE_EJECT_MEDIA)
    //  - Removable USB / SD / USB-SSD enclosures (CfgMgr32 -> volume lock/dismount/eject)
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
