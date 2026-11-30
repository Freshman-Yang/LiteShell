#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Keep Awake Service (Modern Standby-safe Win32 Power Requests + PTP_TIMER)
// - Strictly decoupled from L2 EventBus; notifies upward solely via callback.
// - Thread-agnostic PowerCreateRequest/PowerSetRequest backend (S0ix + S3).
// - Zero dedicated background thread: uses a single Win32 threadpool timer.
// - Persists only Indefinite mode and KeepScreenOn under HKCU QuickSettings.
// ============================================================================

enum class KeepAwakeMode : uint8_t {
    Off        = 0,
    Indefinite = 1,
    Interval   = 2,
};

struct KeepAwakeSnapshot {
    KeepAwakeMode mode = KeepAwakeMode::Off;
    bool keep_screen_on = true;
    uint32_t total_minutes = 0;       // For Interval mode (e.g., 30, 60, 120)
    uint32_t remaining_minutes = 0;   // Rounded up remaining minutes for Interval mode
    [[nodiscard]] bool IsActive() const noexcept { return mode != KeepAwakeMode::Off; }
};

class KeepAwakeService {
public:
    using StateChangedCallback = std::function<void(const KeepAwakeSnapshot&)>;

    static constexpr uint32_t kMinIntervalMinutes = 1;
    static constexpr uint32_t kMaxIntervalMinutes = 1440;

    KeepAwakeService();
    ~KeepAwakeService() noexcept;

    KeepAwakeService(const KeepAwakeService&) = delete;
    KeepAwakeService& operator=(const KeepAwakeService&) = delete;
    KeepAwakeService(KeepAwakeService&&) = delete;
    KeepAwakeService& operator=(KeepAwakeService&&) = delete;

    bool Start(StateChangedCallback cb = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback cb);
    [[nodiscard]] KeepAwakeSnapshot GetSnapshot() const;

    void ToggleIndefinite();
    void SetOff();
    void SetIndefinite();
    void SetIntervalMinutes(uint32_t minutes);
    void SetKeepScreenOn(bool keep_screen_on);
    void RefreshRemainingTime();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::KeepAwakeMode;
using os::KeepAwakeService;
using os::KeepAwakeSnapshot;
} // namespace liteshell
