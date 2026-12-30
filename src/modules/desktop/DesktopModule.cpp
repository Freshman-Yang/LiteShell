#include "os/pch.h"
#include "DesktopModule.h"
#include "common/Constants.h"
#include "common/I18n.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/TextureResourcePool.h"
#include "os/system/PowerAndSession.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"
#define TaskbarVisibilityMode OsTaskbarVisibilityMode
#include "os/window/WorkAreaManager.h"
#undef TaskbarVisibilityMode
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PinnedItemsManager.h"
#include "ui/controls/MessageDialogWindow.h"
#include "DesktopGridView.h"
#include "DesktopStateStore.h"
#include "WallpaperRenderer.h"
#include <windowsx.h>

namespace liteshell::modules {

namespace desktop {

// ============================================================================
// Per-Monitor Desktop Host Window (Locked at HWND_BOTTOM + Occlusion Sleep)
// ============================================================================

class DesktopHostWindow final : public os::Win32Window {
public:
    DesktopHostWindow(
        const ShellHostContext& ctx,
        DesktopStateStore* state_store,
        WallpaperRenderer* wallpaper_renderer,
        shell_view::OleDragDropEngine* drag_drop_engine,
        const os::MonitorInfo& mon_info,
        ResolvedMonitorHardwareId hw_id,
        DesktopGridView::ViewMutationCallback on_view_mutation,
        DesktopGridView::ZoomTierStepCallback on_zoom_step,
        DesktopGridView::SortReassignCallback on_sort_reassign,
        DesktopGridView::ExclusiveActivateCallback on_exclusive_activate)
        : ctx_(ctx),
          state_store_(state_store),
          wallpaper_renderer_(wallpaper_renderer),
          drag_drop_engine_(drag_drop_engine),
          monitor_info_(mon_info),
          hw_id_(std::move(hw_id)),
          on_reconcile_(on_view_mutation) {
        grid_view_ = std::make_shared<DesktopGridView>(
            ctx_,
            state_store_,
            wallpaper_renderer_,
            drag_drop_engine_,
            mon_info.handle,
            hw_id_.monitor_id);
        grid_view_->SetOnViewMutation(std::move(on_view_mutation));
        grid_view_->SetOnZoomTierStep(std::move(on_zoom_step));
        grid_view_->SetOnSortReassign(std::move(on_sort_reassign));
        grid_view_->SetOnExclusiveActivate(std::move(on_exclusive_activate));
    }

    ~DesktopHostWindow() noexcept override {
        ShutdownWindow();
    }

    bool CreateAndBind() {
        os::WindowCreateParams params{};
        params.class_name = kDesktopWindowClass;
        params.window_name = L"LiteShell Desktop Host";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style = WS_EX_TOOLWINDOW;
        params.bounds = monitor_info_.monitor_rect;

        if (!Create(params)) {
            return false;
        }

        const HWND hwnd = GetHwnd();
        grid_view_->AttachHostWindow(hwnd);
        grid_view_->UpdateMonitorGeometry(
            monitor_info_.handle,
            hw_id_,
            monitor_info_.device_name,
            monitor_info_.monitor_rect,
            monitor_info_.work_area_rect,
            monitor_info_.dpi,
            monitor_info_.is_primary,
            monitor_info_.is_portrait);

        widget_host_.BindWindowAndSurface(
            hwnd,
            nullptr,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);
        widget_host_.SetDpi(monitor_info_.dpi);
        widget_host_.SetRootWidget(grid_view_);
        widget_host_.SetInvalidateCallback([this](const RectF& dirty_dip) {
            InvalidateDipRect(dirty_dip);
        });

        widget_host_.UpdateLayout(GetViewSizeDip());

        if (drag_drop_engine_ != nullptr) {
            (void)drag_drop_engine_->RegisterWindowDropTarget(
                hwnd,
                grid_view_->BuildDropTargetCallbacks());
            drop_target_registered_ = true;
        }

        if (wallpaper_renderer_ != nullptr) {
            wallpaper_renderer_->EnsureMonitorWallpaper(
                monitor_info_.handle,
                monitor_info_.monitor_rect.Width(),
                monitor_info_.monitor_rect.Height(),
                monitor_info_.is_portrait,
                true);
        }

        RequestRepaint(true);

        allow_bottom_zorder_change_ = true;
        SetZOrder(HWND_BOTTOM);
        Show(SW_SHOWNOACTIVATE);
        allow_bottom_zorder_change_ = false;
        ::UpdateWindow(hwnd);
        ::GdiFlush();

        return true;
    }

    [[nodiscard]] const RectI& GetMonitorRect() const noexcept {
        return monitor_info_.monitor_rect;
    }

    [[nodiscard]] bool IsPrimary() const noexcept {
        return monitor_info_.is_primary;
    }

    void ShutdownWindow() noexcept {
        if (grid_view_ != nullptr) {
            grid_view_->CancelInlineRenameIfActive();
        }
        if (drop_target_registered_ && drag_drop_engine_ != nullptr && GetHwnd() != nullptr) {
            drag_drop_engine_->RevokeWindowDropTarget(GetHwnd());
            drop_target_registered_ = false;
        }
        ReleaseTileRenderResources();
        Destroy();
    }

    void UpdateMonitorTopology(const os::MonitorInfo& new_info, const ResolvedMonitorHardwareId& new_hw_id) {
        const bool pos_changed =
            (new_info.monitor_rect != monitor_info_.monitor_rect);

        monitor_info_ = new_info;
        hw_id_ = new_hw_id;

        if (pos_changed) {
            PlaceAtBottomZOrder();
            SetBounds(
                monitor_info_.monitor_rect,
                SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }

        widget_host_.SetDpi(monitor_info_.dpi);

        grid_view_->UpdateMonitorGeometry(
            monitor_info_.handle,
            hw_id_,
            monitor_info_.device_name,
            monitor_info_.monitor_rect,
            monitor_info_.work_area_rect,
            monitor_info_.dpi,
            monitor_info_.is_primary,
            monitor_info_.is_portrait);
        widget_host_.UpdateLayout(GetViewSizeDip());

        if (wallpaper_renderer_ != nullptr) {
            wallpaper_renderer_->EnsureMonitorWallpaper(
                monitor_info_.handle,
                monitor_info_.monitor_rect.Width(),
                monitor_info_.monitor_rect.Height(),
                monitor_info_.is_portrait);
        }

        RequestRepaint(true);
    }

    void UpdateWorkArea(const RectI& new_work_area_px) {
        monitor_info_.work_area_rect = new_work_area_px;
        grid_view_->UpdateMonitorGeometry(
            monitor_info_.handle,
            hw_id_,
            monitor_info_.device_name,
            monitor_info_.monitor_rect,
            monitor_info_.work_area_rect,
            monitor_info_.dpi,
            monitor_info_.is_primary,
            monitor_info_.is_portrait);
        RequestRepaint(true);
    }

    // Suspend hit-testing, timers, and repainting when monitor is covered by
    // a maximized window or fullscreen exclusive game / remote desktop.
    void SetOcclusionState(events::OcclusionState state) {
        const bool now_occluded = (state != events::OcclusionState::Normal);
        if (is_occluded_ == now_occluded) {
            occlusion_state_ = state;
            if (!now_occluded && dirty_while_occluded_) {
                dirty_while_occluded_ = false;
                RequestRepaint(true);
            }
            return;
        }
        occlusion_state_ = state;
        is_occluded_ = now_occluded;

        if (is_occluded_) {
            if (grid_view_ != nullptr) {
                grid_view_->ClearTransientInteractionStates();
            }
            widget_host_.ReleaseCapturedWidget();
            widget_host_.GetAnimations().CancelAll();
            // Stop WidgetHost's internal VSync timer cleanly so internal_timer_running_ stays in sync
            widget_host_.SuspendAnimationTimer();
            ReleaseTileRenderResources();
        } else {
            dirty_while_occluded_ = false;
            RequestRepaint(true);
        }
    }

    void OnWallpaperReady() {
        const int32_t win_w = (std::max)(1, monitor_info_.monitor_rect.Width());
        const int32_t win_h = (std::max)(1, monitor_info_.monitor_rect.Height());
        AccumulateDirtyRectPx(RectI{0, 0, win_w, win_h});
        if (occlusion_state_ == events::OcclusionState::FullscreenExclusiveGame) {
            dirty_while_occluded_ = true;
            return;
        }
        if (IsValid()) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    }

    [[nodiscard]] bool IsOccluded() const noexcept { return is_occluded_; }
    [[nodiscard]] HMONITOR GetMonitorHandle() const noexcept { return monitor_info_.handle; }
    [[nodiscard]] const os::MonitorInfo& GetMonitorInfo() const noexcept { return monitor_info_; }
    [[nodiscard]] DesktopGridView* GetGridView() const noexcept { return grid_view_.get(); }

    void RecreateAfterDeviceLost() {
        ReleaseTileRenderResources();
        RequestRepaint(true);
    }

    void InvalidateDipRect(const RectF& dirty_dip) {
        const int32_t win_w = (std::max)(1, monitor_info_.monitor_rect.Width());
        const int32_t win_h = (std::max)(1, monitor_info_.monitor_rect.Height());
        if (dirty_dip.IsEmpty()) {
            return;
        }

        const uint32_t dpi = monitor_info_.dpi > 0 ? monitor_info_.dpi : kDefaultSystemDpi;
        const float scale = GetDpiScaleFactor(dpi);
        const RectI dirty_px{
            std::clamp(static_cast<int32_t>(std::floor(dirty_dip.left * scale)), 0, win_w),
            std::clamp(static_cast<int32_t>(std::floor(dirty_dip.top * scale)), 0, win_h),
            std::clamp(static_cast<int32_t>(std::ceil(dirty_dip.right * scale)), 0, win_w),
            std::clamp(static_cast<int32_t>(std::ceil(dirty_dip.bottom * scale)), 0, win_h),
        };
        if (dirty_px.IsEmpty()) {
            return;
        }

        AccumulateDirtyRectPx(dirty_px);
        if (is_occluded_) {
            dirty_while_occluded_ = true;
            return;
        }
        if (IsValid()) {
            const RECT win_rc{dirty_px.left, dirty_px.top, dirty_px.right, dirty_px.bottom};
            ::InvalidateRect(GetHwnd(), &win_rc, FALSE);
        }
    }

    void RequestRepaint(bool full_surface = false) {
        const int32_t win_w = (std::max)(1, monitor_info_.monitor_rect.Width());
        const int32_t win_h = (std::max)(1, monitor_info_.monitor_rect.Height());
        if (full_surface) {
            AccumulateDirtyRectPx(RectI{0, 0, win_w, win_h});
        }
        if (is_occluded_) {
            dirty_while_occluded_ = true;
            return;
        }
        if (!IsValid()) {
            return;
        }
        if (full_surface) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        } else if (!pending_dirty_rect_px_.IsEmpty()) {
            const RECT win_rc{
                pending_dirty_rect_px_.left,
                pending_dirty_rect_px_.top,
                pending_dirty_rect_px_.right,
                pending_dirty_rect_px_.bottom,
            };
            ::InvalidateRect(GetHwnd(), &win_rc, FALSE);
        }
    }

