#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/WallpaperThumbCache.h"
#include "WindowCardHelpers.h"
#include "WindowTracker.h"
#include "WorkspaceManager.h"
#include "WorkspaceThumbnailCompositor.h"
#include "ui/Widget.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

#include <atomic>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace liteshell::modules::taskbar {

class ThumbnailPeekFlyout;

// ============================================================================
// Lightweight Win11-style Win+Tab Virtual Workspaces Overview Window
// - Lazy-created & zero idle GPU footprint (SwapChainSurface suspended when closed)
// - Viewport-virtualized live DWM thumbnails for active workspace windows
// - Cached snapshot / crisp icon fallback for parked inactive workspace windows
// - Mouse drag-and-drop window cards onto workspace tiles or "+ New desktop"
// - Right-click card context menu via shared PopupMenuWindow
// ============================================================================

class WorkspaceOverviewWindow : public os::Win32Window {
public:
    inline static constexpr float kOuterPadDip = 28.0f;
    inline static constexpr float kTopPadDip = 24.0f;
    inline static constexpr float kBottomStripHeightDip = 160.0f;
    inline static constexpr float kCardGapDip = 18.0f;
    inline static constexpr float kCardCornerRadiusDip = 10.0f;
    inline static constexpr float kCardPreviewPadDip = 10.0f;
    inline static constexpr float kCloseBtnSizeDip = 24.0f;

    // 3-tier fixed-row-height, adaptive-width bounds (aligned with AltTabSwitcherWindow)
    inline static constexpr float kNormalPreviewHeightDip = 170.0f;
    inline static constexpr float kNormalHeaderHeightDip = 36.0f;
    inline static constexpr float kNormalHeaderIconDip = 18.0f;
    inline static constexpr float kNormalMinCardWidthDip = 160.0f;
    inline static constexpr float kNormalMaxCardWidthDip = 380.0f;

    inline static constexpr float kCompactPreviewHeightDip = 136.0f;
    inline static constexpr float kCompactHeaderHeightDip = 34.0f;
    inline static constexpr float kCompactHeaderIconDip = 16.0f;
    inline static constexpr float kCompactMinCardWidthDip = 136.0f;
    inline static constexpr float kCompactMaxCardWidthDip = 308.0f;

    inline static constexpr float kDensePreviewHeightDip = 110.0f;
    inline static constexpr float kDenseHeaderHeightDip = 32.0f;
    inline static constexpr float kDenseHeaderIconDip = 16.0f;
    inline static constexpr float kDenseMinCardWidthDip = 120.0f;
    inline static constexpr float kDenseMaxCardWidthDip = 252.0f;

    inline static constexpr float kGridScrollbarGutterDip = 14.0f;

    inline static constexpr float kWsTileLabelHeightDip = 24.0f;
    inline static constexpr float kWsTileLabelGapDip = 6.0f;
    inline static constexpr float kWsTileWidthDip = 176.0f;
    inline static constexpr float kWsTileHeightDip = 99.0f;
    inline static constexpr float kWsNewTileWidthDip = 176.0f;
    inline static constexpr float kWsPinnedNewTileWidthDip = 112.0f;
    inline static constexpr float kWsTileGapDip = 16.0f;
    inline static constexpr float kWsNavBtnWidthDip = 32.0f;
    inline static constexpr float kWsNavBtnGapDip = 10.0f;
    inline static constexpr float kDragThresholdDip = 8.0f;

    inline static constexpr size_t kMaxIconCacheEntries = 256;

    WorkspaceOverviewWindow();
    ~WorkspaceOverviewWindow() noexcept override;

    WorkspaceOverviewWindow(const WorkspaceOverviewWindow&) = delete;
    WorkspaceOverviewWindow& operator=(const WorkspaceOverviewWindow&) = delete;

