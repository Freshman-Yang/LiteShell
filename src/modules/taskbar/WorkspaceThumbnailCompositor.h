#pragma once

#include "os/pch.h"
#include "common/Types.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "WorkspaceManager.h"

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace liteshell::modules::taskbar {

// ============================================================================
// WorkspaceThumbnailCompositor
// Dual-track GPU desktop thumbnail engine for Win+Tab virtual workspace tiles:
//   1. Inactive workspaces: one-shot DXGI Desktop Duplication -> pure-GPU D2D
//      cubic downsample to 352x198 BGRA bitmap (zero CPU readback, zero idle
//      duplication session, ~5-6 ms on leave / pre-TaskView show).
//   2. Active workspace: live DirectComposition thumbnail visuals via dwmapi
//      ordinal 147 (DwmpCreateSharedThumbnailVisual) inserted into the window's
//      DComp tree with hardware rounded-corner & viewport clips + top DComp
//      overlay surface so tile chrome never gets punched through.
// ============================================================================

class WorkspaceThumbnailCompositor {
public:
    inline static constexpr uint32_t kCapturedThumbWidthPx = 352;
    inline static constexpr uint32_t kCapturedThumbHeightPx = 198;
    inline static constexpr uint64_t kCaptureDebounceMs = 150;
    inline static constexpr size_t kMaxLiveTileWindows = 24;
    inline static constexpr float kOverlayPadDip = 4.0f;

    struct ActiveTileSyncParams {
        HWND dest_hwnd = nullptr;
        core::RenderEngine* render_engine = nullptr;
        core::SwapChainSurface* surface = nullptr;
        HMONITOR target_monitor = nullptr;
        uint32_t dpi = 96;
        float scale = 1.0f;
        RectF tile_rect_dip{};
        float corner_radius_dip = 8.0f;
        bool has_viewport_clip = false;
        RectF viewport_clip_dip{};
        // Bottom-to-top Z-ordered list of non-minimized visible windows on the
        // active workspace that intersect target_monitor's work area.
        std::vector<HWND> ordered_windows_bottom_to_top;
        bool allow_live = true;
    };

    using OverlayPaintFn = std::function<void(ID2D1DeviceContext* dc)>;

    WorkspaceThumbnailCompositor() = default;
    ~WorkspaceThumbnailCompositor() noexcept;

    WorkspaceThumbnailCompositor(const WorkspaceThumbnailCompositor&) = delete;
    WorkspaceThumbnailCompositor& operator=(const WorkspaceThumbnailCompositor&) = delete;

    // ------------------------------------------------------------------------
    // Track 1: One-Shot DXGI Desktop Duplication GPU Thumbnail Cache
    // ------------------------------------------------------------------------

    void CaptureWorkspaceDesktop(
        core::RenderEngine* render_engine,
        uint32_t workspace_id,
        HMONITOR monitor,
        bool has_non_minimized_windows);

    [[nodiscard]] ID2D1Bitmap1* GetCachedWorkspaceBitmap(
        core::RenderEngine* render_engine,
        uint32_t workspace_id,
        HMONITOR monitor) const noexcept;

    void ClearWorkspaceCache(uint32_t workspace_id, HMONITOR monitor = nullptr) noexcept;
    void PruneWorkspaceCache(const std::vector<WorkspaceDescriptor>& valid_workspaces) noexcept;
    void ClearAllCachedThumbnails() noexcept;

    // ------------------------------------------------------------------------
    // Track 2: Active Workspace Live DirectComposition Tile Compositor
    // ------------------------------------------------------------------------

    // Synchronizes live DComp thumbnail visuals for the active workspace tile.
    // Returns true when live DComp composition is active (caller should skip
    // drawing top tile chrome on the main swapchain and instead paint it via
    // PaintActiveTileOverlay).
    bool SyncActiveTileLive(const ActiveTileSyncParams& params);

    // Paints the active tile's top chrome (hover veil, window-count badge,
    // accent border ring, close button) onto the DComp overlay surface above
    // the live thumbnails and atomically commits any pending DComp tree updates.
    void PaintActiveTileOverlay(
        core::RenderEngine* render_engine,
        uint32_t dpi,
        const RectF& tile_rect_dip,
        uint64_t overlay_state_hash,
        const OverlayPaintFn& paint_fn);

    void FlushPendingCommit(core::RenderEngine* render_engine) noexcept;

    void ReleaseLiveVisuals(core::RenderEngine* render_engine, bool commit_dcomp = true) noexcept;

    [[nodiscard]] bool IsLiveActive() const noexcept { return live_active_; }
    [[nodiscard]] bool IsSharedThumbnailApiUnavailable() const noexcept {
        return shared_thumb_api_failed_;
    }

    void Shutdown(core::RenderEngine* render_engine) noexcept;

private:
    struct CacheKey {
        uint32_t workspace_id = 0;
        HMONITOR monitor = nullptr;

        bool operator==(const CacheKey& other) const noexcept {
            return workspace_id == other.workspace_id && monitor == other.monitor;
        }
    };

    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const noexcept {
            const size_t h1 = std::hash<uint32_t>{}(k.workspace_id);
            const size_t h2 = std::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.monitor));
            return h1 ^ (h2 + 0x9E3779B97F4A7C15ULL + (h1 << 6) + (h1 >> 2));
        }
    };

    struct CachedWorkspaceThumb {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        uint64_t captured_tick_ms = 0;
        uint64_t device_generation_id = 0;
    };

    struct LiveWindowThumb {
        HWND hwnd = nullptr;
        HTHUMBNAIL thumb = nullptr;
        Microsoft::WRL::ComPtr<IDCompositionVisual> visual;
        RECT last_dest_px{};
    };

    void ReleaseThumbEntriesOnly() noexcept;
    void CommitDComp(core::RenderEngine* render_engine) noexcept;

    std::unordered_map<CacheKey, CachedWorkspaceThumb, CacheKeyHash> cache_;

    // Live DComp tree resources (allocated only while Win+Tab is open)
    bool live_active_ = false;
    bool shared_thumb_api_failed_ = false;
    bool pending_dcomp_commit_ = false;
    uint64_t bound_device_gen_ = 0;
    Microsoft::WRL::ComPtr<IDCompositionVisual> parent_visual_;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> viewport_clip_vis_;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> thumb_container_vis_;
    Microsoft::WRL::ComPtr<IDCompositionRectangleClip> tile_round_clip_;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> overlay_vis_;
    Microsoft::WRL::ComPtr<IDCompositionSurface> overlay_surface_;
    bool attached_to_parent_ = false;

    std::vector<LiveWindowThumb> live_thumbs_;
    float last_scale_ = 0.0f;
    RectF last_tile_rect_dip_{};
    bool last_has_viewport_clip_ = false;
    RectF last_viewport_clip_dip_{};
    uint32_t overlay_width_px_ = 0;
    uint32_t overlay_height_px_ = 0;
    uint32_t overlay_dpi_ = 0;
    int32_t overlay_offset_x_px_ = INT32_MIN;
    int32_t overlay_offset_y_px_ = INT32_MIN;
    uint64_t overlay_painted_hash_ = 0;
    bool overlay_painted_valid_ = false;
};

} // namespace liteshell::modules::taskbar
