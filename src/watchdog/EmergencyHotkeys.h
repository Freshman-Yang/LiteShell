#pragma once

#include <windows.h>
#include <cstdint>
#include <string_view>

namespace liteshell::watchdog {

// ============================================================================
// 3.7.2 & 3.7.5 Kernel-Level Emergency Rescue Hotkeys (RegisterHotKey)
// - Ctrl + Alt + Shift + R: Force restart LiteShell.Host.exe
// - Ctrl + Alt + Shift + E: Emergency circuit-breaker fallback to explorer.exe
// ============================================================================

enum class EmergencyHotkeyAction : uint8_t {
    None = 0,
    RestartHost = 1,        // Ctrl+Alt+Shift+R
    FallbackToExplorer = 2, // Ctrl+Alt+Shift+E
};

class EmergencyHotkeys {
public:
    static inline constexpr int kHotkeyIdRestartHost = 0x4C5301;
    static inline constexpr int kHotkeyIdFallbackExplorer = 0x4C5302;

    EmergencyHotkeys() noexcept = default;
    ~EmergencyHotkeys() noexcept;

    EmergencyHotkeys(const EmergencyHotkeys&) = delete;
    EmergencyHotkeys& operator=(const EmergencyHotkeys&) = delete;

    // Creates a message-only window and registers kernel-level hotkeys via RegisterHotKey.
    // Optionally reads custom watchdog_restart_host / watchdog_fallback_explorer chords
    // from hotkeys.toml, falling back to Ctrl+Alt+Shift+R and Ctrl+Alt+Shift+E.
    bool Initialize(
        std::string_view restart_chord = "Ctrl+Alt+Shift+R",
        std::string_view fallback_chord = "Ctrl+Alt+Shift+E") noexcept;

    void Shutdown() noexcept;

    // Pumps pending thread/window messages and returns any triggered emergency action.
    [[nodiscard]] EmergencyHotkeyAction PollPendingAction() noexcept;

    [[nodiscard]] HWND GetMessageWindow() const noexcept { return message_hwnd_; }

    // Parses a chord string like "Ctrl+Alt+Shift+R" into Win32 RegisterHotKey fsModifiers and vk.
    [[nodiscard]] static bool ParseRegisterHotKeyChord(
        std::string_view chord_str,
        UINT& out_modifiers,
        UINT& out_vk) noexcept;

private:
    static LRESULT CALLBACK MessageWndProc(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

    HWND message_hwnd_{nullptr};
    EmergencyHotkeyAction pending_action_{EmergencyHotkeyAction::None};
    bool restart_registered_{false};
    bool fallback_registered_{false};
};

} // namespace liteshell::watchdog
