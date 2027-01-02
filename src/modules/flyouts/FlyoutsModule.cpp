#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/services/BluetoothService.h"
#include "os/services/NotificationListenerService.h"
#include <cwctype>
#include "FlyoutsModule.h"
#include "CalendarFlyoutWindow.h"
#include "MiniOsdOverlayWindow.h"
#include "NotificationToastWindow.h"
#include "NotificationCenterWindow.h"
#include "QuickSettingsWindow.h"
#include "RunDialogWindow.h"
#include "OpenWithDialogWindow.h"
#include "SettingsDialogWindow.h"
#include "UpdateService.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

namespace {

[[nodiscard]] QuickSettingsSubView MapQuickSettingsTargetPage(events::QuickSettingsTargetPage page) noexcept {
    switch (page) {
        case events::QuickSettingsTargetPage::Wifi:
            return QuickSettingsSubView::Wifi;
        case events::QuickSettingsTargetPage::Bluetooth:
            return QuickSettingsSubView::Bluetooth;
        case events::QuickSettingsTargetPage::AudioOutput:
            return QuickSettingsSubView::AudioOutput;
        case events::QuickSettingsTargetPage::Projection:
            return QuickSettingsSubView::Projection;
        case events::QuickSettingsTargetPage::Hotspot:
            return QuickSettingsSubView::Hotspot;
        case events::QuickSettingsTargetPage::Cast:
            return QuickSettingsSubView::Cast;
        case events::QuickSettingsTargetPage::NightLight:
            return QuickSettingsSubView::NightLight;
        case events::QuickSettingsTargetPage::KeepAwake:
            return QuickSettingsSubView::KeepAwake;
        case events::QuickSettingsTargetPage::Accessibility:
            return QuickSettingsSubView::Accessibility;
        case events::QuickSettingsTargetPage::Main:
        default:
            return QuickSettingsSubView::Main;
    }
}

class FlyoutsModuleImpl final : public IShellModule {
public:
    FlyoutsModuleImpl() = default;
    ~FlyoutsModuleImpl() noexcept override {
        Shutdown();
    }

    [[nodiscard]] std::string_view GetModuleId() const noexcept override {
        return "LiteShell.Module.Flyouts";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;
        shutting_down_.store(false, std::memory_order_release);

        if (ctx_.configCenter != nullptr) {
            const AppConfig cfg = ctx_.configCenter->GetConfig();
            osd_timeout_ms_ = cfg.flyouts.osd_timeout_ms;
            osd_toast_timeout_ms_ = cfg.flyouts.osd_toast_timeout_ms;
        }

        calendar_window_ = std::make_unique<CalendarFlyoutWindow>();
        quick_settings_window_ = std::make_unique<QuickSettingsWindow>();
        mini_osd_window_ = std::make_unique<MiniOsdOverlayWindow>();
        notification_toast_window_ = std::make_unique<NotificationToastWindow>();
        notification_center_window_ = std::make_unique<NotificationCenterWindow>();
        run_dialog_window_ = std::make_unique<RunDialogWindow>();
        open_with_window_ = std::make_unique<OpenWithDialogWindow>();
        settings_window_ = std::make_unique<SettingsDialogWindow>();
        update_service_ = std::make_unique<UpdateService>();

        SubscribeEvents();
        return true;
    }

