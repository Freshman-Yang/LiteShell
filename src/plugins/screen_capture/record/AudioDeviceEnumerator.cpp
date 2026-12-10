#include "os/pch.h"
#include "plugins/screen_capture/record/WasapiAudioCapturer.h"

#include "common/I18n.h"
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <propsys.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

// PKEY_Device_FriendlyName: {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}},
    14};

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

} // namespace liteshell::plugins::screen_capture
