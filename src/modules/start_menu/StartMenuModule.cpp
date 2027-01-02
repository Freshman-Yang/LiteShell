#include "os/pch.h"
#include "StartMenuModule.h"

#include "StartAllAppsView.h"
#include "StartBottomBarView.h"
#include "StartMenuState.h"
#include "StartPinnedGridView.h"
#include "common/Constants.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/TextureResourcePool.h"
#include "os/input/InputHookThread.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/UiAccessClient.h"
#include "ui/controls/MessageDialogWindow.h"
#include "os/system/PowerAndSession.h"
#include "os/services/WindowsUpdateService.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "shell_view/AppCatalogBridge.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PinnedItemsManager.h"
#include "ui/Widget.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/PopupMenuWindow.h"
#include "ui/controls/TooltipOverlay.h"

#include <commdlg.h>
#include <cwctype>
#include <shellapi.h>
#include <shlobj.h>
#include <unordered_set>

namespace liteshell::modules {

// ============================================================================
// Pure Geometry & Two-Tone Surface Tint Helpers (Testable without HWND)
// ============================================================================

StartMenuTwoToneTints ResolveStartMenuTwoToneTints(
    const core::ResolvedTheme& theme,
    bool backdrop_succeeded) noexcept {
    StartMenuTwoToneTints out{};
    out.upper_sheet_tint = core::ThemeManager::ResolveWindowSurfaceTint(
        theme,
        core::ShellSurfaceKind::StartMenu,
        backdrop_succeeded,
        /*elevated_flyout=*/false);

    const bool translucent = core::ThemeManager::IsBackdropTranslucent(
        theme,
        backdrop_succeeded);

    if (translucent && theme.material_style == core::ShellMaterialStyle::Win11) {
        out.footer_strip_tint = theme.is_dark_mode
            ? ColorRgba{0.040f, 0.040f, 0.055f, 0.28f}  // #0A0A0E shaded over dark DWM Acrylic
            : ColorRgba{0.840f, 0.840f, 0.878f, 0.16f}; // #D6D6E0 shaded over light DWM Acrylic
        return out;
    }

    if (theme.is_dark_mode) {
        out.footer_strip_tint.r = std::clamp(out.upper_sheet_tint.r * 0.72f, 0.05f, 1.0f);
        out.footer_strip_tint.g = std::clamp(out.upper_sheet_tint.g * 0.72f, 0.05f, 1.0f);
        out.footer_strip_tint.b = std::clamp(out.upper_sheet_tint.b * 0.75f, 0.06f, 1.0f);
        out.footer_strip_tint.a = translucent
                                      ? std::clamp(out.upper_sheet_tint.a + 0.08f, 0.0f, 0.96f)
                                      : std::clamp(out.upper_sheet_tint.a + 0.02f, 0.92f, 1.0f);
    } else {
        out.footer_strip_tint.r = std::clamp(out.upper_sheet_tint.r * 0.93f, 0.0f, 1.0f);
        out.footer_strip_tint.g = std::clamp(out.upper_sheet_tint.g * 0.93f, 0.0f, 1.0f);
        out.footer_strip_tint.b = std::clamp(out.upper_sheet_tint.b * 0.94f, 0.0f, 1.0f);
        out.footer_strip_tint.a = translucent
                                      ? std::clamp(out.upper_sheet_tint.a + 0.06f, 0.0f, 0.96f)
                                      : std::clamp(out.upper_sheet_tint.a + 0.02f, 0.94f, 1.0f);
    }
    return out;
}

RectI ComputeStartMenuPanelBoundsPx(
    const RectI& mon_rect,
    const RectI& work_rect,
    uint32_t dpi,
    std::string_view taskbar_alignment,
    int32_t taskbar_height_dip) noexcept {
    const int32_t clamped_tb_dip = (std::max)(24, taskbar_height_dip);
    const int32_t margin_px = DipToPhysical(StartMenuLayoutMetrics::kEdgeMarginDip, dpi);
    const int32_t taskbar_full_px = DipToPhysical(static_cast<float>(clamped_tb_dip), dpi);

    // Bottom edge of available region above expanded taskbar (12 DIP gap)
    const int32_t taskbar_top_px = (std::min)(work_rect.bottom, mon_rect.bottom - taskbar_full_px);
    const int32_t avail_w = (std::max)(260, work_rect.Width() - margin_px * 2);
    const int32_t avail_h = (std::max)(300, (taskbar_top_px - work_rect.top) - margin_px * 2);

    const int32_t panel_w_px = (std::min)(
        DipToPhysical(StartMenuLayoutMetrics::kNominalPanelWidthDip, dpi),
        avail_w);
    const int32_t panel_h_px = (std::min)(
        DipToPhysical(StartMenuLayoutMetrics::kNominalPanelHeightDip, dpi),
        avail_h);

    int32_t x_px = work_rect.left + margin_px;
    if (taskbar_alignment != "left") {
        x_px = mon_rect.left + (mon_rect.Width() - panel_w_px) / 2;
    }
    x_px = std::clamp(
        x_px,
        work_rect.left + margin_px,
        (std::max)(work_rect.left + margin_px, work_rect.right - margin_px - panel_w_px));

    int32_t y_px = taskbar_top_px - margin_px - panel_h_px;
    y_px = std::clamp(
        y_px,
        work_rect.top + margin_px,
        (std::max)(work_rect.top + margin_px, taskbar_top_px - margin_px - panel_h_px));

    return RectI::FromXYWH(x_px, y_px, panel_w_px, panel_h_px);
}

namespace {

inline constexpr wchar_t kStartMenuWindowClass[] = L"LiteShell_StartMenuHostWnd";
inline constexpr UINT_PTR kTimerIdCrossPageHover = 0x3301;
inline constexpr UINT_PTR kTimerIdTouchLongPress = 0x3302;
inline constexpr UINT_PTR kTimerIdDragOpenWatch = 0x3303;
inline constexpr UINT_PTR kTimerIdOutsideWatch = 0x3304;
inline constexpr UINT kDragOpenWatchIntervalMs = 60;
inline constexpr UINT kOutsideWatchIntervalMs = 40;
inline constexpr uint64_t kOpenDeactivateGraceMs = 250;
inline constexpr uint64_t kDeactivateToggleDebounceMs = 180;
inline constexpr UINT kMsgCopyGlobalData = 0x0049; // WM_COPYGLOBALDATA for UIAccess WM_DROPFILES
inline constexpr UINT kMsgCatalogUpdated = WM_APP + 62;

inline constexpr uint64_t kStartMenuTransitionTag = 0x57A87001ULL;
inline constexpr uint64_t kStartSubViewTransitionTag = 0x57A87002ULL;

struct AsyncModuleLifetime {
    std::atomic<bool> alive{true};
};

[[nodiscard]] bool IsAnyMouseButtonDown() noexcept {
    return os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
}

[[nodiscard]] bool IsCursorOnTaskbarWindow(POINT pt) noexcept {
    return os::Win32Window::IsCursorOnTaskbarWindow(pt);
}

[[nodiscard]] bool IsPointInOwnedPopupMenu(HWND owner_hwnd, POINT pt) noexcept {
    if (owner_hwnd == nullptr) {
        return false;
    }
    auto& shared_popup = ui::PopupMenuWindow::Shared();
    if (!shared_popup.IsMenuOpen() || shared_popup.GetOwnerMenuHwnd() != owner_hwnd) {
        return false;
    }
    if (shared_popup.GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
        return true;
    }
    const HWND hit_hwnd = ::WindowFromPoint(pt);
    if (hit_hwnd == nullptr) {
        return false;
    }
    const HWND root_hit = ::GetAncestor(hit_hwnd, GA_ROOT);
    const HWND check_hwnd = (root_hit != nullptr) ? root_hit : hit_hwnd;
    if (check_hwnd == shared_popup.GetHwnd()) {
        return true;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(check_hwnd, &pid);
    if (pid == ::GetCurrentProcessId()) {
        wchar_t cls_name[64]{};
        if (::GetClassNameW(check_hwnd, cls_name, static_cast<int>(std::size(cls_name))) > 0) {
            const std::wstring_view cls_view(cls_name);
            if (cls_view == L"LiteShell_PopupMenuWnd" ||
                cls_view == L"LiteShell_PopupSubmenuWnd") {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool EndsWithExtIgnoreCase(std::wstring_view path, std::wstring_view ext) noexcept {
    if (path.size() < ext.size()) {
        return false;
    }
    const std::wstring_view tail = path.substr(path.size() - ext.size());
    for (size_t i = 0; i < ext.size(); ++i) {
        if (::towlower(tail[i]) != ::towlower(ext[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsDriveLetterPath(std::wstring_view target) noexcept {
    return target.size() >= 3 && std::iswalpha(target[0]) != 0 &&
           target[1] == L':' && (target[2] == L'\\' || target[2] == L'/');
}

[[nodiscard]] bool IsSynthesizedTouchMouseMessage() noexcept {
    constexpr LPARAM kMipfMask = static_cast<LPARAM>(0xFFFFFF00ULL);
    constexpr LPARAM kMipfFromTouchOrPen = static_cast<LPARAM>(0xFF515700ULL);
    return (::GetMessageExtraInfo() & kMipfMask) == kMipfFromTouchOrPen;
}

[[nodiscard]] std::wstring NormalizePathWithoutTrailingSlash(std::wstring path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

class ScopedPopupFocusGuard {
public:
    explicit ScopedPopupFocusGuard(int32_t& depth_counter) noexcept
        : counter_(depth_counter) {
        ++counter_;
    }
    ~ScopedPopupFocusGuard() noexcept {
        --counter_;
    }

    ScopedPopupFocusGuard(const ScopedPopupFocusGuard&) = delete;
    ScopedPopupFocusGuard& operator=(const ScopedPopupFocusGuard&) = delete;

private:
    int32_t& counter_;
};

} // namespace

// ============================================================================
// StartMenuModule Implementation (Phase 5 Windows 11 Fluent Redesign)
// ============================================================================

class StartMenuModule final : public IShellModule, public os::Win32Window {
public:
    StartMenuModule() = default;
    ~StartMenuModule() noexcept override {
        Shutdown();
    }

    [[nodiscard]] std::string_view GetModuleId() const noexcept override {
        return "LiteShell.Module.StartMenu";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;
        if (ctx_.eventBus == nullptr || ctx_.configCenter == nullptr ||
            ctx_.renderEngine == nullptr || ctx_.brushFontCache == nullptr) {
            return false;
        }

        if (async_lifetime_ != nullptr) {
            async_lifetime_->alive.store(false, std::memory_order_release);
        }
        async_lifetime_ = std::make_shared<AsyncModuleLifetime>();

        const core::AppConfig app_cfg = ctx_.configCenter->GetConfig();
        I18n::SetLanguageByCode(app_cfg.general.language);

        SubscribeEvents();
        if (ctx_.appCatalog != nullptr) {
            const auto lifetime = async_lifetime_;
            ctx_.appCatalog->SetOnCatalogUpdated([this, lifetime]() {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                const HWND hwnd = GetHwnd();
                if (hwnd != nullptr && ::IsWindow(hwnd)) {
                    ::PostMessageW(hwnd, kMsgCatalogUpdated, 0, 0);
                }
            });
        }
        initialized_ = true;
        return true;
    }

    void Start() override {
        // Defer HWND, SwapChainSurface, Widget tree & app catalog scan until first OpenStartMenu()!
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        if (!initialized_ || ctx_.configCenter == nullptr) {
            return;
        }

        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config)) {
            const core::AppConfig cfg = ctx_.configCenter->GetConfig();
            I18n::SetLanguageByCode(cfg.general.language);
            if (grid_view_ != nullptr) {
                // Phase 5: 6 columns x 6 rows (36 items per page)
                grid_view_->SetGridDimensions(
                    StartPinnedGridView::kDefaultColumns,
                    StartPinnedGridView::kDefaultRows);
            }
            if (bottom_bar_ != nullptr) {
                bottom_bar_->SetUserDisplayOptions(
                    cfg.start_menu.hide_user_avatar,
                    cfg.start_menu.hide_user_name);
                if (is_visible_) {
                    bottom_bar_->RefreshUserProfileAsync();
                }
            }
            if (is_visible_) {
                RepositionOnMonitor(active_monitor_);
                widget_host_.InvalidateAll();
                RenderFrameIfNeeded();
            }
        }

        // Theme/material updates are handled via ThemeAndMaterialChangedEvent with exact
        // materialChanged / uiPaletteChanged gating.

        if (HasReloadDomain(domainMask, ConfigReloadDomain::Pinned)) {
            RefreshAllPinStates(is_visible_);
        }
    }

    void TrimResources() override {
        widget_host_.GetAnimations().CancelAll(false);
        StopAuxiliaryTimers();
        if (!is_visible_ && !is_opening_ && !is_closing_anim_) {
            if (grid_view_ != nullptr) {
                grid_view_->ClearRequestedIconTracking();
            }
            if (all_apps_view_ != nullptr) {
                all_apps_view_->ReleaseAllMemory();
            }
            surface_.SuspendSurfaceResources();
        }
    }

    void Shutdown() noexcept override {
        if (!initialized_) {
            return;
        }
        initialized_ = false;

        if (ctx_.appCatalog != nullptr) {
            ctx_.appCatalog->SetOnCatalogUpdated(nullptr);
        }

        if (async_lifetime_ != nullptr) {
            async_lifetime_->alive.store(false, std::memory_order_release);
            async_lifetime_.reset();
        }

        StopAuxiliaryTimers();

        toggle_sub_.Reset();
        dismiss_sub_.Reset();
        flyout_vis_sub_.Reset();
        pinned_changed_sub_.Reset();
        topology_sub_.Reset();
        work_area_sub_.Reset();
        theme_sub_.Reset();
        device_recovered_sub_.Reset();

        is_visible_ = false;
        is_opening_ = false;
        is_closing_anim_ = false;
        drag_hover_noactivate_ = false;
        text_input_active_ = false;
        in_focus_mode_transition_ = false;
        pending_restore_foreground_ = false;
        previous_foreground_hwnd_ = nullptr;
        observed_foreground_hwnd_ = nullptr;
        if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
            ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
        }
        widget_host_.GetAnimations().CancelAll(false);

        if (window_created_ && GetHwnd() != nullptr) {
            drag_drop_engine_.RevokeWindowDropTarget(GetHwnd());
        }
        drag_drop_engine_.Shutdown();

        widget_host_.SetRootWidget(nullptr);
        if (all_apps_view_ != nullptr) {
            all_apps_view_->ReleaseAllMemory();
            all_apps_view_.reset();
        }
        header_bar_.reset();
        grid_view_.reset();
        bottom_bar_.reset();
        root_widget_.reset();

        surface_.Shutdown();
        if (window_created_) {
            Destroy();
            window_created_ = false;
        }
    }

protected:
    // ------------------------------------------------------------------------
    // Win32Window Overrides
    // ------------------------------------------------------------------------

    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        if (msg == kMsgCatalogUpdated) {
            if (all_apps_view_ != nullptr) {
                if (is_visible_ && view_ctrl_.GetActiveView() == StartMenuSubView::AllApps) {
                    all_apps_view_->LoadFromCatalog(true);
                    RenderFrameIfNeeded();
                } else {
                    all_apps_view_->MarkCatalogDirty();
                }
            }
            return 0;
        }

        if (msg == WM_MOUSEACTIVATE) {
            if (!text_input_active_) {
                return MA_NOACTIVATE;
            }
            return MA_ACTIVATE;
        }

        // 1. Toggle Race Prevention & Popup Focus Guard on WM_ACTIVATE(WA_INACTIVE)
        if (msg == WM_ACTIVATE) {
            if (LOWORD(wparam) == WA_INACTIVE) {
                if (is_opening_ || in_focus_mode_transition_ || in_outbound_ole_drag_ || !text_input_active_) {
                    return 0;
                }
                const HWND newly_active = reinterpret_cast<HWND>(lparam);
                auto& shared_popup = ui::PopupMenuWindow::Shared();
                const bool activating_own_popup =
                    (newly_active != nullptr && newly_active == shared_popup.GetHwnd()) ||
                    (shared_popup.IsMenuOpen() &&
                     shared_popup.GetOwnerMenuHwnd() == GetHwnd());
                if (popup_focus_guard_depth_ > 0 || activating_own_popup ||
                    (newly_active != nullptr && ::GetWindow(newly_active, GW_OWNER) == GetHwnd()) ||
                    os::Win32Window::IsTaskbarWindowHandle(newly_active)) {
                    return 0;
                }
                if (is_visible_) {
                    POINT pt{0, 0};
                    ::GetCursorPos(&pt);
                    const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
                    const uint32_t primary_bit = (::GetSystemMetrics(SM_SWAPBUTTON) != 0)
                        ? liteshell::uiaccess::AsyncInputBit::kRButton
                        : liteshell::uiaccess::AsyncInputBit::kLButton;
                    const bool primary_btn_down = (input_mask & primary_bit) != 0;
                    const bool any_mouse_down =
                        (input_mask & liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask) != 0;
                    const bool on_taskbar = IsCursorOnTaskbarWindow(pt);
                    const bool in_start_button =
                        !::IsRectEmpty(&last_anchor_button_rect_) &&
                        ::PtInRect(&last_anchor_button_rect_, pt) != FALSE;
                    if (in_start_button || (primary_btn_down && on_taskbar)) {
                        return 0;
                    }
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < kOpenDeactivateGraceMs);
                    const bool in_start_menu = GetWindowBounds().Contains(PointI{pt.x, pt.y});
                    if (in_open_grace && (!any_mouse_down || in_start_menu || on_taskbar)) {
                        return 0;
                    }
                    last_deactivate_tick_ms_ = now_ms;
                    last_deactivate_cursor_pt_ = pt;
                    last_deactivate_monitor_ = active_monitor_;
                    CloseStartMenu(true, false, false, true);
                }
                return 0;
            }
        }

        // 2. External Legacy File Drag-and-Drop onto 6x3 Grid
        if (msg == WM_DROPFILES) {
            const HDROP hdrop = reinterpret_cast<HDROP>(wparam);
            if (hdrop != nullptr) {
                POINT client_drop_pt{0, 0};
                const BOOL has_pt = ::DragQueryPoint(hdrop, &client_drop_pt);

                std::vector<std::wstring> dropped_paths;
                const UINT file_count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
                dropped_paths.reserve(file_count);
                for (UINT i = 0; i < file_count; ++i) {
                    const UINT cch = ::DragQueryFileW(hdrop, i, nullptr, 0);
                    if (cch > 0) {
                        std::wstring path(static_cast<size_t>(cch) + 1, L'\0');
                        ::DragQueryFileW(hdrop, i, path.data(), cch + 1);
                        path.resize(cch);
                        dropped_paths.push_back(std::move(path));
                    }
                }
                ::DragFinish(hdrop);

                if (grid_view_ != nullptr && !dropped_paths.empty()) {
                    if (view_ctrl_.GetActiveView() != StartMenuSubView::Pinned) {
                        SwitchToPinnedView(false);
                    }
                    std::optional<size_t> slot;
                    if (has_pt != FALSE) {
                        const uint32_t dpi = GetDpi();
                        const PointF win_dip{
                            PhysicalToDip(client_drop_pt.x, dpi),
                            PhysicalToDip(client_drop_pt.y, dpi),
                        };
                        slot = grid_view_->ConsumeExternalDropSlot(grid_view_->WindowToLocal(win_dip));
                    }
                    (void)grid_view_->PinDroppedPaths(dropped_paths, slot);
                    RenderFrameIfNeeded();
                }
            }
            return 0;
        }

        // 3. Event-Driven One-Shot Cross-Page Hover, Touch Long-Press & Drag-Open Watch Timers
        if (msg == WM_TIMER) {
            if (wparam == kTimerIdCrossPageHover) {
                ::KillTimer(GetHwnd(), kTimerIdCrossPageHover);
                cross_page_timer_active_ = false;
                if (is_visible_ && grid_view_ != nullptr && grid_view_->TickCrossPageDragHover()) {
                    RenderFrameIfNeeded();
                }
                return 0;
            }
            if (wparam == kTimerIdTouchLongPress) {
                ::KillTimer(GetHwnd(), kTimerIdTouchLongPress);
                touch_hold_timer_active_ = false;
                if (is_visible_ && grid_view_ != nullptr) {
                    (void)grid_view_->OnTouchLongPressTimerFired();
                }
                return 0;
            }
            if (wparam == kTimerIdDragOpenWatch) {
                if (!is_visible_ || !drag_hover_noactivate_) {
                    ::KillTimer(GetHwnd(), kTimerIdDragOpenWatch);
                    drag_watch_timer_active_ = false;
                    return 0;
                }
                const uint32_t drag_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
                const bool mouse_still_down =
                    (drag_mask & (liteshell::uiaccess::AsyncInputBit::kLButton |
                                  liteshell::uiaccess::AsyncInputBit::kRButton)) != 0;
                if (!mouse_still_down) {
                    ::KillTimer(GetHwnd(), kTimerIdDragOpenWatch);
                    drag_watch_timer_active_ = false;
                    drag_hover_noactivate_ = false;

                    POINT cur_pt{0, 0};
                    ::GetCursorPos(&cur_pt);
                    if (!GetWindowBounds().Contains(PointI{cur_pt.x, cur_pt.y})) {
                        CloseStartMenu(true, false);
                    }
                }
                return 0;
            }
            if (wparam == kTimerIdOutsideWatch) {
                if (!is_visible_ || GetHwnd() == nullptr) {
                    if (GetHwnd() != nullptr) {
                        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
                    }
                    outside_watch_timer_active_ = false;
                    outside_watch_mouse_was_down_ = false;
                    return 0;
                }
                const bool mouse_down = IsAnyMouseButtonDown();
                const bool new_press_edge = mouse_down && !outside_watch_mouse_was_down_;
                outside_watch_mouse_was_down_ = mouse_down;

                if (pending_restore_foreground_ && !mouse_down && !text_input_active_) {
                    RestorePreviousForegroundIfOwned();
                }

                if (new_press_edge && !is_opening_ && !drag_hover_noactivate_ &&
                    !in_outbound_ole_drag_ && popup_focus_guard_depth_ <= 0) {
                    POINT pt{0, 0};
                    ::GetCursorPos(&pt);
                    const bool in_start_menu = GetWindowBounds().Contains(PointI{pt.x, pt.y});
                    const bool in_owned_popup = IsPointInOwnedPopupMenu(GetHwnd(), pt);
                    const bool on_taskbar = IsCursorOnTaskbarWindow(pt);
                    const bool in_start_button =
                        !::IsRectEmpty(&last_anchor_button_rect_) &&
                        ::PtInRect(&last_anchor_button_rect_, pt) != FALSE;

                    if (!in_start_menu && !in_owned_popup && !on_taskbar && !in_start_button) {
                        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
                        CloseStartMenu(true, false);
                        return 0;
                    } else if (in_start_menu && !in_owned_popup && text_input_active_ &&
                               ::GetFocus() != GetHwnd()) {
                        ::SetFocus(GetHwnd());
                    }
                }

                if (!is_opening_ && !drag_hover_noactivate_ && !in_outbound_ole_drag_ && !text_input_active_ &&
                    !pending_restore_foreground_ && popup_focus_guard_depth_ <= 0) {
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < kOpenDeactivateGraceMs);
                    const HWND cur_fg = ::GetForegroundWindow();
                    if (in_open_grace) {
                        if (cur_fg != GetHwnd()) {
                            observed_foreground_hwnd_ = cur_fg;
                        }
                    } else if (cur_fg != nullptr &&
                               cur_fg != observed_foreground_hwnd_ &&
                               cur_fg != GetHwnd() &&
                               !os::Win32Window::IsTaskbarWindowHandle(cur_fg)) {
                        auto& shared_popup = ui::PopupMenuWindow::Shared();
                        const bool is_own_popup =
                            shared_popup.IsMenuOpen() &&
                            (cur_fg == shared_popup.GetHwnd() ||
                             shared_popup.GetOwnerMenuHwnd() == GetHwnd());
                        const bool is_owned_modal = (::GetWindow(cur_fg, GW_OWNER) == GetHwnd());
                        if (!is_own_popup && !is_owned_modal) {
                            CloseStartMenu(true, false);
                        }
                    }
                }
                return 0;
            }
        }

        // Restore keyboard focus to StartMenu HWND when clicking inside during active inline text input
        if ((msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN) &&
            is_visible_ && text_input_active_ && GetHwnd() != nullptr && ::GetFocus() != GetHwnd()) {
            ::SetFocus(GetHwnd());
        }

        // 4. Track direct touch vs mouse pointer source for 6x6 grid gesture disambiguation
        if (grid_view_ != nullptr) {
            if (msg == WM_POINTERDOWN) {
                const UINT32 pointer_id = GET_POINTERID_WPARAM(wparam);
                POINTER_INPUT_TYPE ptr_type = PT_POINTER;
                if (::GetPointerType(pointer_id, &ptr_type) != FALSE) {
                    grid_view_->SetActivePointerIsTouch(ptr_type == PT_TOUCH);
                }
            } else if ((msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MOUSEMOVE) &&
                       !IsSynthesizedTouchMouseMessage()) {
                grid_view_->SetActivePointerIsTouch(false);
            }
        }

        // 5. While an owned PopupMenuWindow is open, it owns all keyboard navigation and
        // swallows unmatched keys (e.g. Tab / Shift+Tab / Backspace / WM_CHAR) so posted
        // navigation messages from InputHookThread never leak behind the open menu.
        if (is_visible_) {
            auto& shared_popup = ui::PopupMenuWindow::Shared();
            if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                if (is_visible_ && surface_.HasDirtyRegion()) {
                    RenderFrameIfNeeded();
                }
                return 0;
            }
        }

        // 6. WM_CONTEXTMENU (Keyboard Apps / Shift+F10 fallback & Touch Long-Press gesture)
        if (msg == WM_CONTEXTMENU && is_visible_) {
            const int x_pos = GET_X_LPARAM(lparam);
            const int y_pos = GET_Y_LPARAM(lparam);
            const bool from_keyboard = (x_pos == -1 && y_pos == -1);
            const PointI pt{x_pos, y_pos};

            if (grid_view_ != nullptr &&
                grid_view_->IsVisible() &&
                (!from_keyboard || grid_view_->IsFocused()) &&
                grid_view_->HandleContextMenuKeyOrGesture(pt, from_keyboard)) {
                return 0;
            }
        }

        // 7. Handle Escape when no owned popup menu is open
        if (msg == WM_KEYDOWN && is_visible_ && wparam == VK_ESCAPE) {
            HandleEscapePressed();
            return 0;
        }

        // 7. Route input & internal VSync animation messages to WidgetHost
        if (is_visible_ || msg == WM_TIMER || msg == WM_SHOWWINDOW ||
            msg == WM_WINDOWPOSCHANGED || msg == WM_DESTROY) {
            if (auto res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
                res.has_value()) {
                if ((is_visible_ || is_closing_anim_) && surface_.HasDirtyRegion()) {
                    const bool defer_to_wm_paint =
                        ((msg == WM_MOUSEMOVE) &&
                         ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                        (msg == WM_MOUSEWHEEL) ||
                        (msg == WM_MOUSEHWHEEL) ||
                        (msg == WM_TIMER);
                    if (!defer_to_wm_paint) {
                        RenderFrameIfNeeded();
                    }
                }
                return *res;
            }
        }

        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) override {
        if (is_repositioning_) {
            // Suppress Win32Window::OnDpiChanged's suggested_rect override while
            // RepositionOnMonitor is explicitly placing the window on a new-DPI monitor.
            widget_host_.SetDpi(new_dpi);
            return;
        }

        const HMONITOR mon = (active_monitor_ != nullptr)
            ? active_monitor_
            : (GetHwnd() != nullptr ? ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST) : nullptr);
        RepositionOnMonitor(mon, new_dpi);
        if (is_visible_ || is_closing_anim_) {
            RenderFrameIfNeeded();
        }
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        if (is_visible_ || is_closing_anim_) {
            RenderFrameIfNeeded();
        }
        ::EndPaint(GetHwnd(), &ps);
    }

private:
    // ------------------------------------------------------------------------
    // EventBus Subscriptions
    // ------------------------------------------------------------------------

    void SubscribeEvents() {
        toggle_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestToggleFlyoutEvent>(
            [this](const events::RequestToggleFlyoutEvent& ev) {
                if (ev.target != events::FlyoutKind::StartMenu) {
                    return;
                }
                HandleToggleRequest(ev);
            });

        dismiss_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != events::FlyoutKind::StartMenu && is_visible_) {
                    CloseStartMenu(true);
                }
            });

        flyout_vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.source != events::FlyoutKind::StartMenu && ev.isVisible && is_visible_) {
                    CloseStartMenu(true);
                }
            });

