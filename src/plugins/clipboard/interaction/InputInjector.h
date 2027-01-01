#pragma once

#include "os/pch.h"
#include "plugins/clipboard/ui/ThemeAndLayout.h"
#include <cstdint>
#include <thread>

namespace liteshell::plugins::clipboard {

inline constexpr int HOTKEY_ID_TAB_NAV = 107;
inline constexpr int HOTKEY_ID_CLEAR_ALL = 108;

class InputInjector {
public:
    InputInjector();
    ~InputInjector();

    InputInjector(const InputInjector&) = delete;
    InputInjector& operator=(const InputInjector&) = delete;

    void Initialize();
    void Shutdown();

    // Registers/unregisters popup-scoped navigation hotkeys
    // (VK_UP, VK_DOWN, VK_RETURN, VK_ESCAPE, VK_DELETE, VK_TAB, 'C')
    bool RegisterPopupHotkeys(HWND popupHwnd);
    void UnregisterPopupHotkeys(HWND popupHwnd = nullptr);

    // Enables/disables scoped WH_MOUSE_LL (+ fallback WH_KEYBOARD_LL) interception ONLY while visible.
    // Immediately unhooks all hooks when visible == false (strictly 0% idle CPU).
    void SetPopupMonitoring(
        HWND popupHwnd,
        bool visible,
        const RECT& windowRect,
        HWND expectedTargetFg = nullptr);
    void SetPopupMonitoring(
        HWND popupHwnd,
        bool visible,
        HWND expectedTargetFg = nullptr);

    // Pauses outside-click dismiss and popup keyboard hooks while DoDragDrop runs.
    void SetDragInProgress(bool dragging) noexcept;

    // Restores focus cleanly to targetHwnd and waits up to maxWaitMs for foreground transition.
    [[nodiscard]] static bool RestoreForegroundTarget(HWND targetHwnd, DWORD maxWaitMs = 120) noexcept;

    // Releases active modifiers and injects Shift+Insert (terminals) or Ctrl+V (standard windows)
    // in a single atomic SendInput call with zero Sleep().
    void SendPasteCommand(HWND targetWindow = nullptr);

    // Polls outside-click/foreground fallback safely on the UI thread (never on WH_*_LL thread).
    static void CheckExternalInteractionFallback();
    static void HandleCaptureStartFallback(HWND capture_hwnd);

private:
    void StartHookThread();
    void StopHookThread();
    static void HookThreadProc();
    static void SyncHooks();

    static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hWinEventHook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD idEventThread,
        DWORD dwmsEventTime);

    std::thread hookThread_;
    HWND registeredHotkeyHwnd_ = nullptr;
    bool popupHotkeysRegistered_ = false;
    bool allHotkeysRegistered_ = false;
};

} // namespace liteshell::plugins::clipboard
