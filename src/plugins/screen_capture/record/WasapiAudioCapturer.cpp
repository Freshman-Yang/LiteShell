#include "os/pch.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"

#include "common/I18n.h"
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>
#include <wrl/implements.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kSampleRate = 48000;
constexpr uint16_t kChannels = 2;
constexpr uint16_t kBitsPerSample = 32;
constexpr uint16_t kBlockAlign = kChannels * (kBitsPerSample / 8u);
constexpr REFERENCE_TIME kClientBufferDurationHns = 1'000'000; // 100 ms WASAPI ringbuffer
constexpr size_t kMaxStepFrames = kSampleRate;                 // 1.0 s max per mixer step
constexpr size_t kMaxFifoDriftFrames = (kSampleRate * 15) / 100; // 150 ms max clock-skew FIFO cap

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: {00000003-0000-0010-8000-00aa00389b71}
constexpr GUID kSubFormatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

[[nodiscard]] int CompareIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    const size_t min_len = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < min_len; ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca - L'A' + L'a');
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb - L'A' + L'a');
        }
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
    }
    if (a.size() == b.size()) {
        return 0;
    }
    return a.size() < b.size() ? -1 : 1;
}

[[nodiscard]] std::unordered_map<DWORD, std::wstring> SnapshotVisibleWindowTitlesByPid() {
    std::unordered_map<DWORD, std::wstring> map;
    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            if (::IsWindowVisible(hwnd) == FALSE) {
                return TRUE;
            }
            const int len = ::GetWindowTextLengthW(hwnd);
            if (len <= 0) {
                return TRUE;
            }
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0) {
                return TRUE;
            }
            auto* out_map = reinterpret_cast<std::unordered_map<DWORD, std::wstring>*>(lparam);
            if (out_map->contains(pid)) {
                return TRUE;
            }
            std::wstring title(static_cast<size_t>(len) + 1u, L'\0');
            const int copied = ::GetWindowTextW(hwnd, title.data(), len + 1);
            if (copied > 0) {
                title.resize(static_cast<size_t>(copied));
                out_map->emplace(pid, std::move(title));
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&map));
    return map;
}

[[nodiscard]] std::wstring QueryProcessStemName(DWORD pid) {
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }
    std::array<wchar_t, 1024> buf{};
    DWORD size = static_cast<DWORD>(buf.size());
    std::wstring stem;
    if (::QueryFullProcessImageNameW(proc, 0, buf.data(), &size) != FALSE && size > 0) {
        stem = std::filesystem::path(std::wstring_view(buf.data(), size)).stem().wstring();
    }
    ::CloseHandle(proc);
    return stem;
}

class ProcessLoopbackActivationHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
          IActivateAudioInterfaceCompletionHandler,
          Microsoft::WRL::FtmBase> {
public:
    ProcessLoopbackActivationHandler() noexcept {
        done_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~ProcessLoopbackActivationHandler() override {
        if (done_event_ != nullptr) {
            ::CloseHandle(done_event_);
        }
    }

    STDMETHODIMP ActivateCompleted(
        IActivateAudioInterfaceAsyncOperation* activate_operation) noexcept override {
        if (activate_operation != nullptr) {
            HRESULT hr_activate = E_FAIL;
            ComPtr<IUnknown> unk_audio;
            const HRESULT hr = activate_operation->GetActivateResult(&hr_activate, &unk_audio);
            if (SUCCEEDED(hr) && SUCCEEDED(hr_activate) && unk_audio != nullptr) {
                result_hr_ = unk_audio.As(&audio_client_);
            } else {
                result_hr_ = FAILED(hr_activate) ? hr_activate : hr;
            }
        }
        if (done_event_ != nullptr) {
            ::SetEvent(done_event_);
        }
        return S_OK;
    }

    [[nodiscard]] bool Wait(DWORD timeout_ms) const noexcept {
        if (done_event_ == nullptr) {
            return false;
        }
        return ::WaitForSingleObject(done_event_, timeout_ms) == WAIT_OBJECT_0;
    }

    [[nodiscard]] HRESULT TakeClient(ComPtr<IAudioClient>& out_client) noexcept {
        out_client = std::move(audio_client_);
        return result_hr_;
    }

private:
    HANDLE done_event_{nullptr};
    HRESULT result_hr_{E_FAIL};
    ComPtr<IAudioClient> audio_client_;
};

[[nodiscard]] bool InitializeClient48kFloatStereo(
    IAudioClient* client,
    DWORD base_stream_flags,
    ComPtr<IAudioCaptureClient>& out_capture_client) noexcept {
    if (client == nullptr) {
        return false;
    }

    const DWORD stream_flags =
        base_stream_flags |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = kChannels;
    wfx.nSamplesPerSec = kSampleRate;
    wfx.wBitsPerSample = kBitsPerSample;
    wfx.nBlockAlign = kBlockAlign;
    wfx.nAvgBytesPerSec = kSampleRate * kBlockAlign;
    wfx.cbSize = 0;

    HRESULT hr = client->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        stream_flags,
        kClientBufferDurationHns,
        0,
        &wfx,
        nullptr);

    if (FAILED(hr)) {
        WAVEFORMATEXTENSIBLE wfxe{};
        wfxe.Format = wfx;
        wfxe.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wfxe.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wfxe.Samples.wValidBitsPerSample = kBitsPerSample;
        wfxe.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        wfxe.SubFormat = kSubFormatIeeeFloat;

        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            stream_flags,
            kClientBufferDurationHns,
            0,
            &wfxe.Format,
            nullptr);
    }

    if (FAILED(hr)) {
        return false;
    }

    return SUCCEEDED(client->GetService(IID_PPV_ARGS(&out_capture_client))) &&
           out_capture_client != nullptr;
}

