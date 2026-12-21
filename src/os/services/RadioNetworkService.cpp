#include "os/pch.h"
#include "os/services/PrivacyAccessService.h"
#include "os/services/RadioNetworkService.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <objbase.h>
#include <roapi.h>
#include <sddl.h>
#include <setupapi.h>
#include <wlanapi.h>
#include <winhttp.h>
#include <winsvc.h>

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
using winrt::Windows::Networking::Connectivity::NetworkCostType;
using winrt::Windows::Networking::Connectivity::NetworkInformation;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringAccessPointConfiguration;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringClient;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringManager;
using winrt::Windows::Networking::NetworkOperators::NetworkOperatorTetheringOperationResult;
using winrt::Windows::Networking::NetworkOperators::TetheringCapability;
using winrt::Windows::Networking::NetworkOperators::TetheringOperationalState;
using winrt::Windows::Networking::NetworkOperators::TetheringOperationStatus;
using winrt::Windows::Networking::NetworkOperators::TetheringWiFiBand;

#ifndef DOT11_AUTH_ALGORITHM_WPA3_ENT_192
#ifndef DOT11_AUTH_ALGO_WPA3_ENT_192
#define DOT11_AUTH_ALGO_WPA3_ENT_192 8
#endif
#endif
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
    using PFN_WlanSetProfileEapXmlUserData =
        DWORD(WINAPI*)(HANDLE, const GUID*, LPCWSTR, DWORD, LPCWSTR, PVOID);
    using PFN_WlanGetNetworkBssList = DWORD(WINAPI*)(
        HANDLE, const GUID*, const PDOT11_SSID, DOT11_BSS_TYPE, BOOL, PVOID, PWLAN_BSS_LIST*);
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
    PFN_WlanSetProfileEapXmlUserData SetProfileEapXmlUserData = nullptr;
    PFN_WlanGetNetworkBssList GetNetworkBssList = nullptr;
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
        SetProfileEapXmlUserData = reinterpret_cast<PFN_WlanSetProfileEapXmlUserData>(
            ::GetProcAddress(mod, "WlanSetProfileEapXmlUserData"));
        GetNetworkBssList = reinterpret_cast<PFN_WlanGetNetworkBssList>(
            ::GetProcAddress(mod, "WlanGetNetworkBssList"));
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

constexpr wchar_t kDefaultCaptivePortalUrl[] = L"http://www.msftconnecttest.com/redirect";

struct WinHttpDynamicApi {
    HMODULE mod = nullptr;

    using PFN_WinHttpOpen = HINTERNET(WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
    using PFN_WinHttpSetTimeouts = BOOL(WINAPI*)(HINTERNET, int, int, int, int);
    using PFN_WinHttpConnect = HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, INTERNET_PORT, DWORD);
    using PFN_WinHttpOpenRequest =
        HINTERNET(WINAPI*)(HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
    using PFN_WinHttpSetOption = BOOL(WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
    using PFN_WinHttpSendRequest =
        BOOL(WINAPI*)(HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
    using PFN_WinHttpReceiveResponse = BOOL(WINAPI*)(HINTERNET, LPVOID);
    using PFN_WinHttpQueryHeaders =
        BOOL(WINAPI*)(HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
    using PFN_WinHttpQueryDataAvailable = BOOL(WINAPI*)(HINTERNET, LPDWORD);
    using PFN_WinHttpReadData = BOOL(WINAPI*)(HINTERNET, LPVOID, DWORD, LPDWORD);
    using PFN_WinHttpCloseHandle = BOOL(WINAPI*)(HINTERNET);

    PFN_WinHttpOpen Open = nullptr;
    PFN_WinHttpSetTimeouts SetTimeouts = nullptr;
    PFN_WinHttpConnect Connect = nullptr;
    PFN_WinHttpOpenRequest OpenRequest = nullptr;
    PFN_WinHttpSetOption SetOption = nullptr;
    PFN_WinHttpSendRequest SendRequest = nullptr;
    PFN_WinHttpReceiveResponse ReceiveResponse = nullptr;
    PFN_WinHttpQueryHeaders QueryHeaders = nullptr;
    PFN_WinHttpQueryDataAvailable QueryDataAvailable = nullptr;
    PFN_WinHttpReadData ReadData = nullptr;
    PFN_WinHttpCloseHandle CloseHandle = nullptr;

    WinHttpDynamicApi() noexcept {
        mod = ::LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod == nullptr) {
            return;
        }
        Open = reinterpret_cast<PFN_WinHttpOpen>(::GetProcAddress(mod, "WinHttpOpen"));
        SetTimeouts = reinterpret_cast<PFN_WinHttpSetTimeouts>(::GetProcAddress(mod, "WinHttpSetTimeouts"));
        Connect = reinterpret_cast<PFN_WinHttpConnect>(::GetProcAddress(mod, "WinHttpConnect"));
        OpenRequest = reinterpret_cast<PFN_WinHttpOpenRequest>(::GetProcAddress(mod, "WinHttpOpenRequest"));
        SetOption = reinterpret_cast<PFN_WinHttpSetOption>(::GetProcAddress(mod, "WinHttpSetOption"));
        SendRequest = reinterpret_cast<PFN_WinHttpSendRequest>(::GetProcAddress(mod, "WinHttpSendRequest"));
        ReceiveResponse =
            reinterpret_cast<PFN_WinHttpReceiveResponse>(::GetProcAddress(mod, "WinHttpReceiveResponse"));
        QueryHeaders = reinterpret_cast<PFN_WinHttpQueryHeaders>(::GetProcAddress(mod, "WinHttpQueryHeaders"));
        QueryDataAvailable =
            reinterpret_cast<PFN_WinHttpQueryDataAvailable>(::GetProcAddress(mod, "WinHttpQueryDataAvailable"));
        ReadData = reinterpret_cast<PFN_WinHttpReadData>(::GetProcAddress(mod, "WinHttpReadData"));
        CloseHandle = reinterpret_cast<PFN_WinHttpCloseHandle>(::GetProcAddress(mod, "WinHttpCloseHandle"));
    }

    ~WinHttpDynamicApi() noexcept {
        if (mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }

    WinHttpDynamicApi(const WinHttpDynamicApi&) = delete;
    WinHttpDynamicApi& operator=(const WinHttpDynamicApi&) = delete;

    [[nodiscard]] bool IsValid() const noexcept {
        return Open && SetTimeouts && Connect && OpenRequest && SetOption && SendRequest &&
               ReceiveResponse && QueryHeaders && QueryDataAvailable && ReadData && CloseHandle;
    }
};

[[nodiscard]] bool ProbeCaptivePortalHttp(std::wstring& out_portal_url) noexcept {
    out_portal_url.clear();
    WinHttpDynamicApi http;
    if (!http.IsValid()) {
        return false;
    }

    struct WinHttpHandleGuard {
        const WinHttpDynamicApi& api;
        HINTERNET handle = nullptr;
        ~WinHttpHandleGuard() noexcept {
            if (handle != nullptr) {
                (void)api.CloseHandle(handle);
            }
        }
    };

    HINTERNET session = http.Open(
        L"Microsoft NCSI",
        WINHTTP_ACCESS_TYPE_NO_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (session == nullptr) {
        session = http.Open(
            L"Microsoft NCSI",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (session == nullptr) {
        return false;
    }
    WinHttpHandleGuard session_guard{http, session};

    (void)http.SetTimeouts(session, 2000, 2500, 2000, 2500);

    HINTERNET connect = http.Connect(session, L"www.msftconnecttest.com", INTERNET_DEFAULT_HTTP_PORT, 0);
    if (connect == nullptr) {
        return false;
    }
    WinHttpHandleGuard connect_guard{http, connect};

    HINTERNET request = http.OpenRequest(
        connect,
        L"GET",
        L"/connecttest.txt",
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        0);
    if (request == nullptr) {
        return false;
    }
    WinHttpHandleGuard request_guard{http, request};

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    (void)http.SetOption(
        request,
        WINHTTP_OPTION_REDIRECT_POLICY,
        &redirect_policy,
        sizeof(redirect_policy));

    if (!http.SendRequest(
            request,
            WINHTTP_NO_ADDITIONAL_HEADERS,
            0,
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0)) {
        return false;
    }

    if (!http.ReceiveResponse(request, nullptr)) {
        return false;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (!http.QueryHeaders(
            request,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status_code,
            &status_size,
            WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }

    if (status_code == 301 || status_code == 302 || status_code == 303 ||
        status_code == 307 || status_code == 308) {
        DWORD loc_bytes = 0;
        (void)http.QueryHeaders(
            request,
            WINHTTP_QUERY_LOCATION,
            WINHTTP_HEADER_NAME_BY_INDEX,
            nullptr,
            &loc_bytes,
            WINHTTP_NO_HEADER_INDEX);
        if (loc_bytes >= sizeof(wchar_t) && loc_bytes <= 8192u) {
            std::wstring loc((loc_bytes / sizeof(wchar_t)) + 1u, L'\0');
            DWORD buf_bytes = static_cast<DWORD>(loc.size() * sizeof(wchar_t));
            if (http.QueryHeaders(
                    request,
                    WINHTTP_QUERY_LOCATION,
                    WINHTTP_HEADER_NAME_BY_INDEX,
                    loc.data(),
                    &buf_bytes,
                    WINHTTP_NO_HEADER_INDEX)) {
                size_t chars = buf_bytes / sizeof(wchar_t);
                while (chars > 0 && loc[chars - 1] == L'\0') {
                    --chars;
                }
                loc.resize(chars);
                size_t start = 0;
                while (start < loc.size() &&
                       (loc[start] == L' ' || loc[start] == L'\t' ||
                        loc[start] == L'\r' || loc[start] == L'\n')) {
                    ++start;
                }
                size_t end = loc.size();
                while (end > start &&
                       (loc[end - 1] == L' ' || loc[end - 1] == L'\t' ||
                        loc[end - 1] == L'\r' || loc[end - 1] == L'\n')) {
                    --end;
                }
                if (end > start) {
                    std::wstring trimmed = loc.substr(start, end - start);
                    if ((trimmed.size() >= 7 && ::_wcsnicmp(trimmed.c_str(), L"http://", 7) == 0) ||
                        (trimmed.size() >= 8 && ::_wcsnicmp(trimmed.c_str(), L"https://", 8) == 0)) {
                        out_portal_url = std::move(trimmed);
                        return true;
                    }
                }
            }
        }
        out_portal_url = kDefaultCaptivePortalUrl;
        return true;
    }

    if (status_code == 200) {
        constexpr size_t kMaxBodyBytes = 512u;
        std::string body;
        body.reserve(kMaxBodyBytes);
        while (body.size() < kMaxBodyBytes) {
            DWORD avail = 0;
            if (!http.QueryDataAvailable(request, &avail) || avail == 0) {
                break;
            }
            const DWORD to_read = static_cast<DWORD>(
                (std::min)(static_cast<size_t>(avail), kMaxBodyBytes - body.size()));
            if (to_read == 0) {
                break;
            }
            const size_t prev_size = body.size();
            body.resize(prev_size + to_read);
            DWORD bytes_read = 0;
            if (!http.ReadData(request, body.data() + prev_size, to_read, &bytes_read)) {
                body.resize(prev_size);
                return false;
            }
            body.resize(prev_size + bytes_read);
            if (bytes_read == 0) {
                break;
            }
        }

        size_t start = 0;
        while (start < body.size() &&
               (body[start] == ' ' || body[start] == '\t' ||
                body[start] == '\r' || body[start] == '\n')) {
            ++start;
        }
        size_t end = body.size();
        while (end > start &&
               (body[end - 1] == ' ' || body[end - 1] == '\t' ||
                body[end - 1] == '\r' || body[end - 1] == '\n')) {
            --end;
        }
        const std::string_view trimmed(body.data() + start, end - start);
        if (trimmed != "Microsoft Connect Test") {
            out_portal_url = kDefaultCaptivePortalUrl;
            return true;
        }
        return false;
    }

    return false;
}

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

[[nodiscard]] constexpr bool IsEnterpriseAuthAlgo(uint32_t auth_algo) noexcept {
    return auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA) ||
           auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA) ||
           auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT) ||
           auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT_192);
}

[[nodiscard]] bool EqualsAsciiIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca + (L'a' - L'A'));
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb + (L'a' - L'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring_view ExtractXmlTagText(
    std::wstring_view xml,
    std::wstring_view open_tag,
    std::wstring_view close_tag) noexcept {
    const size_t open_pos = xml.find(open_tag);
    if (open_pos == std::wstring_view::npos) {
        return {};
    }
    const size_t val_start = open_pos + open_tag.size();
    const size_t close_pos = xml.find(close_tag, val_start);
    if (close_pos == std::wstring_view::npos) {
        return {};
    }
    return TrimWhitespaceView(xml.substr(val_start, close_pos - val_start));
}

[[nodiscard]] std::wstring UnescapeXmlText(std::wstring_view raw) {
    if (raw.find(L'&') == std::wstring_view::npos) {
        return std::wstring(raw);
    }
    std::wstring out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == L'&') {
            const std::wstring_view rest = raw.substr(i);
            if (rest.starts_with(L"&amp;")) {
                out.push_back(L'&');
                i += 4;
                continue;
            }
            if (rest.starts_with(L"&lt;")) {
                out.push_back(L'<');
                i += 3;
                continue;
            }
            if (rest.starts_with(L"&gt;")) {
                out.push_back(L'>');
                i += 3;
                continue;
            }
            if (rest.starts_with(L"&quot;")) {
                out.push_back(L'"');
                i += 5;
                continue;
            }
            if (rest.starts_with(L"&apos;")) {
                out.push_back(L'\'');
                i += 5;
                continue;
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

[[nodiscard]] std::wstring ParseProfileSsid(
    std::wstring_view xml,
    std::wstring_view fallback_profile_name) {
    const std::wstring_view ssid_block = ExtractXmlTagText(xml, L"<SSID>", L"</SSID>");
    if (!ssid_block.empty()) {
        const std::wstring_view name_val = ExtractXmlTagText(ssid_block, L"<name>", L"</name>");
        if (!name_val.empty()) {
            return UnescapeXmlText(name_val);
        }
    }
    return std::wstring(fallback_profile_name);
}

[[nodiscard]] bool ParseProfileIsHidden(std::wstring_view xml) noexcept {
    const std::wstring_view val = ExtractXmlTagText(xml, L"<nonBroadcast>", L"</nonBroadcast>");
    return EqualsAsciiIgnoreCase(val, L"true");
}

[[nodiscard]] std::wstring FormatProfileAuthDisplay(std::wstring_view auth_val) {
    if (EqualsAsciiIgnoreCase(auth_val, L"WPA3SAE")) {
        return L"WPA3-Personal";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"WPA2PSK")) {
        return L"WPA2-Personal";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"WPAPSK")) {
        return L"WPA-Personal";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"WPA3ENT") ||
        EqualsAsciiIgnoreCase(auth_val, L"WPA3ENT192")) {
        return L"WPA3-Enterprise";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"WPA2")) {
        return L"WPA2-Enterprise";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"WPA")) {
        return L"WPA-Enterprise";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"OWE")) {
        return L"OWE";
    }
    if (EqualsAsciiIgnoreCase(auth_val, L"open")) {
        return L"Open";
    }
    return std::wstring(auth_val);
}

[[nodiscard]] bool PatchProfileConnectionModeXml(std::wstring& xml, bool auto_connect) noexcept {
    const bool current_auto = ParseProfileConnectionModeIsAuto(xml);
    if (current_auto == auto_connect && xml.find(L"<connectionMode>") != std::wstring::npos) {
        return false;
    }
    const std::wstring_view target_mode = auto_connect ? L"auto" : L"manual";
    constexpr std::wstring_view kOpenTag = L"<connectionMode>";
    constexpr std::wstring_view kCloseTag = L"</connectionMode>";
    const size_t open_pos = xml.find(kOpenTag);
    if (open_pos != std::wstring::npos) {
        const size_t val_start = open_pos + kOpenTag.size();
        const size_t close_pos = xml.find(kCloseTag, val_start);
        if (close_pos != std::wstring::npos) {
            xml.replace(val_start, close_pos - val_start, target_mode);
            return true;
        }
        return false;
    }
    constexpr std::wstring_view kConnTypeClose = L"</connectionType>";
    const size_t ct_pos = xml.find(kConnTypeClose);
    if (ct_pos != std::wstring::npos) {
        std::wstring inserted = L"\r\n\t<connectionMode>";
        inserted.append(target_mode);
        inserted.append(L"</connectionMode>");
        xml.insert(ct_pos + kConnTypeClose.size(), inserted);
        return true;
    }
    return false;
}

[[nodiscard]] std::vector<SavedWifiProfileEntry> EnumerateSavedWifiProfiles(
    const WlanDynamicApi& wlan,
    HANDLE client_handle) noexcept {
    std::vector<SavedWifiProfileEntry> results;
    if (!wlan.IsValid() || !wlan.GetProfileList || !wlan.GetProfile || client_handle == nullptr) {
        return results;
    }

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) != ERROR_SUCCESS || if_list == nullptr) {
        return results;
    }

    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        const GUID& if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
        PWLAN_PROFILE_INFO_LIST prof_list = nullptr;
        if (wlan.GetProfileList(client_handle, &if_guid, nullptr, &prof_list) != ERROR_SUCCESS ||
            prof_list == nullptr) {
            continue;
        }

        for (DWORD p = 0; p < prof_list->dwNumberOfItems; ++p) {
            const WLAN_PROFILE_INFO& info = prof_list->ProfileInfo[p];
            if (info.strProfileName[0] == L'\0') {
                continue;
            }
            std::wstring prof_name(info.strProfileName);
            const bool duplicate = std::any_of(
                results.begin(),
                results.end(),
                [&](const SavedWifiProfileEntry& e) { return e.profile_name == prof_name; });
            if (duplicate) {
                continue;
            }

            SavedWifiProfileEntry entry{};
            entry.profile_name = prof_name;
            entry.ssid = prof_name;
            entry.is_auto_connect = true;
            entry.is_group_policy = (info.dwFlags & WLAN_PROFILE_GROUP_POLICY) != 0;

            LPWSTR raw_xml = nullptr;
            DWORD profile_flags = 0;
            DWORD granted_access = 0;
            if (wlan.GetProfile(
                    client_handle,
                    &if_guid,
                    prof_name.c_str(),
                    nullptr,
                    &raw_xml,
                    &profile_flags,
                    &granted_access) == ERROR_SUCCESS &&
                raw_xml != nullptr) {
                const std::wstring_view xml(raw_xml);
                entry.is_group_policy =
                    entry.is_group_policy || ((profile_flags & WLAN_PROFILE_GROUP_POLICY) != 0);
                entry.ssid = ParseProfileSsid(xml, prof_name);
                entry.is_auto_connect = ParseProfileConnectionModeIsAuto(xml);
                entry.is_hidden = ParseProfileIsHidden(xml);
                const std::wstring_view auth_val =
                    ExtractXmlTagText(xml, L"<authentication>", L"</authentication>");
                entry.auth_display = FormatProfileAuthDisplay(auth_val);
                wlan.FreeMemory(raw_xml);
            }

            results.push_back(std::move(entry));
        }

        wlan.FreeMemory(prof_list);
    }

    wlan.FreeMemory(if_list);
    return results;
}

[[nodiscard]] std::wstring FormatGuidBracedUpperW(const GUID& guid) {
    return std::format(
        L"{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}",
        static_cast<uint32_t>(guid.Data1),
        static_cast<uint16_t>(guid.Data2),
        static_cast<uint16_t>(guid.Data3),
        static_cast<uint8_t>(guid.Data4[0]),
        static_cast<uint8_t>(guid.Data4[1]),
        static_cast<uint8_t>(guid.Data4[2]),
        static_cast<uint8_t>(guid.Data4[3]),
        static_cast<uint8_t>(guid.Data4[4]),
        static_cast<uint8_t>(guid.Data4[5]),
        static_cast<uint8_t>(guid.Data4[6]),
        static_cast<uint8_t>(guid.Data4[7]));
}

