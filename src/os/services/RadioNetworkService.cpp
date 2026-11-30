#include "os/pch.h"
#include "os/services/RadioNetworkService.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <roapi.h>
#include <wlanapi.h>

#pragma comment(lib, "iphlpapi.lib")

#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Networking.Connectivity.h>
#include <winrt/Windows.Networking.NetworkOperators.h>
#include <winrt/Windows.Networking.h>

namespace liteshell::os {

namespace {

using winrt::Windows::Devices::Radios::Radio;
using winrt::Windows::Devices::Radios::RadioAccessStatus;
using winrt::Windows::Devices::Radios::RadioKind;
using winrt::Windows::Devices::Radios::RadioState;
using winrt::Windows::Networking::HostName;
using winrt::Windows::Networking::HostNameType;
using winrt::Windows::Networking::Connectivity::ConnectionProfile;
using winrt::Windows::Networking::Connectivity::NetworkConnectivityLevel;
using winrt::Windows::Networking::Connectivity::NetworkInformation;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringAccessPointConfiguration;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringClient;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringManager;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringOperationResult;
using winrt::Windows::Networking::NetworkOperators::TetheringCapability;
using winrt::Windows::Networking::NetworkOperators::TetheringOperationalState;
using winrt::Windows::Networking::NetworkOperators::TetheringOperationStatus;
using winrt::Windows::Networking::NetworkOperators::TetheringWiFiBand;

#ifndef DOT11_AUTH_ALGO_WPA3_SAE
#define DOT11_AUTH_ALGO_WPA3_SAE 9
#endif
#ifndef DOT11_AUTH_ALGORITHM_OWE
#ifndef DOT11_AUTH_ALGO_OWE
#define DOT11_AUTH_ALGO_OWE 10
#endif
#endif
#ifndef DOT11_AUTH_ALGORITHM_WPA3_ENT
#ifndef DOT11_AUTH_ALGO_WPA3_ENT
#define DOT11_AUTH_ALGO_WPA3_ENT 11
#endif
#endif
#ifndef WLAN_PROFILE_GROUP_POLICY
#define WLAN_PROFILE_GROUP_POLICY 0x00000001
#endif
#ifndef WLAN_PROFILE_USER
#define WLAN_PROFILE_USER 0x00000002
#endif
#ifndef WLAN_PROFILE_GET_PLAINTEXT_KEY
#define WLAN_PROFILE_GET_PLAINTEXT_KEY 0x00000004
#endif
#ifndef REG_NOTIFY_THREAD_AGNOSTIC
#define REG_NOTIFY_THREAD_AGNOSTIC 0x10000000L
#endif

// ============================================================================
// System Airplane Mode COM API (RmSvc / CLSID_RadioManagementAPI) & Registry
// ============================================================================

// {581333F6-28DB-41BE-BC7A-FF201F12F3F6}
constexpr GUID kClsidRadioManagementApi = {
    0x581333f6, 0x28db, 0x41be, {0xbc, 0x7a, 0xff, 0x20, 0x1f, 0x12, 0xf3, 0xf6}
};

struct __declspec(uuid("DB3AFBFB-08E6-46C6-AA70-BF9A34C30AB7"))
IUIRadioManager : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetRadioCollection(void** ppCollection) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsSystemRadioStateChanging(BOOL* pbChanging) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSystemRadioState(
        BOOL* pbEnabled,          // 1 = Radios ON (Airplane OFF), 0 = Radios OFF (Airplane ON)
        BOOL* pbExplicitEnabled,
        DWORD* peChangeReason) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetSystemRadioState(
        BOOL bEnabled) = 0;       // FALSE (0) = Airplane ON, TRUE (1) = Airplane OFF
};

constexpr wchar_t kAirplaneRegSubKey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\RadioManagement\\SystemRadioState";

bool QueryAirplaneModeFromRegistry(bool& out_enabled) noexcept {
    DWORD value = 0;
    DWORD cb = sizeof(value);
    const LSTATUS st = ::RegGetValueW(
        HKEY_LOCAL_MACHINE,
        kAirplaneRegSubKey,
        nullptr,
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &cb);
    if (st != ERROR_SUCCESS || cb != sizeof(value)) {
        return false;
    }
    // Registry polarity is opposite of GetSystemRadioState:
    // 0 = Airplane OFF (radios ON), 1 = Airplane ON (radios OFF).
    out_enabled = (value != 0);
    return true;
}

[[nodiscard]] bool IsHotspotDisabledByPolicy() noexcept {
    DWORD value = 1;
    DWORD cb = sizeof(value);
    const LSTATUS st = ::RegGetValueW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Policies\\Microsoft\\Windows\\Network Connections",
        L"NC_ShowSharedAccessUI",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &cb);
    return st == ERROR_SUCCESS && cb == sizeof(value) && value == 0;
}

bool IsRetryableRmSvcError(HRESULT hr) noexcept {
    return hr == RPC_E_DISCONNECTED ||
           hr == CO_E_SERVER_EXEC_FAILURE ||
           hr == CO_E_OBJNOTCONNECTED ||
           hr == HRESULT_FROM_WIN32(RPC_S_SERVER_UNAVAILABLE);
}

HRESULT CreateRadioManager(Microsoft::WRL::ComPtr<IUIRadioManager>& out_mgr) noexcept {
    out_mgr.Reset();
    HRESULT hr = ::CoCreateInstance(
        kClsidRadioManagementApi,
        nullptr,
        CLSCTX_LOCAL_SERVER,
        __uuidof(IUIRadioManager),
        reinterpret_cast<void**>(out_mgr.GetAddressOf()));
    if (FAILED(hr) && IsRetryableRmSvcError(hr)) {
        out_mgr.Reset();
        hr = ::CoCreateInstance(
            kClsidRadioManagementApi,
            nullptr,
            CLSCTX_LOCAL_SERVER,
            __uuidof(IUIRadioManager),
            reinterpret_cast<void**>(out_mgr.GetAddressOf()));
    }
    return hr;
}

void QueryAirplaneModeState(bool& out_supported, bool& out_enabled) noexcept {
    out_supported = false;
    out_enabled = false;

    Microsoft::WRL::ComPtr<IUIRadioManager> mgr;
    HRESULT hr = CreateRadioManager(mgr);
    if (SUCCEEDED(hr) && mgr) {
        out_supported = true;

        BOOL radios_enabled = TRUE;
        BOOL explicit_enabled = TRUE;
        DWORD change_reason = 0;
        hr = mgr->GetSystemRadioState(&radios_enabled, &explicit_enabled, &change_reason);
        if (FAILED(hr) && IsRetryableRmSvcError(hr)) {
            if (SUCCEEDED(CreateRadioManager(mgr)) && mgr) {
                hr = mgr->GetSystemRadioState(&radios_enabled, &explicit_enabled, &change_reason);
            }
        }
        if (SUCCEEDED(hr)) {
            out_enabled = (radios_enabled == FALSE);
            return;
        }
    }

    bool reg_enabled = false;
    if (QueryAirplaneModeFromRegistry(reg_enabled)) {
        out_enabled = reg_enabled;
    }
}

bool SetAirplaneModeState(bool enable_airplane) noexcept {
    const BOOL target_radios_enabled = enable_airplane ? FALSE : TRUE;
    Microsoft::WRL::ComPtr<IUIRadioManager> mgr;
    HRESULT hr = CreateRadioManager(mgr);
    if (FAILED(hr) || !mgr) {
        return false;
    }
    hr = mgr->SetSystemRadioState(target_radios_enabled);
    if (FAILED(hr) && IsRetryableRmSvcError(hr)) {
        if (SUCCEEDED(CreateRadioManager(mgr)) && mgr) {
            hr = mgr->SetSystemRadioState(target_radios_enabled);
        }
    }
    return SUCCEEDED(hr);
}

struct WlanDynamicApi {
    HMODULE mod = nullptr;

    using PFN_WlanOpenHandle = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
    using PFN_WlanCloseHandle = DWORD(WINAPI*)(HANDLE, PVOID);
    using PFN_WlanEnumInterfaces = DWORD(WINAPI*)(HANDLE, PVOID, PWLAN_INTERFACE_INFO_LIST*);
    using PFN_WlanSetInterface =
        DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, DWORD, const void*, PVOID);
    using PFN_WlanQueryInterface =
        DWORD(WINAPI*)(HANDLE, const GUID*, WLAN_INTF_OPCODE, PVOID, PDWORD, PVOID*, PWLAN_OPCODE_VALUE_TYPE);
    using PFN_WlanScan = DWORD(WINAPI*)(HANDLE, const GUID*, const PDOT11_SSID, const PWLAN_RAW_DATA, PVOID);
    using PFN_WlanGetAvailableNetworkList =
        DWORD(WINAPI*)(HANDLE, const GUID*, DWORD, PVOID, PWLAN_AVAILABLE_NETWORK_LIST*);
    using PFN_WlanGetProfileList = DWORD(WINAPI*)(HANDLE, const GUID*, PVOID, PWLAN_PROFILE_INFO_LIST*);
    using PFN_WlanGetProfile =
        DWORD(WINAPI*)(HANDLE, const GUID*, LPCWSTR, PVOID, LPWSTR*, PDWORD, PDWORD);
    using PFN_WlanSetProfile =
        DWORD(WINAPI*)(HANDLE, const GUID*, DWORD, LPCWSTR, LPCWSTR, BOOL, PVOID, PDWORD);
    using PFN_WlanDeleteProfile = DWORD(WINAPI*)(HANDLE, const GUID*, LPCWSTR, PVOID);
    using PFN_WlanConnect = DWORD(WINAPI*)(HANDLE, const GUID*, const PWLAN_CONNECTION_PARAMETERS, PVOID);
    using PFN_WlanDisconnect = DWORD(WINAPI*)(HANDLE, const GUID*, PVOID);
    using PFN_WlanRegisterNotification =
        DWORD(WINAPI*)(HANDLE, DWORD, BOOL, WLAN_NOTIFICATION_CALLBACK, PVOID, PVOID, PDWORD);
    using PFN_WlanFreeMemory = VOID(WINAPI*)(PVOID);

    PFN_WlanOpenHandle OpenHandle = nullptr;
    PFN_WlanCloseHandle CloseHandle = nullptr;
    PFN_WlanEnumInterfaces EnumInterfaces = nullptr;
    PFN_WlanSetInterface SetInterface = nullptr;
    PFN_WlanQueryInterface QueryInterface = nullptr;
    PFN_WlanScan Scan = nullptr;
    PFN_WlanGetAvailableNetworkList GetAvailableNetworkList = nullptr;
    PFN_WlanGetProfileList GetProfileList = nullptr;
    PFN_WlanGetProfile GetProfile = nullptr;
    PFN_WlanSetProfile SetProfile = nullptr;
    PFN_WlanDeleteProfile DeleteProfile = nullptr;
    PFN_WlanConnect Connect = nullptr;
    PFN_WlanDisconnect Disconnect = nullptr;
    PFN_WlanRegisterNotification RegisterNotification = nullptr;
    PFN_WlanFreeMemory FreeMemory = nullptr;

    WlanDynamicApi() noexcept {
        mod = ::LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod == nullptr) {
            return;
        }
        OpenHandle = reinterpret_cast<PFN_WlanOpenHandle>(::GetProcAddress(mod, "WlanOpenHandle"));
        CloseHandle = reinterpret_cast<PFN_WlanCloseHandle>(::GetProcAddress(mod, "WlanCloseHandle"));
        EnumInterfaces = reinterpret_cast<PFN_WlanEnumInterfaces>(::GetProcAddress(mod, "WlanEnumInterfaces"));
        SetInterface = reinterpret_cast<PFN_WlanSetInterface>(::GetProcAddress(mod, "WlanSetInterface"));
        QueryInterface = reinterpret_cast<PFN_WlanQueryInterface>(::GetProcAddress(mod, "WlanQueryInterface"));
        Scan = reinterpret_cast<PFN_WlanScan>(::GetProcAddress(mod, "WlanScan"));
        GetAvailableNetworkList = reinterpret_cast<PFN_WlanGetAvailableNetworkList>(
            ::GetProcAddress(mod, "WlanGetAvailableNetworkList"));
        GetProfileList = reinterpret_cast<PFN_WlanGetProfileList>(::GetProcAddress(mod, "WlanGetProfileList"));
        GetProfile = reinterpret_cast<PFN_WlanGetProfile>(::GetProcAddress(mod, "WlanGetProfile"));
        SetProfile = reinterpret_cast<PFN_WlanSetProfile>(::GetProcAddress(mod, "WlanSetProfile"));
        DeleteProfile = reinterpret_cast<PFN_WlanDeleteProfile>(::GetProcAddress(mod, "WlanDeleteProfile"));
        Connect = reinterpret_cast<PFN_WlanConnect>(::GetProcAddress(mod, "WlanConnect"));
        Disconnect = reinterpret_cast<PFN_WlanDisconnect>(::GetProcAddress(mod, "WlanDisconnect"));
        RegisterNotification = reinterpret_cast<PFN_WlanRegisterNotification>(
            ::GetProcAddress(mod, "WlanRegisterNotification"));
        FreeMemory = reinterpret_cast<PFN_WlanFreeMemory>(::GetProcAddress(mod, "WlanFreeMemory"));
    }

    ~WlanDynamicApi() noexcept {
        if (mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }

    [[nodiscard]] bool IsValid() const noexcept {
        return OpenHandle && CloseHandle && EnumInterfaces && FreeMemory;
    }
};

[[nodiscard]] std::wstring DecodeDot11Ssid(const DOT11_SSID& dot11_ssid) noexcept {
    if (dot11_ssid.uSSIDLength == 0 || dot11_ssid.uSSIDLength > DOT11_SSID_MAX_LENGTH) {
        return {};
    }
    // Ignore hidden networks whose SSID bytes are all NUL
    bool all_zero = true;
    for (ULONG i = 0; i < dot11_ssid.uSSIDLength; ++i) {
        if (dot11_ssid.ucSSID[i] != 0) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) {
        return {};
    }

    UINT code_page = CP_UTF8;
    DWORD mb_flags = MB_ERR_INVALID_CHARS;
    int wide_len = ::MultiByteToWideChar(
        code_page,
        mb_flags,
        reinterpret_cast<const char*>(dot11_ssid.ucSSID),
        static_cast<int>(dot11_ssid.uSSIDLength),
        nullptr,
        0);
    if (wide_len <= 0) {
        code_page = CP_ACP;
        mb_flags = 0;
        wide_len = ::MultiByteToWideChar(
            code_page,
            mb_flags,
            reinterpret_cast<const char*>(dot11_ssid.ucSSID),
            static_cast<int>(dot11_ssid.uSSIDLength),
            nullptr,
            0);
    }
    if (wide_len <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(wide_len), L'\0');
    ::MultiByteToWideChar(
        code_page,
        mb_flags,
        reinterpret_cast<const char*>(dot11_ssid.ucSSID),
        static_cast<int>(dot11_ssid.uSSIDLength),
        result.data(),
        wide_len);
    return result;
}

[[nodiscard]] bool EncodeDot11SsidUtf8(std::wstring_view ssid, DOT11_SSID& out_ssid) noexcept {
    out_ssid = {};
    if (ssid.empty()) {
        return false;
    }
    const int utf8_len = ::WideCharToMultiByte(
        CP_UTF8, 0, ssid.data(), static_cast<int>(ssid.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0 || utf8_len > DOT11_SSID_MAX_LENGTH) {
        return false;
    }
    out_ssid.uSSIDLength = static_cast<ULONG>(utf8_len);
    ::WideCharToMultiByte(
        CP_UTF8,
        0,
        ssid.data(),
        static_cast<int>(ssid.size()),
        reinterpret_cast<char*>(out_ssid.ucSSID),
        utf8_len,
        nullptr,
        nullptr);
    return true;
}

[[nodiscard]] std::wstring EncodeUtf8HexUpper(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const int utf8_len = ::WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) {
        return {};
    }
    std::string utf8_bytes(static_cast<size_t>(utf8_len), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8_bytes.data(), utf8_len, nullptr, nullptr);

    static constexpr wchar_t kHexDigits[] = L"0123456789ABCDEF";
    std::wstring hex;
    hex.reserve(utf8_bytes.size() * 2);
    for (unsigned char b : utf8_bytes) {
        hex.push_back(kHexDigits[(b >> 4) & 0x0Fu]);
        hex.push_back(kHexDigits[b & 0x0Fu]);
    }
    return hex;
}

[[nodiscard]] bool IsZeroGuid(const GUID& g) noexcept {
    static constexpr GUID kZero{};
    return std::memcmp(&g, &kZero, sizeof(GUID)) == 0;
}

