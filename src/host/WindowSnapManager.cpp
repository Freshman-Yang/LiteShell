#include "os/pch.h"
#include "host/WindowSnapManager.h"
#include "os/system/UiAccessClient.h"

namespace liteshell::host {

namespace {

WindowSnapManager* g_active_snap_manager = nullptr;

constexpr uint64_t kProgrammaticMoveGraceMs = 400;

void UnmaximizeOrRestoreBeforePlacement(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }
    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    const bool zoomed_or_iconic =
        (::IsIconic(hwnd) != FALSE) ||
        (::IsZoomed(hwnd) != FALSE) ||
        ((style & (WS_MAXIMIZE | WS_MINIMIZE)) != 0);
    if (!zoomed_or_iconic) {
        return;
    }

    if (::GetWindowThreadProcessId(hwnd, nullptr) == ::GetCurrentThreadId()) {
        ::ShowWindow(hwnd, SW_SHOWNORMAL);
        return;
    }

    if (!::IsHungAppWindow(hwnd)) {
        DWORD_PTR res = 0;
        (void)::SendMessageTimeoutW(
            hwnd,
            WM_SYSCOMMAND,
            SC_RESTORE,
            0,
            SMTO_ABORTIFHUNG | SMTO_NORMAL,
            120,
            &res);
    }

    if (::IsZoomed(hwnd) != FALSE || ::IsIconic(hwnd) != FALSE) {
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_SHOWNORMAL, true);
    }
}

[[nodiscard]] bool IsSnappedQuadrantState(WindowSnapState state) noexcept {
    switch (state) {
        case WindowSnapState::SnappedLeft:
        case WindowSnapState::SnappedRight:
        case WindowSnapState::SnappedTop:
        case WindowSnapState::SnappedBottom:
        case WindowSnapState::SnappedTopLeft:
        case WindowSnapState::SnappedBottomLeft:
        case WindowSnapState::SnappedTopRight:
        case WindowSnapState::SnappedBottomRight:
        case WindowSnapState::SnappedCustomZone:
        case WindowSnapState::VerticallyStretched:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool IsResizeHitTestCode(LRESULT ht) noexcept {
    return ht >= HTLEFT && ht <= HTBOTTOMRIGHT;
}

[[nodiscard]] bool IsLeftSideSnapState(WindowSnapState state) noexcept {
    return state == WindowSnapState::SnappedLeft ||
           state == WindowSnapState::SnappedTopLeft ||
           state == WindowSnapState::SnappedBottomLeft;
}

[[nodiscard]] bool IsRightSideSnapState(WindowSnapState state) noexcept {
    return state == WindowSnapState::SnappedRight ||
           state == WindowSnapState::SnappedTopRight ||
           state == WindowSnapState::SnappedBottomRight;
}

[[nodiscard]] std::wstring GetWindowClassNameSafe(HWND hwnd) {
    wchar_t buf[256]{};
    const int len = ::GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    if (len <= 0) {
        return {};
    }
    return std::wstring(buf, static_cast<size_t>(len));
}

} // namespace

WindowSnapManager::WindowSnapManager() = default;

WindowSnapManager::~WindowSnapManager() noexcept {
    Shutdown();
}

bool WindowSnapManager::Initialize(
    core::EventBus* event_bus,
    os::WorkAreaManager* work_area_mgr,
    core::RenderEngine* render_engine,
    core::BrushAndFontCache* brush_cache,
    core::ThemeManager* theme_manager) {
    if (initialized_) {
        return true;
    }

    event_bus_ = event_bus;
    work_area_mgr_ = work_area_mgr;
    g_active_snap_manager = this;

    snap_overlay_.Initialize(render_engine, brush_cache, theme_manager, work_area_mgr);

    if (event_bus_ != nullptr) {
        work_area_sub_ = event_bus_->SubscribeScoped<events::WorkAreaChangedEvent>(
            [this](const events::WorkAreaChangedEvent& ev) {
                OnWorkAreaChanged(ev);
            });

        topology_sub_ = event_bus_->SubscribeScoped<events::DisplayTopologyChangedEvent>(
            [this](const events::DisplayTopologyChangedEvent& ev) {
                OnDisplayTopologyChanged(ev);
            });

        custom_drag_begin_sub_ = event_bus_->SubscribeScoped<events::CustomWindowSnapDragBeginEvent>(
            [this](const events::CustomWindowSnapDragBeginEvent& ev) {
                active_drag_hwnd_ = nullptr;
                active_drag_pre_snap_rect_ = {};
                snap_overlay_.BeginCustomDrag(ev.startCursorScreenPx);
            });

        custom_drag_update_sub_ = event_bus_->SubscribeScoped<events::CustomWindowSnapDragUpdateEvent>(
            [this](const events::CustomWindowSnapDragUpdateEvent& ev) {
                snap_overlay_.UpdateCustomDrag(ev.cursorScreenPx, ev.suppressSnap);
            });

        custom_drag_end_sub_ = event_bus_->SubscribeScoped<events::CustomWindowSnapDragEndEvent>(
            [this](const events::CustomWindowSnapDragEndEvent& ev) {
                const auto outcome = snap_overlay_.EndCustomDrag(ev.cursorScreenPx, ev.cancelled);
                if (ev.outOutcome != nullptr) {
                    *ev.outOutcome = outcome;
                }
            });

        custom_snap_apply_sub_ = event_bus_->SubscribeScoped<events::ApplyCustomWindowSnapEvent>(
            [this](const events::ApplyCustomWindowSnapEvent& ev) {
                if (ev.hwnd == nullptr || !::IsWindow(ev.hwnd)) {
                    return;
                }
                if (ev.outPreSnapRestoreRect != nullptr) {
                    if (auto it = tracked_windows_.find(ev.hwnd);
                        it != tracked_windows_.end() &&
                        IsSnappedQuadrantState(it->second.state) &&
                        !it->second.pre_snap_restore_rect.IsEmpty()) {
                        *ev.outPreSnapRestoreRect = it->second.pre_snap_restore_rect;
                    }
                }
                if (ev.clearOnly) {
                    tracked_windows_.erase(ev.hwnd);
                    return;
                }
                if (ev.outcome.action == events::CustomDragSnapAction::SnapToZone) {
                    PruneDeadWindows();
                    if (ev.outcome.isEdgeHalfSnap) {
                        const WindowSnapState side_state =
                            (ev.outcome.zoneRatio.left < 0.25f)
                                ? WindowSnapState::SnappedLeft
                                : WindowSnapState::SnappedRight;
                        (void)ApplyEdgeHalfSnapToWindow(
                            ev.hwnd,
                            side_state,
                            ev.outcome.monitor,
                            ev.outcome.workAreaRect,
                            ev.fallbackRestoreRect);
                    } else {
                        TrackedWindowSnapRecord dummy{};
                        const SnapZoneSelection sel{
                            ev.outcome.monitor,
                            ev.outcome.workAreaRect,
                            ev.outcome.zoneRatio,
                            SnapEdgeKind::None,
                        };
                        (void)ApplyCustomZoneToWindow(ev.hwnd, dummy, sel, ev.fallbackRestoreRect);
                    }
                } else if (ev.outcome.action == events::CustomDragSnapAction::MaximizeOnMonitor) {
                    PruneDeadWindows();
                    TrackedWindowSnapRecord& rec = tracked_windows_[ev.hwnd];
                    CapturePreSnapRestoreRect(ev.hwnd, rec);
                    if (!ev.fallbackRestoreRect.IsEmpty()) {
                        rec.pre_snap_restore_rect = ev.fallbackRestoreRect;
                    }
                    rec.hwnd = ev.hwnd;
                    rec.state = WindowSnapState::Maximized;
                    rec.monitor = ev.outcome.monitor;
                    rec.last_applied_snapped_rect = {};
                    rec.last_programmatic_move_tick_ms = ::GetTickCount64();

                    UnmaximizeOrRestoreBeforePlacement(ev.hwnd);
                    if (!ev.outcome.workAreaRect.IsEmpty()) {
                        RectI normal_rc = !rec.pre_snap_restore_rect.IsEmpty()
                            ? rec.pre_snap_restore_rect
                            : os::Win32Window::FromWin32Rect(RECT{
                                  ev.outcome.workAreaRect.left + 60,
                                  ev.outcome.workAreaRect.top + 60,
                                  ev.outcome.workAreaRect.right - 60,
                                  ev.outcome.workAreaRect.bottom - 60});
                        const int32_t w = std::clamp(normal_rc.Width(), 320, (std::max)(320, ev.outcome.workAreaRect.Width()));
                        const int32_t h = std::clamp(normal_rc.Height(), 240, (std::max)(240, ev.outcome.workAreaRect.Height()));
                        const int32_t x = ev.outcome.workAreaRect.left + (ev.outcome.workAreaRect.Width() - w) / 2;
                        const int32_t y = ev.outcome.workAreaRect.top + (ev.outcome.workAreaRect.Height() - h) / 2;
                        (void)os::uiaccess::SetWindowPosWithFallback(
                            ev.hwnd,
                            nullptr,
                            x,
                            y,
                            w,
                            h,
                            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
                    }
                    rec.last_programmatic_move_tick_ms = ::GetTickCount64();
                    (void)os::uiaccess::ShowWindowWithFallback(ev.hwnd, SW_SHOWMAXIMIZED, false);
                }
            });
    }

    // Omit WINEVENT_SKIPOWNPROCESS so in-process top-level windows (FileExplorerWindow)
    // also participate in top-center drag snap & drag-to-restore; shell chrome windows
    // are fast-rejected via IsSnapEligibleWindow().
    move_size_hook_ = ::SetWinEventHook(
        EVENT_SYSTEM_MOVESIZESTART,
        EVENT_SYSTEM_MOVESIZEEND,
        nullptr,
        &WindowSnapManager::MoveSizeWinEventProc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT);

    initialized_ = true;
    return true;
}

void WindowSnapManager::Shutdown() noexcept {
    if (!initialized_) {
        return;
    }

    if (move_size_hook_ != nullptr) {
        ::UnhookWinEvent(move_size_hook_);
        move_size_hook_ = nullptr;
    }

    snap_overlay_.Shutdown();
    active_drag_hwnd_ = nullptr;
    active_drag_pre_snap_rect_ = {};

    work_area_sub_.Reset();
    topology_sub_.Reset();
    custom_drag_begin_sub_.Reset();
    custom_drag_update_sub_.Reset();
    custom_drag_end_sub_.Reset();
    custom_snap_apply_sub_.Reset();
    tracked_windows_.clear();

    if (g_active_snap_manager == this) {
        g_active_snap_manager = nullptr;
    }

    work_area_mgr_ = nullptr;
    event_bus_ = nullptr;
    initialized_ = false;
}

void WindowSnapManager::CancelActiveSnapDrag() noexcept {
    snap_overlay_.CancelActiveDrag();
    active_drag_hwnd_ = nullptr;
    active_drag_pre_snap_rect_ = {};
}

bool WindowSnapManager::IsMinimizableWindow(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd)) {
        return false;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0 || (style & WS_DISABLED) != 0) {
        return false;
    }

    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_NOACTIVATE) != 0) {
        return false;
    }
    if ((ex_style & WS_EX_TOOLWINDOW) != 0 && (ex_style & WS_EX_APPWINDOW) == 0) {
        return false;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(
            hwnd,
            DWMWA_CLOAKED,
            &cloaked,
            sizeof(cloaked))) &&
        cloaked != 0) {
        return false;
    }

    const std::wstring class_name = GetWindowClassNameSafe(hwnd);
    if (os::ShellHooks::IsShellOwnedClass(class_name)) {
        return false;
    }
    if (class_name == L"Progman" || class_name == L"WorkerW" ||
        class_name == kDesktopWindowClass ||
        class_name == kSystemTrayWindowClass ||
        class_name == kSecondaryTaskbarWindowClass) {
        return false;
    }

    return true;
}