[[nodiscard]] bool AdapterNameMatchesGuid(const char* adapter_name, const GUID& guid) noexcept {
    if (adapter_name == nullptr) {
        return false;
    }
    try {
        const std::string expected = std::format(
            "{{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}}",
            static_cast<uint32_t>(guid.Data1),
            static_cast<uint16_t>(guid.Data2),
            static_cast<uint16_t>(guid.Data3),
            static_cast<uint8_t>(guid.Data4[0]),
            static_cast<uint8_t>(guid.Data4[1]),
            static_cast<uint8_t>(guid.Data4[2]),
            static_cast<uint8_t>(guid.Data4[3]),
            static_cast<uint8_t>(guid.Data4[4]),
            static_cast<uint8_t>(guid.Data4[5]),
            static_cast<uint8_t>(guid.Data4[6]),
            static_cast<uint8_t>(guid.Data4[7]));
        return ::_stricmp(adapter_name, expected.c_str()) == 0;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] std::wstring FormatIpv4Address(const SOCKADDR_IN* sin) {
    if (sin == nullptr) {
        return {};
    }
    const auto& b = sin->sin_addr.S_un.S_un_b;
    return std::format(L"{}.{}.{}.{}", b.s_b1, b.s_b2, b.s_b3, b.s_b4);
}

[[nodiscard]] std::wstring FormatIpv6Address(const SOCKADDR_IN6* sin6) {
    if (sin6 == nullptr) {
        return {};
    }
    const uint8_t* bytes = sin6->sin6_addr.u.Byte;
    uint16_t words[8]{};
    for (int i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>(
            (static_cast<uint16_t>(bytes[2 * i]) << 8) |
            static_cast<uint16_t>(bytes[2 * i + 1]));
    }

    int best_start = -1;
    int best_len = 0;
    int cur_start = -1;
    int cur_len = 0;
    for (int i = 0; i < 8; ++i) {
        if (words[i] == 0) {
            if (cur_start < 0) {
                cur_start = i;
                cur_len = 1;
            } else {
                ++cur_len;
            }
            if (cur_len > best_len) {
                best_start = cur_start;
                best_len = cur_len;
            }
        } else {
            cur_start = -1;
            cur_len = 0;
        }
    }
    if (best_len < 2) {
        best_start = -1;
        best_len = 0;
    }

    std::wstring out;
    out.reserve(40);
    for (int i = 0; i < 8; ) {
        if (i == best_start) {
            out.append(L"::");
            i += best_len;
            continue;
        }
        if (!out.empty() && out.back() != L':') {
            out.push_back(L':');
        }
        out.append(std::format(L"{:x}", words[i]));
        ++i;
    }
    return out;
}

[[nodiscard]] bool IsIpv6LinkLocal(const SOCKADDR_IN6* sin6) noexcept {
    if (sin6 == nullptr) {
        return false;
    }
    const uint8_t* b = sin6->sin6_addr.u.Byte;
    const uint16_t w0 = static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
    return (w0 & 0xFFC0u) == 0xFE80u;
}

[[nodiscard]] bool IsIpv6WindowsSiteLocalDnsPlaceholder(const SOCKADDR_IN6* sin6) noexcept {
    if (sin6 == nullptr) {
        return false;
    }
    const uint8_t* b = sin6->sin6_addr.u.Byte;
    // fec0:0:0:ffff::*
    return b[0] == 0xFE && b[1] == 0xC0 &&
           b[2] == 0x00 && b[3] == 0x00 &&
           b[4] == 0x00 && b[5] == 0x00 &&
           b[6] == 0xFF && b[7] == 0xFF;
}

[[nodiscard]] std::wstring FormatMacAddress(const BYTE* addr, ULONG len) {
    if (addr == nullptr || len == 0) {
        return {};
    }
    std::wstring out;
    out.reserve(static_cast<size_t>(len) * 3u);
    for (ULONG i = 0; i < len; ++i) {
        if (i > 0) {
            out.push_back(L'-');
        }
        out.append(std::format(L"{:02X}", static_cast<unsigned int>(addr[i])));
    }
    return out;
}

[[nodiscard]] std::wstring FormatPhyProtocolText(DOT11_PHY_TYPE phy) {
    switch (static_cast<uint32_t>(phy)) {
        case 11u: // dot11_phy_type_eht
            return L"Wi-Fi 7 (802.11be)";
        case 10u: // dot11_phy_type_he
            return L"Wi-Fi 6 (802.11ax)";
        case static_cast<uint32_t>(dot11_phy_type_vht):
            return L"Wi-Fi 5 (802.11ac)";
        case static_cast<uint32_t>(dot11_phy_type_ht):
            return L"Wi-Fi 4 (802.11n)";
        case static_cast<uint32_t>(dot11_phy_type_erp):
            return L"802.11g";
        case static_cast<uint32_t>(dot11_phy_type_hrdsss):
            return L"802.11b";
        case static_cast<uint32_t>(dot11_phy_type_ofdm):
            return L"802.11a/g";
        case 9u: // dot11_phy_type_dmg
            return L"802.11ad";
        default:
            return {};
    }
}

[[nodiscard]] std::wstring FormatAuthAlgoSecurityText(uint32_t auth_algo) {
    switch (auth_algo) {
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE):
            return L"WPA3-Personal";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA_PSK):
            return L"WPA2-Personal";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA_PSK):
            return L"WPA-Personal";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT):
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT_192):
            return L"WPA3-Enterprise";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA):
            return L"WPA2-Enterprise";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA):
            return L"WPA-Enterprise";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE):
            return L"OWE";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_OPEN):
            return L"Open";
        case static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_SHARED_KEY):
            return L"WEP";
        default:
            return {};
    }
}

[[nodiscard]] WifiConnectionDetails QueryWifiConnectionDetails(
    const WlanDynamicApi& wlan,
    HANDLE client_handle,
    const GUID& if_guid,
    const std::wstring& connected_ssid) noexcept {
    WifiConnectionDetails details{};
    details.ssid = connected_ssid;
    if (IsZeroGuid(if_guid)) {
        return details;
    }
    try {
        details.adapter_guid = FormatGuidBracedUpperW(if_guid);
    } catch (...) {
    }

    bool have_conn = false;
    DOT11_MAC_ADDRESS cur_bssid{};
    DOT11_SSID cur_dot11_ssid{};
    DOT11_BSS_TYPE cur_bss_type = dot11_BSS_type_infrastructure;
    BOOL cur_sec_enabled = FALSE;

    if (wlan.IsValid() && wlan.QueryInterface != nullptr && client_handle != nullptr) {
        struct ScopedSelfWlanLocationGuard {
            ScopedSelfWlanLocationGuard() noexcept {
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            }
            ~ScopedSelfWlanLocationGuard() noexcept {
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            }
        } self_wlan_loc_guard;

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
                const auto* conn = static_cast<const WLAN_CONNECTION_ATTRIBUTES*>(data_ptr);
                have_conn = true;
                std::memcpy(cur_bssid, conn->wlanAssociationAttributes.dot11Bssid, sizeof(cur_bssid));
                cur_dot11_ssid = conn->wlanAssociationAttributes.dot11Ssid;
                cur_bss_type = conn->wlanAssociationAttributes.dot11BssType;
                cur_sec_enabled = conn->wlanSecurityAttributes.bSecurityEnabled;

                const size_t prof_len = ::wcsnlen(conn->strProfileName, WLAN_MAX_NAME_LENGTH);
                if (prof_len > 0) {
                    details.profile_name.assign(conn->strProfileName, prof_len);
                }
                if (details.ssid.empty()) {
                    details.ssid = DecodeDot11Ssid(conn->wlanAssociationAttributes.dot11Ssid);
                    if (details.ssid.empty() && !details.profile_name.empty()) {
                        details.ssid = details.profile_name;
                    }
                }
                details.protocol_text = FormatPhyProtocolText(conn->wlanAssociationAttributes.dot11PhyType);
                details.rx_rate_mbps = conn->wlanAssociationAttributes.ulRxRate / 1000u;
                details.tx_rate_mbps = conn->wlanAssociationAttributes.ulTxRate / 1000u;
                details.security_text = FormatAuthAlgoSecurityText(
                    static_cast<uint32_t>(conn->wlanSecurityAttributes.dot11AuthAlgorithm));
            }
            wlan.FreeMemory(data_ptr);
        }

        // Query current channel number
        data_size = 0;
        data_ptr = nullptr;
        opcode_type = wlan_opcode_value_type_invalid;
        if (wlan.QueryInterface(
                client_handle,
                &if_guid,
                wlan_intf_opcode_channel_number,
                nullptr,
                &data_size,
                &data_ptr,
                &opcode_type) == ERROR_SUCCESS &&
            data_ptr != nullptr) {
            if (data_size >= sizeof(ULONG)) {
                details.channel = static_cast<uint32_t>(*static_cast<const ULONG*>(data_ptr));
            }
            wlan.FreeMemory(data_ptr);
        }

        // Match BSSID against BSS list to determine exact band frequency
        if (have_conn && wlan.GetNetworkBssList != nullptr) {
            PWLAN_BSS_LIST bss_list = nullptr;
            DWORD bss_err = wlan.GetNetworkBssList(
                client_handle,
                &if_guid,
                (cur_dot11_ssid.uSSIDLength > 0) ? &cur_dot11_ssid : nullptr,
                cur_bss_type,
                cur_sec_enabled,
                nullptr,
                &bss_list);
            if (bss_err != ERROR_SUCCESS || bss_list == nullptr) {
                bss_list = nullptr;
                bss_err = wlan.GetNetworkBssList(
                    client_handle,
                    &if_guid,
                    nullptr,
                    dot11_BSS_type_any,
                    FALSE,
                    nullptr,
                    &bss_list);
            }
            if (bss_err == ERROR_SUCCESS && bss_list != nullptr) {
                for (DWORD b = 0; b < bss_list->dwNumberOfItems; ++b) {
                    const WLAN_BSS_ENTRY& bss = bss_list->wlanBssEntries[b];
                    if (std::memcmp(bss.dot11Bssid, cur_bssid, sizeof(cur_bssid)) == 0) {
                        const ULONG freq_khz = bss.ulChCenterFrequency;
                        if (freq_khz >= 5900000u) {
                            details.band_text = L"6 GHz";
                        } else if (freq_khz >= 4900000u) {
                            details.band_text = L"5 GHz";
                        } else if (freq_khz >= 2400000u) {
                            details.band_text = L"2.4 GHz";
                        }
                        break;
                    }
                }
                wlan.FreeMemory(bss_list);
            }
        }
    }

    if (details.band_text.empty() && details.channel > 0) {
        details.band_text = (details.channel <= 14u) ? L"2.4 GHz" : L"5 GHz";
    }

    // Query IPv4, IPv6, gateway, DNS, MAC via GetAdaptersAddresses
    ULONG buf_len = 16384u;
    std::vector<uint8_t> buf;
    DWORD ga_err = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && ga_err == ERROR_BUFFER_OVERFLOW; ++attempt) {
        if (buf_len > 2u * 1024u * 1024u) {
            break;
        }
        buf.resize(buf_len);
        ga_err = ::GetAdaptersAddresses(
            AF_UNSPEC,
            GAA_FLAG_INCLUDE_GATEWAYS,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
            &buf_len);
    }

    if (ga_err == ERROR_SUCCESS && !buf.empty()) {
        for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
             adapter != nullptr;
             adapter = adapter->Next) {
            if (!AdapterNameMatchesGuid(adapter->AdapterName, if_guid)) {
                continue;
            }

            if (adapter->PhysicalAddressLength > 0) {
                details.mac_address =
                    FormatMacAddress(adapter->PhysicalAddress, adapter->PhysicalAddressLength);
            }

            // Unicast addresses: first IPv4, prefer global/non-link-local IPv6
            std::wstring fallback_ipv6;
            for (const auto* ua = adapter->FirstUnicastAddress;
                 ua != nullptr;
                 ua = ua->Next) {
                if (ua->Address.lpSockaddr == nullptr) {
                    continue;
                }
                const ADDRESS_FAMILY fam = ua->Address.lpSockaddr->sa_family;
                if (fam == AF_INET && details.ipv4_address.empty()) {
                    details.ipv4_address = FormatIpv4Address(
                        reinterpret_cast<const SOCKADDR_IN*>(ua->Address.lpSockaddr));
                } else if (fam == AF_INET6 && details.ipv6_address.empty()) {
                    const auto* sin6 = reinterpret_cast<const SOCKADDR_IN6*>(ua->Address.lpSockaddr);
                    if (!IsIpv6LinkLocal(sin6)) {
                        details.ipv6_address = FormatIpv6Address(sin6);
                    } else if (fallback_ipv6.empty()) {
                        fallback_ipv6 = FormatIpv6Address(sin6);
                    }
                }
            }
            if (details.ipv6_address.empty() && !fallback_ipv6.empty()) {
                details.ipv6_address = std::move(fallback_ipv6);
            }

            // Gateways: first IPv4, fallback IPv6
            std::wstring fallback_gw6;
            for (const auto* gw = adapter->FirstGatewayAddress;
                 gw != nullptr;
                 gw = gw->Next) {
                if (gw->Address.lpSockaddr == nullptr) {
                    continue;
                }
                const ADDRESS_FAMILY fam = gw->Address.lpSockaddr->sa_family;
                if (fam == AF_INET && details.gateway.empty()) {
                    details.gateway = FormatIpv4Address(
                        reinterpret_cast<const SOCKADDR_IN*>(gw->Address.lpSockaddr));
                } else if (fam == AF_INET6 && fallback_gw6.empty()) {
                    fallback_gw6 = FormatIpv6Address(
                        reinterpret_cast<const SOCKADDR_IN6*>(gw->Address.lpSockaddr));
                }
            }
            if (details.gateway.empty() && !fallback_gw6.empty()) {
                details.gateway = std::move(fallback_gw6);
            }

            // DNS servers: prefer IPv4 then IPv6, up to 3 entries
            std::vector<std::wstring> dns_v4;
            std::vector<std::wstring> dns_v6;
            auto append_unique = [](std::vector<std::wstring>& vec, std::wstring addr) {
                if (addr.empty()) {
                    return;
                }
                if (std::find(vec.begin(), vec.end(), addr) == vec.end()) {
                    vec.push_back(std::move(addr));
                }
            };
            for (const auto* dns = adapter->FirstDnsServerAddress;
                 dns != nullptr;
                 dns = dns->Next) {
                if (dns->Address.lpSockaddr == nullptr) {
                    continue;
                }
                const ADDRESS_FAMILY fam = dns->Address.lpSockaddr->sa_family;
                if (fam == AF_INET) {
                    append_unique(
                        dns_v4,
                        FormatIpv4Address(
                            reinterpret_cast<const SOCKADDR_IN*>(dns->Address.lpSockaddr)));
                } else if (fam == AF_INET6) {
                    const auto* sin6 =
                        reinterpret_cast<const SOCKADDR_IN6*>(dns->Address.lpSockaddr);
                    if (!IsIpv6WindowsSiteLocalDnsPlaceholder(sin6)) {
                        append_unique(dns_v6, FormatIpv6Address(sin6));
                    }
                }
            }

            std::vector<std::wstring> combined_dns;
            combined_dns.reserve(3);
            for (const auto& s : dns_v4) {
                if (combined_dns.size() >= 3u) {
                    break;
                }
                combined_dns.push_back(s);
            }
            for (const auto& s : dns_v6) {
                if (combined_dns.size() >= 3u) {
                    break;
                }
                combined_dns.push_back(s);
            }
            for (size_t i = 0; i < combined_dns.size(); ++i) {
                if (i > 0) {
                    details.dns_servers.append(L", ");
                }
                details.dns_servers.append(combined_dns[i]);
            }

            break;
        }
    }

    // Query network category (Public / Private / DomainAuthenticated) via COM INetworkListManager
    try {
        struct ScopedNlmComInit {
            bool should_uninit = false;
            bool usable = false;
            ScopedNlmComInit() noexcept {
                const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (hr == S_OK || hr == S_FALSE) {
                    should_uninit = true;
                    usable = true;
                } else if (hr == RPC_E_CHANGED_MODE) {
                    should_uninit = false;
                    usable = true;
                }
            }
            ~ScopedNlmComInit() noexcept {
                if (should_uninit) {
                    ::CoUninitialize();
                }
            }
            ScopedNlmComInit(const ScopedNlmComInit&) = delete;
            ScopedNlmComInit& operator=(const ScopedNlmComInit&) = delete;
        } com_init;

        if (com_init.usable) {
            Microsoft::WRL::ComPtr<INetworkListManager> nlm;
            HRESULT hr = ::CoCreateInstance(
                CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm));
            Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
            if (SUCCEEDED(hr) && nlm) {
                hr = nlm->GetNetworkConnections(&enum_conn);
            }
            if (SUCCEEDED(hr) && enum_conn) {
                for (int guard_idx = 0; guard_idx < 64; ++guard_idx) {
                    Microsoft::WRL::ComPtr<INetworkConnection> conn;
                    ULONG fetched = 0;
                    if (enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched) != S_OK ||
                        fetched == 0 || !conn) {
                        break;
                    }
                    VARIANT_BOOL is_conn = VARIANT_FALSE;
                    if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
                        continue;
                    }
                    GUID adapter_id{};
                    if (FAILED(conn->GetAdapterId(&adapter_id)) || !IsSameGuid(adapter_id, if_guid)) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<INetwork> net;
                    if (SUCCEEDED(conn->GetNetwork(&net)) && net) {
                        NLM_NETWORK_CATEGORY cat = NLM_NETWORK_CATEGORY_PUBLIC;
                        if (SUCCEEDED(net->GetCategory(&cat))) {
                            switch (cat) {
                                case NLM_NETWORK_CATEGORY_PUBLIC:
                                    details.network_category = WifiNetworkCategory::Public;
                                    break;
                                case NLM_NETWORK_CATEGORY_PRIVATE:
                                    details.network_category = WifiNetworkCategory::Private;
                                    break;
                                case NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED:
                                    details.network_category = WifiNetworkCategory::DomainAuthenticated;
                                    break;
                                default:
                                    details.network_category = WifiNetworkCategory::Unknown;
                                    break;
                            }
                        }
                    }
                    break;
                }
            }
        }
    } catch (...) {
    }

    // Query metered connection status via WinRT ConnectionProfile::GetConnectionCost
    try {
        const winrt::guid target_adapter_guid(if_guid);
        auto inspect_cost = [&](const ConnectionProfile& profile) -> bool {
            if (!profile || !profile.IsWlanConnectionProfile()) {
                return false;
            }
            auto cost = profile.GetConnectionCost();
            if (!cost) {
                return false;
            }
            const NetworkCostType ct = cost.NetworkCostType();
            if (ct == NetworkCostType::Fixed || ct == NetworkCostType::Variable) {
                details.is_metered = true;
                details.metered_known = true;
            } else {
                // Unrestricted or Unknown -> treat as non-metered and toggleable
                details.is_metered = false;
                details.metered_known = true;
            }
            if (details.profile_name.empty()) {
                details.profile_name = std::wstring(profile.ProfileName());
            }
            return true;
        };

        ConnectionProfile matched_by_guid{nullptr};
        ConnectionProfile matched_by_name{nullptr};
        if (auto profiles = NetworkInformation::GetConnectionProfiles()) {
            for (const auto& profile : profiles) {
                if (!profile || !profile.IsWlanConnectionProfile()) {
                    continue;
                }
                if (profile.GetNetworkConnectivityLevel() == NetworkConnectivityLevel::None) {
                    continue;
                }
                if (auto adapter = profile.NetworkAdapter()) {
                    if (adapter.NetworkAdapterId() == target_adapter_guid) {
                        matched_by_guid = profile;
                        break;
                    }
                }
                if (!matched_by_name && !details.profile_name.empty() &&
                    std::wstring_view(profile.ProfileName()) == details.profile_name) {
                    matched_by_name = profile;
                }
            }
        }

        if (matched_by_guid) {
            (void)inspect_cost(matched_by_guid);
        } else if (matched_by_name) {
            (void)inspect_cost(matched_by_name);
        } else if (ConnectionProfile internet_profile = NetworkInformation::GetInternetConnectionProfile()) {
            (void)inspect_cost(internet_profile);
        }
    } catch (...) {
    }

    return details;
}

[[nodiscard]] bool IsValidSafeProfileNameArg(std::wstring_view s) noexcept {
    if (s.empty() || s.size() > 255u) {
        return false;
    }
    for (wchar_t ch : s) {
        if (ch < 0x20 || ch == L'"' || ch == L'\r' || ch == L'\n') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring QuoteWin32CmdArg(std::wstring_view arg) {
    std::wstring out;
    out.reserve(arg.size() + 4u);
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2u + 1u, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2u, L'\\');
    }
    out.push_back(L'"');
    return out;
}

[[nodiscard]] bool IsCurrentProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret_len);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

[[nodiscard]] int ApplyNetworkCategoryInternal(
    const GUID& adapter_guid,
    WifiNetworkCategory target_cat) noexcept {
    if (IsZeroGuid(adapter_guid) ||
        (target_cat != WifiNetworkCategory::Public && target_cat != WifiNetworkCategory::Private)) {
        return 1;
    }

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
    } com_init;

    if (!com_init.usable) {
        return 1;
    }

    Microsoft::WRL::ComPtr<INetworkListManager> nlm;
    HRESULT hr = ::CoCreateInstance(
        CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm));
    if (FAILED(hr) || !nlm) {
        return 1;
    }

    Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
    hr = nlm->GetNetworkConnections(&enum_conn);
    if (FAILED(hr) || !enum_conn) {
        return 1;
    }

    const NLM_NETWORK_CATEGORY desired = (target_cat == WifiNetworkCategory::Private)
        ? NLM_NETWORK_CATEGORY_PRIVATE
        : NLM_NETWORK_CATEGORY_PUBLIC;

    for (int guard_idx = 0; guard_idx < 64; ++guard_idx) {
        Microsoft::WRL::ComPtr<INetworkConnection> conn;
        ULONG fetched = 0;
        if (enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched) != S_OK ||
            fetched == 0 || !conn) {
            break;
        }
        VARIANT_BOOL is_conn = VARIANT_FALSE;
        if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
            continue;
        }
        GUID id{};
        if (FAILED(conn->GetAdapterId(&id)) || !IsSameGuid(id, adapter_guid)) {
            continue;
        }
        Microsoft::WRL::ComPtr<INetwork> net;
        if (FAILED(conn->GetNetwork(&net)) || !net) {
            return 1;
        }
        NLM_NETWORK_CATEGORY cur_cat = NLM_NETWORK_CATEGORY_PUBLIC;
        if (SUCCEEDED(net->GetCategory(&cur_cat))) {
            if (cur_cat == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED) {
                return 1;
            }
            if (cur_cat == desired) {
                return 0;
            }
        }
        return SUCCEEDED(net->SetCategory(desired)) ? 0 : 1;
    }

    return 1;
}

