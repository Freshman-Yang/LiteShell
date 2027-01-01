#include "WorkspaceOverviewWindow.h"

#include "ThumbnailPeekFlyout.h"
#include "common/Constants.h"
#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/config/ConfigCenter.h"
#include "core/render/WallpaperThumbCache.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"
#include "os/window/WorkAreaManager.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/IconExtractionPipeline.h"
#include "ui/LayoutEngine.h"
#include "ui/controls/PopupMenuWindow.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>

namespace liteshell::modules::taskbar {

namespace {

constexpr wchar_t kWorkspaceOverviewClass[] = L"LiteShell_WorkspaceOverviewWnd";
constexpr uint64_t kDeactivateToggleDebounceMs = 220;

[[nodiscard]] bool PointInRectF(const RectF& rc, PointF pt) noexcept {
    return pt.x >= rc.left && pt.x <= rc.right && pt.y >= rc.top && pt.y <= rc.bottom;
}

} // namespace

WorkspaceOverviewWindow::WorkspaceOverviewWindow() = default;

WorkspaceOverviewWindow::~WorkspaceOverviewWindow() noexcept {
    Shutdown();
}

bool WorkspaceOverviewWindow::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker,
    WorkspaceManager* workspace_manager,
    ThumbnailPeekFlyout* thumbnail_peek_flyout) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    workspace_manager_ = workspace_manager;
    thumbnail_peek_flyout_ = thumbnail_peek_flyout;
    alive_token_ = std::make_shared<AsyncLifetime>();

    if (ctx_.eventBus) {
        dismiss_flyouts_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != events::FlyoutKind::TaskView && is_open_) {
                    Dismiss();
                }
            });
        wallpaper_thumb_sub_ = ctx_.eventBus->SubscribeScoped<events::DesktopWallpaperThumbUpdatedEvent>(
            [this](const events::DesktopWallpaperThumbUpdatedEvent&) {
                EnsureWallpaperThumbLoaded();
                if (is_open_) {
                    PaintFrame();
                }
            });
    }
    // Bind to the shared resident DesktopWallpaperThumbCache (warmed by ThemeManager at boot)
    // so Win+Tab opens immediately with zero blank tile pop-in and zero duplicate WIC decode.
    EnsureWallpaperThumbLoaded();
    return true;
}

void WorkspaceOverviewWindow::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
        alive_token_.reset();
    }
    wallpaper_thumb_sub_.Reset();
    dismiss_flyouts_sub_.Reset();
    Dismiss();
    rename_widget_host_.SetInvalidateCallback(nullptr);
    rename_widget_host_.SetFocusedWidget(nullptr);
    rename_widget_host_.SetRootWidget(nullptr);
    rename_widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);
    rename_edit_box_.reset();
    rename_root_widget_.reset();
    icon_cache_.Clear();
    shared_wallpaper_snap_.reset();
    wallpaper_thumb_bitmap_.Reset();
    wallpaper_thumb_pixels_.clear();
    wallpaper_thumb_pixels_.shrink_to_fit();
    wallpaper_bg_bitmap_.Reset();
    wallpaper_bg_pixels_.clear();
    wallpaper_bg_pixels_.shrink_to_fit();
    wallpaper_bg_w_ = 0;
    wallpaper_bg_h_ = 0;
    wallpaper_thumb_key_.clear();
    ws_thumb_compositor_.Shutdown(ctx_.renderEngine);
    surface_.Shutdown();
    Destroy();
    window_tracker_ = nullptr;
    workspace_manager_ = nullptr;
    thumbnail_peek_flyout_ = nullptr;
    ctx_ = {};
}

bool WorkspaceOverviewWindow::EnsureWindowAndSurface() {
    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kWorkspaceOverviewClass;
        params.window_name = L"LiteShell Task View";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        // Opaque DirectComposition surface: omit the Win32 GDI redirection bitmap so DWM never
        // composites an unpainted white/black GDI frame before the first DComp Present().
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP;
        params.bounds = RectI{0, 0, 800, 600};
        if (!Create(params)) {
            return false;
        }
    }
    if (!surface_.IsValid()) {
        const uint32_t dpi = (GetDpi() >= 96) ? GetDpi() : 96;
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 800, 600, dpi)) {
            return false;
        }
        ApplyThemeAndMaterial();
    }
    return true;
}

void WorkspaceOverviewWindow::ApplyThemeAndMaterial() {
    icon_cache_.ClearPersistentOnly();
    // Always keep the decoded wallpaper cache warm on theme/wallpaper changes even while hidden.
    EnsureWallpaperThumbLoaded();
    if (!IsValid()) {
        return;
    }
    // Use an opaque fullscreen surface with a pre-blurred cached wallpaper backdrop
    // (matching native Win11 Task View / macOS Mission Control) so DWM skips fullscreen
    // real-time blur composition and automatically culls occluded windows underneath.
    (void)ApplyBackdropMaterial(os::WindowBackdropMode::Opaque, ColorRgba{}, false);
    backdrop_active_ = false;
    if (is_open_) {
        PaintFrame();
    }
}

void WorkspaceOverviewWindow::OnDeviceLostRecovered() {
    icon_cache_.Clear();
    wallpaper_thumb_bitmap_.Reset();
    wallpaper_bg_bitmap_.Reset();
    ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, false);
    ws_thumb_compositor_.ClearAllCachedThumbnails();
    if (is_open_) {
        if (surface_.IsValid()) {
            (void)surface_.RecreateSurfaceResources();
        }
        ApplyThemeAndMaterial();
        SyncVisibleDwmThumbnails();
        PaintFrame();
    } else {
        surface_.SuspendSurfaceResources();
    }
}

void WorkspaceOverviewWindow::TrimResources() noexcept {
    icon_cache_.Clear();
    if (!is_open_) {
        // Release the fullscreen swapchain and GPU wallpaper bitmaps (0 idle VRAM).
        // CPU pixels stay warm in ThemeManager's shared DesktopWallpaperThumbCache and
        // re-upload in <0.3 ms on the next Win+Tab open.
        wallpaper_thumb_bitmap_.Reset();
        wallpaper_bg_bitmap_.Reset();
        UnregisterAllDwmThumbnails();
        ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, false);
        surface_.SuspendSurfaceResources();
    }
}

void WorkspaceOverviewWindow::CaptureWorkspaceDesktopThumbnail(
    uint32_t workspace_id,
    HMONITOR preferred_monitor) {
    if (workspace_id == 0 || ctx_.renderEngine == nullptr) {
        return;
    }
    const HMONITOR mon = ResolveTargetMonitor(preferred_monitor);
    const bool has_non_min = HasNonMinimizedWindowOnWorkspace(workspace_id, mon);
    ws_thumb_compositor_.CaptureWorkspaceDesktop(
        ctx_.renderEngine,
        workspace_id,
        mon,
        has_non_min);
}

void WorkspaceOverviewWindow::PruneWorkspaceThumbnails() noexcept {
    if (workspace_manager_ != nullptr) {
        ws_thumb_compositor_.PruneWorkspaceCache(workspace_manager_->GetWorkspaces());
    }
}

bool WorkspaceOverviewWindow::HasNonMinimizedWindowOnWorkspace(
    uint32_t workspace_id,
    HMONITOR monitor) const noexcept {
    if (window_tracker_ == nullptr || workspace_id == 0) {
        return false;
    }
    RECT work_rc{};
    bool has_work_rc = false;
    if (monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(monitor, &mi) != FALSE) {
            work_rc = mi.rcWork;
            if ((work_rc.right - work_rc.left) <= 32 || (work_rc.bottom - work_rc.top) <= 32) {
                work_rc = mi.rcMonitor;
            }
            has_work_rc = true;
        }
    }

    const HWND self_hwnd = IsValid() ? GetHwnd() : nullptr;
    const auto instances = window_tracker_->GetWindowsForWorkspace(workspace_id);
    for (const auto& inst : instances) {
        if (inst.hwnd == nullptr || inst.hwnd == self_hwnd || !::IsWindow(inst.hwnd)) {
            continue;
        }
        if (inst.is_minimized || ::IsIconic(inst.hwnd) != FALSE) {
            continue;
        }
        if (has_work_rc) {
            RECT win_rc{};
            if (FAILED(::DwmGetWindowAttribute(
                    inst.hwnd,
                    DWMWA_EXTENDED_FRAME_BOUNDS,
                    &win_rc,
                    sizeof(win_rc))) ||
                (win_rc.right - win_rc.left) <= 0 || (win_rc.bottom - win_rc.top) <= 0) {
                if (::GetWindowRect(inst.hwnd, &win_rc) == FALSE) {
                    continue;
                }
            }
            RECT inter{};
            if (::IntersectRect(&inter, &win_rc, &work_rc) == FALSE) {
                continue;
            }
        }
        return true;
    }
    return false;
}

std::vector<HWND> WorkspaceOverviewWindow::CollectActiveWorkspaceWindowsBottomToTop(
    HMONITOR monitor) const {
    std::vector<HWND> result;
    if (window_tracker_ == nullptr || workspace_manager_ == nullptr) {
        return result;
    }
    RECT work_rc{};
    bool has_work_rc = false;
    if (monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(monitor, &mi) != FALSE) {
            work_rc = mi.rcWork;
            if ((work_rc.right - work_rc.left) <= 32 || (work_rc.bottom - work_rc.top) <= 32) {
                work_rc = mi.rcMonitor;
            }
            has_work_rc = true;
        }
    }

    const HWND self_hwnd = IsValid() ? GetHwnd() : nullptr;
    const uint32_t active_ws = workspace_manager_->GetActiveWorkspaceId();
    const auto instances = window_tracker_->GetWindowsForWorkspace(active_ws);
    std::unordered_set<HWND> eligible;
    eligible.reserve(instances.size());

    for (const auto& inst : instances) {
        if (inst.hwnd == nullptr || inst.hwnd == self_hwnd || !::IsWindow(inst.hwnd)) {
            continue;
        }
        if (inst.is_minimized || ::IsIconic(inst.hwnd) != FALSE ||
            ::IsWindowVisible(inst.hwnd) == FALSE || os::ShellHooks::IsWindowCloaked(inst.hwnd)) {
            continue;
        }
        if (has_work_rc) {
            RECT frame_rc{};
            if (FAILED(::DwmGetWindowAttribute(
                    inst.hwnd,
                    DWMWA_EXTENDED_FRAME_BOUNDS,
                    &frame_rc,
                    sizeof(frame_rc))) ||
                (frame_rc.right - frame_rc.left) <= 0 || (frame_rc.bottom - frame_rc.top) <= 0) {
                if (::GetWindowRect(inst.hwnd, &frame_rc) == FALSE) {
                    continue;
                }
            }
            RECT inter{};
            if (::IntersectRect(&inter, &frame_rc, &work_rc) == FALSE) {
                continue;
            }
        }
        eligible.insert(inst.hwnd);
    }

    if (eligible.empty()) {
        return result;
    }

    struct EnumCtx {
        const std::unordered_set<HWND>* eligible = nullptr;
        std::vector<HWND> top_to_bottom;
    } ectx{&eligible, {}};
    ectx.top_to_bottom.reserve(eligible.size());

    ::EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            if (c->eligible->find(hwnd) != c->eligible->end()) {
                c->top_to_bottom.push_back(hwnd);
                if (c->top_to_bottom.size() >= c->eligible->size()) {
                    return FALSE;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ectx));

    // Reverse top-to-bottom Z-order into bottom-to-top painter order.
    result.assign(ectx.top_to_bottom.rbegin(), ectx.top_to_bottom.rend());
    return result;
}

void WorkspaceOverviewWindow::SyncActiveWorkspaceLiveTile() {
    if (!is_open_ || !IsValid() || workspace_manager_ == nullptr || !surface_.IsValid()) {
        ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, true);
        return;
    }

    const WorkspaceTile* active_tile = nullptr;
    for (const auto& tile : ws_tiles_) {
        if (!tile.is_new_button && tile.is_active) {
            active_tile = &tile;
            break;
        }
    }
    if (active_tile == nullptr) {
        ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, true);
        return;
    }

    const uint32_t active_ws_id = workspace_manager_->GetActiveWorkspaceId();
    if (is_dragging_card_) {
        ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, true);
        return;
    }

    auto ordered = CollectActiveWorkspaceWindowsBottomToTop(target_monitor_);
    if (ordered.empty()) {
        ws_thumb_compositor_.ClearWorkspaceCache(active_ws_id, target_monitor_);
        ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, true);
        return;
    }

    const uint32_t surface_dpi = (surface_.GetDpi() >= 96) ? surface_.GetDpi() : 96u;
    WorkspaceThumbnailCompositor::ActiveTileSyncParams params{};
    params.dest_hwnd = GetHwnd();
    params.render_engine = ctx_.renderEngine;
    params.surface = &surface_;
    params.target_monitor = target_monitor_;
    params.dpi = surface_dpi;
    params.scale = static_cast<float>(surface_dpi) / 96.0f;
    params.tile_rect_dip = active_tile->tile_rect_dip;
    params.corner_radius_dip = 8.0f;
    params.has_viewport_clip = ws_strip_overflow_;
    params.viewport_clip_dip = ws_strip_viewport_dip_;
    params.ordered_windows_bottom_to_top = std::move(ordered);
    params.allow_live = true;

    (void)ws_thumb_compositor_.SyncActiveTileLive(params);
}

void WorkspaceOverviewWindow::PaintActiveWorkspaceTileOverlay(
    size_t tile_index,
    bool can_close_ws,
    bool is_dark) {
    if (!ws_thumb_compositor_.IsLiveActive() || tile_index >= ws_tiles_.size() ||
        !ctx_.brushFontCache || !ctx_.renderEngine) {
        ws_thumb_compositor_.FlushPendingCommit(ctx_.renderEngine);
        return;
    }
    const WorkspaceTile& tile = ws_tiles_[tile_index];
    const bool is_hovered = hovered_ws_tile_index_.has_value() && (*hovered_ws_tile_index_ == tile_index);
    const bool close_hot = can_close_ws && is_hovered && hovered_ws_tile_close_;
    const uint32_t dpi = (surface_.GetDpi() >= 96) ? surface_.GetDpi() : 96u;

    // Pre-fetch theme colors outside AcquireDeviceLock (pure color values, zero GPU lock).
    const ColorRgba accent_col = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::Accent);
    const ColorRgba danger_col = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::Danger);

    auto hash_combine = [](uint64_t& h, uint64_t v) noexcept {
        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    };
    uint64_t state_hash = 0x575354494C454F56ULL;
    hash_combine(state_hash, static_cast<uint64_t>(std::lround(tile.tile_rect_dip.left * 10.0f)));
    hash_combine(state_hash, static_cast<uint64_t>(std::lround(tile.tile_rect_dip.top * 10.0f)));
    hash_combine(state_hash, static_cast<uint64_t>(std::lround(tile.tile_rect_dip.Width() * 10.0f)));
    hash_combine(state_hash, static_cast<uint64_t>(std::lround(tile.tile_rect_dip.Height() * 10.0f)));
    hash_combine(state_hash, (is_hovered ? 1ULL : 0ULL) |
                             (tile.is_active ? 4ULL : 0ULL) |
                             (tile.is_previewed ? 8ULL : 0ULL) |
                             (can_close_ws ? 16ULL : 0ULL) |
                             (close_hot ? 32ULL : 0ULL) |
                             (is_dark ? 64ULL : 0ULL));
    hash_combine(state_hash, static_cast<uint64_t>(dpi));
    hash_combine(state_hash,
        (static_cast<uint64_t>(std::lround(accent_col.r * 255.0f)) << 24) |
        (static_cast<uint64_t>(std::lround(accent_col.g * 255.0f)) << 16) |
        (static_cast<uint64_t>(std::lround(accent_col.b * 255.0f)) << 8) |
        static_cast<uint64_t>(std::lround(accent_col.a * 255.0f)));

    // Pre-create DWrite text layout outside the DComp surface BeginDraw lock.
    Microsoft::WRL::ComPtr<IDWriteTextLayout> close_icon_layout;
    if (can_close_ws && is_hovered && !tile.close_btn_rect_dip.IsEmpty()) {
        if (IDWriteTextFormat* icon_fmt = ctx_.brushFontCache->GetOrCreateIconFormat(9.5f)) {
            const wchar_t cancel_glyph[2] = {
                static_cast<wchar_t>(core::FluentIconGlyph::Cancel),
                L'\0'};
            close_icon_layout = ctx_.brushFontCache->GetOrCreateTextLayout(
                std::wstring_view(cancel_glyph, 1),
                icon_fmt,
                tile.close_btn_rect_dip.Width(),
                tile.close_btn_rect_dip.Height(),
                false);
        }
    }

    const D2D1_RECT_F tile_d2d = D2D1::RectF(
        tile.tile_rect_dip.left,
        tile.tile_rect_dip.top,
        tile.tile_rect_dip.right,
        tile.tile_rect_dip.bottom);
    const D2D1_ROUNDED_RECT tile_rr = D2D1::RoundedRect(tile_d2d, 8.0f, 8.0f);

    ws_thumb_compositor_.PaintActiveTileOverlay(
        ctx_.renderEngine,
        dpi,
        tile.tile_rect_dip,
        state_hash,
        [&](ID2D1DeviceContext* dc) {
            auto make_brush = [&](const ColorRgba& c) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> br;
                (void)dc->CreateSolidColorBrush(D2D1::ColorF(c.r, c.g, c.b, c.a), &br);
                return br;
            };

            if (is_hovered) {
                if (auto hover_br = make_brush(ColorRgba{1.0f, 1.0f, 1.0f, 0.10f})) {
                    dc->FillRoundedRectangle(tile_rr, hover_br.Get());
                }
            }

            if (tile.is_active || tile.is_previewed) {
                const D2D1_ROUNDED_RECT ring_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        tile_d2d.left - 1.0f,
                        tile_d2d.top - 1.0f,
                        tile_d2d.right + 1.0f,
                        tile_d2d.bottom + 1.0f),
                    9.0f,
                    9.0f);
                if (auto acc_br = make_brush(accent_col)) {
                    dc->DrawRoundedRectangle(
                        ring_rr,
                        acc_br.Get(),
                        tile.is_active ? 2.25f : 1.5f);
                }
            }

            if (can_close_ws && is_hovered) {
                const D2D1_ROUNDED_RECT close_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        tile.close_btn_rect_dip.left,
                        tile.close_btn_rect_dip.top,
                        tile.close_btn_rect_dip.right,
                        tile.close_btn_rect_dip.bottom),
                    5.0f,
                    5.0f);
                if (auto fill_br = make_brush(close_hot ? danger_col : ColorRgba{0.10f, 0.11f, 0.13f, 0.78f})) {
                    dc->FillRoundedRectangle(close_rr, fill_br.Get());
                }
                if (close_icon_layout) {
                    if (auto white_br = make_brush(ColorRgba{1.0f, 1.0f, 1.0f, 1.0f})) {
                        dc->DrawTextLayout(
                            D2D1::Point2F(tile.close_btn_rect_dip.left, tile.close_btn_rect_dip.top),
                            close_icon_layout.Get(),
                            white_br.Get(),
                            D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
            }
        });
}

void WorkspaceOverviewWindow::SwitchToWorkspaceFromOverview(uint32_t target_ws_id) {
    struct ScopedSuppress {
        bool& flag;
        explicit ScopedSuppress(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedSuppress() noexcept { flag = false; }
    } suppress_guard(suppress_leave_capture_);

    Dismiss();
    if (workspace_manager_ != nullptr &&
        target_ws_id != workspace_manager_->GetActiveWorkspaceId()) {
        (void)workspace_manager_->SwitchToWorkspace(target_ws_id, false);
    }
}

HMONITOR WorkspaceOverviewWindow::ResolveTargetMonitor(HMONITOR preferred) const noexcept {
    if (preferred != nullptr) {
        return preferred;
    }
    POINT cursor{};
    if (::GetCursorPos(&cursor) != FALSE) {
        if (HMONITOR mon = ::MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST)) {
            return mon;
        }
    }
    if (HWND fg = ::GetForegroundWindow(); fg != nullptr) {
        if (HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST)) {
            return mon;
        }
    }
    return ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

