#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"

namespace liteshell::host {

// ============================================================================
// Top-Center Two-Stage Window Snap Layout Overlay (Zero Animation, Shell-Native)
// - Reuses LiteShell's shared Win32Window + SwapChainSurface + ThemeManager +
//   BrushAndFontCache with zero per-frame allocations and zero animations.
// - Repaints / repositions ONLY when stage or hovered zone index changes.
// - Suspends SwapChain/DComp & hides HWNDs (0 GPU buffers, 0 timers) when drag ends.
// ============================================================================

enum class SnapEdgeKind : uint8_t {
    None = 0,
    LeftHalf = 1,
    RightHalf = 2,
};

struct SnapZoneSelection {
    HMONITOR monitor{nullptr};
    RectI work_area_rect{};
    RectF zone_ratio{};
    SnapEdgeKind edge_kind{SnapEdgeKind::None};
};

class SnapLayoutOverlay final : private os::Win32Window {
public:
    SnapLayoutOverlay() = default;
    ~SnapLayoutOverlay() noexcept override;

    SnapLayoutOverlay(const SnapLayoutOverlay&) = delete;
    SnapLayoutOverlay& operator=(const SnapLayoutOverlay&) = delete;

    void Initialize(
        core::RenderEngine* render_engine,
        core::BrushAndFontCache* brush_cache,
        core::ThemeManager* theme_manager,
        os::WorkAreaManager* work_area_mgr) noexcept;

    void Shutdown() noexcept;

    void BeginWindowDrag(
        HWND dragged_hwnd,
        PointI start_cursor_pt,
        const RectI& start_window_rect,
        HMONITOR start_monitor,
        bool started_zoomed_or_snapped) noexcept;

    [[nodiscard]] std::optional<SnapZoneSelection> EndWindowDrag(
        HWND dragged_hwnd,
        bool cancelled) noexcept;

    void BeginCustomDrag(PointI start_cursor_pt) noexcept;
    void UpdateCustomDrag(PointI cursor_screen_px, bool suppress_snap) noexcept;
    [[nodiscard]] events::CustomDragSnapOutcome EndCustomDrag(
        PointI cursor_screen_px,
        bool cancelled) noexcept;

    void CancelActiveDrag() noexcept;

    [[nodiscard]] bool IsDragSessionActive() const noexcept {
        return drag_hwnd_ != nullptr || custom_drag_active_;
    }

    // Computes exact flush pixel bounds inside work_area for a normalized [0..1] zone.
    [[nodiscard]] static RectI ComputeZonePixelRect(
        const RectI& work_area,
        const RectF& zone_ratio) noexcept;

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    enum class Stage : uint8_t {
        Hidden = 0,
        PillHint = 1,
        Expanded = 2,
    };

    enum class EdgeSnapHover : uint8_t {
        None = 0,
        TopMaximize = 1,
        LeftHalf = 2,
        RightHalf = 3,
    };

    struct MonitorContext {
        HMONITOR monitor{nullptr};
        RectI work_area{};
        uint32_t dpi{kDefaultSystemDpi};
        bool is_portrait{false};
    };

    static void CALLBACK DragPollTimerProc(
        HWND hwnd,
        UINT msg,
        UINT_PTR id_event,
        DWORD time_ms) noexcept;

    void OnDragPollTick() noexcept;
    void TransitionToStage(Stage next_stage, const MonitorContext& mon_ctx);
    bool EnsureOverlayWindowAndSurface(const RectI& bounds_px, uint32_t dpi);
    bool EnsurePillWindowAndSurface(const RectI& bounds_px, uint32_t dpi);
    void RenderOverlay();
    void RenderPillOverlay();

    [[nodiscard]] MonitorContext ResolveMonitorAtPoint(PointI pt) const noexcept;
    [[nodiscard]] RectI ComputeStageBoundsPx(Stage stage, const MonitorContext& mon_ctx) const noexcept;
    [[nodiscard]] RectI ComputePillExpandTriggerRectPx(const MonitorContext& mon_ctx) const noexcept;
    [[nodiscard]] RectI ComputeExpandedKeepOpenRectPx(const MonitorContext& mon_ctx) const noexcept;
    void UpdateHoveredZone(PointI screen_pt, const MonitorContext& mon_ctx);
    [[nodiscard]] EdgeSnapHover DetectEdgeSnapHover(
        PointI screen_pt,
        const MonitorContext& mon_ctx,
        bool allow_top_maximize) const noexcept;
    void UpdateEdgeSnapPreview(PointI screen_pt, bool allow_top_maximize) noexcept;

    // Static DWM frosted-glass target zone preview window (0 SwapChain, 0 animation)
    bool EnsurePreviewWindow() noexcept;
    void ApplyPreviewGlassMaterial(bool is_dark, bool& out_translucent_backdrop) noexcept;
    void ShowOrUpdateZonePreview(const MonitorContext& mon_ctx, const RectF& zone_ratio) noexcept;
    void HideZonePreview() noexcept;
    void DestroyZonePreview() noexcept;
    static LRESULT CALLBACK PreviewWndProc(
        HWND hwnd,
        UINT msg,
        WPARAM wparam,
        LPARAM lparam) noexcept;

    void TeardownSessionAndReleaseGpu() noexcept;

    core::RenderEngine* render_engine_{nullptr};
    core::BrushAndFontCache* brush_cache_{nullptr};
    core::ThemeManager* theme_manager_{nullptr};
    os::WorkAreaManager* work_area_mgr_{nullptr};

    core::SwapChainSurface surface_;
    os::Win32Window pill_window_;
    core::SwapChainSurface pill_surface_;
    bool material_applied_{false};
    bool backdrop_active_{false};

    HWND preview_hwnd_{nullptr};
    uint32_t preview_premul_bgra_{0};
    RectI last_preview_bounds_px_{};
    bool preview_material_applied_{false};
    bool preview_last_dark_{true};
    bool preview_visible_{false};

    HWND drag_hwnd_{nullptr};
    DWORD drag_thread_id_{0};
    HMONITOR drag_start_monitor_{nullptr};
    PointI drag_start_cursor_pt_{};
    RectI drag_start_window_rect_{};
    bool started_zoomed_or_snapped_{false};
    bool custom_drag_active_{false};
    EdgeSnapHover edge_snap_hover_{EdgeSnapHover::None};
    bool drag_cancelled_{false};
    uint8_t non_movesize_ticks_{0};

    UINT_PTR poll_timer_id_{0};
    Stage stage_{Stage::Hidden};
    MonitorContext active_mon_{};
    RectI overlay_bounds_px_{};

    int32_t hovered_group_{-1};
    int32_t hovered_zone_{-1};
};

} // namespace liteshell::host
