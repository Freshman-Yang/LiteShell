#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"
#include "ui/Widget.h"

namespace liteshell::modules::desktop {

// ============================================================================
// 3.1.1 WallpaperRenderer: Dual Static Wallpaper (Landscape / Portrait),
// WIC Decode-Time Hardware Downscaling, GDI HBITMAP (DIBSection) Cache
// & 3-Tier Fallback Renderer
// ============================================================================

class WallpaperRenderer {
public:
    using WallpaperReadyCallback = std::function<void(HMONITOR monitor)>;

    class ScopedPrecompositedPass {
    public:
        explicit ScopedPrecompositedPass(WallpaperRenderer* renderer) noexcept
            : renderer_(renderer) {
            if (renderer_ != nullptr) {
                ++renderer_->precomposited_pass_depth_;
            }
        }
        ~ScopedPrecompositedPass() noexcept {
            if (renderer_ != nullptr && renderer_->precomposited_pass_depth_ > 0) {
                --renderer_->precomposited_pass_depth_;
            }
        }
        ScopedPrecompositedPass(const ScopedPrecompositedPass&) = delete;
        ScopedPrecompositedPass& operator=(const ScopedPrecompositedPass&) = delete;

    private:
        WallpaperRenderer* renderer_{nullptr};
    };

    WallpaperRenderer();
    ~WallpaperRenderer();

    WallpaperRenderer(const WallpaperRenderer&) = delete;
    WallpaperRenderer& operator=(const WallpaperRenderer&) = delete;

    bool Initialize(
        core::RenderEngine* render_engine,
        core::ThemeManager* theme_manager,
        core::ThreadPool* thread_pool,
        core::EventBus* event_bus,
        WallpaperReadyCallback on_ready = nullptr,
        bool sync_system_wallpaper = false,
        std::filesystem::path cache_dir = {});

    void Shutdown() noexcept;

    // Requests or refreshes the wallpaper GDI HBITMAP for a specific monitor's physical dimensions
    // and orientation (Landscape vs Portrait). When decode_synchronously is true, decodes and caches
    // the wallpaper immediately on the calling thread before returning (preventing startup black flash).
    void EnsureMonitorWallpaper(
        HMONITOR monitor,
        int32_t physical_width_px,
        int32_t physical_height_px,
        bool is_portrait,
        bool decode_synchronously = false);

    [[nodiscard]] bool IsApplyingSystemWallpaper() const noexcept;

    // Invalidates cached paths and reloads wallpapers when theme.toml or system wallpaper changes.
    void RefreshAllMonitors();

    // Preserves CPU/GDI DIBSection bitmaps across D2D Device Lost recovery and re-ensures any missing bindings.
    void OnDeviceLostRecovered();

    // Releases non-active orientation bitmaps on low-memory trim while preserving active screen bitmaps.
    void TrimInactiveTextures();

    // Blits a physical pixel sub-rectangle of the monitor's pre-scaled GDI HBITMAP (or fallback solid color)
    // directly into a target Win32 HDC via ::BitBlt (0 D2D / 0 GPU texture overhead).
    bool BlitMonitorWallpaperToDc(
        HDC dst_dc,
        HMONITOR monitor,
        const RectI& dst_rect_px,
        PointI src_origin_px) const noexcept;

    // Copies a physical pixel sub-rectangle of the monitor's pre-scaled DIBSection directly into
    // a bounded D2D tile bitmap at dst_origin_px via ID2D1Bitmap1::CopyFromMemory.
    // Returns false if the monitor is using the Tier-3 fallback solid color or out of bounds.
    bool CopyMonitorWallpaperRegionToBitmap(
        HMONITOR monitor,
        const RectI& src_rect_px,
        ID2D1Bitmap1* dst_bitmap,
        PointI dst_origin_px = PointI{0, 0}) const noexcept;

    // Returns the cached 32bpp PBGRA GDI HBITMAP (CreateDIBSection) for a monitor, or nullptr if fallback-only.
    [[nodiscard]] HBITMAP GetMonitorWallpaperHBitmap(
        HMONITOR monitor,
        uint32_t* out_width_px = nullptr,
        uint32_t* out_height_px = nullptr) const noexcept;