bool WindowSnapManager::IsSnapEligibleWindow(HWND hwnd) noexcept {
    if (!IsMinimizableWindow(hwnd)) {
        return false;
    }

    const LONG_PTR style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    // Exclude fixed-size dialogs without WS_THICKFRAME.
    if ((style & WS_THICKFRAME) == 0) {
        return false;
    }

    return true;
}

SizeI WindowSnapManager::QueryWindowMinTrackSize(HWND hwnd) noexcept {
    SizeI min_size{200, 120};
    if (hwnd == nullptr || ::IsHungAppWindow(hwnd)) {
        return min_size;
    }

    MINMAXINFO mmi{};
    mmi.ptMinTrackSize.x = 160;
    mmi.ptMinTrackSize.y = 100;

    DWORD_PTR result = 0;
    if (::SendMessageTimeoutW(
            hwnd,
            WM_GETMINMAXINFO,
            0,
            reinterpret_cast<LPARAM>(&mmi),
            SMTO_ABORTIFHUNG | SMTO_NORMAL,
            50,
            &result) != 0) {
        min_size.width = (std::max)(static_cast<int32_t>(mmi.ptMinTrackSize.x), 120);
        min_size.height = (std::max)(static_cast<int32_t>(mmi.ptMinTrackSize.y), 80);
    }
    return min_size;
}