    void RenderFrameIfNeeded(bool force_full = false) {
        if (is_occluded_) {
            if (force_full || !pending_dirty_rect_px_.IsEmpty()) {
                dirty_while_occluded_ = true;
            }
            return;
        }
        (void)widget_host_.TickVSyncFrame();
        if (force_full) {
            RequestRepaint(true);
        } else if (!pending_dirty_rect_px_.IsEmpty() && IsValid()) {
            const RECT win_rc{
                pending_dirty_rect_px_.left,
                pending_dirty_rect_px_.top,
                pending_dirty_rect_px_.right,
                pending_dirty_rect_px_.bottom,
            };
            ::InvalidateRect(GetHwnd(), &win_rc, FALSE);
        }
    }

    void TrimTileResources() noexcept {
        if (widget_host_.HasActiveFrameWork()) {
            return;
        }
        if (grid_view_ != nullptr &&
            (grid_view_->IsMarqueeActive() || grid_view_->IsInternalDragActive())) {
            return;
        }
        ReleaseTileRenderResources();
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        // 1. Forward Win10 Owner-Draw Context Menu messages
        if (ctx_.contextMenuHost != nullptr) {
            if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM ||
                msg == WM_MEASUREITEM || msg == WM_MENUCHAR) {
                if (auto res = ctx_.contextMenuHost->HandleMenuMessage(GetHwnd(), msg, wparam, lparam)) {
                    return res;
                }
            }
        }

        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_WINDOWPOSCHANGING: {
                // Strictly lock Desktop Host window at bottom of Z-order.
                // Once positioned at bottom, block OS-initiated Z-order promotions (e.g. on desktop click,
                // focus change, last-window minimize, or file rename completion) with SWP_NOZORDER so DWM
                // never executes a redundant full-screen Z-order recomposition or drops MPO planes.
                // However, on secondary monitors (which are not GetShellWindow() / pdesk->spwndShell),
                // verify O(1) that no visible non-desktop window has slipped below us; if one did,
                // allow HWND_BOTTOM without SWP_NOZORDER so the desktop sinks back to true bottom.
                auto* wp = reinterpret_cast<WINDOWPOS*>(lparam);
                if (wp != nullptr) {
                    wp->hwndInsertAfter = HWND_BOTTOM;
                    wp->flags |= SWP_NOOWNERZORDER;
                    bool needs_sink_to_bottom = allow_bottom_zorder_change_;
                    if (!needs_sink_to_bottom && GetHwnd() != nullptr &&
                        GetHwnd() != ::GetShellWindow()) {
                        HWND next = ::GetWindow(GetHwnd(), GW_HWNDNEXT);
                        for (int hops = 0; next != nullptr && hops < 128; ++hops, next = ::GetWindow(next, GW_HWNDNEXT)) {
                            if (!::IsWindowVisible(next) || ::IsIconic(next) ||
                                os::ShellHooks::IsWindowCloaked(next)) {
                                continue;
                            }
                            if (next == ::GetShellWindow()) {
                                continue;
                            }
                            wchar_t cls[64]{};
                            if (::GetClassNameW(next, cls, static_cast<int>(std::size(cls))) > 0 &&
                                std::wcscmp(cls, kDesktopWindowClass) == 0) {
                                continue;
                            }
                            needs_sink_to_bottom = true;
                            break;
                        }
                    }
                    if (needs_sink_to_bottom) {
                        wp->flags &= ~static_cast<UINT>(SWP_NOZORDER);
                    } else {
                        wp->flags |= SWP_NOZORDER;
                    }
                }
                return 0;
            }

            case WM_ACTIVATE: {
                if (LOWORD(wparam) != WA_INACTIVE) {
                    if (is_occluded_) {
                        SetOcclusionState(events::OcclusionState::Normal);
                    } else if (dirty_while_occluded_) {
                        dirty_while_occluded_ = false;
                        RequestRepaint(true);
                    }
                    if (LOWORD(wparam) == WA_CLICKACTIVE && ctx_.eventBus != nullptr) {
                        POINT pt{0, 0};
                        ::GetCursorPos(&pt);
                        if (!os::Win32Window::IsCursorOnTaskbarWindow(pt)) {
                            ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{});
                        }
                    }
                }
                break;
            }

            case WM_NCHITTEST: {
                if (is_occluded_) {
                    return HTNOWHERE;
                }
                break;
            }

            case WM_SYSCHAR: {
                if (static_cast<wchar_t>(wparam) == L'\r') {
                    return 0; // Suppress Win32 DefWindowProcW MessageBeep on Alt+Enter
                }
                break;
            }

            case WM_SYSCOMMAND: {
                if ((wparam & 0xFFF0u) == SC_CLOSE) {
                    ShowDesktopShutdownDialog();
                    return 0;
                }
                break;
            }

            case WM_CLOSE: {
                // Swallow external WM_CLOSE so desktop host windows are never destroyed;
                // interactive Alt+F4 is handled above via WM_SYSCOMMAND(SC_CLOSE).
                return 0;
            }

            case WM_CONTEXTMENU: {
                if (is_occluded_ || grid_view_ == nullptr) {
                    return 0;
                }
                const int32_t x = GET_X_LPARAM(lparam);
                const int32_t y = GET_Y_LPARAM(lparam);
                const bool from_kb = (x == -1 && y == -1);
                if (grid_view_->HandleContextMenuMessage(PointI{x, y}, from_kb)) {
                    return 0;
                }
                break;
            }

            case WM_SETTINGCHANGE: {
                if (wparam == SPI_SETDESKWALLPAPER) {
                    if (wallpaper_renderer_ == nullptr || !wallpaper_renderer_->IsApplyingSystemWallpaper()) {
                        if (ctx_.themeManager != nullptr) {
                            (void)ctx_.themeManager->HandleSystemBroadcastMessage(msg, wparam, lparam);
                        }
                        if (wallpaper_renderer_ != nullptr) {
                            wallpaper_renderer_->RefreshAllMonitors();
                        }
                    }
                }
                if (ctx_.desktopModel != nullptr) {
                    const bool prev_pc = ctx_.desktopModel->ShowThisPc();
                    const bool prev_rb = ctx_.desktopModel->ShowRecycleBin();
                    const bool prev_cp = ctx_.desktopModel->ShowControlPanel();
                    const bool prev_uf = ctx_.desktopModel->ShowUserFolder();
                    const bool prev_net = ctx_.desktopModel->ShowNetwork();
                    const bool changed = ctx_.desktopModel->RefreshVirtualIconConfig();
                    if (changed ||
                        prev_pc != ctx_.desktopModel->ShowThisPc() ||
                        prev_rb != ctx_.desktopModel->ShowRecycleBin() ||
                        prev_cp != ctx_.desktopModel->ShowControlPanel() ||
                        prev_uf != ctx_.desktopModel->ShowUserFolder() ||
                        prev_net != ctx_.desktopModel->ShowNetwork()) {
                        ctx_.desktopModel->RefreshNow(true);
                    }
                }
                break;
            }

            default:
                break;
        }

