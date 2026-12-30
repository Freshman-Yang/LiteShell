#include "TaskbarModule.h"

#include "os/protocol/TaskbarListProtocol.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/PrivacyAccessService.h"
#include "os/system/FileSystemUtils.h"
#include "os/window/ShellHooks.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/SwapChainSurface.h"
#include "PinnedTrayStateStore.h"
#include "StatusAreaStripView.h"
#include "TaskbarContextMenus.h"
#include "TaskbarTooltipPopup.h"
#include "TaskbarWindow.h"
#include "ThumbnailPeekFlyout.h"
#include "AltTabSwitcherWindow.h"
#include "WorkspaceManager.h"
#include "WorkspaceOverviewWindow.h"
#include "TrayOverflowFlyout.h"
#include "TrayPopupSessionTracker.h"
#include "UsbEjectController.h"
#include "WindowTracker.h"

#include <mutex>

namespace liteshell::modules {

namespace {

constexpr UINT_PTR kTimerIdCoalescedGroupsRefresh = 0x3010;
constexpr UINT kCoalescedGroupsRefreshDelayMs = 33;

[[nodiscard]] events::TaskbarVisibilityMode ToEventVisibilityMode(
    os::TaskbarVisibilityMode mode) noexcept {
    switch (mode) {
        case os::TaskbarVisibilityMode::HalfHidden:
            return events::TaskbarVisibilityMode::HalfHidden;
        case os::TaskbarVisibilityMode::AutoHide:
            return events::TaskbarVisibilityMode::AutoHide;
        case os::TaskbarVisibilityMode::AlwaysVisible:
        default:
            return events::TaskbarVisibilityMode::AlwaysVisible;
    }
}

[[nodiscard]] os::TaskbarVisibilityMode ToOsVisibilityMode(
    events::TaskbarVisibilityMode mode) noexcept {
    switch (mode) {
        case events::TaskbarVisibilityMode::HalfHidden:
            return os::TaskbarVisibilityMode::HalfHidden;
        case events::TaskbarVisibilityMode::AutoHide:
            return os::TaskbarVisibilityMode::AutoHide;
        case events::TaskbarVisibilityMode::AlwaysVisible:
        default:
            return os::TaskbarVisibilityMode::AlwaysVisible;
    }
}

class TaskbarModule final : public IShellModule {
public:
    TaskbarModule() = default;
    ~TaskbarModule() noexcept override {
        Shutdown();
    }

    [[nodiscard]] std::string_view GetModuleId() const noexcept override {
        return "Taskbar";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        if (initialized_) {
            return true;
        }
        ctx_ = ctx;
        if (ctx_.configCenter != nullptr) {
            const auto& fly_cfg = ctx_.configCenter->GetConfig().flyouts;
            const uint32_t s = fly_cfg.notification_dnd_schedule_start_hour % 24u;
            const uint32_t e = fly_cfg.notification_dnd_schedule_end_hour % 24u;
            if (fly_cfg.notification_dnd_schedule_enabled && s != e) {
                SYSTEMTIME st{};
                ::GetLocalTime(&st);
                const uint32_t h = st.wHour;
                notif_dnd_active_ = (s < e) ? (h >= s && h < e) : (h >= s || h < e);
            } else {
                notif_dnd_active_ = fly_cfg.notification_do_not_disturb;
            }
            notif_show_unread_dot_ = fly_cfg.notification_show_unread_indicator;
        }
        (void)pinned_tray_store_.Initialize(ctx_.configCenter);
        (void)usb_eject_controller_.Initialize(ctx_);

        taskbar_list_protocol_.SetEventCallback([this](const os::TaskbarListEvent& ev) {
            window_tracker_.HandleTaskbarListEvent(ev);
        });

        tray_parser_.SetTrayChangedCallback(
            [this](os::TrayChangeType change_type, const os::TrayIconEntry& entry) {
                SyncPinnedTrayIconsToPrimaryTaskbar();
                tray_overflow_flyout_.OnTrayEntryChanged(change_type, entry);
            });

        tray_parser_.SetTrayBalloonCallback(
            [this](const os::TrayBalloonNotification& balloon) {
                if (shutting_down_ || ctx_.eventBus == nullptr) {
                    os::TrayProtocolParser::DispatchBalloonEvent(
                        balloon.owner_hwnd, balloon.uid, balloon.callback_message,
                        balloon.version, NIN_BALLOONSHOW);
                    os::TrayProtocolParser::DispatchBalloonEvent(
                        balloon.owner_hwnd, balloon.uid, balloon.callback_message,
                        balloon.version, NIN_BALLOONTIMEOUT);
                    return;
                }
                events::ShowNotificationToastEvent ev{};
                ev.source = events::NotificationToastSource::TrayBalloon;
                ev.trayOwnerHwnd = balloon.owner_hwnd;
                ev.trayUid = balloon.uid;
                ev.trayCallbackMsg = balloon.callback_message;
                ev.trayVersion = balloon.version;
                ev.infoFlags = balloon.info_flags;
                ev.appName = balloon.app_name;
                ev.appId = balloon.app_id;
                ev.title = balloon.title;
                ev.body = balloon.body;
                if (balloon.icon_bitmap.IsValid()) {
                    ev.iconWidth = balloon.icon_bitmap.width;
                    ev.iconHeight = balloon.icon_bitmap.height;
                    ev.iconHash = balloon.icon_bitmap.pixel_hash;
                    ev.iconBgra = balloon.icon_bitmap.premultiplied_bgra.SharedPtr();
                }
                ctx_.eventBus->Publish(ev);
            });

        tray_parser_.SetIconRectQueryCallback(
            [this](const os::TrayIconEntry& entry) -> RectI {
                RectI chevron_rect{0, 0, 32, 32};
                if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                    if (auto inline_rc = primary_taskbar_->GetStatusAreaStrip()
                                             ->QueryPinnedTrayIconScreenRect(entry);
                        inline_rc.has_value()) {
                        return *inline_rc;
                    }
                    chevron_rect = primary_taskbar_->GetStatusAreaStrip()->GetChevronScreenRect();
                }
                return tray_overflow_flyout_.QueryTrayIconScreenRect(entry, chevron_rect);
            });

        window_tracker_.SetGroupsChangedCallback([this]() {
            if (shutting_down_) {
                return;
            }
            for (auto& [mon, window] : taskbar_windows_) {
                if (window) {
                    window->RefreshAppGroups();
                }
            }
            if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                (void)primary_taskbar_->GetStatusAreaStrip()->RefreshImeState();
            }
            thumbnail_peek_flyout_.OnTrackedWindowsChanged();
            alt_tab_switcher_.OnTrackedWindowsChanged();
            if (!suppress_overview_groups_refresh_) {
                workspace_overview_.OnTrackedWindowsChanged();
            }
        });

        window_tracker_.SetDeferredGroupsRefreshCallback([this]() {
            if (shutting_down_) {
                return;
            }
            if (bound_primary_hwnd_ != nullptr && ::IsWindow(bound_primary_hwnd_)) {
                if (!coalesced_groups_timer_armed_) {
                    coalesced_groups_timer_armed_ =
                        (::SetTimer(
                             bound_primary_hwnd_,
                             kTimerIdCoalescedGroupsRefresh,
                             kCoalescedGroupsRefreshDelayMs,
                             nullptr) != 0);
                    if (!coalesced_groups_timer_armed_) {
                        window_tracker_.FlushDeferredGroupsRefresh();
                    }
                }
                return;
            }
            window_tracker_.FlushDeferredGroupsRefresh();
        });

        window_tracker_.SetPreMinimizeCallback([this](HWND hwnd) {
            if (!shutting_down_) {
                thumbnail_peek_flyout_.CapturePreMinimizeSnapshot(hwnd, /*force_refresh=*/true);
            }
        });

        window_tracker_.SetWindowSnapshotRetiredCallback([this](HWND hwnd) {
            if (!shutting_down_) {
                thumbnail_peek_flyout_.RemoveCachedSnapshot(hwnd);
            }
        });

