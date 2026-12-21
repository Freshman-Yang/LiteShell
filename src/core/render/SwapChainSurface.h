#pragma once

#include "os/pch.h"
#include "core/render/RenderEngine.h"

namespace liteshell::core {

// ============================================================================
// 4.1.1 Per-Window DirectComposition Transparent SwapChain Surface
// Wraps IDXGISwapChain1 (premultiplied alpha), IDCompositionTarget/Visual,
// ID2D1DeviceContext, and full-frame FLIP_DISCARD presentation (with dirty-rect
// tracking ready for opt-in FLIP_SEQUENTIAL + Present1 partial redraws).
// ============================================================================

class SwapChainSurface {
public:
    SwapChainSurface();
    ~SwapChainSurface();

    SwapChainSurface(const SwapChainSurface&) = delete;
    SwapChainSurface& operator=(const SwapChainSurface&) = delete;

    // Attaches the surface to an HWND and creates the underlying DComp visual tree,
    // transparent flip-model swap chain, and D2D1 target bitmap.
    bool Initialize(
        RenderEngine* render_engine,
        HWND hwnd,
        int32_t width_px = 0,
        int32_t height_px = 0,
        uint32_t dpi = kDefaultSystemDpi);

    void Shutdown() noexcept;

    // Releases heavy GPU/DComp surface resources (swap chain, target bitmap, D2D context)
    // when a popup/panel window is hidden, while retaining HWND, RenderEngine, size, and DPI
    // bindings so subsequent BeginDraw() or Resize() calls transparently recreate them.
    void SuspendSurfaceResources(bool trim_dxgi = true) noexcept;
    void DiscardSurfaceResources() noexcept { SuspendSurfaceResources(true); }

    [[nodiscard]] bool IsSuspended() const noexcept { return is_suspended_; }
    [[nodiscard]] bool IsDrawing() const noexcept { return is_drawing_; }

    [[nodiscard]] bool IsValid() const noexcept {
        return render_engine_ != nullptr && hwnd_ != nullptr;
    }

    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }
    [[nodiscard]] uint32_t GetDpi() const noexcept { return dpi_; }
    [[nodiscard]] float GetScaleFactor() const noexcept { return GetDpiScaleFactor(dpi_); }
    [[nodiscard]] SizeI GetSizePx() const noexcept { return SizeI{width_px_, height_px_}; }
    [[nodiscard]] SizeF GetSizeDip() const noexcept {
        return SizeF{
            PhysicalToDip(width_px_, dpi_),
            PhysicalToDip(height_px_, dpi_),
        };
    }

    [[nodiscard]] ID2D1DeviceContext* GetDeviceContext() const noexcept {
        return d2d_context_.Get();
    }

    [[nodiscard]] ID2D1RenderTarget* GetRenderTarget() const noexcept {
        return d2d_context_.Get();
    }

    [[nodiscard]] IDXGISwapChain1* GetSwapChain() const noexcept {
        return swap_chain_.Get();
    }

    [[nodiscard]] ID2D1Bitmap1* GetTargetBitmap() const noexcept {
        return target_bitmap_.Get();
    }

    [[nodiscard]] bool IsUsingDComp() const noexcept {
        return using_dcomp_;
    }

    // Enables DXGI_ALPHA_MODE_IGNORE on fully opaque DirectComposition windows so DWM can
    // promote them to Hardware Composed Independent Flip (MPO) instead of alpha-blending every frame.
    void SetOpaqueAlphaMode(bool opaque) noexcept;
    [[nodiscard]] bool IsOpaqueAlphaMode() const noexcept {
        return opaque_alpha_mode_;
    }

    [[nodiscard]] IDCompositionVisual* GetDCompVisual() const noexcept {
        return dcomp_visual_.Get();
    }

    [[nodiscard]] uint64_t GetBoundDeviceGenerationId() const noexcept {
        return bound_generation_id_;
    }

    // ------------------------------------------------------------------------
    // Resize, DPI Updates & Device Lost Recreation
    // ------------------------------------------------------------------------