        if (is_occluded_) {
            if (msg == WM_TIMER) {
                widget_host_.SuspendAnimationTimer();
                ::KillTimer(GetHwnd(), wparam);
                return 0;
            }
            if ((msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) ||
                (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
                msg == WM_POINTERDOWN || msg == WM_POINTERUPDATE || msg == WM_POINTERUP) {
                return 0;
            }
        }

        if (msg == WM_TIMER && wparam == kIdleTileTrimTimerId) {
            ::KillTimer(GetHwnd(), kIdleTileTrimTimerId);
            idle_tile_trim_armed_ = false;
            const ui::Widget* focused = widget_host_.GetFocusedWidget();
            const bool active_rename = (focused != nullptr && focused->GetImeCaretRectDip().has_value());
            if (!widget_host_.HasActiveFrameWork() && !active_rename && pending_dirty_rect_px_.IsEmpty()) {
                ReleaseTileRenderResources();
                if (ctx_.renderEngine != nullptr) {
                    ctx_.renderEngine->TrimDxgiDevice();
                }
            }
            return 0;
        }

        if (msg == WM_TIMER && wparam == DesktopGridView::kSlowRenameTimerId) {
            if (is_occluded_) {
                ::KillTimer(GetHwnd(), wparam);
            } else if (grid_view_ != nullptr) {
                grid_view_->HandleSlowRenameTimer();
                if (!pending_dirty_rect_px_.IsEmpty()) {
                    RenderFrameIfNeeded(false);
                    ::UpdateWindow(GetHwnd());
                }
            }
            return 0;
        }

        if (msg == WM_TIMER && wparam == DesktopGridView::kDragPageFlipTimerId) {
            if (is_occluded_) {
                ::KillTimer(GetHwnd(), wparam);
            } else if (grid_view_ != nullptr) {
                grid_view_->HandleDragPageFlipTimer();
                if (!pending_dirty_rect_px_.IsEmpty()) {
                    RenderFrameIfNeeded(false);
                    ::UpdateWindow(GetHwnd());
                }
            }
            return 0;
        }

        const auto res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        if (!pending_dirty_rect_px_.IsEmpty()) {
            RenderFrameIfNeeded(false);
        }
        if (res.has_value()) {
            return res;
        }

        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        HDC hdc_paint = ::BeginPaint(GetHwnd(), &ps);
        dirty_while_occluded_ = false;

        const int32_t win_w = (std::max)(1, monitor_info_.monitor_rect.Width());
        const int32_t win_h = (std::max)(1, monitor_info_.monitor_rect.Height());
        RectI paint_rc_px{
            ps.rcPaint.left,
            ps.rcPaint.top,
            ps.rcPaint.right,
            ps.rcPaint.bottom,
        };
        if (!pending_dirty_rect_px_.IsEmpty()) {
            if (paint_rc_px.IsEmpty()) {
                paint_rc_px = pending_dirty_rect_px_;
            } else {
                paint_rc_px.left = (std::min)(paint_rc_px.left, pending_dirty_rect_px_.left);
                paint_rc_px.top = (std::min)(paint_rc_px.top, pending_dirty_rect_px_.top);
                paint_rc_px.right = (std::max)(paint_rc_px.right, pending_dirty_rect_px_.right);
                paint_rc_px.bottom = (std::max)(paint_rc_px.bottom, pending_dirty_rect_px_.bottom);
            }
            pending_dirty_rect_px_ = {};
        }

        paint_rc_px = paint_rc_px.Intersect(RectI{0, 0, win_w, win_h});
        if (hdc_paint != nullptr && !paint_rc_px.IsEmpty()) {
            PaintDirtyRegionToDc(hdc_paint, paint_rc_px);
        }

        ::EndPaint(GetHwnd(), &ps);
    }

    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override {
        os::MonitorInfo updated_info = monitor_info_;
        updated_info.dpi = (new_dpi > 0) ? new_dpi : kDefaultSystemDpi;

        HMONITOR mon = updated_info.handle;
        if (mon == nullptr && GetHwnd() != nullptr) {
            mon = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
            updated_info.handle = mon;
        }

        bool got_live_monitor = false;
        if (mon != nullptr) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(mon, &mi) != FALSE) {
                updated_info.monitor_rect = FromWin32Rect(mi.rcMonitor);
                updated_info.work_area_rect = FromWin32Rect(mi.rcWork);
                updated_info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                updated_info.is_portrait =
                    (updated_info.monitor_rect.Height() > updated_info.monitor_rect.Width());
                got_live_monitor = true;
            }
        }
        if (!got_live_monitor) {
            updated_info.monitor_rect = suggested_rect;
            updated_info.work_area_rect = suggested_rect;
            updated_info.is_portrait =
                (updated_info.monitor_rect.Height() > updated_info.monitor_rect.Width());
        }
        if (ctx_.workAreaMgr != nullptr && mon != nullptr) {
            if (const os::MonitorInfo* managed = ctx_.workAreaMgr->FindMonitor(mon);
                managed != nullptr &&
                managed->dpi == updated_info.dpi &&
                !managed->work_area_rect.IsEmpty()) {
                updated_info.work_area_rect = managed->work_area_rect;
            }
        }

        UpdateMonitorTopology(updated_info, hw_id_);
        if (on_reconcile_) {
            on_reconcile_();
        }
    }

public:
    void PlaceAtBottomZOrder() noexcept {
        allow_bottom_zorder_change_ = true;
        SetZOrder(HWND_BOTTOM);
        allow_bottom_zorder_change_ = false;
    }

