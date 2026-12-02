#include "watchdog/MsixExtBridgeServer.h"

#include <objbase.h>
#include <shlobj_core.h>
#include <shobjidl_core.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/Constants.h"
#include "common/Logger.h"
#include "common/ShellExtBridgeProtocol.h"
#include "watchdog/ShellInstaller.h"

namespace liteshell::watchdog {

namespace {

using namespace liteshell::ext_bridge;

struct DynamicComApis {
    using FnCoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
    using FnCoUninitialize = void(WINAPI*)();
    using FnCoCreateInstance = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
    using FnCoTaskMemFree = void(WINAPI*)(LPVOID);
    using FnCLSIDFromString = HRESULT(WINAPI*)(LPCOLESTR, LPCLSID);
    using FnSHParseDisplayName = HRESULT(WINAPI*)(LPCWSTR, IBindCtx*, PIDLIST_ABSOLUTE*, SFGAOF, SFGAOF*);
    using FnSHCreateShellItemArrayFromIDLists =
        HRESULT(WINAPI*)(UINT, PCIDLIST_ABSOLUTE_ARRAY, IShellItemArray**);

    HMODULE hole32{nullptr};
    HMODULE hshell32{nullptr};
    bool com_initialized{false};

    FnCoInitializeEx co_init{nullptr};
    FnCoUninitialize co_uninit{nullptr};
    FnCoCreateInstance co_create{nullptr};
    FnCoTaskMemFree co_free{nullptr};
    FnCLSIDFromString clsid_from_str{nullptr};
    FnSHParseDisplayName sh_parse_display_name{nullptr};
    FnSHCreateShellItemArrayFromIDLists sh_create_item_array{nullptr};

