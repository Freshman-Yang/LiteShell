#pragma once

#include "os/pch.h"

namespace liteshell::os {

// ============================================================================
// 3.4.3 (3) & 3.4.4 CoreAudio Endpoint Volume, Mute & IPolicyConfig Service
// ============================================================================

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring friendly_name;
    bool is_default = false;
};

struct AudioAppSessionInfo {
    std::wstring session_id;      // Stable merged app session key (or system sounds key)
    uint32_t process_id = 0;
    std::wstring display_name;    // Clean human-readable app name (or "系统声音" / "System sounds")
    std::wstring exe_path;        // Full executable path (for icon extraction in UI layer)
    int32_t volume_percent = 100; // 0..100
    bool is_muted = false;
    bool is_system_sounds = false;
    bool is_active = false;       // AudioSessionStateActive
    std::wstring assigned_output_device_id; // IMMDevice ID, empty = Default
    std::wstring assigned_input_device_id;  // IMMDevice ID, empty = Default
};

struct AudioPeakMeterSnapshot {
    float output_peak = 0.0f;
    float capture_peak = 0.0f;
    std::unordered_map<std::wstring, float> session_peaks;
};

struct AudioEndpointSnapshot {
    bool has_available_endpoint = false;
    int32_t volume_percent = 0; // 0..100
    bool is_muted = true;
    bool trigger_osd = false;   // True if change should wake the bottom Mini Volume OSD

    std::wstring active_device_id;
    std::wstring active_device_name;
    std::vector<AudioDeviceInfo> output_devices;

    bool has_capture_endpoint = false;
    bool is_mic_muted = false;
    int32_t mic_volume_percent = 100;
    std::wstring active_capture_device_id;
    std::wstring active_capture_device_name;
    std::vector<AudioDeviceInfo> input_devices;
};

class AudioEndpointService {
public:
    using StateChangedCallback = std::function<void(const AudioEndpointSnapshot& snapshot)>;
    using DevicesChangedCallback = std::function<void(const std::vector<AudioDeviceInfo>& devices)>;
    using AppSessionsChangedCallback = std::function<void(const std::vector<AudioAppSessionInfo>& sessions)>;
    using PeakMetersChangedCallback = std::function<void(const AudioPeakMeterSnapshot& peaks)>;

    AudioEndpointService();
    ~AudioEndpointService() noexcept;

    AudioEndpointService(const AudioEndpointService&) = delete;
    AudioEndpointService& operator=(const AudioEndpointService&) = delete;
    AudioEndpointService(AudioEndpointService&&) = delete;
    AudioEndpointService& operator=(AudioEndpointService&&) = delete;

    // Initializes CoreAudio IMMDeviceEnumerator, IMMNotificationClient, and IAudioEndpointVolumeCallback.
    bool Start(StateChangedCallback on_state_changed = nullptr);
    void Stop() noexcept;
    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetStateChangedCallback(StateChangedCallback callback);
    void SetDevicesChangedCallback(DevicesChangedCallback callback);
    void SetAppSessionsChangedCallback(AppSessionsChangedCallback callback);
    void SetPeakMetersChangedCallback(PeakMetersChangedCallback callback);
    void SetPeakMeteringActive(bool active);

    [[nodiscard]] AudioEndpointSnapshot GetSnapshot() const;
    [[nodiscard]] std::vector<AudioDeviceInfo> EnumerateOutputDevices() const;
    [[nodiscard]] std::vector<AudioDeviceInfo> EnumerateCaptureDevices() const;

    [[nodiscard]] int32_t GetVolumePercent() const noexcept;
    [[nodiscard]] bool IsMuted() const noexcept;
    [[nodiscard]] bool HasAvailableEndpoint() const noexcept;

    // Active volume/mute setters. Pass suppressOsd = true (default for UI sliders/wheel)
    // to prevent IAudioEndpointVolumeCallback::OnNotify from re-triggering the bottom Mini OSD.
    bool SetVolumePercent(int32_t volume_percent, bool suppressOsd = true);
    bool StepVolume(int32_t delta_percent, bool suppressOsd = false);
    bool SetMuted(bool muted, bool suppressOsd = true);
    bool ToggleMute(bool suppressOsd = false);

    // Synchronously switches the default audio output endpoint across all 3 roles:
    // eConsole, eMultimedia, and eCommunications via IPolicyConfig::SetDefaultEndpoint.
    bool SetDefaultAudioDevice(std::wstring_view device_id);

    // Per-app volume mixer (IAudioSessionManager2 / IAudioSessionEnumerator / ISimpleAudioVolume).
    // On-demand enumeration with zero background polling overhead.
    [[nodiscard]] std::vector<AudioAppSessionInfo> EnumerateAppSessions() const;
    void RefreshAppSessionsAsync();
    void SetAppSessionVolumePercent(std::wstring_view session_id, int32_t volume_percent);
    void SetAppSessionMuted(std::wstring_view session_id, bool muted);
    void ToggleAppSessionMute(std::wstring_view session_id);
    void SetAppOutputDevice(std::wstring_view session_key, std::wstring_view mm_device_id);
    void SetAppInputDevice(std::wstring_view session_key, std::wstring_view mm_device_id);
    void ResetAllAppAudioPreferences();

    // Global default microphone (eCapture) volume, mute & device switching control.
    [[nodiscard]] bool HasCaptureEndpoint() const noexcept;
    [[nodiscard]] bool IsMicMuted() const noexcept;
    [[nodiscard]] int32_t GetMicVolumePercent() const noexcept;
    bool SetMicMuted(bool muted);
    bool ToggleMicMute();
    void SetMicVolumePercent(int32_t volume_percent);
    void SetDefaultCaptureDevice(std::wstring_view device_id);

    // Forces re-probing of the default audio endpoint and device list.
    void RefreshState(bool trigger_osd = false);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::AudioAppSessionInfo;
using os::AudioDeviceInfo;
using os::AudioEndpointService;
using os::AudioEndpointSnapshot;
using os::AudioPeakMeterSnapshot;
} // namespace liteshell