    bool Resize(int32_t width_px, int32_t height_px, uint32_t dpi = 0);
    void SetDpi(uint32_t dpi) noexcept;

    // Explicitly recreates swap chain and D2D target bitmap after D2DDeviceLostRecoveredEvent.
    bool RecreateSurfaceResources();

    // ------------------------------------------------------------------------
    // Dirty-Rectangle Tracking (Opt-In FLIP_SEQUENTIAL + Present1 Partial Redraw)
    // ------------------------------------------------------------------------

    // Enables or disables opt-in FLIP_SEQUENTIAL + Present1(pDirtyRects) partial redraws.
    // Defaults to false (full-frame FLIP_DISCARD + Present) for zero risk on animated windows.
    void SetDirtyRectEnabled(bool enabled) noexcept;
    [[nodiscard]] bool IsDirtyRectEnabled() const noexcept {
        return dirty_rect_mode_enabled_;
    }
    [[nodiscard]] bool IsDirtyRectActive() const noexcept {
        return dirty_rect_mode_enabled_ && swap_chain_flip_sequential_;
    }

    // Marks the entire window surface dirty.
    void Invalidate() noexcept;

    // Accumulates a dirty rectangle in DIP coordinates (coalesced to full surface
    // when dirty-rect mode is disabled).
    void InvalidateRect(const RectF& dip_rect) noexcept;

    // Accumulates a dirty rectangle in physical pixel coordinates (coalesced to full
    // surface when dirty-rect mode is disabled).
    void InvalidateRectPx(const RectI& px_rect) noexcept;

    [[nodiscard]] bool HasDirtyRegion() const noexcept {
        return full_surface_dirty_ || !pending_dirty_bounds_px_.IsEmpty();
    }

    [[nodiscard]] bool IsFullSurfaceDirty() const noexcept {
        if (is_drawing_) {
            return frame_is_full_redraw_;
        }
        if (!HasDirtyRegion()) {
            return false;
        }
        if (full_surface_dirty_ || first_present_after_resize_) {
            return true;
        }
        return IsDirtyRectActive() &&
               (full_init_frames_remaining_ > 0 ||
                (prev_frame_dirty_bounds_px_.left <= 0 &&
                 prev_frame_dirty_bounds_px_.top <= 0 &&
                 prev_frame_dirty_bounds_px_.right >= width_px_ &&
                 prev_frame_dirty_bounds_px_.bottom >= height_px_));
    }

    [[nodiscard]] RectI GetDirtyBoundsPx() const noexcept;
    [[nodiscard]] RectF GetDirtyBoundsDip() const noexcept;

    // ------------------------------------------------------------------------
    // Frame Drawing & Present Pipeline
    // ------------------------------------------------------------------------

    // Begins drawing on the window's D2D1DeviceContext.
    // Automatically checks for device generation changes and clears the render target
    // (full target in default FLIP_DISCARD mode; hardware-scissored to dirty[N-1]|dirty[N]
    // when opt-in FLIP_SEQUENTIAL dirty-rect mode is active).
    bool BeginDraw(
        std::optional<ColorRgba> clear_color = ColorRgba{0.0f, 0.0f, 0.0f, 0.0f});

    // Ends D2D drawing and submits the swap chain via Present() or Present1(pDirtyRects).
    // If a GPU device reset is detected, automatically invokes RenderEngine::HandleDeviceLost.
    bool EndDrawAndPresent(bool wait_for_vblank = false);

    // Flushes and waits (up to timeout_ms) for submitted GPU work on the shared D3D11
    // immediate context to retire before showing a hidden translucent popup window,
    // preventing DWM Acrylic from flashing an empty glass frame ahead of cold D2D/DWrite GPU work.
    void WaitForPendingGpuWork(uint32_t timeout_ms = 80) noexcept;

    // ------------------------------------------------------------------------
    // In-Process DirectComposition Snapshot Capture (Preserves True Alpha)
    // ------------------------------------------------------------------------

    [[nodiscard]] static SwapChainSurface* FindByHwnd(HWND hwnd) noexcept;