RectI WorkspaceOverviewWindow::ResolveOverviewBoundsPx(
    HMONITOR monitor,
    uint32_t& out_dpi) const noexcept {
    out_dpi = os::Win32Window::GetDpiForMonitorSafe(monitor);
    RectI mon_rect{};
    RectI work_rect{};
    int32_t expanded_taskbar_top = 0;
    bool has_taskbar_on_monitor = true;

    bool show_on_secondary = true;
    float cfg_full_h_dip = os::WorkAreaManager::kDefaultFullTaskbarHeightDip;
    if (ctx_.configCenter != nullptr) {
        const auto app_cfg = ctx_.configCenter->GetConfig();
        show_on_secondary = app_cfg.taskbar.show_on_secondary_monitors;
        cfg_full_h_dip = static_cast<float>((std::max)(36, app_cfg.taskbar.height_dip));
    }

    if (ctx_.workAreaMgr != nullptr && monitor != nullptr) {
        if (const os::MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(monitor)) {
            mon_rect = mon->monitor_rect;
            work_rect = mon->work_area_rect;
            out_dpi = mon->dpi;
            has_taskbar_on_monitor = mon->is_primary || show_on_secondary;
            expanded_taskbar_top = mon->taskbar_full_rect.IsEmpty()
                ? (mon_rect.bottom - DipToPhysical(cfg_full_h_dip, out_dpi))
                : mon->taskbar_full_rect.top;
        }
    }

    if (mon_rect.IsEmpty() && monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(monitor, &mi) != FALSE) {
            mon_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
            work_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
            has_taskbar_on_monitor =
                ((mi.dwFlags & MONITORINFOF_PRIMARY) != 0) || show_on_secondary;
            expanded_taskbar_top =
                mon_rect.bottom - DipToPhysical(cfg_full_h_dip, out_dpi);
        }
    }

    if (work_rect.IsEmpty()) {
        const int32_t cx = (std::max)(320, ::GetSystemMetrics(SM_CXSCREEN));
        const int32_t cy = (std::max)(240, ::GetSystemMetrics(SM_CYSCREEN));
        mon_rect = RectI{0, 0, cx, cy};
        work_rect = mon_rect;
        expanded_taskbar_top = cy - DipToPhysical(cfg_full_h_dip, out_dpi);
    }

    // Align strictly above the expanded full-height taskbar (Win11 native Task View contract):
    // TaskView pins the taskbar open at full height across AlwaysVisible/HalfHidden/AutoHide,
    // so clamping the bottom edge to taskbar_full_rect.top guarantees zero overlap or truncation.
    if (has_taskbar_on_monitor && expanded_taskbar_top > work_rect.top + 240) {
        work_rect.bottom = (std::min)(work_rect.bottom, expanded_taskbar_top);
    }
    return work_rect;
}

void WorkspaceOverviewWindow::Toggle(HMONITOR anchor_monitor, bool from_keyboard) {
    if (is_open_) {
        Dismiss();
        last_deactivate_tick_ms_ = 0;
        return;
    }

    const HMONITOR resolved_mon = ResolveTargetMonitor(anchor_monitor);
    const uint64_t now_ms = ::GetTickCount64();
    if (!from_keyboard && last_deactivate_tick_ms_ != 0 &&
        now_ms >= last_deactivate_tick_ms_ &&
        (now_ms - last_deactivate_tick_ms_) < kDeactivateToggleDebounceMs &&
        last_deactivate_monitor_ == resolved_mon) {
        const bool deactivated_on_taskbar =
            os::Win32Window::IsCursorOnTaskbarWindow(last_deactivate_cursor_pt_);
        last_deactivate_tick_ms_ = 0;
        if (deactivated_on_taskbar) {
            return;
        }
    }

    last_deactivate_tick_ms_ = 0;
    Show(resolved_mon);
}

void WorkspaceOverviewWindow::Show(HMONITOR anchor_monitor) {
    if (window_tracker_ == nullptr || workspace_manager_ == nullptr || is_showing_) {
        return;
    }
    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::TaskView});
    }
    if (!EnsureWindowAndSurface()) {
        return;
    }

    struct ScopedShowingGuard {
        bool& flag;
        explicit ScopedShowingGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedShowingGuard() noexcept { flag = false; }
    } showing_guard(is_showing_);

    target_monitor_ = ResolveTargetMonitor(anchor_monitor);
    if (!is_open_) {
        // Capture a clean 352x198 GPU thumbnail of the active workspace BEFORE showing the
        // fullscreen Win+Tab overlay (reused if the user switches away from inside Win+Tab).
        CaptureWorkspaceDesktopThumbnail(workspace_manager_->GetActiveWorkspaceId(), target_monitor_);
    }
    uint32_t dpi = 96;
    target_bounds_px_ = ResolveOverviewBoundsPx(target_monitor_, dpi);

    const uint32_t w_px = static_cast<uint32_t>((std::max)(320, target_bounds_px_.Width()));
    const uint32_t h_px = static_cast<uint32_t>((std::max)(240, target_bounds_px_.Height()));

    ::SetWindowPos(
        GetHwnd(),
        HWND_TOPMOST,
        target_bounds_px_.left,
        target_bounds_px_.top,
        static_cast<int>(w_px),
        static_cast<int>(h_px),
        SWP_NOACTIVATE);

    if (!surface_.IsValid()) {
        (void)surface_.Initialize(ctx_.renderEngine, GetHwnd(), w_px, h_px, dpi);
    } else {
        (void)surface_.Resize(w_px, h_px, dpi);
    }
    if (rename_root_widget_) {
        rename_widget_host_.SetDpi(surface_.GetDpi());
        const SizeF sz = surface_.GetSizeDip();
        rename_root_widget_->SetBounds(RectF::FromXYWH(0.0f, 0.0f, sz.width, sz.height));
    }

    preview_workspace_id_ = workspace_manager_->GetActiveWorkspaceId();
    top_visible_row_ = 0;
    grid_wheel_accum_ = 0;
    grid_scrollbar_.Reset();
    grid_scrollbar_drag_offset_dip_ = 0.0f;
    ws_strip_scrollbar_.Reset();
    hovered_card_index_.reset();
    hovered_card_close_ = false;
    hovered_ws_tile_index_.reset();
    hovered_ws_tile_close_ = false;
    hovered_ws_tile_label_ = false;
    hovered_ws_scroll_left_ = false;
    hovered_ws_scroll_right_ = false;
    ws_strip_scroll_x_dip_ = 0.0f;
    ws_strip_max_scroll_x_dip_ = 0.0f;
    drag_strip_scroll_dir_ = 0;
    pending_hover_preview_ws_id_ = 0;
    lbutton_down_on_card_ = false;
    is_dragging_card_ = false;
    dragging_hwnd_ = nullptr;
    drag_drop_tile_index_.reset();
    card_menu_open_ = false;
    last_deactivate_tick_ms_ = 0;
    EndRenameWorkspaceTile(false, false);

    is_open_ = true;
    EnsureWallpaperThumbLoaded();
    RebuildDataAndLayout();
    EnsureWorkspaceTileVisible(preview_workspace_id_);

    // Warm Tier-2 window snapshots asynchronously in the background while active-workspace
    // windows are still visible behind Win+Tab so switching to another desktop never drops
    // those cards to icon-only fallback.
    if (thumbnail_peek_flyout_ != nullptr) {
        for (const auto& card : cards_) {
            const HWND h = card.instance.hwnd;
            if (h != nullptr && !card.instance.is_minimized &&
                ::IsWindow(h) && ::IsWindowVisible(h) && !::IsIconic(h) &&
                core::SwapChainSurface::FindByHwnd(h) == nullptr &&
                thumbnail_peek_flyout_->IsSnapshotMissingOrStale(h, 5000ULL)) {
                thumbnail_peek_flyout_->CapturePreMinimizeSnapshot(h, /*force_refresh=*/false);
            }
        }
    }

    // Register DWM live thumbnails and commit the first complete DComp frame BEFORE revealing
    // the window so DWM displays the blurred wallpaper + desktop strip on Frame 0 with zero flash.
    SyncVisibleDwmThumbnails();
    PaintFrame();

    // Show without local pre-activation first so ForceActivateWindow's AttachThreadInput
    // against multi-threaded foreground apps (e.g. Win11 Notepad RichEditD2DPT) does not
    // queue a stale WM_ACTIVATE(WA_INACTIVE) after Show() completes.
    ::ShowWindow(GetHwnd(), SW_SHOWNOACTIVATE);
    ::SetWindowPos(
        GetHwnd(),
        HWND_TOPMOST,
        target_bounds_px_.left,
        target_bounds_px_.top,
        static_cast<int>(w_px),
        static_cast<int>(h_px),
        SWP_SHOWWINDOW | SWP_NOACTIVATE);
    ForceActivateWindow();

    if (!is_open_ || !IsVisible()) {
        return;
    }

    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
            events::FlyoutKind::TaskView,
            true,
            target_monitor_,
            ::GetTickCount64()});
    }
}

void WorkspaceOverviewWindow::Dismiss() noexcept {
    if (!is_open_) {
        return;
    }
    EndRenameWorkspaceTile(false, false);
    rename_widget_host_.SuspendAnimationTimer();
    rename_widget_host_.StopCaretBlinkTimer();
    rename_widget_host_.ResetPointerState(false);
    StopDragEdgeScrollTimer();
    is_open_ = false;
    card_menu_open_ = false;
    lbutton_down_on_card_ = false;
    is_dragging_card_ = false;
    dragging_hwnd_ = nullptr;
    drag_drop_tile_index_.reset();
    hovered_ws_scroll_left_ = false;
    hovered_ws_scroll_right_ = false;
    grid_scrollbar_.Reset();
    grid_scrollbar_drag_offset_dip_ = 0.0f;
    ws_strip_scrollbar_.Reset();
    pending_hover_preview_ws_id_ = 0;

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
        if (::GetCapture() == GetHwnd()) {
            ::ReleaseCapture();
        }
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
    }

    UnregisterAllDwmThumbnails();
    ws_thumb_compositor_.ReleaseLiveVisuals(ctx_.renderEngine, true);
    cards_.clear();
    rows_.clear();
    top_visible_row_ = 0;
    visible_rows_ = 1;
    max_top_row_ = 0;
    grid_wheel_accum_ = 0;
    ws_tiles_.clear();
    icon_cache_.ClearTransient();

    if (IsValid()) {
        ::ShowWindow(GetHwnd(), SW_HIDE);
    }
    surface_.SuspendSurfaceResources();

    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
            events::FlyoutKind::TaskView,
            false,
            target_monitor_,
            ::GetTickCount64()});
    }
}

void WorkspaceOverviewWindow::OnTrackedWindowsChanged() {
    if (!is_open_) {
        return;
    }
    RebuildDataAndLayout();
    SyncVisibleDwmThumbnails();
    PaintFrame();
}

void WorkspaceOverviewWindow::OnWorkspaceStateChanged() {
    if (!is_open_ || workspace_manager_ == nullptr) {
        return;
    }
    if (workspace_manager_->FindWorkspace(preview_workspace_id_) == nullptr) {
        preview_workspace_id_ = workspace_manager_->GetActiveWorkspaceId();
    }
    RebuildDataAndLayout();
    EnsureWorkspaceTileVisible(preview_workspace_id_);
    SyncVisibleDwmThumbnails();
    PaintFrame();
}

void WorkspaceOverviewWindow::OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title) {
    if (!is_open_ || hwnd == nullptr) {
        return;
    }
    bool changed = false;
    for (auto& card : cards_) {
        if (card.instance.hwnd == hwnd) {
            if (card.instance.title != new_title) {
                card.instance.title = std::wstring(new_title);
                changed = true;
            }
            break;
        }
    }
    if (changed) {
        PaintFrame();
    }
}

void WorkspaceOverviewWindow::OnMonitorTopologyChanged() {
    if (!is_open_) {
        return;
    }
    // Dismiss cleanly when monitors connect/disconnect or work areas change so we never stay
    // parked at stale coordinates on a removed display.
    Dismiss();
}

void WorkspaceOverviewWindow::SetPreviewWorkspace(uint32_t workspace_id) {
    if (workspace_manager_ == nullptr || workspace_manager_->FindWorkspace(workspace_id) == nullptr) {
        return;
    }
    if (preview_workspace_id_ == workspace_id) {
        return;
    }
    preview_workspace_id_ = workspace_id;
    top_visible_row_ = 0;
    grid_wheel_accum_ = 0;
    grid_scrollbar_.Reset();
    grid_scrollbar_drag_offset_dip_ = 0.0f;
    selected_card_index_.reset();
    hovered_card_index_.reset();
    RebuildDataAndLayout();
    EnsureWorkspaceTileVisible(workspace_id);
    SyncVisibleDwmThumbnails();
    PaintFrame();
}

void WorkspaceOverviewWindow::UnregisterAllDwmThumbnails() noexcept {
    for (auto& card : cards_) {
        if (card.dwm_thumbnail != nullptr) {
            (void)::DwmUnregisterThumbnail(card.dwm_thumbnail);
            card.dwm_thumbnail = nullptr;
        }
        card.dwm_thumb_valid = false;
    }
}

void WorkspaceOverviewWindow::RebuildDataAndLayout() {
    if (!is_open_ || window_tracker_ == nullptr || workspace_manager_ == nullptr) {
        return;
    }
    ++layout_generation_;

    UnregisterAllDwmThumbnails();
    cards_.clear();

    if (workspace_manager_->FindWorkspace(preview_workspace_id_) == nullptr) {
        preview_workspace_id_ = workspace_manager_->GetActiveWorkspaceId();
    }

    const auto instances = window_tracker_->GetWindowsForWorkspace(preview_workspace_id_);
    cards_.reserve(instances.size());
    for (const auto& inst : instances) {
        if (inst.hwnd == nullptr || !::IsWindow(inst.hwnd)) {
            continue;
        }
        WindowCard card{};
        card.instance = inst;
        const RectI norm_rc = QueryWindowNormalRectNonBlocking(inst.hwnd, target_monitor_);
        if (norm_rc.Width() > 40 && norm_rc.Height() > 40) {
            const float ratio = static_cast<float>(norm_rc.Width()) /
                                static_cast<float>(norm_rc.Height());
            card.aspect_ratio = std::clamp(ratio, 0.75f, 2.35f);
        } else {
            card.aspect_ratio = 1.6f;
        }
        cards_.push_back(std::move(card));
    }

    if (cards_.empty()) {
        selected_card_index_.reset();
    } else if (!selected_card_index_.has_value()) {
        selected_card_index_ = 0;
    } else if (*selected_card_index_ >= cards_.size()) {
        selected_card_index_ = cards_.size() - 1;
    }

    // Clear transient indices so background window/workspace changes never leave stale hit targets.
    hovered_card_index_.reset();
    hovered_card_close_ = false;
    hovered_ws_tile_index_.reset();
    hovered_ws_tile_close_ = false;
    hovered_ws_tile_label_ = false;
    hovered_ws_scroll_left_ = false;
    hovered_ws_scroll_right_ = false;
    drag_drop_tile_index_.reset();

    if (IsRenamingWorkspace() &&
        workspace_manager_->FindWorkspace(rename_workspace_id_) == nullptr) {
        EndRenameWorkspaceTile(false, false);
    }

    ComputeWindowGridLayout();
    ComputeWorkspaceStripLayout();

    const bool had_sb_drag = grid_scrollbar_.dragging || ws_strip_scrollbar_.dragging;
    if (!HasGridScrollbar()) {
        grid_scrollbar_.Reset();
        grid_scrollbar_drag_offset_dip_ = 0.0f;
    } else if (grid_scrollbar_.dragging) {
        const float max_scroll = static_cast<float>(max_top_row_) * GetGridRowStrideDip();
        grid_scrollbar_drag_offset_dip_ = std::clamp(grid_scrollbar_drag_offset_dip_, 0.0f, max_scroll);
    }
    if (!HasWorkspaceStripScrollbar()) {
        ws_strip_scrollbar_.Reset();
    }
    if (had_sb_drag && !grid_scrollbar_.dragging && !ws_strip_scrollbar_.dragging &&
        !lbutton_down_on_card_ && rename_widget_host_.GetCapturedWidget() == nullptr &&
        IsValid() && ::GetCapture() == GetHwnd()) {
        ::ReleaseCapture();
    }

    // Reposition active rename edit box if the desktop strip shifted around it.
    if (IsRenamingWorkspace()) {
        SyncRenameEditBoxGeometry();
    }
}

bool WorkspaceOverviewWindow::IsCardInVisibleViewport(size_t card_index) const noexcept {
    if (card_index >= cards_.size() || rows_.empty()) {
        return false;
    }
    const size_t row = cards_[card_index].row_index;
    return row >= top_visible_row_ && row < (top_visible_row_ + visible_rows_);
}

std::pair<size_t, size_t> WorkspaceOverviewWindow::GetVisibleCardIndexRange() const noexcept {
    if (cards_.empty() || rows_.empty() || top_visible_row_ >= rows_.size()) {
        return {0, 0};
    }
    const size_t first_row = top_visible_row_;
    const size_t last_row = (std::min)(rows_.size(), top_visible_row_ + visible_rows_) - 1;
    const size_t start_idx = rows_[first_row].start_index;
    const size_t end_idx = (std::min)(
        cards_.size(),
        rows_[last_row].start_index + rows_[last_row].count);
    return {start_idx, end_idx};
}

bool WorkspaceOverviewWindow::EnsureSelectedCardVisible() noexcept {
    if (max_top_row_ == 0 || cards_.empty() || !selected_card_index_.has_value() ||
        *selected_card_index_ >= cards_.size()) {
        return false;
    }
    const size_t sel_row = cards_[*selected_card_index_].row_index;
    size_t next_top = top_visible_row_;
    if (sel_row < next_top) {
        next_top = sel_row;
    } else if (sel_row >= next_top + visible_rows_) {
        next_top = sel_row + 1 - visible_rows_;
    }
    next_top = (std::min)(next_top, max_top_row_);
    if (next_top != top_visible_row_) {
        top_visible_row_ = next_top;
        return true;
    }
    return false;
}

void WorkspaceOverviewWindow::RecalculateWindowCardRects() noexcept {
    if (cards_.empty() || rows_.empty()) {
        return;
    }
    const float scrollbar_reserve = (max_top_row_ > 0) ? kGridScrollbarGutterDip : 0.0f;
    const float avail_w = (std::max)(120.0f, grid_viewport_dip_.Width() - scrollbar_reserve);
    const size_t shown_rows = (max_top_row_ > 0) ? visible_rows_ : rows_.size();
    const float shown_h =
        static_cast<float>(shown_rows) * card_height_dip_ +
        static_cast<float>((shown_rows > 1) ? (shown_rows - 1) : 0) * kCardGapDip;
    const float center_weight = (max_top_row_ > 0) ? 0.5f : 0.42f;
    const float page_top =
        grid_viewport_dip_.top +
        std::floor((std::max)(0.0f, grid_viewport_dip_.Height() - shown_h) * center_weight);
    const float base_y =
        page_top - static_cast<float>(top_visible_row_) * (card_height_dip_ + kCardGapDip);

    for (size_t r = 0; r < rows_.size(); ++r) {
        const auto& row = rows_[r];
        const float row_y = base_y + static_cast<float>(r) * (card_height_dip_ + kCardGapDip);
        float cur_x = grid_viewport_dip_.left + std::floor((std::max)(0.0f, avail_w - row.total_width_dip) * 0.5f);
        for (size_t k = 0; k < row.count; ++k) {
            auto& card = cards_[row.start_index + k];
            card.card_rect_dip = RectF::FromXYWH(cur_x, row_y, card.width_dip, card_height_dip_);
            card.close_btn_rect_dip = RectF::FromXYWH(
                card.card_rect_dip.right - kCloseBtnSizeDip - 6.0f,
                card.card_rect_dip.top + (card_header_height_dip_ - kCloseBtnSizeDip) * 0.5f,
                kCloseBtnSizeDip,
                kCloseBtnSizeDip);
            card.preview_box_rect_dip = RectF{
                card.card_rect_dip.left + kCardPreviewPadDip,
                card.card_rect_dip.top + card_header_height_dip_,
                card.card_rect_dip.right - kCardPreviewPadDip,
                card.card_rect_dip.bottom - kCardPreviewPadDip,
            };
            cur_x += card.width_dip + kCardGapDip;
        }
    }
}

