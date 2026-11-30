#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/render/RenderEngine.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "ui/controls/PopupMenuWindow.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::shell_view {

enum class ShellExtensionKind : uint8_t {
    StaticVerb = 0,
    MsixExplorerCommand = 1,
    ClassicComHandler = 2,
};

enum class ShellExtensionScope : uint32_t {
    None                = 0,
    File                = 1u << 0,
    Directory           = 1u << 1,
    DirectoryBackground = 1u << 2,
    DesktopBackground   = 1u << 3,
    Drive               = 1u << 4,
};

[[nodiscard]] constexpr uint32_t operator|(ShellExtensionScope a, ShellExtensionScope b) noexcept {
    return static_cast<uint32_t>(a) | static_cast<uint32_t>(b);
}

[[nodiscard]] constexpr uint32_t operator|(uint32_t a, ShellExtensionScope b) noexcept {
    return a | static_cast<uint32_t>(b);
}

[[nodiscard]] constexpr bool HasScope(uint32_t mask, ShellExtensionScope flag) noexcept {
    return (mask & static_cast<uint32_t>(flag)) != 0;
}

struct ShellContextExtensionDescriptor {
    std::wstring id;            // Stable canonical ID persisted in blocked_context_menu_clsids
    std::wstring display_name;  // Human-readable label shown in Settings
    std::wstring source_detail; // Compact Autoruns-style subtitle (kind + scopes + target)
    ShellExtensionKind kind{ShellExtensionKind::StaticVerb};
    uint32_t scope_mask{0};
};

struct ShellExtensionQueryContext {
    std::vector<std::wstring> paths; // Clean physical paths (or {folder} for background)
    bool is_background{false};
    bool is_desktop_background{false};
    bool is_drive_root{false};
    bool all_directories{false};
    bool all_files{false};
    bool shift_held{false};
    HWND owner_hwnd{nullptr};
    core::RenderEngine* render_engine{nullptr};
    core::EventBus* event_bus{nullptr};
    DesktopNamespaceModel* desktop_model{nullptr};
    std::function<void()> on_refresh_cb;
    core::FileManagerConfig config{};
};

class ShellContextExtensionManager {
public:
    static ShellContextExtensionManager& Instance();

    ShellContextExtensionManager(const ShellContextExtensionManager&) = delete;
    ShellContextExtensionManager& operator=(const ShellContextExtensionManager&) = delete;

    // Returns discovered third-party context menu extensions (pure metadata scan, zero DLL load).
    [[nodiscard]] std::vector<ShellContextExtensionDescriptor> GetCatalogSnapshot(bool force_rescan = false);

    // Invalidates and rescans the extension catalog.
    void RefreshCatalog();

    // Pre-warms catalog metadata scan and STA COM thread on a background thread at startup.
    void Prewarm();

    // Stops the background STA thread and invalidates pending host callbacks before host teardown.
    static void ShutdownIfInitialized() noexcept;

    // Queries enabled extensions applicable to ctx and returns native Fluent PopupMenuItems.
    [[nodiscard]] std::vector<ui::PopupMenuItem> QueryMenuItems(const ShellExtensionQueryContext& ctx);

    // Non-destructive blocklist helpers backed by FileManagerConfig::blocked_context_menu_clsids.
    [[nodiscard]] static bool IsExtensionBlocked(
        const std::vector<std::wstring>& blocked_ids,
        std::wstring_view ext_id) noexcept;

    static void SetExtensionBlocked(
        std::vector<std::wstring>& blocked_ids,
        std::wstring_view ext_id,
        bool blocked);

private:
    ShellContextExtensionManager();
    ~ShellContextExtensionManager();

    struct Impl;
    Impl* impl_{nullptr};
};

} // namespace liteshell::shell_view
