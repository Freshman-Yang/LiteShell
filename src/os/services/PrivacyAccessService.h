#pragma once

#include "os/pch.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace liteshell::os {

enum class PrivacyCapability : uint8_t {
    Location = 0,
    Microphone = 1,
    Camera = 2,
    Count = 3,
};

enum class PrivacyConsentValue : uint8_t {
    Unknown = 0,
    Allow = 1,
    Deny = 2,
    Prompt = 3,
};

struct PrivacyActiveApp {
    uint32_t process_id = 0;
    std::wstring display_name;

    [[nodiscard]] bool operator==(const PrivacyActiveApp& other) const noexcept = default;
};

struct PrivacyUsageSnapshot {
    static constexpr size_t kCapCount = static_cast<size_t>(PrivacyCapability::Count);
    std::array<std::vector<PrivacyActiveApp>, kCapCount> active_apps{};

    [[nodiscard]] const std::vector<PrivacyActiveApp>& ActiveApps(
        PrivacyCapability cap) const noexcept {
        return active_apps[static_cast<size_t>(cap)];
    }

    [[nodiscard]] bool IsActive(PrivacyCapability cap) const noexcept {
        return !active_apps[static_cast<size_t>(cap)].empty();
    }

    [[nodiscard]] bool HasAnyActive() const noexcept {
        return IsActive(PrivacyCapability::Location) ||
               IsActive(PrivacyCapability::Microphone) ||
               IsActive(PrivacyCapability::Camera);
    }

    [[nodiscard]] bool operator==(const PrivacyUsageSnapshot& other) const noexcept = default;
};

struct PrivacyRecentApp {
    std::wstring display_name;
    SYSTEMTIME last_seen_local{};
    bool is_active = false;
};

struct PrivacyRecentSnapshot {
    static constexpr size_t kCapCount = static_cast<size_t>(PrivacyCapability::Count);
    static constexpr size_t kMaxRecentPerCap = 5;
    std::array<std::vector<PrivacyRecentApp>, kCapCount> recent_apps{};

    [[nodiscard]] const std::vector<PrivacyRecentApp>& RecentApps(
        PrivacyCapability cap) const noexcept {
        return recent_apps[static_cast<size_t>(cap)];
    }
};

struct PrivacyAppConsentItem {
    std::wstring package_family_name;
    std::wstring display_name;
    PrivacyConsentValue value = PrivacyConsentValue::Unknown;
    bool locked_by_policy = false;
};

struct PrivacyCapabilityConsent {
    PrivacyCapability capability = PrivacyCapability::Location;
    bool queried = false;
    PrivacyConsentValue system_global = PrivacyConsentValue::Unknown;
    bool system_locked_by_policy = false;
    PrivacyConsentValue user_global = PrivacyConsentValue::Unknown;
    bool user_locked_by_policy = false;
    PrivacyConsentValue non_packaged = PrivacyConsentValue::Unknown;
    bool non_packaged_locked_by_policy = false;
    std::vector<PrivacyAppConsentItem> app_consents;
};

struct PrivacyConsentSnapshot {
    static constexpr size_t kCapCount = static_cast<size_t>(PrivacyCapability::Count);
    bool queried = false;
    bool storage_hardened_wave2 = false;
    bool user_writes_allowed = false;
    bool app_writes_require_elevation = false;
    std::array<PrivacyCapabilityConsent, kCapCount> capabilities{};

    [[nodiscard]] const PrivacyCapabilityConsent& Get(PrivacyCapability cap) const noexcept {
        return capabilities[static_cast<size_t>(cap)];
    }
};

struct PrivacyOpResult {
    bool ok = false;
    bool user_cancelled = false;
    bool access_denied = false;
    int32_t error_code = 0;
};

// ============================================================================
// PrivacyAccessService (L1 OS Service)
// - Zero-polling real-time Location / Microphone / Camera usage monitoring
//   via Windows CapabilityAccessManager WNF + WinRT CapabilityUsage (with
//   CoreAudio capture session fallback for microphone).
// - On-demand consent snapshot reader and adaptive writer:
//     * System-wide toggle via on-demand UAC (--privacy-op set-system).
//     * User / Desktop (NonPackaged) / Per-app toggles direct Medium-IL on
//       Win11 24H2 (unhardened), automatically degrading to read-only on
//       Win11 26H2 CAM_Hardening_Wave2.
// ============================================================================