RectI WindowSnapManager::ComputeDwmCompensatedRect(
    HWND hwnd,
    const RectI& target_visible_rect) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return target_visible_rect;
    }

    RECT win_rc{};
    RECT vis_rc{};
    int32_t delta_left = 0;
    int32_t delta_top = 0;
    int32_t delta_right = 0;
    int32_t delta_bottom = 0;

    if (::GetWindowRect(hwnd, &win_rc) != FALSE &&
        SUCCEEDED(::DwmGetWindowAttribute(
            hwnd,
            DWMWA_EXTENDED_FRAME_BOUNDS,
            &vis_rc,
            sizeof(vis_rc)))) {
        // Compute invisible shadow border widths around the visible frame.
        delta_left = (std::clamp)(static_cast<int32_t>(vis_rc.left - win_rc.left), 0, 32);
        delta_top = (std::clamp)(static_cast<int32_t>(vis_rc.top - win_rc.top), 0, 32);
        delta_right = (std::clamp)(static_cast<int32_t>(win_rc.right - vis_rc.right), 0, 32);
        delta_bottom = (std::clamp)(static_cast<int32_t>(win_rc.bottom - vis_rc.bottom), 0, 32);
    }

    RectI compensated{
        target_visible_rect.left - delta_left,
        target_visible_rect.top - delta_top,
        target_visible_rect.right + delta_right,
        target_visible_rect.bottom + delta_bottom,
    };

    const SizeI min_track = QueryWindowMinTrackSize(hwnd);
    if (compensated.Width() < min_track.width) {
        compensated.right = compensated.left + min_track.width;
    }
    if (compensated.Height() < min_track.height) {
        compensated.bottom = compensated.top + min_track.height;
    }

    return compensated;
}

RectI WindowSnapManager::ComputeTargetQuadrantRect(
    WindowSnapState state,
    const RectI& work_area) noexcept {
    const int32_t mid_x = work_area.left + work_area.Width() / 2;
    const int32_t mid_y = work_area.top + work_area.Height() / 2;

    switch (state) {
        case WindowSnapState::SnappedLeft:
            return RectI{work_area.left, work_area.top, mid_x, work_area.bottom};
        case WindowSnapState::SnappedRight:
            return RectI{mid_x, work_area.top, work_area.right, work_area.bottom};
        case WindowSnapState::SnappedTop:
            return RectI{work_area.left, work_area.top, work_area.right, mid_y};
        case WindowSnapState::SnappedBottom:
            return RectI{work_area.left, mid_y, work_area.right, work_area.bottom};
        case WindowSnapState::SnappedTopLeft:
            return RectI{work_area.left, work_area.top, mid_x, mid_y};
        case WindowSnapState::SnappedBottomLeft:
            return RectI{work_area.left, mid_y, mid_x, work_area.bottom};
        case WindowSnapState::SnappedTopRight:
            return RectI{mid_x, work_area.top, work_area.right, mid_y};
        case WindowSnapState::SnappedBottomRight:
            return RectI{mid_x, mid_y, work_area.right, work_area.bottom};
        case WindowSnapState::SnappedCustomZone:
        case WindowSnapState::Maximized:
        case WindowSnapState::Normal:
        default:
            return work_area;
    }
}

RectI WindowSnapManager::ComputeRecordTargetRect(
    const TrackedWindowSnapRecord& record,
    const RectI& work_area) noexcept {
    if (record.state == WindowSnapState::SnappedCustomZone) {
        return SnapLayoutOverlay::ComputeZonePixelRect(work_area, record.custom_zone_ratio);
    }
    return ComputeTargetQuadrantRect(record.state, work_area);
}

std::vector<WindowSnapManager::OrderedMonitorEntry> WindowSnapManager::QueryOrderedMonitors() const {
    std::vector<OrderedMonitorEntry> entries;

    if (work_area_mgr_ != nullptr && !work_area_mgr_->GetMonitors().empty()) {
        for (const auto& mon : work_area_mgr_->GetMonitors()) {
            OrderedMonitorEntry entry{};
            entry.monitor = mon.handle;
            entry.monitor_rect = mon.monitor_rect;
            entry.work_area_rect = mon.work_area_rect;
            entry.dpi = mon.dpi;
            entry.is_primary = mon.is_primary;
            entries.push_back(entry);
        }
    } else {
        ::EnumDisplayMonitors(
            nullptr,
            nullptr,
            [](HMONITOR hmon, HDC, LPRECT, LPARAM lparam) -> BOOL {
                auto* list = reinterpret_cast<std::vector<OrderedMonitorEntry>*>(lparam);
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
                    OrderedMonitorEntry entry{};
                    entry.monitor = hmon;
                    entry.monitor_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
                    entry.work_area_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
                    entry.dpi = os::Win32Window::GetDpiForMonitorSafe(hmon);
                    entry.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                    list->push_back(entry);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&entries));
    }

    // Sort spatially by work area center X (tie-break by center Y).
    std::sort(
        entries.begin(),
        entries.end(),
        [](const OrderedMonitorEntry& a, const OrderedMonitorEntry& b) {
            const PointI ca = a.work_area_rect.Center();
            const PointI cb = b.work_area_rect.Center();
            if (ca.x != cb.x) {
                return ca.x < cb.x;
            }
            return ca.y < cb.y;
        });

    return entries;
}

WindowSnapManager::OrderedMonitorEntry WindowSnapManager::ResolveWindowMonitor(
    HWND hwnd,
    const std::vector<OrderedMonitorEntry>& monitors) const noexcept {
    HMONITOR hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    for (const auto& entry : monitors) {
        if (entry.monitor == hmon) {
            return entry;
        }
    }
    if (!monitors.empty()) {
        return monitors.front();
    }

    OrderedMonitorEntry fallback{};
    fallback.monitor = hmon;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hmon != nullptr && ::GetMonitorInfoW(hmon, &mi) != FALSE) {
        fallback.monitor_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
        fallback.work_area_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
        fallback.dpi = os::Win32Window::GetDpiForMonitorSafe(hmon);
        fallback.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    }
    return fallback;
}

WindowSnapManager::OrderedMonitorEntry WindowSnapManager::FindAdjacentMonitor(
    HMONITOR current_monitor,
    int32_t direction,
    const std::vector<OrderedMonitorEntry>& monitors) const noexcept {
    if (monitors.empty()) {
        return {};
    }
    if (monitors.size() == 1) {
        return monitors.front();
    }

    size_t current_index = 0;
    for (size_t i = 0; i < monitors.size(); ++i) {
        if (monitors[i].monitor == current_monitor) {
            current_index = i;
            break;
        }
    }

    const int64_t count = static_cast<int64_t>(monitors.size());
    const int64_t step = (direction < 0) ? -1 : 1;
    const int64_t next_index = ((static_cast<int64_t>(current_index) + step) % count + count) % count;
    return monitors[static_cast<size_t>(next_index)];
}

void WindowSnapManager::CapturePreSnapRestoreRect(
    HWND hwnd,
    TrackedWindowSnapRecord& record) noexcept {
    if (IsSnappedQuadrantState(record.state) && !record.pre_snap_restore_rect.IsEmpty()) {
        return;
    }

    if (::IsZoomed(hwnd) != FALSE) {
        // When snapping directly from a maximized window, extract rcNormalPosition via GetWindowPlacement.
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (::GetWindowPlacement(hwnd, &wp) != FALSE) {
            record.pre_snap_restore_rect = os::Win32Window::FromWin32Rect(wp.rcNormalPosition);
            if (!record.pre_snap_restore_rect.IsEmpty()) {
                return;
            }
        }
    }

    RECT win_rc{};
    if (::GetWindowRect(hwnd, &win_rc) != FALSE) {
        record.pre_snap_restore_rect = os::Win32Window::FromWin32Rect(win_rc);
    }
}