// PKEY_Device_FriendlyName: {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

[[nodiscard]] std::wstring QueryEndpointFriendlyName(IMMDevice* device) {
    if (device == nullptr) {
        return {};
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || store == nullptr) {
        return {};
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    std::wstring name;
    if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr && pv.pwszVal[0] != L'\0') {
            name.assign(pv.pwszVal);
        }
    }
    (void)::PropVariantClear(&pv);
    return name;
}

[[nodiscard]] bool ActivateEndpointCaptureClient(
    IMMDeviceEnumerator* enumerator,
    EDataFlow data_flow,
    const std::wstring& specific_device_id,
    DWORD extra_flags,
    ComPtr<IAudioClient>& out_client,
    ComPtr<IAudioCaptureClient>& out_capture) noexcept {
    if (enumerator == nullptr) {
        return false;
    }

    auto try_activate_device = [&](IMMDevice* dev) noexcept -> bool {
        if (dev == nullptr) {
            return false;
        }
        ComPtr<IAudioClient> client;
        ComPtr<IAudioCaptureClient> capture;
        if (FAILED(dev->Activate(
                __uuidof(IAudioClient),
                CLSCTX_INPROC_SERVER,
                nullptr,
                reinterpret_cast<void**>(client.GetAddressOf()))) ||
            client == nullptr) {
            return false;
        }
        if (!InitializeClient48kFloatStereo(client.Get(), extra_flags, capture)) {
            return false;
        }
        out_client = std::move(client);
        out_capture = std::move(capture);
        return true;
    };

    if (!specific_device_id.empty()) {
        ComPtr<IMMDevice> specific_dev;
        if (SUCCEEDED(enumerator->GetDevice(specific_device_id.c_str(), &specific_dev)) &&
            try_activate_device(specific_dev.Get())) {
            return true;
        }
    }

    ComPtr<IMMDevice> default_dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(data_flow, eConsole, &default_dev))) {
        return false;
    }
    return try_activate_device(default_dev.Get());
}

[[nodiscard]] bool ActivateProcessLoopbackClient(
    uint32_t target_pid,
    ComPtr<IAudioClient>& out_client,
    ComPtr<IAudioCaptureClient>& out_capture) noexcept {
    if (target_pid == 0) {
        return false;
    }

    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = target_pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT prop{};
    prop.vt = VT_BLOB;
    prop.blob.cbSize = sizeof(params);
    prop.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    auto handler = Microsoft::WRL::Make<ProcessLoopbackActivationHandler>();
    if (handler == nullptr) {
        return false;
    }

    ComPtr<IActivateAudioInterfaceAsyncOperation> async_op;
    const HRESULT hr = ::ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        __uuidof(IAudioClient),
        &prop,
        handler.Get(),
        &async_op);
    if (FAILED(hr) || !handler->Wait(3000)) {
        return false;
    }

    if (FAILED(handler->TakeClient(out_client)) || out_client == nullptr) {
        return false;
    }

    if (!InitializeClient48kFloatStereo(
            out_client.Get(),
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            out_capture)) {
        out_client.Reset();
        out_capture.Reset();
        return false;
    }
    return true;
}

