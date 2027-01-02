#include "os/pch.h"
#include "os/system/UiAccessClient.h"

#include "common/Logger.h"
#include "os/input/InputHookThread.h"

namespace liteshell::os {

namespace {

using namespace liteshell::uiaccess;

[[nodiscard]] bool WriteAllOverlappedOrSync(
    HANDLE pipe, const void* src, DWORD bytes, HANDLE stop_ev, HANDLE cancel_ev = nullptr) noexcept {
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
        BOOL ok = ::WriteFile(pipe, in + total, bytes - total, &written, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(io_ev);
                return false;
            }
            HANDLE handles[3]{io_ev, nullptr, nullptr};
            DWORD count = 1;
            if (stop_ev != nullptr) handles[count++] = stop_ev;
            if (cancel_ev != nullptr) handles[count++] = cancel_ev;
            const DWORD wait = ::WaitForMultipleObjects(count, handles, FALSE, 500);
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

[[nodiscard]] bool ReadAllOverlapped(HANDLE pipe, void* dst, DWORD bytes, HANDLE stop_ev, DWORD timeout_ms) noexcept {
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
        BOOL ok = ::ReadFile(pipe, out + total, bytes - total, &read, &ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                ::CloseHandle(io_ev);
                return false;
            }
            HANDLE handles[2] = {io_ev, stop_ev};
            const DWORD wait = ::WaitForMultipleObjects(
                stop_ev != nullptr ? 2u : 1u, handles, FALSE, timeout_ms);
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

[[nodiscard]] std::wstring GetCurrentExeDirectory() {
    std::wstring path(512, L'\0');
    for (int attempt = 0; attempt < 4; ++attempt) {
        const DWORD len = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return {};
        }
        if (len < path.size() - 1) {
            path.resize(len);
            const size_t slash = path.find_last_of(L"\\/");
            return (slash != std::wstring::npos) ? path.substr(0, slash) : std::wstring{};
        }
        path.resize(path.size() * 2);
    }
    return {};
}

[[nodiscard]] bool StartsWithPathDirInsensitive(std::wstring_view path, std::wstring_view prefix) noexcept {
    if (prefix.empty() || path.size() < prefix.size()) {
        return false;
    }
    if (::CompareStringOrdinal(
            path.data(), static_cast<int>(prefix.size()),
            prefix.data(), static_cast<int>(prefix.size()),
            TRUE) != CSTR_EQUAL) {
        return false;
    }
    return path.size() == prefix.size() || path[prefix.size()] == L'\\' || path[prefix.size()] == L'/';
}

[[nodiscard]] bool IsUnderTrustedUiAccessDirectory(std::wstring_view dir) noexcept {
    auto check_env = [&](const wchar_t* var_name) -> bool {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = ::GetEnvironmentVariableW(var_name, buf, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return false;
        }
        return StartsWithPathDirInsensitive(dir, std::wstring_view(buf, len));
    };
    return check_env(L"ProgramFiles") ||
           check_env(L"ProgramFiles(x86)") ||
           check_env(L"SystemRoot");
}

[[nodiscard]] std::wstring QueryProcessImagePath(HANDLE proc) {
    std::wstring path(512, L'\0');
    for (int attempt = 0; attempt < 4; ++attempt) {
        DWORD cap = static_cast<DWORD>(path.size());
        if (::QueryFullProcessImageNameW(proc, 0, path.data(), &cap)) {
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

[[nodiscard]] bool IsProcessTokenUiAccess(HANDLE proc) noexcept {
    HANDLE tok = nullptr;
    if (!::OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        return false;
    }
    DWORD val = 0;
    DWORD ret = 0;
    const bool ok =
        ::GetTokenInformation(tok, TokenUIAccess, &val, sizeof(val), &ret) != FALSE && val != 0;
    ::CloseHandle(tok);
    return ok;
}

[[nodiscard]] bool IsCurrentProcessAlreadyUiAccess() noexcept {
    return IsProcessTokenUiAccess(::GetCurrentProcess());
}

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               a.data(), static_cast<int>(a.size()),
               b.data(), static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] HANDLE CreateOwnerOnlyPipeInstance(
    const std::wstring& pipe_name, bool first_instance) noexcept {
    PSECURITY_DESCRIPTOR sd = nullptr;
    // Allow current user + Administrators; deny remote/other sessions.
    // Medium-IL server pipe automatically permits same-user MediumPlus (TokenUIAccess=1) client.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;

    // Build owner-SID DACL dynamically from current process token.
    HANDLE tok = nullptr;
    std::vector<uint8_t> tok_buf;
    std::wstring sddl;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        DWORD needed = 0;
        (void)::GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
        if (needed > 0 && needed <= 4096) {
            tok_buf.resize(needed);
            if (::GetTokenInformation(tok, TokenUser, tok_buf.data(), needed, &needed)) {
                PSID user_sid = reinterpret_cast<const TOKEN_USER*>(tok_buf.data())->User.Sid;
                LPWSTR sid_str = nullptr;
                if (::ConvertSidToStringSidW(user_sid, &sid_str) && sid_str != nullptr) {
                    sddl = L"D:(A;;GA;;;";
                    sddl += sid_str;
                    sddl += L")";
                    ::LocalFree(sid_str);
                }
            }
        }
        ::CloseHandle(tok);
    }

    if (!sddl.empty() &&
        ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        sa.lpSecurityDescriptor = sd;
    }

    DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
    if (first_instance) {
        open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
    }

    HANDLE pipe = ::CreateNamedPipeW(
        pipe_name.c_str(),
        open_mode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        2,
        16384,
        16384,
        1000,
        sa.lpSecurityDescriptor != nullptr ? &sa : nullptr);

    if (sd != nullptr) {
        ::LocalFree(sd);
    }
    return pipe;
}

[[nodiscard]] bool WaitForPipeClientConnect(HANDLE pipe, HANDLE stop_ev, DWORD timeout_ms) noexcept {
    HANDLE io_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_ev == nullptr) {
        return false;
    }
    OVERLAPPED ov{};
    ov.hEvent = io_ev;
    BOOL ok = ::ConnectNamedPipe(pipe, &ov);
    if (!ok) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_PIPE_CONNECTED) {
            ::CloseHandle(io_ev);
            return true;
        }
        if (err != ERROR_IO_PENDING) {
            ::CloseHandle(io_ev);
            return false;
        }
        HANDLE handles[2] = {io_ev, stop_ev};
        const DWORD wait = ::WaitForMultipleObjects(
            stop_ev != nullptr ? 2u : 1u, handles, FALSE, timeout_ms);
        if (wait != WAIT_OBJECT_0) {
            ::CancelIoEx(pipe, &ov);
            DWORD ignored = 0;
            (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
            ::CloseHandle(io_ev);
            return false;
        }
        DWORD ignored = 0;
        ok = ::GetOverlappedResult(pipe, &ov, &ignored, FALSE);
    }
    ::CloseHandle(io_ev);
    return ok != FALSE;
}

} // namespace

UiAccessClient& UiAccessClient::Instance() noexcept {
    static UiAccessClient instance;
    return instance;
}

UiAccessClient::~UiAccessClient() noexcept {
    Stop();
}

void UiAccessClient::Start(InputHookThread* input_hook) noexcept {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    input_hook_ = input_hook;
    stop_requested_.store(false, std::memory_order_release);
    connected_.store(false, std::memory_order_release);

    if (IsCurrentProcessAlreadyUiAccess()) {
        LS_LOG_INFO("UiAccess", "Host already holds TokenUIAccess=1; skipping helper launch.");
        return;
    }

    const std::wstring exe_dir = GetCurrentExeDirectory();
    if (exe_dir.empty()) {
        return;
    }
    const std::wstring helper_path = exe_dir + L"\\" + kUiAccessExecutableName;
    if (::GetFileAttributesW(helper_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        LS_LOG_INFO("UiAccess", "LiteShell.UIAccess.exe not present; running in pure Medium-IL mode.");
        return;
    }
    if (!IsUnderTrustedUiAccessDirectory(exe_dir)) {
        LS_LOG_INFO("UiAccess", "Not installed under trusted system directory; running in pure Medium-IL mode.");
        return;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    disconnect_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    writer_wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stop_event_ == nullptr || disconnect_event_ == nullptr || writer_wake_event_ == nullptr) {
        if (writer_wake_event_ != nullptr) { ::CloseHandle(writer_wake_event_); writer_wake_event_ = nullptr; }
        if (disconnect_event_ != nullptr) { ::CloseHandle(disconnect_event_); disconnect_event_ = nullptr; }
        if (stop_event_ != nullptr) { ::CloseHandle(stop_event_); stop_event_ = nullptr; }
        return;
    }

    hook_writer_thread_ = std::thread(&UiAccessClient::HookWriterLoop, this);
    supervisor_thread_ = std::thread(&UiAccessClient::SupervisorLoop, this);
}

void UiAccessClient::Stop() noexcept {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    // Stop HookWriterLoop first (after signaling disconnect_event_ to abort any stalled write),
    // then transmit ShutdownClean as the exclusive writer before closing pipes.
    stop_requested_.store(true, std::memory_order_release);
    const bool was_connected = connected_.exchange(false, std::memory_order_acq_rel);

    if (disconnect_event_ != nullptr) {
        ::SetEvent(disconnect_event_);
    }
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (writer_wake_event_ != nullptr) {
        ::SetEvent(writer_wake_event_);
    }

    if (hook_writer_thread_.joinable()) {
        hook_writer_thread_.join();
    }

    if (was_connected) {
        std::lock_guard<std::mutex> lock_io(hook_io_mutex_);
        HANDLE pipe = INVALID_HANDLE_VALUE;
        {
            std::lock_guard<std::mutex> lock_h(hook_pipe_mutex_);
            pipe = hook_pipe_;
        }
        if (pipe != INVALID_HANDLE_VALUE) {
            HookSyncFrame shutdown_frame{};
            shutdown_frame.cmd = static_cast<uint32_t>(HookCmd::ShutdownClean);
            (void)WriteAllOverlappedOrSync(
                pipe, &shutdown_frame, static_cast<DWORD>(sizeof(shutdown_frame)), nullptr);
        }
    }

    if (supervisor_thread_.joinable()) {
        supervisor_thread_.join();
    }

    {
        std::lock_guard<std::mutex> lock_io(hook_io_mutex_);
        std::lock_guard<std::mutex> lock_h(hook_pipe_mutex_);
        std::lock_guard<std::mutex> lock_r(rpc_mutex_);
        DisconnectPipesLocked();
        hook_queue_.clear();
    }

    if (input_hook_ != nullptr) {
        input_hook_->OnRemoteUiAccessDisconnected();
        input_hook_ = nullptr;
    }

    if (writer_wake_event_ != nullptr) {
        ::CloseHandle(writer_wake_event_);
        writer_wake_event_ = nullptr;
    }
    if (disconnect_event_ != nullptr) {
        ::CloseHandle(disconnect_event_);
        disconnect_event_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void UiAccessClient::PostHookSyncFrame(const HookSyncFrame& frame) noexcept {
    if (!connected_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(hook_pipe_mutex_);
        if (hook_pipe_ == INVALID_HANDLE_VALUE) {
            return;
        }
        // Coalesce consecutive heartbeats so queue never grows if pipe briefly stalls.
        if (frame.cmd == static_cast<uint32_t>(HookCmd::Heartbeat) &&
            !hook_queue_.empty() &&
            hook_queue_.back().cmd == static_cast<uint32_t>(HookCmd::Heartbeat)) {
            return;
        }
        if (hook_queue_.size() >= 256) {
            hook_queue_.erase(hook_queue_.begin());
        }
        hook_queue_.push_back(frame);
    }
    if (writer_wake_event_ != nullptr) {
        ::SetEvent(writer_wake_event_);
    }
}

bool UiAccessClient::InvokeRpc(const RpcRequest& req, RpcResponse& resp) noexcept {
    resp = RpcResponse{};
    if (!connected_.load(std::memory_order_acquire) || stop_requested_.load(std::memory_order_acquire)) {
        resp.win32_error = ERROR_NOT_CONNECTED;
        return false;
    }

    std::lock_guard<std::mutex> lock(rpc_mutex_);
    if (rpc_pipe_ == INVALID_HANDLE_VALUE) {
        resp.win32_error = ERROR_NOT_CONNECTED;
        return false;
    }

    if (!WriteAllOverlappedOrSync(rpc_pipe_, &req, static_cast<DWORD>(sizeof(req)), stop_event_) ||
        !ReadAllOverlapped(rpc_pipe_, &resp, static_cast<DWORD>(sizeof(resp)), stop_event_, 600)) {
        ::DisconnectNamedPipe(rpc_pipe_);
        ::CloseHandle(rpc_pipe_);
        rpc_pipe_ = INVALID_HANDLE_VALUE;
        connected_.store(false, std::memory_order_release);
        resp.win32_error = ERROR_BROKEN_PIPE;
        return false;
    }

    return resp.magic == kProtocolMagic && resp.succeeded != 0;
}

void UiAccessClient::DisconnectPipesLocked() noexcept {
    if (hook_pipe_ != INVALID_HANDLE_VALUE) {
        ::DisconnectNamedPipe(hook_pipe_);
        ::CloseHandle(hook_pipe_);
        hook_pipe_ = INVALID_HANDLE_VALUE;
    }
    if (rpc_pipe_ != INVALID_HANDLE_VALUE) {
        ::DisconnectNamedPipe(rpc_pipe_);
        ::CloseHandle(rpc_pipe_);
        rpc_pipe_ = INVALID_HANDLE_VALUE;
    }
}

bool UiAccessClient::TryLaunchHelperProcess(uint32_t pipe_gen) noexcept {
    const std::wstring exe_dir = GetCurrentExeDirectory();
    if (exe_dir.empty()) {
        return false;
    }
    const std::wstring helper_path = exe_dir + L"\\" + kUiAccessExecutableName;
    const std::wstring params =
        L"--host-pid " + std::to_wstring(::GetCurrentProcessId()) +
        L" --pipe-gen " + std::to_wstring(pipe_gen);

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    sei.lpVerb = L"open";
    sei.lpFile = helper_path.c_str();
    sei.lpParameters = params.c_str();
    sei.lpDirectory = exe_dir.c_str();
    sei.nShow = SW_HIDE;

    if (!::ShellExecuteExW(&sei)) {
        const DWORD err = ::GetLastError();
        LS_LOG_WARN("UiAccess", "ShellExecuteExW(LiteShell.UIAccess.exe) failed (err={}).", err);
        return false;
    }
    if (sei.hProcess != nullptr) {
        ::CloseHandle(sei.hProcess);
    }
    return true;
}

bool UiAccessClient::AcceptVerifiedHelperChannel(
    HANDLE pipe,
    ChannelRole expected_role,
    DWORD& out_client_pid) noexcept {
    out_client_pid = 0;
    if (!WaitForPipeClientConnect(pipe, stop_event_, 5000)) {
        return false;
    }

    ULONG client_pid = 0;
    if (!::GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid == 0) {
        return false;
    }

    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, client_pid);
    if (proc == nullptr) {
        return false;
    }

    const std::wstring expected_path = GetCurrentExeDirectory() + L"\\" + kUiAccessExecutableName;
    const std::wstring actual_path = QueryProcessImagePath(proc);
    const bool uiaccess_ok = IsProcessTokenUiAccess(proc);
    ::CloseHandle(proc);

    if (!EqualsIgnoreCaseW(expected_path, actual_path) || !uiaccess_ok) {
        LS_LOG_WARN(
            "UiAccess", "Rejecting helper channel pid={} (path_match={}, uiaccess={}).",
            client_pid,
            EqualsIgnoreCaseW(expected_path, actual_path) ? 1 : 0,
            uiaccess_ok ? 1 : 0);
        return false;
    }

    ChannelHello hello{};
    if (!ReadAllOverlapped(pipe, &hello, static_cast<DWORD>(sizeof(hello)), stop_event_, 2000)) {
        return false;
    }
    if (hello.magic != kProtocolMagic ||
        hello.version != kProtocolVersion ||
        hello.role != static_cast<uint32_t>(expected_role) ||
        hello.helper_pid != client_pid ||
        hello.is_uiaccess == 0) {
        return false;
    }

    out_client_pid = client_pid;
    return true;
}

void UiAccessClient::HookWriterLoop() noexcept {
    HANDLE wait_handles[2] = {writer_wake_event_, stop_event_};
    while (!stop_requested_.load(std::memory_order_acquire)) {
        const DWORD wait = ::WaitForMultipleObjects(2, wait_handles, FALSE, 250);
        if (wait == WAIT_OBJECT_0 + 1 || stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        for (;;) {
            std::lock_guard<std::mutex> lock_io(hook_io_mutex_);
            HookSyncFrame frame{};
            HANDLE pipe = INVALID_HANDLE_VALUE;
            {
                std::lock_guard<std::mutex> lock(hook_pipe_mutex_);
                if (hook_pipe_ == INVALID_HANDLE_VALUE || hook_queue_.empty()) {
                    break;
                }
                frame = hook_queue_.front();
                hook_queue_.erase(hook_queue_.begin());
                pipe = hook_pipe_;
            }

            if (!WriteAllOverlappedOrSync(
                    pipe, &frame, static_cast<DWORD>(sizeof(frame)), stop_event_, disconnect_event_)) {
                std::lock_guard<std::mutex> lock(hook_pipe_mutex_);
                if (hook_pipe_ == pipe && hook_pipe_ != INVALID_HANDLE_VALUE) {
                    ::DisconnectNamedPipe(hook_pipe_);
                    ::CloseHandle(hook_pipe_);
                    hook_pipe_ = INVALID_HANDLE_VALUE;
                }
                connected_.store(false, std::memory_order_release);
                break;
            }
        }
    }
}

void UiAccessClient::SupervisorLoop() noexcept {
    // Initialize STA COM on this thread for ShellExecuteExW(AppInfo).
    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);

    uint32_t pipe_gen = 0;
    uint32_t consecutive_failures = 0;
    uint32_t restarts_in_window = 0;
    ULONGLONG window_start_ms = ::GetTickCount64();

    while (!stop_requested_.load(std::memory_order_acquire)) {
        ++pipe_gen;
        const std::wstring pipe_name =
            BuildSessionUiAccessPipeName(session_id, ::GetCurrentProcessId(), pipe_gen);

        HANDLE pipe_hook = CreateOwnerOnlyPipeInstance(pipe_name, true);
        HANDLE pipe_rpc = (pipe_hook != INVALID_HANDLE_VALUE)
            ? CreateOwnerOnlyPipeInstance(pipe_name, false)
            : INVALID_HANDLE_VALUE;

        if (pipe_hook == INVALID_HANDLE_VALUE || pipe_rpc == INVALID_HANDLE_VALUE) {
            if (pipe_hook != INVALID_HANDLE_VALUE) ::CloseHandle(pipe_hook);
            if (pipe_rpc != INVALID_HANDLE_VALUE) ::CloseHandle(pipe_rpc);
            if (++consecutive_failures >= 5) {
                LS_LOG_WARN("UiAccess", "Failed creating helper pipes; falling back to pure Medium-IL mode.");
                break;
            }
            if (::WaitForSingleObject(stop_event_, 500) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        if (!TryLaunchHelperProcess(pipe_gen)) {
            ::CloseHandle(pipe_hook);
            ::CloseHandle(pipe_rpc);
            if (++consecutive_failures >= 8) {
                LS_LOG_INFO("UiAccess", "Helper unavailable after retries; staying in pure Medium-IL mode.");
                break;
            }
            if (::WaitForSingleObject(stop_event_, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        DWORD pid_hook = 0;
        DWORD pid_rpc = 0;
        const bool ok_hook = AcceptVerifiedHelperChannel(pipe_hook, ChannelRole::HookSync, pid_hook);
        const bool ok_rpc = ok_hook && AcceptVerifiedHelperChannel(pipe_rpc, ChannelRole::Rpc, pid_rpc);

        if (!ok_hook || !ok_rpc || pid_hook != pid_rpc) {
            ::DisconnectNamedPipe(pipe_hook);
            ::CloseHandle(pipe_hook);
            ::DisconnectNamedPipe(pipe_rpc);
            ::CloseHandle(pipe_rpc);
            if (++consecutive_failures >= 5) {
                LS_LOG_WARN("UiAccess", "Helper verification failed; staying in pure Medium-IL mode.");
                break;
            }
            if (::WaitForSingleObject(stop_event_, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        consecutive_failures = 0;
        HANDLE helper_proc = ::OpenProcess(SYNCHRONIZE, FALSE, pid_hook);
        if (disconnect_event_ != nullptr) {
            ::ResetEvent(disconnect_event_);
        }
        {
            std::lock_guard<std::mutex> lock_io(hook_io_mutex_);
            std::lock_guard<std::mutex> lock_h(hook_pipe_mutex_);
            std::lock_guard<std::mutex> lock_r(rpc_mutex_);
            hook_pipe_ = pipe_hook;
            rpc_pipe_ = pipe_rpc;
            hook_queue_.clear();
        }
        connected_.store(true, std::memory_order_release);
        LS_LOG_INFO("UiAccess", "Connected to verified LiteShell.UIAccess.exe (pid={}, gen={}).", pid_hook, pipe_gen);

        if (input_hook_ != nullptr) {
            input_hook_->OnRemoteUiAccessConnected();
        }

        // Wait until helper exits, pipe drops, or Host stops.
        while (!stop_requested_.load(std::memory_order_acquire) &&
               connected_.load(std::memory_order_acquire)) {
            if (helper_proc != nullptr) {
                HANDLE wait_handles[2] = {helper_proc, stop_event_};
                const DWORD w = ::WaitForMultipleObjects(2, wait_handles, FALSE, 500);
                if (w == WAIT_OBJECT_0 || w == WAIT_OBJECT_0 + 1) {
                    break;
                }
            } else {
                if (::WaitForSingleObject(stop_event_, 500) == WAIT_OBJECT_0) {
                    break;
                }
            }
        }

        connected_.store(false, std::memory_order_release);
        if (disconnect_event_ != nullptr) {
            ::SetEvent(disconnect_event_);
        }
        if (input_hook_ != nullptr && !stop_requested_.load(std::memory_order_acquire)) {
            input_hook_->OnRemoteUiAccessDisconnected();
        }
        {
            std::lock_guard<std::mutex> lock_io(hook_io_mutex_);
            std::lock_guard<std::mutex> lock_h(hook_pipe_mutex_);
            std::lock_guard<std::mutex> lock_r(rpc_mutex_);
            DisconnectPipesLocked();
            hook_queue_.clear();
        }
        if (helper_proc != nullptr) {
            ::CloseHandle(helper_proc);
        }

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        const ULONGLONG now = ::GetTickCount64();
        if (now - window_start_ms > 60000ULL) {
            window_start_ms = now;
            restarts_in_window = 0;
        }
        if (++restarts_in_window > 5) {
            LS_LOG_WARN("UiAccess", "Helper restart circuit breaker tripped; staying in pure Medium-IL mode.");
            break;
        }
        LS_LOG_WARN("UiAccess", "Helper disconnected; respawning (attempt {}/5).", restarts_in_window);
        if (::WaitForSingleObject(stop_event_, 750) == WAIT_OBJECT_0) {
            break;
        }
    }

    if (SUCCEEDED(com_hr)) {
        ::CoUninitialize();
    }
}

namespace uiaccess {

bool IsHelperConnected() noexcept {
    return UiAccessClient::Instance().IsConnected();
}

bool IsWindowElevatedOrUiAccess(HWND hwnd) noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }
    DWORD pid = 0;
    (void)::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        // Access denied even for QUERY_LIMITED_INFORMATION implies protected/high-privilege process.
        return ::GetLastError() == ERROR_ACCESS_DENIED;
    }
    HANDLE tok = nullptr;
    bool elevated_or_uiaccess = false;
    if (::OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
        DWORD uiaccess_val = 0;
        DWORD ret = 0;
        if (::GetTokenInformation(tok, TokenUIAccess, &uiaccess_val, sizeof(uiaccess_val), &ret) &&
            uiaccess_val != 0) {
            elevated_or_uiaccess = true;
        } else {
            uint8_t il_buf[256]{};
            if (::GetTokenInformation(tok, TokenIntegrityLevel, il_buf, sizeof(il_buf), &ret)) {
                const auto* tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(il_buf);
                if (tml->Label.Sid != nullptr) {
                    const DWORD sub_cnt = *::GetSidSubAuthorityCount(tml->Label.Sid);
                    if (sub_cnt > 0) {
                        const DWORD rid = *::GetSidSubAuthority(tml->Label.Sid, sub_cnt - 1);
                        if (rid > SECURITY_MANDATORY_MEDIUM_RID) {
                            elevated_or_uiaccess = true;
                        }
                    }
                }
            }
        }
        ::CloseHandle(tok);
    } else if (::GetLastError() == ERROR_ACCESS_DENIED) {
        elevated_or_uiaccess = true;
    }
    ::CloseHandle(proc);
    return elevated_or_uiaccess;
}

namespace {

[[nodiscard]] bool TrySendFixedKeyIntentViaHelper(FixedKeyIntent intent) noexcept {
    const HWND fg = ::GetForegroundWindow();
    if (!IsHelperConnected() || !IsWindowElevatedOrUiAccess(fg)) {
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::SendFixedKeyIntent);
    req.u32_a = static_cast<uint32_t>(intent);
    RpcResponse resp{};
    return UiAccessClient::Instance().InvokeRpc(req, resp);
}

[[nodiscard]] INPUT MakeLocalKeyInput(WORD vk, bool key_up, bool extended = false) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(::MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (key_up ? KEYEVENTF_KEYUP : 0u) | (extended ? KEYEVENTF_EXTENDEDKEY : 0u);
    in.ki.dwExtraInfo = kInputInjectionSignature;
    return in;
}

} // namespace

bool PulseMaskKeyWithFallback() noexcept {
    if (TrySendFixedKeyIntentViaHelper(FixedKeyIntent::PulseMaskKey)) {
        return true;
    }
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = 0xE8;
    inputs[0].ki.dwExtraInfo = kInputInjectionSignature;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = 0xE8;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[1].ki.dwExtraInfo = kInputInjectionSignature;
    return ::SendInput(2, inputs, sizeof(INPUT)) == 2u;
}

bool ToggleCapsLockWithFallback() noexcept {
    if (TrySendFixedKeyIntentViaHelper(FixedKeyIntent::ToggleCapsLock)) {
        return true;
    }
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_CAPITAL;
    inputs[0].ki.dwExtraInfo = kInputInjectionSignature;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_CAPITAL;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[1].ki.dwExtraInfo = kInputInjectionSignature;
    return ::SendInput(2, inputs, sizeof(INPUT)) == 2u;
}

bool SendPasteWithFallback(bool use_shift_insert) noexcept {
    const FixedKeyIntent intent =
        use_shift_insert ? FixedKeyIntent::PasteShiftInsert : FixedKeyIntent::PasteCtrlV;
    if (TrySendFixedKeyIntentViaHelper(intent)) {
        return true;
    }
    INPUT inputs[20]{};
    UINT count = 0;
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
            inputs[count++] = MakeLocalKeyInput(vk, true, ext);
        }
    }
    if (use_shift_insert) {
        inputs[count++] = MakeLocalKeyInput(VK_SHIFT, false);
        inputs[count++] = MakeLocalKeyInput(VK_INSERT, false, true);
        inputs[count++] = MakeLocalKeyInput(VK_INSERT, true, true);
        inputs[count++] = MakeLocalKeyInput(VK_SHIFT, true);
    } else {
        inputs[count++] = MakeLocalKeyInput(VK_CONTROL, false);
        inputs[count++] = MakeLocalKeyInput('V', false);
        inputs[count++] = MakeLocalKeyInput('V', true);
        inputs[count++] = MakeLocalKeyInput(VK_CONTROL, true);
    }
    return ::SendInput(count, inputs, sizeof(INPUT)) == count;
}

bool SetWindowPosWithFallback(
    HWND hwnd,
    HWND hwnd_insert_after,
    int x,
    int y,
    int cx,
    int cy,
    UINT flags) noexcept {
    ::SetLastError(0);
    if (::SetWindowPos(hwnd, hwnd_insert_after, x, y, cx, cy, flags) != FALSE) {
        return true;
    }
    const DWORD local_err = ::GetLastError();
    if (local_err != ERROR_ACCESS_DENIED || !IsHelperConnected()) {
        ::SetLastError(local_err);
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::SetWindowPos);
    req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    req.hwnd_aux = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd_insert_after));
    req.x = x;
    req.y = y;
    req.cx = cx;
    req.cy = cy;
    req.u32_a = flags;
    RpcResponse resp{};
    if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
        return true;
    }
    ::SetLastError(resp.win32_error != 0 ? resp.win32_error : local_err);
    return false;
}

bool ShowWindowWithFallback(HWND hwnd, int cmd_show, bool async) noexcept {
    if (IsHelperConnected() && IsWindowElevatedOrUiAccess(hwnd)) {
        RpcRequest req{};
        req.op = static_cast<uint32_t>(RpcOp::ShowWindow);
        req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        req.u32_a = static_cast<uint32_t>(cmd_show);
        req.u32_b = async ? 1u : 0u;
        RpcResponse resp{};
        if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
            return true;
        }
    }
    ::SetLastError(0);
    if (async) {
        return ::ShowWindowAsync(hwnd, cmd_show) != FALSE;
    }
    (void)::ShowWindow(hwnd, cmd_show);
    return ::GetLastError() != ERROR_ACCESS_DENIED;
}

bool PostMessageWithFallback(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    // Windows UIPI silently drops cross-IL/UIAccess PostMessageW (e.g. WM_CLOSE to Narrator/OSK/Magnifier)
    // while still returning TRUE with GetLastError()==0, so route elevated/UIAccess targets to the
    // UIAccess helper proactively rather than relying on ERROR_ACCESS_DENIED.
    const bool helper_connected = IsHelperConnected();
    bool tried_helper = false;
    if (helper_connected && IsWindowElevatedOrUiAccess(hwnd)) {
        tried_helper = true;
        RpcRequest req{};
        req.op = static_cast<uint32_t>(RpcOp::PostMessage);
        req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        req.u32_a = msg;
        req.wparam = static_cast<uint64_t>(wparam);
        req.lparam = static_cast<int64_t>(lparam);
        RpcResponse resp{};
        if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
            return true;
        }
        if (resp.win32_error != 0) {
            return false;
        }
    }
    ::SetLastError(0);
    if (::PostMessageW(hwnd, msg, wparam, lparam) != FALSE) {
        return true;
    }
    if (tried_helper || ::GetLastError() != ERROR_ACCESS_DENIED || !helper_connected) {
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::PostMessage);
    req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    req.u32_a = msg;
    req.wparam = static_cast<uint64_t>(wparam);
    req.lparam = static_cast<int64_t>(lparam);
    RpcResponse resp{};
    return UiAccessClient::Instance().InvokeRpc(req, resp);
}

bool SendNotifyMessageWithFallback(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    const bool helper_connected = IsHelperConnected();
    bool tried_helper = false;
    if (helper_connected && IsWindowElevatedOrUiAccess(hwnd)) {
        tried_helper = true;
        RpcRequest req{};
        req.op = static_cast<uint32_t>(RpcOp::SendNotifyMessage);
        req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
        req.u32_a = msg;
        req.wparam = static_cast<uint64_t>(wparam);
        req.lparam = static_cast<int64_t>(lparam);
        RpcResponse resp{};
        if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
            return true;
        }
        if (resp.win32_error != 0) {
            return false;
        }
    }
    ::SetLastError(0);
    if (::SendNotifyMessageW(hwnd, msg, wparam, lparam) != FALSE) {
        return true;
    }
    if (tried_helper || ::GetLastError() != ERROR_ACCESS_DENIED || !helper_connected) {
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::SendNotifyMessage);
    req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    req.u32_a = msg;
    req.wparam = static_cast<uint64_t>(wparam);
    req.lparam = static_cast<int64_t>(lparam);
    RpcResponse resp{};
    return UiAccessClient::Instance().InvokeRpc(req, resp);
}

bool SendImeControlWithFallback(
    HWND ime_hwnd,
    WPARAM command,
    LPARAM data,
    UINT timeout_ms,
    LRESULT* out_result) noexcept {
    DWORD_PTR res = 0;
    ::SetLastError(0);
    if (::SendMessageTimeoutW(
            ime_hwnd,
            WM_IME_CONTROL,
            command,
            data,
            SMTO_ABORTIFHUNG | SMTO_BLOCK,
            timeout_ms,
            &res) != 0) {
        if (out_result != nullptr) {
            *out_result = static_cast<LRESULT>(res);
        }
        return true;
    }
    if (::GetLastError() != ERROR_ACCESS_DENIED || !IsHelperConnected()) {
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::SendImeControl);
    req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ime_hwnd));
    req.wparam = static_cast<uint64_t>(command);
    req.lparam = static_cast<int64_t>(data);
    req.u32_a = timeout_ms;
    RpcResponse resp{};
    if (!UiAccessClient::Instance().InvokeRpc(req, resp)) {
        return false;
    }
    if (out_result != nullptr) {
        *out_result = static_cast<LRESULT>(resp.lresult);
    }
    return true;
}

