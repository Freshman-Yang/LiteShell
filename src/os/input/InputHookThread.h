#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 4.2 Dedicated TIME_CRITICAL Input Thread, WH_KEYBOARD_LL & Single-Win State Machine
// ============================================================================

enum HotkeyModifiers : uint8_t {
    kModNone = 0,
    kModWin = 1u << 0,   // 0x01
    kModCtrl = 1u << 1,  // 0x02
    kModAlt = 1u << 2,   // 0x04
    kModShift = 1u << 3, // 0x08
};

struct HotkeyChord {
    uint8_t modifiers = kModNone; // Bitmask of HotkeyModifiers (0..15)
    uint8_t vk_code = 0;          // Virtual-Key code (1..254)

    constexpr bool operator==(const HotkeyChord&) const noexcept = default;
};

// Parse strings like "Win+E", "Ctrl+Shift+Esc", "Win+S", "Win+V"
[[nodiscard]] std::optional<HotkeyChord> ParseHotkeyString(std::string_view chord_str) noexcept;
[[nodiscard]] std::optional<HotkeyChord> ParseHotkeyString(std::wstring_view chord_str) noexcept;

enum class AltTabHookCommand : uint32_t {
    StepForward = 1,
    StepBackward = 2,
    MoveLeft = 3,
    MoveRight = 4,
    MoveUp = 5,
    MoveDown = 6,
    MoveHome = 7,
    MoveEnd = 8,
    PageUp = 9,
    PageDown = 10,
    Commit = 11,
    Cancel = 12,
    CloseSelected = 13,
    StepForwardSticky = 14,
    StepBackwardSticky = 15,
};

class InputHookThread {
public:
    // Reserved action ID fired when single Win key is cleanly pressed and released
    // without any intervening key press or mouse click/wheel activity.
    static inline constexpr uint32_t kSingleWinKeyActionId = 0xFFFFFFFFu;
    static inline constexpr uint32_t kVolumeMuteKeyActionId = 0xFFFFFFFEu;
    static inline constexpr uint32_t kVolumeDownKeyActionId = 0xFFFFFFFDu;
    static inline constexpr uint32_t kVolumeUpKeyActionId = 0xFFFFFFFCu;

    // Optional window message posted to target_hwnd when a hotkey or single-Win triggers:
    // wParam = action_id, lParam = PackChord(modifiers, vk_code)
    static inline constexpr UINT kDefaultHotkeyWindowMessage = WM_APP + 0x150;
    static inline constexpr UINT kDefaultImeToggleCandidateMessage = WM_APP + 0x151;
    static inline constexpr UINT kDefaultAltTabMessage = WM_APP + 0x152;

    using HotkeyTriggeredCallback = std::function<void(uint32_t action_id)>;
    // Returns true to force passthrough via CallNextHookEx (e.g., emergency rescue hotkeys
    // supervised by Watchdog's RegisterHotKey), false to follow normal swallow behavior.
    using ImmediateActionInterceptor = bool (*)(uint32_t action_id, void* context) noexcept;

    InputHookThread();
    ~InputHookThread() noexcept;

    InputHookThread(const InputHookThread&) = delete;
    InputHookThread& operator=(const InputHookThread&) = delete;
    InputHookThread(InputHookThread&&) = delete;
    InputHookThread& operator=(InputHookThread&&) = delete;

    // Starts the dedicated TIME_CRITICAL thread and installs WH_KEYBOARD_LL.
    // When target_hwnd is provided, triggered actions are posted via PostMessageW(target_hwnd, notify_msg, action_id, 0).
    [[nodiscard]] bool Start(
        HWND target_hwnd = nullptr,
        UINT notify_msg = kDefaultHotkeyWindowMessage,
        HotkeyTriggeredCallback async_callback = nullptr);