void EnsureDusmSvcRunningIfNotDisabled() noexcept {
    struct ScHandleGuard {
        SC_HANDLE h = nullptr;
        ~ScHandleGuard() noexcept {
            if (h != nullptr) {
                ::CloseServiceHandle(h);
            }
        }
    };

    ScHandleGuard scm{::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (scm.h == nullptr) {
        return;
    }

    ScHandleGuard svc{::OpenServiceW(
        scm.h,
        L"DusmSvc",
        SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG | SERVICE_START)};
    if (svc.h == nullptr) {
        return;
    }

    SERVICE_STATUS_PROCESS ssp{};
    DWORD bytes_needed = 0;
    if (::QueryServiceStatusEx(
            svc.h,
            SC_STATUS_PROCESS_INFO,
            reinterpret_cast<LPBYTE>(&ssp),
            sizeof(ssp),
            &bytes_needed) &&
        ssp.dwCurrentState == SERVICE_RUNNING) {
        return;
    }

    DWORD cfg_needed = 0;
    (void)::QueryServiceConfigW(svc.h, nullptr, 0, &cfg_needed);
    if (cfg_needed > 0 && cfg_needed <= 65536u) {
        std::vector<BYTE> cfg_buf(cfg_needed);
        auto* cfg = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(cfg_buf.data());
        if (::QueryServiceConfigW(svc.h, cfg, cfg_needed, &cfg_needed) &&
            cfg->dwStartType == SERVICE_DISABLED) {
            return;
        }
    }

    bool started_now = false;
    if (ssp.dwCurrentState == SERVICE_STOPPED || ssp.dwCurrentState == SERVICE_STOP_PENDING) {
        if (::StartServiceW(svc.h, 0, nullptr)) {
            started_now = true;
        } else if (::GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
            return;
        }
    }

    for (int i = 0; i < 30; ++i) {
        if (::QueryServiceStatusEx(
                svc.h,
                SC_STATUS_PROCESS_INFO,
                reinterpret_cast<LPBYTE>(&ssp),
                sizeof(ssp),
                &bytes_needed) &&
            ssp.dwCurrentState == SERVICE_RUNNING) {
            if (started_now) {
                ::Sleep(150);
            }
            return;
        }
        ::Sleep(100);
    }
}

[[nodiscard]] std::wstring ResolveInterfaceAliasFromGuid(const GUID& if_guid) noexcept {
    if (IsZeroGuid(if_guid)) {
        return {};
    }
    NET_LUID luid{};
    if (::ConvertInterfaceGuidToLuid(&if_guid, &luid) != NO_ERROR) {
        return {};
    }
    wchar_t alias_buf[NDIS_IF_MAX_STRING_SIZE + 1]{};
    if (::ConvertInterfaceLuidToAlias(&luid, alias_buf, NDIS_IF_MAX_STRING_SIZE + 1) != NO_ERROR) {
        return {};
    }
    std::wstring alias(alias_buf);
    if (!IsValidSafeProfileNameArg(alias)) {
        return {};
    }
    return alias;
}

[[nodiscard]] int ApplyWifiMeteredInternal(
    std::wstring_view profile_name,
    bool metered,
    std::wstring_view adapter_guid_str = {}) noexcept {
    if (!IsValidSafeProfileNameArg(profile_name)) {
        return 1;
    }

    EnsureDusmSvcRunningIfNotDisabled();

    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len == 0 || sys_len >= MAX_PATH) {
        return 1;
    }

    try {
        std::wstring interface_alias;
        if (!adapter_guid_str.empty()) {
            GUID parsed_guid{};
            const std::wstring guid_copy(adapter_guid_str);
            if (SUCCEEDED(::CLSIDFromString(guid_copy.c_str(), &parsed_guid))) {
                interface_alias = ResolveInterfaceAliasFromGuid(parsed_guid);
            }
        }

        std::wstring netsh_path(sys_dir, sys_len);
        netsh_path.append(L"\\netsh.exe");

        std::wstring cmd_line;
        cmd_line.reserve(netsh_path.size() + profile_name.size() + interface_alias.size() + 80u);
        cmd_line.push_back(L'"');
        cmd_line.append(netsh_path);
        cmd_line.append(L"\" wlan set profileparameter name=\"");
        cmd_line.append(profile_name);
        cmd_line.push_back(L'"');
        if (!interface_alias.empty()) {
            cmd_line.append(L" interface=\"");
            cmd_line.append(interface_alias);
            cmd_line.push_back(L'"');
        }
        cmd_line.append(L" cost=");
        cmd_line.append(metered ? L"Fixed" : L"Unrestricted");

        std::vector<wchar_t> cmd_buf(cmd_line.begin(), cmd_line.end());
        cmd_buf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(
                netsh_path.c_str(),
                cmd_buf.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                sys_dir,
                &si,
                &pi)) {
            return 1;
        }

        if (pi.hThread != nullptr) {
            ::CloseHandle(pi.hThread);
        }
        struct ProcessHandleGuard {
            HANDLE h = nullptr;
            ~ProcessHandleGuard() noexcept {
                if (h != nullptr) {
                    ::CloseHandle(h);
                }
            }
        } proc_guard{pi.hProcess};

        const DWORD wait_res = ::WaitForSingleObject(pi.hProcess, 10000);
        if (wait_res != WAIT_OBJECT_0) {
            (void)::TerminateProcess(pi.hProcess, 1);
            return 1;
        }

        DWORD exit_code = 1;
        if (!::GetExitCodeProcess(pi.hProcess, &exit_code)) {
            return 1;
        }
        return (exit_code == 0) ? 0 : 1;
    } catch (...) {
        return 1;
    }
}

[[nodiscard]] bool RunElevatedSelfNetApplyEx(
    const std::wstring& params,
    bool* out_uac_cancelled = nullptr) noexcept {
    if (out_uac_cancelled != nullptr) {
        *out_uac_cancelled = false;
    }
    try {
        std::wstring exe_path(MAX_PATH, L'\0');
        DWORD len = 0;
        for (int attempt = 0; attempt < 4; ++attempt) {
            len = ::GetModuleFileNameW(nullptr, exe_path.data(), static_cast<DWORD>(exe_path.size()));
            if (len == 0) {
                return false;
            }
            if (len < exe_path.size()) {
                exe_path.resize(len);
                break;
            }
            exe_path.resize(exe_path.size() * 2u);
        }
        if (exe_path.empty()) {
            return false;
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = exe_path.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;

        if (!::ShellExecuteExW(&sei)) {
            if (out_uac_cancelled != nullptr && ::GetLastError() == ERROR_CANCELLED) {
                *out_uac_cancelled = true;
            }
            return false;
        }

        if (sei.hProcess == nullptr) {
            return false;
        }

        struct ProcessHandleGuard {
            HANDLE h = nullptr;
            ~ProcessHandleGuard() noexcept {
                if (h != nullptr) {
                    ::CloseHandle(h);
                }
            }
        } proc_guard{sei.hProcess};

        const DWORD wait_res = ::WaitForSingleObject(sei.hProcess, 20000);
        if (wait_res != WAIT_OBJECT_0) {
            return false;
        }

        DWORD exit_code = 1;
        if (!::GetExitCodeProcess(sei.hProcess, &exit_code)) {
            return false;
        }
        return exit_code == 0;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool RunElevatedSelfNetApply(const std::wstring& params) noexcept {
    return RunElevatedSelfNetApplyEx(params, nullptr);
}

[[nodiscard]] int ApplyNetworkAdapterEnabledInternal(
    std::wstring_view adapter_alias,
    bool enable) noexcept {
    if (!IsValidSafeProfileNameArg(adapter_alias)) {
        return 1;
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (sys_len == 0 || sys_len >= MAX_PATH) {
        return 1;
    }

    try {
        std::wstring netsh_path(sys_dir, sys_len);
        netsh_path.append(L"\\netsh.exe");

        std::wstring name_arg = L"name=";
        name_arg.append(adapter_alias);
        const std::wstring quoted_name_arg = QuoteWin32CmdArg(name_arg);

        std::wstring cmd_line;
        cmd_line.reserve(netsh_path.size() + quoted_name_arg.size() + 64u);
        cmd_line.push_back(L'"');
        cmd_line.append(netsh_path);
        cmd_line.append(L"\" interface set interface ");
        cmd_line.append(quoted_name_arg);
        cmd_line.append(enable ? L" admin=enabled" : L" admin=disabled");

        std::vector<wchar_t> cmd_buf(cmd_line.begin(), cmd_line.end());
        cmd_buf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(
                netsh_path.c_str(),
                cmd_buf.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                sys_dir,
                &si,
                &pi)) {
            return 1;
        }

        if (pi.hThread != nullptr) {
            ::CloseHandle(pi.hThread);
        }
        struct ProcessHandleGuard {
            HANDLE h = nullptr;
            ~ProcessHandleGuard() noexcept {
                if (h != nullptr) {
                    ::CloseHandle(h);
                }
            }
        } proc_guard{pi.hProcess};

        const DWORD wait_res = ::WaitForSingleObject(pi.hProcess, 10000);
        if (wait_res != WAIT_OBJECT_0) {
            (void)::TerminateProcess(pi.hProcess, 1);
            return 1;
        }

        DWORD exit_code = 1;
        if (!::GetExitCodeProcess(pi.hProcess, &exit_code)) {
            return 1;
        }
        return (exit_code == 0) ? 0 : 1;
    } catch (...) {
        return 1;
    }
}

[[nodiscard]] bool PerformSetNetworkAdapterEnabled(
    const std::wstring& adapter_alias,
    bool enable,
    bool* out_uac_cancelled = nullptr) noexcept {
    if (out_uac_cancelled != nullptr) {
        *out_uac_cancelled = false;
    }
    if (!IsValidSafeProfileNameArg(adapter_alias)) {
        return false;
    }
    if (IsCurrentProcessElevated()) {
        return ApplyNetworkAdapterEnabledInternal(adapter_alias, enable) == 0;
    }
    try {
        const std::wstring params = std::format(
            L"--net-apply adapter {} {}",
            QuoteWin32CmdArg(adapter_alias),
            enable ? L"enable" : L"disable");
        return RunElevatedSelfNetApplyEx(params, out_uac_cancelled);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] WifiProfileSecretResult QueryWifiProfileSecretInternal(
    std::wstring_view profile_name) noexcept {
    WifiProfileSecretResult res{};
    res.profile_name = std::wstring(profile_name);
    if (!IsValidSafeProfileNameArg(profile_name)) {
        return res;
    }

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.GetProfile) {
        return res;
    }

    DWORD negotiated = 0;
    HANDLE h_client = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated, &h_client) != ERROR_SUCCESS || h_client == nullptr) {
        return res;
    }
    struct WlanGuard {
        const WlanDynamicApi& api;
        HANDLE h = nullptr;
        ~WlanGuard() noexcept {
            if (h != nullptr) {
                api.CloseHandle(h, nullptr);
            }
        }
    } wlan_guard{wlan, h_client};

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(h_client, nullptr, &if_list) != ERROR_SUCCESS || if_list == nullptr) {
        return res;
    }
    struct IfListGuard {
        const WlanDynamicApi& api;
        PWLAN_INTERFACE_INFO_LIST list = nullptr;
        ~IfListGuard() noexcept {
            if (list != nullptr) {
                api.FreeMemory(list);
            }
        }
    } if_guard{wlan, if_list};

    const std::wstring prof_copy(profile_name);
    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        const GUID& if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
        LPWSTR raw_xml = nullptr;
        DWORD flags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
        DWORD access = 0;
        const DWORD err = wlan.GetProfile(
            h_client,
            &if_guid,
            prof_copy.c_str(),
            nullptr,
            &raw_xml,
            &flags,
            &access);
        if (err == ERROR_SUCCESS && raw_xml != nullptr) {
            const std::wstring_view xml(raw_xml);
            res.ok = true;
            res.ssid = ParseProfileSsid(xml, profile_name);
            res.is_hidden = ParseProfileIsHidden(xml);
            const std::wstring_view auth_val =
                ExtractXmlTagText(xml, L"<authentication>", L"</authentication>");
            res.auth_display = FormatProfileAuthDisplay(auth_val);

            if (EqualsAsciiIgnoreCase(auth_val, L"open") ||
                EqualsAsciiIgnoreCase(auth_val, L"OWE")) {
                res.is_open = true;
                res.auth_type = L"nopass";
            } else if (EqualsAsciiIgnoreCase(auth_val, L"WEP") ||
                       EqualsAsciiIgnoreCase(auth_val, L"shared")) {
                res.auth_type = L"WEP";
            } else if (EqualsAsciiIgnoreCase(auth_val, L"WPA3ENT") ||
                       EqualsAsciiIgnoreCase(auth_val, L"WPA3ENT192") ||
                       EqualsAsciiIgnoreCase(auth_val, L"WPA2") ||
                       EqualsAsciiIgnoreCase(auth_val, L"WPA")) {
                res.is_enterprise = true;
                res.auth_type = L"WPA2-EAP";
            } else {
                res.auth_type = L"WPA";
            }

            if (!res.is_open && !res.is_enterprise) {
                const std::wstring_view prot_val =
                    ExtractXmlTagText(xml, L"<protected>", L"</protected>");
                const std::wstring_view key_val =
                    ExtractXmlTagText(xml, L"<keyMaterial>", L"</keyMaterial>");
                if (!key_val.empty() && !EqualsAsciiIgnoreCase(prot_val, L"true")) {
                    res.password = UnescapeXmlText(key_val);
                }
            }

            const size_t xml_chars = std::wcslen(raw_xml);
            ::SecureZeroMemory(raw_xml, xml_chars * sizeof(wchar_t));
            wlan.FreeMemory(raw_xml);
            return res;
        }
    }
    return res;
}

[[nodiscard]] std::vector<uint8_t> SerializeWifiSecretPayload(
    const WifiProfileSecretResult& r) {
    std::vector<uint8_t> out;
    auto push_u32 = [&out](uint32_t v) {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        out.insert(out.end(), p, p + sizeof(uint32_t));
    };
    auto push_wstr = [&](const std::wstring& s) {
        const uint32_t chars = static_cast<uint32_t>(s.size());
        push_u32(chars);
        if (chars > 0) {
            const auto* p = reinterpret_cast<const uint8_t*>(s.data());
            out.insert(out.end(), p, p + static_cast<size_t>(chars) * sizeof(wchar_t));
        }
    };

    const uint32_t flags =
        (r.ok ? 1u : 0u) |
        (r.is_open ? 2u : 0u) |
        (r.is_enterprise ? 4u : 0u) |
        (r.is_hidden ? 8u : 0u);
    push_u32(0x4C53574Bu); // 'LSWK'
    push_u32(flags);
    push_wstr(r.ssid);
    push_wstr(r.auth_type);
    push_wstr(r.auth_display);
    push_wstr(r.password);
    return out;
}

[[nodiscard]] bool DeserializeWifiSecretPayload(
    const uint8_t* data,
    size_t len,
    WifiProfileSecretResult& out) {
    size_t pos = 0;
    auto read_u32 = [&](uint32_t& v) -> bool {
        if (pos + sizeof(uint32_t) > len) return false;
        std::memcpy(&v, data + pos, sizeof(uint32_t));
        pos += sizeof(uint32_t);
        return true;
    };
    auto read_wstr = [&](std::wstring& s) -> bool {
        uint32_t chars = 0;
        if (!read_u32(chars) || chars > 4096u) return false;
        const size_t bytes = static_cast<size_t>(chars) * sizeof(wchar_t);
        if (pos + bytes > len) return false;
        s.resize(chars);
        if (bytes > 0) {
            std::memcpy(s.data(), data + pos, bytes);
            pos += bytes;
        }
        return true;
    };

    uint32_t magic = 0;
    uint32_t flags = 0;
    if (!read_u32(magic) || magic != 0x4C53574Bu || !read_u32(flags)) {
        return false;
    }
    if (!read_wstr(out.ssid) ||
        !read_wstr(out.auth_type) ||
        !read_wstr(out.auth_display) ||
        !read_wstr(out.password)) {
        return false;
    }
    out.ok = (flags & 1u) != 0;
    out.is_open = (flags & 2u) != 0;
    out.is_enterprise = (flags & 4u) != 0;
    out.is_hidden = (flags & 8u) != 0;
    return true;
}

[[nodiscard]] int WriteWifiProfileSecretToPipeInternal(
    std::wstring_view profile_name,
    std::wstring_view pipe_name) noexcept {
    constexpr std::wstring_view kPrefix = L"\\\\.\\pipe\\LiteShellWifiKey_";
    if (!pipe_name.starts_with(kPrefix) || pipe_name.size() > 128u ||
        !IsValidSafeProfileNameArg(profile_name)) {
        return 2;
    }

    WifiProfileSecretResult secret = QueryWifiProfileSecretInternal(profile_name);
    std::vector<uint8_t> payload = SerializeWifiSecretPayload(secret);
    if (!secret.password.empty()) {
        ::SecureZeroMemory(secret.password.data(), secret.password.size() * sizeof(wchar_t));
    }

    const std::wstring pipe_copy(pipe_name);
    HANDLE h_pipe = ::CreateFileW(
        pipe_copy.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (h_pipe == INVALID_HANDLE_VALUE) {
        if (!payload.empty()) {
            ::SecureZeroMemory(payload.data(), payload.size());
        }
        return 1;
    }

    DWORD written = 0;
    const BOOL ok = ::WriteFile(
        h_pipe,
        payload.data(),
        static_cast<DWORD>(payload.size()),
        &written,
        nullptr);
    (void)::FlushFileBuffers(h_pipe);
    ::CloseHandle(h_pipe);
    if (!payload.empty()) {
        ::SecureZeroMemory(payload.data(), payload.size());
    }
    return (ok && written == payload.size() && secret.ok) ? 0 : 1;
}

[[nodiscard]] WifiProfileSecretResult RunElevatedQueryWifiProfileSecret(
    const std::wstring& profile_name) noexcept {
    WifiProfileSecretResult res{};
    res.profile_name = profile_name;
    if (!IsValidSafeProfileNameArg(profile_name)) {
        return res;
    }
    if (IsCurrentProcessElevated()) {
        return QueryWifiProfileSecretInternal(profile_name);
    }

    try {
        GUID rand_guid{};
        if (FAILED(::CoCreateGuid(&rand_guid))) {
            return res;
        }
        const std::wstring pipe_name = std::format(
            L"\\\\.\\pipe\\LiteShellWifiKey_{:08X}{:04X}{:04X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
            static_cast<uint32_t>(rand_guid.Data1),
            static_cast<uint16_t>(rand_guid.Data2),
            static_cast<uint16_t>(rand_guid.Data3),
            static_cast<uint8_t>(rand_guid.Data4[0]),
            static_cast<uint8_t>(rand_guid.Data4[1]),
            static_cast<uint8_t>(rand_guid.Data4[2]),
            static_cast<uint8_t>(rand_guid.Data4[3]),
            static_cast<uint8_t>(rand_guid.Data4[4]),
            static_cast<uint8_t>(rand_guid.Data4[5]),
            static_cast<uint8_t>(rand_guid.Data4[6]),
            static_cast<uint8_t>(rand_guid.Data4[7]));

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        PSECURITY_DESCRIPTOR sd = nullptr;
        // Grant access exclusively to Built-in Administrators and Creator/Owner
        if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;;GA;;;BA)(A;;GA;;;OW)",
                SDDL_REVISION_1,
                &sd,
                nullptr)) {
            sa.lpSecurityDescriptor = sd;
        }
        struct SdGuard {
            PSECURITY_DESCRIPTOR ptr = nullptr;
            ~SdGuard() noexcept {
                if (ptr != nullptr) {
                    ::LocalFree(ptr);
                }
            }
        } sd_guard{sd};

        HANDLE h_pipe = ::CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            0,
            8192,
            10000,
            sd ? &sa : nullptr);
        if (h_pipe == INVALID_HANDLE_VALUE) {
            return res;
        }
        struct HandleGuard {
            HANDLE h = nullptr;
            ~HandleGuard() noexcept {
                if (h != nullptr && h != INVALID_HANDLE_VALUE) {
                    ::CloseHandle(h);
                }
            }
        } pipe_guard{h_pipe};

        HANDLE h_evt = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (h_evt == nullptr) {
            return res;
        }
        HandleGuard evt_guard{h_evt};

        OVERLAPPED ov{};
        ov.hEvent = h_evt;
        bool connected = false;
        if (::ConnectNamedPipe(h_pipe, &ov)) {
            connected = true;
        } else {
            const DWORD conn_err = ::GetLastError();
            if (conn_err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (conn_err != ERROR_IO_PENDING) {
                return res;
            }
        }

        std::wstring exe_path(MAX_PATH, L'\0');
        DWORD len = 0;
        for (int attempt = 0; attempt < 4; ++attempt) {
            len = ::GetModuleFileNameW(nullptr, exe_path.data(), static_cast<DWORD>(exe_path.size()));
            if (len == 0) return res;
            if (len < exe_path.size()) {
                exe_path.resize(len);
                break;
            }
            exe_path.resize(exe_path.size() * 2u);
        }

        const std::wstring params = std::format(
            L"--net-apply wifi-key {} {}",
            QuoteWin32CmdArg(profile_name),
            QuoteWin32CmdArg(pipe_name));

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = exe_path.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;

        if (!::ShellExecuteExW(&sei)) {
            if (::GetLastError() == ERROR_CANCELLED) {
                res.uac_cancelled = true;
            }
            (void)::CancelIo(h_pipe);
            return res;
        }
        HandleGuard proc_guard{sei.hProcess};

        if (!connected && sei.hProcess != nullptr) {
            HANDLE waits[2] = {h_evt, sei.hProcess};
            const DWORD wr = ::WaitForMultipleObjects(2, waits, FALSE, 15000);
            if (wr == WAIT_OBJECT_0) {
                DWORD dummy = 0;
                connected = (::GetOverlappedResult(h_pipe, &ov, &dummy, FALSE) != FALSE);
            } else {
                (void)::CancelIo(h_pipe);
            }
        }

        if (connected) {
            std::vector<uint8_t> buf;
            uint8_t chunk[2048]{};
            for (int iter = 0; iter < 16 && buf.size() < 16384u; ++iter) {
                ::ResetEvent(h_evt);
                OVERLAPPED read_ov{};
                read_ov.hEvent = h_evt;
                DWORD bytes_read = 0;
                const BOOL r_ok = ::ReadFile(h_pipe, chunk, sizeof(chunk), &bytes_read, &read_ov);
                if (!r_ok) {
                    const DWORD err = ::GetLastError();
                    if (err == ERROR_IO_PENDING) {
                        if (::WaitForSingleObject(h_evt, 5000) != WAIT_OBJECT_0 ||
                            !::GetOverlappedResult(h_pipe, &read_ov, &bytes_read, FALSE)) {
                            (void)::CancelIo(h_pipe);
                            break;
                        }
                    } else {
                        break;
                    }
                }
                if (bytes_read == 0) {
                    break;
                }
                buf.insert(buf.end(), chunk, chunk + bytes_read);
            }
            ::SecureZeroMemory(chunk, sizeof(chunk));
            if (!buf.empty()) {
                (void)DeserializeWifiSecretPayload(buf.data(), buf.size(), res);
                ::SecureZeroMemory(buf.data(), buf.size());
            }
        }

        if (sei.hProcess != nullptr) {
            (void)::WaitForSingleObject(sei.hProcess, 5000);
        }
        return res;
    } catch (...) {
        return res;
    }
}