void WindowSnapManager::SyncLiveWindowState(
    HWND hwnd,
    TrackedWindowSnapRecord& record) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return;
    }

    if (::IsZoomed(hwnd) != FALSE) {
        record.state = WindowSnapState::Maximized;
        record.last_applied_snapped_rect = {};
        return;
    }

    if (record.state == WindowSnapState::Maximized) {
        record.state = WindowSnapState::Normal;
        return;
    }

    if (IsSnappedQuadrantState(record.state) && !record.last_applied_snapped_rect.IsEmpty() &&
        ::IsIconic(hwnd) == FALSE) {
        RECT cur_rc{};
        if (::GetWindowRect(hwnd, &cur_rc) != FALSE) {
            const RectI cur = os::Win32Window::FromWin32Rect(cur_rc);
            const RectI& snap = record.last_applied_snapped_rect;
            if (std::abs(cur.left - snap.left) > 24 ||
                std::abs(cur.top - snap.top) > 24 ||
                std::abs(cur.Width() - snap.Width()) > 24 ||
                std::abs(cur.Height() - snap.Height()) > 24) {
                record.state = WindowSnapState::Normal;
                record.last_applied_snapped_rect = {};
            }
        }
    }
}

bool WindowSnapManager::ApplySnapStateToWindow(
    HWND hwnd,
    TrackedWindowSnapRecord& record,
    WindowSnapState new_state,
    const OrderedMonitorEntry& target_mon) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    CapturePreSnapRestoreRect(hwnd, record);

    record.last_programmatic_move_tick_ms = ::GetTickCount64();
    UnmaximizeOrRestoreBeforePlacement(hwnd);

    record.hwnd = hwnd;
    record.state = new_state;
    record.monitor = target_mon.monitor;
    const RectI visible_target = ComputeRecordTargetRect(record, target_mon.work_area_rect);
    const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);
    record.last_applied_snapped_rect = compensated;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();

    return os::uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        compensated.left,
        compensated.top,
        compensated.Width(),
        compensated.Height(),
        SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

bool WindowSnapManager::ApplyCustomZoneToWindow(
    HWND hwnd,
    TrackedWindowSnapRecord& /*record*/,
    const SnapZoneSelection& selection,
    const RectI& /*fallback_pre_drag_rect*/) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || selection.work_area_rect.IsEmpty()) {
        return false;
    }

    // Clear any maximized/Aero-Snap state synchronously first so WS_MAXIMIZE is never
    // retained inside the target cell, and leave the window in pure Normal state so
    // subsequent Maximize (button / double-click / Win+Up) always maximizes globally.
    UnmaximizeOrRestoreBeforePlacement(hwnd);

    const RectI visible_target =
        SnapLayoutOverlay::ComputeZonePixelRect(selection.work_area_rect, selection.zone_ratio);
    const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);

    tracked_windows_.erase(hwnd);

    return os::uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        compensated.left,
        compensated.top,
        compensated.Width(),
        compensated.Height(),
        SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

bool WindowSnapManager::ApplyEdgeHalfSnapToWindow(
    HWND hwnd,
    WindowSnapState side_state,
    HMONITOR monitor,
    const RectI& work_area,
    const RectI& fallback_pre_drag_rect) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd) || work_area.IsEmpty()) {
        return false;
    }
    if (side_state != WindowSnapState::SnappedLeft &&
        side_state != WindowSnapState::SnappedRight) {
        return false;
    }

    TrackedWindowSnapRecord& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    if (!fallback_pre_drag_rect.IsEmpty()) {
        record.pre_snap_restore_rect = fallback_pre_drag_rect;
    } else {
        CapturePreSnapRestoreRect(hwnd, record);
    }

    record.last_programmatic_move_tick_ms = ::GetTickCount64();
    UnmaximizeOrRestoreBeforePlacement(hwnd);

    record.state = side_state;
    record.monitor = monitor;
    const RectI visible_target = ComputeTargetQuadrantRect(side_state, work_area);
    const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);
    record.last_applied_snapped_rect = compensated;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();

    return os::uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        compensated.left,
        compensated.top,
        compensated.Width(),
        compensated.Height(),
        SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

bool WindowSnapManager::RestoreWindowToNormal(
    HWND hwnd,
    TrackedWindowSnapRecord& record) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    record.last_programmatic_move_tick_ms = ::GetTickCount64();

    if (::IsZoomed(hwnd) != FALSE || ::IsIconic(hwnd) != FALSE) {
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_RESTORE, true);
    }

    if (!record.pre_snap_restore_rect.IsEmpty()) {
        const RectI restore = record.pre_snap_restore_rect;
        (void)os::uiaccess::SetWindowPosWithFallback(
            hwnd,
            nullptr,
            restore.left,
            restore.top,
            restore.Width(),
            restore.Height(),
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }

    record.state = WindowSnapState::Normal;
    record.last_applied_snapped_rect = {};
    return true;
}

bool WindowSnapManager::SnapForegroundLeft() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);

    if (IsRightSideSnapState(record.state)) {
        // Right half -> Win+Left restores back to PreSnapRestoreRect free state.
        return RestoreWindowToNormal(hwnd, record);
    }

    if (IsLeftSideSnapState(record.state)) {
        // Already snapped on left side -> relay across monitor boundary to left neighbor's right half.
        if (monitors.size() > 1) {
            const OrderedMonitorEntry left_mon = FindAdjacentMonitor(cur_mon.monitor, -1, monitors);
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedRight, left_mon);
        }
        return RestoreWindowToNormal(hwnd, record);
    }

    return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedLeft, cur_mon);
}

bool WindowSnapManager::SnapForegroundRight() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);

    if (IsLeftSideSnapState(record.state)) {
        // Left half -> Win+Right restores back to PreSnapRestoreRect free state.
        return RestoreWindowToNormal(hwnd, record);
    }

    if (IsRightSideSnapState(record.state)) {
        // Already snapped on right side -> relay across monitor boundary to right neighbor's left half.
        if (monitors.size() > 1) {
            const OrderedMonitorEntry right_mon = FindAdjacentMonitor(cur_mon.monitor, +1, monitors);
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedLeft, right_mon);
        }
        return RestoreWindowToNormal(hwnd, record);
    }

    return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedRight, cur_mon);
}

