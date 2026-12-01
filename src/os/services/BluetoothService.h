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
    std::optional<uint8_t> battery_percent; // 0..100 when reported; nullopt otherwise
    int16_t rssi = -127;
    std::vector<std::wstring> com_ports;    // Virtual Bluetooth COM ports (e.g. "COM4", "COM5")

    [[nodiscard]] constexpr bool IsHostPeer() const noexcept {
        return category == BluetoothDeviceCategory::Phone ||
               category == BluetoothDeviceCategory::Computer;
    }

    [[nodiscard]] constexpr bool CanManualConnect() const noexcept {
        return !IsHostPeer();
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
using os::BluetoothDeviceCategory;
using os::BluetoothDeviceEntry;
using os::BluetoothPairingMode;
using os::BluetoothPairingPrompt;
using os::BluetoothService;
using os::BluetoothSnapshot;
} // namespace liteshell