[[nodiscard]] bool PerformSetWifiNetworkCategory(
    const std::wstring& adapter_guid_str,
    WifiNetworkCategory target_category) noexcept {
    if (adapter_guid_str.empty() ||
        (target_category != WifiNetworkCategory::Public &&
         target_category != WifiNetworkCategory::Private)) {
        return false;
    }

    GUID adapter_guid{};
    if (FAILED(::CLSIDFromString(adapter_guid_str.c_str(), &adapter_guid)) ||
        IsZeroGuid(adapter_guid)) {
        return false;
    }

    if (IsCurrentProcessElevated()) {
        return ApplyNetworkCategoryInternal(adapter_guid, target_category) == 0;
    }

    try {
        const std::wstring canonical_guid = FormatGuidBracedUpperW(adapter_guid);
        const std::wstring params = std::format(
            L"--net-apply category \"{}\" {}",
            canonical_guid,
            (target_category == WifiNetworkCategory::Private) ? L"private" : L"public");
        return RunElevatedSelfNetApply(params);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool PerformSetWifiMetered(
    const std::wstring& profile_name,
    bool metered,
    const std::wstring& adapter_guid_str = {}) noexcept {
    if (!IsValidSafeProfileNameArg(profile_name)) {
        return false;
    }

    std::wstring canonical_guid;
    if (!adapter_guid_str.empty()) {
        GUID parsed_guid{};
        if (SUCCEEDED(::CLSIDFromString(adapter_guid_str.c_str(), &parsed_guid)) &&
            !IsZeroGuid(parsed_guid)) {
            canonical_guid = FormatGuidBracedUpperW(parsed_guid);
        }
    }

    if (IsCurrentProcessElevated()) {
        return ApplyWifiMeteredInternal(profile_name, metered, canonical_guid) == 0;
    }

    try {
        std::wstring params = std::format(
            L"--net-apply metered {} {}",
            QuoteWin32CmdArg(profile_name),
            metered ? L"fixed" : L"unrestricted");
        if (!canonical_guid.empty()) {
            params.append(L" \"");
            params.append(canonical_guid);
            params.push_back(L'"');
        }
        return RunElevatedSelfNetApply(params);
    } catch (...) {
        return false;
    }
}

// Zero-location-trigger WLAN status query: uses only WlanEnumInterfaces +
// wlan_intf_opcode_rssi (avoids wlan_intf_opcode_current_connection, which
// Win11 24H2+ attributes to the process's "location" capability).
void QueryConnectedWlanStatusNoLocation(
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
    if (!wlan.IsValid()) {
        return;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) == ERROR_SUCCESS && client_handle != nullptr) {
        PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
        if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS && if_list != nullptr) {
            if (out_api_enumerated) {
                *out_api_enumerated = true;
            }
            bool got_signal = false;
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
                if (out_signal_quality && !got_signal && wlan.QueryInterface != nullptr) {
                    DWORD data_size = 0;
                    PVOID data_ptr = nullptr;
                    WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                    if (wlan.QueryInterface(
                            client_handle,
                            &info.InterfaceGuid,
                            wlan_intf_opcode_rssi,
                            nullptr,
                            &data_size,
                            &data_ptr,
                            &opcode_type) == ERROR_SUCCESS &&
                        data_ptr != nullptr) {
                        if (data_size >= sizeof(LONG)) {
                            const LONG rssi = *static_cast<const LONG*>(data_ptr);
                            const int clamped = std::clamp<int>(static_cast<int>(rssi), -100, -50);
                            *out_signal_quality = static_cast<uint32_t>((clamped + 100) * 2);
                            got_signal = true;
                        }
                        wlan.FreeMemory(data_ptr);
                    }
                }
            }
            wlan.FreeMemory(if_list);
        }
        wlan.CloseHandle(client_handle, nullptr);
    }
}

// Zero-location-trigger connected WLAN SSID query via WinRT NetworkInformation.
// Empirically verified on Win11 24H2/26H2: WlanConnectionProfileDetails::GetConnectedSsid()
// returns the authoritative 802.11 SSID (unlike NLM INetwork::GetName() which appends " 2"
// deduplication suffixes) without triggering camsvc location capability attribution.
[[nodiscard]] std::wstring QueryConnectedWlanSsidViaWinRtNoLocation(
    const GUID& wlan_interface_guid) noexcept {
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
        if (!com_init.usable) {
            return {};
        }

        const bool has_target_guid = !IsZeroGuid(wlan_interface_guid);
        const winrt::guid target_guid(wlan_interface_guid);

        auto extract_ssid = [](const ConnectionProfile& profile, bool allow_profile_name_fallback) -> std::wstring {
            std::wstring ssid;
            if (auto wlan_details = profile.WlanConnectionProfileDetails()) {
                ssid = std::wstring(wlan_details.GetConnectedSsid());
            }
            if (ssid.empty() && allow_profile_name_fallback) {
                ssid = std::wstring(profile.ProfileName());
            }
            return ssid;
        };

        auto matches_guid = [&](const ConnectionProfile& profile) -> bool {
            if (!has_target_guid) {
                return true;
            }
            if (auto adapter = profile.NetworkAdapter()) {
                return adapter.NetworkAdapterId() == target_guid;
            }
            return false;
        };

        std::wstring guid_transient_ssid;
        std::wstring other_adapter_ssid;
        auto inspect = [&](const ConnectionProfile& profile) -> std::wstring {
            if (!profile || !profile.IsWlanConnectionProfile()) {
                return {};
            }
            const auto level = profile.GetNetworkConnectivityLevel();
            const bool guid_match = matches_guid(profile);
            if (level == NetworkConnectivityLevel::None) {
                if (has_target_guid && guid_match && guid_transient_ssid.empty()) {
                    std::wstring transient_ssid = extract_ssid(profile, false);
                    if (!transient_ssid.empty()) {
                        guid_transient_ssid = std::move(transient_ssid);
                    }
                }
                return {};
            }
            std::wstring ssid = extract_ssid(profile, true);
            if (ssid.empty()) {
                return {};
            }
            if (guid_match) {
                return ssid;
            }
            if (other_adapter_ssid.empty()) {
                other_adapter_ssid = std::move(ssid);
            }
            return {};
        };

        try {
            if (ConnectionProfile internet_profile = NetworkInformation::GetInternetConnectionProfile()) {
                std::wstring ssid = inspect(internet_profile);
                if (!ssid.empty()) {
                    return ssid;
                }
            }
        } catch (...) {
        }

        if (auto profiles = NetworkInformation::GetConnectionProfiles()) {
            for (const auto& profile : profiles) {
                try {
                    std::wstring ssid = inspect(profile);
                    if (!ssid.empty()) {
                        return ssid;
                    }
                } catch (...) {
                }
            }
        }

        return !guid_transient_ssid.empty() ? guid_transient_ssid : other_adapter_ssid;
    } catch (...) {
        return {};
    }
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
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                DWORD data_size = 0;
                PVOID data_ptr = nullptr;
                WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                const DWORD query_rc = wlan.QueryInterface(
                        client_handle,
                        &info.InterfaceGuid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &data_size,
                        &data_ptr,
                        &opcode_type);
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                if (query_rc == ERROR_SUCCESS &&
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

[[nodiscard]] bool IsPhysicalEthernetInterface(const MIB_IF_ROW2& row) noexcept {
    if (row.InterfaceAndOperStatusFlags.FilterInterface) {
        return false;
    }
    if (row.Type != IF_TYPE_ETHERNET_CSMACD || row.OperStatus != IfOperStatusUp) {
        return false;
    }
    if (!row.InterfaceAndOperStatusFlags.HardwareInterface ||
        !row.InterfaceAndOperStatusFlags.ConnectorPresent) {
        return false;
    }
    if (row.PhysicalMediumType == NdisPhysicalMediumBluetooth ||
        row.PhysicalMediumType == NdisPhysicalMediumNative802_11 ||
        row.PhysicalMediumType == NdisPhysicalMediumWirelessLan) {
        return false;
    }
    return true;
}

void QueryPhysicalEthernetInterfaces(std::vector<GUID>& out_guids) noexcept {
    out_guids.clear();
    MIB_IF_TABLE2* table = nullptr;
    if (::GetIfTable2(&table) != NO_ERROR || table == nullptr) {
        return;
    }
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        if (IsPhysicalEthernetInterface(row) && !IsZeroGuid(row.InterfaceGuid)) {
            out_guids.push_back(row.InterfaceGuid);
        }
    }
    ::FreeMibTable(table);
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
    std::vector<ActiveNetworkConnectionEntry>& out_active_connections,
    const std::vector<GUID>* ethernet_interface_guids = nullptr,
    bool* out_ethernet_has_internet = nullptr,
    std::wstring* out_wlan_nlm_name = nullptr) noexcept {
    out_wlan_has_internet = false;
    out_active_connections.clear();
    if (out_ethernet_has_internet != nullptr) {
        *out_ethernet_has_internet = false;
    }
    if (out_wlan_nlm_name != nullptr) {
        out_wlan_nlm_name->clear();
    }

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
        bool ethernet_found_in_nlm = false;
        bool any_nlm_internet = false;
        std::wstring wlan_entry_name;
        std::wstring ethernet_entry_name;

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

                    if (has_inet) {
                        any_nlm_internet = true;
                    }

                    bool is_wlan_adapter =
                        wlan_connected && !IsZeroGuid(wlan_interface_guid) &&
                        has_adapter_id && IsSameGuid(adapter_id, wlan_interface_guid);

                    bool is_ethernet_adapter = false;
                    if (ethernet_connected && has_adapter_id && ethernet_interface_guids != nullptr) {
                        for (const GUID& eth_guid : *ethernet_interface_guids) {
                            if (IsSameGuid(adapter_id, eth_guid)) {
                                is_ethernet_adapter = true;
                                break;
                            }
                        }
                    }

                    std::wstring conn_name;
                    std::wstring conn_desc;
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
                        if (is_wlan_adapter ||
                            (wlan_connected && IsZeroGuid(wlan_interface_guid) && !trimmed_wlan_ssid.empty())) {
                            BSTR bstr_desc = nullptr;
                            if (SUCCEEDED(net->GetDescription(&bstr_desc)) && bstr_desc != nullptr) {
                                struct BstrGuard {
                                    BSTR ptr;
                                    ~BstrGuard() noexcept { ::SysFreeString(ptr); }
                                } bstr_guard{bstr_desc};
                                conn_desc = TrimWhitespace(
                                    std::wstring_view(bstr_desc, ::SysStringLen(bstr_desc)));
                            }
                        }
                    }

                    if (!is_wlan_adapter && wlan_connected && IsZeroGuid(wlan_interface_guid) &&
                        !trimmed_wlan_ssid.empty() &&
                        (conn_name == trimmed_wlan_ssid || conn_desc == trimmed_wlan_ssid)) {
                        is_wlan_adapter = true;
                    }

                    if (is_wlan_adapter) {
                        wlan_found_in_nlm = true;
                        if (has_inet) {
                            out_wlan_has_internet = true;
                        }
                        // NLM GetName() appends deduplication suffixes like "<SSID> 2" when multiple
                        // network profiles exist for the same SSID; GetDescription() preserves the
                        // original SSID. Prefer GetDescription() as the NLM fallback name.
                        const std::wstring& nlm_wlan_display =
                            !conn_desc.empty() ? conn_desc : conn_name;
                        if (out_wlan_nlm_name != nullptr &&
                            out_wlan_nlm_name->empty() &&
                            !nlm_wlan_display.empty()) {
                            *out_wlan_nlm_name = nlm_wlan_display;
                        }
                        if (!trimmed_wlan_ssid.empty()) {
                            conn_name = trimmed_wlan_ssid;
                        } else if (!conn_desc.empty()) {
                            conn_name = conn_desc;
                        }
                    } else if (is_ethernet_adapter) {
                        ethernet_found_in_nlm = true;
                        if (has_inet && out_ethernet_has_internet != nullptr) {
                            *out_ethernet_has_internet = true;
                        }
                    } else {
                        // Virtual / TUN / VPN adapters (e.g. tun0, sing-tun, WireGuard):
                        // Do NOT mark as physical Ethernet (keeps taskbar icon physical-only),
                        // but preserve active non-vEthernet connections in active_connections
                        // so taskbar hover tooltips and Settings reflect active VPN/TUN links.
                        std::wstring alias_check;
                        if (has_adapter_id) {
                            alias_check = ResolveInterfaceAliasFromGuid(adapter_id);
                        }
                        auto starts_with_ci = [](std::wstring_view s, std::wstring_view prefix) noexcept {
                            if (s.size() < prefix.size()) return false;
                            return ::_wcsnicmp(s.data(), prefix.data(), prefix.size()) == 0;
                        };
                        const bool is_vethernet =
                            starts_with_ci(alias_check, L"vEthernet") ||
                            starts_with_ci(conn_name, L"vEthernet");
                        if (is_vethernet && !has_inet) {
                            continue;
                        }
                        if (conn_name.empty() && !alias_check.empty()) {
                            conn_name = std::move(alias_check);
                        }
                    }

                    if (conn_name.empty()) {
                        if (is_wlan_adapter) {
                            conn_name = L"WLAN";
                        } else if (is_ethernet_adapter) {
                            conn_name = TrZhEnC(L"以太网", L"Ethernet");
                        } else {
                            conn_name = TrZhEnC(L"网络", L"Network");
                        }
                    }

                    if (is_wlan_adapter && wlan_entry_name.empty()) {
                        wlan_entry_name = conn_name;
                    } else if (is_ethernet_adapter && ethernet_entry_name.empty()) {
                        ethernet_entry_name = conn_name;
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

                // If a TUN/VPN adapter hijacked the default route and carries NCSI Internet status
                // while a single physical link is active, propagate Internet status to that physical link.
                if (any_nlm_internet) {
                    if (wlan_connected && !ethernet_connected && !out_wlan_has_internet) {
                        out_wlan_has_internet = true;
                        for (auto& e : out_active_connections) {
                            if (e.name == wlan_entry_name) {
                                e.has_internet = true;
                            }
                        }
                    } else if (ethernet_connected && !wlan_connected &&
                               out_ethernet_has_internet != nullptr && !*out_ethernet_has_internet) {
                        *out_ethernet_has_internet = true;
                        for (auto& e : out_active_connections) {
                            if (e.name == ethernet_entry_name) {
                                e.has_internet = true;
                            }
                        }
                    }
                }

                if (wlan_connected && !wlan_found_in_nlm) {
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
                            ActiveNetworkConnectionEntry{std::move(fallback_wlan_name), out_wlan_has_internet});
                    }
                }
                if (ethernet_connected && !ethernet_found_in_nlm) {
                    const bool eth_inet =
                        (out_ethernet_has_internet != nullptr) ? *out_ethernet_has_internet : false;
                    std::wstring fallback_eth_name = TrZhEnC(L"以太网", L"Ethernet");
                    auto dup_it = std::find_if(
                        out_active_connections.begin(),
                        out_active_connections.end(),
                        [&](const ActiveNetworkConnectionEntry& e) {
                            return e.name == fallback_eth_name;
                        });
                    if (dup_it == out_active_connections.end()) {
                        out_active_connections.insert(
                            out_active_connections.begin(),
                            ActiveNetworkConnectionEntry{std::move(fallback_eth_name), eth_inet});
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
                if (out_ethernet_has_internet != nullptr) {
                    *out_ethernet_has_internet = fallback_eth_internet;
                }
                out_active_connections.push_back(ActiveNetworkConnectionEntry{
                    TrZhEnC(L"以太网", L"Ethernet"),
                    fallback_eth_internet});
            }
        }
    } catch (...) {
    }
}

[[nodiscard]] bool ContainsAsciiIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (::_wcsnicmp(haystack.data() + i, needle.data(), needle.size()) == 0) {
            return true;
        }
    }
    return false;
}

