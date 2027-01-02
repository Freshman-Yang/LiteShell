#include "os/pch.h"
#include "os/services/AudioEndpointService.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <inspectable.h>
#include <mmdeviceapi.h>
#include <roapi.h>
#include <winstring.h>
#include <winver.h>

#pragma comment(lib, "version.lib")

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

// PKEY_Device_FriendlyName: {a45c254e-df1c-4efd-8020-67d146a850e0}, pid 14
constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

// Custom EventContext GUIDs to distinguish UI-suppressed changes from external hardware key changes.
// {3B6B8A41-9E58-4D95-B4D1-80A2D4F10001}
constexpr GUID kSuppressOsdContextGuid = {
    0x3b6b8a41, 0x9e58, 0x4d95, {0xb4, 0xd1, 0x80, 0xa2, 0xd4, 0xf1, 0x00, 0x01}};

// {3B6B8A41-9E58-4D95-B4D1-80A2D4F10002}
constexpr GUID kTriggerOsdContextGuid = {
    0x3b6b8a41, 0x9e58, 0x4d95, {0xb4, 0xd1, 0x80, 0xa2, 0xd4, 0xf1, 0x00, 0x02}};

// ============================================================================
// Undocumented CoreAudio IPolicyConfig COM Interface (Windows 7 / 10 / 11)
// ============================================================================

// CLSID_PolicyConfigClient: {870af99c-171d-4f9e-af0d-e63df40c2bc9}
constexpr CLSID kClsidPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

// IID_IPolicyConfig (Win7/10/11): {f8679f50-850a-41cf-9c72-430f290290c8}
constexpr IID kIidPolicyConfig = {
    0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};

// IID_IPolicyConfigVista (Fallback): {568b9108-44bf-40b4-9006-86afe5b5a620}
constexpr IID kIidPolicyConfigVista = {
    0x568b9108, 0x44bf, 0x40b4, {0x90, 0x06, 0x86, 0xaf, 0xe5, 0xb5, 0xa6, 0x20}};

struct DeviceShareMode;

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, DeviceShareMode*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

// ============================================================================
// Undocumented WinRT AudioPolicyConfig COM Interface (Per-App Endpoint Routing)
// Live-verified on Windows 11 Build 26300 ARM64 (21H2-26H2 primary + Win10 fallback)
// ============================================================================

MIDL_INTERFACE("ab3d4648-e242-459f-b02f-541c70306324")
IAudioPolicyConfigFactoryVariantFor21H2 : public IInspectable {
public:
    virtual HRESULT STDMETHODCALLTYPE Placeholder06() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder07() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder08() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder09() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder10() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder11() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder12() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder13() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder14() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder15() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder16() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder17() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder18() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder19() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder20() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder21() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder22() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder23() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder24() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING* deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

MIDL_INTERFACE("2a59116d-6c4f-45e0-a74f-707e3fef9258")
IAudioPolicyConfigFactoryVariantForWin10 : public IInspectable {
public:
    virtual HRESULT STDMETHODCALLTYPE Placeholder06() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder07() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder08() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder09() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder10() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder11() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder12() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder13() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder14() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder15() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder16() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder17() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder18() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder19() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder20() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder21() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder22() = 0;
    virtual HRESULT STDMETHODCALLTYPE Placeholder23() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPersistedDefaultAudioEndpoint(
        DWORD processId, EDataFlow flow, ERole role, HSTRING* deviceId) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearAllPersistedApplicationDefaultEndpoints() = 0;
};

constexpr wchar_t kAudioPolicyConfigClassId[] = L"Windows.Media.Internal.AudioPolicyConfig";
constexpr std::wstring_view kPolicyDevicePrefix = L"\\\\?\\SWD#MMDEVAPI#";
constexpr std::wstring_view kPolicyRenderSuffix = L"#{e6327cad-dcec-4949-ae8a-991e976a79d2}";
constexpr std::wstring_view kPolicyCaptureSuffix = L"#{2eef81be-33fa-4800-9670-1cd474972c3f}";

[[nodiscard]] std::wstring FormatPolicyDeviceInterfaceId(
    EDataFlow flow,
    std::wstring_view mm_device_id) {
    if (mm_device_id.empty()) {
        return {};
    }
    const std::wstring_view suffix =
        (flow == eCapture) ? kPolicyCaptureSuffix : kPolicyRenderSuffix;
    std::wstring out;
    out.reserve(kPolicyDevicePrefix.size() + mm_device_id.size() + suffix.size());
    out.append(kPolicyDevicePrefix);
    out.append(mm_device_id);
    out.append(suffix);
    return out;
}

[[nodiscard]] std::wstring ParsePolicyDeviceInterfaceId(std::wstring_view raw) {
    if (raw.empty()) {
        return {};
    }
    if (raw.size() >= kPolicyDevicePrefix.size() &&
        ::CompareStringOrdinal(
            raw.data(),
            static_cast<int>(kPolicyDevicePrefix.size()),
            kPolicyDevicePrefix.data(),
            static_cast<int>(kPolicyDevicePrefix.size()),
            TRUE) == CSTR_EQUAL) {
        raw.remove_prefix(kPolicyDevicePrefix.size());
    }
    const size_t suffix_pos = raw.rfind(L"#{");
    if (suffix_pos != std::wstring_view::npos && raw.back() == L'}') {
        raw = raw.substr(0, suffix_pos);
    }
    return std::wstring(raw);
}

class AudioPolicyConfigClient {
public:
    bool EnsureInitialized() noexcept {
        if (v21h2_ || vwin10_) {
            return true;
        }
        if (init_attempted_) {
            return false;
        }
        init_attempted_ = true;

        HSTRING_HEADER header{};
        HSTRING class_id = nullptr;
        const UINT32 len = static_cast<UINT32>(std::size(kAudioPolicyConfigClassId) - 1);
        if (FAILED(::WindowsCreateStringReference(
                kAudioPolicyConfigClassId, len, &header, &class_id)) ||
            class_id == nullptr) {
            return false;
        }

        HRESULT hr = ::RoGetActivationFactory(
            class_id,
            __uuidof(IAudioPolicyConfigFactoryVariantFor21H2),
            reinterpret_cast<void**>(v21h2_.GetAddressOf()));
        if (SUCCEEDED(hr) && v21h2_) {
            return true;
        }
        v21h2_.Reset();

        hr = ::RoGetActivationFactory(
            class_id,
            __uuidof(IAudioPolicyConfigFactoryVariantForWin10),
            reinterpret_cast<void**>(vwin10_.GetAddressOf()));
        if (SUCCEEDED(hr) && vwin10_) {
            return true;
        }
        vwin10_.Reset();
        return false;
    }

    void Reset() noexcept {
        v21h2_.Reset();
        vwin10_.Reset();
        init_attempted_ = false;
    }

    bool SetPersistedDefaultEndpoint(
        DWORD process_id,
        EDataFlow flow,
        std::wstring_view mm_device_id) noexcept {
        if (process_id == 0 || !EnsureInitialized()) {
            return false;
        }
        HSTRING device_hstr = nullptr;
        if (!mm_device_id.empty()) {
            const std::wstring formatted = FormatPolicyDeviceInterfaceId(flow, mm_device_id);
            if (FAILED(::WindowsCreateString(
                    formatted.c_str(),
                    static_cast<UINT32>(formatted.size()),
                    &device_hstr))) {
                return false;
            }
        }

        bool any_succeeded = false;
        constexpr std::array<ERole, 3> kRoles = {eConsole, eMultimedia, eCommunications};
        for (ERole role : kRoles) {
            HRESULT hr = E_FAIL;
            if (v21h2_) {
                hr = v21h2_->SetPersistedDefaultAudioEndpoint(process_id, flow, role, device_hstr);
            } else if (vwin10_) {
                hr = vwin10_->SetPersistedDefaultAudioEndpoint(process_id, flow, role, device_hstr);
            }
            if (SUCCEEDED(hr)) {
                any_succeeded = true;
            }
        }

        if (device_hstr != nullptr) {
            ::WindowsDeleteString(device_hstr);
        }
        return any_succeeded;
    }

    [[nodiscard]] std::wstring GetPersistedDefaultEndpoint(
        DWORD process_id,
        EDataFlow flow) noexcept {
        if (process_id == 0 || !EnsureInitialized()) {
            return {};
        }
        constexpr std::array<ERole, 2> kQueryRoles = {eConsole, eMultimedia};
        for (ERole role : kQueryRoles) {
            HSTRING raw_hstr = nullptr;
            HRESULT hr = E_FAIL;
            if (v21h2_) {
                hr = v21h2_->GetPersistedDefaultAudioEndpoint(process_id, flow, role, &raw_hstr);
            } else if (vwin10_) {
                hr = vwin10_->GetPersistedDefaultAudioEndpoint(process_id, flow, role, &raw_hstr);
            }
            if (SUCCEEDED(hr) && raw_hstr != nullptr) {
                UINT32 raw_len = 0;
                const wchar_t* raw_buf = ::WindowsGetStringRawBuffer(raw_hstr, &raw_len);
                std::wstring parsed;
                if (raw_buf != nullptr && raw_len > 0) {
                    parsed = ParsePolicyDeviceInterfaceId(std::wstring_view(raw_buf, raw_len));
                }
                ::WindowsDeleteString(raw_hstr);
                if (!parsed.empty()) {
                    return parsed;
                }
            } else if (raw_hstr != nullptr) {
                ::WindowsDeleteString(raw_hstr);
            }
        }
        return {};
    }

    void ClearAllPersistedEndpoints() noexcept {
        if (!EnsureInitialized()) {
            return;
        }
        if (v21h2_) {
            (void)v21h2_->ClearAllPersistedApplicationDefaultEndpoints();
        } else if (vwin10_) {
            (void)vwin10_->ClearAllPersistedApplicationDefaultEndpoints();
        }
    }

private:
    ComPtr<IAudioPolicyConfigFactoryVariantFor21H2> v21h2_;
    ComPtr<IAudioPolicyConfigFactoryVariantForWin10> vwin10_;
    bool init_attempted_ = false;
};

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view input) {
    std::wstring out(input);
    if (!out.empty()) {
        ::CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    }
    return out;
}

struct TrackedSessionGroup {
    bool is_system_sounds = false;
    std::vector<DWORD> process_ids;
    std::vector<ComPtr<ISimpleAudioVolume>> simple_volumes;
    std::vector<ComPtr<IAudioMeterInformation>> session_meters;
};

class ScopedComApartment {
public:
    ScopedComApartment() noexcept {
        hr_ = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }
    ~ScopedComApartment() noexcept {
        if (SUCCEEDED(hr_)) {
            ::CoUninitialize();
        }
    }
    ScopedComApartment(const ScopedComApartment&) = delete;
    ScopedComApartment& operator=(const ScopedComApartment&) = delete;

private:
    HRESULT hr_ = E_FAIL;
};