    void Stop() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    // Registers an O(1) lookup hotkey in the 256x16 lock-free bitmap table.
    // Optionally also registers via Win32 RegisterHotKey on the input thread when prefer_os_hotkey is true.
    bool RegisterShortcut(
        uint32_t action_id,
        HotkeyChord chord,
        bool prefer_os_hotkey = false) noexcept;

    void UnregisterShortcut(HotkeyChord chord) noexcept;
    void ClearAllShortcuts() noexcept;

    void SetSingleWinKeyEnabled(bool enabled) noexcept {
        single_win_enabled_.store(enabled, std::memory_order_release);
    }

    void SetWinComboPassthroughEnabled(bool enabled) noexcept {
        win_passthrough_enabled_.store(enabled, std::memory_order_release);
    }

    // Registers an optional non-blocking observer window (Primary Taskbar) notified via PostMessageW
    // when bare Shift, Ctrl+Space, Alt+Shift, Ctrl+Shift, Win+Space, or CapsLock is released.
    void SetImeToggleObserverWindow(
        HWND observer_hwnd,
        UINT notify_msg = kDefaultImeToggleCandidateMessage) noexcept {
        ime_observer_msg_.store(notify_msg, std::memory_order_release);
        ime_observer_hwnd_.store(observer_hwnd, std::memory_order_release);
    }

    void ClearImeToggleObserverWindow(HWND expected_hwnd) noexcept {
        ime_observer_hwnd_.compare_exchange_strong(
            expected_hwnd, nullptr, std::memory_order_acq_rel);
    }

    // Registers/clears a non-activating transient shell flyout (StartMenu, QuickSettings, Calendar,
    // Win+X / context menus) to receive navigation keystrokes without stealing foreground focus.
    void SetTransientNavigationWindow(HWND nav_hwnd, bool accept_mnemonics = false) noexcept {
        ::AcquireSRWLockExclusive(&transient_nav_lock_);
        transient_nav_hwnd_ = nav_hwnd;
        transient_nav_accept_mnemonics_ = (nav_hwnd != nullptr) && accept_mnemonics;
        ++transient_nav_gen_;
        ::ReleaseSRWLockExclusive(&transient_nav_lock_);
    }

    void ClearTransientNavigationWindow(HWND expected_hwnd) noexcept {
        ::AcquireSRWLockExclusive(&transient_nav_lock_);
        if (transient_nav_hwnd_ == expected_hwnd) {
            transient_nav_hwnd_ = nullptr;
            transient_nav_accept_mnemonics_ = false;
            ++transient_nav_gen_;
        }
        ::ReleaseSRWLockExclusive(&transient_nav_lock_);
    }

    // Registers/clears the lightweight custom Alt+Tab switcher target window.
    // While enabled, pure Alt+Tab / Alt+Shift+Tab starts a modal keyboard session on the hook thread
    // and posts AltTabHookCommand values via notify_msg (wParam = static_cast<WPARAM>(cmd)).
    void SetAltTabTargetWindow(
        HWND target_hwnd,
        UINT notify_msg = kDefaultAltTabMessage) noexcept {
        alt_tab_msg_.store(notify_msg, std::memory_order_release);
        alt_tab_target_hwnd_.store(target_hwnd, std::memory_order_release);
    }

    void ClearAltTabTargetWindow(HWND expected_hwnd) noexcept {
        if (alt_tab_target_hwnd_.compare_exchange_strong(
                expected_hwnd, nullptr, std::memory_order_acq_rel)) {
            alt_tab_session_active_.store(false, std::memory_order_release);
            alt_tab_sticky_.store(false, std::memory_order_release);
        }
    }

    void SetAltTabEnabled(bool enabled) noexcept {
        alt_tab_enabled_.store(enabled, std::memory_order_release);
        if (!enabled && alt_tab_session_active_.exchange(false, std::memory_order_acq_rel)) {
            alt_tab_sticky_.store(false, std::memory_order_release);
            PostAltTabCommand(AltTabHookCommand::Cancel);
        }
    }

