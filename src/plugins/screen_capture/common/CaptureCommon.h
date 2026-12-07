#pragma once

#include "plugins/screen_capture/common/CaptureTypes.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include <filesystem>

namespace liteshell::plugins::screen_capture {

// Offscreen 32bpp top-down GDI DIB canvas for zero-GPU, flicker-free overlay presentation.
struct OffscreenDibCanvas {
    HDC mem_dc{nullptr};
    HBITMAP dib_section{nullptr};
    HGDIOBJ prev_bitmap{nullptr};
    uint8_t* pixels{nullptr};
    int32_t width{0};
    int32_t height{0};
    uint32_t stride{0};

    OffscreenDibCanvas() = default;
    ~OffscreenDibCanvas() noexcept {
        Reset();
    }

    OffscreenDibCanvas(const OffscreenDibCanvas&) = delete;
    OffscreenDibCanvas& operator=(const OffscreenDibCanvas&) = delete;

    [[nodiscard]] bool Initialize(int32_t width_px, int32_t height_px) noexcept;
    void Reset() noexcept;

    [[nodiscard]] bool IsValid() const noexcept {
        return mem_dc != nullptr && dib_section != nullptr && pixels != nullptr &&
               width > 0 && height > 0;
    }
};

// Composites darkened desktop background (alpha = mask_alpha over black) and copies
// bright original pixels inside bright_hole_local_px directly into dst_canvas.
void CompositeDarkenedSnapshotToCanvas(
    const CpuDesktopSnapshot& snapshot,
    const RectI& bright_hole_local_px,
    uint8_t mask_alpha,
    OffscreenDibCanvas& dst_canvas) noexcept;

// Fills or alpha-blends an axis-aligned rectangle directly into dst_canvas pixels.
void FillCanvasRect(
    OffscreenDibCanvas& dst_canvas,
    const RectI& rect_px,
    const ColorRgba& color) noexcept;

// Shared-GPU D2D1 patch renderer that rasterizes small UI regions on RenderEngine's existing
// ID2D1Device2 and maps pixels back into OffscreenDibCanvas without loading d3d10warp.dll.
struct OffscreenD2DPatchRenderer {
    static constexpr int32_t kMaxTileWidthPx = 2048;
    static constexpr int32_t kMaxTileHeightPx = 1024;

    core::RenderEngine* render_engine{nullptr};
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> target_bmp;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> readback_bmp;
    uint32_t alloc_w{0};
    uint32_t alloc_h{0};

    OffscreenD2DPatchRenderer() = default;
    ~OffscreenD2DPatchRenderer() noexcept {
        Reset();
    }

    OffscreenD2DPatchRenderer(const OffscreenD2DPatchRenderer&) = delete;
    OffscreenD2DPatchRenderer& operator=(const OffscreenD2DPatchRenderer&) = delete;

    [[nodiscard]] bool Initialize(core::RenderEngine* engine) noexcept;
    void Reset() noexcept;

    [[nodiscard]] bool IsValid() const noexcept {
        return dc != nullptr;
    }

    [[nodiscard]] bool EnsureTileBitmaps(uint32_t min_w, uint32_t min_h) noexcept;