[[nodiscard]] std::wstring QueryDeviceFriendlyName(IMMDevice* device) noexcept {
    if (device == nullptr) {
        return {};
    }
    ComPtr<IPropertyStore> prop_store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &prop_store)) || !prop_store) {
        return {};
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    std::wstring name;
    if (SUCCEEDED(prop_store->GetValue(kPkeyDeviceFriendlyName, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
            name = pv.pwszVal;
        }
        ::PropVariantClear(&pv);
    }
    return name;
}

[[nodiscard]] std::wstring QueryDeviceId(IMMDevice* device) noexcept {
    if (device == nullptr) {
        return {};
    }
    LPWSTR raw_id = nullptr;
    if (FAILED(device->GetId(&raw_id)) || raw_id == nullptr) {
        return {};
    }
    std::wstring id(raw_id);
    ::CoTaskMemFree(raw_id);
    return id;
}

[[nodiscard]] std::wstring_view TrimWideAndQuotes(std::wstring_view text) noexcept {
    while (!text.empty() &&
           (text.front() == L' ' || text.front() == L'\t' || text.front() == L'\r' ||
            text.front() == L'\n' || text.front() == L'"' || text.front() == L'\0')) {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           (text.back() == L' ' || text.back() == L'\t' || text.back() == L'\r' ||
            text.back() == L'\n' || text.back() == L'"' || text.back() == L'\0')) {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]] std::wstring ExpandIndirectResourceString(std::wstring_view raw) noexcept {
    if (raw.empty() || raw.front() != L'@') {
        return {};
    }
    std::wstring input(raw);
    std::array<wchar_t, 512> out_buf{};
    if (SUCCEEDED(::SHLoadIndirectString(
            input.c_str(),
            out_buf.data(),
            static_cast<UINT>(out_buf.size()),
            nullptr))) {
        const std::wstring_view expanded = TrimWideAndQuotes(out_buf.data());
        if (!expanded.empty() && expanded.front() != L'@') {
            return std::wstring(expanded);
        }
    }
    return {};
}

[[nodiscard]] std::wstring QueryProcessExecutablePath(uint32_t pid) noexcept {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }

    std::wstring path;
    DWORD capacity = 512;
    while (capacity <= 4096) {
        std::wstring buf(capacity, L'\0');
        DWORD len = capacity;
        if (::QueryFullProcessImageNameW(proc, 0, buf.data(), &len) != FALSE) {
            buf.resize(len);
            path = std::move(buf);
            break;
        }
        if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            break;
        }
        capacity *= 2;
    }

    ::CloseHandle(proc);
    return path;
}

[[nodiscard]] std::wstring QueryExecutableFriendlyName(const std::wstring& exe_path) noexcept {
    if (exe_path.empty()) {
        return {};
    }

    DWORD dummy_handle = 0;
    const DWORD info_size = ::GetFileVersionInfoSizeW(exe_path.c_str(), &dummy_handle);
    if (info_size > 0 && info_size <= 4u * 1024u * 1024u) {
        std::vector<uint8_t> ver_buf(info_size);
        if (::GetFileVersionInfoW(exe_path.c_str(), 0, info_size, ver_buf.data()) != FALSE) {
            struct LangAndCodePage {
                WORD language;
                WORD code_page;
            };

            std::vector<std::wstring> prefixes;
            LangAndCodePage* trans = nullptr;
            UINT trans_bytes = 0;
            if (::VerQueryValueW(
                    ver_buf.data(),
                    L"\\VarFileInfo\\Translation",
                    reinterpret_cast<LPVOID*>(&trans),
                    &trans_bytes) != FALSE &&
                trans != nullptr && trans_bytes >= sizeof(LangAndCodePage)) {
                const size_t count = trans_bytes / sizeof(LangAndCodePage);
                prefixes.reserve(count + 3);
                for (size_t i = 0; i < count; ++i) {
                    prefixes.push_back(std::format(
                        L"\\StringFileInfo\\{:04x}{:04x}",
                        trans[i].language,
                        trans[i].code_page));
                }
            }
            prefixes.emplace_back(L"\\StringFileInfo\\080404b0");
            prefixes.emplace_back(L"\\StringFileInfo\\040904b0");
            prefixes.emplace_back(L"\\StringFileInfo\\040904e4");

            for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
                for (const auto& prefix : prefixes) {
                    const std::wstring query = prefix + L"\\" + field;
                    LPWSTR val_ptr = nullptr;
                    UINT val_cch = 0;
                    if (::VerQueryValueW(
                            ver_buf.data(),
                            query.c_str(),
                            reinterpret_cast<LPVOID*>(&val_ptr),
                            &val_cch) != FALSE &&
                        val_ptr != nullptr && val_cch > 0) {
                        const std::wstring_view trimmed = TrimWideAndQuotes(val_ptr);
                        if (!trimmed.empty()) {
                            return std::wstring(trimmed);
                        }
                    }
                }
            }
        }
    }

    std::error_code ec;
    std::wstring stem = std::filesystem::path(exe_path).stem().wstring();
    if (!stem.empty()) {
        if (stem.front() >= L'a' && stem.front() <= L'z') {
            stem.front() = static_cast<wchar_t>(stem.front() - L'a' + L'A');
        }
        return stem;
    }
    return {};
}

[[nodiscard]] std::vector<AudioAppSessionInfo> EnumerateAppSessionsWithEnumerator(
    IMMDeviceEnumerator* enumerator,
    AudioPolicyConfigClient* policy_client,
    std::unordered_map<std::wstring, TrackedSessionGroup>* out_groups) noexcept {
    if (out_groups != nullptr) {
        out_groups->clear();
    }
    if (enumerator == nullptr) {
        return {};
    }

    // Collect all active eRender devices, placing the default render endpoint first
    // so System Sounds and primary display metadata prefer the default device,
    // while apps routed to non-default endpoints remain visible in the mixer.
    std::vector<std::pair<ComPtr<IMMDevice>, bool>> render_devices;
    std::wstring default_dev_id;

    ComPtr<IMMDevice> default_device;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &default_device);
    if (FAILED(hr) || !default_device) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &default_device);
    }
    if (SUCCEEDED(hr) && default_device) {
        default_dev_id = QueryDeviceId(default_device.Get());
        render_devices.emplace_back(default_device, true);
    }

    ComPtr<IMMDeviceCollection> collection;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) &&
        collection) {
        UINT dev_count = 0;
        if (SUCCEEDED(collection->GetCount(&dev_count))) {
            render_devices.reserve(render_devices.size() + dev_count);
            for (UINT d = 0; d < dev_count; ++d) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(collection->Item(d, &dev)) && dev) {
                    const std::wstring dev_id = QueryDeviceId(dev.Get());
                    if (!default_dev_id.empty() && dev_id == default_dev_id) {
                        continue;
                    }
                    render_devices.emplace_back(std::move(dev), default_dev_id.empty() && render_devices.empty());
                }
            }
        }
    }

    if (render_devices.empty()) {
        return {};
    }

    const DWORD self_pid = ::GetCurrentProcessId();
    std::vector<AudioAppSessionInfo> sessions;
    std::unordered_map<std::wstring, size_t> key_to_index;
    std::unordered_map<std::wstring, std::vector<DWORD>> key_to_pids;
    std::unordered_set<std::wstring> seen_instance_ids;
    std::unordered_map<std::wstring, std::wstring> exe_name_cache;

    for (const auto& [device, is_default_device] : render_devices) {
        ComPtr<IAudioSessionManager2> session_mgr;
        if (FAILED(device->Activate(
                __uuidof(IAudioSessionManager2),
                CLSCTX_INPROC_SERVER,
                nullptr,
                &session_mgr)) ||
            !session_mgr) {
            continue;
        }

        ComPtr<IAudioSessionEnumerator> session_enum;
        if (FAILED(session_mgr->GetSessionEnumerator(&session_enum)) || !session_enum) {
            continue;
        }

        int count = 0;
        if (FAILED(session_enum->GetCount(&count)) || count <= 0) {
            continue;
        }

        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(session_enum->GetSession(i, &ctrl)) || !ctrl) {
                continue;
            }

            AudioSessionState state = AudioSessionStateInactive;
            if (FAILED(ctrl->GetState(&state)) || state == AudioSessionStateExpired) {
                continue;
            }

            ComPtr<IAudioSessionControl2> ctrl2;
            ComPtr<ISimpleAudioVolume> simple_vol;
            if (FAILED(ctrl.As(&ctrl2)) || !ctrl2 || FAILED(ctrl.As(&simple_vol)) || !simple_vol) {
                continue;
            }

            LPWSTR raw_session_id = nullptr;
            std::wstring instance_id;
            if (SUCCEEDED(ctrl2->GetSessionInstanceIdentifier(&raw_session_id)) &&
                raw_session_id != nullptr) {
                instance_id.assign(raw_session_id);
                ::CoTaskMemFree(raw_session_id);
            }
            if (instance_id.empty() || !seen_instance_ids.insert(instance_id).second) {
                continue;
            }

            const bool is_system_sounds = (ctrl2->IsSystemSoundsSession() == S_OK);
            if (is_system_sounds && !is_default_device) {
                continue;
            }

            DWORD pid = 0;
            (void)ctrl2->GetProcessId(&pid);
            if (!is_system_sounds && pid != 0 && pid == self_pid) {
                continue;
            }
            const bool is_active = (state == AudioSessionStateActive);

            float scalar_vol = 1.0f;
            BOOL muted = FALSE;
            if (FAILED(simple_vol->GetMasterVolume(&scalar_vol))) {
                scalar_vol = 1.0f;
            }
            if (FAILED(simple_vol->GetMute(&muted))) {
                muted = FALSE;
            }
            const int32_t vol_pct = std::clamp(
                static_cast<int32_t>(std::lround(scalar_vol * 100.0f)), 0, 100);
            const bool is_muted = (muted != FALSE);

            std::wstring exe_path;
            std::wstring display_name;
            if (is_system_sounds) {
                display_name = TrZhEnC(L"系统声音", L"System sounds");
            } else {
                if (pid != 0) {
                    exe_path = QueryProcessExecutablePath(static_cast<uint32_t>(pid));
                }

                LPWSTR raw_display = nullptr;
                if (SUCCEEDED(ctrl->GetDisplayName(&raw_display)) && raw_display != nullptr) {
                    const std::wstring_view trimmed = TrimWideAndQuotes(raw_display);
                    if (!trimmed.empty()) {
                        if (trimmed.front() == L'@') {
                            display_name = ExpandIndirectResourceString(trimmed);
                        } else {
                            display_name.assign(trimmed);
                        }
                    }
                    ::CoTaskMemFree(raw_display);
                }

                if (display_name.empty() && !exe_path.empty()) {
                    auto it = exe_name_cache.find(exe_path);
                    if (it != exe_name_cache.end()) {
                        display_name = it->second;
                    } else {
                        std::wstring friendly = QueryExecutableFriendlyName(exe_path);
                        display_name = friendly;
                        exe_name_cache.emplace(exe_path, std::move(friendly));
                    }
                }

                if (display_name.empty()) {
                    if (pid == 0 && !is_active) {
                        continue;
                    }
                    display_name = TrZhEnC(L"未知应用", L"Unknown app");
                }
            }

            std::wstring session_key;
            if (is_system_sounds) {
                session_key = L"__system_sounds__";
            } else if (!exe_path.empty()) {
                session_key = L"exe:" + ToLowerWide(exe_path);
            } else if (pid != 0) {
                session_key = std::format(L"pid:{}", static_cast<uint32_t>(pid));
            } else {
                session_key = instance_id;
            }

            auto existing_it = key_to_index.find(session_key);
            if (existing_it == key_to_index.end()) {
                AudioAppSessionInfo info{};
                info.session_id = session_key;
                info.process_id = static_cast<uint32_t>(pid);
                info.display_name = std::move(display_name);
                info.exe_path = std::move(exe_path);
                info.volume_percent = vol_pct;
                info.is_muted = is_muted;
                info.is_system_sounds = is_system_sounds;
                info.is_active = is_active;
                key_to_index.emplace(session_key, sessions.size());
                sessions.push_back(std::move(info));
            } else {
                AudioAppSessionInfo& merged = sessions[existing_it->second];
                if (is_active && !merged.is_active) {
                    merged.is_active = true;
                    merged.volume_percent = vol_pct;
                    merged.is_muted = is_muted;
                    if (pid != 0) {
                        merged.process_id = static_cast<uint32_t>(pid);
                    }
                    if (!display_name.empty()) {
                        merged.display_name = std::move(display_name);
                    }
                } else if (merged.process_id == 0 && pid != 0) {
                    merged.process_id = static_cast<uint32_t>(pid);
                }
                if (merged.exe_path.empty() && !exe_path.empty()) {
                    merged.exe_path = std::move(exe_path);
                }
            }

            if (pid != 0) {
                auto& pids = key_to_pids[session_key];
                if (std::find(pids.begin(), pids.end(), pid) == pids.end()) {
                    pids.push_back(pid);
                }
            }

            if (out_groups != nullptr) {
                TrackedSessionGroup& grp = (*out_groups)[session_key];
                grp.is_system_sounds = is_system_sounds;
                if (pid != 0 &&
                    std::find(grp.process_ids.begin(), grp.process_ids.end(), pid) == grp.process_ids.end()) {
                    grp.process_ids.push_back(pid);
                }
                grp.simple_volumes.push_back(std::move(simple_vol));
                ComPtr<IAudioMeterInformation> meter;
                if (SUCCEEDED(ctrl.As(&meter)) && meter) {
                    grp.session_meters.push_back(std::move(meter));
                }
            }
        }
    }

    if (policy_client != nullptr) {
        for (auto& info : sessions) {
            if (info.is_system_sounds) {
                continue;
            }
            auto try_query_pid = [&](DWORD pid) {
                if (pid == 0) {
                    return;
                }
                if (info.assigned_output_device_id.empty()) {
                    info.assigned_output_device_id =
                        policy_client->GetPersistedDefaultEndpoint(pid, eRender);
                }
                if (info.assigned_input_device_id.empty()) {
                    info.assigned_input_device_id =
                        policy_client->GetPersistedDefaultEndpoint(pid, eCapture);
                }
            };
            if (info.process_id != 0) {
                try_query_pid(static_cast<DWORD>(info.process_id));
            }
            if (info.assigned_output_device_id.empty() || info.assigned_input_device_id.empty()) {
                if (auto pit = key_to_pids.find(info.session_id); pit != key_to_pids.end()) {
                    for (DWORD pid : pit->second) {
                        if (pid != static_cast<DWORD>(info.process_id)) {
                            try_query_pid(pid);
                        }
                        if (!info.assigned_output_device_id.empty() &&
                            !info.assigned_input_device_id.empty()) {
                            break;
                        }
                    }
                }
            }
        }
    }

    std::sort(
        sessions.begin(),
        sessions.end(),
        [](const AudioAppSessionInfo& a, const AudioAppSessionInfo& b) {
            if (a.is_system_sounds != b.is_system_sounds) {
                return !a.is_system_sounds;
            }
            const int cmp = ::CompareStringOrdinal(
                a.display_name.c_str(),
                static_cast<int>(a.display_name.size()),
                b.display_name.c_str(),
                static_cast<int>(b.display_name.size()),
                TRUE);
            if (cmp != CSTR_EQUAL) {
                return cmp == CSTR_LESS_THAN;
            }
            return a.session_id < b.session_id;
        });

    return sessions;
}

} // namespace

