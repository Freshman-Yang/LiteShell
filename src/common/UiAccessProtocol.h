#pragma once

#include <cstdint>
#include <string>

namespace liteshell::uiaccess {

inline constexpr wchar_t kUiAccessExecutableName[] = L"LiteShell.UIAccess.exe";
inline constexpr wchar_t kUiAccessPipePrefix[] = L"\\\\.\\pipe\\LiteShell_UIAccess";
inline constexpr wchar_t kHostControlWindowClass[] = L"LiteShell_HostControlWnd";

[[nodiscard]] inline std::wstring BuildSessionUiAccessPipeName(
    uint32_t session_id, uint32_t host_pid, uint32_t generation = 0) {
    std::wstring name(kUiAccessPipePrefix);
    name += L"_S";
    name += std::to_wstring(session_id);
    name += L"_P";
    name += std::to_wstring(host_pid);
    if (generation != 0) {
        name += L"_G";
        name += std::to_wstring(generation);
    }
    return name;
}

inline constexpr uint32_t kProtocolMagic = 0x55494143u; // "UIAC"
inline constexpr uint32_t kProtocolVersion = 4u;
inline constexpr uint32_t kMaxPassthroughHashes = 32u;

enum class ChannelRole : uint32_t {
    HookSync = 1,
    Rpc = 2,
};

struct ChannelHello {
    uint32_t magic = kProtocolMagic;
    uint32_t version = kProtocolVersion;
    uint32_t role = 0;
    uint32_t helper_pid = 0;
    uint32_t is_uiaccess = 0;
    uint32_t reserved = 0;
};

// ============================================================================
// HookSync Channel (Host -> Helper, unidirectional fire-and-forget)
// ============================================================================

enum class HookCmd : uint32_t {
    ResetAndSync = 1,
    RegisterShortcut = 2,
    UnregisterShortcut = 3,
    ClearShortcuts = 4,
    SetSingleWinEnabled = 5,
    SetWinPassthroughEnabled = 6,
    SetPassthroughHashes = 7,
    SetImeObserver = 8,
    SetTransientNav = 9,
    SetAltTabTarget = 10,
    SetAltTabEnabled = 11,
    EndAltTabSession = 12,
    NotifyMouseActivity = 13,
    SessionUnlockOrResume = 14,
    Heartbeat = 15,
    ShutdownClean = 16,
};

struct HookSyncFrame {
    uint32_t magic = kProtocolMagic;
    uint32_t cmd = 0;
    uint64_t hwnd_a = 0;
    uint64_t hwnd_b = 0;
    uint64_t hwnd_c = 0;
    uint64_t hwnd_d = 0;
    uint32_t u32_a = 0;
    uint32_t u32_b = 0;
    uint32_t u32_c = 0;
    uint32_t u32_d = 0;
    uint32_t hash_count = 0;
    uint32_t flags = 0;
    uint64_t hashes[kMaxPassthroughHashes]{};
};

// ============================================================================
// RPC Channel (Host -> Helper synchronous fallback for High-IL / UIAccess HWNDs)
// ============================================================================

enum class RpcOp : uint32_t {
    SendFixedKeyIntent = 1,
    SetWindowPos = 2,
    ShowWindow = 3,
    PostMessage = 4,
    SendNotifyMessage = 5,
    SendImeControl = 6,
    ActivateWindow = 7,
    QueryAsyncInputMask = 8,
    TerminateAccessibilityApp = 9,
};

// Fixed, strictly non-character bitmask returned by RpcOp::QueryAsyncInputMask in RpcResponse::lresult.
// Never exposes printable keys; used solely for UIPI-safe outside-click / Esc / modifier checks
// when a non-activating flyout or overlay is open over an elevated/UIAccess foreground window.
namespace AsyncInputBit {
inline constexpr uint32_t kLButton = 1u << 0;
inline constexpr uint32_t kRButton = 1u << 1;
inline constexpr uint32_t kMButton = 1u << 2;
inline constexpr uint32_t kXButton1 = 1u << 3;
inline constexpr uint32_t kXButton2 = 1u << 4;
inline constexpr uint32_t kEscape = 1u << 5;
inline constexpr uint32_t kShift = 1u << 6;
inline constexpr uint32_t kControl = 1u << 7;
inline constexpr uint32_t kMenu = 1u << 8;
inline constexpr uint32_t kPrimaryMouseMask = kLButton | kRButton | kMButton;
inline constexpr uint32_t kAllMouseMask = kPrimaryMouseMask | kXButton1 | kXButton2;
} // namespace AsyncInputBit

// Fixed-intent keyboard actions constructed strictly inside LiteShell.UIAccess.exe.
// Arbitrary keystroke / Unicode synthesis is intentionally disallowed across the IPC boundary.
enum class FixedKeyIntent : uint32_t {
    PulseMaskKey = 1,
    ToggleCapsLock = 2,
    PasteCtrlV = 3,
    PasteShiftInsert = 4,
};

struct RpcRequest {
    uint32_t magic = kProtocolMagic;
    uint32_t op = 0;
    uint64_t hwnd = 0;
    uint64_t hwnd_aux = 0;
    uint64_t wparam = 0;
    int64_t lparam = 0;
    int32_t x = 0;
    int32_t y = 0;
    int32_t cx = 0;
    int32_t cy = 0;
    uint32_t u32_a = 0;
    uint32_t u32_b = 0;
};

struct RpcResponse {
    uint32_t magic = kProtocolMagic;
    uint32_t succeeded = 0;
    uint32_t win32_error = 0;
    uint32_t reserved = 0;
    int64_t lresult = 0;
};

} // namespace liteshell::uiaccess
