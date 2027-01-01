#include "plugins/clipboard/interaction/InputInjector.h"

#include "os/input/InputHookThread.h"
#include "os/system/UiAccessClient.h"
#include <atomic>
#include <cwctype>
#include <string_view>
#include <vector>

namespace liteshell::plugins::clipboard {

namespace {

constexpr UINT WM_SYNC_HOOKS = WM_USER + 200;
constexpr UINT_PTR kWatchdogTimerId = 1;
constexpr UINT_PTR kRehookTimerId = 2;

std::atomic<HWND> g_popupHwnd{ nullptr };
std::atomic<bool> g_isPopupVisible{ false };
std::atomic<bool> g_isDragInProgress{ false };
std::atomic<bool> g_isInternalMouseDown{ false };
std::atomic<bool> g_force_rehook_mouse{ false };
std::atomic<bool> g_need_keyboard_hook{ false };
std::atomic<LONG> g_popupLeft{ 0 };
std::atomic<LONG> g_popupTop{ 0 };
std::atomic<LONG> g_popupRight{ 0 };
std::atomic<LONG> g_popupBottom{ 0 };
std::atomic<HWND> g_initialForegroundHwnd{ nullptr };
std::atomic<ULONGLONG> g_popupShownTick{ 0 };
std::atomic<DWORD> g_hookThreadId{ 0 };
std::atomic<uint64_t> g_syncReqSeq{ 0 };
std::atomic<uint64_t> g_syncAckSeq{ 0 };

HHOOK g_mouseHook = nullptr;
HHOOK g_keyboardHook = nullptr;
HWINEVENTHOOK g_winEventHook = nullptr;
UINT_PTR g_watchdogTimer = 0;
UINT_PTR g_rehookTimer = 0;

bool IsPointInsidePopup(HWND popupHwnd, POINT pt) noexcept {
    RECT rc{};
    if (popupHwnd && ::GetWindowRect(popupHwnd, &rc) && (rc.right > rc.left) && (rc.bottom > rc.top)) {
        return ::PtInRect(&rc, pt) != FALSE;
    }
    rc.left = g_popupLeft.load(std::memory_order_acquire);
    rc.top = g_popupTop.load(std::memory_order_acquire);
    rc.right = g_popupRight.load(std::memory_order_acquire);
    rc.bottom = g_popupBottom.load(std::memory_order_acquire);
    if (rc.right > rc.left && rc.bottom > rc.top) {
        return ::PtInRect(&rc, pt) != FALSE;
    }
    return false;
}

bool IsPopupThreadCaptured(HWND popupHwnd) noexcept {
    if (!popupHwnd) {
        return false;
    }
    const DWORD tid = ::GetWindowThreadProcessId(popupHwnd, nullptr);
    if (tid == 0) {
        return false;
    }
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (::GetGUIThreadInfo(tid, &gti)) {
        return gti.hwndCapture == popupHwnd;
    }
    return false;
}

INPUT MakeKeyInput(WORD vk, bool keyUp, bool extended = false) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (keyUp ? KEYEVENTF_KEYUP : 0) | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
    in.ki.dwExtraInfo = ::liteshell::kInputInjectionSignature;
    return in;
}

bool IsKeyDownLocal(int vk) noexcept {
    return (::GetAsyncKeyState(vk) & 0x8000) != 0;
}

bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

bool IsTerminalTargetWindow(HWND hwnd) noexcept {
    if (!hwnd) {
        return false;
    }
    wchar_t className[128]{};
    if (::GetClassNameW(hwnd, className, 128) <= 0) {
        return false;
    }
    const std::wstring_view cls(className);
    return cls == L"ConsoleWindowClass" ||
           cls == L"VirtualConsoleClass" ||
           ContainsCaseInsensitive(cls, L"mintty") ||
           ContainsCaseInsensitive(cls, L"PuTTY") ||
           ContainsCaseInsensitive(cls, L"KiTTY") ||
           ContainsCaseInsensitive(cls, L"Alacritty") ||
           ContainsCaseInsensitive(cls, L"org.wezfurlong.wezterm") ||
           ContainsCaseInsensitive(cls, L"TMobaXterm");
}

} // namespace