// ============================================================================
// AudioEndpointService::Impl Definition
// ============================================================================

struct AudioEndpointService::Impl final : public IMMNotificationClient,
                                         public IAudioEndpointVolumeCallback {
    Impl() = default;
    ~Impl() noexcept {
        Shutdown();
    }

    // IUnknown implementation (lifetime managed by AudioEndpointService::Impl)
    ULONG STDMETHODCALLTYPE AddRef() noexcept override {
        return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        return ref_count_.fetch_sub(1, std::memory_order_relaxed) - 1;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        if (::IsEqualIID(riid, __uuidof(IUnknown)) ||
            ::IsEqualIID(riid, __uuidof(IMMNotificationClient))) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        if (::IsEqualIID(riid, __uuidof(IAudioEndpointVolumeCallback))) {
            *ppvObject = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    // IMMNotificationClient callbacks (signal worker thread to avoid RPC re-entrancy deadlock)
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) noexcept override {
        SignalTopologyRebuild();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) noexcept override {
        SignalTopologyRebuild();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) noexcept override {
        SignalTopologyRebuild();
        return S_OK;
    }

    class CaptureVolumeCallback final : public IAudioEndpointVolumeCallback {
    public:
        explicit CaptureVolumeCallback(Impl* owner) noexcept : owner_(owner) {}

        void Detach() noexcept {
            owner_.store(nullptr, std::memory_order_release);
        }

        ULONG STDMETHODCALLTYPE AddRef() noexcept override {
            return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        }

        ULONG STDMETHODCALLTYPE Release() noexcept override {
            const ULONG remaining = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (remaining == 0) {
                delete this;
            }
            return remaining;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) noexcept override {
            if (ppvObject == nullptr) {
                return E_POINTER;
            }
            if (::IsEqualIID(riid, __uuidof(IUnknown)) ||
                ::IsEqualIID(riid, __uuidof(IAudioEndpointVolumeCallback))) {
                *ppvObject = static_cast<IAudioEndpointVolumeCallback*>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA notify) noexcept override {
            if (notify == nullptr) {
                return E_INVALIDARG;
            }
            if (auto* owner = owner_.load(std::memory_order_acquire)) {
                const int32_t vol_pct = std::clamp(
                    static_cast<int32_t>(std::lround(notify->fMasterVolume * 100.0f)), 0, 100);
                owner->OnCaptureVolumeNotify(notify->bMuted != FALSE, vol_pct);
            }
            return S_OK;
        }

    private:
        std::atomic<ULONG> ref_count_{1};
        std::atomic<Impl*> owner_{nullptr};
    };

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(
        EDataFlow flow, ERole role, LPCWSTR) noexcept override {
        if ((flow == eRender && (role == eConsole || role == eMultimedia)) ||
            (flow == eCapture && (role == eConsole || role == eMultimedia || role == eCommunications))) {
            SignalTopologyRebuild();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) noexcept override {
        return S_OK;
    }

    // IAudioEndpointVolumeCallback::OnNotify (drives Mini Volume OSD unless suppressed)
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA notify) noexcept override {
        if (notify == nullptr) {
            return E_INVALIDARG;
        }

        const int32_t new_vol = std::clamp(
            static_cast<int32_t>(std::lround(notify->fMasterVolume * 100.0f)), 0, 100);
        const bool new_mute = (notify->bMuted != FALSE);

        const uint64_t now_tick = ::GetTickCount64();
        const uint64_t last_suppressed =
            last_suppressed_tick_ms_.load(std::memory_order_acquire);
        const bool is_explicit_trigger =
            (::IsEqualGUID(notify->guidEventContext, kTriggerOsdContextGuid) != FALSE);
        const bool is_suppressed_context =
            !is_explicit_trigger &&
            ((::IsEqualGUID(notify->guidEventContext, kSuppressOsdContextGuid) != FALSE) ||
             (last_suppressed != 0 && now_tick >= last_suppressed && (now_tick - last_suppressed) <= 120));

        volume_percent_.store(new_vol, std::memory_order_release);
        is_muted_.store(new_mute, std::memory_order_release);

        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        {
            std::lock_guard lock(state_mutex_);
            const int32_t prev_vol = last_notified_volume_percent_;
            const bool prev_mute = last_notified_muted_;
            last_notified_volume_percent_ = new_vol;
            last_notified_muted_ = new_mute;

            const bool state_changed =
                snapshot_.has_available_endpoint &&
                (new_vol != prev_vol || new_mute != prev_mute || is_explicit_trigger);

            snapshot_.volume_percent = new_vol;
            snapshot_.is_muted = new_mute;
            snapshot_.trigger_osd = !is_suppressed_context && state_changed;
            snap_copy = snapshot_;
            state_cb = state_changed_cb_;
        }

        if (state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
        return S_OK;
    }

    bool Initialize(StateChangedCallback callback) {
        {
            std::lock_guard lock(state_mutex_);
            if (callback) {
                state_changed_cb_ = std::move(callback);
            }
        }

        stop_worker_.store(false, std::memory_order_release);
        rebuild_requested_.store(true, std::memory_order_release);
        trigger_osd_on_rebuild_.store(false, std::memory_order_release);

        // Keep the process-wide MTA alive with zero dedicated thread overhead
        if (mta_cookie_ == nullptr) {
            (void)::CoIncrementMTAUsage(&mta_cookie_);
        }

        work_item_ = ::CreateThreadpoolWork(&Impl::WorkCallback, this, nullptr);
        if (work_item_ == nullptr) {
            if (mta_cookie_ != nullptr) {
                ::CoDecrementMTAUsage(mta_cookie_);
                mta_cookie_ = nullptr;
            }
            return false;
        }

        {
            std::lock_guard timer_lock(peak_timer_mutex_);
            peak_timer_ = ::CreateThreadpoolTimer(&Impl::PeakTimerCallback, this, nullptr);
        }

        ::SubmitThreadpoolWork(work_item_);
        return true;
    }

    void Shutdown() noexcept {
        stop_worker_.store(true, std::memory_order_release);
        peak_metering_active_.store(false, std::memory_order_release);

        PTP_TIMER timer_to_close = nullptr;
        {
            std::lock_guard timer_lock(peak_timer_mutex_);
            timer_to_close = peak_timer_;
            peak_timer_ = nullptr;
            if (timer_to_close != nullptr) {
                ::SetThreadpoolTimer(timer_to_close, nullptr, 0, 0);
            }
        }
        if (timer_to_close != nullptr) {
            ::WaitForThreadpoolTimerCallbacks(timer_to_close, TRUE);
            ::CloseThreadpoolTimer(timer_to_close);
        }

        if (work_item_ != nullptr) {
            ::WaitForThreadpoolWorkCallbacks(work_item_, TRUE);
            ::CloseThreadpoolWork(work_item_);
            work_item_ = nullptr;
        }

        {
            std::lock_guard exec_lock(worker_exec_mutex_);
            ScopedComApartment com_guard;
            DetachEndpointVolumeSafe();
            DetachCaptureEndpointVolumeSafe();
            {
                std::lock_guard grp_lock(session_group_mutex_);
                tracked_session_groups_.clear();
            }
            policy_config_client_.Reset();
            if (enumerator_) {
                (void)enumerator_->UnregisterEndpointNotificationCallback(this);
                enumerator_.Reset();
            }
        }

        if (mta_cookie_ != nullptr) {
            ::CoDecrementMTAUsage(mta_cookie_);
            mta_cookie_ = nullptr;
        }
    }

    void ScheduleWork() noexcept {
        if (!stop_worker_.load(std::memory_order_acquire) && work_item_ != nullptr) {
            ::SubmitThreadpoolWork(work_item_);
        }
    }

    void SignalTopologyRebuild(bool trigger_osd = false) noexcept {
        if (trigger_osd) {
            trigger_osd_on_rebuild_.store(true, std::memory_order_release);
        }
        rebuild_requested_.store(true, std::memory_order_release);
        ScheduleWork();
    }

    static void CALLBACK WorkCallback(PTP_CALLBACK_INSTANCE, PVOID context, PTP_WORK) noexcept {
        if (auto* self = static_cast<Impl*>(context)) {
            self->DrainPendingWork();
        }
    }

    void DrainPendingWork() noexcept {
        if (stop_worker_.load(std::memory_order_acquire)) {
            return;
        }

        std::lock_guard exec_lock(worker_exec_mutex_);
        if (stop_worker_.load(std::memory_order_acquire)) {
            return;
        }

        ScopedComApartment com_guard;

        if (!enumerator_) {
            if (SUCCEEDED(::CoCreateInstance(
                    __uuidof(MMDeviceEnumerator),
                    nullptr,
                    CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(&enumerator_))) &&
                enumerator_) {
                (void)enumerator_->RegisterEndpointNotificationCallback(this);
            }
        }

        while (!stop_worker_.load(std::memory_order_acquire)) {
            bool do_rebuild = false;
            bool do_set_vol = false;
            int32_t target_vol = 0;
            bool vol_suppress_osd = true;
            bool do_set_mute = false;
            bool target_mute = false;
            bool mute_suppress_osd = true;
            bool do_set_mic_mute = false;
            bool target_mic_mute = false;
            bool do_set_mic_vol = false;
            int32_t target_mic_vol = 100;
            bool do_refresh_sessions = false;
            bool do_reset_all_apps = false;
            std::wstring switch_dev_id;
            std::wstring switch_capture_dev_id;
            std::unordered_map<std::wstring, int32_t> session_vols;
            std::unordered_map<std::wstring, bool> session_mutes;
            std::unordered_set<std::wstring> session_toggles;
            std::unordered_map<std::wstring, std::wstring> app_output_devices;
            std::unordered_map<std::wstring, std::wstring> app_input_devices;

            {
                std::lock_guard lock(worker_mutex_);
                do_rebuild = rebuild_requested_.exchange(false, std::memory_order_acq_rel);
                do_refresh_sessions =
                    refresh_sessions_requested_.exchange(false, std::memory_order_acq_rel);
                do_reset_all_apps =
                    reset_all_apps_requested_.exchange(false, std::memory_order_acq_rel);
                if (has_pending_volume_) {
                    do_set_vol = true;
                    target_vol = pending_volume_percent_;
                    vol_suppress_osd = pending_volume_suppress_osd_;
                    has_pending_volume_ = false;
                }
                if (has_pending_mute_) {
                    do_set_mute = true;
                    target_mute = pending_mute_;
                    mute_suppress_osd = pending_mute_suppress_osd_;
                    has_pending_mute_ = false;
                }
                if (has_pending_mic_mute_) {
                    do_set_mic_mute = true;
                    target_mic_mute = pending_mic_mute_;
                    has_pending_mic_mute_ = false;
                }
                if (has_pending_mic_volume_) {
                    do_set_mic_vol = true;
                    target_mic_vol = pending_mic_volume_;
                    has_pending_mic_volume_ = false;
                }
                if (!pending_default_device_id_.empty()) {
                    switch_dev_id = std::move(pending_default_device_id_);
                    pending_default_device_id_.clear();
                }
                if (!pending_default_capture_device_id_.empty()) {
                    switch_capture_dev_id = std::move(pending_default_capture_device_id_);
                    pending_default_capture_device_id_.clear();
                }
                if (!pending_session_volumes_.empty()) {
                    session_vols = std::move(pending_session_volumes_);
                    pending_session_volumes_.clear();
                }
                if (!pending_session_mutes_.empty()) {
                    session_mutes = std::move(pending_session_mutes_);
                    pending_session_mutes_.clear();
                }
                if (!pending_session_mute_toggles_.empty()) {
                    session_toggles = std::move(pending_session_mute_toggles_);
                    pending_session_mute_toggles_.clear();
                }
                if (!pending_app_output_devices_.empty()) {
                    app_output_devices = std::move(pending_app_output_devices_);
                    pending_app_output_devices_.clear();
                }
                if (!pending_app_input_devices_.empty()) {
                    app_input_devices = std::move(pending_app_input_devices_);
                    pending_app_input_devices_.clear();
                }
            }

            if (!do_rebuild && !do_set_vol && !do_set_mute && !do_set_mic_mute && !do_set_mic_vol &&
                switch_dev_id.empty() && switch_capture_dev_id.empty() && !do_refresh_sessions &&
                !do_reset_all_apps && session_vols.empty() && session_mutes.empty() &&
                session_toggles.empty() && app_output_devices.empty() && app_input_devices.empty()) {
                break;
            }

            if (!switch_dev_id.empty()) {
                ApplyDefaultEndpointOnMta(switch_dev_id);
                do_rebuild = true;
            }
            if (!switch_capture_dev_id.empty()) {
                ApplyDefaultEndpointOnMta(switch_capture_dev_id);
                do_rebuild = true;
            }

            if (do_rebuild) {
                const bool want_osd =
                    trigger_osd_on_rebuild_.exchange(false, std::memory_order_acq_rel);
                RebuildEndpointAndDevices(enumerator_.Get(), want_osd);
                if (peak_metering_active_.load(std::memory_order_acquire)) {
                    do_refresh_sessions = true;
                }
            }

            if (do_set_mute) {
                ApplyMuteOnMta(target_mute, mute_suppress_osd);
            }
            if (do_set_vol) {
                ApplyVolumeOnMta(target_vol, vol_suppress_osd);
            }
            if (do_set_mic_mute) {
                ApplyMicMuteOnMta(target_mic_mute);
            }
            if (do_set_mic_vol) {
                ApplyMicVolumeOnMta(target_mic_vol);
            }
            if (do_reset_all_apps) {
                ResetAllAppAudioPreferencesOnMta(enumerator_.Get());
                do_refresh_sessions = true;
            } else {
                if (!session_vols.empty() || !session_mutes.empty() || !session_toggles.empty()) {
                    const bool toggled = ApplyAppSessionChangesOnMta(
                        enumerator_.Get(), session_vols, session_mutes, session_toggles);
                    if (toggled) {
                        do_refresh_sessions = true;
                    }
                }
                if (!app_output_devices.empty() || !app_input_devices.empty()) {
                    ApplyAppDeviceRoutingOnMta(
                        enumerator_.Get(), app_output_devices, app_input_devices);
                    do_refresh_sessions = true;
                }
            }
            if (do_refresh_sessions) {
                RefreshAndNotifyAppSessionsOnMta(enumerator_.Get());
            }
        }
    }

    void DetachEndpointVolumeSafe() noexcept {
        ComPtr<IAudioEndpointVolume> old_vol;
        ComPtr<IAudioMeterInformation> old_meter;
        {
            std::lock_guard lock(endpoint_mutex_);
            old_vol = std::move(endpoint_volume_);
            old_meter = std::move(render_meter_);
        }
        old_meter.Reset();
        if (old_vol) {
            (void)old_vol->UnregisterControlChangeNotify(this);
            old_vol.Reset();
        }
    }

    void DetachCaptureEndpointVolumeSafe() noexcept {
        ComPtr<IAudioEndpointVolume> old_vol;
        ComPtr<IAudioMeterInformation> old_meter;
        ComPtr<CaptureVolumeCallback> old_cb;
        {
            std::lock_guard lock(endpoint_mutex_);
            old_vol = std::move(capture_endpoint_volume_);
            old_meter = std::move(capture_meter_);
            old_cb = std::move(capture_volume_cb_);
        }
        old_meter.Reset();
        if (old_cb) {
            old_cb->Detach();
        }
        if (old_vol) {
            if (old_cb) {
                (void)old_vol->UnregisterControlChangeNotify(old_cb.Get());
            }
            old_vol.Reset();
        }
        old_cb.Reset();
    }

    void OnCaptureVolumeNotify(bool new_mic_muted, int32_t new_mic_volume_percent) noexcept {
        const int32_t clamped_vol = std::clamp(new_mic_volume_percent, 0, 100);
        is_mic_muted_.store(new_mic_muted, std::memory_order_release);
        mic_volume_percent_.store(clamped_vol, std::memory_order_release);

        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        bool should_notify = false;
        {
            std::lock_guard lock(state_mutex_);
            if (snapshot_.has_capture_endpoint &&
                (snapshot_.is_mic_muted != new_mic_muted ||
                 snapshot_.mic_volume_percent != clamped_vol)) {
                snapshot_.is_mic_muted = new_mic_muted;
                snapshot_.mic_volume_percent = clamped_vol;
                snapshot_.trigger_osd = false;
                snap_copy = snapshot_;
                state_cb = state_changed_cb_;
                should_notify = true;
            }
        }

        if (should_notify && state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
    }

    void RebuildEndpointAndDevices(IMMDeviceEnumerator* enumerator, bool trigger_osd) noexcept {
        AudioEndpointSnapshot new_snap{};
        new_snap.trigger_osd = trigger_osd;

        if (enumerator == nullptr) {
            DetachEndpointVolumeSafe();
            DetachCaptureEndpointVolumeSafe();
            has_endpoint_.store(false, std::memory_order_release);
            has_capture_endpoint_.store(false, std::memory_order_release);
            is_mic_muted_.store(false, std::memory_order_release);
            mic_volume_percent_.store(100, std::memory_order_release);
            UpdateSnapshotAndNotify(std::move(new_snap), true);
            return;
        }

        // 1. Query default audio output endpoint (eRender, eMultimedia / eConsole)
        ComPtr<IMMDevice> default_device;
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &default_device);
        if (FAILED(hr) || !default_device) {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &default_device);
        }

        DetachEndpointVolumeSafe();

        ComPtr<IAudioEndpointVolume> ep_vol_to_attach;
        ComPtr<IAudioMeterInformation> render_meter_to_attach;
        if (SUCCEEDED(hr) && default_device) {
            new_snap.active_device_id = QueryDeviceId(default_device.Get());
            new_snap.active_device_name = QueryDeviceFriendlyName(default_device.Get());

            ComPtr<IAudioEndpointVolume> ep_vol;
            if (SUCCEEDED(default_device->Activate(
                    __uuidof(IAudioEndpointVolume),
                    CLSCTX_INPROC_SERVER,
                    nullptr,
                    &ep_vol)) &&
                ep_vol) {
                float scalar_vol = 0.0f;
                BOOL muted = FALSE;
                if (SUCCEEDED(ep_vol->GetMasterVolumeLevelScalar(&scalar_vol)) &&
                    SUCCEEDED(ep_vol->GetMute(&muted))) {
                    new_snap.has_available_endpoint = true;
                    new_snap.volume_percent = std::clamp(
                        static_cast<int32_t>(std::lround(scalar_vol * 100.0f)), 0, 100);
                    new_snap.is_muted = (muted != FALSE);
                    ep_vol_to_attach = std::move(ep_vol);
                }
            }
            (void)default_device->Activate(
                __uuidof(IAudioMeterInformation),
                CLSCTX_INPROC_SERVER,
                nullptr,
                &render_meter_to_attach);
        }

        // 2. Query default audio capture endpoint (eCapture, eConsole / eMultimedia / eCommunications)
        ComPtr<IMMDevice> default_capture;
        HRESULT cap_hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &default_capture);
        if (FAILED(cap_hr) || !default_capture) {
            cap_hr = enumerator->GetDefaultAudioEndpoint(eCapture, eMultimedia, &default_capture);
        }
        if (FAILED(cap_hr) || !default_capture) {
            cap_hr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &default_capture);
        }

        DetachCaptureEndpointVolumeSafe();

        ComPtr<IAudioEndpointVolume> cap_vol_to_attach;
        ComPtr<IAudioMeterInformation> capture_meter_to_attach;
        if (SUCCEEDED(cap_hr) && default_capture) {
            new_snap.active_capture_device_id = QueryDeviceId(default_capture.Get());
            new_snap.active_capture_device_name = QueryDeviceFriendlyName(default_capture.Get());

            ComPtr<IAudioEndpointVolume> cap_vol;
            if (SUCCEEDED(default_capture->Activate(
                    __uuidof(IAudioEndpointVolume),
                    CLSCTX_INPROC_SERVER,
                    nullptr,
                    &cap_vol)) &&
                cap_vol) {
                BOOL mic_muted = FALSE;
                if (SUCCEEDED(cap_vol->GetMute(&mic_muted))) {
                    new_snap.has_capture_endpoint = true;
                    new_snap.is_mic_muted = (mic_muted != FALSE);
                    float mic_scalar = 1.0f;
                    if (SUCCEEDED(cap_vol->GetMasterVolumeLevelScalar(&mic_scalar))) {
                        new_snap.mic_volume_percent = std::clamp(
                            static_cast<int32_t>(std::lround(mic_scalar * 100.0f)), 0, 100);
                    } else {
                        new_snap.mic_volume_percent = 100;
                    }
                    cap_vol_to_attach = std::move(cap_vol);
                }
            }
            (void)default_capture->Activate(
                __uuidof(IAudioMeterInformation),
                CLSCTX_INPROC_SERVER,
                nullptr,
                &capture_meter_to_attach);
        }

        // 3. Enumerate all active render endpoints
        ComPtr<IMMDeviceCollection> collection;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) &&
            collection) {
            UINT count = 0;
            if (SUCCEEDED(collection->GetCount(&count))) {
                new_snap.output_devices.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(collection->Item(i, &dev)) && dev) {
                        AudioDeviceInfo info{};
                        info.id = QueryDeviceId(dev.Get());
                        info.friendly_name = QueryDeviceFriendlyName(dev.Get());
                        info.is_default =
                            (!new_snap.active_device_id.empty() && info.id == new_snap.active_device_id);
                        if (!info.id.empty()) {
                            new_snap.output_devices.push_back(std::move(info));
                        }
                    }
                }
            }
        }

        // 4. Enumerate all active capture endpoints
        ComPtr<IMMDeviceCollection> cap_collection;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &cap_collection)) &&
            cap_collection) {
            UINT count = 0;
            if (SUCCEEDED(cap_collection->GetCount(&count))) {
                new_snap.input_devices.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    ComPtr<IMMDevice> dev;
                    if (SUCCEEDED(cap_collection->Item(i, &dev)) && dev) {
                        AudioDeviceInfo info{};
                        info.id = QueryDeviceId(dev.Get());
                        info.friendly_name = QueryDeviceFriendlyName(dev.Get());
                        info.is_default =
                            (!new_snap.active_capture_device_id.empty() &&
                             info.id == new_snap.active_capture_device_id);
                        if (!info.id.empty()) {
                            new_snap.input_devices.push_back(std::move(info));
                        }
                    }
                }
            }
        }

        has_endpoint_.store(new_snap.has_available_endpoint, std::memory_order_release);
        volume_percent_.store(new_snap.volume_percent, std::memory_order_release);
        is_muted_.store(new_snap.is_muted, std::memory_order_release);
        has_capture_endpoint_.store(new_snap.has_capture_endpoint, std::memory_order_release);
        is_mic_muted_.store(new_snap.is_mic_muted, std::memory_order_release);
        mic_volume_percent_.store(new_snap.mic_volume_percent, std::memory_order_release);

        // Seed baseline snapshot & last_notified_* BEFORE RegisterControlChangeNotify so any
        // immediate CoreAudio callback during attach/device-switch never pops up a spurious OSD.
        UpdateSnapshotAndNotify(std::move(new_snap), true);

        if (ep_vol_to_attach || render_meter_to_attach) {
            if (ep_vol_to_attach) {
                (void)ep_vol_to_attach->RegisterControlChangeNotify(this);
            }
            std::lock_guard ep_lock(endpoint_mutex_);
            endpoint_volume_ = std::move(ep_vol_to_attach);
            render_meter_ = std::move(render_meter_to_attach);
        }

        if (cap_vol_to_attach || capture_meter_to_attach) {
            ComPtr<CaptureVolumeCallback> cap_cb;
            if (cap_vol_to_attach) {
                cap_cb.Attach(new (std::nothrow) CaptureVolumeCallback(this));
                if (cap_cb) {
                    (void)cap_vol_to_attach->RegisterControlChangeNotify(cap_cb.Get());
                }
            }
            std::lock_guard ep_lock(endpoint_mutex_);
            capture_endpoint_volume_ = std::move(cap_vol_to_attach);
            capture_meter_ = std::move(capture_meter_to_attach);
            capture_volume_cb_ = std::move(cap_cb);
        }
    }

    void UpdateSnapshotAndNotify(AudioEndpointSnapshot&& new_snap, bool notify_devices) noexcept {
        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        DevicesChangedCallback devices_cb;
        {
            std::lock_guard lock(state_mutex_);
            last_notified_volume_percent_ = new_snap.volume_percent;
            last_notified_muted_ = new_snap.is_muted;
            snapshot_ = std::move(new_snap);
            snap_copy = snapshot_;
            state_cb = state_changed_cb_;
            if (notify_devices) {
                devices_cb = devices_changed_cb_;
            }
        }

        if (state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
        if (devices_cb) {
            try {
                devices_cb(snap_copy.output_devices);
            } catch (...) {
            }
        }
    }

    void ApplyVolumeOnMta(int32_t clamped_vol, bool suppress_osd) noexcept {
        const float scalar = static_cast<float>(clamped_vol) / 100.0f;
        ComPtr<IAudioEndpointVolume> ep_vol;
        {
            std::lock_guard ep_lock(endpoint_mutex_);
            ep_vol = endpoint_volume_;
        }
        if (!ep_vol) {
            return;
        }
        const GUID* ctx_guid =
            suppress_osd ? &kSuppressOsdContextGuid : &kTriggerOsdContextGuid;
        const HRESULT hr = ep_vol->SetMasterVolumeLevelScalar(scalar, ctx_guid);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == E_NOTFOUND) {
            DetachEndpointVolumeSafe();
            SignalTopologyRebuild(false);
        }
    }

    void ApplyMuteOnMta(bool muted, bool suppress_osd) noexcept {
        ComPtr<IAudioEndpointVolume> ep_vol;
        {
            std::lock_guard ep_lock(endpoint_mutex_);
            ep_vol = endpoint_volume_;
        }
        if (!ep_vol) {
            return;
        }
        const GUID* ctx_guid =
            suppress_osd ? &kSuppressOsdContextGuid : &kTriggerOsdContextGuid;
        const HRESULT hr = ep_vol->SetMute(muted ? TRUE : FALSE, ctx_guid);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == E_NOTFOUND) {
            DetachEndpointVolumeSafe();
            SignalTopologyRebuild(false);
        }
    }

    void ApplyDefaultEndpointOnMta(const std::wstring& id_str) noexcept {
        ComPtr<IPolicyConfig> policy_config;
        HRESULT hr = ::CoCreateInstance(
            kClsidPolicyConfigClient,
            nullptr,
            CLSCTX_ALL,
            kIidPolicyConfig,
            reinterpret_cast<void**>(policy_config.GetAddressOf()));
        if (FAILED(hr) || !policy_config) {
            hr = ::CoCreateInstance(
                kClsidPolicyConfigClient,
                nullptr,
                CLSCTX_ALL,
                kIidPolicyConfigVista,
                reinterpret_cast<void**>(policy_config.GetAddressOf()));
        }
        if (FAILED(hr) || !policy_config) {
            return;
        }

        (void)policy_config->SetDefaultEndpoint(id_str.c_str(), eConsole);
        (void)policy_config->SetDefaultEndpoint(id_str.c_str(), eMultimedia);
        (void)policy_config->SetDefaultEndpoint(id_str.c_str(), eCommunications);
    }

    bool SetVolumePercentInternal(int32_t volume_percent, bool suppress_osd) noexcept {
        if (!has_endpoint_.load(std::memory_order_acquire)) {
            return false;
        }
        const int32_t clamped = std::clamp(volume_percent, 0, 100);
        if (suppress_osd) {
            last_suppressed_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        } else {
            last_suppressed_tick_ms_.store(0, std::memory_order_release);
        }
        volume_percent_.store(clamped, std::memory_order_release);
        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        {
            std::lock_guard s_lock(state_mutex_);
            snapshot_.volume_percent = clamped;
            if (!suppress_osd) {
                last_notified_volume_percent_ = clamped;
                snapshot_.trigger_osd = snapshot_.has_available_endpoint;
                snap_copy = snapshot_;
                state_cb = state_changed_cb_;
            }
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_volume_percent_ = clamped;
            pending_volume_suppress_osd_ = suppress_osd;
            has_pending_volume_ = true;
        }
        ScheduleWork();
        if (!suppress_osd && state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
        return true;
    }

    bool SetMutedInternal(bool muted, bool suppress_osd) noexcept {
        if (!has_endpoint_.load(std::memory_order_acquire)) {
            return false;
        }
        if (suppress_osd) {
            last_suppressed_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        } else {
            last_suppressed_tick_ms_.store(0, std::memory_order_release);
        }
        is_muted_.store(muted, std::memory_order_release);
        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        {
            std::lock_guard s_lock(state_mutex_);
            snapshot_.is_muted = muted;
            if (!suppress_osd) {
                last_notified_muted_ = muted;
                snapshot_.trigger_osd = snapshot_.has_available_endpoint;
                snap_copy = snapshot_;
                state_cb = state_changed_cb_;
            }
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_mute_ = muted;
            pending_mute_suppress_osd_ = suppress_osd;
            has_pending_mute_ = true;
        }
        ScheduleWork();
        if (!suppress_osd && state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
        return true;
    }

    void ApplyMicMuteOnMta(bool muted) noexcept {
        ComPtr<IAudioEndpointVolume> cap_vol;
        {
            std::lock_guard ep_lock(endpoint_mutex_);
            cap_vol = capture_endpoint_volume_;
        }
        if (!cap_vol) {
            return;
        }
        const HRESULT hr = cap_vol->SetMute(muted ? TRUE : FALSE, &kSuppressOsdContextGuid);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == E_NOTFOUND) {
            DetachCaptureEndpointVolumeSafe();
            SignalTopologyRebuild(false);
        } else if (FAILED(hr)) {
            BOOL actual = FALSE;
            if (SUCCEEDED(cap_vol->GetMute(&actual))) {
                int32_t actual_vol = mic_volume_percent_.load(std::memory_order_acquire);
                float actual_scalar = 1.0f;
                if (SUCCEEDED(cap_vol->GetMasterVolumeLevelScalar(&actual_scalar))) {
                    actual_vol = std::clamp(
                        static_cast<int32_t>(std::lround(actual_scalar * 100.0f)), 0, 100);
                }
                OnCaptureVolumeNotify(actual != FALSE, actual_vol);
            }
        }
    }

    void ApplyMicVolumeOnMta(int32_t clamped_vol) noexcept {
        const float scalar = static_cast<float>(clamped_vol) / 100.0f;
        ComPtr<IAudioEndpointVolume> cap_vol;
        {
            std::lock_guard ep_lock(endpoint_mutex_);
            cap_vol = capture_endpoint_volume_;
        }
        if (!cap_vol) {
            return;
        }
        const HRESULT hr = cap_vol->SetMasterVolumeLevelScalar(scalar, &kSuppressOsdContextGuid);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == E_NOTFOUND) {
            DetachCaptureEndpointVolumeSafe();
            SignalTopologyRebuild(false);
        } else if (FAILED(hr)) {
            float actual_scalar = 1.0f;
            if (SUCCEEDED(cap_vol->GetMasterVolumeLevelScalar(&actual_scalar))) {
                bool muted = is_mic_muted_.load(std::memory_order_acquire);
                BOOL actual_mute = FALSE;
                if (SUCCEEDED(cap_vol->GetMute(&actual_mute))) {
                    muted = (actual_mute != FALSE);
                }
                const int32_t actual_vol = std::clamp(
                    static_cast<int32_t>(std::lround(actual_scalar * 100.0f)), 0, 100);
                OnCaptureVolumeNotify(muted, actual_vol);
            }
        }
    }

    bool ApplyAppSessionChangesOnMta(
        IMMDeviceEnumerator* enumerator,
        const std::unordered_map<std::wstring, int32_t>& vols,
        const std::unordered_map<std::wstring, bool>& mutes,
        const std::unordered_set<std::wstring>& toggles) noexcept {
        if (enumerator == nullptr) {
            return false;
        }

        auto ensure_groups_have_keys = [&]() {
            bool missing = false;
            {
                std::lock_guard grp_lock(session_group_mutex_);
                if (tracked_session_groups_.empty()) {
                    missing = true;
                } else {
                    for (const auto& entry : vols) {
                        if (tracked_session_groups_.find(entry.first) == tracked_session_groups_.end()) {
                            missing = true;
                            break;
                        }
                    }
                    if (!missing) {
                        for (const auto& entry : mutes) {
                            if (tracked_session_groups_.find(entry.first) == tracked_session_groups_.end()) {
                                missing = true;
                                break;
                            }
                        }
                    }
                    if (!missing) {
                        for (const auto& k : toggles) {
                            if (tracked_session_groups_.find(k) == tracked_session_groups_.end()) {
                                missing = true;
                                break;
                            }
                        }
                    }
                }
            }
            if (missing) {
                std::unordered_map<std::wstring, TrackedSessionGroup> rebuilt;
                (void)EnumerateAppSessionsWithEnumerator(
                    enumerator, &policy_config_client_, &rebuilt);
                std::lock_guard grp_lock(session_group_mutex_);
                tracked_session_groups_ = std::move(rebuilt);
            }
        };

        ensure_groups_have_keys();

        std::unordered_map<std::wstring, std::vector<ComPtr<ISimpleAudioVolume>>> target_vols;
        {
            std::lock_guard grp_lock(session_group_mutex_);
            auto collect_key = [&](const std::wstring& key) {
                if (target_vols.find(key) != target_vols.end()) {
                    return;
                }
                if (auto it = tracked_session_groups_.find(key);
                    it != tracked_session_groups_.end() && !it->second.simple_volumes.empty()) {
                    target_vols.emplace(key, it->second.simple_volumes);
                }
            };
            for (const auto& entry : vols) {
                collect_key(entry.first);
            }
            for (const auto& entry : mutes) {
                collect_key(entry.first);
            }
            for (const auto& k : toggles) {
                collect_key(k);
            }
        }

        bool need_refresh = false;
        for (const auto& [sid, vol_ptrs] : target_vols) {
            const auto vol_it = vols.find(sid);
            const auto mute_it = mutes.find(sid);
            const bool want_toggle = (toggles.find(sid) != toggles.end());

            std::optional<BOOL> toggle_target_mute;
            if (mute_it == mutes.end() && want_toggle) {
                for (const auto& sv : vol_ptrs) {
                    BOOL cur_muted = FALSE;
                    if (sv && SUCCEEDED(sv->GetMute(&cur_muted))) {
                        toggle_target_mute = (cur_muted != FALSE) ? FALSE : TRUE;
                        break;
                    }
                }
            }

            for (const auto& sv : vol_ptrs) {
                if (!sv) {
                    continue;
                }
                if (mute_it != mutes.end()) {
                    (void)sv->SetMute(mute_it->second ? TRUE : FALSE, nullptr);
                } else if (toggle_target_mute.has_value()) {
                    (void)sv->SetMute(*toggle_target_mute, nullptr);
                    need_refresh = true;
                }

                if (vol_it != vols.end()) {
                    const float scalar =
                        static_cast<float>(std::clamp(vol_it->second, 0, 100)) / 100.0f;
                    (void)sv->SetMasterVolume(scalar, nullptr);
                }
            }
        }
        return need_refresh;
    }

    void ApplyAppDeviceRoutingOnMta(
        IMMDeviceEnumerator* enumerator,
        const std::unordered_map<std::wstring, std::wstring>& output_devices,
        const std::unordered_map<std::wstring, std::wstring>& input_devices) noexcept {
        if (enumerator == nullptr) {
            return;
        }
        bool need_build = false;
        {
            std::lock_guard grp_lock(session_group_mutex_);
            need_build = tracked_session_groups_.empty();
        }
        auto rebuild_groups = [&]() {
            std::unordered_map<std::wstring, TrackedSessionGroup> rebuilt;
            (void)EnumerateAppSessionsWithEnumerator(
                enumerator, &policy_config_client_, &rebuilt);
            std::lock_guard grp_lock(session_group_mutex_);
            tracked_session_groups_ = std::move(rebuilt);
        };

        bool rebuilt_once = false;
        if (need_build) {
            rebuild_groups();
            rebuilt_once = true;
        }

        auto resolve_pids = [&](const std::wstring& session_key) -> std::vector<DWORD> {
            std::vector<DWORD> pids;
            {
                std::lock_guard grp_lock(session_group_mutex_);
                if (auto it = tracked_session_groups_.find(session_key);
                    it != tracked_session_groups_.end() && !it->second.is_system_sounds) {
                    pids = it->second.process_ids;
                }
            }
            if (pids.empty()) {
                std::lock_guard s_lock(state_mutex_);
                for (const auto& s : cached_app_sessions_) {
                    if (s.session_id == session_key && !s.is_system_sounds && s.process_id != 0) {
                        pids.push_back(static_cast<DWORD>(s.process_id));
                        break;
                    }
                }
            }
            return pids;
        };

        auto apply_route = [&](const std::wstring& session_key, EDataFlow flow, const std::wstring& mm_device_id) {
            auto try_apply = [&]() -> bool {
                bool any_ok = false;
                for (DWORD pid : resolve_pids(session_key)) {
                    if (policy_config_client_.SetPersistedDefaultEndpoint(pid, flow, mm_device_id)) {
                        any_ok = true;
                    }
                }
                return any_ok;
            };
            if (!try_apply() && !rebuilt_once) {
                rebuild_groups();
                rebuilt_once = true;
                (void)try_apply();
            }
        };

        for (const auto& [session_key, mm_device_id] : output_devices) {
            apply_route(session_key, eRender, mm_device_id);
        }
        for (const auto& [session_key, mm_device_id] : input_devices) {
            apply_route(session_key, eCapture, mm_device_id);
        }
    }

    void ResetAllAppAudioPreferencesOnMta(IMMDeviceEnumerator* enumerator) noexcept {
        if (enumerator != nullptr) {
            std::unordered_map<std::wstring, TrackedSessionGroup> groups;
            (void)EnumerateAppSessionsWithEnumerator(enumerator, nullptr, &groups);
            for (auto& entry : groups) {
                for (auto& sv : entry.second.simple_volumes) {
                    if (sv) {
                        (void)sv->SetMasterVolume(1.0f, nullptr);
                        (void)sv->SetMute(FALSE, nullptr);
                    }
                }
            }
        }
        policy_config_client_.ClearAllPersistedEndpoints();
    }

    void RefreshAndNotifyAppSessionsOnMta(IMMDeviceEnumerator* enumerator) noexcept {
        std::unordered_map<std::wstring, TrackedSessionGroup> new_groups;
        std::vector<AudioAppSessionInfo> sessions = EnumerateAppSessionsWithEnumerator(
            enumerator, &policy_config_client_, &new_groups);
        {
            std::lock_guard grp_lock(session_group_mutex_);
            tracked_session_groups_ = std::move(new_groups);
        }
        std::vector<AudioAppSessionInfo> sessions_copy;
        AppSessionsChangedCallback sessions_cb;
        {
            std::lock_guard lock(state_mutex_);
            cached_app_sessions_ = std::move(sessions);
            sessions_copy = cached_app_sessions_;
            sessions_cb = app_sessions_changed_cb_;
        }
        if (sessions_cb) {
            try {
                sessions_cb(sessions_copy);
            } catch (...) {
            }
        }
    }

    static void CALLBACK PeakTimerCallback(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) noexcept {
        if (auto* self = static_cast<Impl*>(context)) {
            self->OnPeakTimerTick();
        }
    }

    void OnPeakTimerTick() noexcept {
        if (!peak_metering_active_.load(std::memory_order_acquire) ||
            stop_worker_.load(std::memory_order_acquire)) {
            return;
        }

        PeakMetersChangedCallback peak_cb;
        {
            std::lock_guard lock(state_mutex_);
            peak_cb = peak_meters_changed_cb_;
        }
        if (!peak_cb) {
            return;
        }

        ScopedComApartment com_guard;

        ComPtr<IAudioMeterInformation> render_meter;
        ComPtr<IAudioMeterInformation> capture_meter;
        {
            std::lock_guard ep_lock(endpoint_mutex_);
            render_meter = render_meter_;
            capture_meter = capture_meter_;
        }

        std::vector<std::pair<std::wstring, std::vector<ComPtr<IAudioMeterInformation>>>> session_meter_list;
        {
            std::lock_guard grp_lock(session_group_mutex_);
            session_meter_list.reserve(tracked_session_groups_.size());
            for (const auto& [key, grp] : tracked_session_groups_) {
                if (!grp.session_meters.empty()) {
                    session_meter_list.emplace_back(key, grp.session_meters);
                }
            }
        }

        AudioPeakMeterSnapshot snap{};
        if (render_meter && !is_muted_.load(std::memory_order_acquire)) {
            float p = 0.0f;
            if (SUCCEEDED(render_meter->GetPeakValue(&p)) && std::isfinite(p)) {
                snap.output_peak = std::clamp(p, 0.0f, 1.0f);
            }
        }
        if (capture_meter && !is_mic_muted_.load(std::memory_order_acquire)) {
            float p = 0.0f;
            if (SUCCEEDED(capture_meter->GetPeakValue(&p)) && std::isfinite(p)) {
                snap.capture_peak = std::clamp(p, 0.0f, 1.0f);
            }
        }

        snap.session_peaks.reserve(session_meter_list.size());
        for (const auto& [key, meters] : session_meter_list) {
            float max_peak = 0.0f;
            for (const auto& m : meters) {
                if (!m) {
                    continue;
                }
                float p = 0.0f;
                if (SUCCEEDED(m->GetPeakValue(&p)) && std::isfinite(p)) {
                    max_peak = (std::max)(max_peak, std::clamp(p, 0.0f, 1.0f));
                }
            }
            snap.session_peaks.emplace(key, max_peak);
        }

        if (!peak_metering_active_.load(std::memory_order_acquire) ||
            stop_worker_.load(std::memory_order_acquire)) {
            return;
        }
        try {
            peak_cb(snap);
        } catch (...) {
        }
    }

    void SetPeakMeteringActiveInternal(bool active) noexcept {
        if (stop_worker_.load(std::memory_order_acquire)) {
            active = false;
        }
        const bool prev = peak_metering_active_.exchange(active, std::memory_order_acq_rel);
        std::lock_guard timer_lock(peak_timer_mutex_);
        if (peak_timer_ == nullptr) {
            return;
        }
        if (active) {
            if (!prev) {
                FILETIME due_time{};
                const int64_t rel_100ns = -16LL * 10000LL;
                due_time.dwLowDateTime = static_cast<DWORD>(rel_100ns & 0xFFFFFFFFULL);
                due_time.dwHighDateTime =
                    static_cast<DWORD>((static_cast<uint64_t>(rel_100ns) >> 32) & 0xFFFFFFFFULL);
                ::SetThreadpoolTimer(peak_timer_, &due_time, 33u, 8u);
                RefreshAppSessionsAsyncInternal();
            }
        } else {
            ::SetThreadpoolTimer(peak_timer_, nullptr, 0, 0);
        }
    }

    bool SetMicMutedInternal(bool muted) noexcept {
        if (!has_capture_endpoint_.load(std::memory_order_acquire)) {
            return false;
        }
        is_mic_muted_.store(muted, std::memory_order_release);

        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        {
            std::lock_guard s_lock(state_mutex_);
            snapshot_.is_mic_muted = muted;
            snapshot_.trigger_osd = false;
            snap_copy = snapshot_;
            state_cb = state_changed_cb_;
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_mic_mute_ = muted;
            has_pending_mic_mute_ = true;
        }
        ScheduleWork();
        if (state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
        return true;
    }

    void SetMicVolumePercentInternal(int32_t volume_percent) noexcept {
        if (!has_capture_endpoint_.load(std::memory_order_acquire)) {
            return;
        }
        const int32_t clamped = std::clamp(volume_percent, 0, 100);
        mic_volume_percent_.store(clamped, std::memory_order_release);

        AudioEndpointSnapshot snap_copy;
        StateChangedCallback state_cb;
        {
            std::lock_guard s_lock(state_mutex_);
            snapshot_.mic_volume_percent = clamped;
            snapshot_.trigger_osd = false;
            snap_copy = snapshot_;
            state_cb = state_changed_cb_;
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_mic_volume_ = clamped;
            has_pending_mic_volume_ = true;
        }
        ScheduleWork();
        if (state_cb) {
            try {
                state_cb(snap_copy);
            } catch (...) {
            }
        }
    }

    [[nodiscard]] std::vector<AudioAppSessionInfo> EnumerateAppSessionsSync() const noexcept {
        ScopedComApartment com_guard;
        ComPtr<IMMDeviceEnumerator> local_enum;
        if (FAILED(::CoCreateInstance(
                __uuidof(MMDeviceEnumerator),
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&local_enum))) ||
            !local_enum) {
            return {};
        }

        AudioPolicyConfigClient local_policy;
        std::vector<AudioAppSessionInfo> sessions =
            EnumerateAppSessionsWithEnumerator(local_enum.Get(), &local_policy, nullptr);
        {
            std::lock_guard lock(state_mutex_);
            cached_app_sessions_ = sessions;
        }
        return sessions;
    }

    void RefreshAppSessionsAsyncInternal() noexcept {
        refresh_sessions_requested_.store(true, std::memory_order_release);
        ScheduleWork();
    }

    void SetAppSessionVolumePercentInternal(
        std::wstring_view session_id, int32_t volume_percent) noexcept {
        if (session_id.empty()) {
            return;
        }
        const int32_t clamped = std::clamp(volume_percent, 0, 100);
        std::vector<AudioAppSessionInfo> sessions_copy;
        AppSessionsChangedCallback sessions_cb;
        bool updated_cached = false;
        {
            std::lock_guard s_lock(state_mutex_);
            for (auto& session : cached_app_sessions_) {
                if (session.session_id == session_id) {
                    session.volume_percent = clamped;
                    updated_cached = true;
                    break;
                }
            }
            if (updated_cached) {
                sessions_copy = cached_app_sessions_;
                sessions_cb = app_sessions_changed_cb_;
            }
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_session_volumes_[std::wstring(session_id)] = clamped;
        }
        if (!updated_cached) {
            refresh_sessions_requested_.store(true, std::memory_order_release);
        }
        ScheduleWork();
        if (updated_cached && sessions_cb) {
            try {
                sessions_cb(sessions_copy);
            } catch (...) {
            }
        }
    }

    void SetAppSessionMutedInternal(std::wstring_view session_id, bool muted) noexcept {
        if (session_id.empty()) {
            return;
        }
        std::vector<AudioAppSessionInfo> sessions_copy;
        AppSessionsChangedCallback sessions_cb;
        bool updated_cached = false;
        {
            std::lock_guard s_lock(state_mutex_);
            for (auto& session : cached_app_sessions_) {
                if (session.session_id == session_id) {
                    session.is_muted = muted;
                    updated_cached = true;
                    break;
                }
            }
            if (updated_cached) {
                sessions_copy = cached_app_sessions_;
                sessions_cb = app_sessions_changed_cb_;
            }
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            std::wstring key(session_id);
            pending_session_mute_toggles_.erase(key);
            pending_session_mutes_[std::move(key)] = muted;
        }
        if (!updated_cached) {
            refresh_sessions_requested_.store(true, std::memory_order_release);
        }
        ScheduleWork();
        if (updated_cached && sessions_cb) {
            try {
                sessions_cb(sessions_copy);
            } catch (...) {
            }
        }
    }

    void ToggleAppSessionMuteInternal(std::wstring_view session_id) noexcept {
        if (session_id.empty()) {
            return;
        }
        std::optional<bool> current_muted;
        {
            std::lock_guard s_lock(state_mutex_);
            for (const auto& session : cached_app_sessions_) {
                if (session.session_id == session_id) {
                    current_muted = session.is_muted;
                    break;
                }
            }
        }
        if (current_muted.has_value()) {
            SetAppSessionMutedInternal(session_id, !(*current_muted));
            return;
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_session_mute_toggles_.emplace(session_id);
        }
        ScheduleWork();
    }

    void SetAppDeviceInternal(
        std::wstring_view session_key,
        std::wstring_view mm_device_id,
        bool is_output) noexcept {
        if (session_key.empty()) {
            return;
        }
        std::vector<AudioAppSessionInfo> sessions_copy;
        AppSessionsChangedCallback sessions_cb;
        bool updated_cached = false;
        {
            std::lock_guard s_lock(state_mutex_);
            for (auto& session : cached_app_sessions_) {
                if (session.session_id == session_key) {
                    if (is_output) {
                        session.assigned_output_device_id.assign(mm_device_id);
                    } else {
                        session.assigned_input_device_id.assign(mm_device_id);
                    }
                    updated_cached = true;
                    break;
                }
            }
            if (updated_cached) {
                sessions_copy = cached_app_sessions_;
                sessions_cb = app_sessions_changed_cb_;
            }
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            if (is_output) {
                pending_app_output_devices_[std::wstring(session_key)] = std::wstring(mm_device_id);
            } else {
                pending_app_input_devices_[std::wstring(session_key)] = std::wstring(mm_device_id);
            }
        }
        ScheduleWork();
        if (updated_cached && sessions_cb) {
            try {
                sessions_cb(sessions_copy);
            } catch (...) {
            }
        }
    }

    void ResetAllAppAudioPreferencesInternal() noexcept {
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_session_volumes_.clear();
            pending_session_mutes_.clear();
            pending_session_mute_toggles_.clear();
            pending_app_output_devices_.clear();
            pending_app_input_devices_.clear();
            reset_all_apps_requested_.store(true, std::memory_order_release);
        }
        ScheduleWork();
    }

    bool SetDefaultEndpointThreeRoles(std::wstring_view device_id) noexcept {
        if (device_id.empty()) {
            return false;
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_default_device_id_.assign(device_id);
        }
        ScheduleWork();
        return true;
    }

    void SetDefaultCaptureEndpointThreeRoles(std::wstring_view device_id) noexcept {
        if (device_id.empty()) {
            return;
        }
        {
            std::lock_guard w_lock(worker_mutex_);
            pending_default_capture_device_id_.assign(device_id);
        }
        ScheduleWork();
    }

    std::atomic<ULONG> ref_count_{1};
    std::atomic<bool> stop_worker_{false};
    std::atomic<bool> rebuild_requested_{false};
    std::atomic<bool> trigger_osd_on_rebuild_{false};
    std::atomic<bool> refresh_sessions_requested_{false};
    std::atomic<bool> reset_all_apps_requested_{false};
    std::atomic<bool> peak_metering_active_{false};

    std::atomic<bool> has_endpoint_{false};
    std::atomic<int32_t> volume_percent_{0};
    std::atomic<bool> is_muted_{true};
    std::atomic<bool> has_capture_endpoint_{false};
    std::atomic<bool> is_mic_muted_{false};
    std::atomic<int32_t> mic_volume_percent_{100};
    std::atomic<uint64_t> last_suppressed_tick_ms_{0};
    std::atomic<uint64_t> last_hw_step_tick_ms_{0};
    std::atomic<int32_t> last_hw_step_sign_{0};
    std::atomic<uint64_t> last_hw_mute_tick_ms_{0};

    std::mutex worker_exec_mutex_;
    std::mutex worker_mutex_;
    bool has_pending_volume_ = false;
    int32_t pending_volume_percent_ = 0;
    bool pending_volume_suppress_osd_ = true;
    bool has_pending_mute_ = false;
    bool pending_mute_ = false;
    bool pending_mute_suppress_osd_ = true;
    bool has_pending_mic_mute_ = false;
    bool pending_mic_mute_ = false;
    bool has_pending_mic_volume_ = false;
    int32_t pending_mic_volume_ = 100;
    std::wstring pending_default_device_id_;
    std::wstring pending_default_capture_device_id_;
    std::unordered_map<std::wstring, int32_t> pending_session_volumes_;
    std::unordered_map<std::wstring, bool> pending_session_mutes_;
    std::unordered_set<std::wstring> pending_session_mute_toggles_;
    std::unordered_map<std::wstring, std::wstring> pending_app_output_devices_;
    std::unordered_map<std::wstring, std::wstring> pending_app_input_devices_;
    CO_MTA_USAGE_COOKIE mta_cookie_ = nullptr;
    PTP_WORK work_item_ = nullptr;
    std::mutex peak_timer_mutex_;
    PTP_TIMER peak_timer_ = nullptr;
    ComPtr<IMMDeviceEnumerator> enumerator_;
    AudioPolicyConfigClient policy_config_client_;

    mutable std::mutex endpoint_mutex_;
    ComPtr<IAudioEndpointVolume> endpoint_volume_;
    ComPtr<IAudioMeterInformation> render_meter_;
    ComPtr<IAudioEndpointVolume> capture_endpoint_volume_;
    ComPtr<IAudioMeterInformation> capture_meter_;
    ComPtr<CaptureVolumeCallback> capture_volume_cb_;

    mutable std::mutex session_group_mutex_;
    std::unordered_map<std::wstring, TrackedSessionGroup> tracked_session_groups_;

    mutable std::mutex state_mutex_;
    int32_t last_notified_volume_percent_ = 0;
    bool last_notified_muted_ = true;
    AudioEndpointSnapshot snapshot_;
    mutable std::vector<AudioAppSessionInfo> cached_app_sessions_;
    StateChangedCallback state_changed_cb_;
    DevicesChangedCallback devices_changed_cb_;
    AppSessionsChangedCallback app_sessions_changed_cb_;
    PeakMetersChangedCallback peak_meters_changed_cb_;
};

