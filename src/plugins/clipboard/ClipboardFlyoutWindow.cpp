#include "plugins/clipboard/ClipboardFlyoutWindow.h"

#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "os/input/InputHookThread.h"
#include "os/system/UiAccessClient.h"
#include "plugins/clipboard/interaction/CaretLocator.h"
#include "plugins/clipboard/interaction/OleDragDrop.h"
#include <algorithm>
#include <cmath>
#include <windowsx.h>

namespace liteshell::plugins::clipboard {

namespace {
constexpr wchar_t kClipboardFlyoutClass[]   = L"LiteShell_ClipboardFlyoutWnd";
constexpr wchar_t kClipboardListenerClass[] = L"LiteShell_ClipboardListenerMsgWnd";

[[nodiscard]] POINT ClampOriginToMonitorWorkArea(
    HMONITOR mon,
    POINT pt,
    int32_t win_w,
    int32_t win_h) noexcept {
    if (mon == nullptr) {
        mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon == nullptr || ::GetMonitorInfoW(mon, &mi) == FALSE) {
        return pt;
    }
    const RECT& wa = mi.rcWork;
    const LONG max_x = (std::max)(wa.left, wa.right - static_cast<LONG>(win_w));
    const LONG max_y = (std::max)(wa.top, wa.bottom - static_cast<LONG>(win_h));
    return POINT{
        std::clamp(pt.x, wa.left, max_x),
        std::clamp(pt.y, wa.top, max_y),
    };
}
} // namespace

ClipboardFlyoutWindow::ClipboardFlyoutWindow() = default;

ClipboardFlyoutWindow::~ClipboardFlyoutWindow() {
    Shutdown();
}

bool ClipboardFlyoutWindow::Initialize(const ShellHostContext& ctx) {
    if (initialized_) {
        return true;
    }
    if (!ctx.configCenter) {
        return false;
    }

    ctx_ = ctx;
    alive_token_ = std::make_shared<AliveToken>();
    config_ = ctx_.configCenter->GetConfig().clipboard_plugin;
    config_.max_history_items = (config_.max_history_items == 0U)
        ? 0U
        : std::clamp(config_.max_history_items, 10U, 1000U);
    config_.max_image_size_mb = std::clamp(config_.max_image_size_mb, 1U, 64U);
    config_.ignore_office_delay_render_over_mb =
        std::clamp(config_.ignore_office_delay_render_over_mb, 1U, 128U);

    const size_t max_img_bytes = static_cast<size_t>(config_.max_image_size_mb) * 1024ULL * 1024ULL;
    const size_t ignore_office_bytes =
        static_cast<size_t>(config_.ignore_office_delay_render_over_mb) * 1024ULL * 1024ULL;
    const size_t max_asset_bytes = (std::max<size_t>)(max_img_bytes, 32ULL * 1024ULL * 1024ULL);

    storage_.Initialize(ctx_.configCenter->GetStateDir(), config_.max_history_items, max_asset_bytes);
    storage_.ScheduleInitialLoad();

    if (!CreateListenerWindow()) {
        storage_.Shutdown();
        alive_token_.reset();
        return false;
    }

    const HWND listener = listener_hwnd_;
    const auto token = alive_token_;
    monitor_.Initialize(
        listener,
        ctx_.threadPool,
        [this, token, listener](RawClipboardPayload&& payload) {
            if (!token || !token->alive.load(std::memory_order_acquire)) {
                return;
            }
            if (storage_.AddCapturedPayload(payload)) {
                if (token->alive.load(std::memory_order_acquire) && ::IsWindow(listener)) {
                    ::PostMessageW(listener, WM_APP_ITEMS_CHANGED, 0, 0);
                }
            }
        },
        config_.enabled,
        max_img_bytes,
        ignore_office_bytes);

    ApplyWindowBackdropAndPalette();
    initialized_ = true;
    return true;
}

void ClipboardFlyoutWindow::Shutdown() noexcept {
    if (!initialized_) {
        return;
    }
    initialized_ = false;

    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
    }

    HideFlyout(false);
    input_injector_.Shutdown();
    monitor_.Shutdown();

    {
        std::lock_guard<std::mutex> lock(completion_mutex_);
        completions_.clear();
        completions_.shrink_to_fit();
    }

    EvictUploadedThumbnails();
    text_layout_cache_.clear();
    text_layout_cache_.rehash(0);
    text_layout_lru_.clear();
    DestroyActionTooltipWindow();
    local_brush_.Reset();
    bitmap_brush_.Reset();
    title_format_.Reset();
    tab_format_.Reset();
    body_format_.Reset();
    body_nowrap_format_.Reset();
    empty_format_.Reset();
    small_btn_format_.Reset();
    tooltip_format_.Reset();
    icon_format_.Reset();
    icon_small_format_.Reset();
    cached_locale_name_.clear();
    cached_locale_name_.shrink_to_fit();

    surface_.Shutdown();
    if (drop_target_registered_ && GetHwnd()) {
        OleDragDrop::RevokeInternalDropTarget(GetHwnd());
        drop_target_registered_ = false;
    }
    Destroy();
    DestroyListenerWindow();
    storage_.Shutdown();
    list_layout_.ReleaseMemory();
    active_items_.clear();
    active_items_.shrink_to_fit();
}

bool ClipboardFlyoutWindow::CreateListenerWindow() {
    if (listener_hwnd_ && ::IsWindow(listener_hwnd_)) {
        return true;
    }
    const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ClipboardFlyoutWindow::ListenerWndProcStatic;
    wc.hInstance = hinst;
    wc.lpszClassName = kClipboardListenerClass;
    (void)::RegisterClassExW(&wc);

    listener_hwnd_ = ::CreateWindowExW(
        0, kClipboardListenerClass, L"LiteClipListener", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, this);
    return listener_hwnd_ != nullptr;
}

void ClipboardFlyoutWindow::DestroyListenerWindow() noexcept {
    if (listener_hwnd_ && ::IsWindow(listener_hwnd_)) {
        ::SetWindowLongPtrW(listener_hwnd_, GWLP_USERDATA, 0);
        ::DestroyWindow(listener_hwnd_);
    }
    listener_hwnd_ = nullptr;
}

LRESULT CALLBACK ClipboardFlyoutWindow::ListenerWndProcStatic(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        auto* self = static_cast<ClipboardFlyoutWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        return TRUE;
    }
    if (auto* self = reinterpret_cast<ClipboardFlyoutWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
        return self->HandleListenerMessage(msg, wparam, lparam);
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT ClipboardFlyoutWindow::HandleListenerMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    const bool is_render_format = (msg == WM_RENDERFORMAT || msg == WM_RENDERALLFORMATS);
    const DWORD pre_seq = is_render_format ? ::GetClipboardSequenceNumber() : 0;
    if (msg == WM_DESTROYCLIPBOARD) {
        last_restored_item_id_ = 0;
    }
    if (monitor_.HandleWindowMessage(msg, wparam, lparam)) {
        if (is_render_format && last_restored_item_id_ != 0 && pre_seq != 0) {
            const DWORD post_seq = ::GetClipboardSequenceNumber();
            if (post_seq != 0 && post_seq != pre_seq) {
                if (const auto restored = storage_.FindItemById(last_restored_item_id_);
                    restored && restored->clipboardSeqNum == pre_seq) {
                    storage_.UpdateItemSeqNum(last_restored_item_id_, post_seq);
                    for (auto& active_item : active_items_) {
                        if (active_item.id == last_restored_item_id_) {
                            active_item.clipboardSeqNum = post_seq;
                            break;
                        }
                    }
                }
            }
        }
        return 0;
    }
    if (msg == WM_APP_ITEMS_CHANGED) {
        if (visible_) {
            ReloadActiveItems(false);
            RenderFrame();
        }
        return 0;
    }
    if (msg == WM_APP_WORK_COMPLETE) {
        DrainUiCompletions();
        return 0;
    }
    return ::DefWindowProcW(listener_hwnd_, msg, wparam, lparam);
}