    [[nodiscard]] bool EnsureInitialized() noexcept {
        if (com_initialized) {
            return true;
        }
        if (hole32 == nullptr) {
            hole32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (hshell32 == nullptr) {
            hshell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (hole32 == nullptr || hshell32 == nullptr) {
            return false;
        }
        co_init = reinterpret_cast<FnCoInitializeEx>(::GetProcAddress(hole32, "CoInitializeEx"));
        co_uninit = reinterpret_cast<FnCoUninitialize>(::GetProcAddress(hole32, "CoUninitialize"));
        co_create = reinterpret_cast<FnCoCreateInstance>(::GetProcAddress(hole32, "CoCreateInstance"));
        co_free = reinterpret_cast<FnCoTaskMemFree>(::GetProcAddress(hole32, "CoTaskMemFree"));
        clsid_from_str = reinterpret_cast<FnCLSIDFromString>(::GetProcAddress(hole32, "CLSIDFromString"));
        sh_parse_display_name =
            reinterpret_cast<FnSHParseDisplayName>(::GetProcAddress(hshell32, "SHParseDisplayName"));
        sh_create_item_array = reinterpret_cast<FnSHCreateShellItemArrayFromIDLists>(
            ::GetProcAddress(hshell32, "SHCreateShellItemArrayFromIDLists"));
        if (!co_init || !co_uninit || !co_create || !co_free || !clsid_from_str ||
            !sh_parse_display_name || !sh_create_item_array) {
            return false;
        }
        const HRESULT hr = co_init(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            com_initialized = (hr != RPC_E_CHANGED_MODE);
            return true;
        }
        return false;
    }

    void Shutdown() noexcept {
        if (com_initialized && co_uninit != nullptr) {
            co_uninit();
            com_initialized = false;
        }
        if (hshell32 != nullptr) {
            ::FreeLibrary(hshell32);
            hshell32 = nullptr;
        }
        if (hole32 != nullptr) {
            ::FreeLibrary(hole32);
            hole32 = nullptr;
        }
    }
};

void SehSafeRelease(IUnknown* obj) noexcept {
    if (obj == nullptr) {
        return;
    }
    __try {
        obj->Release();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

HRESULT SehCoCreateLocalExplorerCommand(
    const DynamicComApis& apis,
    REFCLSID clsid,
    IExplorerCommand** out_cmd) noexcept {
    *out_cmd = nullptr;
    __try {
        // Strictly CLSCTX_LOCAL_SERVER so MSIX PackagedCom activates out-of-proc in Windows dllhost.exe
        // and never loads third-party DLLs into LiteShell.Watchdog.exe.
        return apis.co_create(
            clsid,
            nullptr,
            CLSCTX_LOCAL_SERVER,
            __uuidof(IExplorerCommand),
            reinterpret_cast<void**>(out_cmd));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_cmd = nullptr;
        return E_FAIL;
    }
}

struct RawCmdMeta {
    HRESULT title_hr{E_FAIL};
    HRESULT state_hr{E_FAIL};
    HRESULT flags_hr{E_FAIL};
    HRESULT icon_hr{E_FAIL};
    PWSTR title{nullptr};
    PWSTR icon{nullptr};
    EXPCMDSTATE state{ECS_ENABLED};
    EXPCMDFLAGS flags{ECF_DEFAULT};
};

void SehQueryCmdMeta(IExplorerCommand* cmd, IShellItemArray* items, RawCmdMeta* out) noexcept {
    __try {
        // Call GetTitle and GetState(TRUE) before EnumSubCommands (required by NanaZip et al.).
        out->title_hr = cmd->GetTitle(items, &out->title);
        out->state_hr = cmd->GetState(items, TRUE, &out->state);
        out->flags_hr = cmd->GetFlags(&out->flags);
        out->icon_hr = cmd->GetIcon(items, &out->icon);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->state_hr = E_FAIL;
        out->state = ECS_HIDDEN;
    }
}

HRESULT SehEnumSubCommands(IExplorerCommand* cmd, IEnumExplorerCommand** out_en) noexcept {
    *out_en = nullptr;
    __try {
        const HRESULT hr = cmd->EnumSubCommands(out_en);
        if (SUCCEEDED(hr) && *out_en != nullptr) {
            (void)(*out_en)->Reset();
        }
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out_en = nullptr;
        return E_FAIL;
    }
}

HRESULT SehEnumNext(
    IEnumExplorerCommand* en,
    ULONG count,
    IExplorerCommand** arr,
    ULONG* fetched) noexcept {
    *fetched = 0;
    __try {
        return en->Next(count, arr, fetched);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *fetched = 0;
        return E_FAIL;
    }
}

HRESULT SehInvokeCmd(IExplorerCommand* cmd, IShellItemArray* items) noexcept {
    __try {
        return cmd->Invoke(items, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return E_FAIL;
    }
}

struct BridgeAction {
    IExplorerCommand* cmd{nullptr};
    IShellItemArray* items{nullptr};
};

struct BridgeSubmenu {
    IExplorerCommand* cmd{nullptr};
    IShellItemArray* items{nullptr};
    uint32_t caller_tag{0};
};

struct WorkerSession {
    std::vector<IUnknown*> owned_objects;
    std::unordered_map<uint32_t, BridgeAction> actions;
    std::unordered_map<uint32_t, BridgeSubmenu> submenus;
    uint32_t next_local_id{1};

    [[nodiscard]] uint32_t MakeEncodedId(uint32_t worker_idx) noexcept {
        return ((worker_idx & 0xFFu) << 24) | (next_local_id++ & 0x00FFFFFFu);
    }

    void ReleaseAll() noexcept {
        actions.clear();
        submenus.clear();
        for (IUnknown* obj : owned_objects) {
            SehSafeRelease(obj);
        }
        owned_objects.clear();
    }
};

using WorkerSessionMap = std::unordered_map<uint64_t, std::unique_ptr<WorkerSession>>;

void PumpStaMessages() noexcept {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
}

[[nodiscard]] bool WaitOverlappedWithPump(
    HANDLE pipe,
    OVERLAPPED& ov,
    HANDLE stop_event,
    DWORD timeout_ms,
    DWORD& out_bytes) noexcept {
    out_bytes = 0;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    HANDLE handles[2] = {ov.hEvent, stop_event};
    auto cancel_and_drain = [pipe, &ov]() noexcept {
        if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
            DWORD ignored = 0;
            (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
        }
    };
    while (true) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            cancel_and_drain();
            return false;
        }
        const DWORD remaining = static_cast<DWORD>(deadline - now);
        const DWORD wait_res =
            ::MsgWaitForMultipleObjectsEx(2, handles, remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait_res == WAIT_OBJECT_0) {
            return ::GetOverlappedResult(pipe, &ov, &out_bytes, FALSE) != FALSE;
        }
        if (wait_res == WAIT_OBJECT_0 + 1) {
            cancel_and_drain();
            return false;
        }
        if (wait_res == WAIT_OBJECT_0 + 2) {
            PumpStaMessages();
            continue;
        }
        cancel_and_drain();
        return false;
    }
}

[[nodiscard]] bool ReadExactOverlapped(
    HANDLE pipe,
    void* dst,
    size_t bytes,
    HANDLE io_event,
    HANDLE stop_event,
    DWORD timeout_ms) noexcept {
    auto* ptr = static_cast<uint8_t*>(dst);
    size_t done = 0;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    while (done < bytes) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        (void)::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;
        DWORD got = 0;
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - done, 65536u));
        const BOOL ok = ::ReadFile(pipe, ptr + done, chunk, &got, &ov);
        if (ok == FALSE) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            if (!WaitOverlappedWithPump(
                    pipe, ov, stop_event, static_cast<DWORD>(deadline - now), got)) {
                return false;
            }
        }
        if (got == 0) {
            return false;
        }
        done += got;
    }
    return true;
}

[[nodiscard]] bool WriteExactOverlapped(
    HANDLE pipe,
    const void* src,
    size_t bytes,
    HANDLE io_event,
    HANDLE stop_event,
    DWORD timeout_ms) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(src);
    size_t done = 0;
    const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
    while (done < bytes) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            return false;
        }
        (void)::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;
        DWORD wrote = 0;
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(bytes - done, 65536u));
        const BOOL ok = ::WriteFile(pipe, ptr + done, chunk, &wrote, &ov);
        if (ok == FALSE) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                return false;
            }
            if (!WaitOverlappedWithPump(
                    pipe, ov, stop_event, static_cast<DWORD>(deadline - now), wrote)) {
                return false;
            }
        }
        if (wrote == 0) {
            return false;
        }
        done += wrote;
    }
    return true;
}