void WorkspaceOverviewWindow::ComputeWindowGridLayout() {
    rows_.clear();
    const SizeF size_dip = surface_.GetSizeDip();
    const float w = (std::max)(320.0f, size_dip.width);
    const float h = (std::max)(240.0f, size_dip.height);

    bottom_strip_rect_dip_ = RectF{0.0f, (std::max)(80.0f, h - kBottomStripHeightDip), w, h};
    grid_viewport_dip_ = RectF{
        kOuterPadDip,
        kTopPadDip,
        (std::max)(kOuterPadDip + 120.0f, w - kOuterPadDip),
        (std::max)(kTopPadDip + 80.0f, bottom_strip_rect_dip_.top - 16.0f),
    };

    if (cards_.empty()) {
        card_preview_height_dip_ = kNormalPreviewHeightDip;
        card_header_height_dip_ = kNormalHeaderHeightDip;
        card_header_icon_dip_ = kNormalHeaderIconDip;
        card_height_dip_ = card_header_height_dip_ + card_preview_height_dip_ + kCardPreviewPadDip;
        visible_rows_ = 1;
        top_visible_row_ = 0;
        max_top_row_ = 0;
        return;
    }

    struct TierSpec {
        float preview_h;
        float header_h;
        float icon_dip;
        float min_card_w;
        float max_card_w;
    };

    constexpr std::array<TierSpec, 3> kTiers = {{
        {kNormalPreviewHeightDip, kNormalHeaderHeightDip, kNormalHeaderIconDip, kNormalMinCardWidthDip, kNormalMaxCardWidthDip},
        {kCompactPreviewHeightDip, kCompactHeaderHeightDip, kCompactHeaderIconDip, kCompactMinCardWidthDip, kCompactMaxCardWidthDip},
        {kDensePreviewHeightDip, kDenseHeaderHeightDip, kDenseHeaderIconDip, kDenseMinCardWidthDip, kDenseMaxCardWidthDip},
    }};

    const float vp_h = grid_viewport_dip_.Height();
    auto pack_rows = [&](const TierSpec& tier,
                         float max_row_w,
                         std::vector<RowSpan>& out_rows,
                         std::vector<float>& out_widths) -> size_t {
        out_rows.clear();
        out_widths.resize(cards_.size());

        const float clamped_max_w = (std::max)(120.0f, (std::min)(tier.max_card_w, max_row_w));
        const float clamped_min_w = (std::min)(tier.min_card_w, clamped_max_w);

        RowSpan current{};
        current.start_index = 0;
        current.count = 0;
        current.total_width_dip = 0.0f;

        for (size_t i = 0; i < cards_.size(); ++i) {
            const float ideal_w =
                std::round(tier.preview_h * cards_[i].aspect_ratio) + kCardPreviewPadDip * 2.0f;
            const float cw = std::clamp(ideal_w, clamped_min_w, clamped_max_w);
            out_widths[i] = cw;

            const float next_w =
                (current.count == 0) ? cw : (current.total_width_dip + kCardGapDip + cw);
            if (current.count > 0 && next_w > max_row_w + 0.5f) {
                out_rows.push_back(current);
                current.start_index = i;
                current.count = 1;
                current.total_width_dip = cw;
            } else {
                current.count += 1;
                current.total_width_dip = next_w;
            }
        }
        if (current.count > 0) {
            out_rows.push_back(current);
        }

        const float card_h = tier.header_h + tier.preview_h + kCardPreviewPadDip;
        const int32_t fit_rows = static_cast<int32_t>(
            std::floor((vp_h + kCardGapDip) / (card_h + kCardGapDip)));
        return static_cast<size_t>((std::max)(1, fit_rows));
    };

    const float base_avail_w = grid_viewport_dip_.Width();
    std::vector<RowSpan> best_rows;
    std::vector<float> best_widths;
    size_t best_max_rows = 1;
    TierSpec chosen_tier = kTiers[0];

    for (size_t t = 0; t < kTiers.size(); ++t) {
        chosen_tier = kTiers[t];
        best_max_rows = pack_rows(chosen_tier, base_avail_w, best_rows, best_widths);
        if (best_rows.size() <= best_max_rows) {
            break;
        }
    }

    // Reserve right scrollbar gutter when overflowing even in dense tier
    if (best_rows.size() > best_max_rows) {
        const float scroll_avail_w = (std::max)(120.0f, base_avail_w - kGridScrollbarGutterDip);
        best_max_rows = pack_rows(chosen_tier, scroll_avail_w, best_rows, best_widths);
    }

    card_preview_height_dip_ = chosen_tier.preview_h;
    card_header_height_dip_ = chosen_tier.header_h;
    card_header_icon_dip_ = chosen_tier.icon_dip;
    card_height_dip_ = card_header_height_dip_ + card_preview_height_dip_ + kCardPreviewPadDip;

    rows_ = std::move(best_rows);
    for (size_t r = 0; r < rows_.size(); ++r) {
        const size_t end = (std::min)(cards_.size(), rows_[r].start_index + rows_[r].count);
        for (size_t i = rows_[r].start_index; i < end; ++i) {
            cards_[i].width_dip = best_widths[i];
            cards_[i].row_index = r;
        }
    }

    visible_rows_ = (std::min)(rows_.size(), best_max_rows);
    max_top_row_ = (rows_.size() > visible_rows_) ? (rows_.size() - visible_rows_) : 0;
    top_visible_row_ = (std::min)(top_visible_row_, max_top_row_);

    (void)EnsureSelectedCardVisible();
    RecalculateWindowCardRects();
}

void WorkspaceOverviewWindow::ComputeWorkspaceStripLayout() {
    ws_tiles_.clear();
    ws_strip_overflow_ = false;
    ws_scroll_left_btn_dip_ = RectF{};
    ws_scroll_right_btn_dip_ = RectF{};
    if (workspace_manager_ == nullptr) {
        ws_strip_scroll_x_dip_ = 0.0f;
        ws_strip_max_scroll_x_dip_ = 0.0f;
        return;
    }

    const auto& workspaces = workspace_manager_->GetWorkspaces();
    const uint32_t active_id = workspace_manager_->GetActiveWorkspaceId();

    for (const auto& ws : workspaces) {
        WorkspaceTile tile{};
        tile.workspace_id = ws.id;
        tile.name = ws.name;
        tile.is_new_button = false;
        tile.is_active = (ws.id == active_id);
        tile.is_previewed = (ws.id == preview_workspace_id_);
        ws_tiles_.push_back(std::move(tile));
    }

    const bool has_new_button = (workspaces.size() < WorkspaceManager::kMaxWorkspaces);
    if (has_new_button) {
        WorkspaceTile add_tile{};
        add_tile.workspace_id = 0;
        add_tile.name = std::wstring(Tr(StringId::WorkspaceNewDesktop));
        add_tile.is_new_button = true;
        ws_tiles_.push_back(std::move(add_tile));
    }

    const float strip_w = bottom_strip_rect_dip_.Width();
    const float avail_w = (std::max)(200.0f, strip_w - kOuterPadDip * 2.0f);
    const size_t ws_count = workspaces.size();

    // Size virtual desktop preview cards to match the target monitor's actual orientation & aspect ratio.
    bool is_portrait_mon = false;
    float actual_aspect = 16.0f / 9.0f;
    if (!target_bounds_px_.IsEmpty() && target_bounds_px_.Width() > 0 && target_bounds_px_.Height() > 0) {
        const float mw = static_cast<float>(target_bounds_px_.Width());
        const float mh = static_cast<float>(target_bounds_px_.Height());
        is_portrait_mon = (mh > mw);
        const float long_side = (std::max)(mw, mh);
        const float short_side = (std::min)(mw, mh);
        const float land_aspect = std::clamp(long_side / short_side, 1.25f, 2.40f);
        actual_aspect = is_portrait_mon ? (1.0f / land_aspect) : land_aspect;
    } else {
        const auto orient = core::QueryMonitorOrientationAspect(target_monitor_);
        is_portrait_mon = orient.is_portrait;
        actual_aspect = orient.actual_aspect;
    }

    const float base_tile_h = is_portrait_mon ? 108.0f : kWsTileHeightDip;
    const float base_tile_w = is_portrait_mon
        ? std::clamp(std::round(base_tile_h * actual_aspect), 60.0f, 96.0f)
        : std::clamp(std::round(base_tile_h * actual_aspect), 124.0f, 198.0f);
    const float base_new_tile_w = is_portrait_mon ? (std::max)(base_tile_w, 72.0f) : base_tile_w;

    float total_inline_w = 0.0f;
    for (size_t i = 0; i < ws_tiles_.size(); ++i) {
        total_inline_w += ws_tiles_[i].is_new_button ? base_new_tile_w : base_tile_w;
        if (i > 0) {
            total_inline_w += kWsTileGapDip;
        }
    }

    ws_strip_tile_w_dip_ = base_tile_w;
    ws_strip_tile_h_dip_ = base_tile_h;
    ws_strip_new_tile_w_dip_ = base_new_tile_w;

    const float block_h = kWsTileLabelHeightDip + kWsTileLabelGapDip + ws_strip_tile_h_dip_;
    ws_strip_label_y_dip_ = bottom_strip_rect_dip_.top +
                            std::floor((bottom_strip_rect_dip_.Height() - block_h) * 0.5f);
    ws_strip_tile_y_dip_ = ws_strip_label_y_dip_ + kWsTileLabelHeightDip + kWsTileLabelGapDip;

    if (total_inline_w <= avail_w) {
        // Fits comfortably without overflow: centered inline layout at true monitor aspect ratio.
        ws_strip_overflow_ = false;
        ws_strip_scroll_x_dip_ = 0.0f;
        ws_strip_max_scroll_x_dip_ = 0.0f;
        ws_strip_viewport_dip_ = RectF{
            kOuterPadDip,
            bottom_strip_rect_dip_.top,
            (std::max)(kOuterPadDip + 120.0f, strip_w - kOuterPadDip),
            bottom_strip_rect_dip_.bottom,
        };

        float cur_x = (std::max)(kOuterPadDip, std::floor((strip_w - total_inline_w) * 0.5f));
        for (auto& tile : ws_tiles_) {
            const float tw = tile.is_new_button ? ws_strip_new_tile_w_dip_ : ws_strip_tile_w_dip_;
            tile.label_rect_dip = RectF::FromXYWH(cur_x, ws_strip_label_y_dip_, tw, kWsTileLabelHeightDip);
            tile.tile_rect_dip = RectF::FromXYWH(cur_x, ws_strip_tile_y_dip_, tw, ws_strip_tile_h_dip_);
            tile.close_btn_rect_dip = RectF::FromXYWH(
                tile.tile_rect_dip.right - 22.0f - 6.0f,
                tile.tile_rect_dip.top + 6.0f,
                22.0f,
                22.0f);
            cur_x += tw + kWsTileGapDip;
        }
        return;
    }

    // Overflow mode: horizontal scrollable viewport preserving true monitor aspect desktop cards,
    // flanked by '<' and '>' scroll chevrons and an always-reachable pinned '+ New desktop' card.
    ws_strip_overflow_ = true;
    const float pinned_new_w = is_portrait_mon
        ? (std::min)(base_new_tile_w, (avail_w < 540.0f) ? 68.0f : 84.0f)
        : ((avail_w < 540.0f) ? 76.0f : kWsPinnedNewTileWidthDip);
    const float right_edge = strip_w - kOuterPadDip;

    float right_btn_x = right_edge - kWsNavBtnWidthDip;
    if (has_new_button && !ws_tiles_.empty() && ws_tiles_.back().is_new_button) {
        const float new_x = right_edge - pinned_new_w;
        auto& add_tile = ws_tiles_.back();
        add_tile.label_rect_dip = RectF::FromXYWH(new_x, ws_strip_label_y_dip_, pinned_new_w, kWsTileLabelHeightDip);
        add_tile.tile_rect_dip = RectF::FromXYWH(new_x, ws_strip_tile_y_dip_, pinned_new_w, ws_strip_tile_h_dip_);
        add_tile.close_btn_rect_dip = RectF{};
        right_btn_x = new_x - kWsTileGapDip - kWsNavBtnWidthDip;
    }

    ws_scroll_left_btn_dip_ = RectF::FromXYWH(
        kOuterPadDip,
        ws_strip_tile_y_dip_,
        kWsNavBtnWidthDip,
        ws_strip_tile_h_dip_);
    ws_scroll_right_btn_dip_ = RectF::FromXYWH(
        (std::max)(ws_scroll_left_btn_dip_.right + 80.0f, right_btn_x),
        ws_strip_tile_y_dip_,
        kWsNavBtnWidthDip,
        ws_strip_tile_h_dip_);

    const float vp_left = ws_scroll_left_btn_dip_.right + kWsNavBtnGapDip;
    const float vp_right = (std::max)(vp_left + 96.0f, ws_scroll_right_btn_dip_.left - kWsNavBtnGapDip);
    ws_strip_viewport_dip_ = RectF{
        vp_left,
        bottom_strip_rect_dip_.top,
        vp_right,
        bottom_strip_rect_dip_.bottom,
    };

    // Preserve monitor aspect ratio even on ultra-narrow windows.
    const float vp_w = ws_strip_viewport_dip_.Width();
    if (vp_w < base_tile_w) {
        const float uniform_scale = std::clamp(vp_w / base_tile_w, 0.55f, 1.0f);
        ws_strip_tile_w_dip_ = std::floor(base_tile_w * uniform_scale);
        ws_strip_tile_h_dip_ = std::floor(base_tile_h * uniform_scale);
        const float scaled_block_h = kWsTileLabelHeightDip + kWsTileLabelGapDip + ws_strip_tile_h_dip_;
        ws_strip_label_y_dip_ = bottom_strip_rect_dip_.top +
                                std::floor((bottom_strip_rect_dip_.Height() - scaled_block_h) * 0.5f);
        ws_strip_tile_y_dip_ = ws_strip_label_y_dip_ + kWsTileLabelHeightDip + kWsTileLabelGapDip;
        ws_scroll_left_btn_dip_.top = ws_strip_tile_y_dip_;
        ws_scroll_left_btn_dip_.bottom = ws_strip_tile_y_dip_ + ws_strip_tile_h_dip_;
        ws_scroll_right_btn_dip_.top = ws_strip_tile_y_dip_;
        ws_scroll_right_btn_dip_.bottom = ws_strip_tile_y_dip_ + ws_strip_tile_h_dip_;
        if (has_new_button && !ws_tiles_.empty() && ws_tiles_.back().is_new_button) {
            ws_tiles_.back().label_rect_dip.top = ws_strip_label_y_dip_;
            ws_tiles_.back().label_rect_dip.bottom = ws_strip_label_y_dip_ + kWsTileLabelHeightDip;
            ws_tiles_.back().tile_rect_dip.top = ws_strip_tile_y_dip_;
            ws_tiles_.back().tile_rect_dip.bottom = ws_strip_tile_y_dip_ + ws_strip_tile_h_dip_;
        }
    }

    const float content_w = (ws_count > 0)
        ? (static_cast<float>(ws_count) * ws_strip_tile_w_dip_ +
           static_cast<float>(ws_count - 1) * kWsTileGapDip)
        : 0.0f;
    ws_strip_max_scroll_x_dip_ = (std::max)(0.0f, content_w - vp_w);
    ws_strip_scroll_x_dip_ = std::clamp(ws_strip_scroll_x_dip_, 0.0f, ws_strip_max_scroll_x_dip_);
    UpdateWorkspaceTileRectsForScroll();
}

void WorkspaceOverviewWindow::UpdateWorkspaceTileRectsForScroll() noexcept {
    if (!ws_strip_overflow_) {
        return;
    }
    float cur_x = ws_strip_viewport_dip_.left - ws_strip_scroll_x_dip_;
    for (auto& tile : ws_tiles_) {
        if (tile.is_new_button) {
            continue;
        }
        tile.label_rect_dip = RectF::FromXYWH(cur_x, ws_strip_label_y_dip_, ws_strip_tile_w_dip_, kWsTileLabelHeightDip);
        tile.tile_rect_dip = RectF::FromXYWH(cur_x, ws_strip_tile_y_dip_, ws_strip_tile_w_dip_, ws_strip_tile_h_dip_);
        tile.close_btn_rect_dip = RectF::FromXYWH(
            tile.tile_rect_dip.right - 22.0f - 6.0f,
            tile.tile_rect_dip.top + 6.0f,
            22.0f,
            22.0f);
        cur_x += ws_strip_tile_w_dip_ + kWsTileGapDip;
    }
}

void WorkspaceOverviewWindow::EnsureWorkspaceTileVisible(uint32_t workspace_id) noexcept {
    if (!ws_strip_overflow_ || ws_strip_max_scroll_x_dip_ <= 0.5f || workspace_id == 0) {
        return;
    }
    const float vp_w = ws_strip_viewport_dip_.Width();
    size_t regular_idx = 0;
    for (const auto& tile : ws_tiles_) {
        if (tile.is_new_button) {
            continue;
        }
        if (tile.workspace_id == workspace_id) {
            const float tile_left = static_cast<float>(regular_idx) * (ws_strip_tile_w_dip_ + kWsTileGapDip);
            const float tile_right = tile_left + ws_strip_tile_w_dip_;
            float next_scroll = ws_strip_scroll_x_dip_;
            if (tile_left < next_scroll) {
                next_scroll = tile_left;
            } else if (tile_right > next_scroll + vp_w) {
                next_scroll = tile_right - vp_w;
            }
            next_scroll = std::clamp(next_scroll, 0.0f, ws_strip_max_scroll_x_dip_);
            if (std::abs(next_scroll - ws_strip_scroll_x_dip_) > 0.5f) {
                ws_strip_scroll_x_dip_ = next_scroll;
                UpdateWorkspaceTileRectsForScroll();
            }
            break;
        }
        ++regular_idx;
    }
}

bool WorkspaceOverviewWindow::ScrollWorkspaceStripBy(float delta_dip) noexcept {
    if (!ws_strip_overflow_ || ws_strip_max_scroll_x_dip_ <= 0.5f) {
        return false;
    }
    const float next_scroll = std::clamp(
        ws_strip_scroll_x_dip_ + delta_dip,
        0.0f,
        ws_strip_max_scroll_x_dip_);
    if (std::abs(next_scroll - ws_strip_scroll_x_dip_) <= 0.5f) {
        return false;
    }
    if (IsRenamingWorkspace()) {
        EndRenameWorkspaceTile(true, false);
    }
    ws_strip_scroll_x_dip_ = next_scroll;
    UpdateWorkspaceTileRectsForScroll();
    return true;
}

RectF WorkspaceOverviewWindow::GetGridScrollbarTrackRect() const noexcept {
    if (!HasGridScrollbar()) {
        return {};
    }
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        grid_viewport_dip_.right,
        grid_viewport_dip_.top,
        grid_viewport_dip_.bottom,
        ui::ScrollbarStyle::kHitTrackWidthDip);
}

RectF WorkspaceOverviewWindow::GetWorkspaceStripScrollbarTrackRect() const noexcept {
    if (!HasWorkspaceStripScrollbar()) {
        return {};
    }
    return ui::InlineHorizontalScrollbar::MakeBottomTrackRect(
        ws_strip_viewport_dip_.left,
        ws_strip_viewport_dip_.right,
        bottom_strip_rect_dip_.bottom,
        ui::ScrollbarStyle::kHitTrackWidthDip);
}

void WorkspaceOverviewWindow::UpdateDragEdgeScrollTimer(PointF cursor_dip) noexcept {
    int desired_dir = 0;
    if (is_dragging_card_ && ws_strip_overflow_ && PointInRectF(bottom_strip_rect_dip_, cursor_dip)) {
        const float edge_zone = 36.0f;
        if (ws_strip_scroll_x_dip_ > 0.5f &&
            (PointInRectF(ws_scroll_left_btn_dip_, cursor_dip) ||
             (cursor_dip.x >= ws_strip_viewport_dip_.left - kWsNavBtnGapDip &&
              cursor_dip.x <= ws_strip_viewport_dip_.left + edge_zone))) {
            desired_dir = -1;
        } else if (ws_strip_scroll_x_dip_ < ws_strip_max_scroll_x_dip_ - 0.5f &&
                   (PointInRectF(ws_scroll_right_btn_dip_, cursor_dip) ||
                    (cursor_dip.x >= ws_strip_viewport_dip_.right - edge_zone &&
                     cursor_dip.x <= ws_strip_viewport_dip_.right + kWsNavBtnGapDip))) {
            desired_dir = +1;
        }
    }
    if (desired_dir != drag_strip_scroll_dir_) {
        drag_strip_scroll_dir_ = desired_dir;
        if (IsValid()) {
            if (drag_strip_scroll_dir_ != 0) {
                ::SetTimer(GetHwnd(), kTimerIdDragStripScroll, kDragStripScrollIntervalMs, nullptr);
            } else {
                ::KillTimer(GetHwnd(), kTimerIdDragStripScroll);
            }
        }
    }
}

void WorkspaceOverviewWindow::StopDragEdgeScrollTimer() noexcept {
    if (drag_strip_scroll_dir_ != 0) {
        drag_strip_scroll_dir_ = 0;
        if (IsValid()) {
            ::KillTimer(GetHwnd(), kTimerIdDragStripScroll);
        }
    }
}

