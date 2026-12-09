#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Orthogonal Bluetooth Control, Discovery, Pairing & Battery Service (L1)
// - Strictly decoupled from L2 EventBus; notifies upward solely via callback.
// - Lazy-started on first Quick Settings open; active inquiry runs only while
//   BluetoothSubView is visible to avoid background battery & audio stutter.
// ============================================================================

enum class BluetoothDeviceCategory : uint8_t {
    Other    = 0,
    Audio    = 1,
    Keyboard = 2,
    Mouse    = 3,
    Input    = 4,
    Phone    = 5,
    Computer = 6,
};

enum class BluetoothPairingMode : uint8_t {
    None            = 0,
    ConfirmPinMatch = 1, // Compare 6-digit PIN on PC and peripheral -> Accept / Cancel
    DisplayPin      = 2, // Display PIN for user to type on Bluetooth keyboard + Enter
    ProvidePin      = 3, // User enters PIN string (e.g. 0000 / 1234) -> Accept(pin) / Cancel
};

struct BluetoothPairingPrompt {
    uint64_t request_id = 0;
    BluetoothPairingMode mode = BluetoothPairingMode::None;
    std::wstring device_id;
    std::wstring device_name;
    std::wstring pin_text;

    [[nodiscard]] bool IsActive() const noexcept {
        return request_id != 0 && mode != BluetoothPairingMode::None;
    }
};

enum class BluetoothBatteryRole : uint8_t {
    Primary       = 0,
    Left          = 1,
    Right         = 2,
    Case          = 3,
    Supplementary = 4,
    Internal      = 5,
    Custom        = 6,
};

enum class BluetoothChargingState : uint8_t {
    Unknown     = 0,
    NotCharging = 1,
    Charging    = 2,
    Full        = 3,
};

struct BluetoothBatteryReading {
    BluetoothBatteryRole role = BluetoothBatteryRole::Primary;
    uint8_t percent = 0; // 0..100
    BluetoothChargingState charging = BluetoothChargingState::Unknown;
    std::wstring custom_label; // Used when role == Custom (from GATT 0x2901 / 0x2904 / PnP)

    [[nodiscard]] bool operator==(const BluetoothBatteryReading&) const noexcept = default;
};

enum class BluetoothAudioProfileFlags : uint8_t {
    None    = 0,
    Music   = 1u << 0, // A2DP / LE Audio render
    Voice   = 1u << 1, // HFP / HSP / LE Audio capture
    LeAudio = 1u << 2, // Bluetooth LE Audio active endpoint
};