    void Start() override {
        if (started_) {
            return;
        }
        started_ = true;

        if (calendar_window_) {
            calendar_window_->Initialize(ctx_);
            calendar_window_->SetVisibilityChangedCallback([this](bool visible, HMONITOR mon) {
                if (visible) {
                    if (notification_toast_window_) {
                        notification_toast_window_->HideAllWithoutConsuming();
                    }
                    if (notification_center_window_ && calendar_window_) {
                        notification_center_window_->ShowDockedAbove(
                            calendar_window_->GetTargetBoundsPx(),
                            mon,
                            calendar_window_->GetDpi(),
                            calendar_window_->GetHwnd());
                    }
                } else {
                    if (notification_center_window_) {
                        notification_center_window_->HidePanel();
                    }
                }
                PublishVisibilityChanged(FlyoutKind::Calendar, visible, mon);
            });
            calendar_window_->SetBoundsChangedCallback([this](const RectI& bounds, HMONITOR mon, uint32_t dpi) {
                if (notification_center_window_) {
                    notification_center_window_->RepositionAbove(bounds, mon, dpi);
                }
            });
            calendar_window_->SetCompanionContainsPointCallback([this](PointI pt) {
                return notification_center_window_ && notification_center_window_->ContainsScreenPoint(pt);
            });
        }

        if (quick_settings_window_) {
            quick_settings_window_->Initialize(ctx_);
            quick_settings_window_->SetVisibilityChangedCallback([this](bool visible, HMONITOR mon) {
                PublishVisibilityChanged(FlyoutKind::QuickSettings, visible, mon);
            });
        }

        if (mini_osd_window_) {
            mini_osd_window_->Initialize(ctx_);
            mini_osd_window_->SetDefaultTimeouts(osd_timeout_ms_, osd_toast_timeout_ms_);
        }

        if (notification_toast_window_) {
            notification_toast_window_->Initialize(ctx_);
            notification_toast_window_->SetRetainOnTimeout(true);
            notification_toast_window_->SetToastConsumedCallback(
                [this](const ShowNotificationToastEvent& data, bool app_muted) {
                    if (!notification_center_window_) {
                        return;
                    }
                    if (app_muted) {
                        notification_center_window_->RemoveAllFromApp(data.appId, data.appName);
                    } else {
                        notification_center_window_->RemoveByToastEvent(data);
                    }
                });
        }

        if (notification_center_window_) {
            notification_center_window_->Initialize(ctx_);
            notification_center_window_->SetRequestCloseAllCallback([this]() {
                if (calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                } else if (notification_center_window_) {
                    notification_center_window_->HidePanel();
                }
            });
            notification_center_window_->SetDndStateChangedCallback([this](bool) {
                if (settings_window_) {
                    settings_window_->OnDoNotDisturbStateChanged();
                }
            });
        }

        if (run_dialog_window_) {
            run_dialog_window_->Initialize(ctx_);
            run_dialog_window_->SetVisibilityChangedCallback([this](bool visible, HMONITOR mon) {
                PublishVisibilityChanged(FlyoutKind::RunDialog, visible, mon);
            });
        }

        if (open_with_window_) {
            open_with_window_->Initialize(ctx_);
            open_with_window_->SetVisibilityChangedCallback([this](bool visible, HMONITOR mon) {
                PublishVisibilityChanged(FlyoutKind::OpenWithDialog, visible, mon);
            });
        }

        if (settings_window_) {
            settings_window_->Initialize(ctx_);
            settings_window_->SetUpdateService(update_service_.get());
            settings_window_->SetDoNotDisturbCallbacks(
                [this]() {
                    if (notification_center_window_) {
                        return notification_center_window_->IsDoNotDisturb();
                    }
                    if (ctx_.configCenter != nullptr) {
                        return ctx_.configCenter->GetConfig().flyouts.notification_do_not_disturb;
                    }
                    return false;
                },
                [this](bool on) {
                    if (notification_center_window_) {
                        notification_center_window_->SetDoNotDisturb(on);
                    }
                },
                [this](bool on) {
                    if (notification_center_window_) {
                        notification_center_window_->SetDoNotDisturbScheduleEnabled(on);
                    }
                });
            settings_window_->SetVisibilityChangedCallback([this](bool visible, HMONITOR mon) {
                PublishVisibilityChanged(FlyoutKind::SettingsDialog, visible, mon);
            });
        }

        if (update_service_) {
            auto alive = alive_token_;
            update_service_->SetStateChangedCallback([this, alive](const UpdateSnapshot& snap) {
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, alive, snap]() {
                    if (!alive || !alive->load(std::memory_order_acquire) ||
                        shutting_down_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (settings_window_) {
                        settings_window_->OnUpdateStateChanged(snap);
                    }
                    if (snap.state == UpdateState::Error &&
                        snap.error == UpdateErrorKind::DeployLaunchFailed &&
                        (!settings_window_ || !settings_window_->IsFlyoutVisible()) &&
                        ctx_.eventBus != nullptr) {
                        ShowMiniOsdEvent osd{};
                        osd.kind = MiniOsdKind::ToastWarning;
                        osd.messageText = I18n::IsEnglish()
                            ? L"Failed to launch update deployment"
                            : std::wstring(ZhUiStr(L"启动更新部署失败，请重新尝试"));
                        osd.durationMs = 3000;
                        ctx_.eventBus->Publish(osd);
                    }
                    if (snap.last_check_was_auto &&
                        (snap.state == UpdateState::Available || snap.state == UpdateState::ReadyToDeploy) &&
                        !snap.latest_version.empty() &&
                        snap.latest_version != last_notified_update_version_ &&
                        (!settings_window_ || !settings_window_->IsFlyoutVisible())) {
                        bool should_notify = true;
                        if (ctx_.configCenter != nullptr) {
                            const AppConfig cfg = ctx_.configCenter->GetConfig();
                            if (!cfg.general.auto_check_updates ||
                                cfg.general.ignored_update_version == snap.latest_version) {
                                should_notify = false;
                            }
                        }
                        if (should_notify) {
                            last_notified_update_version_ = snap.latest_version;
                            const std::wstring ver_w =
                                os::FileSystemUtils::Utf8ToWide(snap.latest_version);
                            ShowNotificationToastEvent toast{};
                            toast.source = NotificationToastSource::InternalAction;
                            toast.appName = L"LiteShell";
                            toast.appId = L"LiteShell.Updater";
                            toast.activationType = L"liteshell:open-settings-updates";
                            toast.launchArgs = ver_w;
                            toast.title = I18n::IsEnglish()
                                ? std::format(L"Update available: v{}", ver_w)
                                : ZhUiStr(std::format(L"发现新版本 v{}", ver_w));
                            toast.body = I18n::IsEnglish()
                                ? L"Click to open Settings and update"
                                : std::wstring(ZhUiStr(L"点击打开 LiteShell 设置查看并更新"));
                            ctx_.eventBus->Publish(toast);
                        }
                    }
                });
            });

            update_service_->CleanupStaleUpdatesAsync();
            const bool allow_auto_check = (ctx_.configCenter == nullptr) ||
                                          ctx_.configCenter->GetConfig().general.auto_check_updates;
            auto* event_bus = ctx_.eventBus;
            update_service_->InitializeStartupState(
                1500,
                allow_auto_check,
                [this, alive, event_bus](const std::string& new_ver) {
                    if (!alive || !alive->load(std::memory_order_acquire) || event_bus == nullptr) {
                        return;
                    }
                    event_bus->PostCallbackToMainThread([this, alive, event_bus, new_ver]() {
                        if (!alive || !alive->load(std::memory_order_acquire) ||
                            shutting_down_.load(std::memory_order_acquire)) {
                            return;
                        }
                        const std::wstring ver_w = os::FileSystemUtils::Utf8ToWide(new_ver);
                        ShowNotificationToastEvent toast{};
                        toast.source = NotificationToastSource::InternalAction;
                        toast.appName = L"LiteShell";
                        toast.appId = L"LiteShell.Updater";
                        toast.activationType = L"liteshell:open-settings-updates";
                        toast.title = I18n::IsEnglish()
                            ? std::format(L"Updated to v{}", ver_w)
                            : ZhUiStr(std::format(L"已更新至 v{}", ver_w));
                        toast.body = I18n::IsEnglish()
                            ? L"Click to open Settings and view release notes"
                            : std::wstring(ZhUiStr(L"点击打开 LiteShell 设置查看更新日志"));
                        event_bus->Publish(toast);
                    });
                });
            update_service_->ScheduleAutoCheck(20000, [this, alive]() {
                if (!alive || !alive->load(std::memory_order_acquire) ||
                    shutting_down_.load(std::memory_order_acquire)) {
                    return false;
                }
                if (ctx_.configCenter != nullptr) {
                    return ctx_.configCenter->GetConfig().general.auto_check_updates;
                }
                return true;
            });
        }

