#pragma once

#include <cstdint>

namespace liteshell::detached_launch {

inline constexpr uint32_t kProtocolMagic = 0x4C53444Cu; // "LSDL"
inline constexpr wchar_t kExecDetachedArg[] = L"--exec-detached";
inline constexpr uint32_t kMaxPayloadBytes = 256u * 1024u;

inline constexpr uint32_t kFlagHasMonitorPoint = 1u << 0;
inline constexpr uint32_t kFlagAllowForeground = 1u << 1;

enum class Op : uint32_t {
    ShellExecute = 1,
    CreateProcessCmd = 2,
};

struct RequestHeader {
    uint32_t magic = kProtocolMagic;
    uint32_t op = 0;
    uint32_t f_mask = 0;
    int32_t show_cmd = 1; // SW_SHOWNORMAL
    uint32_t verb_chars = 0;
    uint32_t file_chars = 0;
    uint32_t params_chars = 0;
    uint32_t dir_chars = 0;
    uint32_t class_chars = 0;
    uint32_t flags = 0;
    int32_t monitor_x = 0;
    int32_t monitor_y = 0;
};

struct Response {
    uint32_t magic = kProtocolMagic;
    uint32_t succeeded = 0;
    uint32_t win32_error = 0;
    uint32_t child_pid = 0;
};

} // namespace liteshell::detached_launch