        window_tracker_.SetWindowTitleChangedCallback(
            [this](HWND hwnd, std::string_view /*group_key*/, std::wstring_view new_title) {
                if (shutting_down_) {
                    return;
                }
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window && window->GetAppButtonsStrip()) {
                        window->GetAppButtonsStrip()->UpdateWindowTitleInPlace(hwnd, new_title);
                    }
                }
                thumbnail_peek_flyout_.OnWindowTitleUpdated(hwnd, new_title);
                alt_tab_switcher_.OnWindowTitleUpdated(hwnd, new_title);
                workspace_overview_.OnWindowTitleUpdated(hwnd, new_title);
            });

        if (!window_tracker_.Initialize(ctx_, &taskbar_list_protocol_)) {
            return false;
        }
        (void)workspace_manager_.Initialize(ctx_, &window_tracker_);
        window_tracker_.SetWorkspaceManager(&workspace_manager_);
        workspace_manager_.SetStateChangedCallback([this]() {
            if (shutting_down_) {
                return;
            }
            suppress_overview_groups_refresh_ = true;
            window_tracker_.RefreshForWorkspaceChange();
            suppress_overview_groups_refresh_ = false;
            workspace_overview_.PruneWorkspaceThumbnails();
            workspace_overview_.OnWorkspaceStateChanged();
        });
        workspace_manager_.SetBeforeLeaveWorkspaceCallback(
            [this](uint32_t leaving_ws_id, const std::vector<HWND>& hwnds_to_hide) {
                if (shutting_down_) {
                    return;
                }
                // Capture a pure-GPU 352x198 desktop thumbnail for the leaving workspace before
                // its windows are parked hidden (skipped when switching from inside Win+Tab,
                // where Show() already captured the clean pre-overlay desktop).
                if (!workspace_overview_.ShouldSuppressLeaveCapture()) {
                    workspace_overview_.CaptureWorkspaceDesktopThumbnail(leaving_ws_id, nullptr);
                }
                // Capture Tier-2 snapshots synchronously (parallel off-UI-thread, <= 70ms budget)
                // for uncached visible windows BEFORE SwitchToWorkspace parks them with SWP_HIDEWINDOW
                // (prevents the async-worker vs SWP_HIDEWINDOW race that left inactive desktop cards
                // on Tier-3 icon fallback; already-warmed windows cost 0 ms).
                thumbnail_peek_flyout_.CaptureSnapshotsBeforeHideSync(hwnds_to_hide, 70u);
            });
        launch_cb_bridge_ = std::make_shared<LaunchCallbackBridge>();
        launch_cb_bridge_->bus = ctx_.eventBus;
        launch_cb_bridge_->owner = this;
        auto launch_bridge = launch_cb_bridge_;
        os::ShellHooks::SetUserLaunchCompletedCallback(
            [launch_bridge = std::move(launch_bridge)](
                uint64_t token,
                uint32_t child_pid,
                std::wstring resolved_exe_path,
                std::wstring aumid) {
                std::scoped_lock lock(launch_bridge->mutex);
                if (!launch_bridge->alive || !launch_bridge->bus || !launch_bridge->owner) {
                    return;
                }
                launch_bridge->bus->PostCallbackToMainThread(
                    [launch_bridge,
                     token,
                     child_pid,
                     exe = std::move(resolved_exe_path),
                     aumid = std::move(aumid)]() mutable {
                        TaskbarModule* self = nullptr;
                        {
                            std::scoped_lock inner_lock(launch_bridge->mutex);
                            if (!launch_bridge->alive || !launch_bridge->owner) {
                                return;
                            }
                            self = launch_bridge->owner;
                        }
                        if (self->shutting_down_) {
                            return;
                        }
                        self->workspace_manager_.OnUserAppLaunched(
                            token, child_pid, std::move(exe), std::move(aumid));
                    });
            });

        SubscribeEvents();
        shutting_down_ = false;
        initialized_ = true;
        return true;
    }

    void Start() override {
        if (!initialized_ || started_) {
            return;
        }

        const core::TaskbarConfig tb_cfg = GetCurrentTaskbarConfig();
        const os::TaskbarVisibilityMode vis_mode =
            os::ParseTaskbarVisibilityMode(tb_cfg.visibility_mode);
        const int32_t clamped_h = (std::max)(36, tb_cfg.height_dip);
        const int32_t clamped_half_h = (std::max)(20, tb_cfg.half_hidden_height_dip);

        applied_vis_mode_ = vis_mode;
        applied_height_dip_ = clamped_h;
        applied_half_height_dip_ = clamped_half_h;
        applied_show_on_secondary_ = tb_cfg.show_on_secondary_monitors;

        if (ctx_.workAreaMgr) {
            if (topology_cb_id_ != 0) {
                ctx_.workAreaMgr->RemoveTopologyChangedCallback(topology_cb_id_);
                topology_cb_id_ = 0;
            }
            ctx_.workAreaMgr->SetVisibilityMode(
                vis_mode,
                static_cast<float>(clamped_h),
                static_cast<float>(clamped_half_h),
                tb_cfg.show_on_secondary_monitors);
        }

        InitializeTaskbarFlyoutsAndMenus();
        SyncTaskbarWindowsWithTopology();
        BindPrimaryTaskbarProtocols(false);

        if (ctx_.workAreaMgr) {
            topology_cb_id_ = ctx_.workAreaMgr->AddTopologyChangedCallback(
                [this](const std::vector<os::MonitorInfo>& monitors) {
                    if (!shutting_down_ && started_) {
                        OnMonitorTopologyChanged(monitors);
                    }
                });
        }

        // Adopt polite-restart workspace snapshot BEFORE RefreshAllWindows so parked HWNDs
        // are recognized and tracked seamlessly without visual flash.
        (void)workspace_manager_.AdoptRestartSnapshot(ResolveWorkspaceRestartSnapshotPath());

        window_tracker_.RefreshAllWindows();
        started_ = true;

        // Warm Tier-2 snapshots asynchronously in the background for currently visible active
        // workspace windows so switching desktops right after startup/restart has instant
        // previews with zero UI-thread stall.
        const uint32_t initial_ws = workspace_manager_.GetActiveWorkspaceId();
        for (const auto& inst : window_tracker_.GetWindowsForWorkspace(initial_ws)) {
            if (inst.hwnd != nullptr && !inst.is_minimized &&
                ::IsWindow(inst.hwnd) && ::IsWindowVisible(inst.hwnd) && !::IsIconic(inst.hwnd) &&
                core::SwapChainSurface::FindByHwnd(inst.hwnd) == nullptr) {
                thumbnail_peek_flyout_.CapturePreMinimizeSnapshot(inst.hwnd, /*force_refresh=*/false);
            }
        }

        // Restore live tray entries from a polite Host restart (e.g. Ctrl+Alt+Shift+R)
        // BEFORE broadcasting TaskbarCreated so non-TaskbarCreated apps (like NeatDM) survive.
        if (tray_parser_.RestoreRestartSnapshot(ResolveTrayRestartSnapshotPath()) > 0) {
            SyncPinnedTrayIconsToPrimaryTaskbar();
        }

        // Start native lightweight USB Safe Removal tray component after Shell_TrayWnd is bound.
        usb_eject_controller_.Start(bound_primary_hwnd_);

        // Broadcast TaskbarCreated once after Shell_TrayWnd and all protocols/flyouts are ready
        os::ShellHooks::BroadcastTaskbarCreated();
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        if (!initialized_ || shutting_down_) {
            return;
        }

        if (HasReloadDomain(domainMask, ConfigReloadDomain::Pinned)) {
            window_tracker_.ReloadPinnedItems();
        }

        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config)) {
            const core::TaskbarConfig tb_cfg = GetCurrentTaskbarConfig();
            const os::TaskbarVisibilityMode new_vis_mode =
                os::ParseTaskbarVisibilityMode(tb_cfg.visibility_mode);
            const int32_t clamped_h = (std::max)(36, tb_cfg.height_dip);
            const int32_t clamped_half_h = (std::max)(20, tb_cfg.half_hidden_height_dip);

            const bool work_area_params_changed =
                (applied_vis_mode_ != new_vis_mode) ||
                (applied_height_dip_ != clamped_h) ||
                (applied_half_height_dip_ != clamped_half_h) ||
                (applied_show_on_secondary_ != tb_cfg.show_on_secondary_monitors);

            applied_vis_mode_ = new_vis_mode;
            applied_height_dip_ = clamped_h;
            applied_half_height_dip_ = clamped_half_h;
            applied_show_on_secondary_ = tb_cfg.show_on_secondary_monitors;

            for (auto& [mon, window] : taskbar_windows_) {
                if (window) {
                    window->ApplyTaskbarConfig(tb_cfg);
                }
            }

            if (ctx_.configCenter != nullptr) {
                const bool show_dot =
                    ctx_.configCenter->GetConfig().flyouts.notification_show_unread_indicator;
                if (notif_show_unread_dot_ != show_dot) {
                    notif_show_unread_dot_ = show_dot;
                    for (auto& [mon, window] : taskbar_windows_) {
                        if (window) {
                            window->SetShowUnreadNotificationDot(notif_show_unread_dot_);
                        }
                    }
                }
            }

            if (ctx_.workAreaMgr && work_area_params_changed) {
                ctx_.workAreaMgr->SetVisibilityMode(
                    new_vis_mode,
                    static_cast<float>(clamped_h),
                    static_cast<float>(clamped_half_h),
                    tb_cfg.show_on_secondary_monitors);
            }

            SyncTaskbarWindowsWithTopology();
            BindPrimaryTaskbarProtocols(true);
            SyncTouchKeyboardButtonVisibility();
            alt_tab_switcher_.SetEnabled(tb_cfg.enable_alt_tab_switcher);
        }
        // Theme/material updates are handled via ThemeAndMaterialChangedEvent with exact
        // materialChanged / uiPaletteChanged gating (avoids DWM glass flicker on wallpaper edits).
    }

    void PrepareForRestart() noexcept override {
        if (!initialized_ || shutting_down_) {
            return;
        }
        prepared_for_restart_ = true;
        (void)tray_parser_.SaveRestartSnapshot(ResolveTrayRestartSnapshotPath());
        (void)workspace_manager_.SaveRestartSnapshot(ResolveWorkspaceRestartSnapshotPath());
    }

    void TrimResources() override {
        taskbar_list_protocol_.PruneDeadWindows();
        (void)tray_parser_.ReapZombieIcons();
        workspace_manager_.PruneDeadWindows();
        thumbnail_peek_flyout_.TrimSnapshots();
        alt_tab_switcher_.TrimResources();
        workspace_overview_.TrimResources();
        tray_overflow_flyout_.TrimIcons();
        for (auto& [mon, window] : taskbar_windows_) {
            (void)mon;
            if (window && window->GetStatusAreaStrip()) {
                window->GetStatusAreaStrip()->PruneStaleIconCache();
            }
        }
    }

    void Shutdown() noexcept override {
        if (!initialized_) {
            return;
        }
        shutting_down_ = true;

        flyout_vis_sub_.Reset();
        occlusion_sub_.Reset();
        slot_action_sub_.Reset();
        workspace_action_sub_.Reset();
        theme_changed_sub_.Reset();
        device_recovered_sub_.Reset();
        mini_osd_sub_.Reset();
        system_status_sub_.Reset();
        notif_state_sub_.Reset();
        tablet_posture_sub_.Reset();

        if (ctx_.workAreaMgr && topology_cb_id_ != 0) {
            ctx_.workAreaMgr->RemoveTopologyChangedCallback(topology_cb_id_);
            topology_cb_id_ = 0;
        }

        // Sever all cross-component callbacks BEFORE tearing down windows and sibling members
        context_menus_.SetHoverStateChangedCallback(nullptr);
        context_menus_.SetVisibilityChangedCallback(nullptr);
        context_menus_.SetVisibilityModeChangedCallback(nullptr);
        context_menus_.SetStartAnchorProviderCallback(nullptr);
        thumbnail_peek_flyout_.SetHoverStateChangedCallback(nullptr);
        thumbnail_peek_flyout_.SetVisibilityChangedCallback(nullptr);
        thumbnail_peek_flyout_.SetCursorOnHotSwitchSlotCallback(nullptr);
        tray_overflow_flyout_.SetVisibilityChangedCallback(nullptr);
        tray_overflow_flyout_.SetHoverStateChangedCallback(nullptr);
        tray_overflow_flyout_.SetHoverTooltipCallback(nullptr);
        tray_overflow_flyout_.SetDragToTaskbarCallbacks(nullptr, nullptr);
        tray_overflow_flyout_.SetIsEntryInlineCallback(nullptr);
        tray_overflow_flyout_.SetTrayIconInvokeCallback(nullptr);
        EndTrayPopupYieldSession();
        window_tracker_.SetGroupsChangedCallback(nullptr);
        window_tracker_.SetDeferredGroupsRefreshCallback(nullptr);
        window_tracker_.SetPreMinimizeCallback(nullptr);
        window_tracker_.SetWindowSnapshotRetiredCallback(nullptr);
        window_tracker_.SetWindowTitleChangedCallback(nullptr);
        tray_parser_.SetTrayChangedCallback(nullptr);
        tray_parser_.SetTrayBalloonCallback(nullptr);
        tray_parser_.SetIconRectQueryCallback(nullptr);
        taskbar_list_protocol_.SetEventCallback(nullptr);

        if (bound_primary_hwnd_ != nullptr) {
            if (::IsWindow(bound_primary_hwnd_)) {
                if (coalesced_groups_timer_armed_) {
                    ::KillTimer(bound_primary_hwnd_, kTimerIdCoalescedGroupsRefresh);
                }
                os::TaskbarListProtocol::UnbindTaskbandProperty(bound_primary_hwnd_);
            }
            coalesced_groups_timer_armed_ = false;
            bound_primary_hwnd_ = nullptr;
        }

        if (ctx_.shellHooks && owns_shell_hooks_binding_) {
            ctx_.shellHooks->Shutdown();
            owns_shell_hooks_binding_ = false;
        }

        usb_eject_controller_.Shutdown();
        tray_drag_ghost_.Shutdown();
        tooltip_popup_.Shutdown();
        context_menus_.Shutdown();
        workspace_overview_.Shutdown();
        alt_tab_switcher_.Shutdown();
        thumbnail_peek_flyout_.Shutdown();
        tray_overflow_flyout_.Shutdown();
        tray_parser_.Shutdown();

        for (auto& [mon, window] : taskbar_windows_) {
            if (window) {
                window->Shutdown();
            }
        }
        taskbar_windows_.clear();
        primary_taskbar_ = nullptr;

        window_tracker_.SetWorkspaceManager(nullptr);
        os::ShellHooks::SetUserLaunchCompletedCallback(nullptr);
        if (launch_cb_bridge_) {
            std::scoped_lock lock(launch_cb_bridge_->mutex);
            launch_cb_bridge_->alive = false;
            launch_cb_bridge_->bus = nullptr;
            launch_cb_bridge_->owner = nullptr;
        }
        launch_cb_bridge_.reset();
        workspace_manager_.Shutdown(prepared_for_restart_);
        window_tracker_.Shutdown();
        overflow_hovered_ = false;
        peek_hovered_ = false;
        menu_hovered_ = false;
        started_ = false;
        initialized_ = false;
        ctx_ = {};
    }

