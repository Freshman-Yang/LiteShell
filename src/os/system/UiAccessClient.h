#pragma once

#include "os/pch.h"

#include "common/UiAccessProtocol.h"

namespace liteshell::os {

class InputHookThread;

// ============================================================================
// Host-Side Client & Supervisor for Headless LiteShell.UIAccess.exe
// ============================================================================
// Launches and supervises the optional headless UIAccess helper when running
// from a trusted directory (e.g. %ProgramFiles%\LiteShell), streams InputHookThread
// state updates asynchronously, and provides transparent cross-UIPI fallbacks
// for operations targeting High-IL / UIAccess windows.

class UiAccessClient {
public:
    static UiAccessClient& Instance() noexcept;

    // Starts the named pipe server and background supervisor thread.
    // Non-blocking: Host runs immediately with local Medium-IL hooks and seamlessly
    // hands off WH_KEYBOARD_LL once LiteShell.UIAccess.exe connects.
    void Start(InputHookThread* input_hook) noexcept;

    // Sends clean shutdown notification to helper, closes pipes, and stops supervisor.
    void Stop() noexcept;

    [[nodiscard]] bool IsConnected() const noexcept {
        return connected_.load(std::memory_order_acquire);
    }

    // Non-blocking enqueue of a HookSyncFrame onto the writer thread.
    void PostHookSyncFrame(const liteshell::uiaccess::HookSyncFrame& frame) noexcept;

    // Synchronous RPC call (used ONLY as cross-UIPI fallback for elevated/UIAccess windows).
    [[nodiscard]] bool InvokeRpc(
        const liteshell::uiaccess::RpcRequest& req,
        liteshell::uiaccess::RpcResponse& resp) noexcept;

private:
    UiAccessClient() = default;
    ~UiAccessClient() noexcept;

    UiAccessClient(const UiAccessClient&) = delete;
    UiAccessClient& operator=(const UiAccessClient&) = delete;

    void SupervisorLoop() noexcept;
    void HookWriterLoop() noexcept;
    void DisconnectPipesLocked() noexcept;
    [[nodiscard]] bool TryLaunchHelperProcess(uint32_t pipe_gen) noexcept;
    [[nodiscard]] bool AcceptVerifiedHelperChannel(
        HANDLE pipe,
        liteshell::uiaccess::ChannelRole expected_role,
        DWORD& out_client_pid) noexcept;

    std::atomic<bool> started_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> connected_{false};
    InputHookThread* input_hook_{nullptr};

    HANDLE stop_event_{nullptr};
    HANDLE disconnect_event_{nullptr};
    HANDLE writer_wake_event_{nullptr};

    // Lock ordering (always acquire in this order if holding more than one):
    //   1. hook_io_mutex_ (serializes HookWriterLoop pipe I/O against pipe teardown)
    //   2. hook_pipe_mutex_ (short critical section guarding hook_pipe_ & hook_queue_)
    //   3. rpc_mutex_ (serializes RPC I/O and rpc_pipe_ teardown)
    std::mutex hook_io_mutex_;
    std::mutex hook_pipe_mutex_;
    HANDLE hook_pipe_{INVALID_HANDLE_VALUE};
    std::vector<liteshell::uiaccess::HookSyncFrame> hook_queue_;

    std::mutex rpc_mutex_;
    HANDLE rpc_pipe_{INVALID_HANDLE_VALUE};

    std::thread supervisor_thread_;
    std::thread hook_writer_thread_;
};

// ============================================================================
// Transparent Medium-IL -> UIAccess Fallback Wrappers (Zero Overhead on Medium-IL)
// ============================================================================
namespace uiaccess {

[[nodiscard]] bool IsHelperConnected() noexcept;

// Returns true if hwnd belongs to a process running above Medium IL (e.g. High/Admin)
// or holding TokenUIAccess=1 (e.g. osk.exe).
[[nodiscard]] bool IsWindowElevatedOrUiAccess(HWND hwnd) noexcept;

// Fixed-intent keyboard helpers: route through UIAccess helper when the foreground
// window is elevated/UIAccess so UIPI does not silently drop injected input.
[[nodiscard]] bool PulseMaskKeyWithFallback() noexcept;
[[nodiscard]] bool ToggleCapsLockWithFallback() noexcept;
[[nodiscard]] bool SendPasteWithFallback(bool use_shift_insert) noexcept;

// Tries ::SetWindowPos locally; falls back to UIAccess helper on ERROR_ACCESS_DENIED.
[[nodiscard]] bool SetWindowPosWithFallback(
    HWND hwnd,
    HWND hwnd_insert_after,
    int x,
    int y,
    int cx,
    int cy,
    UINT flags) noexcept;

// Tries ::ShowWindow / ::ShowWindowAsync locally; falls back to UIAccess helper
// when target window is elevated/UIAccess or returns ERROR_ACCESS_DENIED.
[[nodiscard]] bool ShowWindowWithFallback(HWND hwnd, int cmd_show, bool async = false) noexcept;

// Tries ::PostMessageW locally; falls back to UIAccess helper on ERROR_ACCESS_DENIED.
[[nodiscard]] bool PostMessageWithFallback(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

// Tries ::SendNotifyMessageW locally; falls back to UIAccess helper on ERROR_ACCESS_DENIED.
[[nodiscard]] bool SendNotifyMessageWithFallback(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;

// Queries or sets scalar WM_IME_CONTROL commands; falls back to UIAccess helper on UIPI block.
[[nodiscard]] bool SendImeControlWithFallback(
    HWND ime_hwnd,
    WPARAM command,
    LPARAM data,
    UINT timeout_ms,
    LRESULT* out_result) noexcept;

// Requests UIAccess helper to unlock foreground and activate target_hwnd when
// switching away from an elevated foreground window.
[[nodiscard]] bool ActivateWindowViaHelper(HWND target_hwnd) noexcept;

// Terminates a stuck allowlisted System32 accessibility process (e.g. Narrator.exe)
// via the UIAccess helper after graceful WM_CLOSE fails to exit.
[[nodiscard]] bool TerminateAccessibilityAppWithFallback(DWORD pid) noexcept;

// Queries a fixed non-character async input bitmask (liteshell::uiaccess::AsyncInputBit::*).
// Uses local ::GetAsyncKeyState with zero IPC when foreground is Medium-IL, and transparently
// delegates to LiteShell.UIAccess.exe when foreground is Elevated/UIAccess (UIPI-safe).
[[nodiscard]] uint32_t QueryAsyncInputMaskWithFallback() noexcept;

// Convenience wrapper: true when VK_LBUTTON, VK_RBUTTON, or VK_MBUTTON is down (UIPI-safe).
[[nodiscard]] bool IsAnyPrimaryMouseButtonDownWithFallback() noexcept;

// Convenience wrapper: checks a single VK (uses UIPI-safe mask for mouse/Esc/Shift/Ctrl/Alt,
// falls back to local ::GetAsyncKeyState for other keys).
[[nodiscard]] bool IsAsyncKeyDownWithFallback(int vk) noexcept;

} // namespace uiaccess

} // namespace liteshell::os
