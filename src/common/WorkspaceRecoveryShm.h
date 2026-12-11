#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace liteshell::workspace_recovery {

inline constexpr uint32_t kShmMagic = 0x5257534Cu; // 'LSWR'
inline constexpr uint32_t kShmVersion = 2u;
inline constexpr uint32_t kMaxHiddenHwnds = 1024u;

struct WorkspaceRecoveryEntry {
    uint64_t hwnd;
    uint32_t pid;
    uint32_t reserved;
};

struct WorkspaceRecoverySharedHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t host_pid;
    volatile LONG sequence;    // Even = stable snapshot, odd = write in progress
    uint32_t count;
    volatile LONG writer_lock; // 0 = unlocked, 1 = write in progress (bounded wait)
    WorkspaceRecoveryEntry entries[kMaxHiddenHwnds];
};

inline bool TryAcquireShmWriterLock(WorkspaceRecoverySharedHeader* view, int max_spins = 16) noexcept {
    if (view == nullptr) {
        return false;
    }
    for (int i = 0; i < max_spins; ++i) {
        if (::InterlockedCompareExchange(&view->writer_lock, 1, 0) == 0) {
            return true;
        }
        ::Sleep(1);
    }
    return false;
}

inline void ReleaseShmWriterLock(WorkspaceRecoverySharedHeader* view) noexcept {
    if (view != nullptr) {
        ::InterlockedExchange(&view->writer_lock, 0);
    }
}

inline void BeginSeqlockWrite(WorkspaceRecoverySharedHeader* view) noexcept {
    LONG seq = ::InterlockedCompareExchange(&view->sequence, 0, 0);
    if ((seq & 1) == 0) {
        ::InterlockedIncrement(&view->sequence);
    }
    MemoryBarrier();
}

inline void EndSeqlockWrite(WorkspaceRecoverySharedHeader* view) noexcept {
    MemoryBarrier();
    LONG seq = ::InterlockedCompareExchange(&view->sequence, 0, 0);
    if ((seq & 1) != 0) {
        ::InterlockedIncrement(&view->sequence);
    }
}

[[nodiscard]] inline uint32_t GetCurrentSessionId() noexcept {
    DWORD session_id = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) == FALSE) {
        return 0;
    }
    return static_cast<uint32_t>(session_id);
}

[[nodiscard]] inline std::wstring BuildSessionShmName(uint32_t session_id) {
    return L"Local\\LiteShell_WorkspaceRecovery_" + std::to_wstring(session_id);
}

[[nodiscard]] inline bool BuildSameUserMediumIlSecurityDescriptor(
    PSECURITY_DESCRIPTOR* out_sd) noexcept {
    if (out_sd == nullptr) {
        return false;
    }
    *out_sd = nullptr;

    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE ||
        token == nullptr) {
        return false;
    }

    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }

    std::vector<BYTE> user_buf(needed);
    auto* token_user = reinterpret_cast<TOKEN_USER*>(user_buf.data());
    if (::GetTokenInformation(token, TokenUser, token_user, needed, &needed) == FALSE) {
        ::CloseHandle(token);
        return false;
    }

    LPWSTR sid_str = nullptr;
    const BOOL sid_ok = ::ConvertSidToStringSidW(token_user->User.Sid, &sid_str);
    ::CloseHandle(token);
    if (sid_ok == FALSE || sid_str == nullptr) {
        return false;
    }

    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
    sddl += sid_str;
    sddl += L")S:(ML;;NW;;;ME)";
    ::LocalFree(sid_str);

    return ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl.c_str(),
               SDDL_REVISION_1,
               out_sd,
               nullptr) != FALSE;
}

inline std::atomic<WorkspaceRecoverySharedHeader*> g_host_recovery_view{nullptr};

struct RestoreShmResult {
    uint32_t restored = 0;
    uint32_t access_denied = 0;
};

