#include "plugins/launcher/LauncherPlugin.h"

#include "core/bus/EventBus.h"
#include "plugins/launcher/LauncherFlyoutWindow.h"

namespace liteshell::plugins {

namespace {

class LauncherPluginImpl final : public IShellModule {
public:
    LauncherPluginImpl() = default;
    ~LauncherPluginImpl() override {
        Shutdown();
    }

    std::string_view GetModuleId() const noexcept override {
        return "plugin.launcher";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;
        window_ = std::make_unique<launcher::LauncherFlyoutWindow>(ctx_);
        if (!window_->Initialize()) {
            window_.reset();
            return false;
        }

        if (ctx_.eventBus != nullptr) {
            toggle_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestToggleFlyoutEvent>(
                [this](const events::RequestToggleFlyoutEvent& ev) {
                    if (ev.target != events::FlyoutKind::Launcher || !window_) {
                        return;
                    }
                    switch (ev.mode) {
                        case events::FlyoutToggleMode::CloseOnly:
                            window_->HideFlyout(true);
                            break;
                        case events::FlyoutToggleMode::OpenOnly:
                            window_->ShowFlyout(ev.anchorMonitor, {});
                            break;
                        case events::FlyoutToggleMode::Toggle:
                        default:
                            window_->ToggleFlyout(ev.anchorMonitor);
                            break;
                    }
                });

            dismiss_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
                [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                    if (ev.except == events::FlyoutKind::Launcher || !window_) {
                        return;
                    }
                    window_->HideFlyout(true);
                });

            vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
                [this](const events::FlyoutVisibilityChangedEvent& ev) {
                    if (ev.isVisible && ev.source != events::FlyoutKind::Launcher && window_) {
                        window_->HideFlyout(false);
                    }
                });

            topology_sub_ = ctx_.eventBus->SubscribeScoped<events::DisplayTopologyChangedEvent>(
                [this](const events::DisplayTopologyChangedEvent&) {
                    if (window_ && window_->IsVisible()) {
                        window_->HideFlyout(true);
                    }
                });

            theme_sub_ = ctx_.eventBus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
                [this](const events::ThemeAndMaterialChangedEvent& ev) {
                    if (!ev.materialChanged && !ev.uiPaletteChanged) {
                        return;
                    }
                    if (window_) {
                        window_->OnThemeChanged();
                    }
                });

            device_lost_sub_ = ctx_.eventBus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
                [this](const events::D2DDeviceLostRecoveredEvent&) {
                    if (window_) {
                        window_->OnDeviceLostRecovered();
                    }
                });
        }

        return true;
    }

    void Start() override {}

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        if (!window_) {
            return;
        }
        if (HasReloadDomain(domainMask, ConfigReloadDomain::Config)) {
            window_->ReloadConfig();
        }
        if (HasReloadDomain(domainMask, ConfigReloadDomain::Pinned)) {
            window_->OnPinnedConfigChanged();
        }
        // Theme/material updates are handled via ThemeAndMaterialChangedEvent with
        // materialChanged / uiPaletteChanged gating (avoids backdrop flicker on wallpaper edits).
    }

    void TrimResources() override {
        if (window_) {
            window_->TrimResources();
        }
    }

    void Shutdown() noexcept override {
        toggle_sub_.Reset();
        dismiss_sub_.Reset();
        vis_sub_.Reset();
        topology_sub_.Reset();
        theme_sub_.Reset();
        device_lost_sub_.Reset();
        if (window_) {
            window_->Shutdown();
            window_.reset();
        }
        ctx_ = {};
    }

private:
    ShellHostContext ctx_{};
    std::unique_ptr<launcher::LauncherFlyoutWindow> window_;
    core::EventBus::ScopedSubscription toggle_sub_;
    core::EventBus::ScopedSubscription dismiss_sub_;
    core::EventBus::ScopedSubscription vis_sub_;
    core::EventBus::ScopedSubscription topology_sub_;
    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;
};

} // namespace

std::unique_ptr<IShellModule> CreateLauncherPlugin() {
    return std::make_unique<LauncherPluginImpl>();
}

} // namespace liteshell::plugins