[[nodiscard]] bool IsSameGuid(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

[[nodiscard]] std::wstring_view TrimWhitespaceView(std::wstring_view raw) noexcept {
    while (!raw.empty() &&
           (raw.front() == L' ' || raw.front() == L'\t' ||
            raw.front() == L'\r' || raw.front() == L'\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() &&
           (raw.back() == L' ' || raw.back() == L'\t' ||
            raw.back() == L'\r' || raw.back() == L'\n')) {
        raw.remove_suffix(1);
    }
    return raw;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view raw) {
    return std::wstring(TrimWhitespaceView(raw));
}

[[nodiscard]] bool ParseProfileConnectionModeIsAuto(std::wstring_view xml) noexcept {
    constexpr std::wstring_view kOpenTag = L"<connectionMode>";
    constexpr std::wstring_view kCloseTag = L"</connectionMode>";
    const size_t open_pos = xml.find(kOpenTag);
    if (open_pos == std::wstring_view::npos) {
        return true;
    }
    const size_t val_start = open_pos + kOpenTag.size();
    const size_t close_pos = xml.find(kCloseTag, val_start);
    if (close_pos == std::wstring_view::npos) {
        return true;
    }
    const std::wstring_view mode = TrimWhitespaceView(xml.substr(val_start, close_pos - val_start));
    if (mode.size() == 6 &&
        (mode[0] == L'm' || mode[0] == L'M') &&
        (mode[1] == L'a' || mode[1] == L'A') &&
        (mode[2] == L'n' || mode[2] == L'N') &&
        (mode[3] == L'u' || mode[3] == L'U') &&
        (mode[4] == L'a' || mode[4] == L'A') &&
        (mode[5] == L'l' || mode[5] == L'L')) {
        return false;
    }
    return true;
}

[[nodiscard]] bool QueryProfileIsAutoConnect(
    const WlanDynamicApi& wlan,
    HANDLE client_handle,
    const GUID& if_guid,
    const std::wstring& profile_name) noexcept {
    if (!wlan.GetProfile || profile_name.empty()) {
        return true;
    }
    LPWSTR profile_xml = nullptr;
    DWORD profile_flags = 0;
    DWORD granted_access = 0;
    bool is_auto = true;
    if (wlan.GetProfile(
            client_handle,
            &if_guid,
            profile_name.c_str(),
            nullptr,
            &profile_xml,
            &profile_flags,
            &granted_access) == ERROR_SUCCESS &&
        profile_xml != nullptr) {
        is_auto = ParseProfileConnectionModeIsAuto(profile_xml);
        wlan.FreeMemory(profile_xml);
    }
    return is_auto;
}

[[nodiscard]] std::wstring QueryConnectedSsidViaWlanApi(
    uint32_t* out_signal_quality = nullptr,
    GUID* out_interface_guid = nullptr,
    std::vector<GUID>* out_disconnected_guids = nullptr,
    bool* out_api_enumerated = nullptr) noexcept {
    if (out_signal_quality) {
        *out_signal_quality = 0;
    }
    if (out_interface_guid) {
        *out_interface_guid = GUID{};
    }
    if (out_disconnected_guids) {
        out_disconnected_guids->clear();
    }
    if (out_api_enumerated) {
        *out_api_enumerated = false;
    }
    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.QueryInterface) {
        return {};
    }

    std::wstring ssid_result;
    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) == ERROR_SUCCESS && client_handle != nullptr) {
        PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
        if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS && if_list != nullptr) {
            if (out_api_enumerated) {
                *out_api_enumerated = true;
            }
            for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
                const WLAN_INTERFACE_INFO& info = if_list->InterfaceInfo[i];
                if (info.isState != wlan_interface_state_connected) {
                    if (out_disconnected_guids) {
                        out_disconnected_guids->push_back(info.InterfaceGuid);
                    }
                    continue;
                }
                if (out_interface_guid && IsZeroGuid(*out_interface_guid)) {
                    *out_interface_guid = info.InterfaceGuid;
                }
                if (!ssid_result.empty()) {
                    continue;
                }
                DWORD data_size = 0;
                PVOID data_ptr = nullptr;
                WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                if (wlan.QueryInterface(
                        client_handle,
                        &info.InterfaceGuid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &data_size,
                        &data_ptr,
                        &opcode_type) == ERROR_SUCCESS &&
                    data_ptr != nullptr) {
                    if (data_size >= sizeof(WLAN_CONNECTION_ATTRIBUTES)) {
                        const auto* conn = static_cast<const WLAN_CONNECTION_ATTRIBUTES*>(data_ptr);
                        if (out_signal_quality) {
                            *out_signal_quality = std::clamp<uint32_t>(
                                conn->wlanAssociationAttributes.wlanSignalQuality, 0u, 100u);
                        }
                        ssid_result = DecodeDot11Ssid(conn->wlanAssociationAttributes.dot11Ssid);
                        if (ssid_result.empty() && conn->strProfileName[0] != L'\0') {
                            ssid_result = conn->strProfileName;
                        }
                    }
                    wlan.FreeMemory(data_ptr);
                }
                if (!ssid_result.empty() && out_interface_guid) {
                    *out_interface_guid = info.InterfaceGuid;
                }
            }
            wlan.FreeMemory(if_list);
        }
        wlan.CloseHandle(client_handle, nullptr);
    }
    return ssid_result;
}

void QueryActiveConnectionsAndWlanInternet(
    bool wlan_connected,
    const std::wstring& wlan_ssid,
    const GUID& wlan_interface_guid,
    const std::vector<GUID>* disconnected_wlan_guids,
    bool ethernet_connected,
    bool fallback_wlan_internet,
    bool fallback_eth_internet,
    bool& out_wlan_has_internet,
    std::vector<ActiveNetworkConnectionEntry>& out_active_connections) noexcept {
    out_wlan_has_internet = false;
    out_active_connections.clear();

    struct ScopedComInit {
        bool should_uninit = false;
        bool usable = false;

        ScopedComInit() noexcept {
            const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (hr == S_OK || hr == S_FALSE) {
                should_uninit = true;
                usable = true;
            } else if (hr == RPC_E_CHANGED_MODE) {
                should_uninit = false;
                usable = true;
            }
        }

        ~ScopedComInit() noexcept {
            if (should_uninit) {
                ::CoUninitialize();
            }
        }

        ScopedComInit(const ScopedComInit&) = delete;
        ScopedComInit& operator=(const ScopedComInit&) = delete;
    };

    try {
        ScopedComInit com_init;
        bool nlm_succeeded = false;
        bool wlan_found_in_nlm = false;

        if (com_init.usable) {
            Microsoft::WRL::ComPtr<INetworkListManager> nlm;
            HRESULT hr = ::CoCreateInstance(
                CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm));
            Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
            if (SUCCEEDED(hr) && nlm) {
                hr = nlm->GetNetworkConnections(&enum_conn);
            }

            if (SUCCEEDED(hr) && enum_conn) {
                nlm_succeeded = true;
                const std::wstring trimmed_wlan_ssid = TrimWhitespace(wlan_ssid);

                for (int guard_idx = 0; guard_idx < 64; ++guard_idx) {
                    Microsoft::WRL::ComPtr<INetworkConnection> conn;
                    ULONG fetched = 0;
                    const HRESULT next_hr =
                        enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched);
                    if (next_hr != S_OK || fetched == 0 || !conn) {
                        break;
                    }

                    VARIANT_BOOL is_conn = VARIANT_FALSE;
                    if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
                        continue;
                    }

                    NLM_CONNECTIVITY flags = NLM_CONNECTIVITY_DISCONNECTED;
                    if (FAILED(conn->GetConnectivity(&flags)) ||
                        flags == NLM_CONNECTIVITY_DISCONNECTED) {
                        continue;
                    }

                    GUID adapter_id{};
                    const bool has_adapter_id = SUCCEEDED(conn->GetAdapterId(&adapter_id));
                    if (has_adapter_id && disconnected_wlan_guids != nullptr) {
                        bool is_disconnected_wlan = false;
                        for (const GUID& dg : *disconnected_wlan_guids) {
                            if (IsSameGuid(adapter_id, dg)) {
                                is_disconnected_wlan = true;
                                break;
                            }
                        }
                        if (is_disconnected_wlan) {
                            continue;
                        }
                    }

                    bool has_inet =
                        (flags & (NLM_CONNECTIVITY_IPV4_INTERNET |
                                  NLM_CONNECTIVITY_IPV6_INTERNET)) != 0;
                    if (!has_inet) {
                        VARIANT_BOOL inet_vb = VARIANT_FALSE;
                        if (SUCCEEDED(conn->get_IsConnectedToInternet(&inet_vb)) &&
                            inet_vb != VARIANT_FALSE) {
                            has_inet = true;
                        }
                    }

                    bool is_wlan_adapter =
                        wlan_connected && !IsZeroGuid(wlan_interface_guid) &&
                        has_adapter_id && IsSameGuid(adapter_id, wlan_interface_guid);

                    std::wstring conn_name;
                    Microsoft::WRL::ComPtr<INetwork> net;
                    if (SUCCEEDED(conn->GetNetwork(&net)) && net) {
                        BSTR bstr_name = nullptr;
                        if (SUCCEEDED(net->GetName(&bstr_name)) && bstr_name != nullptr) {
                            struct BstrGuard {
                                BSTR ptr;
                                ~BstrGuard() noexcept { ::SysFreeString(ptr); }
                            } bstr_guard{bstr_name};
                            conn_name = TrimWhitespace(
                                std::wstring_view(bstr_name, ::SysStringLen(bstr_name)));
                        }
                    }

                    if (!is_wlan_adapter && wlan_connected && IsZeroGuid(wlan_interface_guid) &&
                        !trimmed_wlan_ssid.empty() && conn_name == trimmed_wlan_ssid) {
                        is_wlan_adapter = true;
                    }

                    if (is_wlan_adapter) {
                        wlan_found_in_nlm = true;
                        if (has_inet) {
                            out_wlan_has_internet = true;
                        }
                        if (!trimmed_wlan_ssid.empty()) {
                            conn_name = trimmed_wlan_ssid;
                        }
                    }

                    if (conn_name.empty()) {
                        if (is_wlan_adapter) {
                            conn_name = L"WLAN";
                        } else {
                            conn_name = TrZhEnC(L"网络", L"Network");
                        }
                    }

                    auto existing_it = std::find_if(
                        out_active_connections.begin(),
                        out_active_connections.end(),
                        [&](const ActiveNetworkConnectionEntry& e) {
                            return e.name == conn_name;
                        });
                    if (existing_it != out_active_connections.end()) {
                        existing_it->has_internet = existing_it->has_internet || has_inet;
                    } else {
                        out_active_connections.push_back(
                            ActiveNetworkConnectionEntry{std::move(conn_name), has_inet});
                    }
                }

                if (wlan_connected && !wlan_found_in_nlm) {
                    out_wlan_has_internet = false;
                    std::wstring fallback_wlan_name = trimmed_wlan_ssid.empty()
                        ? std::wstring(L"WLAN")
                        : trimmed_wlan_ssid;
                    auto dup_it = std::find_if(
                        out_active_connections.begin(),
                        out_active_connections.end(),
                        [&](const ActiveNetworkConnectionEntry& e) {
                            return e.name == fallback_wlan_name;
                        });
                    if (dup_it == out_active_connections.end()) {
                        out_active_connections.insert(
                            out_active_connections.begin(),
                            ActiveNetworkConnectionEntry{std::move(fallback_wlan_name), false});
                    }
                }
                return;
            }
        }

        if (!nlm_succeeded) {
            if (wlan_connected) {
                out_wlan_has_internet = fallback_wlan_internet;
                std::wstring wname = TrimWhitespace(wlan_ssid);
                if (wname.empty()) {
                    wname = L"WLAN";
                }
                out_active_connections.push_back(
                    ActiveNetworkConnectionEntry{std::move(wname), fallback_wlan_internet});
            }
            if (ethernet_connected) {
                out_active_connections.push_back(ActiveNetworkConnectionEntry{
                    TrZhEnC(L"以太网", L"Ethernet"),
                    fallback_eth_internet});
            }
        }
    } catch (...) {
    }
}

[[nodiscard]] std::vector<WifiNetworkEntry> EnumerateAvailableWifiNetworks(
    bool trigger_scan,
    const std::wstring& connected_ssid_hint,
    bool connected_has_internet,
    const std::atomic<bool>& stop_flag) noexcept {
    std::vector<WifiNetworkEntry> results;
    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.GetAvailableNetworkList) {
        return results;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS || client_handle == nullptr) {
        return results;
    }

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS && if_list != nullptr) {
        if (trigger_scan && wlan.Scan != nullptr) {
            bool any_scanned = false;
            for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
                if (wlan.Scan(client_handle, &if_list->InterfaceInfo[i].InterfaceGuid, nullptr, nullptr, nullptr) ==
                    ERROR_SUCCESS) {
                    any_scanned = true;
                }
            }
            if (any_scanned) {
                for (int step = 0; step < 6 && !stop_flag.load(std::memory_order_acquire); ++step) {
                    ::Sleep(90);
                }
            }
        }

        for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
            const GUID& if_guid = if_list->InterfaceInfo[i].InterfaceGuid;

            // Collect saved profile names on this interface
            std::vector<std::wstring> saved_profiles;
            if (wlan.GetProfileList != nullptr) {
                PWLAN_PROFILE_INFO_LIST prof_list = nullptr;
                if (wlan.GetProfileList(client_handle, &if_guid, nullptr, &prof_list) == ERROR_SUCCESS &&
                    prof_list != nullptr) {
                    saved_profiles.reserve(prof_list->dwNumberOfItems);
                    for (DWORD p = 0; p < prof_list->dwNumberOfItems; ++p) {
                        if (prof_list->ProfileInfo[p].strProfileName[0] != L'\0') {
                            saved_profiles.emplace_back(prof_list->ProfileInfo[p].strProfileName);
                        }
                    }
                    wlan.FreeMemory(prof_list);
                }
            }

            PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
            if (wlan.GetAvailableNetworkList(client_handle, &if_guid, 0, nullptr, &avail_list) == ERROR_SUCCESS &&
                avail_list != nullptr) {
                for (DWORD n = 0; n < avail_list->dwNumberOfItems; ++n) {
                    const WLAN_AVAILABLE_NETWORK& net = avail_list->Network[n];
                    std::wstring ssid = DecodeDot11Ssid(net.dot11Ssid);
                    if (ssid.empty()) {
                        continue;
                    }

                    const uint32_t sig = std::clamp<uint32_t>(net.wlanSignalQuality, 0u, 100u);
                    const bool connected = ((net.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0) ||
                                           (!connected_ssid_hint.empty() && ssid == connected_ssid_hint);
                    const uint32_t net_auth = static_cast<uint32_t>(net.dot11DefaultAuthAlgorithm);
                    const uint32_t net_cipher = static_cast<uint32_t>(net.dot11DefaultCipherAlgorithm);
                    const bool secured = (net.bSecurityEnabled != FALSE) &&
                                         (net_auth != static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE));
                    bool has_profile = ((net.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0) ||
                                       (net.strProfileName[0] != L'\0');
                    std::wstring prof_name = (net.strProfileName[0] != L'\0')
                        ? std::wstring(net.strProfileName)
                        : std::wstring{};

                    if (!has_profile) {
                        for (const auto& sp : saved_profiles) {
                            if (sp == ssid) {
                                has_profile = true;
                                prof_name = sp;
                                break;
                            }
                        }
                    }

                    // Deduplicate by SSID (merge profile entry + beacon entry / multi-band BSSIDs)
                    auto existing_it = std::find_if(
                        results.begin(), results.end(), [&](const WifiNetworkEntry& e) { return e.ssid == ssid; });
                    if (existing_it != results.end()) {
                        const uint32_t prev_sig = existing_it->signal_quality;
                        existing_it->signal_quality = (std::max)(existing_it->signal_quality, sig);
                        existing_it->is_connected = existing_it->is_connected || connected;
                        if (existing_it->is_connected) {
                            existing_it->has_internet = connected_has_internet;
                        }
                        existing_it->is_secured = existing_it->is_secured || secured;
                        if (has_profile &&
                            (!existing_it->has_saved_profile || existing_it->profile_name.empty())) {
                            existing_it->has_saved_profile = true;
                            if (!prof_name.empty()) {
                                existing_it->profile_name = std::move(prof_name);
                                existing_it->is_auto_connect = QueryProfileIsAutoConnect(
                                    wlan, client_handle, if_guid, existing_it->profile_name);
                            }
                        }
                        if (sig > prev_sig || (sig == prev_sig && net_auth > existing_it->auth_algo)) {
                            existing_it->auth_algo = net_auth;
                            existing_it->cipher_algo = net_cipher;
                        }
                    } else {
                        WifiNetworkEntry entry{};
                        entry.ssid = std::move(ssid);
                        entry.signal_quality = sig;
                        entry.is_connected = connected;
                        entry.has_internet = connected ? connected_has_internet : true;
                        entry.is_secured = secured;
                        entry.has_saved_profile = has_profile;
                        entry.profile_name = std::move(prof_name);
                        if (entry.has_saved_profile && !entry.profile_name.empty()) {
                            entry.is_auto_connect = QueryProfileIsAutoConnect(
                                wlan, client_handle, if_guid, entry.profile_name);
                        }
                        entry.auth_algo = net_auth;
                        entry.cipher_algo = net_cipher;
                        results.push_back(std::move(entry));
                    }
                }
                wlan.FreeMemory(avail_list);
            }
        }
        wlan.FreeMemory(if_list);
    }

    wlan.CloseHandle(client_handle, nullptr);

    std::sort(results.begin(), results.end(), [](const WifiNetworkEntry& a, const WifiNetworkEntry& b) {
        if (a.is_connected != b.is_connected) {
            return a.is_connected > b.is_connected;
        }
        if (a.has_saved_profile != b.has_saved_profile) {
            return a.has_saved_profile > b.has_saved_profile;
        }
        if (a.signal_quality != b.signal_quality) {
            return a.signal_quality > b.signal_quality;
        }
        return a.ssid < b.ssid;
    });

    return results;
}