// Zero-allocation, small-stack restore directly from an already-mapped recovery view.
// Safe to call from UnhandledExceptionFilter (including STATUS_STACK_OVERFLOW) and
// dead-man shutdown threads.
inline RestoreShmResult RestoreHiddenWindowsFromViewNoAlloc(
    WorkspaceRecoverySharedHeader* view) noexcept {
    RestoreShmResult result{};
    if (view == nullptr || view->magic != kShmMagic || view->version != kShmVersion) {
        return result;
    }

    // Use static scratch buffers guarded by an atomic flag so we never allocate >16 KB
    // on the crashing thread's stack inside HostUnhandledExceptionFilter.
    static volatile LONG s_buf_lock = 0;
    static WorkspaceRecoveryEntry s_entries[kMaxHiddenHwnds]{};
    static WorkspaceRecoveryEntry s_denied[kMaxHiddenHwnds]{};

    bool acquired_static = false;
    for (int i = 0; i < 32; ++i) {
        if (::InterlockedCompareExchange(&s_buf_lock, 1, 0) == 0) {
            acquired_static = true;
            break;
        }
        ::Sleep(1);
    }
    if (!acquired_static) {
        // Another thread in this process is already actively restoring from this view.
        return result;
    }

    uint32_t count = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const LONG seq1 = ::InterlockedCompareExchange(&view->sequence, 0, 0);
        MemoryBarrier();
        const uint32_t raw_count = (std::min)(view->count, kMaxHiddenHwnds);
        count = 0;
        for (uint32_t i = 0; i < raw_count; ++i) {
            const WorkspaceRecoveryEntry entry = view->entries[i];
            if (entry.hwnd != 0) {
                s_entries[count++] = entry;
            }
        }
        MemoryBarrier();
        const LONG seq2 = ::InterlockedCompareExchange(&view->sequence, 0, 0);
        if ((seq1 & 1) == 0 && seq1 == seq2) {
            break;
        }
        ::Sleep(2);
    }

    uint32_t denied_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const WorkspaceRecoveryEntry& entry = s_entries[i];
        HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(entry.hwnd));
        if (hwnd == nullptr || !::IsWindow(hwnd) || ::IsWindowVisible(hwnd)) {
            continue;
        }
        // Defend against HWND reuse by verifying owning PID still matches the recorded PID.
        if (entry.pid != 0) {
            DWORD actual_pid = 0;
            (void)::GetWindowThreadProcessId(hwnd, &actual_pid);
            if (actual_pid != entry.pid) {
                continue;
            }
        }
        ::SetLastError(ERROR_SUCCESS);
        if (::SetWindowPos(
                hwnd,
                nullptr,
                0,
                0,
                0,
                0,
                SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE |
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != FALSE) {
            ++result.restored;
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_ACCESS_DENIED && ::IsWindow(hwnd) && !::IsWindowVisible(hwnd)) {
                ++result.access_denied;
                if (denied_count < kMaxHiddenHwnds) {
                    s_denied[denied_count++] = entry;
                }
            }
        }
    }

    const bool got_lock = TryAcquireShmWriterLock(view, 16);
    BeginSeqlockWrite(view);

    const uint32_t prev_count = (std::min)(view->count, kMaxHiddenHwnds);
    for (uint32_t i = 0; i < denied_count; ++i) {
        view->entries[i] = s_denied[i];
    }
    for (uint32_t i = denied_count; i < prev_count; ++i) {
        view->entries[i] = WorkspaceRecoveryEntry{};
    }
    MemoryBarrier();
    view->count = denied_count;

    EndSeqlockWrite(view);
    if (got_lock) {
        ReleaseShmWriterLock(view);
    } else {
        // If previous writer died holding the lock, clear it after finishing recovery write.
        ReleaseShmWriterLock(view);
    }

    ::InterlockedExchange(&s_buf_lock, 0);
    return result;
}

inline RestoreShmResult RestoreHostHiddenWindowsNoAlloc() noexcept {
    WorkspaceRecoverySharedHeader* view = g_host_recovery_view.load(std::memory_order_acquire);
    if (view != nullptr) {
        return RestoreHiddenWindowsFromViewNoAlloc(view);
    }
    return {};
}

