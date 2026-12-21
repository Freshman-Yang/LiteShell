#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Night Light Service (mscms.dll InternalSetDeviceTemperature + GDI fallback)
// ============================================================================

struct NightLightSnapshot {
    bool is_supported = true;
    bool enabled = false;
    int32_t temperature_kelvin = 3690; // 1800..6000 (warm target; 6500 when off)
    int32_t strength_percent = 55;     // 0..100 (0% = 6000K, 100% = 1800K)
    bool schedule_enabled = false;
    int32_t schedule_start_hour = 21;  // 0..23
    int32_t schedule_end_hour = 7;     // 0..23
};

class NightLightService {
public:
    using StateChangedCallback = std::function<void(const NightLightSnapshot&)>;

    static constexpr int32_t kNeutralKelvin = 6500;
    static constexpr int32_t kMinWarmKelvin = 1800;
    static constexpr int32_t kMaxWarmKelvin = 6000;
    static constexpr int32_t kDefaultStrengthPercent = 55;
    static constexpr int32_t kDefaultWarmKelvin = 3690;
    static constexpr int32_t kDefaultScheduleStartHour = 21;
    static constexpr int32_t kDefaultScheduleEndHour = 7;

    NightLightService();
    ~NightLightService() noexcept;

    NightLightService(const NightLightService&) = delete;
    NightLightService& operator=(const NightLightService&) = delete;
    NightLightService(NightLightService&&) = delete;
    NightLightService& operator=(NightLightService&&) = delete;

    // Loads persisted state from HKCU\Software\LiteShell\QuickSettings, starts the worker
    // thread, and gently applies Night Light if previously enabled.
    bool Start(StateChangedCallback cb = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback cb);
    [[nodiscard]] NightLightSnapshot GetSnapshot() const;

    // Toggles Night Light on/off with an optional smooth ~280ms color-temperature transition.
    void SetEnabled(bool enabled, bool animate = true);
    void ToggleEnabled(bool animate = true);

    // Sets warm tint strength in [0, 100] (0% = 6000K, 100% = 1800K).
    // Applies immediately when enabled and persists to registry.
    void SetStrengthPercent(int32_t strength_percent);

    // Enables/disables daily scheduled Night Light and configures [start_hour, end_hour).
    void SetScheduleEnabled(bool enabled);
    void SetScheduleHours(int32_t start_hour, int32_t end_hour);

    // Re-evaluates schedule on system clock/timezone change (WM_TIMECHANGE).
    void OnTimeChanged();

    // Re-applies the active color temperature on display hotplug or resume from sleep
    // (invoke on WM_DISPLAYCHANGE / PBT_APMRESUMEAUTOMATIC).
    void OnDisplayChange();

    [[nodiscard]] static int32_t StrengthPercentToKelvin(int32_t strength_percent) noexcept;
    [[nodiscard]] static int32_t KelvinToStrengthPercent(int32_t kelvin) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::NightLightService;
using os::NightLightSnapshot;
} // namespace liteshell