bool ActivateWindowViaHelper(HWND target_hwnd) noexcept {
    if (!IsHelperConnected() || target_hwnd == nullptr || !::IsWindow(target_hwnd)) {
        return false;
    }
    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::ActivateWindow);
    req.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target_hwnd));
    req.u32_a = ::GetCurrentProcessId();
    RpcResponse resp{};
    return UiAccessClient::Instance().InvokeRpc(req, resp);
}

namespace {

[[nodiscard]] bool IsAllowlistedAccessibilityExePathLocal(const wchar_t* full_path) noexcept {
    if (full_path == nullptr || *full_path == L'\0') {
        return false;
    }
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (sys_len == 0 || sys_len >= std::size(sys_dir) - 2) {
        return false;
    }
    if (_wcsnicmp(full_path, sys_dir, sys_len) != 0 || full_path[sys_len] != L'\\') {
        return false;
    }
    const wchar_t* file_name = full_path + sys_len + 1;
    if (wcschr(file_name, L'\\') != nullptr || wcschr(file_name, L'/') != nullptr) {
        return false;
    }
    return _wcsicmp(file_name, L"Narrator.exe") == 0 ||
           _wcsicmp(file_name, L"Magnify.exe") == 0 ||
           _wcsicmp(file_name, L"LiveCaptions.exe") == 0 ||
           _wcsicmp(file_name, L"VoiceAccess.exe") == 0;
}

} // namespace

