#include "os/pch.h"
#include "common/MediumLaunchBridgeProtocol.h"
#include "os/system/StartupPipeline.h"
#include "os/system/StartupInternal.h"
#include "os/system/FileSystemUtils.h"

namespace liteshell::os {

namespace {

using namespace startup_detail;
using Microsoft::WRL::ComPtr;

constexpr wchar_t kStartupApprovedBaseSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved";

constexpr wchar_t kRunSubKey64[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunSubKey32[] =
    L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run";

constexpr wchar_t kRunOnceSubKey64[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce";
constexpr wchar_t kRunOnceSubKey32[] =
    L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\RunOnce";

constexpr wchar_t kPolicyRunSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer\\Run";

constexpr wchar_t kSystemAppDataSubKey[] =
    L"Software\\Classes\\Local Settings\\Software\\Microsoft\\Windows\\CurrentVersion\\AppModel\\SystemAppData";

constexpr size_t kMaxRegValueNameCch = 16384u;
constexpr size_t kMaxRegValueDataBytes = 1024u * 1024u; // 1 MB single-value cap
constexpr int kMaxRegMoreDataRetries = 4;

[[nodiscard]] bool IsStopSignaled(HANDLE stop_event) noexcept {
    if (stop_event == nullptr) {
        return false;
    }
    return ::WaitForSingleObject(stop_event, 0) == WAIT_OBJECT_0;
}

void SetCurrentWorkerThreadName(const wchar_t* thread_name) noexcept {
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto pfn = []() noexcept -> SetThreadDescriptionFn {
        HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
        if (kernel32 == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<SetThreadDescriptionFn>(
            ::GetProcAddress(kernel32, "SetThreadDescription"));
    }();
    if (pfn != nullptr && thread_name != nullptr) {
        (void)pfn(::GetCurrentThread(), thread_name);
    }
}

[[nodiscard]] std::shared_ptr<void> MakeSharedEventHandle(HANDLE raw_handle) noexcept {
    if (raw_handle == nullptr || raw_handle == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    try {
        return std::shared_ptr<void>(raw_handle, [](void* h) noexcept {
            if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(static_cast<HANDLE>(h));
            }
        });
    } catch (...) {
        ::CloseHandle(raw_handle);
        return nullptr;
    }
}

struct ScopedKernelHandle {
    HANDLE h{nullptr};
    explicit ScopedKernelHandle(HANDLE handle = nullptr) noexcept : h(handle) {}
    ~ScopedKernelHandle() noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            ::CloseHandle(h);
        }
    }
    ScopedKernelHandle(const ScopedKernelHandle&) = delete;
    ScopedKernelHandle& operator=(const ScopedKernelHandle&) = delete;
};

// Waits on 0..N kernel handles while pumping pending STA thread messages via
// MsgWaitForMultipleObjectsEx so STA COM callbacks / Shell extensions never stall.
[[nodiscard]] DWORD WaitWithStaMessagePump(
    std::span<const HANDLE> handles,
    uint32_t timeout_ms) noexcept {
    const DWORD handle_count = static_cast<DWORD>(handles.size());
    const ULONGLONG deadline = ::GetTickCount64() + static_cast<ULONGLONG>(timeout_ms);

    for (;;) {
        if (handle_count > 0) {
            const DWORD fast = ::WaitForMultipleObjects(
                handle_count, handles.data(), FALSE, 0);
            if (fast >= WAIT_OBJECT_0 && fast < WAIT_OBJECT_0 + handle_count) {
                return fast;
            }
        }

        const ULONGLONG now = ::GetTickCount64();
        const DWORD remaining =
            (now >= deadline) ? 0u : static_cast<DWORD>(deadline - now);

        const DWORD wr = ::MsgWaitForMultipleObjectsEx(
            handle_count,
            handle_count > 0 ? handles.data() : nullptr,
            remaining,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);

        if (wr >= WAIT_OBJECT_0 && wr < WAIT_OBJECT_0 + handle_count) {
            return wr;
        }

        if (wr == WAIT_OBJECT_0 + handle_count) {
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    ::PostQuitMessage(static_cast<int>(msg.wParam));
                    return WAIT_TIMEOUT;
                }
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
            if (::GetTickCount64() >= deadline) {
                if (handle_count > 0) {
                    const DWORD post = ::WaitForMultipleObjects(
                        handle_count, handles.data(), FALSE, 0);
                    if (post >= WAIT_OBJECT_0 && post < WAIT_OBJECT_0 + handle_count) {
                        return post;
                    }
                }
                return WAIT_TIMEOUT;
            }
            continue;
        }

        return wr;
    }
}

struct ScopedRegKey {
    HKEY hkey{nullptr};
    ScopedRegKey() noexcept = default;
    explicit ScopedRegKey(HKEY h) noexcept : hkey(h) {}
    ~ScopedRegKey() noexcept {
        Reset();
    }
    ScopedRegKey(const ScopedRegKey&) = delete;
    ScopedRegKey& operator=(const ScopedRegKey&) = delete;
    ScopedRegKey(ScopedRegKey&& other) noexcept : hkey(other.hkey) {
        other.hkey = nullptr;
    }
    ScopedRegKey& operator=(ScopedRegKey&& other) noexcept {
        if (this != &other) {
            Reset();
            hkey = other.hkey;
            other.hkey = nullptr;
        }
        return *this;
    }
    void Reset(HKEY new_h = nullptr) noexcept {
        if (hkey != nullptr) {
            ::RegCloseKey(hkey);
        }
        hkey = new_h;
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return hkey != nullptr;
    }
};

// Safely extracts a wide string from raw REG_SZ / REG_EXPAND_SZ bytes, defending against:
// 1) Missing trailing '\0', 2) Odd trailing byte, and 3) Embedded '\0' followed by garbage.
[[nodiscard]] std::wstring ExtractCleanRegistryWideString(
    const uint8_t* raw_bytes,
    DWORD actual_cb) {
    if (raw_bytes == nullptr || actual_cb < sizeof(wchar_t)) {
        return {};
    }
    const size_t max_wchars = static_cast<size_t>(actual_cb) / sizeof(wchar_t);
    const auto* wptr = reinterpret_cast<const wchar_t*>(raw_bytes);
    const size_t clean_len = ::wcsnlen(wptr, max_wchars);
    return std::wstring(wptr, clean_len);
}

[[nodiscard]] LSTATUS CreateRegSubKeyAdaptive(
    HKEY parent,
    const wchar_t* sub_key,
    bool prefer_volatile,
    REGSAM desired_access,
    HKEY* out_hkey) noexcept {
    if (out_hkey == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    *out_hkey = nullptr;
    if (parent == nullptr || sub_key == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }

    const DWORD primary_opt = prefer_volatile ? REG_OPTION_VOLATILE : REG_OPTION_NON_VOLATILE;
    LSTATUS st = ::RegCreateKeyExW(
        parent,
        sub_key,
        0,
        nullptr,
        primary_opt,
        desired_access,
        nullptr,
        out_hkey,
        nullptr);
    if (st == ERROR_SUCCESS) {
        return ERROR_SUCCESS;
    }

    const DWORD fallback_opt = prefer_volatile ? REG_OPTION_NON_VOLATILE : REG_OPTION_VOLATILE;
    if (!prefer_volatile && st == ERROR_CHILD_MUST_BE_VOLATILE) {
        st = ::RegCreateKeyExW(
            parent,
            sub_key,
            0,
            nullptr,
            fallback_opt,
            desired_access,
            nullptr,
            out_hkey,
            nullptr);
    } else if (prefer_volatile) {
        st = ::RegCreateKeyExW(
            parent,
            sub_key,
            0,
            nullptr,
            fallback_opt,
            desired_access,
            nullptr,
            out_hkey,
            nullptr);
    }
    return st;
}

[[nodiscard]] std::optional<std::wstring> ReadRegistryStringValue(
    HKEY root,
    const wchar_t* sub_key,
    const wchar_t* value_name,
    REGSAM sam_flags = KEY_QUERY_VALUE) {
    if (root == nullptr || value_name == nullptr) {
        return std::nullopt;
    }

    ScopedRegKey opened;
    HKEY target_key = root;
    if (sub_key != nullptr && sub_key[0] != L'\0') {
        HKEY h = nullptr;
        if (::RegOpenKeyExW(root, sub_key, 0, sam_flags, &h) != ERROR_SUCCESS) {
            return std::nullopt;
        }
        opened.Reset(h);
        target_key = h;
    }

    DWORD type = 0;
    DWORD cb_data = 0;
    LSTATUS st = ::RegQueryValueExW(target_key, value_name, nullptr, &type, nullptr, &cb_data);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return std::nullopt;
    }
    if (cb_data == 0) {
        return std::wstring{};
    }
    if (cb_data > kMaxRegValueDataBytes) {
        return std::nullopt;
    }

    std::vector<uint8_t> buf(static_cast<size_t>(cb_data) + sizeof(wchar_t), 0);
    DWORD actual_cb = static_cast<DWORD>(buf.size());

    for (int attempt = 0; attempt <= kMaxRegMoreDataRetries; ++attempt) {
        actual_cb = static_cast<DWORD>(buf.size());
        st = ::RegQueryValueExW(
            target_key, value_name, nullptr, &type, buf.data(), &actual_cb);
        if (st != ERROR_MORE_DATA) {
            break;
        }
        if (attempt == kMaxRegMoreDataRetries || actual_cb > kMaxRegValueDataBytes) {
            return std::nullopt;
        }
        const size_t next_cap = (std::min)(
            kMaxRegValueDataBytes,
            (std::max)(static_cast<size_t>(actual_cb), buf.size() * 2u));
        buf.assign(next_cap + sizeof(wchar_t), 0);
    }

    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return std::nullopt;
    }

