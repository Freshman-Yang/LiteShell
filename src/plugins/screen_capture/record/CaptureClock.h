#pragma once

#include "os/pch.h"

#include <cstdint>
#include <mutex>

namespace liteshell::plugins::screen_capture {

// Thread-safe high-resolution QPC session clock shared by video & audio capturers.
// Subtracts paused intervals so all emitted timestamps are strictly continuous.
class CaptureClock {
public:
    CaptureClock() noexcept;

    void Start() noexcept;
    void SetPaused(bool paused) noexcept;

    [[nodiscard]] bool IsStarted() const noexcept;
    [[nodiscard]] bool IsPaused() const noexcept;
    [[nodiscard]] int64_t GetQpcFrequency() const noexcept { return qpc_freq_; }
    [[nodiscard]] int64_t GetActiveQpcTicks() const noexcept;
    [[nodiscard]] int64_t GetActiveTimeHns() const noexcept;
    [[nodiscard]] uint64_t GetActiveMilliseconds() const noexcept;

    [[nodiscard]] static int64_t TicksToHns(int64_t ticks, int64_t freq) noexcept;
    [[nodiscard]] static int64_t AudioFramesToHns(uint64_t frames, uint32_t sample_rate) noexcept;

private:
    mutable std::mutex mutex_;
    int64_t qpc_freq_{1};
    int64_t start_qpc_{0};
    int64_t pause_begin_qpc_{0};
    int64_t accumulated_paused_qpc_{0};
    bool started_{false};
    bool paused_{false};
};

} // namespace liteshell::plugins::screen_capture
