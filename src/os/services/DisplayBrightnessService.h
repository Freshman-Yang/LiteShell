#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.4.3 (3) & 3.4.4 Dual-Track Display Brightness Service (WMI + DDC/CI)
// ============================================================================

enum class BrightnessBackend : uint8_t {
    None = 0,
    InternalWmi = 1,
    ExternalDdcCi = 2,
};

struct DisplayBrightnessSnapshot {
    bool is_supported = false;
    BrightnessBackend backend = BrightnessBackend::None;
    int32_t brightness_percent = 100; // 0..100
    bool trigger_osd = false;         // True if change should wake the bottom Mini Brightness OSD
    HMONITOR active_monitor = nullptr;
};

class DisplayBrightnessService {
public:
    using StateChangedCallback = std::function<void(const DisplayBrightnessSnapshot& snapshot)>;

    DisplayBrightnessService();
    ~DisplayBrightnessService() noexcept;

    DisplayBrightnessService(const DisplayBrightnessService&) = delete;
    DisplayBrightnessService& operator=(const DisplayBrightnessService&) = delete;
    DisplayBrightnessService(DisplayBrightnessService&&) = delete;
    DisplayBrightnessService& operator=(DisplayBrightnessService&&) = delete;

    // Starts the background WMI + DDC/CI brightness worker and subscribes to WmiMonitorBrightnessEvent.
    bool Start(StateChangedCallback on_state_changed = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback callback);
    [[nodiscard]] DisplayBrightnessSnapshot GetSnapshot() const;

    [[nodiscard]] bool IsSupported() const noexcept;
    [[nodiscard]] int32_t GetBrightnessPercent() const noexcept;

    // Binds the target monitor (e.g. the monitor where Quick Settings Flyout was invoked).
    void SetTargetMonitor(HMONITOR monitor);

    // Optimistically updates cached brightness and schedules a throttle-coalesced hardware write.
    // Pass suppressOsd = true (default for UI slider/wheel) to suppress redundant Mini OSD popups.
    void SetBrightnessPercent(
        int32_t brightness_percent,
        bool suppressOsd = true,
        HMONITOR target_monitor = nullptr);

    // Steps brightness by delta_percent (e.g. +10 / -10 from hotkey) and optionally triggers Mini OSD.
    void StepBrightness(
        int32_t delta_percent,
        bool suppressOsd = false,
        HMONITOR target_monitor = nullptr);

    // Releases cached DDC/CI physical monitor handles via DestroyPhysicalMonitors and re-probes
    // hardware capabilities (invoke on WM_DISPLAYCHANGE or power resume).
    void OnDisplayChange();
    void RefreshStateAsync();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::BrightnessBackend;
using os::DisplayBrightnessService;
using os::DisplayBrightnessSnapshot;
} // namespace liteshell