    return ExtractCleanRegistryWideString(buf.data(), actual_cb);
}

[[nodiscard]] bool WriteLiteShellVolatileAuthLuid(std::wstring_view auth_luid) noexcept {
    try {
        HKEY hparent = nullptr;
        if (CreateRegSubKeyAdaptive(
                HKEY_CURRENT_USER,
                kLiteShellParentSubKey,
                /*prefer_volatile=*/false,
                KEY_CREATE_SUB_KEY | KEY_QUERY_VALUE,
                &hparent) != ERROR_SUCCESS) {
            return false;
        }
        ScopedRegKey parent_guard(hparent);

        HKEY hvol = nullptr;
        if (CreateRegSubKeyAdaptive(
                hparent,
                kLiteShellVolatileLeafName,
                /*prefer_volatile=*/true,
                KEY_SET_VALUE | KEY_QUERY_VALUE,
                &hvol) != ERROR_SUCCESS) {
            return false;
        }
        ScopedRegKey vol_guard(hvol);

        const std::wstring val_str(auth_luid);
        const DWORD cb_bytes =
            static_cast<DWORD>((val_str.size() + 1u) * sizeof(wchar_t));
        const LSTATUS st = ::RegSetValueExW(
            hvol,
            kLiteShellStartupAuthLuidValue,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(val_str.c_str()),
            cb_bytes);
        return st == ERROR_SUCCESS;
    } catch (...) {
        return false;
    }
}

void MarkExplorerStartupHasBeenRunBestEffort(uint32_t session_id) noexcept {
    try {
        HKEY hsession_info = nullptr;
        if (CreateRegSubKeyAdaptive(
                HKEY_CURRENT_USER,
                kExplorerSessionInfoSubKeyPrefix,
                /*prefer_volatile=*/false,
                KEY_CREATE_SUB_KEY | KEY_QUERY_VALUE,
                &hsession_info) != ERROR_SUCCESS) {
            return;
        }
        ScopedRegKey session_info_guard(hsession_info);

        const std::wstring sid_str = std::to_wstring(session_id);
        HKEY hsid = nullptr;
        if (CreateRegSubKeyAdaptive(
                hsession_info,
                sid_str.c_str(),
                /*prefer_volatile=*/true,
                KEY_CREATE_SUB_KEY | KEY_QUERY_VALUE,
                &hsid) != ERROR_SUCCESS) {
            return;
        }
        ScopedRegKey sid_guard(hsid);

        HKEY hmarker = nullptr;
        if (CreateRegSubKeyAdaptive(
                hsid,
                kExplorerStartupHasBeenRunSubKeyName,
                /*prefer_volatile=*/true,
                KEY_QUERY_VALUE,
                &hmarker) == ERROR_SUCCESS) {
            ::RegCloseKey(hmarker);
        }
    } catch (...) {
    }
}

[[nodiscard]] const wchar_t* ApprovedCategorySubKeyName(
    StartupApprovedCategory category) noexcept {
    switch (category) {
        case StartupApprovedCategory::Run:           return L"Run";
        case StartupApprovedCategory::Run32:         return L"Run32";
        case StartupApprovedCategory::StartupFolder: return L"StartupFolder";
        case StartupApprovedCategory::StartupApps:   return L"StartupApps";
    }
    return L"Run";
}

[[nodiscard]] std::optional<bool> QuerySingleStartupApprovedHive(
    HKEY root,
    StartupApprovedCategory category,
    std::wstring_view entry_name) noexcept {
    if (root == nullptr || entry_name.empty()) {
        return std::nullopt;
    }

    try {
        std::wstring subkey(kStartupApprovedBaseSubKey);
        subkey.push_back(L'\\');
        subkey.append(ApprovedCategorySubKeyName(category));

        HKEY hkey = nullptr;
        if (::RegOpenKeyExW(
                root, subkey.c_str(), 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &hkey) !=
            ERROR_SUCCESS) {
            return std::nullopt;
        }
        ScopedRegKey guard(hkey);

        const std::wstring value_name(entry_name);
        std::array<uint8_t, 64> stack_buf{};
        DWORD type = 0;
        DWORD cb_data = static_cast<DWORD>(stack_buf.size());
        const LSTATUS st = ::RegQueryValueExW(
            hkey, value_name.c_str(), nullptr, &type, stack_buf.data(), &cb_data);
        if (st == ERROR_SUCCESS) {
            if (cb_data == 0 || (type != REG_BINARY && type != REG_DWORD)) {
                return std::nullopt;
            }
            return StartupPipeline::IsStartupApprovedBinaryDataEnabled(
                std::span<const uint8_t>(stack_buf.data(), cb_data));
        }

        if (st == ERROR_MORE_DATA && cb_data > 0 && cb_data <= 4096u) {
            std::vector<uint8_t> dyn_buf(cb_data);
            DWORD actual_cb = cb_data;
            if (::RegQueryValueExW(
                    hkey, value_name.c_str(), nullptr, &type, dyn_buf.data(), &actual_cb) ==
                    ERROR_SUCCESS &&
                actual_cb >= 1 &&
                (type == REG_BINARY || type == REG_DWORD)) {
                return StartupPipeline::IsStartupApprovedBinaryDataEnabled(
                    std::span<const uint8_t>(dyn_buf.data(), actual_cb));
            }
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<bool> QueryStartupApprovedHiveExactThenTrimmed(
    HKEY root,
    StartupApprovedCategory category,
    std::wstring_view raw_entry_name,
    std::wstring_view trimmed_entry_name) noexcept {
    if (const auto exact_hit =
            QuerySingleStartupApprovedHive(root, category, raw_entry_name);
        exact_hit.has_value()) {
        return exact_hit;
    }
    if (!trimmed_entry_name.empty() &&
        trimmed_entry_name.size() != raw_entry_name.size()) {
        return QuerySingleStartupApprovedHive(root, category, trimmed_entry_name);
    }
    return std::nullopt;
}

struct EnumeratedRegStringValue {
    std::wstring name;
    std::wstring data;
};

[[nodiscard]] std::vector<EnumeratedRegStringValue> SnapshotRegistryStringValues(HKEY hkey) {
    std::vector<EnumeratedRegStringValue> out;
    if (hkey == nullptr) {
        return out;
    }

    DWORD value_count = 0;
    if (::RegQueryInfoKeyW(
            hkey,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            &value_count,
            nullptr,
            nullptr,
            nullptr,
            nullptr) == ERROR_SUCCESS) {
        if (value_count == 0) {
            return out;
        }
        out.reserve((std::min)(static_cast<size_t>(value_count), size_t{256}));
    }

    std::vector<wchar_t> name_buf(260u, L'\0');
    std::vector<uint8_t> data_buf(512u, 0u);

    for (DWORD idx = 0;; ++idx) {
        DWORD name_cch = 0;
        DWORD type = 0;
        DWORD data_cb = 0;
        LSTATUS st = ERROR_SUCCESS;

        for (int attempt = 0; attempt <= kMaxRegMoreDataRetries; ++attempt) {
            name_cch = static_cast<DWORD>(name_buf.size());
            type = 0;
            data_cb = static_cast<DWORD>(data_buf.size());

            st = ::RegEnumValueW(
                hkey,
                idx,
                name_buf.data(),
                &name_cch,
                nullptr,
                &type,
                data_buf.data(),
                &data_cb);

            if (st != ERROR_MORE_DATA || attempt == kMaxRegMoreDataRetries) {
                break;
            }

            bool grew_any = false;
            if (name_buf.size() < kMaxRegValueNameCch && data_cb <= data_buf.size()) {
                const size_t next_name_cap = (std::min)(
                    kMaxRegValueNameCch,
                    (std::max)(static_cast<size_t>(name_cch) + 16u, name_buf.size() * 4u));
                if (next_name_cap > name_buf.size()) {
                    name_buf.assign(next_name_cap, L'\0');
                    grew_any = true;
                }
            }

            if (data_cb > data_buf.size()) {
                if (data_cb > kMaxRegValueDataBytes) {
                    break;
                }
                const size_t next_data_cap = (std::min)(
                    kMaxRegValueDataBytes,
                    (std::max)(
                        static_cast<size_t>(data_cb) + sizeof(wchar_t) * 2u,
                        data_buf.size() * 2u));
                if (next_data_cap + sizeof(wchar_t) > data_buf.size()) {
                    data_buf.assign(next_data_cap + sizeof(wchar_t), 0u);
                    grew_any = true;
                }
            } else if (!grew_any && data_buf.size() < kMaxRegValueDataBytes) {
                const size_t next_data_cap = (std::min)(
                    kMaxRegValueDataBytes, data_buf.size() * 4u);
                data_buf.assign(next_data_cap + sizeof(wchar_t), 0u);
                grew_any = true;
            }

            if (!grew_any) {
                break;
            }
        }

        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
            continue;
        }

        const size_t clean_name_len = ::wcsnlen(
            name_buf.data(),
            (std::min)(static_cast<size_t>(name_cch), name_buf.size()));
        std::wstring val_name(name_buf.data(), clean_name_len);
        std::wstring val_data = ExtractCleanRegistryWideString(data_buf.data(), data_cb);

        out.push_back(EnumeratedRegStringValue{std::move(val_name), std::move(val_data)});
    }

    return out;
}

[[nodiscard]] std::vector<std::wstring> EnumerateSortedSubKeys(HKEY hkey) {
    std::vector<std::wstring> subkeys;
    if (hkey == nullptr) {
        return subkeys;
    }

    DWORD subkey_count = 0;
    DWORD max_subkey_cch = 0;
    if (::RegQueryInfoKeyW(
            hkey,
            nullptr,
            nullptr,
            nullptr,
            &subkey_count,
            &max_subkey_cch,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr) != ERROR_SUCCESS ||
        subkey_count == 0) {
        return subkeys;
    }

    subkeys.reserve((std::min)(static_cast<size_t>(subkey_count), size_t{512}));
    std::vector<wchar_t> name_buf(
        std::clamp(static_cast<size_t>(max_subkey_cch) + 4u, size_t{260}, size_t{1024}),
        L'\0');

    for (DWORD idx = 0;; ++idx) {
        DWORD name_cch = static_cast<DWORD>(name_buf.size());
        const LSTATUS st = ::RegEnumKeyExW(
            hkey, idx, name_buf.data(), &name_cch, nullptr, nullptr, nullptr, nullptr);
        if (st == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (st == ERROR_SUCCESS && name_cch > 0) {
            const size_t clean_len = ::wcsnlen(name_buf.data(), name_cch);
            if (clean_len > 0) {
                subkeys.emplace_back(name_buf.data(), clean_len);
            }
        }
    }

    std::sort(
        subkeys.begin(),
        subkeys.end(),
        [](const std::wstring& a, const std::wstring& b) {
            const int cmp = CompareIgnoreCaseWide(a, b);
            return (cmp != 0) ? (cmp < 0) : (a < b);
        });
    return subkeys;
}

struct RunValuePrefixFlags {
    bool allow_safe_mode{false};
    bool defer_delete{false};
};

[[nodiscard]] RunValuePrefixFlags ParseRunValuePrefixes(
    std::wstring_view raw_name,
    bool parse_bang) noexcept {
    RunValuePrefixFlags flags{};
    for (wchar_t ch : raw_name) {
        if (ch == L'*') {
            flags.allow_safe_mode = true;
        } else if (parse_bang && ch == L'!') {
            flags.defer_delete = true;
        } else {
            break;
        }
    }
    return flags;
}

} // namespace

// ============================================================================
// StartupPipeline Lifecycle & Transient Worker Thread Management
// ============================================================================

StartupPipeline::StartupPipeline() = default;

StartupPipeline::~StartupPipeline() noexcept {
    Stop();
}

bool StartupPipeline::StartAsync(StartupPipelineOptions options) {
    if (!options.enabled) {
        return false;
    }

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return false;
    }

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    stop_event_.reset();

    auto shared_stop = MakeSharedEventHandle(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!shared_stop) {
        return false;
    }

    const uint64_t my_gen = ++run_generation_;
    stop_event_ = shared_stop;
    running_.store(true, std::memory_order_release);

    const HWND notify_hwnd = options.completion_notify_hwnd;
    const UINT notify_msg = options.completion_notify_msg;

    try {
        worker_thread_ = std::thread(
            [this,
             my_gen,
             notify_hwnd,
             notify_msg,
             worker_stop_event = std::move(shared_stop)]() mutable {
                SetCurrentWorkerThreadName(L"LiteShell.StartupPipeline");
                const HRESULT com_hr = ::CoInitializeEx(
                    nullptr,
                    COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

                try {
                    RunPipeline(static_cast<HANDLE>(worker_stop_event.get()));
                } catch (...) {
                }

                if (SUCCEEDED(com_hr)) {
                    ::CoUninitialize();
                }

                {
                    std::lock_guard<std::mutex> done_lock(lifecycle_mutex_);
                    if (run_generation_ == my_gen) {
                        stop_event_.reset();
                        active_worker_id_ = std::thread::id{};
                        running_.store(false, std::memory_order_release);
                    }
                    lifecycle_cv_.notify_all();
                }

                // Notify Host UI window so it immediately joins this finished std::thread
                // and reclaims all transient resources (zero steady-state session footprint).
                if (notify_hwnd != nullptr && notify_msg != 0 && ::IsWindow(notify_hwnd)) {
                    (void)::PostMessageW(notify_hwnd, notify_msg, 0, 0);
                }
            });
        active_worker_id_ = worker_thread_.get_id();
    } catch (...) {
        stop_event_.reset();
        active_worker_id_ = std::thread::id{};
        running_.store(false, std::memory_order_release);
        return false;
    }

    return true;
}

void StartupPipeline::Stop() noexcept {
    try {
        std::thread thread_to_join;
        uint64_t target_gen = 0;
        bool was_running = false;
        bool is_self_worker = false;

        {
            std::lock_guard<std::mutex> lock(lifecycle_mutex_);
            target_gen = run_generation_;
            was_running = running_.load(std::memory_order_acquire);
            is_self_worker =
                (active_worker_id_ != std::thread::id{}) &&
                (active_worker_id_ == std::this_thread::get_id());

            if (stop_event_) {
                ::SetEvent(static_cast<HANDLE>(stop_event_.get()));
            }
            if (worker_thread_.joinable()) {
                thread_to_join = std::move(worker_thread_);
            }
        }

        if (thread_to_join.joinable()) {
            if (thread_to_join.get_id() == std::this_thread::get_id()) {
                thread_to_join.detach();
                std::lock_guard<std::mutex> lock(lifecycle_mutex_);
                if (run_generation_ == target_gen) {
                    stop_event_.reset();
                    active_worker_id_ = std::thread::id{};
                    running_.store(false, std::memory_order_release);
                }
                lifecycle_cv_.notify_all();
                return;
            }
            thread_to_join.join();
        }

        std::unique_lock<std::mutex> lock(lifecycle_mutex_);
        if (was_running && !is_self_worker) {
            lifecycle_cv_.wait(lock, [&]() noexcept {
                return !running_.load(std::memory_order_acquire) ||
                       run_generation_ != target_gen;
            });
        }
        if (run_generation_ == target_gen) {
            stop_event_.reset();
            active_worker_id_ = std::thread::id{};
            running_.store(false, std::memory_order_release);
            lifecycle_cv_.notify_all();
        }
    } catch (...) {
    }
}

// ============================================================================
// Logon Session Idempotency Guard
// ============================================================================

std::wstring StartupPipeline::FormatAuthenticationLuid(LUID luid) {
    wchar_t buf[32]{};
    ::swprintf_s(
        buf,
        L"%08lX:%08lX",
        static_cast<unsigned long>(static_cast<uint32_t>(luid.HighPart)),
        static_cast<unsigned long>(luid.LowPart));
    return std::wstring(buf);
}

bool StartupPipeline::QueryCurrentAuthenticationLuid(std::wstring& out_auth_luid) noexcept {
    try {
        out_auth_luid.clear();
        HANDLE raw_token = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &raw_token) == FALSE ||
            raw_token == nullptr) {
            return false;
        }
        ScopedKernelHandle token_guard(raw_token);

        TOKEN_STATISTICS stats{};
        DWORD ret_len = 0;
        if (::GetTokenInformation(
                token_guard.h, TokenStatistics, &stats, sizeof(stats), &ret_len) == FALSE) {
            return false;
        }

        out_auth_luid = FormatAuthenticationLuid(stats.AuthenticationId);
        return !out_auth_luid.empty();
    } catch (...) {
        return false;
    }
}

uint32_t StartupPipeline::QueryCurrentSessionId() noexcept {
    DWORD session_id = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) == FALSE) {
        return 0;
    }
    return static_cast<uint32_t>(session_id);
}