    void EndAltTabSessionFromUi() noexcept {
        alt_tab_session_active_.store(false, std::memory_order_release);
        alt_tab_sticky_.store(false, std::memory_order_release);
    }

    // Updates the lock-free pre-hashed process name whitelist for fullscreen RDP/VM passthrough.
    void SetPassthroughProcessWhitelist(std::span<const std::string> utf8_exe_names) noexcept;

    [[nodiscard]] bool IsHookInstalled() const noexcept {
        return hook_installed_.load(std::memory_order_acquire);
    }

    // Called by main UI thread when mouse button down or wheel scroll occurs while Win key may be held.
    // Marks the current Win key cycle as ComboConsumed and injects the 0xE8 mask key.
    void NotifyMouseOrPointerActivity() noexcept;

    // Called on WTS_SESSION_UNLOCK or PBT_APMRESUMEAUTOMATIC to clear residual modifier state
    // across secure desktop / sleep transitions and verify WH_KEYBOARD_LL hook liveness.
    void OnSessionUnlockOrPowerResume() noexcept;

    // Called periodically by Host main UI thread so WH_KEYBOARD_LL knows main thread is responsive;
    // if main thread stalls beyond kHeartbeatTimeoutMs, non-Win rescue chords pass through to Watchdog.
    void NotifyMainThreadHeartbeat() noexcept {
        last_main_heartbeat_ms_.store(::GetTickCount64(), std::memory_order_release);
    }

    // Lock-free, zero-allocation hook invoked directly on the TIME_CRITICAL input thread
    // as soon as any registered shortcut fires (before heartbeat passthrough or UI PostMessageW).
    void SetImmediateActionInterceptor(
        ImmediateActionInterceptor interceptor,
        void* context = nullptr) noexcept {
        if (interceptor == nullptr) {
            immediate_interceptor_.store(nullptr, std::memory_order_release);
            immediate_interceptor_ctx_.store(nullptr, std::memory_order_release);
        } else {
            immediate_interceptor_ctx_.store(context, std::memory_order_release);
            immediate_interceptor_.store(interceptor, std::memory_order_release);
        }
    }

    // Injects the unassigned virtual mask key (0xE8) tagged with kInputInjectionSignature
    // to disarm OS kernel single-Win Start Menu trigger without intercepting physical VK_LWIN/VK_RWIN.
    static void InjectDummyMaskKey() noexcept;
    static void InjectDummyKey0xFF() noexcept { InjectDummyMaskKey(); }

private:
    enum class WinKeyCycleState : uint8_t {
        Idle = 0,
        PressedPure = 1,
        ComboConsumed = 2,
    };

    static inline constexpr size_t kTableSize = 256u * 16u;
    static inline constexpr size_t kMaxPassthroughWhitelist = 32u;

    struct PassthroughSnapshot {
        uint32_t count = 0;
        std::array<uint64_t, kMaxPassthroughWhitelist> name_hashes{};
    };

    [[nodiscard]] static constexpr size_t ComputeTableIndex(
        uint8_t modifiers, uint8_t vk_code) noexcept {
        return (static_cast<size_t>(vk_code) << 4u) | (static_cast<size_t>(modifiers) & 0x0Fu);
    }