void WorkspaceOverviewWindow::SyncVisibleDwmThumbnails() {
    if (!is_open_ || !IsValid() || workspace_manager_ == nullptr) {
        UnregisterAllDwmThumbnails();
        return;
    }

    // Allow Tier-1 live DWM thumbnails for any card whose source window is still visible and
    // not parked hidden via SWP_HIDEWINDOW (this includes active-workspace windows, pinned/sticky
    // windows, AND minimized windows on inactive workspaces whose hibernated DWM live surface
    // WorkspaceManager intentionally preserves).
    const bool can_use_live_dwm = !is_dragging_card_;
    const float scale = (std::max)(0.5f, surface_.GetScaleFactor());

    for (size_t i = 0; i < cards_.size(); ++i) {
        auto& card = cards_[i];
        const RectF box = card.preview_box_rect_dip;
        const RectI box_px{
            static_cast<int32_t>(std::lround(box.left * scale)),
            static_cast<int32_t>(std::lround(box.top * scale)),
            static_cast<int32_t>(std::lround(box.right * scale)),
            static_cast<int32_t>(std::lround(box.bottom * scale)),
        };
        // Viewport virtualization: only rows in [top_visible_row_, top_visible_row_ + visible_rows_)
        // hold active DWM handles; off-screen rows release handles immediately.
        const bool preview_in_viewport =
            IsCardInVisibleViewport(i) &&
            (box_px.Width() > 8) && (box_px.Height() > 8);

        if (!can_use_live_dwm || !preview_in_viewport || card.dwm_known_invalid ||
            card.instance.hwnd == nullptr || !::IsWindow(card.instance.hwnd) ||
            workspace_manager_->IsWindowParkedHidden(card.instance.hwnd) ||
            !::IsWindowVisible(card.instance.hwnd)) {
            if (card.dwm_thumbnail != nullptr) {
                (void)::DwmUnregisterThumbnail(card.dwm_thumbnail);
                card.dwm_thumbnail = nullptr;
            }
            card.dwm_thumb_valid = false;
            continue;
        }

        const bool is_minimized = (::IsIconic(card.instance.hwnd) != FALSE);
        BOOL has_iconic_bmp = FALSE;
        if (is_minimized) {
            (void)::DwmGetWindowAttribute(
                card.instance.hwnd,
                DWMWA_HAS_ICONIC_BITMAP,
                &has_iconic_bmp,
                sizeof(has_iconic_bmp));
        }
        SIZE src_sz{};
        if (card.dwm_thumbnail == nullptr) {
            if (is_minimized && has_iconic_bmp != FALSE) {
                (void)::DwmInvalidateIconicBitmaps(card.instance.hwnd);
            }
            HTHUMBNAIL thumb = nullptr;
            if (SUCCEEDED(::DwmRegisterThumbnail(GetHwnd(), card.instance.hwnd, &thumb)) && thumb != nullptr) {
                if (SUCCEEDED(::DwmQueryThumbnailSourceSize(thumb, &src_sz)) &&
                    ThumbnailPeekFlyout::IsDwmThumbnailSourceUsable(
                        card.instance.hwnd, src_sz, is_minimized, has_iconic_bmp != FALSE, target_monitor_)) {
                    card.dwm_thumbnail = thumb;
                    card.dwm_thumb_valid = true;
                } else {
                    (void)::DwmUnregisterThumbnail(thumb);
                    card.dwm_known_invalid = true;
                    card.dwm_thumb_valid = false;
                    continue;
                }
            } else {
                card.dwm_known_invalid = true;
                card.dwm_thumb_valid = false;
                continue;
            }
        } else {
            if (FAILED(::DwmQueryThumbnailSourceSize(card.dwm_thumbnail, &src_sz)) ||
                !ThumbnailPeekFlyout::IsDwmThumbnailSourceUsable(
                    card.instance.hwnd, src_sz, is_minimized, has_iconic_bmp != FALSE, target_monitor_)) {
                (void)::DwmUnregisterThumbnail(card.dwm_thumbnail);
                card.dwm_thumbnail = nullptr;
                card.dwm_thumb_valid = false;
                if (is_minimized) {
                    card.dwm_known_invalid = true;
                }
                continue;
            }
        }

        // Aspect-fit inside preview_box_rect_dip
        int32_t src_w = src_sz.cx;
        int32_t src_h = src_sz.cy;
        const bool use_clip = card.instance.thumbnail_clip.has_value() &&
                              !card.instance.thumbnail_clip->IsEmpty();
        if (use_clip) {
            src_w = card.instance.thumbnail_clip->Width();
            src_h = card.instance.thumbnail_clip->Height();
        }

        const RectI dest_px = FitAspectRatioBox(box_px, src_w, src_h);
        DWM_THUMBNAIL_PROPERTIES props{};
        props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE |
                        DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination = RECT{dest_px.left, dest_px.top, dest_px.right, dest_px.bottom};
        if (use_clip) {
            props.dwFlags |= DWM_TNP_RECTSOURCE;
            props.rcSource = os::Win32Window::ToWin32Rect(*card.instance.thumbnail_clip);
        }
        props.fVisible = TRUE;
        props.opacity = 255;
        props.fSourceClientAreaOnly = FALSE;
        (void)::DwmUpdateThumbnailProperties(card.dwm_thumbnail, &props);
        card.dwm_thumb_valid = true;
    }
}

void WorkspaceOverviewWindow::PaintFrame() {
    if (!IsValid() || !is_open_ || !surface_.IsValid() || !ctx_.brushFontCache) {
        return;
    }

    const bool is_dark_bg = !ctx_.themeManager || ctx_.themeManager->GetResolvedTheme().is_dark_mode;
    const ColorRgba opaque_base_col = wallpaper_thumb_is_solid_
        ? wallpaper_fallback_color_.WithAlpha(1.0f)
        : (is_dark_bg ? ColorRgba{0.08f, 0.09f, 0.11f, 1.0f} : ColorRgba{0.93f, 0.94f, 0.96f, 1.0f});

    surface_.Invalidate();
    if (!surface_.BeginDraw(opaque_base_col)) {
        return;
    }
    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    if (!dc) {
        (void)surface_.EndDrawAndPresent(false);
        return;
    }

    // Synchronize the active workspace tile's live DirectComposition layer AFTER BeginDraw()
    // so any suspend/device-lost recreation of surface_.GetDCompVisual() has already completed.
    SyncActiveWorkspaceLiveTile();

    const SizeF size_dip = surface_.GetSizeDip();
    const uint32_t dpi = (surface_.GetDpi() >= 96)
        ? surface_.GetDpi()
        : ((GetDpi() >= 96) ? GetDpi() : 96u);

    // 0. Opaque pre-blurred wallpaper backdrop (aspect-fill) + theme-harmonized readability veil
    ID2D1Bitmap1* bg_bmp = ResolveWallpaperBgBitmap();
    if (bg_bmp != nullptr) {
        const D2D1_SIZE_F bmp_sz = bg_bmp->GetSize();
        if (bmp_sz.width > 1.0f && bmp_sz.height > 1.0f) {
            const float scale = (std::max)(
                size_dip.width / bmp_sz.width,
                size_dip.height / bmp_sz.height);
            const float draw_w = bmp_sz.width * scale;
            const float draw_h = bmp_sz.height * scale;
            const float draw_l = (size_dip.width - draw_w) * 0.5f;
            const float draw_t = (size_dip.height - draw_h) * 0.5f;
            dc->DrawBitmap(
                bg_bmp,
                D2D1::RectF(draw_l, draw_t, draw_l + draw_w, draw_t + draw_h),
                1.0f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        }
    }

    const ColorRgba scrim_col = is_dark_bg
        ? ColorRgba{0.07f, 0.08f, 0.10f, bg_bmp != nullptr ? 0.50f : (wallpaper_thumb_is_solid_ ? 0.36f : 0.92f)}
        : ColorRgba{0.94f, 0.95f, 0.97f, bg_bmp != nullptr ? 0.56f : (wallpaper_thumb_is_solid_ ? 0.44f : 0.94f)};
    if (auto* scrim_br = ctx_.brushFontCache->GetOrCreateSolidBrush(scrim_col)) {
        dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height), scrim_br);
    }

    // 1. Main Window Card Grid (clipped to grid_viewport_dip_)
    core::PushPixelSnappedClip(
        dc,
        D2D1::RectF(
            grid_viewport_dip_.left - 4.0f,
            grid_viewport_dip_.top - 4.0f,
            grid_viewport_dip_.right + 4.0f,
            grid_viewport_dip_.bottom + 4.0f),
        surface_.GetScaleFactor());

    if (cards_.empty()) {
        const float cx = grid_viewport_dip_.left + grid_viewport_dip_.Width() * 0.5f;
        const float cy = grid_viewport_dip_.top + grid_viewport_dip_.Height() * 0.45f;
        ctx_.brushFontCache->DrawIconGlyph(
            dc,
            core::FluentIconGlyph::TaskView,
            RectF::FromXYWH(cx - 24.0f, cy - 36.0f, 48.0f, 48.0f),
            core::ThemeBrushRole::TextSecondary,
            32.0f);
        if (auto* sec_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::TextSecondary)) {
            if (auto layout = ctx_.brushFontCache->CreateTextLayout(
                    Tr(StringId::WorkspaceEmptyHint),
                    core::TextFormatRole::Body,
                    360.0f,
                    28.0f,
                    true)) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                dc->DrawTextLayout(D2D1::Point2F(cx - 180.0f, cy + 20.0f), layout.Get(), sec_br);
            }
        }
    } else {
        const auto [first_visible_idx, end_visible_idx] = GetVisibleCardIndexRange();
        for (size_t i = first_visible_idx; i < end_visible_idx; ++i) {
            const auto& card = cards_[i];

            const bool is_selected = selected_card_index_.has_value() && (*selected_card_index_ == i);
            const bool is_hovered = hovered_card_index_.has_value() && (*hovered_card_index_ == i);
            const bool is_drag_src = is_dragging_card_ && (card.instance.hwnd == dragging_hwnd_);
            const bool is_pinned_all =
                workspace_manager_ && workspace_manager_->IsWindowPinnedAllWorkspaces(card.instance.hwnd);

            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(
                    card.card_rect_dip.left,
                    card.card_rect_dip.top,
                    card.card_rect_dip.right,
                    card.card_rect_dip.bottom),
                kCardCornerRadiusDip,
                kCardCornerRadiusDip);

            // Frameless idle cards matching ThumbnailPeekFlyout; only selected/hovered cards receive a plate
            if (is_selected || is_hovered) {
                if (auto* plate_br = ctx_.brushFontCache->GetBrush(
                        is_selected
                            ? core::ThemeBrushRole::PressedOverlay
                            : core::ThemeBrushRole::HoverOverlay)) {
                    dc->FillRoundedRectangle(rr, plate_br);
                }
                if (is_selected) {
                    if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                        const D2D1_ROUNDED_RECT outline_rr = D2D1::RoundedRect(
                            D2D1::RectF(
                                card.card_rect_dip.left + 0.5f,
                                card.card_rect_dip.top + 0.5f,
                                card.card_rect_dip.right - 0.5f,
                                card.card_rect_dip.bottom - 0.5f),
                            kCardCornerRadiusDip,
                            kCardCornerRadiusDip);
                        dc->DrawRoundedRectangle(outline_rr, border_br, 1.0f);
                    }
                }
            }

            // Card Header: icon + title + pin badge + close button
            const float icon_sz = card_header_icon_dip_;
            const float icon_l = card.card_rect_dip.left + 10.0f;
            const float icon_t = card.card_rect_dip.top + (card_header_height_dip_ - icon_sz) * 0.5f;
            const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                RectF::FromXYWH(icon_l, icon_t, icon_sz, icon_sz), dpi);
            const D2D1_RECT_F icon_rc = D2D1::RectF(
                icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom);

            ID2D1Bitmap1* icon_bmp = ResolveCardIconBitmap(card.instance, dpi, icon_sz);
            if (icon_bmp != nullptr) {
                const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
                const uint32_t dest_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_sz, dpi)));
                const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                dc->DrawBitmap(
                    icon_bmp,
                    icon_rc,
                    is_drag_src ? 0.35f : 1.0f,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ctx_.brushFontCache->DrawIconGlyph(
                    dc,
                    core::FluentIconGlyph::AppWindow,
                    RectF{icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom},
                    core::ThemeBrushRole::TextSecondary,
                    14.0f);
            }

            float right_limit = card.card_rect_dip.right - 10.0f;
            if (is_hovered || is_selected) {
                right_limit = card.close_btn_rect_dip.left - 4.0f;
                const bool close_hot = is_hovered && hovered_card_close_;
                if (close_hot) {
                    if (auto* danger_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Danger)) {
                        dc->FillRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(
                                    card.close_btn_rect_dip.left,
                                    card.close_btn_rect_dip.top,
                                    card.close_btn_rect_dip.right,
                                    card.close_btn_rect_dip.bottom),
                                5.0f,
                                5.0f),
                            danger_br);
                    }
                }
                if (close_hot) {
                    if (auto* white_br = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 1.0f})) {
                        ctx_.brushFontCache->DrawIconGlyph(
                            dc,
                            core::FluentIconGlyph::Cancel,
                            card.close_btn_rect_dip,
                            white_br,
                            10.5f);
                    }
                } else {
                    ctx_.brushFontCache->DrawIconGlyph(
                        dc,
                        core::FluentIconGlyph::Cancel,
                        card.close_btn_rect_dip,
                        core::ThemeBrushRole::TextSecondary,
                        10.5f);
                }
            }

            if (is_pinned_all) {
                const RectF pin_rc = RectF::FromXYWH(
                    right_limit - 18.0f,
                    card.card_rect_dip.top + (card_header_height_dip_ - 16.0f) * 0.5f,
                    16.0f,
                    16.0f);
                ctx_.brushFontCache->DrawIconGlyph(
                    dc,
                    core::FluentIconGlyph::Pin,
                    pin_rc,
                    core::ThemeBrushRole::Accent,
                    11.0f);
                right_limit = pin_rc.left - 4.0f;
            }

            const float title_l = icon_l + icon_sz + 8.0f;
            if (right_limit > title_l) {
                if (auto* text_pri = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                    if (auto title_layout = ctx_.brushFontCache->CreateTextLayout(
                            DeriveWindowFallbackTitle(card.instance),
                            core::TextFormatRole::Caption,
                            right_limit - title_l,
                            card_header_height_dip_,
                            true)) {
                        title_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        dc->DrawTextLayout(
                            D2D1::Point2F(title_l, card.card_rect_dip.top),
                            title_layout.Get(),
                            text_pri);
                    }
                }
            }

            // Preview area (DWM live thumbnail sits on top when dwm_thumb_valid; else draw cached snapshot or fallback
            // cleanly on the unified card surface without nested boxes)
            if (!card.dwm_thumb_valid) {
                ID2D1Bitmap1* snap_bmp =
                    thumbnail_peek_flyout_ ? thumbnail_peek_flyout_->GetCachedSnapshotBitmap(card.instance.hwnd) : nullptr;
                if (snap_bmp != nullptr) {
                    const D2D1_SIZE_F bmp_sz = snap_bmp->GetSize();
                    if (bmp_sz.width > 1.0f && bmp_sz.height > 1.0f) {
                        const float bw = card.preview_box_rect_dip.Width();
                        const float bh = card.preview_box_rect_dip.Height();
                        const float ar = bmp_sz.width / bmp_sz.height;
                        float dw = bw;
                        float dh = dw / ar;
                        if (dh > bh) {
                            dh = bh;
                            dw = dh * ar;
                        }
                        const float dl = card.preview_box_rect_dip.left + (bw - dw) * 0.5f;
                        const float dt = card.preview_box_rect_dip.top + (bh - dh) * 0.5f;
                        dc->DrawBitmap(
                            snap_bmp,
                            D2D1::RectF(dl, dt, dl + dw, dt + dh),
                            is_drag_src ? 0.35f : 1.0f,
                            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    }
                } else {
                    const float fb_sz = (card_preview_height_dip_ >= kCompactPreviewHeightDip) ? 48.0f : 38.0f;
                    const float fb_half = fb_sz * 0.5f;
                    const float cx = card.preview_box_rect_dip.left + card.preview_box_rect_dip.Width() * 0.5f;
                    const float cy = card.preview_box_rect_dip.top + card.preview_box_rect_dip.Height() * 0.5f;
                    const RectF fb_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                        RectF::FromXYWH(cx - fb_half, cy - fb_half, fb_sz, fb_sz), dpi);
                    ID2D1Bitmap1* big_icon = ResolveCardIconBitmap(card.instance, dpi, fb_sz);
                    if (big_icon != nullptr) {
                        const D2D1_SIZE_U bmp_px = big_icon->GetPixelSize();
                        const uint32_t dest_px =
                            static_cast<uint32_t>((std::max)(1, DipToPhysical(fb_sz, dpi)));
                        const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                        dc->DrawBitmap(
                            big_icon,
                            D2D1::RectF(fb_snap.left, fb_snap.top, fb_snap.right, fb_snap.bottom),
                            is_drag_src ? 0.35f : 0.95f,
                            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    } else {
                        ctx_.brushFontCache->DrawIconGlyph(
                            dc,
                            core::FluentIconGlyph::AppWindow,
                            fb_snap,
                            core::ThemeBrushRole::TextSecondary,
                            (card_preview_height_dip_ >= kCompactPreviewHeightDip) ? 28.0f : 22.0f);
                    }
                }
            }
        }
    }
    dc->PopAxisAlignedClip();

    const bool is_dark = !ctx_.themeManager || ctx_.themeManager->GetResolvedTheme().is_dark_mode;

    // 1.5 Unified Modern Interactive Vertical Scrollbar when multiple pages of window rows exist
    if (HasGridScrollbar()) {
        ui::PaintContext sb_ctx{};
        sb_ctx.dc = dc;
        sb_ctx.brushes = ctx_.brushFontCache;
        sb_ctx.engine = ctx_.renderEngine;
        sb_ctx.dpi = dpi;
        sb_ctx.scale_factor = surface_.GetScaleFactor();
        sb_ctx.accumulated_opacity = 1.0f;

        const RectF sb_track = GetGridScrollbarTrackRect();
        const float stride = GetGridRowStrideDip();
        const float content_h = static_cast<float>(rows_.size()) * stride;
        const float viewport_h = static_cast<float>(visible_rows_) * stride;
        const float scroll_dip = grid_scrollbar_.dragging
            ? grid_scrollbar_drag_offset_dip_
            : (static_cast<float>(top_visible_row_) * stride);
        grid_scrollbar_.Paint(
            sb_ctx,
            sb_track,
            content_h,
            viewport_h,
            scroll_dip,
            grid_viewport_dip_.right,
            ui::ScrollbarStyle::kFlyoutRightInsetDip,
            28.0f);
    }

    // 2. Win11 Bottom Desktop Strip (title above each 16:9 wallpaper desktop card)
    const ColorRgba strip_col = is_dark
        ? ColorRgba{0.09f, 0.10f, 0.12f, 0.62f}
        : ColorRgba{0.94f, 0.95f, 0.97f, 0.72f};
    if (auto* strip_bg = ctx_.brushFontCache->GetOrCreateSolidBrush(strip_col)) {
        dc->FillRectangle(
            D2D1::RectF(
                bottom_strip_rect_dip_.left,
                bottom_strip_rect_dip_.top,
                bottom_strip_rect_dip_.right,
                bottom_strip_rect_dip_.bottom),
            strip_bg);
    }
    if (auto* sep_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        dc->DrawLine(
            D2D1::Point2F(bottom_strip_rect_dip_.left, bottom_strip_rect_dip_.top + 0.5f),
            D2D1::Point2F(bottom_strip_rect_dip_.right, bottom_strip_rect_dip_.top + 0.5f),
            sep_br,
            1.0f);
    }

    ID2D1Bitmap1* wp_bmp = ResolveWallpaperThumbBitmap();
    const bool can_close_ws = (workspace_manager_ && workspace_manager_->GetWorkspaceCount() > 1);
    std::optional<size_t> active_tile_overlay_index;

    auto draw_ws_tile = [&](size_t i, const WorkspaceTile& tile) {
        const bool is_hovered = hovered_ws_tile_index_.has_value() && (*hovered_ws_tile_index_ == i);
        const bool is_label_hovered = is_hovered && hovered_ws_tile_label_ && !tile.is_new_button;
        const bool is_drop_target = is_dragging_card_ && drag_drop_tile_index_.has_value() && (*drag_drop_tile_index_ == i);
        const bool is_renaming_this = (IsRenamingWorkspace() && !tile.is_new_button &&
                                       rename_workspace_id_ == tile.workspace_id);

        // Label ABOVE the desktop preview card (authentic Win11 Task View layout)
        if (!is_renaming_this) {
            if (is_label_hovered) {
                if (auto* lbl_hover_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                tile.label_rect_dip.left - 4.0f,
                                tile.label_rect_dip.top,
                                tile.label_rect_dip.right + 4.0f,
                                tile.label_rect_dip.bottom),
                            4.0f,
                            4.0f),
                        lbl_hover_br);
                }
            }
            if (auto* text_br = ctx_.brushFontCache->GetBrush(
                    (tile.is_active || tile.is_previewed || is_hovered || is_drop_target)
                        ? core::ThemeBrushRole::TextPrimary
                        : core::ThemeBrushRole::TextSecondary)) {
                if (auto lbl = ctx_.brushFontCache->CreateTextLayout(
                        tile.name,
                        core::TextFormatRole::Caption,
                        (std::max)(24.0f, tile.label_rect_dip.Width() - 4.0f),
                        tile.label_rect_dip.Height(),
                        true)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(tile.label_rect_dip.left + 2.0f, tile.label_rect_dip.top),
                        lbl.Get(),
                        text_br);
                }
            }
        }

        const D2D1_RECT_F tile_d2d = D2D1::RectF(
            tile.tile_rect_dip.left,
            tile.tile_rect_dip.top,
            tile.tile_rect_dip.right,
            tile.tile_rect_dip.bottom);
        const D2D1_ROUNDED_RECT tile_rr = D2D1::RoundedRect(tile_d2d, 8.0f, 8.0f);

        if (tile.is_new_button) {
            const ColorRgba new_bg = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, (is_hovered || is_drop_target) ? 0.14f : 0.08f}
                : ColorRgba{0.0f, 0.0f, 0.0f, (is_hovered || is_drop_target) ? 0.10f : 0.05f};
            if (auto* new_bg_br = ctx_.brushFontCache->GetOrCreateSolidBrush(new_bg)) {
                dc->FillRoundedRectangle(tile_rr, new_bg_br);
            }
            if (is_drop_target) {
                if (auto* accent_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Accent)) {
                    dc->DrawRoundedRectangle(tile_rr, accent_br, 2.5f);
                }
            } else if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                dc->DrawRoundedRectangle(tile_rr, border_br, 1.0f);
            }

            const float cx = tile.tile_rect_dip.left + tile.tile_rect_dip.Width() * 0.5f;
            const float cy = tile.tile_rect_dip.top + tile.tile_rect_dip.Height() * 0.5f;
            ctx_.brushFontCache->DrawIconGlyph(
                dc,
                core::FluentIconGlyph::Add,
                RectF::FromXYWH(cx - 14.0f, cy - 14.0f, 28.0f, 28.0f),
                is_drop_target ? core::ThemeBrushRole::Accent : core::ThemeBrushRole::TextPrimary,
                20.0f);
        } else {
            const bool is_live_active_tile = tile.is_active && ws_thumb_compositor_.IsLiveActive();
            ID2D1Bitmap1* ws_snap_bmp = nullptr;
            if (!is_live_active_tile &&
                HasNonMinimizedWindowOnWorkspace(tile.workspace_id, target_monitor_)) {
                ws_snap_bmp = ws_thumb_compositor_.GetCachedWorkspaceBitmap(
                    ctx_.renderEngine,
                    tile.workspace_id,
                    target_monitor_);
            }

            // 16:9 Workspace Preview Tile (cached desktop thumbnail or wallpaper backdrop)
            if (ws_snap_bmp != nullptr) {
                const D2D1_SIZE_F snap_sz = ws_snap_bmp->GetSize();
                bool drew_snap = false;
                if (snap_sz.width > 1.0f && snap_sz.height > 1.0f) {
                    const D2D1_BITMAP_BRUSH_PROPERTIES1 bb_props = D2D1::BitmapBrushProperties1(
                        D2D1_EXTEND_MODE_CLAMP,
                        D2D1_EXTEND_MODE_CLAMP,
                        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    const D2D1_MATRIX_3X2_F xform =
                        D2D1::Matrix3x2F::Scale(
                            tile.tile_rect_dip.Width() / snap_sz.width,
                            tile.tile_rect_dip.Height() / snap_sz.height) *
                        D2D1::Matrix3x2F::Translation(tile_d2d.left, tile_d2d.top);
                    const D2D1_BRUSH_PROPERTIES b_props = D2D1::BrushProperties(1.0f, xform);
                    Microsoft::WRL::ComPtr<ID2D1BitmapBrush1> snap_brush;
                    if (SUCCEEDED(dc->CreateBitmapBrush(ws_snap_bmp, &bb_props, &b_props, &snap_brush)) &&
                        snap_brush) {
                        dc->FillRoundedRectangle(tile_rr, snap_brush.Get());
                        drew_snap = true;
                    }
                }
                if (!drew_snap) {
                    dc->DrawBitmap(ws_snap_bmp, tile_d2d, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                }
            } else if (wp_bmp != nullptr) {
                dc->DrawBitmap(wp_bmp, tile_d2d, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                const ColorRgba tile_fallback = wallpaper_thumb_is_solid_
                    ? wallpaper_fallback_color_
                    : (is_dark ? ColorRgba{0.16f, 0.17f, 0.21f, 1.0f} : ColorRgba{0.84f, 0.86f, 0.90f, 1.0f});
                if (auto* solid_br = ctx_.brushFontCache->GetOrCreateSolidBrush(tile_fallback)) {
                    dc->FillRoundedRectangle(tile_rr, solid_br);
                }
            }

            if (is_live_active_tile) {
                // Live Ord-147 DComp thumbnail visuals sit above this wallpaper backdrop;
                // top chrome (hover veil, accent ring, close 'x') is painted on
                // the DComp overlay surface right after Present so nothing gets punched through.
                active_tile_overlay_index = i;
                return;
            }

            // Subtle hover brighten or inactive dim veil
            if (is_hovered || is_drop_target) {
                if (auto* hover_veil = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.10f})) {
                    dc->FillRoundedRectangle(tile_rr, hover_veil);
                }
            } else if (!tile.is_active && !tile.is_previewed) {
                if (auto* dim_veil = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.22f})) {
                    dc->FillRoundedRectangle(tile_rr, dim_veil);
                }
            }

            // Active / Previewed / Drop-Target outer selection border (Win11 signature ring)
            if (is_drop_target || tile.is_active || tile.is_previewed) {
                const D2D1_ROUNDED_RECT ring_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        tile_d2d.left - 1.0f,
                        tile_d2d.top - 1.0f,
                        tile_d2d.right + 1.0f,
                        tile_d2d.bottom + 1.0f),
                    9.0f,
                    9.0f);
                if (auto* accent_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Accent)) {
                    dc->DrawRoundedRectangle(
                        ring_rr,
                        accent_br,
                        is_drop_target ? 2.5f : (tile.is_active ? 2.25f : 1.5f));
                }
            } else if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                dc->DrawRoundedRectangle(tile_rr, border_br, 1.0f);
            }

            // Floating top-right close button on hover (when >1 desktop)
            if (can_close_ws && is_hovered) {
                const bool close_hot = hovered_ws_tile_close_;
                const D2D1_ROUNDED_RECT close_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        tile.close_btn_rect_dip.left,
                        tile.close_btn_rect_dip.top,
                        tile.close_btn_rect_dip.right,
                        tile.close_btn_rect_dip.bottom),
                    5.0f,
                    5.0f);
                if (close_hot) {
                    if (auto* danger_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Danger)) {
                        dc->FillRoundedRectangle(close_rr, danger_br);
                    }
                } else {
                    if (auto* pill_br = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{0.10f, 0.11f, 0.13f, 0.78f})) {
                        dc->FillRoundedRectangle(close_rr, pill_br);
                    }
                }
                if (auto* white_br = ctx_.brushFontCache->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 1.0f})) {
                    ctx_.brushFontCache->DrawIconGlyph(
                        dc,
                        core::FluentIconGlyph::Cancel,
                        tile.close_btn_rect_dip,
                        white_br,
                        9.5f);
                }
            }
        }
    };

    if (ws_strip_overflow_) {
        // Draw '<' and '>' scroll chevron buttons flanking the clipped desktop viewport
        auto draw_nav_btn = [&](const RectF& btn_rc, core::FluentIconGlyph glyph, bool enabled, bool hot, bool drag_hot) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(btn_rc.left, btn_rc.top, btn_rc.right, btn_rc.bottom), 8.0f, 8.0f);
            const ColorRgba bg = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, drag_hot ? 0.18f : (hot && enabled ? 0.14f : (enabled ? 0.07f : 0.03f))}
                : ColorRgba{0.0f, 0.0f, 0.0f, drag_hot ? 0.12f : (hot && enabled ? 0.09f : (enabled ? 0.04f : 0.02f))};
            if (auto* bg_br = ctx_.brushFontCache->GetOrCreateSolidBrush(bg)) {
                dc->FillRoundedRectangle(rr, bg_br);
            }
            if (drag_hot) {
                if (auto* accent_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Accent)) {
                    dc->DrawRoundedRectangle(rr, accent_br, 1.5f);
                }
            } else if (enabled) {
                if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                    dc->DrawRoundedRectangle(rr, border_br, 1.0f);
                }
            }
            const core::ThemeBrushRole glyph_role = drag_hot
                ? core::ThemeBrushRole::Accent
                : (enabled ? core::ThemeBrushRole::TextPrimary : core::ThemeBrushRole::TextDisabled);
            ctx_.brushFontCache->DrawIconGlyph(dc, glyph, btn_rc, glyph_role, 14.0f);
        };

        const bool can_left = (ws_strip_scroll_x_dip_ > 0.5f);
        const bool can_right = (ws_strip_scroll_x_dip_ < ws_strip_max_scroll_x_dip_ - 0.5f);
        draw_nav_btn(
            ws_scroll_left_btn_dip_,
            core::FluentIconGlyph::ChevronLeft,
            can_left,
            hovered_ws_scroll_left_,
            drag_strip_scroll_dir_ < 0);
        draw_nav_btn(
            ws_scroll_right_btn_dip_,
            core::FluentIconGlyph::ChevronRight,
            can_right,
            hovered_ws_scroll_right_,
            drag_strip_scroll_dir_ > 0);

        // Clip regular desktop tiles strictly inside the horizontal scroll viewport
        dc->PushAxisAlignedClip(
            D2D1::RectF(
                ws_strip_viewport_dip_.left - 2.0f,
                ws_strip_viewport_dip_.top,
                ws_strip_viewport_dip_.right + 2.0f,
                ws_strip_viewport_dip_.bottom),
            D2D1_ANTIALIAS_MODE_ALIASED);

        for (size_t i = 0; i < ws_tiles_.size(); ++i) {
            const auto& tile = ws_tiles_[i];
            if (tile.is_new_button) {
                continue;
            }
            if (tile.tile_rect_dip.right < ws_strip_viewport_dip_.left - 6.0f ||
                tile.tile_rect_dip.left > ws_strip_viewport_dip_.right + 6.0f) {
                continue;
            }
            draw_ws_tile(i, tile);
        }
        dc->PopAxisAlignedClip();

        // Unified Modern Interactive Horizontal Scrollbar below viewport tiles
        if (HasWorkspaceStripScrollbar()) {
            ui::PaintContext sb_ctx{};
            sb_ctx.dc = dc;
            sb_ctx.brushes = ctx_.brushFontCache;
            sb_ctx.engine = ctx_.renderEngine;
            sb_ctx.dpi = dpi;
            sb_ctx.scale_factor = surface_.GetScaleFactor();
            sb_ctx.accumulated_opacity = 1.0f;

            const RectF sb_track = GetWorkspaceStripScrollbarTrackRect();
            const float viewport_w = sb_track.Width();
            const float content_w = viewport_w + ws_strip_max_scroll_x_dip_;
            ws_strip_scrollbar_.Paint(
                sb_ctx,
                sb_track,
                content_w,
                viewport_w,
                ws_strip_scroll_x_dip_,
                bottom_strip_rect_dip_.bottom,
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                36.0f);
        }

        // Draw pinned '+ New desktop' tile outside the scroll clip so it stays always reachable
        if (!ws_tiles_.empty() && ws_tiles_.back().is_new_button) {
            draw_ws_tile(ws_tiles_.size() - 1, ws_tiles_.back());
        }
    } else {
        for (size_t i = 0; i < ws_tiles_.size(); ++i) {
            draw_ws_tile(i, ws_tiles_[i]);
        }
    }

    // 3.5 Inline workspace rename input overlay (LiteUI InlineEditBox)
    if (IsRenamingWorkspace()) {
        ui::PaintContext paint_ctx{};
        paint_ctx.dc = dc;
        paint_ctx.brushes = ctx_.brushFontCache;
        paint_ctx.textures = ctx_.texturePool;
        paint_ctx.engine = ctx_.renderEngine;
        paint_ctx.dpi = dpi;
        paint_ctx.scale_factor = surface_.GetScaleFactor();
        paint_ctx.clip_rect_dip = RectF::FromXYWH(0.0f, 0.0f, size_dip.width, size_dip.height);
        paint_ctx.accumulated_opacity = 1.0f;
        rename_widget_host_.PaintTree(paint_ctx);
    }

    // 4. Floating drag ghost card
    if (is_dragging_card_ && dragging_hwnd_ != nullptr) {
        constexpr float kGhostW = 196.0f;
        constexpr float kGhostH = 44.0f;
        const RectF ghost_rc = RectF::FromXYWH(
            drag_cursor_dip_.x - kGhostW * 0.5f,
            drag_cursor_dip_.y - kGhostH * 0.5f,
            kGhostW,
            kGhostH);
        const D2D1_ROUNDED_RECT ghost_rr = D2D1::RoundedRect(
            D2D1::RectF(ghost_rc.left, ghost_rc.top, ghost_rc.right, ghost_rc.bottom),
            8.0f,
            8.0f);
        if (auto* bg = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BgElevated)) {
            dc->FillRoundedRectangle(ghost_rr, bg);
        }
        if (auto* acc = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Accent)) {
            dc->DrawRoundedRectangle(ghost_rr, acc, 2.0f);
        }
        if (auto* tp = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::TextPrimary)) {
            if (auto gl = ctx_.brushFontCache->CreateTextLayout(
                    dragging_title_,
                    core::TextFormatRole::Caption,
                    kGhostW - 24.0f,
                    24.0f,
                    true)) {
                dc->DrawTextLayout(D2D1::Point2F(ghost_rc.left + 12.0f, ghost_rc.top + 12.0f), gl.Get(), tp);
            }
        }
    }

    (void)surface_.EndDrawAndPresent(false);
    if (active_tile_overlay_index.has_value()) {
        PaintActiveWorkspaceTileOverlay(*active_tile_overlay_index, can_close_ws, is_dark_bg);
    } else {
        ws_thumb_compositor_.FlushPendingCommit(ctx_.renderEngine);
    }
    icon_cache_.ClearTransient();
}