        BindHardwareAndSystemServices();
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config) && ctx_.configCenter != nullptr) {
            const AppConfig cfg = ctx_.configCenter->GetConfig();
            osd_timeout_ms_ = cfg.flyouts.osd_timeout_ms;
            osd_toast_timeout_ms_ = cfg.flyouts.osd_toast_timeout_ms;

            if (mini_osd_window_) {
                mini_osd_window_->SetDefaultTimeouts(osd_timeout_ms_, osd_toast_timeout_ms_);
            }
            if (notification_toast_window_) {
                notification_toast_window_->ApplyConfig(cfg.flyouts);
            }
            if (notification_center_window_) {
                notification_center_window_->ApplyConfig(cfg.flyouts);
            }
            if (ctx_.radioService != nullptr && ctx_.radioService->IsRunning()) {
                ctx_.radioService->RequestRefreshAsync();
            }
            if (ctx_.bluetoothService != nullptr && ctx_.bluetoothService->IsRunning()) {
                ctx_.bluetoothService->RequestRefreshAsync();
            }
            if (calendar_window_) {
                calendar_window_->SetFirstDayOfWeekMonday(
                    cfg.flyouts.calendar_first_day_of_week != "sunday");
                calendar_window_->RefreshThemeAndMaterial();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnConfigReloaded();
            }
            if (run_dialog_window_) {
                run_dialog_window_->RefreshThemeAndMaterial();
            }
            if (open_with_window_) {
                open_with_window_->RefreshThemeAndMaterial();
            }
            if (settings_window_) {
                settings_window_->OnConfigReloaded(ConfigReloadDomain::Config);
            }
        }

        // Theme/material updates are dispatched via ThemeAndMaterialChangedEvent with exact
        // materialChanged / uiPaletteChanged flags so wallpaper or shortcut-arrow changes never
        // tear down DWM frosted glass; only refresh Settings rows here for theme.toml-only fields
        // (e.g. lock screen paths or history) without re-applying DWM backdrop.
        if (HasReloadDomain(domainMask, ConfigReloadDomain::Theme) && settings_window_) {
            settings_window_->OnConfigReloaded(ConfigReloadDomain::Theme);
        }
    }

    void TrimResources() override {
        if (calendar_window_) {
            calendar_window_->TrimResources();
        }
        if (quick_settings_window_) {
            quick_settings_window_->TrimResources();
        }
        if (mini_osd_window_) {
            mini_osd_window_->TrimResources();
        }
        if (notification_toast_window_) {
            notification_toast_window_->TrimResources();
        }
        if (notification_center_window_) {
            notification_center_window_->TrimResources();
        }
        if (run_dialog_window_) {
            run_dialog_window_->TrimResources();
        }
        if (open_with_window_) {
            open_with_window_->TrimResources();
        }
        if (settings_window_) {
            settings_window_->TrimResources();
        }

        const bool any_visible =
            (calendar_window_ && calendar_window_->IsFlyoutVisible()) ||
            (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) ||
            (run_dialog_window_ && run_dialog_window_->IsFlyoutVisible()) ||
            (open_with_window_ && open_with_window_->IsFlyoutVisible()) ||
            (settings_window_ && settings_window_->IsFlyoutVisible());
        if (!any_visible && ctx_.renderEngine != nullptr) {
            ctx_.renderEngine->TrimDxgiDevice();
        }
    }

    void Shutdown() noexcept override {
        shutting_down_.store(true, std::memory_order_release);
        if (alive_token_) {
            alive_token_->store(false, std::memory_order_release);
        }

        UnbindHardwareAndSystemServices();

        toggle_flyout_sub_.Reset();
        open_with_sub_.Reset();
        uninstall_sub_.Reset();
        visibility_changed_sub_.Reset();
        dismiss_all_sub_.Reset();
        show_osd_sub_.Reset();
        show_notif_sub_.Reset();
        dismiss_notif_sub_.Reset();
        topology_changed_sub_.Reset();
        monitor_occlusion_sub_.Reset();
        workarea_changed_sub_.Reset();
        theme_changed_sub_.Reset();
        system_status_sub_.Reset();
        device_recovered_sub_.Reset();

        if (update_service_) {
            update_service_->Shutdown();
        }
        if (settings_window_) {
            settings_window_->SetUpdateService(nullptr);
            settings_window_->Shutdown();
            settings_window_.reset();
        }
        update_service_.reset();
        if (open_with_window_) {
            open_with_window_->Shutdown();
            open_with_window_.reset();
        }
        if (run_dialog_window_) {
            run_dialog_window_->Shutdown();
            run_dialog_window_.reset();
        }
        if (mini_osd_window_) {
            mini_osd_window_->Shutdown();
            mini_osd_window_.reset();
        }
        if (notification_toast_window_) {
            notification_toast_window_->Shutdown();
            notification_toast_window_.reset();
        }
        if (notification_center_window_) {
            notification_center_window_->Shutdown();
            notification_center_window_.reset();
        }
        if (quick_settings_window_) {
            quick_settings_window_->Shutdown();
            quick_settings_window_.reset();
        }
        if (calendar_window_) {
            calendar_window_->Shutdown();
            calendar_window_.reset();
        }

        started_ = false;
    }