    // Always returns false: WallpaperRenderer uses WIC pre-scaled GDI DIBSection bitmaps
    // and never retains full-screen GPU ID2D1Bitmap1 textures.
    [[nodiscard]] bool HasGpuWallpaperBitmap(HMONITOR monitor) const noexcept {
        (void)monitor;
        return false;
    }

    [[nodiscard]] ColorRgba GetFallbackSolidColor() const noexcept;

    // Renders the monitor's wallpaper (or 3-tier fallback solid color) across target_rect_dip.
    // No-op when called inside ScopedPrecompositedPass (where DesktopHostWindow already populated the tile).
    void PaintMonitorWallpaper(
        const ui::PaintContext& ctx,
        HMONITOR monitor,
        const RectF& target_rect_dip);

    // Synchronous static helper that executes the 3-tier fallback resolution and WIC
    // decode-time scaling/composition to exact (target_w, target_h) PBGRA pixels.
    [[nodiscard]] static Result<core::CpuBitmapData> DecodeAndScaleWallpaperWithFallback(
        bool is_portrait,
        uint32_t target_width_px,
        uint32_t target_height_px,
        std::wstring_view configured_landscape_path,
        std::wstring_view configured_portrait_path,
        std::wstring_view system_registry_path,
        std::wstring* out_resolved_path = nullptr,
        core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill,
        ColorRgba matte_color = ColorRgba::FromHex("#1E1E2E"));

    [[nodiscard]] static Result<core::CpuBitmapData> DecodeImageCoverCropToPixels(
        const std::filesystem::path& file_path,
        uint32_t target_width_px,
        uint32_t target_height_px,
        core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill,
        ColorRgba matte_color = ColorRgba::FromHex("#1E1E2E"));

private:
    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    struct GdiWallpaperBitmap {
        HBITMAP hbitmap = nullptr;
        HDC mem_dc = nullptr;
        HGDIOBJ old_bmp = nullptr;
        HANDLE section_handle = nullptr;
        uint8_t* dib_bits = nullptr;
        uint32_t width_px = 0;
        uint32_t height_px = 0;
        uint32_t stride = 0;

        GdiWallpaperBitmap() = default;
        ~GdiWallpaperBitmap() noexcept {
            if (mem_dc != nullptr) {
                if (old_bmp != nullptr) {
                    ::SelectObject(mem_dc, old_bmp);
                    old_bmp = nullptr;
                }
                ::DeleteDC(mem_dc);
                mem_dc = nullptr;
            }
            if (hbitmap != nullptr) {
                ::DeleteObject(hbitmap);
                hbitmap = nullptr;
            }
            if (section_handle != nullptr) {
                ::CloseHandle(section_handle);
                section_handle = nullptr;
            }
            dib_bits = nullptr;
        }

        GdiWallpaperBitmap(const GdiWallpaperBitmap&) = delete;
        GdiWallpaperBitmap& operator=(const GdiWallpaperBitmap&) = delete;

        [[nodiscard]] bool IsValid() const noexcept {
            return hbitmap != nullptr && mem_dc != nullptr && dib_bits != nullptr &&
                   width_px > 0 && height_px > 0 && stride >= width_px * 4u;
        }

        bool BindMemDc() noexcept {
            if (mem_dc != nullptr) {
                return true;
            }
            if (hbitmap == nullptr || dib_bits == nullptr) {
                return false;
            }
            mem_dc = ::CreateCompatibleDC(nullptr);
            if (mem_dc == nullptr) {
                return false;
            }
            old_bmp = ::SelectObject(mem_dc, hbitmap);
            if (old_bmp == nullptr || old_bmp == HGDI_ERROR) {
                old_bmp = nullptr;
                ::DeleteDC(mem_dc);
                mem_dc = nullptr;
                return false;
            }
            return true;
        }
    };

    struct MonitorBinding {
        HMONITOR monitor = nullptr;
        uint32_t width_px = 0;
        uint32_t height_px = 0;
        bool is_portrait = false;
        uint64_t active_cache_key = 0;
        std::shared_ptr<GdiWallpaperBitmap> displayed_bitmap;
    };

    struct CachedWallpaperTexture {
        uint64_t cache_key = 0;
        uint32_t width_px = 0;
        uint32_t height_px = 0;
        bool is_portrait = false;
        bool is_fallback_only = false;
        std::wstring resolved_path;
        std::wstring cached_dib_filename;
        std::shared_ptr<GdiWallpaperBitmap> gdi_bitmap;
    };

