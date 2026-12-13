#include "plugins/clipboard/ClipboardPlugin.h"

#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "plugins/clipboard/ClipboardFlyoutWindow.h"

namespace liteshell::plugins {

namespace {

class ClipboardPluginImpl final : public IShellModule {
public:
    ClipboardPluginImpl() = default;
    ~ClipboardPluginImpl() override {
        Shutdown();
    }

    [[nodiscard]] std::string_view GetModuleId() const noexcept override {
        return "LiteShell.Plugin.Clipboard";
    }

    bool Initialize(const ShellHostContext& ctx) override {
        ctx_ = ctx;
        if (ctx_.configCenter) {
            enabled_ = ctx_.configCenter->GetConfig().clipboard_plugin.enabled;
        }

        // Initializes HWND_MESSAGE clipboard listener & Pinned index immediately so clipboard
        // history is captured from the moment LiteShell starts.
        window_ = std::make_unique<clipboard::ClipboardFlyoutWindow>();
        if (!window_->Initialize(ctx_)) {
            window_.reset();
            return false;
        }
        return true;
    }

    void Start() override {
        if (window_) {
            window_->GetStorage().ScheduleInitialLoad();
        }

        if (!ctx_.eventBus) {
            return;
        }

        toggle_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestToggleFlyoutEvent>(
            [this](const events::RequestToggleFlyoutEvent& ev) {
                if (!window_ || !enabled_) {
                    return;
                }
                if (ev.target == events::FlyoutKind::Clipboard) {
                    window_->Toggle(ev.mode, ev.anchorMonitor);
                }
            });

        visibility_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.isVisible && ev.source != events::FlyoutKind::Clipboard &&
                    window_ && window_->IsVisible()) {
                    window_->HideFlyout(true);
                }
            });

        dismiss_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != events::FlyoutKind::Clipboard &&
                    window_ && window_->IsVisible()) {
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

        config_reloaded_sub_ = ctx_.eventBus->SubscribeScoped<events::ConfigReloadedEvent>(
            [this](const events::ConfigReloadedEvent& ev) {
                OnConfigReloaded(ev.domainMask);
            });
    }

    void OnConfigReloaded(ConfigReloadDomain domainMask) override {
        // Theme/material updates are handled via ThemeAndMaterialChangedEvent.
        if (!HasReloadDomain(domainMask, ConfigReloadDomain::Config) || !ctx_.configCenter) {
            return;
        }
        const auto cfg = ctx_.configCenter->GetConfig().clipboard_plugin;
        enabled_ = cfg.enabled;
        if (window_) {
            window_->ApplyConfig(cfg);
        }
    }

    void TrimResources() override {
        if (window_) {
            window_->TrimResources();
        }
    }

    void Shutdown() noexcept override {
        toggle_sub_.Reset();
        visibility_sub_.Reset();
        dismiss_sub_.Reset();
        theme_sub_.Reset();
        device_lost_sub_.Reset();
        config_reloaded_sub_.Reset();

        if (window_) {
            window_->Shutdown();
            window_.reset();
        }
    }

private:
    ShellHostContext ctx_{};
    bool enabled_{true};
    std::unique_ptr<clipboard::ClipboardFlyoutWindow> window_;

    core::EventBus::ScopedSubscription toggle_sub_;
    core::EventBus::ScopedSubscription visibility_sub_;
    core::EventBus::ScopedSubscription dismiss_sub_;
    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;
    core::EventBus::ScopedSubscription config_reloaded_sub_;
};

} // namespace

std::unique_ptr<IShellModule> CreateClipboardPlugin() {
    return std::make_unique<ClipboardPluginImpl>();
}

} // namespace liteshell::plugins
