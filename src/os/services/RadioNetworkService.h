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

struct WifiNetworkEntry {
    std::wstring ssid;
    uint32_t signal_quality = 0; // 0..100%
    bool is_connected = false;
    bool has_internet = true;
    bool is_secured = false;
    bool has_saved_profile = false;
    bool is_auto_connect = true;
    std::wstring profile_name;
    uint32_t auth_algo = 0;      // DOT11_AUTH_ALGORITHM
    uint32_t cipher_algo = 0;    // DOT11_CIPHER_ALGORITHM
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
    std::wstring wlan_ssid;
    uint32_t wlan_signal_quality = 0; // 0..100% when known
    bool ethernet_connected = false;
    std::vector<ActiveNetworkConnectionEntry> active_connections;

    // Inline Wi-Fi Sub-View State
    bool wifi_scanning = false;
    std::wstring wifi_connecting_ssid;
    std::wstring wifi_status_message;
    bool wifi_status_is_error = false;
    std::wstring wifi_error_ssid;
    bool wifi_auth_failed = false;
    std::vector<WifiNetworkEntry> wifi_networks;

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
        bool auto_connect = true);

    // Lightweight zero-thread, zero-WinRT connectivity monitor for Taskbar network icon.
    void StartLightweightMonitor();
    void RefreshLightweightIfNeeded() noexcept;
    bool DowngradeToLightweightIfIdle() noexcept;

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
        std::optional<std::wstring> password_opt;
        bool auto_connect = true;
        std::wstring passphrase;
        HotspotBand band = HotspotBand::Auto;
    };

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
    std::atomic<uint64_t> last_lightweight_refresh_tick_ms_{0};
    std::atomic<bool> running_{false};
    std::thread worker_thread_;
};

} // namespace liteshell::os

namespace liteshell {
using os::ActiveNetworkConnectionEntry;
using os::HotspotBand;
using os::HotspotClientEntry;
using os::RadioNetworkService;
using os::RadioNetworkSnapshot;
using os::WifiNetworkEntry;
} // namespace liteshell