private:
    inline static constexpr int32_t kMaxDesktopPaintTileDimPx = 512;
    inline static constexpr UINT_PTR kIdleTileTrimTimerId = 0x4454524Du; // 'DTRM'

    [[nodiscard]] SizeF GetViewSizeDip() const noexcept {
        const uint32_t dpi = monitor_info_.dpi > 0 ? monitor_info_.dpi : kDefaultSystemDpi;
        return SizeF{
            PhysicalToDip((std::max)(1, monitor_info_.monitor_rect.Width()), dpi),
            PhysicalToDip((std::max)(1, monitor_info_.monitor_rect.Height()), dpi),
        };
    }

    void AccumulateDirtyRectPx(const RectI& rc_px) noexcept {
        if (rc_px.IsEmpty()) {
            return;
        }
        if (pending_dirty_rect_px_.IsEmpty()) {
            pending_dirty_rect_px_ = rc_px;
        } else {
            pending_dirty_rect_px_.left = (std::min)(pending_dirty_rect_px_.left, rc_px.left);
            pending_dirty_rect_px_.top = (std::min)(pending_dirty_rect_px_.top, rc_px.top);
            pending_dirty_rect_px_.right = (std::max)(pending_dirty_rect_px_.right, rc_px.right);
            pending_dirty_rect_px_.bottom = (std::max)(pending_dirty_rect_px_.bottom, rc_px.bottom);
        }
    }

    void ReleaseTileRenderResources() noexcept {
        if (idle_tile_trim_armed_ && IsValid()) {
            ::KillTimer(GetHwnd(), kIdleTileTrimTimerId);
        }
        idle_tile_trim_armed_ = false;
        if (tile_d2d_context_ != nullptr) {
            tile_d2d_context_->SetTarget(nullptr);
        }
        tile_gdi_interop_.Reset();
        tile_cpu_read_bitmap_.Reset();
        tile_target_bitmap_.Reset();
        tile_d2d_context_.Reset();
        tile_device_generation_ = 0;
    }

    void ShowDesktopShutdownDialog() {
        static bool s_shutdown_dialog_open = false;
        if (s_shutdown_dialog_open) {
            return;
        }
        s_shutdown_dialog_open = true;

        if (grid_view_ != nullptr) {
            grid_view_->CancelInlineRenameIfActive();
        }

        constexpr int kBtnShutdown = 101;
        constexpr int kBtnRestart = 102;
        constexpr int kBtnSleep = 103;
        constexpr int kBtnCancel = IDCANCEL;

        ui::MessageDialogRequest req{};
        req.owner_hwnd = nullptr;
        req.tone = ui::MessageDialogTone::Question;
        req.custom_icon = core::FluentIconGlyph::PowerButton;
        req.title = std::wstring(TrZhEn(L"关闭 Windows", L"Shut Down Windows"));
        req.message = std::wstring(TrZhEn(
            L"你希望计算机执行什么操作？按 Enter 键立即关机，或使用方向键切换选项。",
            L"What do you want the computer to do? Press Enter to shut down, or use arrow keys to choose."));
        req.buttons = {
            ui::MessageDialogButton{
                kBtnShutdown,
                std::wstring(Tr(StringId::StartMenuShutdown)),
                ui::MessageDialogButtonStyle::Primary},
            ui::MessageDialogButton{
                kBtnRestart,
                std::wstring(Tr(StringId::StartMenuRestart)),
                ui::MessageDialogButtonStyle::Secondary},
            ui::MessageDialogButton{
                kBtnSleep,
                std::wstring(Tr(StringId::StartMenuSleep)),
                ui::MessageDialogButtonStyle::Secondary},
            ui::MessageDialogButton{
                kBtnCancel,
                std::wstring(TrZhEn(L"取消", L"Cancel")),
                ui::MessageDialogButtonStyle::Secondary},
        };
        req.default_button_id = kBtnShutdown;
        req.cancel_button_id = kBtnCancel;

        const auto res = ui::MessageDialogWindow::ShowModal(req);
        s_shutdown_dialog_open = false;

        if (res.button_id == kBtnShutdown) {
            (void)os::PowerAndSession::ShutdownSystem(os::PowerAndSession::IsShiftKeyPressed());
        } else if (res.button_id == kBtnRestart) {
            (void)os::PowerAndSession::RestartSystem(os::PowerAndSession::IsShiftKeyPressed());
        } else if (res.button_id == kBtnSleep) {
            (void)os::PowerAndSession::EnterSleep();
        }
    }

    bool EnsureTileRenderResources() noexcept {
        if (ctx_.renderEngine == nullptr || !ctx_.renderEngine->IsInitialized()) {
            return false;
        }

        const uint64_t cur_gen = ctx_.renderEngine->GetDeviceGenerationId();
        if (tile_d2d_context_ != nullptr &&
            tile_target_bitmap_ != nullptr &&
            tile_device_generation_ == cur_gen) {
            return true;
        }

        ReleaseTileRenderResources();

        auto dc_res = ctx_.renderEngine->CreateDeviceContext();
        if (dc_res.IsError() || dc_res.Value() == nullptr) {
            return false;
        }
        tile_d2d_context_ = dc_res.Value();
        tile_d2d_context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        const D2D1_SIZE_U tile_size = D2D1::SizeU(
            static_cast<UINT32>(kMaxDesktopPaintTileDimPx),
            static_cast<UINT32>(kMaxDesktopPaintTileDimPx));

        // Prefer GDI-compatible D2D target bitmap so ID2D1GdiInteropRenderTarget::GetDC can BitBlt
        // directly to ps.hdc with zero GPU->CPU readback stall, all within the shared ID2D1Device2 domain.
        D2D1_BITMAP_PROPERTIES1 gdi_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_GDI_COMPATIBLE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            static_cast<float>(kDefaultSystemDpi),
            static_cast<float>(kDefaultSystemDpi));

        HRESULT hr = tile_d2d_context_->CreateBitmap(tile_size, nullptr, 0, &gdi_props, &tile_target_bitmap_);
        if (SUCCEEDED(hr) && tile_target_bitmap_ != nullptr) {
            (void)tile_d2d_context_.As(&tile_gdi_interop_);
        }

        if (tile_target_bitmap_ == nullptr || tile_gdi_interop_ == nullptr) {
            tile_gdi_interop_.Reset();
            tile_target_bitmap_.Reset();

            D2D1_BITMAP_PROPERTIES1 target_props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                static_cast<float>(kDefaultSystemDpi),
                static_cast<float>(kDefaultSystemDpi));
            hr = tile_d2d_context_->CreateBitmap(tile_size, nullptr, 0, &target_props, &tile_target_bitmap_);
            if (FAILED(hr) || tile_target_bitmap_ == nullptr) {
                ReleaseTileRenderResources();
                return false;
            }

            D2D1_BITMAP_PROPERTIES1 cpu_props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                static_cast<float>(kDefaultSystemDpi),
                static_cast<float>(kDefaultSystemDpi));
            (void)tile_d2d_context_->CreateBitmap(tile_size, nullptr, 0, &cpu_props, &tile_cpu_read_bitmap_);
        }

        tile_device_generation_ = cur_gen;
        return true;
    }

    bool EnsureCpuReadFallbackBitmap() noexcept {
        if (tile_cpu_read_bitmap_ != nullptr) {
            return true;
        }
        if (tile_d2d_context_ == nullptr) {
            return false;
        }
        const D2D1_SIZE_U tile_size = D2D1::SizeU(
            static_cast<UINT32>(kMaxDesktopPaintTileDimPx),
            static_cast<UINT32>(kMaxDesktopPaintTileDimPx));
        D2D1_BITMAP_PROPERTIES1 cpu_props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            static_cast<float>(kDefaultSystemDpi),
            static_cast<float>(kDefaultSystemDpi));
        return SUCCEEDED(tile_d2d_context_->CreateBitmap(
                   tile_size,
                   nullptr,
                   0,
                   &cpu_props,
                   &tile_cpu_read_bitmap_)) &&
               tile_cpu_read_bitmap_ != nullptr;
    }

    void PaintDirtyRegionToDc(HDC hdc_paint, const RectI& dirty_rc_px) {
        if (hdc_paint == nullptr || dirty_rc_px.IsEmpty()) {
            return;
        }

        (void)widget_host_.TickVSyncFrame();
        widget_host_.UpdateLayout(GetViewSizeDip());

        const uint32_t dpi = monitor_info_.dpi > 0 ? monitor_info_.dpi : kDefaultSystemDpi;
        const float scale = GetDpiScaleFactor(dpi);
        const bool has_active_overlay = widget_host_.HasActiveFrameWork();

        ColorRgba fallback_color{0.118f, 0.118f, 0.180f, 1.0f};
        if (wallpaper_renderer_ != nullptr) {
            fallback_color = wallpaper_renderer_->GetFallbackSolidColor();
        } else if (ctx_.themeManager != nullptr) {
            fallback_color = ctx_.themeManager->GetResolvedTheme().fallback_solid_color;
        }

        for (int32_t tile_top = dirty_rc_px.top;
             tile_top < dirty_rc_px.bottom;
             tile_top += kMaxDesktopPaintTileDimPx) {
            const int32_t tile_bottom = (std::min)(dirty_rc_px.bottom, tile_top + kMaxDesktopPaintTileDimPx);

            for (int32_t tile_left = dirty_rc_px.left;
                 tile_left < dirty_rc_px.right;
                 tile_left += kMaxDesktopPaintTileDimPx) {
                const int32_t tile_right = (std::min)(dirty_rc_px.right, tile_left + kMaxDesktopPaintTileDimPx);
                const RectI tile_rc_px{tile_left, tile_top, tile_right, tile_bottom};
                const int32_t tile_w = tile_rc_px.Width();
                const int32_t tile_h = tile_rc_px.Height();
                if (tile_w <= 0 || tile_h <= 0) {
                    continue;
                }

                const RectF tile_rc_dip{
                    static_cast<float>(tile_rc_px.left) / scale,
                    static_cast<float>(tile_rc_px.top) / scale,
                    static_cast<float>(tile_rc_px.right) / scale,
                    static_cast<float>(tile_rc_px.bottom) / scale,
                };

                const bool has_fg =
                    has_active_overlay ||
                    (grid_view_ != nullptr && grid_view_->HasForegroundContentInRect(tile_rc_dip));

                // Fast Path: 0 D2D overhead & 0 GPU texture upload when tile only covers wallpaper
                if (!has_fg && wallpaper_renderer_ != nullptr) {
                    (void)wallpaper_renderer_->BlitMonitorWallpaperToDc(
                        hdc_paint,
                        monitor_info_.handle,
                        tile_rc_px,
                        tile_rc_px.TopLeft());
                    continue;
                }

                if (!EnsureTileRenderResources() || ctx_.brushFontCache == nullptr) {
                    if (wallpaper_renderer_ != nullptr) {
                        (void)wallpaper_renderer_->BlitMonitorWallpaperToDc(
                            hdc_paint,
                            monitor_info_.handle,
                            tile_rc_px,
                            tile_rc_px.TopLeft());
                    }
                    continue;
                }

                // Prefer GDI BitBlt directly into the GDI-compatible 512x512 D2D target inside BeginDraw()
                // so desktop tile wallpaper fills avoid repeated 1 MB CopyFromMemory/UpdateSubresource
                // staging bursts that permanently expand GPU driver Write-Combine upload pools.
                bool copied_wallpaper = false;
                if (tile_gdi_interop_ == nullptr && wallpaper_renderer_ != nullptr) {
                    copied_wallpaper = wallpaper_renderer_->CopyMonitorWallpaperRegionToBitmap(
                        monitor_info_.handle,
                        tile_rc_px,
                        tile_target_bitmap_.Get(),
                        PointI{0, 0});
                }

                tile_d2d_context_->SetTarget(tile_target_bitmap_.Get());
                tile_d2d_context_->SetDpi(
                    static_cast<float>(kDefaultSystemDpi),
                    static_cast<float>(kDefaultSystemDpi));
                tile_d2d_context_->BeginDraw();
                tile_d2d_context_->SetTransform(D2D1::Matrix3x2F::Identity());

                if (tile_gdi_interop_ != nullptr && wallpaper_renderer_ != nullptr) {
                    HDC bg_hdc = nullptr;
                    if (SUCCEEDED(tile_gdi_interop_->GetDC(D2D1_DC_INITIALIZE_MODE_CLEAR, &bg_hdc)) &&
                        bg_hdc != nullptr) {
                        copied_wallpaper = wallpaper_renderer_->BlitMonitorWallpaperToDc(
                            bg_hdc,
                            monitor_info_.handle,
                            RectI{0, 0, tile_w, tile_h},
                            tile_rc_px.TopLeft());
                        RECT update_rc = copied_wallpaper
                            ? RECT{0, 0, tile_w, tile_h}
                            : RECT{0, 0, 0, 0};
                        (void)tile_gdi_interop_->ReleaseDC(&update_rc);
                    }
                }

                if (!copied_wallpaper) {
                    tile_d2d_context_->Clear(D2D1::ColorF(
                        fallback_color.r,
                        fallback_color.g,
                        fallback_color.b,
                        fallback_color.a));
                }

                const D2D1_RECT_F clip_px = D2D1::RectF(
                    0.0f,
                    0.0f,
                    static_cast<float>(tile_w),
                    static_cast<float>(tile_h));
                tile_d2d_context_->PushAxisAlignedClip(clip_px, D2D1_ANTIALIAS_MODE_ALIASED);

                // Map DIPs directly to tile physical pixels: p_px = p_dip * scale - tile_origin_px.
                // Subtracting exact integer pixel origins avoids `/ scale` binary float rounding drift
                // between full-surface 512px tiles and partial per-item dirty rects (e.g. at 125% DPI).
                tile_d2d_context_->SetTransform(D2D1::Matrix3x2F(
                    scale,
                    0.0f,
                    0.0f,
                    scale,
                    -static_cast<float>(tile_rc_px.left),
                    -static_cast<float>(tile_rc_px.top)));

                {
                    WallpaperRenderer::ScopedPrecompositedPass precomp_guard(wallpaper_renderer_);
                    ui::PaintContext paint_ctx{};
                    paint_ctx.dc = tile_d2d_context_.Get();
                    paint_ctx.brushes = ctx_.brushFontCache;
                    paint_ctx.textures = ctx_.texturePool;
                    paint_ctx.engine = ctx_.renderEngine;
                    paint_ctx.dpi = dpi;
                    paint_ctx.scale_factor = scale;
                    paint_ctx.clip_rect_dip = tile_rc_dip;
                    paint_ctx.accumulated_opacity = 1.0f;

                    widget_host_.PaintTree(paint_ctx);
                }

                tile_d2d_context_->SetTransform(D2D1::Matrix3x2F::Identity());
                tile_d2d_context_->PopAxisAlignedClip();

                bool blitted_to_window = false;
                if (tile_gdi_interop_ != nullptr) {
                    HDC d2d_hdc = nullptr;
                    if (SUCCEEDED(tile_gdi_interop_->GetDC(D2D1_DC_INITIALIZE_MODE_COPY, &d2d_hdc)) &&
                        d2d_hdc != nullptr) {
                        blitted_to_window = ::BitBlt(
                                                hdc_paint,
                                                tile_rc_px.left,
                                                tile_rc_px.top,
                                                tile_w,
                                                tile_h,
                                                d2d_hdc,
                                                0,
                                                0,
                                                SRCCOPY) != FALSE;
                        RECT empty_sub_rc{0, 0, 0, 0};
                        (void)tile_gdi_interop_->ReleaseDC(&empty_sub_rc);
                    }
                }

                const HRESULT end_hr = tile_d2d_context_->EndDraw();
                tile_d2d_context_->SetTarget(nullptr);

                if (end_hr == D2DERR_RECREATE_TARGET ||
                    end_hr == DXGI_ERROR_DEVICE_REMOVED ||
                    end_hr == DXGI_ERROR_DEVICE_RESET) {
                    ReleaseTileRenderResources();
                    if (ctx_.renderEngine != nullptr) {
                        (void)ctx_.renderEngine->HandleDeviceLost();
                    }
                    return;
                }

                if (!blitted_to_window && SUCCEEDED(end_hr) && EnsureCpuReadFallbackBitmap()) {
                    const D2D1_POINT_2U dst_pt = D2D1::Point2U(0, 0);
                    const D2D1_RECT_U src_rc = D2D1::RectU(
                        0,
                        0,
                        static_cast<UINT32>(tile_w),
                        static_cast<UINT32>(tile_h));
                    if (SUCCEEDED(tile_cpu_read_bitmap_->CopyFromBitmap(
                            &dst_pt,
                            tile_target_bitmap_.Get(),
                            &src_rc))) {
                        D2D1_MAPPED_RECT mapped{};
                        if (SUCCEEDED(tile_cpu_read_bitmap_->Map(D2D1_MAP_OPTIONS_READ, &mapped)) &&
                            mapped.bits != nullptr && mapped.pitch >= static_cast<UINT32>(tile_w * 4)) {
                            BITMAPINFO bmi{};
                            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                            bmi.bmiHeader.biWidth = static_cast<LONG>(mapped.pitch / 4u);
                            bmi.bmiHeader.biHeight = -static_cast<LONG>(tile_h);
                            bmi.bmiHeader.biPlanes = 1;
                            bmi.bmiHeader.biBitCount = 32;
                            bmi.bmiHeader.biCompression = BI_RGB;
                            (void)::SetDIBitsToDevice(
                                hdc_paint,
                                tile_rc_px.left,
                                tile_rc_px.top,
                                static_cast<DWORD>(tile_w),
                                static_cast<DWORD>(tile_h),
                                0,
                                0,
                                0,
                                static_cast<UINT>(tile_h),
                                mapped.bits,
                                &bmi,
                                DIB_RGB_COLORS);
                            (void)tile_cpu_read_bitmap_->Unmap();
                        }
                    }
                }
            }
        }

        if (tile_d2d_context_ != nullptr && IsValid()) {
            ::SetTimer(GetHwnd(), kIdleTileTrimTimerId, 1500u, nullptr);
            idle_tile_trim_armed_ = true;
        }
    }

    ShellHostContext ctx_{};
    DesktopStateStore* state_store_{nullptr};
    WallpaperRenderer* wallpaper_renderer_{nullptr};
    shell_view::OleDragDropEngine* drag_drop_engine_{nullptr};
    os::MonitorInfo monitor_info_{};
    ResolvedMonitorHardwareId hw_id_{};
    DesktopGridView::ViewMutationCallback on_reconcile_;

    ui::WidgetHost widget_host_;
    std::shared_ptr<DesktopGridView> grid_view_;

    Microsoft::WRL::ComPtr<ID2D1DeviceContext> tile_d2d_context_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> tile_target_bitmap_;
    Microsoft::WRL::ComPtr<ID2D1GdiInteropRenderTarget> tile_gdi_interop_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> tile_cpu_read_bitmap_;
    uint64_t tile_device_generation_{0};
    RectI pending_dirty_rect_px_{};

    events::OcclusionState occlusion_state_{events::OcclusionState::Normal};
    bool is_occluded_{false};
    bool dirty_while_occluded_{false};
    bool drop_target_registered_{false};
    bool allow_bottom_zorder_change_{true};
    bool idle_tile_trim_armed_{false};
};

