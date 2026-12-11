#pragma once

#include "os/pch.h"
#include "core/config/ConfigCenter.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::core {

class EventBus;
class ThreadPool;
struct ResolvedTheme;

// ============================================================================
// Stateless CPU WIC Wallpaper Thumbnail, Crop/Scale, Blur & Rounded-Corner Tools
// ============================================================================

struct MonitorOrientationAspect {
    bool is_portrait = false;
    float actual_aspect = 16.0f / 9.0f;    // width / height clamped to [1/2.40, 2.40]
    float landscape_aspect = 16.0f / 9.0f; // max(w, h) / min(w, h) clamped to [1.25, 2.40]
};

[[nodiscard]] MonitorOrientationAspect QueryMonitorOrientationAspect(HMONITOR monitor = nullptr) noexcept;

[[nodiscard]] float QueryMonitorLandscapeAspect(HMONITOR monitor = nullptr) noexcept;

// Computes symmetric short-side-240px thumbnail dimensions for either landscape (aspect >= 1)
// or portrait (aspect < 1) aspect ratios.
[[nodiscard]] std::pair<uint32_t, uint32_t> ComputeDesktopWallpaperMainThumbSize(
    float aspect) noexcept;

// Applies an in-place separable box blur (approximating Gaussian blur for passes >= 3)
// onto an opaque 32bpp PBGRA pixel buffer.
void ApplySeparableBoxBlurOpaquePbgra(
    std::vector<uint8_t>& pixels,
    uint32_t width,
    uint32_t height,
    int32_t radius,
    int32_t passes = 3) noexcept;

// Bakes 4x4 supersampled rounded corners and optional subtle 1px translucent white bezel
// in-place into premultiplied 32bpp PBGRA pixels (visits only corner boxes & thin edge strips).
void BakeRoundedCornersAndBezelPbgra(
    std::vector<uint8_t>& pixels,
    uint32_t width,
    uint32_t height,
    float radius_px,
    bool draw_bezel = true) noexcept;

// Center-cover crops and resamples premultiplied 32bpp PBGRA pixels in CPU memory
// (exact area box filter for downscaling, bilinear for upscaling, memcpy fast path on match).
[[nodiscard]] std::vector<uint8_t> CropAndScalePbgra(
    const std::vector<uint8_t>& src_pixels,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t dst_w,
    uint32_t dst_h);

// Single-pass WIC decode producing an unrounded premultiplied 32bpp PBGRA thumbnail
// honoring WallpaperFitMode and fallback solid color, plus an optional native-aspect
// pre-blurred fullscreen backdrop (long edge <= 320px, opaque alpha = 255).
bool DecodeWallpaperThumbAndBackdropPbgra(
    const std::wstring& path,
    uint32_t main_w,
    uint32_t main_h,
    WallpaperFitMode fit_mode,
    ColorRgba fallback_color,
    std::vector<uint8_t>* out_main_pixels,
    std::vector<uint8_t>* out_bg_pixels,
    uint32_t* out_bg_w,
    uint32_t* out_bg_h);

// Convenience single-output WIC decode producing unrounded premultiplied 32bpp PBGRA pixels.
[[nodiscard]] std::vector<uint8_t> DecodeWallpaperThumbPbgra(
    const std::wstring& path,
    uint32_t dst_w,
    uint32_t dst_h,
    WallpaperFitMode fit_mode = WallpaperFitMode::Fill,
    ColorRgba fallback_color = ColorRgba::FromHex("#1E1E2E"));

// ============================================================================
// Shared Resident CPU-Only Cache for the Active Desktop Wallpaper
// - Warms asynchronously on boot via ThreadPool (0ms UI block, 0 resident VRAM)
// - Shared read-only across Win+Tab, Settings->About, Settings->Personalization
// ============================================================================

struct CachedDesktopWallpaperThumb {
    uint64_t generation = 0;
    WallpaperMode mode = WallpaperMode::Image;
    WallpaperFitMode fit_mode = WallpaperFitMode::Fill;
    uint32_t fallback_solid_rgba = 0;
    ColorRgba fallback_solid_color{ColorRgba::FromHex("#1E1E2E")};
    std::wstring path;

    // Unrounded primary-monitor-aspect thumbnail (short side = 240px:
    // landscape round(240 * aspect) x 240, portrait 240 x round(240 / aspect))
    // rendered according to fit_mode + fallback_solid_color.
    std::vector<uint8_t> main_pixels;
    uint32_t main_w = 0;
    uint32_t main_h = 0;
    bool is_portrait = false;

    // Opaque pre-blurred native-aspect backdrop (long edge <= 320px) for Win+Tab.
    std::vector<uint8_t> bg_pixels;
    uint32_t bg_w = 0;
    uint32_t bg_h = 0;

    bool failed = false;
};

class DesktopWallpaperThumbCache {
public:
    DesktopWallpaperThumbCache();
    ~DesktopWallpaperThumbCache();

    DesktopWallpaperThumbCache(const DesktopWallpaperThumbCache&) = delete;
    DesktopWallpaperThumbCache& operator=(const DesktopWallpaperThumbCache&) = delete;

    void Initialize(ThreadPool* thread_pool, EventBus* event_bus);
    void Shutdown() noexcept;

    // Triggers an asynchronous decode/update if the active desktop wallpaper, fit mode,
    // fallback color, or primary monitor aspect ratio changed. Safe to call repeatedly.
    void RequestRefresh(
        WallpaperMode mode,
        std::wstring wallpaper_path,
        WallpaperFitMode fit_mode,
        ColorRgba fallback_color,
        HMONITOR primary_monitor = nullptr);

    void RequestRefresh(const ResolvedTheme& theme, HMONITOR primary_monitor = nullptr);

    // Lock-free-for-readers immutable snapshot of the currently cached desktop wallpaper.
    [[nodiscard]] std::shared_ptr<const CachedDesktopWallpaperThumb> GetSnapshot() const noexcept;

    // Returns true if an async decode is currently in flight for these exact parameters.
    [[nodiscard]] bool IsPendingFor(
        std::wstring_view path,
        uint32_t main_w,
        uint32_t main_h,
        WallpaperFitMode fit_mode,
        uint32_t fallback_solid_rgba) const noexcept;

    // Returns true if an async decode is currently in flight for this wallpaper path.
    [[nodiscard]] bool IsPendingForPath(std::wstring_view path) const noexcept;

    // Returns true if an async decode is currently in flight for this wallpaper path and orientation.
    [[nodiscard]] bool IsPendingForPathAndOrientation(
        std::wstring_view path,
        bool is_portrait) const noexcept;

private:
    struct SharedState {
        mutable std::mutex mutex;
        bool alive = true;
        uint64_t request_seq = 0;
        uint64_t published_generation = 0;

        bool has_pending = false;
        WallpaperMode pending_mode = WallpaperMode::Image;
        WallpaperFitMode pending_fit_mode = WallpaperFitMode::Fill;
        uint32_t pending_fallback_rgba = 0;
        uint32_t pending_main_w = 0;
        uint32_t pending_main_h = 0;
        std::wstring pending_path;

        std::shared_ptr<const CachedDesktopWallpaperThumb> snapshot;
    };

    ThreadPool* thread_pool_{nullptr};
    EventBus* event_bus_{nullptr};
    std::shared_ptr<SharedState> state_;
};

} // namespace liteshell::core