bool WindowSnapManager::SnapForegroundUpOrMaximize() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);

    if (::IsIconic(hwnd) != FALSE) {
        record.last_programmatic_move_tick_ms = ::GetTickCount64();
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_RESTORE, true);
        return true;
    }

    SyncLiveWindowState(hwnd, record);
    if (record.state == WindowSnapState::Maximized) {
        return true;
    }

    switch (record.state) {
        case WindowSnapState::SnappedLeft:
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedTopLeft, cur_mon);
        case WindowSnapState::SnappedRight:
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedTopRight, cur_mon);
        case WindowSnapState::SnappedBottomLeft:
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedLeft, cur_mon);
        case WindowSnapState::SnappedBottomRight:
            return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedRight, cur_mon);
        case WindowSnapState::SnappedBottom:
            return RestoreWindowToNormal(hwnd, record);
        case WindowSnapState::SnappedTopLeft:
        case WindowSnapState::SnappedTopRight:
        case WindowSnapState::Normal:
        case WindowSnapState::Maximized:
        default:
            CapturePreSnapRestoreRect(hwnd, record);
            record.state = WindowSnapState::Maximized;
            record.monitor = cur_mon.monitor;
            record.last_programmatic_move_tick_ms = ::GetTickCount64();
            (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_MAXIMIZE, true);
            return true;
    }
}

bool WindowSnapManager::SnapForegroundDownOrMinimize() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsMinimizableWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    // If currently maximized, Win+Down restores to normal window first.
    if (::IsZoomed(hwnd) != FALSE || record.state == WindowSnapState::Maximized) {
        record.state = WindowSnapState::Normal;
        record.last_programmatic_move_tick_ms = ::GetTickCount64();
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_RESTORE, true);
        return true;
    }

    if (IsSnapEligibleWindow(hwnd)) {
        switch (record.state) {
            case WindowSnapState::SnappedLeft:
                return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedBottomLeft, cur_mon);
            case WindowSnapState::SnappedRight:
                return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedBottomRight, cur_mon);
            case WindowSnapState::SnappedTopLeft:
                return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedLeft, cur_mon);
            case WindowSnapState::SnappedTopRight:
                return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedRight, cur_mon);
            case WindowSnapState::SnappedTop:
            case WindowSnapState::SnappedBottom:
            case WindowSnapState::VerticallyStretched:
                return RestoreWindowToNormal(hwnd, record);
            case WindowSnapState::SnappedBottomLeft:
            case WindowSnapState::SnappedBottomRight:
            case WindowSnapState::Normal:
            default:
                break;
        }
    }

    // Minimize to taskbar and transfer focus to the next MRU window.
    record.state = WindowSnapState::Normal;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();
    (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_MINIMIZE, true);
    ActivateNextMruWindow(hwnd, cur_mon.monitor);
    return true;
}

bool WindowSnapManager::SnapForegroundTopHalf() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);
    if (record.state == WindowSnapState::SnappedBottom) {
        return RestoreWindowToNormal(hwnd, record);
    }
    return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedTop, cur_mon);
}

bool WindowSnapManager::SnapForegroundBottomHalf() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);
    if (record.state == WindowSnapState::SnappedTop) {
        return RestoreWindowToNormal(hwnd, record);
    }
    return ApplySnapStateToWindow(hwnd, record, WindowSnapState::SnappedBottom, cur_mon);
}

bool WindowSnapManager::StretchForegroundVertically() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsSnapEligibleWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);
    const bool was_zoomed = (::IsZoomed(hwnd) != FALSE);
    CapturePreSnapRestoreRect(hwnd, record);

    record.last_programmatic_move_tick_ms = ::GetTickCount64();
    UnmaximizeOrRestoreBeforePlacement(hwnd);

    int32_t target_left = 0;
    int32_t target_right = 0;
    if (was_zoomed && !record.pre_snap_restore_rect.IsEmpty()) {
        // Avoid reading a stale maximized DWM extended frame rect right after async restore.
        target_left = record.pre_snap_restore_rect.left;
        target_right = record.pre_snap_restore_rect.right;
    } else {
        RECT ext_rc{};
        if (FAILED(::DwmGetWindowAttribute(
                hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc))) ||
            ext_rc.right <= ext_rc.left) {
            if (::GetWindowRect(hwnd, &ext_rc) == FALSE) {
                return false;
            }
        }
        target_left = ext_rc.left;
        target_right = ext_rc.right;
    }

    const RectI visible_target{
        target_left,
        cur_mon.work_area_rect.top,
        target_right,
        cur_mon.work_area_rect.bottom,
    };
    const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);
    record.state = WindowSnapState::VerticallyStretched;
    record.monitor = cur_mon.monitor;
    record.last_applied_snapped_rect = compensated;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();

    return os::uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        compensated.left,
        compensated.top,
        compensated.Width(),
        compensated.Height(),
        SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

bool WindowSnapManager::RestoreOrMinimizeForegroundVertically() {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsMinimizableWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    const OrderedMonitorEntry cur_mon = ResolveWindowMonitor(hwnd, monitors);

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    if (::IsZoomed(hwnd) != FALSE || record.state == WindowSnapState::Maximized) {
        record.state = WindowSnapState::Normal;
        record.last_programmatic_move_tick_ms = ::GetTickCount64();
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_RESTORE, true);
        return true;
    }

    if (record.state == WindowSnapState::VerticallyStretched ||
        IsSnappedQuadrantState(record.state)) {
        return RestoreWindowToNormal(hwnd, record);
    }

    record.state = WindowSnapState::Normal;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();
    (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_MINIMIZE, true);
    ActivateNextMruWindow(hwnd, cur_mon.monitor);
    return true;
}