        pinned_changed_sub_ = ctx_.eventBus->SubscribeScoped<events::PinnedItemsChangedEvent>(
            [this](const events::PinnedItemsChangedEvent& ev) {
                if (events::HasPinTargetArea(ev.affectedAreasMask, events::PinTargetArea::StartMenu)) {
                    RefreshAllPinStates(is_visible_);
                    if (is_visible_) {
                        RenderFrameIfNeeded();
                    }
                }
            });

        recycle_bin_sub_ = ctx_.eventBus->SubscribeScoped<events::RecycleBinStateChangedEvent>(
            [this](const events::RecycleBinStateChangedEvent& ev) {
                if (grid_view_ != nullptr) {
                    grid_view_->SetRecycleBinEmpty(ev.isEmpty);
                    if (is_visible_) {
                        RenderFrameIfNeeded();
                    }
                }
            });

        topology_sub_ = ctx_.eventBus->SubscribeScoped<events::DisplayTopologyChangedEvent>(
            [this](const events::DisplayTopologyChangedEvent&) {
                if (is_visible_) {
                    RepositionOnMonitor(active_monitor_);
                }
            });

        work_area_sub_ = ctx_.eventBus->SubscribeScoped<events::WorkAreaChangedEvent>(
            [this](const events::WorkAreaChangedEvent& ev) {
                if (is_visible_ && (ev.monitor == nullptr || ev.monitor == active_monitor_)) {
                    RepositionOnMonitor(active_monitor_);
                }
            });

