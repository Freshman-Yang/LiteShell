#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <windows.h>

namespace liteshell::os {

struct DefenderThreatRecord {
    int64_t threat_id = 0;
    std::wstring threat_name;
    bool is_active = false;
    bool action_success = true;
    uint8_t severity_id = 0;
    uint8_t cleaning_action_id = 0;  // 1=Clean, 2=Quarantine, 3=Remove, 6=Allow, 8=UserDefined, 9=NoAction, 10=Block
    uint8_t threat_status_id = 0;
    std::wstring detection_time;     // Formatted local YYYY-MM-DD HH:MM
    std::vector<std::wstring> resources;
};

struct DefenderQuarantineItem {
    std::wstring threat_name;
    std::wstring schema;             // e.g. "file", "regkey", "containerfile"
    std::wstring file_path;          // Path without schema prefix (for -Restore -FilePath & ExclusionPath)
    std::wstring raw_resource;       // Original "schema:path"
    std::wstring quarantine_time_utc;
};

enum class SecurityHealthPillar : uint8_t {
    Unknown = 0,
    VirusAndThreat = 1,
    FirewallAndNetwork = 2,
    DevicePerformance = 3,
    AppAndBrowser = 4,
    AccountProtection = 5,
    DeviceSecurity = 6,
    DataProtection = 7,
    OsProtection = 8,
    WebProtection = 9,
    PuaProtection = 10,
};

enum class SecurityHealthSeverity : uint8_t {
    Unknown = 0,
    Healthy = 1,
    Info = 2,
    Warning = 3,
    Error = 4,
};

struct SecurityHealthAlert {
    SecurityHealthPillar pillar = SecurityHealthPillar::Unknown;
    SecurityHealthSeverity severity = SecurityHealthSeverity::Warning;
    uint32_t status_code = 0;  // Native SecurityHealthService status code (e.g. 2004 = Hardware_HVCI_Off)
    bool dismissible = false;  // True when native Shield Broker supports DismissWarningState(status_code)
    bool dismiss_requires_elevation = false;  // True when SecurityHealthService stores dismissal in HKLM (UAC)
    std::wstring provider_name;  // Optional third-party AV display name for third-party threat alerts
};

enum class AntivirusProductState : uint8_t {
    Unknown = 0,
    On = 1,       // WSC_SECURITY_PRODUCT_STATE_ON
    Off = 2,      // WSC_SECURITY_PRODUCT_STATE_OFF
    Snoozed = 3,  // WSC_SECURITY_PRODUCT_STATE_SNOOZED
    Expired = 4,  // WSC_SECURITY_PRODUCT_STATE_EXPIRED
};

enum class AntivirusSignatureState : uint8_t {
    Unknown = 0,
    UpToDate = 1,   // WSC_SECURITY_PRODUCT_UP_TO_DATE
    OutOfDate = 2,  // WSC_SECURITY_PRODUCT_OUT_OF_DATE
};

enum class AntivirusSubstatus : uint8_t {
    NotSet = 0,             // WSC_SECURITY_PRODUCT_SUBSTATUS_NOT_SET
    NoAction = 1,           // WSC_SECURITY_PRODUCT_SUBSTATUS_NO_ACTION
    ActionRecommended = 2,  // WSC_SECURITY_PRODUCT_SUBSTATUS_ACTION_RECOMMENDED
    ActionNeeded = 3,       // WSC_SECURITY_PRODUCT_SUBSTATUS_ACTION_NEEDED
};

struct ThirdPartyAntivirusProduct {
    std::wstring display_name;
    std::wstring product_guid;
    std::wstring remediation_path;
    AntivirusProductState state = AntivirusProductState::Unknown;
    AntivirusSignatureState signature_state = AntivirusSignatureState::Unknown;
    AntivirusSubstatus scan_substatus = AntivirusSubstatus::NotSet;
    AntivirusSubstatus settings_substatus = AntivirusSubstatus::NotSet;
    AntivirusSubstatus updates_substatus = AntivirusSubstatus::NotSet;
    uint32_t days_until_expired = 0;  // Non-zero when expiring soon (from IWscProduct3)
    bool is_default = false;
};

enum class DefenderOperatingMode : uint8_t {
    Active = 0,    // Native Microsoft Defender primary protection (no third-party AV takeover)
    Passive = 1,   // Third-party AV provides real-time protection; Defender assists in passive / periodic scan mode
    Disabled = 2,  // Third-party AV has taken over; Defender is disabled / stopped
};

struct DefenderStatusSnapshot {
    bool available = false;
    bool query_succeeded = false;
    bool service_running = false;

    // From Windows Security Center (IWSCProductList / WSC_SECURITY_PROVIDER_ANTIVIRUS)
    bool wsc_queried = false;
    bool third_party_av_detected = false;
    DefenderOperatingMode operating_mode = DefenderOperatingMode::Active;
    std::vector<ThirdPartyAntivirusProduct> third_party_antivirus_products;

    // From MSFT_MpComputerStatus
    bool antivirus_enabled = false;
    bool realtime_protection_enabled = false;
    bool behavior_monitor_enabled = false;
    bool ioav_protection_enabled = false;
    bool antispyware_enabled = false;
    bool tamper_protected = false;
    std::wstring am_running_mode;
    std::wstring signature_version;
    std::wstring signature_last_updated;
    std::wstring quick_scan_end_time;
    std::wstring full_scan_end_time;