// Enumerates currently present (non-phantom), non-hidden GUID_DEVCLASS_NET PnP devices.
// - User-disabled present adapters (CM_PROB_DISABLED) remain DIGCF_PRESENT, so disabled
//   WLAN/Ethernet still appears in Network Status with an Enable button.
// - Unplugged USB NICs and destroyed Wintun tunnels (CM_PROB_PHANTOM) are excluded by DIGCF_PRESENT.
// - Secondary WDI/Wi-Fi 7 sub-ports (e.g. Qualcomm FastConnect 7800 WLAN 2..5) share one parent
//   PnP devnode and have no own NetCfgInstanceId, so they are excluded.
// - Hidden system pseudo-adapters (Kernel Debug, WAN Miniport, Hyper-V vSwitch) carry NCF_HIDDEN (0x8)
//   and are collected in out_hidden_guids so they are excluded even when OperStatus == IfOperStatusUp.
[[nodiscard]] bool QueryPresentNetAdapterGuids(
    std::vector<GUID>& out_visible_guids,
    std::vector<GUID>& out_hidden_guids) noexcept {
    out_visible_guids.clear();
    out_hidden_guids.clear();
    static constexpr GUID kDevClassNetGuid = {
        0x4d36e972u, 0xe325u, 0x11ceu, {0xbfu, 0xc1u, 0x08u, 0x00u, 0x2bu, 0xe1u, 0x03u, 0x18u}
    };
    static constexpr DWORD kNcfHidden = 0x00000008u;

    HDEVINFO hdev = ::SetupDiGetClassDevsW(&kDevClassNetGuid, nullptr, nullptr, DIGCF_PRESENT);
    if (hdev == INVALID_HANDLE_VALUE) {
        return false;
    }
    struct DevInfoGuard {
        HDEVINFO h = INVALID_HANDLE_VALUE;
        ~DevInfoGuard() noexcept {
            if (h != INVALID_HANDLE_VALUE) {
                ::SetupDiDestroyDeviceInfoList(h);
            }
        }
    } guard{hdev};

    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    for (DWORD idx = 0; ::SetupDiEnumDeviceInfo(hdev, idx, &dev_data) != FALSE; ++idx) {
        HKEY hkey = ::SetupDiOpenDevRegKey(
            hdev, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
        if (hkey == INVALID_HANDLE_VALUE || hkey == nullptr) {
            continue;
        }
        struct RegKeyGuard {
            HKEY k = nullptr;
            ~RegKeyGuard() noexcept {
                if (k != nullptr && k != INVALID_HANDLE_VALUE) {
                    ::RegCloseKey(k);
                }
            }
        } key_guard{hkey};

        wchar_t guid_buf[64]{};
        DWORD guid_cb = sizeof(guid_buf) - sizeof(wchar_t);
        DWORD guid_type = 0;
        if (::RegQueryValueExW(
                hkey, L"NetCfgInstanceId", nullptr, &guid_type,
                reinterpret_cast<BYTE*>(guid_buf), &guid_cb) != ERROR_SUCCESS ||
            guid_type != REG_SZ) {
            continue;
        }
        guid_buf[63] = L'\0';
        GUID aid{};
        if (FAILED(::CLSIDFromString(guid_buf, &aid)) || IsZeroGuid(aid)) {
            continue;
        }

        DWORD chars = 0;
        DWORD chars_cb = sizeof(chars);
        DWORD chars_type = 0;
        const bool is_hidden =
            (::RegQueryValueExW(
                 hkey, L"Characteristics", nullptr, &chars_type,
                 reinterpret_cast<BYTE*>(&chars), &chars_cb) == ERROR_SUCCESS &&
             chars_type == REG_DWORD &&
             (chars & kNcfHidden) != 0);
        if (is_hidden) {
            out_hidden_guids.push_back(aid);
        } else {
            out_visible_guids.push_back(aid);
        }
    }
    return true;
}

[[nodiscard]] std::vector<NetworkAdapterEntry> QueryNetworkAdaptersSnapshot(
    bool wlan_connected,
    const std::wstring& wlan_ssid,
    bool wlan_has_internet,
    bool ethernet_has_internet) noexcept {
    std::vector<NetworkAdapterEntry> adapters;
    try {
        // 1. Collect per-adapter NLM Internet connectivity map
        std::vector<std::pair<GUID, bool>> nlm_internet_map;
        {
            const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool should_uninit = (com_hr == S_OK || com_hr == S_FALSE);
            if (SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE) {
                Microsoft::WRL::ComPtr<INetworkListManager> nlm;
                Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
                if (SUCCEEDED(::CoCreateInstance(
                        CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm))) &&
                    nlm && SUCCEEDED(nlm->GetNetworkConnections(&enum_conn)) && enum_conn) {
                    for (int guard_idx = 0; guard_idx < 64; ++guard_idx) {
                        Microsoft::WRL::ComPtr<INetworkConnection> conn;
                        ULONG fetched = 0;
                        if (enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched) != S_OK ||
                            fetched == 0 || !conn) {
                            break;
                        }
                        VARIANT_BOOL is_conn = VARIANT_FALSE;
                        if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
                            continue;
                        }
                        GUID aid{};
                        if (FAILED(conn->GetAdapterId(&aid)) || IsZeroGuid(aid)) {
                            continue;
                        }
                        NLM_CONNECTIVITY flags = NLM_CONNECTIVITY_DISCONNECTED;
                        bool inet = false;
                        if (SUCCEEDED(conn->GetConnectivity(&flags))) {
                            inet = (flags & (NLM_CONNECTIVITY_IPV4_INTERNET |
                                             NLM_CONNECTIVITY_IPV6_INTERNET)) != 0;
                        }
                        if (!inet) {
                            VARIANT_BOOL vb = VARIANT_FALSE;
                            if (SUCCEEDED(conn->get_IsConnectedToInternet(&vb)) && vb != VARIANT_FALSE) {
                                inet = true;
                            }
                        }
                        nlm_internet_map.emplace_back(aid, inet);
                    }
                }
                if (should_uninit) {
                    ::CoUninitialize();
                }
            }
        }

        // 2. Collect IPv4 addresses by InterfaceGuid
        std::vector<std::pair<GUID, std::wstring>> ipv4_map;
        {
            ULONG buf_len = 16384u;
            std::vector<uint8_t> buf;
            DWORD ga_err = ERROR_BUFFER_OVERFLOW;
            for (int attempt = 0; attempt < 3 && ga_err == ERROR_BUFFER_OVERFLOW; ++attempt) {
                if (buf_len > 2u * 1024u * 1024u) break;
                buf.resize(buf_len);
                ga_err = ::GetAdaptersAddresses(
                    AF_INET,
                    GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                    nullptr,
                    reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
                    &buf_len);
            }
            if (ga_err == ERROR_SUCCESS && !buf.empty()) {
                for (PIP_ADAPTER_ADDRESSES aa = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
                     aa != nullptr;
                     aa = aa->Next) {
                    if (aa->AdapterName == nullptr) continue;
                    std::wstring guid_w;
                    const int wlen = ::MultiByteToWideChar(CP_UTF8, 0, aa->AdapterName, -1, nullptr, 0);
                    if (wlen > 1) {
                        guid_w.resize(static_cast<size_t>(wlen - 1));
                        ::MultiByteToWideChar(CP_UTF8, 0, aa->AdapterName, -1, guid_w.data(), wlen);
                    }
                    GUID aid{};
                    if (guid_w.empty() || FAILED(::CLSIDFromString(guid_w.c_str(), &aid)) || IsZeroGuid(aid)) {
                        continue;
                    }
                    for (PIP_ADAPTER_UNICAST_ADDRESS ua = aa->FirstUnicastAddress;
                         ua != nullptr;
                         ua = ua->Next) {
                        if (ua->Address.lpSockaddr && ua->Address.lpSockaddr->sa_family == AF_INET) {
                            std::wstring ip = FormatIpv4Address(
                                reinterpret_cast<const SOCKADDR_IN*>(ua->Address.lpSockaddr));
                            if (!ip.empty() && !ip.starts_with(L"169.254.")) {
                                ipv4_map.emplace_back(aid, std::move(ip));
                                break;
                            }
                        }
                    }
                }
            }
        }

        // 3. Enumerate currently present PnP Net adapters (visible vs NCF_HIDDEN) to distinguish
        //    real user-disabled adapters from phantom/unplugged devices, WDI sub-ports, and
        //    NCF_HIDDEN system pseudo-adapters (e.g. Hyper-V Virtual Switch Extension Adapter).
        std::vector<GUID> present_visible_guids;
        std::vector<GUID> present_hidden_guids;
        const bool has_pnp_net_set = QueryPresentNetAdapterGuids(present_visible_guids, present_hidden_guids);
        auto is_present_visible_pnp = [&](const GUID& gid) noexcept {
            for (const GUID& pg : present_visible_guids) {
                if (IsSameGuid(pg, gid)) {
                    return true;
                }
            }
            return false;
        };
        auto is_present_hidden_pnp = [&](const GUID& gid) noexcept {
            for (const GUID& hg : present_hidden_guids) {
                if (IsSameGuid(hg, gid)) {
                    return true;
                }
            }
            return false;
        };

        // 4. Enumerate interfaces via GetIfTable2: include connected interfaces + present physical/disabled ones
        MIB_IF_TABLE2* table = nullptr;
        if (::GetIfTable2(&table) != NO_ERROR || table == nullptr) {
            return adapters;
        }
        struct TableGuard {
            MIB_IF_TABLE2* t = nullptr;
            ~TableGuard() noexcept {
                if (t != nullptr) {
                    ::FreeMibTable(t);
                }
            }
        } tbl_guard{table};

        auto is_noisy_system_pseudo_adapter = [](std::wstring_view alias, std::wstring_view desc) noexcept {
            if (ContainsAsciiIgnoreCase(desc, L"WAN Miniport") ||
                ContainsAsciiIgnoreCase(desc, L"Kernel Debug") ||
                ContainsAsciiIgnoreCase(desc, L"Teredo") ||
                ContainsAsciiIgnoreCase(desc, L"ISATAP") ||
                ContainsAsciiIgnoreCase(desc, L"6TO4") ||
                ContainsAsciiIgnoreCase(desc, L"IP-HTTPS") ||
                ContainsAsciiIgnoreCase(desc, L"Wi-Fi Direct Virtual") ||
                ContainsAsciiIgnoreCase(desc, L"Bluetooth Device (Personal Area") ||
                ContainsAsciiIgnoreCase(desc, L"Hyper-V Virtual Ethernet") ||
                ContainsAsciiIgnoreCase(desc, L"Hyper-V Virtual Switch") ||
                ContainsAsciiIgnoreCase(desc, L"Npcap Loopback") ||
                ContainsAsciiIgnoreCase(desc, L"Loopback")) {
                return true;
            }
            if (alias.starts_with(L"Local Area Connection*") ||
                alias.starts_with(L"本地连接*") ||
                alias.starts_with(L"vEthernet") ||
                alias.starts_with(L"vSwitch")) {
                return true;
            }
            return false;
        };

        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const MIB_IF_ROW2& row = table->Table[i];
            if (row.InterfaceAndOperStatusFlags.FilterInterface) {
                continue;
            }
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) {
                continue;
            }
            if (IsZeroGuid(row.InterfaceGuid)) {
                continue;
            }

            const std::wstring alias = TrimWhitespace(row.Alias);
            const std::wstring desc = TrimWhitespace(row.Description);
            if (alias.empty()) {
                continue;
            }
            if (is_noisy_system_pseudo_adapter(alias, desc)) {
                continue;
            }
            if (has_pnp_net_set && is_present_hidden_pnp(row.InterfaceGuid)) {
                continue;
            }

            const bool is_admin_down = (row.AdminStatus == NET_IF_ADMIN_STATUS_DOWN);
            const bool is_up = (row.OperStatus == IfOperStatusUp);
            const bool is_wifi_row =
                row.Type == IF_TYPE_IEEE80211 ||
                row.PhysicalMediumType == NdisPhysicalMediumNative802_11 ||
                row.PhysicalMediumType == NdisPhysicalMediumWirelessLan;
            const bool is_physical_eth_row =
                row.Type == IF_TYPE_ETHERNET_CSMACD &&
                row.InterfaceAndOperStatusFlags.HardwareInterface;
            const bool in_present_pnp =
                has_pnp_net_set && is_present_visible_pnp(row.InterfaceGuid);

            if (has_pnp_net_set && is_wifi_row && !in_present_pnp) {
                continue;
            }
            if (is_admin_down) {
                if (has_pnp_net_set) {
                    if (!in_present_pnp) {
                        continue;
                    }
                } else if (row.Type == IF_TYPE_TUNNEL &&
                           !row.InterfaceAndOperStatusFlags.HardwareInterface) {
                    continue;
                }
            }

            const bool is_present_visible_disconnected =
                row.OperStatus != IfOperStatusNotPresent &&
                (has_pnp_net_set
                     ? in_present_pnp
                     : (row.InterfaceAndOperStatusFlags.HardwareInterface &&
                        (is_wifi_row || is_physical_eth_row)));
            if (!is_up && !is_admin_down && !is_present_visible_disconnected) {
                continue;
            }

            NetworkAdapterEntry entry{};
            entry.alias = alias;
            entry.description = desc;
            entry.adapter_guid = FormatGuidBracedUpperW(row.InterfaceGuid);
            entry.admin_enabled = !is_admin_down;
            entry.is_connected = is_up && !is_admin_down;

            if (is_wifi_row) {
                entry.kind = NetworkAdapterKind::Wifi;
                if (entry.is_connected && wlan_connected && !wlan_ssid.empty()) {
                    entry.description = wlan_ssid;
                }
            } else if (is_physical_eth_row) {
                entry.kind = NetworkAdapterKind::Ethernet;
            } else if (row.Type == IF_TYPE_PROP_VIRTUAL ||
                       row.Type == IF_TYPE_TUNNEL ||
                       row.Type == IF_TYPE_PPP ||
                       ContainsAsciiIgnoreCase(alias, L"tun") ||
                       ContainsAsciiIgnoreCase(desc, L"Wintun") ||
                       ContainsAsciiIgnoreCase(desc, L"WireGuard") ||
                       ContainsAsciiIgnoreCase(desc, L"Tailscale") ||
                       ContainsAsciiIgnoreCase(desc, L"TAP-") ||
                       ContainsAsciiIgnoreCase(desc, L"VPN")) {
                entry.kind = NetworkAdapterKind::VirtualTun;
            } else {
                entry.kind = NetworkAdapterKind::Other;
            }

            if (entry.is_connected) {
                const uint64_t rx_bps = (row.ReceiveLinkSpeed < (1ULL << 60)) ? row.ReceiveLinkSpeed : 0ULL;
                const uint64_t tx_bps = (row.TransmitLinkSpeed < (1ULL << 60)) ? row.TransmitLinkSpeed : 0ULL;
                const uint64_t speed_bps = (std::max)(rx_bps, tx_bps);
                if (speed_bps > 0) {
                    entry.link_speed_mbps = speed_bps / 1'000'000ULL;
                }
                for (const auto& [gid, ip] : ipv4_map) {
                    if (IsSameGuid(gid, row.InterfaceGuid)) {
                        entry.ipv4_address = ip;
                        break;
                    }
                }
                bool found_nlm = false;
                for (const auto& [gid, inet] : nlm_internet_map) {
                    if (IsSameGuid(gid, row.InterfaceGuid)) {
                        found_nlm = true;
                        entry.has_internet = entry.has_internet || inet;
                    }
                }
                if (!found_nlm && !entry.has_internet) {
                    if (entry.kind == NetworkAdapterKind::Wifi && wlan_has_internet) {
                        entry.has_internet = true;
                    } else if (entry.kind == NetworkAdapterKind::Ethernet && ethernet_has_internet) {
                        entry.has_internet = true;
                    }
                }
            }

            adapters.push_back(std::move(entry));
        }

        auto kind_rank = [](NetworkAdapterKind k) noexcept -> int {
            switch (k) {
                case NetworkAdapterKind::Ethernet:   return 0;
                case NetworkAdapterKind::Wifi:       return 1;
                case NetworkAdapterKind::VirtualTun: return 2;
                case NetworkAdapterKind::Other:
                default:                             return 3;
            }
        };
        std::stable_sort(
            adapters.begin(),
            adapters.end(),
            [&](const NetworkAdapterEntry& a, const NetworkAdapterEntry& b) {
                if (a.is_connected != b.is_connected) {
                    return a.is_connected && !b.is_connected;
                }
                if (a.admin_enabled != b.admin_enabled) {
                    return a.admin_enabled && !b.admin_enabled;
                }
                const int ra = kind_rank(a.kind);
                const int rb = kind_rank(b.kind);
                if (ra != rb) {
                    return ra < rb;
                }
                return a.alias < b.alias;
            });
    } catch (...) {
    }
    return adapters;
}

