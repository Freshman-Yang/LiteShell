#pragma once

#include <cstdint>
#include <memory>
#include <string_view>
#include "common/Types.h"

namespace liteshell {

// 下层核心服务前向声明（具体方法由各层各自头文件定义，此处严禁展开）
namespace os {
class WorkAreaManager;
class ShellHooks;
class InputHookThread;
class LunarCalendarService;
class RadioNetworkService;
class BluetoothService;
class AudioEndpointService;
class DisplayBrightnessService;
class NightLightService;
class KeepAwakeService;
class CastService;
class NotificationListenerService;
class PrivacyAccessService;
} // namespace os

namespace core {
class RenderEngine;
class BrushAndFontCache;
class TextureResourcePool;
class ThreadPool;
class ConfigCenter;
class ThemeManager;
class EventBus;
} // namespace core

namespace shell_view {
class AppCatalogBridge;
class DesktopNamespaceModel;
class IconExtractionPipeline;
class PinnedItemsManager;
class NativeContextMenuHost;
class FileOperationEngine;
class OleDragDropEngine;
class InlineRenameController;
} // namespace shell_view

enum class ConfigReloadDomain : uint32_t {
    None    = 0,
    Config  = 1u << 0, // config.toml 变更
    Theme   = 1u << 1, // theme.toml 或系统深浅色/强调色变更
    Pinned  = 1u << 2, // pinned.toml 变更
    Hotkeys = 1u << 3  // hotkeys.toml 变更
};

[[nodiscard]] constexpr ConfigReloadDomain operator|(
    ConfigReloadDomain lhs, ConfigReloadDomain rhs) noexcept {
    return static_cast<ConfigReloadDomain>(
        static_cast<uint32_t>(lhs) | static_cast<uint32_t>(rhs));
}

[[nodiscard]] constexpr ConfigReloadDomain operator&(
    ConfigReloadDomain lhs, ConfigReloadDomain rhs) noexcept {
    return static_cast<ConfigReloadDomain>(
        static_cast<uint32_t>(lhs) & static_cast<uint32_t>(rhs));
}

constexpr ConfigReloadDomain& operator|=(
    ConfigReloadDomain& lhs, ConfigReloadDomain rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

[[nodiscard]] constexpr bool HasReloadDomain(
    ConfigReloadDomain mask, ConfigReloadDomain flag) noexcept {
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(flag)) != 0;
}

struct ShellHostContext {
    core::EventBus*                       eventBus{nullptr};
    core::ConfigCenter*                   configCenter{nullptr};
    core::ThemeManager*                   themeManager{nullptr};
    core::ThreadPool*                     threadPool{nullptr};
    core::RenderEngine*                   renderEngine{nullptr};
    core::BrushAndFontCache*              brushFontCache{nullptr};
    core::TextureResourcePool*            texturePool{nullptr};
    os::WorkAreaManager*                  workAreaMgr{nullptr};
    os::ShellHooks*                       shellHooks{nullptr};
    os::InputHookThread*                  inputHook{nullptr};
    os::LunarCalendarService*             lunarService{nullptr};
    os::RadioNetworkService*              radioService{nullptr};
    os::BluetoothService*                 bluetoothService{nullptr};
    os::AudioEndpointService*             audioService{nullptr};
    os::DisplayBrightnessService*         brightnessService{nullptr};
    os::NightLightService*                nightLightService{nullptr};
    os::KeepAwakeService*                 keepAwakeService{nullptr};
    os::CastService*                      castService{nullptr};
    os::NotificationListenerService*      notificationService{nullptr};
    os::PrivacyAccessService*             privacyService{nullptr};
    shell_view::DesktopNamespaceModel*    desktopModel{nullptr};
    shell_view::IconExtractionPipeline*   iconPipeline{nullptr};
    shell_view::PinnedItemsManager*       pinnedMgr{nullptr};
    shell_view::NativeContextMenuHost*    contextMenuHost{nullptr};
    shell_view::FileOperationEngine*      fileOpEngine{nullptr};
    shell_view::AppCatalogBridge*         appCatalog{nullptr};
};

class IShellModule {
public:
    virtual ~IShellModule() = default;
    virtual std::string_view GetModuleId() const noexcept = 0;
    virtual bool Initialize(const ShellHostContext& ctx) = 0;         // 绑定上下文、订阅 EventBus（严禁耗时阻塞）
    virtual void Start() = 0;                                         // 创建常驻宿主窗口或启动后台监听
    virtual void OnConfigReloaded(ConfigReloadDomain domainMask) = 0; // 响应 TOML 配置或主题热重载
    virtual void TrimResources() = 0;                                 // 面板收起/窗口全关时裁剪非必要纹理与缓存
    virtual void PrepareForRestart() noexcept {}                      // 优雅重启（如 Ctrl+Alt+Shift+R）前保存瞬态快照
    virtual void Shutdown() noexcept = 0;                             // 进程退出前按逆序安全卸载并持久化防抖状态
};

using IPlugin = IShellModule;

} // namespace liteshell
