#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.3.3 Power Management, Session Control & User Profile / Avatar Extraction
// ============================================================================

struct UserProfileInfo {
    std::wstring display_name;
    std::wstring sid_string;
    std::filesystem::path avatar_image_path; // Empty if no custom avatar found (fallback to Fluent glyph)
    bool is_remote_session = false;
    bool is_hibernate_supported = false;

    [[nodiscard]] bool HasCustomAvatar() const noexcept {
        return !avatar_image_path.empty();
    }
};

enum class BatteryVisualState : uint8_t {
    NoBattery = 0,
    DischargingNormal,      // On DC battery, >20%, Battery Saver off
    DischargingSaver,       // On DC battery, Battery Saver on (>10%)
    DischargingLow,         // On DC battery, 11%..20% (or low flag), Battery Saver off
    DischargingCritical,    // On DC battery, <=10% (or critical flag)
    Charging,               // AC online, battery actively charging
    PluggedInNotCharging,   // AC online, not charging, <99% (e.g. BIOS/OEM charge limit)
    PluggedInFull,          // AC online, not charging, >=99%
};

struct BatteryStatusSnapshot {
    bool has_battery = false;
    bool ac_online = false;
    bool is_charging = false;
    bool battery_saver = false;
    bool is_low = false;
    bool is_critical = false;
    uint8_t percent = 100;
    BatteryVisualState visual_state = BatteryVisualState::NoBattery;

    [[nodiscard]] constexpr bool operator==(const BatteryStatusSnapshot&) const noexcept = default;
};

class PowerAndSession {
public:
    // ------------------------------------------------------------------------
    // Hardware Battery & AC / Smart-Charge Limit Status Query
    // ------------------------------------------------------------------------
    [[nodiscard]] static BatteryStatusSnapshot QueryBatteryStatus() noexcept;
    [[nodiscard]] static std::wstring FormatBatteryStatusTooltip(
        const BatteryStatusSnapshot& snapshot,
        Language lang = I18n::GetLanguage());

    // ------------------------------------------------------------------------
    // LiteShell Custom Power Saver (Snapshot-Backed: Power Mode + 60Hz + Brightness)
    // ------------------------------------------------------------------------
    using BrightnessQueryFn = std::function<std::optional<int32_t>()>;
    using BrightnessApplyFn = std::function<void(int32_t percent)>;

    [[nodiscard]] static bool InitializeCustomPowerSaverState(
        const std::filesystem::path& state_dir = {}) noexcept;
    static void ReapplyPersistedPowerSaverOnWorker() noexcept;

    struct AutoPowerSaverDecision {
        bool should_change{false};
        bool target_enable{false};
    };

    [[nodiscard]] static bool IsCustomPowerSaverActive() noexcept;
    static void SetCustomPowerSaverDesired(bool enabled) noexcept;
    static void ResetAutoPowerSaverPolicyState() noexcept;
    static void NotifyManualCustomPowerSaverToggle(
        bool enabled,
        const BatteryStatusSnapshot& battery,
        uint32_t threshold_percent) noexcept;
    [[nodiscard]] static AutoPowerSaverDecision EvaluateAutoPowerSaverTransition(
        const BatteryStatusSnapshot& battery,
        uint32_t threshold_percent,
        bool auto_disable_on_ac,
        bool is_threshold_change = false) noexcept;
    [[nodiscard]] static bool WasCustomPowerSaverAutoEnabled() noexcept;

    // Unified OS Energy Saver (Win11 24H2+ GUID_ENERGY_SAVER_STATUS / legacy GUID_POWER_SAVING_STATUS)
    // and LiteShell custom power saver query (works on both laptops and desktops without batteries).
    static void UpdateOsEnergySaverStatus(bool active) noexcept;
    static void UpdateOsPowerSavingStatus(bool active) noexcept;
    static void RefreshOsPowerSaverFallback() noexcept;
    [[nodiscard]] static bool IsOsPowerSaverActive() noexcept;
    [[nodiscard]] static bool IsEffectivePowerSaverActive() noexcept;
    [[nodiscard]] static uint64_t GetEffectivePowerSaverEpoch() noexcept;