void WorkspaceOverviewWindow::ActivateCard(size_t card_index) {
    if (card_index >= cards_.size() || workspace_manager_ == nullptr) {
        return;
    }
    const HWND target_hwnd = cards_[card_index].instance.hwnd;
    const uint32_t target_ws = preview_workspace_id_;

    SwitchToWorkspaceFromOverview(target_ws);

    if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
        workspace_manager_->EnsureWindowShownForActivation(target_hwnd);
        if (window_tracker_ != nullptr) {
            window_tracker_->ClearWindowFlash(target_hwnd);
        }
        (void)os::ShellHooks::ActivateWindowWithModalFallback(target_hwnd);
    }
}

void WorkspaceOverviewWindow::CloseCardWindow(size_t card_index) {
    if (card_index >= cards_.size()) {
        return;
    }
    const HWND target_hwnd = cards_[card_index].instance.hwnd;
    if (target_hwnd != nullptr && ::IsWindow(target_hwnd) && !::IsHungAppWindow(target_hwnd)) {
        // Post WM_SYSCOMMAND(SC_CLOSE) so apps handle standard close semantics without stealing focus.
        (void)os::uiaccess::PostMessageWithFallback(target_hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
    }
}

void WorkspaceOverviewWindow::ShowCardContextMenu(size_t card_index, PointI screen_pt) {
    if (card_index >= cards_.size() || workspace_manager_ == nullptr) {
        return;
    }
    const HWND target_hwnd = cards_[card_index].instance.hwnd;
    if (target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        return;
    }

    std::vector<ui::PopupMenuItem> items;

    // Move to workspace submenu
    ui::PopupMenuItem move_item{};
    move_item.label = std::wstring(Tr(StringId::WorkspaceMoveTo));
    move_item.icon = core::FluentIconGlyph::TaskView;
    const uint32_t current_home_ws = workspace_manager_->GetWindowWorkspaceId(target_hwnd);

    for (const auto& ws : workspace_manager_->GetWorkspaces()) {
        if (ws.id == current_home_ws) {
            continue;
        }
        ui::PopupMenuItem sub{};
        sub.label = ws.name;
        sub.icon = core::FluentIconGlyph::TaskView;
        const uint32_t dst_id = ws.id;
        sub.on_invoke = [this, target_hwnd, dst_id]() {
            if (workspace_manager_ != nullptr) {
                (void)workspace_manager_->MoveWindowToWorkspace(target_hwnd, dst_id);
            }
        };
        move_item.submenu_items.push_back(std::move(sub));
    }
    if (!move_item.submenu_items.empty()) {
        move_item.submenu_items.push_back(ui::PopupMenuItem::Separator());
    }
    if (workspace_manager_->GetWorkspaceCount() < WorkspaceManager::kMaxWorkspaces) {
        ui::PopupMenuItem new_sub{};
        new_sub.label = std::wstring(Tr(StringId::WorkspaceMoveToNew));
        new_sub.icon = core::FluentIconGlyph::Add;
        new_sub.on_invoke = [this, target_hwnd]() {
            if (workspace_manager_ != nullptr) {
                const uint32_t new_id = workspace_manager_->CreateWorkspace(false, false);
                if (new_id != 0) {
                    (void)workspace_manager_->MoveWindowToWorkspace(target_hwnd, new_id);
                }
            }
        };
        move_item.submenu_items.push_back(std::move(new_sub));
    }
    if (!move_item.submenu_items.empty()) {
        items.push_back(std::move(move_item));
    }

    const bool is_pinned = workspace_manager_->IsWindowPinnedAllWorkspaces(target_hwnd);
    ui::PopupMenuItem pin_item{};
    pin_item.label = std::wstring(Tr(StringId::WorkspacePinAllDesktops));
    pin_item.icon = core::FluentIconGlyph::Pin;
    pin_item.is_checked = is_pinned;
    pin_item.on_invoke = [this, target_hwnd]() {
        if (workspace_manager_ != nullptr) {
            (void)workspace_manager_->TogglePinWindowAllWorkspaces(target_hwnd);
        }
    };
    items.push_back(std::move(pin_item));

    items.push_back(ui::PopupMenuItem::Separator());

    ui::PopupMenuItem close_item{};
    close_item.label = std::wstring(TrZhEn(L"关闭窗口", L"Close window"));
    close_item.icon = core::FluentIconGlyph::Cancel;
    close_item.on_invoke = [target_hwnd]() {
        if (::IsWindow(target_hwnd) && !::IsHungAppWindow(target_hwnd)) {
            (void)os::uiaccess::PostMessageWithFallback(target_hwnd, WM_SYSCOMMAND, SC_CLOSE, 0);
        }
    };
    items.push_back(std::move(close_item));

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = screen_pt;
    placement.monitor = target_monitor_;
    placement.dismiss_other_flyouts = false;

    card_menu_open_ = true;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        GetHwnd(),
        placement,
        std::move(items),
        [this]() {
            card_menu_open_ = false;
            if (is_open_ && IsValid()) {
                const HWND fg = ::GetForegroundWindow();
                const HWND popup_hwnd = ui::PopupMenuWindow::Shared().GetHwnd();
                const bool still_ours =
                    (fg == nullptr) || (fg == GetHwnd()) ||
                    (popup_hwnd != nullptr && fg == popup_hwnd) ||
                    os::Win32Window::IsTaskbarWindowHandle(fg);
                if (still_ours) {
                    ForceActivateWindow();
                } else {
                    Dismiss();
                }
            }
        });
}