enum class AudioSlotKind : uint8_t {
    Microphone = 0,
    SystemLoopback = 1,
    AppLoopback = 2,
};

struct AudioSourceSlot {
    AudioSlotKind kind{AudioSlotKind::Microphone};
    uint32_t app_pid{0};
    std::wstring mic_device_id;
    std::wstring track_label;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> capture;
    std::vector<float> fifo_stereo;
    std::vector<float> step_stereo;
    bool desired_active{false};
    bool running{false};
};

} // namespace

std::vector<AudioMicCandidate> WasapiAudioCapturer::EnumerateMicrophones() {
    std::vector<AudioMicCandidate> results;

    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit_com = SUCCEEDED(com_hr);

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&enumerator))) &&
        enumerator != nullptr) {
        std::wstring default_name;
        ComPtr<IMMDevice> default_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &default_dev)) &&
            default_dev != nullptr) {
            default_name = QueryEndpointFriendlyName(default_dev.Get());
        }

        AudioMicCandidate default_entry{};
        default_entry.device_id.clear();
        default_entry.display_name = default_name.empty()
            ? std::wstring(TrZhEn(L"系统默认麦克风", L"System default microphone"))
            : (std::wstring(TrZhEn(L"系统默认 — ", L"System default — ")) + default_name);
        default_entry.is_default = true;
        results.push_back(std::move(default_entry));

        ComPtr<IMMDeviceCollection> collection;
        UINT count = 0;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection)) &&
            collection != nullptr &&
            SUCCEEDED(collection->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (FAILED(collection->Item(i, &dev)) || dev == nullptr) {
                    continue;
                }
                LPWSTR raw_id = nullptr;
                std::wstring id_str;
                if (SUCCEEDED(dev->GetId(&raw_id)) && raw_id != nullptr) {
                    id_str.assign(raw_id);
                    ::CoTaskMemFree(raw_id);
                }
                if (id_str.empty()) {
                    continue;
                }
                std::wstring friendly = QueryEndpointFriendlyName(dev.Get());
                if (friendly.empty()) {
                    friendly =
                        std::wstring(TrZhEn(L"麦克风 ", L"Microphone ")) + std::to_wstring(i + 1u);
                }
                AudioMicCandidate cand{};
                cand.device_id = std::move(id_str);
                cand.display_name = std::move(friendly);
                cand.is_default = false;
                results.push_back(std::move(cand));
            }
        }
    }

    if (uninit_com) {
        ::CoUninitialize();
    }

    return results;
}

