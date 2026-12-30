#pragma once

#include <windows.h>
#include <shellapi.h>

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::launch_bridge {

inline constexpr uint32_t kProtocolMagic = 0x4C534C43U; // 'LSLC'
inline constexpr uint32_t kMaxPayloadBytes = 128U * 1024U;

enum class LaunchBridgeOp : uint32_t {
    ShellExecute = 1,
    CreateProcessCmd = 2,
};

inline constexpr uint32_t kFlagAttachFolderSite = 1U << 0U;
inline constexpr uint32_t kFlagFolderSortAscending = 1U << 1U;
inline constexpr uint32_t kFlagHasTargetMonitor = 1U << 2U;

// Whitelist of ShellExecuteExW flags safe to marshal across the Host -> Watchdog pipe.
inline constexpr uint32_t kSafeShellExecuteMask =
    SEE_MASK_CLASSNAME |
    SEE_MASK_DOENVSUBST |
    SEE_MASK_FLAG_NO_UI |
    SEE_MASK_NOASYNC |
    SEE_MASK_ASYNCOK |
    SEE_MASK_NOCLOSEPROCESS;

#pragma pack(push, 1)
struct LaunchBridgeRequestHeader {
    uint32_t magic{kProtocolMagic};
    uint32_t op{0};
    uint32_t f_mask{0};
    int32_t show_cmd{SW_SHOWNORMAL};
    uint32_t flags{0};
    uint8_t folder_sort_field{0};
    uint8_t reserved[3]{0, 0, 0};
    int32_t monitor_pt_x{0};
    int32_t monitor_pt_y{0};
    uint32_t verb_chars{0};
    uint32_t file_chars{0};
    uint32_t params_chars{0};
    uint32_t dir_chars{0};
    uint32_t class_chars{0};
};

struct LaunchBridgeResponse {
    uint32_t magic{kProtocolMagic};
    uint32_t succeeded{0};
    uint32_t win32_error{0};
    uint32_t child_pid{0};
};
#pragma pack(pop)

enum class BridgeCallStatus : uint8_t {
    NotApplicable = 0,
    BridgeUnavailable = 1,
    Executed = 2,
};

[[nodiscard]] inline std::wstring BuildSessionLaunchBridgePipeName(uint32_t session_id) {
    return L"\\\\.\\pipe\\LiteShell_LaunchBridge_S" + std::to_wstring(session_id);
}

[[nodiscard]] inline bool IsCurrentProcessUiAccess() noexcept {
    static std::once_flag s_once;
    static bool s_is_uiaccess = false;
    std::call_once(s_once, []() noexcept {
        HANDLE token = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) != FALSE &&
            token != nullptr) {
            DWORD uiaccess = 0;
            DWORD ret_len = 0;
            if (::GetTokenInformation(token, TokenUIAccess, &uiaccess, sizeof(uiaccess), &ret_len) != FALSE) {
                s_is_uiaccess = (uiaccess != 0);
            }
            ::CloseHandle(token);
        }
    });
    return s_is_uiaccess;
}