bool WindowSnapManager::MoveForegroundToAdjacentMonitor(int32_t direction) {
    PruneDeadWindows();

    const HWND hwnd = ::GetForegroundWindow();
    if (!IsMinimizableWindow(hwnd)) {
        return false;
    }

    const auto monitors = QueryOrderedMonitors();
    if (monitors.size() <= 1) {
        return false;
    }

    const OrderedMonitorEntry src_mon = ResolveWindowMonitor(hwnd, monitors);
    const OrderedMonitorEntry dst_mon = FindAdjacentMonitor(src_mon.monitor, direction, monitors);
    if (dst_mon.monitor == nullptr || dst_mon.monitor == src_mon.monitor) {
        return false;
    }

    auto& record = tracked_windows_[hwnd];
    record.hwnd = hwnd;
    SyncLiveWindowState(hwnd, record);

    const RectI& w_src = src_mon.work_area_rect;
    const RectI& w_dst = dst_mon.work_area_rect;
    if (w_src.IsEmpty() || w_dst.IsEmpty()) {
        return false;
    }

    const SizeI min_track = QueryWindowMinTrackSize(hwnd);
    const double dpi_scale =
        (src_mon.dpi > 0) ? (static_cast<double>(dst_mon.dpi) / static_cast<double>(src_mon.dpi)) : 1.0;

    auto map_rect_to_dst = [&](const RectI& src_rc) -> RectI {
        const double rel_x =
            static_cast<double>(src_rc.left - w_src.left) / static_cast<double>((std::max)(w_src.Width(), 1));
        const double rel_y =
            static_cast<double>(src_rc.top - w_src.top) / static_cast<double>((std::max)(w_src.Height(), 1));

        int32_t new_w = static_cast<int32_t>(std::lround(static_cast<double>(src_rc.Width()) * dpi_scale));
        int32_t new_h = static_cast<int32_t>(std::lround(static_cast<double>(src_rc.Height()) * dpi_scale));
        new_w = (std::max)(new_w, min_track.width);
        new_h = (std::max)(new_h, min_track.height);
        new_w = (std::min)(new_w, (std::max)(w_dst.Width(), min_track.width));
        new_h = (std::min)(new_h, (std::max)(w_dst.Height(), min_track.height));

        int32_t new_x = w_dst.left + static_cast<int32_t>(std::lround(rel_x * static_cast<double>(w_dst.Width())));
        int32_t new_y = w_dst.top + static_cast<int32_t>(std::lround(rel_y * static_cast<double>(w_dst.Height())));

        // Clamp so window titlebar remains 100% reachable inside destination monitor work area
        const int32_t max_x = (w_dst.right - new_w >= w_dst.left)
                                  ? (w_dst.right - new_w)
                                  : (std::max)(w_dst.left, w_dst.right - 120);
        const int32_t max_y = (w_dst.bottom - new_h >= w_dst.top)
                                  ? (w_dst.bottom - new_h)
                                  : (std::max)(w_dst.top, w_dst.bottom - 36);
        new_x = (std::clamp)(new_x, w_dst.left, max_x);
        new_y = (std::clamp)(new_y, w_dst.top, max_y);
        return RectI::FromXYWH(new_x, new_y, new_w, new_h);
    };

    // Case 1: Maximized window migration
    if (::IsZoomed(hwnd) != FALSE) {
        CapturePreSnapRestoreRect(hwnd, record);
        const RectI mapped_restore = map_rect_to_dst(record.pre_snap_restore_rect);
        record.pre_snap_restore_rect = mapped_restore;
        record.monitor = dst_mon.monitor;
        record.state = WindowSnapState::Maximized;
        record.last_programmatic_move_tick_ms = ::GetTickCount64();

        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_RESTORE, true);
        (void)os::uiaccess::SetWindowPosWithFallback(
            hwnd,
            nullptr,
            mapped_restore.left,
            mapped_restore.top,
            mapped_restore.Width(),
            mapped_restore.Height(),
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        (void)os::uiaccess::ShowWindowWithFallback(hwnd, SW_MAXIMIZE, true);
        return true;
    }

    // Case 2: Snapped quadrant window migration
    if (record.state == WindowSnapState::VerticallyStretched) {
        if (!record.pre_snap_restore_rect.IsEmpty()) {
            record.pre_snap_restore_rect = map_rect_to_dst(record.pre_snap_restore_rect);
        }
        RECT ext_rc{};
        if (FAILED(::DwmGetWindowAttribute(
                hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc))) ||
            ext_rc.right <= ext_rc.left) {
            if (::GetWindowRect(hwnd, &ext_rc) == FALSE) {
                return false;
            }
        }
        const RectI mapped = map_rect_to_dst(os::Win32Window::FromWin32Rect(ext_rc));
        const RectI visible_target{
            mapped.left,
            dst_mon.work_area_rect.top,
            mapped.right,
            dst_mon.work_area_rect.bottom,
        };
        const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);
        record.monitor = dst_mon.monitor;
        record.last_applied_snapped_rect = compensated;
        record.last_programmatic_move_tick_ms = ::GetTickCount64();
        return ::SetWindowPos(
                   hwnd,
                   nullptr,
                   compensated.left,
                   compensated.top,
                   compensated.Width(),
                   compensated.Height(),
                   SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != FALSE;
    }

    if (IsSnappedQuadrantState(record.state)) {
        if (!record.pre_snap_restore_rect.IsEmpty()) {
            record.pre_snap_restore_rect = map_rect_to_dst(record.pre_snap_restore_rect);
        }
        return ApplySnapStateToWindow(hwnd, record, record.state, dst_mon);
    }

    // Case 3: Normal free window migration with relative proportion & DPI scaling
    RECT win_rc{};
    if (::GetWindowRect(hwnd, &win_rc) == FALSE) {
        return false;
    }

    const RectI mapped = map_rect_to_dst(os::Win32Window::FromWin32Rect(win_rc));
    record.pre_snap_restore_rect = mapped;
    record.monitor = dst_mon.monitor;
    record.state = WindowSnapState::Normal;
    record.last_programmatic_move_tick_ms = ::GetTickCount64();

    return os::uiaccess::SetWindowPosWithFallback(
        hwnd,
        nullptr,
        mapped.left,
        mapped.top,
        mapped.Width(),
        mapped.Height(),
        SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

void WindowSnapManager::ActivateNextMruWindow(
    HWND excluded_hwnd,
    HMONITOR preferred_monitor) noexcept {
    // Enumerate top-level taskbar-eligible windows in Z-order (topmost active first).
    const std::vector<HWND> windows = os::ShellHooks::EnumerateTaskbarWindows();

    HWND fallback_any_monitor = nullptr;
    for (HWND candidate : windows) {
        if (candidate == nullptr || candidate == excluded_hwnd) {
            continue;
        }
        if (::IsIconic(candidate) != FALSE || !::IsWindowVisible(candidate) || ::IsHungAppWindow(candidate)) {
            continue;
        }

        if (preferred_monitor != nullptr &&
            ::MonitorFromWindow(candidate, MONITOR_DEFAULTTONEAREST) == preferred_monitor) {
            os::ShellHooks::ActivateWindowWithModalFallback(candidate);
            return;
        }
        if (fallback_any_monitor == nullptr) {
            fallback_any_monitor = candidate;
        }
    }

    if (fallback_any_monitor != nullptr) {
        os::ShellHooks::ActivateWindowWithModalFallback(fallback_any_monitor);
        return;
    }

    // If no visible application windows remain, return focus smoothly to the Desktop host window.
    HWND desktop_hwnd = ::GetShellWindow();
    if (desktop_hwnd == nullptr || !::IsWindow(desktop_hwnd)) {
        desktop_hwnd = ::FindWindowW(kDesktopWindowClass, nullptr);
    }
    if (desktop_hwnd != nullptr && ::IsWindow(desktop_hwnd)) {
        ::SetForegroundWindow(desktop_hwnd);
    }
}

void CALLBACK WindowSnapManager::MoveSizeWinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child,
    DWORD /*id_event_thread*/,
    DWORD /*time_ms*/) noexcept {
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr) {
        return;
    }
    if (g_active_snap_manager != nullptr) {
        g_active_snap_manager->OnMoveSizeWinEvent(event, hwnd);
    }
}