    using PreMinimizeCaptureCallback = void (*)(HWND hwnd, void* user_data);
    static void SetPreMinimizeCaptureCallback(
        PreMinimizeCaptureCallback callback,
        void* user_data) noexcept;
    static void NotifyWindowBeforeMinimize(HWND hwnd) noexcept;

    // Synchronously captures a downsampled 32-bit PBGRA snapshot of this surface by
    // reading the freshly rendered backbuffer right before Present(), avoiding
    // PrintWindow's premultiplied-over-black flattening on translucent glass windows.
    bool CaptureDownsampledPbgra(
        int32_t max_width,
        int32_t max_height,
        std::optional<ColorRgba> composite_backdrop,
        std::vector<uint8_t>& out_pbgra,
        uint32_t& out_width,
        uint32_t& out_height);

    // One-shot full-resolution 1:1 backbuffer readback right before Present().
    // Used to freeze inactive occluded DirectComposition windows into static GDI bitmaps
    // before suspending their swap chain and detaching IDCompositionTarget.
    struct PendingRawBgraCapture {
        std::vector<uint8_t>* out_bgra{nullptr};
        uint32_t* out_width{nullptr};
        uint32_t* out_height{nullptr};
        bool succeeded{false};
    };
    void ArmOneShotRawCapture(PendingRawBgraCapture* req) noexcept {
        pending_raw_capture_ = req;
    }

private:
    struct PendingSnapshotCapture {
        int32_t max_width{480};
        int32_t max_height{270};
        std::optional<ColorRgba> composite_backdrop;
        std::vector<uint8_t>* out_pbgra{nullptr};
        uint32_t* out_width{nullptr};
        uint32_t* out_height{nullptr};
        bool succeeded{false};
    };

    bool CreateBackBufferTargetBitmap();
    void ReleaseSurfaceResources() noexcept;
    void CaptureBackBufferBeforePresentLocked(
        PendingSnapshotCapture& req,
        ID2D1DeviceContext* shared_dc,
        ID3D11DeviceContext* d3d_ctx) noexcept;
    void CaptureRawBackBufferBeforePresentLocked(
        PendingRawBgraCapture& req,
        ID3D11DeviceContext* d3d_ctx) noexcept;
    [[nodiscard]] RectI ClampToSurfacePx(const RectI& rect) const noexcept;
    [[nodiscard]] static RectI UnionRectPx(const RectI& a, const RectI& b) noexcept;
    void ResetDirtyRectHistory() noexcept;

    RenderEngine* render_engine_{nullptr};
    HWND hwnd_{nullptr};
    int32_t width_px_{1};
    int32_t height_px_{1};
    uint32_t dpi_{kDefaultSystemDpi};
    uint64_t bound_generation_id_{0};

    bool using_dcomp_{false};
    bool opaque_alpha_mode_{false};
    bool applied_opaque_alpha_request_{false};
    bool swap_chain_opaque_alpha_mode_{false};
    bool dirty_rect_mode_enabled_{false};
    bool applied_dirty_rect_mode_{false};
    bool swap_chain_flip_sequential_{false};
    bool is_suspended_{false};
    bool is_drawing_{false};
    bool clip_pushed_in_draw_{false};
    bool first_present_after_resize_{true};
    bool full_surface_dirty_{true};
    uint8_t full_init_frames_remaining_{0};
    RectI pending_dirty_bounds_px_{};
    RectI prev_frame_dirty_bounds_px_{};
    bool frame_is_full_redraw_{true};
    RectI frame_caller_dirty_bounds_px_{};
    RectI frame_redraw_bounds_px_{};
    int64_t frame_begin_qpc_{0};
    PendingSnapshotCapture* pending_capture_{nullptr};
    PendingRawBgraCapture* pending_raw_capture_{nullptr};

    Microsoft::WRL::ComPtr<ID2D1DeviceContext> d2d_context_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target_bitmap_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcomp_target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcomp_visual_;
};

} // namespace liteshell::core

namespace liteshell {
using core::SwapChainSurface;
} // namespace liteshell
