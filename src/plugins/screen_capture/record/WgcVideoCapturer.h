#pragma once

#include "os/pch.h"
#include "plugins/screen_capture/common/CaptureTypes.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"
#include <functional>
#include <memory>

namespace liteshell::plugins::screen_capture {

struct VideoCaptureConfig {
    SelectionShape shape{SelectionShape::Fullscreen};
    HWND target_window{nullptr};
    HMONITOR target_monitor{nullptr};
    RectI selection_rect_px{};
    uint32_t target_fps{60};
};

class WgcVideoCapturer {
public:
    using FrameCallback = std::function<void(
        const uint8_t* bgra_pixels,
        uint32_t width,
        uint32_t height,
        uint32_t stride,
        int64_t timestamp_hns,
        int64_t duration_hns)>;

    using GpuFrameCallback = std::function<void(
        ID3D11Texture2D* bgra_texture,
        int64_t timestamp_hns,
        int64_t duration_hns)>;

    using TargetClosedCallback = std::function<void()>;

    WgcVideoCapturer();
    ~WgcVideoCapturer() noexcept;

    WgcVideoCapturer(const WgcVideoCapturer&) = delete;
    WgcVideoCapturer& operator=(const WgcVideoCapturer&) = delete;

    // Creates the dedicated adapter-matched D3D11 device + capture backend (DXGI Desktop
    // Duplication / WGC / GDI fallback) and resolves even-aligned output dimensions before
    // MediaOutputMuxer initializes.
    [[nodiscard]] bool Prepare(const VideoCaptureConfig& config);

    [[nodiscard]] uint32_t GetOutputWidth() const noexcept;
    [[nodiscard]] uint32_t GetOutputHeight() const noexcept;
    [[nodiscard]] ID3D11Device* GetD3DDevice() const noexcept;

    // Starts free-threaded WGC / DXGI capture + static-screen keepalive worker.
    // When on_gpu_frame is provided and a D3D11 capture device is active, delivers BGRA
    // ID3D11Texture2D frames directly on GPU without full-frame CPU readback.
    [[nodiscard]] bool Start(
        std::shared_ptr<CaptureClock> clock,
        FrameCallback on_frame,
        TargetClosedCallback on_target_closed,
        GpuFrameCallback on_gpu_frame = nullptr);

    void SetPaused(bool paused) noexcept;

    // Stops capture, joins worker thread, closes WGC session/pool, and releases staging buffers
    // while keeping the dedicated D3D11 device alive until MediaOutputMuxer finalizes.
    void Stop() noexcept;

    // Flushes, trims, and releases the dedicated D3D11 device after MediaOutputMuxer resets.
    void ReleaseDevice() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liteshell::plugins::screen_capture