namespace detail {

[[nodiscard]] inline bool EqualsAsciiIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool StartsWithAsciiIgnoreCaseW(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    return EqualsAsciiIgnoreCaseW(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] inline std::wstring_view ExtractFileExtensionView(std::wstring_view path) noexcept {
    if (path.empty() || path.back() == L'\\' || path.back() == L'/') {
        return {};
    }
    const size_t sep = path.find_last_of(L"\\/:");
    const std::wstring_view filename =
        (sep == std::wstring_view::npos) ? path : path.substr(sep + 1);
    const size_t dot = filename.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= filename.size()) {
        return {};
    }
    return filename.substr(dot);
}

[[nodiscard]] inline bool WriteAllPipe(HANDLE pipe, const void* data, DWORD bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    DWORD written_total = 0;
    while (written_total < bytes) {
        DWORD chunk = 0;
        if (::WriteFile(pipe, ptr + written_total, bytes - written_total, &chunk, nullptr) == FALSE ||
            chunk == 0) {
            return false;
        }
        written_total += chunk;
    }
    return true;
}

[[nodiscard]] inline bool ReadAllPipe(HANDLE pipe, void* data, DWORD bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(data);
    DWORD read_total = 0;
    while (read_total < bytes) {
        DWORD chunk = 0;
        if (::ReadFile(pipe, ptr + read_total, bytes - read_total, &chunk, nullptr) == FALSE ||
            chunk == 0) {
            return false;
        }
        read_total += chunk;
    }
    return true;
}

[[nodiscard]] inline BridgeCallStatus SendLaunchRequest(
    const LaunchBridgeRequestHeader& hdr,
    std::wstring_view verb,
    std::wstring_view file,
    std::wstring_view params,
    std::wstring_view dir,
    std::wstring_view cls,
    bool& out_succeeded,
    DWORD& out_err,
    uint32_t& out_pid,
    bool grant_foreground_rights = true) noexcept {
    out_succeeded = false;
    out_err = ERROR_SUCCESS;
    out_pid = 0;

    const uint64_t total_chars =
        static_cast<uint64_t>(hdr.verb_chars) +
        static_cast<uint64_t>(hdr.file_chars) +
        static_cast<uint64_t>(hdr.params_chars) +
        static_cast<uint64_t>(hdr.dir_chars) +
        static_cast<uint64_t>(hdr.class_chars);
    if (total_chars * sizeof(wchar_t) > kMaxPayloadBytes) {
        return BridgeCallStatus::NotApplicable;
    }

    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring pipe_name = BuildSessionLaunchBridgePipeName(static_cast<uint32_t>(session_id));

    HANDLE pipe = INVALID_HANDLE_VALUE;
    const ULONGLONG deadline = ::GetTickCount64() + 250ULL;
    for (;;) {
        pipe = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_PIPE_BUSY) {
            return BridgeCallStatus::BridgeUnavailable;
        }
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return BridgeCallStatus::BridgeUnavailable;
        }
        const DWORD rem = static_cast<DWORD>(deadline - now);
        if (::WaitNamedPipeW(pipe_name.c_str(), rem > 50u ? 50u : rem) == FALSE &&
            ::GetLastError() != ERROR_SEM_TIMEOUT) {
            return BridgeCallStatus::BridgeUnavailable;
        }
    }

    // Grant foreground activation rights before delegating interactive launches to Medium-IL Watchdog.
    if (grant_foreground_rights) {
        (void)::AllowSetForegroundWindow(ASFW_ANY);
    }

    std::vector<uint8_t> packet;
    const size_t payload_bytes = static_cast<size_t>(total_chars * sizeof(wchar_t));
    try {
        packet.resize(sizeof(LaunchBridgeRequestHeader) + payload_bytes);
    } catch (...) {
        ::CloseHandle(pipe);
        return BridgeCallStatus::BridgeUnavailable;
    }

    std::memcpy(packet.data(), &hdr, sizeof(hdr));
    size_t offset = sizeof(hdr);
    auto append_str = [&](std::wstring_view s) noexcept {
        if (!s.empty()) {
            const size_t cb = s.size() * sizeof(wchar_t);
            std::memcpy(packet.data() + offset, s.data(), cb);
            offset += cb;
        }
    };
    append_str(verb);
    append_str(file);
    append_str(params);
    append_str(dir);
    append_str(cls);

    const bool wrote = WriteAllPipe(pipe, packet.data(), static_cast<DWORD>(packet.size()));
    LaunchBridgeResponse resp{};
    const bool read = wrote && ReadAllPipe(pipe, &resp, static_cast<DWORD>(sizeof(resp)));
    ::CloseHandle(pipe);

    if (!read || resp.magic != kProtocolMagic) {
        return BridgeCallStatus::BridgeUnavailable;
    }

    out_succeeded = (resp.succeeded != 0);
    out_err = resp.win32_error;
    out_pid = resp.child_pid;
    // Re-grant ASFW_ANY if this process still owns foreground (or foreground is empty):
    // shell32!ShellExecuteExW inside Medium-IL Watchdog narrows Win32k's single-slot
    // foreground override to the stub/launcher PID (e.g. Win11 Notepad stub -> real
    // /SESSION process) or COM DelegateExecute broker, stripping activation rights
    // from the downstream process that actually creates the UI window.
    if (grant_foreground_rights && out_succeeded) {
        const HWND fg_hwnd = ::GetForegroundWindow();
        DWORD fg_pid = 0;
        if (fg_hwnd != nullptr) {
            (void)::GetWindowThreadProcessId(fg_hwnd, &fg_pid);
        }
        if (fg_hwnd == nullptr || fg_pid == ::GetCurrentProcessId()) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
        }
    }
    return BridgeCallStatus::Executed;
}

} // namespace detail

