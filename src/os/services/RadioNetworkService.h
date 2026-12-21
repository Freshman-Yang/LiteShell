#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.4.3 (2) Radio & Network Control Snapshot & Service (WLAN / Ethernet / Hotspot)
// ============================================================================

struct ActiveNetworkConnectionEntry {
    std::wstring name;
    bool has_internet = false;

    bool operator==(const ActiveNetworkConnectionEntry&) const = default;
};

enum class NetworkAdapterKind : uint8_t {
    Other = 0,
    Ethernet,
    Wifi,
    VirtualTun,
};

struct NetworkAdapterEntry {
    std::wstring alias;
    std::wstring description;
    std::wstring adapter_guid;
    std::wstring ipv4_address;
    NetworkAdapterKind kind = NetworkAdapterKind::Other;
    bool admin_enabled = true;
    bool is_connected = false;
    bool has_internet = false;
    uint64_t link_speed_mbps = 0;

    bool operator==(const NetworkAdapterEntry&) const = default;
};

struct WifiProfileSecretResult {
    bool ok = false;
    bool uac_cancelled = false;
    bool is_open = false;
    bool is_enterprise = false;
    bool is_hidden = false;
    std::wstring profile_name;
    std::wstring ssid;
    std::wstring auth_type; // e.g. L"WPA", L"WEP", L"nopass"
    std::wstring auth_display;
    std::wstring password;
};

enum class HiddenWifiSecurity : uint8_t {
    Wpa2Personal = 0,
    Wpa3Personal = 1,
    Open = 2,
};

enum class WifiNetworkCategory : uint8_t {
    Unknown = 0,
    Public = 1,
    Private = 2,
    DomainAuthenticated = 3,
};

struct WifiNetworkEntry {
    std::wstring ssid;
    uint32_t signal_quality = 0; // 0..100%
    bool is_connected = false;
    bool has_internet = true;
    bool is_secured = false;
    bool is_enterprise = false;
    bool has_saved_profile = false;
    bool is_auto_connect = true;
    std::wstring profile_name;
    uint32_t auth_algo = 0;      // DOT11_AUTH_ALGORITHM
    uint32_t cipher_algo = 0;    // DOT11_CIPHER_ALGORITHM
};

struct SavedWifiProfileEntry {
    std::wstring profile_name;
    std::wstring ssid;
    bool is_auto_connect = true;
    bool is_hidden = false;
    bool is_group_policy = false;
    std::wstring auth_display;

    bool operator==(const SavedWifiProfileEntry&) const = default;
};

struct WifiConnectionDetails {
    std::wstring ssid;
    std::wstring profile_name;
    std::wstring adapter_guid;
    WifiNetworkCategory network_category = WifiNetworkCategory::Unknown;
    bool is_metered = false;
    bool metered_known = false;
    std::wstring protocol_text;
    std::wstring band_text;
    uint32_t channel = 0;
    uint32_t rx_rate_mbps = 0;
    uint32_t tx_rate_mbps = 0;
    std::wstring security_text;
    std::wstring ipv4_address;
    std::wstring ipv6_address;
    std::wstring gateway;
    std::wstring dns_servers;
    std::wstring mac_address;

    bool operator==(const WifiConnectionDetails&) const = default;
};

enum class HotspotBand : uint8_t {
    Auto = 0,       // TetheringWiFiBand::Auto
    Band2_4GHz = 1, // TetheringWiFiBand::TwoPointFourGigahertz
    Band5GHz = 2,   // TetheringWiFiBand::FiveGigahertz
    Band6GHz = 3,   // TetheringWiFiBand::SixGigahertz
};

struct HotspotClientEntry {
    std::wstring device_name;
    std::wstring ip_address;
    std::wstring mac_address;

    bool operator==(const HotspotClientEntry&) const = default;
};

struct RadioNetworkSnapshot {
    // WLAN & Wired Connectivity State
    bool wlan_supported = false;
    bool wlan_enabled = false;
    bool wlan_connected = false;
    bool wlan_has_internet = false;
    bool wlan_captive_portal = false;
    std::wstring wlan_captive_portal_url;
    std::wstring wlan_ssid;
    uint32_t wlan_signal_quality = 0; // 0..100% when known
    bool ethernet_connected = false;
    bool ethernet_has_internet = false;
    std::vector<ActiveNetworkConnectionEntry> active_connections;
    std::vector<NetworkAdapterEntry> network_adapters;

