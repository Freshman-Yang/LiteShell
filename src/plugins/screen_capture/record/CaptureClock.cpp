#include "os/pch.h"
#include "plugins/screen_capture/record/CaptureClock.h"

namespace liteshell::plugins::screen_capture {

namespace {

[[nodiscard]] int64_t QueryQpcNow() noexcept {
    LARGE_INTEGER now{};
    ::QueryPerformanceCounter(&now);
    return now.QuadPart;
}

} // namespace

CaptureClock::CaptureClock() noexcept {
    LARGE_INTEGER freq{};
    if (::QueryPerformanceFrequency(&freq) != FALSE && freq.QuadPart > 0) {
        qpc_freq_ = freq.QuadPart;
    }
}

void CaptureClock::Start() noexcept {
    std::scoped_lock lock(mutex_);
    start_qpc_ = QueryQpcNow();
    pause_begin_qpc_ = 0;
    accumulated_paused_qpc_ = 0;
    paused_ = false;
    started_ = true;
}

void CaptureClock::SetPaused(bool paused) noexcept {
    std::scoped_lock lock(mutex_);
    if (!started_ || paused_ == paused) {
        return;
    }
    const int64_t now = QueryQpcNow();
    if (paused) {
        pause_begin_qpc_ = now;
        paused_ = true;
    } else {
        if (now > pause_begin_qpc_) {
            accumulated_paused_qpc_ += (now - pause_begin_qpc_);
        }
        pause_begin_qpc_ = 0;
        paused_ = false;
    }
}

bool CaptureClock::IsStarted() const noexcept {
    std::scoped_lock lock(mutex_);
    return started_;
}

bool CaptureClock::IsPaused() const noexcept {
    std::scoped_lock lock(mutex_);
    return paused_;
}

int64_t CaptureClock::GetActiveQpcTicks() const noexcept {
    std::scoped_lock lock(mutex_);
    if (!started_) {
        return 0;
    }
    const int64_t ref_now = paused_ ? pause_begin_qpc_ : QueryQpcNow();
    const int64_t raw_elapsed = ref_now - start_qpc_ - accumulated_paused_qpc_;
    return raw_elapsed > 0 ? raw_elapsed : 0;
}

int64_t CaptureClock::GetActiveTimeHns() const noexcept {
    return TicksToHns(GetActiveQpcTicks(), qpc_freq_);
}

uint64_t CaptureClock::GetActiveMilliseconds() const noexcept {
    const int64_t ticks = GetActiveQpcTicks();
    if (ticks <= 0 || qpc_freq_ <= 0) {
        return 0;
    }
    const uint64_t u_ticks = static_cast<uint64_t>(ticks);
    const uint64_t u_freq = static_cast<uint64_t>(qpc_freq_);
    return (u_ticks / u_freq) * 1000ULL + ((u_ticks % u_freq) * 1000ULL) / u_freq;
}

int64_t CaptureClock::TicksToHns(int64_t ticks, int64_t freq) noexcept {
    if (ticks <= 0 || freq <= 0) {
        return 0;
    }
    const int64_t whole_sec = ticks / freq;
    const int64_t rem_ticks = ticks % freq;
    return whole_sec * 10'000'000LL + (rem_ticks * 10'000'000LL) / freq;
}

int64_t CaptureClock::AudioFramesToHns(uint64_t frames, uint32_t sample_rate) noexcept {
    if (sample_rate == 0) {
        return 0;
    }
    const uint64_t whole_sec = frames / sample_rate;
    const uint64_t rem_frames = frames % sample_rate;
    return static_cast<int64_t>(
        whole_sec * 10'000'000ULL + (rem_frames * 10'000'000ULL) / sample_rate);
}

} // namespace liteshell::plugins::screen_capture
