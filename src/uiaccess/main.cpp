#include <windows.h>
#include <dwmapi.h>
#include <imm.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/Constants.h"
#include "common/UiAccessProtocol.h"
#include "common/WorkspaceRecoveryShm.h"
#include "os/input/InputHookThread.h"

namespace {

using namespace liteshell;
using namespace liteshell::uiaccess;

constexpr uint32_t kEmergencyRestartHostActionId = 40u;
constexpr uint32_t kEmergencyFallbackExplorerActionId = 41u;
constexpr WORD kThumbBarClickCommandCode = 0x1800u; // THBN_CLICKED

[[nodiscard]] bool ReadExactPipeOverlapped(
    HANDLE pipe, void* dst, DWORD bytes, HANDLE stop_event) noexcept {
    auto* out = static_cast<uint8_t*>(dst);
    DWORD total = 0;
    HANDLE io_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_ev == nullptr) {
        return false;
    }
    while (total < bytes) {
        ::ResetEvent(io_ev);
        OVERLAPPED ov{};
        ov.hEvent = io_ev;
        DWORD read = 0;
        const BOOL ok = ::ReadFile(pipe, out + total, bytes - total, &read, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(io_ev);
                return false;
            }
            HANDLE handles[2] = {io_ev, stop_event};
            const DWORD wait = ::WaitForMultipleObjects(
                stop_event != nullptr ? 2u : 1u, handles, FALSE, INFINITE);
            if (wait != WAIT_OBJECT_0) {
                ::CancelIoEx(pipe, &ov);
                DWORD ignored = 0;
                (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                ::CloseHandle(io_ev);
                return false;
            }
            if (!::GetOverlappedResult(pipe, &ov, &read, FALSE) || read == 0) {
                ::CloseHandle(io_ev);
                return false;
            }
        } else if (read == 0) {
            ::CloseHandle(io_ev);
            return false;
        }
        total += read;
    }
    ::CloseHandle(io_ev);
    return true;
}

[[nodiscard]] bool WriteExactPipeOverlapped(
    HANDLE pipe, const void* src, DWORD bytes, HANDLE stop_event, DWORD timeout_ms = 2000) noexcept {
    const auto* in = static_cast<const uint8_t*>(src);
    DWORD total = 0;
    HANDLE io_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_ev == nullptr) {
        return false;
    }
    while (total < bytes) {
        ::ResetEvent(io_ev);
        OVERLAPPED ov{};
        ov.hEvent = io_ev;
        DWORD written = 0;
        const BOOL ok = ::WriteFile(pipe, in + total, bytes - total, &written, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(io_ev);
                return false;
            }
            HANDLE handles[2] = {io_ev, stop_event};
            const DWORD wait = ::WaitForMultipleObjects(
                stop_event != nullptr ? 2u : 1u, handles, FALSE, timeout_ms);
            if (wait != WAIT_OBJECT_0) {
                ::CancelIoEx(pipe, &ov);
                DWORD ignored = 0;
                (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                ::CloseHandle(io_ev);
                return false;
            }
            if (!::GetOverlappedResult(pipe, &ov, &written, FALSE) || written == 0) {
                ::CloseHandle(io_ev);
                return false;
            }
        } else if (written == 0) {
            ::CloseHandle(io_ev);
            return false;
        }
        total += written;
    }
    ::CloseHandle(io_ev);
    return true;
}

[[nodiscard]] bool IsCurrentProcessUiAccess() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    DWORD uiaccess = 0;
    DWORD ret_len = 0;
    const bool ok =
        ::GetTokenInformation(token, TokenUIAccess, &uiaccess, sizeof(uiaccess), &ret_len) != FALSE &&
        uiaccess != 0;
    ::CloseHandle(token);
    return ok;
}

[[nodiscard]] std::wstring QueryProcessImagePath(HANDLE process_handle) {
    std::wstring path(512, L'\0');
    for (int attempt = 0; attempt < 4; ++attempt) {
        DWORD cap = static_cast<DWORD>(path.size());
        if (::QueryFullProcessImageNameW(process_handle, 0, path.data(), &cap)) {
            path.resize(cap);
            return path;
        }
        if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
        path.resize(path.size() * 2);
    }
    return {};
}