[[nodiscard]] std::wstring BuildWlanProfileXmlInternal(
    std::wstring_view ssid,
    std::optional<std::wstring_view> password_opt,
    uint32_t auth_algo,
    uint32_t cipher_algo,
    bool auto_connect,
    bool include_v4_transition_mode) {
    const std::wstring escaped_ssid = RadioNetworkService::EscapeXmlText(ssid);
    const std::wstring ssid_hex = EncodeUtf8HexUpper(ssid);

    const bool has_key = password_opt.has_value() && !password_opt->empty();
    const bool is_owe = !has_key && (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE));
    const bool is_open = !has_key && !is_owe &&
                         (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_OPEN) &&
                          cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_NONE));

    std::wstring_view auth_str = L"WPA2PSK";
    std::wstring_view enc_str = L"AES";
    std::wstring_view key_type_str = L"passPhrase";
    bool emit_transition_mode = false;

    if (is_open) {
        auth_str = L"open";
        enc_str = L"none";
    } else if (is_owe) {
        auth_str = L"OWE";
        enc_str = L"AES";
        emit_transition_mode = include_v4_transition_mode;
    } else if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE)) {
        auth_str = L"WPA3SAE";
        enc_str = (cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_GCMP_256))
            ? L"GCMP256"
            : L"AES";
        emit_transition_mode = include_v4_transition_mode;
    } else if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA_PSK)) {
        auth_str = L"WPAPSK";
        enc_str = (cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_TKIP)) ? L"TKIP" : L"AES";
    } else if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_SHARED_KEY) ||
               cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_WEP) ||
               cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_WEP40) ||
               cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_WEP104)) {
        auth_str = L"open";
        enc_str = L"WEP";
        key_type_str = L"networkKey";
    } else {
        auth_str = L"WPA2PSK";
        enc_str = (cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_TKIP)) ? L"TKIP" : L"AES";
    }

    std::wstring xml;
    xml.reserve(640);
    xml.append(L"<?xml version=\"1.0\"?>\n");
    xml.append(L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n");
    xml.append(L"  <name>").append(escaped_ssid).append(L"</name>\n");
    xml.append(L"  <SSIDConfig>\n    <SSID>\n");
    if (!ssid_hex.empty()) {
        xml.append(L"      <hex>").append(ssid_hex).append(L"</hex>\n");
    }
    xml.append(L"      <name>").append(escaped_ssid).append(L"</name>\n");
    xml.append(L"    </SSID>\n  </SSIDConfig>\n");
    xml.append(L"  <connectionType>ESS</connectionType>\n");
    xml.append(auto_connect
                   ? L"  <connectionMode>auto</connectionMode>\n"
                   : L"  <connectionMode>manual</connectionMode>\n");
    xml.append(L"  <MSM>\n    <security>\n      <authEncryption>\n");
    xml.append(L"        <authentication>").append(auth_str).append(L"</authentication>\n");
    xml.append(L"        <encryption>").append(enc_str).append(L"</encryption>\n");
    xml.append(L"        <useOneX>false</useOneX>\n");
    if (emit_transition_mode) {
        xml.append(
            L"        <transitionMode xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v4\">true</transitionMode>\n");
    }
    xml.append(L"      </authEncryption>\n");
    if (!is_open && !is_owe && has_key) {
        const std::wstring escaped_key = RadioNetworkService::EscapeXmlText(*password_opt);
        xml.append(L"      <sharedKey>\n");
        xml.append(L"        <keyType>").append(key_type_str).append(L"</keyType>\n");
        xml.append(L"        <protected>false</protected>\n");
        xml.append(L"        <keyMaterial>").append(escaped_key).append(L"</keyMaterial>\n");
        xml.append(L"      </sharedKey>\n");
    }
    xml.append(L"    </security>\n  </MSM>\n");
    xml.append(L"</WLANProfile>");
    return xml;
}

[[nodiscard]] constexpr bool IsWlanAuthFailureReason(
    WLAN_REASON_CODE code,
    uint32_t auth_algo = 0,
    bool supplied_pw = false) noexcept {
    if (code == WLAN_REASON_CODE_SUCCESS) {
        return false;
    }
    if ((code & 0xFFFF0000u) == WLAN_REASON_CODE_MSMSEC_BASE) {
        return code != WLAN_REASON_CODE_MSMSEC_CANCELLED &&
               code != WLAN_REASON_CODE_MSMSEC_NIC_FAILURE;
    }
    switch (code) {
        case WLAN_REASON_CODE_KEY_MISMATCH:
        case WLAN_REASON_CODE_PRE_SECURITY_FAILURE:
        case WLAN_REASON_CODE_START_SECURITY_FAILURE:
        case WLAN_REASON_CODE_SECURITY_FAILURE:
        case WLAN_REASON_CODE_SECURITY_TIMEOUT:
        case WLAN_REASON_CODE_ROAMING_SECURITY_FAILURE:
        case WLAN_REASON_CODE_TOO_MANY_SECURITY_ATTEMPTS:
            return true;
        case WLAN_REASON_CODE_ASSOCIATION_FAILURE:
            return supplied_pw &&
                   (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE));
        default:
            return false;
    }
}

[[nodiscard]] DWORD SetWlanProfileWithFallback(
    const WlanDynamicApi& wlan,
    HANDLE client_handle,
    const GUID& if_guid,
    const std::wstring& xml,
    DWORD* out_reason_code = nullptr) noexcept {
    if (out_reason_code) {
        *out_reason_code = 0;
    }
    if (!wlan.SetProfile) {
        return ERROR_NOT_SUPPORTED;
    }
    DWORD reason = 0;
    DWORD err = wlan.SetProfile(
        client_handle,
        &if_guid,
        0,
        xml.c_str(),
        nullptr,
        TRUE,
        nullptr,
        &reason);
    if (err == ERROR_ACCESS_DENIED) {
        reason = 0;
        err = wlan.SetProfile(
            client_handle,
            &if_guid,
            WLAN_PROFILE_USER,
            xml.c_str(),
            nullptr,
            TRUE,
            nullptr,
            &reason);
    }
    if (out_reason_code) {
        *out_reason_code = reason;
    }
    return err;
}

struct WifiConnectAttemptSync {
    std::mutex& mutex;
    std::condition_variable& cv;
    const std::atomic<bool>& stop_requested;
    bool& attempt_active;
    std::wstring& target_ssid;
    std::wstring& target_profile;
    bool& attempt_failed;
    bool& complete_received;
    uint32_t& fail_reason_code;
    uint32_t& complete_reason_code;
};

struct WifiConnectOutcome {
    bool ok = false;
    bool is_error = false;
    bool auth_failed = false;
    std::wstring status_msg;
};