// Returns true if the file path's extension is an image, video, or audio media format whose
// viewer may consume IFolderView2 / NeighboringFilesQuery (Next/Previous navigation).
[[nodiscard]] inline bool IsMediaNeighboringPath(std::wstring_view file_path) noexcept {
    const std::wstring_view ext = detail::ExtractFileExtensionView(file_path);
    if (ext.size() < 2 || ext.size() > 64 || ext.front() != L'.') {
        return false;
    }
    for (wchar_t ch : ext) {
        if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':') {
            return false;
        }
    }

    static constexpr std::wstring_view kKnownMediaExts[] = {
        L".jpg",  L".jpeg", L".png",  L".bmp",  L".gif",  L".webp", L".tif",  L".tiff",
        L".ico",  L".heic", L".heif", L".avif", L".jxl",  L".jxr",  L".wdp",  L".hdp",
        L".raw",  L".cr2",  L".cr3",  L".nef",  L".arw",  L".dng",  L".orf",  L".rw2",
        L".raf",  L".pef",  L".srw",
        L".mp4",  L".m4v",  L".mkv",  L".avi",  L".mov",  L".wmv",  L".webm", L".flv",
        L".mpg",  L".mpeg", L".3gp",  L".3g2",  L".m2ts", L".mts",  L".asf",
        L".mp3",  L".wav",  L".flac", L".aac",  L".ogg",  L".opus", L".m4a",  L".wma",
        L".alac", L".aiff", L".aif",
    };
    for (const std::wstring_view known : kKnownMediaExts) {
        if (detail::EqualsAsciiIgnoreCaseW(ext, known)) {
            return true;
        }
    }

    wchar_t ext_key[65]{};
    std::memcpy(ext_key, ext.data(), ext.size() * sizeof(wchar_t));
    ext_key[ext.size()] = L'\0';

    wchar_t val[128]{};
    DWORD cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CLASSES_ROOT, ext_key, L"PerceivedType",
            RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, val, &cb) == ERROR_SUCCESS &&
        cb >= sizeof(wchar_t)) {
        const std::wstring_view pt(val);
        if (detail::EqualsAsciiIgnoreCaseW(pt, L"image") ||
            detail::EqualsAsciiIgnoreCaseW(pt, L"video") ||
            detail::EqualsAsciiIgnoreCaseW(pt, L"audio")) {
            return true;
        }
    }

    cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CLASSES_ROOT, ext_key, L"Content Type",
            RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, val, &cb) == ERROR_SUCCESS &&
        cb >= sizeof(wchar_t)) {
        const std::wstring_view ct(val);
        if (detail::StartsWithAsciiIgnoreCaseW(ct, L"image/") ||
            detail::StartsWithAsciiIgnoreCaseW(ct, L"video/") ||
            detail::StartsWithAsciiIgnoreCaseW(ct, L"audio/")) {
            return true;
        }
    }

    return false;
}