bool ClipboardFlyoutWindow::EnsureFlyoutWindowCreated() {
    if (!ctx_.renderEngine || !ctx_.renderEngine->IsInitialized()) {
        return false;
    }
    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kClipboardFlyoutClass;
        params.window_name = L"LiteClip";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        params.bounds = RectI::FromXYWH(
            0, 0,
            DipToPhysical(Layout::WINDOW_WIDTH, kDefaultSystemDpi),
            DipToPhysical(Layout::WINDOW_HEIGHT, kDefaultSystemDpi));
        if (!Create(params)) {
            return false;
        }
    }

    const HWND hwnd = GetHwnd();
    if (!drop_target_registered_ && hwnd && ::IsWindow(hwnd)) {
        InternalDropCallbacks drop_cb{};
        drop_cb.onDragOver = [this](POINT screen_pt) -> bool {
            return OnInternalDragOver(screen_pt);
        };
        drop_cb.onDragLeave = [this]() {
            OnInternalDragLeave();
        };
        drop_cb.onDrop = [this](POINT screen_pt) -> bool {
            return OnInternalDrop(screen_pt);
        };
        drop_target_registered_ = OleDragDrop::RegisterInternalDropTarget(hwnd, std::move(drop_cb));
    }

    const uint32_t dpi = GetDpi();
    const int32_t init_w = (std::max)(1, DipToPhysical(Layout::WINDOW_WIDTH, dpi));
    const int32_t init_h = (std::max)(1, DipToPhysical(Layout::WINDOW_HEIGHT, dpi));
    if (!surface_.IsValid()) {
        if (!surface_.Initialize(ctx_.renderEngine, hwnd, init_w, init_h, dpi)) {
            if (drop_target_registered_ && hwnd) {
                OleDragDrop::RevokeInternalDropTarget(hwnd);
                drop_target_registered_ = false;
            }
            Destroy();
            return false;
        }
    } else if (surface_.IsSuspended()) {
        const auto sz = surface_.GetSizePx();
        const int32_t wake_w = (sz.width > 0) ? sz.width : init_w;
        const int32_t wake_h = (sz.height > 0) ? sz.height : init_h;
        if (!surface_.Resize(wake_w, wake_h, dpi)) {
            return false;
        }
    }

    if (!anim_owner_) {
        anim_owner_ = std::make_shared<ui::Widget>();
    }
    anim_host_.BindWindowAndSurface(
        hwnd,
        nullptr,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    anim_host_.SetDpi(dpi);
    anim_host_.SetRootWidget(anim_owner_);
    anim_host_.SetInternalTooltipEnabled(false);

    ApplyWindowBackdropAndPalette();
    return EnsureSurfaceBrushes() && EnsureTextFormats();
}

void ClipboardFlyoutWindow::ApplyWindowBackdropAndPalette() {
    core::ResolvedTheme theme{};
    if (ctx_.themeManager) {
        theme = ctx_.themeManager->GetResolvedTheme();
    } else {
        theme.is_dark_mode = core::ThemeManager::QuerySystemDarkMode();
        theme.system_transparency_enabled = core::ThemeManager::QuerySystemTransparencyEnabled();
        theme.palette = theme.is_dark_mode
            ? core::ThemePalette::DefaultDark()
            : core::ThemePalette::DefaultLight();
    }

    backdrop_active_ = false;
    if (const HWND hwnd = GetHwnd(); hwnd && ::IsWindow(hwnd)) {
        if (ctx_.themeManager) {
            backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
                hwnd, core::ShellSurfaceKind::Plugin, true);
        } else {
            (void)os::Win32Window::SetWindowDarkMode(hwnd, theme.is_dark_mode);
            (void)os::Win32Window::SetWindowCornerPreference(hwnd, os::WindowCornerMode::Round);
            const os::WindowBackdropMode os_mode = theme.system_transparency_enabled
                ? ((theme.material_style == core::ShellMaterialStyle::Win11)
                       ? os::WindowBackdropMode::Acrylic
                       : os::WindowBackdropMode::Blur)
                : os::WindowBackdropMode::Opaque;
            const ColorRgba prelim_tint = ResolveClipboardThemePalette(theme, true).window_tint;
            backdrop_active_ = os::Win32Window::ApplyWindowBackdrop(hwnd, os_mode, prelim_tint);
        }
    } else {
        backdrop_active_ = theme.system_transparency_enabled;
    }

    palette_ = ResolveClipboardThemePalette(theme, backdrop_active_);
}

void ClipboardFlyoutWindow::RefreshMonitoringState() noexcept {
    const size_t max_img_bytes = static_cast<size_t>(config_.max_image_size_mb) * 1024ULL * 1024ULL;
    const size_t ignore_office_bytes =
        static_cast<size_t>(config_.ignore_office_delay_render_over_mb) * 1024ULL * 1024ULL;
    const size_t max_asset_bytes = (std::max<size_t>)(max_img_bytes, 32ULL * 1024ULL * 1024ULL);

    storage_.SetMaxHistoryItems(config_.max_history_items);
    storage_.SetMaxAssetBytes(max_asset_bytes);
    monitor_.SetSizeLimits(max_img_bytes, ignore_office_bytes);
    monitor_.SetEnabled(config_.enabled);
}