// ============================================================================
// Virtual-Screen Shell Proxy Window (Unified GetShellWindow() for UAC)
// ============================================================================
// Windows consent.exe!CuipPaintDesktop queries GetWindowRect(GetShellWindow()) and
// blits Local\Microsoft-Windows-DesktopBackground at (0, 0) of the virtual-screen
// Secure Desktop snapshot (SM_CXVIRTUALSCREEN x SM_CYVIRTUALSCREEN). Keeping this
// zero-redirection-bitmap virtual-screen window as GetShellWindow() across both
// single-monitor and multi-monitor topologies avoids SetShellWindow handoffs on
// monitor hot-plug/unplug while ensuring every monitor receives its exact wallpaper
// on the Secure Desktop. Activation is synchronously forwarded to a DesktopHostWindow
// so Win+D / empty-workspace focus preserves all desktop keyboard shortcuts.
//
// Intentional non-goal: Do NOT attempt to route UAC Secure Desktop dialog placement
// onto secondary monitors via sei.hwnd / focus-stealing workarounds. Windows'
// AicLaunchAdminProcess / appinfo / consent.exe / CredentialUIBroker pipeline applies
// undocumented Z-band, UIAccess, and app-execution-alias checks and defaults UAC
// prompts to the primary monitor in many paths even under stock explorer.exe.

class DesktopShellProxyWindow final : public os::Win32Window {
public:
    using UacBgHandler = std::function<LRESULT(HWND, size_t)>;
    using FocusTargetResolver = std::function<HWND()>;

    DesktopShellProxyWindow(UacBgHandler on_uac_bg, FocusTargetResolver resolve_focus_target)
        : on_uac_bg_(std::move(on_uac_bg)),
          resolve_focus_target_(std::move(resolve_focus_target)) {}

    ~DesktopShellProxyWindow() noexcept override {
        ShutdownWindow();
    }

    void ShutdownWindow() noexcept {
        shutting_down_ = true;
        Destroy();
    }

    bool CreateAndRegister(const RectI& virtual_bounds, HWND* out_registered_shell_hwnd) {
        if (virtual_bounds.Width() <= 0 || virtual_bounds.Height() <= 0) {
            return false;
        }

        os::WindowCreateParams params{};
        params.class_name = kDesktopShellWindowClass;
        params.window_name = L"LiteShell Desktop Shell";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
        params.bounds = virtual_bounds;

        if (!Create(params)) {
            return false;
        }

        const HWND hwnd = GetHwnd();
        allow_zorder_change_ = true;
        SetZOrder(HWND_BOTTOM);
        const bool registered = os::ShellHooks::RegisterAsDesktopShellWindow(hwnd) ||
            (::GetShellWindow() == hwnd);
        if (!registered) {
            allow_zorder_change_ = false;
            ShutdownWindow();
            return false;
        }
        if (out_registered_shell_hwnd != nullptr) {
            *out_registered_shell_hwnd = hwnd;
        }
        Show(SW_SHOWNOACTIVATE);
        allow_zorder_change_ = false;
        return true;
    }

    void UpdateBounds(const RectI& virtual_bounds) noexcept {
        if (!IsValid() || virtual_bounds.Width() <= 0 || virtual_bounds.Height() <= 0) {
            return;
        }
        RECT cur{};
        if (::GetWindowRect(GetHwnd(), &cur) &&
            cur.left == virtual_bounds.left &&
            cur.top == virtual_bounds.top &&
            cur.right == virtual_bounds.right &&
            cur.bottom == virtual_bounds.bottom) {
            return;
        }
        allow_zorder_change_ = true;
        ::SetWindowPos(
            GetHwnd(),
            HWND_BOTTOM,
            virtual_bounds.left,
            virtual_bounds.top,
            virtual_bounds.Width(),
            virtual_bounds.Height(),
            SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        allow_zorder_change_ = false;
    }

    void PlaceAtBottomZOrder() noexcept {
        if (!IsValid()) {
            return;
        }
        allow_zorder_change_ = true;
        SetZOrder(HWND_BOTTOM);
        allow_zorder_change_ = false;
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_NCHITTEST:
                return HTTRANSPARENT;

            case WM_CLOSE:
                return 0;

            case WM_SYSCOMMAND:
                if ((wparam & 0xFFF0u) == SC_CLOSE) {
                    if (!shutting_down_ && resolve_focus_target_) {
                        const HWND target = resolve_focus_target_();
                        if (target != nullptr && target != GetHwnd() && ::IsWindow(target)) {
                            ::PostMessageW(target, WM_SYSCOMMAND, wparam, lparam);
                        }
                    }
                    return 0;
                }
                break;

            case WM_ACTIVATE:
                if (LOWORD(wparam) != WA_INACTIVE && !shutting_down_ &&
                    !redirecting_activation_ && resolve_focus_target_) {
                    const HWND target = resolve_focus_target_();
                    if (target != nullptr && target != GetHwnd() && ::IsWindow(target)) {
                        redirecting_activation_ = true;
                        (void)::SetActiveWindow(target);
                        redirecting_activation_ = false;
                        return 0;
                    }
                }
                break;

            case 0x0034:
                if (wparam == 6u && on_uac_bg_) {
                    return on_uac_bg_(GetHwnd(), static_cast<size_t>(lparam));
                }
                break;

            case WM_WINDOWPOSCHANGING: {
                auto* wp = reinterpret_cast<WINDOWPOS*>(lparam);
                if (wp != nullptr) {
                    wp->hwndInsertAfter = HWND_BOTTOM;
                    wp->flags |= SWP_NOOWNERZORDER;
                    if (!allow_zorder_change_) {
                        wp->flags |= SWP_NOZORDER;
                    }
                }
                return 0;
            }

            default:
                break;
        }
        return std::nullopt;
    }

private:
    UacBgHandler on_uac_bg_;
    FocusTargetResolver resolve_focus_target_;
    bool allow_zorder_change_{true};
    bool shutting_down_{false};
    bool redirecting_activation_{false};
};

// ============================================================================
// DesktopModule: L4 IShellModule Implementation
// ============================================================================

class DesktopModule final : public IShellModule {
public:
    DesktopModule() = default;
    ~DesktopModule() override {
        Shutdown();
    }

    std::string_view GetModuleId() const noexcept override {
        return "LiteShell.Module.Desktop";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        if (initialized_) {
            return true;
        }
        ctx_ = ctx;

        if (ctx_.configCenter != nullptr) {
            I18n::SetLanguageByCode(ctx_.configCenter->GetConfig().general.language);
        }

        if (!state_store_.Initialize(ctx_.configCenter, ctx_.threadPool)) {
            return false;
        }

        std::filesystem::path wp_cache_dir;
        if (ctx_.configCenter != nullptr && !ctx_.configCenter->GetCacheDir().empty()) {
            wp_cache_dir = ctx_.configCenter->GetCacheDir() / L"wallpaper";
        }

        if (!wallpaper_renderer_.Initialize(
                ctx_.renderEngine,
                ctx_.themeManager,
                ctx_.threadPool,
                ctx_.eventBus,
                [this](HMONITOR ready_monitor) {
                    OnWallpaperTextureReady(ready_monitor);
                },
                true,
                std::move(wp_cache_dir))) {
            return false;
        }

        (void)drag_drop_engine_.Initialize(
            ctx_.fileOpEngine,
            ctx_.pinnedMgr,
            ctx_.eventBus);

        if (ctx_.fileOpEngine != nullptr) {
            ctx_.fileOpEngine->SetDesktopLayoutRestoreCallback(
                [this](const std::vector<shell_view::DesktopGridCoordDelta>& deltas, bool is_undo) {
                    OnRestoreDesktopLayoutCoordinates(deltas, is_undo);
                });
        }

        SubscribeEvents();
        initialized_ = true;
        return true;
    }