// Routes non-elevated ShellExecuteExW launches through Medium-IL LiteShell.Watchdog.exe when
// the calling process runs with UIAccess=1, preventing child apps (Notepad, Terminal, Paint, etc.)
// from inheriting TokenUIAccess=1 / ZBID_UIACCESS windows / UIPI isolation.
[[nodiscard]] inline BridgeCallStatus TryShellExecuteViaMediumBridge(
    const wchar_t* verb,
    const wchar_t* file,
    const wchar_t* params,
    const wchar_t* directory,
    const wchar_t* class_name,
    ULONG f_mask,
    int show_cmd,
    bool attach_folder_site,
    uint8_t folder_sort_field,
    bool folder_sort_ascending,
    bool& out_succeeded,
    DWORD& out_err,
    uint32_t& out_pid,
    bool grant_foreground_rights = true,
    HMONITOR target_monitor = nullptr) noexcept {
    if (!IsCurrentProcessUiAccess() || file == nullptr || file[0] == L'\0') {
        return BridgeCallStatus::NotApplicable;
    }
    const std::wstring_view verb_sv = (verb != nullptr) ? std::wstring_view(verb) : std::wstring_view{};
    if (!verb_sv.empty() && detail::EqualsAsciiIgnoreCaseW(verb_sv, L"runas")) {
        return BridgeCallStatus::NotApplicable;
    }

    const std::wstring_view file_sv(file);
    const std::wstring_view params_sv = (params != nullptr) ? std::wstring_view(params) : std::wstring_view{};
    const std::wstring_view dir_sv = (directory != nullptr) ? std::wstring_view(directory) : std::wstring_view{};
    const std::wstring_view cls_sv = (class_name != nullptr) ? std::wstring_view(class_name) : std::wstring_view{};

    LaunchBridgeRequestHeader hdr{};
    hdr.magic = kProtocolMagic;
    hdr.op = static_cast<uint32_t>(LaunchBridgeOp::ShellExecute);
    hdr.f_mask = static_cast<uint32_t>(f_mask) & kSafeShellExecuteMask;
    if (!cls_sv.empty()) {
        hdr.f_mask |= SEE_MASK_CLASSNAME;
    }
    hdr.show_cmd = show_cmd;
    hdr.flags = 0;
    if (attach_folder_site) {
        hdr.flags |= kFlagAttachFolderSite;
        if (folder_sort_ascending) {
            hdr.flags |= kFlagFolderSortAscending;
        }
        hdr.folder_sort_field = folder_sort_field;
    }
    if (target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            hdr.flags |= kFlagHasTargetMonitor;
            hdr.monitor_pt_x = static_cast<int32_t>(
                mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left) / 2);
            hdr.monitor_pt_y = static_cast<int32_t>(
                mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top) / 2);
        }
    }
    hdr.verb_chars = static_cast<uint32_t>(verb_sv.size());
    hdr.file_chars = static_cast<uint32_t>(file_sv.size());
    hdr.params_chars = static_cast<uint32_t>(params_sv.size());
    hdr.dir_chars = static_cast<uint32_t>(dir_sv.size());
    hdr.class_chars = static_cast<uint32_t>(cls_sv.size());

    return detail::SendLaunchRequest(
        hdr, verb_sv, file_sv, params_sv, dir_sv, cls_sv,
        out_succeeded, out_err, out_pid, grant_foreground_rights);
}

[[nodiscard]] inline BridgeCallStatus TryCreateProcessViaMediumBridge(
    std::wstring_view command_line,
    std::wstring_view working_dir,
    int show_cmd,
    bool& out_succeeded,
    DWORD& out_err,
    uint32_t& out_pid,
    bool grant_foreground_rights = true) noexcept {
    if (!IsCurrentProcessUiAccess() || command_line.empty()) {
        return BridgeCallStatus::NotApplicable;
    }

    LaunchBridgeRequestHeader hdr{};
    hdr.magic = kProtocolMagic;
    hdr.op = static_cast<uint32_t>(LaunchBridgeOp::CreateProcessCmd);
    hdr.show_cmd = show_cmd;
    hdr.file_chars = static_cast<uint32_t>(command_line.size());
    hdr.dir_chars = static_cast<uint32_t>(working_dir.size());

    return detail::SendLaunchRequest(
        hdr, {}, command_line, {}, working_dir, {},
        out_succeeded, out_err, out_pid, grant_foreground_rights);
}

} // namespace liteshell::launch_bridge