void ClipboardFlyoutWindow::ApplyConfig(const core::ClipboardPluginConfig& cfg) {
    config_.enabled = cfg.enabled;
    config_.max_history_items = (cfg.max_history_items == 0U)
        ? 0U
        : std::clamp(cfg.max_history_items, 10U, 1000U);
    config_.max_image_size_mb = std::clamp(cfg.max_image_size_mb, 1U, 64U);
    config_.ignore_office_delay_render_over_mb =
        std::clamp(cfg.ignore_office_delay_render_over_mb, 1U, 128U);
    RefreshMonitoringState();

    if (!config_.enabled && visible_) {
        HideFlyout(true);
    } else if (visible_) {
        (void)EnsureTextFormats();
        ReloadActiveItems(false);
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::OnThemeChanged() {
    cached_locale_name_.clear();
    ApplyWindowBackdropAndPalette();
    if (visible_ && EnsureSurfaceBrushes() && EnsureTextFormats()) {
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::OnDeviceLostRecovered() {
    EvictUploadedThumbnails();
    text_layout_cache_.clear();
    text_layout_cache_.rehash(0);
    text_layout_lru_.clear();
    DestroyActionTooltipWindow();
    local_brush_.Reset();
    bitmap_brush_.Reset();
    brush_generation_id_ = 0;

    if (surface_.IsValid()) {
        (void)surface_.RecreateSurfaceResources();
    }
    if (visible_ && EnsureFlyoutWindowCreated()) {
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::TrimResources() {
    EvictUploadedThumbnails();
    text_layout_cache_.clear();
    text_layout_cache_.rehash(0);
    text_layout_lru_.clear();
    if (!visible_) {
        input_injector_.Shutdown();
        DestroyActionTooltipWindow();
        active_items_.clear();
        active_items_.shrink_to_fit();
        list_layout_.ReleaseMemory();
        {
            std::lock_guard<std::mutex> lock(completion_mutex_);
            if (!paste_pending_) {
                completions_.clear();
            }
            completions_.shrink_to_fit();
        }
        title_format_.Reset();
        tab_format_.Reset();
        body_format_.Reset();
        body_nowrap_format_.Reset();
        empty_format_.Reset();
        small_btn_format_.Reset();
        tooltip_format_.Reset();
        icon_format_.Reset();
        icon_small_format_.Reset();
        cached_locale_name_.clear();
        cached_locale_name_.shrink_to_fit();
        local_brush_.Reset();
        bitmap_brush_.Reset();
        brush_generation_id_ = 0;
        if (!paste_pending_ && !is_starting_ole_drag_ && !is_edge_snapped_ && IsValid()) {
            if (drop_target_registered_) {
                OleDragDrop::RevokeInternalDropTarget(GetHwnd());
                drop_target_registered_ = false;
            }
            surface_.Shutdown();
            Destroy();
        } else {
            surface_.SuspendSurfaceResources();
        }
        ::CoFreeUnusedLibrariesEx(0, 0);
    }
}

HWND ClipboardFlyoutWindow::ResolveBestTargetForeground(HWND candidate_fg) const noexcept {
    const HWND self_hwnd = GetHwnd();
    if (candidate_fg != nullptr && candidate_fg != self_hwnd &&
        candidate_fg != listener_hwnd_ && ::IsWindow(candidate_fg)) {
        return candidate_fg;
    }
    if (target_foreground_hwnd_ != nullptr && target_foreground_hwnd_ != self_hwnd &&
        target_foreground_hwnd_ != listener_hwnd_ && ::IsWindow(target_foreground_hwnd_)) {
        return target_foreground_hwnd_;
    }
    return nullptr;
}

void ClipboardFlyoutWindow::Toggle(events::FlyoutToggleMode mode, HMONITOR anchor_monitor) {
    if (mode == events::FlyoutToggleMode::OpenOnly) {
        if (!visible_) ShowFlyout(anchor_monitor);
    } else if (mode == events::FlyoutToggleMode::CloseOnly) {
        if (visible_) HideFlyout(true);
    } else {
        if (visible_) HideFlyout(true);
        else ShowFlyout(anchor_monitor);
    }
}

void ClipboardFlyoutWindow::ShowFlyout(HMONITOR anchor_monitor) {
    if (is_showing_popup_) {
        return;
    }
    is_showing_popup_ = true;
    struct ShowingPopupScopeGuard {
        bool& flag;
        ~ShowingPopupScopeGuard() noexcept { flag = false; }
    } showing_popup_guard{is_showing_popup_};

    if (!initialized_ || !config_.enabled) {
        return;
    }

    if (ctx_.eventBus) {
        events::RequestDismissAllFlyoutsEvent dismiss_ev{};
        dismiss_ev.except = events::FlyoutKind::Clipboard;
        ctx_.eventBus->Publish(dismiss_ev);
    }

    const HWND fg = ::GetForegroundWindow();
    if (fg != nullptr && fg != GetHwnd() && fg != listener_hwnd_ && ::IsWindow(fg)) {
        target_foreground_hwnd_ = fg;
    } else {
        target_foreground_hwnd_ = ResolveBestTargetForeground(fg);
    }
    active_monitor_ = anchor_monitor;

    if (!EnsureFlyoutWindowCreated()) {
        return;
    }

    input_injector_.Initialize();

    ReloadActiveItems(true);
    CancelSmoothScroll(0.0f);
    view_state_.hoveredItemId = 0;
    view_state_.hoveredRegion = HitRegionType::None;
    view_state_.draggingItemId = 0;
    view_state_.showDropIndicator = false;
    view_state_.isDraggingScrollbar = false;

    const HWND hwnd = GetHwnd();
    CaretAnchorResult anchor{};
    HMONITOR target_mon = anchor_monitor;
    uint32_t target_dpi = kDefaultSystemDpi;
    int32_t win_w = DipToPhysical(Layout::WINDOW_WIDTH, target_dpi);
    int32_t win_h = DipToPhysical(Layout::WINDOW_HEIGHT, target_dpi);
    POINT pt{0, 0};

    if (!is_edge_snapped_) {
        has_custom_position_ = false;
        anchor = CaretLocator::QueryAnchorPoint(target_foreground_hwnd_);
        target_mon = ::MonitorFromPoint(anchor.anchorPt, MONITOR_DEFAULTTONEAREST);
        active_monitor_ = target_mon;
        target_dpi = os::Win32Window::GetDpiForMonitorSafe(target_mon);
        win_w = DipToPhysical(Layout::WINDOW_WIDTH, target_dpi);
        win_h = DipToPhysical(Layout::WINDOW_HEIGHT, target_dpi);
        pt = CaretLocator::CalculatePopupOriginFromAnchor(anchor, win_w, win_h);
    } else {
        RECT cur_rc{};
        ::GetWindowRect(hwnd, &cur_rc);
        pt = {cur_rc.left, cur_rc.top};
        target_mon = (cur_rc.right > cur_rc.left && cur_rc.bottom > cur_rc.top)
            ? ::MonitorFromRect(&cur_rc, MONITOR_DEFAULTTONEAREST)
            : ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        active_monitor_ = target_mon;
        target_dpi = os::Win32Window::GetDpiForMonitorSafe(target_mon);
        win_w = DipToPhysical(Layout::WINDOW_WIDTH, target_dpi);
        win_h = DipToPhysical(Layout::WINDOW_HEIGHT, target_dpi);
        pt = ClampOriginToMonitorWorkArea(target_mon, pt, win_w, win_h);
    }

    visible_ = false;
    anim_host_.SetDpi(target_dpi);
    (void)surface_.Resize(win_w, win_h, target_dpi);

    ::SetWindowPos(hwnd, HWND_TOPMOST, pt.x, pt.y, win_w, win_h, SWP_SHOWWINDOW | SWP_NOACTIVATE);

    const uint32_t actual_dpi = os::Win32Window::GetDpiForWindowSafe(hwnd);
    if (actual_dpi != target_dpi) {
        win_w = DipToPhysical(Layout::WINDOW_WIDTH, actual_dpi);
        win_h = DipToPhysical(Layout::WINDOW_HEIGHT, actual_dpi);
        if (!is_edge_snapped_) {
            pt = CaretLocator::CalculatePopupOriginFromAnchor(anchor, win_w, win_h);
        } else {
            HMONITOR actual_mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (actual_mon != nullptr) {
                active_monitor_ = actual_mon;
            }
            pt = ClampOriginToMonitorWorkArea(
                actual_mon != nullptr ? actual_mon : target_mon,
                pt,
                win_w,
                win_h);
        }
        anim_host_.SetDpi(actual_dpi);
        (void)surface_.Resize(win_w, win_h, actual_dpi);
        ::SetWindowPos(hwnd, HWND_TOPMOST, pt.x, pt.y, win_w, win_h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    }

    ApplyWindowBackdropAndPalette();
    visible_ = true;

    POINT cur_pt{};
    if (::GetCursorPos(&cur_pt)) {
        POINT client_pt = cur_pt;
        if (::ScreenToClient(hwnd, &client_pt)) {
            const HitTestResult hit =
                list_layout_.HitTest(PxToDip(client_pt.x), PxToDip(client_pt.y), active_items_, view_state_);
            view_state_.hoveredItemId = hit.itemId;
            view_state_.hoveredRegion = hit.region;
        }
    }

    RECT final_rect{pt.x, pt.y, pt.x + win_w, pt.y + win_h};
    (void)::GetWindowRect(hwnd, &final_rect);
    if (ctx_.inputHook != nullptr) {
        ctx_.inputHook->SetTransientNavigationWindow(hwnd);
    }
    input_injector_.RegisterPopupHotkeys(hwnd);
    input_injector_.SetPopupMonitoring(hwnd, true, final_rect, target_foreground_hwnd_);
    (void)EnsureSurfaceBrushes();
    (void)EnsureTextFormats();
    StartEntranceAnimation();
    RenderFrame();

    if (ctx_.eventBus) {
        events::FlyoutVisibilityChangedEvent vis_ev{};
        vis_ev.source = events::FlyoutKind::Clipboard;
        vis_ev.isVisible = true;
        ctx_.eventBus->Publish(vis_ev);
    }
}

void ClipboardFlyoutWindow::HideFlyout(bool publish_event, bool hide_without_activate) {
    const bool was_visible = visible_;
    visible_ = false;
    is_showing_popup_ = false;

    DestroyActionTooltipWindow();
    tooltip_text_.clear();
    tooltip_text_.shrink_to_fit();
    StopEntranceAnimation();
    CancelSmoothScroll(view_state_.scrollOffsetY);
    anim_host_.SuspendAnimationTimer();
    CancelReordering(false);

    const HWND hwnd = GetHwnd();
    if (ctx_.inputHook != nullptr && hwnd != nullptr) {
        ctx_.inputHook->ClearTransientNavigationWindow(hwnd);
    }
    if (hwnd && ::IsWindow(hwnd)) {
        if (::GetCapture() == hwnd) {
            ::ReleaseCapture();
        }
        input_injector_.UnregisterPopupHotkeys(hwnd);
        input_injector_.SetPopupMonitoring(hwnd, false, nullptr);
        if (hide_without_activate) {
            ::SetWindowPos(
                hwnd,
                nullptr,
                0,
                0,
                0,
                0,
                SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE |
                    SWP_NOZORDER | SWP_NOOWNERZORDER);
        } else {
            ::ShowWindow(hwnd, SW_HIDE);
        }
    }

    is_mouse_down_ = false;
    is_dragging_window_ = false;
    is_reordering_ = false;
    is_starting_ole_drag_ = false;
    tracking_mouse_leave_ = false;
    pressed_hit_ = HitTestResult{};
    view_state_.hoveredItemId = 0;
    view_state_.hoveredRegion = HitRegionType::None;
    view_state_.isDraggingScrollbar = false;

    TrimResources();

    if (publish_event && was_visible && ctx_.eventBus) {
        events::FlyoutVisibilityChangedEvent vis_ev{};
        vis_ev.source = events::FlyoutKind::Clipboard;
        vis_ev.isVisible = false;
        ctx_.eventBus->Publish(vis_ev);
    }
}

void ClipboardFlyoutWindow::StartEntranceAnimation() noexcept {
    entrance_anim_active_ = false;
    entrance_anim_start_tick_ = 0;
    entrance_anim_progress_ = 1.0f;
}

void ClipboardFlyoutWindow::StopEntranceAnimation() noexcept {
    if (entrance_anim_active_) {
        entrance_anim_active_ = false;
        entrance_anim_progress_ = 1.0f;
        if (const HWND hwnd = GetHwnd(); hwnd && ::IsWindow(hwnd)) {
            ::KillTimer(hwnd, TIMER_ID_ENTRANCE_ANIM);
        }
    }
}

void ClipboardFlyoutWindow::ReloadActiveItems(bool reset_selection) {
    const size_t prev_count = active_items_.size();
    active_items_ = storage_.FilterItems(view_state_.activeTab);
    if (active_items_.empty() || active_items_.size() < prev_count) {
        active_items_.shrink_to_fit();
    }
    list_layout_.InvalidateCache();
    CancelSmoothScroll(ClampScrollOffset(view_state_.scrollOffsetY));

    if (reset_selection || view_state_.selectedItemId == 0) {
        view_state_.selectedItemId = active_items_.empty() ? 0 : active_items_.front().id;
        selected_item_id_ = view_state_.selectedItemId;
        if (reset_selection) {
            CancelSmoothScroll(0.0f);
        }
        return;
    }

    for (const auto& item : active_items_) {
        if (item.id == view_state_.selectedItemId) {
            selected_item_id_ = view_state_.selectedItemId;
            return;
        }
    }
    view_state_.selectedItemId = active_items_.empty() ? 0 : active_items_.front().id;
    selected_item_id_ = view_state_.selectedItemId;
}

float ClipboardFlyoutWindow::ClampScrollOffset(float candidate_offset) const {
    const float total_h = list_layout_.CalculateTotalContentHeight(active_items_);
    const float max_scroll = (std::max)(0.0f, total_h - Layout::VIEWPORT_HEIGHT);
    return std::clamp(candidate_offset, 0.0f, max_scroll);
}

void ClipboardFlyoutWindow::ScrollSelectedIntoView() {
    float top_y = 0.0f, bottom_y = 0.0f;
    if (!list_layout_.GetItemVerticalBounds(view_state_.selectedItemId, active_items_, top_y, bottom_y)) {
        return;
    }
    const float view_top = view_state_.scrollOffsetY;
    const float view_bottom = view_top + Layout::VIEWPORT_HEIGHT;
    if (top_y - Layout::LIST_PAD_TOP < view_top) {
        view_state_.scrollOffsetY = ClampScrollOffset(top_y - Layout::LIST_PAD_TOP);
    } else if (bottom_y + Layout::LIST_PAD_BOTTOM > view_bottom) {
        view_state_.scrollOffsetY = ClampScrollOffset((bottom_y + Layout::LIST_PAD_BOTTOM) - Layout::VIEWPORT_HEIGHT);
    }
    CancelSmoothScroll(view_state_.scrollOffsetY);
}

void ClipboardFlyoutWindow::MoveSelectionBy(int delta) {
    if (!visible_ || is_reordering_ || is_starting_ole_drag_ || active_items_.empty() || delta == 0) {
        return;
    }
    int cur = -1;
    for (size_t i = 0; i < active_items_.size(); ++i) {
        if (active_items_[i].id == view_state_.selectedItemId) {
            cur = static_cast<int>(i);
            break;
        }
    }
    const int next = std::clamp((cur < 0) ? 0 : (cur + delta), 0, static_cast<int>(active_items_.size()) - 1);
    view_state_.selectedItemId = active_items_[static_cast<size_t>(next)].id;
    selected_item_id_ = view_state_.selectedItemId;
    ScrollSelectedIntoView();
    RenderFrame();
}

bool ClipboardFlyoutWindow::CopyItemOnlyToSystemClipboard(uint64_t id, bool plain_text_only) {
    const auto item = storage_.FindItemById(id);
    if (!item) return false;
    if (!plain_text_only && ClipboardMonitor::IsStillInSystemClipboard(item->clipboardSeqNum)) {
        return true;
    }
    RawClipboardPayload payload{};
    if (!storage_.LoadItemPayload(id, payload, plain_text_only)) {
        return false;
    }
    DWORD seq = 0;
    const HWND owner = GetHwnd() ? GetHwnd() : listener_hwnd_;
    const bool ok = monitor_.WritePayloadToClipboard(owner, payload, plain_text_only, nullptr, &seq);
    if (ok) {
        if (!plain_text_only && seq != 0) {
            storage_.UpdateItemSeqNum(id, seq);
            last_restored_item_id_ = id;
            for (auto& active_item : active_items_) {
                if (active_item.id == id) {
                    active_item.clipboardSeqNum = seq;
                    break;
                }
            }
        } else if (plain_text_only) {
            last_restored_item_id_ = 0;
        }
    }
    return ok;
}

void ClipboardFlyoutWindow::PasteItem(uint64_t id, bool plain_text_only, bool inject_paste_command) {
    if (paste_pending_ || id == 0) return;

    if (!inject_paste_command) {
        (void)CopyItemOnlyToSystemClipboard(id, plain_text_only);
        return;
    }

    std::optional<ClipItem> active_item_opt = storage_.FindItemById(id);
    if (!active_item_opt) {
        for (const auto& candidate : active_items_) {
            if (candidate.id == id) {
                active_item_opt = candidate;
                break;
            }
        }
        if (!active_item_opt) {
            return;
        }
    }

    const ClipItem item = *active_item_opt;
    if (plain_text_only && !CanPlainTextPaste(item)) {
        return;
    }

    const HWND target = (target_foreground_hwnd_ && ::IsWindow(target_foreground_hwnd_))
        ? target_foreground_hwnd_
        : ResolveBestTargetForeground(::GetForegroundWindow());

    HideFlyout(true);

    if (!target || !::IsWindow(target)) {
        (void)CopyItemOnlyToSystemClipboard(id, plain_text_only);
        return;
    }

    // Fast path: if not forcing plain text and the item's sequence number matches
    // the current system clipboard sequence number (regardless of list position),
    // inject the paste keystroke immediately on the UI thread with zero clipboard writes!
    if (!plain_text_only &&
        ClipboardMonitor::IsStillInSystemClipboard(item.clipboardSeqNum)) {
        if (::GetForegroundWindow() != target) {
            (void)InputInjector::RestoreForegroundTarget(target, 120);
        }
        input_injector_.SendPasteCommand(target);
        return;
    }

    paste_pending_ = true;
    const HWND owner_hwnd = GetHwnd() ? GetHwnd() : listener_hwnd_;
    const auto token = alive_token_;

    auto worker_task = [this, token, owner_hwnd, id, plain_text_only, target]() {
        if (!token || !token->alive.load(std::memory_order_acquire)) return;

        bool success = false;
        DWORD paste_seq = 0;

        auto restore_fn = [&]<typename SM>(SM& s) -> bool {
            if constexpr (requires(SM& mgr, uint64_t i, bool p, DWORD* seq) {
                              { mgr.RestoreItemToClipboard(i, p, seq) } -> std::convertible_to<bool>;
                          }) {
                return s.RestoreItemToClipboard(id, plain_text_only, &paste_seq);
            } else {
                if (const auto found = s.FindItemById(id)) {
                    if (!plain_text_only &&
                        ClipboardMonitor::IsStillInSystemClipboard(found->clipboardSeqNum)) {
                        paste_seq = found->clipboardSeqNum;
                        return true;
                    }
                    RawClipboardPayload payload{};
                    if (s.LoadItemPayload(id, payload, plain_text_only) &&
                        token->alive.load(std::memory_order_acquire) &&
                        ::IsWindow(target)) {
                        const bool ok = monitor_.WritePayloadToClipboard(
                            owner_hwnd, payload, plain_text_only, target, &paste_seq);
                        if (ok && !plain_text_only && paste_seq != 0) {
                            s.UpdateItemSeqNum(id, paste_seq);
                        }
                        return ok;
                    }
                }
                return false;
            }
        };
        success = restore_fn(storage_);

        EnqueueUiCompletion([this, id, plain_text_only, target, success, paste_seq]() {
            paste_pending_ = false;
            if (!success) return;

            if (paste_seq != 0) {
                [&]<typename CM>(CM& m) {
                    if constexpr (requires(CM& mon, DWORD seq) {
                                      mon.SetLastSelfSequenceNumber(seq);
                                  }) {
                        m.SetLastSelfSequenceNumber(paste_seq);
                    }
                }(monitor_);
                if (!plain_text_only) {
                    storage_.UpdateItemSeqNum(id, paste_seq);
                    last_restored_item_id_ = id;
                    for (auto& active_item : active_items_) {
                        if (active_item.id == id) {
                            active_item.clipboardSeqNum = paste_seq;
                            break;
                        }
                    }
                } else {
                    last_restored_item_id_ = 0;
                }
            } else if (plain_text_only) {
                last_restored_item_id_ = 0;
            }

            if (!::IsWindow(target)) return;
            if (::GetForegroundWindow() != target) {
                (void)InputInjector::RestoreForegroundTarget(target, 120);
            }
            input_injector_.SendPasteCommand(target);
        });
    };

    if (ctx_.threadPool) ctx_.threadPool->SubmitMta(std::move(worker_task));
    else worker_task();
}

void ClipboardFlyoutWindow::PasteSelectedItem(bool plain_text_only) {
    if (!visible_ || is_reordering_ || is_starting_ole_drag_ || active_items_.empty()) return;
    uint64_t id = view_state_.selectedItemId;
    const ClipItem* selected_item = nullptr;
    for (const auto& item : active_items_) {
        if (item.id == id) {
            selected_item = &item;
            break;
        }
    }
    if (!selected_item) {
        selected_item = &active_items_.front();
        id = selected_item->id;
    }
    if (plain_text_only && !CanPlainTextPaste(*selected_item)) {
        return;
    }
    PasteItem(id, plain_text_only, true);
}

void ClipboardFlyoutWindow::ToggleSelectedOrIdPin(uint64_t id) {
    const uint64_t target_id = (id != 0) ? id : view_state_.selectedItemId;
    if (target_id == 0) return;

    const bool removing_from_pinned_tab = (view_state_.activeTab == Tab::Pinned);
    uint64_t next_sel = view_state_.selectedItemId;
    if (removing_from_pinned_tab && view_state_.selectedItemId == target_id) {
        next_sel = 0;
        for (size_t i = 0; i < active_items_.size(); ++i) {
            if (active_items_[i].id == target_id) {
                if (i + 1 < active_items_.size()) next_sel = active_items_[i + 1].id;
                else if (i > 0) next_sel = active_items_[i - 1].id;
                break;
            }
        }
    }

    if (storage_.TogglePin(target_id)) {
        bool evicted_tex = false;
        if (removing_from_pinned_tab) {
            evicted_tex = EvictItemThumbnails(target_id);
            auto layout_it = text_layout_cache_.find(target_id);
            if (layout_it != text_layout_cache_.end()) {
                text_layout_lru_.erase(layout_it->second.lru_it);
                text_layout_cache_.erase(layout_it);
                if (text_layout_cache_.empty()) {
                    text_layout_cache_.rehash(0);
                }
            }
            view_state_.selectedItemId = next_sel;
            selected_item_id_ = next_sel;
            if (view_state_.hoveredItemId == target_id) {
                view_state_.hoveredItemId = 0;
                view_state_.hoveredRegion = HitRegionType::None;
            }
        }
        ReloadActiveItems(false);
        if (removing_from_pinned_tab && view_state_.selectedItemId != 0) {
            ScrollSelectedIntoView();
        }
        RenderFrame();
        if (evicted_tex && ctx_.renderEngine) {
            ctx_.renderEngine->TrimDxgiDevice();
        }
    }
}

void ClipboardFlyoutWindow::DeleteSelectedOrId(uint64_t id) {
    const uint64_t target_id = (id != 0) ? id : view_state_.selectedItemId;
    if (target_id == 0 || active_items_.empty()) return;

    uint64_t next_sel = view_state_.selectedItemId;
    if (view_state_.selectedItemId == target_id) {
        next_sel = 0;
        for (size_t i = 0; i < active_items_.size(); ++i) {
            if (active_items_[i].id == target_id) {
                if (i + 1 < active_items_.size()) next_sel = active_items_[i + 1].id;
                else if (i > 0) next_sel = active_items_[i - 1].id;
                break;
            }
        }
    }

    if (storage_.DeleteItem(target_id)) {
        const bool evicted_tex = EvictItemThumbnails(target_id);
        auto layout_it = text_layout_cache_.find(target_id);
        if (layout_it != text_layout_cache_.end()) {
            text_layout_lru_.erase(layout_it->second.lru_it);
            text_layout_cache_.erase(layout_it);
            if (text_layout_cache_.empty()) {
                text_layout_cache_.rehash(0);
            }
        }
        view_state_.selectedItemId = next_sel;
        selected_item_id_ = next_sel;
        if (view_state_.hoveredItemId == target_id) {
            view_state_.hoveredItemId = 0;
            view_state_.hoveredRegion = HitRegionType::None;
        }
        ReloadActiveItems(false);
        if (active_items_.empty()) {
            active_items_.shrink_to_fit();
        }
        if (view_state_.selectedItemId != 0) {
            ScrollSelectedIntoView();
        }
        RenderFrame();
        if (evicted_tex && ctx_.renderEngine) {
            ctx_.renderEngine->TrimDxgiDevice();
        }
    }
}

void ClipboardFlyoutWindow::ClearActiveTabAll() {
    (void)storage_.ClearAll(view_state_.activeTab);
    EvictUploadedThumbnails();
    text_layout_cache_.clear();
    text_layout_cache_.rehash(0);
    text_layout_lru_.clear();
    CancelSmoothScroll(0.0f);
    selected_item_id_ = 0;
    view_state_.selectedItemId = 0;
    view_state_.hoveredItemId = 0;
    view_state_.hoveredRegion = HitRegionType::None;
    ReloadActiveItems(true);
    RenderFrame();
    if (ctx_.renderEngine) {
        ctx_.renderEngine->TrimDxgiDevice();
    }
}

bool ClipboardFlyoutWindow::OnInternalDragOver(POINT screen_pt) {
    if (!visible_ || view_state_.activeTab != Tab::Pinned || view_state_.draggingItemId == 0) {
        if (view_state_.showDropIndicator) {
            view_state_.showDropIndicator = false;
            if (visible_) RenderFrame();
        }
        return false;
    }

    const HWND hwnd = GetHwnd();
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }

    POINT client_pt = screen_pt;
    if (!::ScreenToClient(hwnd, &client_pt)) {
        return false;
    }

    const float dip_y = PxToDip(client_pt.y);
    if (dip_y < kViewportTopDip || dip_y > Layout::WINDOW_HEIGHT) {
        OnInternalDragLeave();
        return false;
    }

    is_reordering_ = true;
    UpdateReorderingAtClientPoint(client_pt.x, client_pt.y);
    return true;
}

void ClipboardFlyoutWindow::OnInternalDragLeave() {
    drag_auto_scroll_speed_dip_ = 0.0f;
    if (drag_scroll_timer_ != 0 && IsValid()) {
        ::KillTimer(GetHwnd(), TIMER_ID_DRAG_SCROLL);
        drag_scroll_timer_ = 0;
    }
    if (view_state_.showDropIndicator) {
        view_state_.showDropIndicator = false;
        if (visible_) RenderFrame();
    }
}

bool ClipboardFlyoutWindow::OnInternalDrop(POINT screen_pt) {
    OnInternalDragLeave();
    if (!visible_ || view_state_.activeTab != Tab::Pinned || view_state_.draggingItemId == 0) {
        return false;
    }

    const HWND hwnd = GetHwnd();
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }

    POINT client_pt = screen_pt;
    if (!::ScreenToClient(hwnd, &client_pt)) {
        return false;
    }

    const uint64_t drag_id = view_state_.draggingItemId;
    const float dip_y = PxToDip(client_pt.y);
    const DropTargetSlot slot = list_layout_.CalculateDropSlot(dip_y, drag_id, active_items_, view_state_);
    CancelReordering(false);

    bool moved = false;
    if (slot.isEffectiveMove && storage_.MovePinnedItem(drag_id, slot.targetItemIndex)) {
        view_state_.selectedItemId = drag_id;
        selected_item_id_ = drag_id;
        ReloadActiveItems(false);
        moved = true;
    }
    RenderFrame();
    return moved;
}

void ClipboardFlyoutWindow::UpdateReorderingAtClientPoint(int px_x, int px_y) {
    if (!visible_ || view_state_.activeTab != Tab::Pinned || view_state_.draggingItemId == 0) {
        return;
    }

    last_reorder_client_pt_ = {px_x, px_y};
    const float dip_y = PxToDip(px_y);

    constexpr float kEdgeZoneDip = 32.0f;
    constexpr float kMaxSpeedDip = 9.0f;
    float speed = 0.0f;
    if (dip_y < kViewportTopDip + kEdgeZoneDip) {
        speed = -kMaxSpeedDip * std::clamp((kViewportTopDip + kEdgeZoneDip - dip_y) / kEdgeZoneDip, 0.0f, 1.0f);
    } else if (dip_y > Layout::WINDOW_HEIGHT - kEdgeZoneDip) {
        speed = kMaxSpeedDip * std::clamp((dip_y - (Layout::WINDOW_HEIGHT - kEdgeZoneDip)) / kEdgeZoneDip, 0.0f, 1.0f);
    }
    drag_auto_scroll_speed_dip_ = speed;

    if (std::abs(speed) > 0.1f && drag_scroll_timer_ == 0) {
        drag_scroll_timer_ = ::SetTimer(GetHwnd(), TIMER_ID_DRAG_SCROLL, 16, nullptr);
    } else if (std::abs(speed) <= 0.1f && drag_scroll_timer_ != 0) {
        ::KillTimer(GetHwnd(), TIMER_ID_DRAG_SCROLL);
        drag_scroll_timer_ = 0;
    }

    const DropTargetSlot slot =
        list_layout_.CalculateDropSlot(dip_y, view_state_.draggingItemId, active_items_, view_state_);
    if (view_state_.showDropIndicator != slot.isEffectiveMove ||
        (slot.isEffectiveMove && std::abs(view_state_.dropIndicatorY - slot.indicatorContentY) > 0.5f)) {
        view_state_.showDropIndicator = slot.isEffectiveMove;
        view_state_.dropIndicatorY = slot.indicatorContentY;
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::FinishReorderingDrop(int /*px_x*/, int px_y) {
    if (!visible_ || view_state_.activeTab != Tab::Pinned || view_state_.draggingItemId == 0) {
        CancelReordering(true);
        return;
    }

    const uint64_t drag_id = view_state_.draggingItemId;
    const float dip_y = PxToDip(px_y);
    const DropTargetSlot slot = list_layout_.CalculateDropSlot(dip_y, drag_id, active_items_, view_state_);
    CancelReordering(false);

    if (slot.isEffectiveMove && storage_.MovePinnedItem(drag_id, slot.targetItemIndex)) {
        view_state_.selectedItemId = drag_id;
        selected_item_id_ = drag_id;
        ReloadActiveItems(false);
    }
    RenderFrame();
}

void ClipboardFlyoutWindow::CancelReordering(bool redraw) {
    is_reordering_ = false;
    drag_auto_scroll_speed_dip_ = 0.0f;
    if (drag_scroll_timer_ != 0 && IsValid()) {
        ::KillTimer(GetHwnd(), TIMER_ID_DRAG_SCROLL);
        drag_scroll_timer_ = 0;
    }
    view_state_.draggingItemId = 0;
    view_state_.showDropIndicator = false;
    if (redraw && visible_) RenderFrame();
}

void ClipboardFlyoutWindow::StartExternalOleDrag(uint64_t drag_id) {
    if (drag_id == 0 || is_starting_ole_drag_) {
        return;
    }

    if (const HWND hwnd = GetHwnd(); hwnd && ::GetCapture() == hwnd) {
        ::ReleaseCapture();
    }

    is_starting_ole_drag_ = true;
    is_mouse_down_ = false;
    pressed_hit_ = HitTestResult{};
    view_state_.draggingItemId = drag_id;
    view_state_.hoveredItemId = 0;
    view_state_.hoveredRegion = HitRegionType::None;
    RenderFrame();

    RawClipboardPayload payload{};
    const bool loaded = storage_.LoadItemPayload(drag_id, payload, false);
    std::wstring image_path;
    if (loaded) {
        if (const auto item = storage_.FindItemById(drag_id)) {
            if (!item->imageFileName.empty()) {
                image_path = storage_.GetSafeFullPath(item->imageFileName);
            }
        }
    }

    if (loaded && visible_ && IsValid()) {
        input_injector_.SetDragInProgress(true);
        (void)OleDragDrop::PerformDragDrop(payload, image_path);
        input_injector_.SetDragInProgress(false);
    }

    is_starting_ole_drag_ = false;
    CancelReordering(false);

    POINT pt{};
    if (visible_ && IsValid() && ::GetCursorPos(&pt)) {
        RECT rc{};
        if (::GetWindowRect(GetHwnd(), &rc) && ::PtInRect(&rc, pt)) {
            POINT client_pt = pt;
            ::ScreenToClient(GetHwnd(), &client_pt);
            const HitTestResult post_hit = list_layout_.HitTest(
                PxToDip(client_pt.x), PxToDip(client_pt.y), active_items_, view_state_);
            view_state_.hoveredItemId = post_hit.itemId;
            view_state_.hoveredRegion = post_hit.region;
        }
    }
    if (visible_) RenderFrame();
}

void ClipboardFlyoutWindow::OnDragScrollTimer() {
    if (!visible_ || view_state_.activeTab != Tab::Pinned ||
        view_state_.draggingItemId == 0 || std::abs(drag_auto_scroll_speed_dip_) <= 0.1f) {
        if (drag_scroll_timer_ != 0 && IsValid()) {
            ::KillTimer(GetHwnd(), TIMER_ID_DRAG_SCROLL);
            drag_scroll_timer_ = 0;
        }
        return;
    }
    const float prev = view_state_.scrollOffsetY;
    CancelSmoothScroll(ClampScrollOffset(prev + drag_auto_scroll_speed_dip_));
    if (std::abs(view_state_.scrollOffsetY - prev) > 0.1f) {
        const DropTargetSlot slot = list_layout_.CalculateDropSlot(
            PxToDip(last_reorder_client_pt_.y), view_state_.draggingItemId, active_items_, view_state_);
        view_state_.showDropIndicator = slot.isEffectiveMove;
        view_state_.dropIndicatorY = slot.indicatorContentY;
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::SwitchActiveTab(Tab tab) {
    if (view_state_.activeTab == tab) return;
    view_state_.activeTab = tab;
    CancelSmoothScroll(0.0f);
    ReloadActiveItems(true);
    RenderFrame();
}

void ClipboardFlyoutWindow::OnMouseMove(int px_x, int px_y, WPARAM wparam) {
    const HWND hwnd = GetHwnd();
    if (!hwnd) return;

    if ((is_mouse_down_ || is_dragging_window_ || view_state_.isDraggingScrollbar) &&
        (wparam & MK_LBUTTON) == 0) {
        is_mouse_down_ = false;
        is_dragging_window_ = false;
        view_state_.isDraggingScrollbar = false;
        if (::GetCapture() == hwnd) {
            ::ReleaseCapture();
        }
    }

    if (is_dragging_window_) {
        HideActionTooltip();
        POINT cur{};
        if (::GetCursorPos(&cur)) {
            const int dx = cur.x - drag_start_cursor_pt_.x;
            const int dy = cur.y - drag_start_cursor_pt_.y;
            int new_x = drag_start_win_pos_.x + dx;
            int new_y = drag_start_win_pos_.y + dy;
            has_custom_position_ = true;

            RECT win_rc{};
            int win_w = 0, win_h = 0;
            if (::GetWindowRect(hwnd, &win_rc)) {
                win_w = win_rc.right - win_rc.left;
                win_h = win_rc.bottom - win_rc.top;
            }
            HMONITOR mon = ::MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(mi)};
            bool snapped = false;
            if (::GetMonitorInfoW(mon, &mi) && win_w > 0 && win_h > 0) {
                constexpr int kSnapDist = 16;
                const RECT& wa = mi.rcWork;
                if (std::abs(new_x - wa.left) <= kSnapDist) {
                    new_x = wa.left;
                    snapped = true;
                } else if (std::abs((new_x + win_w) - wa.right) <= kSnapDist) {
                    new_x = wa.right - win_w;
                    snapped = true;
                }
                if (std::abs(new_y - wa.top) <= kSnapDist) {
                    new_y = wa.top;
                    snapped = true;
                } else if (std::abs((new_y + win_h) - wa.bottom) <= kSnapDist) {
                    new_y = wa.bottom - win_h;
                    snapped = true;
                }
            }
            is_edge_snapped_ = snapped;
            ::SetWindowPos(hwnd, HWND_TOPMOST, new_x, new_y,
                           0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            if (::GetWindowRect(hwnd, &win_rc)) {
                input_injector_.SetPopupMonitoring(hwnd, true, win_rc, target_foreground_hwnd_);
            }
        }
        return;
    }

    if (view_state_.isDraggingScrollbar) {
        HideActionTooltip();
        const float total_h = list_layout_.CalculateTotalContentHeight(active_items_);
        const ScrollbarMetrics sb = CalculateScrollbarMetrics(total_h, view_state_.scrollOffsetY);
        if (sb.isVisible) {
            const float thumb_top = std::clamp(
                PxToDip(px_y) - scrollbar_drag_grab_offset_dip_, sb.trackTop, sb.trackBottom - sb.thumbHeight);
            const float next_scroll = ((thumb_top - sb.trackTop) / sb.scrollableTrackHeight) * sb.maxScroll;
            if (std::abs(next_scroll - view_state_.scrollOffsetY) > 0.1f) {
                CancelSmoothScroll(ClampScrollOffset(next_scroll));
                RenderFrame();
            }
        }
        return;
    }

    if (!tracking_mouse_leave_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        if (::TrackMouseEvent(&tme)) tracking_mouse_leave_ = true;
    }

    const float dip_x = PxToDip(px_x);
    const float dip_y = PxToDip(px_y);

    // Card drag: start OLE drag-and-drop (which also handles Pinned reorder via RegisterInternalDropTarget)
    if (is_mouse_down_ && !is_starting_ole_drag_ &&
        pressed_hit_.region == HitRegionType::CardBody && pressed_hit_.itemId != 0) {
        const int drag_dx = (std::max)(4, ::GetSystemMetrics(SM_CXDRAG));
        const int drag_dy = (std::max)(4, ::GetSystemMetrics(SM_CYDRAG));
        if (std::abs(px_x - press_client_pt_.x) >= drag_dx ||
            std::abs(px_y - press_client_pt_.y) >= drag_dy) {
            StartExternalOleDrag(pressed_hit_.itemId);
            return;
        }
    }

    const HitTestResult hit = list_layout_.HitTest(dip_x, dip_y, active_items_, view_state_);
    if (hit.itemId != view_state_.hoveredItemId || hit.region != view_state_.hoveredRegion) {
        view_state_.hoveredItemId = hit.itemId;
        view_state_.hoveredRegion = hit.region;
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::OnMouseLeave() {
    tracking_mouse_leave_ = false;
    HideActionTooltip();
    if (view_state_.hoveredItemId != 0 || view_state_.hoveredRegion != HitRegionType::None) {
        view_state_.hoveredItemId = 0;
        view_state_.hoveredRegion = HitRegionType::None;
        if (visible_) RenderFrame();
    }
}

void ClipboardFlyoutWindow::OnLButtonDown(int px_x, int px_y) {
    const HWND hwnd = GetHwnd();
    if (!hwnd) return;
    HideActionTooltip();
    const float dip_x = PxToDip(px_x);
    const float dip_y = PxToDip(px_y);
    const HitTestResult hit = list_layout_.HitTest(dip_x, dip_y, active_items_, view_state_);

    pressed_hit_ = hit;
    press_client_pt_ = {px_x, px_y};
    is_mouse_down_ = false;
    is_reordering_ = false;
    is_starting_ole_drag_ = false;

    switch (hit.region) {
        case HitRegionType::TopBarDragArea: {
            RECT win_rc{};
            if (::GetCursorPos(&drag_start_cursor_pt_) && ::GetWindowRect(hwnd, &win_rc)) {
                drag_start_win_pos_ = {win_rc.left, win_rc.top};
                is_dragging_window_ = true;
                ::SetCapture(hwnd);
            }
            return;
        }

        case HitRegionType::Scrollbar: {
            const float total_h = list_layout_.CalculateTotalContentHeight(active_items_);
            const ScrollbarMetrics sb = CalculateScrollbarMetrics(total_h, view_state_.scrollOffsetY);
            if (sb.isVisible) {
                CancelSmoothScroll(view_state_.scrollOffsetY);
                view_state_.isDraggingScrollbar = true;
                if (dip_y >= sb.thumbTop && dip_y <= sb.thumbBottom) {
                    scrollbar_drag_grab_offset_dip_ = dip_y - sb.thumbTop;
                } else {
                    scrollbar_drag_grab_offset_dip_ = sb.thumbHeight * 0.5f;
                    const float thumb_top = std::clamp(
                        dip_y - scrollbar_drag_grab_offset_dip_, sb.trackTop, sb.trackBottom - sb.thumbHeight);
                    CancelSmoothScroll(
                        ClampScrollOffset(((thumb_top - sb.trackTop) / sb.scrollableTrackHeight) * sb.maxScroll));
                    const ScrollbarMetrics updated_sb =
                        CalculateScrollbarMetrics(total_h, view_state_.scrollOffsetY);
                    scrollbar_drag_grab_offset_dip_ = dip_y - updated_sb.thumbTop;
                }
                ::SetCapture(hwnd);
                RenderFrame();
            }
            return;
        }

        case HitRegionType::CardBody:
            is_mouse_down_ = true;
            if (hit.itemId != 0 && hit.itemId != view_state_.selectedItemId) {
                view_state_.selectedItemId = hit.itemId;
                selected_item_id_ = hit.itemId;
                RenderFrame();
            }
            ::SetCapture(hwnd);
            return;

        case HitRegionType::TabHistory:
        case HitRegionType::TabPinned:
        case HitRegionType::ClearAllButton:
        case HitRegionType::CardPinButton:
        case HitRegionType::CardPlainPasteButton:
        case HitRegionType::CardDeleteButton:
            is_mouse_down_ = true;
            ::SetCapture(hwnd);
            return;

        default:
            pressed_hit_ = HitTestResult{};
            return;
    }
}

void ClipboardFlyoutWindow::OnLButtonUp(int px_x, int px_y) {
    // Snapshot state BEFORE calling ReleaseCapture(), which synchronously fires WM_CAPTURECHANGED!
    const bool was_dragging_window = is_dragging_window_;
    const bool was_dragging_scrollbar = view_state_.isDraggingScrollbar;
    const bool was_reordering = is_reordering_;
    const bool was_down = is_mouse_down_;
    const bool was_ole_drag = is_starting_ole_drag_;
    const HitTestResult pressed = pressed_hit_;

    is_dragging_window_ = false;
    view_state_.isDraggingScrollbar = false;
    is_mouse_down_ = false;
    is_starting_ole_drag_ = false;
    pressed_hit_ = HitTestResult{};

    const HWND hwnd = GetHwnd();
    if (hwnd && ::GetCapture() == hwnd) {
        ::ReleaseCapture();
    }

    if (was_dragging_window) {
        if (hwnd && ::IsWindow(hwnd)) {
            RECT win_rc{};
            if (::GetWindowRect(hwnd, &win_rc)) {
                input_injector_.SetPopupMonitoring(hwnd, true, win_rc, target_foreground_hwnd_);
            }
        }
        return;
    }

    if (was_dragging_scrollbar) {
        RenderFrame();
        return;
    }

    if (was_reordering) {
        FinishReorderingDrop(px_x, px_y);
        return;
    }

    if (!was_down || was_ole_drag) {
        return;
    }

    const float dip_x = PxToDip(px_x);
    const float dip_y = PxToDip(px_y);
    const HitTestResult up_hit = list_layout_.HitTest(dip_x, dip_y, active_items_, view_state_);
    if (up_hit.region != pressed.region || up_hit.itemId != pressed.itemId) {
        view_state_.hoveredItemId = up_hit.itemId;
        view_state_.hoveredRegion = up_hit.region;
        RenderFrame();
        return;
    }

    switch (up_hit.region) {
        case HitRegionType::TabHistory:
            SwitchActiveTab(Tab::History);
            break;

        case HitRegionType::TabPinned:
            SwitchActiveTab(Tab::Pinned);
            break;

        case HitRegionType::ClearAllButton:
            ClearActiveTabAll();
            break;

        case HitRegionType::CardPinButton:
            if (up_hit.itemId != 0) {
                view_state_.selectedItemId = up_hit.itemId;
                selected_item_id_ = up_hit.itemId;
                ToggleSelectedOrIdPin(up_hit.itemId);
                POINT cur{};
                if (hwnd && ::GetCursorPos(&cur) && ::ScreenToClient(hwnd, &cur)) {
                    const HitTestResult post_hit = list_layout_.HitTest(
                        PxToDip(cur.x), PxToDip(cur.y), active_items_, view_state_);
                    view_state_.hoveredItemId = post_hit.itemId;
                    view_state_.hoveredRegion = post_hit.region;
                    RenderFrame();
                }
            }
            break;

        case HitRegionType::CardPlainPasteButton:
            if (up_hit.itemId != 0) {
                PasteItem(up_hit.itemId, true, true);
            }
            break;

        case HitRegionType::CardDeleteButton:
            if (up_hit.itemId != 0) {
                DeleteSelectedOrId(up_hit.itemId);
                POINT cur{};
                if (hwnd && ::GetCursorPos(&cur) && ::ScreenToClient(hwnd, &cur)) {
                    const HitTestResult post_hit = list_layout_.HitTest(
                        PxToDip(cur.x), PxToDip(cur.y), active_items_, view_state_);
                    view_state_.hoveredItemId = post_hit.itemId;
                    view_state_.hoveredRegion = post_hit.region;
                    RenderFrame();
                }
            }
            break;

        case HitRegionType::CardBody:
            if (up_hit.itemId != 0) {
                const bool shift_down = os::uiaccess::IsAsyncKeyDownWithFallback(VK_SHIFT);
                PasteItem(up_hit.itemId, shift_down, true);
            }
            break;

        default:
            break;
    }
}

void ClipboardFlyoutWindow::OnRButtonUp(int px_x, int px_y) {
    if (!visible_) return;
    const float dip_x = PxToDip(px_x);
    const float dip_y = PxToDip(px_y);
    const HitTestResult hit = list_layout_.HitTest(dip_x, dip_y, active_items_, view_state_);
    if (hit.itemId != 0 &&
        (hit.region == HitRegionType::CardBody || hit.region == HitRegionType::CardPlainPasteButton)) {
        if (const auto item = storage_.FindItemById(hit.itemId)) {
            if (CanPlainTextPaste(*item)) {
                view_state_.selectedItemId = hit.itemId;
                selected_item_id_ = hit.itemId;
                PasteItem(hit.itemId, true, true);
            }
        }
    }
}

void ClipboardFlyoutWindow::CancelSmoothScroll(float synced_offset_y) noexcept {
    smooth_scroll_.Cancel(&anim_host_, synced_offset_y);
    view_state_.scrollOffsetY = synced_offset_y;
    scroll_offset_y_ = synced_offset_y;
    target_scroll_offset_y_ = synced_offset_y;
}

void ClipboardFlyoutWindow::UpdateHoverAfterScroll() {
    POINT cur{};
    if (IsValid() && ::GetCursorPos(&cur) && ::ScreenToClient(GetHwnd(), &cur)) {
        if (is_reordering_) {
            UpdateReorderingAtClientPoint(cur.x, cur.y);
            return;
        }
        const HitTestResult hit =
            list_layout_.HitTest(PxToDip(cur.x), PxToDip(cur.y), active_items_, view_state_);
        view_state_.hoveredItemId = hit.itemId;
        view_state_.hoveredRegion = hit.region;
    }
}

void ClipboardFlyoutWindow::OnMouseWheel(short wheel_delta) {
    if (!visible_ || active_items_.empty() || wheel_delta == 0) return;
    HideActionTooltip();

    const float steps = static_cast<float>(wheel_delta) / static_cast<float>(WHEEL_DELTA);
    const float total_h = list_layout_.CalculateTotalContentHeight(active_items_);
    const float max_scroll = (std::max)(0.0f, total_h - Layout::VIEWPORT_HEIGHT);
    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(14.0f, Layout::VIEWPORT_HEIGHT);

    if (is_reordering_ || max_scroll <= 0.05f || !anim_owner_) {
        const float direct_target = std::clamp(view_state_.scrollOffsetY - steps * notch_dist, 0.0f, max_scroll);
        CancelSmoothScroll(direct_target);
        UpdateHoverAfterScroll();
        if (!is_reordering_) {
            RenderFrame();
        }
        return;
    }

    in_wheel_dispatch_ = true;
    wheel_frame0_changed_ = false;
    smooth_scroll_.HandleWheel(
        anim_owner_.get(),
        view_state_.scrollOffsetY,
        max_scroll,
        steps,
        notch_dist,
        [this](float new_offset_dip) {
            const float cur_total_h = list_layout_.CalculateTotalContentHeight(active_items_);
            const float cur_max_scroll = (std::max)(0.0f, cur_total_h - Layout::VIEWPORT_HEIGHT);
            const float clamped = std::clamp(new_offset_dip, 0.0f, cur_max_scroll);
            if (std::abs(clamped - view_state_.scrollOffsetY) > 0.05f) {
                view_state_.scrollOffsetY = clamped;
                scroll_offset_y_ = clamped;
                target_scroll_offset_y_ = clamped;
                UpdateHoverAfterScroll();
                if (in_wheel_dispatch_) {
                    wheel_frame0_changed_ = true;
                } else if (visible_ && IsValid()) {
                    surface_.Invalidate();
                    ::InvalidateRect(GetHwnd(), nullptr, FALSE);
                }
            }
        },
        wheel_delta);
    in_wheel_dispatch_ = false;
    if (wheel_frame0_changed_ && visible_) {
        RenderFrame();
    }
}

void ClipboardFlyoutWindow::OnPaint() {
    if (const HWND hwnd = GetHwnd()) {
        PAINTSTRUCT ps{};
        ::BeginPaint(hwnd, &ps);
        if (visible_) RenderFrame();
        ::EndPaint(hwnd, &ps);
    }
}

void ClipboardFlyoutWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    if (!visible_ || is_showing_popup_) return;
    const int32_t win_w = DipToPhysical(Layout::WINDOW_WIDTH, new_dpi);
    const int32_t win_h = DipToPhysical(Layout::WINDOW_HEIGHT, new_dpi);
    const RECT suggested_rc = os::Win32Window::ToWin32Rect(suggested_rect);
    HMONITOR mon = ::MonitorFromRect(&suggested_rc, MONITOR_DEFAULTTONEAREST);
    const POINT clamped_pt = ClampOriginToMonitorWorkArea(
        mon, POINT{suggested_rect.left, suggested_rect.top}, win_w, win_h);
    (void)surface_.Resize(win_w, win_h, new_dpi);
    ::SetWindowPos(GetHwnd(), nullptr, clamped_pt.x, clamped_pt.y,
                   win_w, win_h, SWP_NOZORDER | SWP_NOACTIVATE);
    RECT win_rc{};
    if (::GetWindowRect(GetHwnd(), &win_rc)) {
        input_injector_.SetPopupMonitoring(GetHwnd(), true, win_rc, target_foreground_hwnd_);
    }
    CancelSmoothScroll(ClampScrollOffset(view_state_.scrollOffsetY));
    RenderFrame();
}

std::optional<LRESULT> ClipboardFlyoutWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_DESTROY:
            CancelSmoothScroll(0.0f);
            DestroyActionTooltipWindow();
            if (drop_target_registered_ && GetHwnd()) {
                OleDragDrop::RevokeInternalDropTarget(GetHwnd());
                drop_target_registered_ = false;
            }
            break;

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_ACTIVATE:
            if (LOWORD(wparam) == WA_INACTIVE && visible_ && !is_showing_popup_ && !is_starting_ole_drag_) {
                const HWND other = reinterpret_cast<HWND>(lparam);
                if (other != target_foreground_hwnd_) {
                    HideFlyout(true, true);
                }
            }
            return 0;

        case WM_CAPTURECHANGED:
            is_dragging_window_ = false;
            if (view_state_.isDraggingScrollbar) {
                view_state_.isDraggingScrollbar = false;
                if (visible_) RenderFrame();
            }
            if (is_reordering_ && !is_starting_ole_drag_) {
                CancelReordering(visible_);
            }
            is_mouse_down_ = false;
            pressed_hit_ = HitTestResult{};
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_MOUSEMOVE:       OnMouseMove(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam), wparam); return 0;
        case WM_MOUSELEAVE:      OnMouseLeave(); return 0;
        case WM_LBUTTONDOWN:     OnLButtonDown(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)); return 0;
        case WM_LBUTTONDBLCLK:   OnLButtonDown(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)); return 0;
        case WM_LBUTTONUP:       OnLButtonUp(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)); return 0;
        case WM_RBUTTONUP:       OnRButtonUp(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)); return 0;
        case WM_MOUSEWHEEL:      OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wparam)); return 0;
        case WM_APP_MOUSE_WHEEL: OnMouseWheel(static_cast<short>(HIWORD(wparam))); return 0;

        case WM_APP_EXTERNAL_CLICK:
            if (visible_) HideFlyout(true);
            return 0;

        case WM_APP_EXTERNAL_FALLBACK:
            if (visible_) {
                if (wparam == 1) {
                    InputInjector::HandleCaptureStartFallback(reinterpret_cast<HWND>(lparam));
                } else {
                    InputInjector::CheckExternalInteractionFallback();
                }
            }
            return 0;

        case WM_APP_ITEMS_CHANGED:
            if (visible_) { ReloadActiveItems(false); RenderFrame(); }
            return 0;

        case WM_APP_WORK_COMPLETE:
            DrainUiCompletions();
            return 0;

        case WM_APP_NAV_KEY:
            if (visible_) {
                switch (wparam) {
                    case VK_UP:    MoveSelectionBy(-1); break;
                    case VK_DOWN:  MoveSelectionBy(1); break;
                    case VK_PRIOR: MoveSelectionBy(-4); break;
                    case VK_NEXT:  MoveSelectionBy(4); break;
                    case VK_HOME:  MoveSelectionBy(-100000); break;
                    case VK_END:   MoveSelectionBy(100000); break;
                    case VK_TAB:
                        SwitchActiveTab(view_state_.activeTab == Tab::History ? Tab::Pinned : Tab::History);
                        break;
                    case 'C':
                        ClearActiveTabAll();
                        break;
                    default: break;
                }
            }
            return 0;

        case WM_TIMER:
            if (wparam == TIMER_ID_DRAG_SCROLL) { OnDragScrollTimer(); return 0; }
            if (wparam == TIMER_ID_ENTRANCE_ANIM) {
                const float elapsed = static_cast<float>(::GetTickCount64() - entrance_anim_start_tick_);
                const float t = std::clamp(elapsed / Layout::ENTRANCE_DURATION_MS, 0.0f, 1.0f);
                entrance_anim_progress_ = (t >= 1.0f) ? 1.0f : (1.0f - std::pow(2.0f, -10.0f * t));
                if (t >= 1.0f) StopEntranceAnimation();
                if (visible_) RenderFrame();
                return 0;
            }
            if (auto anim_res = anim_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                anim_res.has_value()) {
                return anim_res;
            }
            break;

        case WM_HOTKEY:
            if (!visible_) return 0;
            switch (static_cast<int>(wparam)) {
                case HOTKEY_ID_ESC:         HideFlyout(true); break;
                case HOTKEY_ID_UP:          MoveSelectionBy(-1); break;
                case HOTKEY_ID_DOWN:        MoveSelectionBy(1); break;
                case HOTKEY_ID_ENTER:       PasteSelectedItem(false); break;
                case HOTKEY_ID_SHIFT_ENTER: PasteSelectedItem(true); break;
                case HOTKEY_ID_DELETE:      DeleteSelectedOrId(0); break;
                case HOTKEY_ID_TAB_NAV:
                    SwitchActiveTab(view_state_.activeTab == Tab::History ? Tab::Pinned : Tab::History);
                    break;
                case HOTKEY_ID_CLEAR_ALL:
                    ClearActiveTabAll();
                    break;
                default: break;
            }
            return 0;

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (!visible_) return 0;
            if (wparam == VK_ESCAPE) { HideFlyout(true); return 0; }
            if (wparam == VK_UP)     { MoveSelectionBy(-1); return 0; }
            if (wparam == VK_DOWN)   { MoveSelectionBy(1); return 0; }
            if (wparam == VK_PRIOR)  { MoveSelectionBy(-4); return 0; }
            if (wparam == VK_NEXT)   { MoveSelectionBy(4); return 0; }
            if (wparam == VK_HOME)   { MoveSelectionBy(-100000); return 0; }
            if (wparam == VK_END)    { MoveSelectionBy(100000); return 0; }
            if (wparam == VK_RETURN) {
                PasteSelectedItem(os::uiaccess::IsAsyncKeyDownWithFallback(VK_SHIFT));
                return 0;
            }
            if (wparam == VK_DELETE) { DeleteSelectedOrId(0); return 0; }
            if (wparam == VK_TAB) {
                SwitchActiveTab(view_state_.activeTab == Tab::History ? Tab::Pinned : Tab::History);
                return 0;
            }
            if (wparam == 'C') {
                ClearActiveTabAll();
                return 0;
            }
            break;

        default: break;
    }
    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

void ClipboardFlyoutWindow::EnqueueUiCompletion(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(completion_mutex_);
        completions_.push_back(std::move(fn));
    }
    const HWND target = (GetHwnd() && ::IsWindow(GetHwnd())) ? GetHwnd() : listener_hwnd_;
    if (target && ::IsWindow(target)) {
        if (!::PostMessageW(target, WM_APP_WORK_COMPLETE, 0, 0)) {
            std::lock_guard<std::mutex> lock(completion_mutex_);
            if (!completions_.empty()) completions_.pop_back();
        }
    }
}

void ClipboardFlyoutWindow::DrainUiCompletions() {
    std::deque<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lock(completion_mutex_);
        batch.swap(completions_);
        if (!visible_) {
            completions_.shrink_to_fit();
        }
    }
    for (auto& fn : batch) {
        if (fn) fn();
    }
}

} // namespace liteshell::plugins::clipboard