InputInjector::InputInjector() = default;

InputInjector::~InputInjector() {
    Shutdown();
}

void InputInjector::Initialize() {
    StartHookThread();
}

void InputInjector::Shutdown() {
    SetPopupMonitoring(nullptr, false, nullptr);
    StopHookThread();
}

bool InputInjector::RegisterPopupHotkeys(HWND popupHwnd) {
    if (!popupHwnd) {
        return false;
    }
    if (popupHotkeysRegistered_ && registeredHotkeyHwnd_ == popupHwnd) {
        return allHotkeysRegistered_;
    }
    if (popupHotkeysRegistered_ && registeredHotkeyHwnd_ != nullptr) {
        UnregisterPopupHotkeys(registeredHotkeyHwnd_);
    }

    bool all_hotkeys_registered = true;
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_UP, 0, VK_UP)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_DOWN, 0, VK_DOWN)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_ENTER, MOD_NOREPEAT, VK_RETURN)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_SHIFT_ENTER, MOD_SHIFT | MOD_NOREPEAT, VK_RETURN)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_ESC, MOD_NOREPEAT, VK_ESCAPE)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_DELETE, 0, VK_DELETE)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_TAB_NAV, 0, VK_TAB)) {
        all_hotkeys_registered = false;
    }
    if (!::RegisterHotKey(popupHwnd, HOTKEY_ID_CLEAR_ALL, MOD_NOREPEAT, 'C')) {
        all_hotkeys_registered = false;
    }

    registeredHotkeyHwnd_ = popupHwnd;
    popupHotkeysRegistered_ = true;
    allHotkeysRegistered_ = all_hotkeys_registered;
    g_need_keyboard_hook.store(!all_hotkeys_registered, std::memory_order_release);
    return all_hotkeys_registered;
}

void InputInjector::UnregisterPopupHotkeys(HWND popupHwnd) {
    if (!popupHotkeysRegistered_) {
        g_need_keyboard_hook.store(false, std::memory_order_release);
        return;
    }

    const HWND targetHwnd = popupHwnd ? popupHwnd : registeredHotkeyHwnd_;
    if (targetHwnd) {
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_UP);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_DOWN);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_ENTER);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_SHIFT_ENTER);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_ESC);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_DELETE);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_TAB_NAV);
        ::UnregisterHotKey(targetHwnd, HOTKEY_ID_CLEAR_ALL);
    }

    registeredHotkeyHwnd_ = nullptr;
    popupHotkeysRegistered_ = false;
    allHotkeysRegistered_ = false;
    g_need_keyboard_hook.store(false, std::memory_order_release);
}

void InputInjector::SetDragInProgress(bool dragging) noexcept {
    const bool wasDragging = g_isDragInProgress.exchange(dragging, std::memory_order_acq_rel);
    if (dragging) {
        g_isInternalMouseDown.store(false, std::memory_order_release);
    } else if (wasDragging && g_isPopupVisible.load(std::memory_order_acquire)) {
        g_isInternalMouseDown.store(false, std::memory_order_release);
        g_popupShownTick.store(::GetTickCount64(), std::memory_order_release);
        g_force_rehook_mouse.store(true, std::memory_order_release);
        const DWORD tid = g_hookThreadId.load(std::memory_order_acquire);
        if (tid != 0) {
            g_syncReqSeq.fetch_add(1, std::memory_order_acq_rel);
            ::PostThreadMessageW(tid, WM_SYNC_HOOKS, 0, 0);
        }
    }
}

