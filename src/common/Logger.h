#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace liteshell {

enum class LogLevel : uint8_t {
    Off = 0,
    Error = 1,
    Warn = 2,
    Info = 3,
    Debug = 4,
};

[[nodiscard]] LogLevel ParseLogLevel(std::string_view text) noexcept;
[[nodiscard]] std::string NormalizeLogLevelString(std::string_view text);
[[nodiscard]] const char* LogLevelToString(LogLevel level) noexcept;

struct ClearLogsResult {
    uint32_t removed_files = 0;
    uint32_t truncated_files = 0;
    uint64_t freed_bytes = 0;
};

class Logger final {
public:
    static Logger& Instance() noexcept;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // Initializes the per-process file logger under <LocalStateRoot>\logs\<log_file_name>.
    // Safe to call early in wWinMain; lazy-opens the file when initial_level != Off.
    void Initialize(
        std::wstring_view process_name,
        std::wstring_view log_file_name,
        uint64_t max_file_bytes,
        LogLevel initial_level);

    void SetLevel(LogLevel level);
    [[nodiscard]] LogLevel GetLevel() const noexcept {
        return static_cast<LogLevel>(level_.load(std::memory_order_relaxed));
    }

    [[nodiscard]] bool IsEnabled(LogLevel level) const noexcept {
        const uint8_t req = static_cast<uint8_t>(level);
        return req != 0 && req <= level_.load(std::memory_order_relaxed);
    }

    void Log(LogLevel level, std::string_view tag, std::string_view message);
    void LogW(LogLevel level, std::string_view tag, std::wstring_view message);

    void Flush();
    void Shutdown();

    // Crash-safe, zero-allocation best-effort append for UnhandledExceptionFilter.
    // Uses TryAcquireSRWLockExclusive so it can never deadlock on a crashing thread.
    void WriteCrashSummaryBestEffort(std::string_view message) noexcept;

    // Removes rotated logs, crash dumps, and removes/truncates active logs cleanly.
    ClearLogsResult ClearLogsAndDumps();

    // Resolves <LocalStateRoot>\logs (creating it if needed) for UI/diagnostics.
    [[nodiscard]] static std::wstring ResolveLocalStateDirectory();
    [[nodiscard]] static std::wstring ResolveLogsDirectory();
    [[nodiscard]] static std::wstring ResolveDumpsDirectory();
    [[nodiscard]] static std::wstring EnsureLogsDirectory();
    [[nodiscard]] static std::wstring EnsureDumpsDirectory();

    // Lightweight config reader for Watchdog (checks LITESHELL_LOG_LEVEL env then config.toml).
    [[nodiscard]] static LogLevel ReadConfiguredLogLevelFromDisk();

    // Shared Win32 MiniDump retention helper used by both Host and Watchdog.
    static void PruneOldMiniDumps(std::wstring_view dumps_dir, size_t max_retained) noexcept;

    [[nodiscard]] static std::string WideToUtf8(std::wstring_view wide);
    [[nodiscard]] static uint64_t NowTickMs() noexcept;

private:
    Logger() = default;
    ~Logger() = default;

    std::atomic<uint8_t> level_{static_cast<uint8_t>(LogLevel::Info)};
};

// Lightweight lock-free-friendly rate limiter to prevent exception loops from flooding disk.
class LogRateLimiter final {
public:
    LogRateLimiter(uint32_t max_per_window, uint64_t window_ms) noexcept
        : max_per_window_(max_per_window), window_ms_(window_ms) {}

    // Returns true if this event should be logged; out_suppressed receives how many
    // previous events were suppressed since the last window rollover.
    [[nodiscard]] bool Allow(uint32_t& out_suppressed) noexcept;

private:
    uint32_t max_per_window_ = 5;
    uint64_t window_ms_ = 10000;
    std::atomic<uint64_t> window_start_ms_{0};
    std::atomic<uint32_t> count_in_window_{0};
    std::atomic<uint32_t> suppressed_count_{0};
};

namespace log_detail {

inline void LogFormatted(LogLevel level, std::string_view tag, std::string_view msg) {
    Logger::Instance().Log(level, tag, msg);
}

inline void LogFormatted(LogLevel level, std::string_view tag, std::wstring_view msg) {
    Logger::Instance().LogW(level, tag, msg);
}

template <typename Arg1, typename... Args>
inline void LogFormatted(
    LogLevel level,
    std::string_view tag,
    std::format_string<Arg1, Args...> fmt,
    Arg1&& arg1,
    Args&&... args) {
    try {
        Logger::Instance().Log(
            level,
            tag,
            std::format(fmt, std::forward<Arg1>(arg1), std::forward<Args>(args)...));
    } catch (...) {
        // Formatting must never destabilize shell execution.
    }
}

} // namespace log_detail

} // namespace liteshell

#define LS_LOG(level, tag, ...)                                                     \
    do {                                                                            \
        if (::liteshell::Logger::Instance().IsEnabled(level)) {                     \
            ::liteshell::log_detail::LogFormatted((level), (tag), __VA_ARGS__);     \
        }                                                                           \
    } while (false)

#define LS_LOG_ERROR(tag, ...) LS_LOG(::liteshell::LogLevel::Error, tag, __VA_ARGS__)
#define LS_LOG_WARN(tag, ...)  LS_LOG(::liteshell::LogLevel::Warn, tag, __VA_ARGS__)
#define LS_LOG_INFO(tag, ...)  LS_LOG(::liteshell::LogLevel::Info, tag, __VA_ARGS__)
#define LS_LOG_DEBUG(tag, ...) LS_LOG(::liteshell::LogLevel::Debug, tag, __VA_ARGS__)