class PrivacyAccessService {
public:
    using UsageChangedCallback = std::function<void(const PrivacyUsageSnapshot&)>;
    using ConsentChangedCallback = std::function<void()>;

    PrivacyAccessService();
    ~PrivacyAccessService() noexcept;

    PrivacyAccessService(const PrivacyAccessService&) = delete;
    PrivacyAccessService& operator=(const PrivacyAccessService&) = delete;

    void Start();
    void Stop() noexcept;

    void SetUsageChangedCallback(UsageChangedCallback cb);
    void SetConsentChangedCallback(ConsentChangedCallback cb);

    [[nodiscard]] PrivacyUsageSnapshot GetUsageSnapshot() const;
    [[nodiscard]] PrivacyRecentSnapshot GetRecentSnapshot() const;

    // On-demand synchronous queries/mutations — call from MTA worker thread.
    [[nodiscard]] static PrivacyConsentSnapshot QueryConsentSnapshot() noexcept;
    [[nodiscard]] static PrivacyOpResult SetSystemGlobalConsent(
        PrivacyCapability cap,
        bool allow) noexcept;
    [[nodiscard]] static PrivacyOpResult SetUserGlobalConsent(
        PrivacyCapability cap,
        bool allow) noexcept;
    [[nodiscard]] static PrivacyOpResult SetNonPackagedConsent(
        PrivacyCapability cap,
        bool allow) noexcept;
    [[nodiscard]] static PrivacyOpResult SetAppConsent(
        PrivacyCapability cap,
        const std::wstring& package_family_name,
        bool allow) noexcept;

    // Elevated child helper entry point (--privacy-op ...)
    [[nodiscard]] static int ExecuteElevatedPrivacyOpCommand(
        int argc,
        LPWSTR* argv) noexcept;

    [[nodiscard]] static const wchar_t* CapabilityApiName(PrivacyCapability cap) noexcept;

    // Marks an intentional user-initiated WLAN UI query (WlanGetAvailableNetworkList /
    // WlanGetNetworkBssList / WlanQueryInterface current_connection) that Win11 24H2+
    // attributes to the process's "location" capability for ~5s. Suppresses self-PID
    // location reporting only within that transient window.
    static void NotifyExpectedSelfWlanLocationAccess() noexcept;

private:
    static constexpr size_t kCapCount = static_cast<size_t>(PrivacyCapability::Count);

    struct WnfContext {
        PrivacyAccessService* self = nullptr;
        bool is_access_change = false;
    };

    static LONG NTAPI OnWnfNotification(
        uint64_t state_name,
        uint32_t change_stamp,
        void* type_id,
        void* callback_context,
        const void* buffer,
        uint32_t length) noexcept;

    void SignalUsageRefresh() noexcept;
    void SignalConsentChanged() noexcept;
    void WorkerLoop() noexcept;
    [[nodiscard]] static PrivacyUsageSnapshot QueryUsageSnapshotMta() noexcept;

    void UpdateRecentLocked(
        const PrivacyUsageSnapshot& prev,
        const PrivacyUsageSnapshot& next) noexcept;

    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> usage_dirty_{false};
    std::atomic<bool> consent_dirty_{false};

    HANDLE wake_event_{nullptr};
    std::thread worker_thread_;

    std::array<void*, kCapCount> usage_wnf_subs_{};
    std::array<void*, kCapCount> access_wnf_subs_{};
    WnfContext usage_wnf_ctx_{};
    WnfContext access_wnf_ctx_{};

    mutable std::mutex state_mutex_;
    PrivacyUsageSnapshot cached_usage_{};
    PrivacyRecentSnapshot cached_recent_{};
    UsageChangedCallback usage_changed_cb_;
    ConsentChangedCallback consent_changed_cb_;
};

} // namespace liteshell::os