        theme_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [this](const events::ThemeAndMaterialChangedEvent& ev) {
                if (!ev.materialChanged && !ev.uiPaletteChanged) {
                    return;
                }
                ApplyCurrentThemeAndMaterial();
                if (is_visible_) {
                    widget_host_.InvalidateAll();
                    RenderFrameIfNeeded();
                }
            });

        device_recovered_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent&) {
                if (grid_view_ != nullptr) {
                    grid_view_->ClearRequestedIconTracking();
                }
                if (all_apps_view_ != nullptr) {
                    all_apps_view_->OnDeviceLost();
                }
                if (surface_.IsValid()) {
                    (void)surface_.RecreateSurfaceResources();
                }
                if (is_visible_) {
                    if (bottom_bar_ != nullptr) {
                        bottom_bar_->RefreshUserProfileAsync();
                    }
                    widget_host_.InvalidateAll();
                    RenderFrameIfNeeded();
                }
            });
    }

    // ------------------------------------------------------------------------
    // UI Tree Construction, Two-Tone Frosted Glass & OLE Drop Target Callbacks
    // ------------------------------------------------------------------------

    [[nodiscard]] PointF ScreenPointToGridLocalDip(PointI screen_pt) const noexcept {
        if (GetHwnd() == nullptr || grid_view_ == nullptr) {
            return PointF{0.0f, 0.0f};
        }
        POINT client_pt{screen_pt.x, screen_pt.y};
        ::ScreenToClient(GetHwnd(), &client_pt);
        const uint32_t dpi = GetDpi();
        const PointF win_dip{
            PhysicalToDip(client_pt.x, dpi),
            PhysicalToDip(client_pt.y, dpi),
        };
        return grid_view_->WindowToLocal(win_dip);
    }

    [[nodiscard]] shell_view::WindowDropTargetCallbacks BuildStartMenuDropCallbacks() {
        shell_view::WindowDropTargetCallbacks cbs{};

        cbs.on_hit_test = [this](PointI /*screen_pt*/,
                                 std::span<const std::wstring> dragged_files) -> shell_view::DropTargetHitResult {
            shell_view::DropTargetHitResult res{};
            if (in_outbound_ole_drag_) {
                if (!outbound_drag_item_id_.empty() && grid_view_ != nullptr) {
                    res.kind = shell_view::DropEntityKind::InternalReorderOnly;
                } else {
                    res.kind = shell_view::DropEntityKind::None;
                }
                return res;
            }
            for (const auto& f : dragged_files) {
                if (f.starts_with(L"shell:") || f.starts_with(L"::{")) {
                    res.kind = shell_view::DropEntityKind::None;
                    return res;
                }
            }
            res.kind = shell_view::DropEntityKind::PinTargetArea;
            res.pin_area = events::PinTargetArea::StartMenu;
            return res;
        };

        auto on_drag_hover = [this](
                                 PointI screen_pt,
                                 std::span<const std::wstring> /*dragged_files*/,
                                 const shell_view::DropTargetHitResult& hit) {
            if (grid_view_ == nullptr) {
                return;
            }
            if (hit.kind == shell_view::DropEntityKind::InternalReorderOnly && in_outbound_ole_drag_) {
                if (view_ctrl_.GetActiveView() != StartMenuSubView::Pinned) {
                    SwitchToPinnedView(false);
                }
                grid_view_->OnOutboundReorderDragOver(
                    ScreenPointToGridLocalDip(screen_pt), outbound_drag_item_id_);
                if (surface_.HasDirtyRegion()) {
                    RenderFrameIfNeeded();
                }
                return;
            }
            if (hit.kind != shell_view::DropEntityKind::PinTargetArea) {
                return;
            }
            if (view_ctrl_.GetActiveView() != StartMenuSubView::Pinned) {
                SwitchToPinnedView(false);
            }
            grid_view_->OnExternalDragOver(ScreenPointToGridLocalDip(screen_pt));
            if (surface_.HasDirtyRegion()) {
                RenderFrameIfNeeded();
            }
        };

        cbs.on_drag_enter = on_drag_hover;
        cbs.on_drag_over = on_drag_hover;

        cbs.on_drag_leave = [this]() {
            if (grid_view_ != nullptr) {
                grid_view_->OnExternalDragLeave();
                grid_view_->OnOutboundReorderDragLeave();
                if (surface_.HasDirtyRegion()) {
                    RenderFrameIfNeeded();
                }
            }
        };

        cbs.on_custom_drop = [this](
                                 PointI screen_pt,
                                 std::span<const std::wstring> dropped_files,
                                 const shell_view::DropTargetHitResult& hit,
                                 DWORD /*key_state*/,
                                 DWORD* inout_effect) -> bool {
            if (hit.kind == shell_view::DropEntityKind::InternalReorderOnly &&
                in_outbound_ole_drag_ &&
                grid_view_ != nullptr &&
                !outbound_drag_item_id_.empty()) {
                if (view_ctrl_.GetActiveView() != StartMenuSubView::Pinned) {
                    SwitchToPinnedView(false);
                }
                const bool committed = grid_view_->CommitOutboundReorderDrop(
                    ScreenPointToGridLocalDip(screen_pt), outbound_drag_item_id_);
                outbound_drag_reordered_internally_ = committed;
                grid_view_->RequestFocus();
                RenderFrameIfNeeded();
                if (inout_effect != nullptr) {
                    *inout_effect = committed ? DROPEFFECT_LINK : DROPEFFECT_NONE;
                }
                return committed;
            }

            if (hit.kind != shell_view::DropEntityKind::PinTargetArea ||
                grid_view_ == nullptr ||
                dropped_files.empty()) {
                if (grid_view_ != nullptr) {
                    grid_view_->OnExternalDragLeave();
                    grid_view_->OnOutboundReorderDragLeave();
                }
                return false;
            }

            if (view_ctrl_.GetActiveView() != StartMenuSubView::Pinned) {
                SwitchToPinnedView(false);
            }
            const auto target_slot = grid_view_->ConsumeExternalDropSlot(ScreenPointToGridLocalDip(screen_pt));
            (void)grid_view_->PinDroppedPaths(dropped_files, target_slot);

            if (drag_watch_timer_active_ && GetHwnd() != nullptr) {
                ::KillTimer(GetHwnd(), kTimerIdDragOpenWatch);
                drag_watch_timer_active_ = false;
            }
            drag_hover_noactivate_ = false;
            grid_view_->RequestFocus();
            RenderFrameIfNeeded();

            if (inout_effect != nullptr) {
                *inout_effect = DROPEFFECT_LINK;
            }
            return true;
        };

        return cbs;
    }

    class StartMenuRootCardWidget final : public ui::Widget {
    public:
        explicit StartMenuRootCardWidget(StartMenuModule* owner) : owner_(owner) {
            SetId("start.root");
        }

        void OnPaint(const ui::PaintContext& ctx) override {
            if (!ctx.IsValid() || owner_ == nullptr) {
                return;
            }
            const RectF local = GetLocalBounds();
            if (local.IsEmpty()) {
                return;
            }

            float radius = 8.0f;
            StartMenuTwoToneTints tints{
                ColorRgba{0.13f, 0.13f, 0.15f, 0.78f},
                ColorRgba{0.09f, 0.09f, 0.11f, 0.86f},
            };
            if (owner_->ctx_.themeManager != nullptr) {
                const core::ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
                radius = theme.corner_radius_dip;
                tints = ResolveStartMenuTwoToneTints(theme, owner_->backdrop_active_);
            }
            tints.upper_sheet_tint.a *= ctx.accumulated_opacity;
            tints.footer_strip_tint.a *= ctx.accumulated_opacity;

            const float footer_top = std::clamp(
                local.bottom - StartMenuLayoutMetrics::kFooterHeightDip,
                local.top,
                local.bottom);

            const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                D2D1::RectF(local.left, local.top, local.right, local.bottom),
                radius,
                radius);

            // 1. Upper Frosted-Glass Sheet (clipped above footer_top to avoid alpha double-blend)
            if (footer_top > local.top) {
                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(local.left, local.top, local.right, footer_top),
                    ctx.scale_factor);
                if (auto* upper_br = ctx.brushes->GetOrCreateSolidBrush(tints.upper_sheet_tint)) {
                    ctx.dc->FillRoundedRectangle(outer_rr, upper_br);
                }
                ctx.dc->PopAxisAlignedClip();
            }

            // 2. Bottom 64 DIP Shaded Footer Strip (clipped to footer_top..bottom with exact rounded corners)
            if (local.bottom > footer_top) {
                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(local.left, footer_top, local.right, local.bottom),
                    ctx.scale_factor);
                if (auto* footer_br = ctx.brushes->GetOrCreateSolidBrush(tints.footer_strip_tint)) {
                    ctx.dc->FillRoundedRectangle(outer_rr, footer_br);
                }
                ctx.dc->PopAxisAlignedClip();
            }

            // 3. Crisp 1-Physical-Pixel Horizontal Footer Divider
            if (footer_top > local.top + 1.0f && footer_top < local.bottom - 1.0f) {
                const float inv_scale = 1.0f / (std::max)(1.0f, ctx.scale_factor);
                const float snapped_y =
                    std::floor(footer_top * ctx.scale_factor) * inv_scale + 0.5f * inv_scale;
                ColorRgba sep_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
                sep_col.a *= ctx.accumulated_opacity;
                if (auto* sep_br = ctx.brushes->GetOrCreateSolidBrush(sep_col)) {
                    ctx.dc->DrawLine(
                        D2D1::Point2F(local.left + 1.0f, snapped_y),
                        D2D1::Point2F(local.right - 1.0f, snapped_y),
                        sep_br,
                        inv_scale);
                }
            }

            // 4. Outer 1px Subtle Rounded Border
            ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
            border_col.a *= ctx.accumulated_opacity;
            if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                const D2D1_ROUNDED_RECT inner_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        local.left + 0.5f,
                        local.top + 0.5f,
                        local.right - 0.5f,
                        local.bottom - 0.5f),
                    radius,
                    radius);
                ctx.dc->DrawRoundedRectangle(inner_rr, border_br, 1.0f);
            }
        }

    private:
        StartMenuModule* owner_ = nullptr;
    };

    void BuildUiTree() {
        root_widget_ = std::make_shared<StartMenuRootCardWidget>(this);

        // 0. Top Win11 Header ("已固定" + "全部应用 >" / "全部应用" + "< 返回")
        header_bar_ = std::make_shared<StartHeaderBarView>();
        header_bar_->SetActiveView(StartMenuSubView::Pinned);
        header_bar_->SetOnToggleSubView([this](bool from_keyboard) {
            if (view_ctrl_.GetActiveView() == StartMenuSubView::Pinned) {
                SwitchToAllAppsView(true, from_keyboard);
            } else {
                SwitchToPinnedView(true, from_keyboard);
            }
            RenderFrameIfNeeded();
        });
        header_bar_->SetOnTabNavigateOut([this](bool forward) {
            if (forward) {
                FocusActiveContentView(true, true);
            } else if (bottom_bar_ != nullptr) {
                bottom_bar_->FocusStop(BottomBarFocusStop::PowerButton);
            }
        });
        header_bar_->SetOnNavigateDown([this]() {
            FocusActiveContentView(true, true);
        });

        // 1. Pinned Apps Grid (6 columns x 6 rows = 36 items/page)
        grid_view_ = std::make_shared<StartPinnedGridView>();
        grid_view_->BindServices(
            ctx_.pinnedMgr,
            ctx_.iconPipeline,
            ctx_.texturePool,
            ctx_.eventBus);
        grid_view_->SetGridDimensions(
            StartPinnedGridView::kDefaultColumns,
            StartPinnedGridView::kDefaultRows);

        grid_view_->SetOnActivateItem(
            [this](const core::PinnedAppItem& item, bool force_admin) {
                HandleActivatePinnedItem(item, force_admin);
            });

        grid_view_->SetOnItemContextMenu(
            [this](size_t item_index, const core::PinnedAppItem& item, PointI screen_pt) {
                ShowPinnedItemContextMenu(item_index, item, screen_pt);
            });

        grid_view_->SetOnTabNavigateOut([this](bool forward) {
            if (forward) {
                if (bottom_bar_ != nullptr) {
                    bottom_bar_->FocusStop(BottomBarFocusStop::UserCard);
                }
            } else if (header_bar_ != nullptr) {
                header_bar_->FocusButtonFromKeyboard();
            }
        });

        grid_view_->SetOnNavigateUp([this]() {
            if (header_bar_ != nullptr) {
                header_bar_->FocusButtonFromKeyboard();
            }
        });

        grid_view_->SetOnArmCrossPageTimer([this](uint32_t delay_ms) {
            ArmOneShotCrossPageTimer(delay_ms);
        });

        grid_view_->SetOnArmTouchHoldTimer([this](uint32_t delay_ms) {
            ArmOneShotTouchHoldTimer(delay_ms);
        });

        grid_view_->SetOnStartExternalDragOut([this](const core::PinnedAppItem& item) {
            HandleOutboundPinnedItemDrag(item);
        });

        // 2. Bottom Bar (User Pill + Settings + Power)
        bottom_bar_ = std::make_shared<StartBottomBarView>();
        bottom_bar_->BindServices(ctx_.threadPool, ctx_.texturePool, ctx_.eventBus);
        bottom_bar_->SetPaintTopDivider(false);
        if (ctx_.configCenter != nullptr) {
            const auto sm_cfg = ctx_.configCenter->GetConfig().start_menu;
            bottom_bar_->SetUserDisplayOptions(sm_cfg.hide_user_avatar, sm_cfg.hide_user_name);
        }

        bottom_bar_->SetOnRequestDismissStartMenu([this]() {
            CloseStartMenu(true, false);
        });

        bottom_bar_->SetOnRequestOpenMenu(
            [this](BottomBarFocusStop stop, const RectI& anchor_screen_rect) {
                if (stop == BottomBarFocusStop::UserCard) {
                    ShowAccountFlyoutMenu(anchor_screen_rect);
                } else if (stop == BottomBarFocusStop::PowerButton) {
                    ShowPowerFlyoutMenu(anchor_screen_rect);
                }
            });

        bottom_bar_->SetOnTabNavigateOut([this](bool forward) {
            if (forward && header_bar_ != nullptr) {
                header_bar_->FocusButtonFromKeyboard();
            } else {
                FocusActiveContentView(false, true);
            }
        });

        // 3. On-Demand All Apps View (lazy loaded on first entry; icons shared via TextureResourcePool::AppIconLru)
        all_apps_view_ = std::make_shared<StartAllAppsView>();
        all_apps_view_->BindServices(
            ctx_.appCatalog,
            ctx_.iconPipeline,
            ctx_.texturePool,
            ctx_.configCenter);
        all_apps_view_->SetVisible(false);
        all_apps_view_->SetOnActivateApp(
            [this](const shell_view::CatalogAppEntry& entry, bool run_as_admin) {
                HandleActivateAllAppsItem(entry, run_as_admin);
            });
        all_apps_view_->SetOnAppContextMenu(
            [this](const shell_view::CatalogAppEntry& entry, PointI screen_pt) {
                ShowAllAppsItemContextMenu(entry, screen_pt);
            });
        all_apps_view_->SetOnTabNavigateOut([this](bool forward) {
            if (forward) {
                if (bottom_bar_ != nullptr) {
                    bottom_bar_->FocusStop(BottomBarFocusStop::UserCard);
                }
            } else if (header_bar_ != nullptr) {
                header_bar_->FocusButtonFromKeyboard();
            }
        });
        all_apps_view_->SetOnNavigateUp([this]() {
            if (header_bar_ != nullptr) {
                header_bar_->FocusButtonFromKeyboard();
            }
        });
        all_apps_view_->SetOnRequestBack([this]() {
            SwitchToPinnedView(true, true);
            RenderFrameIfNeeded();
        });

        root_widget_->AddChild(header_bar_);
        root_widget_->AddChild(grid_view_);
        root_widget_->AddChild(all_apps_view_);
        root_widget_->AddChild(bottom_bar_);
        widget_host_.SetRootWidget(root_widget_);
        UpdateRootLayout();
    }

    void UpdateRootLayout() {
        if (root_widget_ == nullptr || header_bar_ == nullptr ||
            grid_view_ == nullptr || all_apps_view_ == nullptr || bottom_bar_ == nullptr) {
            return;
        }

        const SizeF vp_dip = surface_.GetSizeDip();
        root_widget_->SetBounds(RectF::FromXYWH(0.0f, 0.0f, vp_dip.width, vp_dip.height));

        const float header_h = StartMenuLayoutMetrics::kHeaderHeightDip;
        const float bottom_h = StartMenuLayoutMetrics::kFooterHeightDip;
        const float content_h = (std::max)(0.0f, vp_dip.height - header_h - bottom_h);
        const RectF header_rc = RectF::FromXYWH(0.0f, 0.0f, vp_dip.width, header_h);
        const RectF content_rc = RectF::FromXYWH(0.0f, header_h, vp_dip.width, content_h);

        ui::LayoutConstraint grid_lc = grid_view_->GetLayoutConstraint();
        grid_lc.padding = ThicknessF(
            StartMenuLayoutMetrics::kGridHorizontalMarginDip,
            StartMenuLayoutMetrics::kGridTopMarginDip,
            StartMenuLayoutMetrics::kGridHorizontalMarginDip,
            StartMenuLayoutMetrics::kGridBottomMarginDip);
        grid_view_->SetLayoutConstraint(grid_lc);

        header_bar_->Arrange(header_rc);
        grid_view_->Arrange(content_rc);
        all_apps_view_->Arrange(content_rc);
        bottom_bar_->Arrange(RectF::FromXYWH(0.0f, vp_dip.height - bottom_h, vp_dip.width, bottom_h));
        surface_.Invalidate();
    }

    void ApplyCurrentThemeAndMaterial() {
        if (!window_created_ || ctx_.themeManager == nullptr) {
            return;
        }
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::StartMenu,
            true);
    }

    // ------------------------------------------------------------------------
    // View State, Escape Handling & Pin Refresh
    // ------------------------------------------------------------------------

    void SwitchToPinnedView(bool animate, bool from_keyboard = false) {
        (void)view_ctrl_.ShowPinned();
        widget_host_.GetAnimations().CancelByOwnerTag(kStartSubViewTransitionTag, false);
        if (GetHwnd() != nullptr) {
            ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        }
        if (header_bar_ != nullptr) {
            header_bar_->SetActiveView(StartMenuSubView::Pinned);
            header_bar_->SetShowKeyboardFocusRing(false);
        }
        if (all_apps_view_ != nullptr) {
            all_apps_view_->SetVisible(false);
            all_apps_view_->ResetTransientUiState();
        }
        if (grid_view_ != nullptr) {
            if (ctx_.desktopModel != nullptr) {
                ctx_.desktopModel->RefreshRecycleBinState(false);
                grid_view_->SetRecycleBinEmpty(ctx_.desktopModel->IsRecycleBinEmpty());
            } else {
                SHQUERYRBINFO rb_info{};
                rb_info.cbSize = sizeof(rb_info);
                if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb_info))) {
                    grid_view_->SetRecycleBinEmpty(rb_info.i64NumItems <= 0 && rb_info.i64Size <= 0);
                }
            }
            grid_view_->SetVisible(true);
            (void)animate;
            grid_view_->SetRenderOffsetDip(PointF{0.0f, 0.0f});
            grid_view_->SetOpacity(1.0f);
            grid_view_->SetShowKeyboardFocusRing(from_keyboard);
            grid_view_->RequestFocus(from_keyboard);
            if (from_keyboard && !grid_view_->GetFocusedItemIndex().has_value()) {
                grid_view_->FocusFirstItemOnCurrentPage();
            }
        }
        widget_host_.InvalidateAll();
        surface_.Invalidate();
    }

    void SwitchToAllAppsView(bool animate, bool from_keyboard = false) {
        if (grid_view_ != nullptr) {
            if (grid_view_->IsInlineRenaming()) {
                grid_view_->CancelInlineRename();
            }
            grid_view_->CancelActiveDrag(false);
            grid_view_->SetVisible(false);
        }
        if (GetHwnd() != nullptr) {
            ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        }

        (void)view_ctrl_.ShowAllApps();
        widget_host_.GetAnimations().CancelByOwnerTag(kStartSubViewTransitionTag, false);
        if (header_bar_ != nullptr) {
            header_bar_->SetActiveView(StartMenuSubView::AllApps);
            header_bar_->SetShowKeyboardFocusRing(false);
        }
        if (all_apps_view_ != nullptr) {
            all_apps_view_->EnsureLoaded();
            all_apps_view_->SetVisible(true);
            (void)animate;
            all_apps_view_->SetRenderOffsetDip(PointF{0.0f, 0.0f});
            all_apps_view_->SetOpacity(1.0f);
            if (from_keyboard) {
                all_apps_view_->FocusFromKeyboard(true);
            } else {
                all_apps_view_->SetShowKeyboardFocusRing(false);
                all_apps_view_->RequestFocus(false);
            }
        }
        widget_host_.InvalidateAll();
        surface_.Invalidate();
    }

    void HandleEscapePressed() {
        if (view_ctrl_.GetActiveView() == StartMenuSubView::AllApps &&
            all_apps_view_ != nullptr && all_apps_view_->IsJumpOverlayActive()) {
            all_apps_view_->CloseJumpOverlay();
            (void)view_ctrl_.HandleEscape(true);
            RenderFrameIfNeeded();
            return;
        }

        const bool had_rename_or_drag =
            (grid_view_ != nullptr) &&
            (grid_view_->IsInlineRenaming() || grid_view_->IsDraggingItem());
        if (had_rename_or_drag) {
            if (grid_view_->IsInlineRenaming()) {
                grid_view_->CancelInlineRename();
            }
            if (grid_view_->IsDraggingItem()) {
                grid_view_->CancelActiveDrag();
            }
            (void)view_ctrl_.HandleEscape(true);
            RenderFrameIfNeeded();
            return;
        }

        const StartEscapeOutcome outcome = view_ctrl_.HandleEscape(false);
        if (outcome == StartEscapeOutcome::ReturnToPinned) {
            SwitchToPinnedView(true, true);
            RenderFrameIfNeeded();
        } else if (outcome == StartEscapeOutcome::DismissStartMenu) {
            CloseStartMenu(true, true);
        }
    }

    void FocusActiveContentView(bool first_item, bool from_keyboard = true) {
        if (view_ctrl_.GetActiveView() == StartMenuSubView::AllApps && all_apps_view_ != nullptr) {
            if (from_keyboard) {
                all_apps_view_->FocusFromKeyboard(first_item);
            } else {
                all_apps_view_->SetShowKeyboardFocusRing(false);
                all_apps_view_->RequestFocus(false);
            }
            return;
        }
        if (grid_view_ != nullptr) {
            grid_view_->SetShowKeyboardFocusRing(from_keyboard);
            grid_view_->RequestFocus(from_keyboard);
            if (first_item) {
                grid_view_->FocusFirstItemOnCurrentPage();
            } else {
                grid_view_->FocusLastItemOnCurrentPage();
            }
        }
    }

    void RefreshAllPinStates(bool request_textures_if_visible) {
        if (grid_view_ != nullptr) {
            grid_view_->RefreshItemsFromManager(request_textures_if_visible);
        }
    }

    // ------------------------------------------------------------------------
    // Multi-Monitor Positioning, Alignment Linkage & Toggle Race Prevention
    // ------------------------------------------------------------------------

    [[nodiscard]] bool ShouldAllowSecondaryMonitorTaskbar() const noexcept {
        if (ctx_.configCenter != nullptr) {
            return ctx_.configCenter->GetConfig().taskbar.show_on_secondary_monitors;
        }
        if (ctx_.workAreaMgr != nullptr) {
            return ctx_.workAreaMgr->GetShowOnSecondaryMonitors();
        }
        return true;
    }

    [[nodiscard]] HMONITOR ResolvePrimaryMonitor() const noexcept {
        if (ctx_.workAreaMgr != nullptr) {
            if (const os::MonitorInfo* primary = ctx_.workAreaMgr->GetPrimaryMonitor()) {
                if (primary->handle != nullptr) {
                    return primary->handle;
                }
            }
        }
        const POINT origin{0, 0};
        return ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    }

    [[nodiscard]] HMONITOR ResolveTargetMonitor(HMONITOR requested_monitor) const noexcept {
        HMONITOR mon = requested_monitor;
        if (mon != nullptr) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(mon, &mi) == FALSE) {
                mon = nullptr;
            }
        }
        if (mon == nullptr) {
            POINT cursor_pt{0, 0};
            ::GetCursorPos(&cursor_pt);
            mon = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
        }

        if (!ShouldAllowSecondaryMonitorTaskbar()) {
            const HMONITOR primary = ResolvePrimaryMonitor();
            if (primary != nullptr) {
                return primary;
            }
        }
        return mon;
    }

    void HandleToggleRequest(const events::RequestToggleFlyoutEvent& ev) {
        const HMONITOR target_monitor = ResolveTargetMonitor(ev.anchorMonitor);

        if (!::IsRectEmpty(&ev.anchorButtonRect)) {
            last_anchor_button_rect_ = ev.anchorButtonRect;
        }

        if (ev.mode == events::FlyoutToggleMode::CloseOnly) {
            if (is_visible_ || IsVisible()) {
                CloseStartMenu(true, ev.fromKeyboard);
            }
            return;
        }

        if (ev.mode == events::FlyoutToggleMode::OpenOnly) {
            if (!is_visible_ || active_monitor_ != target_monitor) {
                const uint32_t open_mask =
                    ev.fromKeyboard ? 0u : os::uiaccess::QueryAsyncInputMaskWithFallback();
                const bool active_mouse_drag =
                    !ev.fromKeyboard &&
                    ((open_mask & (liteshell::uiaccess::AsyncInputBit::kLButton |
                                   liteshell::uiaccess::AsyncInputBit::kRButton)) != 0);
                OpenStartMenu(target_monitor, ev.fromKeyboard, active_mouse_drag);
            }
            return;
        }

        if (is_visible_ || IsVisible()) {
            CloseStartMenu(true, true);
            last_deactivate_tick_ms_ = 0;
            return;
        }

        const uint64_t now_ms = ::GetTickCount64();
        if (!ev.fromKeyboard && last_deactivate_tick_ms_ != 0 &&
            now_ms >= last_deactivate_tick_ms_ &&
            (now_ms - last_deactivate_tick_ms_) < kDeactivateToggleDebounceMs &&
            last_deactivate_monitor_ == target_monitor) {
            const bool deactivated_on_button =
                (!::IsRectEmpty(&last_anchor_button_rect_) &&
                 ::PtInRect(&last_anchor_button_rect_, last_deactivate_cursor_pt_) != FALSE) ||
                IsCursorOnTaskbarWindow(last_deactivate_cursor_pt_);
            last_deactivate_tick_ms_ = 0;
            if (deactivated_on_button) {
                return;
            }
        }

        last_deactivate_tick_ms_ = 0;
        OpenStartMenu(target_monitor, ev.fromKeyboard, false);
    }

    bool EnsureWindowAndSurface() {
        if (!initialized_) {
            return false;
        }
        if (window_created_ && surface_.IsValid()) {
            return true;
        }

        if (!window_created_) {
            os::WindowCreateParams params{};
            params.class_name = kStartMenuWindowClass;
            params.window_name = L"LiteShell Start Menu";
            params.style = WS_POPUP;
            params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
            params.bounds = RectI::FromXYWH(
                0,
                0,
                static_cast<int32_t>(StartMenuLayoutMetrics::kNominalPanelWidthDip),
                static_cast<int32_t>(StartMenuLayoutMetrics::kNominalPanelHeightDip));
            params.accept_drop_files = true;

            if (!Create(params)) {
                return false;
            }
            window_created_ = true;

            (void)::ChangeWindowMessageFilterEx(GetHwnd(), WM_DROPFILES, MSGFLT_ALLOW, nullptr);
            (void)::ChangeWindowMessageFilterEx(GetHwnd(), kMsgCopyGlobalData, MSGFLT_ALLOW, nullptr);
        }

        const uint32_t dpi = GetDpi();
        const SizeI client_px = GetClientSizePx();
        if (!surface_.IsValid()) {
            if (!surface_.Initialize(
                    ctx_.renderEngine,
                    GetHwnd(),
                    (std::max)(1, client_px.width),
                    (std::max)(1, client_px.height),
                    dpi)) {
                Destroy();
                window_created_ = false;
                return false;
            }

            widget_host_.BindWindowAndSurface(
                GetHwnd(),
                &surface_,
                ctx_.renderEngine,
                ctx_.brushFontCache,
                ctx_.texturePool);
            widget_host_.SetDpi(dpi);
            widget_host_.SetInvalidateCallback([this](const RectF&) {
                if ((is_visible_ || is_closing_anim_) && GetHwnd() != nullptr) {
                    ::InvalidateRect(GetHwnd(), nullptr, FALSE);
                }
            });
            widget_host_.SetTextInputFocusCallback([this](bool wants_text_input) {
                SetTextInputActive(wants_text_input);
            });

            BuildUiTree();
            ApplyCurrentThemeAndMaterial();

            drag_drop_engine_.Initialize(ctx_.fileOpEngine, ctx_.pinnedMgr, ctx_.eventBus);
            (void)drag_drop_engine_.RegisterWindowDropTarget(GetHwnd(), BuildStartMenuDropCallbacks());

            if (grid_view_ != nullptr && ctx_.pinnedMgr != nullptr) {
                grid_view_->SetItems(ctx_.pinnedMgr->GetStartMenuItems());
            }
        }
        return true;
    }

    void OpenStartMenu(HMONITOR target_monitor, bool from_keyboard, bool no_activate_for_drag = false) {
        ui::PopupMenuWindow::Shared().Dismiss();
        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{
                events::FlyoutKind::StartMenu});
        }

        if (!EnsureWindowAndSurface()) {
            return;
        }

        struct ScopedOpeningGuard {
            bool& flag;
            explicit ScopedOpeningGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedOpeningGuard() noexcept { flag = false; }
        } opening_guard(is_opening_);

        const HWND cur_fg = ::GetForegroundWindow();
        if (cur_fg != nullptr && cur_fg != GetHwnd() && ::IsWindow(cur_fg) && ::IsWindowVisible(cur_fg)) {
            previous_foreground_hwnd_ = cur_fg;
        }
        observed_foreground_hwnd_ = (cur_fg != GetHwnd()) ? cur_fg : previous_foreground_hwnd_;
        EnsureNoActivateStyleRestored();

        active_monitor_ = ResolveTargetMonitor(target_monitor);
        RepositionOnMonitor(active_monitor_);

        // Reset sub-view state to clean Pinned view on each open
        view_ctrl_.ResetOnOpen();
        if (header_bar_ != nullptr) {
            header_bar_->SetActiveView(StartMenuSubView::Pinned);
        }
        if (all_apps_view_ != nullptr) {
            all_apps_view_->SetVisible(false);
            all_apps_view_->ResetTransientUiState();
        }
        if (grid_view_ != nullptr) {
            if (ctx_.desktopModel != nullptr) {
                ctx_.desktopModel->RefreshRecycleBinState(false);
                grid_view_->SetRecycleBinEmpty(ctx_.desktopModel->IsRecycleBinEmpty());
            } else {
                SHQUERYRBINFO rb_info{};
                rb_info.cbSize = sizeof(rb_info);
                if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb_info))) {
                    grid_view_->SetRecycleBinEmpty(rb_info.i64NumItems <= 0 && rb_info.i64Size <= 0);
                }
            }
            grid_view_->SetVisible(true);
            grid_view_->SetRenderOffsetDip(PointF{0.0f, 0.0f});
            grid_view_->SetOpacity(1.0f);
            grid_view_->SetCurrentPage(0, false);
            grid_view_->RefreshItemsFromManager(true);
        }
        if (bottom_bar_ != nullptr) {
            bottom_bar_->SetPendingUpdateReboot(
                os::QueryPendingUpdateRebootStateFast() != os::PendingUpdateRebootState::None);
            bottom_bar_->RefreshUserProfileAsync();
        }

        widget_host_.GetAnimations().CancelByOwnerTag(kStartMenuTransitionTag, false);
        widget_host_.GetAnimations().CancelByOwnerTag(kStartSubViewTransitionTag, false);
        is_closing_anim_ = false;
        is_visible_ = true;
        last_open_tick_ms_ = ::GetTickCount64();
        last_deactivate_tick_ms_ = 0;

        ApplyCurrentThemeAndMaterial();

        if (root_widget_ != nullptr) {
            root_widget_->SetOpacity(1.0f);
        }

        drag_hover_noactivate_ = no_activate_for_drag;
        Show(SW_SHOWNOACTIVATE);
        SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (no_activate_for_drag && !drag_watch_timer_active_ && GetHwnd() != nullptr) {
            ::SetTimer(GetHwnd(), kTimerIdDragOpenWatch, kDragOpenWatchIntervalMs, nullptr);
            drag_watch_timer_active_ = true;
        }
        if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
            ctx_.inputHook->SetTransientNavigationWindow(GetHwnd());
        }

        is_visible_ = true;
        StartOutsideWatchTimer();

        FocusActiveContentView(true, from_keyboard);

        widget_host_.InvalidateAll();
        surface_.Invalidate();
        RenderFrameIfNeeded();

        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
                events::FlyoutKind::StartMenu,
                true,
                active_monitor_,
                ::GetTickCount64(),
            });
        }
    }

    void CloseStartMenu(
        bool notify_bus,
        bool restore_previous_focus = false,
        bool preserve_foreground_for_launch = false,
        bool hide_without_activate = false) {
        if (is_closing_start_menu_) {
            return;
        }
        if (!is_visible_ && !is_closing_anim_ && !IsVisible()) {
            return;
        }

        struct ScopedCloseGuard {
            bool& flag;
            explicit ScopedCloseGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedCloseGuard() noexcept { flag = false; }
        } close_guard(is_closing_start_menu_);

        if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
            ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
        }

        const bool owned_foreground = (GetHwnd() != nullptr && ::GetForegroundWindow() == GetHwnd());

        if (grid_view_ != nullptr) {
            if (grid_view_->IsInlineRenaming()) {
                grid_view_->CancelInlineRename();
            }
            grid_view_->CancelActiveDrag(false);
        }
        EnsureNoActivateStyleRestored();
        if (widget_host_.GetTooltipOverlay() != nullptr) {
            widget_host_.GetTooltipOverlay()->Dismiss();
        }
        if (GetHwnd() != nullptr) {
            ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
        }

        is_visible_ = false;
        is_closing_anim_ = false;
        drag_hover_noactivate_ = false;
        StopAuxiliaryTimers();

        widget_host_.GetAnimations().CancelByOwnerTag(kStartMenuTransitionTag, false);
        widget_host_.GetAnimations().CancelByOwnerTag(kStartSubViewTransitionTag, false);

        if (root_widget_ != nullptr) {
            root_widget_->SetOpacity(1.0f);
        }

        if (preserve_foreground_for_launch && owned_foreground) {
            // Hand foreground to LiteShell's own HWND_BOTTOM shell window before hiding so
            // ShowWindow(SW_HIDE) does not trigger ActivateOtherWindow onto an external app
            // (which would revoke our foreground right and wipe ASFW_ANY).
            const HWND shell_wnd = ::GetShellWindow();
            if (shell_wnd != nullptr && shell_wnd != GetHwnd() &&
                ::IsWindow(shell_wnd) != FALSE && ::IsWindowVisible(shell_wnd) != FALSE) {
                DWORD shell_pid = 0;
                (void)::GetWindowThreadProcessId(shell_wnd, &shell_pid);
                if (shell_pid == ::GetCurrentProcessId()) {
                    (void)::SetForegroundWindow(shell_wnd);
                }
            }
        }

        if (hide_without_activate) {
            HideNoActivate();
        } else {
            Hide();
        }
        if (preserve_foreground_for_launch) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
        }
        if (grid_view_ != nullptr) {
            grid_view_->ClearRequestedIconTracking();
        }
        if (all_apps_view_ != nullptr) {
            all_apps_view_->SetVisible(false);
            all_apps_view_->ResetTransientUiState();
        }
        surface_.SuspendSurfaceResources();

        if (restore_previous_focus && !hide_without_activate && owned_foreground &&
            previous_foreground_hwnd_ != nullptr &&
            previous_foreground_hwnd_ != GetHwnd() &&
            ::IsWindow(previous_foreground_hwnd_) != FALSE &&
            ::IsWindowVisible(previous_foreground_hwnd_) != FALSE &&
            !::IsIconic(previous_foreground_hwnd_)) {
            ::SetForegroundWindow(previous_foreground_hwnd_);
        }
        previous_foreground_hwnd_ = nullptr;
        observed_foreground_hwnd_ = nullptr;
        pending_restore_foreground_ = false;

        if (notify_bus && ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::FlyoutVisibilityChangedEvent{
                events::FlyoutKind::StartMenu,
                false,
                active_monitor_,
                ::GetTickCount64(),
            });
        }
    }

    void RepositionOnMonitor(HMONITOR monitor, uint32_t dpi_override = 0) {
        const HMONITOR mon = ResolveTargetMonitor(monitor);
        active_monitor_ = mon;
        const uint32_t dpi = (dpi_override > 0)
            ? dpi_override
            : os::Win32Window::GetDpiForMonitorSafe(mon);

        RectI mon_rect{0, 0, 1920, 1080};
        RectI work_rect{0, 0, 1920, 1032};

        bool found_in_mgr = false;
        if (ctx_.workAreaMgr != nullptr) {
            if (const os::MonitorInfo* info = ctx_.workAreaMgr->FindMonitor(mon)) {
                if (dpi_override == 0 || info->dpi == dpi) {
                    mon_rect = info->monitor_rect;
                    work_rect = info->work_area_rect;
                    found_in_mgr = true;
                }
            }
        }

        if (!found_in_mgr && mon != nullptr) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(mon, &mi) != FALSE) {
                mon_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
                work_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
            }
        }

        std::string alignment = "center";
        int32_t taskbar_height_dip = 48;
        if (ctx_.configCenter != nullptr) {
            const core::TaskbarConfig tb_cfg = ctx_.configCenter->GetConfig().taskbar;
            alignment = tb_cfg.alignment;
            taskbar_height_dip = (std::max)(24, tb_cfg.height_dip);
        }

        const RectI target_bounds = ComputeStartMenuPanelBoundsPx(
            mon_rect,
            work_rect,
            dpi,
            alignment,
            taskbar_height_dip);
        target_bounds_px_ = target_bounds;

        {
            struct RepositionGuard {
                bool& flag;
                explicit RepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
                ~RepositionGuard() noexcept { flag = false; }
            } guard(is_repositioning_);

            SetBounds(target_bounds, SWP_NOACTIVATE | SWP_NOZORDER);
            if (GetWindowBounds() != target_bounds) {
                SetBounds(target_bounds, SWP_NOACTIVATE | SWP_NOZORDER);
            }
        }

        widget_host_.SetDpi(dpi);
        if (surface_.IsValid()) {
            const SizeI client_px = GetClientSizePx();
            const int32_t surf_w = (client_px.width > 0) ? client_px.width : (std::max)(1, target_bounds.Width());
            const int32_t surf_h = (client_px.height > 0) ? client_px.height : (std::max)(1, target_bounds.Height());
            if (surface_.GetSizePx().width != surf_w ||
                surface_.GetSizePx().height != surf_h ||
                surface_.GetDpi() != dpi) {
                (void)surface_.Resize(surf_w, surf_h, dpi);
            }
        }
        UpdateRootLayout();
    }

    // ------------------------------------------------------------------------
    // Heterogeneous Launch & Missing Target Self-Healing
    // ------------------------------------------------------------------------

    void HandleActivatePinnedItem(const core::PinnedAppItem& item, bool force_admin) {
        if (ctx_.pinnedMgr == nullptr) {
            return;
        }

        const HMONITOR launch_mon = active_monitor_;
        CloseStartMenu(true, false, true);
        ctx_.pinnedMgr->LaunchPinnedItemWithSelfHealing(
            events::PinTargetArea::StartMenu,
            item,
            force_admin,
            launch_mon);
    }

    // ------------------------------------------------------------------------
    // Unified D2D Frosted-Glass Secondary Popup Menus
    // ------------------------------------------------------------------------

    void EnsureSharedPopupReady() {
        auto& popup = ui::PopupMenuWindow::Shared();
        popup.BindServicesFromHostIfUnset(&widget_host_);
    }

    // 1. Pinned Item Context Menu
    void HandleOutboundPinnedItemDrag(const core::PinnedAppItem& item) {
        if (in_outbound_ole_drag_) {
            return;
        }
        const auto lifetime = async_lifetime_;
        struct ScopedOutboundDragGuard {
            StartMenuModule* owner;
            std::shared_ptr<AsyncModuleLifetime> lifetime_token;
            ScopedOutboundDragGuard(
                StartMenuModule* o,
                std::shared_ptr<AsyncModuleLifetime> lt,
                const std::string& item_id)
                : owner(o), lifetime_token(std::move(lt)) {
                owner->in_outbound_ole_drag_ = true;
                owner->outbound_drag_item_id_ = item_id;
                owner->outbound_drag_reordered_internally_ = false;
            }
            ~ScopedOutboundDragGuard() noexcept {
                if (lifetime_token && lifetime_token->alive.load(std::memory_order_acquire)) {
                    owner->in_outbound_ole_drag_ = false;
                    owner->outbound_drag_item_id_.clear();
                    owner->outbound_drag_reordered_internally_ = false;
                    if (owner->grid_view_ != nullptr) {
                        owner->grid_view_->OnOutboundReorderDragLeave();
                    }
                }
            }
        } drag_guard(this, lifetime, item.id);

        std::filesystem::path cached_icon;
        if (ctx_.pinnedMgr != nullptr) {
            cached_icon = ctx_.pinnedMgr->ResolveCachedIconFullPath(item);
        }

        const DWORD performed = shell_view::OleDragDropEngine::PerformPinnedItemDragDrop(item, cached_icon);
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        if (performed != DROPEFFECT_NONE && !outbound_drag_reordered_internally_ && is_visible_) {
            CloseStartMenu(true, false);
        }
    }

    void ShowPinnedItemContextMenu(
        size_t item_index,
        const core::PinnedAppItem& item,
        PointI screen_pt) {
        if (GetHwnd() == nullptr) {
            return;
        }
        EnsureSharedPopupReady();

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const bool is_win32_app = (item.type == "win32_app");
        const bool is_uwp_app = (item.type == "uwp_app");
        const bool is_folder = (item.type == "folder");
        const std::wstring expanded_target = os::ProcessLauncher::ExpandEnvStrings(item.target);
        const bool is_control_panel = shell_view::IsControlPanelVirtualPath(item.target);
        const bool is_inproc_settings =
            EqualsCaseInsensitiveAsciiW(item.aumid, kSettingsAumid) ||
            EqualsCaseInsensitiveAsciiW(item.target, kSettingsTargetUri);
        const bool is_this_pc =
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kVirtualPathThisPc) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kClsidThisPc);
        const bool is_virtual_properties_folder =
            shell_view::IsRecycleBinVirtualPath(item.target) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kVirtualPathUserFiles) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kClsidUserFiles) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kVirtualPathNetwork) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kClsidNetwork) ||
            EqualsCaseInsensitiveAsciiW(item.target, shell_view::kVirtualPathDesktop);
        const bool has_filesystem_path =
            (is_win32_app || is_folder) &&
            !is_control_panel &&
            !is_inproc_settings &&
            (IsDriveLetterPath(expanded_target) || expanded_target.starts_with(L"\\\\"));

        const bool is_exe_target =
            is_win32_app && !is_control_panel && !is_inproc_settings &&
            EndsWithExtIgnoreCase(expanded_target, L".exe");

        const bool is_elevatable_exe =
            is_win32_app && !is_control_panel && !is_inproc_settings &&
            (is_exe_target ||
             EndsWithExtIgnoreCase(expanded_target, L".msi") ||
             EndsWithExtIgnoreCase(expanded_target, L".bat") ||
             EndsWithExtIgnoreCase(expanded_target, L".cmd") ||
             EndsWithExtIgnoreCase(expanded_target, L".ps1") ||
             EndsWithExtIgnoreCase(expanded_target, L".msc") ||
             EndsWithExtIgnoreCase(expanded_target, L".com") ||
             EndsWithExtIgnoreCase(expanded_target, L".cpl"));

        const std::wstring id_wide = os::FileSystemUtils::Utf8ToWide(item.id);
        const std::wstring& pin_lookup_key =
            (is_uwp_app && !item.aumid.empty()) ? item.aumid : item.target;
        const bool is_pinned_on_taskbar =
            (ctx_.pinnedMgr != nullptr) &&
            (ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, id_wide) ||
             ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, pin_lookup_key) ||
             (!item.aumid.empty() &&
              ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, item.aumid)));
        const bool can_pin_taskbar =
            is_pinned_on_taskbar || is_uwp_app || is_exe_target || is_control_panel || is_inproc_settings;

        const bool has_properties =
            has_filesystem_path || is_uwp_app || is_virtual_properties_folder || is_this_pc;
        const os::Win32UninstallInfo win32_uninstall =
            is_exe_target
                ? os::ProcessLauncher::ResolveWin32AppUninstall(
                      expanded_target, item.target, item.args)
                : os::Win32UninstallInfo{};
        const bool can_uninstall =
            (is_uwp_app && os::ProcessLauncher::IsUwpAppUninstallable(item.aumid)) ||
            (win32_uninstall.action != os::Win32UninstallAction::None);

        const auto lifetime = async_lifetime_;
        const core::PinnedAppItem item_copy = item;

        std::vector<ui::PopupMenuItem> menu_items;

        {
            ui::PopupMenuItem open_it{};
            open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_it.icon = is_folder ? core::FluentIconGlyph::FolderOpen
                                     : core::FluentIconGlyph::OpenInNewWindow;
            open_it.is_default = false;
            open_it.on_invoke = [this, lifetime, item_copy]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    HandleActivatePinnedItem(item_copy, false);
                }
            };
            menu_items.push_back(std::move(open_it));
        }

        if (is_elevatable_exe) {
            ui::PopupMenuItem admin_it{};
            admin_it.label = is_en ? L"Run as administrator" : ZhUiC(L"以管理员身份运行");
            admin_it.icon = core::FluentIconGlyph::ShieldAdmin;
            admin_it.on_invoke = [this, lifetime, item_copy]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    HandleActivatePinnedItem(item_copy, true);
                }
            };
            menu_items.push_back(std::move(admin_it));
        }

        if (has_filesystem_path) {
            ui::PopupMenuItem loc_it{};
            loc_it.label = is_folder
                               ? (is_en ? L"Open folder location" : ZhUiC(L"打开文件夹所在的位置"))
                               : (is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置"));
            loc_it.icon = core::FluentIconGlyph::Folder;
            loc_it.on_invoke = [this, lifetime, expanded_target]() {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                const std::wstring normalized = NormalizePathWithoutTrailingSlash(expanded_target);
                const std::filesystem::path target_p(normalized);
                const bool is_drive_root =
                    (normalized.size() == 3 && std::iswalpha(normalized[0]) != 0 &&
                     normalized[1] == L':' && (normalized[2] == L'\\' || normalized[2] == L'/'));
                const std::wstring parent_dir = is_drive_root
                                                    ? L"shell:MyComputerFolder"
                                                    : target_p.parent_path().wstring();
                const HMONITOR launch_mon = active_monitor_;
                CloseStartMenu(true, false);
                if (ctx_.eventBus != nullptr && !parent_dir.empty()) {
                    events::RequestNavigateAndSelectEvent nav{};
                    nav.folderOrVirtualPath = parent_dir;
                    nav.selectItemPaths.push_back(normalized);
                    nav.openInNewTab = true;
                    nav.preferredMonitor = launch_mon;
                    ctx_.eventBus->Publish(nav);
                }
            };
            menu_items.push_back(std::move(loc_it));
        }

        menu_items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem ren_it{};
            ren_it.label = is_en ? L"Rename" : ZhUiC(L"重命名");
            ren_it.shortcut_hint = L"F2";
            ren_it.icon = core::FluentIconGlyph::Rename;
            ren_it.on_invoke = [this, lifetime, item_index]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                    grid_view_ != nullptr) {
                    (void)grid_view_->BeginInlineRename(item_index);
                }
            };
            menu_items.push_back(std::move(ren_it));
        }

        {
            ui::PopupMenuItem unpin_it{};
            unpin_it.label = is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定");
            unpin_it.icon = core::FluentIconGlyph::Unpin;
            unpin_it.on_invoke = [this, lifetime, id_str = item.id]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                    ctx_.pinnedMgr != nullptr) {
                    (void)ctx_.pinnedMgr->UnpinItem(
                        events::PinTargetArea::StartMenu,
                        os::FileSystemUtils::Utf8ToWide(id_str));
                }
            };
            menu_items.push_back(std::move(unpin_it));
        }

        if (can_pin_taskbar) {
            ui::PopupMenuItem tb_it{};
            tb_it.label = is_pinned_on_taskbar
                              ? (is_en ? L"Unpin from taskbar" : ZhUiC(L"从任务栏取消固定"))
                              : (is_en ? L"Pin to taskbar" : ZhUiC(L"固定到任务栏"));
            tb_it.icon = is_pinned_on_taskbar ? core::FluentIconGlyph::Unpin
                                              : core::FluentIconGlyph::Pin;
            tb_it.on_invoke = [this, lifetime, item_copy, is_pinned_on_taskbar]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    ToggleTaskbarPinPreservingMetadata(item_copy, is_pinned_on_taskbar);
                }
            };
            menu_items.push_back(std::move(tb_it));
        }

        if (has_properties || can_uninstall) {
            menu_items.push_back(ui::PopupMenuItem::Separator());

            if (can_uninstall) {
                ui::PopupMenuItem uninstall_it{};
                uninstall_it.label = is_en ? L"Uninstall" : ZhUiC(L"卸载");
                uninstall_it.icon = core::FluentIconGlyph::Delete;
                uninstall_it.on_invoke = [this, lifetime, item_copy, is_uwp_app, is_en, win32_uninstall]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    CloseStartMenu(true, false);
                    if (is_uwp_app && !item_copy.aumid.empty()) {
                        const std::wstring app_name = item_copy.name.empty() ? item_copy.aumid : item_copy.name;
                        ui::MessageDialogRequest dlg{};
                        dlg.tone = ui::MessageDialogTone::Warning;
                        dlg.custom_icon = core::FluentIconGlyph::Delete;
                        dlg.title = is_en ? L"Uninstall App" : std::wstring(ZhUiC(L"卸载应用"));
                        dlg.message = is_en
                            ? (L"Uninstall \"" + app_name + L"\" and its related info?")
                            : (std::wstring(ZhUiC(L"确定要卸载 \"")) + app_name + std::wstring(ZhUiC(L"\" 及其相关信息吗？")));
                        dlg.buttons = {
                            {IDYES, is_en ? L"Uninstall" : std::wstring(ZhUiC(L"卸载")), ui::MessageDialogButtonStyle::Danger},
                            {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
                        };
                        dlg.default_button_id = IDCANCEL;
                        dlg.cancel_button_id = IDCANCEL;
                        if (ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES) {
                            auto* event_bus = ctx_.eventBus;
                            auto* pinned_mgr = ctx_.pinnedMgr;
                            auto* app_catalog = ctx_.appCatalog;
                            const std::string item_id = item_copy.id;
                            const std::wstring aumid_copy = item_copy.aumid;
                            os::ProcessLauncher::UninstallUwpByAumidAsync(
                                aumid_copy,
                                [lifetime, event_bus, pinned_mgr, app_catalog, item_id, aumid_copy]() {
                                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    if (event_bus != nullptr && pinned_mgr != nullptr) {
                                        event_bus->PostCallbackToMainThread([lifetime, pinned_mgr, item_id, aumid_copy]() {
                                            if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                                                if (!item_id.empty()) {
                                                    (void)pinned_mgr->UnpinItem(
                                                        events::PinTargetArea::StartMenu,
                                                        os::FileSystemUtils::Utf8ToWide(item_id));
                                                }
                                                (void)pinned_mgr->UnpinItem(
                                                    events::PinTargetArea::StartMenu, aumid_copy);
                                                (void)pinned_mgr->UnpinItem(
                                                    events::PinTargetArea::Taskbar, aumid_copy);
                                            }
                                        });
                                    }
                                    if (app_catalog != nullptr) {
                                        app_catalog->RequestRefresh();
                                    }
                                });
                        }
                    } else if (win32_uninstall.action == os::Win32UninstallAction::DirectCommand) {
                        auto* app_catalog = ctx_.appCatalog;
                        os::ProcessLauncher::RunWin32UninstallCommandAsync(
                            win32_uninstall.uninstall_command,
                            [lifetime, app_catalog]() {
                                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                                    app_catalog != nullptr) {
                                    app_catalog->RequestRefresh();
                                }
                            });
                    } else if (win32_uninstall.action == os::Win32UninstallAction::ControlPanel) {
                        os::ProcessLauncher::OpenProgramsAndFeaturesAsync();
                    }
                };
                menu_items.push_back(std::move(uninstall_it));
            }

            if (has_properties) {
                ui::PopupMenuItem prop_it{};
                prop_it.label = is_uwp_app ? (is_en ? L"App settings" : ZhUiC(L"应用设置"))
                                           : (is_en ? L"Properties" : ZhUiC(L"属性"));
                prop_it.icon = is_uwp_app ? core::FluentIconGlyph::Settings
                                          : core::FluentIconGlyph::Properties;
                prop_it.on_invoke = [this,
                                     lifetime,
                                     is_uwp_app,
                                     is_this_pc,
                                     has_filesystem_path,
                                     is_virtual_properties_folder,
                                     expanded_target,
                                     raw_target = item.target]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    CloseStartMenu(true, false, true);
                    if (is_uwp_app) {
                        os::ProcessLauncher::OpenUriAsync(L"ms-settings:appsfeatures");
                    } else if (is_this_pc) {
                        os::ProcessLauncher::OpenUriAsync(L"ms-settings:about");
                    } else if (has_filesystem_path || is_virtual_properties_folder) {
                        const std::wstring& prop_target = has_filesystem_path ? expanded_target : raw_target;
                        if (ctx_.fileOpEngine != nullptr) {
                            ctx_.fileOpEngine->ShowNativePropertiesDialogAsync({prop_target}, nullptr);
                        } else if (has_filesystem_path && ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning()) {
                            ctx_.threadPool->SubmitSta([expanded_target]() {
                                ::SHObjectProperties(nullptr, SHOP_FILEPATH, expanded_target.c_str(), nullptr);
                            });
                        }
                    }
                };
                menu_items.push_back(std::move(prop_it));
            }
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = screen_pt;
        placement.monitor = active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::LeftAlign;
        placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
        placement.dismiss_other_flyouts = false;

        widget_host_.DismissTooltipWithInvalidate();
        ScopedPopupFocusGuard guard(popup_focus_guard_depth_);
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            GetHwnd(),
            placement,
            std::move(menu_items),
            [this, lifetime]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                    is_visible_ && text_input_active_ && GetHwnd() != nullptr) {
                    ::SetFocus(GetHwnd());
                }
            });
    }

    void HandleActivateAllAppsItem(
        shell_view::CatalogAppEntry entry,
        bool run_as_admin) {
        CloseStartMenu(true, false, true);
        if (ctx_.appCatalog != nullptr) {
            ctx_.appCatalog->LaunchApp(entry, run_as_admin);
        }
    }

    void ShowAllAppsItemContextMenu(
        const shell_view::CatalogAppEntry& entry,
        PointI screen_pt) {
        if (GetHwnd() == nullptr) {
            return;
        }
        EnsureSharedPopupReady();

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const bool is_uwp = (entry.kind == shell_view::CatalogAppKind::Uwp);
        const std::wstring& pin_target =
            (!is_uwp && !entry.target_exe_path.empty()) ? entry.target_exe_path : entry.action_path;
        const std::wstring fs_path =
            !entry.target_exe_path.empty() ? entry.target_exe_path : entry.action_path;
        const std::wstring expanded_fs_path =
            is_uwp ? std::wstring{} : os::ProcessLauncher::ExpandEnvStrings(fs_path);
        const bool has_fs_path =
            !is_uwp && (IsDriveLetterPath(expanded_fs_path) || expanded_fs_path.starts_with(L"\\\\"));
        const std::wstring expanded_action_path =
            is_uwp ? std::wstring{} : os::ProcessLauncher::ExpandEnvStrings(entry.action_path);
        const bool action_is_existing_fs_path =
            !is_uwp &&
            (IsDriveLetterPath(expanded_action_path) || expanded_action_path.starts_with(L"\\\\")) &&
            ::GetFileAttributesW(expanded_action_path.c_str()) != INVALID_FILE_ATTRIBUTES;
        const std::wstring& expanded_location_path =
            action_is_existing_fs_path ? expanded_action_path : expanded_fs_path;
        const bool has_location_path =
            !is_uwp &&
            (IsDriveLetterPath(expanded_location_path) || expanded_location_path.starts_with(L"\\\\"));

        bool is_folder_target = false;
        if (has_fs_path) {
            const DWORD attr = ::GetFileAttributesW(expanded_fs_path.c_str());
            is_folder_target = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        }
        bool is_location_folder = false;
        if (has_location_path) {
            const DWORD loc_attr = ::GetFileAttributesW(expanded_location_path.c_str());
            is_location_folder =
                (loc_attr != INVALID_FILE_ATTRIBUTES && (loc_attr & FILE_ATTRIBUTE_DIRECTORY) != 0);
        }

        const bool is_exe_target =
            has_fs_path && !is_folder_target && EndsWithExtIgnoreCase(expanded_fs_path, L".exe");
        const bool is_elevatable =
            !is_uwp && !is_folder_target &&
            (!has_fs_path || is_exe_target ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".lnk") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".msi") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".bat") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".cmd") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".ps1") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".msc") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".com") ||
             EndsWithExtIgnoreCase(expanded_fs_path, L".cpl"));

        const bool is_pinned_start =
            (ctx_.pinnedMgr != nullptr) &&
            (ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, entry.action_path) ||
             ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, pin_target));
        const bool is_pinned_taskbar =
            (ctx_.pinnedMgr != nullptr) &&
            (ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, entry.action_path) ||
             ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, pin_target));
        const bool can_pin_taskbar =
            (ctx_.pinnedMgr != nullptr) && (is_pinned_taskbar || is_uwp || is_exe_target);

        const bool has_properties = has_location_path || is_uwp;
        const os::Win32UninstallInfo win32_uninstall =
            is_exe_target
                ? os::ProcessLauncher::ResolveWin32AppUninstall(
                      expanded_fs_path, entry.action_path)
                : os::Win32UninstallInfo{};
        const bool can_uninstall =
            (is_uwp && os::ProcessLauncher::IsUwpAppUninstallable(entry.action_path)) ||
            (win32_uninstall.action != os::Win32UninstallAction::None);

        const auto lifetime = async_lifetime_;
        const shell_view::CatalogAppEntry entry_copy = entry;

        std::vector<ui::PopupMenuItem> menu_items;

        {
            ui::PopupMenuItem open_it{};
            open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_it.icon = is_folder_target ? core::FluentIconGlyph::FolderOpen
                                            : core::FluentIconGlyph::OpenInNewWindow;
            open_it.on_invoke = [this, lifetime, entry_copy]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    HandleActivateAllAppsItem(entry_copy, false);
                }
            };
            menu_items.push_back(std::move(open_it));
        }

        if (is_elevatable) {
            ui::PopupMenuItem admin_it{};
            admin_it.label = is_en ? L"Run as administrator" : ZhUiC(L"以管理员身份运行");
            admin_it.icon = core::FluentIconGlyph::ShieldAdmin;
            admin_it.on_invoke = [this, lifetime, entry_copy]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    HandleActivateAllAppsItem(entry_copy, true);
                }
            };
            menu_items.push_back(std::move(admin_it));
        }

        if (has_location_path) {
            ui::PopupMenuItem loc_it{};
            loc_it.label = is_location_folder
                               ? (is_en ? L"Open folder location" : ZhUiC(L"打开文件夹所在的位置"))
                               : (is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置"));
            loc_it.icon = core::FluentIconGlyph::Folder;
            loc_it.on_invoke = [this, lifetime, expanded_location_path]() {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                const std::wstring normalized = NormalizePathWithoutTrailingSlash(expanded_location_path);
                const std::filesystem::path target_p(normalized);
                const bool is_drive_root =
                    (normalized.size() == 3 && std::iswalpha(normalized[0]) != 0 &&
                     normalized[1] == L':' && (normalized[2] == L'\\' || normalized[2] == L'/'));
                const std::wstring parent_dir = is_drive_root
                                                    ? L"shell:MyComputerFolder"
                                                    : target_p.parent_path().wstring();
                const HMONITOR launch_mon = active_monitor_;
                CloseStartMenu(true, false);
                if (ctx_.eventBus != nullptr && !parent_dir.empty()) {
                    events::RequestNavigateAndSelectEvent nav{};
                    nav.folderOrVirtualPath = parent_dir;
                    nav.selectItemPaths.push_back(normalized);
                    nav.openInNewTab = true;
                    nav.preferredMonitor = launch_mon;
                    ctx_.eventBus->Publish(nav);
                }
            };
            menu_items.push_back(std::move(loc_it));
        }

        if (ctx_.pinnedMgr != nullptr) {
            menu_items.push_back(ui::PopupMenuItem::Separator());

            {
                ui::PopupMenuItem pin_it{};
                pin_it.label = is_pinned_start
                    ? (is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定"))
                    : (is_en ? L"Pin to Start" : ZhUiC(L"固定到开始菜单"));
                pin_it.icon = is_pinned_start ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
                pin_it.on_invoke = [this, lifetime, entry_copy, pin_target, is_pinned_start]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                        ctx_.pinnedMgr == nullptr) {
                        return;
                    }
                    if (is_pinned_start) {
                        if (!ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::StartMenu, entry_copy.action_path)) {
                            (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::StartMenu, pin_target);
                        }
                    } else {
                        (void)ctx_.pinnedMgr->PinItem(
                            events::PinTargetArea::StartMenu,
                            entry_copy.action_path,
                            entry_copy.name);
                    }
                };
                menu_items.push_back(std::move(pin_it));
            }

            if (can_pin_taskbar) {
                ui::PopupMenuItem tb_it{};
                tb_it.label = is_pinned_taskbar
                    ? (is_en ? L"Unpin from taskbar" : ZhUiC(L"从任务栏取消固定"))
                    : (is_en ? L"Pin to taskbar" : ZhUiC(L"固定到任务栏"));
                tb_it.icon = is_pinned_taskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
                tb_it.on_invoke = [this, lifetime, entry_copy, pin_target, is_pinned_taskbar]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                        ctx_.pinnedMgr == nullptr) {
                        return;
                    }
                    if (is_pinned_taskbar) {
                        if (!ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, entry_copy.action_path)) {
                            (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, pin_target);
                        }
                    } else {
                        (void)ctx_.pinnedMgr->PinItem(
                            events::PinTargetArea::Taskbar,
                            entry_copy.action_path,
                            entry_copy.name);
                    }
                };
                menu_items.push_back(std::move(tb_it));
            }
        }

        if (has_properties || can_uninstall) {
            menu_items.push_back(ui::PopupMenuItem::Separator());

            if (can_uninstall) {
                ui::PopupMenuItem uninstall_it{};
                uninstall_it.label = is_en ? L"Uninstall" : ZhUiC(L"卸载");
                uninstall_it.icon = core::FluentIconGlyph::Delete;
                uninstall_it.on_invoke = [this, lifetime, entry_copy, is_uwp, is_en, win32_uninstall]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    CloseStartMenu(true, false, true);
                    if (is_uwp && !entry_copy.action_path.empty()) {
                        const std::wstring app_name =
                            entry_copy.name.empty() ? entry_copy.action_path : entry_copy.name;
                        ui::MessageDialogRequest dlg{};
                        dlg.tone = ui::MessageDialogTone::Warning;
                        dlg.custom_icon = core::FluentIconGlyph::Delete;
                        dlg.title = is_en ? L"Uninstall App" : std::wstring(ZhUiC(L"卸载应用"));
                        dlg.message = is_en
                            ? (L"Uninstall \"" + app_name + L"\" and its related info?")
                            : (std::wstring(ZhUiC(L"确定要卸载 \"")) + app_name + std::wstring(ZhUiC(L"\" 及其相关信息吗？")));
                        dlg.buttons = {
                            {IDYES, is_en ? L"Uninstall" : std::wstring(ZhUiC(L"卸载")), ui::MessageDialogButtonStyle::Danger},
                            {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
                        };
                        dlg.default_button_id = IDCANCEL;
                        dlg.cancel_button_id = IDCANCEL;
                        if (ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES) {
                            auto* event_bus = ctx_.eventBus;
                            auto* pinned_mgr = ctx_.pinnedMgr;
                            auto* app_catalog = ctx_.appCatalog;
                            const std::wstring aumid_copy = entry_copy.action_path;
                            os::ProcessLauncher::UninstallUwpByAumidAsync(
                                aumid_copy,
                                [lifetime, event_bus, pinned_mgr, app_catalog, aumid_copy]() {
                                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    if (event_bus != nullptr && pinned_mgr != nullptr) {
                                        event_bus->PostCallbackToMainThread([lifetime, pinned_mgr, aumid_copy]() {
                                            if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                                                (void)pinned_mgr->UnpinItem(
                                                    events::PinTargetArea::StartMenu, aumid_copy);
                                                (void)pinned_mgr->UnpinItem(
                                                    events::PinTargetArea::Taskbar, aumid_copy);
                                            }
                                        });
                                    }
                                    if (app_catalog != nullptr) {
                                        app_catalog->RequestRefresh();
                                    }
                                });
                        }
                    } else if (win32_uninstall.action == os::Win32UninstallAction::DirectCommand) {
                        auto* app_catalog = ctx_.appCatalog;
                        os::ProcessLauncher::RunWin32UninstallCommandAsync(
                            win32_uninstall.uninstall_command,
                            [lifetime, app_catalog]() {
                                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                                    app_catalog != nullptr) {
                                    app_catalog->RequestRefresh();
                                }
                            });
                    } else if (win32_uninstall.action == os::Win32UninstallAction::ControlPanel) {
                        os::ProcessLauncher::OpenProgramsAndFeaturesAsync();
                    }
                };
                menu_items.push_back(std::move(uninstall_it));
            }

            if (has_properties) {
                ui::PopupMenuItem prop_it{};
                prop_it.label = is_uwp ? (is_en ? L"App settings" : ZhUiC(L"应用设置"))
                                       : (is_en ? L"Properties" : ZhUiC(L"属性"));
                prop_it.icon = is_uwp ? core::FluentIconGlyph::Settings
                                      : core::FluentIconGlyph::Properties;
                prop_it.on_invoke = [this, lifetime, is_uwp, expanded_location_path]() {
                    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    CloseStartMenu(true, false, true);
                    if (is_uwp) {
                        os::ProcessLauncher::OpenUriAsync(L"ms-settings:appsfeatures");
                    } else if (!expanded_location_path.empty()) {
                        if (ctx_.fileOpEngine != nullptr) {
                            ctx_.fileOpEngine->ShowNativePropertiesDialogAsync({expanded_location_path}, nullptr);
                        } else if (ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning()) {
                            ctx_.threadPool->SubmitSta([expanded_location_path]() {
                                ::SHObjectProperties(nullptr, SHOP_FILEPATH, expanded_location_path.c_str(), nullptr);
                            });
                        }
                    }
                };
                menu_items.push_back(std::move(prop_it));
            }
        }

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = screen_pt;
        placement.monitor = active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::LeftAlign;
        placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
        placement.dismiss_other_flyouts = false;

        widget_host_.DismissTooltipWithInvalidate();
        ScopedPopupFocusGuard guard(popup_focus_guard_depth_);
        (void)ui::PopupMenuWindow::Shared().ShowWithPlacement(
            GetHwnd(),
            placement,
            std::move(menu_items),
            nullptr);
    }

    // 2. Bottom-Left User Account Menu (Lock, SignOut, SwitchUser, AccountSettings)
    void ShowAccountFlyoutMenu(const RectI& user_screen_rc) {
        if (bottom_bar_ == nullptr || GetHwnd() == nullptr) {
            return;
        }
        EnsureSharedPopupReady();

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const bool is_rdp = os::PowerAndSession::IsRemoteDesktopSession();
        const auto lifetime = async_lifetime_;

        auto make_acc_item = [&](AccountMenuAction act,
                                 core::FluentIconGlyph glyph,
                                 std::wstring label) {
            ui::PopupMenuItem it{};
            it.label = std::move(label);
            it.icon = glyph;
            it.on_invoke = [this, lifetime, act]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                    bottom_bar_ != nullptr) {
                    bottom_bar_->ExecuteAccountAction(act);
                }
            };
            return it;
        };

        std::vector<ui::PopupMenuItem> menu_items;
        menu_items.push_back(make_acc_item(
            AccountMenuAction::Lock,
            core::FluentIconGlyph::Lock,
            std::wstring(Tr(StringId::StartMenuLock))));
        menu_items.push_back(make_acc_item(
            AccountMenuAction::SignOut,
            core::FluentIconGlyph::SignOut,
            std::wstring(Tr(StringId::StartMenuSignOut))));
        menu_items.push_back(make_acc_item(
            AccountMenuAction::SwitchUser,
            core::FluentIconGlyph::SwitchUser,
            is_en ? L"Switch user" : ZhUiC(L"切换用户")));
        if (is_rdp) {
            menu_items.push_back(make_acc_item(
                AccountMenuAction::DisconnectRemote,
                core::FluentIconGlyph::NetworkDisconnect,
                std::wstring(Tr(StringId::StartMenuDisconnect))));
        }
        menu_items.push_back(ui::PopupMenuItem::Separator());
        menu_items.push_back(make_acc_item(
            AccountMenuAction::AccountSettings,
            core::FluentIconGlyph::Settings,
            is_en ? L"Account settings" : ZhUiC(L"账户设置")));

        const int32_t gap_px = DipToPhysical(6.0f, GetDpi());
        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{user_screen_rc.Center().x, user_screen_rc.top - gap_px};
        placement.exclude_rect = user_screen_rc;
        const RectI power_rc = bottom_bar_->GetStopScreenRect(BottomBarFocusStop::PowerButton);
        if (!power_rc.IsEmpty()) {
            placement.sibling_passthrough_rects.push_back(power_rc);
        }
        placement.monitor = active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::CenterAlign;
        placement.v_align = ui::PopupMenuAlignVertical::BottomAlign;
        placement.min_width_dip = 88.0f;
        placement.dismiss_other_flyouts = false;
        placement.toggle_on_right_click = true;

        widget_host_.DismissTooltipWithInvalidate();
        ScopedPopupFocusGuard guard(popup_focus_guard_depth_);
        const bool shown = ui::PopupMenuWindow::Shared().ShowWithPlacement(
            GetHwnd(),
            placement,
            std::move(menu_items),
            [this, lifetime]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    if (bottom_bar_ != nullptr) {
                        bottom_bar_->ClearActiveMenuStopIf(BottomBarFocusStop::UserCard);
                    }
                    if (is_visible_ && text_input_active_ && GetHwnd() != nullptr) {
                        ::SetFocus(GetHwnd());
                    }
                }
            });
        if (shown && bottom_bar_ != nullptr) {
            bottom_bar_->SetActiveMenuStop(BottomBarFocusStop::UserCard);
        }
    }

    // 3. Bottom-Right Explorer-Free Native Power Menu
    void ShowPowerFlyoutMenu(const RectI& power_screen_rc) {
        if (bottom_bar_ == nullptr || GetHwnd() == nullptr) {
            return;
        }
        EnsureSharedPopupReady();

        const bool hibernate_supported = os::PowerAndSession::IsHibernateSupported();
        const os::PendingUpdateRebootState pending_wu = os::QueryPendingUpdateRebootStateFast();
        if (bottom_bar_ != nullptr) {
            bottom_bar_->SetPendingUpdateReboot(pending_wu != os::PendingUpdateRebootState::None);
        }
        const auto lifetime = async_lifetime_;

        auto make_pwr_item = [&](PowerMenuAction act,
                                 core::FluentIconGlyph glyph,
                                 std::wstring label,
                                 std::optional<core::ThemeBrushRole> badge_role = std::nullopt) {
            ui::PopupMenuItem it{};
            it.label = std::move(label);
            it.icon = glyph;
            it.icon_badge_role = badge_role;
            it.on_invoke = [this, lifetime, act]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire) &&
                    bottom_bar_ != nullptr) {
                    const bool shift_pressed = os::PowerAndSession::IsShiftKeyPressed();
                    bottom_bar_->ExecutePowerAction(act, shift_pressed);
                }
            };
            return it;
        };

        std::vector<ui::PopupMenuItem> menu_items;
        menu_items.push_back(make_pwr_item(
            PowerMenuAction::Sleep,
            core::FluentIconGlyph::Sleep,
            std::wstring(Tr(StringId::StartMenuSleep))));
        if (hibernate_supported) {
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::Hibernate,
                core::FluentIconGlyph::Hibernate,
                std::wstring(Tr(StringId::StartMenuHibernate))));
        }
        if (pending_wu != os::PendingUpdateRebootState::None) {
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::UpdateAndShutdown,
                core::FluentIconGlyph::PowerButton,
                std::wstring(Tr(StringId::StartMenuUpdateAndShutdown)),
                core::ThemeBrushRole::Warning));
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::Shutdown,
                core::FluentIconGlyph::PowerButton,
                std::wstring(Tr(StringId::StartMenuShutdown))));
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::UpdateAndRestart,
                core::FluentIconGlyph::Restart,
                std::wstring(Tr(StringId::StartMenuUpdateAndRestart)),
                core::ThemeBrushRole::Warning));
            if (pending_wu == os::PendingUpdateRebootState::InstallAtShutdownOnly) {
                menu_items.push_back(make_pwr_item(
                    PowerMenuAction::Restart,
                    core::FluentIconGlyph::Restart,
                    std::wstring(Tr(StringId::StartMenuRestart))));
            }
        } else {
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::Shutdown,
                core::FluentIconGlyph::PowerButton,
                std::wstring(Tr(StringId::StartMenuShutdown))));
            menu_items.push_back(make_pwr_item(
                PowerMenuAction::Restart,
                core::FluentIconGlyph::Restart,
                std::wstring(Tr(StringId::StartMenuRestart))));
        }

        const int32_t gap_px = DipToPhysical(6.0f, GetDpi());
        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{power_screen_rc.Center().x, power_screen_rc.top - gap_px};
        placement.exclude_rect = power_screen_rc;
        const RectI user_rc = bottom_bar_->GetStopScreenRect(BottomBarFocusStop::UserCard);
        if (!user_rc.IsEmpty()) {
            placement.sibling_passthrough_rects.push_back(user_rc);
        }
        placement.monitor = active_monitor_;
        placement.h_align = ui::PopupMenuAlignHorizontal::CenterAlign;
        placement.v_align = ui::PopupMenuAlignVertical::BottomAlign;
        placement.min_width_dip = 84.0f;
        placement.dismiss_other_flyouts = false;
        placement.toggle_on_right_click = true;

        widget_host_.DismissTooltipWithInvalidate();
        ScopedPopupFocusGuard guard(popup_focus_guard_depth_);
        const bool shown = ui::PopupMenuWindow::Shared().ShowWithPlacement(
            GetHwnd(),
            placement,
            std::move(menu_items),
            [this, lifetime]() {
                if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                    if (bottom_bar_ != nullptr) {
                        bottom_bar_->ClearActiveMenuStopIf(BottomBarFocusStop::PowerButton);
                    }
                    if (is_visible_ && text_input_active_ && GetHwnd() != nullptr) {
                        ::SetFocus(GetHwnd());
                    }
                }
            });
        if (shown && bottom_bar_ != nullptr) {
            bottom_bar_->SetActiveMenuStop(BottomBarFocusStop::PowerButton);
        }
    }

    void ToggleTaskbarPinPreservingMetadata(const core::PinnedAppItem& item, bool currently_pinned) {
        if (ctx_.pinnedMgr == nullptr || ctx_.configCenter == nullptr) {
            return;
        }
        if (currently_pinned) {
            const std::wstring id_wide = os::FileSystemUtils::Utf8ToWide(item.id);
            if (!ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, id_wide)) {
                const std::wstring& fallback_key =
                    (item.type == "uwp_app" && !item.aumid.empty()) ? item.aumid : item.target;
                (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, fallback_key);
            }
            return;
        }

        core::PinnedConfig cfg = ctx_.configCenter->GetPinnedConfig();
        for (const auto& existing : cfg.taskbar_items) {
            if (existing.id == item.id) {
                return;
            }
        }
        cfg.taskbar_items.push_back(item);
        if (ctx_.configCenter->SavePinnedConfig(cfg)) {
            ctx_.pinnedMgr->EnsureMissingIconCachesBakedAsync();
            if (ctx_.eventBus != nullptr) {
                ctx_.eventBus->Publish(events::PinnedItemsChangedEvent{
                    static_cast<uint32_t>(events::PinTargetArea::Taskbar),
                });
            }
        }
    }

    // ------------------------------------------------------------------------
    // Frame Rendering & Event-Driven One-Shot Timer Management
    // ------------------------------------------------------------------------

    void RenderFrameIfNeeded() {
        if ((!is_visible_ && !is_closing_anim_) || !surface_.IsValid()) {
            return;
        }
        (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
    }

    void ArmOneShotCrossPageTimer(uint32_t delay_ms) noexcept {
        if (GetHwnd() == nullptr || !is_visible_ || delay_ms == 0) {
            if (cross_page_timer_active_ && GetHwnd() != nullptr) {
                ::KillTimer(GetHwnd(), kTimerIdCrossPageHover);
            }
            cross_page_timer_active_ = false;
            return;
        }
        ::SetTimer(GetHwnd(), kTimerIdCrossPageHover, delay_ms, nullptr);
        cross_page_timer_active_ = true;
    }

    void ArmOneShotTouchHoldTimer(uint32_t delay_ms) noexcept {
        if (GetHwnd() == nullptr || !is_visible_ || delay_ms == 0) {
            if (touch_hold_timer_active_ && GetHwnd() != nullptr) {
                ::KillTimer(GetHwnd(), kTimerIdTouchLongPress);
            }
            touch_hold_timer_active_ = false;
            return;
        }
        ::SetTimer(GetHwnd(), kTimerIdTouchLongPress, delay_ms, nullptr);
        touch_hold_timer_active_ = true;
    }

    void StartOutsideWatchTimer() noexcept {
        if (GetHwnd() == nullptr || !is_visible_) {
            return;
        }
        outside_watch_mouse_was_down_ = IsAnyMouseButtonDown();
        ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, kOutsideWatchIntervalMs, nullptr);
        outside_watch_timer_active_ = true;
    }

    void SetTextInputActive(bool active) noexcept {
        HWND hwnd = GetHwnd();
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            text_input_active_ = false;
            return;
        }
        if (active) {
            pending_restore_foreground_ = false;
            const HWND cur_fg = ::GetForegroundWindow();
            if (cur_fg != nullptr && cur_fg != hwnd &&
                !os::Win32Window::IsTaskbarWindowHandle(cur_fg) &&
                ::IsWindow(cur_fg) && ::IsWindowVisible(cur_fg)) {
                previous_foreground_hwnd_ = cur_fg;
            }
            text_input_active_ = true;
            in_focus_mode_transition_ = true;
            const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex_style & WS_EX_NOACTIVATE) != 0) {
                ::SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
            }
            (void)ForceActivateWindow(hwnd);
            in_focus_mode_transition_ = false;
            return;
        }

        EnsureNoActivateStyleRestored();
        if (!is_visible_ || ::GetForegroundWindow() != hwnd) {
            pending_restore_foreground_ = false;
            return;
        }
        if (IsAnyMouseButtonDown()) {
            pending_restore_foreground_ = true;
            return;
        }
        pending_restore_foreground_ = true;
        if (ctx_.eventBus != nullptr && async_lifetime_ != nullptr) {
            const auto lifetime = async_lifetime_;
            ctx_.eventBus->PostCallbackToMainThread([this, lifetime]() noexcept {
                if (lifetime->alive.load(std::memory_order_acquire) &&
                    pending_restore_foreground_ && !text_input_active_) {
                    if (!IsAnyMouseButtonDown()) {
                        RestorePreviousForegroundIfOwned();
                    }
                }
            });
        } else {
            RestorePreviousForegroundIfOwned();
        }
    }

    void EnsureNoActivateStyleRestored() noexcept {
        text_input_active_ = false;
        HWND hwnd = GetHwnd();
        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((ex_style & WS_EX_NOACTIVATE) == 0) {
                ::SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style | WS_EX_NOACTIVATE);
            }
        }
    }

    void RestorePreviousForegroundIfOwned() noexcept {
        pending_restore_foreground_ = false;
        HWND hwnd = GetHwnd();
        if (hwnd == nullptr || text_input_active_ || ::GetForegroundWindow() != hwnd) {
            return;
        }
        in_focus_mode_transition_ = true;
        if (previous_foreground_hwnd_ != nullptr &&
            previous_foreground_hwnd_ != hwnd &&
            ::IsWindow(previous_foreground_hwnd_) != FALSE &&
            ::IsWindowVisible(previous_foreground_hwnd_) != FALSE) {
            (void)::SetForegroundWindow(previous_foreground_hwnd_);
        }
        const HWND after_fg = ::GetForegroundWindow();
        if (after_fg != hwnd) {
            observed_foreground_hwnd_ = after_fg;
        }
        in_focus_mode_transition_ = false;
    }

    void StopAuxiliaryTimers() noexcept {
        if (GetHwnd() != nullptr) {
            if (cross_page_timer_active_) {
                ::KillTimer(GetHwnd(), kTimerIdCrossPageHover);
            }
            if (touch_hold_timer_active_) {
                ::KillTimer(GetHwnd(), kTimerIdTouchLongPress);
            }
            if (drag_watch_timer_active_) {
                ::KillTimer(GetHwnd(), kTimerIdDragOpenWatch);
            }
            if (outside_watch_timer_active_) {
                ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
            }
        }
        cross_page_timer_active_ = false;
        touch_hold_timer_active_ = false;
        drag_watch_timer_active_ = false;
        outside_watch_timer_active_ = false;
        outside_watch_mouse_was_down_ = false;
    }

    // ------------------------------------------------------------------------
    // Member State
    // ------------------------------------------------------------------------

    ShellHostContext ctx_{};
    std::shared_ptr<AsyncModuleLifetime> async_lifetime_;
    bool initialized_ = false;
    bool window_created_ = false;
    bool is_visible_ = false;
    bool is_opening_ = false;
    bool is_closing_anim_ = false;
    bool is_closing_start_menu_ = false;
    bool backdrop_active_ = false;
    bool drag_hover_noactivate_ = false;
    bool in_outbound_ole_drag_ = false;
    std::string outbound_drag_item_id_;
    bool outbound_drag_reordered_internally_ = false;
    bool text_input_active_ = false;
    bool in_focus_mode_transition_ = false;
    bool pending_restore_foreground_ = false;
    RectI target_bounds_px_{};
    bool is_repositioning_ = false;
    bool cross_page_timer_active_ = false;
    bool touch_hold_timer_active_ = false;
    bool drag_watch_timer_active_ = false;
    bool outside_watch_timer_active_ = false;
    bool outside_watch_mouse_was_down_ = false;

    HMONITOR active_monitor_ = nullptr;
    HWND previous_foreground_hwnd_ = nullptr;
    HWND observed_foreground_hwnd_ = nullptr;
    RECT last_anchor_button_rect_{};
    uint64_t last_open_tick_ms_ = 0;
    uint64_t last_deactivate_tick_ms_ = 0;
    POINT last_deactivate_cursor_pt_{0, 0};
    HMONITOR last_deactivate_monitor_ = nullptr;
    int32_t popup_focus_guard_depth_ = 0;

    StartMenuViewController view_ctrl_{};

    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    shell_view::OleDragDropEngine drag_drop_engine_;
    ui::Widget::Ptr root_widget_;
    std::shared_ptr<StartHeaderBarView> header_bar_;
    std::shared_ptr<StartPinnedGridView> grid_view_;
    std::shared_ptr<StartAllAppsView> all_apps_view_;
    std::shared_ptr<StartBottomBarView> bottom_bar_;

    core::EventBus::ScopedSubscription toggle_sub_;
    core::EventBus::ScopedSubscription dismiss_sub_;
    core::EventBus::ScopedSubscription flyout_vis_sub_;
    core::EventBus::ScopedSubscription pinned_changed_sub_;
    core::EventBus::ScopedSubscription recycle_bin_sub_;
    core::EventBus::ScopedSubscription topology_sub_;
    core::EventBus::ScopedSubscription work_area_sub_;
    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription device_recovered_sub_;
};

std::unique_ptr<IShellModule> CreateStartMenuModule() {
    return std::make_unique<StartMenuModule>();
}

} // namespace liteshell::modules