void WorkspaceOverviewWindow::ShowWorkspaceTileContextMenu(size_t tile_index, PointI screen_pt) {
    if (workspace_manager_ == nullptr || tile_index >= ws_tiles_.size()) {
        return;
    }
    const auto tile = ws_tiles_[tile_index];
    if (tile.is_new_button) {
        return;
    }

    const size_t ws_count = workspace_manager_->GetWorkspaceCount();
    const uint32_t ws_id = tile.workspace_id;

    std::vector<ui::PopupMenuItem> items;

    ui::PopupMenuItem rename_item{};
    rename_item.label = std::wstring(Tr(StringId::WorkspaceRename));
    rename_item.icon = core::FluentIconGlyph::Rename;
    rename_item.on_invoke = [this, ws_id]() {
        if (!is_open_) {
            return;
        }
        for (size_t idx = 0; idx < ws_tiles_.size(); ++idx) {
            if (!ws_tiles_[idx].is_new_button && ws_tiles_[idx].workspace_id == ws_id) {
                BeginRenameWorkspaceTile(idx);
                break;
            }
        }
    };
    items.push_back(std::move(rename_item));

    if (ws_count > 1) {
        if (tile_index > 0) {
            ui::PopupMenuItem left_item{};
            left_item.label = std::wstring(Tr(StringId::WorkspaceMoveLeft));
            left_item.icon = core::FluentIconGlyph::ChevronLeft;
            left_item.on_invoke = [this, ws_id]() {
                if (workspace_manager_ != nullptr) {
                    (void)workspace_manager_->MoveWorkspace(ws_id, -1);
                }
            };
            items.push_back(std::move(left_item));
        }
        if (tile_index + 1 < ws_count) {
            ui::PopupMenuItem right_item{};
            right_item.label = std::wstring(Tr(StringId::WorkspaceMoveRight));
            right_item.icon = core::FluentIconGlyph::ChevronRight;
            right_item.on_invoke = [this, ws_id]() {
                if (workspace_manager_ != nullptr) {
                    (void)workspace_manager_->MoveWorkspace(ws_id, +1);
                }
            };
            items.push_back(std::move(right_item));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem close_item{};
        close_item.label = std::wstring(Tr(StringId::WorkspaceCloseTooltip));
        close_item.icon = core::FluentIconGlyph::Cancel;
        close_item.on_invoke = [this, ws_id]() {
            if (workspace_manager_ != nullptr) {
                (void)workspace_manager_->CloseWorkspace(ws_id, false, false);
            }
        };
        items.push_back(std::move(close_item));

        ui::PopupMenuItem close_others_item{};
        close_others_item.label = std::wstring(Tr(StringId::WorkspaceCloseOtherDesktops));
        close_others_item.on_invoke = [this, ws_id]() {
            if (workspace_manager_ != nullptr) {
                (void)workspace_manager_->CloseOtherWorkspaces(ws_id, false, false);
            }
        };
        items.push_back(std::move(close_others_item));

        ui::PopupMenuItem close_right_item{};
        close_right_item.label = std::wstring(Tr(StringId::WorkspaceCloseRightDesktops));
        close_right_item.is_enabled = (tile_index + 1 < ws_count);
        close_right_item.on_invoke = [this, ws_id]() {
            if (workspace_manager_ != nullptr) {
                (void)workspace_manager_->CloseWorkspacesToRight(ws_id, false, false);
            }
        };
        items.push_back(std::move(close_right_item));
    }

    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = screen_pt;
    placement.monitor = target_monitor_;
    placement.dismiss_other_flyouts = false;

    card_menu_open_ = true;
    (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
        GetHwnd(),
        placement,
        std::move(items),
        [this]() {
            card_menu_open_ = false;
            if (is_open_ && IsValid() && !IsRenamingWorkspace()) {
                const HWND fg = ::GetForegroundWindow();
                const HWND popup_hwnd = ui::PopupMenuWindow::Shared().GetHwnd();
                const bool still_ours =
                    (fg == nullptr) || (fg == GetHwnd()) ||
                    (popup_hwnd != nullptr && fg == popup_hwnd) ||
                    os::Win32Window::IsTaskbarWindowHandle(fg);
                if (still_ours) {
                    ForceActivateWindow();
                } else {
                    Dismiss();
                }
            }
        });
}

bool WorkspaceOverviewWindow::IsRenamingWorkspace() const noexcept {
    return rename_workspace_id_ != 0 && rename_edit_box_ != nullptr && rename_edit_box_->IsVisible();
}

void WorkspaceOverviewWindow::EnsureRenameEditBox() {
    if (!IsValid() || !surface_.IsValid()) {
        return;
    }
    if (!rename_root_widget_) {
        rename_root_widget_ = std::make_shared<ui::Widget>();
        rename_root_widget_->SetHitTestVisible(false);
    }
    if (!rename_edit_box_) {
        rename_edit_box_ = std::make_shared<ui::InlineEditBox>();
        rename_edit_box_->SetVisible(false);
        rename_edit_box_->SetTextFormatRole(core::TextFormatRole::Caption);
        rename_edit_box_->SetWordWrap(false);
        rename_edit_box_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rename_edit_box_->SetCornerRadius(4.0f);
        rename_edit_box_->MutableLayoutConstraint().padding = ThicknessF{6.0f, 2.0f};
        rename_edit_box_->MutableLayoutConstraint().min_height_dip = 24.0f;
        rename_edit_box_->SetMaxLength(48);
        rename_edit_box_->SetCommitOnFocusLost(true);
        rename_edit_box_->SetCancelOnFocusLost(false);
        rename_edit_box_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
            EndRenameWorkspaceTile(true);
        });
        rename_edit_box_->SetOnCancel([this](ui::InlineEditBox*) {
            EndRenameWorkspaceTile(false);
        });
        rename_root_widget_->AddChild(rename_edit_box_);
    }

    rename_widget_host_.SetInternalTooltipEnabled(false);
    rename_widget_host_.BindWindowAndSurface(
        GetHwnd(),
        &surface_,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    rename_widget_host_.SetDpi(surface_.GetDpi());
    rename_widget_host_.SetInvalidateCallback([this](const RectF&) {
        if (IsValid() && is_open_) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });
    if (rename_widget_host_.GetRootWidget() != rename_root_widget_.get()) {
        rename_widget_host_.SetRootWidget(rename_root_widget_);
    }
}

RectF WorkspaceOverviewWindow::ComputeRenameEditRectDip(const WorkspaceTile& tile) const noexcept {
    const float raw_l = tile.label_rect_dip.left - 4.0f;
    const float raw_r = tile.label_rect_dip.right + 4.0f;
    const float clamped_l = ws_strip_overflow_
        ? (std::max)(raw_l, ws_strip_viewport_dip_.left - 2.0f)
        : raw_l;
    const float clamped_r = ws_strip_overflow_
        ? (std::min)(raw_r, ws_strip_viewport_dip_.right + 2.0f)
        : raw_r;
    const float edit_w = clamped_r - clamped_l;
    if (edit_w < 48.0f) {
        return RectF{};
    }
    const float edit_h = (std::max)(26.0f, tile.label_rect_dip.Height());
    const float edit_top = tile.label_rect_dip.top + (tile.label_rect_dip.Height() - edit_h) * 0.5f;
    return RectF::FromXYWH(clamped_l, edit_top, edit_w, edit_h);
}

void WorkspaceOverviewWindow::SyncRenameEditBoxGeometry() noexcept {
    if (!IsRenamingWorkspace() || !rename_root_widget_ || !surface_.IsValid()) {
        return;
    }
    const SizeF size_dip = surface_.GetSizeDip();
    rename_widget_host_.SetDpi(surface_.GetDpi());
    rename_root_widget_->SetBounds(RectF::FromXYWH(0.0f, 0.0f, size_dip.width, size_dip.height));

    bool found_tile = false;
    for (const auto& tile : ws_tiles_) {
        if (!tile.is_new_button && tile.workspace_id == rename_workspace_id_) {
            const RectF edit_rc = ComputeRenameEditRectDip(tile);
            if (!edit_rc.IsEmpty()) {
                rename_edit_box_->Arrange(edit_rc);
                found_tile = true;
            }
            break;
        }
    }
    if (!found_tile) {
        EndRenameWorkspaceTile(true, false);
    }
}

void WorkspaceOverviewWindow::BeginRenameWorkspaceTile(size_t tile_index) {
    EndRenameWorkspaceTile(false, false);
    if (!is_open_ || !IsValid() || !surface_.IsValid() || tile_index >= ws_tiles_.size()) {
        return;
    }
    if (ws_tiles_[tile_index].is_new_button) {
        return;
    }

    const uint32_t target_ws_id = ws_tiles_[tile_index].workspace_id;
    EnsureWorkspaceTileVisible(target_ws_id);
    const auto& tile = ws_tiles_[tile_index];
    const RectF edit_rc = ComputeRenameEditRectDip(tile);
    if (edit_rc.IsEmpty()) {
        return;
    }

    EnsureRenameEditBox();
    if (!rename_edit_box_ || !rename_root_widget_) {
        return;
    }

    const SizeF size_dip = surface_.GetSizeDip();
    rename_root_widget_->SetBounds(RectF::FromXYWH(0.0f, 0.0f, size_dip.width, size_dip.height));
    rename_edit_box_->Arrange(edit_rc);

    rename_workspace_id_ = target_ws_id;
    rename_edit_box_->CancelActiveImeComposition();
    rename_edit_box_->ClearUndoHistory();
    rename_edit_box_->SetText(tile.name, false);
    rename_edit_box_->SelectAll();
    rename_edit_box_->SetVisible(true);

    if (::GetForegroundWindow() == GetHwnd() && ::GetFocus() != GetHwnd()) {
        ::SetFocus(GetHwnd());
    }
    rename_widget_host_.SetFocusedWidget(rename_edit_box_.get(), false);
    PaintFrame();
}

void WorkspaceOverviewWindow::EndRenameWorkspaceTile(bool commit, bool repaint_after) noexcept {
    if (!IsRenamingWorkspace() || rename_committing_) {
        return;
    }
    rename_committing_ = true;

    const uint32_t ws_id = rename_workspace_id_;
    std::wstring text;
    if (commit && rename_edit_box_) {
        text = rename_edit_box_->GetText();
        while (!text.empty() && (text.front() == L' ' || text.front() == L'\t')) {
            text.erase(text.begin());
        }
        while (!text.empty() && (text.back() == L' ' || text.back() == L'\t')) {
            text.pop_back();
        }
    }

    rename_workspace_id_ = 0;
    if (rename_edit_box_) {
        rename_edit_box_->CancelActiveImeComposition();
        rename_edit_box_->SetVisible(false);
    }
    rename_widget_host_.SetFocusedWidget(nullptr);
    rename_widget_host_.ResetPointerState(true);

    rename_committing_ = false;

    if (commit && !text.empty() && workspace_manager_ != nullptr && ws_id != 0) {
        (void)workspace_manager_->RenameWorkspace(ws_id, std::move(text));
    } else if (repaint_after && is_open_) {
        PaintFrame();
    }
}

void WorkspaceOverviewWindow::EnsureWallpaperThumbLoaded() {
    core::WallpaperMode wp_mode = core::WallpaperMode::Image;
    std::wstring wp_path;
    ColorRgba fallback_col{0.12f, 0.14f, 0.20f, 1.0f};

    bool is_portrait_monitor = false;
    float actual_aspect = 16.0f / 9.0f;
    if (!target_bounds_px_.IsEmpty() && target_bounds_px_.Width() > 0 && target_bounds_px_.Height() > 0) {
        const float mw = static_cast<float>(target_bounds_px_.Width());
        const float mh = static_cast<float>(target_bounds_px_.Height());
        is_portrait_monitor = (mh > mw);
        const float long_side = (std::max)(mw, mh);
        const float short_side = (std::min)(mw, mh);
        const float land_aspect = std::clamp(long_side / short_side, 1.25f, 2.40f);
        actual_aspect = is_portrait_monitor ? (1.0f / land_aspect) : land_aspect;
    } else {
        const auto orient = core::QueryMonitorOrientationAspect(target_monitor_);
        is_portrait_monitor = orient.is_portrait;
        actual_aspect = orient.actual_aspect;
    }

    const float tile_h_dip = is_portrait_monitor ? 108.0f : kWsTileHeightDip;
    const float tile_w_dip = is_portrait_monitor
        ? std::clamp(std::round(tile_h_dip * actual_aspect), 60.0f, 96.0f)
        : std::clamp(std::round(tile_h_dip * actual_aspect), 124.0f, 198.0f);
    const uint32_t target_w = std::max<uint32_t>(96u, static_cast<uint32_t>(std::lround(tile_w_dip * 2.0f)));
    const uint32_t target_h = std::max<uint32_t>(96u, static_cast<uint32_t>(std::lround(tile_h_dip * 2.0f)));
    constexpr float kTileRadiusPx = 16.0f;
    wallpaper_thumb_target_w_ = target_w;
    wallpaper_thumb_target_h_ = target_h;

    if (ctx_.configCenter != nullptr) {
        const auto theme_cfg = ctx_.configCenter->GetThemeConfig();
        wp_mode = theme_cfg.wallpaper.GetModeEnum();
        fallback_col = theme_cfg.wallpaper.fallback_solid_color;
        if (is_portrait_monitor && !theme_cfg.wallpaper.wallpaper_portrait.empty()) {
            wp_path = theme_cfg.wallpaper.wallpaper_portrait;
        } else {
            wp_path = theme_cfg.wallpaper.wallpaper_landscape;
        }
    }
    if (wp_mode == core::WallpaperMode::Image && wp_path.empty() && ctx_.themeManager != nullptr) {
        const auto resolved = ctx_.themeManager->GetResolvedTheme();
        wp_path = (is_portrait_monitor && !resolved.portrait_wallpaper_path.empty())
            ? resolved.portrait_wallpaper_path
            : resolved.landscape_wallpaper_path;
    }
    if (wp_mode == core::WallpaperMode::Image && wp_path.empty()) {
        wchar_t sys_wp[MAX_PATH]{};
        if (::SystemParametersInfoW(SPI_GETDESKWALLPAPER, MAX_PATH, sys_wp, 0) != FALSE && sys_wp[0] != L'\0') {
            wp_path = sys_wp;
        }
    }

    wallpaper_fallback_color_ = fallback_col;

    if (wp_mode == core::WallpaperMode::Solid || wp_path.empty()) {
        ++wallpaper_thumb_seq_;
        shared_wallpaper_snap_.reset();
        wallpaper_thumb_is_solid_ = true;
        wallpaper_thumb_loading_ = false;
        wallpaper_thumb_key_ = L"solid";
        wallpaper_thumb_bitmap_.Reset();
        wallpaper_thumb_pixels_.clear();
        wallpaper_thumb_pixels_.shrink_to_fit();
        wallpaper_thumb_w_ = 0;
        wallpaper_thumb_h_ = 0;
        wallpaper_bg_bitmap_.Reset();
        wallpaper_bg_pixels_.clear();
        wallpaper_bg_pixels_.shrink_to_fit();
        wallpaper_bg_w_ = 0;
        wallpaper_bg_h_ = 0;
        return;
    }

    const std::wstring desired_key = std::format(L"{}|{}x{}", wp_path, target_w, target_h);

    // 1. Prefer the shared resident DesktopWallpaperThumbCache (zero private CPU copy, 0ms cold start).
    if (ctx_.themeManager != nullptr) {
        if (auto snap = ctx_.themeManager->GetDesktopWallpaperThumb();
            snap && snap->mode == core::WallpaperMode::Image &&
            ::_wcsicmp(snap->path.c_str(), wp_path.c_str()) == 0) {
            if (snap->failed) {
                ++wallpaper_thumb_seq_;
                shared_wallpaper_snap_ = std::move(snap);
                wallpaper_thumb_is_solid_ = true;
                wallpaper_thumb_loading_ = false;
                wallpaper_thumb_key_ = desired_key;
                wallpaper_thumb_bitmap_.Reset();
                wallpaper_thumb_pixels_.clear();
                wallpaper_thumb_pixels_.shrink_to_fit();
                wallpaper_thumb_w_ = 0;
                wallpaper_thumb_h_ = 0;
                wallpaper_bg_bitmap_.Reset();
                wallpaper_bg_pixels_.clear();
                wallpaper_bg_pixels_.shrink_to_fit();
                wallpaper_bg_w_ = 0;
                wallpaper_bg_h_ = 0;
                return;
            }
            if (!snap->bg_pixels.empty()) {
                const bool snap_changed =
                    (shared_wallpaper_snap_ != snap) ||
                    (::_wcsicmp(wallpaper_thumb_key_.c_str(), desired_key.c_str()) != 0) ||
                    wallpaper_thumb_is_solid_;
                const bool snap_orient_matches =
                    !snap->main_pixels.empty() &&
                    snap->main_w > 0u && snap->main_h > 0u &&
                    ((snap->main_h > snap->main_w) == is_portrait_monitor);
                const bool can_derive_tile_from_snap =
                    (snap->fit_mode == core::WallpaperFitMode::Fill && snap_orient_matches);

                if (can_derive_tile_from_snap) {
                    if (!snap_changed && !wallpaper_thumb_loading_) {
                        return;
                    }
                    ++wallpaper_thumb_seq_;
                    shared_wallpaper_snap_ = std::move(snap);
                    wallpaper_thumb_key_ = desired_key;
                    wallpaper_thumb_is_solid_ = false;
                    wallpaper_thumb_loading_ = false;
                    wallpaper_thumb_bitmap_.Reset();
                    wallpaper_bg_bitmap_.Reset();
                    wallpaper_thumb_pixels_.clear();
                    wallpaper_thumb_pixels_.shrink_to_fit();
                    wallpaper_thumb_w_ = 0;
                    wallpaper_thumb_h_ = 0;
                    wallpaper_bg_pixels_.clear();
                    wallpaper_bg_pixels_.shrink_to_fit();
                    wallpaper_bg_w_ = 0;
                    wallpaper_bg_h_ = 0;
                    return;
                }

                // Non-Fill desktop mode or secondary monitor with opposite orientation:
                // reuse shared blurred backdrop immediately, and decode only the monitor-aspect Fill tile.
                if (shared_wallpaper_snap_ != snap) {
                    shared_wallpaper_snap_ = snap;
                    wallpaper_bg_bitmap_.Reset();
                    wallpaper_bg_pixels_.clear();
                    wallpaper_bg_pixels_.shrink_to_fit();
                    wallpaper_bg_w_ = 0;
                    wallpaper_bg_h_ = 0;
                }
                if (::_wcsicmp(wallpaper_thumb_key_.c_str(), desired_key.c_str()) == 0 &&
                    !wallpaper_thumb_is_solid_ &&
                    (!wallpaper_thumb_pixels_.empty() || wallpaper_thumb_loading_)) {
                    return;
                }

                wallpaper_thumb_key_ = desired_key;
                wallpaper_thumb_is_solid_ = false;
                wallpaper_thumb_loading_ = true;
                const uint64_t req_seq = ++wallpaper_thumb_seq_;
                if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
                    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
                    auto* bus = ctx_.eventBus;
                    ctx_.threadPool->SubmitMta(
                        [this, weak_alive, bus, req_seq, path = wp_path, fallback_col, target_w, target_h]() {
                            std::vector<uint8_t> tile = core::DecodeWallpaperThumbPbgra(
                                path, target_w, target_h, core::WallpaperFitMode::Fill, fallback_col);
                            if (!tile.empty()) {
                                core::BakeRoundedCornersAndBezelPbgra(tile, target_w, target_h, kTileRadiusPx, false);
                            }
                            bus->PostCallbackToMainThread(
                                [this, weak_alive, req_seq, target_w, target_h, tile = std::move(tile)]() mutable {
                                    auto guard = weak_alive.lock();
                                    if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                                        req_seq != wallpaper_thumb_seq_) {
                                        return;
                                    }
                                    wallpaper_thumb_loading_ = false;
                                    wallpaper_thumb_bitmap_.Reset();
                                    if (!tile.empty()) {
                                        wallpaper_thumb_pixels_ = std::move(tile);
                                        wallpaper_thumb_w_ = target_w;
                                        wallpaper_thumb_h_ = target_h;
                                    } else {
                                        wallpaper_thumb_pixels_.clear();
                                        wallpaper_thumb_w_ = 0;
                                        wallpaper_thumb_h_ = 0;
                                    }
                                    if (is_open_) {
                                        PaintFrame();
                                    }
                                });
                        });
                }
                return;
            }
        }

        // If the shared cache is already decoding this exact wallpaper path & orientation, wait for
        // DesktopWallpaperThumbUpdatedEvent instead of firing a duplicate WIC decode.
        if (ctx_.themeManager->IsDesktopWallpaperThumbPendingForPathAndOrientation(wp_path, is_portrait_monitor)) {
            wallpaper_thumb_key_ = desired_key;
            wallpaper_thumb_is_solid_ = false;
            wallpaper_thumb_loading_ = true;
            return;
        }
    }

    // 2. Fallback path (e.g. secondary monitor with different orientation/wallpaper than primary).
    if (::_wcsicmp(wallpaper_thumb_key_.c_str(), desired_key.c_str()) == 0 &&
        !wallpaper_thumb_is_solid_ &&
        ((!wallpaper_thumb_pixels_.empty() && !wallpaper_bg_pixels_.empty()) || wallpaper_thumb_loading_)) {
        return;
    }

    shared_wallpaper_snap_.reset();
    wallpaper_thumb_key_ = desired_key;
    wallpaper_thumb_is_solid_ = false;
    wallpaper_thumb_loading_ = true;
    const uint64_t req_seq = ++wallpaper_thumb_seq_;

    if (ctx_.threadPool != nullptr && ctx_.eventBus != nullptr && alive_token_) {
        std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
        auto* bus = ctx_.eventBus;
        ctx_.threadPool->SubmitMta(
            [this, weak_alive, bus, req_seq, path = wp_path, fallback_col, target_w, target_h]() {
                std::vector<uint8_t> tile_pixels;
                std::vector<uint8_t> bg_pixels;
                uint32_t bg_w = 0u;
                uint32_t bg_h = 0u;
                const bool ok = core::DecodeWallpaperThumbAndBackdropPbgra(
                    path,
                    target_w,
                    target_h,
                    core::WallpaperFitMode::Fill,
                    fallback_col,
                    &tile_pixels,
                    &bg_pixels,
                    &bg_w,
                    &bg_h);
                if (ok && !tile_pixels.empty()) {
                    core::BakeRoundedCornersAndBezelPbgra(tile_pixels, target_w, target_h, kTileRadiusPx, false);
                } else {
                    tile_pixels.clear();
                    bg_pixels.clear();
                    bg_w = 0u;
                    bg_h = 0u;
                }
                bus->PostCallbackToMainThread(
                    [this,
                     weak_alive,
                     req_seq,
                     target_w,
                     target_h,
                     tile_pixels = std::move(tile_pixels),
                     bg_pixels = std::move(bg_pixels),
                     bg_w,
                     bg_h]() mutable {
                        auto guard = weak_alive.lock();
                        if (!guard || !guard->alive.load(std::memory_order_acquire) ||
                            req_seq != wallpaper_thumb_seq_) {
                            return;
                        }
                        wallpaper_thumb_loading_ = false;
                        wallpaper_thumb_bitmap_.Reset();
                        wallpaper_bg_bitmap_.Reset();
                        if (!tile_pixels.empty()) {
                            wallpaper_thumb_pixels_ = std::move(tile_pixels);
                            wallpaper_thumb_w_ = target_w;
                            wallpaper_thumb_h_ = target_h;
                            wallpaper_bg_pixels_ = std::move(bg_pixels);
                            wallpaper_bg_w_ = bg_w;
                            wallpaper_bg_h_ = bg_h;
                        } else {
                            wallpaper_thumb_is_solid_ = true;
                            wallpaper_thumb_pixels_.clear();
                            wallpaper_thumb_w_ = 0;
                            wallpaper_thumb_h_ = 0;
                            wallpaper_bg_pixels_.clear();
                            wallpaper_bg_w_ = 0;
                            wallpaper_bg_h_ = 0;
                        }
                        if (is_open_) {
                            PaintFrame();
                        }
                    });
            });
    }
}