void InputInjector::SetPopupMonitoring(
    HWND popupHwnd,
    bool visible,
    const RECT& windowRect,
    HWND expectedTargetFg) {
    if (visible && popupHwnd != nullptr) {
        StartHookThread();
        const bool all_hotkeys_registered = RegisterPopupHotkeys(popupHwnd);
        g_need_keyboard_hook.store(!all_hotkeys_registered, std::memory_order_release);
        g_popupLeft.store(windowRect.left, std::memory_order_release);
        g_popupTop.store(windowRect.top, std::memory_order_release);
        g_popupRight.store(windowRect.right, std::memory_order_release);
        g_popupBottom.store(windowRect.bottom, std::memory_order_release);
        g_popupHwnd.store(popupHwnd, std::memory_order_release);
        g_isDragInProgress.store(false, std::memory_order_release);
        g_isInternalMouseDown.store(false, std::memory_order_release);
        const HWND fg = (expectedTargetFg && ::IsWindow(expectedTargetFg))
            ? expectedTargetFg
            : ::GetForegroundWindow();
        g_initialForegroundHwnd.store(fg, std::memory_order_release);
        g_popupShownTick.store(::GetTickCount64(), std::memory_order_release);
        g_force_rehook_mouse.store(true, std::memory_order_release);
        g_isPopupVisible.store(true, std::memory_order_release);
    } else {
        UnregisterPopupHotkeys(popupHwnd);
        g_isPopupVisible.store(false, std::memory_order_release);
        g_need_keyboard_hook.store(false, std::memory_order_release);
        g_force_rehook_mouse.store(false, std::memory_order_release);
        g_isDragInProgress.store(false, std::memory_order_release);
        g_isInternalMouseDown.store(false, std::memory_order_release);
        g_initialForegroundHwnd.store(nullptr, std::memory_order_release);
        g_popupHwnd.store(nullptr, std::memory_order_release);
        g_popupLeft.store(0, std::memory_order_release);
        g_popupTop.store(0, std::memory_order_release);
        g_popupRight.store(0, std::memory_order_release);
        g_popupBottom.store(0, std::memory_order_release);
    }

    const DWORD tid = g_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0) {
        const uint64_t req = g_syncReqSeq.fetch_add(1, std::memory_order_acq_rel) + 1;
        ::PostThreadMessageW(tid, WM_SYNC_HOOKS, 0, 0);

        const ULONGLONG waitStart = ::GetTickCount64();
        while (g_syncAckSeq.load(std::memory_order_acquire) < req) {
            if ((::GetTickCount64() - waitStart) > 40) {
                break;
            }
            ::SwitchToThread();
        }
    }
}

void InputInjector::SetPopupMonitoring(HWND popupHwnd, bool visible, HWND expectedTargetFg) {
    RECT rc{};
    if (visible && popupHwnd != nullptr) {
        (void)::GetWindowRect(popupHwnd, &rc);
    }
    SetPopupMonitoring(popupHwnd, visible, rc, expectedTargetFg);
}

void InputInjector::StartHookThread() {
    if (hookThread_.joinable()) {
        return;
    }

    hookThread_ = std::thread(&InputInjector::HookThreadProc);

    const ULONGLONG start = ::GetTickCount64();
    uint32_t spin = 0;
    while (g_hookThreadId.load(std::memory_order_acquire) == 0) {
        if ((::GetTickCount64() - start) > 500) {
            break;
        }
        if (++spin < 64) {
            if (!::SwitchToThread()) {
                ::YieldProcessor();
            }
        } else {
            ::Sleep(1);
        }
    }
}

void InputInjector::StopHookThread() {
    const DWORD tid = g_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0) {
        g_isPopupVisible.store(false, std::memory_order_release);
        ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (hookThread_.joinable()) {
        hookThread_.join();
    }
    g_hookThreadId.store(0, std::memory_order_release);
}