    void Start() override {
        if (!initialized_ || started_) {
            return;
        }
        started_ = true;

        std::vector<os::MonitorInfo> monitors = QueryInitialMonitors();
        RebuildOrUpdateMonitorWindows(monitors);
        ReconcileAndDistributeDesktopItems();
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        if (!initialized_) {
            return;
        }

        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config)) {
            bool show_checkboxes = false;
            if (ctx_.configCenter != nullptr) {
                const auto cfg = ctx_.configCenter->GetConfig();
                I18n::SetLanguageByCode(cfg.general.language);
                show_checkboxes = cfg.file_manager.show_item_checkboxes;
            }
            for (auto& [mon, win] : monitor_windows_) {
                (void)mon;
                if (win != nullptr && win->GetGridView() != nullptr) {
                    win->GetGridView()->SetShowItemCheckboxes(show_checkboxes);
                    win->GetGridView()->RefreshCellGeometry();
                }
            }
            ReconcileAndDistributeDesktopItems();
            if (ctx_.desktopModel != nullptr) {
                ctx_.desktopModel->RequestRefreshAsync();
            }
        }

        // Theme/wallpaper/shortcut-arrow updates are handled via ThemeAndMaterialChangedEvent
        // so toggling shortcut arrows does not flush WallpaperRenderer or repaint twice.
    }

    void TrimResources() override {
        wallpaper_renderer_.TrimInactiveTextures();
        for (auto& [mon, win] : monitor_windows_) {
            (void)mon;
            if (win != nullptr) {
                win->TrimTileResources();
            }
        }
    }

    void Shutdown() noexcept override {
        if (!initialized_) {
            return;
        }
        if (async_alive_) {
            async_alive_->store(false, std::memory_order_release);
        }
        reconcile_pending_ = false;

        topology_sub_.Reset();
        work_area_sub_.Reset();
        occlusion_sub_.Reset();
        namespace_sub_.Reset();
        recycle_bin_sub_.Reset();
        view_options_sub_.Reset();
        item_checkboxes_sub_.Reset();
        tablet_posture_sub_.Reset();
        theme_sub_.Reset();
        device_lost_sub_.Reset();
        assoc_changed_sub_.Reset();
        icon_changed_sub_.Reset();

        if (ctx_.fileOpEngine != nullptr) {
            ctx_.fileOpEngine->SetDesktopLayoutRestoreCallback(nullptr);
        }

        if (shell_proxy_window_ != nullptr) {
            shell_proxy_window_->ShutdownWindow();
            shell_proxy_window_.reset();
        }
        registered_shell_hwnd_ = nullptr;

        for (auto& [mon, host_win] : monitor_windows_) {
            (void)mon;
            if (host_win != nullptr) {
                host_win->ShutdownWindow();
            }
        }
        monitor_windows_.clear();

        drag_drop_engine_.Shutdown();
        wallpaper_renderer_.Shutdown();
        state_store_.Shutdown();

        started_ = false;
        initialized_ = false;
    }