    // From MSFT_MpPreference (readable at Medium-IL except exclusions)
    bool has_preferences = false;
    bool disable_realtime_monitoring = false;
    bool disable_behavior_monitoring = false;
    bool disable_ioav_protection = false;
    bool disable_script_scanning = false;
    bool disable_archive_scanning = false;
    bool disable_removable_drive_scanning = false;
    uint8_t maps_reporting = 0;             // 0=Off, 1=Basic, 2=Advanced
    uint8_t submit_samples_consent = 1;     // 0=AlwaysPrompt, 1=SendSafe, 2=Never, 3=SendAll
    uint8_t pua_protection = 0;             // 0=Off, 1=Block, 2=Audit
    uint8_t controlled_folder_access = 0;   // 0=Off, 1=Enabled, 2=Audit
    uint8_t network_protection = 0;         // 0=Off, 1=Block, 2=Audit
    uint8_t scan_avg_cpu_load_factor = 50;  // 5..100

    // From MSFT_MpThreat + MSFT_MpThreatDetection (readable at Medium-IL)
    std::vector<DefenderThreatRecord> recent_threats;

    // From Windows SecurityHealthService COM brokers (same source as SecurityHealthSystray.exe)
    bool security_health_queried = false;
    SecurityHealthSeverity overall_security_health = SecurityHealthSeverity::Unknown;
    std::vector<SecurityHealthAlert> security_health_alerts;
};

struct DefenderAdminSnapshot {
    bool loaded = false;
    bool user_cancelled = false;
    bool ok = false;
    std::wstring error_message;
    std::vector<DefenderQuarantineItem> quarantine_items;
    std::vector<std::wstring> exclusion_paths;
    std::vector<std::wstring> exclusion_processes;
    std::vector<std::wstring> exclusion_extensions;
};

struct DefenderOpResult {
    bool ok = false;
    bool user_cancelled = false;
    bool tamper_blocked = false;
    int32_t exit_code = -1;
    std::wstring message;
};

enum class DefenderExclusionKind : uint8_t {
    Path = 0,
    Process = 1,
    Extension = 2,
};

struct DefenderPreferenceChange {
    std::wstring key;
    int32_t value = 0;
};

// Fast (<1ms, cached) detection of whether Microsoft Defender is installed on this machine.
// Returns false on Windows installations where Defender has been removed/stripped.
[[nodiscard]] bool IsDefenderAvailable() noexcept;

// Fast (<1ms, cached) detection of whether the Windows Firewall control panel
// (System32\firewall.cpl) is present on this machine. Independent of Microsoft Defender AV.
[[nodiscard]] bool IsWindowsFirewallCplAvailable() noexcept;

// Checks whether a tray icon owner HWND belongs to SecurityHealthSystray.exe.
[[nodiscard]] bool IsDefenderSystrayWindow(HWND owner_hwnd) noexcept;

// Checks whether ImmersiveShell (explorer.exe shell) is currently registered.
[[nodiscard]] bool IsImmersiveShellRunning() noexcept;

// Resolves the newest MpCmdRun.exe binary path (Platform\CurrentVersion -> Platform\* -> Program Files).
[[nodiscard]] std::wstring ResolveMpCmdRunPath() noexcept;

// Medium-IL (no UAC) query of Defender protection status, preferences, and recent detections.
[[nodiscard]] DefenderStatusSnapshot QueryDefenderStatusSnapshot() noexcept;

// Medium-IL (no UAC) scan & signature update operations (blocking; run on worker thread).
[[nodiscard]] DefenderOpResult RunDefenderQuickScan() noexcept;
[[nodiscard]] DefenderOpResult RunDefenderFullScan() noexcept;
[[nodiscard]] DefenderOpResult RunDefenderCustomScan(const std::wstring& target_path) noexcept;
[[nodiscard]] DefenderOpResult RunDefenderSignatureUpdate() noexcept;

// Native dismissal of a Windows SecurityHealthService warning
// (DeviceSecurity / AccountProtection / AppAndBrowser / PuaProtection / VirusAndThreat / DataProtection).
// Runs in-process at Medium-IL for per-user warnings and auto-elevates via `--defender-op`
// when SecurityHealthService requires admin privileges (device-wide HKLM warnings).
[[nodiscard]] DefenderOpResult DismissSecurityHealthAlert(
    SecurityHealthPillar pillar,
    uint32_t status_code) noexcept;

// Elevated operations (auto-elevates via one-shot `LiteShell.Host.exe --defender-op ...` when non-admin).
[[nodiscard]] DefenderAdminSnapshot QueryDefenderAdminSnapshotElevated() noexcept;
[[nodiscard]] DefenderOpResult RestoreQuarantinedItemElevated(
    const DefenderQuarantineItem& item,
    bool also_add_exclusion) noexcept;
[[nodiscard]] DefenderOpResult RestoreAllQuarantinedItemsElevated() noexcept;
[[nodiscard]] DefenderOpResult ModifyDefenderExclusionElevated(
    DefenderExclusionKind kind,
    bool add,
    const std::wstring& value) noexcept;
[[nodiscard]] DefenderOpResult SetDefenderPreferenceElevated(
    std::wstring_view pref_key,
    int32_t value) noexcept;
[[nodiscard]] DefenderOpResult SetDefenderPreferencesBatchElevated(
    const std::vector<DefenderPreferenceChange>& changes) noexcept;
[[nodiscard]] DefenderOpResult CancelDefenderScanElevated() noexcept;

// One-shot elevated CLI dispatcher invoked from LiteShell.Host.exe main() for `--defender-op ...`.
[[nodiscard]] int ExecuteElevatedDefenderOpCommand(int argc, wchar_t** argv) noexcept;

} // namespace liteshell::os