std::vector<AudioAppCandidate> WasapiAudioCapturer::EnumerateAudioApplications() {
    std::vector<AudioAppCandidate> results;

    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit_com = SUCCEEDED(com_hr);

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&enumerator))) &&
        enumerator != nullptr) {
        ComPtr<IMMDevice> render_device;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &render_device)) &&
            render_device != nullptr) {
            ComPtr<IAudioSessionManager2> mgr2;
            if (SUCCEEDED(render_device->Activate(
                    __uuidof(IAudioSessionManager2),
                    CLSCTX_INPROC_SERVER,
                    nullptr,
                    reinterpret_cast<void**>(mgr2.GetAddressOf()))) &&
                mgr2 != nullptr) {
                ComPtr<IAudioSessionEnumerator> session_enum;
                int session_count = 0;
                if (SUCCEEDED(mgr2->GetSessionEnumerator(&session_enum)) &&
                    session_enum != nullptr &&
                    SUCCEEDED(session_enum->GetCount(&session_count)) &&
                    session_count > 0) {
                    const auto window_titles = SnapshotVisibleWindowTitlesByPid();
                    const DWORD self_pid = ::GetCurrentProcessId();
                    std::unordered_set<uint32_t> seen_pids;

                    for (int i = 0; i < session_count; ++i) {
                        ComPtr<IAudioSessionControl> ctrl;
                        if (FAILED(session_enum->GetSession(i, &ctrl)) || ctrl == nullptr) {
                            continue;
                        }

                        AudioSessionState state = AudioSessionStateInactive;
                        if (FAILED(ctrl->GetState(&state)) || state == AudioSessionStateExpired) {
                            continue;
                        }

                        ComPtr<IAudioSessionControl2> ctrl2;
                        if (FAILED(ctrl.As(&ctrl2)) || ctrl2 == nullptr) {
                            continue;
                        }
                        if (ctrl2->IsSystemSoundsSession() == S_OK) {
                            continue;
                        }

                        DWORD pid = 0;
                        if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0 || pid == self_pid) {
                            continue;
                        }

                        if (!seen_pids.insert(pid).second) {
                            if (state == AudioSessionStateActive) {
                                for (auto& existing : results) {
                                    if (existing.pid == pid) {
                                        existing.is_active_now = true;
                                        break;
                                    }
                                }
                            }
                            continue;
                        }

                        std::wstring stem = QueryProcessStemName(pid);
                        std::wstring win_title;
                        if (auto it = window_titles.find(pid); it != window_titles.end()) {
                            win_title = it->second;
                        }

                        std::wstring session_label;
                        LPWSTR raw_disp = nullptr;
                        if (SUCCEEDED(ctrl->GetDisplayName(&raw_disp)) && raw_disp != nullptr) {
                            if (raw_disp[0] != L'\0' && raw_disp[0] != L'@') {
                                session_label = raw_disp;
                            }
                            ::CoTaskMemFree(raw_disp);
                        }

                        std::wstring friendly;
                        if (!stem.empty() && !EqualsCaseInsensitiveAsciiW(stem, L"ApplicationFrameHost")) {
                            friendly = std::move(stem);
                        } else if (!win_title.empty()) {
                            friendly = win_title;
                        } else if (!session_label.empty()) {
                            friendly = std::move(session_label);
                        } else if (!stem.empty()) {
                            friendly = std::move(stem);
                        } else {
                            friendly = L"App_" + std::to_wstring(pid);
                        }

                        AudioAppCandidate candidate{};
                        candidate.pid = pid;
                        candidate.display_name = std::move(friendly);
                        candidate.window_title = std::move(win_title);
                        candidate.is_active_now = (state == AudioSessionStateActive);
                        results.push_back(std::move(candidate));
                    }
                }
            }
        }
    }

    if (uninit_com) {
        ::CoUninitialize();
    }

    std::sort(results.begin(), results.end(), [](const AudioAppCandidate& a, const AudioAppCandidate& b) {
        if (a.is_active_now != b.is_active_now) {
            return a.is_active_now > b.is_active_now;
        }
        const int cmp = CompareIgnoreCaseWide(a.display_name, b.display_name);
        if (cmp != 0) {
            return cmp < 0;
        }
        return a.pid < b.pid;
    });

    return results;
}

struct WasapiAudioCapturer::Impl {
    AudioCaptureConfig config_{};
    AudioCaptureConfig pending_config_{};
    bool has_pending_config_{false};
    std::shared_ptr<CaptureClock> clock_;
    AudioChunkCallback on_chunk_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool init_completed_{false};
    bool started_{false};
    bool paused_{false};
    bool stopping_{false};
    size_t prepared_source_count_{0};
    size_t active_client_count_{0};

    std::thread worker_thread_;