// ============================================================================
// AudioEndpointService Public Interface Forwarding
// ============================================================================

AudioEndpointService::AudioEndpointService() : impl_(std::make_unique<Impl>()) {}

AudioEndpointService::~AudioEndpointService() noexcept {
    Stop();
}

bool AudioEndpointService::Start(StateChangedCallback on_state_changed) {
    if (running_.load(std::memory_order_acquire)) {
        if (on_state_changed) {
            SetStateChangedCallback(std::move(on_state_changed));
        }
        return true;
    }
    if (impl_->Initialize(std::move(on_state_changed))) {
        running_.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

void AudioEndpointService::Stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (impl_) {
        impl_->Shutdown();
    }
}

void AudioEndpointService::SetStateChangedCallback(StateChangedCallback callback) {
    std::lock_guard lock(impl_->state_mutex_);
    impl_->state_changed_cb_ = std::move(callback);
}

void AudioEndpointService::SetDevicesChangedCallback(DevicesChangedCallback callback) {
    std::lock_guard lock(impl_->state_mutex_);
    impl_->devices_changed_cb_ = std::move(callback);
}

void AudioEndpointService::SetAppSessionsChangedCallback(AppSessionsChangedCallback callback) {
    std::lock_guard lock(impl_->state_mutex_);
    impl_->app_sessions_changed_cb_ = std::move(callback);
}

void AudioEndpointService::SetPeakMetersChangedCallback(PeakMetersChangedCallback callback) {
    std::lock_guard lock(impl_->state_mutex_);
    impl_->peak_meters_changed_cb_ = std::move(callback);
}

void AudioEndpointService::SetPeakMeteringActive(bool active) {
    impl_->SetPeakMeteringActiveInternal(active);
}

AudioEndpointSnapshot AudioEndpointService::GetSnapshot() const {
    std::lock_guard lock(impl_->state_mutex_);
    return impl_->snapshot_;
}

std::vector<AudioDeviceInfo> AudioEndpointService::EnumerateOutputDevices() const {
    std::lock_guard lock(impl_->state_mutex_);
    return impl_->snapshot_.output_devices;
}

std::vector<AudioDeviceInfo> AudioEndpointService::EnumerateCaptureDevices() const {
    std::lock_guard lock(impl_->state_mutex_);
    return impl_->snapshot_.input_devices;
}

int32_t AudioEndpointService::GetVolumePercent() const noexcept {
    return impl_->volume_percent_.load(std::memory_order_acquire);
}

bool AudioEndpointService::IsMuted() const noexcept {
    return impl_->is_muted_.load(std::memory_order_acquire);
}

bool AudioEndpointService::HasAvailableEndpoint() const noexcept {
    return impl_->has_endpoint_.load(std::memory_order_acquire);
}

bool AudioEndpointService::SetVolumePercent(int32_t volume_percent, bool suppressOsd) {
    return impl_->SetVolumePercentInternal(volume_percent, suppressOsd);
}

bool AudioEndpointService::StepVolume(int32_t delta_percent, bool suppressOsd) {
    if (!suppressOsd) {
        const uint64_t now = ::GetTickCount64();
        const int32_t sign = (delta_percent > 0) ? 1 : ((delta_percent < 0) ? -1 : 0);
        const uint64_t prev_tick = impl_->last_hw_step_tick_ms_.load(std::memory_order_acquire);
        const int32_t prev_sign = impl_->last_hw_step_sign_.load(std::memory_order_acquire);
        if (sign != 0 && sign == prev_sign && now >= prev_tick && (now - prev_tick) < 30) {
            return true;
        }
        impl_->last_hw_step_tick_ms_.store(now, std::memory_order_release);
        impl_->last_hw_step_sign_.store(sign, std::memory_order_release);
    }
    const int32_t current = GetVolumePercent();
    const int32_t target = std::clamp(current + delta_percent, 0, 100);
    if (delta_percent > 0 && IsMuted()) {
        (void)impl_->SetMutedInternal(false, suppressOsd);
    }
    return impl_->SetVolumePercentInternal(target, suppressOsd);
}

bool AudioEndpointService::SetMuted(bool muted, bool suppressOsd) {
    return impl_->SetMutedInternal(muted, suppressOsd);
}

bool AudioEndpointService::ToggleMute(bool suppressOsd) {
    if (!suppressOsd) {
        const uint64_t now = ::GetTickCount64();
        const uint64_t prev_tick = impl_->last_hw_mute_tick_ms_.load(std::memory_order_acquire);
        if (now >= prev_tick && (now - prev_tick) < 30) {
            return true;
        }
        impl_->last_hw_mute_tick_ms_.store(now, std::memory_order_release);
    }
    return impl_->SetMutedInternal(!IsMuted(), suppressOsd);
}

bool AudioEndpointService::SetDefaultAudioDevice(std::wstring_view device_id) {
    return impl_->SetDefaultEndpointThreeRoles(device_id);
}

std::vector<AudioAppSessionInfo> AudioEndpointService::EnumerateAppSessions() const {
    return impl_->EnumerateAppSessionsSync();
}

void AudioEndpointService::RefreshAppSessionsAsync() {
    impl_->RefreshAppSessionsAsyncInternal();
}

void AudioEndpointService::SetAppSessionVolumePercent(
    std::wstring_view session_id, int32_t volume_percent) {
    impl_->SetAppSessionVolumePercentInternal(session_id, volume_percent);
}

void AudioEndpointService::SetAppSessionMuted(std::wstring_view session_id, bool muted) {
    impl_->SetAppSessionMutedInternal(session_id, muted);
}

void AudioEndpointService::ToggleAppSessionMute(std::wstring_view session_id) {
    impl_->ToggleAppSessionMuteInternal(session_id);
}

void AudioEndpointService::SetAppOutputDevice(
    std::wstring_view session_key,
    std::wstring_view mm_device_id) {
    impl_->SetAppDeviceInternal(session_key, mm_device_id, true);
}

void AudioEndpointService::SetAppInputDevice(
    std::wstring_view session_key,
    std::wstring_view mm_device_id) {
    impl_->SetAppDeviceInternal(session_key, mm_device_id, false);
}

void AudioEndpointService::ResetAllAppAudioPreferences() {
    impl_->ResetAllAppAudioPreferencesInternal();
}

bool AudioEndpointService::HasCaptureEndpoint() const noexcept {
    return impl_->has_capture_endpoint_.load(std::memory_order_acquire);
}

bool AudioEndpointService::IsMicMuted() const noexcept {
    return impl_->is_mic_muted_.load(std::memory_order_acquire);
}

int32_t AudioEndpointService::GetMicVolumePercent() const noexcept {
    return impl_->mic_volume_percent_.load(std::memory_order_acquire);
}

bool AudioEndpointService::SetMicMuted(bool muted) {
    return impl_->SetMicMutedInternal(muted);
}

bool AudioEndpointService::ToggleMicMute() {
    return impl_->SetMicMutedInternal(!IsMicMuted());
}

void AudioEndpointService::SetMicVolumePercent(int32_t volume_percent) {
    impl_->SetMicVolumePercentInternal(volume_percent);
}

void AudioEndpointService::SetDefaultCaptureDevice(std::wstring_view device_id) {
    impl_->SetDefaultCaptureEndpointThreeRoles(device_id);
}

void AudioEndpointService::RefreshState(bool trigger_osd) {
    impl_->SignalTopologyRebuild(trigger_osd);
}

} // namespace liteshell::os
