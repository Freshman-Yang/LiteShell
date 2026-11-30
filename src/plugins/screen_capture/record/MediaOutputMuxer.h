#pragma once

#include "os/pch.h"
#include <filesystem>
#include <span>
#include <string>
#include <vector>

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

struct UnmixedAudioTrackView {
    std::wstring_view label;
    std::span<const float> stereo_samples;
};

struct MediaMuxerConfig {
    bool is_audio_only{false};
    uint32_t video_width{0};
    uint32_t video_height{0};
    bool has_audio{true};
    ID3D11Device* d3d_device{nullptr};
};

class MediaOutputMuxer {
public:
    MediaOutputMuxer();
    ~MediaOutputMuxer() noexcept;

    MediaOutputMuxer(const MediaOutputMuxer&) = delete;
    MediaOutputMuxer& operator=(const MediaOutputMuxer&) = delete;

    [[nodiscard]] bool Initialize(const MediaMuxerConfig& config);

    [[nodiscard]] bool WriteVideoFrame(
        const uint8_t* bgra_top_down,
        uint32_t src_stride,
        int64_t timestamp_hns,
        int64_t duration_hns);

    [[nodiscard]] bool WriteAudioChunk(
        std::span<const float> mixed_stereo,
        std::span<const UnmixedAudioTrackView> unmixed_tracks,
        int64_t timestamp_hns,
        int64_t duration_hns);

    void Finalize() noexcept;

    [[nodiscard]] const std::filesystem::path& GetPrimaryOutputPath() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liteshell::plugins::screen_capture
