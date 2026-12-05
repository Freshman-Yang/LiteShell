#pragma once

#include "os/pch.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"

#include <string>
#include <vector>

namespace liteshell::ui {

// ============================================================================
// Shared LiteShell Win11 Fluent Modal Message Dialog
// - Replaces legacy Win32 MessageBoxW / TaskDialogIndirect popups across Host.
// - Ephemeral lifecycle: creates HWND + DirectComposition SwapChainSurface on
//   demand and releases all GPU/DComp resources immediately on close.
// - Thread-safe: runs a nested Win32 modal loop when called on the UI thread,
//   or marshals synchronously via EventBus when invoked from STA/MTA workers.
// ============================================================================

struct MessageDialogServices {
    core::RenderEngine* render_engine = nullptr;
    core::BrushAndFontCache* brush_cache = nullptr;
    core::ThemeManager* theme_manager = nullptr;
    core::EventBus* event_bus = nullptr;
};

enum class MessageDialogTone : uint8_t {
    Info = 0,
    Warning,
    Danger,
    Question,
};

enum class MessageDialogButtonStyle : uint8_t {
    Secondary = 0,
    Primary,
    Danger,
};

struct MessageDialogButton {
    int id = 0;
    std::wstring label;
    MessageDialogButtonStyle style = MessageDialogButtonStyle::Secondary;
};

struct MessageDialogRequest {
    HWND owner_hwnd = nullptr;
    MessageDialogTone tone = MessageDialogTone::Info;
    core::FluentIconGlyph custom_icon = core::FluentIconGlyph::None;
    std::wstring title;
    std::wstring subtitle;       // Optional SemiBold lead line above main message
    std::wstring message;        // Main wrapped body text
    std::wstring detail_box;     // Optional recessed card (path / UNC / item metadata)
    bool detail_monospace = false;
    std::wstring checkbox_label; // Optional checkbox (e.g., "Do not show again")
    bool checkbox_initial = false;
    std::vector<MessageDialogButton> buttons; // Ordered left-to-right in footer
    int default_button_id = 0;   // Focused initially & invoked on Enter
    int cancel_button_id = 0;    // Invoked on Esc / Close button / WM_CLOSE
};

struct MessageDialogResult {
    int button_id = 0;
    bool checkbox_checked = false;
};

class MessageDialogWindow {
public:
    static void InitializeShared(const MessageDialogServices& services) noexcept;
    static void ShutdownShared() noexcept;
    [[nodiscard]] static bool IsInitialized() noexcept;

    [[nodiscard]] static MessageDialogResult ShowModal(const MessageDialogRequest& request);
};

} // namespace liteshell::ui