[[nodiscard]] std::wstring GetExpectedHostImagePath() {
    std::wstring self = QueryProcessImagePath(::GetCurrentProcess());
    if (self.empty()) {
        return {};
    }
    const size_t slash = self.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    return self.substr(0, slash + 1) + kHostExecutableName;
}

[[nodiscard]] bool EqualsIgnoreCasePath(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               a.data(), static_cast<int>(a.size()),
               b.data(), static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool SameProcessUserSid(HANDLE proc_a, HANDLE proc_b) noexcept {
    HANDLE tok_a = nullptr;
    HANDLE tok_b = nullptr;
    if (!::OpenProcessToken(proc_a, TOKEN_QUERY, &tok_a)) {
        return false;
    }
    if (!::OpenProcessToken(proc_b, TOKEN_QUERY, &tok_b)) {
        ::CloseHandle(tok_a);
        return false;
    }

    auto read_user_sid = [](HANDLE tok, std::vector<uint8_t>& buf) -> PSID {
        DWORD needed = 0;
        (void)::GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
        if (needed == 0 || needed > 4096) {
            return nullptr;
        }
        buf.resize(needed);
        if (!::GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed)) {
            return nullptr;
        }
        return reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid;
    };

    std::vector<uint8_t> buf_a;
    std::vector<uint8_t> buf_b;
    PSID sid_a = read_user_sid(tok_a, buf_a);
    PSID sid_b = read_user_sid(tok_b, buf_b);
    const bool same = (sid_a != nullptr && sid_b != nullptr && ::EqualSid(sid_a, sid_b) != FALSE);

    ::CloseHandle(tok_b);
    ::CloseHandle(tok_a);
    return same;
}

// Verify the target host_pid owns a live LiteShell_HostControlWnd window so a
// suspended/hollowed decoy LiteShell.Host.exe cannot recruit LiteShell.UIAccess.exe.
[[nodiscard]] bool DoesProcessOwnHostControlWindow(uint32_t host_pid) noexcept {
    struct ProbeCtx {
        uint32_t target_pid = 0;
        bool found = false;
    };
    ProbeCtx ctx{host_pid, false};
    (void)::EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<ProbeCtx*>(lp);
            DWORD pid = 0;
            (void)::GetWindowThreadProcessId(hwnd, &pid);
            if (pid != c->target_pid) {
                return TRUE;
            }
            wchar_t cls[64]{};
            const int len = ::GetClassNameW(hwnd, cls, 64);
            if (len > 0 && std::wstring_view(cls, static_cast<size_t>(len)) == kHostControlWindowClass) {
                c->found = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

[[nodiscard]] uint32_t ParseUintFlagFromCommandLine(
    const wchar_t* cmd_line, std::wstring_view flag_name) noexcept {
    if (cmd_line == nullptr) {
        return 0;
    }
    std::wstring_view sv(cmd_line);
    const size_t pos = sv.find(flag_name);
    if (pos == std::wstring_view::npos) {
        return 0;
    }
    size_t i = pos + flag_name.size();
    while (i < sv.size() && (sv[i] == L' ' || sv[i] == L'\t' || sv[i] == L'=')) {
        ++i;
    }
    uint64_t val = 0;
    bool has_digit = false;
    while (i < sv.size() && sv[i] >= L'0' && sv[i] <= L'9') {
        has_digit = true;
        val = val * 10u + static_cast<uint64_t>(sv[i] - L'0');
        if (val > 0xFFFFFFFFULL) {
            return 0;
        }
        ++i;
    }
    return has_digit ? static_cast<uint32_t>(val) : 0u;
}

[[nodiscard]] HANDLE ConnectVerifiedPipeChannel(
    const std::wstring& pipe_name,
    uint32_t expected_host_pid,
    ChannelRole role,
    bool is_uiaccess) noexcept {
    for (int attempt = 0; attempt < 40; ++attempt) {
        HANDLE pipe = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            ULONG server_pid = 0;
            if (!::GetNamedPipeServerProcessId(pipe, &server_pid) ||
                server_pid != expected_host_pid) {
                ::CloseHandle(pipe);
                return INVALID_HANDLE_VALUE;
            }

            ChannelHello hello{};
            hello.role = static_cast<uint32_t>(role);
            hello.helper_pid = ::GetCurrentProcessId();
            hello.is_uiaccess = is_uiaccess ? 1u : 0u;
            if (!WriteExactPipeOverlapped(pipe, &hello, static_cast<DWORD>(sizeof(hello)), nullptr)) {
                ::CloseHandle(pipe);
                return INVALID_HANDLE_VALUE;
            }
            return pipe;
        }

        const DWORD err = ::GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            (void)::WaitNamedPipeW(pipe_name.c_str(), 150);
            continue;
        }
        ::Sleep(50);
    }
    return INVALID_HANDLE_VALUE;
}

