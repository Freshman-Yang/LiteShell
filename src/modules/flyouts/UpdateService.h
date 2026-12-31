#pragma once

#include "os/pch.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace liteshell::modules {

enum class UpdateState : uint8_t {
    Idle = 0,
    Checking,
    UpToDate,
    Available,
    Downloading,
    Extracting,
    ReadyToDeploy,
    Error,
};

enum class UpdateErrorKind : uint8_t {
    None = 0,
    NetworkFailed,
    RateLimited,
    NoMatchingAsset,
    DownloadFailed,
    ChecksumMismatch,
    ExtractFailed,
    DeployScriptMissing,
    DeployLaunchFailed,
};

struct UpdateSnapshot {
    UpdateState state{UpdateState::Idle};
    UpdateErrorKind error{UpdateErrorKind::None};
    bool last_check_was_auto{false};
    bool deploy_launched{false};

    std::string current_version;
    std::string latest_version;
    std::string download_url;
    std::string sha256_url;
    std::string sig_url;
    std::string release_notes_zh;
    std::string release_notes_en;
    std::string release_url;
    uint64_t expected_size{0};
    uint64_t downloaded_bytes{0};
    uint64_t total_bytes{0};
    std::filesystem::path update_package_dir;
};

class UpdateService final {
public:
    using StateChangedCallback = std::function<void(const UpdateSnapshot&)>;

    UpdateService();
    ~UpdateService();

    UpdateService(const UpdateService&) = delete;
    UpdateService& operator=(const UpdateService&) = delete;

    void SetStateChangedCallback(StateChangedCallback cb);
    void Shutdown() noexcept;

    [[nodiscard]] static std::string GetCurrentVersionString();
    [[nodiscard]] static std::string_view GetTargetAssetFileName() noexcept;
    [[nodiscard]] static bool IsNewerVersion(std::string_view candidate, std::string_view current) noexcept;

    [[nodiscard]] UpdateSnapshot GetSnapshot() const;

    // Removes stale downloaded/extracted update folders from previous sessions.
    void CleanupStaleUpdatesAsync();

    // Loads cached release notes, records current version, and triggers on_updated(cur_ver)
    // after notify_delay_ms when an upgrade from a previously seen version is detected.
    void InitializeStartupState(
        uint32_t notify_delay_ms,
        bool allow_auto_check,
        std::function<void(const std::string&)> on_updated);

    // Schedules a delayed silent startup check (interruptible via Shutdown()).
    void ScheduleAutoCheck(uint32_t delay_ms, std::function<bool()> should_run_cb);

    // Starts an async GitHub Release check (no-op if already checking/downloading/extracting).
    void CheckForUpdatesAsync(bool is_auto);

    // Starts downloading and extracting the currently available update.
    void StartDownloadAsync();

    // Cancels an in-flight download/extraction and reverts to Available state.
    void CancelDownload() noexcept;

    // Removes the downloaded/extracted update package for the current ReadyToDeploy version
    // and reverts state to Available (or Idle if download metadata is absent).
    void DeleteDownloadedUpdateAsync();

    // Launches the protected installed LiteShell.Setup.exe --hot-update against the verified
    // update archive directory and monitors exit code for UAC cancellation / failure recovery.
    [[nodiscard]] bool LaunchHotDeploy();

private:
    struct SharedState;
    std::shared_ptr<SharedState> state_;
};

} // namespace liteshell::modules