// Watchdog-side RAII pin that creates and holds an open section handle for the entire
// supervision lifetime so the named pagefile-backed SHM section survives Host crash/exit
// and remains readable by both Watchdog and any --restore-workspaces-only helper.
class WatchdogWorkspaceRecoveryPin {
public:
    WatchdogWorkspaceRecoveryPin() = default;
    ~WatchdogWorkspaceRecoveryPin() noexcept { Close(); }

    WatchdogWorkspaceRecoveryPin(const WatchdogWorkspaceRecoveryPin&) = delete;
    WatchdogWorkspaceRecoveryPin& operator=(const WatchdogWorkspaceRecoveryPin&) = delete;

    bool EnsurePinned() noexcept {
        if (mapping_ != nullptr) {
            return true;
        }
        const std::wstring name = BuildSessionShmName(GetCurrentSessionId());
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa{};
        SECURITY_ATTRIBUTES* sa_ptr = nullptr;
        if (BuildSameUserMediumIlSecurityDescriptor(&sd) && sd != nullptr) {
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle = FALSE;
            sa_ptr = &sa;
        }
        HANDLE h = ::CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            sa_ptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(WorkspaceRecoverySharedHeader)),
            name.c_str());
        if (sd != nullptr) {
            ::LocalFree(sd);
        }
        if (h == nullptr) {
            h = ::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
        }
        mapping_ = h;
        return mapping_ != nullptr;
    }

    void Close() noexcept {
        if (mapping_ != nullptr) {
            ::CloseHandle(mapping_);
            mapping_ = nullptr;
        }
    }

private:
    HANDLE mapping_ = nullptr;
};

class HostWorkspaceRecoveryWriter {
public:
    HostWorkspaceRecoveryWriter() = default;
    ~HostWorkspaceRecoveryWriter() noexcept {
        Shutdown(true);
    }

    HostWorkspaceRecoveryWriter(const HostWorkspaceRecoveryWriter&) = delete;
    HostWorkspaceRecoveryWriter& operator=(const HostWorkspaceRecoveryWriter&) = delete;