    bool Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker,
        WorkspaceManager* workspace_manager,
        ThumbnailPeekFlyout* thumbnail_peek_flyout);

    void Shutdown() noexcept;

    void Toggle(HMONITOR anchor_monitor = nullptr, bool from_keyboard = true);
    void Show(HMONITOR anchor_monitor = nullptr);
    void Dismiss() noexcept;

    [[nodiscard]] bool IsOverviewOpen() const noexcept { return is_open_ && IsVisible(); }

    void OnTrackedWindowsChanged();
    void OnWorkspaceStateChanged();
    void OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title);
    void OnMonitorTopologyChanged();
    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();
    void TrimResources() noexcept;

    void CaptureWorkspaceDesktopThumbnail(uint32_t workspace_id, HMONITOR preferred_monitor = nullptr);
    void PruneWorkspaceThumbnails() noexcept;
    [[nodiscard]] bool ShouldSuppressLeaveCapture() const noexcept {
        return suppress_leave_capture_ || is_open_;
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    inline static constexpr UINT_PTR kTimerIdHoverPreview = 0x57534F50u;   // 'WSOP'
    inline static constexpr UINT_PTR kTimerIdDragStripScroll = 0x57534453u; // 'WSDS'
    inline static constexpr uint32_t kHoverPreviewDelayMs = 200;
    inline static constexpr uint32_t kDragStripScrollIntervalMs = 28;

    struct WindowCard {
        TrackedWindowInstance instance;
        HTHUMBNAIL dwm_thumbnail = nullptr;
        bool dwm_thumb_valid = false;
        bool dwm_known_invalid = false;
        float aspect_ratio = 1.6f;
        float width_dip = 280.0f;
        size_t row_index = 0;
        RectF card_rect_dip{};
        RectF close_btn_rect_dip{};
        RectF preview_box_rect_dip{};
    };

    struct RowSpan {
        size_t start_index = 0;
        size_t count = 0;
        float total_width_dip = 0.0f;
    };

    struct WorkspaceTile {
        uint32_t workspace_id = 0; // 0 = "+ New desktop" tile
        std::wstring name;
        bool is_new_button = false;
        bool is_active = false;
        bool is_previewed = false;
        RectF label_rect_dip{};
        RectF tile_rect_dip{};
        RectF close_btn_rect_dip{};
    };

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    bool EnsureWindowAndSurface();
    void RebuildDataAndLayout();
    void ComputeWindowGridLayout();
    void RecalculateWindowCardRects() noexcept;
    [[nodiscard]] bool EnsureSelectedCardVisible() noexcept;
    [[nodiscard]] bool IsCardInVisibleViewport(size_t card_index) const noexcept;
    [[nodiscard]] std::pair<size_t, size_t> GetVisibleCardIndexRange() const noexcept;
    void ComputeWorkspaceStripLayout();
    void UpdateWorkspaceTileRectsForScroll() noexcept;
    void EnsureWorkspaceTileVisible(uint32_t workspace_id) noexcept;
    bool ScrollWorkspaceStripBy(float delta_dip) noexcept;
    [[nodiscard]] bool HasGridScrollbar() const noexcept {
        return max_top_row_ > 0 && !rows_.empty();
    }
    [[nodiscard]] float GetGridRowStrideDip() const noexcept {
        return (std::max)(1.0f, card_height_dip_ + kCardGapDip);
    }
    [[nodiscard]] RectF GetGridScrollbarTrackRect() const noexcept;
    [[nodiscard]] bool HasWorkspaceStripScrollbar() const noexcept {
        return ws_strip_overflow_ && ws_strip_max_scroll_x_dip_ > 0.5f;
    }
    [[nodiscard]] RectF GetWorkspaceStripScrollbarTrackRect() const noexcept;
    void UpdateDragEdgeScrollTimer(PointF cursor_dip) noexcept;
    void StopDragEdgeScrollTimer() noexcept;
    void UnregisterAllDwmThumbnails() noexcept;
    void SyncVisibleDwmThumbnails();
    [[nodiscard]] bool HasNonMinimizedWindowOnWorkspace(uint32_t workspace_id, HMONITOR monitor) const noexcept;
    [[nodiscard]] std::vector<HWND> CollectActiveWorkspaceWindowsBottomToTop(HMONITOR monitor) const;
    void SyncActiveWorkspaceLiveTile();
    void PaintActiveWorkspaceTileOverlay(size_t tile_index, bool can_close_ws, bool is_dark);
    void SwitchToWorkspaceFromOverview(uint32_t target_ws_id);
    void PaintFrame();

    void SetPreviewWorkspace(uint32_t workspace_id);
    void ActivateCard(size_t card_index);
    void CloseCardWindow(size_t card_index);
    void ShowCardContextMenu(size_t card_index, PointI screen_pt);
    void ShowWorkspaceTileContextMenu(size_t tile_index, PointI screen_pt);
    [[nodiscard]] bool IsRenamingWorkspace() const noexcept;
    void EnsureRenameEditBox();
    [[nodiscard]] RectF ComputeRenameEditRectDip(const WorkspaceTile& tile) const noexcept;
    void SyncRenameEditBoxGeometry() noexcept;
    void BeginRenameWorkspaceTile(size_t tile_index);
    void EndRenameWorkspaceTile(bool commit, bool repaint_after = true) noexcept;
    bool CompleteCardDrop(HWND dragged_hwnd, PointF drop_local_dip);

    void EnsureWallpaperThumbLoaded();
    [[nodiscard]] ID2D1Bitmap1* ResolveWallpaperThumbBitmap();
    [[nodiscard]] ID2D1Bitmap1* ResolveWallpaperBgBitmap();

    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR preferred) const noexcept;
    [[nodiscard]] RectI ResolveOverviewBoundsPx(HMONITOR monitor, uint32_t& out_dpi) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestWindowCard(
        PointF local_dip,
        bool* out_on_close_btn) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestWorkspaceTile(
        PointF local_dip,
        bool* out_on_close_btn,
        bool* out_on_label = nullptr) const noexcept;
    [[nodiscard]] ID2D1Bitmap1* ResolveCardIconBitmap(
        const TrackedWindowInstance& inst,
        uint32_t dpi,
        float desired_dip);

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    WorkspaceManager* workspace_manager_ = nullptr;
    ThumbnailPeekFlyout* thumbnail_peek_flyout_ = nullptr;
    EventBus::ScopedSubscription dismiss_flyouts_sub_;
    EventBus::ScopedSubscription wallpaper_thumb_sub_;

    core::SwapChainSurface surface_;
    WorkspaceThumbnailCompositor ws_thumb_compositor_;
    bool suppress_leave_capture_ = false;
    std::shared_ptr<AsyncLifetime> alive_token_;
    WindowCardIconCache icon_cache_;

    // Wallpaper cache: prefers shared resident DesktopWallpaperThumbCache (zero private CPU copy);
    // private pixel vectors are populated only for fallback paths (e.g. custom portrait wallpaper or non-Fill tile).
    std::shared_ptr<const core::CachedDesktopWallpaperThumb> shared_wallpaper_snap_;
    std::wstring wallpaper_thumb_key_;
    bool wallpaper_thumb_is_solid_ = false;
    bool wallpaper_thumb_loading_ = false;
    uint64_t wallpaper_thumb_seq_ = 0;
    ColorRgba wallpaper_fallback_color_{0.12f, 0.14f, 0.20f, 1.0f};
    std::vector<uint8_t> wallpaper_thumb_pixels_;
    uint32_t wallpaper_thumb_w_ = 0;
    uint32_t wallpaper_thumb_h_ = 0;
    uint32_t wallpaper_thumb_target_w_ = 0;
    uint32_t wallpaper_thumb_target_h_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> wallpaper_thumb_bitmap_;
    std::vector<uint8_t> wallpaper_bg_pixels_;
    uint32_t wallpaper_bg_w_ = 0;
    uint32_t wallpaper_bg_h_ = 0;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> wallpaper_bg_bitmap_;

    // Inline workspace rename overlay via LiteUI InlineEditBox
    ui::WidgetHost rename_widget_host_;
    std::shared_ptr<ui::Widget> rename_root_widget_;
    std::shared_ptr<ui::InlineEditBox> rename_edit_box_;
    uint32_t rename_workspace_id_ = 0;
    bool rename_committing_ = false;

    bool is_open_ = false;
    bool is_showing_ = false;
    uint64_t layout_generation_ = 0;
    bool backdrop_active_ = false;
    bool mouse_tracking_active_ = false;
    bool card_menu_open_ = false;

    uint64_t last_deactivate_tick_ms_ = 0;
    POINT last_deactivate_cursor_pt_{0, 0};
    HMONITOR last_deactivate_monitor_ = nullptr;

    HMONITOR target_monitor_ = nullptr;
    RectI target_bounds_px_{};
    uint32_t preview_workspace_id_ = 1;

    std::vector<WindowCard> cards_;
    std::vector<RowSpan> rows_;
    std::vector<WorkspaceTile> ws_tiles_;

    RectF grid_viewport_dip_{};
    RectF bottom_strip_rect_dip_{};
    RectF ws_strip_viewport_dip_{};
    RectF ws_scroll_left_btn_dip_{};
    RectF ws_scroll_right_btn_dip_{};
    bool ws_strip_overflow_ = false;
    float ws_strip_tile_w_dip_ = kWsTileWidthDip;
    float ws_strip_tile_h_dip_ = kWsTileHeightDip;
    float ws_strip_new_tile_w_dip_ = kWsNewTileWidthDip;
    float ws_strip_label_y_dip_ = 0.0f;
    float ws_strip_tile_y_dip_ = 0.0f;
    float ws_strip_scroll_x_dip_ = 0.0f;
    float ws_strip_max_scroll_x_dip_ = 0.0f;
    bool hovered_ws_scroll_left_ = false;
    bool hovered_ws_scroll_right_ = false;
    int drag_strip_scroll_dir_ = 0; // -1 = left, +1 = right, 0 = none
    float card_preview_height_dip_ = kNormalPreviewHeightDip;
    float card_header_height_dip_ = kNormalHeaderHeightDip;
    float card_header_icon_dip_ = kNormalHeaderIconDip;
    float card_height_dip_ = kNormalHeaderHeightDip + kNormalPreviewHeightDip + kCardPreviewPadDip;
    size_t top_visible_row_ = 0;
    size_t visible_rows_ = 1;
    size_t max_top_row_ = 0;
    int grid_wheel_accum_ = 0;
    ui::InlineVerticalScrollbar grid_scrollbar_;
    float grid_scrollbar_drag_offset_dip_ = 0.0f;
    ui::InlineHorizontalScrollbar ws_strip_scrollbar_;

    std::optional<size_t> selected_card_index_;
    std::optional<size_t> hovered_card_index_;
    bool hovered_card_close_ = false;
    std::optional<size_t> hovered_ws_tile_index_;
    bool hovered_ws_tile_close_ = false;
    bool hovered_ws_tile_label_ = false;
    uint32_t pending_hover_preview_ws_id_ = 0;

    // Drag-and-drop window card -> workspace tile
    bool lbutton_down_on_card_ = false;
    bool is_dragging_card_ = false;
    size_t pressed_card_index_ = 0;
    HWND dragging_hwnd_ = nullptr;
    std::wstring dragging_title_;
    PointF drag_start_dip_{0.0f, 0.0f};
    PointF drag_cursor_dip_{0.0f, 0.0f};
    std::optional<size_t> drag_drop_tile_index_;
};

} // namespace liteshell::modules::taskbar