bool TerminateAccessibilityAppWithFallback(DWORD pid) noexcept {
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }
    if (IsHelperConnected()) {
        RpcRequest req{};
        req.op = static_cast<uint32_t>(RpcOp::TerminateAccessibilityApp);
        req.u32_a = pid;
        RpcResponse resp{};
        if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
            return true;
        }
        if (resp.win32_error == ERROR_ACCESS_DENIED ||
            resp.win32_error == ERROR_INVALID_PARAMETER) {
            return false;
        }
    }
    DWORD cur_session = 0;
    DWORD target_session = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &cur_session) == FALSE ||
        ::ProcessIdToSessionId(pid, &target_session) == FALSE ||
        cur_session != target_session) {
        return false;
    }
    HANDLE proc = ::OpenProcess(
        PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid);
    if (proc == nullptr) {
        return false;
    }
    wchar_t image_path[MAX_PATH * 2] = {};
    DWORD image_len = static_cast<DWORD>(std::size(image_path));
    bool ok = false;
    if (::QueryFullProcessImageNameW(proc, 0, image_path, &image_len) != FALSE &&
        IsAllowlistedAccessibilityExePathLocal(image_path)) {
        ok = (::TerminateProcess(proc, 0) != FALSE);
    }
    ::CloseHandle(proc);
    return ok;
}