ID2D1Bitmap1* WorkspaceOverviewWindow::ResolveWallpaperThumbBitmap() {
    if (wallpaper_thumb_is_solid_ || !ctx_.renderEngine) {
        return nullptr;
    }
    if (wallpaper_thumb_bitmap_) {
        return wallpaper_thumb_bitmap_.Get();
    }
    if (!wallpaper_thumb_pixels_.empty() && wallpaper_thumb_w_ > 0u && wallpaper_thumb_h_ > 0u) {
        auto res = ctx_.renderEngine->CreateBitmapFromMemory(
            wallpaper_thumb_w_,
            wallpaper_thumb_h_,
            wallpaper_thumb_w_ * 4u,
            wallpaper_thumb_pixels_.data());
        if (res.IsOk()) {
            wallpaper_thumb_bitmap_ = res.Value();
            return wallpaper_thumb_bitmap_.Get();
        }
        return nullptr;
    }
    if (shared_wallpaper_snap_ &&
        !shared_wallpaper_snap_->failed &&
        shared_wallpaper_snap_->fit_mode == core::WallpaperFitMode::Fill &&
        !shared_wallpaper_snap_->main_pixels.empty() &&
        shared_wallpaper_snap_->main_w > 0u &&
        shared_wallpaper_snap_->main_h > 0u) {
        const uint32_t dst_w = (wallpaper_thumb_target_w_ > 0u) ? wallpaper_thumb_target_w_ : 320u;
        const uint32_t dst_h = (wallpaper_thumb_target_h_ > 0u) ? wallpaper_thumb_target_h_ : 180u;
        std::vector<uint8_t> tile = core::CropAndScalePbgra(
            shared_wallpaper_snap_->main_pixels,
            shared_wallpaper_snap_->main_w,
            shared_wallpaper_snap_->main_h,
            dst_w,
            dst_h);
        if (!tile.empty()) {
            core::BakeRoundedCornersAndBezelPbgra(tile, dst_w, dst_h, 16.0f, false);
            auto res = ctx_.renderEngine->CreateBitmapFromMemory(
                dst_w, dst_h, dst_w * 4u, tile.data());
            if (res.IsOk()) {
                wallpaper_thumb_bitmap_ = res.Value();
                return wallpaper_thumb_bitmap_.Get();
            }
        }
    }
    return nullptr;
}

ID2D1Bitmap1* WorkspaceOverviewWindow::ResolveWallpaperBgBitmap() {
    if (wallpaper_thumb_is_solid_ || !ctx_.renderEngine) {
        return nullptr;
    }
    if (wallpaper_bg_bitmap_) {
        return wallpaper_bg_bitmap_.Get();
    }
    if (shared_wallpaper_snap_ &&
        !shared_wallpaper_snap_->failed &&
        !shared_wallpaper_snap_->bg_pixels.empty() &&
        shared_wallpaper_snap_->bg_w > 0u &&
        shared_wallpaper_snap_->bg_h > 0u) {
        auto res = ctx_.renderEngine->CreateBitmapFromMemory(
            shared_wallpaper_snap_->bg_w,
            shared_wallpaper_snap_->bg_h,
            shared_wallpaper_snap_->bg_w * 4u,
            shared_wallpaper_snap_->bg_pixels.data());
        if (res.IsOk()) {
            wallpaper_bg_bitmap_ = res.Value();
            return wallpaper_bg_bitmap_.Get();
        }
        return nullptr;
    }
    if (!wallpaper_bg_pixels_.empty() && wallpaper_bg_w_ > 0u && wallpaper_bg_h_ > 0u) {
        auto res = ctx_.renderEngine->CreateBitmapFromMemory(
            wallpaper_bg_w_,
            wallpaper_bg_h_,
            wallpaper_bg_w_ * 4u,
            wallpaper_bg_pixels_.data());
        if (res.IsOk()) {
            wallpaper_bg_bitmap_ = res.Value();
            return wallpaper_bg_bitmap_.Get();
        }
    }
    return nullptr;
}

bool WorkspaceOverviewWindow::CompleteCardDrop(HWND dragged_hwnd, PointF drop_local_dip) {
    if (workspace_manager_ == nullptr || dragged_hwnd == nullptr || !::IsWindow(dragged_hwnd)) {
        return false;
    }
    bool on_close = false;
    auto hit_tile = HitTestWorkspaceTile(drop_local_dip, &on_close);
    if (!hit_tile.has_value() || *hit_tile >= ws_tiles_.size()) {
        return false;
    }
    const auto tile = ws_tiles_[*hit_tile];
    if (tile.is_new_button) {
        const uint32_t new_id = workspace_manager_->CreateWorkspace(false, false);
        if (new_id != 0) {
            (void)workspace_manager_->MoveWindowToWorkspace(dragged_hwnd, new_id);
            EnsureWorkspaceTileVisible(new_id);
            return true;
        }
        return false;
    }
    return workspace_manager_->MoveWindowToWorkspace(dragged_hwnd, tile.workspace_id);
}

std::optional<size_t> WorkspaceOverviewWindow::HitTestWindowCard(
    PointF local_dip,
    bool* out_on_close_btn) const noexcept {
    if (out_on_close_btn) {
        *out_on_close_btn = false;
    }
    if (!PointInRectF(grid_viewport_dip_, local_dip)) {
        return std::nullopt;
    }
    const auto [first_visible_idx, end_visible_idx] = GetVisibleCardIndexRange();
    for (size_t i = first_visible_idx; i < end_visible_idx; ++i) {
        if (PointInRectF(cards_[i].card_rect_dip, local_dip)) {
            if (out_on_close_btn) {
                *out_on_close_btn = PointInRectF(cards_[i].close_btn_rect_dip, local_dip);
            }
            return i;
        }
    }
    return std::nullopt;
}

std::optional<size_t> WorkspaceOverviewWindow::HitTestWorkspaceTile(
    PointF local_dip,
    bool* out_on_close_btn,
    bool* out_on_label) const noexcept {
    if (out_on_close_btn) {
        *out_on_close_btn = false;
    }
    if (out_on_label) {
        *out_on_label = false;
    }
    // Pinned '+ New desktop' tile lives outside the horizontal scroll viewport in overflow mode.
    if (ws_strip_overflow_ && !ws_tiles_.empty() && ws_tiles_.back().is_new_button) {
        const size_t add_idx = ws_tiles_.size() - 1;
        if (PointInRectF(ws_tiles_[add_idx].tile_rect_dip, local_dip)) {
            return add_idx;
        }
    }
    if (ws_strip_overflow_ && !PointInRectF(ws_strip_viewport_dip_, local_dip)) {
        return std::nullopt;
    }
    for (size_t i = 0; i < ws_tiles_.size(); ++i) {
        if (ws_strip_overflow_ && ws_tiles_[i].is_new_button) {
            continue;
        }
        if (!ws_tiles_[i].is_new_button && PointInRectF(ws_tiles_[i].label_rect_dip, local_dip)) {
            if (out_on_label) {
                *out_on_label = true;
            }
            return i;
        }
        if (PointInRectF(ws_tiles_[i].tile_rect_dip, local_dip)) {
            if (out_on_close_btn && !ws_tiles_[i].is_new_button &&
                workspace_manager_ != nullptr && workspace_manager_->GetWorkspaceCount() > 1) {
                *out_on_close_btn = PointInRectF(ws_tiles_[i].close_btn_rect_dip, local_dip);
            }
            return i;
        }
    }
    return std::nullopt;
}

ID2D1Bitmap1* WorkspaceOverviewWindow::ResolveCardIconBitmap(
    const TrackedWindowInstance& inst,
    uint32_t dpi,
    float desired_dip) {
    const auto lifetime = alive_token_;
    return icon_cache_.ResolveCardIconBitmap(
        ctx_,
        inst,
        dpi,
        desired_dip,
        [this, lifetime]() {
            if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                is_open_ && IsValid()) {
                PaintFrame();
            }
        },
        kMaxIconCacheEntries);
}