[[nodiscard]] std::vector<WifiNetworkEntry> EnumerateAvailableWifiNetworks(
    bool trigger_scan,
    const std::wstring& connected_ssid_hint,
    bool connected_has_internet,
    const std::atomic<bool>& stop_flag,
    bool* out_access_denied = nullptr) noexcept {
    if (out_access_denied != nullptr) {
        *out_access_denied = false;
    }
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

    bool any_list_succeeded = false;
    bool any_access_denied = false;

    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS && if_list != nullptr) {
        if (trigger_scan && wlan.Scan != nullptr) {
            bool any_scanned = false;
            for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
                const DWORD scan_rc = wlan.Scan(
                    client_handle, &if_list->InterfaceInfo[i].InterfaceGuid, nullptr, nullptr, nullptr);
                if (scan_rc == ERROR_SUCCESS) {
                    any_scanned = true;
                } else if (scan_rc == ERROR_ACCESS_DENIED) {
                    any_access_denied = true;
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

            PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
            const DWORD list_rc =
                wlan.GetAvailableNetworkList(client_handle, &if_guid, 0, nullptr, &avail_list);
            PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            if (list_rc == ERROR_ACCESS_DENIED) {
                any_access_denied = true;
            }
            if (list_rc == ERROR_SUCCESS && avail_list != nullptr) {
                any_list_succeeded = true;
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
                    const bool is_enterprise = IsEnterpriseAuthAlgo(net_auth);
                    const bool secured = is_enterprise ||
                                         ((net.bSecurityEnabled != FALSE) &&
                                          (net_auth != static_cast<uint32_t>(DOT11_AUTH_ALGO_OWE)));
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
                        existing_it->is_enterprise = existing_it->is_enterprise || is_enterprise;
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
                        entry.is_enterprise = is_enterprise;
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

    if (out_access_denied != nullptr) {
        *out_access_denied = (!any_list_succeeded && any_access_denied);
    }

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
    bool include_v4_transition_mode,
    bool is_hidden = false) {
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
    xml.reserve(680);
    xml.append(L"<?xml version=\"1.0\"?>\n");
    xml.append(L"<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\n");
    xml.append(L"  <name>").append(escaped_ssid).append(L"</name>\n");
    xml.append(L"  <SSIDConfig>\n    <SSID>\n");
    if (!ssid_hex.empty()) {
        xml.append(L"      <hex>").append(ssid_hex).append(L"</hex>\n");
    }
    xml.append(L"      <name>").append(escaped_ssid).append(L"</name>\n");
    xml.append(L"    </SSID>\n");
    if (is_hidden) {
        xml.append(L"    <nonBroadcast>true</nonBroadcast>\n");
    }
    xml.append(L"  </SSIDConfig>\n");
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

[[nodiscard]] std::wstring BuildEnterprisePeapProfileXml(
    std::wstring_view ssid,
    uint32_t auth_algo,
    uint32_t cipher_algo,
    bool auto_connect) {
    const std::wstring escaped_ssid = RadioNetworkService::EscapeXmlText(ssid);
    const std::wstring ssid_hex = EncodeUtf8HexUpper(ssid);

    std::wstring_view auth_str = L"WPA2";
    if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT_192)) {
        auth_str = L"WPA3ENT192";
    } else if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT)) {
        auth_str = L"WPA3ENT";
    } else if (auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA)) {
        auth_str = L"WPA";
    }

    std::wstring_view enc_str = L"AES";
    if (cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_GCMP_256)) {
        enc_str = L"GCMP256";
    } else if (cipher_algo == static_cast<uint32_t>(DOT11_CIPHER_ALGO_TKIP)) {
        enc_str = L"TKIP";
    }

    std::wstring xml;
    xml.reserve(2048);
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
    xml.append(L"        <useOneX>true</useOneX>\n");
    xml.append(L"      </authEncryption>\n");
    xml.append(L"      <OneX xmlns=\"http://www.microsoft.com/networking/OneX/v1\">\n");
    xml.append(L"        <authMode>user</authMode>\n");
    xml.append(L"        <EAPConfig>\n");
    xml.append(L"          <EapHostConfig xmlns=\"http://www.microsoft.com/provisioning/EapHostConfig\">\n");
    xml.append(L"            <EapMethod>\n");
    xml.append(L"              <Type xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">25</Type>\n");
    xml.append(L"              <VendorId xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">0</VendorId>\n");
    xml.append(L"              <VendorType xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">0</VendorType>\n");
    xml.append(L"              <AuthorId xmlns=\"http://www.microsoft.com/provisioning/EapCommon\">0</AuthorId>\n");
    xml.append(L"            </EapMethod>\n");
    xml.append(L"            <Config xmlns=\"http://www.microsoft.com/provisioning/EapHostConfig\">\n");
    xml.append(L"              <Eap xmlns=\"http://www.microsoft.com/provisioning/BaseEapConnectionPropertiesV1\">\n");
    xml.append(L"                <Type>25</Type>\n");
    xml.append(L"                <EapType xmlns=\"http://www.microsoft.com/provisioning/MsPeapConnectionPropertiesV1\">\n");
    xml.append(L"                  <ServerValidation>\n");
    xml.append(L"                    <DisableUserPromptForServerValidation>false</DisableUserPromptForServerValidation>\n");
    xml.append(L"                  </ServerValidation>\n");
    xml.append(L"                  <FastReconnect>true</FastReconnect>\n");
    xml.append(L"                  <InnerEapOptional>false</InnerEapOptional>\n");
    xml.append(L"                  <Eap xmlns=\"http://www.microsoft.com/provisioning/BaseEapConnectionPropertiesV1\">\n");
    xml.append(L"                    <Type>26</Type>\n");
    xml.append(L"                    <EapType xmlns=\"http://www.microsoft.com/provisioning/MsChapV2ConnectionPropertiesV1\">\n");
    xml.append(L"                      <UseWinLogonCredentials>false</UseWinLogonCredentials>\n");
    xml.append(L"                    </EapType>\n");
    xml.append(L"                  </Eap>\n");
    xml.append(L"                  <EnableQuarantineChecks>false</EnableQuarantineChecks>\n");
    xml.append(L"                  <RequireCryptoBinding>false</RequireCryptoBinding>\n");
    xml.append(L"                </EapType>\n");
    xml.append(L"              </Eap>\n");
    xml.append(L"            </Config>\n");
    xml.append(L"          </EapHostConfig>\n");
    xml.append(L"        </EAPConfig>\n");
    xml.append(L"      </OneX>\n");
    xml.append(L"    </security>\n  </MSM>\n");
    xml.append(L"</WLANProfile>");
    return xml;
}

[[nodiscard]] std::wstring BuildPeapMschapv2UserDataXml(
    std::wstring_view username,
    std::wstring_view password) {
    std::wstring_view domain;
    std::wstring_view user_only = username;
    const size_t slash_pos = username.find(L'\\');
    if (slash_pos != std::wstring_view::npos) {
        domain = username.substr(0, slash_pos);
        user_only = username.substr(slash_pos + 1);
    }

    const std::wstring escaped_routing = RadioNetworkService::EscapeXmlText(username);
    const std::wstring escaped_user = RadioNetworkService::EscapeXmlText(user_only);
    const std::wstring escaped_pass = RadioNetworkService::EscapeXmlText(password);
    const std::wstring escaped_domain = RadioNetworkService::EscapeXmlText(domain);

    std::wstring xml;
    xml.reserve(1024);
    xml.append(L"<?xml version=\"1.0\"?>\n");
    xml.append(
        L"<EapHostUserCredentials xmlns=\"http://www.microsoft.com/provisioning/EapHostUserCredentials\" "
        L"xmlns:eapCommon=\"http://www.microsoft.com/provisioning/EapCommon\" "
        L"xmlns:baseEap=\"http://www.microsoft.com/provisioning/BaseEapMethodUserCredentials\">\n");
    xml.append(L"  <EapMethod>\n");
    xml.append(L"    <eapCommon:Type>25</eapCommon:Type>\n");
    xml.append(L"    <eapCommon:AuthorId>0</eapCommon:AuthorId>\n");
    xml.append(L"  </EapMethod>\n");
    xml.append(
        L"  <Credentials xmlns:eapUser=\"http://www.microsoft.com/provisioning/EapUserPropertiesV1\" "
        L"xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" "
        L"xmlns:baseEap=\"http://www.microsoft.com/provisioning/BaseEapUserPropertiesV1\" "
        L"xmlns:MsPeap=\"http://www.microsoft.com/provisioning/MsPeapUserPropertiesV1\" "
        L"xmlns:MsChapV2=\"http://www.microsoft.com/provisioning/MsChapV2UserPropertiesV1\">\n");
    xml.append(L"    <baseEap:Eap>\n");
    xml.append(L"      <baseEap:Type>25</baseEap:Type>\n");
    xml.append(L"      <MsPeap:EapType>\n");
    xml.append(L"        <MsPeap:RoutingIdentity>").append(escaped_routing).append(L"</MsPeap:RoutingIdentity>\n");
    xml.append(L"        <baseEap:Eap>\n");
    xml.append(L"          <baseEap:Type>26</baseEap:Type>\n");
    xml.append(L"          <MsChapV2:EapType>\n");
    xml.append(L"            <MsChapV2:Username>").append(escaped_user).append(L"</MsChapV2:Username>\n");
    xml.append(L"            <MsChapV2:Password>").append(escaped_pass).append(L"</MsChapV2:Password>\n");
    xml.append(L"            <MsChapV2:LogonDomain>").append(escaped_domain).append(L"</MsChapV2:LogonDomain>\n");
    xml.append(L"          </MsChapV2:EapType>\n");
    xml.append(L"        </baseEap:Eap>\n");
    xml.append(L"      </MsPeap:EapType>\n");
    xml.append(L"    </baseEap:Eap>\n");
    xml.append(L"  </Credentials>\n");
    xml.append(L"</EapHostUserCredentials>");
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

void PerformSetWifiProfileAutoConnect(
    const std::wstring& profile_name,
    bool auto_connect) noexcept {
    if (profile_name.empty()) {
        return;
    }
    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.GetProfile || !wlan.SetProfile) {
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
            LPWSTR raw_xml = nullptr;
            DWORD profile_flags = 0;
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
                continue;
            }

            std::wstring updated_xml(raw_xml);
            wlan.FreeMemory(raw_xml);
            raw_xml = nullptr;

            if ((profile_flags & WLAN_PROFILE_GROUP_POLICY) != 0) {
                continue;
            }

            if (PatchProfileConnectionModeXml(updated_xml, auto_connect)) {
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
        wlan.FreeMemory(if_list);
    }

    wlan.CloseHandle(client_handle, nullptr);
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
        PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
        PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
        const DWORD avail_rc =
            wlan.GetAvailableNetworkList(client_handle, &cand_guid, 0, nullptr, &avail_list);
        PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
        if (avail_rc == ERROR_SUCCESS &&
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
                if (PatchProfileConnectionModeXml(updated_xml, auto_connect)) {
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

struct WlanConnectWaitResult {
    bool connected = false;
    uint32_t complete_rc = 0;
    uint32_t fail_rc = 0;
};

[[nodiscard]] WlanConnectWaitResult ExecuteAndWaitWlanConnect(
    const WlanDynamicApi& wlan,
    HANDLE client_handle,
    const GUID& if_guid,
    const std::wstring& ssid,
    const std::wstring& profile_name,
    bool was_connected_to_target,
    bool require_disconnect_before_match,
    int timeout_ms,
    WifiConnectAttemptSync& sync) noexcept {
    WlanConnectWaitResult result{};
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
        return result;
    }

    GUID connected_guid{};
    bool saw_not_connected = !was_connected_to_target;
    bool complete_received = false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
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
            result.complete_rc = sync.complete_reason_code;
            result.fail_rc = sync.fail_reason_code;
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
            if (result.complete_rc == WLAN_REASON_CODE_SUCCESS || cur_ssid == ssid) {
                result.connected = true;
                connected_guid = !IsZeroGuid(cand_guid) ? cand_guid : if_guid;
            }
            break;
        }

        if (cur_ssid == ssid && (saw_not_connected || !require_disconnect_before_match)) {
            result.connected = true;
            connected_guid = !IsZeroGuid(cand_guid) ? cand_guid : if_guid;
            break;
        }
    }

    attempt_guard.Release();

    if (result.connected && !sync.stop_requested.load(std::memory_order_acquire)) {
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

    return result;
}

[[nodiscard]] WifiConnectOutcome PerformHiddenWifiConnect(
    const std::wstring& ssid,
    const std::optional<std::wstring>& password_opt,
    HiddenWifiSecurity security,
    bool auto_connect,
    WifiConnectAttemptSync& sync) noexcept {
    WifiConnectOutcome outcome{};
    if (ssid.empty()) {
        return outcome;
    }

    auto make_generic_fail_msg = []() -> std::wstring {
        return TrZhEnC(L"无法连接到此隐藏网络", L"Can't connect to this hidden network");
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

    uint32_t eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA_PSK);
    uint32_t eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
    bool supplied_pw = false;
    std::optional<std::wstring_view> pw_view = std::nullopt;

    switch (security) {
        case HiddenWifiSecurity::Wpa3Personal:
            eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE);
            eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
            if (password_opt.has_value() && !password_opt->empty()) {
                supplied_pw = true;
                pw_view = *password_opt;
            }
            break;
        case HiddenWifiSecurity::Open:
            eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_80211_OPEN);
            eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_NONE);
            supplied_pw = false;
            pw_view = std::nullopt;
            break;
        case HiddenWifiSecurity::Wpa2Personal:
        default:
            eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA_PSK);
            eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
            if (password_opt.has_value() && !password_opt->empty()) {
                supplied_pw = true;
                pw_view = *password_opt;
            }
            break;
    }

    if (security != HiddenWifiSecurity::Open && !supplied_pw) {
        outcome.is_error = true;
        outcome.auth_failed = true;
        outcome.status_msg = make_invalid_pw_msg();
        return outcome;
    }

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.Connect || !wlan.SetProfile) {
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    const bool was_connected_to_target = (QueryConnectedSsidViaWlanApi() == ssid);

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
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
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) != ERROR_SUCCESS ||
        if_list == nullptr || if_list->dwNumberOfItems == 0) {
        if (if_list != nullptr) {
            wlan.FreeMemory(if_list);
        }
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    GUID if_guid = if_list->InterfaceInfo[0].InterfaceGuid;
    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        if (if_list->InterfaceInfo[i].isState != wlan_interface_state_not_ready) {
            if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            break;
        }
    }
    wlan.FreeMemory(if_list);
    if_list = nullptr;

    const std::wstring profile_name = ssid;
    bool had_prior_profile = false;
    std::wstring prior_profile_xml;
    DWORD prior_profile_flags = 0;

    if (wlan.GetProfile != nullptr) {
        LPWSTR raw_prior = nullptr;
        DWORD pflags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
        DWORD granted = 0;
        if (wlan.GetProfile(
                client_handle,
                &if_guid,
                profile_name.c_str(),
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
                profile_name.c_str(),
                nullptr,
                &raw_prior,
                &pflags,
                &granted);
        }
        if (raw_prior != nullptr) {
            had_prior_profile = true;
            prior_profile_xml.assign(raw_prior);
            prior_profile_flags = pflags;
            wlan.FreeMemory(raw_prior);
        }
    }

    std::wstring xml = BuildWlanProfileXmlInternal(
        ssid, pw_view, eff_auth_algo, eff_cipher_algo, auto_connect, true, true);
    DWORD set_reason = 0;
    DWORD set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
    if (set_err == ERROR_BAD_PROFILE &&
        eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_SAE)) {
        xml = BuildWlanProfileXmlInternal(
            ssid, pw_view, eff_auth_algo, eff_cipher_algo, auto_connect, false, true);
        set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
    }

    if (set_err != ERROR_SUCCESS) {
        outcome.is_error = true;
        outcome.auth_failed = supplied_pw;
        outcome.status_msg = supplied_pw ? make_invalid_pw_msg() : make_generic_fail_msg();
        return outcome;
    }

    if (had_prior_profile && (prior_profile_flags & WLAN_PROFILE_USER) != 0) {
        DWORD user_reason = 0;
        (void)wlan.SetProfile(
            client_handle, &if_guid, WLAN_PROFILE_USER, xml.c_str(), nullptr, TRUE, nullptr, &user_reason);
    }

    auto rollback_profile = [&](bool is_auth_failure) noexcept {
        if (!had_prior_profile) {
            if (wlan.DeleteProfile != nullptr) {
                (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
            }
            return;
        }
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
            }
        }
        if (!restored && is_auth_failure && wlan.DeleteProfile != nullptr) {
            (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
        }
    };

    const WlanConnectWaitResult wait_res = ExecuteAndWaitWlanConnect(
        wlan,
        client_handle,
        if_guid,
        ssid,
        profile_name,
        was_connected_to_target,
        supplied_pw,
        10000,
        sync);

    if (!wait_res.connected) {
        if (sync.stop_requested.load(std::memory_order_acquire)) {
            rollback_profile(false);
            return outcome;
        }
        const bool auth_failed =
            IsWlanAuthFailureReason(wait_res.fail_rc, eff_auth_algo, supplied_pw) ||
            IsWlanAuthFailureReason(wait_res.complete_rc, eff_auth_algo, supplied_pw);
        rollback_profile(auth_failed);
        outcome.ok = false;
        outcome.is_error = true;
        outcome.auth_failed = auth_failed;
        outcome.status_msg = auth_failed ? make_wrong_key_msg() : make_generic_fail_msg();
        return outcome;
    }

    outcome.ok = true;
    return outcome;
}

[[nodiscard]] WifiConnectOutcome PerformEnterpriseWifiConnect(
    const std::wstring& ssid,
    const std::wstring& username,
    const std::wstring& password,
    bool auto_connect,
    WifiConnectAttemptSync& sync) noexcept {
    WifiConnectOutcome outcome{};
    if (ssid.empty()) {
        return outcome;
    }

    auto make_generic_fail_msg = []() -> std::wstring {
        return TrZhEnC(L"无法连接到此企业网络", L"Can't connect to this enterprise network");
    };
    auto make_invalid_cred_msg = []() -> std::wstring {
        return TrZhEnC(
            L"请输入有效的用户名和密码",
            L"Please enter a valid username and password");
    };
    auto make_wrong_cred_msg = []() -> std::wstring {
        return TrZhEnC(
            L"用户名或密码不正确，请重试",
            L"Incorrect username or password, please try again");
    };

    if (username.empty() || password.empty()) {
        outcome.is_error = true;
        outcome.auth_failed = true;
        outcome.status_msg = make_invalid_cred_msg();
        return outcome;
    }

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.Connect || !wlan.SetProfile || !wlan.SetProfileEapXmlUserData) {
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    const bool was_connected_to_target = (QueryConnectedSsidViaWlanApi() == ssid);

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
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
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) != ERROR_SUCCESS ||
        if_list == nullptr || if_list->dwNumberOfItems == 0) {
        if (if_list != nullptr) {
            wlan.FreeMemory(if_list);
        }
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    GUID if_guid = if_list->InterfaceInfo[0].InterfaceGuid;
    for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
        if (if_list->InterfaceInfo[i].isState != wlan_interface_state_not_ready) {
            if_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            break;
        }
    }

    uint32_t eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA);
    uint32_t eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
    bool found_in_avail = false;
    uint32_t best_sig = 0;

    if (wlan.GetAvailableNetworkList != nullptr) {
        for (DWORD i = 0; i < if_list->dwNumberOfItems; ++i) {
            const GUID& cand_guid = if_list->InterfaceInfo[i].InterfaceGuid;
            PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
            const DWORD avail_rc =
                wlan.GetAvailableNetworkList(client_handle, &cand_guid, 0, nullptr, &avail_list);
            PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
            if (avail_rc == ERROR_SUCCESS &&
                avail_list != nullptr) {
                for (DWORD n = 0; n < avail_list->dwNumberOfItems; ++n) {
                    const WLAN_AVAILABLE_NETWORK& net = avail_list->Network[n];
                    if (DecodeDot11Ssid(net.dot11Ssid) != ssid) {
                        continue;
                    }
                    const uint32_t sig = std::clamp<uint32_t>(net.wlanSignalQuality, 0u, 100u);
                    const uint32_t net_auth = static_cast<uint32_t>(net.dot11DefaultAuthAlgorithm);
                    const uint32_t net_cipher = static_cast<uint32_t>(net.dot11DefaultCipherAlgorithm);
                    if (!found_in_avail || sig > best_sig) {
                        found_in_avail = true;
                        best_sig = sig;
                        if_guid = cand_guid;
                        if (IsEnterpriseAuthAlgo(net_auth)) {
                            eff_auth_algo = net_auth;
                            eff_cipher_algo = net_cipher;
                        }
                    }
                }
                wlan.FreeMemory(avail_list);
            }
        }
    }

    wlan.FreeMemory(if_list);
    if_list = nullptr;

    const std::wstring profile_name = ssid;
    bool had_prior_profile = false;
    std::wstring prior_profile_xml;
    DWORD prior_profile_flags = 0;

    if (wlan.GetProfile != nullptr) {
        LPWSTR raw_prior = nullptr;
        DWORD pflags = 0;
        DWORD granted = 0;
        if (wlan.GetProfile(
                client_handle,
                &if_guid,
                profile_name.c_str(),
                nullptr,
                &raw_prior,
                &pflags,
                &granted) == ERROR_SUCCESS &&
            raw_prior != nullptr) {
            had_prior_profile = true;
            prior_profile_xml.assign(raw_prior);
            prior_profile_flags = pflags;
            wlan.FreeMemory(raw_prior);
        }
    }

    std::wstring xml = BuildEnterprisePeapProfileXml(ssid, eff_auth_algo, eff_cipher_algo, auto_connect);
    DWORD set_reason = 0;
    DWORD set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
    if (set_err == ERROR_BAD_PROFILE &&
        (eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT) ||
         eff_auth_algo == static_cast<uint32_t>(DOT11_AUTH_ALGO_WPA3_ENT_192))) {
        eff_auth_algo = static_cast<uint32_t>(DOT11_AUTH_ALGO_RSNA);
        eff_cipher_algo = static_cast<uint32_t>(DOT11_CIPHER_ALGO_CCMP);
        xml = BuildEnterprisePeapProfileXml(ssid, eff_auth_algo, eff_cipher_algo, auto_connect);
        set_err = SetWlanProfileWithFallback(wlan, client_handle, if_guid, xml, &set_reason);
    }

    if (set_err != ERROR_SUCCESS) {
        outcome.is_error = true;
        outcome.status_msg = make_generic_fail_msg();
        return outcome;
    }

    if (had_prior_profile && (prior_profile_flags & WLAN_PROFILE_USER) != 0) {
        DWORD user_reason = 0;
        (void)wlan.SetProfile(
            client_handle, &if_guid, WLAN_PROFILE_USER, xml.c_str(), nullptr, TRUE, nullptr, &user_reason);
    }

    auto rollback_profile = [&](bool is_auth_failure) noexcept {
        if (!had_prior_profile) {
            if (wlan.DeleteProfile != nullptr) {
                (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
            }
            return;
        }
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
            }
        }
        if (!restored && is_auth_failure && wlan.DeleteProfile != nullptr) {
            (void)wlan.DeleteProfile(client_handle, &if_guid, profile_name.c_str(), nullptr);
        }
    };

    const std::wstring eap_user_xml = BuildPeapMschapv2UserDataXml(username, password);
    const DWORD eap_err = wlan.SetProfileEapXmlUserData(
        client_handle,
        &if_guid,
        profile_name.c_str(),
        0,
        eap_user_xml.c_str(),
        nullptr);
    if (eap_err != ERROR_SUCCESS) {
        rollback_profile(true);
        outcome.is_error = true;
        outcome.auth_failed = true;
        outcome.status_msg = make_wrong_cred_msg();
        return outcome;
    }

    const WlanConnectWaitResult wait_res = ExecuteAndWaitWlanConnect(
        wlan,
        client_handle,
        if_guid,
        ssid,
        profile_name,
        was_connected_to_target,
        true,
        12000,
        sync);

    if (!wait_res.connected) {
        if (sync.stop_requested.load(std::memory_order_acquire)) {
            rollback_profile(false);
            return outcome;
        }
        const bool auth_failed =
            IsWlanAuthFailureReason(wait_res.fail_rc, eff_auth_algo, true) ||
            IsWlanAuthFailureReason(wait_res.complete_rc, eff_auth_algo, true);
        rollback_profile(auth_failed);
        outcome.ok = false;
        outcome.is_error = true;
        outcome.auth_failed = auth_failed;
        outcome.status_msg = auth_failed ? make_wrong_cred_msg() : make_generic_fail_msg();
        return outcome;
    }

    outcome.ok = true;
    return outcome;
}

