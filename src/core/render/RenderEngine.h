#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"

namespace liteshell::core {

// ============================================================================
// Pixel-Snapped Hardware Scissor Clip Helper
// ============================================================================
// Snaps all 4 clip edges in render-target physical pixel space via std::round
// and pushes D2D1_ANTIALIAS_MODE_ALIASED so Direct2D stays on hardware scissor
// (RSSetScissorRects) with zero intermediate AA clip mask allocation, and so
// adjacent split-clip pairs sharing an edge meet cleanly with zero seam or gap.
inline void PushPixelSnappedClip(
    ID2D1RenderTarget* dc,
    const D2D1_RECT_F& rect_dip,
    float scale_factor = 0.0f) noexcept {
    if (dc == nullptr) {
        return;
    }
    float sx = scale_factor;
    float sy = scale_factor;
    if (sx <= 0.1f) {
        float dpi_x = 96.0f;
        float dpi_y = 96.0f;
        dc->GetDpi(&dpi_x, &dpi_y);
        sx = (dpi_x > 1.0f) ? (dpi_x / 96.0f) : 1.0f;
        sy = (dpi_y > 1.0f) ? (dpi_y / 96.0f) : 1.0f;
    }
    D2D1_MATRIX_3X2_F xf{};
    dc->GetTransform(&xf);
    const float cl = (std::round((xf.dx + rect_dip.left) * sx) / sx) - xf.dx;
    const float ct = (std::round((xf.dy + rect_dip.top) * sy) / sy) - xf.dy;
    const float cr = (std::round((xf.dx + rect_dip.right) * sx) / sx) - xf.dx;
    const float cb = (std::round((xf.dy + rect_dip.bottom) * sy) / sy) - xf.dy;
    dc->PushAxisAlignedClip(
        D2D1::RectF(cl, ct, (std::max)(cl, cr), (std::max)(ct, cb)),
        D2D1_ANTIALIAS_MODE_ALIASED);
}

inline void PushPixelSnappedClip(
    ID2D1RenderTarget* dc,
    const RectF& rect_dip,
    float scale_factor = 0.0f) noexcept {
    PushPixelSnappedClip(
        dc,
        D2D1::RectF(rect_dip.left, rect_dip.top, rect_dip.right, rect_dip.bottom),
        scale_factor);
}

// ============================================================================
// 4.1.1 Shared Render Engine (Single-Device Multi-Surface Architecture)
// Holds the process-wide singleton D3D11/DXGI/D2D1/DComp/DWrite/WIC devices
// and coordinates transparent Device Lost recovery across all surfaces & pools.
// ============================================================================

class RenderEngine {
public:
    using DeviceRecoveredCallback = std::function<void(uint64_t generation_id)>;

    RenderEngine();
    ~RenderEngine();

    RenderEngine(const RenderEngine&) = delete;
    RenderEngine& operator=(const RenderEngine&) = delete;

    // Initializes DWriteFactory3, WICImagingFactory2, D2D1Factory3, and the
    // hardware/WARP D3D11 + DXGI + D2D1 + DirectComposition device pipeline.
    bool Initialize(EventBus* event_bus = nullptr);