    [[nodiscard]] static std::shared_ptr<GdiWallpaperBitmap> AllocateGdiWallpaperBitmap(
        uint32_t width_px,
        uint32_t height_px) noexcept;

    [[nodiscard]] static std::shared_ptr<GdiWallpaperBitmap> TryOpenMappedGdiWallpaperBitmap(
        const std::filesystem::path& dib_file_path,
        uint32_t width_px,
        uint32_t height_px) noexcept;

    [[nodiscard]] static std::shared_ptr<GdiWallpaperBitmap> CreateGdiWallpaperBitmap(
        const core::CpuBitmapData& cpu_data) noexcept;

    [[nodiscard]] static Result<std::shared_ptr<GdiWallpaperBitmap>> DecodeAndScaleWallpaperToGdiBitmapWithFallback(
        bool is_portrait,
        uint32_t target_width_px,
        uint32_t target_height_px,
        std::wstring_view configured_landscape_path,
        std::wstring_view configured_portrait_path,
        std::wstring_view system_registry_path,
        std::wstring* out_resolved_path = nullptr,
        const std::filesystem::path& cache_dir = {},
        std::wstring* out_cached_dib_filename = nullptr,
        bool* out_wrote_new_cache_file = nullptr,
        core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill,
        ColorRgba matte_color = ColorRgba::FromHex("#1E1E2E"));

    [[nodiscard]] static Result<std::shared_ptr<GdiWallpaperBitmap>> DecodeImageCoverCropToGdiBitmap(
        const std::filesystem::path& file_path,
        uint32_t target_width_px,
        uint32_t target_height_px,
        const std::filesystem::path& cache_dir = {},
        std::wstring* out_cached_dib_filename = nullptr,
        bool* out_wrote_new_cache_file = nullptr,
        core::WallpaperFitMode fit_mode = core::WallpaperFitMode::Fill,
        ColorRgba matte_color = ColorRgba::FromHex("#1E1E2E"));

    void PruneStaleDiskCacheFiles(uint32_t replaced_width_px, uint32_t replaced_height_px) noexcept;

    [[nodiscard]] uint64_t ComputeSpecCacheKey(
        bool is_portrait,
        uint32_t width_px,
        uint32_t height_px,
        const core::ResolvedTheme& theme,
        std::wstring_view sys_wallpaper) const noexcept;

    void SubmitAsyncDecode(
        HMONITOR monitor,
        uint64_t spec_key,
        bool is_portrait,
        uint32_t width_px,
        uint32_t height_px,
        std::wstring landscape_path,
        std::wstring portrait_path,
        std::wstring sys_path,
        core::WallpaperFitMode fit_mode,
        ColorRgba matte_color);

    void SyncOsSessionWallpaperAsync(std::wstring resolved_path);
    void SyncOsSessionSolidWallpaperAsync(ColorRgba solid_color);

    core::RenderEngine* render_engine_{nullptr};
    core::ThemeManager* theme_manager_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    core::EventBus* event_bus_{nullptr};
    WallpaperReadyCallback on_ready_;
    bool sync_system_wallpaper_{false};
    std::filesystem::path cache_dir_;
    std::atomic<uint32_t> applying_system_wallpaper_depth_{0};
    std::atomic<uint64_t> last_self_sync_tick_ms_{0};
    uint32_t precomposited_pass_depth_{0};

    std::shared_ptr<AsyncLifetime> async_lifetime_;
    std::atomic<uint64_t> generation_token_{1};
    mutable std::shared_mutex mutex_;
    ColorRgba fallback_solid_color_{ColorRgba::FromHex("#1E1E2E")};
    std::wstring last_synced_system_wallpaper_path_;
    std::optional<uint32_t> last_synced_solid_color_rgb_;

    std::unordered_map<HMONITOR, MonitorBinding> monitor_bindings_;
    std::unordered_map<uint64_t, CachedWallpaperTexture> texture_cache_;
    std::unordered_set<uint64_t> in_flight_keys_;

    mutable std::mutex solid_tile_mutex_;
    mutable std::shared_ptr<GdiWallpaperBitmap> solid_tile_bitmap_;
    mutable uint32_t solid_tile_bgra_{0};
};

} // namespace liteshell::modules::desktop