[[nodiscard]] constexpr BluetoothAudioProfileFlags operator|(
    BluetoothAudioProfileFlags a,
    BluetoothAudioProfileFlags b) noexcept {
    return static_cast<BluetoothAudioProfileFlags>(
        static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr BluetoothAudioProfileFlags operator&(
    BluetoothAudioProfileFlags a,
    BluetoothAudioProfileFlags b) noexcept {
    return static_cast<BluetoothAudioProfileFlags>(
        static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

constexpr BluetoothAudioProfileFlags& operator|=(
    BluetoothAudioProfileFlags& a,
    BluetoothAudioProfileFlags b) noexcept {
    a = a | b;
    return a;
}

[[nodiscard]] constexpr bool HasBluetoothAudioProfile(
    BluetoothAudioProfileFlags flags,
    BluetoothAudioProfileFlags test) noexcept {
    return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(test)) != 0;
}

struct BluetoothDeviceEntry {
    std::wstring id;                        // Canonical UI key (MAC "AA:BB:..." or fallback ID)
    std::wstring primary_aep_id;            // Primary WinRT AssociationEndpoint ID
    std::vector<std::wstring> all_aep_ids;  // All merged Classic + BLE AEP IDs for clean unpairing
    std::wstring name;
    uint64_t address = 0;                   // 48-bit Bluetooth MAC (0 if unknown)
    GUID container_id{};                    // PnP ContainerId (links Classic + BLE + Audio + Battery)
    bool is_paired = false;
    bool can_pair = false;
    bool is_connected = false;
    bool is_ble_only = false;
    bool has_classic = false;
    bool has_ble = false;
    BluetoothDeviceCategory category = BluetoothDeviceCategory::Other;
    std::optional<uint8_t> battery_percent; // Canonical summary 0..100 when reported; nullopt otherwise
    std::vector<BluetoothBatteryReading> batteries; // Structured multi-battery readings (PnP + BLE BAS v1.0/v1.1)
    BluetoothAudioProfileFlags audio_profiles = BluetoothAudioProfileFlags::None;
    int16_t rssi = -127;
    std::vector<std::wstring> com_ports;    // Virtual Bluetooth COM ports (e.g. "COM4", "COM5")

    [[nodiscard]] constexpr bool IsHostPeer() const noexcept {
        return category == BluetoothDeviceCategory::Phone ||
               category == BluetoothDeviceCategory::Computer;
    }

    [[nodiscard]] constexpr bool CanManualConnect() const noexcept {
        return !IsHostPeer();
    }

    [[nodiscard]] bool HasMultiBattery() const noexcept {
        return batteries.size() > 1;
    }

    [[nodiscard]] bool IsAnyBatteryCharging() const noexcept {
        for (const auto& b : batteries) {
            if (b.charging == BluetoothChargingState::Charging) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<uint8_t> ResolveSummaryBatteryPercent() const noexcept {
        if (!batteries.empty()) {
            std::optional<uint8_t> min_active;
            std::optional<uint8_t> min_all;
            for (const auto& b : batteries) {
                const uint8_t pct = (std::min)(uint8_t{100}, b.percent);
                if (!min_all.has_value() || pct < *min_all) {
                    min_all = pct;
                }
                if (b.role != BluetoothBatteryRole::Case) {
                    if (!min_active.has_value() || pct < *min_active) {
                        min_active = pct;
                    }
                }
            }
            return min_active.has_value() ? min_active : min_all;
        }
        return battery_percent;
    }
};

struct BluetoothSnapshot {
    bool supported = false;
    bool enabled = false;
    bool radio_busy = false;
    bool scanning = false;
    bool discoverable = false;
    bool pairing_in_progress = false;
    bool connected = false;
    uint32_t connected_count = 0;
    std::wstring local_adapter_name;
    std::wstring primary_connected_name;
    std::optional<uint8_t> primary_connected_battery_percent;
    bool primary_connected_charging = false;
    BluetoothAudioProfileFlags primary_connected_audio_profiles = BluetoothAudioProfileFlags::None;
    std::vector<BluetoothBatteryReading> primary_connected_batteries;

    std::wstring busy_device_id;
    std::wstring busy_action_text;
    std::wstring status_message;

    BluetoothPairingPrompt pairing_prompt{};
    std::vector<BluetoothDeviceEntry> devices;

    [[nodiscard]] std::wstring GetTileDisplayLabel() const {
        if (enabled && connected && !primary_connected_name.empty()) {
            if (connected_count > 1) {
                return std::format(L"{} (+{})", primary_connected_name, connected_count - 1);
            }
            return primary_connected_name;
        }
        return std::wstring(Tr(StringId::QuickSettingsBluetooth));
    }
};

class BluetoothService {
public:
    using StateChangedCallback = std::function<void(const BluetoothSnapshot& snapshot)>;

    BluetoothService();
    ~BluetoothService() noexcept;

    BluetoothService(const BluetoothService&) = delete;
    BluetoothService& operator=(const BluetoothService&) = delete;
    BluetoothService(BluetoothService&&) = delete;
    BluetoothService& operator=(BluetoothService&&) = delete;

    bool Start(StateChangedCallback callback = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback callback);
    [[nodiscard]] BluetoothSnapshot GetSnapshot() const;

    // Lightweight refresh of radio state, paired devices, connection status & battery
    void RequestRefreshAsync();

    // Radio power control
    void SetEnabledAsync(bool enabled);
    void ToggleEnabledAsync();

    // Active discovery lifecycle: enabled ONLY while BluetoothSubView is visible
    void SetDiscoveryActive(bool active);
    void RestartDiscoveryScanAsync();

    // Per-device actions (single-flight guarded on background MTA worker)
    void ConnectDeviceAsync(std::wstring device_id);
    void DisconnectDeviceAsync(std::wstring device_id);
    void PairDeviceAsync(std::wstring device_id);
    void UnpairDeviceAsync(std::wstring device_id);

    // Pairing modal responses from UI thread
    void SubmitPairingResponse(uint64_t request_id, bool accept, std::wstring pin = {});
    void CancelActivePairing();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::BluetoothAudioProfileFlags;
using os::BluetoothBatteryReading;
using os::BluetoothBatteryRole;
using os::BluetoothChargingState;
using os::BluetoothDeviceCategory;
using os::BluetoothDeviceEntry;
using os::BluetoothPairingMode;
using os::BluetoothPairingPrompt;
using os::BluetoothService;
using os::BluetoothSnapshot;
using os::HasBluetoothAudioProfile;
} // namespace liteshell