void ExtractNodeRecursive(
    const DynamicComApis& apis,
    IExplorerCommand* cmd,
    IShellItemArray* items,
    uint32_t caller_tag,
    uint32_t worker_idx,
    WorkerSession& session,
    uint32_t depth,
    bool lazy_top_level,
    std::vector<BridgeMenuNode>& out_nodes) {
    if (cmd == nullptr || depth > kMaxTreeDepth || out_nodes.size() >= kMaxNodesPerLevel) {
        return;
    }

    RawCmdMeta meta{};
    SehQueryCmdMeta(cmd, items, &meta);

    std::wstring title;
    if (meta.title != nullptr) {
        title = meta.title;
        apis.co_free(meta.title);
        meta.title = nullptr;
    }
    std::wstring icon_spec;
    if (meta.icon != nullptr) {
        icon_spec = meta.icon;
        apis.co_free(meta.icon);
        meta.icon = nullptr;
    }

    if (FAILED(meta.state_hr) || (meta.state & ECS_HIDDEN) != 0) {
        return;
    }

    const EXPCMDFLAGS flags = SUCCEEDED(meta.flags_hr) ? meta.flags : ECF_DEFAULT;
    if ((flags & ECF_ISSEPARATOR) != 0) {
        if (depth > 0) {
            BridgeMenuNode sep{};
            sep.caller_tag = caller_tag;
            sep.flags = kNodeFlagSeparator;
            out_nodes.push_back(std::move(sep));
        }
        return;
    }

    if (title.empty()) {
        return;
    }

    BridgeMenuNode node{};
    node.caller_tag = caller_tag;
    node.label = std::move(title);
    node.icon_spec = std::move(icon_spec);
    if ((meta.state & ECS_DISABLED) == 0) {
        node.flags |= kNodeFlagEnabled;
    }

    if ((flags & ECF_HASSUBCOMMANDS) != 0 && depth < kMaxTreeDepth) {
        if (lazy_top_level && depth == 0) {
            const uint32_t sub_id = session.MakeEncodedId(worker_idx);
            session.submenus[sub_id] = BridgeSubmenu{cmd, items, caller_tag};
            node.action_id = sub_id;
            node.flags |= kNodeFlagLazySubmenu;
        } else {
            IEnumExplorerCommand* en = nullptr;
            if (SUCCEEDED(SehEnumSubCommands(cmd, &en)) && en != nullptr) {
                IExplorerCommand* batch[16]{};
                ULONG fetched = 0;
                while (node.children.size() < kMaxNodesPerLevel) {
                    fetched = 0;
                    const HRESULT hr = SehEnumNext(en, 16, batch, &fetched);
                    if (FAILED(hr) || fetched == 0) {
                        break;
                    }
                    for (ULONG i = 0; i < fetched; ++i) {
                        if (batch[i] != nullptr) {
                            session.owned_objects.push_back(batch[i]);
                            ExtractNodeRecursive(
                                apis,
                                batch[i],
                                items,
                                caller_tag,
                                worker_idx,
                                session,
                                depth + 1u,
                                false,
                                node.children);
                        }
                    }
                    if (hr == S_FALSE) {
                        break;
                    }
                }
                SehSafeRelease(en);
            }
        }
    } else {
        const uint32_t action_id = session.MakeEncodedId(worker_idx);
        session.actions[action_id] = BridgeAction{cmd, items};
        node.action_id = action_id;
        node.flags |= kNodeFlagHasAction;
    }

    if ((node.flags & (kNodeFlagHasAction | kNodeFlagLazySubmenu)) != 0 || !node.children.empty()) {
        out_nodes.push_back(std::move(node));
    }
}