    // Unified reduced-motion / UI animation policy:
    // - QuerySystemUiAnimationsPreference(): raw Windows SPI_GETCLIENTAREAANIMATION preference (cached)
    // - IsPowerSaverAnimationsSuppressed(): true while Energy/Power Saver is active and not overridden for the current epoch
    // - AreSystemUiAnimationsEnabled(): effective policy (false in RDP, when OS preference is off, or suppressed by Power Saver)
    [[nodiscard]] static bool QuerySystemUiAnimationsPreference() noexcept;
    [[nodiscard]] static bool IsPowerSaverAnimationsSuppressed() noexcept;
    [[nodiscard]] static bool AreSystemUiAnimationsEnabled() noexcept;
    static void SetPowerSaverAnimationsOverride(
        bool allow_animations,
        bool mutated_system_pref = false) noexcept;
    [[nodiscard]] static bool DidPowerSaverAnimationsOverrideMutateSystemPref() noexcept;
    static bool SetSystemUiAnimationsPreference(bool enabled) noexcept;
    static void InvalidateSystemUiAnimationCache() noexcept;

    static void SyncCustomPowerSaverOnWorker(
        const BrightnessQueryFn& query_brightness = nullptr,
        const BrightnessApplyFn& apply_brightness = nullptr) noexcept;

    // ------------------------------------------------------------------------
    // User Account Profile & Avatar Discovery (Without explorer.exe)
    // ------------------------------------------------------------------------
    [[nodiscard]] static std::wstring GetCurrentUserDisplayName();
    [[nodiscard]] static std::wstring GetCurrentUserSidString();
    [[nodiscard]] static std::filesystem::path GetCurrentUserAvatarPath(
        std::wstring_view user_sid = {});
    [[nodiscard]] static UserProfileInfo QueryCurrentUserProfile();

    // ------------------------------------------------------------------------
    // Session & Capability Queries
    // ------------------------------------------------------------------------
    [[nodiscard]] static bool IsRemoteDesktopSession() noexcept;
    [[nodiscard]] static bool IsHibernateSupported() noexcept;
    [[nodiscard]] static bool IsShiftKeyPressed() noexcept {
        return (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    }

    // ------------------------------------------------------------------------
    // Account Actions (3.3.3 Left Account Flyout)
    // ------------------------------------------------------------------------
    static Status LockScreen() noexcept;
    static Status SignOutSession() noexcept;
    static Status DisconnectRemoteSession() noexcept;
    static void OpenAccountSettingsAsync();
    static void OpenSystemSettingsAsync();

    // ------------------------------------------------------------------------
    // Power Actions (3.3.3 Right Power Flyout)
    // Note: Never passes EWX_FORCE so unsaved-work Shutdown Block Reason UI works natively.
    // ------------------------------------------------------------------------
    [[nodiscard]] static bool EnableShutdownPrivilege() noexcept;

    static Status EnterSleep() noexcept;
    static Status EnterHibernate() noexcept;

    // Default: Hybrid Shutdown (EWX_SHUTDOWN | EWX_HYBRID_SHUTDOWN | EWX_POWEROFF).
    // When full_cold_shutdown (Shift+Click) is true: strips EWX_HYBRID_SHUTDOWN.
    static Status ShutdownSystem(bool full_cold_shutdown = false) noexcept;

    // Default: Standard reboot (EWX_REBOOT).
    // When boot_to_winre (Shift+Click) is true: boots into Windows Recovery Environment (EWX_BOOTOPTIONS).
    static Status RestartSystem(bool boot_to_winre = false) noexcept;

    // Update-aware power actions (InitiateShutdownW with SHUTDOWN_INSTALL_UPDATES, never forced):
    // - Update & Shut down: omits SHUTDOWN_HYBRID so pending updates commit before power-off.
    // - Update & Restart: applies pending updates and restarts (Shift+Click still enters WinRE).
    static Status ShutdownAndInstallUpdates() noexcept;
    static Status RestartAndInstallUpdates(bool boot_to_winre = false) noexcept;
};

} // namespace liteshell::os

namespace liteshell {
using os::BatteryStatusSnapshot;
using os::BatteryVisualState;
using os::PowerAndSession;
using os::UserProfileInfo;
} // namespace liteshell
