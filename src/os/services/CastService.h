#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Wireless Display / Miracast & InfraCast Control & Discovery Service (L1)
// - Strictly decoupled from L2 EventBus; notifies upward solely via callback.
// - Zero background cost when idle: active AEP DevQuery runs ONLY between
//   StartDiscovery() and StopDiscovery() (while CastSubView is visible).
// - Dynamically loads WFDSConMgr.dll (System32) so missing exports never crash.
// ============================================================================

enum class CastSessionState : uint8_t {
    Disconnected = 0,
    Connecting,
    Connected,
    Disconnecting,
    Error,
};

enum class CastCeremonyKind : uint8_t {
    None = 0,
    PinDisplay,
    PinEntry,
    PushButton,
};

struct CastDeviceEntry {
    std::wstring aep_id;
    std::wstring display_name;
    bool is_infra_cast = false;
    bool is_paired = false;
    bool is_connected = false;
    bool is_connecting = false;
};

struct CastSnapshot {
    bool is_supported = false;
    bool is_scanning = false;
    CastSessionState session_state = CastSessionState::Disconnected;
    std::wstring active_aep_id;
    std::wstring active_device_name;
    bool uibc_supported = false;
    bool uibc_enabled = false;
    CastCeremonyKind ceremony_kind = CastCeremonyKind::None;
    std::wstring ceremony_pin;
    std::wstring status_message;
    bool status_is_error = false;
    std::vector<CastDeviceEntry> devices;
};

class CastService {
public:
    using StateChangedCallback = std::function<void(const CastSnapshot&)>;

    CastService();
    ~CastService() noexcept;

    CastService(const CastService&) = delete;
    CastService& operator=(const CastService&) = delete;
    CastService(CastService&&) = delete;
    CastService& operator=(CastService&&) = delete;

    bool Start(StateChangedCallback cb = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback cb);
    [[nodiscard]] CastSnapshot GetSnapshot() const;

    void StartDiscovery();
    void StopDiscovery();
    void RefreshActiveSessionsAsync();
    void ConnectDeviceAsync(std::wstring aep_id, std::wstring display_name);
    void DisconnectActiveSessionAsync();
    void SubmitCeremonyPinAsync(std::wstring pin_text);
    void SetAllowRemoteInputAsync(bool allow);

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::CastCeremonyKind;
using os::CastDeviceEntry;
using os::CastService;
using os::CastSessionState;
using os::CastSnapshot;
} // namespace liteshell