namespace {

[[nodiscard]] bool IsForegroundWindowElevatedOrUiAccessCached() noexcept {
    const HWND fg = ::GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }
    DWORD pid = 0;
    (void)::GetWindowThreadProcessId(fg, &pid);
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return false;
    }

    static std::mutex s_cache_mutex;
    static HWND s_cached_hwnd = nullptr;
    static DWORD s_cached_pid = 0;
    static bool s_cached_elevated = false;

    {
        std::lock_guard<std::mutex> lock(s_cache_mutex);
        if (s_cached_hwnd == fg && s_cached_pid == pid) {
            return s_cached_elevated;
        }
    }

    const bool elevated = IsWindowElevatedOrUiAccess(fg);
    {
        std::lock_guard<std::mutex> lock(s_cache_mutex);
        s_cached_hwnd = fg;
        s_cached_pid = pid;
        s_cached_elevated = elevated;
    }
    return elevated;
}

[[nodiscard]] uint32_t QueryLocalAsyncInputMask() noexcept {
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
    return mask;
}

[[nodiscard]] uint32_t AsyncInputBitForVk(int vk) noexcept {
    switch (vk) {
        case VK_LBUTTON:  return AsyncInputBit::kLButton;
        case VK_RBUTTON:  return AsyncInputBit::kRButton;
        case VK_MBUTTON:  return AsyncInputBit::kMButton;
        case VK_XBUTTON1: return AsyncInputBit::kXButton1;
        case VK_XBUTTON2: return AsyncInputBit::kXButton2;
        case VK_ESCAPE:   return AsyncInputBit::kEscape;
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:   return AsyncInputBit::kShift;
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL: return AsyncInputBit::kControl;
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:    return AsyncInputBit::kMenu;
        default:          return 0u;
    }
}