[[nodiscard]] bool QueryWlanRadioStateViaWlanApi(bool& out_supported, bool& out_enabled) noexcept {
    out_supported = false;
    out_enabled = false;

    WlanDynamicApi wlan;
    if (!wlan.IsValid() || !wlan.QueryInterface) {
        return false;
    }

    DWORD negotiated_ver = 0;
    HANDLE client_handle = nullptr;
    if (wlan.OpenHandle(2, nullptr, &negotiated_ver, &client_handle) != ERROR_SUCCESS ||
        client_handle == nullptr) {
        return false;
    }

    bool queried = false;
    PWLAN_INTERFACE_INFO_LIST if_list = nullptr;
    if (wlan.EnumInterfaces(client_handle, nullptr, &if_list) == ERROR_SUCCESS &&
        if_list != nullptr) {
        queried = true;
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
    return queried;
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
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                DWORD data_size = 0;
                PVOID data_ptr = nullptr;
                WLAN_OPCODE_VALUE_TYPE opcode_type = wlan_opcode_value_type_invalid;
                const DWORD query_rc = wlan.QueryInterface(
                        client_handle,
                        &if_guid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &data_size,
                        &data_ptr,
                        &opcode_type);
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                if (query_rc == ERROR_SUCCESS &&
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
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                PWLAN_AVAILABLE_NETWORK_LIST avail_list = nullptr;
                const DWORD avail_rc =
                    wlan.GetAvailableNetworkList(client_handle, &if_guid, 0, nullptr, &avail_list);
                PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess();
                if (avail_rc == ERROR_SUCCESS &&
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
    bool& out_ethernet_has_internet,
    std::vector<ActiveNetworkConnectionEntry>& out_active_connections,
    bool* out_wlan_constrained_hint = nullptr,
    GUID* out_wlan_interface_guid = nullptr) noexcept {
    out_connected = false;
    out_wlan_has_internet = false;
    out_ssid.clear();
    out_signal_quality = 0;
    out_ethernet_connected = false;
    out_ethernet_has_internet = false;
    out_active_connections.clear();
    if (out_wlan_constrained_hint) {
        *out_wlan_constrained_hint = false;
    }
    if (out_wlan_interface_guid) {
        *out_wlan_interface_guid = GUID{};
    }

    // Use the exact same physical wired NIC filter as lightweight mode so opening QuickSettings
    // never flips virtual / TUN / WSL / Hyper-V profiles into a false Ethernet icon.
    std::vector<GUID> ethernet_guids;
    QueryPhysicalEthernetInterfaces(ethernet_guids);
    out_ethernet_connected = !ethernet_guids.empty();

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
            if (!profile.IsWlanConnectionProfile()) {
                if (out_ethernet_connected && level == NetworkConnectivityLevel::InternetAccess) {
                    if (auto adapter = profile.NetworkAdapter()) {
                        const winrt::guid adapter_id = adapter.NetworkAdapterId();
                        for (const GUID& eth_guid : ethernet_guids) {
                            if (adapter_id == winrt::guid(eth_guid)) {
                                fallback_eth_inet = true;
                                break;
                            }
                        }
                    }
                }
                return false;
            }
            if (!query_wlan) {
                return false;
            }
            out_connected = true;
            if (level == NetworkConnectivityLevel::InternetAccess) {
                fallback_wlan_inet = true;
            } else if (level == NetworkConnectivityLevel::ConstrainedInternetAccess &&
                       out_wlan_constrained_hint != nullptr) {
                *out_wlan_constrained_hint = true;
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

        if ((query_wlan && !out_connected) || (out_ethernet_connected && !fallback_eth_inet)) {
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
    QueryConnectedWlanStatusNoLocation(
        &wlan_sig, &wlan_guid, &disconnected_wlan_guids, &wlan_api_enumerated);

    if (query_wlan) {
        if (wlan_api_enumerated && IsZeroGuid(wlan_guid)) {
            out_connected = false;
            out_ssid.clear();
            out_signal_quality = 0;
            if (out_wlan_constrained_hint) {
                *out_wlan_constrained_hint = false;
            }
        } else {
            if (wlan_sig > 0) {
                out_signal_quality = wlan_sig;
            }
            if (!IsZeroGuid(wlan_guid)) {
                out_connected = true;
            }
        }
    } else {
        if (!IsZeroGuid(wlan_guid)) {
            disconnected_wlan_guids.push_back(wlan_guid);
            wlan_guid = GUID{};
        }
    }

    if (out_wlan_interface_guid && query_wlan && out_connected) {
        *out_wlan_interface_guid = wlan_guid;
    }

    std::wstring wlan_nlm_name;
    QueryActiveConnectionsAndWlanInternet(
        query_wlan ? out_connected : false,
        out_ssid,
        wlan_guid,
        &disconnected_wlan_guids,
        out_ethernet_connected,
        fallback_wlan_inet,
        fallback_eth_inet,
        out_wlan_has_internet,
        out_active_connections,
        &ethernet_guids,
        &out_ethernet_has_internet,
        &wlan_nlm_name);

    if (query_wlan && out_connected && out_ssid.empty() && !wlan_nlm_name.empty()) {
        out_ssid = std::move(wlan_nlm_name);
    }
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
    bool auto_connect,
    bool is_hidden) {
    return BuildWlanProfileXmlInternal(
        ssid, password_opt, auth_algo, cipher_algo, auto_connect, true, is_hidden);
}

int RadioNetworkService::ExecuteElevatedNetApplyCommand(int argc, wchar_t** argv) noexcept {
    if (argc < 5 || argc > 6 || argv == nullptr ||
        argv[1] == nullptr || argv[2] == nullptr || argv[3] == nullptr || argv[4] == nullptr) {
        return 2;
    }
    if (std::wcscmp(argv[1], L"--net-apply") != 0) {
        return 2;
    }

    if (argc == 5 && ::_wcsicmp(argv[2], L"category") == 0) {
        GUID adapter_guid{};
        if (FAILED(::CLSIDFromString(argv[3], &adapter_guid)) || IsZeroGuid(adapter_guid)) {
            return 2;
        }
        WifiNetworkCategory target_cat = WifiNetworkCategory::Unknown;
        if (::_wcsicmp(argv[4], L"private") == 0) {
            target_cat = WifiNetworkCategory::Private;
        } else if (::_wcsicmp(argv[4], L"public") == 0) {
            target_cat = WifiNetworkCategory::Public;
        } else {
            return 2;
        }
        return ApplyNetworkCategoryInternal(adapter_guid, target_cat);
    }

    if (::_wcsicmp(argv[2], L"metered") == 0) {
        bool is_fixed = false;
        if (::_wcsicmp(argv[4], L"fixed") == 0) {
            is_fixed = true;
        } else if (::_wcsicmp(argv[4], L"unrestricted") == 0) {
            is_fixed = false;
        } else {
            return 2;
        }
        const std::wstring_view guid_arg =
            (argc == 6 && argv[5] != nullptr) ? std::wstring_view(argv[5]) : std::wstring_view{};
        return ApplyWifiMeteredInternal(argv[3], is_fixed, guid_arg);
    }

    if (argc == 5 && ::_wcsicmp(argv[2], L"adapter") == 0) {
        bool enable = false;
        if (::_wcsicmp(argv[4], L"enable") == 0) {
            enable = true;
        } else if (::_wcsicmp(argv[4], L"disable") == 0) {
            enable = false;
        } else {
            return 2;
        }
        return ApplyNetworkAdapterEnabledInternal(argv[3], enable);
    }

    if (argc == 5 && ::_wcsicmp(argv[2], L"wifi-key") == 0) {
        return WriteWifiProfileSecretToPipeInternal(argv[3], argv[4]);
    }

    return 2;
}

// ============================================================================
// RadioNetworkService Implementation
// ============================================================================

struct RadioNetworkService::SharedQueue {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<QueuedCommand> pending;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> radios_dirty{false};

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
            if (cmd.type == ActionType::Refresh ||
                cmd.type == ActionType::ScanWifi ||
                cmd.type == ActionType::ProbeCaptivePortal ||
                cmd.type == ActionType::RefreshConnectionDetails) {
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

RadioNetworkService::RadioNetworkService()
    : service_alive_(std::make_shared<std::atomic<bool>>(true)) {}

RadioNetworkService::~RadioNetworkService() noexcept {
    if (service_alive_) {
        service_alive_->store(false, std::memory_order_release);
    }
    Stop();
}

void RadioNetworkService::AcquireFullModeHold() noexcept {
    full_mode_hold_count_.fetch_add(1, std::memory_order_acq_rel);
}

void RadioNetworkService::ReleaseFullModeHold() noexcept {
    int32_t prev = full_mode_hold_count_.load(std::memory_order_acquire);
    while (prev > 0 &&
           !full_mode_hold_count_.compare_exchange_weak(prev, prev - 1, std::memory_order_acq_rel)) {
    }
}

void RadioNetworkService::EnqueueCommandEnsureRunning(QueuedCommand cmd) {
    if (!running_.load(std::memory_order_acquire) || !queue_) {
        (void)Start();
    }
    if (auto q = queue_) {
        q->Enqueue(std::move(cmd));
    }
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
    std::vector<GUID> wlan_all_guids;
    std::vector<GUID> ethernet_guids;

    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        if (row.InterfaceAndOperStatusFlags.FilterInterface) {
            continue;
        }
        if (row.Type == IF_TYPE_IEEE80211 &&
            row.InterfaceAndOperStatusFlags.HardwareInterface &&
            row.AdminStatus == NET_IF_ADMIN_STATUS_UP &&
            row.OperStatus != IfOperStatusNotPresent) {
            wlan_present = true;
            if (!IsZeroGuid(row.InterfaceGuid)) {
                wlan_all_guids.push_back(row.InterfaceGuid);
            }
            if (row.OperStatus != IfOperStatusDown &&
                row.OperStatus != IfOperStatusLowerLayerDown) {
                wlan_up_or_dormant = true;
            }
            if (row.OperStatus == IfOperStatusUp) {
                wlan_up_or_dormant = true;
                wlan_connected = true;
            }
        } else if (IsPhysicalEthernetInterface(row) && !IsZeroGuid(row.InterfaceGuid)) {
            ethernet_guids.push_back(row.InterfaceGuid);
        }
    }
    ::FreeMibTable(table);

    const bool ethernet_connected = !ethernet_guids.empty();

    std::wstring wlan_ssid;
    uint32_t wlan_sig = 0;
    GUID wlan_guid{};
    std::vector<GUID> disconnected_wlan_guids;
    if (wlan_connected) {
        bool wlan_api_enumerated = false;
        QueryConnectedWlanStatusNoLocation(
            &wlan_sig, &wlan_guid, &disconnected_wlan_guids, &wlan_api_enumerated);
        if (wlan_api_enumerated && IsZeroGuid(wlan_guid)) {
            wlan_connected = false;
            wlan_sig = 0;
        } else {
            wlan_ssid = QueryConnectedWlanSsidViaWinRtNoLocation(wlan_guid);
        }
    }
    if (!wlan_connected && !wlan_all_guids.empty()) {
        disconnected_wlan_guids = std::move(wlan_all_guids);
    }
    if (wlan_present && !wlan_connected) {
        // When Wi-Fi radio is ON (or OFF) and not associated with any AP, MIB_IF_ROW2.OperStatus
        // is IfOperStatusDown; query the live hardware/software radio state via WlanQueryInterface.
        bool api_supported = false;
        bool api_enabled = false;
        if (QueryWlanRadioStateViaWlanApi(api_supported, api_enabled)) {
            wlan_present = api_supported;
            wlan_up_or_dormant = api_supported && api_enabled;
        }
    }

    bool wlan_has_internet = false;
    bool ethernet_has_internet = false;
    std::vector<ActiveNetworkConnectionEntry> active_connections;
    std::wstring wlan_nlm_name;
    QueryActiveConnectionsAndWlanInternet(
        wlan_connected,
        wlan_ssid,
        wlan_guid,
        disconnected_wlan_guids.empty() ? nullptr : &disconnected_wlan_guids,
        ethernet_connected,
        false,
        false,
        wlan_has_internet,
        active_connections,
        &ethernet_guids,
        &ethernet_has_internet,
        &wlan_nlm_name);
    if (wlan_connected && wlan_ssid.empty() && !wlan_nlm_name.empty()) {
        wlan_ssid = std::move(wlan_nlm_name);
    } else if (wlan_connected && wlan_ssid.empty()) {
        std::lock_guard lock(state_mutex_);
        if (current_snapshot_.wlan_connected && !current_snapshot_.wlan_ssid.empty()) {
            wlan_ssid = current_snapshot_.wlan_ssid;
        }
    }

    bool reg_airplane_enabled = false;
    const bool has_reg_airplane = QueryAirplaneModeFromRegistry(reg_airplane_enabled);
    const bool lightweight_hotspot_supported = wlan_present && !IsHotspotDisabledByPolicy();
    std::vector<NetworkAdapterEntry> network_adapters = QueryNetworkAdaptersSnapshot(
        wlan_connected, wlan_ssid, wlan_has_internet, ethernet_has_internet);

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
        const bool next_captive_portal =
            (!wlan_connected || wlan_has_internet) ? false : current_snapshot_.wlan_captive_portal;
        const bool clear_captive_url =
            (!wlan_connected || wlan_has_internet) && !current_snapshot_.wlan_captive_portal_url.empty();
        const bool clear_conn_details =
            !wlan_connected && !(current_snapshot_.wifi_connection_details == WifiConnectionDetails{});
        if (current_snapshot_.wlan_supported != wlan_present ||
            current_snapshot_.wlan_enabled != wlan_up_or_dormant ||
            current_snapshot_.wlan_connected != wlan_connected ||
            current_snapshot_.wlan_has_internet != wlan_has_internet ||
            current_snapshot_.wlan_captive_portal != next_captive_portal ||
            clear_captive_url ||
            clear_conn_details ||
            current_snapshot_.ethernet_connected != ethernet_connected ||
            current_snapshot_.ethernet_has_internet != ethernet_has_internet ||
            current_snapshot_.wlan_ssid != wlan_ssid ||
            current_snapshot_.wlan_signal_quality != wlan_sig ||
            current_snapshot_.active_connections != active_connections ||
            current_snapshot_.network_adapters != network_adapters ||
            current_snapshot_.airplane_mode_supported != next_airplane_supported ||
            current_snapshot_.airplane_mode_enabled != next_airplane_enabled ||
            current_snapshot_.hotspot_supported != next_hotspot_supported) {
            current_snapshot_.wlan_supported = wlan_present;
            current_snapshot_.wlan_enabled = wlan_up_or_dormant;
            current_snapshot_.wlan_connected = wlan_connected;
            current_snapshot_.wlan_has_internet = wlan_has_internet;
            current_snapshot_.wlan_captive_portal = next_captive_portal;
            if (!wlan_connected || wlan_has_internet) {
                current_snapshot_.wlan_captive_portal_url.clear();
            }
            if (!wlan_connected) {
                current_snapshot_.wifi_connection_details = WifiConnectionDetails{};
            }
            current_snapshot_.ethernet_connected = ethernet_connected;
            current_snapshot_.ethernet_has_internet = ethernet_has_internet;
            current_snapshot_.wlan_ssid = std::move(wlan_ssid);
            current_snapshot_.wlan_signal_quality = wlan_sig;
            current_snapshot_.active_connections = std::move(active_connections);
            current_snapshot_.network_adapters = std::move(network_adapters);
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

    // If a physical link just came up before Windows NCSI finished verifying Internet access,
    // schedule up to 3 bounded one-shot checks (2s / 3s / 5s) so the taskbar updates off the
    // offline globe automatically without polling while idle.
    const bool connected_pending_internet =
        (wlan_connected || ethernet_connected) &&
        !(wlan_connected && wlan_has_internet) &&
        !(ethernet_connected && ethernet_has_internet);
    if (lightweight_ncsi_retry_timer_ != nullptr) {
        if (connected_pending_internet) {
            const uint8_t attempt =
                lightweight_ncsi_retry_count_.fetch_add(1, std::memory_order_acq_rel);
            if (attempt < 3u) {
                static constexpr int64_t kDelaysMs[3] = {2000, 3000, 5000};
                LARGE_INTEGER due{};
                due.QuadPart = -kDelaysMs[attempt] * 10000LL;
                FILETIME ft{};
                ft.dwLowDateTime = static_cast<DWORD>(due.LowPart);
                ft.dwHighDateTime = static_cast<DWORD>(due.HighPart);
                ::SetThreadpoolTimer(lightweight_ncsi_retry_timer_, &ft, 0, 250);
            }
        } else {
            lightweight_ncsi_retry_count_.store(0, std::memory_order_release);
            ::SetThreadpoolTimer(lightweight_ncsi_retry_timer_, nullptr, 0, 0);
        }
    }
}

void RadioNetworkService::StartLightweightMonitor() {
    if (running_.load(std::memory_order_acquire) ||
        lightweight_ip_notify_handle_ != nullptr ||
        lightweight_airplane_wait_handle_ != nullptr ||
        lightweight_ncsi_retry_timer_ != nullptr) {
        return;
    }

    lightweight_ncsi_retry_count_.store(0, std::memory_order_release);
    auto ncsi_timer_cb = [](PTP_CALLBACK_INSTANCE, PVOID caller_ctx, PTP_TIMER) noexcept {
        if (auto* self = static_cast<RadioNetworkService*>(caller_ctx)) {
            if (!self->running_.load(std::memory_order_acquire)) {
                self->RefreshLightweightConnectivity();
            }
        }
    };
    lightweight_ncsi_retry_timer_ = ::CreateThreadpoolTimer(ncsi_timer_cb, this, nullptr);

    RefreshLightweightConnectivity();

    auto ip_cb = [](PVOID caller_ctx, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) noexcept {
        if (auto* self = static_cast<RadioNetworkService*>(caller_ctx)) {
            self->lightweight_ncsi_retry_count_.store(0, std::memory_order_release);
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
    if (lightweight_ncsi_retry_timer_ != nullptr) {
        ::SetThreadpoolTimer(lightweight_ncsi_retry_timer_, nullptr, 0, 0);
        ::WaitForThreadpoolTimerCallbacks(lightweight_ncsi_retry_timer_, TRUE);
        ::CloseThreadpoolTimer(lightweight_ncsi_retry_timer_);
        lightweight_ncsi_retry_timer_ = nullptr;
    }
    lightweight_ncsi_retry_count_.store(0, std::memory_order_release);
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
                        auto* sq = static_cast<SharedQueue*>(context);

                        if (notif_data->NotificationSource == WLAN_NOTIFICATION_SOURCE_MSM) {
                            if (notif_data->NotificationCode == wlan_notification_msm_radio_state_change) {
                                sq->Enqueue(QueuedCommand{ActionType::Refresh});
                            }
                            return;
                        }
                        if (notif_data->NotificationSource != WLAN_NOTIFICATION_SOURCE_ACM) {
                            return;
                        }

                        const DWORD code = notif_data->NotificationCode;
                        if (code == wlan_notification_acm_interface_arrival ||
                            code == wlan_notification_acm_interface_removal) {
                            sq->radios_dirty.store(true, std::memory_order_release);
                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                            return;
                        }
                        if (code == wlan_notification_acm_profile_change ||
                            code == wlan_notification_acm_profile_name_change) {
                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                            return;
                        }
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
                                WLAN_NOTIFICATION_SOURCE_ACM | WLAN_NOTIFICATION_SOURCE_MSM,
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

                // Zero-polling IP interface & unicast IP address change watches in full mode so
                // external adapter disable/enable (e.g. ncpa.cpl) and IP/DHCP changes update the
                // Settings Network tab immediately.
                HANDLE full_ip_notify_handle = nullptr;
                HANDLE full_unicast_notify_handle = nullptr;
                struct FullIpChangeCtx {
                    std::weak_ptr<SharedQueue> weak_q;
                } full_ip_change_ctx{weak_q};
                struct FullIpChangeThunk {
                    static VOID NETIOAPI_API_ Callback(
                        PVOID caller_ctx,
                        PMIB_IPINTERFACE_ROW,
                        MIB_NOTIFICATION_TYPE) noexcept {
                        auto* ctx = static_cast<FullIpChangeCtx*>(caller_ctx);
                        if (ctx == nullptr) {
                            return;
                        }
                        if (auto sq = ctx->weak_q.lock()) {
                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                        }
                    }
                    static VOID NETIOAPI_API_ UnicastCallback(
                        PVOID caller_ctx,
                        PMIB_UNICASTIPADDRESS_ROW,
                        MIB_NOTIFICATION_TYPE) noexcept {
                        auto* ctx = static_cast<FullIpChangeCtx*>(caller_ctx);
                        if (ctx == nullptr) {
                            return;
                        }
                        if (auto sq = ctx->weak_q.lock()) {
                            sq->Enqueue(QueuedCommand{ActionType::Refresh});
                        }
                    }
                };
                (void)::NotifyIpInterfaceChange(
                    AF_UNSPEC,
                    &FullIpChangeThunk::Callback,
                    &full_ip_change_ctx,
                    FALSE,
                    &full_ip_notify_handle);
                (void)::NotifyUnicastIpAddressChange(
                    AF_UNSPEC,
                    &FullIpChangeThunk::UnicastCallback,
                    &full_ip_change_ctx,
                    FALSE,
                    &full_unicast_notify_handle);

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
                    // Always re-enumerate WinRT Radio proxies before toggling power: a cached Radio
                    // object from before a NIC disable/re-enable keeps a stale in-proc State() and
                    // can silently short-circuit SetStateAsync(On) -> Allowed without turning the
                    // real software radio on.
                    q->radios_dirty.store(false, std::memory_order_release);
                    enumerate_radios();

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
                    bool need_sw_radio_fallback = wifi_radios.empty() || !any_winrt_ok;
                    if (!need_sw_radio_fallback) {
                        bool api_sup = false;
                        bool api_on = false;
                        if (QueryWlanRadioStateViaWlanApi(api_sup, api_on) && api_sup && api_on != turn_on) {
                            need_sw_radio_fallback = true;
                        }
                    }
                    if (turn_on || need_sw_radio_fallback) {
                        SetWlanInterfaceRadioAndAutoconf(turn_on, need_sw_radio_fallback);
                    }
                };

                auto is_wlan_currently_on = [&]() noexcept -> bool {
                    bool api_sup = false;
                    bool api_on = false;
                    if (QueryWlanRadioStateViaWlanApi(api_sup, api_on)) {
                        return api_sup && api_on;
                    }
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
                    return false;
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

                std::wstring last_portal_probe_ssid;
                uint64_t last_portal_probe_tick_ms = 0;
                bool cached_captive_portal = false;
                std::wstring cached_captive_portal_url;

                auto clear_captive_portal_cache = [&]() noexcept {
                    last_portal_probe_ssid.clear();
                    last_portal_probe_tick_ms = 0;
                    cached_captive_portal = false;
                    cached_captive_portal_url.clear();
                };

                auto with_wlan_handle = [&](auto&& fn) noexcept {
                    if (notif_wlan.IsValid() && notif_client_handle != nullptr) {
                        fn(notif_wlan, notif_client_handle);
                        return;
                    }
                    WlanDynamicApi local_wlan;
                    if (!local_wlan.IsValid()) {
                        return;
                    }
                    DWORD ver = 0;
                    HANDLE h = nullptr;
                    if (local_wlan.OpenHandle(2, nullptr, &ver, &h) == ERROR_SUCCESS && h != nullptr) {
                        fn(local_wlan, h);
                        local_wlan.CloseHandle(h, nullptr);
                    }
                };

                auto refresh_all_states = [&](bool do_wifi_scan,
                                              bool include_wifi_networks,
                                              const std::wstring& wifi_msg,
                                              const std::wstring& hotspot_msg,
                                              bool hotspot_msg_is_error,
                                              bool force_portal_probe = false) noexcept -> RadioNetworkSnapshot {
                    if (q->radios_dirty.exchange(false, std::memory_order_acq_rel) || wifi_radios.empty()) {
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
                    // Query WlanApi directly as the live kernel/driver source of truth so stale
                    // WinRT Radio proxies (after NIC disable/re-enable) never report a phantom ON
                    // state; self-heal WinRT Radio subscriptions whenever they diverge.
                    bool api_supported = false;
                    bool api_enabled = false;
                    const bool api_queried = QueryWlanRadioStateViaWlanApi(api_supported, api_enabled);

                    bool winrt_any_on = false;
                    bool winrt_read_failed = false;
                    for (const Radio& r : wifi_radios) {
                        try {
                            if (r.State() == RadioState::On) {
                                winrt_any_on = true;
                                break;
                            }
                        } catch (...) {
                            winrt_read_failed = true;
                        }
                    }

                    if (api_queried) {
                        snap.wlan_supported = api_supported;
                        snap.wlan_enabled = api_supported && api_enabled;
                        const bool winrt_supported = !wifi_radios.empty();
                        if (winrt_read_failed ||
                            winrt_supported != api_supported ||
                            (api_supported && winrt_any_on != api_enabled)) {
                            enumerate_radios();
                        }
                    } else {
                        snap.wlan_supported = !wifi_radios.empty();
                        snap.wlan_enabled = winrt_any_on;
                    }

                    if (snap.wlan_enabled) {
                        bool wlan_constrained_hint = false;
                        GUID wlan_if_guid{};
                        QueryWlanConnectionState(
                            true,
                            snap.wlan_connected,
                            snap.wlan_has_internet,
                            snap.wlan_ssid,
                            snap.wlan_signal_quality,
                            snap.ethernet_connected,
                            snap.ethernet_has_internet,
                            snap.active_connections,
                            &wlan_constrained_hint,
                            &wlan_if_guid);
                        if (include_wifi_networks) {
                            snap.wifi_networks = EnumerateAvailableWifiNetworks(
                                do_wifi_scan,
                                snap.wlan_ssid,
                                snap.wlan_has_internet,
                                q->stop_requested,
                                &snap.wifi_location_permission_denied);
                        } else {
                            std::lock_guard lock(state_mutex_);
                            snap.wifi_networks = current_snapshot_.wifi_networks;
                            snap.wifi_location_permission_denied =
                                current_snapshot_.wifi_location_permission_denied;
                            for (auto& net : snap.wifi_networks) {
                                const bool match =
                                    snap.wlan_connected && !snap.wlan_ssid.empty() && net.ssid == snap.wlan_ssid;
                                net.is_connected = match;
                                net.has_internet = match && snap.wlan_has_internet;
                            }
                        }
                        if (snap.wlan_connected && snap.wlan_signal_quality > 0u) {
                            for (auto& net : snap.wifi_networks) {
                                if (net.is_connected || (!snap.wlan_ssid.empty() && net.ssid == snap.wlan_ssid)) {
                                    net.signal_quality = snap.wlan_signal_quality;
                                    break;
                                }
                            }
                        }

                        with_wlan_handle([&](const WlanDynamicApi& wlan_api, HANDLE h_client) {
                            snap.saved_wifi_profiles = EnumerateSavedWifiProfiles(wlan_api, h_client);
                        });

                        if (snap.wlan_connected) {
                            std::lock_guard lock(state_mutex_);
                            if (!current_snapshot_.wifi_connection_details.ssid.empty() &&
                                current_snapshot_.wifi_connection_details.ssid == snap.wlan_ssid) {
                                snap.wifi_connection_details = current_snapshot_.wifi_connection_details;
                            }
                        }

                        if (!snap.wlan_connected || snap.wlan_has_internet) {
                            clear_captive_portal_cache();
                            snap.wlan_captive_portal = false;
                            snap.wlan_captive_portal_url.clear();
                        } else {
                            const uint64_t now_ms = ::GetTickCount64();
                            const bool ssid_changed = (last_portal_probe_ssid != snap.wlan_ssid);
                            const bool throttle_expired =
                                (last_portal_probe_tick_ms == 0) ||
                                ((now_ms - last_portal_probe_tick_ms) >= 15000ULL);
                            if ((force_portal_probe || ssid_changed || throttle_expired) &&
                                !q->stop_requested.load(std::memory_order_acquire)) {
                                std::wstring portal_url;
                                const bool probe_detected = ProbeCaptivePortalHttp(portal_url);
                                last_portal_probe_ssid = snap.wlan_ssid;
                                last_portal_probe_tick_ms = ::GetTickCount64();
                                if (probe_detected) {
                                    cached_captive_portal = true;
                                    cached_captive_portal_url = std::move(portal_url);
                                } else if (wlan_constrained_hint) {
                                    cached_captive_portal = true;
                                    cached_captive_portal_url = kDefaultCaptivePortalUrl;
                                } else {
                                    cached_captive_portal = false;
                                    cached_captive_portal_url.clear();
                                }
                            } else if (!cached_captive_portal && wlan_constrained_hint) {
                                cached_captive_portal = true;
                                cached_captive_portal_url = kDefaultCaptivePortalUrl;
                            }
                            snap.wlan_captive_portal = cached_captive_portal;
                            snap.wlan_captive_portal_url = cached_captive_portal_url;
                        }
                    } else {
                        clear_captive_portal_cache();
                        snap.wlan_captive_portal = false;
                        snap.wlan_captive_portal_url.clear();
                        snap.wifi_connection_details = WifiConnectionDetails{};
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
                            snap.ethernet_has_internet,
                            snap.active_connections);
                        if (snap.wlan_supported) {
                            with_wlan_handle([&](const WlanDynamicApi& wlan_api, HANDLE h_client) {
                                snap.saved_wifi_profiles = EnumerateSavedWifiProfiles(wlan_api, h_client);
                            });
                        }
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

                    // 4. Connected & administratively disabled network adapters
                    snap.network_adapters = QueryNetworkAdaptersSnapshot(
                        snap.wlan_connected, snap.wlan_ssid, snap.wlan_has_internet, snap.ethernet_has_internet);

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
                    bool want_wifi_list = false;
                    bool turned_wlan_on = false;
                    bool force_portal_probe = false;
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
                        want_wifi_list = true;
                        need_refresh = true;
                    };

                    auto perform_wlan_turn_off = [&]() noexcept {
                        clear_retained_wifi_error();
                        pending_wifi_msg.clear();
                        turned_wlan_on = false;
                        want_wifi_scan = false;
                        want_wifi_list = false;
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
                                want_wifi_list = true;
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
                                    if (outcome.ok) {
                                        force_portal_probe = true;
                                    }
                                }
                                want_wifi_list = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ConnectHiddenWifi: {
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
                                const WifiConnectOutcome outcome = PerformHiddenWifiConnect(
                                    cmd.ssid,
                                    cmd.password_opt,
                                    cmd.hidden_security,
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
                                    if (outcome.ok) {
                                        force_portal_probe = true;
                                    }
                                }
                                want_wifi_list = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ConnectEnterpriseWifi: {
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
                                const WifiConnectOutcome outcome = PerformEnterpriseWifiConnect(
                                    cmd.ssid,
                                    cmd.username,
                                    cmd.password_opt.value_or(std::wstring{}),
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
                                    if (outcome.ok) {
                                        force_portal_probe = true;
                                    }
                                }
                                want_wifi_list = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::SetWifiProfileAutoConnect: {
                                PerformSetWifiProfileAutoConnect(cmd.ssid, cmd.auto_connect);
                                want_wifi_list = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::ProbeCaptivePortal: {
                                force_portal_probe = true;
                                need_refresh = true;
                                break;
                            }

                            case ActionType::RefreshConnectionDetails: {
                                GUID cur_guid{};
                                QueryConnectedWlanStatusNoLocation(nullptr, &cur_guid);
                                WifiConnectionDetails next_details{};
                                if (!IsZeroGuid(cur_guid)) {
                                    with_wlan_handle([&](const WlanDynamicApi& wlan_api, HANDLE h_client) {
                                        next_details = QueryWifiConnectionDetails(
                                            wlan_api, h_client, cur_guid, std::wstring{});
                                    });
                                }
                                if (!q->stop_requested.load(std::memory_order_acquire)) {
                                    RadioNetworkSnapshot snap_copy;
                                    StateChangedCallback cb_copy;
                                    bool changed = false;
                                    {
                                        std::lock_guard lock(state_mutex_);
                                        if (current_snapshot_.wifi_connection_details != next_details) {
                                            current_snapshot_.wifi_connection_details = std::move(next_details);
                                            snap_copy = current_snapshot_;
                                            cb_copy = state_changed_callback_;
                                            changed = true;
                                        }
                                    }
                                    if (changed && cb_copy) {
                                        try {
                                            cb_copy(snap_copy);
                                        } catch (...) {
                                        }
                                    }
                                }
                                break;
                            }

                            case ActionType::SetWifiNetworkCategory:
                            case ActionType::SetWifiMetered: {
                                const bool is_cat = (cmd.type == ActionType::SetWifiNetworkCategory);
                                const bool ok = is_cat
                                    ? PerformSetWifiNetworkCategory(cmd.ssid, cmd.target_category)
                                    : PerformSetWifiMetered(cmd.ssid, cmd.metered, cmd.adapter_guid);
                                if (ok && !q->stop_requested.load(std::memory_order_acquire)) {
                                    constexpr int kWaitStepsMs[] = {150, 250, 300, 350, 400};
                                    for (const int wait_ms : kWaitStepsMs) {
                                        {
                                            std::unique_lock lock(q->mutex);
                                            q->cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&q]() {
                                                return q->stop_requested.load(std::memory_order_relaxed);
                                            });
                                        }
                                        if (q->stop_requested.load(std::memory_order_acquire)) {
                                            break;
                                        }
                                        GUID cur_guid{};
                                        QueryConnectedWlanStatusNoLocation(nullptr, &cur_guid);
                                        WifiConnectionDetails next_details{};
                                        if (!IsZeroGuid(cur_guid)) {
                                            with_wlan_handle([&](const WlanDynamicApi& wlan_api, HANDLE h_client) {
                                                next_details = QueryWifiConnectionDetails(
                                                    wlan_api, h_client, cur_guid, std::wstring{});
                                            });
                                        }
                                        const bool reached_target = is_cat
                                            ? (next_details.network_category == cmd.target_category)
                                            : (next_details.metered_known && next_details.is_metered == cmd.metered);

                                        RadioNetworkSnapshot snap_copy;
                                        StateChangedCallback cb_copy;
                                        bool changed = false;
                                        {
                                            std::lock_guard lock(state_mutex_);
                                            if (current_snapshot_.wifi_connection_details != next_details) {
                                                current_snapshot_.wifi_connection_details = next_details;
                                                snap_copy = current_snapshot_;
                                                cb_copy = state_changed_callback_;
                                                changed = true;
                                            }
                                        }
                                        if (changed && cb_copy) {
                                            try {
                                                cb_copy(snap_copy);
                                            } catch (...) {
                                            }
                                        }
                                        if (reached_target) {
                                            break;
                                        }
                                    }
                                }
                                break;
                            }

                            case ActionType::ForgetWifi: {
                                clear_retained_wifi_error();
                                pending_wifi_msg.clear();
                                PerformWifiForget(cmd.ssid, q->stop_requested);
                                want_wifi_list = true;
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
                                want_wifi_list = true;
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
                                want_wifi_list,
                                pending_wifi_msg,
                                pending_hotspot_msg,
                                pending_hotspot_is_error,
                                force_portal_probe);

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

                if (full_unicast_notify_handle != nullptr) {
                    ::CancelMibChangeNotify2(full_unicast_notify_handle);
                    full_unicast_notify_handle = nullptr;
                }
                if (full_ip_notify_handle != nullptr) {
                    ::CancelMibChangeNotify2(full_ip_notify_handle);
                    full_ip_notify_handle = nullptr;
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
    if (full_mode_hold_count_.load(std::memory_order_acquire) > 0 ||
        elevated_op_in_flight_.load(std::memory_order_acquire) > 0) {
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
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::Refresh});
}

void RadioNetworkService::SetWlanEnabledAsync(bool enabled) {
    EnqueueCommandEnsureRunning(QueuedCommand{enabled ? ActionType::SetWlanOn : ActionType::SetWlanOff});
}

void RadioNetworkService::ToggleWlanAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::ToggleWlan});
}

void RadioNetworkService::ScanWifiNetworksAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::ScanWifi});
}

void RadioNetworkService::ConnectWifiNetworkAsync(
    std::wstring ssid,
    std::optional<std::wstring> password_opt,
    bool auto_connect) {
    QueuedCommand cmd{};
    cmd.type = ActionType::ConnectWifi;
    cmd.ssid = std::move(ssid);
    cmd.password_opt = std::move(password_opt);
    cmd.auto_connect = auto_connect;
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::ConnectHiddenWifiNetworkAsync(
    std::wstring ssid,
    std::optional<std::wstring> password_opt,
    HiddenWifiSecurity security,
    bool auto_connect) {
    if (ssid.empty()) {
        return;
    }
    QueuedCommand cmd{};
    cmd.type = ActionType::ConnectHiddenWifi;
    cmd.ssid = std::move(ssid);
    cmd.password_opt = std::move(password_opt);
    cmd.hidden_security = security;
    cmd.auto_connect = auto_connect;
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::ConnectEnterpriseWifiNetworkAsync(
    std::wstring ssid,
    std::wstring username,
    std::wstring password,
    bool auto_connect) {
    if (ssid.empty()) {
        return;
    }
    QueuedCommand cmd{};
    cmd.type = ActionType::ConnectEnterpriseWifi;
    cmd.ssid = std::move(ssid);
    cmd.username = std::move(username);
    cmd.password_opt = std::move(password);
    cmd.auto_connect = auto_connect;
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::SetWifiProfileAutoConnectAsync(
    std::wstring profile_name,
    bool auto_connect) {
    if (profile_name.empty()) {
        return;
    }
    QueuedCommand cmd{};
    cmd.type = ActionType::SetWifiProfileAutoConnect;
    cmd.ssid = std::move(profile_name);
    cmd.auto_connect = auto_connect;
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::ProbeCaptivePortalAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::ProbeCaptivePortal});
}

void RadioNetworkService::RefreshConnectionDetailsAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::RefreshConnectionDetails});
}

void RadioNetworkService::SetWifiNetworkCategoryAsync(
    std::wstring adapter_guid,
    WifiNetworkCategory target_category) {
    if (adapter_guid.empty() ||
        (target_category != WifiNetworkCategory::Public &&
         target_category != WifiNetworkCategory::Private)) {
        return;
    }
    // Run UAC-elevated apply off the serial worker thread so prompts never stall other commands.
    auto alive = service_alive_;
    elevated_op_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::thread([this, alive = std::move(alive), adapter_guid = std::move(adapter_guid), target_category]() {
            struct FlightGuard {
                RadioNetworkService* svc;
                std::shared_ptr<std::atomic<bool>> alive_tok;
                ~FlightGuard() noexcept {
                    if (alive_tok && alive_tok->load(std::memory_order_acquire)) {
                        svc->elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
            } guard{this, alive};

            const bool ok = PerformSetWifiNetworkCategory(adapter_guid, target_category);
            if (!ok || !alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            constexpr int kWaitStepsMs[] = {150, 300, 450};
            for (const int wait_ms : kWaitStepsMs) {
                ::Sleep(static_cast<DWORD>(wait_ms));
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                RefreshConnectionDetailsAsync();
                const auto cur = GetSnapshot();
                if (cur.wifi_connection_details.network_category == target_category) {
                    break;
                }
            }
        }).detach();
    } catch (...) {
        elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void RadioNetworkService::SetWifiMeteredAsync(
    std::wstring profile_name,
    bool metered,
    std::wstring adapter_guid) {
    if (profile_name.empty()) {
        return;
    }
    auto alive = service_alive_;
    elevated_op_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::thread([this,
                     alive = std::move(alive),
                     profile_name = std::move(profile_name),
                     metered,
                     adapter_guid = std::move(adapter_guid)]() {
            struct FlightGuard {
                RadioNetworkService* svc;
                std::shared_ptr<std::atomic<bool>> alive_tok;
                ~FlightGuard() noexcept {
                    if (alive_tok && alive_tok->load(std::memory_order_acquire)) {
                        svc->elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
            } guard{this, alive};

            const bool ok = PerformSetWifiMetered(profile_name, metered, adapter_guid);
            if (!ok || !alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            constexpr int kWaitStepsMs[] = {150, 300, 450};
            for (const int wait_ms : kWaitStepsMs) {
                ::Sleep(static_cast<DWORD>(wait_ms));
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                RefreshConnectionDetailsAsync();
                const auto cur = GetSnapshot();
                if (cur.wifi_connection_details.metered_known &&
                    cur.wifi_connection_details.is_metered == metered) {
                    break;
                }
            }
        }).detach();
    } catch (...) {
        elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void RadioNetworkService::SetNetworkAdapterEnabledAsync(
    std::wstring adapter_alias,
    bool enable,
    std::function<void(bool ok, bool uac_cancelled)> on_done) {
    if (adapter_alias.empty()) {
        if (on_done) on_done(false, false);
        return;
    }
    auto alive = service_alive_;
    elevated_op_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::thread([this,
                     alive = std::move(alive),
                     adapter_alias = std::move(adapter_alias),
                     enable,
                     on_done = std::move(on_done)]() {
            struct FlightGuard {
                RadioNetworkService* svc;
                std::shared_ptr<std::atomic<bool>> alive_tok;
                ~FlightGuard() noexcept {
                    if (alive_tok && alive_tok->load(std::memory_order_acquire)) {
                        svc->elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
            } guard{this, alive};

            bool uac_cancelled = false;
            const bool ok = PerformSetNetworkAdapterEnabled(adapter_alias, enable, &uac_cancelled);
            if (alive && alive->load(std::memory_order_acquire)) {
                if (ok) {
                    ::Sleep(300);
                    RequestRefreshAsync();
                    ::Sleep(700);
                    if (alive->load(std::memory_order_acquire)) {
                        RequestRefreshAsync();
                    }
                }
                if (on_done) {
                    try {
                        on_done(ok, uac_cancelled);
                    } catch (...) {
                    }
                }
            }
        }).detach();
    } catch (...) {
        elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
        if (on_done) on_done(false, false);
    }
}

void RadioNetworkService::QueryWifiProfilePasswordAsync(
    std::wstring profile_name,
    std::function<void(WifiProfileSecretResult)> on_done) {
    if (profile_name.empty()) {
        if (on_done) on_done(WifiProfileSecretResult{});
        return;
    }
    auto alive = service_alive_;
    elevated_op_in_flight_.fetch_add(1, std::memory_order_acq_rel);
    try {
        std::thread([this,
                     alive = std::move(alive),
                     profile_name = std::move(profile_name),
                     on_done = std::move(on_done)]() {
            struct FlightGuard {
                RadioNetworkService* svc;
                std::shared_ptr<std::atomic<bool>> alive_tok;
                ~FlightGuard() noexcept {
                    if (alive_tok && alive_tok->load(std::memory_order_acquire)) {
                        svc->elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
            } guard{this, alive};

            WifiProfileSecretResult res = RunElevatedQueryWifiProfileSecret(profile_name);
            if (alive && alive->load(std::memory_order_acquire) && on_done) {
                try {
                    on_done(std::move(res));
                } catch (...) {
                }
            }
        }).detach();
    } catch (...) {
        elevated_op_in_flight_.fetch_sub(1, std::memory_order_acq_rel);
        if (on_done) on_done(WifiProfileSecretResult{});
    }
}

void RadioNetworkService::ForgetWifiNetworkAsync(std::wstring ssid) {
    if (ssid.empty()) {
        return;
    }
    QueuedCommand cmd{};
    cmd.type = ActionType::ForgetWifi;
    cmd.ssid = std::move(ssid);
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::DisconnectWifiAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::DisconnectWifi});
}

void RadioNetworkService::SetHotspotEnabledAsync(bool enabled) {
    EnqueueCommandEnsureRunning(
        QueuedCommand{enabled ? ActionType::SetHotspotOn : ActionType::SetHotspotOff});
}

void RadioNetworkService::ToggleHotspotAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::ToggleHotspot});
}

void RadioNetworkService::ConfigureHotspotAsync(
    std::wstring ssid,
    std::wstring passphrase,
    HotspotBand band) {
    QueuedCommand cmd{};
    cmd.type = ActionType::ConfigureHotspot;
    cmd.ssid = std::move(ssid);
    cmd.passphrase = std::move(passphrase);
    cmd.band = band;
    EnqueueCommandEnsureRunning(std::move(cmd));
}

void RadioNetworkService::ToggleAirplaneModeAsync() {
    EnqueueCommandEnsureRunning(QueuedCommand{ActionType::ToggleAirplaneMode});
}

void RadioNetworkService::SetAirplaneModeEnabledAsync(bool enabled) {
    EnqueueCommandEnsureRunning(
        QueuedCommand{enabled ? ActionType::SetAirplaneModeOn : ActionType::SetAirplaneModeOff});
}

} // namespace liteshell::os
