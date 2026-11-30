#include "watchdog/EmergencyHotkeys.h"

namespace liteshell::watchdog {

namespace {

constexpr wchar_t kWatchdogHotkeyWindowClass[] = L"LiteShell_Watchdog_EmergencyHotkeyWnd";

[[nodiscard]] std::string_view TrimAscii(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

} // namespace

EmergencyHotkeys::~EmergencyHotkeys() noexcept {
    Shutdown();
}

bool EmergencyHotkeys::ParseRegisterHotKeyChord(
    std::string_view chord_str,
    UINT& out_modifiers,
    UINT& out_vk) noexcept {
    out_modifiers = MOD_NOREPEAT;
    out_vk = 0;

    chord_str = TrimAscii(chord_str);
    if (chord_str.empty()) {
        return false;
    }

    auto set_primary_vk = [&](UINT vk) noexcept -> bool {
        if (vk == 0 || out_vk != 0) {
            return false; // Reject multiple primary keys in one chord
        }
        out_vk = vk;
        return true;
    };

    while (!chord_str.empty()) {
        const size_t plus_pos = chord_str.find('+');
        std::string_view token =
            (plus_pos == std::string_view::npos) ? chord_str : chord_str.substr(0, plus_pos);
        token = TrimAscii(token);

        if (plus_pos == std::string_view::npos) {
            chord_str = {};
        } else {
            chord_str.remove_prefix(plus_pos + 1);
            if (TrimAscii(chord_str).empty()) {
                return false; // Reject trailing '+'
            }
        }

        if (token.empty()) {
            return false;
        }

        if (EqualsIgnoreCase(token, "Ctrl") || EqualsIgnoreCase(token, "Control")) {
            out_modifiers |= MOD_CONTROL;
        } else if (EqualsIgnoreCase(token, "Alt")) {
            out_modifiers |= MOD_ALT;
        } else if (EqualsIgnoreCase(token, "Shift")) {
            out_modifiers |= MOD_SHIFT;
        } else if (EqualsIgnoreCase(token, "Win") || EqualsIgnoreCase(token, "LWin") ||
                   EqualsIgnoreCase(token, "RWin")) {
            out_modifiers |= MOD_WIN;
        } else if (token.size() == 1) {
            const char ch = token[0];
            if (ch >= 'a' && ch <= 'z') {
                if (!set_primary_vk(static_cast<UINT>(ch - 'a' + 'A'))) return false;
            } else if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
                if (!set_primary_vk(static_cast<UINT>(ch))) return false;
            } else {
                return false;
            }
        } else if ((token[0] == 'F' || token[0] == 'f') && token.size() >= 2 && token.size() <= 3) {
            int fn = 0;
            for (size_t i = 1; i < token.size(); ++i) {
                if (token[i] < '0' || token[i] > '9') {
                    return false;
                }
                fn = fn * 10 + (token[i] - '0');
            }
            if (fn >= 1 && fn <= 24) {
                if (!set_primary_vk(static_cast<UINT>(VK_F1 + (fn - 1)))) return false;
            } else {
                return false;
            }
        } else if (EqualsIgnoreCase(token, "Esc") || EqualsIgnoreCase(token, "Escape")) {
            if (!set_primary_vk(VK_ESCAPE)) return false;
        } else if (EqualsIgnoreCase(token, "Space")) {
            if (!set_primary_vk(VK_SPACE)) return false;
        } else if (EqualsIgnoreCase(token, "Tab")) {
            if (!set_primary_vk(VK_TAB)) return false;
        } else if (EqualsIgnoreCase(token, "Enter") || EqualsIgnoreCase(token, "Return")) {
            if (!set_primary_vk(VK_RETURN)) return false;
        } else if (EqualsIgnoreCase(token, "Back") || EqualsIgnoreCase(token, "Backspace")) {
            if (!set_primary_vk(VK_BACK)) return false;
        } else if (EqualsIgnoreCase(token, "Ins") || EqualsIgnoreCase(token, "Insert")) {
            if (!set_primary_vk(VK_INSERT)) return false;
        } else if (EqualsIgnoreCase(token, "Del") || EqualsIgnoreCase(token, "Delete")) {
            if (!set_primary_vk(VK_DELETE)) return false;
        } else if (EqualsIgnoreCase(token, "Home")) {
            if (!set_primary_vk(VK_HOME)) return false;
        } else if (EqualsIgnoreCase(token, "End")) {
            if (!set_primary_vk(VK_END)) return false;
        } else if (EqualsIgnoreCase(token, "PgUp") || EqualsIgnoreCase(token, "PageUp")) {
            if (!set_primary_vk(VK_PRIOR)) return false;
        } else if (EqualsIgnoreCase(token, "PgDn") || EqualsIgnoreCase(token, "PageDown")) {
            if (!set_primary_vk(VK_NEXT)) return false;
        } else if (EqualsIgnoreCase(token, "Up")) {
            if (!set_primary_vk(VK_UP)) return false;
        } else if (EqualsIgnoreCase(token, "Down")) {
            if (!set_primary_vk(VK_DOWN)) return false;
        } else if (EqualsIgnoreCase(token, "Left")) {
            if (!set_primary_vk(VK_LEFT)) return false;
        } else if (EqualsIgnoreCase(token, "Right")) {
            if (!set_primary_vk(VK_RIGHT)) return false;
        } else if (EqualsIgnoreCase(token, "PrintScreen") || EqualsIgnoreCase(token, "PrtSc")) {
            if (!set_primary_vk(VK_SNAPSHOT)) return false;
        } else if (EqualsIgnoreCase(token, "Pause") || EqualsIgnoreCase(token, "Break")) {
            if (!set_primary_vk(VK_PAUSE)) return false;
        } else {
            return false;
        }
    }