bool ImmediateEmergencyInterceptor(uint32_t action_id, void* /*ctx*/) noexcept {
    if (action_id != kEmergencyRestartHostActionId &&
        action_id != kEmergencyFallbackExplorerActionId) {
        return false;
    }
    HANDLE h = ::OpenMutexW(SYNCHRONIZE, FALSE, kWatchdogMutexName);
    if (h != nullptr) {
        ::CloseHandle(h);
        return true;
    }
    return ::GetLastError() == ERROR_ACCESS_DENIED;
}

[[nodiscard]] bool IsAllowedTrayCallbackEvent(WORD code) noexcept {
    switch (code) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_CONTEXTMENU:
        case NIN_SELECT:
        case NIN_KEYSELECT:
        case NIN_BALLOONSHOW:
        case NIN_BALLOONHIDE:
        case NIN_BALLOONTIMEOUT:
        case NIN_BALLOONUSERCLICK:
        case NIN_POPUPOPEN:
        case NIN_POPUPCLOSE:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool IsAllowlistedAccessibilityExePath(const wchar_t* full_path) noexcept {
    if (full_path == nullptr || *full_path == L'\0') {
        return false;
    }
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len == 0 || sys_len >= MAX_PATH - 32) {
        return false;
    }
    std::wstring prefix(sys_dir, sys_len);
    if (!prefix.empty() && prefix.back() != L'\\') {
        prefix.push_back(L'\\');
    }
    const size_t path_len = std::wcslen(full_path);
    if (path_len <= prefix.size() || _wcsnicmp(full_path, prefix.c_str(), prefix.size()) != 0) {
        return false;
    }
    const wchar_t* exe_name = full_path + prefix.size();
    return _wcsicmp(exe_name, L"Narrator.exe") == 0 ||
           _wcsicmp(exe_name, L"Magnify.exe") == 0 ||
           _wcsicmp(exe_name, L"LiveCaptions.exe") == 0 ||
           _wcsicmp(exe_name, L"VoiceAccess.exe") == 0;
}

[[nodiscard]] bool IsAllowedCrossUipiMessage(UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    switch (msg) {
        case WM_CLOSE:
        case WM_CANCELMODE:
        case WM_INPUTLANGCHANGEREQUEST:
            return true;
        case WM_COMMAND:
            // Only permit ITaskbarList3 thumbnail toolbar clicks (HIWORD(wparam) == THBN_CLICKED).
            return HIWORD(wparam) == kThumbBarClickCommandCode && lparam == 0;
        case WM_SYSCOMMAND: {
            const WPARAM cmd = wparam & 0xFFF0u;
            return cmd == SC_MINIMIZE || cmd == SC_RESTORE ||
                   cmd == SC_MAXIMIZE || cmd == SC_CLOSE;
        }
        default:
            // Tray icon callback messages live in WM_USER..0xFFFF and carry a tray mouse/NIN code
            // in LOWORD(lparam) (v3: lparam == event; v4: MAKELPARAM(event, uid)).
            if (msg >= WM_USER && msg <= 0xFFFFu) {
                return IsAllowedTrayCallbackEvent(LOWORD(static_cast<DWORD_PTR>(lparam)));
            }
            return false;
    }
}

[[nodiscard]] bool IsAllowedImeControlCommand(WPARAM cmd) noexcept {
    constexpr WPARAM kImcGetConversionMode = 0x0001u;
    constexpr WPARAM kImcSetConversionMode = 0x0002u;
    constexpr WPARAM kImcGetSentenceMode = 0x0003u;
    constexpr WPARAM kImcSetSentenceMode = 0x0004u;
    constexpr WPARAM kImcGetOpenStatus = 0x0005u;
    constexpr WPARAM kImcSetOpenStatus = 0x0006u;
    switch (cmd) {
        case kImcGetConversionMode:
        case kImcSetConversionMode:
        case kImcGetSentenceMode:
        case kImcSetSentenceMode:
        case kImcGetOpenStatus:
        case kImcSetOpenStatus:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] INPUT MakeHelperKeyInput(WORD vk, bool key_up, bool extended = false) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (key_up ? KEYEVENTF_KEYUP : 0u) | (extended ? KEYEVENTF_EXTENDEDKEY : 0u);
    in.ki.dwExtraInfo = kInputInjectionSignature;
    return in;
}