[[nodiscard]] WifiConnectOutcome PerformWifiConnect(
    const std::wstring& ssid,
    const std::optional<std::wstring>& password_opt,
    bool auto_connect,
    WifiConnectAttemptSync& sync) noexcept {
    WifiConnectOutcome outcome{};
    if (ssid.empty()) {
        return outcome;
    }

    auto make_generic_fail_msg = []() -> std::wstring {
        return TrZhEnC(L"无法连接到此网络", L"Can't connect to this network");
    };
    auto make_invalid_pw_msg = []() -> std::wstring {
        return TrZhEnC(
            L"密码长度或格式无效（需至少 8 个字符）",
            L"Invalid password format (at least 8 characters required)");
    };
    auto make_wrong_key_msg = []() -> std::wstring {
        return TrZhEnC(
            L"网络安全密钥不正确，请重试",
            L"Incorrect network security key, please try again");
    };

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.Connect || !wlan.GetAvailableNetworkList) {
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    const bool was_connected_to_target = (QueryConnectedSsidViaWlanApi() == ssid);

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS || client_handle == nullptr) {
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    struct ClientHandleGuard {
        const WlanDynamicApi& api;
        HANDLE handle = nullptr;
        ~ClientHandleGuard() noexcept {
            if (handle != nullptr) {
                api.CloseHandle(handle, nullptr);
            }
        }
    } handle_guard{wlan, client_handle};

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) != ERROR_SUCCESS || if_list == nullptr ||
        if_list->dwNumberOfItems == 0) {
        if (if_list != nullptr) {
            wlan.FreeMemory(if_list);
        }
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    // Select best interface: prefer one where target SSID is visible, falling back to first ready interface.
    GUID if_guid = if_list->InterfaceInfo[0].InterfaceGuid;
    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        if (if_list->InterfaceInfo[i].isState != wlan_interface_state_not_ready) {
            if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            break;
        }
    }

    bool found_in_avail = false;
    uint32_t best_avail_sig = 0;
    bool has_profile = false;
    bool is_secured = true;
    uint32_t auth_algo = DOT11_AUTH_ALGO_RSNA_PSK;
    uint32_t cipher_algo = DOT11_CIPHER_ALGO_CCMP;
    std::wstring profile_name = ssid;

    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        const GUID& cand_guid = if_list->InterfaceInfo[i].InterfaceGuid;
        PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
        if (wlan.GetAvailableNetworkList(client_handle, &cand_guid, 0, nullptr, &avail_list) == ERROR_SUCCESS &&
            avail_list != nullptr) {
            bool if_found = false;
            uint32_t if_sig = 0;
            bool if_has_prof = false;
            std::wstring if_prof_name;
            bool if_secured = false;
            uint32_t if_auth = DOT11_AUTH_ALGO_RSNA_PSK;
            uint32_t if_cipher = DOT11_CIPHER_ALGO_CCMP;

            for (DWORD n = 0; n < avail_list->dwNumberOfItems; ++n) {
                const WLAN_AVAILABLE_NETWORK& net = avail_list->Network[n];
                if (DecodeDot11Ssid(net.dot11Ssid) != ssid) {
                    continue;
                }
                const uint32_t sig = std::clamp<uint32_t>(net.wlanSignalQuality, 0u, 100u);
                const uint32_t net_auth = static_cast<uint32_t>(net.dot11DefaultAuthAlgorithm);
                const uint32_t net_cipher = static_cast<uint32_t>(net.dot11DefaultCipherAlgorithm);
                const bool net_secured = (net.bSecurityEnabled != FALSE) &&
                                         (net_auth != static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE));
                const bool net_has_prof = ((net.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0) ||
                                          (net.strProfileName[0] != L'\0');

                if (!if_found) {
                    if_found = true;
                    if_sig = sig;
                    if_secured = net_secured;
                    if_auth = net_auth;
                    if_cipher = net_cipher;
                } else {
                    if_secured = if_secured || net_secured;
                    if (sig > if_sig || (sig == if_sig && net_auth > if_auth)) {
                        if_sig = sig;
                        if_auth = net_auth;
                        if_cipher = net_cipher;
                    }
                }

                if (net_has_prof) {
                    if_has_prof = true;
                    if (if_prof_name.empty() && net.strProfileName[0] != L'\0') {
                        if_prof_name = net.strProfileName;
                    }
                }
            }
            wlan.FreeMemory(avail_list);

            if (if_found && (!found_in_avail || if_sig > best_avail_sig)) {
                found_in_avail = true;
                best_avail_sig = if_sig;
                if_guid = cand_guid;
                has_profile = if_has_prof;
                is_secured = if_secured;
                auth_algo = if_auth;
                cipher_algo = if_cipher;
                profile_name = if_prof_name.empty() ? ssid : std::move(if_prof_name);
            }
        }
    }

    wlan.FreeMemory(if_list);
    if_list = nullptr;

    if ((!has_profile || profile_name.empty()) && wlan.GetProfileList != nullptr) {
        PWLAN_PROFILE_INFO_LIST prof_list = nullptr;
        if (wlan.GetProfileList(client_handle, &if_guid, nullptr, &prof_list) == ERROR_SUCCESS &&
            prof_list != nullptr) {
            for (DWORD p = 0; p < prof_list->dwNumberOfItems; ++p) {
                if (ssid == prof_list->ProfileInfo[p].strProfileName) {
                    has_profile = true;
                    profile_name = ssid;
                    break;
                }
            }
            wlan.FreeMemory(prof_list);
        }
    }
    if (profile_name.empty()) {
        profile_name = ssid;
    }

    const bool had_prior_profile = has_profile;
    const std::wstring prior_profile_name = profile_name;
    std::wstring prior_profile_xml;
    DWORD prior_profile_flags = 0;
    bool wrote_profile = false;

    const bool supplied_pw = password_opt.has_value() && !password_opt->empty();
    uint32_t eff_auth_algo = auth_algo;
    uint32_t eff_cipher_algo = cipher_algo;
    if (!is_secured) {
        if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE)) {
            eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE);
            eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
        } else {
            eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_OPEN);
            eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_NONE);
        }
    }

    if (supplied_pw || (!had_prior_profile && !is_secured)) {
        if (!wlan.SetProfile) {
            outcome.is_error = true;
            outcome.status_msg = make_generic_fail_msg();
            return outcome;
        }

        if (had_prior_profile && supplied_pw && wlan.GetProfile != nullptr && !prior_profile_name.empty()) {
            LPWSTR raw_prior = nullptr;
            DWORD pflags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
            DWORD granted = 0;
            if (wlan.GetProfile(
                    client_handle,
                    &if_guid,
                    prior_profile_name.c_str(),
                    nullptr,
                    &raw_prior,
                    &pflags,
                    &granted) != ERROR_SUCCESS ||
                raw_prior == nullptr) {
                raw_prior = nullptr;
                pflags = 0;
                granted = 0;
                (void)wlan.GetProfile(
                    client_handle,
                    &if_guid,
                    prior_profile_name.c_str(),
                    nullptr,
                    &raw_prior,
                    &pflags,
                    &granted);
            }
            if (raw_prior != nullptr) {
                prior_profile_xml.assign(raw_prior);
                prior_profile_flags = pflags;
                wlan.FreeMemory(raw_prior);
            }
        }

        const std::optional<std::wstring_view> pw_view = supplied_pw
            ? std::optional<std::wstring_view>(*password_opt)
            : std::nullopt;
        std::wstring xml = BuildWlanProfileXmlInternal(
            ssid, pw_view, eff_auth_algo, eff_cipher_algo, auto_connect, true);

        DWORD set_reason = 0;
        DWORD set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
        if (set_err == ERROR_BAD_PROFILE &&
            (eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE) ||
             eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE))) {
            xml = BuildWlanProfileXmlInternal(
                ssid, pw_view, eff_auth_algo, eff_cipher_algo, auto_connect, false);
            set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
            if (set_err == ERROR_BAD_PROFILE && !supplied_pw &&
                eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE)) {
                eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_OPEN);
                eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_NONE);
                xml = BuildWlanProfileXmlInternal(
                    ssid, std::nullopt, eff_auth_algo, eff_cipher_algo, auto_connect, false);
                set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
            }
        }

        if (set_err != ERROR_SUCCESS) {
            outcome.is_error = true;
            outcome.auth_failed = true;
            outcome.status_msg = make_invalid_pw_msg();
            return outcome;
        }

        if (had_prior_profile && (prior_profile_flags & WLAN_PROFILE_USER) != 0) {
            DWORD user_reason = 0;
            (void)wlan.SetProfile(
                client_handle, &if_guid, WLAN_PROFILE_USER, xml.c_str(), nullptr, TRUE, nullptr, &user_reason);
        }

        wrote_profile = true;
        has_profile = true;
        profile_name = ssid;
    } else if (has_profile && !supplied_pw && wlan.GetProfile != nullptr &&
               wlan.SetProfile != nullptr && !profile_name.empty()) {
        LPWSTR raw_xml = nullptr;
        DWORD profile_flags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
        DWORD granted_access = 0;
        if (wlan.GetProfile(
                client_handle,
                &if_guid,
                profile_name.c_str(),
                nullptr,
                &raw_xml,
                &profile_flags,
                &granted_access) != ERROR_SUCCESS ||
            raw_xml == nullptr) {
            raw_xml = nullptr;
            profile_flags = 0;
            granted_access = 0;
            (void)wlan.GetProfile(
                client_handle,
                &if_guid,
                profile_name.c_str(),
                nullptr,
                &raw_xml,
                &profile_flags,
                &granted_access);
        }

        if (raw_xml != nullptr) {
            std::wstring updated_xml(raw_xml);
            wlan.FreeMemory(raw_xml);
            raw_xml = nullptr;

            if ((profile_flags & WLAN_PROFILE_GROUP_POLICY) == 0) {
                const bool current_auto = ParseProfileConnectionModeIsAuto(updated_xml);
                if (current_auto != auto_connect) {
                    const std::wstring_view target_mode = auto_connect ? L"auto" : L"manual";
                    constexpr std::wstring_view kOpenTag = L"<connectionMode>";
                    constexpr std::wstring_view kCloseTag = L"</connectionMode>";
                    const size_t open_pos = updated_xml.find(kOpenTag);
                    bool modified = false;
                    if (open_pos != std::wstring::npos) {
                        const size_t val_start = open_pos + kOpenTag.size();
                        const size_t close_pos = updated_xml.find(kCloseTag, val_start);
                        if (close_pos != std::wstring::npos) {
                            updated_xml.replace(val_start, close_pos - val_start, target_mode);
                            modified = true;
                        }
                    } else {
                        constexpr std::wstring_view kConnTypeClose = L"</connectionType>";
                        const size_t ct_pos = updated_xml.find(kConnTypeClose);
                        if (ct_pos != std::wstring::npos) {
                            std::wstring inserted = L"\r\n\t<connectionMode>";
                            inserted.append(target_mode);
                            inserted.append(L"</connectionMode>");
                            updated_xml.insert(ct_pos + kConnTypeClose.size(), inserted);
                            modified = true;
                        }
                    }

                    if (modified) {
                        const DWORD upd_err =
                            SetWlanProfileWithFallback(wlan, client_handle, if_guid, updated_xml);
                        if (upd_err == ERROR_SUCCESS && (profile_flags & WLAN_PROFILE_USER) != 0) {
                            DWORD user_reason = 0;
                            (void)wlan.SetProfile(
                                client_handle,
                                &if_guid,
                                WLAN_PROFILE_USER,
                                updated_xml.c_str(),
                                nullptr,
                                TRUE,
                                nullptr,
                                &user_reason);
                        }
                    }
                }
            }
        }
    }

    if (!has_profile) {
        outcome.is_error = true;
        outcome.auth_failed = true;
        outcome.status_msg = make_invalid_pw_msg();
        return outcome;
    }

    auto rollback_profile_if_needed = [&](bool is_auth_failure) noexcept {
        if (!wrote_profile) {
            return;
        }
        if (!had_prior_profile) {
            if (wlan.DeleteProfile != nullptr) {
                (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
            }
        } else if (supplied_pw) {
            bool restored = false;
            if (!prior_profile_xml.empty() &&
                (prior_profile_flags & WLAN_PROFILE_GROUP_POLICY) == 0) {
                if (SetWlanProfileWithFallback(wlan, client_handle, if_guid, prior_profile_xml) ==
                    ERROR_SUCCESS) {
                    restored = true;
                    if ((prior_profile_flags & WLAN_PROFILE_USER) != 0) {
                        DWORD user_reason = 0;
                        (void)wlan.SetProfile(
                            client_handle,
                            &if_guid,
                            WLAN_PROFILE_USER,
                            prior_profile_xml.c_str(),
                            nullptr,
                            TRUE,
                            nullptr,
                            &user_reason);
                    }
                    if (prior_profile_name != profile_name && wlan.DeleteProfile != nullptr) {
                        (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
                    }
                }
            }
            if (!restored && is_auth_failure && wlan.DeleteProfile != nullptr) {
                (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
            }
        }
    };

    {
        std::lock_guard lock(sync.mutex);
        sync.attempt_active = true;
        sync.target_ssid = ssid;
        sync.target_profile = profile_name;
        sync.attempt_failed = false;
        sync.complete_received = false;
        sync.fail_reason_code = 0;
        sync.complete_reason_code = 0;
    }

    struct ActiveAttemptGuard {
        WifiConnectAttemptSync& s;
        bool released = false;
        void Release() noexcept {
            if (!released) {
                std::lock_guard lock(s.mutex);
                s.attempt_active = false;
                s.target_ssid.clear();
                s.target_profile.clear();
                released = true;
            }
        }
        ~ActiveAttemptGuard() noexcept { Release(); }
    } attempt_guard{sync};

    DOT11_SSID dot11_ssid{};
    const bool has_dot11 = EncodeDot11SsidUtf8(ssid, dot11_ssid);

    WLAN_CONNECTION_PARAMETERS conn_params{};
    conn_params.wlanConnectionMode = wlan_connection_mode_profile;
    conn_params.strProfile = profile_name.c_str();
    conn_params.pDot11Ssid = has_dot11 ? &dot11_ssid : nullptr;
    conn_params.pDesiredBssidList = nullptr;
    conn_params.dot11BssType = dot11_BSS_type_infrastructure;
    conn_params.dwFlags = 0;

    if (wlan.Connect(client_handle, &if_guid, &conn_params, nullptr) != ERROR_SUCCESS) {
        attempt_guard.Release();
        rollback_profile_if_needed(false);
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    bool connected = false;
    GUID connected_guid{};
    bool saw_not_connected = !was_connected_to_target;
    bool complete_received = false;
    uint32_t complete_rc = 0;
    uint32_t fail_rc = 0;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8000);
    while (!sync.stop_requested.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto step_end = (std::min)(deadline, now + std::chrono::milliseconds(200));
        {
            std::unique_lock lock(sync.mutex);
            sync.cv.wait_until(lock, step_end, [&sync]() {
                return sync.stop_requested.load(std::memory_order_relaxed) ||
                       sync.complete_received;
            });
            complete_received = sync.complete_received;
            complete_rc = sync.complete_reason_code;
            fail_rc = sync.fail_reason_code;
        }

        if (sync.stop_requested.load(std::memory_order_acquire)) {
            break;
        }

        GUID cand_guid{};
        const std::wstring cur_ssid = QueryConnectedSsidViaWlanApi(nullptr, &cand_guid);
        if (cur_ssid != ssid) {
            saw_not_connected = true;
        }

        if (complete_received) {
            if (complete_rc == WLAN_REASON_CODE_SUCCESS || cur_ssid == ssid) {
                connected = true;
                connected_guid = !IsZeroGuid(cand_guid) ? cand_guid : if_guid;
            }
            break;
        }

        if (cur_ssid == ssid && (saw_not_connected || !supplied_pw)) {
            connected = true;
            connected_guid = !IsZeroGuid(cand_guid) ? cand_guid : if_guid;
            break;
        }
    }

    attempt_guard.Release();

    if (!connected) {
        if (sync.stop_requested.load(std::memory_order_acquire)) {
            rollback_profile_if_needed(false);
            return outcome;
        }

        const bool auth_failed =
            IsWlanAuthFailureReason(fail_rc, eff_auth_algo, supplied_pw) ||
            IsWlanAuthFailureReason(complete_rc, eff_auth_algo, supplied_pw);
        rollback_profile_if_needed(auth_failed);

        outcome.ok = false;
        outcome.is_error = true;
        outcome.auth_failed = auth_failed;
        outcome.status_msg = auth_failed ? make_wrong_key_msg() : make_generic_fail_msg();
        return outcome;
    }

    if (!sync.stop_requested.load(std::memory_order_acquire)) {
        bool wlan_has_inet = false;
        std::vector<ActiveNetworkConnectionEntry> dummy_conns;
        QueryActiveConnectionsAndWlanInternet(
            true,
            ssid,
            connected_guid,
            nullptr,
            false,
            false,
            false,
            wlan_has_inet,
            dummy_conns);
        for (int step = 0;
             step < 4 && !wlan_has_inet && !sync.stop_requested.load(std::memory_order_acquire);
             ++step) {
            {
                std::unique_lock lock(sync.mutex);
                sync.cv.wait_for(lock, std::chrono::milliseconds(200), [&sync]() {
                    return sync.stop_requested.load(std::memory_order_relaxed);
                });
            }
            if (sync.stop_requested.load(std::memory_order_acquire)) {
                break;
            }
            QueryActiveConnectionsAndWlanInternet(
                true,
                ssid,
                connected_guid,
                nullptr,
                false,
                false,
                false,
                wlan_has_inet,
                dummy_conns);
        }
    }

    outcome.ok = true;
    return outcome;
}

void QueryWlanRadioStateViaWlanApi(bool& out_supported, bool& out_enabled) noexcept {
    out_supported = false;
    out_enabled = false;

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.QueryInterface) {
        return;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
        return;
    }

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS &&
        if_list != nullptr) {
        out_supported = (if_list->dwNumberOfItems > 0);
        for (DWORD i = 0; i < if_list->dwNumberOfItems && !out_enabled; ++i) {
            const GUID& if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            DWORD data_size = 0;
            PVOID data_ptr = nullptr;
            WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
            if (wlan.QueryInterface(
                    client_handle,
                    &if_guid,
                    wlan_intf_opcode_radio_state,
                    nullptr,
                    &data_size,
                    &data_ptr,
                    &opcode_type) == ERROR_SUCCESS &&
                data_ptr != nullptr) {
                if (data_size >= offsetof(WLAN_RADIO_STATE, PhyRadioState)) {
                    const auto* rs = static_cast<const WLAN_RADIO_STATE*>(data_ptr);
                    const DWORD count = (std::min<DWORD>)(rs->dwNumberOfPhys, WLAN_MAX_PHY_INDEX);
                    for (DWORD p = 0; p < count; ++p) {
                        if (rs->PhyRadioState[p].dot11SoftwareRadioState == dot11_radio_state_on &&
                            rs->PhyRadioState[p].dot11HardwareRadioState != dot11_radio_state_off) {
                            out_enabled = true;
                            break;
                        }
                    }
                }
                wlan.FreeMemory(data_ptr);
            }
        }
        wlan.FreeMemory(if_list);
    }

    wlan.CloseHandle(client_handle, nullptr);
}

void SetWlanInterfaceRadioAndAutoconf(
    bool turn_on,
    bool set_software_radio) noexcept {
    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.SetInterface) {
        return;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
        return;
    }

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS &&
        if_list != nullptr) {
        for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
            const GUID& if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            if (set_software_radio) {
                bool any_phy_set = false;
                if (wlan.QueryInterface != nullptr) {
                    DWORD data_size = 0;
                    PVOID data_ptr = nullptr;
                    WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                    if (wlan.QueryInterface(
                            client_handle,
                            &if_guid,
                            wlan_intf_opcode_radio_state,
                            nullptr,
                            &data_size,
                            &data_ptr,
                            &opcode_type) == ERROR_SUCCESS &&
                        data_ptr != nullptr) {
                        if (data_size >= offsetof(WLAN_RADIO_STATE, PhyRadioState)) {
                            const auto* rs = static_cast<const WLAN_RADIO_STATE*>(data_ptr);
                            const DWORD count =
                                (std::min<DWORD>)(rs->dwNumberOfPhys, WLAN_MAX_PHY_INDEX);
                            for (DWORD p = 0; p < count; ++p) {
                                WLAN_PHY_RADIO_STATE phy_state{};
                                phy_state.dwPhyIndex = rs->PhyRadioState[p].dwPhyIndex;
                                phy_state.dot11SoftwareRadioState =
                                    turn_on ? dot11_radio_state_on : dot11_radio_state_off;
                                phy_state.dot11HardwareRadioState = dot11_radio_state_unknown;
                                if (wlan.SetInterface(
                                        client_handle,
                                        &if_guid,
                                        wlan_intf_opcode_radio_state,
                                        sizeof(WLAN_PHY_RADIO_STATE),
                                        &phy_state,
                                        nullptr) == ERROR_SUCCESS) {
                                    any_phy_set = true;
                                }
                            }
                        }
                        wlan.FreeMemory(data_ptr);
                    }
                }
                if (!any_phy_set) {
                    WLAN_PHY_RADIO_STATE phy_state{};
                    phy_state.dwPhyIndex = 0;
                    phy_state.dot11SoftwareRadioState =
                        turn_on ? dot11_radio_state_on : dot11_radio_state_off;
                    phy_state.dot11HardwareRadioState = dot11_radio_state_unknown;
                    (void)wlan.SetInterface(
                        client_handle,
                        &if_guid,
                        wlan_intf_opcode_radio_state,
                        sizeof(WLAN_PHY_RADIO_STATE),
                        &phy_state,
                        nullptr);
                }
            }

            if (turn_on) {
                BOOL autoconf_enabled = TRUE;
                (void)wlan.SetInterface(
                    client_handle,
                    &if_guid,
                    wlan_intf_opcode_autoconf_enabled,
                    sizeof(BOOL),
                    &autoconf_enabled,
                    nullptr);
            }
        }
        wlan.FreeMemory(if_list);
    }

    wlan.CloseHandle(client_handle, nullptr);
}

void TryInitiateIdleAutoConnect(
    const WlanDynamicApi& shared_wlan,
    HANDLE persistent_handle,
    const std::vector<WifiNetworkEntry>& wifi_networks) noexcept {
    const WifiNetworkEntry* best_candidate = nullptr;
    for (const WifiNetworkEntry& entry : wifi_networks) {
        if (!entry.has_saved_profile || !entry.is_auto_connect || entry.ssid.empty()) {
            continue;
        }
        if (best_candidate == nullptr || entry.signal_quality > best_candidate->signal_quality) {
            best_candidate = &entry;
        }
    }
    if (best_candidate == nullptr) {
        return;
    }

    WlanDynamicApi local_wlan;
    const WlanDynamicApi& wlan =
        (shared_wlan.IsValid() && shared_wlan.Connect != nullptr) ? shared_wlan : local_wlan;
    if (!wlan.IsValid() || !wlan.Connect) {
        return;
    }

    HANDLE client_handle = persistent_handle;
    bool owns_handle = false;
    if (client_handle == nullptr) {
        DWORD negotiated_ver = 0;
        if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
            client_handle == nullptr) {
            return;
        }
        owns_handle = true;
    }

    const std::wstring target_profile =
        !best_candidate->profile_name.empty() ? best_candidate->profile_name : best_candidate->ssid;

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS &&
        if_list != nullptr) {
        bool any_busy_or_connected = false;
        GUID idle_guid{};
        bool has_idle_guid = false;

        for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
            const WLAN_INTERFACE_INFO& info = if_list->InterfaceInfo[i];
            if (info.isState == wlan_interface_state_connected ||
                info.isState == wlan_interface_state_associating ||
                info.isState == wlan_interface_state_authenticating ||
                info.isState == wlan_interface_state_discovering) {
                any_busy_or_connected = true;
                break;
            }
            if (info.isState == wlan_interface_state_disconnected) {
                if (!has_idle_guid) {
                    idle_guid = info.InterfaceGuid;
                    has_idle_guid = true;
                }
                if (wlan.GetProfileList != nullptr) {
                    PWLAN_PROFILE_INFO_LIST prof_list = nullptr;
                    if (wlan.GetProfileList(client_handle, &info.InterfaceGuid, nullptr, &prof_list) ==
                            ERROR_SUCCESS &&
                        prof_list != nullptr) {
                        for (DWORD p = 0; p < prof_list->dwNumberOfItems; ++p) {
                            if (target_profile == prof_list->ProfileInfo[p].strProfileName) {
                                idle_guid = info.InterfaceGuid;
                                break;
                            }
                        }
                        wlan.FreeMemory(prof_list);
                    }
                }
            }
        }

        if (!any_busy_or_connected && has_idle_guid) {
            DOT11_SSID dot11_ssid{};
            const bool has_dot11 = EncodeDot11SsidUtf8(best_candidate->ssid, dot11_ssid);

            WLAN_CONNECTION_PARAMETERS conn_params{};
            conn_params.wlanConnectionMode = wlan_connection_mode_profile;
            conn_params.strProfile = target_profile.c_str();
            conn_params.pDot11Ssid = has_dot11 ? &dot11_ssid : nullptr;
            conn_params.pDesiredBssidList = nullptr;
            conn_params.dot11BssType = dot11_BSS_type_infrastructure;
            conn_params.dwFlags = 0;

            (void)wlan.Connect(client_handle, &idle_guid, &conn_params, nullptr);
        }

        wlan.FreeMemory(if_list);
    }

    if (owns_handle) {
        wlan.CloseHandle(client_handle, nullptr);
    }
}

