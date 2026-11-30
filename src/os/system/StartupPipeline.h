#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// Windows 11 Session Startup Execution Pipeline (L1 OS Service)
// ============================================================================

enum class SessionStartupLockStatus : uint8_t {
    Acquired = 0,
    AlreadyRunByLiteShell,
    AlreadyRunByExplorer,
    Error,
};

enum class StartupApprovedCategory : uint8_t {
    Run = 0,
    Run32,
    StartupFolder,
    StartupApps,
};

enum class StartupLaunchMechanism : uint8_t {
    Win32Command = 0,
    UwpAumidActivation,
};

struct ParsedCommandLine {
    std::wstring executable;
    std::wstring arguments;
    std::wstring working_dir;

    bool operator==(const ParsedCommandLine&) const noexcept = default;
};

struct AppxStartupTaskSpec {
    std::wstring application_id;
    std::wstring application_executable;
    std::wstring task_id;
    std::wstring task_executable;
    std::wstring parameters;
    std::wstring matched_execution_alias;
    std::wstring aumid;
    bool has_custom_executable{false};

    bool operator==(const AppxStartupTaskSpec&) const noexcept = default;
};

struct StartupWorkItem {
    StartupLaunchMechanism mechanism{StartupLaunchMechanism::Win32Command};
    std::wstring target;
    std::wstring arguments;
    std::wstring working_dir;
};

struct StartupExecutionOutcome {
    bool launched{false};
    uint32_t process_id{0};
    int32_t error_code{0};
    bool aborted_by_stop{false};
};

struct StartupPipelineOptions {
    bool enabled{true};
    HWND completion_notify_hwnd{nullptr};
    UINT completion_notify_msg{0};
};

class StartupPipeline {
public:
    static inline constexpr uint32_t kRunOnceDeferredWaitTimeoutMs = 30000u;
    static inline constexpr uint32_t kInterLaunchStaggerMs = 50u;

    StartupPipeline();
    ~StartupPipeline() noexcept;

    StartupPipeline(const StartupPipeline&) = delete;
    StartupPipeline& operator=(const StartupPipeline&) = delete;

    // Starts the Windows 11 startup execution pipeline on a transient STA worker thread.
    // Posts `completion_notify_msg` to `completion_notify_hwnd` when finished so the host
    // can immediately join the thread and release all transient handles (0 steady-state footprint).
    bool StartAsync(StartupPipelineOptions options);

    // Signals cancellation (if still running) and joins/releases the worker thread and event handle.
    void Stop() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    // Logon Session Idempotency Guard
    [[nodiscard]] static std::wstring FormatAuthenticationLuid(LUID luid);
    [[nodiscard]] static bool QueryCurrentAuthenticationLuid(std::wstring& out_auth_luid) noexcept;
    [[nodiscard]] static uint32_t QueryCurrentSessionId() noexcept;
    [[nodiscard]] static SessionStartupLockStatus TryAcquireSessionStartupLock() noexcept;

    // Explorer / Settings StartupApproved State Evaluation
    [[nodiscard]] static constexpr bool IsStartupApprovedBinaryDataEnabled(
        std::span<const uint8_t> data) noexcept {
        if (data.empty()) {
            return true;
        }
        return (data[0] & 0x01u) == 0u;
    }

    [[nodiscard]] static bool IsStartupEntryApproved(
        StartupApprovedCategory category,
        std::wstring_view entry_name,
        bool is_machine_scope) noexcept;

    // Defensive Command-Line & Shortcut Working Directory Parsers
    [[nodiscard]] static ParsedCommandLine ParseRegistryCommandLine(std::wstring_view raw_command);
    [[nodiscard]] static std::wstring ResolveExecutableWorkingDirectory(std::wstring_view executable);
    [[nodiscard]] static std::wstring ResolveShortcutWorkingDirectory(const std::filesystem::path& lnk_path);

private:
    static void RunPipeline(HANDLE stop_event);

    [[nodiscard]] static StartupExecutionOutcome ExecuteItem(
        const StartupWorkItem& item,
        HANDLE stop_event,
        bool wait_for_exit,
        uint32_t wait_timeout_ms) noexcept;

    mutable std::mutex lifecycle_mutex_;
    std::condition_variable lifecycle_cv_;
    std::shared_ptr<void> stop_event_;
    std::thread worker_thread_;
    std::thread::id active_worker_id_{};
    uint64_t run_generation_{0};
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::AppxStartupTaskSpec;
using os::ParsedCommandLine;
using os::SessionStartupLockStatus;
using os::StartupApprovedCategory;
using os::StartupExecutionOutcome;
using os::StartupLaunchMechanism;
using os::StartupPipeline;
using os::StartupPipelineOptions;
using os::StartupWorkItem;
} // namespace liteshell