[[nodiscard]] bool ExecuteFixedKeyIntent(FixedKeyIntent intent, DWORD& out_err) noexcept {
    out_err = 0;
    INPUT inputs[20]{};
    UINT count = 0;

    switch (intent) {
        case FixedKeyIntent::PulseMaskKey: {
            inputs[0].type = INPUT_KEYBOARD;
            inputs[0].ki.wVk = 0xE8;
            inputs[0].ki.dwExtraInfo = kInputInjectionSignature;
            inputs[1].type = INPUT_KEYBOARD;
            inputs[1].ki.wVk = 0xE8;
            inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
            inputs[1].ki.dwExtraInfo = kInputInjectionSignature;
            count = 2;
            break;
        }
        case FixedKeyIntent::ToggleCapsLock: {
            inputs[0].type = INPUT_KEYBOARD;
            inputs[0].ki.wVk = VK_CAPITAL;
            inputs[0].ki.dwExtraInfo = kInputInjectionSignature;
            inputs[1].type = INPUT_KEYBOARD;
            inputs[1].ki.wVk = VK_CAPITAL;
            inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
            inputs[1].ki.dwExtraInfo = kInputInjectionSignature;
            count = 2;
            break;
        }
        case FixedKeyIntent::PasteCtrlV:
        case FixedKeyIntent::PasteShiftInsert: {
            static constexpr WORD kModifiersToRelease[] = {
                VK_LWIN, VK_RWIN,
                VK_MENU, VK_LMENU, VK_RMENU,
                VK_SHIFT, VK_LSHIFT, VK_RSHIFT,
                VK_CONTROL, VK_LCONTROL, VK_RCONTROL,
            };
            for (WORD vk : kModifiersToRelease) {
                if ((::GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0 && count < 16u) {
                    const bool ext =
                        (vk == VK_LWIN || vk == VK_RWIN || vk == VK_RMENU || vk == VK_RCONTROL);
                    inputs[count++] = MakeHelperKeyInput(vk, true, ext);
                }
            }
            if (intent == FixedKeyIntent::PasteShiftInsert) {
                inputs[count++] = MakeHelperKeyInput(VK_SHIFT, false);
                inputs[count++] = MakeHelperKeyInput(VK_INSERT, false, true);
                inputs[count++] = MakeHelperKeyInput(VK_INSERT, true, true);
                inputs[count++] = MakeHelperKeyInput(VK_SHIFT, true);
            } else {
                inputs[count++] = MakeHelperKeyInput(VK_CONTROL, false);
                inputs[count++] = MakeHelperKeyInput('V', false);
                inputs[count++] = MakeHelperKeyInput('V', true);
                inputs[count++] = MakeHelperKeyInput(VK_CONTROL, true);
            }
            break;
        }
        default:
            out_err = ERROR_INVALID_PARAMETER;
            return false;
    }

    ::SetLastError(0);
    const UINT sent = ::SendInput(count, inputs, sizeof(INPUT));
    if (sent == count) {
        return true;
    }
    out_err = ::GetLastError();
    return false;
}

[[nodiscard]] RpcResponse ExecuteRpcRequest(const RpcRequest& req) noexcept {
    RpcResponse resp{};
    if (req.magic != kProtocolMagic) {
        resp.win32_error = ERROR_INVALID_DATA;
        return resp;
    }

    const auto op = static_cast<RpcOp>(req.op);
    switch (op) {
        case RpcOp::SendFixedKeyIntent: {
            DWORD err = 0;
            const bool ok = ExecuteFixedKeyIntent(static_cast<FixedKeyIntent>(req.u32_a), err);
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = err;
            return resp;
        }

        case RpcOp::SetWindowPos: {
            HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
            if (hwnd == nullptr || !::IsWindow(hwnd)) {
                resp.win32_error = ERROR_INVALID_WINDOW_HANDLE;
                return resp;
            }
            HWND insert_after = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd_aux));
            UINT flags = req.u32_a;
            if (::IsHungAppWindow(hwnd)) {
                flags |= SWP_ASYNCWINDOWPOS;
            }
            ::SetLastError(0);
            const BOOL ok = ::SetWindowPos(
                hwnd, insert_after, req.x, req.y, req.cx, req.cy, flags);
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = ok ? 0u : ::GetLastError();
            return resp;
        }

        case RpcOp::ShowWindow: {
            HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
            if (hwnd == nullptr || !::IsWindow(hwnd)) {
                resp.win32_error = ERROR_INVALID_WINDOW_HANDLE;
                return resp;
            }
            const int cmd_show = static_cast<int>(req.u32_a);
            // Always use ShowWindowAsync inside the RPC thread so a hung elevated window
            // can never wedge rpc_thread or stall Host.
            ::SetLastError(0);
            const BOOL ok = ::ShowWindowAsync(hwnd, cmd_show);
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = ok ? 0u : ::GetLastError();
            return resp;
        }

        case RpcOp::PostMessage:
        case RpcOp::SendNotifyMessage: {
            HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
            const UINT msg = static_cast<UINT>(req.u32_a);
            const WPARAM wp = static_cast<WPARAM>(req.wparam);
            const LPARAM lp = static_cast<LPARAM>(req.lparam);
            if (hwnd == nullptr || !::IsWindow(hwnd)) {
                resp.win32_error = ERROR_INVALID_WINDOW_HANDLE;
                return resp;
            }
            if (!IsAllowedCrossUipiMessage(msg, wp, lp)) {
                resp.win32_error = ERROR_ACCESS_DENIED;
                return resp;
            }
            ::SetLastError(0);
            const BOOL ok = (op == RpcOp::PostMessage)
                ? ::PostMessageW(hwnd, msg, wp, lp)
                : ::SendNotifyMessageW(hwnd, msg, wp, lp);
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = ok ? 0u : ::GetLastError();
            return resp;
        }

        case RpcOp::SendImeControl: {
            HWND ime_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
            const WPARAM cmd = static_cast<WPARAM>(req.wparam);
            const LPARAM data = static_cast<LPARAM>(req.lparam);
            if (ime_hwnd == nullptr || !::IsWindow(ime_hwnd)) {
                resp.win32_error = ERROR_INVALID_WINDOW_HANDLE;
                return resp;
            }
            if (!IsAllowedImeControlCommand(cmd)) {
                resp.win32_error = ERROR_ACCESS_DENIED;
                return resp;
            }
            const UINT timeout_ms = (std::clamp)(req.u32_a, 20u, 500u);
            DWORD_PTR res = 0;
            ::SetLastError(0);
            const LRESULT sent = ::SendMessageTimeoutW(
                ime_hwnd,
                WM_IME_CONTROL,
                cmd,
                data,
                SMTO_ABORTIFHUNG | SMTO_BLOCK,
                timeout_ms,
                &res);
            resp.succeeded = (sent != 0) ? 1u : 0u;
            resp.win32_error = resp.succeeded ? 0u : ::GetLastError();
            resp.lresult = static_cast<int64_t>(res);
            return resp;
        }

        case RpcOp::QueryAsyncInputMask: {
            uint32_t mask = 0;
            if ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) mask |= AsyncInputBit::kLButton;
            if ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) mask |= AsyncInputBit::kRButton;
            if ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) mask |= AsyncInputBit::kMButton;
            if ((::GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0) mask |= AsyncInputBit::kXButton1;
            if ((::GetAsyncKeyState(VK_XBUTTON2) & 0x8000) != 0) mask |= AsyncInputBit::kXButton2;
            if ((::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) mask |= AsyncInputBit::kEscape;
            if ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) mask |= AsyncInputBit::kShift;
            if ((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) mask |= AsyncInputBit::kControl;
            if ((::GetAsyncKeyState(VK_MENU) & 0x8000) != 0) mask |= AsyncInputBit::kMenu;
            resp.succeeded = 1u;
            resp.win32_error = 0u;
            resp.lresult = static_cast<int64_t>(mask);
            return resp;
        }

        case RpcOp::ActivateWindow: {
            HWND target = reinterpret_cast<HWND>(static_cast<uintptr_t>(req.hwnd));
            if (target == nullptr || !::IsWindow(target)) {
                resp.win32_error = ERROR_INVALID_WINDOW_HANDLE;
                return resp;
            }
            if (req.u32_a != 0) {
                (void)::AllowSetForegroundWindow(req.u32_a);
            }
            DWORD target_pid = 0;
            (void)::GetWindowThreadProcessId(target, &target_pid);
            if (target_pid != 0) {
                (void)::AllowSetForegroundWindow(target_pid);
            }
            os::InputHookThread::InjectDummyMaskKey();
            BOOL ok = FALSE;
            if (::IsIconic(target)) {
                ::SwitchToThisWindow(target, TRUE);
                ok = TRUE;
            } else {
                ok = ::SetForegroundWindow(target);
                if (!ok) {
                    ::SwitchToThisWindow(target, TRUE);
                    ok = (::GetForegroundWindow() == target);
                }
            }
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = ok ? 0u : ::GetLastError();
            return resp;
        }

        case RpcOp::TerminateAccessibilityApp: {
            const DWORD target_pid = req.u32_a;
            if (target_pid == 0 || target_pid == ::GetCurrentProcessId()) {
                resp.win32_error = ERROR_INVALID_PARAMETER;
                return resp;
            }
            DWORD cur_session = 0;
            DWORD target_session = 0;
            if (::ProcessIdToSessionId(::GetCurrentProcessId(), &cur_session) == FALSE ||
                ::ProcessIdToSessionId(target_pid, &target_session) == FALSE ||
                cur_session != target_session) {
                resp.win32_error = ERROR_ACCESS_DENIED;
                return resp;
            }
            HANDLE proc = ::OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, target_pid);
            if (proc == nullptr) {
                resp.win32_error = ::GetLastError();
                return resp;
            }
            wchar_t image_path[MAX_PATH * 2] = {};
            DWORD image_len = static_cast<DWORD>(std::size(image_path));
            bool ok = false;
            DWORD err = ERROR_ACCESS_DENIED;
            if (SameProcessUserSid(::GetCurrentProcess(), proc) &&
                ::QueryFullProcessImageNameW(proc, 0, image_path, &image_len) != FALSE &&
                IsAllowlistedAccessibilityExePath(image_path)) {
                ::SetLastError(0);
                if (::TerminateProcess(proc, 0) != FALSE) {
                    ok = true;
                    err = 0;
                } else {
                    err = ::GetLastError();
                }
            }
            ::CloseHandle(proc);
            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = err;
            return resp;
        }

        default:
            resp.win32_error = ERROR_INVALID_FUNCTION;
            return resp;
    }
}