std::optional<LRESULT> WorkspaceOverviewWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (!is_open_) {
        return Win32Window::HandleMessage(msg, wparam, lparam);
    }

    switch (msg) {
        case WM_ACTIVATE: {
            if (LOWORD(wparam) == WA_INACTIVE && !is_showing_ && !card_menu_open_ &&
                !ui::PopupMenuWindow::Shared().IsMenuOpen()) {
                // Ignore stale queued WA_INACTIVE if we are still the active foreground window
                // (e.g. cross-thread AttachThreadInput artifact with multi-threaded apps).
                const HWND cur_fg = ::GetForegroundWindow();
                if (cur_fg == GetHwnd()) {
                    return 0;
                }
                const HWND newly_active = reinterpret_cast<HWND>(lparam);
                if (newly_active != nullptr &&
                    (newly_active == GetHwnd() ||
                     ::GetWindow(newly_active, GW_OWNER) == GetHwnd() ||
                     os::Win32Window::IsTaskbarWindowHandle(newly_active))) {
                    return 0;
                }
                if (IsRenamingWorkspace()) {
                    EndRenameWorkspaceTile(true, false);
                }
                last_deactivate_tick_ms_ = ::GetTickCount64();
                ::GetCursorPos(&last_deactivate_cursor_pt_);
                last_deactivate_monitor_ = target_monitor_;
                Dismiss();
            }
            return 0;
        }

        case WM_KILLFOCUS:
        case WM_CANCELMODE: {
            if (IsRenamingWorkspace()) {
                (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
            }
            break;
        }

        case WM_SETCURSOR: {
            if (IsRenamingWorkspace() && LOWORD(lparam) == HTCLIENT &&
                (rename_widget_host_.GetCapturedWidget() != nullptr ||
                 rename_widget_host_.GetHoveredWidget() != nullptr)) {
                if (auto res = rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
                    return *res;
                }
            }
            break;
        }

        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION: {
            if (IsRenamingWorkspace()) {
                if (auto res = rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
                    return *res;
                }
            }
            break;
        }

        case WM_KEYDOWN: {
            if (IsRenamingWorkspace()) {
                (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                return 0;
            }
            const uint32_t vk = static_cast<uint32_t>(wparam);
            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;

            if (vk == VK_ESCAPE) {
                Dismiss();
                return 0;
            }
            if (ctrl && (vk == VK_LEFT || vk == VK_RIGHT) && workspace_manager_ != nullptr) {
                const auto& wss = workspace_manager_->GetWorkspaces();
                for (size_t i = 0; i < wss.size(); ++i) {
                    if (wss[i].id == preview_workspace_id_) {
                        const int64_t nxt = static_cast<int64_t>(i) + ((vk == VK_RIGHT) ? 1 : -1);
                        if (nxt >= 0 && nxt < static_cast<int64_t>(wss.size())) {
                            SetPreviewWorkspace(wss[static_cast<size_t>(nxt)].id);
                        }
                        break;
                    }
                }
                return 0;
            }
            if (!cards_.empty()) {
                size_t sel = selected_card_index_.value_or(0);
                auto apply_selection = [&](size_t next_sel) {
                    selected_card_index_ = next_sel;
                    if (EnsureSelectedCardVisible()) {
                        RecalculateWindowCardRects();
                        SyncVisibleDwmThumbnails();
                    }
                    PaintFrame();
                };
                if (vk == VK_LEFT && sel > 0) {
                    apply_selection(sel - 1);
                } else if (vk == VK_RIGHT && sel + 1 < cards_.size()) {
                    apply_selection(sel + 1);
                } else if (vk == VK_UP && cards_[sel].row_index > 0) {
                    const size_t target_row = cards_[sel].row_index - 1;
                    const float cx = (cards_[sel].card_rect_dip.left + cards_[sel].card_rect_dip.right) * 0.5f;
                    size_t best = rows_[target_row].start_index;
                    float best_d = 1e9f;
                    for (size_t k = 0; k < rows_[target_row].count; ++k) {
                        const size_t ci = rows_[target_row].start_index + k;
                        const float d = std::abs(((cards_[ci].card_rect_dip.left + cards_[ci].card_rect_dip.right) * 0.5f) - cx);
                        if (d < best_d) {
                            best_d = d;
                            best = ci;
                        }
                    }
                    apply_selection(best);
                } else if (vk == VK_DOWN && cards_[sel].row_index + 1 < rows_.size()) {
                    const size_t target_row = cards_[sel].row_index + 1;
                    const float cx = (cards_[sel].card_rect_dip.left + cards_[sel].card_rect_dip.right) * 0.5f;
                    size_t best = rows_[target_row].start_index;
                    float best_d = 1e9f;
                    for (size_t k = 0; k < rows_[target_row].count; ++k) {
                        const size_t ci = rows_[target_row].start_index + k;
                        const float d = std::abs(((cards_[ci].card_rect_dip.left + cards_[ci].card_rect_dip.right) * 0.5f) - cx);
                        if (d < best_d) {
                            best_d = d;
                            best = ci;
                        }
                    }
                    apply_selection(best);
                } else if (vk == VK_RETURN) {
                    ActivateCard(sel);
                } else if (vk == VK_DELETE) {
                    CloseCardWindow(sel);
                }
            } else if (vk == VK_RETURN && workspace_manager_ != nullptr) {
                SwitchToWorkspaceFromOverview(preview_workspace_id_);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int16_t delta = GET_WHEEL_DELTA_WPARAM(wparam);
            POINT cur_pt{};
            ::GetCursorPos(&cur_pt);
            ::ScreenToClient(GetHwnd(), &cur_pt);
            const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
            const PointF pt{
                static_cast<float>(cur_pt.x) / scale,
                static_cast<float>(cur_pt.y) / scale,
            };

            if (grid_scrollbar_.dragging || ws_strip_scrollbar_.dragging) {
                return 0;
            }
            if (IsRenamingWorkspace() && PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                return 0;
            }

            if (ws_strip_overflow_ && PointInRectF(bottom_strip_rect_dip_, pt)) {
                const float step = (ws_strip_tile_w_dip_ + kWsTileGapDip) * 0.75f;
                if (ScrollWorkspaceStripBy(-(static_cast<float>(delta) / 120.0f) * step)) {
                    bool on_ws_close = false;
                    bool on_ws_label = false;
                    hovered_ws_tile_index_ = HitTestWorkspaceTile(pt, &on_ws_close, &on_ws_label);
                    hovered_ws_tile_close_ = on_ws_close;
                    hovered_ws_tile_label_ = on_ws_label;
                    PaintFrame();
                }
                return 0;
            }
            if (max_top_row_ > 0 && delta != 0) {
                if ((delta > 0 && grid_wheel_accum_ < 0) || (delta < 0 && grid_wheel_accum_ > 0)) {
                    grid_wheel_accum_ = 0;
                }
                grid_wheel_accum_ += static_cast<int>(delta);
                const int notches = grid_wheel_accum_ / WHEEL_DELTA;
                if (notches != 0) {
                    grid_wheel_accum_ -= notches * WHEEL_DELTA;
                    const int64_t raw_next = static_cast<int64_t>(top_visible_row_) - static_cast<int64_t>(notches);
                    const size_t next_top = static_cast<size_t>(
                        std::clamp<int64_t>(raw_next, 0, static_cast<int64_t>(max_top_row_)));
                    if (next_top != top_visible_row_) {
                        top_visible_row_ = next_top;
                        RecalculateWindowCardRects();
                        bool on_card_close = false;
                        hovered_card_index_ = HitTestWindowCard(pt, &on_card_close);
                        hovered_card_close_ = on_card_close;
                        SyncVisibleDwmThumbnails();
                        PaintFrame();
                    }
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            if (!mouse_tracking_active_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = GetHwnd();
                mouse_tracking_active_ = (::TrackMouseEvent(&tme) != FALSE);
            }

            const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
            const PointF pt{
                static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
            };

            if (IsRenamingWorkspace()) {
                if (rename_widget_host_.GetCapturedWidget() != nullptr) {
                    (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                    return 0;
                }
                if (PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                    (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                    if (pending_hover_preview_ws_id_ != 0) {
                        pending_hover_preview_ws_id_ = 0;
                        ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                    }
                    return 0;
                }
                if (rename_widget_host_.GetHoveredWidget() != nullptr) {
                    (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                }
            }

            if (grid_scrollbar_.dragging) {
                if (!HasGridScrollbar()) {
                    grid_scrollbar_.Reset();
                    grid_scrollbar_drag_offset_dip_ = 0.0f;
                    if (::GetCapture() == GetHwnd()) {
                        ::ReleaseCapture();
                    }
                    PaintFrame();
                    return 0;
                }
                const RectF sb_track = GetGridScrollbarTrackRect();
                const float stride = GetGridRowStrideDip();
                const float content_h = static_cast<float>(rows_.size()) * stride;
                const float viewport_h = static_cast<float>(visible_rows_) * stride;
                bool sb_changed = false;
                if (grid_scrollbar_.HandleMouseMove(
                        sb_track,
                        content_h,
                        viewport_h,
                        pt,
                        grid_scrollbar_drag_offset_dip_,
                        &sb_changed,
                        28.0f)) {
                    if (sb_changed) {
                        const int64_t rounded_row = static_cast<int64_t>(
                            std::llround(grid_scrollbar_drag_offset_dip_ / stride));
                        const size_t next_top = static_cast<size_t>(
                            std::clamp<int64_t>(rounded_row, 0, static_cast<int64_t>(max_top_row_)));
                        if (next_top != top_visible_row_) {
                            top_visible_row_ = next_top;
                            grid_wheel_accum_ = 0;
                            RecalculateWindowCardRects();
                            SyncVisibleDwmThumbnails();
                        }
                        PaintFrame();
                    }
                    return 0;
                }
            }

            if (ws_strip_scrollbar_.dragging) {
                if (!HasWorkspaceStripScrollbar()) {
                    ws_strip_scrollbar_.Reset();
                    if (::GetCapture() == GetHwnd()) {
                        ::ReleaseCapture();
                    }
                    PaintFrame();
                    return 0;
                }
                const RectF sb_track = GetWorkspaceStripScrollbarTrackRect();
                const float viewport_w = sb_track.Width();
                const float content_w = viewport_w + ws_strip_max_scroll_x_dip_;
                float scroll_x = ws_strip_scroll_x_dip_;
                bool sb_changed = false;
                if (ws_strip_scrollbar_.HandleMouseMove(
                        sb_track,
                        content_w,
                        viewport_w,
                        pt,
                        scroll_x,
                        &sb_changed,
                        36.0f)) {
                    if (sb_changed) {
                        ws_strip_scroll_x_dip_ = std::clamp(scroll_x, 0.0f, ws_strip_max_scroll_x_dip_);
                        UpdateWorkspaceTileRectsForScroll();
                        PaintFrame();
                    }
                    return 0;
                }
            }

            if (lbutton_down_on_card_) {
                drag_cursor_dip_ = pt;
                if (!is_dragging_card_) {
                    const float dx = pt.x - drag_start_dip_.x;
                    const float dy = pt.y - drag_start_dip_.y;
                    if ((dx * dx + dy * dy) >= (kDragThresholdDip * kDragThresholdDip)) {
                        is_dragging_card_ = true;
                        ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                        pending_hover_preview_ws_id_ = 0;
                        SyncVisibleDwmThumbnails();
                    }
                }
                if (is_dragging_card_) {
                    UpdateDragEdgeScrollTimer(pt);
                    bool dummy_close = false;
                    drag_drop_tile_index_ = HitTestWorkspaceTile(pt, &dummy_close);
                    PaintFrame();
                    return 0;
                }
            }

            const bool grid_sb_hov_changed =
                grid_scrollbar_.UpdateHover(HasGridScrollbar(), GetGridScrollbarTrackRect(), pt);
            const bool strip_sb_hov_changed =
                ws_strip_scrollbar_.UpdateHover(
                    HasWorkspaceStripScrollbar(), GetWorkspaceStripScrollbarTrackRect(), pt);
            const bool over_any_scrollbar = grid_scrollbar_.hovered || ws_strip_scrollbar_.hovered;

            bool on_card_close = false;
            std::optional<size_t> hit_card;
            bool on_ws_close = false;
            bool on_ws_label = false;
            std::optional<size_t> hit_tile;
            bool on_scroll_left = false;
            bool on_scroll_right = false;
            if (!over_any_scrollbar) {
                hit_card = HitTestWindowCard(pt, &on_card_close);
                hit_tile = HitTestWorkspaceTile(pt, &on_ws_close, &on_ws_label);
                on_scroll_left = ws_strip_overflow_ && PointInRectF(ws_scroll_left_btn_dip_, pt);
                on_scroll_right = ws_strip_overflow_ && PointInRectF(ws_scroll_right_btn_dip_, pt);
            }

            const bool hover_changed =
                grid_sb_hov_changed ||
                strip_sb_hov_changed ||
                (hit_card != hovered_card_index_) ||
                (on_card_close != hovered_card_close_) ||
                (hit_tile != hovered_ws_tile_index_) ||
                (on_ws_close != hovered_ws_tile_close_) ||
                (on_ws_label != hovered_ws_tile_label_) ||
                (on_scroll_left != hovered_ws_scroll_left_) ||
                (on_scroll_right != hovered_ws_scroll_right_);

            hovered_card_index_ = hit_card;
            hovered_card_close_ = on_card_close;
            hovered_ws_tile_index_ = hit_tile;
            hovered_ws_tile_close_ = on_ws_close;
            hovered_ws_tile_label_ = on_ws_label;
            hovered_ws_scroll_left_ = on_scroll_left;
            hovered_ws_scroll_right_ = on_scroll_right;

            // Hover-to-preview another workspace after 200ms
            if (hit_tile.has_value() && *hit_tile < ws_tiles_.size() &&
                !ws_tiles_[*hit_tile].is_new_button && !on_ws_close) {
                const uint32_t ws_id = ws_tiles_[*hit_tile].workspace_id;
                if (ws_id != preview_workspace_id_ && ws_id != pending_hover_preview_ws_id_) {
                    pending_hover_preview_ws_id_ = ws_id;
                    ::SetTimer(GetHwnd(), kTimerIdHoverPreview, kHoverPreviewDelayMs, nullptr);
                }
            } else if (pending_hover_preview_ws_id_ != 0) {
                pending_hover_preview_ws_id_ = 0;
                ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
            }

            if (hover_changed) {
                PaintFrame();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            mouse_tracking_active_ = false;
            if (IsRenamingWorkspace() || rename_widget_host_.GetHoveredWidget() != nullptr) {
                (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
            }
            if (!is_dragging_card_ && !grid_scrollbar_.dragging && !ws_strip_scrollbar_.dragging) {
                grid_scrollbar_.hovered = false;
                ws_strip_scrollbar_.hovered = false;
                hovered_card_index_.reset();
                hovered_card_close_ = false;
                hovered_ws_tile_index_.reset();
                hovered_ws_tile_close_ = false;
                hovered_ws_tile_label_ = false;
                hovered_ws_scroll_left_ = false;
                hovered_ws_scroll_right_ = false;
                pending_hover_preview_ws_id_ = 0;
                ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                PaintFrame();
            }
            return 0;
        }

        case WM_TIMER: {
            if (auto res = rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
                return *res;
            }
            if (wparam == kTimerIdHoverPreview) {
                ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                const uint32_t target_ws = pending_hover_preview_ws_id_;
                pending_hover_preview_ws_id_ = 0;
                if (target_ws != 0 && !is_dragging_card_) {
                    SetPreviewWorkspace(target_ws);
                }
                return 0;
            }
            if (wparam == kTimerIdDragStripScroll) {
                if (!is_dragging_card_ || drag_strip_scroll_dir_ == 0) {
                    StopDragEdgeScrollTimer();
                    return 0;
                }
                const float step = 22.0f * static_cast<float>(drag_strip_scroll_dir_);
                if (ScrollWorkspaceStripBy(step)) {
                    bool dummy_close = false;
                    drag_drop_tile_index_ = HitTestWorkspaceTile(drag_cursor_dip_, &dummy_close);
                    PaintFrame();
                } else {
                    StopDragEdgeScrollTimer();
                    PaintFrame();
                }
                return 0;
            }
            break;
        }

        case WM_LBUTTONDBLCLK: {
            if (IsRenamingWorkspace()) {
                const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
                const PointF pt{
                    static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                    static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
                };
                if (rename_widget_host_.GetCapturedWidget() != nullptr ||
                    PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                    (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                    return 0;
                }
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
            const PointF pt{
                static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
            };
            if (IsRenamingWorkspace() &&
                (rename_widget_host_.GetCapturedWidget() != nullptr ||
                 PointInRectF(rename_edit_box_->GetWindowBounds(), pt))) {
                (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                return 0;
            }
            const bool was_renaming = IsRenamingWorkspace();
            if (was_renaming) {
                EndRenameWorkspaceTile(true);
            }

            if (HasGridScrollbar()) {
                const RectF sb_track = GetGridScrollbarTrackRect();
                const float stride = GetGridRowStrideDip();
                const float content_h = static_cast<float>(rows_.size()) * stride;
                const float viewport_h = static_cast<float>(visible_rows_) * stride;
                float scroll_dip = static_cast<float>(top_visible_row_) * stride;
                if (grid_scrollbar_.HandleMouseDown(
                        sb_track, content_h, viewport_h, pt, scroll_dip, 28.0f)) {
                    grid_scrollbar_drag_offset_dip_ = scroll_dip;
                    ws_strip_scrollbar_.hovered = false;
                    hovered_card_index_.reset();
                    hovered_card_close_ = false;
                    hovered_ws_tile_index_.reset();
                    hovered_ws_tile_close_ = false;
                    hovered_ws_tile_label_ = false;
                    hovered_ws_scroll_left_ = false;
                    hovered_ws_scroll_right_ = false;
                    if (pending_hover_preview_ws_id_ != 0) {
                        pending_hover_preview_ws_id_ = 0;
                        ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                    }
                    const int64_t rounded_row = static_cast<int64_t>(std::llround(scroll_dip / stride));
                    const size_t next_top = static_cast<size_t>(
                        std::clamp<int64_t>(rounded_row, 0, static_cast<int64_t>(max_top_row_)));
                    if (next_top != top_visible_row_) {
                        top_visible_row_ = next_top;
                        grid_wheel_accum_ = 0;
                        RecalculateWindowCardRects();
                        SyncVisibleDwmThumbnails();
                    }
                    ::SetCapture(GetHwnd());
                    PaintFrame();
                    return 0;
                }
            }

            if (HasWorkspaceStripScrollbar()) {
                const RectF sb_track = GetWorkspaceStripScrollbarTrackRect();
                const float viewport_w = sb_track.Width();
                const float content_w = viewport_w + ws_strip_max_scroll_x_dip_;
                float scroll_x = ws_strip_scroll_x_dip_;
                if (ws_strip_scrollbar_.HandleMouseDown(
                        sb_track, content_w, viewport_w, pt, scroll_x, 36.0f)) {
                    grid_scrollbar_.hovered = false;
                    hovered_card_index_.reset();
                    hovered_card_close_ = false;
                    hovered_ws_tile_index_.reset();
                    hovered_ws_tile_close_ = false;
                    hovered_ws_tile_label_ = false;
                    hovered_ws_scroll_left_ = false;
                    hovered_ws_scroll_right_ = false;
                    if (pending_hover_preview_ws_id_ != 0) {
                        pending_hover_preview_ws_id_ = 0;
                        ::KillTimer(GetHwnd(), kTimerIdHoverPreview);
                    }
                    ws_strip_scroll_x_dip_ = std::clamp(scroll_x, 0.0f, ws_strip_max_scroll_x_dip_);
                    UpdateWorkspaceTileRectsForScroll();
                    ::SetCapture(GetHwnd());
                    PaintFrame();
                    return 0;
                }
            }

            if (ws_strip_overflow_) {
                const float page_step = (ws_strip_tile_w_dip_ + kWsTileGapDip) * 2.0f;
                if (PointInRectF(ws_scroll_left_btn_dip_, pt)) {
                    if (ScrollWorkspaceStripBy(-page_step)) {
                        PaintFrame();
                    }
                    return 0;
                }
                if (PointInRectF(ws_scroll_right_btn_dip_, pt)) {
                    if (ScrollWorkspaceStripBy(+page_step)) {
                        PaintFrame();
                    }
                    return 0;
                }
            }

            bool on_card_close = false;
            if (auto hit_card = HitTestWindowCard(pt, &on_card_close); hit_card.has_value()) {
                if (on_card_close) {
                    CloseCardWindow(*hit_card);
                    return 0;
                }
                lbutton_down_on_card_ = true;
                is_dragging_card_ = false;
                pressed_card_index_ = *hit_card;
                dragging_hwnd_ = cards_[*hit_card].instance.hwnd;
                dragging_title_ = DeriveWindowFallbackTitle(cards_[*hit_card].instance);
                drag_start_dip_ = pt;
                drag_cursor_dip_ = pt;
                selected_card_index_ = *hit_card;
                ::SetCapture(GetHwnd());
                PaintFrame();
                return 0;
            }

            bool on_ws_close = false;
            bool on_ws_label = false;
            if (auto hit_tile = HitTestWorkspaceTile(pt, &on_ws_close, &on_ws_label); hit_tile.has_value()) {
                const auto tile = ws_tiles_[*hit_tile];
                if (tile.is_new_button) {
                    if (workspace_manager_ != nullptr) {
                        const uint32_t new_id = workspace_manager_->CreateWorkspace(false, false);
                        if (new_id != 0) {
                            SetPreviewWorkspace(new_id);
                        }
                    }
                } else if (on_ws_label) {
                    BeginRenameWorkspaceTile(*hit_tile);
                } else if (on_ws_close) {
                    if (workspace_manager_ != nullptr) {
                        (void)workspace_manager_->CloseWorkspace(tile.workspace_id, false, false);
                    }
                } else {
                    SwitchToWorkspaceFromOverview(tile.workspace_id);
                }
                return 0;
            }

            // Clicking outside cards and bottom strip dismisses Task View unless this click
            // simply committed an active inline desktop rename.
            if (!was_renaming && !PointInRectF(bottom_strip_rect_dip_, pt)) {
                Dismiss();
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (IsRenamingWorkspace()) {
                const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
                const PointF pt{
                    static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                    static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
                };
                if (rename_widget_host_.GetCapturedWidget() != nullptr ||
                    PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                    (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                    return 0;
                }
            }
            if (grid_scrollbar_.dragging || ws_strip_scrollbar_.dragging) {
                const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
                const PointF pt{
                    static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                    static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
                };
                if (grid_scrollbar_.dragging) {
                    (void)grid_scrollbar_.HandleMouseUp(
                        HasGridScrollbar(), GetGridScrollbarTrackRect(), pt);
                    grid_scrollbar_drag_offset_dip_ =
                        static_cast<float>(top_visible_row_) * GetGridRowStrideDip();
                }
                if (ws_strip_scrollbar_.dragging) {
                    (void)ws_strip_scrollbar_.HandleMouseUp(
                        HasWorkspaceStripScrollbar(), GetWorkspaceStripScrollbarTrackRect(), pt);
                }
                if (::GetCapture() == GetHwnd()) {
                    ::ReleaseCapture();
                }
                const bool over_any_scrollbar = grid_scrollbar_.hovered || ws_strip_scrollbar_.hovered;
                if (!over_any_scrollbar) {
                    bool on_card_close = false;
                    hovered_card_index_ = HitTestWindowCard(pt, &on_card_close);
                    hovered_card_close_ = on_card_close;
                    bool on_ws_close = false;
                    bool on_ws_label = false;
                    hovered_ws_tile_index_ = HitTestWorkspaceTile(pt, &on_ws_close, &on_ws_label);
                    hovered_ws_tile_close_ = on_ws_close;
                    hovered_ws_tile_label_ = on_ws_label;
                    hovered_ws_scroll_left_ =
                        ws_strip_overflow_ && PointInRectF(ws_scroll_left_btn_dip_, pt);
                    hovered_ws_scroll_right_ =
                        ws_strip_overflow_ && PointInRectF(ws_scroll_right_btn_dip_, pt);
                }
                PaintFrame();
                return 0;
            }
            if (lbutton_down_on_card_) {
                const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
                const PointF pt{
                    static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                    static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
                };
                const bool was_dragging = is_dragging_card_;
                const HWND dragged_hwnd = dragging_hwnd_;

                StopDragEdgeScrollTimer();
                lbutton_down_on_card_ = false;
                is_dragging_card_ = false;
                dragging_hwnd_ = nullptr;
                drag_drop_tile_index_.reset();
                if (::GetCapture() == GetHwnd()) {
                    ::ReleaseCapture();
                }

                if (was_dragging) {
                    const uint64_t gen_before = layout_generation_;
                    (void)CompleteCardDrop(dragged_hwnd, pt);
                    // If CompleteCardDrop triggered OnWorkspaceStateChanged, layout & thumbnails
                    // were already refreshed once; otherwise restore thumbnails & clear drag ghost.
                    if (is_open_ && layout_generation_ == gen_before) {
                        SyncVisibleDwmThumbnails();
                        PaintFrame();
                    }
                } else if (dragged_hwnd != nullptr) {
                    for (size_t i = 0; i < cards_.size(); ++i) {
                        if (cards_[i].instance.hwnd == dragged_hwnd) {
                            ActivateCard(i);
                            break;
                        }
                    }
                }
                return 0;
            }
            break;
        }

        case WM_MBUTTONUP: {
            const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
            const PointF pt{
                static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
            };
            bool on_close = false;
            if (auto hit_card = HitTestWindowCard(pt, &on_close); hit_card.has_value()) {
                CloseCardWindow(*hit_card);
                return 0;
            }
            break;
        }

        case WM_RBUTTONDOWN: {
            if (IsRenamingWorkspace()) {
                const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
                const PointF pt{
                    static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                    static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
                };
                if (PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                    return 0;
                }
            }
            break;
        }

        case WM_RBUTTONUP: {
            const float scale = (std::max)(0.5f, surface_.GetScaleFactor());
            const PointF pt{
                static_cast<float>(GET_X_LPARAM(lparam)) / scale,
                static_cast<float>(GET_Y_LPARAM(lparam)) / scale,
            };
            if (IsRenamingWorkspace()) {
                if (PointInRectF(rename_edit_box_->GetWindowBounds(), pt)) {
                    return 0;
                }
                EndRenameWorkspaceTile(true);
            }
            bool on_close = false;
            if (auto hit_card = HitTestWindowCard(pt, &on_close); hit_card.has_value()) {
                POINT screen_pt{};
                ::GetCursorPos(&screen_pt);
                ShowCardContextMenu(*hit_card, PointI{screen_pt.x, screen_pt.y});
                return 0;
            }
            bool on_ws_close = false;
            bool on_ws_label = false;
            if (auto hit_tile = HitTestWorkspaceTile(pt, &on_ws_close, &on_ws_label);
                hit_tile.has_value() && *hit_tile < ws_tiles_.size() && !ws_tiles_[*hit_tile].is_new_button) {
                POINT screen_pt{};
                ::GetCursorPos(&screen_pt);
                ShowWorkspaceTileContextMenu(*hit_tile, PointI{screen_pt.x, screen_pt.y});
                return 0;
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            if (IsRenamingWorkspace() || rename_widget_host_.GetCapturedWidget() != nullptr) {
                (void)rename_widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
            }
            bool sb_capture_cleared = false;
            if (grid_scrollbar_.dragging) {
                grid_scrollbar_.dragging = false;
                grid_scrollbar_drag_offset_dip_ =
                    static_cast<float>(top_visible_row_) * GetGridRowStrideDip();
                sb_capture_cleared = true;
            }
            if (ws_strip_scrollbar_.dragging) {
                ws_strip_scrollbar_.dragging = false;
                sb_capture_cleared = true;
            }
            if (lbutton_down_on_card_ || is_dragging_card_) {
                StopDragEdgeScrollTimer();
                lbutton_down_on_card_ = false;
                is_dragging_card_ = false;
                dragging_hwnd_ = nullptr;
                drag_drop_tile_index_.reset();
                if (is_open_) {
                    SyncVisibleDwmThumbnails();
                    PaintFrame();
                }
            } else if (sb_capture_cleared && is_open_) {
                PaintFrame();
            }
            return 0;
        }

        default:
            break;
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void WorkspaceOverviewWindow::OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) {
    if (IsRenamingWorkspace()) {
        EndRenameWorkspaceTile(true, false);
    }
    if (is_open_ && surface_.IsValid()) {
        uint32_t resolved_dpi = new_dpi;
        target_bounds_px_ = ResolveOverviewBoundsPx(target_monitor_, resolved_dpi);
        const uint32_t w_px = static_cast<uint32_t>((std::max)(1, target_bounds_px_.Width()));
        const uint32_t h_px = static_cast<uint32_t>((std::max)(1, target_bounds_px_.Height()));
        ::SetWindowPos(
            GetHwnd(),
            HWND_TOPMOST,
            target_bounds_px_.left,
            target_bounds_px_.top,
            static_cast<int>(w_px),
            static_cast<int>(h_px),
            SWP_NOACTIVATE);
        (void)surface_.Resize(w_px, h_px, resolved_dpi);
        if (rename_root_widget_) {
            rename_widget_host_.SetDpi(resolved_dpi);
            const SizeF sz = surface_.GetSizeDip();
            rename_root_widget_->SetBounds(RectF::FromXYWH(0.0f, 0.0f, sz.width, sz.height));
        }
        ComputeWindowGridLayout();
        ComputeWorkspaceStripLayout();
        EnsureWorkspaceTileVisible(preview_workspace_id_);
        SyncVisibleDwmThumbnails();
        PaintFrame();
    }
}

void WorkspaceOverviewWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_open_) {
        PaintFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules::taskbar