void EnumerateSubmenuChildren(
    const DynamicComApis& apis,
    const BridgeSubmenu& sub,
    uint32_t worker_idx,
    WorkerSession& session,
    std::vector<BridgeMenuNode>& out_nodes) {
    if (sub.cmd == nullptr) {
        return;
    }
    IEnumExplorerCommand* en = nullptr;
    if (SUCCEEDED(SehEnumSubCommands(sub.cmd, &en)) && en != nullptr) {
        IExplorerCommand* batch[16]{};
        ULONG fetched = 0;
        while (out_nodes.size() < kMaxNodesPerLevel) {
            fetched = 0;
            const HRESULT hr = SehEnumNext(en, 16, batch, &fetched);
            if (FAILED(hr) || fetched == 0) {
                break;
            }
            for (ULONG i = 0; i < fetched; ++i) {
                if (batch[i] != nullptr) {
                    session.owned_objects.push_back(batch[i]);
                    ExtractNodeRecursive(
                        apis,
                        batch[i],
                        sub.items,
                        sub.caller_tag,
                        worker_idx,
                        session,
                        1u,
                        false,
                        out_nodes);
                }
            }
            if (hr == S_FALSE) {
                break;
            }
        }
        SehSafeRelease(en);
    }
}

[[nodiscard]] IShellItemArray* CreateShellItemArrayForPaths(
    const DynamicComApis& apis,
    const std::vector<std::wstring>& paths) noexcept {
    std::vector<PIDLIST_ABSOLUTE> pidls;
    pidls.reserve(paths.size());
    for (const auto& p : paths) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(apis.sh_parse_display_name(p.c_str(), nullptr, &pidl, 0, nullptr)) &&
            pidl != nullptr) {
            pidls.push_back(pidl);
        }
    }
    IShellItemArray* item_array = nullptr;
    if (!pidls.empty()) {
        (void)apis.sh_create_item_array(
            static_cast<UINT>(pidls.size()),
            const_cast<PCIDLIST_ABSOLUTE_ARRAY>(pidls.data()),
            &item_array);
        for (PIDLIST_ABSOLUTE p : pidls) {
            apis.co_free(p);
        }
    }
    return item_array;
}

class StaBridgeWorker {
public:
    using TaskFn = std::function<void(const DynamicComApis&, WorkerSessionMap&, uint32_t)>;

    StaBridgeWorker() noexcept = default;
    ~StaBridgeWorker() noexcept { Stop(); }

    StaBridgeWorker(const StaBridgeWorker&) = delete;
    StaBridgeWorker& operator=(const StaBridgeWorker&) = delete;

