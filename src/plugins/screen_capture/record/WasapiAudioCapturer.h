#pragma once

#include "os/pch.h"
#include "plugins/screen_capture/record/MediaOutputMuxer.h"
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace liteshell::plugins::screen_capture {

struct AudioMicCandidate {
    std::wstring device_id; // Empty = System Default Microphone
    std::wstring display_name;
    bool is_default{false};
};

struct AudioAppCandidate {
    uint32_t pid{0};
    std::wstring display_name;
    std::wstring window_title;
    bool is_active_now{false};
};

enum class DesktopAudioScope : uint8_t {
    SystemAll = 0,
    SelectedApps = 1,
};

struct AudioCaptureConfig {
    bool enable_microphone{false};
    std::wstring microphone_device_id;

    bool enable_desktop_audio{true};
    DesktopAudioScope desktop_scope{DesktopAudioScope::SystemAll};
    std::vector<AudioAppCandidate> selected_apps;

    [[nodiscard]] bool HasAnySource() const noexcept {
        if (enable_microphone) {
            return true;
        }
        if (!enable_desktop_audio) {
            return false;
        }
        return desktop_scope == DesktopAudioScope::SystemAll || !selected_apps.empty();
    }
};

class WasapiAudioCapturer {
public:
    using AudioChunkCallback = std::function<void(
        std::span<const float> mixed_stereo,
        std::span<const UnmixedAudioTrackView> unmixed_tracks,
        int64_t timestamp_hns,
        int64_t duration_hns)>;

    WasapiAudioCapturer();
    ~WasapiAudioCapturer() noexcept;

    WasapiAudioCapturer(const WasapiAudioCapturer&) = delete;
    WasapiAudioCapturer& operator=(const WasapiAudioCapturer&) = delete;

    // Enumerates active capture endpoints (with entry 0 representing System Default Microphone).
    [[nodiscard]] static std::vector<AudioMicCandidate> EnumerateMicrophones();

    // Enumerates active/inactive audio sessions on default render endpoint, skipping PID 0 and self.
    [[nodiscard]] static std::vector<AudioAppCandidate> EnumerateAudioApplications();

    // Initializes requested WASAPI endpoints & per-app process loopback clients on an MTA worker.
    // Even if initial config has 0 enabled sources, starts the QPC silence-generator loop so
    // sources can be dynamically toggled/added mid-recording without interrupting the stream.
    [[nodiscard]] bool Prepare(const AudioCaptureConfig& config);

    // Non-blocking live update of microphone / system / per-app audio selection mid-recording.
    void UpdateConfig(const AudioCaptureConfig& config);

    [[nodiscard]] size_t GetPreparedSourceCount() const noexcept;
    [[nodiscard]] size_t GetActiveClientCount() const noexcept;

    // Starts all prepared IAudioClients and runs the 10ms QPC-locked mixer + silence-padding loop.
    [[nodiscard]] bool Start(
        std::shared_ptr<CaptureClock> clock,
        AudioChunkCallback on_chunk);

    void SetPaused(bool paused) noexcept;

    void Stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace liteshell::plugins::screen_capture