    template <typename DrawFn>
    bool DrawIntoPixelsRect(
        uint8_t* pixels_pbgra,
        int32_t buf_width,
        int32_t buf_height,
        uint32_t buf_stride,
        const RectI& bounds_px,
        bool upload_existing_pixels,
        DrawFn&& draw_fn) {
        if (!dc || pixels_pbgra == nullptr || buf_width <= 0 || buf_height <= 0 ||
            buf_stride < static_cast<uint32_t>(buf_width) * 4u) {
            return false;
        }
        const RectI clipped = bounds_px.Intersect(RectI{0, 0, buf_width, buf_height});
        if (clipped.IsEmpty()) {
            return true;
        }

        for (int32_t ty = clipped.top; ty < clipped.bottom; ty += kMaxTileHeightPx) {
            const int32_t tile_bottom = (std::min)(clipped.bottom, ty + kMaxTileHeightPx);
            const uint32_t tile_h = static_cast<uint32_t>(tile_bottom - ty);

            for (int32_t tx = clipped.left; tx < clipped.right; tx += kMaxTileWidthPx) {
                const int32_t tile_right = (std::min)(clipped.right, tx + kMaxTileWidthPx);
                const uint32_t tile_w = static_cast<uint32_t>(tile_right - tx);

                if (!EnsureTileBitmaps(tile_w, tile_h)) {
                    return false;
                }

                uint8_t* tile_buf_ptr =
                    pixels_pbgra + static_cast<size_t>(ty) * buf_stride +
                    static_cast<size_t>(tx) * 4u;

                if (upload_existing_pixels) {
                    const D2D1_RECT_U dst_u = D2D1::RectU(0u, 0u, tile_w, tile_h);
                    if (FAILED(target_bmp->CopyFromMemory(&dst_u, tile_buf_ptr, buf_stride))) {
                        return false;
                    }
                }

                const RectI tile_rc{tx, ty, tile_right, tile_bottom};
                dc->SetTarget(target_bmp.Get());
                dc->BeginDraw();
                dc->SetTransform(D2D1::Matrix3x2F::Translation(
                    -static_cast<float>(tx),
                    -static_cast<float>(ty)));
                dc->PushAxisAlignedClip(
                    D2D1::RectF(
                        static_cast<float>(tx),
                        static_cast<float>(ty),
                        static_cast<float>(tile_right),
                        static_cast<float>(tile_bottom)),
                    D2D1_ANTIALIAS_MODE_ALIASED);
                dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                if (!upload_existing_pixels) {
                    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                }

                draw_fn(dc.Get(), tile_rc);

                dc->PopAxisAlignedClip();
                const HRESULT end_hr = dc->EndDraw();
                dc->SetTarget(nullptr);
                if (FAILED(end_hr)) {
                    if (render_engine != nullptr && core::RenderEngine::IsDeviceLostHResult(end_hr)) {
                        (void)render_engine->HandleDeviceLost(
                            end_hr,
                            render_engine->GetDeviceGenerationId());
                    }
                    return false;
                }

                const D2D1_POINT_2U pt0 = D2D1::Point2U(0u, 0u);
                const D2D1_RECT_U src_u = D2D1::RectU(0u, 0u, tile_w, tile_h);
                if (FAILED(readback_bmp->CopyFromBitmap(&pt0, target_bmp.Get(), &src_u))) {
                    return false;
                }

                D2D1_MAPPED_RECT mapped{};
                if (FAILED(readback_bmp->Map(D2D1_MAP_OPTIONS_READ, &mapped)) ||
                    mapped.bits == nullptr) {
                    return false;
                }

                const size_t row_bytes = static_cast<size_t>(tile_w) * 4u;
                for (uint32_t row = 0; row < tile_h; ++row) {
                    std::memcpy(
                        tile_buf_ptr + static_cast<size_t>(row) * buf_stride,
                        mapped.bits + static_cast<size_t>(row) * mapped.pitch,
                        row_bytes);
                }
                (void)readback_bmp->Unmap();
            }
        }
        return true;
    }