    // Inline Wi-Fi Sub-View State
    bool wifi_scanning = false;
    bool wifi_location_permission_denied = false;
    std::wstring wifi_connecting_ssid;
    std::wstring wifi_status_message;
    bool wifi_status_is_error = false;
    std::wstring wifi_error_ssid;
    bool wifi_auth_failed = false;
    std::vector<WifiNetworkEntry> wifi_networks;
    std::vector<SavedWifiProfileEntry> saved_wifi_profiles;
    WifiConnectionDetails wifi_connection_details;

    // Mobile Hotspot State
    bool hotspot_supported = false;
    bool hotspot_enabled = false;
    bool hotspot_busy = false;
    uint32_t hotspot_client_count = 0;
    uint32_t hotspot_max_client_count = 8;
    std::wstring hotspot_ssid;
    std::wstring hotspot_passphrase;
    HotspotBand hotspot_band = HotspotBand::Auto;
    std::vector<HotspotBand> hotspot_supported_bands;
    std::vector<HotspotClientEntry> hotspot_clients;
    std::wstring hotspot_status_message;
    bool hotspot_status_is_error = false;

    // System Airplane Mode State
    bool airplane_mode_supported = false;
    bool airplane_mode_enabled = false;
    bool airplane_mode_busy = false;

    // Dynamic Pill-Tile bottom text labels following 3.4.3 (2) specification:
    [[nodiscard]] std::wstring GetWlanDisplayLabel() const {
        if (wlan_enabled && wlan_connected && !wlan_ssid.empty()) {
            return wlan_ssid;
        }
        return std::wstring(Tr(StringId::QuickSettingsWlan));
    }

    [[nodiscard]] std::wstring GetHotspotDisplayLabel() const {
        if (hotspot_enabled) {
            const uint32_t max_c = (hotspot_max_client_count > 0) ? hotspot_max_client_count : 8;
            std::wstring base = hotspot_ssid.empty()
                ? std::wstring(Tr(StringId::QuickSettingsHotspot))
                : hotspot_ssid;
            if (base.size() > 9) {
                base.resize(8);
                base.push_back(L'\u2026');
            }
            return std::format(L"{} ({}/{})", base, hotspot_client_count, max_c);
        }
        return std::wstring(Tr(StringId::QuickSettingsHotspot));
    }
};

class RadioNetworkService {
public:
    using StateChangedCallback = std::function<void(const RadioNetworkSnapshot& snapshot)>;

    RadioNetworkService();
    ~RadioNetworkService() noexcept;

    RadioNetworkService(const RadioNetworkService&) = delete;
    RadioNetworkService& operator=(const RadioNetworkService&) = delete;
    RadioNetworkService(RadioNetworkService&&) = delete;
    RadioNetworkService& operator=(RadioNetworkService&&) = delete;

    // Pure XML escaping & WLAN Profile XML builder helpers (unit-testable)
    [[nodiscard]] static std::wstring EscapeXmlText(std::wstring_view raw);
    [[nodiscard]] static std::wstring BuildWlanProfileXml(
        std::wstring_view ssid,
        std::optional<std::wstring_view> password_opt = std::nullopt,
        uint32_t auth_algo = 7,    // DOT11_AUTH_ALGO_RSNA_PSK (WPA2PSK)
        uint32_t cipher_algo = 4,  // DOT11_CIPHER_ALGO_CCMP (AES)
        bool auto_connect = true,
        bool is_hidden = false);

    // One-shot elevated helper entry invoked via `LiteShell.Host.exe --net-apply ...`.
    [[nodiscard]] static int ExecuteElevatedNetApplyCommand(int argc, wchar_t** argv) noexcept;

    // Lightweight zero-thread, event-driven connectivity monitor for Taskbar network icon
    // (uses on-demand WinRT NetworkInformation SSID lookup only when WLAN is connected,
    // without spawning a worker thread or subscribing to WinRT radio/network events).
    void StartLightweightMonitor();
    void RefreshLightweightIfNeeded() noexcept;
    bool DowngradeToLightweightIfIdle() noexcept;

    // Prevents DowngradeToLightweightIfIdle() while a caller (e.g. Settings Network tab) is open.
    void AcquireFullModeHold() noexcept;
    void ReleaseFullModeHold() noexcept;

    // Starts full background MTA monitoring of WLAN, Ethernet, and Mobile Hotspot states.
    bool Start(StateChangedCallback callback = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback callback);
    [[nodiscard]] RadioNetworkSnapshot GetSnapshot() const;

    // Asynchronous state queries & toggles (executed on background MTA thread, never blocking UI).
    void RequestRefreshAsync();