void PerformWifiForget(
    const std::wstring& ssid,
    const std::atomic<bool>& stop_flag) noexcept {
    if (ssid.empty()) {
        return;
    }

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.DeleteProfile) {
        return;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
        return;
    }

    bool disconnected_any = false;
    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS &&
        if_list != nullptr) {
        for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
            const WLAN_INTERFACE_INFO& info = if_list->InterfaceInfo[i];
            const GUID& if_guid = info.InterfaceGuid;

            std::vector<std::wstring> target_profiles;
            auto add_unique_profile = [&](std::wstring_view name) {
                if (name.empty()) {
                    return;
                }
                for (const auto& existing : target_profiles) {
                    if (existing == name) {
                        return;
                    }
                }
                target_profiles.emplace_back(name);
            };

            bool is_connected_to_target = false;
            if (info.isState == wlan_interface_state_connected && wlan.QueryInterface != nullptr) {
                DWORD data_size = 0;
                PVOID data_ptr = nullptr;
                WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                if (wlan.QueryInterface(
                        client_handle,
                        &if_guid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &data_size,
                        &data_ptr,
                        &opcode_type) == ERROR_SUCCESS &&
                    data_ptr != nullptr) {
                    if (data_size >= sizeof(WLAN_CONNECTION_ATTRIBUTES)) {
                        const auto* conn_attr =
                            static_cast<const WLAN_CONNECTION_ATTRIBUTES*>(data_ptr);
                        const std::wstring cur_ssid =
                            DecodeDot11Ssid(conn_attr->wlanAssociationAttributes.dot11Ssid);
                        if (cur_ssid == ssid || conn_attr->strProfileName == ssid) {
                            is_connected_to_target = true;
                            if (conn_attr->strProfileName[0] != L'\0') {
                                add_unique_profile(conn_attr->strProfileName);
                            }
                        }
                    }
                    wlan.FreeMemory(data_ptr);
                }
            }

            if (wlan.GetAvailableNetworkList != nullptr) {
                PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
                if (wlan.GetAvailableNetworkList(client_handle, &if_guid, 0, nullptr, &avail_list) ==
                        ERROR_SUCCESS &&
                    avail_list != nullptr) {
                    for (DWORD n = 0; n < avail_list->dwNumberOfItems; ++n) {
                        const WLAN_AVAILABLE_NETWORK& net = avail_list->Network[n];
                        if (DecodeDot11Ssid(net.dot11Ssid) == ssid) {
                            if (net.strProfileName[0] != L'\0') {
                                add_unique_profile(net.strProfileName);
                            }
                            if ((net.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0) {
                                is_connected_to_target = true;
                            }
                        }
                    }
                    wlan.FreeMemory(avail_list);
                }
            }

            add_unique_profile(ssid);

            if (is_connected_to_target && wlan.Disconnect != nullptr) {
                (void)wlan.Disconnect(client_handle, &if_guid, nullptr);
                disconnected_any = true;
            }

            for (const auto& prof_name : target_profiles) {
                (void)wlan.DeleteProfile(client_handle, &if_guid, prof_name.c_str(), nullptr);
            }
        }
        wlan.FreeMemory(if_list);
    }

    wlan.CloseHandle(client_handle, nullptr);

    if (disconnected_any) {
        for (int step = 0; step < 3 && !stop_flag.load(std::memory_order_acquire); ++step) {
            ::Sleep(40);
        }
    }
}

void PerformWifiDisconnect() noexcept {
    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.Disconnect) {
        return;
    }
    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) == ERROR_SUCCESS && client_handle != nullptr) {
        PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
        if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS && if_list != nullptr) {
            for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
                (void)wlan.Disconnect(client_handle, &if_list->InterfaceInfo[i].InterfaceGuid, nullptr);
            }
            wlan.FreeMemory(if_list);
        }
        wlan.CloseHandle(client_handle, nullptr);
    }
}

void QueryWlanConnectionState(
    bool query_wlan,
    bool& out_connected,
    bool& out_wlan_has_internet,
    std::wstring& out_ssid,
    uint32_t& out_signal_quality,
    bool& out_ethernet_connected,
    std::vector<ActiveNetworkConnectionEntry>& out_active_connections) noexcept {
    out_connected = false;
    out_wlan_has_internet = false;
    out_ssid.clear();
    out_signal_quality = 0;
    out_ethernet_connected = false;
    out_active_connections.clear();

    bool fallback_wlan_inet = false;
    bool fallback_eth_inet = false;

    try {
        auto inspect_profile = [&](const ConnectionProfile& profile) -> bool {
            if (!profile) {
                return false;
            }
            const auto level = profile.GetNetworkConnectivityLevel();
            if (level == NetworkConnectivityLevel::None) {
                return false;
            }
            if (!profile.IsWlanConnectionProfile() && !profile.IsWwanConnectionProfile()) {
                out_ethernet_connected = true;
                if (level == NetworkConnectivityLevel::InternetAccess) {
                    fallback_eth_inet = true;
                }
                return false;
            }
            if (!query_wlan || !profile.IsWlanConnectionProfile()) {
                return false;
            }
            out_connected = true;
            if (level == NetworkConnectivityLevel::InternetAccess) {
                fallback_wlan_inet = true;
            }
            if (auto sig = profile.GetSignalBars()) {
                out_signal_quality = std::clamp<uint32_t>(static_cast<uint32_t>(sig.Value()) * 20u, 0u, 100u);
            }
            if (auto wlan_details = profile.WlanConnectionProfileDetails()) {
                out_ssid = std::wstring(wlan_details.GetConnectedSsid());
            }
            if (out_ssid.empty()) {
                out_ssid = std::wstring(profile.ProfileName());
            }
            return !out_ssid.empty();
        };

        if (ConnectionProfile internet_profile = NetworkInformation::GetInternetConnectionProfile()) {
            (void)inspect_profile(internet_profile);
        }

        if ((!query_wlan || !out_connected) || !out_ethernet_connected) {
            if (auto profiles = NetworkInformation::GetConnectionProfiles()) {
                for (const auto& profile : profiles) {
                    (void)inspect_profile(profile);
                }
            }
        }
    } catch (...) {
    }

    GUID wlan_guid{};
    std::vector<GUID> disconnected_wlan_guids;
    bool wlan_api_enumerated = false;
    uint32_t wlan_sig = 0;
    std::wstring fallback_ssid = QueryConnectedSsidViaWlanApi(
        &wlan_sig, &wlan_guid, &disconnected_wlan_guids, &wlan_api_enumerated);

    if (query_wlan) {
        if (wlan_api_enumerated && IsZeroGuid(wlan_guid)) {
            out_connected = false;
            out_ssid.clear();
            out_signal_quality = 0;
        } else {
            if (wlan_sig > 0) {
                out_signal_quality = wlan_sig;
            }
            if (!IsZeroGuid(wlan_guid) || !fallback_ssid.empty()) {
                out_connected = true;
                if (!fallback_ssid.empty()) {
                    out_ssid = std::move(fallback_ssid);
                }
            }
        }
    } else {
        if (!IsZeroGuid(wlan_guid)) {
            disconnected_wlan_guids.push_back(wlan_guid);
            wlan_guid = GUID{};
        }
    }

    QueryActiveConnectionsAndWlanInternet(
        query_wlan ? out_connected : false,
        out_ssid,
        wlan_guid,
        &disconnected_wlan_guids,
        out_ethernet_connected,
        fallback_wlan_inet,
        fallback_eth_inet,
        out_wlan_has_internet,
        out_active_connections);
}

[[nodiscard]] constexpr HotspotBand ToHotspotBand(TetheringWiFiBand band) noexcept {
    switch (band) {
        case TetheringWiFiBand::TwoPointFourGigahertz:
            return HotspotBand::Band2_4GHz;
        case TetheringWiFiBand::FiveGigahertz:
            return HotspotBand::Band5GHz;
        case TetheringWiFiBand::SixGigahertz:
            return HotspotBand::Band6GHz;
        case TetheringWiFiBand::Auto:
        default:
            return HotspotBand::Auto;
    }
}

[[nodiscard]] constexpr TetheringWiFiBand ToWinRtTetheringBand(HotspotBand band) noexcept {
    switch (band) {
        case HotspotBand::Band2_4GHz:
            return TetheringWiFiBand::TwoPointFourGigahertz;
        case HotspotBand::Band5GHz:
            return TetheringWiFiBand::FiveGigahertz;
        case HotspotBand::Band6GHz:
            return TetheringWiFiBand::SixGigahertz;
        case HotspotBand::Auto:
        default:
            return TetheringWiFiBand::Auto;
    }
}

[[nodiscard]] bool IsValidHotspotSsid(std::wstring_view ssid) noexcept {
    if (ssid.empty()) {
        return false;
    }
    for (wchar_t ch : ssid) {
        if (ch < 0x20) {
            return false;
        }
    }
    const int utf8_len = ::WideCharToMultiByte(
        CP_UTF8, 0, ssid.data(), static_cast<int>(ssid.size()), nullptr, 0, nullptr, nullptr);
    return utf8_len >= 1 && utf8_len <= 32;
}

[[nodiscard]] constexpr bool IsValidHotspotPassphrase(std::wstring_view passphrase) noexcept {
    if (passphrase.size() >= 8 && passphrase.size() <= 63) {
        for (wchar_t ch : passphrase) {
            if (ch < 0x20 || ch > 0x7E) {
                return false;
            }
        }
        return true;
    }
    if (passphrase.size() == 64) {
        for (wchar_t ch : passphrase) {
            const bool is_hex = (ch >= L'0' && ch <= L'9') ||
                                (ch >= L'a' && ch <= L'f') ||
                                (ch >= L'A' && ch <= L'F');
            if (!is_hex) {
                return false;
            }
        }
        return true;
    }
    return false;
}

[[nodiscard]] std::wstring FormatTetheringStartError(
    TetheringOperationStatus status,
    bool is_en) {
    switch (status) {
        case TetheringOperationStatus::WiFiDeviceOff:
            return is_en ? L"Wi-Fi is turned off" : std::wstring(ZhUi(L"WLAN 已关闭"));
        case TetheringOperationStatus::NetworkLimitedConnectivity:
            return is_en ? L"No internet connection to share" : std::wstring(ZhUi(L"无可用共享网络连接"));
        case TetheringOperationStatus::BandInterference:
        case TetheringOperationStatus::RadioRestriction:
            return is_en
                ? L"Selected band unavailable, try another band"
                : std::wstring(ZhUi(L"当前频段不可用，请尝试切换频段"));
        case TetheringOperationStatus::OperationInProgress:
            return is_en ? L"Operation in progress" : std::wstring(ZhUi(L"操作正在进行中"));
        default:
            return is_en ? L"Failed to start hotspot" : std::wstring(ZhUi(L"开启热点失败"));
    }
}

[[nodiscard]] NetworkOperatorTetheringManager TryCreateTetheringManager(bool& out_supported) noexcept {
    out_supported = false;

    auto try_from_profile = [](const ConnectionProfile& profile) noexcept -> NetworkOperatorTetheringManager {
        if (!profile) {
            return nullptr;
        }
        try {
            const TetheringCapability cap =
                NetworkOperatorTetheringManager::GetTetheringCapabilityFromConnectionProfile(profile);
            if (cap == TetheringCapability::DisabledByHardwareLimitation ||
                cap == TetheringCapability::DisabledByGroupPolicy ||
                cap == TetheringCapability::DisabledBySku) {
                return nullptr;
            }
            return NetworkOperatorTetheringManager::CreateFromConnectionProfile(profile);
        } catch (...) {
            return nullptr;
        }
    };

    try {
        if (ConnectionProfile internet_profile = NetworkInformation::GetInternetConnectionProfile()) {
            if (auto mgr = try_from_profile(internet_profile)) {
                out_supported = true;
                return mgr;
            }
        }

        if (auto profiles = NetworkInformation::GetConnectionProfiles()) {
            for (const ConnectionProfile& profile : profiles) {
                if (auto mgr = try_from_profile(profile)) {
                    out_supported = true;
                    return mgr;
                }
            }
        }
    } catch (...) {
    }

    return nullptr;
}

void QueryHotspotState(RadioNetworkSnapshot& snap) noexcept {
    bool hotspot_supported = false;
    auto tethering_mgr = TryCreateTetheringManager(hotspot_supported);
    if (!tethering_mgr) {
        return;
    }

    snap.hotspot_supported = hotspot_supported;

    try {
        const auto op_state = tethering_mgr.TetheringOperationalState();
        snap.hotspot_enabled =
            (op_state == TetheringOperationalState::On ||
             op_state == TetheringOperationalState::InTransition);
        snap.hotspot_busy = (op_state == TetheringOperationalState::InTransition);
        snap.hotspot_client_count = tethering_mgr.ClientCount();
    } catch (...) {
    }

    try {
        const uint32_t mc = tethering_mgr.MaxClientCount();
        if (mc > 0) {
            snap.hotspot_max_client_count = mc;
        }
    } catch (...) {
    }

    try {
        if (auto ap_cfg = tethering_mgr.GetCurrentAccessPointConfiguration()) {
            snap.hotspot_ssid = ap_cfg.Ssid().c_str();
            snap.hotspot_passphrase = ap_cfg.Passphrase().c_str();
            try {
                snap.hotspot_band = ToHotspotBand(ap_cfg.Band());
            } catch (...) {
                snap.hotspot_band = HotspotBand::Auto;
            }

            snap.hotspot_supported_bands.push_back(HotspotBand::Auto);
            constexpr std::pair<TetheringWiFiBand, HotspotBand> kBandPairs[] = {
                {TetheringWiFiBand::TwoPointFourGigahertz, HotspotBand::Band2_4GHz},
                {TetheringWiFiBand::FiveGigahertz, HotspotBand::Band5GHz},
                {TetheringWiFiBand::SixGigahertz, HotspotBand::Band6GHz},
            };
            for (const auto& [winrt_band, hb] : kBandPairs) {
                try {
                    if (ap_cfg.IsBandSupported(winrt_band)) {
                        snap.hotspot_supported_bands.push_back(hb);
                    }
                } catch (...) {
                }
            }
            if (std::find(
                    snap.hotspot_supported_bands.begin(),
                    snap.hotspot_supported_bands.end(),
                    snap.hotspot_band) == snap.hotspot_supported_bands.end()) {
                snap.hotspot_supported_bands.push_back(snap.hotspot_band);
            }
        }
    } catch (...) {
    }

    if (snap.hotspot_enabled || snap.hotspot_client_count > 0) {
        try {
            if (auto clients = tethering_mgr.GetTetheringClients()) {
                for (const NetworkOperatorTetheringClient& client : clients) {
                    if (!client) {
                        continue;
                    }
                    HotspotClientEntry entry{};
                    try {
                        std::wstring mac(client.MacAddress().c_str());
                        for (wchar_t& ch : mac) {
                            if (ch == L'-') {
                                ch = L':';
                            } else if (ch >= L'a' && ch <= L'f') {
                                ch = static_cast<wchar_t>(ch - L'a' + L'A');
                            }
                        }
                        entry.mac_address = std::move(mac);
                    } catch (...) {
                    }

                    try {
                        if (auto host_names = client.HostNames()) {
                            std::wstring ipv6_fallback;
                            for (const HostName& hn : host_names) {
                                if (!hn) {
                                    continue;
                                }
                                const HostNameType htype = hn.Type();
                                if (htype == HostNameType::DomainName) {
                                    if (entry.device_name.empty()) {
                                        std::wstring dn(hn.DisplayName().c_str());
                                        if (!dn.empty()) {
                                            if (dn.size() > 6 &&
                                                ::_wcsicmp(dn.c_str() + (dn.size() - 6), L".local") == 0) {
                                                dn.resize(dn.size() - 6);
                                            }
                                            entry.device_name = std::move(dn);
                                        }
                                    }
                                } else if (htype == HostNameType::Ipv4) {
                                    if (entry.ip_address.empty()) {
                                        std::wstring ip4(hn.CanonicalName().c_str());
                                        if (!ip4.empty()) {
                                            entry.ip_address = std::move(ip4);
                                        }
                                    }
                                } else if (htype == HostNameType::Ipv6) {
                                    if (ipv6_fallback.empty()) {
                                        std::wstring ip6(hn.CanonicalName().c_str());
                                        if (!ip6.empty()) {
                                            ipv6_fallback = std::move(ip6);
                                        }
                                    }
                                }
                            }
                            if (entry.ip_address.empty() && !ipv6_fallback.empty()) {
                                entry.ip_address = std::move(ipv6_fallback);
                            }
                        }
                    } catch (...) {
                    }

                    snap.hotspot_clients.push_back(std::move(entry));
                }
            }
        } catch (...) {
        }

        std::sort(
            snap.hotspot_clients.begin(),
            snap.hotspot_clients.end(),
            [](const HotspotClientEntry& a, const HotspotClientEntry& b) {
                if (a.mac_address != b.mac_address) {
                    return a.mac_address < b.mac_address;
                }
                if (a.ip_address != b.ip_address) {
                    return a.ip_address < b.ip_address;
                }
                return a.device_name < b.device_name;
            });

        if (snap.hotspot_clients.size() > snap.hotspot_client_count) {
            snap.hotspot_client_count = static_cast<uint32_t>(snap.hotspot_clients.size());
        }
    }
}

} // namespace

// ============================================================================
// Static XML Escaping & WLAN Profile XML Builder
// ============================================================================