    static void StopAndDrainSlot(AudioSourceSlot& slot, bool release_client) noexcept {
        if (slot.client != nullptr && slot.running) {
            (void)slot.client->Stop();
            slot.running = false;
        }
        if (slot.capture != nullptr) {
            UINT32 pkt_frames = 0;
            while (SUCCEEDED(slot.capture->GetNextPacketSize(&pkt_frames)) && pkt_frames > 0) {
                BYTE* data = nullptr;
                UINT32 num_frames = 0;
                DWORD flags = 0;
                if (FAILED(slot.capture->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr))) {
                    break;
                }
                (void)slot.capture->ReleaseBuffer(num_frames);
            }
        }
        slot.fifo_stereo.clear();
        if (release_client) {
            slot.capture.Reset();
            slot.client.Reset();
        }
    }

    static size_t ReconcileSlots(
        IMMDeviceEnumerator* enumerator,
        std::vector<AudioSourceSlot>& slots,
        const AudioCaptureConfig& cfg,
        bool start_immediately) {
        // 1. Microphone slot (single logical track "麦克风" across device switches & mute cycles)
        auto mic_it = std::find_if(slots.begin(), slots.end(), [](const AudioSourceSlot& s) {
            return s.kind == AudioSlotKind::Microphone;
        });

        if (cfg.enable_microphone) {
            if (mic_it == slots.end()) {
                AudioSourceSlot slot{};
                slot.kind = AudioSlotKind::Microphone;
                slot.mic_device_id = cfg.microphone_device_id;
                slot.track_label = TrZhEn(L"麦克风", L"Microphone");
                slot.desired_active = true;
                (void)ActivateEndpointCaptureClient(
                    enumerator,
                    eCapture,
                    slot.mic_device_id,
                    0,
                    slot.client,
                    slot.capture);
                if (start_immediately && slot.client != nullptr) {
                    if (SUCCEEDED(slot.client->Start())) {
                        slot.running = true;
                    }
                }
                slots.push_back(std::move(slot));
            } else {
                if (mic_it->mic_device_id != cfg.microphone_device_id || mic_it->client == nullptr) {
                    StopAndDrainSlot(*mic_it, /*release_client=*/true);
                    mic_it->mic_device_id = cfg.microphone_device_id;
                    (void)ActivateEndpointCaptureClient(
                        enumerator,
                        eCapture,
                        mic_it->mic_device_id,
                        0,
                        mic_it->client,
                        mic_it->capture);
                }
                mic_it->desired_active = true;
                if (start_immediately && mic_it->client != nullptr && !mic_it->running) {
                    if (SUCCEEDED(mic_it->client->Start())) {
                        mic_it->running = true;
                    }
                }
            }
        } else if (mic_it != slots.end()) {
            mic_it->desired_active = false;
            // Release microphone endpoint while muted so Windows taskbar mic indicator & BT HFP release.
            StopAndDrainSlot(*mic_it, /*release_client=*/true);
        }

        // 2. System-wide render loopback ("系统音频")
        const bool want_sys =
            cfg.enable_desktop_audio &&
            (cfg.desktop_scope == DesktopAudioScope::SystemAll || cfg.selected_apps.empty());

        auto sys_it = std::find_if(slots.begin(), slots.end(), [](const AudioSourceSlot& s) {
            return s.kind == AudioSlotKind::SystemLoopback;
        });

        if (want_sys) {
            if (sys_it == slots.end()) {
                AudioSourceSlot slot{};
                slot.kind = AudioSlotKind::SystemLoopback;
                slot.track_label = TrZhEn(L"系统音频", L"System audio");
                slot.desired_active = true;
                (void)ActivateEndpointCaptureClient(
                    enumerator,
                    eRender,
                    {},
                    AUDCLNT_STREAMFLAGS_LOOPBACK,
                    slot.client,
                    slot.capture);
                if (start_immediately && slot.client != nullptr) {
                    if (SUCCEEDED(slot.client->Start())) {
                        slot.running = true;
                    }
                }
                slots.push_back(std::move(slot));
            } else {
                if (sys_it->client == nullptr) {
                    (void)ActivateEndpointCaptureClient(
                        enumerator,
                        eRender,
                        {},
                        AUDCLNT_STREAMFLAGS_LOOPBACK,
                        sys_it->client,
                        sys_it->capture);
                }
                sys_it->desired_active = true;
                if (start_immediately && sys_it->client != nullptr && !sys_it->running) {
                    if (SUCCEEDED(sys_it->client->Start())) {
                        sys_it->running = true;
                    }
                }
            }
        } else if (sys_it != slots.end()) {
            sys_it->desired_active = false;
            StopAndDrainSlot(*sys_it, /*release_client=*/false);
        }

        // 3. Per-application process loopback slots
        const bool want_apps =
            cfg.enable_desktop_audio &&
            cfg.desktop_scope == DesktopAudioScope::SelectedApps &&
            !cfg.selected_apps.empty();

        for (auto& s : slots) {
            if (s.kind == AudioSlotKind::AppLoopback) {
                s.desired_active = false;
            }
        }

        if (want_apps) {
            for (const auto& app : cfg.selected_apps) {
                if (app.pid == 0) {
                    continue;
                }
                auto app_it = std::find_if(slots.begin(), slots.end(), [&](const AudioSourceSlot& s) {
                    return s.kind == AudioSlotKind::AppLoopback && s.app_pid == app.pid;
                });

                if (app_it == slots.end()) {
                    AudioSourceSlot slot{};
                    slot.kind = AudioSlotKind::AppLoopback;
                    slot.app_pid = app.pid;
                    slot.track_label = app.display_name.empty()
                                           ? (L"PID_" + std::to_wstring(app.pid))
                                           : app.display_name;
                    slot.desired_active = true;
                    (void)ActivateProcessLoopbackClient(app.pid, slot.client, slot.capture);
                    if (start_immediately && slot.client != nullptr) {
                        if (SUCCEEDED(slot.client->Start())) {
                            slot.running = true;
                        }
                    }
                    slots.push_back(std::move(slot));
                } else {
                    if (app_it->client == nullptr) {
                        (void)ActivateProcessLoopbackClient(
                            app.pid, app_it->client, app_it->capture);
                    }
                    app_it->desired_active = true;
                    if (start_immediately && app_it->client != nullptr && !app_it->running) {
                        if (SUCCEEDED(app_it->client->Start())) {
                            app_it->running = true;
                        }
                    }
                }
            }
        }

        for (auto& s : slots) {
            if (s.kind == AudioSlotKind::AppLoopback && !s.desired_active) {
                StopAndDrainSlot(s, /*release_client=*/false);
            }
        }

        size_t active_clients = 0;
        for (const auto& s : slots) {
            if (s.desired_active && s.client != nullptr) {
                ++active_clients;
            }
        }
        return active_clients;
    }

    void WorkerEntry() noexcept {
        const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool should_uninit_com = SUCCEEDED(com_hr);

        DWORD mmcss_task_index = 0;
        HANDLE mmcss_handle = ::AvSetMmThreadCharacteristicsW(L"Audio", &mmcss_task_index);

        ComPtr<IMMDeviceEnumerator> enumerator;
        (void)::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&enumerator));

        std::vector<AudioSourceSlot> slots;
        const size_t opened_count =
            ReconcileSlots(enumerator.Get(), slots, config_, /*start_immediately=*/false);

        {
            std::scoped_lock lock(mutex_);
            prepared_source_count_ = slots.size();
            active_client_count_ = opened_count;
            init_completed_ = true;
        }
        cv_.notify_all();

        // Wait until Start() or Stop() is called
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this]() { return started_ || stopping_; });
            if (stopping_) {
                lock.unlock();
                CleanupSlots(slots);
                enumerator.Reset();
                if (mmcss_handle != nullptr) {
                    ::AvRevertMmThreadCharacteristics(mmcss_handle);
                }
                if (should_uninit_com) {
                    ::CoUninitialize();
                }
                return;
            }
        }

        StartDesiredClients(slots);

        uint64_t total_emitted_frames = 0;
        bool clients_paused = false;
        std::vector<float> mixed_stereo;
        std::vector<UnmixedAudioTrackView> track_views;

        for (;;) {
            bool local_stopping = false;
            bool local_paused = false;
            bool apply_new_cfg = false;
            AudioCaptureConfig new_cfg{};
            {
                std::unique_lock lock(mutex_);
                cv_.wait_for(lock, std::chrono::milliseconds(10), [this]() {
                    return stopping_ || has_pending_config_;
                });
                local_stopping = stopping_;
                local_paused = paused_;
                if (has_pending_config_) {
                    new_cfg = std::move(pending_config_);
                    has_pending_config_ = false;
                    apply_new_cfg = true;
                }
            }

            if (apply_new_cfg && !local_stopping) {
                const size_t active_cnt = ReconcileSlots(
                    enumerator.Get(),
                    slots,
                    new_cfg,
                    /*start_immediately=*/(!local_paused && !clients_paused));
                std::scoped_lock lock(mutex_);
                prepared_source_count_ = slots.size();
                active_client_count_ = active_cnt;
            }

            if (local_paused && !local_stopping) {
                if (!clients_paused) {
                    PauseAndDrainClients(slots);
                    clients_paused = true;
                }
                continue;
            }

            if (clients_paused && !local_paused && !local_stopping) {
                StartDesiredClients(slots);
                clients_paused = false;
            }

            if (clock_ != nullptr && clock_->IsStarted() && (!local_paused || !clients_paused)) {
                const int64_t active_qpc = clock_->GetActiveQpcTicks();
                const int64_t qpc_freq = clock_->GetQpcFrequency();
                if (active_qpc > 0 && qpc_freq > 0) {
                    const uint64_t u_qpc = static_cast<uint64_t>(active_qpc);
                    const uint64_t u_freq = static_cast<uint64_t>(qpc_freq);
                    const uint64_t target_frames =
                        (u_qpc / u_freq) * kSampleRate +
                        ((u_qpc % u_freq) * kSampleRate) / u_freq;

                    if (target_frames > total_emitted_frames) {
                        const size_t step_frames = static_cast<size_t>(
                            (std::min<uint64_t>)(target_frames - total_emitted_frames, kMaxStepFrames));
                        const size_t step_samples = step_frames * kChannels;

                        PullAndPadAllSources(slots, step_frames);

                        mixed_stereo.assign(step_samples, 0.0f);
                        for (const auto& slot : slots) {
                            if (!slot.desired_active) {
                                continue;
                            }
                            const float* src = slot.step_stereo.data();
                            for (size_t s = 0; s < step_samples; ++s) {
                                const float val = std::isfinite(src[s]) ? src[s] : 0.0f;
                                mixed_stereo[s] += val;
                            }
                        }
                        for (float& sample : mixed_stereo) {
                            sample = std::clamp(sample, -1.0f, 1.0f);
                        }

                        track_views.clear();
                        track_views.reserve(slots.size());
                        for (const auto& slot : slots) {
                            track_views.push_back(UnmixedAudioTrackView{
                                slot.track_label,
                                std::span<const float>(
                                    slot.step_stereo.data(), slot.step_stereo.size()),
                            });
                        }

                        const int64_t chunk_start_hns =
                            CaptureClock::AudioFramesToHns(total_emitted_frames, kSampleRate);
                        const int64_t chunk_end_hns =
                            CaptureClock::AudioFramesToHns(total_emitted_frames + step_frames, kSampleRate);
                        const int64_t chunk_dur_hns = (std::max<int64_t>)(10'000LL, chunk_end_hns - chunk_start_hns);

                        total_emitted_frames += step_frames;

                        if (on_chunk_) {
                            on_chunk_(
                                std::span<const float>(mixed_stereo.data(), mixed_stereo.size()),
                                std::span<const UnmixedAudioTrackView>(
                                    track_views.data(), track_views.size()),
                                chunk_start_hns,
                                chunk_dur_hns);
                        }
                    }
                }
            }

            if (local_stopping) {
                break;
            }
        }

        CleanupSlots(slots);
        enumerator.Reset();

        if (mmcss_handle != nullptr) {
            ::AvRevertMmThreadCharacteristics(mmcss_handle);
        }
        if (should_uninit_com) {
            ::CoUninitialize();
        }
    }

    static void StartDesiredClients(std::vector<AudioSourceSlot>& slots) noexcept {
        for (auto& slot : slots) {
            if (slot.desired_active && slot.client != nullptr && !slot.running) {
                if (SUCCEEDED(slot.client->Start())) {
                    slot.running = true;
                }
            }
        }
    }

    static void PauseAndDrainClients(std::vector<AudioSourceSlot>& slots) noexcept {
        for (auto& slot : slots) {
            StopAndDrainSlot(slot, /*release_client=*/false);
        }
    }

    static void PullAndPadAllSources(std::vector<AudioSourceSlot>& slots, size_t step_frames) {
        const size_t step_samples = step_frames * kChannels;
        for (auto& slot : slots) {
            if (slot.desired_active && slot.capture != nullptr && slot.running) {
                UINT32 pkt_frames = 0;
                for (;;) {
                    const HRESULT pkt_hr = slot.capture->GetNextPacketSize(&pkt_frames);
                    if (FAILED(pkt_hr)) {
                        // Device disconnected or target process exited; silence-pad remaining recording
                        slot.capture.Reset();
                        slot.client.Reset();
                        slot.running = false;
                        break;
                    }
                    if (pkt_frames == 0) {
                        break;
                    }

                    BYTE* raw_data = nullptr;
                    UINT32 num_frames = 0;
                    DWORD flags = 0;
                    if (FAILED(slot.capture->GetBuffer(&raw_data, &num_frames, &flags, nullptr, nullptr))) {
                        break;
                    }

                    if (num_frames > 0) {
                        const size_t num_samples = static_cast<size_t>(num_frames) * kChannels;
                        if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || raw_data == nullptr) {
                            slot.fifo_stereo.insert(slot.fifo_stereo.end(), num_samples, 0.0f);
                        } else {
                            const auto* fptr = reinterpret_cast<const float*>(raw_data);
                            const size_t old_sz = slot.fifo_stereo.size();
                            slot.fifo_stereo.resize(old_sz + num_samples);
                            for (size_t i = 0; i < num_samples; ++i) {
                                const float v = fptr[i];
                                slot.fifo_stereo[old_sz + i] = std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
                            }
                        }
                    }

                    (void)slot.capture->ReleaseBuffer(num_frames);
                }
            } else {
                slot.fifo_stereo.clear();
            }

            // Cap unbounded positive clock drift against QPC
            const size_t max_fifo_samples = (step_frames + kMaxFifoDriftFrames) * kChannels;
            if (slot.fifo_stereo.size() > max_fifo_samples) {
                const size_t drop = slot.fifo_stereo.size() - max_fifo_samples;
                slot.fifo_stereo.erase(
                    slot.fifo_stereo.begin(),
                    slot.fifo_stereo.begin() + static_cast<std::ptrdiff_t>(drop));
            }

            slot.step_stereo.assign(step_samples, 0.0f);
            const size_t take_samples = (std::min)(slot.fifo_stereo.size(), step_samples);
            if (take_samples > 0) {
                std::memcpy(slot.step_stereo.data(), slot.fifo_stereo.data(), take_samples * sizeof(float));
                slot.fifo_stereo.erase(
                    slot.fifo_stereo.begin(),
                    slot.fifo_stereo.begin() + static_cast<std::ptrdiff_t>(take_samples));
            }
        }
    }

    static void CleanupSlots(std::vector<AudioSourceSlot>& slots) noexcept {
        for (auto& slot : slots) {
            StopAndDrainSlot(slot, /*release_client=*/true);
            slot.step_stereo.clear();
        }
        slots.clear();
    }
};