    // Emergency rescue hotkeys MUST include at least one modifier key so a malformed
    // single-letter config (e.g. "R") can never hijack normal typing system-wide.
    const UINT active_mods = out_modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN);
    return out_vk != 0 && active_mods != 0;
}

bool EmergencyHotkeys::Initialize(
    std::string_view restart_chord,
    std::string_view fallback_chord) noexcept {
    Shutdown();

    const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &EmergencyHotkeys::MessageWndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kWatchdogHotkeyWindowClass;
    ::RegisterClassExW(&wc);

    message_hwnd_ = ::CreateWindowExW(
        0,
        kWatchdogHotkeyWindowClass,
        L"LiteShell Watchdog Emergency Hotkeys",
        0,
        0,
        0,
        0,
        0,
        HWND_MESSAGE,
        nullptr,
        hinst,
        this);

    if (message_hwnd_ == nullptr) {
        return false;
    }

    // 1. Register Restart Host Hotkey (default: Ctrl+Alt+Shift+R)
    UINT restart_mod = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT restart_vk = 'R';
    if (!ParseRegisterHotKeyChord(restart_chord, restart_mod, restart_vk)) {
        restart_mod = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
        restart_vk = 'R';
    }
    restart_registered_ =
        (::RegisterHotKey(message_hwnd_, kHotkeyIdRestartHost, restart_mod, restart_vk) != FALSE);
    if (!restart_registered_ && (restart_mod != (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT) || restart_vk != 'R')) {
        restart_registered_ = (::RegisterHotKey(
                                   message_hwnd_,
                                   kHotkeyIdRestartHost,
                                   MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
                                   'R') != FALSE);
    }

    // 2. Register Emergency Fallback Hotkey (default: Ctrl+Alt+Shift+E)
    UINT fallback_mod = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
    UINT fallback_vk = 'E';
    if (!ParseRegisterHotKeyChord(fallback_chord, fallback_mod, fallback_vk)) {
        fallback_mod = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT;
        fallback_vk = 'E';
    }
    fallback_registered_ =
        (::RegisterHotKey(message_hwnd_, kHotkeyIdFallbackExplorer, fallback_mod, fallback_vk) != FALSE);
    if (!fallback_registered_ && (fallback_mod != (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT) || fallback_vk != 'E')) {
        fallback_registered_ = (::RegisterHotKey(
                                    message_hwnd_,
                                    kHotkeyIdFallbackExplorer,
                                    MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT,
                                    'E') != FALSE);
    }

    return restart_registered_ || fallback_registered_;
}

void EmergencyHotkeys::Shutdown() noexcept {
    if (message_hwnd_ != nullptr) {
        if (restart_registered_) {
            ::UnregisterHotKey(message_hwnd_, kHotkeyIdRestartHost);
            restart_registered_ = false;
        }
        if (fallback_registered_) {
            ::UnregisterHotKey(message_hwnd_, kHotkeyIdFallbackExplorer);
            fallback_registered_ = false;
        }
        ::DestroyWindow(message_hwnd_);
        message_hwnd_ = nullptr;
    }
    pending_action_ = EmergencyHotkeyAction::None;
}

EmergencyHotkeyAction EmergencyHotkeys::PollPendingAction() noexcept {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_HOTKEY) {
            if (static_cast<int>(msg.wParam) == kHotkeyIdRestartHost) {
                if (pending_action_ != EmergencyHotkeyAction::FallbackToExplorer) {
                    pending_action_ = EmergencyHotkeyAction::RestartHost;
                }
            } else if (static_cast<int>(msg.wParam) == kHotkeyIdFallbackExplorer) {
                pending_action_ = EmergencyHotkeyAction::FallbackToExplorer;
            }
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    const EmergencyHotkeyAction action = pending_action_;
    pending_action_ = EmergencyHotkeyAction::None;
    return action;
}

LRESULT CALLBACK EmergencyHotkeys::MessageWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        if (cs != nullptr && cs->lpCreateParams != nullptr) {
            ::SetWindowLongPtrW(
                hwnd,
                GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* self = reinterpret_cast<EmergencyHotkeys*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self != nullptr && msg == WM_HOTKEY) {
        if (static_cast<int>(wparam) == kHotkeyIdRestartHost) {
            if (self->pending_action_ != EmergencyHotkeyAction::FallbackToExplorer) {
                self->pending_action_ = EmergencyHotkeyAction::RestartHost;
            }
            return 0;
        }
        if (static_cast<int>(wparam) == kHotkeyIdFallbackExplorer) {
            self->pending_action_ = EmergencyHotkeyAction::FallbackToExplorer;
            return 0;
        }
    }

    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace liteshell::watchdog