std::wstring RadioNetworkService::EscapeXmlText(std::wstring_view raw) {
    std::wstring escaped;
    escaped.reserve(raw.size() + 8);
    for (wchar_t ch : raw) {
        switch (ch) {
            case L'&':  escaped.append(L"&amp;");  break;
            case L'<':  escaped.append(L"&lt;");   break;
            case L'>':  escaped.append(L"&gt;");   break;
            case L'"':  escaped.append(L"&quot;"); break;
            case L'\'': escaped.append(L"&apos;"); break;
            default:    escaped.push_back(ch);     break;
        }
    }
    return escaped;
}

std::wstring RadioNetworkService::BuildWlanProfileXml(
    std::wstring_view ssid,
    std::optional<std::wstring_view> password_opt,
    uint32_t auth_algo,
    uint32_t cipher_algo,
    bool auto_connect) {
    return BuildWlanProfileXmlInternal(
        ssid, password_opt, auth_algo, cipher_algo, auto_connect, true);
}

// ============================================================================
// RadioNetworkService Implementation
// ============================================================================

struct RadioNetworkService::SharedQueue {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<QueuedCommand> pending;
    std::atomic<bool> stop_requested{false};

    // Active Wi-Fi connection attempt state (guarded by mutex)
    bool connect_attempt_active = false;
    std::wstring connect_target_ssid;
    std::wstring connect_target_profile;
    bool connect_attempt_failed = false;
    bool connect_complete_received = false;
    uint32_t connect_fail_reason_code = 0;
    uint32_t connect_complete_reason_code = 0;

    void Enqueue(QueuedCommand cmd) {
        {
            std::lock_guard lock(mutex);
            if (stop_requested.load(std::memory_order_relaxed)) {
                return;
            }
            if (cmd.type == ActionType::Refresh || cmd.type == ActionType::ScanWifi) {
                for (const QueuedCommand& existing : pending) {
                    if (existing.type == cmd.type) {
                        return;
                    }
                }
            }
            pending.push_back(std::move(cmd));
        }
        cv.notify_one();
    }
};

RadioNetworkService::RadioNetworkService() = default;

RadioNetworkService::~RadioNetworkService() noexcept {
    Stop();
}

void RadioNetworkService::RefreshLightweightIfNeeded() noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t now_ms = ::GetTickCount64();
    const uint64_t last_ms = last_lightweight_refresh_tick_ms_.load(std::memory_order_acquire);
    if (last_ms != 0 && now_ms >= last_ms && (now_ms - last_ms) < 1500ULL) {
        return;
    }
    RefreshLightweightConnectivity();
}

void RadioNetworkService::RefreshLightweightConnectivity() noexcept {
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    last_lightweight_refresh_tick_ms_.store(::GetTickCount64(), std::memory_order_release);

    MIB_IF_TABLE2* table = nullptr;
    if (::GetIfTable2(&table) != NO_ERROR || table == nullptr) {
        return;
    }

    bool wlan_present = false;
    bool wlan_up_or_dormant = false;
    bool wlan_connected = false;
    bool ethernet_connected = false;

    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        if (row.InterfaceAndOperStatusFlags.FilterInterface) {
            continue;
        }
        if (row.Type == IF_TYPE_IEEE80211 && row.OperStatus != IfOperStatusNotPresent) {
            wlan_present = true;
            if (row.AdminStatus == NET_IF_ADMIN_STATUS_UP &&
                row.OperStatus != IfOperStatusDown &&
                row.OperStatus != IfOperStatusLowerLayerDown) {
                wlan_up_or_dormant = true;
            }
            if (row.OperStatus == IfOperStatusUp) {
                wlan_up_or_dormant = true;
                wlan_connected = true;
            }
        } else if (row.Type == IF_TYPE_ETHERNET_CSMACD && row.OperStatus == IfOperStatusUp) {
            ethernet_connected = true;
        }
    }
    ::FreeMibTable(table);

    std::wstring wlan_ssid;
    uint32_t wlan_sig = 0;
    GUID wlan_guid{};
    std::vector<GUID> disconnected_wlan_guids;
    if (wlan_connected) {
        bool wlan_api_enumerated = false;
        wlan_ssid = QueryConnectedSsidViaWlanApi(
            &wlan_sig, &wlan_guid, &disconnected_wlan_guids, &wlan_api_enumerated);
        if (wlan_api_enumerated && IsZeroGuid(wlan_guid)) {
            wlan_connected = false;
            wlan_sig = 0;
        }
    }
    if (wlan_present && !wlan_connected) {
        // When Wi-Fi radio is ON but not associated with any AP, MIB_IF_ROW2.OperStatus is
        // IfOperStatusDown; query the true hardware/software radio state via WlanQueryInterface
        // so lightweight snapshots never falsely flip wlan_enabled to false.
        bool api_supported = false;
        bool api_enabled = false;
        QueryWlanRadioStateViaWlanApi(api_supported, api_enabled);
        if (api_supported) {
            wlan_up_or_dormant = api_enabled;
        }
    }

    bool wlan_has_internet = false;
    std::vector<ActiveNetworkConnectionEntry> active_connections;
    QueryActiveConnectionsAndWlanInternet(
        wlan_connected,
        wlan_ssid,
        wlan_guid,
        disconnected_wlan_guids.empty() ? nullptr : &disconnected_wlan_guids,
        ethernet_connected,
        false,
        false,
        wlan_has_internet,
        active_connections);

    bool reg_airplane_enabled = false;
    const bool has_reg_airplane = QueryAirplaneModeFromRegistry(reg_airplane_enabled);
    const bool lightweight_hotspot_supported = wlan_present && !IsHotspotDisabledByPolicy();

    RadioNetworkSnapshot snap_copy;
    StateChangedCallback cb;
    bool changed = false;
    {
        std::lock_guard lock(state_mutex_);
        const bool next_airplane_enabled =
            has_reg_airplane ? reg_airplane_enabled : current_snapshot_.airplane_mode_enabled;
        const bool next_airplane_supported =
            has_full_probe_completed_ ? current_snapshot_.airplane_mode_supported : has_reg_airplane;
        const bool next_hotspot_supported =
            has_full_probe_completed_ ? current_snapshot_.hotspot_supported : lightweight_hotspot_supported;
        if (current_snapshot_.wlan_supported != wlan_present ||
            current_snapshot_.wlan_enabled != wlan_up_or_dormant ||
            current_snapshot_.wlan_connected != wlan_connected ||
            current_snapshot_.wlan_has_internet != wlan_has_internet ||
            current_snapshot_.ethernet_connected != ethernet_connected ||
            current_snapshot_.wlan_ssid != wlan_ssid ||
            current_snapshot_.wlan_signal_quality != wlan_sig ||
            current_snapshot_.active_connections != active_connections ||
            current_snapshot_.airplane_mode_supported != next_airplane_supported ||
            current_snapshot_.airplane_mode_enabled != next_airplane_enabled ||
            current_snapshot_.hotspot_supported != next_hotspot_supported) {
            current_snapshot_.wlan_supported = wlan_present;
            current_snapshot_.wlan_enabled = wlan_up_or_dormant;
            current_snapshot_.wlan_connected = wlan_connected;
            current_snapshot_.wlan_has_internet = wlan_has_internet;
            current_snapshot_.ethernet_connected = ethernet_connected;
            current_snapshot_.wlan_ssid = std::move(wlan_ssid);
            current_snapshot_.wlan_signal_quality = wlan_sig;
            current_snapshot_.active_connections = std::move(active_connections);
            current_snapshot_.airplane_mode_supported = next_airplane_supported;
            current_snapshot_.airplane_mode_enabled = next_airplane_enabled;
            current_snapshot_.hotspot_supported = next_hotspot_supported;
            changed = true;
            snap_copy = current_snapshot_;
            cb = state_changed_callback_;
        }
    }

    if (changed && cb) {
        try {
            cb(snap_copy);
        } catch (...) {
        }
    }
}

void RadioNetworkService::StartLightweightMonitor() {
    if (running_.load(std::memory_order_acquire) ||
        lightweight_ip_notify_handle_ != nullptr ||
        lightweight_airplane_wait_handle_ != nullptr) {
        return;
    }

    RefreshLightweightConnectivity();

    auto ip_cb = [](PVOID caller_ctx, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) noexcept {
        if (auto* self = static_cast<RadioNetworkService*>(caller_ctx)) {
            self->RefreshLightweightConnectivity();
        }
    };
    HANDLE handle = nullptr;
    if (::NotifyIpInterfaceChange(AF_UNSPEC, ip_cb, this, FALSE, &handle) == NO_ERROR) {
        lightweight_ip_notify_handle_ = handle;
    }

    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            kAirplaneRegSubKey,
            0,
            KEY_READ | KEY_NOTIFY,
            &lightweight_airplane_reg_key_) == ERROR_SUCCESS &&
        lightweight_airplane_reg_key_ != nullptr) {
        lightweight_airplane_reg_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (lightweight_airplane_reg_event_ != nullptr) {
            (void)::RegNotifyChangeKeyValue(
                lightweight_airplane_reg_key_,
                FALSE,
                REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_THREAD_AGNOSTIC,
                lightweight_airplane_reg_event_,
                TRUE);

            auto reg_cb = [](PVOID caller_ctx, BOOLEAN /*timed_out*/) noexcept {
                if (auto* self = static_cast<RadioNetworkService*>(caller_ctx)) {
                    if (self->running_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (self->lightweight_airplane_reg_key_ != nullptr &&
                        self->lightweight_airplane_reg_event_ != nullptr) {
                        (void)::RegNotifyChangeKeyValue(
                            self->lightweight_airplane_reg_key_,
                            FALSE,
                            REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_THREAD_AGNOSTIC,
                            self->lightweight_airplane_reg_event_,
                            TRUE);
                    }
                    self->RefreshLightweightConnectivity();
                }
            };
            if (!::RegisterWaitForSingleObject(
                    &lightweight_airplane_wait_handle_,
                    lightweight_airplane_reg_event_,
                    reg_cb,
                    this,
                    INFINITE,
                    WT_EXECUTEDEFAULT)) {
                lightweight_airplane_wait_handle_ = nullptr;
                ::CloseHandle(lightweight_airplane_reg_event_);
                lightweight_airplane_reg_event_ = nullptr;
                ::RegCloseKey(lightweight_airplane_reg_key_);
                lightweight_airplane_reg_key_ = nullptr;
            }
        } else {
            ::RegCloseKey(lightweight_airplane_reg_key_);
            lightweight_airplane_reg_key_ = nullptr;
        }
    }
}

void RadioNetworkService::StopLightweightMonitor() noexcept {
    if (lightweight_ip_notify_handle_ != nullptr) {
        ::CancelMibChangeNotify2(lightweight_ip_notify_handle_);
        lightweight_ip_notify_handle_ = nullptr;
    }
    if (lightweight_airplane_wait_handle_ != nullptr) {
        (void)::UnregisterWaitEx(lightweight_airplane_wait_handle_, INVALID_HANDLE_VALUE);
        lightweight_airplane_wait_handle_ = nullptr;
    }
    if (lightweight_airplane_reg_key_ != nullptr) {
        ::RegCloseKey(lightweight_airplane_reg_key_);
        lightweight_airplane_reg_key_ = nullptr;
    }
    if (lightweight_airplane_reg_event_ != nullptr) {
        ::CloseHandle(lightweight_airplane_reg_event_);
        lightweight_airplane_reg_event_ = nullptr;
    }
}