void WindowSnapManager::OnMoveSizeWinEvent(DWORD event, HWND hwnd) noexcept {
    if (event == EVENT_SYSTEM_MOVESIZESTART) {
        if (!IsSnapEligibleWindow(hwnd) || ::IsIconic(hwnd) != FALSE) {
            return;
        }

        POINT start_pt{};
        if (::GetCursorPos(&start_pt) == FALSE) {
            return;
        }

        const bool is_zoomed = (::IsZoomed(hwnd) != FALSE);
        if (!is_zoomed && !::IsHungAppWindow(hwnd)) {
            DWORD_PTR ht_res = HTNOWHERE;
            if (::SendMessageTimeoutW(
                    hwnd,
                    WM_NCHITTEST,
                    0,
                    MAKELPARAM(start_pt.x, start_pt.y),
                    SMTO_ABORTIFHUNG | SMTO_NORMAL,
                    25,
                    &ht_res) != 0 &&
                IsResizeHitTestCode(static_cast<LRESULT>(ht_res))) {
                // Reject border/corner resize operations so dragging HTTOP never wakes Snap Bar.
                return;
            }
        }

        RECT start_win_rc{};
        RectI start_rect{};
        if (::GetWindowRect(hwnd, &start_win_rc) != FALSE) {
            start_rect = os::Win32Window::FromWin32Rect(start_win_rc);
        }

        // Capture pre-drag restore bounds before the window moves or triggers Aero Maximize.
        RectI pre_drag_restore = start_rect;
        bool started_snapped = false;
        if (auto it = tracked_windows_.find(hwnd); it != tracked_windows_.end()) {
            if (IsSnappedQuadrantState(it->second.state)) {
                started_snapped = true;
                if (!it->second.pre_snap_restore_rect.IsEmpty()) {
                    pre_drag_restore = it->second.pre_snap_restore_rect;
                }
            }
        }
        if (!started_snapped && is_zoomed) {
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (::GetWindowPlacement(hwnd, &wp) != FALSE) {
                const RectI normal_rc = os::Win32Window::FromWin32Rect(wp.rcNormalPosition);
                if (!normal_rc.IsEmpty()) {
                    pre_drag_restore = normal_rc;
                }
            }
        }

        active_drag_hwnd_ = hwnd;
        active_drag_pre_snap_rect_ = pre_drag_restore;
        snap_overlay_.BeginWindowDrag(
            hwnd,
            PointI{start_pt.x, start_pt.y},
            start_rect,
            ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
            is_zoomed || started_snapped);
        return;
    }

    if (event != EVENT_SYSTEM_MOVESIZEEND) {
        return;
    }

    // Complete Top-Center Snap Bar drag session first.
    if (snap_overlay_.IsDragSessionActive() || active_drag_hwnd_ == hwnd) {
        const RectI saved_pre_drag = active_drag_pre_snap_rect_;
        const bool matching_hwnd = (active_drag_hwnd_ == hwnd);
        active_drag_hwnd_ = nullptr;
        active_drag_pre_snap_rect_ = {};

        const auto chosen_zone = snap_overlay_.EndWindowDrag(hwnd, !matching_hwnd);
        if (matching_hwnd && chosen_zone.has_value() && IsSnapEligibleWindow(hwnd)) {
            PruneDeadWindows();
            if (chosen_zone->edge_kind == SnapEdgeKind::LeftHalf) {
                (void)ApplyEdgeHalfSnapToWindow(
                    hwnd,
                    WindowSnapState::SnappedLeft,
                    chosen_zone->monitor,
                    chosen_zone->work_area_rect,
                    saved_pre_drag);
            } else if (chosen_zone->edge_kind == SnapEdgeKind::RightHalf) {
                (void)ApplyEdgeHalfSnapToWindow(
                    hwnd,
                    WindowSnapState::SnappedRight,
                    chosen_zone->monitor,
                    chosen_zone->work_area_rect,
                    saved_pre_drag);
            } else {
                TrackedWindowSnapRecord dummy{};
                (void)ApplyCustomZoneToWindow(hwnd, dummy, *chosen_zone, saved_pre_drag);
            }
            return;
        }
    }

    auto it = tracked_windows_.find(hwnd);
    if (it == tracked_windows_.end()) {
        return;
    }

    TrackedWindowSnapRecord& record = it->second;
    if (!IsSnappedQuadrantState(record.state)) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms >= record.last_programmatic_move_tick_ms &&
        (now_ms - record.last_programmatic_move_tick_ms) < kProgrammaticMoveGraceMs) {
        return;
    }

    if (::IsZoomed(hwnd) != FALSE) {
        record.state = WindowSnapState::Maximized;
        record.last_applied_snapped_rect = {};
        return;
    }

    RECT cur_rc{};
    if (::GetWindowRect(hwnd, &cur_rc) == FALSE) {
        return;
    }

    const RectI current = os::Win32Window::FromWin32Rect(cur_rc);
    const RectI& snapped = record.last_applied_snapped_rect;
    const int32_t dx = std::abs(current.left - snapped.left);
    const int32_t dy = std::abs(current.top - snapped.top);
    const int32_t dw = std::abs(current.Width() - snapped.Width());
    const int32_t dh = std::abs(current.Height() - snapped.Height());

    // Clear Snapped* state on manual drag OR manual border resize; restore PreSnapRestoreRect
    // width/height only on pure titlebar drag without manual border resize.
    if (dx > 12 || dy > 12 || dw > 12 || dh > 12) {
        record.state = WindowSnapState::Normal;
        record.last_applied_snapped_rect = {};

        if (!record.pre_snap_restore_rect.IsEmpty() && (dx > 12 || dy > 12) && dw <= 8 && dh <= 8) {
            const int32_t restore_w = record.pre_snap_restore_rect.Width();
            const int32_t restore_h = record.pre_snap_restore_rect.Height();
            int32_t target_left = current.left;
            int32_t target_top = current.top;

            POINT cursor{};
            if (::GetCursorPos(&cursor) != FALSE && current.Width() > 0 &&
                cursor.x >= current.left && cursor.x <= current.right) {
                const double ratio =
                    static_cast<double>(cursor.x - current.left) / static_cast<double>(current.Width());
                target_left = cursor.x - static_cast<int32_t>(std::lround(ratio * static_cast<double>(restore_w)));
            }

            HMONITOR hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (hmon != nullptr && ::GetMonitorInfoW(hmon, &mi) != FALSE) {
                const RectI work = os::Win32Window::FromWin32Rect(mi.rcWork);
                target_left = (std::clamp)(
                    target_left,
                    work.left - restore_w + 120,
                    (std::max)(work.left - restore_w + 120, work.right - 120));
                target_top = (std::clamp)(
                    target_top,
                    work.top,
                    (std::max)(work.top, work.bottom - 36));
            }

            record.last_programmatic_move_tick_ms = ::GetTickCount64();
            (void)os::uiaccess::SetWindowPosWithFallback(
                hwnd,
                nullptr,
                target_left,
                target_top,
                restore_w,
                restore_h,
                SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
    }
}

void WindowSnapManager::OnWorkAreaChanged(const events::WorkAreaChangedEvent& ev) {
    PruneDeadWindows();
    if (ev.monitor == nullptr) {
        return;
    }
    const RectI new_work = os::Win32Window::FromWin32Rect(ev.newWorkArea);
    if (!new_work.IsEmpty()) {
        RearrangeSnappedWindowsForMonitor(ev.monitor, new_work);
    }
}

void WindowSnapManager::OnDisplayTopologyChanged(const events::DisplayTopologyChangedEvent& /*ev*/) {
    PruneDeadWindows();
    const auto monitors = QueryOrderedMonitors();
    if (monitors.empty()) {
        return;
    }

    RescueOffscreenWindowsToPrimary(monitors);

    for (const auto& mon : monitors) {
        RearrangeSnappedWindowsForMonitor(mon.monitor, mon.work_area_rect);
    }
}

void WindowSnapManager::PruneDeadWindows() noexcept {
    for (auto it = tracked_windows_.begin(); it != tracked_windows_.end();) {
        if (it->first == nullptr || !::IsWindow(it->first)) {
            it = tracked_windows_.erase(it);
        } else {
            ++it;
        }
    }
}

void WindowSnapManager::RearrangeSnappedWindowsForMonitor(
    HMONITOR monitor,
    const RectI& work_area) {
    if (monitor == nullptr || work_area.IsEmpty()) {
        return;
    }

    for (auto& [hwnd, record] : tracked_windows_) {
        if (record.monitor != monitor) {
            continue;
        }
        if (!::IsWindow(hwnd) || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd) != FALSE) {
            continue;
        }
        if (::IsZoomed(hwnd) != FALSE ||
            (::GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_MAXIMIZE) != 0) {
            record.state = WindowSnapState::Maximized;
            record.last_applied_snapped_rect = {};
            continue;
        }
        // Do NOT call SyncLiveWindowState() here: display unplug / resolution / DPI /
        // work-area changes legitimately shift window rects > 24px before this runs,
        // whereas manual user drags/resizes are already tracked by EVENT_SYSTEM_MOVESIZEEND.
        if (!IsSnappedQuadrantState(record.state)) {
            continue;
        }

        RectI visible_target{};
        if (record.state == WindowSnapState::VerticallyStretched) {
            RECT ext_rc{};
            if (FAILED(::DwmGetWindowAttribute(
                    hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc))) ||
                ext_rc.right <= ext_rc.left) {
                if (::GetWindowRect(hwnd, &ext_rc) == FALSE) {
                    continue;
                }
            }
            const int32_t w = (std::min)(
                static_cast<int32_t>(ext_rc.right - ext_rc.left),
                work_area.Width());
            const int32_t x = std::clamp(
                static_cast<int32_t>(ext_rc.left),
                work_area.left,
                (std::max)(work_area.left, work_area.right - w));
            visible_target = RectI{x, work_area.top, x + w, work_area.bottom};
        } else {
            visible_target = ComputeRecordTargetRect(record, work_area);
        }
        const RectI compensated = ComputeDwmCompensatedRect(hwnd, visible_target);
        record.last_applied_snapped_rect = compensated;
        record.last_programmatic_move_tick_ms = ::GetTickCount64();

        (void)os::uiaccess::SetWindowPosWithFallback(
            hwnd,
            nullptr,
            compensated.left,
            compensated.top,
            compensated.Width(),
            compensated.Height(),
            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
    }
}

