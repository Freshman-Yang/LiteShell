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
    uint32_t video_fps{60};
    std::string video_quality{"original"};     // "standard" | "high" | "original"
    std::string encoder_mode{"hardware"};      // "hardware" | "software"
    std::string video_codec{"h264"};           // "h264" | "hevc" | "av1"
    std::string preferred_gpu_id;              // Empty = auto (follow capture display GPU)
    std::wstring custom_save_dir;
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

    // True when hardware GPU encoding shares the capturer's D3D11 device and accepts
    // BGRA ID3D11Texture2D frames directly via WriteVideoFrameTexture() with zero CPU readback.
    [[nodiscard]] bool IsZeroCopyGpuInputSupported() const noexcept;

    // Zero-copy GPU path: converts BGRA ID3D11Texture2D on the same D3D11 device to NV12 via
    // hardware ID3D11VideoProcessor and submits a DXGI surface sample directly to the encoder.
    [[nodiscard]] bool WriteVideoFrameTexture(
        ID3D11Texture2D* bgra_texture,
        int64_t timestamp_hns,
        int64_t duration_hns);

    // CPU BGRA path: used for software encoding, GDI capture fallback, or cross-GPU bound encoding
    // (in cross-GPU mode, uploads BGRA to the bound encode GPU and runs hardware VideoProcessor + HW encode).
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