bool RadioNetworkService::Start(StateChangedCallback callback) {
    StopLightweightMonitor();
    {
        std::lock_guard lock(state_mutex_);
        if (callback) {
            state_changed_callback_ = std::move(callback);
        }
    }
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    if (last_lightweight_refresh_tick_ms_.load(std::memory_order_acquire) == 0) {
        RefreshLightweightConnectivity();
    }

    auto new_queue = std::make_shared<SharedQueue>();
    new_queue->pending.push_back(QueuedCommand{ActionType::Refresh});
    queue_ = new_queue;
    running_.store(true, std::memory_order_release);

    try {
        worker_thread_ = std::thread(
            [this, q = std::move(new_queue)]() {
                const HRESULT ro_hr = ::RoInitialize(RO_INIT_MULTITHREADED);
                const bool should_uninit_ro = SUCCEEDED(ro_hr);

                std::vector<Radio> wifi_radios;
                std::vector<std::pair<Radio, winrt::event_token>> radio_tokens;
                winrt::event_token net_status_token{};

                std::weak_ptr<SharedQueue> weak_q = q;

                auto publish_snapshot_mutation = [&](auto&& mutator) noexcept {
                    if (q->stop_requested.load(std::memory_order_acquire)) {
                        return;
                    }
                    RadioNetworkSnapshot snap_copy;
                    StateChangedCallback cb_copy;
                    {
                        std::lock_guard lock(state_mutex_);
                        mutator(current_snapshot_);
                        snap_copy = current_snapshot_;
                        cb_copy = state_changed_callback_;
                    }
                    if (cb_copy) {
                        try {
                            cb_copy(snap_copy);
                        } catch (...) {
                        }
                    }
                };

                auto clear_radio_subscriptions = [&]() noexcept {
                    for (auto& [radio, token] : radio_tokens) {
                        try {
                            if (radio && token.value != 0) {
                                radio.StateChanged(token);
                            }
                        } catch (...) {
                        }
                    }
                    radio_tokens.clear();
                    wifi_radios.clear();
                };

                auto enumerate_radios = [&]() noexcept {
                    clear_radio_subscriptions();
                    try {
                        (void)Radio::RequestAccessAsync().get();
                    } catch (...) {
                    }

                    try {
                        auto radios = Radio::GetRadiosAsync().get();
                        if (radios) {
                            for (const Radio& r : radios) {
                                if (r.Kind() == RadioKind::WiFi) {
                                    wifi_radios.push_back(r);
                                    auto tok = r.StateChanged([weak_q](const auto&, const auto&) {
                                        if (auto sq = weak_q.lock()) {
                                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                                        }
                                    });
                                    radio_tokens.emplace_back(r, tok);
                                }
                            }
                        }
                    } catch (...) {
                    }
                };

                try {
                    net_status_token = NetworkInformation::NetworkStatusChanged(
                        [weak_q](const auto&) {
                            if (auto sq = weak_q.lock()) {
                                sq->Enqueue(QueuedCommand{ActionType::Refresh});
                            }
                        });
                } catch (...) {
                }

                WlanDynamicApi notif_wlan;
                HANDLE notif_client_handle = nullptr;
                bool notif_registered = false;

                struct WlanNotifThunk {
                    static VOID WINAPI Callback(PWLAN_NOTIFICATION_DATA notif_data, PVOID context) noexcept {
                        if (notif_data == nullptr || context == nullptr) {
                            return;
                        }
                        if (notif_data->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM) {
                            return;
                        }
                        auto* sq = static_cast<SharedQueue*>(context);

                        const DWORD code = notif_data->NotificationCode;
                        if (code != wlan_notification_acm_connection_attempt_fail &&
                            code != wlan_notification_acm_connection_complete &&
                            code != wlan_notification_acm_disconnected) {
                            return;
                        }

                        std::wstring notif_ssid;
                        std::wstring_view notif_profile;
                        WLAN_REASON_CODE reason_code = WLAN_REASON_CODE_SUCCESS;
                        if (notif_data->pData != nullptr &&
                            notif_data->dwDataSize >=
                                offsetof(WLAN_CONNECTION_NOTIFICATION_DATA, strProfileXml)) {
                            const auto* conn_data =
                                static_cast<const WLAN_CONNECTION_NOTIFICATION_DATA*>(notif_data->pData);
                            notif_ssid = DecodeDot11Ssid(conn_data->dot11Ssid);
                            const size_t prof_len =
                                ::wcsnlen(conn_data->strProfileName, WLAN_MAX_NAME_LENGTH);
                            notif_profile = std::wstring_view(conn_data->strProfileName, prof_len);
                            reason_code = conn_data->wlanReasonCode;
                        }

                        bool should_notify = false;
                        {
                            std::lock_guard lock(sq->mutex);
                            if (sq->stop_requested.load(std::memory_order_relaxed)) {
                                return;
                            }

                            if (sq->connect_attempt_active) {
                                const bool matches_target =
                                    (!notif_ssid.empty() && notif_ssid == sq->connect_target_ssid) ||
                                    (!notif_profile.empty() &&
                                     (notif_profile == sq->connect_target_profile ||
                                      notif_profile == sq->connect_target_ssid));

                                if (matches_target) {
                                    if (code == wlan_notification_acm_connection_attempt_fail) {
                                        sq->connect_attempt_failed = true;
                                        if (reason_code != WLAN_REASON_CODE_SUCCESS &&
                                            (sq->connect_fail_reason_code == 0 ||
                                             IsWlanAuthFailureReason(reason_code))) {
                                            sq->connect_fail_reason_code = reason_code;
                                        }
                                    } else if (code == wlan_notification_acm_connection_complete) {
                                        sq->connect_complete_received = true;
                                        sq->connect_complete_reason_code = reason_code;
                                        should_notify = true;
                                    }
                                }
                            } else if (code == wlan_notification_acm_connection_complete ||
                                       code == wlan_notification_acm_disconnected) {
                                bool already_queued = false;
                                for (const QueuedCommand& existing : sq->pending) {
                                    if (existing.type == ActionType::Refresh) {
                                        already_queued = true;
                                        break;
                                    }
                                }
                                if (!already_queued) {
                                    sq->pending.push_back(QueuedCommand{ActionType::Refresh});
                                    should_notify = true;
                                }
                            }
                        }

                        if (should_notify) {
                            sq->cv.notify_all();
                        }
                    }
                };

                if (notif_wlan.IsValid() && notif_wlan.RegisterNotification != nullptr) {
                    DWORD negotiated_ver = 0;
                    if (notif_wlan.OpenHandle(2, nullptr, &negotiated_ver, &notif_client_handle) ==
                            ERROR_SUCCESS &&
                        notif_client_handle != nullptr) {
                        DWORD prev_source = 0;
                        if (notif_wlan.RegisterNotification(
                                notif_client_handle,
                                WLAN_NOTIFICATION_SOURCE_ACM,
                                TRUE,
                                &WlanNotifThunk::Callback,
                                q.get(),
                                nullptr,
                                &prev_source) == ERROR_SUCCESS) {
                            notif_registered = true;
                        } else {
                            notif_wlan.CloseHandle(notif_client_handle, nullptr);
                            notif_client_handle = nullptr;
                        }
                    }
                }

                enumerate_radios();

                // Zero-polling registry watch for external Airplane Mode changes
                // (HKLM\SYSTEM\CurrentControlSet\Control\RadioManagement\SystemRadioState).
                HKEY airplane_reg_key = nullptr;
                HANDLE airplane_reg_event = nullptr;
                HANDLE airplane_reg_wait = nullptr;
                struct AirplaneRegWaitContext {
                    std::weak_ptr<SharedQueue> weak_q;
                    std::atomic<bool> rearm_needed{false};
                };
                AirplaneRegWaitContext airplane_reg_ctx{weak_q, false};

                auto arm_airplane_reg_watch = [&]() noexcept {
                    if (airplane_reg_key == nullptr || airplane_reg_event == nullptr) {
                        return;
                    }
                    (void)::RegNotifyChangeKeyValue(
                        airplane_reg_key,
                        FALSE,
                        REG_NOTIFY_CHANGE_LAST_SET | REG_NOTIFY_THREAD_AGNOSTIC,
                        airplane_reg_event,
                        TRUE);
                };

                struct AirplaneRegWaitThunk {
                    static VOID CALLBACK Callback(PVOID context, BOOLEAN /*timed_out*/) noexcept {
                        auto* ctx = static_cast<AirplaneRegWaitContext*>(context);
                        if (ctx == nullptr) {
                            return;
                        }
                        ctx->rearm_needed.store(true, std::memory_order_release);
                        if (auto sq = ctx->weak_q.lock()) {
                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                        }
                    }
                };

                if (::RegOpenKeyExW(
                        HKEY_LOCAL_MACHINE,
                        kAirplaneRegSubKey,
                        0,
                        KEY_READ | KEY_NOTIFY,
                        &airplane_reg_key) == ERROR_SUCCESS &&
                    airplane_reg_key != nullptr) {
                    airplane_reg_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    if (airplane_reg_event != nullptr) {
                        arm_airplane_reg_watch();
                        if (!::RegisterWaitForSingleObject(
                                &airplane_reg_wait,
                                airplane_reg_event,
                                &AirplaneRegWaitThunk::Callback,
                                &airplane_reg_ctx,
                                INFINITE,
                                WT_EXECUTEDEFAULT)) {
                            airplane_reg_wait = nullptr;
                            ::CloseHandle(airplane_reg_event);
                            airplane_reg_event = nullptr;
                            ::RegCloseKey(airplane_reg_key);
                            airplane_reg_key = nullptr;
                        }
                    } else {
                        ::RegCloseKey(airplane_reg_key);
                        airplane_reg_key = nullptr;
                    }
                }

                auto set_wlan_power = [&](bool turn_on) noexcept {
                    if (wifi_radios.empty()) {
                        enumerate_radios();
                    }
                    const RadioState target = turn_on ? RadioState::On : RadioState::Off;
                    bool any_winrt_ok = false;
                    for (Radio& r : wifi_radios) {
                        try {
                            if (r.SetStateAsync(target).get() == RadioAccessStatus::Allowed) {
                                any_winrt_ok = true;
                            }
                        } catch (...) {
                        }
                    }
                    const bool need_sw_radio_fallback = wifi_radios.empty() || !any_winrt_ok;
                    if (turn_on || need_sw_radio_fallback) {
                        SetWlanInterfaceRadioAndAutoconf(turn_on, need_sw_radio_fallback);
                    }
                };

                auto is_wlan_currently_on = [&]() noexcept -> bool {
                    if (wifi_radios.empty()) {
                        enumerate_radios();
                    }
                    for (const Radio& r : wifi_radios) {
                        try {
                            if (r.State() == RadioState::On) {
                                return true;
                            }
                        } catch (...) {
                        }
                    }
                    bool api_sup = false;
                    bool api_on = false;
                    QueryWlanRadioStateViaWlanApi(api_sup, api_on);
                    return api_on;
                };

                std::wstring retained_wifi_msg;
                bool retained_wifi_err = false;
                std::wstring retained_wifi_err_ssid;
                bool retained_wifi_auth_failed = false;

                auto clear_retained_wifi_error = [&]() noexcept {
                    retained_wifi_msg.clear();
                    retained_wifi_err = false;
                    retained_wifi_err_ssid.clear();
                    retained_wifi_auth_failed = false;
                };

                bool hotspot_active = false;
                std::wstring retained_hotspot_msg;
                bool retained_hotspot_is_error = false;
                std::chrono::steady_clock::time_point retained_hotspot_time{};

                auto refresh_all_states = [&](bool do_wifi_scan,
                                              const std::wstring& wifi_msg,
                                              const std::wstring& hotspot_msg,
                                              bool hotspot_msg_is_error) noexcept -> RadioNetworkSnapshot {
                    if (wifi_radios.empty()) {
                        enumerate_radios();
                    }

                    RadioNetworkSnapshot snap{};

                    if (!hotspot_msg.empty()) {
                        snap.hotspot_status_message = hotspot_msg;
                        snap.hotspot_status_is_error = hotspot_msg_is_error;
                    } else if (!retained_hotspot_msg.empty()) {
                        const auto elapsed = std::chrono::steady_clock::now() - retained_hotspot_time;
                        if (retained_hotspot_is_error || elapsed < std::chrono::seconds(4)) {
                            snap.hotspot_status_message = retained_hotspot_msg;
                            snap.hotspot_status_is_error = retained_hotspot_is_error;
                        } else {
                            retained_hotspot_msg.clear();
                            retained_hotspot_is_error = false;
                        }
                    }

                    // 1. WLAN state + available networks
                    snap.wlan_supported = !wifi_radios.empty();
                    for (const Radio& r : wifi_radios) {
                        try {
                            if (r.State() == RadioState::On) {
                                snap.wlan_enabled = true;
                                break;
                            }
                        } catch (...) {
                        }
                    }
                    if (!snap.wlan_enabled) {
                        bool api_supported = false;
                        bool api_enabled = false;
                        QueryWlanRadioStateViaWlanApi(api_supported, api_enabled);
                        if (api_supported) {
                            snap.wlan_supported = true;
                            if (api_enabled) {
                                snap.wlan_enabled = true;
                            }
                        }
                    }

                    if (snap.wlan_enabled) {
                        QueryWlanConnectionState(
                            true,
                            snap.wlan_connected,
                            snap.wlan_has_internet,
                            snap.wlan_ssid,
                            snap.wlan_signal_quality,
                            snap.ethernet_connected,
                            snap.active_connections);
                        snap.wifi_networks = EnumerateAvailableWifiNetworks(
                            do_wifi_scan,
                            snap.wlan_ssid,
                            snap.wlan_has_internet,
                            q->stop_requested);
                    } else {
                        bool dummy_wlan = false;
                        bool dummy_wlan_inet = false;
                        std::wstring dummy_ssid;
                        uint32_t dummy_sig = 0;
                        QueryWlanConnectionState(
                            false,
                            dummy_wlan,
                            dummy_wlan_inet,
                            dummy_ssid,
                            dummy_sig,
                            snap.ethernet_connected,
                            snap.active_connections);
                    }

                    if (!retained_wifi_err_ssid.empty() &&
                        snap.wlan_connected &&
                        snap.wlan_ssid == retained_wifi_err_ssid) {
                        clear_retained_wifi_error();
                    }

                    if (retained_wifi_err) {
                        snap.wifi_status_message = retained_wifi_msg;
                        snap.wifi_status_is_error = true;
                        snap.wifi_error_ssid = retained_wifi_err_ssid;
                        snap.wifi_auth_failed = retained_wifi_auth_failed;
                    } else {
                        snap.wifi_status_message = wifi_msg;
                        snap.wifi_status_is_error = false;
                        snap.wifi_error_ssid.clear();
                        snap.wifi_auth_failed = false;
                    }

                    // 2. Mobile Hotspot state
                    QueryHotspotState(snap);
                    hotspot_active = snap.hotspot_enabled;

                    // 3. System Airplane Mode state (RmSvc / Registry fallback)
                    QueryAirplaneModeState(snap.airplane_mode_supported, snap.airplane_mode_enabled);
                    snap.airplane_mode_busy = false;

                    if (q->stop_requested.load(std::memory_order_acquire)) {
                        return snap;
                    }

                    StateChangedCallback callback_copy;
                    {
                        std::lock_guard lock(state_mutex_);
                        current_snapshot_ = snap;
                        has_full_probe_completed_ = true;
                        callback_copy = state_changed_callback_;
                    }
                    if (callback_copy) {
                        try {
                            callback_copy(snap);
                        } catch (...) {
                        }
                    }
                    return snap;
                };

                while (!q->stop_requested.load(std::memory_order_acquire)) {
                    std::vector<QueuedCommand> batch;
                    {
                        std::unique_lock lock(q->mutex);
                        auto has_work = [&q]() {
                            return q->stop_requested.load(std::memory_order_relaxed) ||
                                   !q->pending.empty();
                        };
                        if (hotspot_active) {
                            q->cv.wait_for(lock, std::chrono::seconds(4), has_work);
                        } else {
                            q->cv.wait(lock, has_work);
                        }
                        if (q->stop_requested.load(std::memory_order_relaxed)) {
                            break;
                        }
                        batch.swap(q->pending);
                    }

                    if (airplane_reg_ctx.rearm_needed.exchange(false, std::memory_order_acq_rel)) {
                        arm_airplane_reg_watch();
                        if (batch.empty()) {
                            batch.push_back(QueuedCommand{ActionType::Refresh});
                        }
                    }

                    if (batch.empty()) {
                        // Lightweight hotspot-only auto-refresh while hotspot is active.
                        RadioNetworkSnapshot probe{};
                        QueryHotspotState(probe);
                        hotspot_active = probe.hotspot_enabled;

                        if (q->stop_requested.load(std::memory_order_acquire)) {
                            break;
                        }

                        if (!retained_hotspot_is_error && !retained_hotspot_msg.empty()) {
                            if ((std::chrono::steady_clock::now() - retained_hotspot_time) >=
                                std::chrono::seconds(4)) {
                                retained_hotspot_msg.clear();
                            }
                        }

                        RadioNetworkSnapshot snap_copy;
                        StateChangedCallback cb_copy;
                        bool changed = false;
                        {
                            std::lock_guard lock(state_mutex_);
                            RadioNetworkSnapshot& cur = current_snapshot_;
                            if (cur.hotspot_enabled != probe.hotspot_enabled ||
                                cur.hotspot_busy != probe.hotspot_busy ||
                                cur.hotspot_client_count != probe.hotspot_client_count ||
                                cur.hotspot_max_client_count != probe.hotspot_max_client_count ||
                                cur.hotspot_ssid != probe.hotspot_ssid ||
                                cur.hotspot_band != probe.hotspot_band ||
                                cur.hotspot_clients != probe.hotspot_clients) {
                                cur.hotspot_supported = probe.hotspot_supported;
                                cur.hotspot_enabled = probe.hotspot_enabled;
                                cur.hotspot_busy = probe.hotspot_busy;
                                cur.hotspot_client_count = probe.hotspot_client_count;
                                cur.hotspot_max_client_count = probe.hotspot_max_client_count;
                                cur.hotspot_ssid = std::move(probe.hotspot_ssid);
                                cur.hotspot_passphrase = std::move(probe.hotspot_passphrase);
                                cur.hotspot_band = probe.hotspot_band;
                                cur.hotspot_supported_bands = std::move(probe.hotspot_supported_bands);
                                cur.hotspot_clients = std::move(probe.hotspot_clients);
                                if (!cur.hotspot_status_is_error && !cur.hotspot_busy &&
                                    retained_hotspot_msg.empty()) {
                                    cur.hotspot_status_message.clear();
                                }
                                changed = true;
                                snap_copy = cur;
                                cb_copy = state_changed_callback_;
                            }
                        }
                        if (changed && cb_copy) {
                            try {
                                cb_copy(snap_copy);
                            } catch (...) {
                            }
                        }
                        continue;
                    }

                    bool need_refresh = false;
                    bool want_wifi_scan = false;
                    bool turned_wlan_on = false;
                    std::wstring pending_wifi_msg;
                    std::wstring pending_hotspot_msg;
                    bool pending_hotspot_is_error = false;

                    auto perform_wlan_turn_on = [&]() noexcept {
                        clear_retained_wifi_error();
                        pending_wifi_msg.clear();
                        publish_snapshot_mutation([](RadioNetworkSnapshot& s) {
                            s.wlan_supported = true;
                            s.wlan_enabled = true;
                            s.wifi_scanning = true;
                            s.wifi_connecting_ssid.clear();
                            s.wifi_status_message.clear();
                            s.wifi_status_is_error = false;
                            s.wifi_error_ssid.clear();
                            s.wifi_auth_failed = false;
                        });
                        set_wlan_power(true);
                        turned_wlan_on = true;
                        want_wifi_scan = true;
                        need_refresh = true;
                    };

                    auto perform_wlan_turn_off = [&]() noexcept {
                        clear_retained_wifi_error();
                        pending_wifi_msg.clear();
                        turned_wlan_on = false;
                        want_wifi_scan = false;
                        set_wlan_power(false);
                        need_refresh = true;
                    };

                    for (const QueuedCommand& cmd : batch) {
                        if (q->stop_requested.load(std::memory_order_acquire)) {
                            break;
                        }

                        switch (cmd.type) {
                            case ActionType::Refresh:
                                need_refresh = true;
                                break;

                            case ActionType::SetWlanOn:
                                perform_wlan_turn_on();
                                break;

                            case ActionType::SetWlanOff:
                                perform_wlan_turn_off();
                                break;

                            case ActionType::ToggleWlan: {
                                if (is_wlan_currently_on()) {
                                    perform_wlan_turn_off();
                                } else {
                                    perform_wlan_turn_on();
                                }
                                break;
                            }

                            case ActionType::ScanWifi: {
                                publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                    s.wifi_scanning = true;
                                    if (!retained_wifi_err) {
                                        s.wifi_status_message.clear();
                                    }
                                });
                                want_wifi_scan = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ConnectWifi: {
                                clear_retained_wifi_error();
                                pending_wifi_msg.clear();
                                publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                    s.wifi_connecting_ssid = cmd.ssid;
                                    s.wifi_status_message = TrZhEnC(L"正在连接...", L"Connecting...");
                                    s.wifi_status_is_error = false;
                                    s.wifi_error_ssid.clear();
                                    s.wifi_auth_failed = false;
                                });

                                WifiConnectAttemptSync connect_sync{
                                    q->mutex,
                                    q->cv,
                                    q->stop_requested,
                                    q->connect_attempt_active,
                                    q->connect_target_ssid,
                                    q->connect_target_profile,
                                    q->connect_attempt_failed,
                                    q->connect_complete_received,
                                    q->connect_fail_reason_code,
                                    q->connect_complete_reason_code,
                                };
                                const WifiConnectOutcome outcome = PerformWifiConnect(
                                    cmd.ssid,
                                    cmd.password_opt,
                                    cmd.auto_connect,
                                    connect_sync);

                                if (outcome.is_error) {
                                    retained_wifi_msg = outcome.status_msg;
                                    retained_wifi_err = true;
                                    retained_wifi_err_ssid = cmd.ssid;
                                    retained_wifi_auth_failed = outcome.auth_failed;
                                    pending_wifi_msg = outcome.status_msg;
                                } else {
                                    clear_retained_wifi_error();
                                    pending_wifi_msg = outcome.status_msg;
                                }
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ForgetWifi: {
                                clear_retained_wifi_error();
                                pending_wifi_msg.clear();
                                PerformWifiForget(cmd.ssid, q->stop_requested);
                                need_refresh = true;
                                break;
                            }

                            case ActionType::DisconnectWifi: {
                                clear_retained_wifi_error();
                                pending_wifi_msg.clear();
                                PerformWifiDisconnect();
                                {
                                    std::unique_lock lock(q->mutex);
                                    q->cv.wait_for(lock, std::chrono::milliseconds(150), [&q]() {
                                        return q->stop_requested.load(std::memory_order_relaxed);
                                    });
                                }
                                need_refresh = true;
                                break;
                            }

                            case ActionType::SetHotspotOn:
                            case ActionType::SetHotspotOff:
                            case ActionType::ToggleHotspot: {
                                const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                                pending_hotspot_msg.clear();
                                pending_hotspot_is_error = false;
                                retained_hotspot_msg.clear();
                                retained_hotspot_is_error = false;

                                bool supported = false;
                                if (auto mgr = TryCreateTetheringManager(supported)) {
                                    bool target_on = (cmd.type == ActionType::SetHotspotOn);
                                    if (cmd.type == ActionType::ToggleHotspot) {
                                        try {
                                            target_on =
                                                (mgr.TetheringOperationalState() !=
                                                 TetheringOperationalState::On);
                                        } catch (...) {
                                            target_on = true;
                                        }
                                    }

                                    publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                        s.hotspot_busy = true;
                                        s.hotspot_status_is_error = false;
                                        s.hotspot_status_message = target_on
                                            ? TrZhEnC(L"正在开启...", L"Turning on...")
                                            : TrZhEnC(L"正在关闭...", L"Turning off...");
                                    });

                                    try {
                                        if (target_on) {
                                            NetworkOperatorTetheringOperationResult res =
                                                mgr.StartTetheringAsync().get();
                                            if (res) {
                                                const auto st = res.Status();
                                                if (st != TetheringOperationStatus::Success &&
                                                    st != TetheringOperationStatus::AlreadyOn) {
                                                    pending_hotspot_msg =
                                                        FormatTetheringStartError(st, is_en);
                                                    pending_hotspot_is_error = true;
                                                }
                                            }
                                        } else {
                                            (void)mgr.StopTetheringAsync().get();
                                        }
                                    } catch (...) {
                                        pending_hotspot_msg = target_on
                                            ? TrZhEnC(L"开启热点失败", L"Failed to start hotspot")
                                            : TrZhEnC(L"关闭热点失败", L"Failed to stop hotspot");
                                        pending_hotspot_is_error = true;
                                    }
                                } else if (cmd.type != ActionType::SetHotspotOff) {
                                    pending_hotspot_msg = TrZhEnC(
                                        L"无可用网络连接可供共享",
                                        L"No network connection available to share");
                                    pending_hotspot_is_error = true;
                                }

                                if (!pending_hotspot_msg.empty()) {
                                    retained_hotspot_msg = pending_hotspot_msg;
                                    retained_hotspot_is_error = pending_hotspot_is_error;
                                    retained_hotspot_time = std::chrono::steady_clock::now();
                                }
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ConfigureHotspot: {
                                const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                                pending_hotspot_msg.clear();
                                pending_hotspot_is_error = false;
                                retained_hotspot_msg.clear();
                                retained_hotspot_is_error = false;

                                if (!IsValidHotspotSsid(cmd.ssid)) {
                                    pending_hotspot_msg = TrZhEnC(
                                        L"网络名称需为 1-32 字节",
                                        L"Network name must be 1–32 bytes");
                                    pending_hotspot_is_error = true;
                                    retained_hotspot_msg = pending_hotspot_msg;
                                    retained_hotspot_is_error = true;
                                    retained_hotspot_time = std::chrono::steady_clock::now();
                                    publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                        s.hotspot_busy = false;
                                        s.hotspot_status_message = pending_hotspot_msg;
                                        s.hotspot_status_is_error = true;
                                    });
                                    break;
                                }

                                if (!IsValidHotspotPassphrase(cmd.passphrase)) {
                                    pending_hotspot_msg = TrZhEnC(
                                        L"密码需为 8-63 个 ASCII 字符",
                                        L"Password must be 8–63 ASCII characters");
                                    pending_hotspot_is_error = true;
                                    retained_hotspot_msg = pending_hotspot_msg;
                                    retained_hotspot_is_error = true;
                                    retained_hotspot_time = std::chrono::steady_clock::now();
                                    publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                        s.hotspot_busy = false;
                                        s.hotspot_status_message = pending_hotspot_msg;
                                        s.hotspot_status_is_error = true;
                                    });
                                    break;
                                }

                                publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                    s.hotspot_busy = true;
                                    s.hotspot_status_is_error = false;
                                    s.hotspot_status_message =
                                        TrZhEnC(L"正在应用设置...", L"Applying settings...");
                                });

                                bool supported = false;
                                auto mgr = TryCreateTetheringManager(supported);
                                if (!mgr) {
                                    pending_hotspot_msg = TrZhEnC(
                                        L"无法访问移动热点配置",
                                        L"Unable to access hotspot configuration");
                                    pending_hotspot_is_error = true;
                                } else {
                                    try {
                                        NetworkOperatorTetheringAccessPointConfiguration cfg =
                                            mgr.GetCurrentAccessPointConfiguration();
                                        if (!cfg) {
                                            cfg = NetworkOperatorTetheringAccessPointConfiguration{};
                                        }
                                        cfg.Ssid(cmd.ssid);
                                        cfg.Passphrase(cmd.passphrase);

                                        const TetheringWiFiBand target_band = ToWinRtTetheringBand(cmd.band);
                                        TetheringWiFiBand existing_band = TetheringWiFiBand::Auto;
                                        try {
                                            existing_band = cfg.Band();
                                        } catch (...) {
                                        }

                                        bool band_rejected = false;
                                        if (cmd.band != HotspotBand::Auto && target_band != existing_band) {
                                            try {
                                                if (!cfg.IsBandSupported(target_band)) {
                                                    band_rejected = true;
                                                }
                                            } catch (...) {
                                            }
                                        }
                                        if (!band_rejected && target_band != existing_band) {
                                            try {
                                                cfg.Band(target_band);
                                            } catch (const winrt::hresult_error&) {
                                                band_rejected = (cmd.band != HotspotBand::Auto);
                                            } catch (...) {
                                                band_rejected = (cmd.band != HotspotBand::Auto);
                                            }
                                        }

                                        if (band_rejected) {
                                            pending_hotspot_msg = TrZhEnC(
                                                L"当前频段不可用，请尝试切换频段",
                                                L"Selected band unavailable, try another band");
                                            pending_hotspot_is_error = true;
                                        } else {
                                            const bool was_on =
                                                (mgr.TetheringOperationalState() ==
                                                 TetheringOperationalState::On);
                                            if (was_on) {
                                                (void)mgr.StopTetheringAsync().get();
                                                for (int i = 0;
                                                     i < 15 &&
                                                     !q->stop_requested.load(std::memory_order_acquire);
                                                     ++i) {
                                                    try {
                                                        if (mgr.TetheringOperationalState() !=
                                                            TetheringOperationalState::InTransition) {
                                                            break;
                                                        }
                                                    } catch (...) {
                                                        break;
                                                    }
                                                    ::Sleep(100);
                                                }
                                                mgr.ConfigureAccessPointAsync(cfg).get();
                                                if (!q->stop_requested.load(std::memory_order_acquire)) {
                                                    NetworkOperatorTetheringOperationResult res =
                                                        mgr.StartTetheringAsync().get();
                                                    if (res &&
                                                        res.Status() != TetheringOperationStatus::Success &&
                                                        res.Status() != TetheringOperationStatus::AlreadyOn) {
                                                        pending_hotspot_msg = FormatTetheringStartError(
                                                            res.Status(), is_en);
                                                        pending_hotspot_is_error = true;
                                                    } else {
                                                        pending_hotspot_msg =
                                                            TrZhEnC(L"已保存并重启热点", L"Saved");
                                                        pending_hotspot_is_error = false;
                                                    }
                                                }
                                            } else {
                                                mgr.ConfigureAccessPointAsync(cfg).get();
                                                pending_hotspot_msg = TrZhEnC(L"已保存", L"Saved");
                                                pending_hotspot_is_error = false;
                                            }
                                        }
                                    } catch (const winrt::hresult_error&) {
                                        pending_hotspot_msg = TrZhEnC(
                                            L"保存热点设置失败",
                                            L"Failed to save hotspot settings");
                                        pending_hotspot_is_error = true;
                                    } catch (...) {
                                        pending_hotspot_msg = TrZhEnC(
                                            L"保存热点设置失败",
                                            L"Failed to save hotspot settings");
                                        pending_hotspot_is_error = true;
                                    }
                                }

                                if (!pending_hotspot_msg.empty()) {
                                    retained_hotspot_msg = pending_hotspot_msg;
                                    retained_hotspot_is_error = pending_hotspot_is_error;
                                    retained_hotspot_time = std::chrono::steady_clock::now();
                                }
                                need_refresh = true;
                                break;
                            }

                            case ActionType::SetAirplaneModeOn:
                            case ActionType::SetAirplaneModeOff:
                            case ActionType::ToggleAirplaneMode: {
                                bool supported = false;
                                bool currently_enabled = false;
                                QueryAirplaneModeState(supported, currently_enabled);

                                if (supported) {
                                    const bool target_enable =
                                        (cmd.type == ActionType::ToggleAirplaneMode)
                                            ? !currently_enabled
                                            : (cmd.type == ActionType::SetAirplaneModeOn);

                                    publish_snapshot_mutation([](RadioNetworkSnapshot& s) {
                                        s.airplane_mode_supported = true;
                                        s.airplane_mode_busy = true;
                                    });

                                    (void)SetAirplaneModeState(target_enable);

                                    bool updated_supported = false;
                                    bool updated_enabled = target_enable;
                                    QueryAirplaneModeState(updated_supported, updated_enabled);
                                    publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                        s.airplane_mode_supported = updated_supported;
                                        s.airplane_mode_enabled = updated_enabled;
                                        s.airplane_mode_busy = false;
                                    });
                                    need_refresh = true;
                                } else {
                                    publish_snapshot_mutation([&](RadioNetworkSnapshot& s) {
                                        s.airplane_mode_supported = false;
                                        s.airplane_mode_enabled = currently_enabled;
                                        s.airplane_mode_busy = false;
                                    });
                                }
                                break;
                            }
                        }
                    }

                    if (need_refresh && !q->stop_requested.load(std::memory_order_acquire)) {
                        if (turned_wlan_on) {
                            std::unique_lock lock(q->mutex);
                            q->cv.wait_for(lock, std::chrono::milliseconds(600), [&q]() {
                                return q->stop_requested.load(std::memory_order_relaxed);
                            });
                            if (!q->stop_requested.load(std::memory_order_relaxed)) {
                                std::erase_if(q->pending, [](const QueuedCommand& c) {
                                    return c.type == ActionType::Refresh;
                                });
                            }
                        }

                        if (!q->stop_requested.load(std::memory_order_acquire)) {
                            const RadioNetworkSnapshot latest_snap = refresh_all_states(
                                want_wifi_scan,
                                pending_wifi_msg,
                                pending_hotspot_msg,
                                pending_hotspot_is_error);

                            if (turned_wlan_on &&
                                !q->stop_requested.load(std::memory_order_acquire) &&
                                latest_snap.wlan_enabled &&
                                !latest_snap.wlan_connected) {
                                TryInitiateIdleAutoConnect(
                                    notif_wlan,
                                    notif_client_handle,
                                    latest_snap.wifi_networks);
                            }
                        }
                    }
                }

                if (airplane_reg_wait != nullptr) {
                    (void)::UnregisterWaitEx(airplane_reg_wait, INVALID_HANDLE_VALUE);
                    airplane_reg_wait = nullptr;
                }
                if (airplane_reg_key != nullptr) {
                    ::RegCloseKey(airplane_reg_key);
                    airplane_reg_key = nullptr;
                }
                if (airplane_reg_event != nullptr) {
                    ::CloseHandle(airplane_reg_event);
                    airplane_reg_event = nullptr;
                }

                if (notif_client_handle != nullptr) {
                    if (notif_registered && notif_wlan.RegisterNotification != nullptr) {
                        DWORD prev_source = 0;
                        (void)notif_wlan.RegisterNotification(
                            notif_client_handle,
                            WLAN_NOTIFICATION_SOURCE_NONE,
                            TRUE,
                            nullptr,
                            nullptr,
                            nullptr,
                            &prev_source);
                    }
                    notif_wlan.CloseHandle(notif_client_handle, nullptr);
                    notif_client_handle = nullptr;
                }

                clear_radio_subscriptions();
                try {
                    if (net_status_token.value != 0) {
                        NetworkInformation::NetworkStatusChanged(net_status_token);
                    }
                } catch (...) {
                }

                if (should_uninit_ro) {
                    ::RoUninitialize();
                }
            });
        return true;
    } catch (...) {
        queue_.reset();
        running_.store(false, std::memory_order_release);
        return false;
    }
}