private:
    [[nodiscard]] core::TaskbarConfig GetCurrentTaskbarConfig() const {
        if (ctx_.configCenter) {
            return ctx_.configCenter->GetConfig().taskbar;
        }
        return core::TaskbarConfig{};
    }

    void InitializeTaskbarFlyoutsAndMenus() {
        (void)tooltip_popup_.Initialize(ctx_);
        (void)tray_overflow_flyout_.Initialize(
            ctx_, &tray_parser_, &pinned_tray_store_, &tray_popup_session_);
        (void)thumbnail_peek_flyout_.Initialize(ctx_, &window_tracker_);
        (void)alt_tab_switcher_.Initialize(
            ctx_,
            &window_tracker_,
            &thumbnail_peek_flyout_,
            GetCurrentTaskbarConfig().enable_alt_tab_switcher);
        (void)workspace_overview_.Initialize(
            ctx_,
            &window_tracker_,
            &workspace_manager_,
            &thumbnail_peek_flyout_);
        (void)context_menus_.Initialize(ctx_, &window_tracker_);
        context_menus_.SetWorkspaceManager(&workspace_manager_);

        tray_overflow_flyout_.SetHoverTooltipCallback(
            [this](const taskbar::TaskbarHoverTooltipTarget& target) {
                if (!shutting_down_) {
                    tooltip_popup_.UpdateHoverTarget(target);
                }
            });

        tray_overflow_flyout_.SetIsEntryInlineCallback(
            [this](const os::TrayIconEntry& entry) -> bool {
                if (shutting_down_ || !primary_taskbar_ ||
                    !primary_taskbar_->GetStatusAreaStrip()) {
                    return false;
                }
                return primary_taskbar_->GetStatusAreaStrip()->IsEntryDisplayedInline(entry);
            });

        tray_overflow_flyout_.SetTrayIconInvokeCallback(
            [this](
                const os::TrayIconEntry& entry,
                ui::MouseButton button,
                bool is_double_click,
                PointI screen_pt) {
                InvokeTrayIconWithZOrderYield(
                    entry,
                    button,
                    is_double_click,
                    screen_pt,
                    taskbar::TrayInvocationOrigin::OverflowFlyout);
            });

        tray_overflow_flyout_.SetDragToTaskbarCallbacks(
            [this](const os::TrayIconEntry& entry, PointI screen_pt) {
                if (shutting_down_ || !primary_taskbar_) {
                    return;
                }
                tooltip_popup_.DismissImmediately();
                primary_taskbar_->SetTrayDragActive(true);
                const bool dark = ctx_.themeManager
                                      ? ctx_.themeManager->GetResolvedTheme().is_dark_mode
                                      : true;
                tray_drag_ghost_.ShowOrMove(
                    entry.icon_bitmap, screen_pt, primary_taskbar_->GetDpi(), dark);
                if (auto* status_strip = primary_taskbar_->GetStatusAreaStrip()) {
                    (void)status_strip->OnExternalTrayDragOver(entry, screen_pt);
                }
            },
            [this](const os::TrayIconEntry& entry, PointI screen_pt) -> bool {
                tray_drag_ghost_.Hide();
                if (shutting_down_ || !primary_taskbar_) {
                    return false;
                }
                bool pinned = false;
                if (auto* status_strip = primary_taskbar_->GetStatusAreaStrip()) {
                    if (auto insert_idx = status_strip->OnExternalTrayDragDrop(entry, screen_pt);
                        insert_idx.has_value()) {
                        pinned = pinned_tray_store_.PinEntryAt(entry, *insert_idx, true);
                        SyncPinnedTrayIconsToPrimaryTaskbar();
                        tray_overflow_flyout_.RefreshPinnedFilterAndLayout(
                            status_strip->GetChevronScreenRect());
                    } else {
                        status_strip->OnExternalTrayDragLeave();
                    }
                }
                primary_taskbar_->SetTrayDragActive(false);
                return pinned;
            });

        tray_overflow_flyout_.SetVisibilityChangedCallback([this](bool visible) {
            if (visible) {
                tooltip_popup_.DismissImmediately();
            } else {
                tooltip_popup_.SuppressAtCurrentCursor();
                if (tray_popup_session_.IsActive() &&
                    tray_popup_session_.GetOrigin() ==
                        taskbar::TrayInvocationOrigin::OverflowFlyout &&
                    !tray_popup_session_.IsTrayMenuOrPopupActive() &&
                    !tray_popup_session_.IsWithinInitialGrace()) {
                    EndTrayPopupYieldSession();
                }
            }
            if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                primary_taskbar_->GetStatusAreaStrip()->SetChevronExpanded(visible);
            }
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        tray_overflow_flyout_.SetHoverStateChangedCallback([this](bool hovered) {
            overflow_hovered_ = hovered;
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        thumbnail_peek_flyout_.SetHoverStateChangedCallback([this](bool hovered) {
            if (hovered) {
                tooltip_popup_.DismissImmediately();
            }
            peek_hovered_ = hovered;
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        thumbnail_peek_flyout_.SetVisibilityChangedCallback([this](bool visible) {
            if (visible) {
                tooltip_popup_.DismissImmediately();
            }
            const std::string_view active_key =
                visible ? thumbnail_peek_flyout_.GetCurrentGroupKey() : std::string_view{};
            for (auto& [mon, window] : taskbar_windows_) {
                if (window && window->GetAppButtonsStrip()) {
                    window->GetAppButtonsStrip()->SetPeekFlyoutOpenState(visible, active_key);
                }
            }
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        thumbnail_peek_flyout_.SetCursorOnHotSwitchSlotCallback([this](PointI screen_pt) noexcept {
            for (const auto& [mon, window] : taskbar_windows_) {
                (void)mon;
                if (window && window->GetAppButtonsStrip() &&
                    window->GetAppButtonsStrip()->IsScreenPointOnPreviewableAppSlot(screen_pt)) {
                    return true;
                }
            }
            return false;
        });

        context_menus_.SetHoverStateChangedCallback([this](bool hovered) {
            if (hovered) {
                tooltip_popup_.DismissImmediately();
            }
            menu_hovered_ = hovered;
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        context_menus_.SetVisibilityChangedCallback([this](bool visible) {
            if (visible) {
                tooltip_popup_.DismissImmediately();
                thumbnail_peek_flyout_.DismissImmediately();
            } else {
                tooltip_popup_.SuppressAtCurrentCursor();
            }
            for (auto& [mon, window] : taskbar_windows_) {
                if (window && window->GetAppButtonsStrip()) {
                    window->GetAppButtonsStrip()->SetContextMenuOpenState(visible);
                }
            }
            UpdateTaskbarAssociatedFlyoutHoverState();
        });

        context_menus_.SetVisibilityModeChangedCallback(
            [this](events::TaskbarVisibilityMode new_mode) {
                core::TaskbarConfig tb_cfg = GetCurrentTaskbarConfig();
                tb_cfg.visibility_mode =
                    std::string(events::ToTaskbarVisibilityModeString(new_mode));

                const os::TaskbarVisibilityMode os_mode = ToOsVisibilityMode(new_mode);
                applied_vis_mode_ = os_mode;
                applied_show_on_secondary_ = tb_cfg.show_on_secondary_monitors;

                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->ApplyTaskbarConfig(tb_cfg);
                    }
                }

                if (ctx_.workAreaMgr) {
                    ctx_.workAreaMgr->SetVisibilityMode(
                        os_mode,
                        static_cast<float>((std::max)(36, tb_cfg.height_dip)),
                        static_cast<float>((std::max)(20, tb_cfg.half_hidden_height_dip)),
                        tb_cfg.show_on_secondary_monitors);
                }
            });

        context_menus_.SetStartAnchorProviderCallback([this](HMONITOR* inout_mon) -> RectI {
            taskbar::TaskbarWindow* target = nullptr;
            if (inout_mon != nullptr && *inout_mon != nullptr) {
                auto it = taskbar_windows_.find(*inout_mon);
                if (it != taskbar_windows_.end() && it->second) {
                    target = it->second.get();
                }
            }
            if (!target) {
                target = FindActiveOrPrimaryTaskbar();
            }
            if (target && target->GetAppButtonsStrip()) {
                if (inout_mon) {
                    *inout_mon = target->GetMonitorHandle();
                }
                RectI start_rc = target->GetAppButtonsStrip()->GetStartButtonScreenRect();
                if (!target->IsExpanded() && !start_rc.IsEmpty()) {
                    const int32_t top_pad_px = DipToPhysical(4.0f, target->GetDpi());
                    const int32_t btn_h = start_rc.Height();
                    start_rc.top = target->GetExpandedTopScreenY() + top_pad_px;
                    start_rc.bottom = start_rc.top + btn_h;
                }
                return start_rc;
            }
            return {};
        });
    }

    void UpdateTaskbarAssociatedFlyoutHoverState() {
        if (shutting_down_ || !initialized_) {
            return;
        }
        const bool overflow_active =
            overflow_hovered_ || tray_overflow_flyout_.IsFlyoutOpen();
        const HMONITOR overflow_mon = tray_overflow_flyout_.GetAnchorMonitor();

        const bool tray_popup_active = tray_overflow_flyout_.IsTrayPopupMenuActive();
        HMONITOR tray_popup_mon = nullptr;
        if (tray_popup_active) {
            if (tray_popup_session_.IsActive() &&
                tray_popup_session_.GetOrigin() == taskbar::TrayInvocationOrigin::OverflowFlyout &&
                overflow_mon != nullptr) {
                tray_popup_mon = overflow_mon;
            } else if (primary_taskbar_) {
                tray_popup_mon = primary_taskbar_->GetMonitorHandle();
            } else {
                tray_popup_mon = overflow_mon;
            }
        }

        const bool peek_active =
            peek_hovered_ || thumbnail_peek_flyout_.IsFlyoutOpen();
        const HMONITOR peek_mon = thumbnail_peek_flyout_.GetAnchorMonitor();

        const bool menu_active =
            menu_hovered_ || context_menus_.IsMenuOpen();
        const HMONITOR menu_mon = context_menus_.GetActiveMonitor();

        for (auto& [mon, window] : taskbar_windows_) {
            if (!window) {
                continue;
            }
            const bool associated_on_this_monitor =
                (overflow_active && overflow_mon == mon) ||
                (tray_popup_active && tray_popup_mon == mon) ||
                (peek_active && peek_mon == mon) ||
                (menu_active && menu_mon == mon);
            window->SetAssociatedFlyoutHovered(associated_on_this_monitor);
        }
    }

    void ConfigureTaskbarWindowCallbacks(taskbar::TaskbarWindow* window) {
        if (!window) {
            return;
        }

        const HMONITOR mon = window->GetMonitorHandle();

        window->SetHoverTooltipCallback(
            [this](const taskbar::TaskbarHoverTooltipTarget& target) {
                if (shutting_down_) {
                    return;
                }
                if (target.IsValid() &&
                    ((thumbnail_peek_flyout_.IsFlyoutOpen() &&
                      !thumbnail_peek_flyout_.IsGraceDismissArmed()) ||
                     tray_overflow_flyout_.IsFlyoutOpen() ||
                     tray_overflow_flyout_.IsTrayPopupMenuActive() ||
                     context_menus_.IsMenuOpen())) {
                    tooltip_popup_.DismissImmediately();
                    return;
                }
                tooltip_popup_.UpdateHoverTarget(target);
            });

        window->SetBlankAreaContextMenuCallback(
            [this](HMONITOR target_mon, PointI screen_pt) {
                EndTrayPopupYieldSession();
                if (ctx_.eventBus) {
                    ctx_.eventBus->Publish(
                        events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                }
                tooltip_popup_.DismissImmediately();
                thumbnail_peek_flyout_.DismissImmediately();
                tray_overflow_flyout_.HideFlyout();
                const events::TaskbarVisibilityMode cur_mode =
                    GetCurrentTaskbarConfig().GetVisibilityModeEnum();
                context_menus_.ShowBlankAreaMenu(screen_pt, target_mon, cur_mode);
            });

        window->SetTrayPopupActiveQueryCallback(
            [this]() -> bool {
                return !shutting_down_ && tray_popup_session_.IsTrayMenuOrPopupActive();
            });

        window->SetTrayYieldTickCallback([this]() {
            OnTrayYieldWatchdogTick();
        });

        window->SetNonTrayInteractionCallback([this]() {
            if (tray_popup_session_.IsActive()) {
                EndTrayPopupYieldSession();
            }
        });

        if (auto* app_strip = window->GetAppButtonsStrip()) {
            app_strip->SetThumbnailPeekCallback(
                [this, mon](
                    const taskbar::TaskbarAppGroup& group,
                    const RectI& button_rect,
                    bool force_stick_open) {
                    if (context_menus_.IsMenuOpen() ||
                        tray_overflow_flyout_.IsFlyoutOpen() ||
                        tray_overflow_flyout_.IsTrayPopupMenuActive()) {
                        return;
                    }
                    if (!force_stick_open && !group.ShouldShowHoverPreview()) {
                        return;
                    }
                    thumbnail_peek_flyout_.ShowForGroup(
                        group, button_rect, mon, force_stick_open);
                    const bool peek_open = thumbnail_peek_flyout_.IsFlyoutOpen();
                    const std::string_view active_key =
                        peek_open ? thumbnail_peek_flyout_.GetCurrentGroupKey()
                                  : std::string_view{};
                    for (auto& [tb_mon, tb_window] : taskbar_windows_) {
                        (void)tb_mon;
                        if (tb_window && tb_window->GetAppButtonsStrip()) {
                            tb_window->GetAppButtonsStrip()->SetPeekFlyoutOpenState(
                                peek_open, active_key);
                        }
                    }
                });

            app_strip->SetDismissThumbnailPeekCallback([this]() {
                if (context_menus_.IsMenuOpen() ||
                    ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0)) {
                    thumbnail_peek_flyout_.DismissImmediately();
                } else {
                    thumbnail_peek_flyout_.RequestGraceDismiss();
                }
            });

            app_strip->SetAppContextMenuCallback(
                [this, mon](
                    const taskbar::TaskbarAppGroup& group,
                    const RectI& button_rect,
                    PointI screen_pt) {
                    EndTrayPopupYieldSession();
                    if (ctx_.eventBus) {
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                    }
                    tooltip_popup_.DismissImmediately();
                    thumbnail_peek_flyout_.DismissImmediately();
                    tray_overflow_flyout_.HideFlyout();
                    context_menus_.ShowAppGroupMenu(group, button_rect, screen_pt, mon);
                });

            app_strip->SetStartContextMenuCallback(
                [this, mon](const RectI& start_rect, PointI screen_pt) {
                    EndTrayPopupYieldSession();
                    if (ctx_.eventBus) {
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::WinXMenu});
                    }
                    tooltip_popup_.DismissImmediately();
                    thumbnail_peek_flyout_.DismissImmediately();
                    tray_overflow_flyout_.HideFlyout();
                    context_menus_.ShowStartWinXMenu(start_rect, screen_pt, mon, true);
                });
        }

        if (auto* status_strip = window->GetStatusAreaStrip()) {
            status_strip->SetToggleTrayOverflowCallback(
                [this, mon](const RectI& chevron_rect) {
                    EndTrayPopupYieldSession();
                    if (ctx_.eventBus) {
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::TrayOverflow});
                    }
                    tooltip_popup_.DismissImmediately();
                    thumbnail_peek_flyout_.DismissImmediately();
                    context_menus_.DismissMenu();
                    tray_parser_.SetDefaultChevronScreenRect(chevron_rect);
                    tray_overflow_flyout_.Toggle(chevron_rect, mon);
                });

            status_strip->SetStatusContextMenuCallback(
                [this, mon](
                    taskbar::StatusAreaStripView::StatusContextTarget target,
                    const RectI& anchor_rect,
                    PointI screen_pt) {
                    EndTrayPopupYieldSession();
                    if (ctx_.eventBus) {
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                    }
                    tooltip_popup_.DismissImmediately();
                    thumbnail_peek_flyout_.DismissImmediately();
                    tray_overflow_flyout_.HideFlyout();

                    using MenuTarget = taskbar::TaskbarContextMenus::StatusAreaMenuTarget;
                    MenuTarget mapped = MenuTarget::Clock;
                    switch (target) {
                        case taskbar::StatusAreaStripView::StatusContextTarget::Network:
                            mapped = MenuTarget::Network;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::Volume:
                            mapped = MenuTarget::Volume;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::Battery:
                            mapped = MenuTarget::Battery;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::Dnd:
                            mapped = MenuTarget::Dnd;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::Ime:
                            mapped = MenuTarget::Ime;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::PrivacyLocation:
                            mapped = MenuTarget::PrivacyLocation;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::PrivacyMicrophone:
                            mapped = MenuTarget::PrivacyMicrophone;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::PrivacyCamera:
                            mapped = MenuTarget::PrivacyCamera;
                            break;
                        case taskbar::StatusAreaStripView::StatusContextTarget::Clock:
                        default:
                            mapped = MenuTarget::Clock;
                            break;
                    }
                    context_menus_.ShowStatusAreaMenu(mapped, anchor_rect, screen_pt, mon);
                });

            status_strip->SetImeProbeRequestedCallback(
                [this](
                    bool immediate,
                    std::optional<taskbar::StatusAreaStripView::ImeStateSnapshot> optimistic_snapshot) {
                    if (shutting_down_ || !primary_taskbar_) {
                        return;
                    }
                    if (optimistic_snapshot.has_value()) {
                        primary_taskbar_->ApplyImeSnapshot(
                            *optimistic_snapshot,
                            /*allow_repaint=*/true);
                        BroadcastImeSnapshotToSecondaryTaskbars(*optimistic_snapshot);
                    }
                    if (immediate) {
                        if (auto* primary_strip = primary_taskbar_->GetStatusAreaStrip()) {
                            (void)primary_strip->RefreshImeState();
                        }
                    } else {
                        primary_taskbar_->ScheduleDebouncedImeProbes();
                    }
                });

            if (window->IsPrimaryMonitor()) {
                window->SetActiveSecondaryQueryCallback([this]() -> bool {
                    if (shutting_down_) {
                        return false;
                    }
                    for (const auto& [mon, tb] : taskbar_windows_) {
                        (void)mon;
                        if (tb && tb->IsValid() && !tb->IsPrimaryMonitor() &&
                            !tb->IsFullscreenRetreated()) {
                            return true;
                        }
                    }
                    return false;
                });
                status_strip->SetImeStateChangedCallback(
                    [this](const taskbar::StatusAreaStripView::ImeStateSnapshot& snap) {
                        BroadcastImeSnapshotToSecondaryTaskbars(snap);
                    });
                status_strip->SetBatteryStateChangedCallback(
                    [this](const os::BatteryStatusSnapshot& bat) {
                        BroadcastBatterySnapshotToSecondaryTaskbars(bat);
                    });
                status_strip->SetPinnedTrayStateStore(&pinned_tray_store_);
                status_strip->SetPinnedTrayInvokeCallback(
                    [this](
                        const os::TrayIconEntry& entry,
                        ui::MouseButton button,
                        bool is_double_click,
                        PointI screen_pt) {
                        InvokeTrayIconWithZOrderYield(
                            entry,
                            button,
                            is_double_click,
                            screen_pt,
                            taskbar::TrayInvocationOrigin::InlineTaskbar);
                    });
                status_strip->SetTrayPopupActiveQueryCallback(
                    [this]() -> bool {
                        return !shutting_down_ && tray_popup_session_.IsTrayMenuOrPopupActive();
                    });
                status_strip->SetTrayPopupBeforeClickCallback(
                    [this](uint64_t click_tick_ms) {
                        if (shutting_down_ || !tray_popup_session_.IsActive()) {
                            return;
                        }
                        const bool menu_was_active =
                            tray_popup_session_.IsYielding() &&
                            tray_popup_session_.IsTrayMenuOrPopupActive();
                        const HWND active_popup = menu_was_active
                            ? tray_popup_session_.GetActiveForegroundPopupHwnd()
                            : nullptr;
                        tray_popup_session_.MarkSupersededByNewTrayClick(click_tick_ms);
                        if (menu_was_active) {
                            os::TrayProtocolParser::DismissActiveTrayMenuIfAny(active_popup);
                        }
                    });
                status_strip->SetPinnedTrayDragCallbacks(
                    [this, window](const os::TrayIconEntry& entry, PointI screen_pt) {
                        if (shutting_down_) {
                            return;
                        }
                        tooltip_popup_.DismissImmediately();
                        window->SetTrayDragActive(true);
                        const bool dark = ctx_.themeManager
                                              ? ctx_.themeManager->GetResolvedTheme().is_dark_mode
                                              : true;
                        tray_drag_ghost_.ShowOrMove(
                            entry.icon_bitmap, screen_pt, window->GetDpi(), dark);
                        if (tray_overflow_flyout_.IsFlyoutOpen()) {
                            tray_overflow_flyout_.SetExternalUnpinDropHighlight(
                                tray_overflow_flyout_.ContainsScreenPoint(screen_pt));
                        }
                    },
                    [this, window, status_strip](
                        const os::TrayIconEntry& /*entry*/,
                        PointI /*screen_pt*/,
                        bool /*unpin_requested*/) {
                        tray_drag_ghost_.Hide();
                        tray_overflow_flyout_.SetExternalUnpinDropHighlight(false);
                        window->SetTrayDragActive(false);
                        SyncPinnedTrayIconsToPrimaryTaskbar();
                        tray_overflow_flyout_.RefreshPinnedFilterAndLayout(
                            status_strip->GetChevronScreenRect());
                    });

                tray_parser_.SetDefaultChevronScreenRect(status_strip->GetChevronScreenRect());
                window->SetGeometryChangedCallback([this, window]() {
                    if (!shutting_down_ && window == primary_taskbar_) {
                        if (tray_parser_.GetTrayNotifyHwnd() != nullptr) {
                            tray_parser_.UpdateAnchorBounds(
                                window->GetNotificationAreaClientRectPx());
                        }
                        if (window->GetStatusAreaStrip()) {
                            const RectI chevron_rc =
                                window->GetStatusAreaStrip()->GetChevronScreenRect();
                            tray_parser_.SetDefaultChevronScreenRect(chevron_rc);
                            if (tray_overflow_flyout_.IsFlyoutOpen()) {
                                tray_overflow_flyout_.RefreshPinnedFilterAndLayout(chevron_rc);
                            }
                        }
                    }
                });
            } else {
                status_strip->SetImeStateChangedCallback(nullptr);
                status_strip->SetBatteryStateChangedCallback(nullptr);
                status_strip->SetPinnedTrayStateStore(nullptr);
                status_strip->SetPinnedTrayInvokeCallback(nullptr);
                status_strip->SetTrayPopupActiveQueryCallback(nullptr);
                status_strip->SetTrayPopupBeforeClickCallback(nullptr);
                status_strip->SetPinnedTrayDragCallbacks(nullptr, nullptr);
                window->SetGeometryChangedCallback(nullptr);
            }
        }
    }

    [[nodiscard]] taskbar::StatusAreaStripView::SystemStatusSnapshots QuerySystemStatusSnapshotsOnce(
        bool refresh_primary_ime) {
        taskbar::StatusAreaStripView::SystemStatusSnapshots snaps{};
        if (ctx_.radioService) {
            snaps.net = ctx_.radioService->GetSnapshot();
        }
        if (ctx_.audioService) {
            snaps.audio = ctx_.audioService->GetSnapshot();
        } else {
            snaps.audio.has_available_endpoint = true;
            snaps.audio.volume_percent = 50;
            snaps.audio.is_muted = false;
        }
        snaps.battery = os::PowerAndSession::QueryBatteryStatus();
        if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
            if (refresh_primary_ime) {
                (void)primary_taskbar_->GetStatusAreaStrip()->RefreshImeState();
            }
            snaps.ime = primary_taskbar_->GetStatusAreaStrip()->GetImeSnapshot();
        }
        return snaps;
    }

    void BroadcastSystemStatusSnapshotsToAllTaskbars(
        bool refresh_primary_ime,
        bool include_ime = false,
        bool allow_repaint = true) {
        if (shutting_down_) {
            return;
        }
        const auto snaps = QuerySystemStatusSnapshotsOnce(refresh_primary_ime);
        for (auto& [mon, window] : taskbar_windows_) {
            if (window && window->IsValid()) {
                window->ApplySystemStatusSnapshots(snaps, include_ime, allow_repaint);
            }
        }
    }

    void BroadcastAudioSnapshotToAllTaskbars() {
        if (shutting_down_) {
            return;
        }
        os::AudioEndpointSnapshot audio{};
        if (ctx_.audioService) {
            audio = ctx_.audioService->GetSnapshot();
        } else {
            audio.has_available_endpoint = true;
            audio.volume_percent = 50;
            audio.is_muted = false;
        }
        for (auto& [mon, window] : taskbar_windows_) {
            if (window && window->IsValid()) {
                window->ApplyAudioSnapshot(audio);
            }
        }
    }

    void BroadcastImeSnapshotToSecondaryTaskbars(
        const taskbar::StatusAreaStripView::ImeStateSnapshot& snap) {
        if (shutting_down_) {
            return;
        }
        for (auto& [mon, window] : taskbar_windows_) {
            if (window && window->IsValid() && window.get() != primary_taskbar_) {
                window->ApplyImeSnapshot(snap);
            }
        }
    }

    void BroadcastBatterySnapshotToSecondaryTaskbars(
        const os::BatteryStatusSnapshot& bat) {
        if (shutting_down_) {
            return;
        }
        for (auto& [mon, window] : taskbar_windows_) {
            if (window && window->IsValid() && window.get() != primary_taskbar_) {
                window->ApplyBatterySnapshot(bat);
            }
        }
    }

    void SyncInitialSystemStatusToAllTaskbars() {
        if (shutting_down_) {
            return;
        }
        BroadcastSystemStatusSnapshotsToAllTaskbars(
            /*refresh_primary_ime=*/true,
            /*include_ime=*/true,
            /*allow_repaint=*/true);
        if (ctx_.privacyService != nullptr) {
            const auto privacy_snap = ctx_.privacyService->GetUsageSnapshot();
            for (auto& [mon, window] : taskbar_windows_) {
                if (window && window->IsValid()) {
                    window->OnPrivacyUsageChanged(privacy_snap, /*allow_repaint=*/true);
                }
            }
        }
    }

    void SyncPinnedTrayIconsToPrimaryTaskbar() {
        if (shutting_down_ || !primary_taskbar_ || !primary_taskbar_->GetStatusAreaStrip()) {
            return;
        }
        tray_parser_.ReapZombieIcons();
        primary_taskbar_->GetStatusAreaStrip()->UpdatePinnedTrayEntries(
            pinned_tray_store_.ResolveOrderedPinnedEntries(tray_parser_.GetEntries()));
    }

    void SubscribeEvents() {
        if (!ctx_.eventBus) {
            return;
        }

        flyout_vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.isVisible && ev.source != events::FlyoutKind::TrayOverflow &&
                    !tray_overflow_flyout_.IsDraggingIcon()) {
                    tray_overflow_flyout_.HideFlyout();
                }
                if (ev.isVisible && ev.source != events::FlyoutKind::AltTabSwitcher &&
                    alt_tab_switcher_.IsSessionActive()) {
                    alt_tab_switcher_.DismissImmediately();
                }
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->OnFlyoutVisibilityChanged(ev);
                    }
                }
                BroadcastSystemStatusSnapshotsToAllTaskbars(/*refresh_primary_ime=*/true);
            });

        mini_osd_sub_ = ctx_.eventBus->SubscribeScoped<events::ShowMiniOsdEvent>(
            [this](const events::ShowMiniOsdEvent& ev) {
                if (ev.kind == events::MiniOsdKind::Volume ||
                    ev.kind == events::MiniOsdKind::Muted) {
                    BroadcastAudioSnapshotToAllTaskbars();
                }
            });

        system_status_sub_ = ctx_.eventBus->SubscribeScoped<events::SystemStatusChangedEvent>(
            [this](const events::SystemStatusChangedEvent&) {
                BroadcastSystemStatusSnapshotsToAllTaskbars(/*refresh_primary_ime=*/false);
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->SyncFrameTimerForPowerState();
                    }
                }
            });

        notif_state_sub_ = ctx_.eventBus->SubscribeScoped<events::NotificationCenterStateChangedEvent>(
            [this](const events::NotificationCenterStateChangedEvent& ev) {
                notif_dnd_active_ = ev.doNotDisturb;
                notif_unread_count_ = ev.unreadCount;
                notif_total_count_ = ev.totalCount;
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->OnNotificationCenterStateChanged(
                            notif_dnd_active_,
                            notif_unread_count_,
                            notif_total_count_);
                    }
                }
            });

        privacy_usage_sub_ = ctx_.eventBus->SubscribeScoped<events::PrivacyUsageChangedEvent>(
            [this](const events::PrivacyUsageChangedEvent&) {
                if (!ctx_.privacyService) {
                    return;
                }
                const auto snap = ctx_.privacyService->GetUsageSnapshot();
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window && window->IsValid()) {
                        window->OnPrivacyUsageChanged(snap);
                    }
                }
            });

        tablet_posture_sub_ = ctx_.eventBus->SubscribeScoped<events::TabletPostureChangedEvent>(
            [this](const events::TabletPostureChangedEvent& ev) {
                last_tablet_posture_ = ev.isTabletPosture;
                SyncTouchKeyboardButtonVisibility();
            });

        occlusion_sub_ = ctx_.eventBus->SubscribeScoped<events::MonitorOcclusionChangedEvent>(
            [this](const events::MonitorOcclusionChangedEvent& ev) {
                auto it = taskbar_windows_.find(ev.monitor);
                if (it != taskbar_windows_.end() && it->second) {
                    it->second->OnMonitorOcclusionChanged(ev.state);
                }
            });

        slot_action_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestTaskbarSlotActionEvent>(
            [this](const events::RequestTaskbarSlotActionEvent& ev) {
                taskbar::TaskbarWindow* target = FindActiveOrPrimaryTaskbar();
                if (target && target->GetAppButtonsStrip()) {
                    target->GetAppButtonsStrip()->ExecuteSlotAction(ev.slotIndex, ev.mod);
                }
            });

        workspace_action_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestWorkspaceActionEvent>(
            [this](const events::RequestWorkspaceActionEvent& ev) {
                if (shutting_down_) {
                    return;
                }
                switch (ev.action) {
                    case events::WorkspaceActionKind::ToggleOverview:
                        workspace_overview_.Toggle(ev.anchorMonitor, ev.fromKeyboard);
                        break;
                    case events::WorkspaceActionKind::SwitchPrev:
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                        (void)workspace_manager_.SwitchRelative(-1, true);
                        break;
                    case events::WorkspaceActionKind::SwitchNext:
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                        (void)workspace_manager_.SwitchRelative(+1, true);
                        break;
                    case events::WorkspaceActionKind::Create:
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                        (void)workspace_manager_.CreateWorkspace(true, true);
                        break;
                    case events::WorkspaceActionKind::CloseCurrent:
                        ctx_.eventBus->Publish(
                            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
                        (void)workspace_manager_.CloseWorkspace(
                            workspace_manager_.GetActiveWorkspaceId(), true);
                        break;
                }
            });

        theme_changed_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [this](const events::ThemeAndMaterialChangedEvent& ev) {
                if (!ev.materialChanged && !ev.uiPaletteChanged) {
                    return;
                }
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->ApplyThemeAndMaterial();
                    }
                }
                tray_overflow_flyout_.ApplyThemeAndMaterial();
                thumbnail_peek_flyout_.ApplyThemeAndMaterial();
                alt_tab_switcher_.ApplyThemeAndMaterial();
                workspace_overview_.ApplyThemeAndMaterial();
                context_menus_.ApplyThemeAndMaterial();
                tooltip_popup_.ApplyThemeAndMaterial();
                usb_eject_controller_.OnThemeChanged();
            });

        device_recovered_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent&) {
                for (auto& [mon, window] : taskbar_windows_) {
                    if (window) {
                        window->OnDeviceLostRecovered();
                    }
                }
                tray_overflow_flyout_.OnDeviceLostRecovered();
                thumbnail_peek_flyout_.OnDeviceLostRecovered();
                alt_tab_switcher_.OnDeviceLostRecovered();
                workspace_overview_.OnDeviceLostRecovered();
                context_menus_.OnDeviceLostRecovered();
                tooltip_popup_.OnDeviceLostRecovered();
            });
    }

    void SyncTaskbarWindowsWithTopology() {
        const core::TaskbarConfig tb_cfg = GetCurrentTaskbarConfig();
        std::vector<os::MonitorInfo> monitors;

        if (ctx_.workAreaMgr && !ctx_.workAreaMgr->GetMonitors().empty()) {
            monitors = ctx_.workAreaMgr->GetMonitors();
        } else {
            // Fallback single primary monitor descriptor if WorkAreaManager was not pre-populated
            os::MonitorInfo fallback{};
            fallback.handle = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            fallback.is_primary = true;
            fallback.dpi = os::Win32Window::GetDpiForMonitorSafe(fallback.handle);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(fallback.handle, &mi)) {
                fallback.monitor_rect = os::Win32Window::FromWin32Rect(mi.rcMonitor);
                fallback.work_area_rect = os::Win32Window::FromWin32Rect(mi.rcWork);
            } else {
                fallback.monitor_rect = RectI{0, 0, 1920, 1080};
                fallback.work_area_rect = RectI{0, 0, 1920, 1032};
            }
            const int32_t full_px = DipToPhysical(
                static_cast<float>((std::max)(36, tb_cfg.height_dip)), fallback.dpi);
            fallback.taskbar_full_rect = RectI{
                fallback.monitor_rect.left,
                fallback.monitor_rect.bottom - full_px,
                fallback.monitor_rect.right,
                fallback.monitor_rect.bottom,
            };
            monitors.push_back(fallback);
        }

        std::unordered_map<HMONITOR, bool> desired_monitors;
        desired_monitors.reserve(monitors.size());
        for (const auto& mon : monitors) {
            if (mon.is_primary || tb_cfg.show_on_secondary_monitors) {
                desired_monitors.emplace(mon.handle, mon.is_primary);
            }
        }

        // Remove taskbar windows for disconnected monitors, disabled secondary monitors, or
        // monitors whose primary/secondary role flipped (so Shell_TrayWnd class, UIPI filters,
        // and primary_msg_handler_ are cleanly recreated on the new primary monitor before
        // creating the replacement windows).
        for (auto it = taskbar_windows_.begin(); it != taskbar_windows_.end();) {
            const auto desired_it = desired_monitors.find(it->first);
            const bool role_changed =
                desired_it != desired_monitors.end() &&
                it->second != nullptr &&
                it->second->IsPrimaryMonitor() != desired_it->second;
            if (desired_it == desired_monitors.end() || role_changed) {
                if (it->second.get() == primary_taskbar_) {
                    primary_taskbar_ = nullptr;
                }
                if (it->second) {
                    it->second->Shutdown();
                }
                it = taskbar_windows_.erase(it);
            } else {
                ++it;
            }
        }

        // Create or update taskbar windows for active monitors
        for (const auto& mon : monitors) {
            if (desired_monitors.find(mon.handle) == desired_monitors.end()) {
                continue;
            }

            auto it = taskbar_windows_.find(mon.handle);
            if (it != taskbar_windows_.end() && it->second && it->second->IsValid()) {
                it->second->UpdateMonitorGeometry(mon);
                ConfigureTaskbarWindowCallbacks(it->second.get());
                if (mon.is_primary) {
                    primary_taskbar_ = it->second.get();
                }
                continue;
            }

            auto window = std::make_unique<taskbar::TaskbarWindow>();
            taskbar::TaskbarWindow::ExternalMessageHandler msg_handler = nullptr;
            if (mon.is_primary) {
                msg_handler = [this](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
                    return HandlePrimaryTaskbarMessage(hwnd, msg, wp, lp);
                };
            }

            if (window->Initialize(ctx_, &window_tracker_, mon, tb_cfg, std::move(msg_handler))) {
                ConfigureTaskbarWindowCallbacks(window.get());
                window->SetShowUnreadNotificationDot(notif_show_unread_dot_, /*allow_repaint=*/false);
                window->OnNotificationCenterStateChanged(
                    notif_dnd_active_,
                    notif_unread_count_,
                    notif_total_count_);
                const auto current_occ = window_tracker_.GetMonitorOcclusionState(mon.handle);
                if (current_occ != events::OcclusionState::Normal) {
                    window->OnMonitorOcclusionChanged(current_occ);
                }
                if (mon.is_primary) {
                    primary_taskbar_ = window.get();
                }
                taskbar_windows_[mon.handle] = std::move(window);
            }
        }

        if (primary_taskbar_ && tray_parser_.GetTrayNotifyHwnd() != nullptr) {
            tray_parser_.UpdateAnchorBounds(primary_taskbar_->GetNotificationAreaClientRectPx());
        }
        SyncPinnedTrayIconsToPrimaryTaskbar();
        SyncInitialSystemStatusToAllTaskbars();
    }

    void SyncTouchKeyboardButtonVisibility() noexcept {
        if (!primary_taskbar_ || !primary_taskbar_->GetStatusAreaStrip()) {
            return;
        }
        const std::string mode = GetCurrentTaskbarConfig().touch_keyboard_icon;
        const bool show = (mode == "always") || (mode != "never" && last_tablet_posture_);
        primary_taskbar_->GetStatusAreaStrip()->SetShowTouchKeyboardButton(show);
    }

    void BindPrimaryTaskbarProtocols(bool broadcast_if_rebound) {
        if (!primary_taskbar_ || !primary_taskbar_->IsValid()) {
            return;
        }
        SyncTouchKeyboardButtonVisibility();

        const HWND primary_hwnd = primary_taskbar_->GetHwnd();
        const bool primary_changed = (bound_primary_hwnd_ != primary_hwnd);

        if (primary_changed && bound_primary_hwnd_ != nullptr) {
            if (::IsWindow(bound_primary_hwnd_)) {
                if (coalesced_groups_timer_armed_) {
                    ::KillTimer(bound_primary_hwnd_, kTimerIdCoalescedGroupsRefresh);
                }
                os::TaskbarListProtocol::UnbindTaskbandProperty(bound_primary_hwnd_);
            }
            coalesced_groups_timer_armed_ = false;
            if (ctx_.shellHooks && owns_shell_hooks_binding_) {
                ctx_.shellHooks->Shutdown(/*clear_observers=*/false);
                owns_shell_hooks_binding_ = false;
            }
        }

        // 1. Bind "TaskbandHWND" window property on Shell_TrayWnd
        if (primary_changed) {
            (void)os::TaskbarListProtocol::BindTaskbandProperty(primary_hwnd, primary_hwnd);
            bound_primary_hwnd_ = primary_hwnd;
            usb_eject_controller_.SetPrimaryTaskbarHwnd(primary_hwnd);
        }

        // 2. Initialize TrayNotifyWnd child anchor inside Shell_TrayWnd
        if (primary_changed || tray_parser_.GetTrayNotifyHwnd() == nullptr ||
            !::IsWindow(tray_parser_.GetTrayNotifyHwnd())) {
            tray_parser_.InitializeAnchorChildWindow(
                primary_hwnd,
                primary_taskbar_->GetNotificationAreaClientRectPx(),
                /*preserve_entries=*/true);
            SyncPinnedTrayIconsToPrimaryTaskbar();
        }

        // 3. Initialize ShellHooks (SetTaskmanWindow + RegisterShellHookWindow + WinEventHook)
        if (ctx_.shellHooks && !ctx_.shellHooks->IsRunning()) {
            ctx_.shellHooks->SetGetMinRectCallback(
                [this](HWND target_hwnd, RECT& out_screen_rect) noexcept -> bool {
                    if (shutting_down_ || target_hwnd == nullptr) {
                        return false;
                    }
                    auto try_find_on_taskbar =
                        [&](taskbar::TaskbarWindow* tb_wnd) noexcept -> bool {
                        if (!tb_wnd || !tb_wnd->IsValid()) {
                            return false;
                        }
                        auto* strip = tb_wnd->GetAppButtonsStrip();
                        if (!strip) {
                            return false;
                        }
                        const auto& groups = strip->GetGroups();
                        for (size_t i = 0; i < groups.size(); ++i) {
                            for (const auto& win_entry : groups[i].instances) {
                                if (win_entry.hwnd == target_hwnd) {
                                    const RectI btn_rc = strip->GetAppButtonScreenRect(i);
                                    if (!btn_rc.IsEmpty()) {
                                        out_screen_rect = os::Win32Window::ToWin32Rect(btn_rc);
                                        return true;
                                    }
                                }
                            }
                        }
                        return false;
                    };

                    const HMONITOR win_mon =
                        ::MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTONEAREST);
                    if (auto it = taskbar_windows_.find(win_mon);
                        it != taskbar_windows_.end() && try_find_on_taskbar(it->second.get())) {
                        return true;
                    }
                    for (const auto& [mon, tb_wnd] : taskbar_windows_) {
                        if (try_find_on_taskbar(tb_wnd.get())) {
                            return true;
                        }
                    }
                    taskbar::TaskbarWindow* fallback_tb = primary_taskbar_;
                    if (auto it = taskbar_windows_.find(win_mon);
                        it != taskbar_windows_.end() && it->second && it->second->IsValid()) {
                        fallback_tb = it->second.get();
                    }
                    if (fallback_tb && fallback_tb->IsValid()) {
                        RECT tb_rc{};
                        if (::GetWindowRect(fallback_tb->GetHwnd(), &tb_rc)) {
                            const LONG cx = (tb_rc.left + tb_rc.right) / 2;
                            const LONG cy = (tb_rc.top + tb_rc.bottom) / 2;
                            out_screen_rect = RECT{cx - 20, cy - 20, cx + 20, cy + 20};
                            return true;
                        }
                    }
                    return false;
                });

            owns_shell_hooks_binding_ = ctx_.shellHooks->Initialize(
                primary_hwnd,
                [this](const os::ShellWindowEvent& ev) {
                    if (shutting_down_) {
                        return;
                    }
                    if (ev.type == os::ShellWindowEventType::AppCommand) {
                        switch (ev.app_command) {
                            case APPCOMMAND_VOLUME_UP:
                                if (ctx_.audioService) {
                                    (void)ctx_.audioService->StepVolume(+2, /*suppressOsd=*/false);
                                }
                                break;
                            case APPCOMMAND_VOLUME_DOWN:
                                if (ctx_.audioService) {
                                    (void)ctx_.audioService->StepVolume(-2, /*suppressOsd=*/false);
                                }
                                break;
                            case APPCOMMAND_VOLUME_MUTE:
                                if (ctx_.audioService) {
                                    (void)ctx_.audioService->ToggleMute(/*suppressOsd=*/false);
                                }
                                break;
                            default:
                                break;
                        }
                        return;
                    }
                    const HWND prev_active =
                        (ev.type == os::ShellWindowEventType::WindowActivated)
                            ? window_tracker_.GetActiveWindow()
                            : nullptr;
                    window_tracker_.HandleShellWindowEvent(ev);
                    // Transition-only snapshot policy for in-process SwapChainSurface windows:
                    // avoid synchronous UI-thread GPU readback on focus/move/restore events
                    // (live DWM thumbnails serve visible windows; deterministic hooks capture
                    // right before minimize, workspace leave, and single-window workspace moves).
                    const bool is_in_process_surface =
                        (ev.hwnd != nullptr && core::SwapChainSurface::FindByHwnd(ev.hwnd) != nullptr);
                    if ((ev.type == os::ShellWindowEventType::WindowMinimizeStart ||
                         (!is_in_process_surface &&
                          (ev.type == os::ShellWindowEventType::WindowActivated ||
                           ev.type == os::ShellWindowEventType::WindowMoveSizeEnd ||
                           ev.type == os::ShellWindowEventType::WindowMinimizeEnd))) &&
                        window_tracker_.FindWindow(ev.hwnd) != nullptr) {
                        thumbnail_peek_flyout_.CapturePreMinimizeSnapshot(
                            ev.hwnd,
                            /*force_refresh=*/ev.type == os::ShellWindowEventType::WindowMinimizeStart);
                    } else if (ev.type == os::ShellWindowEventType::WindowDestroyed) {
                        if (!::IsWindow(ev.hwnd) ||
                            !workspace_manager_.IsWindowProtectedFromEviction(ev.hwnd)) {
                            thumbnail_peek_flyout_.RemoveCachedSnapshot(ev.hwnd);
                        }
                    }
                    // Also refresh the previously active external window when focus leaves it so
                    // apps whose first-activation capture was rejected as a blank pre-paint frame
                    // (e.g. Chrome/Electron) get a real rendered Tier-2 snapshot once used.
                    if (prev_active != nullptr && prev_active != ev.hwnd &&
                        ::IsWindow(prev_active) && ::IsWindowVisible(prev_active) &&
                        !::IsIconic(prev_active) &&
                        core::SwapChainSurface::FindByHwnd(prev_active) == nullptr &&
                        window_tracker_.FindWindow(prev_active) != nullptr &&
                        thumbnail_peek_flyout_.IsSnapshotMissingOrStale(prev_active, 5000ULL)) {
                        thumbnail_peek_flyout_.CapturePreMinimizeSnapshot(
                            prev_active, /*force_refresh=*/false);
                    }
                    tray_overflow_flyout_.OnShellWindowEvent(ev);
                    OnShellWindowEventForTraySession(ev);
                    if (ev.type == os::ShellWindowEventType::WindowActivated &&
                        primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                        (void)primary_taskbar_->GetStatusAreaStrip()->RefreshImeState();
                        primary_taskbar_->ScheduleDebouncedImeProbes();
                    }
                });
        }

        if (primary_changed && broadcast_if_rebound) {
            os::ShellHooks::BroadcastTaskbarCreated();
        }
    }

    std::optional<LRESULT> HandlePrimaryTaskbarMessage(
        HWND hwnd,
        UINT msg,
        WPARAM wparam,
        LPARAM lparam) {
        if (msg == WM_COPYDATA && lparam != 0) {
            const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lparam);
            if (cds != nullptr) {
                // dwData == 0: SHAppBarMessage server
                if (cds->dwData == 0 && ctx_.workAreaMgr) {
                    if (auto res = ctx_.workAreaMgr->HandleAppBarCopyData(hwnd, wparam, cds);
                        res.has_value()) {
                        BroadcastWorkAreasToEventBus();
                        return res;
                    }
                }
                // dwData == 1 (Shell_NotifyIcon) or dwData == 3 (Shell_NotifyIconGetRect)
                if (cds->dwData == 1 || cds->dwData == 3) {
                    if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                        tray_parser_.SetDefaultChevronScreenRect(
                            primary_taskbar_->GetStatusAreaStrip()->GetChevronScreenRect());
                    }
                    return tray_parser_.HandleCopyData(hwnd, wparam, cds);
                }
                // dwData == 2: ITaskbarList3/4 progress & overlay protocol
                if (cds->dwData == 2) {
                    return taskbar_list_protocol_.HandleCopyData(hwnd, wparam, cds);
                }
            }
        }

        if (msg == WM_TIMER && wparam == kTimerIdCoalescedGroupsRefresh) {
            ::KillTimer(hwnd, kTimerIdCoalescedGroupsRefresh);
            coalesced_groups_timer_armed_ = false;
            if (!shutting_down_) {
                window_tracker_.FlushDeferredGroupsRefresh();
            }
            return 0;
        }

        // Handle Win10/11 ExplorerFrame.dll TaskbandHWND messages (0x0440..0x0457)
        if (auto tb_res = taskbar_list_protocol_.HandleTaskbandMessage(hwnd, msg, wparam, lparam);
            tb_res.has_value()) {
            return tb_res;
        }

        // Broadcast WM_DISPLAYCHANGE / WM_SETTINGCHANGE is already handled safely on
        // ShellHostApp's host_control_window_. Defer targeted SPI_SETWORKAREA messages sent
        // directly to Shell_TrayWnd off this WndProc stack frame so SyncTaskbarWindowsWithTopology
        // can never destroy the active TaskbarWindow synchronously inside its own HandleMessage.
        if (msg == WM_SETTINGCHANGE && wparam == SPI_SETWORKAREA) {
            if (ctx_.eventBus && ctx_.workAreaMgr) {
                auto* work_area_mgr = ctx_.workAreaMgr;
                const auto bridge = launch_cb_bridge_;
                ctx_.eventBus->PostCallbackToMainThread(
                    [work_area_mgr, bridge, msg, wparam, lparam]() {
                        if (bridge) {
                            std::scoped_lock lock(bridge->mutex);
                            if (!bridge->alive) {
                                return;
                            }
                        }
                        work_area_mgr->OnDisplayOrSettingChange(msg, wparam, lparam);
                    });
            }
        }

        static const UINT s_taskbar_created_msg = ::RegisterWindowMessageW(L"TaskbarCreated");
        if (s_taskbar_created_msg != 0 && msg == s_taskbar_created_msg) {
            window_tracker_.ResetVirtualDesktopManagerState();
        }

        if (ctx_.shellHooks) {
            const UINT shell_hook_msg = ctx_.shellHooks->GetShellHookMessageId();
            if (shell_hook_msg != 0 && msg == shell_hook_msg &&
                (static_cast<UINT>(wparam) & 0x7FFFu) == HSHELL_LANGUAGE) {
                if (primary_taskbar_ && primary_taskbar_->GetStatusAreaStrip()) {
                    (void)primary_taskbar_->GetStatusAreaStrip()->RefreshImeState();
                    primary_taskbar_->ScheduleDebouncedImeProbes();
                }
            }
            if (ctx_.shellHooks->ProcessWindowMessage(hwnd, msg, wparam, lparam)) {
                if (shell_hook_msg != 0 && msg == shell_hook_msg) {
                    const UINT raw_code = static_cast<UINT>(wparam & 0x7FFFu);
                    if (raw_code == 0x0005 /* HSHELL_GETMINRECT */ ||
                        raw_code == HSHELL_APPCOMMAND) {
                        return 1;
                    }
                }
                return 0;
            }
        }

        return std::nullopt;
    }

    void OnMonitorTopologyChanged(const std::vector<os::MonitorInfo>& /*monitors*/) {
        SyncTaskbarWindowsWithTopology();
        BindPrimaryTaskbarProtocols(true);
        window_tracker_.UpdateMonitorAssignmentsAndOcclusion();
        workspace_overview_.OnMonitorTopologyChanged();
    }

    void BroadcastWorkAreasToEventBus() {
        if (!ctx_.eventBus || !ctx_.workAreaMgr) {
            return;
        }

        const events::TaskbarVisibilityMode ev_mode =
            ToEventVisibilityMode(ctx_.workAreaMgr->GetVisibilityMode());
        for (const auto& mon : ctx_.workAreaMgr->GetMonitors()) {
            events::WorkAreaChangedEvent wa_ev{};
            wa_ev.monitor = mon.handle;
            wa_ev.newWorkArea = os::Win32Window::ToWin32Rect(mon.work_area_rect);
            wa_ev.taskbarMode = ev_mode;
            ctx_.eventBus->Publish(wa_ev);
        }
    }

    void InvokeTrayIconWithZOrderYield(
        const os::TrayIconEntry& entry,
        ui::MouseButton button,
        bool is_double_click,
        PointI screen_pt,
        taskbar::TrayInvocationOrigin origin) {
        if (shutting_down_) {
            return;
        }

        DWORD target_pid = 0;
        if (entry.hwnd != nullptr && ::IsWindow(entry.hwnd)) {
            ::GetWindowThreadProcessId(entry.hwnd, &target_pid);
        }
        const bool is_in_process =
            (target_pid != 0 && target_pid == ::GetCurrentProcessId());

        if (is_in_process) {
            if (tray_popup_session_.IsYielding()) {
                EndTrayPopupYieldSession(/*allow_post_menu_watch=*/false);
            }
            tray_popup_session_.SetInProcessMenuOwner(entry.hwnd);
        } else {
            // Snapshot pre-invoke foreground and visible windows BEFORE focus handoff.
            tray_popup_session_.BeginInvocation(entry, button, is_double_click, origin);
            tray_yield_mouse_was_down_ =
                ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
        }

        if (is_double_click) {
            if (target_pid != 0) {
                (void)::AllowSetForegroundWindow(target_pid);
            }
            const UINT msg = (button == ui::MouseButton::Right)
                                 ? WM_RBUTTONDBLCLK
                                 : WM_LBUTTONDBLCLK;
            os::TrayProtocolParser::DispatchMouseCallback(entry, msg, screen_pt);
        } else if (button == ui::MouseButton::Left) {
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_LBUTTONDOWN, screen_pt);
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_LBUTTONUP, screen_pt);
        } else if (button == ui::MouseButton::Right) {
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_RBUTTONDOWN, screen_pt);
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_RBUTTONUP, screen_pt);
        } else if (button == ui::MouseButton::Middle) {
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_MBUTTONDOWN, screen_pt);
            os::TrayProtocolParser::DispatchMouseCallback(entry, WM_MBUTTONUP, screen_pt);
        }

        if (is_in_process) {
            // In-process tray items (e.g. UsbEjectController) use PopupMenuWindow in band=2.
            return;
        }

        // Demote AFTER DispatchMouseCallback (ActivateTrayTargetWindow):
        // - Drops TaskbarWindow out of ZBID_UIACCESS (band=2) to band=1 top of non-topmost,
        //   strictly below all band=1 WS_EX_TOPMOST tray menus and above normal app windows.
        // - Ordering taskbar first, then overflow flyout keeps overflow above taskbar.
        if (primary_taskbar_ && primary_taskbar_->IsValid()) {
            primary_taskbar_->SetTrayZOrderYielded(true);
            tray_popup_session_.DemoteWindowBehindActivePopups(primary_taskbar_->GetHwnd());
        }
        if (tray_overflow_flyout_.IsFlyoutOpen()) {
            tray_overflow_flyout_.DemoteBehindActiveTrayPopups();
        }
    }

    void EndTrayPopupYieldSession(bool allow_post_menu_watch = false) noexcept {
        const bool keep_post_menu_watch =
            allow_post_menu_watch &&
            tray_popup_session_.IsYielding() &&
            tray_popup_session_.GetOrigin() == taskbar::TrayInvocationOrigin::OverflowFlyout &&
            tray_popup_session_.HasSeenPopupOrMenu() &&
            !tray_popup_session_.IsMenuCancelled() &&
            tray_overflow_flyout_.IsFlyoutOpen();

        if (keep_post_menu_watch) {
            tray_popup_session_.TransitionToPostMenuLaunchWatch(::GetTickCount64());
        } else {
            tray_popup_session_.Reset();
        }
        tray_yield_mouse_was_down_ = false;
        if (primary_taskbar_ && primary_taskbar_->IsTrayZOrderYielded()) {
            primary_taskbar_->SetTrayZOrderYielded(false);
        }
        if (tray_overflow_flyout_.IsFlyoutOpen()) {
            tray_overflow_flyout_.RestoreTopmostAfterTraySession();
        }
    }

    void OnTrayYieldWatchdogTick() {
        if (shutting_down_ || !tray_popup_session_.IsYielding()) {
            EndTrayPopupYieldSession(/*allow_post_menu_watch=*/false);
            return;
        }

        const uint64_t now_ms = ::GetTickCount64();
        const bool menu_active = tray_popup_session_.IsTrayMenuOrPopupActive();
        const bool esc_down = (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
        if (esc_down && menu_active) {
            tray_popup_session_.MarkMenuCancelled();
        }

        const HWND ignore_hwnd =
            tray_overflow_flyout_.IsFlyoutOpen() ? tray_overflow_flyout_.GetHwnd() : nullptr;

        // 1. Normal app window / standard dialog opened or activated (and no menu active)
        const HWND fg_hwnd = ::GetForegroundWindow();
        if (!menu_active && fg_hwnd != nullptr &&
            tray_popup_session_.ShouldTreatAsOpenedAppWindow(
                fg_hwnd, /*from_activation=*/true, ignore_hwnd)) {
            EndTrayPopupYieldSession();
            return;
        }

        // 2. Foreground shifted to an unrelated window/desktop (prevents persistent widgets
        //    from holding TaskbarWindow demoted once the user switches away)
        if (tray_popup_session_.HasForegroundShiftedToUnrelatedWindow()) {
            EndTrayPopupYieldSession();
            return;
        }

        // 3. Outside-click safety valve for non-activating persistent custom tray popups
        const bool mouse_down =
            ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
            ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
            ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
        const bool just_pressed = mouse_down && !tray_yield_mouse_was_down_;
        tray_yield_mouse_was_down_ = mouse_down;
        if (just_pressed && menu_active && !tray_popup_session_.IsNativeMenuOrMenuModeActive()) {
            POINT pt{};
            if (::GetCursorPos(&pt)) {
                const PointI spt{pt.x, pt.y};
                const bool in_popup = tray_popup_session_.IsPointInsideActiveTrayMenu(spt);
                const bool in_taskbar = primary_taskbar_ && primary_taskbar_->IsValid() &&
                                        primary_taskbar_->GetWindowBounds().Contains(spt);
                const bool in_overflow = tray_overflow_flyout_.IsFlyoutOpen() &&
                                         tray_overflow_flyout_.ContainsScreenPoint(spt);
                if (!in_popup && !in_taskbar && !in_overflow) {
                    tray_popup_session_.MarkMenuCancelled();
                    EndTrayPopupYieldSession();
                    return;
                }
            }
        }

        if (menu_active) {
            tray_popup_session_.MarkPopupOrMenuSeen(now_ms);
            if (primary_taskbar_ && primary_taskbar_->IsValid()) {
                tray_popup_session_.DemoteWindowBehindActivePopups(primary_taskbar_->GetHwnd());
            }
            if (tray_overflow_flyout_.IsFlyoutOpen()) {
                tray_overflow_flyout_.DemoteBehindActiveTrayPopups();
            }
            return;
        }

        if (tray_popup_session_.HasSeenPopupOrMenu()) {
            EndTrayPopupYieldSession(/*allow_post_menu_watch=*/true);
        } else if (!tray_popup_session_.IsWithinInitialGrace(now_ms) ||
                   (tray_popup_session_.GetLastActivityMs() != 0 &&
                    now_ms >= tray_popup_session_.GetLastActivityMs() &&
                    (now_ms - tray_popup_session_.GetLastActivityMs()) >
                        taskbar::TrayPopupSessionTracker::kIdleActivityTimeoutMs)) {
            EndTrayPopupYieldSession(/*allow_post_menu_watch=*/false);
        }
    }

    void OnShellWindowEventForTraySession(const os::ShellWindowEvent& ev) {
        if (shutting_down_ || !tray_popup_session_.IsYielding()) {
            return;
        }
        const uint64_t now_ms = ::GetTickCount64();
        const HWND ignore_hwnd =
            tray_overflow_flyout_.IsFlyoutOpen() ? tray_overflow_flyout_.GetHwnd() : nullptr;

        switch (ev.type) {
            case os::ShellWindowEventType::WindowCreated:
            case os::ShellWindowEventType::WindowShown:
            case os::ShellWindowEventType::WindowUncloaked:
            case os::ShellWindowEventType::WindowMinimizeEnd:
                if (ev.hwnd != nullptr &&
                    tray_popup_session_.IsActiveInvocationPopupWindow(ev.hwnd)) {
                    tray_popup_session_.MarkPopupOrMenuSeen(now_ms);
                    if (primary_taskbar_ && primary_taskbar_->IsValid() &&
                        primary_taskbar_->IsTrayZOrderYielded()) {
                        tray_popup_session_.DemoteWindowBehindActivePopups(
                            primary_taskbar_->GetHwnd());
                    }
                    if (tray_overflow_flyout_.IsFlyoutOpen()) {
                        tray_overflow_flyout_.DemoteBehindActiveTrayPopups();
                    }
                } else if (!tray_popup_session_.IsTrayMenuOrPopupActive() &&
                           tray_popup_session_.ShouldTreatAsOpenedAppWindow(
                               ev.hwnd, /*from_activation=*/false, ignore_hwnd)) {
                    EndTrayPopupYieldSession();
                }
                break;

            case os::ShellWindowEventType::WindowActivated:
                if (ev.hwnd != nullptr &&
                    tray_popup_session_.IsActiveInvocationPopupWindow(ev.hwnd)) {
                    tray_popup_session_.MarkPopupOrMenuSeen(now_ms);
                    if (primary_taskbar_ && primary_taskbar_->IsValid() &&
                        primary_taskbar_->IsTrayZOrderYielded()) {
                        tray_popup_session_.DemoteWindowBehindActivePopups(
                            primary_taskbar_->GetHwnd());
                    }
                    if (tray_overflow_flyout_.IsFlyoutOpen()) {
                        tray_overflow_flyout_.DemoteBehindActiveTrayPopups();
                    }
                } else if (tray_popup_session_.HasForegroundShiftedToUnrelatedWindow() ||
                           (!tray_popup_session_.IsTrayMenuOrPopupActive() &&
                            tray_popup_session_.ShouldTreatAsOpenedAppWindow(
                                ev.hwnd, /*from_activation=*/true, ignore_hwnd))) {
                    EndTrayPopupYieldSession();
                }
                break;

            case os::ShellWindowEventType::WindowHidden:
            case os::ShellWindowEventType::WindowDestroyed:
            case os::ShellWindowEventType::WindowCloaked:
                if (tray_popup_session_.HasSeenPopupOrMenu() &&
                    !tray_popup_session_.IsTrayMenuOrPopupActive()) {
                    EndTrayPopupYieldSession(/*allow_post_menu_watch=*/true);
                }
                break;

            default:
                break;
        }
    }

    [[nodiscard]] taskbar::TaskbarWindow* FindActiveOrPrimaryTaskbar() const noexcept {
        POINT pt{};
        if (::GetCursorPos(&pt)) {
            const HMONITOR cursor_mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
            auto it = taskbar_windows_.find(cursor_mon);
            if (it != taskbar_windows_.end() && it->second) {
                return it->second.get();
            }
        }
        return primary_taskbar_;
    }

    ShellHostContext ctx_{};
    bool initialized_ = false;
    bool started_ = false;
    bool shutting_down_ = false;
    bool prepared_for_restart_ = false;
    bool owns_shell_hooks_binding_ = false;
    bool coalesced_groups_timer_armed_ = false;
    bool overflow_hovered_ = false;
    bool peek_hovered_ = false;
    bool menu_hovered_ = false;
    uint64_t topology_cb_id_ = 0;
    HWND bound_primary_hwnd_ = nullptr;
    os::TaskbarVisibilityMode applied_vis_mode_ = os::TaskbarVisibilityMode::AlwaysVisible;
    int32_t applied_height_dip_ = 48;
    int32_t applied_half_height_dip_ = 24;
    bool applied_show_on_secondary_ = true;

    // Member declaration order guarantees safe reverse destruction in ~TaskbarModule():
    // EventBus subscriptions -> Menus/Flyouts -> TaskbarWindows -> WindowTracker -> Protocols.
    os::TaskbarListProtocol taskbar_list_protocol_;
    os::TrayProtocolParser tray_parser_;
    taskbar::PinnedTrayStateStore pinned_tray_store_;
    taskbar::TrayPopupSessionTracker tray_popup_session_;
    bool tray_yield_mouse_was_down_ = false;
    taskbar::WorkspaceManager workspace_manager_;
    taskbar::WindowTracker window_tracker_;

    struct LaunchCallbackBridge {
        std::mutex mutex;
        bool alive = true;
        EventBus* bus = nullptr;
        TaskbarModule* owner = nullptr;
    };
    std::shared_ptr<LaunchCallbackBridge> launch_cb_bridge_;

    std::unordered_map<HMONITOR, std::unique_ptr<taskbar::TaskbarWindow>> taskbar_windows_;
    taskbar::TaskbarWindow* primary_taskbar_ = nullptr;

    [[nodiscard]] std::filesystem::path ResolveWorkspaceRestartSnapshotPath() const {
        std::filesystem::path dir;
        if (ctx_.configCenter != nullptr && !ctx_.configCenter->GetStateDir().empty()) {
            dir = ctx_.configCenter->GetStateDir();
        } else {
            dir = os::FileSystemUtils::ResolveConfigRootDirectory() / kStateSubDirName;
        }
        (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
        return dir / L"workspace_restart_snapshot.txt";
    }

    [[nodiscard]] std::wstring ResolveTrayRestartSnapshotPath() const {
        std::filesystem::path dir;
        if (ctx_.configCenter != nullptr && !ctx_.configCenter->GetStateDir().empty()) {
            dir = ctx_.configCenter->GetStateDir();
        } else {
            dir = os::FileSystemUtils::ResolveConfigRootDirectory() / kStateSubDirName;
        }
        (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
        return (dir / L"tray_restart_snapshot.bin").wstring();
    }

    taskbar::TrayOverflowFlyout tray_overflow_flyout_;
    taskbar::ThumbnailPeekFlyout thumbnail_peek_flyout_;
    taskbar::AltTabSwitcherWindow alt_tab_switcher_;
    taskbar::WorkspaceOverviewWindow workspace_overview_;
    taskbar::TaskbarContextMenus context_menus_;
    taskbar::TaskbarTooltipPopup tooltip_popup_;
    taskbar::TrayDragGhostWindow tray_drag_ghost_;
    taskbar::UsbEjectController usb_eject_controller_;

    EventBus::ScopedSubscription flyout_vis_sub_;
    EventBus::ScopedSubscription mini_osd_sub_;
    EventBus::ScopedSubscription system_status_sub_;
    EventBus::ScopedSubscription notif_state_sub_;
    EventBus::ScopedSubscription privacy_usage_sub_;
    EventBus::ScopedSubscription tablet_posture_sub_;
    EventBus::ScopedSubscription occlusion_sub_;
    EventBus::ScopedSubscription slot_action_sub_;
    EventBus::ScopedSubscription workspace_action_sub_;
    EventBus::ScopedSubscription theme_changed_sub_;
    EventBus::ScopedSubscription device_recovered_sub_;
    bool last_tablet_posture_{false};
    bool suppress_overview_groups_refresh_{false};
    bool notif_dnd_active_{false};
    bool notif_show_unread_dot_{true};
    uint32_t notif_unread_count_{0};
    uint32_t notif_total_count_{0};
};

} // namespace

std::unique_ptr<IShellModule> CreateTaskbarModule() {
    return std::make_unique<TaskbarModule>();
}

} // namespace liteshell::modules