SessionStartupLockStatus StartupPipeline::TryAcquireSessionStartupLock() noexcept {
    try {
        const uint32_t session_id = QueryCurrentSessionId();
        std::wstring current_luid;
        if (!QueryCurrentAuthenticationLuid(current_luid) || current_luid.empty()) {
            return SessionStartupLockStatus::Error;
        }

        // 1. Check HKCU\Software\LiteShell\VolatileSession\StartupRunAuthLuid
        const std::optional<std::wstring> stored_luid_opt = ReadRegistryStringValue(
            HKEY_CURRENT_USER,
            kLiteShellVolatileSessionSubKey,
            kLiteShellStartupAuthLuidValue,
            KEY_QUERY_VALUE);

        if (stored_luid_opt.has_value() && !stored_luid_opt->empty()) {
            if (EqualsIgnoreCaseWide(TrimWideWhitespace(*stored_luid_opt), current_luid)) {
                return SessionStartupLockStatus::AlreadyRunByLiteShell;
            }
        }

        // 2. Unconditionally check whether startup already ran in this Windows session
        //    (guards against token AuthenticationId changes during hot-upgrade).
        const std::wstring explorer_marker_subkey = std::format(
            L"{}\\{}\\{}",
            kExplorerSessionInfoSubKeyPrefix,
            session_id,
            kExplorerStartupHasBeenRunSubKeyName);

        HKEY hexp = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                explorer_marker_subkey.c_str(),
                0,
                KEY_QUERY_VALUE,
                &hexp) == ERROR_SUCCESS) {
            ::RegCloseKey(hexp);
            (void)WriteLiteShellVolatileAuthLuid(current_luid);
            return SessionStartupLockStatus::AlreadyRunByExplorer;
        }

        // 3. Stamp volatile StartupRunAuthLuid and synchronize Explorer's StartupHasBeenRun
        if (!WriteLiteShellVolatileAuthLuid(current_luid)) {
            return SessionStartupLockStatus::Error;
        }
        MarkExplorerStartupHasBeenRunBestEffort(session_id);
        return SessionStartupLockStatus::Acquired;
    } catch (...) {
        return SessionStartupLockStatus::Error;
    }
}