void RadioNetworkService::Stop() noexcept {
    StopLightweightMonitor();
    if (!running_.load(std::memory_order_acquire) && !worker_thread_.joinable()) {
        return;
    }

    if (auto q = queue_) {
        {
            std::lock_guard lock(q->mutex);
            q->stop_requested.store(true, std::memory_order_release);
        }
        q->cv.notify_all();
    }

    if (worker_thread_.joinable()) {
        try {
            worker_thread_.join();
        } catch (...) {
        }
    }

    queue_.reset();
    running_.store(false, std::memory_order_release);
}

bool RadioNetworkService::DowngradeToLightweightIfIdle() noexcept {
    if (!running_.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard lock(state_mutex_);
        if (current_snapshot_.hotspot_busy ||
            current_snapshot_.airplane_mode_busy ||
            !current_snapshot_.wifi_connecting_ssid.empty()) {
            return false;
        }
    }
    if (auto q = queue_) {
        std::lock_guard lock(q->mutex);
        if (q->connect_attempt_active) {
            return false;
        }
        for (const QueuedCommand& cmd : q->pending) {
            if (cmd.type != ActionType::Refresh && cmd.type != ActionType::ScanWifi) {
                return false;
            }
        }
    }
    Stop();
    StartLightweightMonitor();
    return true;
}

void RadioNetworkService::SetStateChangedCallback(StateChangedCallback callback) {
    std::lock_guard lock(state_mutex_);
    state_changed_callback_ = std::move(callback);
}

RadioNetworkSnapshot RadioNetworkService::GetSnapshot() const {
    std::lock_guard lock(state_mutex_);
    return current_snapshot_;
}

void RadioNetworkService::RequestRefreshAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::Refresh});
    }
}

void RadioNetworkService::SetWlanEnabledAsync(bool enabled) {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{enabled ? ActionType::SetWlanOn : ActionType::SetWlanOff});
    }
}

void RadioNetworkService::ToggleWlanAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::ToggleWlan});
    }
}

void RadioNetworkService::ScanWifiNetworksAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::ScanWifi});
    }
}

void RadioNetworkService::ConnectWifiNetworkAsync(
    std::wstring ssid,
    std::optional<std::wstring> password_opt,
    bool auto_connect) {
    if (auto q = queue_) {
        QueuedCommand cmd{};
        cmd.type = ActionType::ConnectWifi;
        cmd.ssid = std::move(ssid);
        cmd.password_opt = std::move(password_opt);
        cmd.auto_connect = auto_connect;
        q->Enqueue(std::move(cmd));
    }
}

void RadioNetworkService::ForgetWifiNetworkAsync(std::wstring ssid) {
    if (ssid.empty()) {
        return;
    }
    if (auto q = queue_) {
        QueuedCommand cmd{};
        cmd.type = ActionType::ForgetWifi;
        cmd.ssid = std::move(ssid);
        q->Enqueue(std::move(cmd));
    }
}

void RadioNetworkService::DisconnectWifiAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::DisconnectWifi});
    }
}

void RadioNetworkService::SetHotspotEnabledAsync(bool enabled) {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{enabled ? ActionType::SetHotspotOn : ActionType::SetHotspotOff});
    }
}

void RadioNetworkService::ToggleHotspotAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::ToggleHotspot});
    }
}

void RadioNetworkService::ConfigureHotspotAsync(
    std::wstring ssid,
    std::wstring passphrase,
    HotspotBand band) {
    if (auto q = queue_) {
        QueuedCommand cmd{};
        cmd.type = ActionType::ConfigureHotspot;
        cmd.ssid = std::move(ssid);
        cmd.passphrase = std::move(passphrase);
        cmd.band = band;
        q->Enqueue(std::move(cmd));
    }
}

void RadioNetworkService::ToggleAirplaneModeAsync() {
    if (auto q = queue_) {
        q->Enqueue(QueuedCommand{ActionType::ToggleAirplaneMode});
    }
}

void RadioNetworkService::SetAirplaneModeEnabledAsync(bool enabled) {
    if (auto q = queue_) {
        q->Enqueue(
            QueuedCommand{enabled ? ActionType::SetAirplaneModeOn : ActionType::SetAirplaneModeOff});
    }
}

} // namespace liteshell::os