    [[nodiscard]] bool EnsureStarted(uint32_t worker_idx) noexcept {
        if (thread_ != nullptr) {
            return true;
        }
        worker_idx_ = worker_idx;
        stop_requested_ = false;
        wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (wake_event_ == nullptr) {
            return false;
        }
        thread_ = ::CreateThread(nullptr, 0, &StaBridgeWorker::ThreadProc, this, 0, nullptr);
        if (thread_ == nullptr) {
            ::CloseHandle(wake_event_);
            wake_event_ = nullptr;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool IsStarted() const noexcept { return thread_ != nullptr; }

    void Post(TaskFn fn) {
        if (thread_ == nullptr || wake_event_ == nullptr) {
            return;
        }
        {
            std::lock_guard lock(mtx_);
            if (stop_requested_) {
                return;
            }
            tasks_.push_back(std::move(fn));
        }
        (void)::SetEvent(wake_event_);
    }

    void Stop() noexcept {
        if (thread_ == nullptr) {
            return;
        }
        {
            std::lock_guard lock(mtx_);
            stop_requested_ = true;
        }
        if (wake_event_ != nullptr) {
            (void)::SetEvent(wake_event_);
        }
        (void)::WaitForSingleObject(thread_, 2000);
        ::CloseHandle(thread_);
        thread_ = nullptr;
        if (wake_event_ != nullptr) {
            ::CloseHandle(wake_event_);
            wake_event_ = nullptr;
        }
    }

private:
    static DWORD WINAPI ThreadProc(LPVOID param) noexcept {
        auto* self = static_cast<StaBridgeWorker*>(param);
        if (self != nullptr) {
            self->Run();
        }
        return 0;
    }

    void Run() noexcept {
        DynamicComApis apis;
        const bool com_ok = apis.EnsureInitialized();
        WorkerSessionMap sessions;

        while (true) {
            std::deque<TaskFn> local_tasks;
            bool should_stop = false;
            {
                std::lock_guard lock(mtx_);
                local_tasks.swap(tasks_);
                should_stop = stop_requested_;
            }

            if (com_ok) {
                for (auto& fn : local_tasks) {
                    if (fn) {
                        fn(apis, sessions, worker_idx_);
                    }
                    PumpStaMessages();
                }
            }

            if (should_stop) {
                break;
            }

            const DWORD wait_res = ::MsgWaitForMultipleObjectsEx(
                1, &wake_event_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (wait_res == WAIT_OBJECT_0 + 1) {
                PumpStaMessages();
            } else if (wait_res != WAIT_OBJECT_0) {
                break;
            }
        }

        for (auto& [sid, sess] : sessions) {
            if (sess) {
                sess->ReleaseAll();
            }
        }
        sessions.clear();
        apis.Shutdown();
    }

    uint32_t worker_idx_{0};
    HANDLE wake_event_{nullptr};
    HANDLE thread_{nullptr};
    std::mutex mtx_;
    std::deque<TaskFn> tasks_;
    bool stop_requested_{false};
};

inline constexpr uint32_t kMaxStaWorkers = 8u;

struct SessionMeta {
    uint64_t session_id{0};
    ULONGLONG last_used_ms{0};
    uint32_t worker_mask{0};
};

} // namespace

void MsixExtBridgeServer::Start() noexcept {
    if (thread_ != nullptr) {
        return;
    }
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr) {
        return;
    }
    thread_ = ::CreateThread(nullptr, 0, &MsixExtBridgeServer::ThreadProc, this, 0, nullptr);
    if (thread_ == nullptr) {
        LS_LOG_ERROR("MsixBridge", "CreateThread failed (err={})", static_cast<unsigned long>(::GetLastError()));
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void MsixExtBridgeServer::Stop() noexcept {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_ != nullptr) {
        (void)::WaitForSingleObject(thread_, 2500);
        ::CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

DWORD WINAPI MsixExtBridgeServer::ThreadProc(LPVOID param) noexcept {
    auto* self = static_cast<MsixExtBridgeServer*>(param);
    if (self != nullptr) {
        self->RunLoop();
    }
    return 0;
}

void MsixExtBridgeServer::RunLoop() noexcept {
    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring pipe_name =
        liteshell::BuildSessionWatchdogExtBridgePipeName(static_cast<uint32_t>(session_id));

    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    LPSECURITY_ATTRIBUTES psa = nullptr;
    if (ShellInstaller::BuildSameUserSecurityDescriptor(&sd, /*include_medium_il_label=*/true) &&
        sd != nullptr) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        psa = &sa;
    }

    HANDLE pipe = ::CreateNamedPipeW(
        pipe_name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,
        65536,
        65536,
        0,
        psa);

    if (sd != nullptr) {
        ::LocalFree(sd);
        sd = nullptr;
    }
    if (pipe == INVALID_HANDLE_VALUE) {
        LS_LOG_ERROR("MsixBridge", "CreateNamedPipeW failed (err={})", static_cast<unsigned long>(::GetLastError()));
        return;
    }

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_event == nullptr) {
        LS_LOG_ERROR("MsixBridge", "CreateEventW(io_event) failed (err={})", static_cast<unsigned long>(::GetLastError()));
        ::CloseHandle(pipe);
        return;
    }

    std::array<StaBridgeWorker, kMaxStaWorkers> workers;
    uint64_t next_session_id = 1;
    std::deque<SessionMeta> sessions;

    auto release_session_on_workers = [&](uint64_t sid, uint32_t mask) {
        for (uint32_t w = 0; w < kMaxStaWorkers; ++w) {
            if ((mask & (1u << w)) != 0 && workers[w].IsStarted()) {
                workers[w].Post([sid](const DynamicComApis&, WorkerSessionMap& wmap, uint32_t) {
                    const auto it = wmap.find(sid);
                    if (it != wmap.end()) {
                        if (it->second) {
                            it->second->ReleaseAll();
                        }
                        wmap.erase(it);
                    }
                });
            }
        }
    };

    auto sweep_idle_sessions = [&]() {
        const ULONGLONG now = ::GetTickCount64();
        while (!sessions.empty()) {
            const auto& front = sessions.front();
            if ((now - front.last_used_ms) >= 120000ULL) {
                const uint64_t sid = front.session_id;
                const uint32_t mask = front.worker_mask;
                sessions.pop_front();
                release_session_on_workers(sid, mask);
            } else {
                break;
            }
        }
    };

    while (::WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        (void)::ResetEvent(io_event);
        OVERLAPPED ov{};
        ov.hEvent = io_event;

        bool connected = false;
        const BOOL conn_ok = ::ConnectNamedPipe(pipe, &ov);
        if (conn_ok != FALSE) {
            connected = true;
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                HANDLE handles[2] = {io_event, stop_event_};
                while (true) {
                    const DWORD wait_res = ::MsgWaitForMultipleObjectsEx(
                        2, handles, 5000, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                    if (wait_res == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = (::GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE);
                        break;
                    }
                    if (wait_res == WAIT_OBJECT_0 + 1) {
                        if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                            DWORD ignored = 0;
                            (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                        }
                        break;
                    }
                    if (wait_res == WAIT_OBJECT_0 + 2) {
                        PumpStaMessages();
                        continue;
                    }
                    if (wait_res == WAIT_TIMEOUT) {
                        sweep_idle_sessions();
                        continue;
                    }
                    if (::CancelIoEx(pipe, &ov) != FALSE || ::GetLastError() != ERROR_NOT_FOUND) {
                        DWORD ignored = 0;
                        (void)::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
                    }
                    break;
                }
            }
        }

        if (!connected) {
            if (::WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) {
                break;
            }
            (void)::DisconnectNamedPipe(pipe);
            continue;
        }

        uint32_t frame_len = 0;
        if (ReadExactOverlapped(pipe, &frame_len, sizeof(frame_len), io_event, stop_event_, 1500) &&
            frame_len >= 8u && frame_len <= kMaxFrameBytes) {
            std::vector<uint8_t> req_buf(frame_len);
            if (ReadExactOverlapped(pipe, req_buf.data(), frame_len, io_event, stop_event_, 1500)) {
                WireReader reader(req_buf.data(), req_buf.size());
                uint32_t magic = 0;
                uint16_t ver = 0;
                uint16_t op = 0;
                std::vector<uint8_t> resp_buf;

                if (reader.ReadU32(magic) && reader.ReadU16(ver) && reader.ReadU16(op) &&
                    magic == kProtocolMagic && ver == kProtocolVersion) {
                    if (op == kOpQueryBatch) {
                        QueryBatchRequest req{};
                        if (DecodeQueryBatchRequest(reader, req)) {
                            const uint32_t budget_ms = std::clamp(req.timeout_ms, 200u, 2500u);
                            const ULONGLONG deadline = ::GetTickCount64() + budget_ms;
                            const uint64_t sid = next_session_id++;

                            QueryBatchResponse resp{};
                            resp.session_id = sid;

                            // Group verbs by caller_tag (1 group per MSIX package) so independent
                            // out-of-proc dllhost.exe surrogates activate concurrently while verbs
                            // inside the same package execute serially in original order.
                            struct PackageGroup {
                                size_t group_idx{0};
                                uint32_t caller_tag{0};
                                std::vector<QueryVerbRequest> verbs;
                            };
                            std::vector<PackageGroup> groups;
                            std::unordered_map<uint32_t, size_t> tag_to_group;
                            for (const auto& v : req.verbs) {
                                auto it = tag_to_group.find(v.caller_tag);
                                if (it == tag_to_group.end()) {
                                    const size_t idx = groups.size();
                                    tag_to_group.emplace(v.caller_tag, idx);
                                    PackageGroup g{};
                                    g.group_idx = idx;
                                    g.caller_tag = v.caller_tag;
                                    g.verbs.push_back(v);
                                    groups.push_back(std::move(g));
                                } else {
                                    groups[it->second].verbs.push_back(v);
                                }
                            }

                            if (!groups.empty()) {
                                const uint32_t num_workers = static_cast<uint32_t>(
                                    (std::min<size_t>)(groups.size(), kMaxStaWorkers));
                                std::vector<std::vector<PackageGroup>> buckets(num_workers);
                                for (size_t i = 0; i < groups.size(); ++i) {
                                    buckets[i % num_workers].push_back(std::move(groups[i]));
                                }

                                struct BatchCoord {
                                    std::mutex mtx;
                                    std::condition_variable cv;
                                    uint32_t pending{0};
                                    std::vector<std::vector<BridgeMenuNode>> group_nodes;
                                    bool any_live_items{false};
                                };
                                auto coord = std::make_shared<BatchCoord>();
                                coord->group_nodes.resize(groups.size());

                                auto shared_paths =
                                    std::make_shared<std::vector<std::wstring>>(std::move(req.paths));
                                uint32_t dispatched_mask = 0;

                                for (uint32_t w = 0; w < num_workers; ++w) {
                                    if (buckets[w].empty() || !workers[w].EnsureStarted(w)) {
                                        continue;
                                    }
                                    dispatched_mask |= (1u << w);
                                    {
                                        std::lock_guard lock(coord->mtx);
                                        coord->pending++;
                                    }
                                    workers[w].Post(
                                        [coord,
                                         sid,
                                         deadline,
                                         shared_paths,
                                         my_groups = std::move(buckets[w])](
                                            const DynamicComApis& apis,
                                            WorkerSessionMap& wmap,
                                            uint32_t worker_idx) {
                                            auto sess_ptr = std::make_unique<WorkerSession>();
                                            IShellItemArray* item_array =
                                                CreateShellItemArrayForPaths(apis, *shared_paths);
                                            if (item_array != nullptr) {
                                                sess_ptr->owned_objects.push_back(item_array);
                                            }

                                            for (const auto& grp : my_groups) {
                                                if (::GetTickCount64() >= deadline) {
                                                    break;
                                                }
                                                std::vector<BridgeMenuNode> nodes;
                                                for (const auto& verb : grp.verbs) {
                                                    if (::GetTickCount64() >= deadline) {
                                                        break;
                                                    }
                                                    CLSID clsid{};
                                                    if (FAILED(apis.clsid_from_str(
                                                            verb.clsid_upper.c_str(), &clsid))) {
                                                        continue;
                                                    }
                                                    IExplorerCommand* cmd = nullptr;
                                                    if (SUCCEEDED(SehCoCreateLocalExplorerCommand(
                                                            apis, clsid, &cmd)) &&
                                                        cmd != nullptr) {
                                                        sess_ptr->owned_objects.push_back(cmd);
                                                        ExtractNodeRecursive(
                                                            apis,
                                                            cmd,
                                                            item_array,
                                                            verb.caller_tag,
                                                            worker_idx,
                                                            *sess_ptr,
                                                            0u,
                                                            /*lazy_top_level=*/true,
                                                            nodes);
                                                    }
                                                    PumpStaMessages();
                                                }
                                                if (!nodes.empty()) {
                                                    std::lock_guard lock(coord->mtx);
                                                    coord->group_nodes[grp.group_idx] = std::move(nodes);
                                                }
                                            }

                                            const bool has_live =
                                                !sess_ptr->actions.empty() || !sess_ptr->submenus.empty();
                                            wmap[sid] = std::move(sess_ptr);

                                            {
                                                std::lock_guard lock(coord->mtx);
                                                if (has_live) {
                                                    coord->any_live_items = true;
                                                }
                                                if (coord->pending > 0) {
                                                    coord->pending--;
                                                }
                                            }
                                            coord->cv.notify_one();
                                        });
                                }

                                bool any_live = false;
                                {
                                    std::unique_lock lock(coord->mtx);
                                    const ULONGLONG now_ms = ::GetTickCount64();
                                    const ULONGLONG rem_ms =
                                        (deadline > now_ms) ? (deadline - now_ms) : 0ULL;
                                    if (coord->pending > 0 && rem_ms > 0) {
                                        (void)coord->cv.wait_for(
                                            lock, std::chrono::milliseconds(rem_ms), [&]() {
                                                return coord->pending == 0;
                                            });
                                    }
                                    any_live = coord->any_live_items;
                                    for (auto& gn : coord->group_nodes) {
                                        for (auto& n : gn) {
                                            resp.nodes.push_back(std::move(n));
                                        }
                                    }
                                }

                                if (any_live && dispatched_mask != 0) {
                                    sessions.push_back(SessionMeta{sid, ::GetTickCount64(), dispatched_mask});
                                    while (sessions.size() > 3) {
                                        const uint64_t old_sid = sessions.front().session_id;
                                        const uint32_t old_mask = sessions.front().worker_mask;
                                        sessions.pop_front();
                                        release_session_on_workers(old_sid, old_mask);
                                    }
                                } else if (dispatched_mask != 0) {
                                    release_session_on_workers(sid, dispatched_mask);
                                }
                            }

                            resp_buf = EncodeQueryBatchResponse(resp);
                        }
                    } else if (op == kOpQuerySubmenu) {
                        QuerySubmenuRequest req{};
                        if (DecodeQuerySubmenuRequest(reader, req)) {
                            QuerySubmenuResponse resp{};
                            const uint32_t widx = (req.submenu_id >> 24) & 0xFFu;
                            bool session_found = false;
                            for (auto& s : sessions) {
                                if (s.session_id == req.session_id) {
                                    s.last_used_ms = ::GetTickCount64();
                                    session_found = true;
                                    break;
                                }
                            }
                            if (session_found && widx < kMaxStaWorkers && workers[widx].IsStarted()) {
                                struct SubmenuSync {
                                    std::mutex mtx;
                                    std::condition_variable cv;
                                    bool done{false};
                                    std::vector<BridgeMenuNode> nodes;
                                };
                                auto sync = std::make_shared<SubmenuSync>();
                                const uint64_t sid = req.session_id;
                                const uint32_t sub_id = req.submenu_id;
                                workers[widx].Post(
                                    [sync, sid, sub_id](
                                        const DynamicComApis& apis,
                                        WorkerSessionMap& wmap,
                                        uint32_t worker_idx) {
                                        std::vector<BridgeMenuNode> children;
                                        if (const auto sit = wmap.find(sid);
                                            sit != wmap.end() && sit->second) {
                                            auto& sess = *sit->second;
                                            if (const auto it = sess.submenus.find(sub_id);
                                                it != sess.submenus.end()) {
                                                EnumerateSubmenuChildren(
                                                    apis, it->second, worker_idx, sess, children);
                                            }
                                        }
                                        {
                                            std::lock_guard lock(sync->mtx);
                                            sync->nodes = std::move(children);
                                            sync->done = true;
                                        }
                                        sync->cv.notify_one();
                                    });
                                const uint32_t wait_ms = std::clamp(req.timeout_ms, 200u, 2500u);
                                std::unique_lock lock(sync->mtx);
                                (void)sync->cv.wait_for(
                                    lock, std::chrono::milliseconds(wait_ms), [&]() {
                                        return sync->done;
                                    });
                                if (sync->done) {
                                    resp.nodes = std::move(sync->nodes);
                                }
                            }
                            resp_buf = EncodeQuerySubmenuResponse(resp);
                        }
                    } else if (op == kOpInvokeAction) {
                        InvokeActionRequest req{};
                        if (DecodeInvokeActionRequest(reader, req)) {
                            InvokeActionResponse resp{};
                            const uint32_t widx = (req.action_id >> 24) & 0xFFu;
                            bool session_found = false;
                            for (auto& s : sessions) {
                                if (s.session_id == req.session_id) {
                                    s.last_used_ms = ::GetTickCount64();
                                    session_found = true;
                                    break;
                                }
                            }
                            if (session_found && widx < kMaxStaWorkers && workers[widx].IsStarted()) {
                                struct InvokeSync {
                                    std::mutex mtx;
                                    std::condition_variable cv;
                                    bool done{false};
                                    int32_t hr{static_cast<int32_t>(0x80004005L)};
                                };
                                auto sync = std::make_shared<InvokeSync>();
                                const uint64_t sid = req.session_id;
                                const uint32_t aid = req.action_id;
                                workers[widx].Post(
                                    [sync, sid, aid](
                                        const DynamicComApis&, WorkerSessionMap& wmap, uint32_t) {
                                        int32_t hr = static_cast<int32_t>(0x80004005L);
                                        if (const auto sit = wmap.find(sid);
                                            sit != wmap.end() && sit->second) {
                                            const auto it = sit->second->actions.find(aid);
                                            if (it != sit->second->actions.end() &&
                                                it->second.cmd != nullptr) {
                                                (void)::AllowSetForegroundWindow(ASFW_ANY);
                                                hr = static_cast<int32_t>(
                                                    SehInvokeCmd(it->second.cmd, it->second.items));
                                                PumpStaMessages();
                                            }
                                        }
                                        {
                                            std::lock_guard lock(sync->mtx);
                                            sync->hr = hr;
                                            sync->done = true;
                                        }
                                        sync->cv.notify_one();
                                    });
                                std::unique_lock lock(sync->mtx);
                                (void)sync->cv.wait_for(
                                    lock, std::chrono::milliseconds(2500), [&]() { return sync->done; });
                                if (sync->done) {
                                    resp.hr = sync->hr;
                                }
                            }
                            resp_buf = EncodeInvokeActionResponse(resp);
                        }
                    }
                }

                if (!resp_buf.empty() && resp_buf.size() <= kMaxFrameBytes) {
                    const uint32_t resp_len = static_cast<uint32_t>(resp_buf.size());
                    if (WriteExactOverlapped(
                            pipe, &resp_len, sizeof(resp_len), io_event, stop_event_, 1500)) {
                        (void)WriteExactOverlapped(
                            pipe, resp_buf.data(), resp_buf.size(), io_event, stop_event_, 1500);
                    }
                }
            }
        }

        (void)::FlushFileBuffers(pipe);
        (void)::DisconnectNamedPipe(pipe);
        PumpStaMessages();
    }

    sessions.clear();
    for (auto& w : workers) {
        w.Stop();
    }
    ::CloseHandle(pipe);
    ::CloseHandle(io_event);
}

} // namespace liteshell::watchdog