void ApplyHookSyncFrame(
    os::InputHookThread& hook,
    const HookSyncFrame& frame,
    std::atomic<bool>& clean_shutdown) noexcept {
    if (frame.magic != kProtocolMagic) {
        return;
    }
    const auto cmd = static_cast<HookCmd>(frame.cmd);
    switch (cmd) {
        case HookCmd::ResetAndSync: {
            HWND target_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_a));
            HWND ime_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_b));
            HWND nav_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_c));
            HWND alttab_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_d));

            if (!hook.IsRunning()) {
                (void)hook.Start(target_hwnd, frame.u32_a);
                hook.SetImmediateActionInterceptor(&ImmediateEmergencyInterceptor, nullptr);
            } else {
                hook.SetTargetWindow(target_hwnd, frame.u32_a);
            }

            hook.ClearAllShortcuts();
            hook.SetSingleWinKeyEnabled((frame.flags & (1u << 0)) != 0);
            hook.SetWinComboPassthroughEnabled((frame.flags & (1u << 1)) != 0);
            hook.SetImeToggleObserverWindow(ime_hwnd, frame.u32_b);
            hook.SetTransientNavigationWindow(nav_hwnd, (frame.flags & (1u << 2)) != 0);
            hook.SetAltTabTargetWindow(alttab_hwnd, frame.u32_c);
            hook.SetAltTabEnabled((frame.flags & (1u << 3)) != 0);
            if (frame.hash_count > 0) {
                const uint32_t cnt = (std::min)(frame.hash_count, kMaxPassthroughHashes);
                hook.SetPassthroughProcessHashes(std::span<const uint64_t>(frame.hashes, cnt));
            }
            hook.NotifyMainThreadHeartbeat();
            break;
        }
        case HookCmd::RegisterShortcut: {
            os::HotkeyChord chord{};
            chord.modifiers = static_cast<uint8_t>(frame.u32_b & 0xFFu);
            chord.vk_code = static_cast<uint8_t>(frame.u32_c & 0xFFu);
            (void)hook.RegisterShortcut(frame.u32_a, chord, frame.u32_d != 0);
            break;
        }
        case HookCmd::UnregisterShortcut: {
            os::HotkeyChord chord{};
            chord.modifiers = static_cast<uint8_t>(frame.u32_b & 0xFFu);
            chord.vk_code = static_cast<uint8_t>(frame.u32_c & 0xFFu);
            hook.UnregisterShortcut(chord);
            break;
        }
        case HookCmd::ClearShortcuts:
            hook.ClearAllShortcuts();
            break;
        case HookCmd::SetSingleWinEnabled:
            hook.SetSingleWinKeyEnabled(frame.u32_a != 0);
            break;
        case HookCmd::SetWinPassthroughEnabled:
            hook.SetWinComboPassthroughEnabled(frame.u32_a != 0);
            break;
        case HookCmd::SetPassthroughHashes: {
            const uint32_t cnt = (std::min)(frame.hash_count, kMaxPassthroughHashes);
            hook.SetPassthroughProcessHashes(std::span<const uint64_t>(frame.hashes, cnt));
            break;
        }
        case HookCmd::SetImeObserver: {
            HWND ime_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_a));
            hook.SetImeToggleObserverWindow(ime_hwnd, frame.u32_a);
            break;
        }
        case HookCmd::SetTransientNav: {
            HWND nav_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_a));
            hook.SetTransientNavigationWindow(nav_hwnd, frame.u32_a != 0);
            break;
        }
        case HookCmd::SetAltTabTarget: {
            HWND alttab_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(frame.hwnd_a));
            hook.SetAltTabTargetWindow(alttab_hwnd, frame.u32_a);
            break;
        }
        case HookCmd::SetAltTabEnabled:
            hook.SetAltTabEnabled(frame.u32_a != 0);
            break;
        case HookCmd::EndAltTabSession:
            hook.EndAltTabSessionFromUi();
            break;
        case HookCmd::NotifyMouseActivity:
            hook.NotifyMouseOrPointerActivity();
            break;
        case HookCmd::SessionUnlockOrResume:
            hook.OnSessionUnlockOrPowerResume();
            break;
        case HookCmd::Heartbeat:
            hook.NotifyMainThreadHeartbeat();
            break;
        case HookCmd::ShutdownClean:
            clean_shutdown.store(true, std::memory_order_release);
            break;
        default:
            break;
    }
}

