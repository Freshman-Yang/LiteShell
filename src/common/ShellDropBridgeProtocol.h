#pragma once

#include <cstdint>
#include <string>
#include <windows.h>

namespace liteshell::drop_bridge {

inline constexpr uint32_t kProtocolMagic = 0x4C534442U; // 'LSDB'
inline constexpr uint32_t kMaxPayloadBytes = 256U * 1024U;

enum class DropBridgeOp : uint32_t {
    DragEnter = 1,
    DragOver = 2,
    DragLeave = 3,
    Drop = 4,
};

inline constexpr uint32_t kFlagHasVirtualOrDeferred = 1U << 0U;
inline constexpr uint32_t kFlagIsStagedTemp = 1U << 1U;

#pragma pack(push, 1)
struct DropBridgeRequestHeader {
    uint32_t magic{kProtocolMagic};
    uint32_t op{0};
    uint64_t target_hwnd{0};
    int32_t screen_x{0};
    int32_t screen_y{0};
    uint32_t key_state{0};
    uint32_t allowed_effects{0};
    uint32_t flags{0};
    uint32_t stage_root_chars{0}; // wchar_t count (no trailing NUL required)
    uint32_t path_count{0};
    uint32_t paths_blob_chars{0}; // wchar_t count of NUL-separated paths
};

struct DropBridgeResponse {
    uint32_t magic{kProtocolMagic};
    uint32_t effect{0};
};
#pragma pack(pop)

[[nodiscard]] inline std::wstring BuildSessionDropBridgePipeName(uint32_t session_id) {
    return L"\\\\.\\pipe\\LiteShell_DropBridge_S" + std::to_wstring(session_id);
}

inline constexpr wchar_t kHostControlWindowClassName[] = L"LiteShell_HostControlWnd";
inline constexpr wchar_t kDriveTopologyBridgeMsgName[] = L"LiteShell_DriveTopologyBridgeMsg";
inline constexpr LPARAM kDriveTopologyFlagArrival = 1;
inline constexpr LPARAM kDriveTopologyFlagRemoval = 2;
inline constexpr LPARAM kDriveTopologyFlagMedia = 0x10000;

} // namespace liteshell::drop_bridge