private:
    void SubscribeEvents() {
        if (ctx_.eventBus == nullptr) {
            return;
        }

        topology_sub_ = ctx_.eventBus->SubscribeScoped<events::DisplayTopologyChangedEvent>(
            [this](const events::DisplayTopologyChangedEvent& ev) {
                OnDisplayTopologyChanged(ev);
            });

        work_area_sub_ = ctx_.eventBus->SubscribeScoped<events::WorkAreaChangedEvent>(
            [this](const events::WorkAreaChangedEvent& ev) {
                OnWorkAreaChanged(ev);
            });

        occlusion_sub_ = ctx_.eventBus->SubscribeScoped<events::MonitorOcclusionChangedEvent>(
            [this](const events::MonitorOcclusionChangedEvent& ev) {
                OnMonitorOcclusionChanged(ev);
            });

        namespace_sub_ = ctx_.eventBus->SubscribeScoped<events::DesktopNamespaceChangedEvent>(
            [this](const events::DesktopNamespaceChangedEvent& ev) {
                OnDesktopNamespaceChanged(ev);
            });

        recycle_bin_sub_ = ctx_.eventBus->SubscribeScoped<events::RecycleBinStateChangedEvent>(
            [this](const events::RecycleBinStateChangedEvent& /*ev*/) {
                ReconcileAndDistributeDesktopItems();
            });

        view_options_sub_ = ctx_.eventBus->SubscribeScoped<events::ShellViewOptionsChangedEvent>(
            [this](const events::ShellViewOptionsChangedEvent& /*ev*/) {
                ReconcileAndDistributeDesktopItems();
            });

        item_checkboxes_sub_ = ctx_.eventBus->SubscribeScoped<events::ItemCheckboxesChangedEvent>(
            [this](const events::ItemCheckboxesChangedEvent& ev) {
                for (auto& [mon, win] : monitor_windows_) {
                    (void)mon;
                    if (win != nullptr && win->GetGridView() != nullptr) {
                        win->GetGridView()->SetShowItemCheckboxes(ev.showItemCheckboxes);
                    }
                }
                RepaintAllMonitorWindows(true);
            });

        tablet_posture_sub_ = ctx_.eventBus->SubscribeScoped<events::TabletPostureChangedEvent>(
            [this](const events::TabletPostureChangedEvent& ev) {
                for (auto& [mon, win] : monitor_windows_) {
                    (void)mon;
                    if (win != nullptr && win->GetGridView() != nullptr) {
                        win->GetGridView()->SetTabletPosture(ev.isTabletPosture);
                    }
                }
                RepaintAllMonitorWindows(true);
            });

        theme_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [this](const events::ThemeAndMaterialChangedEvent& ev) {
                for (auto& [mon, win] : monitor_windows_) {
                    (void)mon;
                    if (win != nullptr && win->GetGridView() != nullptr) {
                        win->GetGridView()->RefreshCellGeometry();
                    }
                }
                if (ev.wallpaperChanged) {
                    wallpaper_renderer_.RefreshAllMonitors();
                }
                RepaintAllMonitorWindows(true);
            });

        device_lost_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent& /*ev*/) {
                wallpaper_renderer_.OnDeviceLostRecovered();
                for (auto& [mon, win] : monitor_windows_) {
                    (void)mon;
                    if (win != nullptr) {
                        win->RecreateAfterDeviceLost();
                    }
                }
            });

        assoc_changed_sub_ = ctx_.eventBus->SubscribeScoped<events::FileAssociationChangedEvent>(
            [this](const events::FileAssociationChangedEvent& /*ev*/) {
                RepaintAllMonitorWindows(true);
            });

        icon_changed_sub_ = ctx_.eventBus->SubscribeScoped<events::ShellItemIconChangedEvent>(
            [this](const events::ShellItemIconChangedEvent& ev) {
                bool affects_desktop = ev.paths.empty();
                if (!affects_desktop && ctx_.desktopModel != nullptr) {
                    const std::wstring personal = ctx_.desktopModel->GetPersonalDesktopPath().wstring();
                    const std::wstring pub = ctx_.desktopModel->GetPublicDesktopPath().wstring();
                    auto is_desktop_or_child = [](const std::wstring& root, const std::wstring& candidate) -> bool {
                        if (root.empty() || candidate.size() < root.size()) {
                            return false;
                        }
                        if (::CompareStringOrdinal(
                                candidate.data(),
                                static_cast<int>(root.size()),
                                root.data(),
                                static_cast<int>(root.size()),
                                TRUE) != CSTR_EQUAL) {
                            return false;
                        }
                        if (candidate.size() == root.size()) {
                            return true;
                        }
                        const wchar_t sep = candidate[root.size()];
                        return sep == L'\\' || sep == L'/';
                    };
                    for (const auto& p : ev.paths) {
                        if (is_desktop_or_child(personal, p) || is_desktop_or_child(pub, p)) {
                            affects_desktop = true;
                            break;
                        }
                    }
                }
                if (affects_desktop) {
                    // Icon/attribute notifications only require repainting visible page icons;
                    // directory structural changes are handled by DesktopNamespaceModel's coalesced watcher.
                    RepaintAllMonitorWindows(true);
                }
            });
    }

    [[nodiscard]] std::vector<os::MonitorInfo> QueryInitialMonitors() const {
        if (ctx_.workAreaMgr != nullptr) {
            const auto& mons = ctx_.workAreaMgr->GetMonitors();
            if (!mons.empty()) {
                return mons;
            }
        }

        // Fallback single primary monitor descriptor if WorkAreaManager hasn't enumerated yet
        os::MonitorInfo fallback{};
        const POINT pt_zero{0, 0};
        fallback.handle = ::MonitorFromPoint(pt_zero, MONITOR_DEFAULTTOPRIMARY);
        fallback.device_name = L"PRIMARY_DISPLAY";
        fallback.dpi = os::Win32Window::GetDpiForMonitorSafe(fallback.handle);
        fallback.is_primary = true;

        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (fallback.handle != nullptr && ::GetMonitorInfoW(fallback.handle, &mi)) {
            fallback.device_name = mi.szDevice;
            fallback.monitor_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
            fallback.work_area_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
            fallback.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        } else {
            const int32_t cx = ::GetSystemMetrics(SM_CXSCREEN);
            const int32_t cy = ::GetSystemMetrics(SM_CYSCREEN);
            fallback.monitor_rect = RectI{0, 0, cx, cy};
            fallback.work_area_rect = fallback.monitor_rect;
        }
        fallback.is_portrait = fallback.monitor_rect.Height() > fallback.monitor_rect.Width();
        return {fallback};
    }

    void RebuildOrUpdateMonitorWindows(const std::vector<os::MonitorInfo>& monitors) {
        if (monitors.empty()) {
            return;
        }

        std::vector<std::wstring> gdi_names;
        gdi_names.reserve(monitors.size());
        std::unordered_set<HMONITOR> active_handles;
        active_handles.reserve(monitors.size());
        for (const auto& m : monitors) {
            gdi_names.push_back(m.device_name);
            active_handles.insert(m.handle);
        }

        const std::vector<ResolvedMonitorHardwareId> resolved_hw_ids =
            DesktopStateStore::ResolveMonitorHardwareIds(gdi_names);

        // Destroy windows for disconnected monitors
        for (auto it = monitor_windows_.begin(); it != monitor_windows_.end();) {
            if (!active_handles.contains(it->first)) {
                if (it->second != nullptr) {
                    it->second->ShutdownWindow();
                }
                it = monitor_windows_.erase(it);
            } else {
                ++it;
            }
        }

        if (registered_shell_hwnd_ != nullptr && !::IsWindow(registered_shell_hwnd_)) {
            registered_shell_hwnd_ = nullptr;
        }

        // Create or update windows for active monitors
        for (size_t idx = 0; idx < monitors.size(); ++idx) {
            const auto& m = monitors[idx];
            const ResolvedMonitorHardwareId hw_id = (idx < resolved_hw_ids.size())
                ? resolved_hw_ids[idx]
                : ResolvedMonitorHardwareId{.monitor_id = m.device_name, .hardware_instance_id = m.device_name};

            auto it = monitor_windows_.find(m.handle);
            if (it != monitor_windows_.end() && it->second != nullptr) {
                it->second->UpdateMonitorTopology(m, hw_id);
            } else {
                auto host_win = std::make_unique<DesktopHostWindow>(
                    ctx_,
                    &state_store_,
                    &wallpaper_renderer_,
                    &drag_drop_engine_,
                    m,
                    hw_id,
                    [this]() { ReconcileAndDistributeDesktopItems(); },
                    [this](int32_t dir) { OnZoomTierStep(dir); },
                    [this](shell_view::ShellSortField field, bool asc) { OnExplicitSortItems(field, asc); },
                    [this](HMONITOR active_mon) { ClearSelectionExceptMonitor(active_mon); });

                if (host_win->CreateAndBind()) {
                    monitor_windows_[m.handle] = std::move(host_win);
                }
            }
        }

        // Maintain a single virtual-screen GetShellWindow() proxy across 1-monitor and
        // multi-monitor topologies so monitor hot-plug/unplug only updates its bounds
        // without ever requiring a SetShellWindow handoff.
        const RectI virtual_bounds = QueryVirtualScreenBounds(monitors);
        if (shell_proxy_window_ == nullptr || !shell_proxy_window_->IsValid()) {
            shell_proxy_window_ = std::make_unique<DesktopShellProxyWindow>(
                [this](HWND shell_hwnd, size_t requested_bytes) noexcept -> LRESULT {
                    return HandleUacDesktopBackgroundRequest(shell_hwnd, requested_bytes);
                },
                [this]() noexcept -> HWND {
                    return ResolveFocusHostWindow();
                });
            if (!shell_proxy_window_->CreateAndRegister(virtual_bounds, &registered_shell_hwnd_)) {
                shell_proxy_window_.reset();
            }
        } else {
            shell_proxy_window_->UpdateBounds(virtual_bounds);
            if (::GetShellWindow() != shell_proxy_window_->GetHwnd()) {
                if (os::ShellHooks::RegisterAsDesktopShellWindow(shell_proxy_window_->GetHwnd())) {
                    registered_shell_hwnd_ = shell_proxy_window_->GetHwnd();
                }
            }
        }

        for (auto& [mon, win] : monitor_windows_) {
            (void)mon;
            if (win != nullptr && win->IsValid()) {
                win->PlaceAtBottomZOrder();
            }
        }
        if (shell_proxy_window_ != nullptr && shell_proxy_window_->IsValid()) {
            shell_proxy_window_->PlaceAtBottomZOrder();
        }

        // Update per-monitor horizontal neighbor edge flags so shared multi-monitor borders
        // don't accidentally trigger edge auto-page-flip during slow cross-monitor drags.
        for (const auto& m : monitors) {
            auto win_it = monitor_windows_.find(m.handle);
            if (win_it == monitor_windows_.end() || win_it->second == nullptr ||
                win_it->second->GetGridView() == nullptr) {
                continue;
            }
            bool has_left = false;
            bool has_right = false;
            for (const auto& other : monitors) {
                if (other.handle == m.handle) {
                    continue;
                }
                const bool vertical_overlap =
                    (other.monitor_rect.bottom > m.monitor_rect.top) &&
                    (other.monitor_rect.top < m.monitor_rect.bottom);
                if (!vertical_overlap) {
                    continue;
                }
                if (other.monitor_rect.right <= m.monitor_rect.left + 8 &&
                    other.monitor_rect.right >= m.monitor_rect.left - 8) {
                    has_left = true;
                }
                if (other.monitor_rect.left >= m.monitor_rect.right - 8 &&
                    other.monitor_rect.left <= m.monitor_rect.right + 8) {
                    has_right = true;
                }
            }
            win_it->second->GetGridView()->SetMonitorNeighborEdges(has_left, has_right);
        }
    }

    void ClearSelectionExceptMonitor(HMONITOR active_monitor) {
        for (auto& [mon, win] : monitor_windows_) {
            if (mon != active_monitor && win != nullptr && win->GetGridView() != nullptr) {
                win->GetGridView()->ClearSelection();
            }
        }
    }

    [[nodiscard]] std::vector<MonitorGridCapacity> CollectActiveMonitorCapacities(
        const DesktopViewState& view_state,
        size_t expected_item_count = 0) {
        std::vector<MonitorGridCapacity> capacities;
        capacities.reserve(monitor_windows_.size());
        for (auto& [mon, win] : monitor_windows_) {
            (void)mon;
            if (win != nullptr && win->GetGridView() != nullptr) {
                const size_t hint_count = win->GetGridView()->IsPrimaryMonitor() ? expected_item_count : 0u;
                win->GetGridView()->SyncViewMetricsForCapacity(view_state, hint_count);
                capacities.push_back(win->GetGridView()->GetGridCapacity());
            }
        }
        return capacities;
    }

    void ReconcileAndDistributeDesktopItems() {
        if (ctx_.desktopModel == nullptr || monitor_windows_.empty()) {
            return;
        }

        const DesktopViewState view_state = state_store_.GetViewState();
        std::vector<shell_view::ShellNamespaceItem> raw_items =
            ctx_.desktopModel->GetSortedItems(view_state.sort_by, view_state.sort_ascending);

        const std::vector<MonitorGridCapacity> capacities =
            CollectActiveMonitorCapacities(view_state, raw_items.size());
        if (capacities.empty()) {
            return;
        }

        std::vector<ResolvedDesktopItemPlacement> placements =
            state_store_.ResolvePlacementsForMonitors(raw_items, capacities);

        std::unordered_map<HMONITOR, std::vector<DesktopCellVisualItem>> per_monitor_items;
        for (size_t i = 0; i < raw_items.size() && i < placements.size(); ++i) {
            DesktopCellVisualItem cell_item{};
            cell_item.item = std::move(raw_items[i]);
            cell_item.placement = std::move(placements[i]);
            const HMONITOR target_mon = cell_item.placement.active_monitor;
            per_monitor_items[target_mon].push_back(std::move(cell_item));
        }

        for (auto& [mon, win] : monitor_windows_) {
            if (win == nullptr || win->GetGridView() == nullptr) {
                continue;
            }
            auto it = per_monitor_items.find(mon);
            if (it != per_monitor_items.end()) {
                win->GetGridView()->SetMonitorItems(std::move(it->second), view_state);
            } else {
                win->GetGridView()->SetMonitorItems({}, view_state);
            }
            win->RenderFrameIfNeeded(false);
        }
    }

    void OnZoomTierStep(int32_t direction) {
        if (state_store_.StepIconSizeTier(direction)) {
            ReconcileAndDistributeDesktopItems();
        }
    }

    void OnExplicitSortItems(shell_view::ShellSortField field, bool ascending) {
        if (ctx_.desktopModel == nullptr || monitor_windows_.empty()) {
            return;
        }

        const DesktopViewState view_state = state_store_.GetViewState();
        const std::vector<MonitorGridCapacity> capacities = CollectActiveMonitorCapacities(view_state);
        if (!capacities.empty()) {
            const auto sorted = ctx_.desktopModel->GetSortedItems(field, ascending);
            state_store_.ReassignSortedOrderAcrossMonitors(sorted, capacities);
        }
        ReconcileAndDistributeDesktopItems();
    }

    void OnRestoreDesktopLayoutCoordinates(
        const std::vector<shell_view::DesktopGridCoordDelta>& deltas,
        bool is_undo) {
        if (ctx_.desktopModel == nullptr) {
            return;
        }
        const DesktopViewState view_state = state_store_.GetViewState();
        const std::vector<MonitorGridCapacity> capacities = CollectActiveMonitorCapacities(view_state);
        const auto items = ctx_.desktopModel->GetItemsSnapshot();
        state_store_.ApplyLayoutCoordinateDeltas(deltas, is_undo, items, capacities);
        ReconcileAndDistributeDesktopItems();
    }

    void OnWallpaperTextureReady(HMONITOR ready_monitor) {
        auto it = monitor_windows_.find(ready_monitor);
        if (it != monitor_windows_.end() && it->second != nullptr) {
            it->second->OnWallpaperReady();
        } else {
            for (auto& [mon, win] : monitor_windows_) {
                (void)mon;
                if (win != nullptr) {
                    win->OnWallpaperReady();
                }
            }
        }
    }

    void RepaintAllMonitorWindows(bool full_surface) {
        for (auto& [mon, win] : monitor_windows_) {
            (void)mon;
            if (win != nullptr) {
                win->RequestRepaint(full_surface);
                win->RenderFrameIfNeeded(full_surface);
            }
        }
    }

    void OnDisplayTopologyChanged(const events::DisplayTopologyChangedEvent& ev) {
        if (!started_) {
            return;
        }

        std::vector<os::MonitorInfo> monitors;
        if (ctx_.workAreaMgr != nullptr && !ctx_.workAreaMgr->GetMonitors().empty()) {
            monitors = ctx_.workAreaMgr->GetMonitors();
        } else {
            monitors.reserve(ev.monitors.size());
            for (const auto& desc : ev.monitors) {
                os::MonitorInfo info{};
                info.handle = desc.monitor;
                info.device_name = desc.deviceId;
                info.monitor_rect = os::Win32Window::FromWin32Rect(desc.physicalRect);
                info.work_area_rect = os::Win32Window::FromWin32Rect(desc.workAreaRect);
                info.dpi = desc.dpi;
                info.is_primary = desc.isPrimary;
                info.is_portrait = desc.isPortrait;
                monitors.push_back(std::move(info));
            }
        }

        RebuildOrUpdateMonitorWindows(monitors);
        ReconcileAndDistributeDesktopItems();
    }

    void OnWorkAreaChanged(const events::WorkAreaChangedEvent& ev) {
        if (!started_) {
            return;
        }
        const RectI new_wa = os::Win32Window::FromWin32Rect(ev.newWorkArea);
        if (ev.monitor != nullptr) {
            auto it = monitor_windows_.find(ev.monitor);
            if (it != monitor_windows_.end() && it->second != nullptr) {
                it->second->UpdateWorkArea(new_wa);
            }
        } else if (ctx_.workAreaMgr != nullptr) {
            for (const auto& m : ctx_.workAreaMgr->GetMonitors()) {
                auto it = monitor_windows_.find(m.handle);
                if (it != monitor_windows_.end() && it->second != nullptr) {
                    it->second->UpdateWorkArea(m.work_area_rect);
                }
            }
        }
        ReconcileAndDistributeDesktopItems();
    }

    void OnMonitorOcclusionChanged(const events::MonitorOcclusionChangedEvent& ev) {
        if (ev.monitor == nullptr) {
            return;
        }
        auto it = monitor_windows_.find(ev.monitor);
        if (it != monitor_windows_.end() && it->second != nullptr) {
            it->second->SetOcclusionState(ev.state);
        }
    }

    void ScheduleCoalescedReconcile() {
        if (!started_ || reconcile_pending_) {
            return;
        }
        reconcile_pending_ = true;
        if (ctx_.eventBus == nullptr) {
            reconcile_pending_ = false;
            ReconcileAndDistributeDesktopItems();
            return;
        }
        auto alive = async_alive_;
        ctx_.eventBus->PostCallbackToMainThread([this, alive]() {
            if (!alive || !alive->load(std::memory_order_acquire) || !started_) {
                return;
            }
            if (!reconcile_pending_) {
                return;
            }
            reconcile_pending_ = false;
            ReconcileAndDistributeDesktopItems();
        });
    }

    void OnDesktopNamespaceChanged(const events::DesktopNamespaceChangedEvent& ev) {
        switch (ev.kind) {
            case events::DesktopChangeKind::ItemRenamed:
                // In-place coordinate key migration on rename
                // (including renames performed inside the File Manager's "Desktop" view!)
                (void)state_store_.MigrateItemKeyOnRename(
                    ev.isPublicDesktop,
                    ev.oldName,
                    ev.newName);
                break;

            case events::DesktopChangeKind::ItemRemoved:
                // Record short-lived tombstone so Office / code editor atomic
                // save (delete old + rename temp to original name) reclaims exact coordinates!
                state_store_.RecordRemovedItemTombstone(
                    ev.isPublicDesktop,
                    ev.oldName);
                break;

            case events::DesktopChangeKind::BatchDelta: {
                std::vector<std::pair<bool, std::wstring>> batch_removals;
                for (const auto& entry : ev.batch) {
                    if (entry.kind == events::DesktopChangeKind::ItemRenamed) {
                        (void)state_store_.MigrateItemKeyOnRename(
                            entry.isPublicDesktop,
                            entry.oldName,
                            entry.newName);
                    } else if (entry.kind == events::DesktopChangeKind::ItemRemoved) {
                        batch_removals.emplace_back(entry.isPublicDesktop, entry.oldName);
                    }
                }
                if (!batch_removals.empty()) {
                    state_store_.RecordRemovedItemTombstonesBatch(batch_removals);
                }
                break;
            }

            default:
                break;
        }

        if (started_) {
            ScheduleCoalescedReconcile();
        }
    }

    [[nodiscard]] static RectI QueryVirtualScreenBounds(
        const std::vector<os::MonitorInfo>& monitors) noexcept {
        const int32_t vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int32_t vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int32_t vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int32_t vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw > 0 && vh > 0) {
            return RectI::FromXYWH(vx, vy, vw, vh);
        }
        RectI bounds{};
        bool has_any = false;
        for (const auto& m : monitors) {
            if (!has_any) {
                bounds = m.monitor_rect;
                has_any = true;
            } else {
                bounds.left = (std::min)(bounds.left, m.monitor_rect.left);
                bounds.top = (std::min)(bounds.top, m.monitor_rect.top);
                bounds.right = (std::max)(bounds.right, m.monitor_rect.right);
                bounds.bottom = (std::max)(bounds.bottom, m.monitor_rect.bottom);
            }
        }
        return bounds;
    }

    [[nodiscard]] HWND ResolveFocusHostWindow() const noexcept {
        POINT pt{0, 0};
        if (::GetCursorPos(&pt)) {
            const HMONITOR cursor_mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            if (auto it = monitor_windows_.find(cursor_mon);
                it != monitor_windows_.end() && it->second != nullptr && it->second->IsValid()) {
                return it->second->GetHwnd();
            }
        }
        HWND fallback = nullptr;
        for (const auto& [mon, win] : monitor_windows_) {
            (void)mon;
            if (win == nullptr || !win->IsValid()) {
                continue;
            }
            if (win->IsPrimary()) {
                return win->GetHwnd();
            }
            if (fallback == nullptr) {
                fallback = win->GetHwnd();
            }
        }
        return fallback;
    }

    [[nodiscard]] LRESULT HandleUacDesktopBackgroundRequest(
        HWND shell_hwnd,
        size_t requested_bytes) noexcept {
        if (shell_hwnd == nullptr || !::IsWindow(shell_hwnd)) {
            return 0;
        }

        RECT shell_rc{};
        if (!::GetWindowRect(shell_hwnd, &shell_rc)) {
            return 0;
        }
        const int32_t w = shell_rc.right - shell_rc.left;
        const int32_t h = shell_rc.bottom - shell_rc.top;
        if (w <= 0 || h <= 0) {
            return 0;
        }

        const uint64_t expected_bytes =
            static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ull;
        if (requested_bytes == 0 || static_cast<uint64_t>(requested_bytes) != expected_bytes) {
            return 0;
        }

        HANDLE section = ::OpenFileMappingW(
            FILE_MAP_READ | FILE_MAP_WRITE,
            FALSE,
            L"Local\\Microsoft-Windows-DesktopBackground");
        if (section == nullptr) {
            return 0;
        }

        HDC mem_dc = ::CreateCompatibleDC(nullptr);
        if (mem_dc == nullptr) {
            ::CloseHandle(section);
            return 0;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = h; // Positive = bottom-up 32bpp BI_RGB, matching consent.exe
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP dib = ::CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, &bits, section, 0);
        bool any_blitted = false;
        if (dib != nullptr && bits != nullptr) {
            std::memset(bits, 0, static_cast<size_t>(expected_bytes));
            HGDIOBJ old_bmp = ::SelectObject(mem_dc, dib);
            if (old_bmp != nullptr && old_bmp != HGDI_ERROR) {
                const RectI canvas_rc{0, 0, w, h};
                for (const auto& [hmon, host_win] : monitor_windows_) {
                    if (host_win == nullptr) {
                        continue;
                    }
                    const RectI mon_rc = host_win->GetMonitorRect();
                    const RectI dst_rc{
                        mon_rc.left - shell_rc.left,
                        mon_rc.top - shell_rc.top,
                        mon_rc.right - shell_rc.left,
                        mon_rc.bottom - shell_rc.top};
                    const RectI clipped = dst_rc.Intersect(canvas_rc);
                    if (clipped.IsEmpty()) {
                        continue;
                    }
                    const PointI src_origin{
                        clipped.left - dst_rc.left,
                        clipped.top - dst_rc.top};
                    if (wallpaper_renderer_.BlitMonitorWallpaperToDc(
                            mem_dc, hmon, clipped, src_origin)) {
                        any_blitted = true;
                    }
                }
                ::GdiFlush();
                ::SelectObject(mem_dc, old_bmp);
            }
            ::DeleteObject(dib);
        }

        ::DeleteDC(mem_dc);
        ::CloseHandle(section);
        return any_blitted ? 1 : 0;
    }

    ShellHostContext ctx_{};
    bool initialized_{false};
    bool started_{false};
    bool reconcile_pending_{false};
    std::shared_ptr<std::atomic<bool>> async_alive_{std::make_shared<std::atomic<bool>>(true)};
    HWND registered_shell_hwnd_{nullptr};

    DesktopStateStore state_store_;
    WallpaperRenderer wallpaper_renderer_;
    shell_view::OleDragDropEngine drag_drop_engine_;
    std::unique_ptr<DesktopShellProxyWindow> shell_proxy_window_;
    std::unordered_map<HMONITOR, std::unique_ptr<DesktopHostWindow>> monitor_windows_;

    core::EventBus::ScopedSubscription topology_sub_;
    core::EventBus::ScopedSubscription work_area_sub_;
    core::EventBus::ScopedSubscription occlusion_sub_;
    core::EventBus::ScopedSubscription namespace_sub_;
    core::EventBus::ScopedSubscription recycle_bin_sub_;
    core::EventBus::ScopedSubscription view_options_sub_;
    core::EventBus::ScopedSubscription item_checkboxes_sub_;
    core::EventBus::ScopedSubscription tablet_posture_sub_;
    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;
    core::EventBus::ScopedSubscription assoc_changed_sub_;
    core::EventBus::ScopedSubscription icon_changed_sub_;
};

} // namespace desktop

std::unique_ptr<IShellModule> CreateDesktopModule() {
    return std::make_unique<desktop::DesktopModule>();
}

} // namespace liteshell::modules