// ============================================================================
// StartupApproved Evaluation
// ============================================================================

bool StartupPipeline::IsStartupEntryApproved(
    StartupApprovedCategory category,
    std::wstring_view entry_name,
    bool is_machine_scope) noexcept {
    if (entry_name.empty()) {
        return true;
    }

    try {
        const std::wstring_view trimmed = TrimWideWhitespace(entry_name);

        // Query exact untrimmed value name first (prevents trailing-space bypass),
        // falling back to trimmed name only when exact name is absent.
        if (const auto hkcu_state = QueryStartupApprovedHiveExactThenTrimmed(
                HKEY_CURRENT_USER, category, entry_name, trimmed);
            hkcu_state.has_value()) {
            return *hkcu_state;
        }

        if (is_machine_scope) {
            if (const auto hklm_state = QueryStartupApprovedHiveExactThenTrimmed(
                    HKEY_LOCAL_MACHINE, category, entry_name, trimmed);
                hklm_state.has_value()) {
                return *hklm_state;
            }
        }
        return true;
    } catch (...) {
        return true;
    }
}

// ============================================================================
// Synchronous Item Execution Engine (STA COM + Message-Pumped Wait)
// ============================================================================

StartupExecutionOutcome StartupPipeline::ExecuteItem(
    const StartupWorkItem& item,
    HANDLE stop_event,
    bool wait_for_exit,
    uint32_t wait_timeout_ms) noexcept {
    StartupExecutionOutcome outcome{};
    try {
        if (item.target.empty()) {
            outcome.error_code = ERROR_INVALID_PARAMETER;
            return outcome;
        }
        if (IsStopSignaled(stop_event)) {
            outcome.aborted_by_stop = true;
            outcome.error_code = ERROR_CANCELLED;
            return outcome;
        }

        ScopedFallbackComApartment com_guard;
        // Do NOT call AllowSetForegroundWindow(ASFW_ANY / pid) during background boot
        // startup: AllowSetForegroundWindow is a process-wide single-slot override, and
        // narrowing it to a background startup PID strips foreground activation rights
        // from concurrent user-initiated launches (e.g. opening Desktop files after boot).

        if (item.mechanism == StartupLaunchMechanism::UwpAumidActivation) {
            ComPtr<IApplicationActivationManager> aam;
            HRESULT hr = ::CoCreateInstance(
                CLSID_ApplicationActivationManager,
                nullptr,
                CLSCTX_LOCAL_SERVER,
                IID_PPV_ARGS(&aam));
            if (FAILED(hr) || !aam) {
                hr = ::CoCreateInstance(
                    CLSID_ApplicationActivationManager,
                    nullptr,
                    CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
                    IID_PPV_ARGS(&aam));
            }
            if (FAILED(hr) || !aam) {
                outcome.error_code = static_cast<int32_t>(hr);
                return outcome;
            }

            DWORD pid = 0;
            hr = aam->ActivateApplication(
                item.target.c_str(),
                item.arguments.empty() ? nullptr : item.arguments.c_str(),
                AO_NONE,
                &pid);
            if (FAILED(hr)) {
                outcome.error_code = static_cast<int32_t>(hr);
                return outcome;
            }

            outcome.launched = true;
            outcome.process_id = static_cast<uint32_t>(pid);
            return outcome;
        }

        // Win32Command via Medium-IL Watchdog bridge (or ShellExecuteExW fallback)
        std::wstring effective_cwd = item.working_dir;
        if (effective_cwd.empty() || IsRemoteUncPath(effective_cwd) ||
            !IsExistingDirectory(effective_cwd)) {
            effective_cwd = ResolveExecutableWorkingDirectory(item.target);
        }

        HANDLE child_proc_handle = nullptr;
        uint32_t child_pid = 0;
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        const auto bridge_status = launch_bridge::TryShellExecuteViaMediumBridge(
            nullptr,
            item.target.c_str(),
            item.arguments.empty() ? nullptr : item.arguments.c_str(),
            effective_cwd.empty() ? nullptr : effective_cwd.c_str(),
            nullptr,
            SEE_MASK_NOCLOSEPROCESS | SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC,
            SW_SHOWNORMAL,
            false,
            0,
            true,
            bridge_ok,
            bridge_err,
            child_pid,
            /*grant_foreground_rights=*/false);

        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            if (!bridge_ok) {
                outcome.error_code = static_cast<int32_t>(bridge_err != 0 ? bridge_err : ERROR_GEN_FAILURE);
                return outcome;
            }
            outcome.launched = true;
            outcome.process_id = child_pid;
            if (wait_for_exit && wait_timeout_ms > 0 && child_pid != 0) {
                child_proc_handle = ::OpenProcess(
                    SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid);
            }
        } else {
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof(SHELLEXECUTEINFOW);
            sei.fMask =
                SEE_MASK_NOCLOSEPROCESS | SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            sei.hwnd = nullptr;
            sei.lpVerb = nullptr;
            sei.lpFile = item.target.c_str();
            sei.lpParameters = item.arguments.empty() ? nullptr : item.arguments.c_str();
            sei.lpDirectory = effective_cwd.empty() ? nullptr : effective_cwd.c_str();
            sei.nShow = SW_SHOWNORMAL;

            if (!::ShellExecuteExW(&sei)) {
                const DWORD err = ::GetLastError();
                outcome.error_code = static_cast<int32_t>(err != 0 ? err : ERROR_GEN_FAILURE);
                return outcome;
            }

            outcome.launched = true;
            child_proc_handle = sei.hProcess;
            if (child_proc_handle != nullptr) {
                const DWORD pid = ::GetProcessId(child_proc_handle);
                outcome.process_id = static_cast<uint32_t>(pid);
            }
        }

        if (child_proc_handle != nullptr) {
            ScopedKernelHandle proc_guard(child_proc_handle);

            if (wait_for_exit && wait_timeout_ms > 0) {
                if (stop_event != nullptr) {
                    const HANDLE wait_handles[2] = {proc_guard.h, stop_event};
                    if (WaitWithStaMessagePump(wait_handles, wait_timeout_ms) ==
                        WAIT_OBJECT_0 + 1) {
                        outcome.aborted_by_stop = true;
                    }
                } else {
                    const HANDLE wait_handles[1] = {proc_guard.h};
                    (void)WaitWithStaMessagePump(wait_handles, wait_timeout_ms);
                }
            }
        }
        return outcome;
    } catch (...) {
        outcome.launched = false;
        outcome.error_code = ERROR_OUTOFMEMORY;
        return outcome;
    }
}