WasapiAudioCapturer::WasapiAudioCapturer() : impl_(std::make_unique<Impl>()) {}

WasapiAudioCapturer::~WasapiAudioCapturer() noexcept {
    Stop();
}

bool WasapiAudioCapturer::Prepare(const AudioCaptureConfig& config) {
    Stop();

    impl_->config_ = config;
    impl_->pending_config_ = {};
    impl_->has_pending_config_ = false;
    impl_->init_completed_ = false;
    impl_->started_ = false;
    impl_->paused_ = false;
    impl_->stopping_ = false;
    impl_->prepared_source_count_ = 0;
    impl_->active_client_count_ = 0;

    Impl* raw_impl = impl_.get();
    impl_->worker_thread_ = std::thread([raw_impl]() { raw_impl->WorkerEntry(); });

    std::unique_lock lock(impl_->mutex_);
    impl_->cv_.wait(lock, [raw_impl]() { return raw_impl->init_completed_; });
    return true;
}

void WasapiAudioCapturer::UpdateConfig(const AudioCaptureConfig& config) {
    if (!impl_) {
        return;
    }
    {
        std::scoped_lock lock(impl_->mutex_);
        impl_->pending_config_ = config;
        impl_->has_pending_config_ = true;
    }
    impl_->cv_.notify_all();
}