    void ThreadMain();
    static LRESULT CALLBACK LowLevelKeyboardProc(
        int n_code, WPARAM wparam, LPARAM lparam) noexcept;
    static LRESULT CALLBACK LowLevelMouseProc(
        int n_code, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT HandleKeyboardHook(int n_code, WPARAM wparam, const KBDLLHOOKSTRUCT* kbd) noexcept;
    LRESULT HandleMouseHook(int n_code, WPARAM wparam, LPARAM lparam) noexcept;
    void EnsureMouseHookInstalled() noexcept;
    void UnhookMouseHookIfActive() noexcept;
    [[nodiscard]] bool IsForegroundFullscreenPassthroughClient() noexcept;

    void ResetModifierTracking() noexcept;
    void ReconcileModifierStateWithOs() noexcept;
    void PostActionToTarget(uint32_t action_id, HotkeyChord chord) noexcept;
    void PostImeToggleCandidate() noexcept;
    void PostAltTabCommand(AltTabHookCommand cmd) noexcept;

    std::atomic<bool> running_{false};
    std::atomic<bool> hook_installed_{false};
    std::atomic<DWORD> thread_id_{0};
    std::atomic<HWND> target_hwnd_{nullptr};
    std::atomic<UINT> notify_msg_{kDefaultHotkeyWindowMessage};
    std::atomic<HWND> ime_observer_hwnd_{nullptr};
    std::atomic<UINT> ime_observer_msg_{kDefaultImeToggleCandidateMessage};
    mutable SRWLOCK transient_nav_lock_ = SRWLOCK_INIT;
    HWND transient_nav_hwnd_ = nullptr;
    bool transient_nav_accept_mnemonics_ = false;
    uint64_t transient_nav_gen_ = 0;
    std::atomic<HWND> alt_tab_target_hwnd_{nullptr};
    std::atomic<UINT> alt_tab_msg_{kDefaultAltTabMessage};
    std::atomic<bool> alt_tab_enabled_{false};
    std::atomic<bool> alt_tab_session_active_{false};
    std::atomic<bool> alt_tab_sticky_{false};
    std::atomic<bool> single_win_enabled_{true};
    std::atomic<bool> win_passthrough_enabled_{true};
    std::atomic<uint64_t> last_main_heartbeat_ms_{0};
    std::atomic<ImmediateActionInterceptor> immediate_interceptor_{nullptr};
    std::atomic<void*> immediate_interceptor_ctx_{nullptr};

    // Lock-free multi-slot POD whitelist for fullscreen RDP/VM passthrough (zero heap / zero lock in hook)
    std::array<PassthroughSnapshot, 4> passthrough_slots_{};
    std::atomic<uint32_t> active_passthrough_slot_{0};
    uint32_t writer_passthrough_slot_ = 0;

    // Modifier state & single-Win state machine atomics
    std::atomic<bool> lwin_down_{false};
    std::atomic<bool> rwin_down_{false};
    std::atomic<bool> lctrl_down_{false};
    std::atomic<bool> rctrl_down_{false};
    std::atomic<bool> lalt_down_{false};
    std::atomic<bool> ralt_down_{false};
    std::atomic<bool> lshift_down_{false};
    std::atomic<bool> rshift_down_{false};
    std::atomic<WinKeyCycleState> win_cycle_state_{WinKeyCycleState::Idle};

    // O(1) lock-free lookup table: index = (vk_code << 4) | modifier_mask -> action_id (0 = none)
    std::array<std::atomic<uint32_t>, kTableSize> shortcut_table_{};

    // Hook-thread-exclusive state (zero synchronization required)
    std::array<bool, 256> swallowed_key_down_{};
    std::array<bool, 256> transient_nav_key_down_{};
    WinKeyCycleState shift_ime_cycle_state_ = WinKeyCycleState::Idle;
    bool ime_space_combo_armed_ = false;
    HWND cached_fg_hwnd_ = nullptr;
    DWORD cached_fg_pid_ = 0;
    uint32_t cached_whitelist_slot_ = 0xFFFFFFFFu;
    bool cached_is_passthrough_exe_ = false;

    HHOOK keyboard_hook_ = nullptr;
    HHOOK mouse_hook_ = nullptr;
    HANDLE ready_event_ = nullptr;
    std::thread worker_thread_;
    HotkeyTriggeredCallback callback_;
};

} // namespace liteshell::os

namespace liteshell {
using os::HotkeyChord;
using os::HotkeyModifiers;
using os::InputHookThread;
using os::ParseHotkeyString;
} // namespace liteshell