    template <typename DrawFn>
    bool DrawIntoCanvas(
        OffscreenDibCanvas& canvas,
        const RectI& bounds_px,
        bool upload_existing_pixels,
        DrawFn&& draw_fn) {
        if (!canvas.IsValid()) {
            return false;
        }
        ::GdiFlush();
        return DrawIntoPixelsRect(
            canvas.pixels,
            canvas.width,
            canvas.height,
            canvas.stride,
            bounds_px,
            upload_existing_pixels,
            std::forward<DrawFn>(draw_fn));
    }
};

// Creates an uncached local IDWriteTextFormat inheriting the primary UI font family and CJK fallback.
[[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextFormat> CreateLocalUiTextFormat(
    core::RenderEngine* render_engine,
    const core::BrushAndFontCache* font_cache,
    float font_size_px,
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
    DWRITE_TEXT_ALIGNMENT text_align = DWRITE_TEXT_ALIGNMENT_LEADING,
    DWRITE_PARAGRAPH_ALIGNMENT para_align = DWRITE_PARAGRAPH_ALIGNMENT_CENTER) noexcept;

// Creates an uncached local IDWriteTextFormat for Segoe Fluent Icons / Segoe MDL2 Assets.
[[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextFormat> CreateLocalIconTextFormat(
    core::RenderEngine* render_engine,
    const core::BrushAndFontCache* font_cache,
    float icon_size_px) noexcept;

// Lifecycle hooks for the lazy HWND_MESSAGE clipboard owner supporting delayed CF_DIBV5 rendering.
void InitializeCaptureClipboardHost() noexcept;
void ShutdownCaptureClipboardHost() noexcept;

// Captures the entire virtual screen (all monitors) into a 32-bit premultiplied BGRA snapshot via pure GDI.
// Must be invoked BEFORE showing any overlay window so the desktop is frozen at hotkey press time.
[[nodiscard]] CpuDesktopSnapshot CaptureVirtualDesktopSnapshot(core::RenderEngine* render_engine);

// Snapshots visible, non-cloaked, non-minimized top-level windows in Z-order (front-to-back).
[[nodiscard]] std::vector<WindowHitInfo> EnumerateVisibleWindowsSnapshot(HWND exclude_hwnd = nullptr);

// Crops an axis-aligned screen-space rectangle out of a desktop snapshot.
[[nodiscard]] CpuDesktopSnapshot CropRectangleFromSnapshot(
    const CpuDesktopSnapshot& src,
    const RectI& screen_rect_px);

// Moves src's pixel buffer directly when screen_rect_px covers the full virtual snapshot;
// otherwise crops the sub-rectangle and immediately releases src's pixel buffer.
[[nodiscard]] CpuDesktopSnapshot CropOrTakeRectangleFromSnapshot(
    CpuDesktopSnapshot&& src,
    const RectI& screen_rect_px);

// Crops the bounding box of screen_lasso_points_px and masks exterior pixels to transparent (alpha=0)
// with Direct2D software anti-aliased path geometry rasterization.
[[nodiscard]] CpuDesktopSnapshot CropFreeformFromSnapshot(
    core::RenderEngine* render_engine,
    const CpuDesktopSnapshot& src,
    std::span<const PointI> screen_lasso_points_px);

// Encodes a 32-bit premultiplied BGRA snapshot to PNG bytes in memory using WIC.
// When is_opaque is true (every pixel has alpha == 255), encodes directly from img.pixels_pbgra
// with zero full-image unpremultiplication buffer allocation.
[[nodiscard]] bool EncodeSnapshotToPngBytes(
    IWICImagingFactory* wic_factory,
    const CpuDesktopSnapshot& img,
    std::vector<uint8_t>& out_png,
    bool is_opaque = false);

// Commits compressed "PNG" immediately and registers delayed CF_DIBV5 rendering on the persistent
// HWND_MESSAGE clipboard host; decodes CF_DIBV5 directly from the clipboard's "PNG" HGLOBAL on demand.
[[nodiscard]] bool WritePngAndDelayedDibToClipboard(
    std::span<const uint8_t> png_bytes,
    uint32_t width = 0,
    uint32_t height = 0);

// Encodes img to PNG and writes "PNG" + delayed CF_DIBV5 to the system clipboard.
[[nodiscard]] bool WriteImageToClipboard(
    HWND owner_hwnd,
    IWICImagingFactory* wic_factory,
    const CpuDesktopSnapshot& img,
    bool is_opaque = false);

// Places UTF-16 text onto the system clipboard (CF_UNICODETEXT) using the persistent HWND_MESSAGE owner
// when owner_hwnd is nullptr.
[[nodiscard]] bool WriteUnicodeTextToClipboard(
    HWND owner_hwnd,
    std::wstring_view text);

// Resolves Screenshots save directory (custom_dir when valid, else FOLDERID_Screenshots -> Pictures\Screenshots).
[[nodiscard]] std::filesystem::path ResolveScreenshotsSaveDir(
    std::wstring_view custom_dir = {},
    bool ensure_exists = true);

// Resolves Screen Recordings save directory (custom_dir when valid, else <FOLDERID_Videos>\屏幕录制).
[[nodiscard]] std::filesystem::path ResolveScreenRecordingsSaveDir(
    std::wstring_view custom_dir = {},
    bool ensure_exists = true);

// Builds a collision-free timestamped path: "<dir>\<prefix>_YYYYMMDD_HHMMSS[_N]<extension_with_dot>".
[[nodiscard]] std::filesystem::path BuildUniqueTimestampedFilePath(
    const std::filesystem::path& dir,
    std::wstring_view prefix,
    std::wstring_view extension_with_dot);

// Sanitizes an arbitrary app/device display name for safe inclusion in a Windows filename.
[[nodiscard]] std::wstring SanitizeFileComponent(std::wstring_view raw_name);

// Trims DXGI staging buffers, WinRT activation factory cache, unused COM/delay-loaded DLLs, and CRT/process heaps.
void TrimTransientCaptureMemory(
    core::RenderEngine* render_engine,
    bool unload_delay_dlls = false) noexcept;

} // namespace liteshell::plugins::screen_capture