[[nodiscard]] uint32_t QueryRemoteAsyncInputMaskCached() noexcept {
    static constexpr ULONGLONG kMaskMicroCacheTtlMs = 12ULL;
    const HWND fg = ::GetForegroundWindow();
    const ULONGLONG now_ms = ::GetTickCount64();

    static std::mutex s_mask_cache_mutex;
    static HWND s_cached_fg = nullptr;
    static ULONGLONG s_cached_tick_ms = 0;
    static uint32_t s_cached_mask = 0;
    static bool s_has_cached_mask = false;

    {
        std::lock_guard<std::mutex> lock(s_mask_cache_mutex);
        if (s_has_cached_mask &&
            s_cached_fg == fg &&
            now_ms >= s_cached_tick_ms &&
            (now_ms - s_cached_tick_ms) < kMaskMicroCacheTtlMs) {
            return s_cached_mask;
        }
    }

    RpcRequest req{};
    req.op = static_cast<uint32_t>(RpcOp::QueryAsyncInputMask);
    RpcResponse resp{};
    if (UiAccessClient::Instance().InvokeRpc(req, resp)) {
        const uint32_t mask = static_cast<uint32_t>(resp.lresult);
        std::lock_guard<std::mutex> lock(s_mask_cache_mutex);
        s_cached_fg = fg;
        s_cached_tick_ms = ::GetTickCount64();
        s_cached_mask = mask;
        s_has_cached_mask = true;
        return mask;
    }

    return QueryLocalAsyncInputMask();
}

} // namespace

uint32_t QueryAsyncInputMaskWithFallback() noexcept {
    if (IsHelperConnected() && IsForegroundWindowElevatedOrUiAccessCached()) {
        return QueryRemoteAsyncInputMaskCached();
    }
    return QueryLocalAsyncInputMask();
}

bool IsAnyPrimaryMouseButtonDownWithFallback() noexcept {
    return (QueryAsyncInputMaskWithFallback() & AsyncInputBit::kPrimaryMouseMask) != 0;
}

bool IsAsyncKeyDownWithFallback(int vk) noexcept {
    const uint32_t bit = AsyncInputBitForVk(vk);
    if (bit != 0u && IsHelperConnected() && IsForegroundWindowElevatedOrUiAccessCached()) {
        return (QueryRemoteAsyncInputMaskCached() & bit) != 0;
    }
    return (::GetAsyncKeyState(vk) & 0x8000) != 0;
}

} // namespace uiaccess

} // namespace liteshell::os