void InputInjector::SyncHooks() {
    const bool shouldHook = g_isPopupVisible.load(std::memory_order_acquire) &&
                            (g_popupHwnd.load(std::memory_order_acquire) != nullptr);

    if (shouldHook) {
        HINSTANCE hMod = ::GetModuleHandleW(nullptr);
        if (g_force_rehook_mouse.exchange(false, std::memory_order_acq_rel) && g_mouseHook) {
            ::UnhookWindowsHookEx(g_mouseHook);
            g_mouseHook = nullptr;
        }
        if (!g_mouseHook) {
            g_mouseHook = ::SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hMod, 0);
        }
        if (g_need_keyboard_hook.load(std::memory_order_acquire)) {
            if (!g_keyboardHook) {
                g_keyboardHook = ::SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hMod, 0);
            }
        } else if (g_keyboardHook) {
            ::UnhookWindowsHookEx(g_keyboardHook);
            g_keyboardHook = nullptr;
        }
        if (!g_winEventHook) {
            g_winEventHook = ::SetWinEventHook(
                EVENT_SYSTEM_FOREGROUND,
                EVENT_SYSTEM_CAPTURESTART,
                nullptr,
                WinEventProc,
                0,
                0,
                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        }
        if (g_watchdogTimer == 0) {
            g_watchdogTimer = ::SetTimer(nullptr, kWatchdogTimerId, 50, nullptr);
        }
        if (g_rehookTimer == 0) {
            g_rehookTimer = ::SetTimer(nullptr, kRehookTimerId, 250, nullptr);
        }
    } else {
        if (g_rehookTimer != 0) {
            ::KillTimer(nullptr, g_rehookTimer);
            g_rehookTimer = 0;
        }
        if (g_watchdogTimer != 0) {
            ::KillTimer(nullptr, g_watchdogTimer);
            g_watchdogTimer = 0;
        }
        if (g_winEventHook) {
            ::UnhookWinEvent(g_winEventHook);
            g_winEventHook = nullptr;
        }
        if (g_keyboardHook) {
            ::UnhookWindowsHookEx(g_keyboardHook);
            g_keyboardHook = nullptr;
        }
        if (g_mouseHook) {
            ::UnhookWindowsHookEx(g_mouseHook);
            g_mouseHook = nullptr;
        }
    }
}

void InputInjector::CheckExternalInteractionFallback() {
    if (!g_isPopupVisible.load(std::memory_order_acquire)) {
        return;
    }
    if (g_isDragInProgress.load(std::memory_order_acquire)) {
        return;
    }

    const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);
    if (!popupHwnd) {
        return;
    }

    if ((::GetTickCount64() - g_popupShownTick.load(std::memory_order_acquire)) < 150) {
        return;
    }

    const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
    const bool any_mouse_down =
        (input_mask & liteshell::uiaccess::AsyncInputBit::kAllMouseMask) != 0;
    if (!any_mouse_down) {
        g_isInternalMouseDown.store(false, std::memory_order_release);
    }

    const HWND initialFg = g_initialForegroundHwnd.load(std::memory_order_acquire);
    const HWND curFg = ::GetForegroundWindow();
    if (curFg != nullptr && curFg != popupHwnd && initialFg != nullptr && curFg != initialFg) {
        ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
        return;
    }

    if (any_mouse_down) {
        if (g_isInternalMouseDown.load(std::memory_order_acquire) || IsPopupThreadCaptured(popupHwnd)) {
            return;
        }
        POINT pt{};
        if (::GetCursorPos(&pt) && !IsPointInsidePopup(popupHwnd, pt)) {
            ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
        }
    }
}

