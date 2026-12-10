#pragma once

#include "os/pch.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::os {

// ============================================================================
// Storage & Graphics Service (L1 LiteShell.OS)
// Explorer-less native settings for x64 & ARM64 (zero boot footprint):
// - Graphics & Performance (HAGS via D3DKMT + Registry, Game Mode, Windowed Opt)
// - Storage Volumes (Capacity, SSD/HDD Media Type, BitLocker/Device Encryption)
// - On-Demand Safe Temp Cleanup (Recycle Bin, Temp, Thumbnails, D3D Cache, WU)
// - Native Windows Storage Sense Policy (HKCU StoragePolicy -> StorageUsage.dll)
// - Native Storage Tools (dfrgui.exe, cleanmgr.exe, diskmgmt.msc, BitLocker CPL)
// ============================================================================

// --- Graphics & Performance ---

struct GraphicsSettingsSnapshot {
    bool hags_supported{false};
    bool hags_enabled{false};
    bool hags_runtime_enabled{false};
    bool hags_reboot_pending{false};
    bool game_mode_enabled{true};
    bool windowed_opt_enabled{true};
};

[[nodiscard]] GraphicsSettingsSnapshot QueryGraphicsSettings();
[[nodiscard]] bool SetHagsEnabled(bool enabled, bool& out_user_cancelled);
[[nodiscard]] bool SetGameModeEnabled(bool enabled);
[[nodiscard]] bool SetWindowedGameOptimizationEnabled(bool enabled);

// --- Storage Volumes & Encryption ---

enum class StorageMediaType : uint8_t {
    Unknown = 0,
    Ssd = 1,
    Hdd = 2,
};

enum class VolumeEncryptionStatus : uint8_t {
    Off = 0,               // 0: Unencrypted / protection off
    On = 1,                // 1: Encrypted and protection on
    Suspended = 2,         // 2: Encrypted, protection suspended
    Encrypting = 3,        // 3: Encryption in progress
    Decrypting = 4,        // 4: Decryption in progress
    WaitingActivation = 5, // 5: Pre-encrypted, waiting activation
    Locked = 6,            // 6: Locked
};

struct StorageVolumeInfo {
    wchar_t drive_letter = 0;
    std::wstring root_path;       // e.g. L"C:\\"
    std::wstring label;           // Volume label (may be empty)
    std::wstring file_system;     // e.g. L"NTFS"
    bool is_system_drive{false};
    uint64_t total_bytes{0};
    uint64_t free_bytes{0};
    uint64_t used_bytes{0};
    float used_ratio{0.0f};       // 0.0 .. 1.0
    StorageMediaType media_type{StorageMediaType::Unknown};
    VolumeEncryptionStatus encryption{VolumeEncryptionStatus::Off};
};

struct StorageOverviewSnapshot {
    bool bitlocker_cpl_available{false}; // True on Pro / Enterprise / Education with fvecpl.dll
    std::vector<StorageVolumeInfo> volumes;
};

[[nodiscard]] bool IsBitLockerControlPanelAvailable();
[[nodiscard]] StorageOverviewSnapshot QueryStorageOverview();
[[nodiscard]] bool DisableVolumeEncryptionElevated(
    wchar_t drive_letter,
    bool& out_user_cancelled,
    std::wstring& out_error);

// --- On-Demand Temporary Files Scan & Cleanup ---

enum class CleanupCategoryId : uint8_t {
    RecycleBin = 0,
    TempFiles = 1,
    ThumbnailCache = 2,
    DirectXShaderCache = 3,
    WindowsUpdateCache = 4,
};

struct CleanupCategoryEntry {
    CleanupCategoryId id{CleanupCategoryId::RecycleBin};
    uint64_t bytes{0};
    uint64_t file_count{0};
    bool requires_elevation{false};
    bool default_selected{true};
    bool scan_succeeded{true};
};

struct TempCleanupScanSnapshot {
    bool scanned{false};
    uint64_t total_bytes{0};
    std::vector<CleanupCategoryEntry> categories;
};

struct TempCleanupExecResult {
    bool succeeded{false};
    bool user_cancelled{false};
    uint64_t freed_bytes{0};
    uint64_t skipped_files{0};
    std::wstring error_message;
};

[[nodiscard]] TempCleanupScanSnapshot ScanTemporaryFiles(
    const std::atomic<bool>* cancel_flag = nullptr);
[[nodiscard]] TempCleanupExecResult CleanSelectedTemporaryFiles(
    const std::vector<CleanupCategoryId>& selected_categories,
    const std::atomic<bool>* cancel_flag = nullptr);

// --- Native Windows Storage Sense Policy ---

struct StorageSenseSettings {
    bool enabled{false};
    uint32_t run_cadence{0};        // 0=Low disk space, 1=Daily, 7=Weekly, 30=Monthly
    bool clean_temp_files{true};    // Key "04"
    uint32_t recycle_bin_days{30};  // 0=Never (key "08"=0), else key "08"=1 & key "256"=days (1/14/30/60)
    uint32_t downloads_days{0};     // 0=Never (key "32"=0), else key "32"=1 & key "512"=days (1/14/30/60)
};

[[nodiscard]] StorageSenseSettings QueryStorageSenseSettings();
[[nodiscard]] bool ApplyStorageSenseSettings(const StorageSenseSettings& settings);

// --- Native Storage Tools (Explorer-less Verified) ---

void LaunchOptimizeDrives();
void LaunchDiskCleanup();
void LaunchDiskManagement();
void LaunchBitLockerControlPanel();

} // namespace liteshell::os

namespace liteshell {
using os::ApplyStorageSenseSettings;
using os::CleanSelectedTemporaryFiles;
using os::CleanupCategoryEntry;
using os::CleanupCategoryId;
using os::DisableVolumeEncryptionElevated;
using os::GraphicsSettingsSnapshot;
using os::IsBitLockerControlPanelAvailable;
using os::LaunchBitLockerControlPanel;
using os::LaunchDiskCleanup;
using os::LaunchDiskManagement;
using os::LaunchOptimizeDrives;
using os::QueryGraphicsSettings;
using os::QueryStorageOverview;
using os::QueryStorageSenseSettings;
using os::ScanTemporaryFiles;
using os::SetGameModeEnabled;
using os::SetHagsEnabled;
using os::SetWindowedGameOptimizationEnabled;
using os::StorageMediaType;
using os::StorageOverviewSnapshot;
using os::StorageSenseSettings;
using os::StorageVolumeInfo;
using os::TempCleanupExecResult;
using os::TempCleanupScanSnapshot;
using os::VolumeEncryptionStatus;
} // namespace liteshell