    void Shutdown() noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint64_t GetDeviceGenerationId() const noexcept {
        return device_generation_id_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsUsingWarpFallback() const noexcept {
        return using_warp_fallback_.load(std::memory_order_acquire);
    }

    // Returns true when rendering on either explicit D3D11 WARP or a software DXGI adapter
    // such as Microsoft Basic Render Driver (e.g., while a GPU driver is uninstalled/resetting).
    [[nodiscard]] bool IsUsingSoftwareRendering() const noexcept {
        return using_warp_fallback_.load(std::memory_order_acquire) ||
               using_software_adapter_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Global Shared Factory & Device Accessors
    // ------------------------------------------------------------------------

    [[nodiscard]] ID2D1Factory3* GetD2DFactory() const noexcept {
        return d2d_factory_.Get();
    }

    [[nodiscard]] IDWriteFactory3* GetDWriteFactory() const noexcept {
        return dwrite_factory3_.Get();
    }

    [[nodiscard]] IDWriteFactory* GetDWriteFactoryBase() const noexcept {
        return dwrite_factory_.Get();
    }

    [[nodiscard]] IWICImagingFactory2* GetWicFactory() const noexcept {
        return wic_factory2_.Get();
    }

    [[nodiscard]] IWICImagingFactory* GetWicFactoryBase() const noexcept {
        return wic_factory_.Get();
    }

    [[nodiscard]] ID3D11Device* GetD3DDevice() const noexcept;
    [[nodiscard]] ID3D11DeviceContext* GetD3DImmediateContext() const noexcept;
    [[nodiscard]] IDXGIDevice1* GetDxgiDevice() const noexcept;
    [[nodiscard]] IDXGIFactory2* GetDxgiFactory() const noexcept;
    [[nodiscard]] ID2D1Device2* GetD2DDevice() const noexcept;
    [[nodiscard]] ID2D1DeviceContext* GetSharedD2DContext() const noexcept;
    [[nodiscard]] IDCompositionDesktopDevice* GetDCompDesktopDevice() const noexcept;
    [[nodiscard]] IDCompositionDevice* GetDCompDevice() const noexcept;

    class ScopedDeviceLock {
    public:
        ScopedDeviceLock(
            std::shared_mutex& device_mutex,
            std::mutex& upload_mutex,
            const Microsoft::WRL::ComPtr<ID2D1DeviceContext>& shared_d2d_context,
            const Microsoft::WRL::ComPtr<ID3D11DeviceContext>& d3d_context) noexcept
            : device_lock_(device_mutex),
              upload_lock_(upload_mutex),
              shared_d2d_context_(shared_d2d_context.Get()),
              d3d_context_(d3d_context.Get()) {}

        ScopedDeviceLock(const ScopedDeviceLock&) = delete;
        ScopedDeviceLock& operator=(const ScopedDeviceLock&) = delete;
        ScopedDeviceLock(ScopedDeviceLock&&) noexcept = default;
        ScopedDeviceLock& operator=(ScopedDeviceLock&&) noexcept = default;

        [[nodiscard]] ID2D1DeviceContext* GetSharedD2DContext() const noexcept {
            return shared_d2d_context_;
        }
        [[nodiscard]] ID3D11DeviceContext* GetD3DImmediateContext() const noexcept {
            return d3d_context_;
        }

    private:
        std::shared_lock<std::shared_mutex> device_lock_;
        std::unique_lock<std::mutex> upload_lock_;
        ID2D1DeviceContext* shared_d2d_context_{nullptr};
        ID3D11DeviceContext* d3d_context_{nullptr};
    };

    // Acquires shared pipeline lifetime lock + exclusive shared_d2d_context_ resource creation lock.
    // Callers holding ScopedDeviceLock MUST read contexts from the lock handle instead of re-calling
    // GetSharedD2DContext()/GetD3DImmediateContext() (std::shared_mutex / SRWLOCK is non-recursive).
    [[nodiscard]] ScopedDeviceLock AcquireDeviceLock() const noexcept {
        return ScopedDeviceLock(
            device_mutex_,
            resource_upload_mutex_,
            shared_d2d_context_,
            d3d_context_);
    }

    // Creates a lightweight per-window ID2D1DeviceContext bound to the shared ID2D1Device.
    [[nodiscard]] Result<Microsoft::WRL::ComPtr<ID2D1DeviceContext>> CreateDeviceContext(
        D2D1_DEVICE_CONTEXT_OPTIONS options = D2D1_DEVICE_CONTEXT_OPTIONS_NONE) const;

    // Creates a shared GPU D2D1 bitmap from 32-bit PBGRA premultiplied pixel memory.
    // Optionally outputs the exact deviceGenerationId the bitmap was created on.
    [[nodiscard]] Result<Microsoft::WRL::ComPtr<ID2D1Bitmap1>> CreateBitmapFromMemory(
        uint32_t width,
        uint32_t height,
        uint32_t stride,
        const void* pixels_pbgra,
        float dpi_x = static_cast<float>(kDefaultSystemDpi),
        float dpi_y = static_cast<float>(kDefaultSystemDpi),
        uint64_t* out_device_generation_id = nullptr) const;

    // Creates a thread-safe WIC imaging factory instance for background MTA worker threads.
    [[nodiscard]] static Result<Microsoft::WRL::ComPtr<IWICImagingFactory>> CreateWorkerWicFactory();

    // ------------------------------------------------------------------------
    // Device Lost Detection, Self-Healing & DXGI Memory Trimming
    // ------------------------------------------------------------------------

    [[nodiscard]] static constexpr bool IsDeviceLostHResult(HRESULT hr) noexcept {
        return hr == DXGI_ERROR_DEVICE_REMOVED ||
               hr == DXGI_ERROR_DEVICE_RESET ||
               hr == DXGI_ERROR_DEVICE_HUNG ||
               hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
               hr == D2DERR_RECREATE_TARGET ||
               hr == static_cast<HRESULT>(0x88980801L); // COMPOSITION_ERROR_SURFACE_LOST
    }

    // Rebuilds D3D11/DXGI/D2D1/DComp devices after GPU driver reset or adapter change,
    // invokes synchronous internal listeners (e.g. BrushAndFontCache), and publishes
    // D2DDeviceLostRecoveredEvent on EventBus.
    // Pass failed_generation_id (when known) so sibling surfaces failing on the same old
    // generation coalesce into a single recovery instead of repeated rebuilds.
    bool HandleDeviceLost(
        HRESULT reason_hr = DXGI_ERROR_DEVICE_REMOVED,
        uint64_t failed_generation_id = 0);

    // Probes whether a healthy non-software WDDM hardware GPU adapter is now available
    // (e.g., after a GPU driver finishes installing) and promotes the pipeline back from
    // WARP / Basic Render Driver to hardware acceleration.
    bool TryRecoverHardwareAdapter();

    // Registers an internal synchronous recovery listener (invoked before EventBus broadcast).
    uint64_t AddDeviceRecoveredListener(DeviceRecoveredCallback callback);
    void RemoveDeviceRecoveredListener(uint64_t listener_id) noexcept;

    // Calls IDXGIDevice3::Trim() to release unused driver staging buffers when panels hide.
    void TrimDxgiDevice() noexcept;

    // Tracks CPU->GPU texture upload volume and issues a non-blocking ID3D11DeviceContext::Flush()
    // every 512 KB to prevent discrete GPU UMD staging/Write-Combine upload pools from ratcheting up.
    void NotifyTextureUploadBytes(size_t uploaded_bytes) const noexcept;

private:
    bool CreateIndependentFactories();
    bool CreateGpuDevicePipeline();
    void ReleaseGpuDevicePipeline() noexcept;

    EventBus* event_bus_{nullptr};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> using_warp_fallback_{false};
    std::atomic<bool> using_software_adapter_{false};
    std::atomic<bool> recovering_{false};
    std::atomic<uint64_t> device_generation_id_{0};

    // Device-independent factories (survive GPU device reset)
    Microsoft::WRL::ComPtr<ID2D1Factory3> d2d_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwrite_factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory3> dwrite_factory3_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
    Microsoft::WRL::ComPtr<IWICImagingFactory2> wic_factory2_;

    // Device-dependent pipeline protected by device_mutex_
    mutable std::shared_mutex device_mutex_;
    mutable std::mutex resource_upload_mutex_;
    bool force_warp_fallback_{false};
    uint64_t last_failed_recovery_tick_ms_{0};
    uint64_t last_successful_recovery_tick_ms_{0};
    std::vector<uint64_t> recent_recovery_ticks_ms_;
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context_;
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_device_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgi_factory_;
    Microsoft::WRL::ComPtr<ID2D1Device2> d2d_device_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> shared_d2d_context_;
    Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> dcomp_desktop_device_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_device_;

    struct ListenerEntry {
        uint64_t id{0};
        DeviceRecoveredCallback callback;
    };
    mutable std::mutex listeners_mutex_;
    std::vector<ListenerEntry> recovery_listeners_;
    static constexpr size_t kTextureUploadFlushThresholdBytes = 512ULL * 1024ULL;
    mutable std::atomic<size_t> pending_texture_upload_bytes_{0};
    std::atomic<uint64_t> next_listener_id_{1};
};

} // namespace liteshell::core

namespace liteshell {
using core::RenderEngine;
} // namespace liteshell