// ============================================================================
// Windows 11 Startup Discovery & Ordered Execution
// ============================================================================

void StartupPipeline::RunPipeline(HANDLE stop_event) {
    if (IsStopSignaled(stop_event)) {
        return;
    }

    if (TryAcquireSessionStartupLock() != SessionStartupLockStatus::Acquired) {
        return;
    }

    const bool is_safe_mode = (::GetSystemMetrics(SM_CLEANBOOT) != 0);
    bool has_prior_regular_launch = false;

    auto wait_stagger_if_needed = [&]() -> bool {
        if (IsStopSignaled(stop_event)) {
            return false;
        }
        if (has_prior_regular_launch && kInterLaunchStaggerMs > 0) {
            if (stop_event != nullptr) {
                const HANDLE wait_handles[1] = {stop_event};
                if (WaitWithStaMessagePump(wait_handles, kInterLaunchStaggerMs) == WAIT_OBJECT_0) {
                    return false;
                }
            } else {
                (void)WaitWithStaMessagePump({}, kInterLaunchStaggerMs);
            }
        }
        return !IsStopSignaled(stop_event);
    };

    auto launch_regular_item = [&](const StartupWorkItem& item) {
        if (!wait_stagger_if_needed()) {
            return;
        }
        const StartupExecutionOutcome out = ExecuteItem(item, stop_event, false, 0u);
        if (out.launched) {
            has_prior_regular_launch = true;
        }
    };

    auto process_run_once_key = [&](HKEY root, const wchar_t* subkey_path) {
        if (root == nullptr || IsStopSignaled(stop_event)) {
            return;
        }

        // Must open RunOnce with write access; under UAC Medium IL on HKLM\RunOnce,
        // skip cleanly on ERROR_ACCESS_DENIED rather than launching without deleting.
        HKEY hkey = nullptr;
        if (::RegOpenKeyExW(
                root,
                subkey_path,
                0,
                KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
                &hkey) != ERROR_SUCCESS) {
            return;
        }
        ScopedRegKey key_guard(hkey);

        const auto values = SnapshotRegistryStringValues(hkey);
        for (const auto& entry : values) {
            if (IsStopSignaled(stop_event)) {
                return;
            }

            const RunValuePrefixFlags pfx =
                ParseRunValuePrefixes(entry.name, /*parse_bang=*/true);
            if (is_safe_mode && !pfx.allow_safe_mode) {
                continue;
            }

            ParsedCommandLine parsed = ParseRegistryCommandLine(entry.data);
            if (parsed.executable.empty()) {
                continue;
            }

            StartupWorkItem item{};
            item.mechanism = StartupLaunchMechanism::Win32Command;
            item.target = std::move(parsed.executable);
            item.arguments = std::move(parsed.arguments);
            item.working_dir = std::move(parsed.working_dir);

            if (!pfx.defer_delete) {
                // Wait stagger first so cancellation preserves RunOnce value, then delete before launch.
                if (!wait_stagger_if_needed()) {
                    return;
                }
                if (::RegDeleteValueW(hkey, entry.name.c_str()) != ERROR_SUCCESS) {
                    continue;
                }
                const StartupExecutionOutcome out = ExecuteItem(item, stop_event, false, 0u);
                if (out.launched) {
                    has_prior_regular_launch = true;
                }
            } else {
                // '!' prefix: defer deletion until child exits (up to 30s STA-pumped wait).
                if (!wait_stagger_if_needed()) {
                    return;
                }
                const StartupExecutionOutcome out =
                    ExecuteItem(item, stop_event, true, kRunOnceDeferredWaitTimeoutMs);
                if (out.launched && !out.aborted_by_stop && !IsStopSignaled(stop_event)) {
                    (void)::RegDeleteValueW(hkey, entry.name.c_str());
                }
            }
        }
    };

    auto process_run_key = [&](HKEY root,
                               const wchar_t* subkey_path,
                               REGSAM sam_flags,
                               bool check_startup_approved,
                               StartupApprovedCategory approved_cat,
                               bool is_machine_scope) {
        if (root == nullptr || IsStopSignaled(stop_event)) {
            return;
        }

        HKEY hkey = nullptr;
        if (::RegOpenKeyExW(root, subkey_path, 0, sam_flags, &hkey) != ERROR_SUCCESS) {
            return;
        }
        ScopedRegKey key_guard(hkey);

        const auto values = SnapshotRegistryStringValues(hkey);
        for (const auto& entry : values) {
            if (IsStopSignaled(stop_event)) {
                return;
            }
            if (entry.name.empty()) {
                continue;
            }

            const RunValuePrefixFlags pfx =
                ParseRunValuePrefixes(entry.name, /*parse_bang=*/false);
            if (is_safe_mode && !pfx.allow_safe_mode) {
                continue;
            }

            if (check_startup_approved &&
                !IsStartupEntryApproved(approved_cat, entry.name, is_machine_scope)) {
                continue;
            }

            ParsedCommandLine parsed = ParseRegistryCommandLine(entry.data);
            if (parsed.executable.empty()) {
                continue;
            }

            StartupWorkItem item{};
            item.mechanism = StartupLaunchMechanism::Win32Command;
            item.target = std::move(parsed.executable);
            item.arguments = std::move(parsed.arguments);
            item.working_dir = std::move(parsed.working_dir);
            launch_regular_item(item);
        }
    };

    auto process_startup_folder = [&](REFKNOWNFOLDERID folder_id, bool is_machine_scope) {
        if (is_safe_mode || IsStopSignaled(stop_event)) {
            return;
        }

        const std::filesystem::path folder_path = QueryKnownFolderOptional(folder_id);
        const std::wstring folder_str = folder_path.wstring();
        if (folder_str.empty() || !IsExistingDirectory(folder_str)) {
            return;
        }

        const std::wstring search_pattern =
            FileSystemUtils::ToExtendedLengthPath((folder_path / L"*").wstring());
        WIN32_FIND_DATAW fd{};
        HANDLE hfind = ::FindFirstFileExW(
            search_pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hfind == INVALID_HANDLE_VALUE) {
            return;
        }

        std::vector<std::wstring> file_names;
        do {
            const std::wstring_view fname(fd.cFileName);
            if (fname.empty() || fname == L"." || fname == L"..") {
                continue;
            }
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                continue;
            }
            if ((fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
                continue;
            }
            if (EqualsIgnoreCaseWide(fname, L"desktop.ini") ||
                EqualsIgnoreCaseWide(fname, L"thumbs.db") ||
                StartsWithIgnoreCaseWide(fname, L"~$")) {
                continue;
            }
            file_names.emplace_back(fname);
        } while (::FindNextFileW(hfind, &fd) != FALSE);
        ::FindClose(hfind);

        std::sort(
            file_names.begin(),
            file_names.end(),
            [](const std::wstring& a, const std::wstring& b) {
                const int cmp = CompareIgnoreCaseWide(a, b);
                return (cmp != 0) ? (cmp < 0) : (a < b);
            });

        for (const std::wstring& fname : file_names) {
            if (IsStopSignaled(stop_event)) {
                return;
            }

            if (!IsStartupEntryApproved(
                    StartupApprovedCategory::StartupFolder, fname, is_machine_scope)) {
                continue;
            }

            const std::filesystem::path full_item_path = folder_path / fname;
            std::wstring cwd;
            if (EndsWithIgnoreCaseWide(fname, L".lnk")) {
                cwd = ResolveShortcutWorkingDirectory(full_item_path);
            } else if (EndsWithIgnoreCaseWide(fname, L".url")) {
                cwd = GetUserProfileDir();
            } else {
                cwd = folder_str;
            }

            StartupWorkItem item{};
            item.mechanism = StartupLaunchMechanism::Win32Command;
            item.target = full_item_path.wstring();
            item.working_dir = std::move(cwd);
            launch_regular_item(item);
        }
    };

    // 1. Machine RunOnce (64-bit & WOW6432Node)
    process_run_once_key(HKEY_LOCAL_MACHINE, kRunOnceSubKey64);
    process_run_once_key(HKEY_LOCAL_MACHINE, kRunOnceSubKey32);

    // 2. Machine Group Policy Run (unfiltered by StartupApproved)
    process_run_key(
        HKEY_LOCAL_MACHINE,
        kPolicyRunSubKey,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY,
        /*check_startup_approved=*/false,
        StartupApprovedCategory::Run,
        /*is_machine_scope=*/true);

    // 3. Machine Run (64-bit & WOW6432Node)
    process_run_key(
        HKEY_LOCAL_MACHINE,
        kRunSubKey64,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY,
        /*check_startup_approved=*/true,
        StartupApprovedCategory::Run,
        /*is_machine_scope=*/true);
    process_run_key(
        HKEY_LOCAL_MACHINE,
        kRunSubKey32,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY,
        /*check_startup_approved=*/true,
        StartupApprovedCategory::Run32,
        /*is_machine_scope=*/true);

    // 4. User Group Policy Run (unfiltered by StartupApproved)
    process_run_key(
        HKEY_CURRENT_USER,
        kPolicyRunSubKey,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY,
        /*check_startup_approved=*/false,
        StartupApprovedCategory::Run,
        /*is_machine_scope=*/false);

    // 5. User Run (opened once with KEY_QUERY_VALUE) + literal WOW6432Node\Run compatibility
    process_run_key(
        HKEY_CURRENT_USER,
        kRunSubKey64,
        KEY_QUERY_VALUE,
        /*check_startup_approved=*/true,
        StartupApprovedCategory::Run,
        /*is_machine_scope=*/false);
    process_run_key(
        HKEY_CURRENT_USER,
        kRunSubKey32,
        KEY_QUERY_VALUE | KEY_WOW64_64KEY,
        /*check_startup_approved=*/true,
        StartupApprovedCategory::Run32,
        /*is_machine_scope=*/false);

    // 6. Common & User Startup Folders (e.g., FxSound.lnk)
    process_startup_folder(FOLDERID_CommonStartup, /*is_machine_scope=*/true);
    process_startup_folder(FOLDERID_Startup, /*is_machine_scope=*/false);

    // 7. User RunOnce + literal WOW6432Node\RunOnce
    process_run_once_key(HKEY_CURRENT_USER, kRunOnceSubKey64);
    process_run_once_key(HKEY_CURRENT_USER, kRunOnceSubKey32);

    // 8. Windows 11 MSIX / Store / Sparse Package windows.startupTask
    if (!is_safe_mode && !IsStopSignaled(stop_event)) {
        HKEY hsys_app_data = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                kSystemAppDataSubKey,
                0,
                KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                &hsys_app_data) == ERROR_SUCCESS) {
            ScopedRegKey sys_app_guard(hsys_app_data);
            const auto family_names = EnumerateSortedSubKeys(hsys_app_data);
            std::filesystem::path win_apps_dir;
            bool win_apps_resolved = false;

            for (const std::wstring& pfn : family_names) {
                if (IsStopSignaled(stop_event)) {
                    break;
                }

                HKEY hpfn = nullptr;
                if (::RegOpenKeyExW(
                        hsys_app_data,
                        pfn.c_str(),
                        0,
                        KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                        &hpfn) != ERROR_SUCCESS) {
                    continue;
                }
                ScopedRegKey pfn_guard(hpfn);

                const auto task_subkeys = EnumerateSortedSubKeys(hpfn);
                bool dirs_queried = false;
                std::vector<std::filesystem::path> pkg_dirs;

                for (const std::wstring& task_id : task_subkeys) {
                    if (IsStopSignaled(stop_event)) {
                        break;
                    }

                    HKEY htask = nullptr;
                    if (::RegOpenKeyExW(
                            hpfn,
                            task_id.c_str(),
                            0,
                            KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                            &htask) != ERROR_SUCCESS) {
                        continue;
                    }

                    DWORD val_type = 0;
                    DWORD state_val = 0;
                    DWORD cb_state = sizeof(state_val);
                    const LSTATUS st = ::RegQueryValueExW(
                        htask,
                        L"State",
                        nullptr,
                        &val_type,
                        reinterpret_cast<LPBYTE>(&state_val),
                        &cb_state);
                    ::RegCloseKey(htask);

                    if (st != ERROR_SUCCESS || val_type != REG_DWORD ||
                        cb_state != sizeof(DWORD)) {
                        continue;
                    }
                    // 2 = Enabled, 4 = EnabledByPolicy
                    if (state_val != 2u && state_val != 4u) {
                        continue;
                    }

                    const std::wstring entry_key = pfn + L"!" + task_id;
                    if (!IsStartupEntryApproved(
                            StartupApprovedCategory::StartupApps,
                            entry_key,
                            /*is_machine_scope=*/false)) {
                        continue;
                    }

                    if (!dirs_queried) {
                        dirs_queried = true;
                        pkg_dirs = QueryPackageInstallDirectories(pfn);
                    }
                    if (pkg_dirs.empty()) {
                        continue;
                    }

                    std::optional<AppxStartupTaskSpec> task_spec;
                    for (const auto& pkg_dir : pkg_dirs) {
                        task_spec = ParseAppxStartupTaskFromManifestFile(
                            pkg_dir / L"AppxManifest.xml", pfn, task_id);
                        if (task_spec.has_value() && !task_spec->aumid.empty()) {
                            break;
                        }
                    }
                    if (!task_spec.has_value() || task_spec->aumid.empty()) {
                        continue;
                    }

                    StartupWorkItem uwp_item{};
                    uwp_item.arguments = task_spec->parameters;
                    uwp_item.working_dir = GetUserProfileDir();

                    if (task_spec->has_custom_executable) {
                        if (!win_apps_resolved) {
                            win_apps_resolved = true;
                            win_apps_dir = GetDefaultWindowsAppsDir();
                        }

                        bool used_alias_launch = false;
                        if (!task_spec->matched_execution_alias.empty() &&
                            !win_apps_dir.empty()) {
                            const std::wstring alias_str =
                                (win_apps_dir / task_spec->matched_execution_alias).wstring();
                            if (IsExistingNonDirectoryFile(alias_str)) {
                                uwp_item.mechanism = StartupLaunchMechanism::Win32Command;
                                uwp_item.target = alias_str;
                                used_alias_launch = true;
                            }
                        }
                        if (!used_alias_launch) {
                            // Skip custom background helper Executable without ExecutionAlias stub
                            // to avoid falsely opening the package's main GUI AUMID window.
                            continue;
                        }
                    } else if (_wcsicmp(pfn.c_str(), L"Microsoft.YourPhone_8wekyb3d8bbwe") == 0 &&
                               _wcsicmp(task_id.c_str(), L"YourPhone.Start") == 0) {
                        // Phone Link's StartupTask has no custom exe; activating its main AUMID pops
                        // the GUI window on boot. Use its official silent background startup URI instead.
                        uwp_item.mechanism = StartupLaunchMechanism::Win32Command;
                        uwp_item.target = L"ms-phone:startup";
                        uwp_item.arguments.clear();
                    } else {
                        uwp_item.mechanism = StartupLaunchMechanism::UwpAumidActivation;
                        uwp_item.target = task_spec->aumid;
                    }

                    launch_regular_item(uwp_item);
                }
            }
        }
    }
}

} // namespace liteshell::os