private:
    void SubscribeEvents() {
        if (ctx_.eventBus == nullptr) {
            return;
        }

        toggle_flyout_sub_ = ctx_.eventBus->SubscribeScoped<RequestToggleFlyoutEvent>(
            [this](const RequestToggleFlyoutEvent& ev) {
                HandleToggleFlyoutEvent(ev);
            });

        open_with_sub_ = ctx_.eventBus->SubscribeScoped<RequestOpenWithDialogEvent>(
            [this](const RequestOpenWithDialogEvent& ev) {
                HandleOpenWithDialogEvent(ev);
            });

        uninstall_sub_ = ctx_.eventBus->SubscribeScoped<RequestShellUninstallEvent>(
            [this](const RequestShellUninstallEvent& ev) {
                if (!settings_window_) {
                    return;
                }
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::SettingsDialog});
                }
                settings_window_->ShowUninstallConfirm(ev.preferredMonitor);
            });

        visibility_changed_sub_ = ctx_.eventBus->SubscribeScoped<FlyoutVisibilityChangedEvent>(
            [this](const FlyoutVisibilityChangedEvent& ev) {
                if (!ev.isVisible) {
                    return;
                }
                // Cross-panel mutual exclusion
                if (ev.source != FlyoutKind::Calendar &&
                    calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                }
                if (ev.source != FlyoutKind::QuickSettings &&
                    quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->HideFlyout(true);
                }
                if (ev.source != FlyoutKind::RunDialog &&
                    run_dialog_window_ &&
                    run_dialog_window_->IsFlyoutVisible() &&
                    !run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                if (ev.source != FlyoutKind::OpenWithDialog &&
                    open_with_window_ &&
                    open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
            });

        dismiss_all_sub_ = ctx_.eventBus->SubscribeScoped<RequestDismissAllFlyoutsEvent>(
            [this](const RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != FlyoutKind::Calendar &&
                    calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                }
                if (ev.except != FlyoutKind::QuickSettings &&
                    quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->HideFlyout(true);
                }
                if (ev.except != FlyoutKind::RunDialog &&
                    run_dialog_window_ &&
                    run_dialog_window_->IsFlyoutVisible() &&
                    !run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                if (ev.except != FlyoutKind::OpenWithDialog &&
                    open_with_window_ &&
                    open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
                // Note: SettingsDialogWindow is a persistent user utility window rather than a
                // click-away popup, so ordinary flyout mutual exclusion (e.g. opening Start Menu,
                // Quick Settings, or Launcher to preview live changes) keeps it open; only explicit
                // global dismissals (ev.except == FlyoutKind::None on session lock/suspend/Desktop)
                // when no modal file picker is open leave it untouched unless session/shutdown closes it.
            });

        show_osd_sub_ = ctx_.eventBus->SubscribeScoped<ShowMiniOsdEvent>(
            [this](const ShowMiniOsdEvent& ev) {
                if (mini_osd_window_) {
                    mini_osd_window_->ShowOsd(ev);
                }
            });

        show_notif_sub_ = ctx_.eventBus->SubscribeScoped<ShowNotificationToastEvent>(
            [this](const ShowNotificationToastEvent& ev) {
                const bool is_internal = (ev.source == NotificationToastSource::InternalAction);
                bool enabled = true;
                bool dnd = false;
                bool muted = false;
                if (ctx_.configCenter != nullptr) {
                    const auto cfg = ctx_.configCenter->GetConfig();
                    enabled = cfg.flyouts.notifications_enabled;
                    dnd = notification_center_window_
                        ? notification_center_window_->IsDoNotDisturb()
                        : cfg.flyouts.notification_do_not_disturb;
                    if (!is_internal && !cfg.flyouts.notification_muted_apps.empty()) {
                        auto to_low = [](std::wstring_view sv) {
                            std::wstring out;
                            out.reserve(sv.size());
                            for (wchar_t c : sv) {
                                out.push_back(static_cast<wchar_t>(std::towlower(c)));
                            }
                            return out;
                        };
                        const std::wstring id_low = to_low(ev.appId);
                        const std::wstring name_low = to_low(ev.appName);
                        for (const auto& entry : cfg.flyouts.notification_muted_apps) {
                            const std::wstring m = to_low(os::FileSystemUtils::Utf8ToWide(entry));
                            if (!m.empty() && ((!id_low.empty() && id_low == m) || (!name_low.empty() && name_low == m))) {
                                muted = true;
                                break;
                            }
                        }
                    }
                }

                const bool center_open =
                    notification_center_window_ && notification_center_window_->IsPanelVisible();

                // Record into Notification Center unless globally disabled or app-muted
                if (notification_center_window_ && (is_internal || (enabled && !muted))) {
                    notification_center_window_->RecordNotification(ev);
                }

                // Suppress floating toast & sound when DND is active or Notification Center is already open
                // (applies to internal LiteShell notifications as well; they are already recorded above).
                if ((is_internal || (enabled && !muted)) && (dnd || center_open)) {
                    if (ev.source == NotificationToastSource::TrayBalloon) {
                        os::TrayProtocolParser::DispatchBalloonEvent(
                            ev.trayOwnerHwnd, ev.trayUid, ev.trayCallbackMsg,
                            ev.trayVersion, NIN_BALLOONSHOW);
                        os::TrayProtocolParser::DispatchBalloonEvent(
                            ev.trayOwnerHwnd, ev.trayUid, ev.trayCallbackMsg,
                            ev.trayVersion, NIN_BALLOONTIMEOUT);
                    }
                    return;
                }

                if (notification_toast_window_) {
                    notification_toast_window_->EnqueueNotification(ev);
                }
            });

        dismiss_notif_sub_ = ctx_.eventBus->SubscribeScoped<DismissNotificationToastEvent>(
            [this](const DismissNotificationToastEvent& ev) {
                if (notification_toast_window_) {
                    notification_toast_window_->DismissByWinRtId(ev.winrtId);
                }
                if (notification_center_window_) {
                    notification_center_window_->RemoveByWinRtId(ev.winrtId);
                }
            });

        topology_changed_sub_ = ctx_.eventBus->SubscribeScoped<DisplayTopologyChangedEvent>(
            [this](const DisplayTopologyChangedEvent& ev) {
                if (ctx_.brightnessService != nullptr && ctx_.brightnessService->IsRunning()) {
                    ctx_.brightnessService->OnDisplayChange();
                }
                if (notification_center_window_) {
                    notification_center_window_->OnDisplayTopologyChanged(ev.monitors);
                }
                if (calendar_window_) {
                    calendar_window_->RepositionOnActiveMonitor();
                }
                if (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->RefreshPowerAndRotationStates();
                    quick_settings_window_->RepositionOnActiveMonitor();
                }
                if (mini_osd_window_) {
                    mini_osd_window_->RepositionOnActiveMonitor();
                }
                if (notification_toast_window_) {
                    notification_toast_window_->RepositionOnPrimaryMonitor();
                }
                if (run_dialog_window_) {
                    run_dialog_window_->RepositionOnActiveMonitor();
                }
                if (open_with_window_) {
                    open_with_window_->RepositionOnActiveMonitor();
                }
                if (settings_window_) {
                    settings_window_->OnDisplayTopologyChanged();
                }
            });

        monitor_occlusion_sub_ = ctx_.eventBus->SubscribeScoped<MonitorOcclusionChangedEvent>(
            [this](const MonitorOcclusionChangedEvent& ev) {
                if (notification_center_window_) {
                    notification_center_window_->OnMonitorOcclusionChanged(ev.monitor, ev.state);
                }
            });

        workarea_changed_sub_ = ctx_.eventBus->SubscribeScoped<WorkAreaChangedEvent>(
            [this](const WorkAreaChangedEvent&) {
                if (calendar_window_) {
                    calendar_window_->RepositionOnActiveMonitor();
                }
                if (quick_settings_window_) {
                    quick_settings_window_->RepositionOnActiveMonitor();
                }
                if (mini_osd_window_) {
                    mini_osd_window_->RepositionOnActiveMonitor();
                }
                if (notification_toast_window_) {
                    notification_toast_window_->RepositionOnPrimaryMonitor();
                }
                if (run_dialog_window_) {
                    run_dialog_window_->RepositionOnActiveMonitor();
                }
                if (open_with_window_) {
                    open_with_window_->RepositionOnActiveMonitor();
                }
                if (settings_window_) {
                    settings_window_->RepositionOnActiveMonitor();
                }
            });

        theme_changed_sub_ = ctx_.eventBus->SubscribeScoped<ThemeAndMaterialChangedEvent>(
            [this](const ThemeAndMaterialChangedEvent& ev) {
                if (ev.materialChanged || ev.uiPaletteChanged) {
                    if (calendar_window_) {
                        calendar_window_->RefreshThemeAndMaterial();
                    }
                    if (quick_settings_window_) {
                        quick_settings_window_->RefreshThemeAndMaterial();
                    }
                    if (mini_osd_window_) {
                        mini_osd_window_->RefreshThemeAndMaterial();
                    }
                    if (notification_toast_window_) {
                        notification_toast_window_->RefreshThemeAndMaterial();
                    }
                    if (notification_center_window_) {
                        notification_center_window_->RefreshThemeAndMaterial();
                    }
                    if (run_dialog_window_) {
                        run_dialog_window_->RefreshThemeAndMaterial();
                    }
                    if (open_with_window_) {
                        open_with_window_->RefreshThemeAndMaterial();
                    }
                }
                if (settings_window_) {
                    settings_window_->RefreshThemeAndMaterial(ev.materialChanged);
                }
            });

        system_status_sub_ = ctx_.eventBus->SubscribeScoped<events::SystemStatusChangedEvent>(
            [this](const events::SystemStatusChangedEvent&) {
                if (notification_center_window_) {
                    notification_center_window_->ReevaluateDoNotDisturbSchedule();
                }
                if (quick_settings_window_) {
                    quick_settings_window_->OnExternalPowerSaverStateChanged();
                }
                if (settings_window_) {
                    settings_window_->OnPowerSaverStateMaybeChanged();
                }
            });

        device_recovered_sub_ = ctx_.eventBus->SubscribeScoped<D2DDeviceLostRecoveredEvent>(
            [this](const D2DDeviceLostRecoveredEvent&) {
                if (calendar_window_) {
                    calendar_window_->OnDeviceLostRecovered();
                }
                if (quick_settings_window_) {
                    quick_settings_window_->OnDeviceLostRecovered();
                }
                if (mini_osd_window_) {
                    mini_osd_window_->OnDeviceLostRecovered();
                }
                if (notification_toast_window_) {
                    notification_toast_window_->OnDeviceLostRecovered();
                }
                if (notification_center_window_) {
                    notification_center_window_->OnDeviceLostRecovered();
                }
                if (run_dialog_window_) {
                    run_dialog_window_->OnDeviceLostRecovered();
                }
                if (open_with_window_) {
                    open_with_window_->OnDeviceLostRecovered();
                }
                if (settings_window_) {
                    settings_window_->OnDeviceLostRecovered();
                }
            });
    }

    void HandleOpenWithDialogEvent(const RequestOpenWithDialogEvent& ev) {
        if (!open_with_window_ || ev.filePath.empty()) {
            return;
        }
        if (calendar_window_ && calendar_window_->IsFlyoutVisible()) {
            calendar_window_->HideFlyout(true);
        }
        if (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
            quick_settings_window_->HideFlyout(true);
        }
        if (run_dialog_window_ && run_dialog_window_->IsFlyoutVisible() &&
            !run_dialog_window_->IsBrowseModalOpen()) {
            run_dialog_window_->HideFlyout(true);
        }
        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::OpenWithDialog});
        }
        open_with_window_->ShowForFile(ev.filePath, ev.preferredMonitor);
    }

    void HandleToggleFlyoutEvent(const RequestToggleFlyoutEvent& ev) {
        if (ev.target == FlyoutKind::Calendar && calendar_window_) {
            if (ev.mode == FlyoutToggleMode::CloseOnly) {
                calendar_window_->HideFlyout(true);
                return;
            }
            const bool closing_toggle =
                (ev.mode == FlyoutToggleMode::Toggle && calendar_window_->IsFlyoutVisible());
            if (!closing_toggle) {
                if (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->HideFlyout(true);
                }
                if (run_dialog_window_ && run_dialog_window_->IsFlyoutVisible() &&
                    !run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                if (open_with_window_ && open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
                ui::PopupMenuWindow::Shared().Dismiss();
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::Calendar});
                }
            }
            if (ev.mode == FlyoutToggleMode::OpenOnly) {
                calendar_window_->ShowFlyout(ev.anchorMonitor, ev.fromKeyboard);
            } else {
                calendar_window_->ToggleFlyout(ev.anchorMonitor, ev.anchorButtonRect, ev.fromKeyboard);
            }
        } else if (ev.target == FlyoutKind::QuickSettings && quick_settings_window_) {
            if (ev.mode == FlyoutToggleMode::CloseOnly) {
                quick_settings_window_->HideFlyout(true);
                return;
            }
            const QuickSettingsSubView target_view = MapQuickSettingsTargetPage(ev.quickSettingsPage);
            const bool switching_subview =
                quick_settings_window_->IsFlyoutVisible() &&
                target_view != QuickSettingsSubView::Main &&
                quick_settings_window_->GetActiveSubView() != target_view;
            const bool closing_toggle =
                (ev.mode == FlyoutToggleMode::Toggle &&
                 quick_settings_window_->IsFlyoutVisible() &&
                 !switching_subview);
            if (!closing_toggle) {
                if (calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                }
                if (run_dialog_window_ && run_dialog_window_->IsFlyoutVisible() &&
                    !run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                if (open_with_window_ && open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
                ui::PopupMenuWindow::Shared().Dismiss();
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::QuickSettings});
                }
            }
            if (ev.mode == FlyoutToggleMode::OpenOnly) {
                quick_settings_window_->ShowFlyout(ev.anchorMonitor, ev.fromKeyboard, target_view);
            } else {
                quick_settings_window_->ToggleFlyout(
                    ev.anchorMonitor,
                    ev.anchorButtonRect,
                    ev.fromKeyboard,
                    target_view);
            }
        } else if (ev.target == FlyoutKind::RunDialog && run_dialog_window_) {
            if (ev.mode == FlyoutToggleMode::CloseOnly) {
                if (!run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                return;
            }
            const bool closing_toggle =
                (ev.mode == FlyoutToggleMode::Toggle && run_dialog_window_->IsFlyoutVisible() &&
                 ::GetForegroundWindow() == run_dialog_window_->GetHwnd());
            if (!closing_toggle) {
                if (calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                }
                if (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->HideFlyout(true);
                }
                if (open_with_window_ && open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
                ui::PopupMenuWindow::Shared().Dismiss();
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::RunDialog});
                }
            }
            if (ev.mode == FlyoutToggleMode::OpenOnly) {
                run_dialog_window_->ShowFlyout(ev.anchorMonitor, ev.fromKeyboard);
            } else {
                run_dialog_window_->ToggleFlyout(ev.anchorMonitor, ev.anchorButtonRect, ev.fromKeyboard);
            }
        } else if (ev.target == FlyoutKind::OpenWithDialog && open_with_window_) {
            if (ev.mode == FlyoutToggleMode::CloseOnly ||
                (ev.mode == FlyoutToggleMode::Toggle && open_with_window_->IsFlyoutVisible())) {
                if (!open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
            }
        } else if (ev.target == FlyoutKind::SettingsDialog && settings_window_) {
            if (ev.mode == FlyoutToggleMode::CloseOnly) {
                if (!settings_window_->IsBrowseModalOpen()) {
                    settings_window_->HideDialog(true);
                }
                return;
            }
            const auto target_tab = [&]() noexcept -> std::optional<SettingsDialogWindow::NavTab> {
                switch (ev.settingsTab) {
                    case events::SettingsTargetTab::Personalization:
                        return SettingsDialogWindow::NavTab::Personalization;
                    case events::SettingsTargetTab::TaskbarAndPanels:
                        return SettingsDialogWindow::NavTab::TaskbarAndPanels;
                    case events::SettingsTargetTab::Display:
                        return SettingsDialogWindow::NavTab::Display;
                    case events::SettingsTargetTab::Devices:
                        return SettingsDialogWindow::NavTab::Devices;
                    case events::SettingsTargetTab::Network:
                        return SettingsDialogWindow::NavTab::Network;
                    case events::SettingsTargetTab::TimeAndLanguage:
                        return SettingsDialogWindow::NavTab::TimeAndLanguage;
                    case events::SettingsTargetTab::Security:
                        return SettingsDialogWindow::NavTab::Security;
                    case events::SettingsTargetTab::WindowsUpdate:
                        return SettingsDialogWindow::NavTab::WindowsUpdate;
                    case events::SettingsTargetTab::About:
                        return SettingsDialogWindow::NavTab::About;
                    case events::SettingsTargetTab::Launcher:
                    case events::SettingsTargetTab::LiteShell:
                        return SettingsDialogWindow::NavTab::LiteShell;
                    case events::SettingsTargetTab::KeepCurrent:
                    default:
                        return std::nullopt;
                }
            }();
            const bool closing_toggle =
                (ev.mode == FlyoutToggleMode::Toggle && settings_window_->IsFlyoutVisible() &&
                 (!target_tab.has_value() || settings_window_->GetActiveTab() == *target_tab));
            if (!closing_toggle) {
                if (calendar_window_ && calendar_window_->IsFlyoutVisible()) {
                    calendar_window_->HideFlyout(true);
                }
                if (quick_settings_window_ && quick_settings_window_->IsFlyoutVisible()) {
                    quick_settings_window_->HideFlyout(true);
                }
                if (run_dialog_window_ && run_dialog_window_->IsFlyoutVisible() &&
                    !run_dialog_window_->IsBrowseModalOpen()) {
                    run_dialog_window_->HideFlyout(true);
                }
                if (open_with_window_ && open_with_window_->IsFlyoutVisible() &&
                    !open_with_window_->IsBrowseModalOpen()) {
                    open_with_window_->HideFlyout(true);
                }
                ui::PopupMenuWindow::Shared().Dismiss();
                if (ctx_.eventBus != nullptr) {
                    ctx_.eventBus->Publish(RequestDismissAllFlyoutsEvent{FlyoutKind::SettingsDialog});
                }
            }
            if (ev.mode == FlyoutToggleMode::OpenOnly) {
                SettingsDialogWindow::ScrollTarget scroll_target = SettingsDialogWindow::ScrollTarget::None;
                switch (ev.settingsSection) {
                    case events::SettingsTargetSection::Notifications:
                        scroll_target = SettingsDialogWindow::ScrollTarget::Notifications;
                        break;
                    case events::SettingsTargetSection::Updates:
                        scroll_target = SettingsDialogWindow::ScrollTarget::Updates;
                        break;
                    case events::SettingsTargetSection::Bottom:
                        scroll_target = SettingsDialogWindow::ScrollTarget::Bottom;
                        break;
                    case events::SettingsTargetSection::None:
                    default:
                        if (ev.scrollToBottom) {
                            scroll_target = (target_tab == SettingsDialogWindow::NavTab::LiteShell)
                                ? SettingsDialogWindow::ScrollTarget::Updates
                                : SettingsDialogWindow::ScrollTarget::Bottom;
                        }
                        break;
                }
                settings_window_->ShowSettings(
                    ev.anchorMonitor, target_tab, scroll_target, ev.settingsAnchorKey);
            } else {
                settings_window_->ToggleSettings(ev.anchorMonitor, target_tab);
            }
        }
    }

    void PublishVisibilityChanged(FlyoutKind source, bool is_visible, HMONITOR monitor) {
        if (ctx_.eventBus != nullptr && !shutting_down_.load(std::memory_order_acquire)) {
            FlyoutVisibilityChangedEvent ev{};
            ev.source = source;
            ev.isVisible = is_visible;
            ev.monitor = monitor;
            ev.timestampMs = ::GetTickCount64();
            ctx_.eventBus->Publish(ev);
        } else if (!is_visible) {
            TrimResources();
        }
    }

    void BindHardwareAndSystemServices() {
        // 1. AudioEndpointService: Bridge CoreAudio volume/mute notifications -> QuickSettings + Mini OSD
        if (ctx_.audioService != nullptr) {
            ctx_.audioService->SetStateChangedCallback([this](const AudioEndpointSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (shutting_down_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (quick_settings_window_) {
                        quick_settings_window_->OnAudioStateChanged(snapshot);
                    }
                    if (settings_window_) {
                        settings_window_->OnAudioStateChanged(snapshot);
                    }
                    if (ctx_.eventBus != nullptr) {
                        ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
                    }

                    // Wake bottom Mini OSD ONLY when hardware callback requests OSD,
                    // an active audio endpoint is attached, and user is NOT dragging the volume slider.
                    const bool dragging_slider =
                        quick_settings_window_ && quick_settings_window_->IsUserDraggingVolumeSlider();
                    if (snapshot.trigger_osd &&
                        snapshot.has_available_endpoint &&
                        !dragging_slider &&
                        ctx_.eventBus != nullptr) {
                        ShowMiniOsdEvent osd_ev{};
                        osd_ev.kind = snapshot.is_muted
                            ? MiniOsdKind::Muted
                            : MiniOsdKind::Volume;
                        osd_ev.valuePercent = snapshot.volume_percent;
                        osd_ev.durationMs = osd_timeout_ms_;
                        ctx_.eventBus->Publish(osd_ev);
                    }
                });
            });

            ctx_.audioService->SetDevicesChangedCallback([this](const std::vector<AudioDeviceInfo>& devices) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, devices]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnAudioDevicesChanged(devices);
                    }
                });
            });

            ctx_.audioService->SetAppSessionsChangedCallback([this](const std::vector<AudioAppSessionInfo>& sessions) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, sessions]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnAudioAppSessionsChanged(sessions);
                    }
                });
            });

            ctx_.audioService->SetPeakMetersChangedCallback([this](const AudioPeakMeterSnapshot& peaks) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, peaks]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnAudioPeakMetersChanged(peaks);
                    }
                });
            });

            if (!ctx_.audioService->IsRunning()) {
                ctx_.audioService->Start();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnAudioStateChanged(ctx_.audioService->GetSnapshot());
            }
        }

        // 2. DisplayBrightnessService: Bridge LCD/WMI/DDC-CI notifications -> QuickSettings + Mini OSD
        if (ctx_.brightnessService != nullptr) {
            ctx_.brightnessService->SetStateChangedCallback([this](const DisplayBrightnessSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (shutting_down_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (quick_settings_window_) {
                        quick_settings_window_->OnBrightnessStateChanged(snapshot);
                    }

                    const bool dragging_slider =
                        quick_settings_window_ && quick_settings_window_->IsUserDraggingBrightnessSlider();
                    if (snapshot.trigger_osd && !dragging_slider && ctx_.eventBus != nullptr) {
                        ShowMiniOsdEvent osd_ev{};
                        osd_ev.kind = MiniOsdKind::Brightness;
                        osd_ev.valuePercent = snapshot.brightness_percent;
                        osd_ev.durationMs = osd_timeout_ms_;
                        ctx_.eventBus->Publish(osd_ev);
                    }
                });
            });

            if (!ctx_.brightnessService->IsRunning()) {
                ctx_.brightnessService->Start();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnBrightnessStateChanged(ctx_.brightnessService->GetSnapshot());
            }
        }

        // 3. RadioNetworkService: Bridge WLAN / Mobile Hotspot states -> QuickSettings Tiles
        //    (Full WinRT Radios/Tethering worker started lazily when QuickSettings opens)
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->SetStateChangedCallback([this](const RadioNetworkSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (!shutting_down_.load(std::memory_order_acquire)) {
                        if (quick_settings_window_) {
                            quick_settings_window_->OnRadioNetworkStateChanged(snapshot);
                        }
                        if (settings_window_ && settings_window_->IsFlyoutVisible()) {
                            settings_window_->OnRadioNetworkStateChanged(snapshot);
                        }
                        if (ctx_.eventBus != nullptr) {
                            ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
                        }
                    }
                });
            });
        }

        // 4. BluetoothService: Bridge Bluetooth radio, discovery, pairing & battery states -> QuickSettings
        //    (Started lazily when QuickSettings opens; active inquiry runs only while BluetoothSubView is visible)
        if (ctx_.bluetoothService != nullptr) {
            ctx_.bluetoothService->SetStateChangedCallback([this](const BluetoothSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (!shutting_down_.load(std::memory_order_acquire)) {
                        if (quick_settings_window_) {
                            quick_settings_window_->OnBluetoothStateChanged(snapshot);
                        }
                        if (settings_window_ && settings_window_->IsFlyoutVisible()) {
                            settings_window_->OnBluetoothStateChanged(snapshot);
                        }
                        if (ctx_.eventBus != nullptr) {
                            ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
                        }
                    }
                });
            });
        }

        // 5. NightLightService: Bridge Night Light warmth/enabled state -> QuickSettings
        if (ctx_.nightLightService != nullptr) {
            ctx_.nightLightService->SetStateChangedCallback([this](const NightLightSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnNightLightStateChanged(snapshot);
                    }
                });
            });

            if (!ctx_.nightLightService->IsRunning()) {
                ctx_.nightLightService->Start();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
            }
        }

        // 6. KeepAwakeService: Bridge Keep Awake mode & countdown -> QuickSettings
        if (ctx_.keepAwakeService != nullptr) {
            ctx_.keepAwakeService->SetStateChangedCallback([this](const KeepAwakeSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnKeepAwakeStateChanged(snapshot);
                    }
                });
            });

            if (!ctx_.keepAwakeService->IsRunning()) {
                ctx_.keepAwakeService->Start();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
            }
        }

        // 7. CastService: Bridge Wireless Display / Miracast discovery & session state -> QuickSettings
        if (ctx_.castService != nullptr) {
            ctx_.castService->SetStateChangedCallback([this](const CastSnapshot& snapshot) {
                if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                    return;
                }
                ctx_.eventBus->PostCallbackToMainThread([this, snapshot]() {
                    if (!shutting_down_.load(std::memory_order_acquire) && quick_settings_window_) {
                        quick_settings_window_->OnCastStateChanged(snapshot);
                    }
                });
            });

            if (!ctx_.castService->IsRunning()) {
                ctx_.castService->Start();
            }
            if (quick_settings_window_) {
                quick_settings_window_->OnCastStateChanged(ctx_.castService->GetSnapshot());
            }
        }

        // 8. NotificationListenerService: Bridge WinRT Toasts -> NotificationToastWindow
        if (ctx_.notificationService != nullptr) {
            ctx_.notificationService->SetCallbacks(
                [this](os::SystemToastNotification&& notif) {
                    if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                        return;
                    }
                    ShowNotificationToastEvent ev{};
                    ev.source = NotificationToastSource::WinRtToast;
                    ev.winrtId = notif.id;
                    ev.appName = std::move(notif.app_name);
                    ev.appId = std::move(notif.app_id);
                    ev.title = std::move(notif.title);
                    ev.body = std::move(notif.body);
                    ev.launchArgs = std::move(notif.launch_args);
                    ev.activationType = std::move(notif.activation_type);
                    ev.audioSilent = notif.audio_silent;
                    ev.audioSrc = std::move(notif.audio_src);
                    ev.createdFileTime = notif.created_filetime;
                    if (notif.app_icon.IsValid()) {
                        ev.iconWidth = notif.app_icon.width;
                        ev.iconHeight = notif.app_icon.height;
                        ev.iconHash = notif.app_icon.pixel_hash;
                        ev.iconBgra = notif.app_icon.premultiplied_bgra.SharedPtr();
                    }
                    ctx_.eventBus->PostToMainThread(std::move(ev));
                },
                [this](uint32_t removed_id) {
                    if (shutting_down_.load(std::memory_order_acquire) || ctx_.eventBus == nullptr) {
                        return;
                    }
                    ctx_.eventBus->PostToMainThread(DismissNotificationToastEvent{removed_id});
                });

            if (!ctx_.notificationService->IsRunning()) {
                ctx_.notificationService->Start();
            }
        }
    }

    void UnbindHardwareAndSystemServices() noexcept {
        if (ctx_.notificationService != nullptr) {
            ctx_.notificationService->SetCallbacks(nullptr, nullptr);
        }
        if (ctx_.audioService != nullptr) {
            ctx_.audioService->SetPeakMeteringActive(false);
            ctx_.audioService->SetStateChangedCallback(nullptr);
            ctx_.audioService->SetDevicesChangedCallback(nullptr);
            ctx_.audioService->SetAppSessionsChangedCallback(nullptr);
            ctx_.audioService->SetPeakMetersChangedCallback(nullptr);
        }
        if (ctx_.brightnessService != nullptr) {
            ctx_.brightnessService->SetStateChangedCallback(nullptr);
        }
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->SetStateChangedCallback(nullptr);
        }
        if (ctx_.bluetoothService != nullptr) {
            ctx_.bluetoothService->SetStateChangedCallback(nullptr);
        }
        if (ctx_.nightLightService != nullptr) {
            ctx_.nightLightService->SetStateChangedCallback(nullptr);
        }
        if (ctx_.keepAwakeService != nullptr) {
            ctx_.keepAwakeService->SetStateChangedCallback(nullptr);
        }
        if (ctx_.castService != nullptr) {
            ctx_.castService->SetStateChangedCallback(nullptr);
        }
    }

    ShellHostContext ctx_{};
    std::atomic<bool> shutting_down_{false};
    std::shared_ptr<std::atomic<bool>> alive_token_{std::make_shared<std::atomic<bool>>(true)};
    bool started_ = false;

    uint32_t osd_timeout_ms_ = 1500;
    uint32_t osd_toast_timeout_ms_ = 3000;

    std::unique_ptr<CalendarFlyoutWindow> calendar_window_;
    std::unique_ptr<QuickSettingsWindow> quick_settings_window_;
    std::unique_ptr<MiniOsdOverlayWindow> mini_osd_window_;
    std::unique_ptr<NotificationToastWindow> notification_toast_window_;
    std::unique_ptr<NotificationCenterWindow> notification_center_window_;
    std::unique_ptr<RunDialogWindow> run_dialog_window_;
    std::unique_ptr<OpenWithDialogWindow> open_with_window_;
    std::unique_ptr<SettingsDialogWindow> settings_window_;
    std::unique_ptr<UpdateService> update_service_;
    std::string last_notified_update_version_;

    EventBus::ScopedSubscription toggle_flyout_sub_;
    EventBus::ScopedSubscription open_with_sub_;
    EventBus::ScopedSubscription uninstall_sub_;
    EventBus::ScopedSubscription visibility_changed_sub_;
    EventBus::ScopedSubscription dismiss_all_sub_;
    EventBus::ScopedSubscription show_osd_sub_;
    EventBus::ScopedSubscription show_notif_sub_;
    EventBus::ScopedSubscription dismiss_notif_sub_;
    EventBus::ScopedSubscription topology_changed_sub_;
    EventBus::ScopedSubscription monitor_occlusion_sub_;
    EventBus::ScopedSubscription workarea_changed_sub_;
    EventBus::ScopedSubscription theme_changed_sub_;
    EventBus::ScopedSubscription system_status_sub_;
    EventBus::ScopedSubscription device_recovered_sub_;
};

} // namespace

std::unique_ptr<IShellModule> CreateFlyoutsModule() {
    return std::make_unique<FlyoutsModuleImpl>();
}

} // namespace liteshell::modules