void WindowSnapManager::RescueOffscreenWindowsToPrimary(
    const std::vector<OrderedMonitorEntry>& monitors) {
    if (monitors.empty()) {
        return;
    }

    OrderedMonitorEntry primary = monitors.front();
    for (const auto& mon : monitors) {
        if (mon.is_primary) {
            primary = mon;
            break;
        }
    }

    auto is_monitor_alive = [&](HMONITOR hmon) noexcept -> bool {
        for (const auto& mon : monitors) {
            if (mon.monitor == hmon) {
                return true;
            }
        }
        return false;
    };

    auto intersects_any_monitor = [&](const RectI& rc) noexcept -> bool {
        for (const auto& mon : monitors) {
            if (mon.work_area_rect.Intersects(rc)) {
                return true;
            }
        }
        return false;
    };

    auto clamp_to_primary = [&](const RectI& rc) noexcept -> RectI {
        const RectI& w = primary.work_area_rect;
        const int32_t width = (std::min)(rc.Width(), w.Width());
        const int32_t height = (std::min)(rc.Height(), w.Height());
        const int32_t x = (std::clamp)(rc.left, w.left, (std::max)(w.left, w.right - width));
        const int32_t y = (std::clamp)(rc.top, w.top, (std::max)(w.top, w.bottom - height));
        return RectI::FromXYWH(x, y, width, height);
    };

    for (auto& [hwnd, record] : tracked_windows_) {
        if (!record.pre_snap_restore_rect.IsEmpty() &&
            !intersects_any_monitor(record.pre_snap_restore_rect)) {
            record.pre_snap_restore_rect = clamp_to_primary(record.pre_snap_restore_rect);
        }

        if (!is_monitor_alive(record.monitor)) {
            record.monitor = primary.monitor;
            if (!IsSnappedQuadrantState(record.state) && ::IsWindow(hwnd) &&
                ::IsWindowVisible(hwnd) && ::IsIconic(hwnd) == FALSE) {
                RECT win_rc{};
                if (::GetWindowRect(hwnd, &win_rc) != FALSE) {
                    const RectI cur = os::Win32Window::FromWin32Rect(win_rc);
                    if (!intersects_any_monitor(cur)) {
                        const RectI rescued = clamp_to_primary(cur);
                        record.last_programmatic_move_tick_ms = ::GetTickCount64();
                        (void)os::uiaccess::SetWindowPosWithFallback(
                            hwnd,
                            nullptr,
                            rescued.left,
                            rescued.top,
                            rescued.Width(),
                            rescued.Height(),
                            SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
                    }
                }
            }
        }
    }

    // Also rescue any untracked visible top-level application windows stranded completely offscreen
    // after unplugging an external display.
    const std::vector<HWND> top_windows = os::ShellHooks::EnumerateTaskbarWindows();
    for (HWND hwnd : top_windows) {
        if (hwnd == nullptr || tracked_windows_.find(hwnd) != tracked_windows_.end()) {
            continue;
        }
        if (!::IsWindow(hwnd) || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd) != FALSE) {
            continue;
        }
        RECT win_rc{};
        if (::GetWindowRect(hwnd, &win_rc) == FALSE) {
            continue;
        }
        const RectI cur = os::Win32Window::FromWin32Rect(win_rc);
        if (!cur.IsEmpty() && !intersects_any_monitor(cur)) {
            const RectI rescued = clamp_to_primary(cur);
            (void)os::uiaccess::SetWindowPosWithFallback(
                hwnd,
                nullptr,
                rescued.left,
                rescued.top,
                rescued.Width(),
                rescued.Height(),
                SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
        }
    }
}

} // namespace liteshell::host