void InputInjector::HandleCaptureStartFallback(HWND capture_hwnd) {
    if (!g_isPopupVisible.load(std::memory_order_acquire) ||
        g_isDragInProgress.load(std::memory_order_acquire)) {
        return;
    }

    const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);
    if (!popupHwnd || capture_hwnd == popupHwnd) {
        return;
    }

    if ((::GetTickCount64() - g_popupShownTick.load(std::memory_order_acquire)) < 150) {
        return;
    }

    // Ignore programmatic / non-click SetCapture() from apps like Excel (XLMAIN)
    // when no mouse button is actually pressed.
    const bool anyMouseBtnDown =
        (os::uiaccess::QueryAsyncInputMaskWithFallback() &
         liteshell::uiaccess::AsyncInputBit::kAllMouseMask) != 0;
    if (anyMouseBtnDown &&
        !g_isInternalMouseDown.load(std::memory_order_acquire) &&
        !IsPopupThreadCaptured(popupHwnd)) {
        POINT pt{};
        if (::GetCursorPos(&pt) && !IsPointInsidePopup(popupHwnd, pt)) {
            ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
        }
    }
}

void InputInjector::HookThreadProc() {
    MSG msg{};
    ::PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    g_hookThreadId.store(::GetCurrentThreadId(), std::memory_order_release);
    SyncHooks();
    g_syncAckSeq.store(g_syncReqSeq.load(std::memory_order_acquire), std::memory_order_release);

    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_SYNC_HOOKS) {
            const uint64_t req = g_syncReqSeq.load(std::memory_order_acquire);
            SyncHooks();
            g_syncAckSeq.store(req, std::memory_order_release);
            continue;
        }
        if (msg.message == WM_TIMER) {
            if (msg.wParam == g_rehookTimer &&
                g_isPopupVisible.load(std::memory_order_acquire) &&
                !g_isDragInProgress.load(std::memory_order_acquire) &&
                !g_isInternalMouseDown.load(std::memory_order_acquire)) {
                HINSTANCE hMod = ::GetModuleHandleW(nullptr);
                if (g_mouseHook) {
                    ::UnhookWindowsHookEx(g_mouseHook);
                }
                g_mouseHook = ::SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hMod, 0);
            }
            if (g_isPopupVisible.load(std::memory_order_acquire) &&
                !g_isDragInProgress.load(std::memory_order_acquire)) {
                const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);
                if (popupHwnd != nullptr) {
                    ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_FALLBACK, 0, 0);
                }
            }
            continue;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    g_isPopupVisible.store(false, std::memory_order_release);
    SyncHooks();
    g_syncAckSeq.store(g_syncReqSeq.load(std::memory_order_acquire), std::memory_order_release);
}

void CALLBACK InputInjector::WinEventProc(
    HWINEVENTHOOK /*hWinEventHook*/,
    DWORD event,
    HWND hwnd,
    LONG /*idObject*/,
    LONG /*idChild*/,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/) {
    if (!g_isPopupVisible.load(std::memory_order_acquire) ||
        g_isDragInProgress.load(std::memory_order_acquire)) {
        return;
    }

    const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);
    if (!popupHwnd) {
        return;
    }

    if ((::GetTickCount64() - g_popupShownTick.load(std::memory_order_acquire)) < 150) {
        return;
    }

    if (event == EVENT_SYSTEM_FOREGROUND) {
        const HWND initialFg = g_initialForegroundHwnd.load(std::memory_order_acquire);
        const HWND fg = hwnd ? hwnd : ::GetForegroundWindow();
        if (fg != nullptr && fg != popupHwnd && fg != initialFg) {
            ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
        }
    } else if (event == EVENT_SYSTEM_MENUPOPUPSTART) {
        ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
    } else if (event == EVENT_SYSTEM_CAPTURESTART) {
        if (hwnd != popupHwnd &&
            !g_isInternalMouseDown.load(std::memory_order_acquire) &&
            !IsPopupThreadCaptured(popupHwnd)) {
            ::PostMessageW(
                popupHwnd,
                WM_APP_EXTERNAL_FALLBACK,
                1,
                reinterpret_cast<LPARAM>(hwnd));
        }
    }
}