[[nodiscard]] bool IsHostCleanExitAcked() noexcept {
    HANDLE ev = ::OpenEventW(SYNCHRONIZE, FALSE, kCleanExitAckEventName);
    if (ev == nullptr) {
        return false;
    }
    const bool signaled = (::WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
    ::CloseHandle(ev);
    return signaled;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR lpCmdLine, int) {
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    const uint32_t host_pid = ParseUintFlagFromCommandLine(lpCmdLine, L"--host-pid");
    const uint32_t pipe_gen = ParseUintFlagFromCommandLine(lpCmdLine, L"--pipe-gen");
    if (host_pid == 0 || host_pid == ::GetCurrentProcessId()) {
        return 1;
    }

    HANDLE host_proc = ::OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, host_pid);
    if (host_proc == nullptr) {
        return 2;
    }

    // Strict peer verification: only serve a live LiteShell.Host.exe from our own install
    // directory running under the same user SID and session, and owning LiteShell_HostControlWnd.
    const std::wstring expected_host_path = GetExpectedHostImagePath();
    const std::wstring actual_host_path = QueryProcessImagePath(host_proc);
    DWORD self_session = 0;
    DWORD host_session = 0;
    const bool peer_ok =
        !expected_host_path.empty() &&
        !actual_host_path.empty() &&
        EqualsIgnoreCasePath(expected_host_path, actual_host_path) &&
        ::ProcessIdToSessionId(::GetCurrentProcessId(), &self_session) &&
        ::ProcessIdToSessionId(host_pid, &host_session) &&
        self_session == host_session &&
        SameProcessUserSid(::GetCurrentProcess(), host_proc) &&
        DoesProcessOwnHostControlWindow(host_pid);
    if (!peer_ok) {
        ::CloseHandle(host_proc);
        return 3;
    }

    const bool is_uiaccess = IsCurrentProcessUiAccess();
    const std::wstring pipe_name = BuildSessionUiAccessPipeName(self_session, host_pid, pipe_gen);

    HANDLE hook_pipe = ConnectVerifiedPipeChannel(
        pipe_name, host_pid, ChannelRole::HookSync, is_uiaccess);
    if (hook_pipe == INVALID_HANDLE_VALUE) {
        ::CloseHandle(host_proc);
        return 4;
    }

    HANDLE rpc_pipe = ConnectVerifiedPipeChannel(
        pipe_name, host_pid, ChannelRole::Rpc, is_uiaccess);
    if (rpc_pipe == INVALID_HANDLE_VALUE) {
        ::CloseHandle(hook_pipe);
        ::CloseHandle(host_proc);
        return 5;
    }

    HANDLE stop_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event == nullptr) {
        ::CloseHandle(rpc_pipe);
        ::CloseHandle(hook_pipe);
        ::CloseHandle(host_proc);
        return 6;
    }

    std::atomic<bool> clean_shutdown{false};
    os::InputHookThread input_hook;

    std::thread hook_sync_thread([&]() {
        HookSyncFrame frame{};
        while (ReadExactPipeOverlapped(
            hook_pipe, &frame, static_cast<DWORD>(sizeof(frame)), stop_event)) {
            ApplyHookSyncFrame(input_hook, frame, clean_shutdown);
            if (clean_shutdown.load(std::memory_order_acquire)) {
                break;
            }
        }
        ::SetEvent(stop_event);
    });

    std::thread rpc_thread([&]() {
        RpcRequest req{};
        while (ReadExactPipeOverlapped(
            rpc_pipe, &req, static_cast<DWORD>(sizeof(req)), stop_event)) {
            const RpcResponse resp = ExecuteRpcRequest(req);
            if (!WriteExactPipeOverlapped(
                    rpc_pipe, &resp, static_cast<DWORD>(sizeof(resp)), stop_event)) {
                break;
            }
        }
        ::SetEvent(stop_event);
    });

    HANDLE wait_handles[2] = {host_proc, stop_event};
    const DWORD wait_res = ::WaitForMultipleObjects(2u, wait_handles, FALSE, INFINITE);

    // Signal both worker threads to abort pending overlapped pipe I/O BEFORE closing handles.
    ::SetEvent(stop_event);

    // Bounded self-termination failsafe: Medium-IL Watchdog cannot TerminateProcess a MediumPlus
    // helper, so if teardown or a foreign Win32 call ever wedges > 2000 ms, self-terminate cleanly.
    std::atomic<bool> teardown_done{false};
    std::thread exit_failsafe([&teardown_done]() {
        ::Sleep(2000);
        if (!teardown_done.load(std::memory_order_acquire)) {
            ::ExitProcess(0);
        }
    });
    exit_failsafe.detach();

    // Tear down hooks immediately so keyboard/mouse never hang.
    input_hook.SetImmediateActionInterceptor(nullptr, nullptr);
    input_hook.Stop();

    // If Host died abnormally (not a clean shutdown), restore any High-IL windows that were
    // hidden on inactive virtual workspaces while we still hold TokenUIAccess=1.
    // Wait up to 3000 ms for Host process exit (covers minidump writing on crash).
    if (!clean_shutdown.load(std::memory_order_acquire)) {
        const bool host_exited =
            (wait_res == WAIT_OBJECT_0) ||
            (::WaitForSingleObject(host_proc, 3000) == WAIT_OBJECT_0);
        if (host_exited && !IsHostCleanExitAcked()) {
            (void)workspace_recovery::RestoreHiddenWindowsFromShmEx();
        }
    }

    if (hook_sync_thread.joinable()) {
        hook_sync_thread.join();
    }
    if (rpc_thread.joinable()) {
        rpc_thread.join();
    }

    // Close pipe handles ONLY after both reader threads have joined.
    ::CloseHandle(hook_pipe);
    ::CloseHandle(rpc_pipe);
    ::CloseHandle(stop_event);
    ::CloseHandle(host_proc);

    teardown_done.store(true, std::memory_order_release);
    return 0;
}