    void SetWlanEnabledAsync(bool enabled);
    void ToggleWlanAsync();
    void ScanWifiNetworksAsync();
    void ConnectWifiNetworkAsync(
        std::wstring ssid,
        std::optional<std::wstring> password_opt = std::nullopt,
        bool auto_connect = true);
    void ConnectHiddenWifiNetworkAsync(
        std::wstring ssid,
        std::optional<std::wstring> password_opt,
        HiddenWifiSecurity security = HiddenWifiSecurity::Wpa2Personal,
        bool auto_connect = true);
    void ConnectEnterpriseWifiNetworkAsync(
        std::wstring ssid,
        std::wstring username,
        std::wstring password,
        bool auto_connect = true);
    void SetWifiProfileAutoConnectAsync(
        std::wstring profile_name,
        bool auto_connect);
    void ProbeCaptivePortalAsync();
    void RefreshConnectionDetailsAsync();
    void SetWifiNetworkCategoryAsync(
        std::wstring adapter_guid,
        WifiNetworkCategory target_category);
    void SetWifiMeteredAsync(
        std::wstring profile_name,
        bool metered,
        std::wstring adapter_guid = {});
    void SetNetworkAdapterEnabledAsync(
        std::wstring adapter_alias,
        bool enable,
        std::function<void(bool ok, bool uac_cancelled)> on_done = nullptr);
    void QueryWifiProfilePasswordAsync(
        std::wstring profile_name,
        std::function<void(WifiProfileSecretResult)> on_done);
    void ForgetWifiNetworkAsync(std::wstring ssid);
    void DisconnectWifiAsync();

    void SetHotspotEnabledAsync(bool enabled);
    void ToggleHotspotAsync();
    void ConfigureHotspotAsync(std::wstring ssid, std::wstring passphrase, HotspotBand band);

    void ToggleAirplaneModeAsync();
    void SetAirplaneModeEnabledAsync(bool enabled);

private:
    enum class ActionType : uint8_t {
        Refresh = 0,
        SetWlanOn,
        SetWlanOff,
        ToggleWlan,
        ScanWifi,
        ConnectWifi,
        ConnectHiddenWifi,
        ConnectEnterpriseWifi,
        SetWifiProfileAutoConnect,
        ProbeCaptivePortal,
        RefreshConnectionDetails,
        SetWifiNetworkCategory,
        SetWifiMetered,
        ForgetWifi,
        DisconnectWifi,
        SetHotspotOn,
        SetHotspotOff,
        ToggleHotspot,
        ConfigureHotspot,
        SetAirplaneModeOn,
        SetAirplaneModeOff,
        ToggleAirplaneMode,
    };

    struct QueuedCommand {
        ActionType type = ActionType::Refresh;
        std::wstring ssid;
        std::wstring username;
        std::wstring adapter_guid;
        std::optional<std::wstring> password_opt;
        HiddenWifiSecurity hidden_security = HiddenWifiSecurity::Wpa2Personal;
        WifiNetworkCategory target_category = WifiNetworkCategory::Public;
        bool metered = false;
        bool auto_connect = true;
        std::wstring passphrase;
        HotspotBand band = HotspotBand::Auto;
    };

    void EnqueueCommandEnsureRunning(QueuedCommand cmd);
    void RefreshLightweightConnectivity() noexcept;
    void StopLightweightMonitor() noexcept;

    struct SharedQueue;
    std::shared_ptr<SharedQueue> queue_;

    mutable std::mutex state_mutex_;
    RadioNetworkSnapshot current_snapshot_;
    bool has_full_probe_completed_{false};
    StateChangedCallback state_changed_callback_;

    HANDLE lightweight_ip_notify_handle_{nullptr};
    HKEY lightweight_airplane_reg_key_{nullptr};
    HANDLE lightweight_airplane_reg_event_{nullptr};
    HANDLE lightweight_airplane_wait_handle_{nullptr};
    PTP_TIMER lightweight_ncsi_retry_timer_{nullptr};
    std::atomic<uint8_t> lightweight_ncsi_retry_count_{0};
    std::atomic<uint64_t> last_lightweight_refresh_tick_ms_{0};
    std::atomic<int32_t> full_mode_hold_count_{0};
    std::atomic<int32_t> elevated_op_in_flight_{0};
    std::shared_ptr<std::atomic<bool>> service_alive_;
    std::atomic<bool> running_{false};
    std::thread worker_thread_;
};

} // namespace liteshell::os

namespace liteshell {
using os::ActiveNetworkConnectionEntry;
using os::HiddenWifiSecurity;
using os::HotspotBand;
using os::HotspotClientEntry;
using os::NetworkAdapterEntry;
using os::NetworkAdapterKind;
using os::RadioNetworkService;
using os::RadioNetworkSnapshot;
using os::SavedWifiProfileEntry;
using os::WifiConnectionDetails;
using os::WifiNetworkCategory;
using os::WifiNetworkEntry;
using os::WifiProfileSecretResult;
} // namespace liteshell