LRESULT CALLBACK InputInjector::LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION &&
        g_isPopupVisible.load(std::memory_order_acquire) &&
        !g_isDragInProgress.load(std::memory_order_acquire)) {
        const auto* mouseInfo = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);

        if (mouseInfo && popupHwnd) {
            if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
                wParam == WM_MBUTTONDOWN || wParam == WM_XBUTTONDOWN ||
                wParam == WM_NCLBUTTONDOWN || wParam == WM_NCRBUTTONDOWN ||
                wParam == WM_NCMBUTTONDOWN || wParam == WM_NCXBUTTONDOWN) {
                if (IsPointInsidePopup(popupHwnd, mouseInfo->pt)) {
                    g_isInternalMouseDown.store(true, std::memory_order_release);
                } else {
                    g_isInternalMouseDown.store(false, std::memory_order_release);
                    ::PostMessageW(popupHwnd, WM_APP_EXTERNAL_CLICK, 0, 0);
                }
            } else if (wParam == WM_LBUTTONUP || wParam == WM_RBUTTONUP ||
                       wParam == WM_MBUTTONUP || wParam == WM_XBUTTONUP) {
                g_isInternalMouseDown.store(false, std::memory_order_release);
            } else if (wParam == WM_MOUSEWHEEL) {
                if (IsPointInsidePopup(popupHwnd, mouseInfo->pt)) {
                    const short wheelDelta = static_cast<short>(HIWORD(mouseInfo->mouseData));
                    const LPARAM packedPt = MAKELPARAM(
                        static_cast<short>(mouseInfo->pt.x),
                        static_cast<short>(mouseInfo->pt.y));
                    ::PostMessageW(
                        popupHwnd,
                        WM_APP_MOUSE_WHEEL,
                        MAKEWPARAM(0, wheelDelta),
                        packedPt);
                    return 1;
                }
            }
        }
    }

    return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK InputInjector::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION &&
        g_isPopupVisible.load(std::memory_order_acquire) &&
        !g_isDragInProgress.load(std::memory_order_acquire)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const HWND popupHwnd = g_popupHwnd.load(std::memory_order_acquire);

        if (kb && popupHwnd &&
            (kb->flags & LLKHF_INJECTED) == 0 &&
            kb->dwExtraInfo != ::liteshell::kInputInjectionSignature) {
            const bool isKeyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool winDown = IsKeyDownLocal(VK_LWIN) || IsKeyDownLocal(VK_RWIN);
            const bool altDown = IsKeyDownLocal(VK_MENU) || ((kb->flags & LLKHF_ALTDOWN) != 0);
            const bool ctrlDown = IsKeyDownLocal(VK_CONTROL);
            const bool shiftDown = IsKeyDownLocal(VK_SHIFT);

            if (!winDown && !altDown && !ctrlDown) {
                switch (kb->vkCode) {
                    case VK_ESCAPE:
                        if (isKeyDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_ESC, MAKELPARAM(0, VK_ESCAPE));
                        }
                        return 1;
                    case VK_UP:
                        if (isKeyDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_UP, MAKELPARAM(0, VK_UP));
                        }
                        return 1;
                    case VK_DOWN:
                        if (isKeyDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_DOWN, MAKELPARAM(0, VK_DOWN));
                        }
                        return 1;
                    case VK_PRIOR:
                    case VK_NEXT:
                    case VK_HOME:
                    case VK_END:
                        if (isKeyDown) {
                            ::PostMessageW(
                                popupHwnd,
                                WM_APP_NAV_KEY,
                                static_cast<WPARAM>(kb->vkCode),
                                0);
                        }
                        return 1;
                    case VK_RETURN:
                        if (isKeyDown) {
                            const WPARAM id = shiftDown ? HOTKEY_ID_SHIFT_ENTER : HOTKEY_ID_ENTER;
                            const WORD mods = shiftDown ? MOD_SHIFT : 0;
                            ::PostMessageW(popupHwnd, WM_HOTKEY, id, MAKELPARAM(mods, VK_RETURN));
                        }
                        return 1;
                    case VK_DELETE:
                        if (isKeyDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_DELETE, MAKELPARAM(0, VK_DELETE));
                        }
                        return 1;
                    case VK_TAB:
                        if (isKeyDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_TAB_NAV, MAKELPARAM(0, VK_TAB));
                        }
                        return 1;
                    case 'C':
                        if (isKeyDown && !shiftDown) {
                            ::PostMessageW(popupHwnd, WM_HOTKEY, HOTKEY_ID_CLEAR_ALL, MAKELPARAM(0, 'C'));
                            return 1;
                        }
                        break;
                    default:
                        break;
                }
            }
        }
    }

    return ::CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool InputInjector::RestoreForegroundTarget(HWND targetHwnd, DWORD maxWaitMs) noexcept {
    if (!targetHwnd || !::IsWindow(targetHwnd) || !::IsWindowVisible(targetHwnd)) {
        return false;
    }

    if (::GetForegroundWindow() == targetHwnd) {
        return true;
    }

    DWORD targetPid = 0;
    (void)::GetWindowThreadProcessId(targetHwnd, &targetPid);
    if (targetPid != 0) {
        (void)::AllowSetForegroundWindow(targetPid);
    }

    // Prefer direct activation without AttachThreadInput so foreign thread input queues (PQ)
    // are not detached/reallocated (which can corrupt Z-order and leave SYSCUR(WAIT) cursors).
    if (::IsIconic(targetHwnd)) {
        if (!os::uiaccess::IsWindowElevatedOrUiAccess(targetHwnd) ||
            !os::uiaccess::ActivateWindowViaHelper(targetHwnd)) {
            ::SwitchToThisWindow(targetHwnd, TRUE);
        }
    } else if (::SetForegroundWindow(targetHwnd) == FALSE) {
        if (!os::uiaccess::ActivateWindowViaHelper(targetHwnd)) {
            // Fallback: single-pair AttachThreadInput (curTid <-> curFgTid only; never 3-thread chain)
            // with responsiveness guard and WM_SETCURSOR recovery after detach.
            const DWORD curTid = ::GetCurrentThreadId();
            const HWND curFg = ::GetForegroundWindow();
            const DWORD curFgTid = curFg ? ::GetWindowThreadProcessId(curFg, nullptr) : 0;
            bool attachedFg = false;
            if (curFgTid != 0 && curFgTid != curTid && curFg != nullptr && !::IsHungAppWindow(curFg)) {
                DWORD_PTR probe = 0;
                if (::SendMessageTimeoutW(
                        curFg, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 50, &probe) != 0) {
                    attachedFg = (::AttachThreadInput(curTid, curFgTid, TRUE) != FALSE);
                }
            }
            if (::SetForegroundWindow(targetHwnd) == FALSE) {
                ::SwitchToThisWindow(targetHwnd, TRUE);
            }
            if (attachedFg) {
                ::AttachThreadInput(curTid, curFgTid, FALSE);
                if (curFg != nullptr && ::IsWindow(curFg)) {
                    (void)::PostMessageW(
                        curFg,
                        WM_SETCURSOR,
                        reinterpret_cast<WPARAM>(curFg),
                        MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                }
            }
        }
    }

    const ULONGLONG start = ::GetTickCount64();
    while (::GetForegroundWindow() != targetHwnd) {
        if ((::GetTickCount64() - start) >= maxWaitMs) {
            break;
        }
        ::Sleep(8);
    }

    return ::GetForegroundWindow() == targetHwnd;
}

void InputInjector::SendPasteCommand(HWND targetWindow) {
    const HWND activeTarget = (targetWindow && ::IsWindow(targetWindow))
        ? targetWindow
        : ::GetForegroundWindow();

    const bool useShiftInsert = IsTerminalTargetWindow(activeTarget);
    (void)os::uiaccess::SendPasteWithFallback(useShiftInsert);
}

} // namespace liteshell::plugins::clipboard