size_t WasapiAudioCapturer::GetPreparedSourceCount() const noexcept {
    std::scoped_lock lock(impl_->mutex_);
    return impl_->prepared_source_count_;
}

size_t WasapiAudioCapturer::GetActiveClientCount() const noexcept {
    std::scoped_lock lock(impl_->mutex_);
    return impl_->active_client_count_;
}

bool WasapiAudioCapturer::Start(
    std::shared_ptr<CaptureClock> clock,
    AudioChunkCallback on_chunk) {
    if (clock == nullptr || !on_chunk) {
        return false;
    }

    {
        std::scoped_lock lock(impl_->mutex_);
        impl_->clock_ = std::move(clock);
        impl_->on_chunk_ = std::move(on_chunk);
        impl_->started_ = true;
    }
    impl_->cv_.notify_all();
    return true;
}

void WasapiAudioCapturer::SetPaused(bool paused) noexcept {
    {
        std::scoped_lock lock(impl_->mutex_);
        impl_->paused_ = paused;
    }
    impl_->cv_.notify_all();
}

void WasapiAudioCapturer::Stop() noexcept {
    if (!impl_) {
        return;
    }

    {
        std::scoped_lock lock(impl_->mutex_);
        impl_->stopping_ = true;
    }
    impl_->cv_.notify_all();

    if (impl_->worker_thread_.joinable()) {
        if (impl_->worker_thread_.get_id() == std::this_thread::get_id()) {
            impl_->worker_thread_.detach();
        } else {
            impl_->worker_thread_.join();
        }
    }

    impl_->clock_.reset();
    impl_->on_chunk_ = nullptr;
    impl_->pending_config_ = {};
    impl_->has_pending_config_ = false;
    impl_->init_completed_ = false;
    impl_->started_ = false;
    impl_->paused_ = false;
    impl_->prepared_source_count_ = 0;
    impl_->active_client_count_ = 0;
}

} // namespace liteshell::plugins::screen_capture