    bool Initialize() noexcept {
        if (view_ != nullptr && mapping_ != nullptr) {
            return true;
        }

        const std::wstring name = BuildSessionShmName(GetCurrentSessionId());
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa{};
        SECURITY_ATTRIBUTES* sa_ptr = nullptr;
        if (BuildSameUserMediumIlSecurityDescriptor(&sd) && sd != nullptr) {
            sa.nLength = sizeof(sa);
            sa.lpSecurityDescriptor = sd;
            sa.bInheritHandle = FALSE;
            sa_ptr = &sa;
        }

        HANDLE h = ::CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            sa_ptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(WorkspaceRecoverySharedHeader)),
            name.c_str());

        if (sd != nullptr) {
            ::LocalFree(sd);
        }

        if (h == nullptr) {
            // Fallback to opening an existing mapping if already created by Watchdog/previous Host
            h = ::OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name.c_str());
            if (h == nullptr) {
                return false;
            }
        }

        void* ptr = ::MapViewOfFile(
            h,
            FILE_MAP_READ | FILE_MAP_WRITE,
            0,
            0,
            sizeof(WorkspaceRecoverySharedHeader));
        if (ptr == nullptr) {
            ::CloseHandle(h);
            return false;
        }

        mapping_ = h;
        view_ = static_cast<WorkspaceRecoverySharedHeader*>(ptr);

        // Initialize header fields if newly created or version-mismatched.
        // Zero count/sequence/lock BEFORE publishing magic & version.
        if (view_->magic != kShmMagic || view_->version != kShmVersion) {
            view_->count = 0;
            view_->sequence = 0;
            view_->writer_lock = 0;
            view_->host_pid = ::GetCurrentProcessId();
            MemoryBarrier();
            view_->version = kShmVersion;
            view_->magic = kShmMagic;
            MemoryBarrier();
        } else {
            view_->host_pid = ::GetCurrentProcessId();
        }
        g_host_recovery_view.store(view_, std::memory_order_release);
        return true;
    }

    void WriteHiddenHwnds(const std::vector<HWND>& hwnds) noexcept {
        if (view_ == nullptr && !Initialize()) {
            return;
        }
        if (view_ == nullptr) {
            return;
        }

        const bool got_lock = TryAcquireShmWriterLock(view_, 16);
        BeginSeqlockWrite(view_);

        view_->magic = kShmMagic;
        view_->version = kShmVersion;
        view_->host_pid = ::GetCurrentProcessId();

        const uint32_t prev_count = (std::min)(view_->count, kMaxHiddenHwnds);
        const uint32_t write_count = static_cast<uint32_t>(
            (std::min)(hwnds.size(), static_cast<size_t>(kMaxHiddenHwnds)));
        for (uint32_t i = 0; i < write_count; ++i) {
            DWORD pid = 0;
            if (hwnds[i] != nullptr) {
                (void)::GetWindowThreadProcessId(hwnds[i], &pid);
            }
            view_->entries[i] = WorkspaceRecoveryEntry{
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnds[i])),
                static_cast<uint32_t>(pid),
                0u};
        }
        for (uint32_t i = write_count; i < prev_count; ++i) {
            view_->entries[i] = WorkspaceRecoveryEntry{};
        }
        MemoryBarrier();
        view_->count = write_count;

        EndSeqlockWrite(view_);
        if (got_lock) {
            ReleaseShmWriterLock(view_);
        }
    }

    void Clear() noexcept {
        if (view_ == nullptr) {
            return;
        }
        static const std::vector<HWND> kEmpty;
        WriteHiddenHwnds(kEmpty);
    }

    void Shutdown(bool clear_entries) noexcept {
        if (clear_entries) {
            Clear();
        }
        // Keep the small 16 KB view mapped until process exit so a concurrent crash
        // handler or dead-man thread reading g_host_recovery_view can never UAF on
        // UnmapViewOfFile. Clearing entries above guarantees subsequent restores are no-ops.
        WorkspaceRecoverySharedHeader* expected = view_;
        if (expected != nullptr) {
            (void)g_host_recovery_view.compare_exchange_strong(
                expected, nullptr, std::memory_order_acq_rel);
        }
    }

private:
    HANDLE mapping_ = nullptr;
    WorkspaceRecoverySharedHeader* view_ = nullptr;
};

// Restores hidden windows recorded in the session recovery shared memory.
// Any HWND that fails SetWindowPos due to UIPI (e.g. High-IL window from Medium-IL Watchdog)
// is kept in SHM so a UIAccess=1 Host startup or --restore-workspaces-only helper can unhide it.
inline RestoreShmResult RestoreHiddenWindowsFromShmEx(
    uint32_t session_id = GetCurrentSessionId()) noexcept {
    RestoreShmResult result{};
    const std::wstring name = BuildSessionShmName(session_id);
    HANDLE mapping = ::OpenFileMappingW(
        FILE_MAP_READ | FILE_MAP_WRITE,
        FALSE,
        name.c_str());
    if (mapping == nullptr) {
        return result;
    }

    auto* view = static_cast<WorkspaceRecoverySharedHeader*>(
        ::MapViewOfFile(
            mapping,
            FILE_MAP_READ | FILE_MAP_WRITE,
            0,
            0,
            sizeof(WorkspaceRecoverySharedHeader)));
    if (view == nullptr) {
        ::CloseHandle(mapping);
        return result;
    }

    result = RestoreHiddenWindowsFromViewNoAlloc(view);

    ::UnmapViewOfFile(view);
    ::CloseHandle(mapping);
    return result;
}

inline uint32_t WatchdogRestoreHiddenWindowsFromShm(
    uint32_t session_id = GetCurrentSessionId()) noexcept {
    return RestoreHiddenWindowsFromShmEx(session_id).restored;
}

} // namespace liteshell::workspace_recovery
