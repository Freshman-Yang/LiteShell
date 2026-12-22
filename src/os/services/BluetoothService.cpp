#include "os/pch.h"
#include "os/services/BluetoothService.h"

#include <bluetoothapis.h>
#include <roapi.h>
#include <devquery.h>

#pragma warning(push)
#pragma warning(disable : 4201) // nameless struct/union in ks.h / ksmedia.h
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <devicetopology.h>
#include <functiondiscoverykeys_devpkey.h>
#pragma warning(pop)

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Bluetooth.Rfcomm.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Audio.h>
#include <winrt/Windows.Security.Credentials.h>
#include <winrt/Windows.Storage.Streams.h>

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

using winrt::Windows::Devices::Bluetooth::BluetoothAdapter;
using winrt::Windows::Devices::Bluetooth::BluetoothCacheMode;
using winrt::Windows::Devices::Bluetooth::BluetoothConnectionStatus;
using winrt::Windows::Devices::Bluetooth::BluetoothDevice;
using winrt::Windows::Devices::Bluetooth::BluetoothLEDevice;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementDataTypes;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementReceivedEventArgs;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementType;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcher;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcherStatus;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcherStoppedEventArgs;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEScanningMode;
using winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCharacteristicUuids;
using winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus;
using winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattServiceUuids;
using winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattSession;
using winrt::Windows::Devices::Enumeration::DeviceInformation;
using winrt::Windows::Devices::Enumeration::DeviceInformationCustomPairing;
using winrt::Windows::Devices::Enumeration::DeviceInformationKind;
using winrt::Windows::Devices::Enumeration::DeviceInformationUpdate;
using winrt::Windows::Devices::Enumeration::DevicePairingKinds;
using winrt::Windows::Devices::Enumeration::DevicePairingProtectionLevel;
using winrt::Windows::Devices::Enumeration::DevicePairingRequestedEventArgs;
using winrt::Windows::Devices::Enumeration::DevicePairingResult;
using winrt::Windows::Devices::Enumeration::DevicePairingResultStatus;
using winrt::Windows::Devices::Enumeration::DeviceUnpairingResultStatus;
using winrt::Windows::Devices::Enumeration::DeviceWatcher;
using winrt::Windows::Devices::Enumeration::DeviceWatcherStatus;
using winrt::Windows::Devices::Radios::Radio;
using winrt::Windows::Devices::Radios::RadioKind;
using winrt::Windows::Devices::Radios::RadioState;
using winrt::Windows::Foundation::AsyncStatus;
using winrt::Windows::Foundation::Deferral;
using winrt::Windows::Foundation::IAsyncOperation;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Foundation::IPropertyValue;
using winrt::Windows::Foundation::PropertyType;
using winrt::Windows::Foundation::Collections::IMapView;
using winrt::Windows::Foundation::Collections::IVector;
using winrt::Windows::Media::Audio::AudioPlaybackConnection;
using winrt::Windows::Media::Audio::AudioPlaybackConnectionOpenResultStatus;
using winrt::Windows::Media::Audio::AudioPlaybackConnectionState;
using winrt::Windows::Security::Credentials::PasswordCredential;
using winrt::Windows::Storage::Streams::ByteOrder;
using winrt::Windows::Storage::Streams::DataReader;

// Classic Bluetooth & BLE AssociationEndpoint Protocol IDs
// Classic: {e0cbf06c-cd8b-4647-bb8a-263b43f0f974}
constexpr GUID kClassicBtProtocolGuid = {
    0xe0cbf06c, 0xcd8b, 0x4647, {0xbb, 0x8a, 0x26, 0x3b, 0x43, 0xf0, 0xf9, 0x74}};

// BLE: {bb7bb05e-5972-42b5-94fc-76eaa7084d49}
constexpr GUID kBleProtocolGuid = {
    0xbb7bb05e, 0x5972, 0x42b5, {0x94, 0xfc, 0x76, 0xea, 0xa7, 0x08, 0x4d, 0x49}};

// AEP & DeviceInterface Property Keys
constexpr wchar_t kPropAepDeviceAddress[]     = L"System.Devices.Aep.DeviceAddress";
constexpr wchar_t kPropAepIsConnected[]       = L"System.Devices.Aep.IsConnected";
constexpr wchar_t kPropAepIsPaired[]          = L"System.Devices.Aep.IsPaired";
constexpr wchar_t kPropAepCanPair[]           = L"System.Devices.Aep.CanPair";
constexpr wchar_t kPropAepContainerId[]       = L"System.Devices.Aep.ContainerId";
constexpr wchar_t kPropDevicesContainerId[]   = L"System.Devices.ContainerId";
constexpr wchar_t kPropAepCategory[]          = L"System.Devices.Aep.Category";
constexpr wchar_t kPropAepSignalStrength[]    = L"System.Devices.Aep.SignalStrength";
constexpr wchar_t kPropAepLeIsConnectable[]   = L"System.Devices.Aep.Bluetooth.Le.IsConnectable";
constexpr wchar_t kPropAepProtocolId[]        = L"System.Devices.Aep.ProtocolId";
constexpr wchar_t kPropItemNameDisplay[]      = L"System.ItemNameDisplay";
constexpr wchar_t kPropAepLeAppearance[]      = L"System.Devices.Aep.Bluetooth.Le.Appearance";
constexpr wchar_t kPropAepLeAppearanceCat[]   = L"System.Devices.Aep.Bluetooth.Le.Appearance.Category";
constexpr wchar_t kPropAepBtCodMajor[]        = L"System.Devices.Aep.Bluetooth.Cod.Major";
constexpr wchar_t kPropAepBtCodMinor[]        = L"System.Devices.Aep.Bluetooth.Cod.Minor";

// PnP & CoreAudio Property Keys
// DEVPKEY_Bluetooth_Battery: {104EA319-6EE2-4701-BD47-8DDBF425BBE5}, 2
constexpr DEVPROPKEY kDevPkeyBluetoothBattery = {
    {0x104ea319, 0x6ee2, 0x4701, {0xbd, 0x47, 0x8d, 0xdb, 0xf4, 0x25, 0xbb, 0xe5}}, 2};

// DEVPKEY_Bluetooth_Battery last update timestamp (FILETIME): {104EA319-6EE2-4701-BD47-8DDBF425BBE5}, 7
constexpr DEVPROPKEY kDevPkeyBluetoothBatteryUpdated = {
    {0x104ea319, 0x6ee2, 0x4701, {0xbd, 0x47, 0x8d, 0xdb, 0xf4, 0x25, 0xbb, 0xe5}}, 7};

// DEVPKEY_Device_Service: {A45C254E-DF1C-4EFD-8020-67D146A850E0}, 6
constexpr DEVPROPKEY kDevPkeyDeviceService = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 6};

// DEVPKEY_Device_FriendlyName: {A45C254E-DF1C-4EFD-8020-67D146A850E0}, 14
constexpr DEVPROPKEY kDevPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

// DEVPKEY_Device_EnumeratorName: {A45C254E-DF1C-4EFD-8020-67D146A850E0}, 24
constexpr DEVPROPKEY kDevPkeyDeviceEnumeratorName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};

// DEVPKEY_Device_ContainerId / PKEY_Device_ContainerId: {8C7ED206-3F8A-4827-B3AB-AE9E1FAEFC6C}, 2
constexpr DEVPROPKEY kDevPkeyDeviceContainerId = {
    {0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};

// DEVPKEY_Device_IsPresent: {540B947E-8B40-45BC-A8A2-6A0B894CBDA2}, 5
constexpr DEVPROPKEY kDevPkeyDeviceIsPresent = {
    {0x540b947e, 0x8b40, 0x45bc, {0xa8, 0xa2, 0x6a, 0x0b, 0x89, 0x4c, 0xbd, 0xa2}}, 5};

constexpr PROPERTYKEY kPkeyDeviceContainerId = {
    {0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};

// PKEY_Device_InstanceId: {78C34FC8-104A-4ACA-9EA4-524D52996E57}, 256
constexpr PROPERTYKEY kPkeyDeviceInstanceId = {
    {0x78c34fc8, 0x104a, 0x4aca, {0x9e, 0xa4, 0x52, 0x4d, 0x52, 0x99, 0x6e, 0x57}}, 256};

// Bluetooth SIG Battery Service v1.1 Battery Level Status characteristic UUID (0x2BED)
constexpr winrt::guid kGattBatteryLevelStatusUuid{
    0x00002bed, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};

// Classic Bluetooth Peripheral Service Class UUIDs (for BLUETOOTH_SERVICE_ENABLE when needed)
constexpr GUID kBtAudioSinkServiceUuid = {
    0x0000110b, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
constexpr GUID kBtHeadsetServiceUuid = {
    0x00001108, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
constexpr GUID kBtHandsfreeServiceUuid = {
    0x0000111e, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
constexpr GUID kBtHidServiceUuid = {
    0x00001124, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};

// IOCTL_BTH_DISCONNECT_DEVICE (BTH_IOCTL_BASE=0x41, function=3, METHOD_BUFFERED, FILE_ANY_ACCESS)
constexpr DWORD kIoctlBthDisconnectDevice = 0x0041000Cu;

constexpr auto kWatcherDebounceWindow = std::chrono::milliseconds(120);
constexpr auto kPassiveRefreshDebounceWindow = std::chrono::milliseconds(150);
constexpr auto kClassicCacheDuringBurst = std::chrono::milliseconds(1500);
constexpr auto kBatteryCacheTtl = std::chrono::seconds(20);
constexpr auto kEmptyGattRetryCooldown = std::chrono::seconds(2);
constexpr auto kPostConnectSettleFirstDelay = std::chrono::milliseconds(1000);
constexpr auto kPostConnectSettleSecondDelay = std::chrono::milliseconds(2000);
constexpr auto kStatusMessageTtl = std::chrono::seconds(4);

struct DevQueryDynamicApi {
    HMODULE mod = nullptr;
    bool owns_mod = false;

    using PFN_DevCreateObjectQuery = HRESULT(WINAPI*)(
        DEV_OBJECT_TYPE,
        ULONG,
        ULONG,
        const DEVPROPCOMPKEY*,
        ULONG,
        const DEVPROP_FILTER_EXPRESSION*,
        PDEV_QUERY_RESULT_CALLBACK,
        PVOID,
        PHDEVQUERY);
    using PFN_DevCloseObjectQuery = VOID(WINAPI*)(HDEVQUERY);

    PFN_DevCreateObjectQuery CreateObjectQuery = nullptr;
    PFN_DevCloseObjectQuery CloseObjectQuery = nullptr;

    DevQueryDynamicApi() noexcept {
        mod = ::GetModuleHandleW(L"cfgmgr32.dll");
        if (mod == nullptr) {
            mod = ::LoadLibraryW(L"cfgmgr32.dll");
            owns_mod = (mod != nullptr);
        }
        if (mod == nullptr) {
            return;
        }
        CreateObjectQuery = reinterpret_cast<PFN_DevCreateObjectQuery>(
            ::GetProcAddress(mod, "DevCreateObjectQuery"));
        CloseObjectQuery = reinterpret_cast<PFN_DevCloseObjectQuery>(
            ::GetProcAddress(mod, "DevCloseObjectQuery"));
    }

    ~DevQueryDynamicApi() noexcept {
        if (owns_mod && mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }

    DevQueryDynamicApi(const DevQueryDynamicApi&) = delete;
    DevQueryDynamicApi& operator=(const DevQueryDynamicApi&) = delete;

    [[nodiscard]] bool IsAvailable() const noexcept {
        return CreateObjectQuery != nullptr && CloseObjectQuery != nullptr;
    }
};

struct BluetoothDynamicApi {
    HMODULE mod = nullptr;

    using PFN_BluetoothFindFirstRadio =
        HBLUETOOTH_RADIO_FIND(WINAPI*)(const BLUETOOTH_FIND_RADIO_PARAMS*, HANDLE*);
    using PFN_BluetoothFindNextRadio = BOOL(WINAPI*)(HBLUETOOTH_RADIO_FIND, HANDLE*);
    using PFN_BluetoothFindRadioClose = BOOL(WINAPI*)(HBLUETOOTH_RADIO_FIND);
    using PFN_BluetoothGetRadioInfo = DWORD(WINAPI*)(HANDLE, PBLUETOOTH_RADIO_INFO);
    using PFN_BluetoothFindFirstDevice =
        HBLUETOOTH_DEVICE_FIND(WINAPI*)(const BLUETOOTH_DEVICE_SEARCH_PARAMS*, BLUETOOTH_DEVICE_INFO*);
    using PFN_BluetoothFindNextDevice = BOOL(WINAPI*)(HBLUETOOTH_DEVICE_FIND, BLUETOOTH_DEVICE_INFO*);
    using PFN_BluetoothFindDeviceClose = BOOL(WINAPI*)(HBLUETOOTH_DEVICE_FIND);
    using PFN_BluetoothGetDeviceInfo = DWORD(WINAPI*)(HANDLE, BLUETOOTH_DEVICE_INFO*);
    using PFN_BluetoothRemoveDevice = DWORD(WINAPI*)(const BLUETOOTH_ADDRESS*);
    using PFN_BluetoothEnumerateInstalledServices =
        DWORD(WINAPI*)(HANDLE, const BLUETOOTH_DEVICE_INFO*, DWORD*, GUID*);
    using PFN_BluetoothSetServiceState =
        DWORD(WINAPI*)(HANDLE, const BLUETOOTH_DEVICE_INFO*, const GUID*, DWORD);
    using PFN_BluetoothEnableDiscovery = BOOL(WINAPI*)(HANDLE, BOOL);
    using PFN_BluetoothIsDiscoverable = BOOL(WINAPI*)(HANDLE);
    using PFN_BluetoothEnableIncomingConnections = BOOL(WINAPI*)(HANDLE, BOOL);
    using PFN_BluetoothIsConnectable = BOOL(WINAPI*)(HANDLE);
    using PFN_BluetoothRegisterForAuthenticationEx = DWORD(WINAPI*)(
        const BLUETOOTH_DEVICE_INFO*,
        HBLUETOOTH_AUTHENTICATION_REGISTRATION*,
        PFN_AUTHENTICATION_CALLBACK_EX,
        PVOID);
    using PFN_BluetoothUnregisterAuthentication =
        BOOL(WINAPI*)(HBLUETOOTH_AUTHENTICATION_REGISTRATION);
    using PFN_BluetoothSendAuthenticationResponseEx =
        DWORD(WINAPI*)(HANDLE, PBLUETOOTH_AUTHENTICATE_RESPONSE);

    PFN_BluetoothFindFirstRadio FindFirstRadio = nullptr;
    PFN_BluetoothFindNextRadio FindNextRadio = nullptr;
    PFN_BluetoothFindRadioClose FindRadioClose = nullptr;
    PFN_BluetoothGetRadioInfo GetRadioInfo = nullptr;
    PFN_BluetoothFindFirstDevice FindFirstDevice = nullptr;
    PFN_BluetoothFindNextDevice FindNextDevice = nullptr;
    PFN_BluetoothFindDeviceClose FindDeviceClose = nullptr;
    PFN_BluetoothGetDeviceInfo GetDeviceInfo = nullptr;
    PFN_BluetoothRemoveDevice RemoveDevice = nullptr;
    PFN_BluetoothEnumerateInstalledServices EnumerateInstalledServices = nullptr;
    PFN_BluetoothSetServiceState SetServiceState = nullptr;
    PFN_BluetoothEnableDiscovery EnableDiscovery = nullptr;
    PFN_BluetoothIsDiscoverable IsDiscoverable = nullptr;
    PFN_BluetoothEnableIncomingConnections EnableIncomingConnections = nullptr;
    PFN_BluetoothIsConnectable IsConnectable = nullptr;
    PFN_BluetoothRegisterForAuthenticationEx RegisterForAuthenticationEx = nullptr;
    PFN_BluetoothUnregisterAuthentication UnregisterAuthentication = nullptr;
    PFN_BluetoothSendAuthenticationResponseEx SendAuthenticationResponseEx = nullptr;

    BluetoothDynamicApi() noexcept {
        mod = ::LoadLibraryExW(L"BluetoothAPIs.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mod == nullptr) {
            mod = ::LoadLibraryExW(L"bthprops.cpl", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (mod == nullptr) {
            return;
        }
        FindFirstRadio = reinterpret_cast<PFN_BluetoothFindFirstRadio>(
            ::GetProcAddress(mod, "BluetoothFindFirstRadio"));
        FindNextRadio = reinterpret_cast<PFN_BluetoothFindNextRadio>(
            ::GetProcAddress(mod, "BluetoothFindNextRadio"));
        FindRadioClose = reinterpret_cast<PFN_BluetoothFindRadioClose>(
            ::GetProcAddress(mod, "BluetoothFindRadioClose"));
        GetRadioInfo = reinterpret_cast<PFN_BluetoothGetRadioInfo>(
            ::GetProcAddress(mod, "BluetoothGetRadioInfo"));
        FindFirstDevice = reinterpret_cast<PFN_BluetoothFindFirstDevice>(
            ::GetProcAddress(mod, "BluetoothFindFirstDevice"));
        FindNextDevice = reinterpret_cast<PFN_BluetoothFindNextDevice>(
            ::GetProcAddress(mod, "BluetoothFindNextDevice"));
        FindDeviceClose = reinterpret_cast<PFN_BluetoothFindDeviceClose>(
            ::GetProcAddress(mod, "BluetoothFindDeviceClose"));
        GetDeviceInfo = reinterpret_cast<PFN_BluetoothGetDeviceInfo>(
            ::GetProcAddress(mod, "BluetoothGetDeviceInfo"));
        RemoveDevice = reinterpret_cast<PFN_BluetoothRemoveDevice>(
            ::GetProcAddress(mod, "BluetoothRemoveDevice"));
        EnumerateInstalledServices = reinterpret_cast<PFN_BluetoothEnumerateInstalledServices>(
            ::GetProcAddress(mod, "BluetoothEnumerateInstalledServices"));
        SetServiceState = reinterpret_cast<PFN_BluetoothSetServiceState>(
            ::GetProcAddress(mod, "BluetoothSetServiceState"));
        EnableDiscovery = reinterpret_cast<PFN_BluetoothEnableDiscovery>(
            ::GetProcAddress(mod, "BluetoothEnableDiscovery"));
        IsDiscoverable = reinterpret_cast<PFN_BluetoothIsDiscoverable>(
            ::GetProcAddress(mod, "BluetoothIsDiscoverable"));
        EnableIncomingConnections = reinterpret_cast<PFN_BluetoothEnableIncomingConnections>(
            ::GetProcAddress(mod, "BluetoothEnableIncomingConnections"));
        IsConnectable = reinterpret_cast<PFN_BluetoothIsConnectable>(
            ::GetProcAddress(mod, "BluetoothIsConnectable"));
        RegisterForAuthenticationEx = reinterpret_cast<PFN_BluetoothRegisterForAuthenticationEx>(
            ::GetProcAddress(mod, "BluetoothRegisterForAuthenticationEx"));
        UnregisterAuthentication = reinterpret_cast<PFN_BluetoothUnregisterAuthentication>(
            ::GetProcAddress(mod, "BluetoothUnregisterAuthentication"));
        SendAuthenticationResponseEx = reinterpret_cast<PFN_BluetoothSendAuthenticationResponseEx>(
            ::GetProcAddress(mod, "BluetoothSendAuthenticationResponseEx"));
    }

    ~BluetoothDynamicApi() noexcept {
        if (mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }

    BluetoothDynamicApi(const BluetoothDynamicApi&) = delete;
    BluetoothDynamicApi& operator=(const BluetoothDynamicApi&) = delete;

    [[nodiscard]] bool CanEnumerateRadios() const noexcept {
        return FindFirstRadio && FindNextRadio && FindRadioClose;
    }

    [[nodiscard]] bool CanEnumerateDevices() const noexcept {
        return FindFirstDevice && FindNextDevice && FindDeviceClose;
    }
};

struct ScopedPairingDeferral {
    Deferral deferral{nullptr};
    bool completed = false;

    explicit ScopedPairingDeferral(Deferral d) noexcept : deferral(std::move(d)) {}

    ScopedPairingDeferral(const ScopedPairingDeferral&) = delete;
    ScopedPairingDeferral& operator=(const ScopedPairingDeferral&) = delete;

    void Complete() noexcept {
        if (!completed) {
            completed = true;
            if (deferral) {
                try {
                    deferral.Complete();
                } catch (...) {
                }
                deferral = nullptr;
            }
        }
    }

    ~ScopedPairingDeferral() noexcept {
        Complete();
    }
};

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view sv) {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' ||
            sv.front() == L'\n' || sv.front() == L'\0')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' ||
            sv.back() == L'\n' || sv.back() == L'\0')) {
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] wchar_t ToLowerAscii(wchar_t ch) noexcept {
    if (ch >= L'A' && ch <= L'Z') {
        return static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ch;
}

[[nodiscard]] bool StartsWithCaseInsensitive(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (ToLowerAscii(str[i]) != ToLowerAscii(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ContainsCaseInsensitive(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (StartsWithCaseInsensitive(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] int CompareCaseInsensitive(std::wstring_view a, std::wstring_view b) noexcept {
    const int res = ::CompareStringOrdinal(
        a.data(),
        static_cast<int>(a.size()),
        b.data(),
        static_cast<int>(b.size()),
        TRUE);
    if (res == CSTR_LESS_THAN) {
        return -1;
    }
    if (res == CSTR_GREATER_THAN) {
        return 1;
    }
    return 0;
}

[[nodiscard]] int HexDigitValue(wchar_t ch) noexcept {
    if (ch >= L'0' && ch <= L'9') {
        return static_cast<int>(ch - L'0');
    }
    if (ch >= L'a' && ch <= L'f') {
        return static_cast<int>(ch - L'a') + 10;
    }
    if (ch >= L'A' && ch <= L'F') {
        return static_cast<int>(ch - L'A') + 10;
    }
    return -1;
}

[[nodiscard]] uint64_t ParseBluetoothMacAddress(std::wstring_view raw) noexcept {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) {
        raw.remove_suffix(1);
    }
    if (raw.empty()) {
        return 0;
    }

    uint64_t value = 0;
    int hex_count = 0;
    for (wchar_t ch : raw) {
        if (ch == L':' || ch == L'-') {
            continue;
        }
        const int nib = HexDigitValue(ch);
        if (nib < 0) {
            return 0;
        }
        ++hex_count;
        if (hex_count > 12) {
            return 0;
        }
        value = (value << 4) | static_cast<uint64_t>(nib);
    }
    return (hex_count == 12) ? value : 0;
}

[[nodiscard]] uint64_t TryExtractMacFromAepId(std::wstring_view aep_id) noexcept {
    // Handles "Bluetooth#Bluetooth00:11:22:33:44:55-aa:bb:cc:dd:ee:ff" and BLE equivalents
    const size_t dash = aep_id.rfind(L'-');
    if (dash != std::wstring_view::npos && dash + 1 < aep_id.size()) {
        const std::wstring_view tail = aep_id.substr(dash + 1);
        // Strip optional suffix such as "/..." if present
        const size_t slash = tail.find(L'/');
        const std::wstring_view candidate =
            (slash == std::wstring_view::npos) ? tail : tail.substr(0, slash);
        if (candidate.size() == 17) {
            return ParseBluetoothMacAddress(candidate);
        }
    }
    return 0;
}

[[nodiscard]] std::wstring FormatMacColonUpper(uint64_t address) {
    return std::format(
        L"{:02X}:{:02X}:{:02X}:{:02X}:{:02X}:{:02X}",
        static_cast<unsigned int>((address >> 40) & 0xFFULL),
        static_cast<unsigned int>((address >> 32) & 0xFFULL),
        static_cast<unsigned int>((address >> 24) & 0xFFULL),
        static_cast<unsigned int>((address >> 16) & 0xFFULL),
        static_cast<unsigned int>((address >> 8) & 0xFFULL),
        static_cast<unsigned int>(address & 0xFFULL));
}

[[nodiscard]] std::wstring FormatMac12HexUpper(uint64_t address) {
    return std::format(L"{:012X}", address & 0x0000FFFFFFFFFFFFULL);
}

[[nodiscard]] bool IsNullGuid(const GUID& g) noexcept {
    return ::IsEqualGUID(g, GUID_NULL) != FALSE;
}

[[nodiscard]] std::optional<bool> TryLookupBool(
    const IMapView<winrt::hstring, IInspectable>& props,
    std::wstring_view key) noexcept {
    if (!props) {
        return std::nullopt;
    }
    try {
        const auto val = props.TryLookup(key);
        if (!val) {
            return std::nullopt;
        }
        if (const auto pv = val.try_as<IPropertyValue>()) {
            if (pv.Type() == PropertyType::Boolean) {
                return pv.GetBoolean();
            }
        }
    } catch (...) {
    }
    return std::nullopt;
}

[[nodiscard]] std::wstring TryLookupString(
    const IMapView<winrt::hstring, IInspectable>& props,
    std::wstring_view key) noexcept {
    if (!props) {
        return {};
    }
    try {
        const auto val = props.TryLookup(key);
        if (!val) {
            return {};
        }
        if (const auto pv = val.try_as<IPropertyValue>()) {
            if (pv.Type() == PropertyType::String) {
                return std::wstring(pv.GetString());
            }
        }
    } catch (...) {
    }
    return {};
}

[[nodiscard]] std::vector<std::wstring> TryLookupStrings(
    const IMapView<winrt::hstring, IInspectable>& props,
    std::wstring_view key) noexcept {
    std::vector<std::wstring> out;
    if (!props) {
        return out;
    }
    try {
        const auto val = props.TryLookup(key);
        if (!val) {
            return out;
        }
        if (const auto pv = val.try_as<IPropertyValue>()) {
            if (pv.Type() == PropertyType::String) {
                out.emplace_back(pv.GetString());
            } else if (pv.Type() == PropertyType::StringArray) {
                winrt::com_array<winrt::hstring> arr;
                pv.GetStringArray(arr);
                out.reserve(arr.size());
                for (const auto& s : arr) {
                    out.emplace_back(s);
                }
            }
        }
    } catch (...) {
    }
    return out;
}

[[nodiscard]] GUID TryLookupGuid(
    const IMapView<winrt::hstring, IInspectable>& props,
    std::wstring_view key) noexcept {
    if (!props) {
        return GUID_NULL;
    }
    try {
        const auto val = props.TryLookup(key);
        if (!val) {
            return GUID_NULL;
        }
        if (const auto pv = val.try_as<IPropertyValue>()) {
            if (pv.Type() == PropertyType::Guid) {
                return static_cast<GUID>(pv.GetGuid());
            }
            if (pv.Type() == PropertyType::String) {
                const std::wstring str(pv.GetString());
                GUID parsed{};
                if (SUCCEEDED(::CLSIDFromString(str.c_str(), &parsed))) {
                    return parsed;
                }
            }
        }
    } catch (...) {
    }
    return GUID_NULL;
}

[[nodiscard]] std::optional<int32_t> TryLookupInt32(
    const IMapView<winrt::hstring, IInspectable>& props,
    std::wstring_view key) noexcept {
    if (!props) {
        return std::nullopt;
    }
    try {
        const auto val = props.TryLookup(key);
        if (!val) {
            return std::nullopt;
        }
        if (const auto pv = val.try_as<IPropertyValue>()) {
            switch (pv.Type()) {
                case PropertyType::Int16:
                    return static_cast<int32_t>(pv.GetInt16());
                case PropertyType::Int32:
                    return pv.GetInt32();
                case PropertyType::UInt16:
                    return static_cast<int32_t>(pv.GetUInt16());
                case PropertyType::UInt32:
                    return static_cast<int32_t>(pv.GetUInt32());
                case PropertyType::UInt8:
                    return static_cast<int32_t>(pv.GetUInt8());
                case PropertyType::Int64:
                    return static_cast<int32_t>(pv.GetInt64());
                default:
                    break;
            }
        }
    } catch (...) {
    }
    return std::nullopt;
}

[[nodiscard]] BluetoothDeviceCategory ClassifyClassicCod(uint32_t cod) noexcept {
    const uint32_t major_class = (cod >> 8) & 0x1Fu;
    switch (major_class) {
        case 0x04u: // Audio/Video
            return BluetoothDeviceCategory::Audio;
        case 0x05u: { // Peripheral (HID)
            const uint32_t periph_sub = (cod >> 6) & 0x03u;
            if (periph_sub == 1u || periph_sub == 3u) {
                return BluetoothDeviceCategory::Keyboard;
            }
            if (periph_sub == 2u) {
                return BluetoothDeviceCategory::Mouse;
            }
            return BluetoothDeviceCategory::Input;
        }
        case 0x02u:
            return BluetoothDeviceCategory::Phone;
        case 0x01u:
            return BluetoothDeviceCategory::Computer;
        default:
            return BluetoothDeviceCategory::Other;
    }
}

[[nodiscard]] BluetoothDeviceCategory ClassifyBleAppearance(
    uint32_t appearance_cat,
    uint32_t appearance_sub) noexcept {
    switch (appearance_cat) {
        case 0x001u: // Phone
            return BluetoothDeviceCategory::Phone;
        case 0x002u: // Computer
            return BluetoothDeviceCategory::Computer;
        case 0x00Fu: // HID
            if (appearance_sub == 0x01u) {
                return BluetoothDeviceCategory::Keyboard;
            }
            if (appearance_sub == 0x02u) {
                return BluetoothDeviceCategory::Mouse;
            }
            return BluetoothDeviceCategory::Input;
        case 0x015u: // Media Player
        case 0x021u: // Outdoor/Audio Source
        case 0x022u: // Audio Sink
        case 0x025u: // Wearable Audio Device (Earbuds/Headset)
            return BluetoothDeviceCategory::Audio;
        default:
            return BluetoothDeviceCategory::Other;
    }
}

[[nodiscard]] std::wstring FormatGuidBraced(const GUID& g) {
    wchar_t buf[40]{};
    const int n = ::StringFromGUID2(g, buf, static_cast<int>(std::size(buf)));
    return (n > 1) ? std::wstring(buf, static_cast<size_t>(n - 1)) : std::wstring{};
}

[[nodiscard]] int CategorySpecificityRank(BluetoothDeviceCategory cat) noexcept {
    switch (cat) {
        case BluetoothDeviceCategory::Keyboard:
        case BluetoothDeviceCategory::Mouse:
            return 4;
        case BluetoothDeviceCategory::Phone:
        case BluetoothDeviceCategory::Computer:
            return 3;
        case BluetoothDeviceCategory::Audio:
            return 2;
        case BluetoothDeviceCategory::Input:
            return 1;
        case BluetoothDeviceCategory::Other:
        default:
            return 0;
    }
}

[[nodiscard]] BluetoothDeviceCategory MergeCategory(
    BluetoothDeviceCategory a,
    BluetoothDeviceCategory b) noexcept {
    return (CategorySpecificityRank(b) > CategorySpecificityRank(a)) ? b : a;
}

[[nodiscard]] bool IsPhoneCategoryToken(std::wstring_view cat) noexcept {
    if (CompareCaseInsensitive(cat, L"Phone") == 0 ||
        ContainsCaseInsensitive(cat, L"Communication.Phone") ||
        ContainsCaseInsensitive(cat, L"SmartPhone") ||
        ContainsCaseInsensitive(cat, L"CellPhone")) {
        return true;
    }
    if (ContainsCaseInsensitive(cat, L"Headphone") ||
        ContainsCaseInsensitive(cat, L"Earphone") ||
        ContainsCaseInsensitive(cat, L"Microphone") ||
        ContainsCaseInsensitive(cat, L"Speakerphone")) {
        return false;
    }
    return ContainsCaseInsensitive(cat, L"Phone");
}

[[nodiscard]] BluetoothDeviceCategory ClassifyAepCategoryStrings(
    const std::vector<std::wstring>& categories) noexcept {
    BluetoothDeviceCategory best = BluetoothDeviceCategory::Other;
    for (const std::wstring& cat : categories) {
        if (ContainsCaseInsensitive(cat, L"Input.Keyboard") ||
            ContainsCaseInsensitive(cat, L"Keyboard")) {
            return BluetoothDeviceCategory::Keyboard;
        }
        if (ContainsCaseInsensitive(cat, L"Input.Mouse") ||
            ContainsCaseInsensitive(cat, L"Mouse")) {
            return BluetoothDeviceCategory::Mouse;
        }
        if (IsPhoneCategoryToken(cat)) {
            best = MergeCategory(best, BluetoothDeviceCategory::Phone);
        } else if (ContainsCaseInsensitive(cat, L"Computer")) {
            best = MergeCategory(best, BluetoothDeviceCategory::Computer);
        } else if (ContainsCaseInsensitive(cat, L"Audio") ||
                   ContainsCaseInsensitive(cat, L"Multimedia") ||
                   ContainsCaseInsensitive(cat, L"Headset") ||
                   ContainsCaseInsensitive(cat, L"Headphone") ||
                   ContainsCaseInsensitive(cat, L"Speaker")) {
            best = MergeCategory(best, BluetoothDeviceCategory::Audio);
        } else if (ContainsCaseInsensitive(cat, L"Input") ||
                   ContainsCaseInsensitive(cat, L"Gaming")) {
            best = MergeCategory(best, BluetoothDeviceCategory::Input);
        }
    }
    return best;
}

[[nodiscard]] std::vector<winrt::hstring> BuildRequestedAepProperties() {
    return {
        winrt::hstring(kPropAepDeviceAddress),
        winrt::hstring(kPropAepIsConnected),
        winrt::hstring(kPropAepIsPaired),
        winrt::hstring(kPropAepCanPair),
        winrt::hstring(kPropAepContainerId),
        winrt::hstring(kPropAepCategory),
        winrt::hstring(kPropAepSignalStrength),
        winrt::hstring(kPropAepLeIsConnectable),
        winrt::hstring(kPropAepProtocolId),
        winrt::hstring(kPropItemNameDisplay),
        winrt::hstring(kPropAepLeAppearance),
        winrt::hstring(kPropAepLeAppearanceCat),
        winrt::hstring(kPropAepBtCodMajor),
        winrt::hstring(kPropAepBtCodMinor),
    };
}

[[nodiscard]] IVector<winrt::hstring> BuildRequestedAepPropertiesIterable() {
    return winrt::single_threaded_vector<winrt::hstring>(BuildRequestedAepProperties());
}

[[nodiscard]] IVector<winrt::hstring> BuildPairedMonitorAepPropertiesIterable() {
    // Minimal property set for passive paired-device monitoring: intentionally excludes
    // SignalStrength/RSSI so BLE signal jitter never triggers spurious callbacks.
    return winrt::single_threaded_vector<winrt::hstring>({
        winrt::hstring(kPropAepIsConnected),
        winrt::hstring(kPropAepIsPaired),
        winrt::hstring(kPropAepDeviceAddress),
        winrt::hstring(kPropAepContainerId),
        winrt::hstring(kPropItemNameDisplay),
    });
}

struct ParsedAepRecord {
    std::wstring aep_id;
    std::wstring name;
    uint64_t address = 0;
    GUID container_id = GUID_NULL;
    bool is_classic = false;
    bool is_ble = false;
    bool is_paired = false;
    bool can_pair = false;
    bool is_connected = false;
    std::optional<bool> le_is_connectable;
    BluetoothDeviceCategory category = BluetoothDeviceCategory::Other;
    int16_t rssi = -127;
};

[[nodiscard]] std::optional<ParsedAepRecord> ParseDeviceInformationAep(const DeviceInformation& di) {
    if (!di) {
        return std::nullopt;
    }

    ParsedAepRecord rec{};
    try {
        rec.aep_id = std::wstring(di.Id());
        rec.name = TrimWhitespace(di.Name());
    } catch (...) {
        return std::nullopt;
    }
    if (rec.aep_id.empty()) {
        return std::nullopt;
    }

    IMapView<winrt::hstring, IInspectable> props{nullptr};
    try {
        props = di.Properties();
    } catch (...) {
    }

    if (props) {
        const std::wstring display_name = TrimWhitespace(TryLookupString(props, kPropItemNameDisplay));
        if (!display_name.empty() &&
            (rec.name.empty() ||
             (ParseBluetoothMacAddress(rec.name) != 0 && ParseBluetoothMacAddress(display_name) == 0))) {
            rec.name = display_name;
        }
    }

    const GUID proto = TryLookupGuid(props, kPropAepProtocolId);
    if (::IsEqualGUID(proto, kClassicBtProtocolGuid)) {
        rec.is_classic = true;
    } else if (::IsEqualGUID(proto, kBleProtocolGuid)) {
        rec.is_ble = true;
    } else if (StartsWithCaseInsensitive(rec.aep_id, L"BluetoothLE#")) {
        rec.is_ble = true;
    } else if (StartsWithCaseInsensitive(rec.aep_id, L"Bluetooth#")) {
        rec.is_classic = true;
    }

    const std::wstring addr_str = TryLookupString(props, kPropAepDeviceAddress);
    rec.address = ParseBluetoothMacAddress(addr_str);
    if (rec.address == 0) {
        rec.address = TryExtractMacFromAepId(rec.aep_id);
    }

    rec.container_id = TryLookupGuid(props, kPropAepContainerId);

    if (auto paired_opt = TryLookupBool(props, kPropAepIsPaired)) {
        rec.is_paired = *paired_opt;
    } else {
        try {
            if (auto p = di.Pairing()) {
                rec.is_paired = p.IsPaired();
            }
        } catch (...) {
        }
    }

    if (auto can_pair_opt = TryLookupBool(props, kPropAepCanPair)) {
        rec.can_pair = *can_pair_opt;
    } else {
        try {
            if (auto p = di.Pairing()) {
                rec.can_pair = p.CanPair();
            }
        } catch (...) {
        }
        if (!rec.can_pair && rec.is_classic && !rec.is_paired) {
            rec.can_pair = true;
        }
    }

    if (auto conn_opt = TryLookupBool(props, kPropAepIsConnected)) {
        rec.is_connected = *conn_opt;
    }

    rec.le_is_connectable = TryLookupBool(props, kPropAepLeIsConnectable);

    if (auto rssi_opt = TryLookupInt32(props, kPropAepSignalStrength)) {
        const int32_t clamped = std::clamp<int32_t>(*rssi_opt, -127, 127);
        rec.rssi = static_cast<int16_t>(clamped);
    }

    // Category classification from CoD, BLE Appearance, and AEP Category strings
    if (auto cod_major = TryLookupInt32(props, kPropAepBtCodMajor)) {
        const uint32_t min_val = static_cast<uint32_t>(
            TryLookupInt32(props, kPropAepBtCodMinor).value_or(0));
        const uint32_t synth_cod =
            ((static_cast<uint32_t>(*cod_major) & 0x1Fu) << 8) | ((min_val & 0x3Fu) << 2);
        rec.category = MergeCategory(rec.category, ClassifyClassicCod(synth_cod));
    }

    if (auto raw_app = TryLookupInt32(props, kPropAepLeAppearance)) {
        const uint32_t uapp = static_cast<uint32_t>(*raw_app);
        rec.category = MergeCategory(
            rec.category,
            ClassifyBleAppearance((uapp >> 6) & 0x03FFu, uapp & 0x3Fu));
    } else if (auto app_cat = TryLookupInt32(props, kPropAepLeAppearanceCat)) {
        rec.category = MergeCategory(
            rec.category,
            ClassifyBleAppearance(static_cast<uint32_t>(*app_cat), 0u));
    }

    const auto cat_strings = TryLookupStrings(props, kPropAepCategory);
    if (!cat_strings.empty()) {
        rec.category = MergeCategory(rec.category, ClassifyAepCategoryStrings(cat_strings));
    }

    return rec;
}

struct ClassicWin32DeviceRecord {
    uint64_t address = 0;
    std::wstring name;
    bool is_connected = false;
    bool is_paired = false;
    BluetoothDeviceCategory category = BluetoothDeviceCategory::Other;
};

[[nodiscard]] std::vector<ClassicWin32DeviceRecord> QueryClassicWin32DevicesNonInquiry(
    const BluetoothDynamicApi& bth) noexcept {
    std::vector<ClassicWin32DeviceRecord> results;
    if (!bth.CanEnumerateDevices()) {
        return results;
    }

    std::vector<HANDLE> radio_handles;
    if (bth.CanEnumerateRadios()) {
        BLUETOOTH_FIND_RADIO_PARAMS rp{};
        rp.dwSize = sizeof(rp);
        HANDLE h_radio = nullptr;
        HBLUETOOTH_RADIO_FIND h_find = bth.FindFirstRadio(&rp, &h_radio);
        if (h_find != nullptr) {
            do {
                if (h_radio != nullptr) {
                    radio_handles.push_back(h_radio);
                }
                h_radio = nullptr;
            } while (bth.FindNextRadio(h_find, &h_radio) != FALSE);
            bth.FindRadioClose(h_find);
        }
    } else {
        radio_handles.push_back(nullptr);
    }

    for (HANDLE radio_h : radio_handles) {
        BLUETOOTH_DEVICE_SEARCH_PARAMS sp{};
        sp.dwSize = sizeof(sp);
        sp.fReturnAuthenticated = TRUE;
        sp.fReturnRemembered = TRUE;
        sp.fReturnUnknown = FALSE;
        sp.fReturnConnected = TRUE;
        sp.fIssueInquiry = FALSE;
        sp.cTimeoutMultiplier = 0;
        sp.hRadio = radio_h;

        BLUETOOTH_DEVICE_INFO info{};
        info.dwSize = sizeof(info);
        HBLUETOOTH_DEVICE_FIND find_dev = bth.FindFirstDevice(&sp, &info);
        if (find_dev != nullptr) {
            do {
                const uint64_t addr = info.Address.ullLong;
                if (addr != 0) {
                    ClassicWin32DeviceRecord rec{};
                    rec.address = addr;
                    rec.name = TrimWhitespace(info.szName);
                    rec.is_connected = (info.fConnected != FALSE);
                    rec.is_paired = (info.fAuthenticated != FALSE);
                    rec.category = ClassifyClassicCod(info.ulClassofDevice);
                    results.push_back(std::move(rec));
                }
                info = {};
                info.dwSize = sizeof(info);
            } while (bth.FindNextDevice(find_dev, &info) != FALSE);
            bth.FindDeviceClose(find_dev);
        }

        if (radio_h != nullptr) {
            ::CloseHandle(radio_h);
        }
    }

    return results;
}

[[nodiscard]] bool HasActiveWin32BluetoothRadio(const BluetoothDynamicApi& bth) noexcept {
    if (!bth.CanEnumerateRadios()) {
        return false;
    }
    BLUETOOTH_FIND_RADIO_PARAMS rp{};
    rp.dwSize = sizeof(rp);
    HANDLE h_radio = nullptr;
    HBLUETOOTH_RADIO_FIND h_find = bth.FindFirstRadio(&rp, &h_radio);
    if (h_find == nullptr) {
        return false;
    }
    if (h_radio != nullptr) {
        ::CloseHandle(h_radio);
    }
    bth.FindRadioClose(h_find);
    return true;
}

[[nodiscard]] std::wstring QueryLocalBluetoothRadioName(const BluetoothDynamicApi& bth) noexcept {
    if (!bth.CanEnumerateRadios() || bth.GetRadioInfo == nullptr) {
        return {};
    }
    BLUETOOTH_FIND_RADIO_PARAMS rp{};
    rp.dwSize = sizeof(rp);
    HANDLE h_radio = nullptr;
    HBLUETOOTH_RADIO_FIND h_find = bth.FindFirstRadio(&rp, &h_radio);
    if (h_find == nullptr) {
        return {};
    }

    std::wstring radio_name;
    do {
        if (h_radio != nullptr) {
            if (radio_name.empty()) {
                BLUETOOTH_RADIO_INFO info{};
                info.dwSize = sizeof(info);
                if (bth.GetRadioInfo(h_radio, &info) == ERROR_SUCCESS) {
                    info.szName[_countof(info.szName) - 1] = L'\0';
                    radio_name = TrimWhitespace(info.szName);
                }
            }
            ::CloseHandle(h_radio);
            h_radio = nullptr;
        }
    } while (radio_name.empty() && bth.FindNextRadio(h_find, &h_radio) != FALSE);

    bth.FindRadioClose(h_find);
    return radio_name;
}

[[nodiscard]] std::wstring QueryComputerHostnameFallback() noexcept {
    DWORD buf_len = 0;
    ::GetComputerNameExW(ComputerNameDnsHostname, nullptr, &buf_len);
    if (buf_len <= 1) {
        return {};
    }
    try {
        std::wstring host_name(static_cast<size_t>(buf_len), L'\0');
        DWORD out_len = buf_len;
        if (::GetComputerNameExW(ComputerNameDnsHostname, host_name.data(), &out_len) != FALSE &&
            out_len > 0) {
            host_name.resize(static_cast<size_t>(out_len));
            return TrimWhitespace(host_name);
        }
    } catch (...) {
    }
    return {};
}

[[nodiscard]] bool HasPresentBluetoothClassDevice() noexcept {
    constexpr wchar_t kBluetoothClassGuid[] = L"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}";
    constexpr ULONG kIdListFlags = CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT;
    ULONG list_chars = 0;
    const CONFIGRET sz_cr = ::CM_Get_Device_ID_List_SizeW(&list_chars, kBluetoothClassGuid, kIdListFlags);
    if (sz_cr != CR_SUCCESS || list_chars <= 1) {
        return false;
    }

    try {
        std::vector<wchar_t> id_buffer(static_cast<size_t>(list_chars) + 2, L'\0');
        if (::CM_Get_Device_ID_ListW(
                kBluetoothClassGuid,
                id_buffer.data(),
                list_chars,
                kIdListFlags) != CR_SUCCESS) {
            return false;
        }

        const wchar_t* cursor = id_buffer.data();
        while (*cursor != L'\0') {
            const std::wstring_view inst_id(cursor);
            cursor += inst_id.size() + 1;

            DEVINST dev_inst = 0;
            if (::CM_Locate_DevNodeW(
                    &dev_inst,
                    const_cast<DEVINSTID_W>(inst_id.data()),
                    CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
                continue;
            }

            ULONG dn_status = 0;
            ULONG dn_problem = 0;
            if (::CM_Get_DevNode_Status(&dn_status, &dn_problem, dev_inst, 0) == CR_SUCCESS &&
                (dn_status & DN_HAS_PROBLEM) == 0) {
                return true;
            }
        }
    } catch (...) {
    }
    return false;
}

void ConfigureLocalRadioDiscoverability(
    const BluetoothDynamicApi& bth,
    bool accept_incoming,
    bool discoverable) noexcept {
    const bool want_discovery = accept_incoming && discoverable;
    if (want_discovery) {
        if (bth.EnableIncomingConnections != nullptr) {
            (void)bth.EnableIncomingConnections(nullptr, TRUE);
        }
        if (bth.EnableDiscovery != nullptr) {
            (void)bth.EnableDiscovery(nullptr, TRUE);
        }
    } else {
        if (bth.EnableDiscovery != nullptr) {
            (void)bth.EnableDiscovery(nullptr, FALSE);
        }
        if (bth.EnableIncomingConnections != nullptr) {
            (void)bth.EnableIncomingConnections(nullptr, accept_incoming ? TRUE : FALSE);
        }
    }
}

struct ActiveBlePnpSnapshot {
    bool query_succeeded = false;
    std::vector<std::wstring> started_mac12s;
    std::vector<GUID> started_containers;

    [[nodiscard]] bool IsBleDeviceStarted(
        const std::vector<uint64_t>& ble_addresses,
        const GUID& container_id) const noexcept {
        if (!query_succeeded) {
            return true;
        }
        if (!IsNullGuid(container_id)) {
            for (const GUID& cid : started_containers) {
                if (::IsEqualGUID(cid, container_id)) {
                    return true;
                }
            }
        }
        for (uint64_t addr : ble_addresses) {
            if (addr == 0) {
                continue;
            }
            const std::wstring mac12 = FormatMac12HexUpper(addr);
            for (const std::wstring& s_mac : started_mac12s) {
                if (CompareCaseInsensitive(s_mac, mac12) == 0) {
                    return true;
                }
            }
        }
        return false;
    }
};

[[nodiscard]] ActiveBlePnpSnapshot QueryActiveBlePnpSnapshot() noexcept {
    ActiveBlePnpSnapshot snap{};
    constexpr ULONG kIdListFlags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG list_chars = 0;
    const CONFIGRET sz_cr = ::CM_Get_Device_ID_List_SizeW(&list_chars, L"BTHLE", kIdListFlags);
    if (sz_cr == CR_NO_SUCH_VALUE || (sz_cr == CR_SUCCESS && list_chars <= 1)) {
        snap.query_succeeded = true;
        return snap;
    }
    if (sz_cr != CR_SUCCESS) {
        return snap;
    }

    std::vector<wchar_t> id_buffer(static_cast<size_t>(list_chars) + 2, L'\0');
    if (::CM_Get_Device_ID_ListW(L"BTHLE", id_buffer.data(), list_chars, kIdListFlags) != CR_SUCCESS) {
        return snap;
    }
    snap.query_succeeded = true;

    const wchar_t* cursor = id_buffer.data();
    while (*cursor != L'\0') {
        const std::wstring_view inst_id(cursor);
        cursor += inst_id.size() + 1;

        DEVINST dev_inst = 0;
        if (::CM_Locate_DevNodeW(
                &dev_inst,
                const_cast<DEVINSTID_W>(inst_id.data()),
                CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
            continue;
        }

        ULONG dn_status = 0;
        ULONG dn_problem = 0;
        if (::CM_Get_DevNode_Status(&dn_status, &dn_problem, dev_inst, 0) != CR_SUCCESS ||
            (dn_status & DN_STARTED) == 0) {
            continue;
        }

        if (StartsWithCaseInsensitive(inst_id, L"BTHLE\\DEV_") && inst_id.size() >= 22) {
            snap.started_mac12s.emplace_back(inst_id.substr(10, 12));
        }

        GUID node_container = GUID_NULL;
        DEVPROPTYPE cid_type = 0;
        ULONG cid_size = sizeof(node_container);
        if (::CM_Get_DevNode_PropertyW(
                dev_inst,
                &kDevPkeyDeviceContainerId,
                &cid_type,
                reinterpret_cast<PBYTE>(&node_container),
                &cid_size,
                0) == CR_SUCCESS &&
            cid_type == DEVPROP_TYPE_GUID &&
            !IsNullGuid(node_container)) {
            snap.started_containers.push_back(node_container);
        }
    }
    return snap;
}

[[nodiscard]] std::wstring QueryDevNodeWideStringProperty(
    DEVINST dev_inst,
    const DEVPROPKEY& prop_key) noexcept {
    DEVPROPTYPE prop_type = 0;
    ULONG prop_size = 0;
    const CONFIGRET sz_cr = ::CM_Get_DevNode_PropertyW(
        dev_inst, &prop_key, &prop_type, nullptr, &prop_size, 0);
    if ((sz_cr != CR_BUFFER_SMALL && sz_cr != CR_SUCCESS) ||
        prop_type != DEVPROP_TYPE_STRING ||
        prop_size < sizeof(wchar_t) ||
        prop_size > 4096u) {
        return {};
    }
    std::wstring buf(prop_size / sizeof(wchar_t), L'\0');
    if (::CM_Get_DevNode_PropertyW(
            dev_inst,
            &prop_key,
            &prop_type,
            reinterpret_cast<PBYTE>(buf.data()),
            &prop_size,
            0) != CR_SUCCESS ||
        prop_type != DEVPROP_TYPE_STRING) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] std::wstring TrimWideCopy(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return std::wstring(s.substr(start, end - start));
}

[[nodiscard]] bool ContainsAsciiWordCaseInsensitive(
    std::wstring_view haystack,
    std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        const bool left_ok = (i == 0) || !std::iswalnum(haystack[i - 1]);
        const bool right_ok =
            (i + needle.size() == haystack.size()) || !std::iswalnum(haystack[i + needle.size()]);
        if (left_ok && right_ok) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] BluetoothBatteryRole InferBatteryRoleFromLabel(
    std::wstring_view raw_label,
    std::wstring& out_custom_label,
    bool allow_custom_fallback) {
    out_custom_label.clear();
    const std::wstring trimmed = TrimWideCopy(raw_label);
    if (trimmed.empty()) {
        return BluetoothBatteryRole::Primary;
    }

    if (ContainsAsciiWordCaseInsensitive(trimmed, L"left") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"l") ||
        trimmed.find(L"左") != std::wstring::npos) {
        return BluetoothBatteryRole::Left;
    }
    if (ContainsAsciiWordCaseInsensitive(trimmed, L"right") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"r") ||
        trimmed.find(L"右") != std::wstring::npos) {
        return BluetoothBatteryRole::Right;
    }
    if (ContainsAsciiWordCaseInsensitive(trimmed, L"case") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"cradle") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"dock") ||
        trimmed.find(L"充电仓") != std::wstring::npos ||
        trimmed.find(L"充电盒") != std::wstring::npos ||
        trimmed.find(L"电池仓") != std::wstring::npos) {
        return BluetoothBatteryRole::Case;
    }
    if (ContainsAsciiWordCaseInsensitive(trimmed, L"main") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"primary") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"central")) {
        return BluetoothBatteryRole::Primary;
    }
    if (ContainsAsciiWordCaseInsensitive(trimmed, L"supplementary") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"secondary") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"peripheral") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"external") ||
        ContainsAsciiWordCaseInsensitive(trimmed, L"aux")) {
        return BluetoothBatteryRole::Supplementary;
    }
    if (ContainsAsciiWordCaseInsensitive(trimmed, L"internal")) {
        return BluetoothBatteryRole::Internal;
    }

    if (allow_custom_fallback) {
        out_custom_label = (trimmed.size() > 24u) ? trimmed.substr(0, 24u) : trimmed;
        return BluetoothBatteryRole::Custom;
    }
    return BluetoothBatteryRole::Primary;
}

[[nodiscard]] std::optional<BluetoothBatteryRole> InferBatteryRoleFromPresentationFormat(
    uint8_t ns,
    uint16_t desc,
    std::wstring& out_custom_label) {
    out_custom_label.clear();
    if (ns != 0x01u || desc == 0x0000u) {
        return std::nullopt;
    }
    switch (desc) {
        case 0x010Du: // Bluetooth SIG GATT Namespace Description: Left
            return BluetoothBatteryRole::Left;
        case 0x010Eu: // Bluetooth SIG GATT Namespace Description: Right
            return BluetoothBatteryRole::Right;
        case 0x0106u: // Main
            return BluetoothBatteryRole::Primary;
        case 0x0107u: // Supplementary
        case 0x0110u: // External
            return BluetoothBatteryRole::Supplementary;
        case 0x010Fu: // Internal
            return BluetoothBatteryRole::Internal;
        default:
            if (desc >= 0x0001u && desc <= 0x000Fu) {
                out_custom_label = std::format(L"#{}", desc);
                return BluetoothBatteryRole::Custom;
            }
            return std::nullopt;
    }
}

[[nodiscard]] constexpr int BatteryRoleSortRank(BluetoothBatteryRole role) noexcept {
    switch (role) {
        case BluetoothBatteryRole::Left:          return 0;
        case BluetoothBatteryRole::Right:         return 1;
        case BluetoothBatteryRole::Case:          return 2;
        case BluetoothBatteryRole::Primary:       return 3;
        case BluetoothBatteryRole::Internal:      return 4;
        case BluetoothBatteryRole::Supplementary: return 5;
        case BluetoothBatteryRole::Custom:        return 6;
        default:                                  return 7;
    }
}

void NormalizeAndSortBatteries(std::vector<BluetoothBatteryReading>& list) {
    for (auto& b : list) {
        b.percent = (std::min)(uint8_t{100}, b.percent);
    }
    if (list.size() == 1 &&
        list[0].role == BluetoothBatteryRole::Custom &&
        (list[0].custom_label == L"#1" || list[0].custom_label.empty())) {
        list[0].role = BluetoothBatteryRole::Primary;
        list[0].custom_label.clear();
    }
    std::stable_sort(
        list.begin(),
        list.end(),
        [](const BluetoothBatteryReading& a, const BluetoothBatteryReading& b) {
            const int ra = BatteryRoleSortRank(a.role);
            const int rb = BatteryRoleSortRank(b.role);
            if (ra != rb) {
                return ra < rb;
            }
            return a.custom_label < b.custom_label;
        });
}

void SyncEntryBatterySummary(BluetoothDeviceEntry& entry) {
    NormalizeAndSortBatteries(entry.batteries);
    entry.battery_percent = entry.ResolveSummaryBatteryPercent();
}

void PopulatePnpBatteryLevels(
    std::vector<BluetoothDeviceEntry>& devices,
    const std::vector<uint8_t>* query_mask = nullptr) noexcept {
    struct PnpBatteryCandidate {
        BluetoothBatteryReading reading{};
        uint64_t updated_ft = 0;
        std::wstring dedup_key;
    };
    struct ConnectedPairedTarget {
        size_t index = 0;
        std::wstring mac12;
        std::vector<PnpBatteryCandidate> candidates;
    };
    std::vector<ConnectedPairedTarget> paired_targets;
    for (size_t i = 0; i < devices.size(); ++i) {
        if (query_mask != nullptr && (i >= query_mask->size() || (*query_mask)[i] == 0)) {
            continue;
        }
        if (devices[i].is_paired && devices[i].is_connected) {
            ConnectedPairedTarget t{};
            t.index = i;
            if (devices[i].address != 0) {
                t.mac12 = FormatMac12HexUpper(devices[i].address);
            }
            paired_targets.push_back(std::move(t));
        }
    }
    if (paired_targets.empty()) {
        return;
    }

    constexpr std::array<const wchar_t*, 6> kBtEnumerators = {
        L"BTH",
        L"BTHENUM",
        L"BTHHFENUM",
        L"BTHLE",
        L"BTHLEDEVICE",
        L"HID",
    };
    constexpr ULONG kIdListFlags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    std::vector<wchar_t> id_buffer;

    for (const wchar_t* enumerator : kBtEnumerators) {
        ULONG list_chars = 0;
        if (::CM_Get_Device_ID_List_SizeW(&list_chars, enumerator, kIdListFlags) != CR_SUCCESS ||
            list_chars <= 1) {
            continue;
        }

        id_buffer.assign(static_cast<size_t>(list_chars) + 2, L'\0');
        if (::CM_Get_Device_ID_ListW(
                enumerator,
                id_buffer.data(),
                list_chars,
                kIdListFlags) != CR_SUCCESS) {
            continue;
        }

        const wchar_t* cursor = id_buffer.data();
        while (*cursor != L'\0') {
            const std::wstring_view inst_id(cursor);
            cursor += inst_id.size() + 1;

            DEVINST dev_inst = 0;
            if (::CM_Locate_DevNodeW(
                    &dev_inst,
                    const_cast<DEVINSTID_W>(inst_id.data()),
                    CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
                continue;
            }

            ULONG dn_status = 0;
            ULONG dn_problem = 0;
            if (::CM_Get_DevNode_Status(&dn_status, &dn_problem, dev_inst, 0) != CR_SUCCESS ||
                (dn_status & DN_STARTED) == 0) {
                continue;
            }

            DEVPROPTYPE prop_type = 0;
            BYTE battery_val = 0xFFu;
            ULONG prop_size = sizeof(battery_val);
            if (::CM_Get_DevNode_PropertyW(
                    dev_inst,
                    &kDevPkeyBluetoothBattery,
                    &prop_type,
                    &battery_val,
                    &prop_size,
                    0) != CR_SUCCESS ||
                prop_type != DEVPROP_TYPE_BYTE ||
                battery_val > 100u) {
                continue;
            }

            uint64_t updated_ft = 0;
            {
                DEVPROPTYPE ft_type = 0;
                FILETIME ft{};
                ULONG ft_size = sizeof(ft);
                if (::CM_Get_DevNode_PropertyW(
                        dev_inst,
                        &kDevPkeyBluetoothBatteryUpdated,
                        &ft_type,
                        reinterpret_cast<PBYTE>(&ft),
                        &ft_size,
                        0) == CR_SUCCESS &&
                    ft_type == DEVPROP_TYPE_FILETIME &&
                    ft_size == sizeof(ft)) {
                    updated_ft = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
                                 static_cast<uint64_t>(ft.dwLowDateTime);
                }
            }

            const std::wstring node_friendly =
                QueryDevNodeWideStringProperty(dev_inst, kDevPkeyDeviceFriendlyName);

            GUID node_container = GUID_NULL;
            DEVPROPTYPE cid_type = 0;
            ULONG cid_size = sizeof(node_container);
            if (::CM_Get_DevNode_PropertyW(
                    dev_inst,
                    &kDevPkeyDeviceContainerId,
                    &cid_type,
                    reinterpret_cast<PBYTE>(&node_container),
                    &cid_size,
                    0) != CR_SUCCESS ||
                cid_type != DEVPROP_TYPE_GUID) {
                node_container = GUID_NULL;
            }

            const bool is_ble_bas_node =
                ContainsCaseInsensitive(inst_id, L"0000180f-0000-1000-8000-00805f9b34fb");

            for (auto& target : paired_targets) {
                BluetoothDeviceEntry& entry = devices[target.index];
                bool matched = false;
                if (!IsNullGuid(node_container) && !IsNullGuid(entry.container_id) &&
                    ::IsEqualGUID(node_container, entry.container_id)) {
                    matched = true;
                } else if (!target.mac12.empty() && ContainsCaseInsensitive(inst_id, target.mac12)) {
                    matched = true;
                }

                if (!matched) {
                    continue;
                }

                // Only infer Left/Right/Case from DevNode friendly name when that hint is not
                // already part of the base device name (avoids false positives on device names).
                BluetoothBatteryRole role = BluetoothBatteryRole::Primary;
                std::wstring custom_label;
                if (!node_friendly.empty()) {
                    std::wstring dummy_base;
                    const BluetoothBatteryRole base_role =
                        InferBatteryRoleFromLabel(entry.name, dummy_base, false);
                    const BluetoothBatteryRole node_role =
                        InferBatteryRoleFromLabel(node_friendly, custom_label, false);
                    if (node_role != BluetoothBatteryRole::Primary && node_role != base_role) {
                        role = node_role;
                    }
                }

                PnpBatteryCandidate cand{};
                cand.reading.role = role;
                cand.reading.percent = static_cast<uint8_t>(battery_val);
                cand.reading.charging = BluetoothChargingState::Unknown;
                cand.reading.custom_label = std::move(custom_label);
                cand.updated_ft = updated_ft;
                // Distinct BAS 0x180F DevNodes keep unique instance IDs when unnamed;
                // otherwise collapse duplicate Primary nodes by role.
                if (role == BluetoothBatteryRole::Primary && is_ble_bas_node) {
                    cand.dedup_key = std::wstring(L"BAS:") + std::wstring(inst_id);
                } else {
                    cand.dedup_key = std::format(L"ROLE:{}", static_cast<unsigned>(role));
                }

                bool replaced = false;
                for (auto& existing : target.candidates) {
                    if (existing.dedup_key == cand.dedup_key) {
                        if (cand.updated_ft >= existing.updated_ft) {
                            existing = std::move(cand);
                        }
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    target.candidates.push_back(std::move(cand));
                }
            }
        }
    }

    for (auto& target : paired_targets) {
        if (target.candidates.empty()) {
            continue;
        }
        BluetoothDeviceEntry& entry = devices[target.index];
        // If we have distinct BAS nodes plus a generic Primary HFP/BTH node, keep the BAS nodes
        // when there are >= 2 distinct BAS nodes, otherwise keep distinct roles.
        size_t bas_count = 0;
        for (const auto& c : target.candidates) {
            if (c.dedup_key.rfind(L"BAS:", 0) == 0) {
                ++bas_count;
            }
        }
        std::vector<BluetoothBatteryReading> readings;
        if (bas_count >= 2) {
            uint32_t unnamed_idx = 1;
            for (auto& c : target.candidates) {
                if (c.dedup_key.rfind(L"BAS:", 0) != 0) {
                    continue;
                }
                if (c.reading.role == BluetoothBatteryRole::Primary) {
                    c.reading.role = BluetoothBatteryRole::Custom;
                    c.reading.custom_label = std::format(L"#{}", unnamed_idx++);
                }
                readings.push_back(std::move(c.reading));
            }
        } else {
            for (auto& c : target.candidates) {
                readings.push_back(std::move(c.reading));
            }
            // Collapse multiple unnamed Primary candidates (e.g. 1 BAS + 1 HFP) into a single Primary.
            if (readings.size() > 1) {
                bool all_primary = true;
                for (const auto& r : readings) {
                    if (r.role != BluetoothBatteryRole::Primary) {
                        all_primary = false;
                        break;
                    }
                }
                if (all_primary) {
                    const auto best_it = std::max_element(
                        target.candidates.begin(),
                        target.candidates.end(),
                        [](const PnpBatteryCandidate& a, const PnpBatteryCandidate& b) {
                            return a.updated_ft < b.updated_ft;
                        });
                    readings.clear();
                    if (best_it != target.candidates.end()) {
                        readings.push_back(best_it->reading);
                    }
                }
            }
        }

        if (!readings.empty()) {
            entry.batteries = std::move(readings);
            SyncEntryBatterySummary(entry);
        }
    }
}

[[nodiscard]] uint64_t TryExtractMacFromBthInstanceId(std::wstring_view inst_id) noexcept {
    const size_t last_sep = inst_id.rfind(L'\\');
    const std::wstring_view tail =
        (last_sep == std::wstring_view::npos) ? inst_id : inst_id.substr(last_sep + 1);

    size_t pos = 0;
    while (pos < tail.size()) {
        while (pos < tail.size() && (tail[pos] == L'&' || tail[pos] == L'_')) {
            ++pos;
        }
        size_t end = pos;
        while (end < tail.size() && tail[end] != L'&' && tail[end] != L'_') {
            ++end;
        }
        if (end - pos == 12) {
            const uint64_t mac = ParseBluetoothMacAddress(tail.substr(pos, 12));
            if (mac != 0) {
                return mac;
            }
        }
        pos = end;
    }
    return 0;
}

[[nodiscard]] std::optional<uint32_t> TryParseComPortNumber(std::wstring_view port) noexcept {
    if (!StartsWithCaseInsensitive(port, L"COM") || port.size() <= 3) {
        return std::nullopt;
    }
    uint32_t value = 0;
    for (size_t i = 3; i < port.size(); ++i) {
        const wchar_t ch = port[i];
        if (ch < L'0' || ch > L'9') {
            return std::nullopt;
        }
        if (value > 999999u) {
            return std::nullopt;
        }
        value = value * 10u + static_cast<uint32_t>(ch - L'0');
    }
    return value;
}

void PopulateBluetoothComPorts(std::vector<BluetoothDeviceEntry>& entries) noexcept {
    struct PairedTarget {
        size_t index = 0;
        std::wstring mac12;
    };
    std::vector<PairedTarget> paired_targets;
    for (size_t i = 0; i < entries.size(); ++i) {
        entries[i].com_ports.clear();
        if (entries[i].is_paired) {
            PairedTarget t{};
            t.index = i;
            if (entries[i].address != 0) {
                t.mac12 = FormatMac12HexUpper(entries[i].address);
            }
            paired_targets.push_back(std::move(t));
        }
    }
    if (paired_targets.empty()) {
        return;
    }

    constexpr wchar_t kPortsClassGuid[] = L"{4d36e978-e325-11ce-bfc1-08002be10318}";
    constexpr ULONG kIdListFlags = CM_GETIDLIST_FILTER_CLASS | CM_GETIDLIST_FILTER_PRESENT;
    ULONG list_chars = 0;
    if (::CM_Get_Device_ID_List_SizeW(&list_chars, kPortsClassGuid, kIdListFlags) != CR_SUCCESS ||
        list_chars <= 1) {
        return;
    }

    std::vector<wchar_t> id_buffer;
    try {
        id_buffer.assign(static_cast<size_t>(list_chars) + 2, L'\0');
    } catch (...) {
        return;
    }

    if (::CM_Get_Device_ID_ListW(
            kPortsClassGuid,
            id_buffer.data(),
            list_chars,
            kIdListFlags) != CR_SUCCESS) {
        return;
    }

    const wchar_t* cursor = id_buffer.data();
    while (*cursor != L'\0') {
        const std::wstring_view inst_id(cursor);
        cursor += inst_id.size() + 1;

        if (!StartsWithCaseInsensitive(inst_id, L"BTHENUM\\")) {
            continue;
        }

        DEVINST dev_inst = 0;
        if (::CM_Locate_DevNodeW(
                &dev_inst,
                const_cast<DEVINSTID_W>(inst_id.data()),
                CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
            continue;
        }

        HKEY hkey = nullptr;
        if (::CM_Open_DevNode_Key(
                dev_inst,
                KEY_READ,
                0,
                RegDisposition_OpenExisting,
                &hkey,
                CM_REGISTRY_HARDWARE) != CR_SUCCESS ||
            hkey == nullptr) {
            continue;
        }

        wchar_t port_buf[64]{};
        DWORD reg_type = 0;
        DWORD reg_bytes = sizeof(port_buf) - sizeof(wchar_t);
        const LSTATUS reg_st = ::RegQueryValueExW(
            hkey,
            L"PortName",
            nullptr,
            &reg_type,
            reinterpret_cast<LPBYTE>(port_buf),
            &reg_bytes);
        ::RegCloseKey(hkey);

        if (reg_st != ERROR_SUCCESS || (reg_type != REG_SZ && reg_type != REG_EXPAND_SZ)) {
            continue;
        }
        port_buf[_countof(port_buf) - 1] = L'\0';
        const std::wstring port_name = TrimWhitespace(port_buf);
        if (port_name.empty()) {
            continue;
        }

        GUID node_container = GUID_NULL;
        DEVPROPTYPE cid_type = 0;
        ULONG cid_size = sizeof(node_container);
        if (::CM_Get_DevNode_PropertyW(
                dev_inst,
                &kDevPkeyDeviceContainerId,
                &cid_type,
                reinterpret_cast<PBYTE>(&node_container),
                &cid_size,
                0) != CR_SUCCESS ||
            cid_type != DEVPROP_TYPE_GUID) {
            node_container = GUID_NULL;
        }

        const uint64_t inst_mac = TryExtractMacFromBthInstanceId(inst_id);

        for (const auto& target : paired_targets) {
            BluetoothDeviceEntry& entry = entries[target.index];
            bool matched = false;
            if (!IsNullGuid(node_container) && !IsNullGuid(entry.container_id) &&
                ::IsEqualGUID(node_container, entry.container_id)) {
                matched = true;
            } else if (inst_mac != 0 && entry.address != 0 && entry.address == inst_mac) {
                matched = true;
            } else if (!target.mac12.empty() && ContainsCaseInsensitive(inst_id, target.mac12)) {
                matched = true;
            }

            if (matched) {
                const bool exists = std::any_of(
                    entry.com_ports.begin(),
                    entry.com_ports.end(),
                    [&](const std::wstring& existing) {
                        return CompareCaseInsensitive(existing, port_name) == 0;
                    });
                if (!exists) {
                    try {
                        entry.com_ports.push_back(port_name);
                    } catch (...) {
                    }
                }
            }
        }
    }

    for (const auto& target : paired_targets) {
        auto& ports = entries[target.index].com_ports;
        if (ports.size() > 1) {
            std::sort(ports.begin(), ports.end(), [](const std::wstring& a, const std::wstring& b) {
                const auto num_a = TryParseComPortNumber(a);
                const auto num_b = TryParseComPortNumber(b);
                if (num_a.has_value() && num_b.has_value() && *num_a != *num_b) {
                    return *num_a < *num_b;
                }
                return CompareCaseInsensitive(a, b) < 0;
            });
        }
    }
}

[[nodiscard]] bool HasBleAepForDevice(const BluetoothDeviceEntry& d) noexcept {
    if (d.is_ble_only) {
        return true;
    }
    for (const std::wstring& aep_id : d.all_aep_ids) {
        if (StartsWithCaseInsensitive(aep_id, L"BluetoothLE#")) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::vector<BluetoothBatteryReading> QueryBleGattBatteriesCached(
    uint64_t address,
    const std::unordered_map<uint64_t, BluetoothLEDevice>& active_ble_devices) noexcept {
    if (address == 0) {
        return {};
    }

    BluetoothLEDevice ble_dev{nullptr};
    bool opened_temp = false;
    std::vector<BluetoothBatteryReading> results;

    try {
        auto existing_it = active_ble_devices.find(address);
        if (existing_it != active_ble_devices.end() && existing_it->second) {
            ble_dev = existing_it->second;
        } else {
            ble_dev = BluetoothLEDevice::FromBluetoothAddressAsync(address).get();
            opened_temp = true;
        }
        if (!ble_dev) {
            return {};
        }

        // Strictly BluetoothCacheMode::Cached: never initiate over-the-air GATT links for battery
        auto svc_res = ble_dev.GetGattServicesForUuidAsync(
            GattServiceUuids::Battery(), BluetoothCacheMode::Cached).get();
        if (svc_res && svc_res.Status() == GattCommunicationStatus::Success) {
            if (const auto services = svc_res.Services()) {
                for (const auto& svc : services) {
                    if (!svc) {
                        continue;
                    }

                    // Standard BAS v1.1 Battery Level Status (0x2BED): charging & power flags
                    BluetoothChargingState svc_charging = BluetoothChargingState::Unknown;
                    std::optional<uint8_t> status_level_fallback;
                    try {
                        auto st_res = svc.GetCharacteristicsForUuidAsync(
                            kGattBatteryLevelStatusUuid, BluetoothCacheMode::Cached).get();
                        if (st_res && st_res.Status() == GattCommunicationStatus::Success) {
                            if (const auto st_chars = st_res.Characteristics()) {
                                for (const auto& st_chr : st_chars) {
                                    if (!st_chr) {
                                        continue;
                                    }
                                    auto rd = st_chr.ReadValueAsync(BluetoothCacheMode::Cached).get();
                                    if (rd && rd.Status() == GattCommunicationStatus::Success) {
                                        const auto buf = rd.Value();
                                        if (buf && buf.Length() >= 3u) {
                                            auto reader = DataReader::FromBuffer(buf);
                                            const uint8_t flags = reader.ReadByte();
                                            const uint8_t ps_lo = reader.ReadByte();
                                            const uint8_t ps_hi = reader.ReadByte();
                                            const uint16_t power_state =
                                                static_cast<uint16_t>(ps_lo) |
                                                (static_cast<uint16_t>(ps_hi) << 8);
                                            const uint8_t wired = (power_state >> 2) & 0x03u;
                                            const uint8_t wireless = (power_state >> 4) & 0x03u;
                                            const uint8_t charge_state = (power_state >> 6) & 0x03u;
                                            const bool ext_power = (wired == 1u) || (wireless == 1u);
                                            if (charge_state == 1u) {
                                                svc_charging = BluetoothChargingState::Charging;
                                            } else if (charge_state == 2u || charge_state == 3u) {
                                                svc_charging = ext_power
                                                    ? BluetoothChargingState::Full
                                                    : BluetoothChargingState::NotCharging;
                                            }
                                            // Optional fields: bit 0 = Identifier (2B), bit 1 = Battery Level (1B)
                                            uint32_t need_bytes = 3u;
                                            if ((flags & 0x01u) != 0) {
                                                need_bytes += 2u;
                                            }
                                            if ((flags & 0x02u) != 0 && buf.Length() >= need_bytes + 1u) {
                                                if ((flags & 0x01u) != 0) {
                                                    (void)reader.ReadByte();
                                                    (void)reader.ReadByte();
                                                }
                                                const uint8_t st_pct = reader.ReadByte();
                                                if (st_pct <= 100u) {
                                                    status_level_fallback = st_pct;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }

                    bool added_in_service = false;
                    auto chr_res = svc.GetCharacteristicsForUuidAsync(
                        GattCharacteristicUuids::BatteryLevel(), BluetoothCacheMode::Cached).get();
                    if (chr_res && chr_res.Status() == GattCommunicationStatus::Success) {
                        if (const auto chars = chr_res.Characteristics()) {
                            for (const auto& chr : chars) {
                                if (!chr) {
                                    continue;
                                }
                                auto read_res = chr.ReadValueAsync(BluetoothCacheMode::Cached).get();
                                if (!read_res || read_res.Status() != GattCommunicationStatus::Success) {
                                    continue;
                                }
                                const auto buf = read_res.Value();
                                if (!buf || buf.Length() < 1u) {
                                    continue;
                                }
                                auto reader = DataReader::FromBuffer(buf);
                                const uint8_t pct = reader.ReadByte();
                                if (pct > 100u) {
                                    continue;
                                }

                                BluetoothBatteryReading reading{};
                                reading.percent = pct;
                                reading.charging =
                                    (svc_charging == BluetoothChargingState::Full && pct < 100u)
                                        ? BluetoothChargingState::NotCharging
                                        : svc_charging;

                                // 1. Try Characteristic User Description (0x2901)
                                bool role_resolved = false;
                                try {
                                    const std::wstring udesc(chr.UserDescription());
                                    if (!TrimWideCopy(udesc).empty()) {
                                        reading.role = InferBatteryRoleFromLabel(
                                            udesc, reading.custom_label, true);
                                        role_resolved = true;
                                    }
                                } catch (...) {
                                }

                                // 2. Fallback to Characteristic Presentation Format (0x2904)
                                if (!role_resolved) {
                                    try {
                                        if (const auto fmts = chr.PresentationFormats()) {
                                            for (const auto& fmt : fmts) {
                                                if (!fmt) {
                                                    continue;
                                                }
                                                if (auto role = InferBatteryRoleFromPresentationFormat(
                                                        fmt.Namespace(),
                                                        fmt.Description(),
                                                        reading.custom_label)) {
                                                    reading.role = *role;
                                                    role_resolved = true;
                                                    break;
                                                }
                                            }
                                        }
                                    } catch (...) {
                                    }
                                }

                                results.push_back(std::move(reading));
                                added_in_service = true;
                            }
                        }
                    }

                    if (!added_in_service && status_level_fallback.has_value()) {
                        BluetoothBatteryReading reading{};
                        reading.role = BluetoothBatteryRole::Primary;
                        reading.percent = *status_level_fallback;
                        reading.charging = svc_charging;
                        results.push_back(std::move(reading));
                    }
                }
            }
        }
    } catch (...) {
    }

    if (opened_temp && ble_dev) {
        try {
            ble_dev.Close();
        } catch (...) {
        }
    }

    // If multiple unnamed Primary batteries were discovered across BAS instances,
    // preserve them as #1, #2, ... instead of losing instances.
    if (results.size() > 1) {
        size_t primary_count = 0;
        for (const auto& r : results) {
            if (r.role == BluetoothBatteryRole::Primary) {
                ++primary_count;
            }
        }
        if (primary_count > 1) {
            uint32_t idx = 1;
            for (auto& r : results) {
                if (r.role == BluetoothBatteryRole::Primary) {
                    r.role = BluetoothBatteryRole::Custom;
                    r.custom_label = std::format(L"#{}", idx++);
                }
            }
        }
    }

    NormalizeAndSortBatteries(results);
    return results;
}

[[nodiscard]] GUID QueryAudioEndpointContainerId(IMMDevice* endpoint) noexcept;

[[nodiscard]] std::wstring QueryAudioEndpointInstanceId(IMMDevice* endpoint) noexcept {
    if (endpoint == nullptr) {
        return {};
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(endpoint->OpenPropertyStore(STGM_READ, &store)) || !store) {
        return {};
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    std::wstring result;
    if (SUCCEEDED(store->GetValue(kPkeyDeviceInstanceId, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
            result = pv.pwszVal;
        }
        (void)::PropVariantClear(&pv);
    }
    return result;
}

void PopulateBluetoothAudioProfiles(std::vector<BluetoothDeviceEntry>& devices) noexcept {
    bool any_connected = false;
    for (BluetoothDeviceEntry& d : devices) {
        d.audio_profiles = BluetoothAudioProfileFlags::None;
        if (d.is_paired && d.is_connected && !IsNullGuid(d.container_id)) {
            any_connected = true;
        }
    }
    if (!any_connected) {
        return;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return;
    }

    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &collection)) || !collection) {
        return;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count)) || count == 0) {
        return;
    }

    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }

        const GUID ep_cid = QueryAudioEndpointContainerId(dev.Get());
        if (IsNullGuid(ep_cid)) {
            continue;
        }

        BluetoothDeviceEntry* matched = nullptr;
        for (BluetoothDeviceEntry& entry : devices) {
            if (entry.is_paired && entry.is_connected &&
                !IsNullGuid(entry.container_id) &&
                ::IsEqualGUID(entry.container_id, ep_cid)) {
                matched = &entry;
                break;
            }
        }
        if (matched == nullptr) {
            continue;
        }

        EDataFlow flow = eRender;
        {
            ComPtr<IMMEndpoint> ep;
            if (SUCCEEDED(dev.As(&ep)) && ep) {
                (void)ep->GetDataFlow(&flow);
            }
        }

        BluetoothAudioProfileFlags ep_flags = BluetoothAudioProfileFlags::None;
        const std::wstring ep_inst_id = QueryAudioEndpointInstanceId(dev.Get());
        if (!ep_inst_id.empty()) {
            DEVINST ep_node = 0;
            if (::CM_Locate_DevNodeW(
                    &ep_node,
                    const_cast<DEVINSTID_W>(ep_inst_id.c_str()),
                    CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
                DEVINST parent_node = 0;
                if (::CM_Get_Parent(&parent_node, ep_node, 0) == CR_SUCCESS) {
                    const std::wstring parent_svc =
                        QueryDevNodeWideStringProperty(parent_node, kDevPkeyDeviceService);
                    const std::wstring parent_enum =
                        QueryDevNodeWideStringProperty(parent_node, kDevPkeyDeviceEnumeratorName);
                    wchar_t parent_id_buf[512]{};
                    std::wstring_view parent_id;
                    if (::CM_Get_Device_IDW(parent_node, parent_id_buf, 512, 0) == CR_SUCCESS) {
                        parent_id = parent_id_buf;
                    }

                    if (ContainsCaseInsensitive(parent_svc, L"BthLE") ||
                        ContainsCaseInsensitive(parent_svc, L"LEAudio") ||
                        ContainsCaseInsensitive(parent_enum, L"BTHLE") ||
                        ContainsCaseInsensitive(parent_id, L"0000184e") ||
                        ContainsCaseInsensitive(parent_id, L"00001850") ||
                        ContainsCaseInsensitive(parent_id, L"00001855")) {
                        ep_flags |= BluetoothAudioProfileFlags::LeAudio;
                        ep_flags |= (flow == eCapture)
                            ? BluetoothAudioProfileFlags::Voice
                            : BluetoothAudioProfileFlags::Music;
                    } else if (ContainsCaseInsensitive(parent_svc, L"BthA2dp") ||
                               ContainsCaseInsensitive(parent_id, L"0000110b") ||
                               ContainsCaseInsensitive(parent_id, L"0000110a")) {
                        ep_flags |= BluetoothAudioProfileFlags::Music;
                    } else if (ContainsCaseInsensitive(parent_svc, L"BthHFAud") ||
                               ContainsCaseInsensitive(parent_enum, L"BTHHFENUM") ||
                               ContainsCaseInsensitive(parent_id, L"0000111e") ||
                               ContainsCaseInsensitive(parent_id, L"00001108")) {
                        ep_flags |= BluetoothAudioProfileFlags::Voice;
                    }
                }
            }
        }

        if (ep_flags == BluetoothAudioProfileFlags::None) {
            ep_flags |= (flow == eCapture)
                ? BluetoothAudioProfileFlags::Voice
                : BluetoothAudioProfileFlags::Music;
        }
        matched->audio_profiles |= ep_flags;
    }
}

[[nodiscard]] GUID QueryAudioEndpointContainerId(IMMDevice* endpoint) noexcept {
    if (endpoint == nullptr) {
        return GUID_NULL;
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(endpoint->OpenPropertyStore(STGM_READ, &store)) || !store) {
        return GUID_NULL;
    }
    PROPVARIANT pv{};
    ::PropVariantInit(&pv);
    GUID result = GUID_NULL;
    if (SUCCEEDED(store->GetValue(kPkeyDeviceContainerId, &pv))) {
        if (pv.vt == VT_CLSID && pv.puuid != nullptr) {
            result = *pv.puuid;
        } else if (pv.vt == VT_LPWSTR && pv.pwszVal != nullptr) {
            (void)::CLSIDFromString(pv.pwszVal, &result);
        }
        (void)::PropVariantClear(&pv);
    }
    return result;
}

[[nodiscard]] bool ControlBluetoothAudioTopology(
    const GUID& target_container_id,
    uint64_t target_address,
    bool connect) noexcept {
    const bool has_cid = !IsNullGuid(target_container_id);
    const std::wstring mac12 = (target_address != 0) ? FormatMac12HexUpper(target_address) : std::wstring{};
    if (!has_cid && mac12.empty()) {
        return false;
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return false;
    }

    ComPtr<IMMDeviceCollection> collection;
    const DWORD state_mask =
        DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED | DEVICE_STATE_NOTPRESENT;
    if (FAILED(enumerator->EnumAudioEndpoints(eAll, state_mask, &collection)) || !collection) {
        return false;
    }

    UINT endpoint_count = 0;
    if (FAILED(collection->GetCount(&endpoint_count)) || endpoint_count == 0) {
        return false;
    }

    bool any_sent = false;
    for (UINT i = 0; i < endpoint_count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) {
            continue;
        }

        bool matched_by_cid = false;
        if (has_cid) {
            const GUID ep_cid = QueryAudioEndpointContainerId(dev.Get());
            if (!IsNullGuid(ep_cid) && ::IsEqualGUID(ep_cid, target_container_id)) {
                matched_by_cid = true;
            }
        }

        ComPtr<IDeviceTopology> dev_topo;
        if (FAILED(dev->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr, &dev_topo)) ||
            !dev_topo) {
            continue;
        }

        UINT connector_count = 0;
        if (FAILED(dev_topo->GetConnectorCount(&connector_count))) {
            continue;
        }

        for (UINT c = 0; c < connector_count; ++c) {
            ComPtr<IConnector> local_conn;
            if (FAILED(dev_topo->GetConnector(c, &local_conn)) || !local_conn) {
                continue;
            }
            ComPtr<IConnector> remote_conn;
            if (FAILED(local_conn->GetConnectedTo(&remote_conn)) || !remote_conn) {
                continue;
            }
            ComPtr<IPart> remote_part;
            if (FAILED(remote_conn.As(&remote_part)) || !remote_part) {
                continue;
            }
            ComPtr<IDeviceTopology> filter_topo;
            if (FAILED(remote_part->GetTopologyObject(&filter_topo)) || !filter_topo) {
                continue;
            }

            bool matched = matched_by_cid;
            if (!matched && !mac12.empty()) {
                LPWSTR filter_id = nullptr;
                if (SUCCEEDED(filter_topo->GetDeviceId(&filter_id)) && filter_id != nullptr) {
                    if (ContainsCaseInsensitive(filter_id, mac12)) {
                        matched = true;
                    }
                    ::CoTaskMemFree(filter_id);
                }
            }

            if (!matched) {
                continue;
            }

            ComPtr<IKsControl> ks_control;
            if (SUCCEEDED(filter_topo.As(&ks_control)) && ks_control) {
                KSPROPERTY prop{};
                prop.Set = KSPROPSETID_BtAudio;
                prop.Id = connect ? KSPROPERTY_ONESHOT_RECONNECT : KSPROPERTY_ONESHOT_DISCONNECT;
                prop.Flags = KSPROPERTY_TYPE_GET;
                ULONG bytes_returned = 0;
                if (SUCCEEDED(ks_control->KsProperty(
                        &prop, sizeof(prop), nullptr, 0, &bytes_returned))) {
                    any_sent = true;
                }
            }
        }
    }

    return any_sent;
}

[[nodiscard]] bool WakeClassicBluetoothDevice(
    const BluetoothDynamicApi& bth,
    uint64_t address,
    bool enable_services_if_needed) noexcept {
    if (address == 0) {
        return false;
    }

    bool any_applied = false;
    if (enable_services_if_needed &&
        bth.CanEnumerateRadios() &&
        bth.GetDeviceInfo &&
        bth.SetServiceState) {
        BLUETOOTH_FIND_RADIO_PARAMS rp{};
        rp.dwSize = sizeof(rp);
        HANDLE h_radio = nullptr;
        if (HBLUETOOTH_RADIO_FIND h_find = bth.FindFirstRadio(&rp, &h_radio)) {
            bth.FindRadioClose(h_find);
        }
        if (h_radio != nullptr) {
            BLUETOOTH_DEVICE_INFO dev_info{};
            dev_info.dwSize = sizeof(dev_info);
            dev_info.Address.ullLong = address;
            if (bth.GetDeviceInfo(h_radio, &dev_info) == ERROR_SUCCESS) {
                bool need_enable = true;
                if (bth.EnumerateInstalledServices != nullptr) {
                    DWORD svc_count = 0;
                    (void)bth.EnumerateInstalledServices(h_radio, &dev_info, &svc_count, nullptr);
                    if (svc_count > 0) {
                        need_enable = false;
                    }
                }
                if (need_enable) {
                    const std::array<GUID, 4> kCandidateServices = {
                        kBtAudioSinkServiceUuid,
                        kBtHandsfreeServiceUuid,
                        kBtHeadsetServiceUuid,
                        kBtHidServiceUuid,
                    };
                    for (const GUID& guid : kCandidateServices) {
                        if (bth.SetServiceState(
                                h_radio, &dev_info, &guid, BLUETOOTH_SERVICE_ENABLE) == ERROR_SUCCESS) {
                            any_applied = true;
                        }
                    }
                }
            }
            ::CloseHandle(h_radio);
        }
    }

    try {
        if (auto bt_dev = BluetoothDevice::FromBluetoothAddressAsync(address).get()) {
            (void)bt_dev.GetRfcommServicesAsync(BluetoothCacheMode::Uncached).get();
            any_applied = true;
        }
    } catch (...) {
    }

    return any_applied;
}

[[nodiscard]] bool DisconnectClassicAclViaIoctl(
    const BluetoothDynamicApi& bth,
    uint64_t address) noexcept {
    if (address == 0 || !bth.CanEnumerateRadios()) {
        return false;
    }

    bool any_disconnected = false;
    BLUETOOTH_FIND_RADIO_PARAMS rp{};
    rp.dwSize = sizeof(rp);
    HANDLE h_radio = nullptr;
    HBLUETOOTH_RADIO_FIND h_find = bth.FindFirstRadio(&rp, &h_radio);
    if (h_find != nullptr) {
        do {
            if (h_radio != nullptr) {
                uint64_t bt_addr = address;
                DWORD bytes_ret = 0;
                if (::DeviceIoControl(
                        h_radio,
                        kIoctlBthDisconnectDevice,
                        &bt_addr,
                        sizeof(bt_addr),
                        nullptr,
                        0,
                        &bytes_ret,
                        nullptr) != FALSE) {
                    any_disconnected = true;
                }
                ::CloseHandle(h_radio);
                h_radio = nullptr;
            }
        } while (bth.FindNextRadio(h_find, &h_radio) != FALSE);
        bth.FindRadioClose(h_find);
    }

    return any_disconnected;
}

[[nodiscard]] bool DeviceListsEqual(
    const std::vector<BluetoothDeviceEntry>& a,
    const std::vector<BluetoothDeviceEntry>& b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id ||
            a[i].primary_aep_id != b[i].primary_aep_id ||
            a[i].name != b[i].name ||
            a[i].address != b[i].address ||
            a[i].is_paired != b[i].is_paired ||
            a[i].can_pair != b[i].can_pair ||
            a[i].is_connected != b[i].is_connected ||
            a[i].is_ble_only != b[i].is_ble_only ||
            a[i].has_classic != b[i].has_classic ||
            a[i].has_ble != b[i].has_ble ||
            a[i].category != b[i].category ||
            a[i].battery_percent != b[i].battery_percent ||
            a[i].batteries != b[i].batteries ||
            a[i].audio_profiles != b[i].audio_profiles ||
            a[i].rssi != b[i].rssi ||
            a[i].com_ports != b[i].com_ports) {
            return false;
        }
    }
    return true;
}

} // namespace

// ============================================================================
// BluetoothService::Impl
// ============================================================================

struct BluetoothService::Impl : public std::enable_shared_from_this<Impl> {
    enum class CommandType : uint8_t {
        Refresh = 0,
        SetRadioEnabled,
        ToggleRadio,
        SetDiscovery,
        RestartDiscovery,
        ConnectDevice,
        DisconnectDevice,
        PairDevice,
        PairCompleted,
        InboundAuthRequest,
        UnpairDevice,
        SubmitPairing,
        CancelPairing,
    };

    struct Command {
        CommandType type = CommandType::Refresh;
        bool flag = false;
        std::wstring device_id;
        std::wstring pin;
        uint64_t request_or_session_id = 0;
        int32_t async_status = 0;
        int32_t pairing_status = 0;
        BLUETOOTH_AUTHENTICATION_CALLBACK_PARAMS inbound_auth_params{};
    };

    static constexpr auto kActiveScanDuration = std::chrono::seconds(10);

    enum class WatcherDeltaKind : uint8_t {
        Added = 0,
        Updated,
        Removed,
        EnumerationCompleted,
        Stopped,
        BleAdvReceived,
        BleAdvStopped,
    };

    struct WatcherDelta {
        WatcherDeltaKind kind = WatcherDeltaKind::Added;
        bool from_ble_watcher = false;
        DeviceInformation added_info{nullptr};
        DeviceInformationUpdate update_info{nullptr};
        std::wstring removed_id;
        uint64_t adv_address = 0;
        std::wstring adv_local_name;
        int16_t adv_rssi = -127;
        uint16_t adv_appearance = 0;
        bool adv_connectable = false;
    };

    struct ActivePairingSession {
        uint64_t session_id = 0;
        std::wstring device_id;
        std::wstring device_name;
        DeviceInformationCustomPairing custom_pairing{nullptr};
        winrt::event_token requested_token{};
        IAsyncOperation<DevicePairingResult> pair_op{nullptr};

        uint64_t pending_request_id = 0;
        BluetoothPairingMode pending_mode = BluetoothPairingMode::None;
        bool pending_is_password_cred = false;
        DevicePairingRequestedEventArgs pending_args{nullptr};
        std::shared_ptr<ScopedPairingDeferral> pending_deferral;
        bool unsupported_ceremony = false;

        bool is_inbound_win32 = false;
        BLUETOOTH_AUTHENTICATION_CALLBACK_PARAMS inbound_params{};
    };

    struct SingleWatcherState {
        DeviceWatcher watcher{nullptr};
        winrt::event_token added_tok{};
        winrt::event_token updated_tok{};
        winrt::event_token removed_tok{};
        winrt::event_token enum_done_tok{};
        winrt::event_token stopped_tok{};
        bool running = false;
    };

    struct BleAdvWatcherState {
        BluetoothLEAdvertisementWatcher watcher{nullptr};
        winrt::event_token received_tok{};
        winrt::event_token stopped_tok{};
        bool running = false;
    };

    struct BleAdvRecord {
        std::wstring local_name;
        int16_t rssi = -127;
        uint16_t appearance = 0;
        bool connectable = false;
        std::chrono::steady_clock::time_point seen_at{};
    };

    struct ActivePlaybackConnection {
        std::wstring endpoint_id;
        std::wstring device_id;
        GUID container_id = GUID_NULL;
        uint64_t address = 0;
        AudioPlaybackConnection connection{nullptr};
        winrt::event_token state_token{};
    };

    struct CachedBattery {
        std::optional<uint8_t> percent;
        std::vector<BluetoothBatteryReading> batteries;
        std::chrono::steady_clock::time_point updated_at{};
    };

    struct GattBatteryAttempt {
        std::chrono::steady_clock::time_point attempted_at{};
        bool had_readings = false;
    };

    struct BatteryDevQueryContext {
        std::weak_ptr<Impl> owner;
        uint64_t gen = 0;
        std::atomic<bool> enum_completed{false};
        std::atomic<bool> aborted{false};
    };

    // State & callback lock (leaf lock: never invoke external code while held)
    mutable std::mutex state_mutex_;
    BluetoothSnapshot current_snapshot_{};
    bool has_completed_full_probe_ = false;
    StateChangedCallback state_changed_callback_;

    // Command & watcher delta queue lock (leaf lock)
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::vector<Command> pending_commands_;
    std::vector<WatcherDelta> pending_watcher_deltas_;
    bool watcher_flush_scheduled_ = false;
    bool desired_discovery_before_start_ = false;
    std::chrono::steady_clock::time_point watcher_flush_deadline_{};
    bool passive_refresh_scheduled_ = false;
    bool passive_refresh_invalidate_battery_ = false;
    std::chrono::steady_clock::time_point passive_refresh_deadline_{};
    bool has_status_deadline_ = false;
    std::chrono::steady_clock::time_point status_message_deadline_{};
    uint64_t active_watcher_gen_ = 0;
    uint64_t passive_monitor_gen_ = 0;
    std::atomic<bool> stop_requested_{false};

    // Active pairing session lock (leaf lock)
    std::mutex pairing_mutex_;
    ActivePairingSession active_pairing_{};
    std::atomic<uint64_t> next_pairing_session_id_{0};
    std::atomic<uint64_t> next_pairing_request_id_{0};

    // Worker thread (owned exclusively by Start/Stop)
    std::thread worker_thread_;

    // Worker-thread-exclusive fields
    BluetoothDynamicApi bth_api_;
    DevQueryDynamicApi dev_query_api_;
    std::vector<Radio> bt_radios_;
    std::vector<std::pair<Radio, winrt::event_token>> radio_tokens_;
    bool adapter_supported_fallback_ = false;
    bool was_radio_enabled_ = false;
    std::wstring cached_local_adapter_name_;
    bool has_radio_adapter_name_ = false;

    bool discovery_active_ = false;
    bool scan_session_active_ = false;
    std::chrono::steady_clock::time_point scan_deadline_{};
    bool local_discoverability_modified_ = false;
    bool prev_discoverable_ = false;
    bool prev_incoming_ = true;

    SingleWatcherState classic_watcher_{};
    SingleWatcherState ble_watcher_{};
    BleAdvWatcherState ble_adv_watcher_{};
    SingleWatcherState paired_classic_watcher_{};
    SingleWatcherState paired_ble_watcher_{};
    HDEVQUERY battery_dev_query_ = nullptr;
    std::unique_ptr<BatteryDevQueryContext> battery_dev_query_ctx_;
    std::unordered_map<std::wstring, DeviceInformation> watched_aeps_;
    std::unordered_map<uint64_t, BleAdvRecord> ble_adv_records_;
    std::unordered_set<std::wstring> last_connected_non_host_ids_;
    bool has_baseline_connections_ = false;
    uint8_t settle_checks_remaining_ = 0;
    std::chrono::steady_clock::time_point settle_deadline_{};

    HBLUETOOTH_AUTHENTICATION_REGISTRATION inbound_auth_reg_ = nullptr;
    std::vector<ActivePlaybackConnection> playback_connections_;
    std::unordered_map<uint64_t, BluetoothLEDevice> active_ble_devices_;
    std::unordered_map<uint64_t, GattSession> active_gatt_sessions_;

    std::vector<ClassicWin32DeviceRecord> cached_classic_records_;
    std::chrono::steady_clock::time_point cached_classic_time_{};
    std::unordered_map<std::wstring, CachedBattery> battery_cache_;
    std::unordered_map<uint64_t, GattBatteryAttempt> gatt_battery_attempt_;
    std::unordered_map<std::wstring, BluetoothDeviceCategory> container_category_cache_;

    void EnqueueCommand(Command cmd) {
        {
            std::lock_guard lock(queue_mutex_);
            if (stop_requested_.load(std::memory_order_relaxed)) {
                return;
            }
            if (cmd.type == CommandType::Refresh) {
                for (const auto& existing : pending_commands_) {
                    if (existing.type == CommandType::Refresh) {
                        return;
                    }
                }
            }
            pending_commands_.push_back(std::move(cmd));
        }
        queue_cv_.notify_one();
    }

    void EnqueueWatcherDelta(uint64_t gen, WatcherDelta delta, bool immediate_flush) {
        {
            std::lock_guard lock(queue_mutex_);
            if (stop_requested_.load(std::memory_order_relaxed) || gen != active_watcher_gen_) {
                return;
            }
            pending_watcher_deltas_.push_back(std::move(delta));
            const auto now = std::chrono::steady_clock::now();
            if (immediate_flush) {
                watcher_flush_scheduled_ = true;
                watcher_flush_deadline_ = now;
            } else if (!watcher_flush_scheduled_) {
                watcher_flush_scheduled_ = true;
                watcher_flush_deadline_ = now + kWatcherDebounceWindow;
            }
        }
        queue_cv_.notify_one();
    }

    void SchedulePassiveRefresh(uint64_t gen, bool invalidate_battery) noexcept {
        {
            std::lock_guard lock(queue_mutex_);
            if (stop_requested_.load(std::memory_order_relaxed) || gen != passive_monitor_gen_) {
                return;
            }
            if (invalidate_battery) {
                passive_refresh_invalidate_battery_ = true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (!passive_refresh_scheduled_) {
                passive_refresh_scheduled_ = true;
                passive_refresh_deadline_ = now + kPassiveRefreshDebounceWindow;
            }
        }
        queue_cv_.notify_one();
    }

    template <typename Fn>
    void MutateAndPublish(Fn&& mutator, bool force_publish = true) noexcept {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        const bool active_pair = HasActivePairing();
        BluetoothSnapshot snap_copy;
        StateChangedCallback cb_copy;
        bool should_notify = force_publish;
        bool clear_status_timer = false;
        bool arm_status_timer = false;
        {
            std::lock_guard lock(state_mutex_);
            const bool prev_pair = current_snapshot_.pairing_in_progress;
            const std::wstring prev_status = current_snapshot_.status_message;
            current_snapshot_.pairing_in_progress = active_pair;
            const bool mut_changed = mutator(current_snapshot_);
            const bool pair_changed = (current_snapshot_.pairing_in_progress != prev_pair);

            if (current_snapshot_.status_message.empty()) {
                if (!prev_status.empty()) {
                    clear_status_timer = true;
                }
            } else if (current_snapshot_.status_message != prev_status) {
                arm_status_timer = true;
            }

            should_notify = mut_changed || pair_changed || force_publish;
            if (should_notify) {
                snap_copy = current_snapshot_;
                cb_copy = state_changed_callback_;
            }
        }
        if (clear_status_timer || arm_status_timer) {
            std::lock_guard lock(queue_mutex_);
            if (arm_status_timer) {
                has_status_deadline_ = true;
                status_message_deadline_ = std::chrono::steady_clock::now() + kStatusMessageTtl;
            } else {
                has_status_deadline_ = false;
            }
        }
        if (should_notify && cb_copy) {
            try {
                cb_copy(snap_copy);
            } catch (...) {
            }
        }
    }

    void ClearStatusDeadline() noexcept {
        std::lock_guard lock(queue_mutex_);
        has_status_deadline_ = false;
    }

    [[nodiscard]] bool HasActivePairing() noexcept {
        std::lock_guard lock(pairing_mutex_);
        return active_pairing_.session_id != 0;
    }

    [[nodiscard]] bool HasActiveOutboundPairing() noexcept {
        std::lock_guard lock(pairing_mutex_);
        return active_pairing_.session_id != 0 && !active_pairing_.is_inbound_win32;
    }

    [[nodiscard]] bool IsDeviceActionBusy() const noexcept {
        std::lock_guard lock(state_mutex_);
        return !current_snapshot_.busy_device_id.empty();
    }

    void EnableLocalDiscoverabilityForSession() noexcept {
        if (!local_discoverability_modified_) {
            prev_discoverable_ = (bth_api_.IsDiscoverable != nullptr)
                ? (bth_api_.IsDiscoverable(nullptr) != FALSE)
                : false;
            prev_incoming_ = (bth_api_.IsConnectable != nullptr)
                ? (bth_api_.IsConnectable(nullptr) != FALSE)
                : true;
            if (!prev_incoming_) {
                prev_incoming_ = true;
            }
            local_discoverability_modified_ = true;
        }
        ConfigureLocalRadioDiscoverability(bth_api_, true, true);
    }

    void RestoreLocalDiscoverabilityIfModified(bool radio_turning_off) noexcept {
        if (!local_discoverability_modified_) {
            return;
        }
        if (radio_turning_off) {
            ConfigureLocalRadioDiscoverability(bth_api_, false, false);
        } else {
            ConfigureLocalRadioDiscoverability(bth_api_, prev_incoming_, prev_discoverable_);
        }
        local_discoverability_modified_ = false;
    }

    static BOOL CALLBACK InboundAuthCallbackStatic(
        LPVOID pv_param,
        PBLUETOOTH_AUTHENTICATION_CALLBACK_PARAMS auth_params) noexcept {
        if (pv_param == nullptr || auth_params == nullptr) {
            return FALSE;
        }
        auto* self = static_cast<Impl*>(pv_param);
        if (self->stop_requested_.load(std::memory_order_acquire) || self->HasActivePairing()) {
            return FALSE;
        }
        Command cmd{};
        cmd.type = CommandType::InboundAuthRequest;
        cmd.inbound_auth_params = *auth_params;
        self->EnqueueCommand(std::move(cmd));
        return TRUE;
    }

    void SyncInboundAuthRegistration(bool should_register) noexcept {
        if (should_register) {
            if (inbound_auth_reg_ == nullptr && bth_api_.RegisterForAuthenticationEx != nullptr) {
                HBLUETOOTH_AUTHENTICATION_REGISTRATION reg = nullptr;
                if (bth_api_.RegisterForAuthenticationEx(
                        nullptr, &reg, &Impl::InboundAuthCallbackStatic, this) == ERROR_SUCCESS &&
                    reg != nullptr) {
                    inbound_auth_reg_ = reg;
                }
            }
        } else {
            if (inbound_auth_reg_ != nullptr) {
                if (bth_api_.UnregisterAuthentication != nullptr) {
                    (void)bth_api_.UnregisterAuthentication(inbound_auth_reg_);
                }
                inbound_auth_reg_ = nullptr;
            }
        }
    }

    void AbortActivePairingInternal(bool publish_clear) noexcept {
        ActivePairingSession moved_session{};
        {
            std::lock_guard lock(pairing_mutex_);
            moved_session = std::move(active_pairing_);
            active_pairing_ = ActivePairingSession{};
        }

        if (moved_session.is_inbound_win32 &&
            moved_session.pending_mode != BluetoothPairingMode::DisplayPin &&
            bth_api_.SendAuthenticationResponseEx != nullptr &&
            moved_session.inbound_params.deviceInfo.Address.ullLong != 0) {
            BLUETOOTH_AUTHENTICATE_RESPONSE resp{};
            resp.bthAddressRemote = moved_session.inbound_params.deviceInfo.Address;
            resp.authMethod = moved_session.inbound_params.authenticationMethod;
            resp.negativeResponse = TRUE;
            (void)bth_api_.SendAuthenticationResponseEx(nullptr, &resp);
        }

        if (moved_session.pending_deferral) {
            moved_session.pending_deferral->Complete();
            moved_session.pending_deferral.reset();
        }
        if (moved_session.pair_op) {
            try {
                moved_session.pair_op.Cancel();
            } catch (...) {
            }
        }
        if (moved_session.custom_pairing && moved_session.requested_token.value != 0) {
            try {
                moved_session.custom_pairing.PairingRequested(moved_session.requested_token);
            } catch (...) {
            }
        }

        if (publish_clear && moved_session.session_id != 0) {
            MutateAndPublish([this](BluetoothSnapshot& s) {
                s.pairing_in_progress = HasActivePairing();
                s.pairing_prompt = {};
                s.busy_device_id.clear();
                s.busy_action_text.clear();
                return true;
            });
        }
    }

    void CloseBleConnectionByAddress(uint64_t address) noexcept {
        if (address == 0) {
            return;
        }
        auto sess_it = active_gatt_sessions_.find(address);
        if (sess_it != active_gatt_sessions_.end()) {
            if (sess_it->second) {
                try {
                    sess_it->second.MaintainConnection(false);
                } catch (...) {
                }
                try {
                    sess_it->second.Close();
                } catch (...) {
                }
            }
            active_gatt_sessions_.erase(sess_it);
        }

        auto dev_it = active_ble_devices_.find(address);
        if (dev_it != active_ble_devices_.end()) {
            if (dev_it->second) {
                try {
                    dev_it->second.Close();
                } catch (...) {
                }
            }
            active_ble_devices_.erase(dev_it);
        }
    }

    void CloseAllBleConnections() noexcept {
        for (auto& [addr, sess] : active_gatt_sessions_) {
            if (sess) {
                try {
                    sess.MaintainConnection(false);
                } catch (...) {
                }
                try {
                    sess.Close();
                } catch (...) {
                }
            }
        }
        active_gatt_sessions_.clear();

        for (auto& [addr, dev] : active_ble_devices_) {
            if (dev) {
                try {
                    dev.Close();
                } catch (...) {
                }
            }
        }
        active_ble_devices_.clear();
    }

    [[nodiscard]] bool HasConnectedRetainedBleDevice(uint64_t address) const noexcept {
        if (address == 0) {
            return false;
        }
        auto it = active_ble_devices_.find(address);
        if (it == active_ble_devices_.end() || !it->second) {
            return false;
        }
        try {
            return it->second.ConnectionStatus() == BluetoothConnectionStatus::Connected;
        } catch (...) {
            return false;
        }
    }

    void CloseSinglePlaybackConnection(ActivePlaybackConnection& item) noexcept {
        if (!item.connection) {
            return;
        }
        try {
            if (item.state_token.value != 0) {
                item.connection.StateChanged(item.state_token);
            }
        } catch (...) {
        }
        try {
            item.connection.Close();
        } catch (...) {
        }
        item.connection = nullptr;
        item.state_token = {};
    }

    void CloseAllPlaybackConnections() noexcept {
        for (auto& item : playback_connections_) {
            CloseSinglePlaybackConnection(item);
        }
        playback_connections_.clear();
    }

    bool ClosePlaybackConnectionsForDevice(const BluetoothDeviceEntry& entry) noexcept {
        bool any_closed = false;
        for (auto it = playback_connections_.begin(); it != playback_connections_.end();) {
            const bool matched =
                (!entry.id.empty() && it->device_id == entry.id) ||
                (entry.address != 0 && it->address == entry.address) ||
                (!IsNullGuid(entry.container_id) && !IsNullGuid(it->container_id) &&
                 ::IsEqualGUID(it->container_id, entry.container_id));
            if (matched) {
                CloseSinglePlaybackConnection(*it);
                it = playback_connections_.erase(it);
                any_closed = true;
            } else {
                ++it;
            }
        }
        return any_closed;
    }

    void PruneClosedPlaybackConnections() noexcept {
        for (auto it = playback_connections_.begin(); it != playback_connections_.end();) {
            bool alive = false;
            if (it->connection) {
                try {
                    alive = (it->connection.State() == AudioPlaybackConnectionState::Opened);
                } catch (...) {
                    alive = false;
                }
            }
            if (!alive) {
                CloseSinglePlaybackConnection(*it);
                it = playback_connections_.erase(it);
            } else {
                ++it;
            }
        }
    }

    [[nodiscard]] bool HasOpenPlaybackConnection(const BluetoothDeviceEntry& d) const noexcept {
        for (const auto& item : playback_connections_) {
            if (!item.connection) {
                continue;
            }
            if ((!d.id.empty() && item.device_id == d.id) ||
                (d.address != 0 && item.address == d.address) ||
                (!IsNullGuid(d.container_id) && !IsNullGuid(item.container_id) &&
                 ::IsEqualGUID(item.container_id, d.container_id))) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool TryOpenAudioPlaybackConnection(const BluetoothDeviceEntry& entry) noexcept {
        for (auto& existing : playback_connections_) {
            if ((!entry.id.empty() && existing.device_id == entry.id) ||
                (entry.address != 0 && existing.address == entry.address)) {
                try {
                    if (existing.connection &&
                        existing.connection.State() == AudioPlaybackConnectionState::Opened) {
                        return true;
                    }
                } catch (...) {
                }
            }
        }
        (void)ClosePlaybackConnectionsForDevice(entry);

        const std::wstring mac12 =
            (entry.address != 0) ? FormatMac12HexUpper(entry.address) : std::wstring{};
        const std::wstring mac_colon =
            (entry.address != 0) ? FormatMacColonUpper(entry.address) : std::wstring{};

        auto query_matching_endpoints = [&]() -> std::vector<std::wstring> {
            std::vector<std::wstring> ids;
            try {
                const auto selector = AudioPlaybackConnection::GetDeviceSelector();
                if (selector.empty()) {
                    return ids;
                }
                const auto req_props = winrt::single_threaded_vector<winrt::hstring>(
                    {winrt::hstring(kPropDevicesContainerId)});
                const auto infos = DeviceInformation::FindAllAsync(selector, req_props).get();
                if (!infos) {
                    return ids;
                }
                for (const DeviceInformation& di : infos) {
                    if (!di) {
                        continue;
                    }
                    std::wstring ep_id;
                    std::wstring ep_name;
                    GUID ep_cid = GUID_NULL;
                    try {
                        ep_id = std::wstring(di.Id());
                        ep_name = TrimWhitespace(di.Name());
                        ep_cid = TryLookupGuid(di.Properties(), kPropDevicesContainerId);
                    } catch (...) {
                        continue;
                    }
                    if (ep_id.empty()) {
                        continue;
                    }

                    bool matched = false;
                    if (!IsNullGuid(entry.container_id) && !IsNullGuid(ep_cid) &&
                        ::IsEqualGUID(entry.container_id, ep_cid)) {
                        matched = true;
                    } else if (!mac12.empty() && ContainsCaseInsensitive(ep_id, mac12)) {
                        matched = true;
                    } else if (!mac_colon.empty() && ContainsCaseInsensitive(ep_id, mac_colon)) {
                        matched = true;
                    } else if (IsNullGuid(entry.container_id) && !entry.name.empty() &&
                               CompareCaseInsensitive(ep_name, entry.name) == 0) {
                        matched = true;
                    }

                    if (matched) {
                        ids.push_back(std::move(ep_id));
                    }
                }
            } catch (...) {
            }
            return ids;
        };

        std::vector<std::wstring> candidate_ids = query_matching_endpoints();
        if (candidate_ids.empty() && entry.address != 0) {
            (void)WakeClassicBluetoothDevice(bth_api_, entry.address, true);
            InterruptibleSleepMs(150);
            candidate_ids = query_matching_endpoints();
        }

        auto weak_self = weak_from_this();
        for (const std::wstring& ep_id : candidate_ids) {
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            try {
                auto apc = AudioPlaybackConnection::TryCreateFromId(ep_id);
                if (!apc) {
                    continue;
                }
                auto tok = apc.StateChanged([weak_self](const auto&, const auto&) {
                    if (auto self = weak_self.lock()) {
                        self->EnqueueCommand(Command{CommandType::Refresh});
                    }
                });
                apc.StartAsync().get();
                const auto open_res = apc.OpenAsync().get();
                const bool opened =
                    (open_res && open_res.Status() == AudioPlaybackConnectionOpenResultStatus::Success) ||
                    (apc.State() == AudioPlaybackConnectionState::Opened);
                if (opened) {
                    ActivePlaybackConnection active{};
                    active.endpoint_id = ep_id;
                    active.device_id = entry.id;
                    active.container_id = entry.container_id;
                    active.address = entry.address;
                    active.connection = std::move(apc);
                    active.state_token = tok;
                    playback_connections_.push_back(std::move(active));
                    return true;
                }

                try {
                    if (tok.value != 0) {
                        apc.StateChanged(tok);
                    }
                    apc.Close();
                } catch (...) {
                }
            } catch (...) {
            }
        }
        return false;
    }

    [[nodiscard]] DeviceInformation ResolveAepDeviceInformation(
        const std::wstring& aep_id,
        uint64_t address,
        bool is_ble_only) noexcept {
        if (!aep_id.empty()) {
            try {
                if (auto di = DeviceInformation::CreateFromIdAsync(
                        aep_id,
                        BuildRequestedAepPropertiesIterable(),
                        DeviceInformationKind::AssociationEndpoint).get()) {
                    return di;
                }
            } catch (...) {
            }
            auto watched_it = watched_aeps_.find(aep_id);
            if (watched_it != watched_aeps_.end() && watched_it->second) {
                return watched_it->second;
            }
        }

        if (address != 0) {
            if (!is_ble_only) {
                try {
                    if (auto bt = BluetoothDevice::FromBluetoothAddressAsync(address).get()) {
                        if (auto di = bt.DeviceInformation()) {
                            return di;
                        }
                    }
                } catch (...) {
                }
            } else {
                try {
                    if (auto ble = BluetoothLEDevice::FromBluetoothAddressAsync(address).get()) {
                        if (auto di = ble.DeviceInformation()) {
                            return di;
                        }
                    }
                } catch (...) {
                }
            }
        }

        return DeviceInformation{nullptr};
    }

    void ClearRadioSubscriptions() noexcept {
        for (auto& [radio, tok] : radio_tokens_) {
            try {
                if (radio && tok.value != 0) {
                    radio.StateChanged(tok);
                }
            } catch (...) {
            }
        }
        radio_tokens_.clear();
        bt_radios_.clear();
    }

    void EnumerateRadios() noexcept {
        ClearRadioSubscriptions();
        adapter_supported_fallback_ = false;

        auto weak_self = weak_from_this();
        auto subscribe_radio = [&](const Radio& r) {
            if (!r) {
                return;
            }
            bt_radios_.push_back(r);
            try {
                auto tok = r.StateChanged([weak_self](const auto&, const auto&) {
                    if (auto self = weak_self.lock()) {
                        self->EnqueueCommand(Command{CommandType::Refresh});
                    }
                });
                radio_tokens_.emplace_back(r, tok);
            } catch (...) {
            }
        };

        try {
            const auto radios = Radio::GetRadiosAsync().get();
            if (radios) {
                for (const Radio& r : radios) {
                    if (r && r.Kind() == RadioKind::Bluetooth) {
                        subscribe_radio(r);
                    }
                }
            }
        } catch (...) {
        }

        if (bt_radios_.empty()) {
            try {
                if (const auto adapter = BluetoothAdapter::GetDefaultAsync().get()) {
                    adapter_supported_fallback_ = true;
                    if (const auto adapter_radio = adapter.GetRadioAsync().get()) {
                        subscribe_radio(adapter_radio);
                    }
                }
            } catch (...) {
            }
        }

        if (bt_radios_.empty() && HasActiveWin32BluetoothRadio(bth_api_)) {
            adapter_supported_fallback_ = true;
        }
        has_radio_adapter_name_ = false;
        EnsureLocalAdapterName(true);
    }

    void EnsureLocalAdapterName(bool probe_win32_radio) noexcept {
        if (probe_win32_radio && !has_radio_adapter_name_) {
            std::wstring radio_name = QueryLocalBluetoothRadioName(bth_api_);
            if (!radio_name.empty()) {
                cached_local_adapter_name_ = std::move(radio_name);
                has_radio_adapter_name_ = true;
                return;
            }
        }
        if (cached_local_adapter_name_.empty()) {
            cached_local_adapter_name_ = QueryComputerHostnameFallback();
        }
    }

    void QueryRadioPowerState(bool& out_supported, bool& out_enabled) noexcept {
        if (bt_radios_.empty()) {
            EnumerateRadios();
        }

        if (!bt_radios_.empty()) {
            out_supported = true;
            out_enabled = false;
            for (const Radio& r : bt_radios_) {
                try {
                    if (r.State() == RadioState::On) {
                        out_enabled = true;
                        break;
                    }
                } catch (...) {
                }
            }
            return;
        }

        const bool win32_radio_on = HasActiveWin32BluetoothRadio(bth_api_);
        out_supported = adapter_supported_fallback_ || win32_radio_on;
        out_enabled = win32_radio_on;
    }

    [[nodiscard]] bool HasAnyRunningDiscoveryWatcher() const noexcept {
        return classic_watcher_.running || ble_watcher_.running || ble_adv_watcher_.running;
    }

    static void StopSingleWatcher(SingleWatcherState& ws) noexcept {
        if (ws.watcher) {
            try {
                if (ws.added_tok.value != 0) {
                    ws.watcher.Added(ws.added_tok);
                }
                if (ws.updated_tok.value != 0) {
                    ws.watcher.Updated(ws.updated_tok);
                }
                if (ws.removed_tok.value != 0) {
                    ws.watcher.Removed(ws.removed_tok);
                }
                if (ws.enum_done_tok.value != 0) {
                    ws.watcher.EnumerationCompleted(ws.enum_done_tok);
                }
                if (ws.stopped_tok.value != 0) {
                    ws.watcher.Stopped(ws.stopped_tok);
                }
            } catch (...) {
            }

            try {
                const auto st = ws.watcher.Status();
                if (st == DeviceWatcherStatus::Started ||
                    st == DeviceWatcherStatus::EnumerationCompleted) {
                    ws.watcher.Stop();
                }
            } catch (...) {
            }
            ws.watcher = nullptr;
        }

        ws.added_tok = {};
        ws.updated_tok = {};
        ws.removed_tok = {};
        ws.enum_done_tok = {};
        ws.stopped_tok = {};
        ws.running = false;
    }

    static void StopBleAdvWatcher(BleAdvWatcherState& aws) noexcept {
        if (aws.watcher) {
            try {
                if (aws.received_tok.value != 0) {
                    aws.watcher.Received(aws.received_tok);
                }
                if (aws.stopped_tok.value != 0) {
                    aws.watcher.Stopped(aws.stopped_tok);
                }
            } catch (...) {
            }

            try {
                if (aws.watcher.Status() == BluetoothLEAdvertisementWatcherStatus::Started) {
                    aws.watcher.Stop();
                }
            } catch (...) {
            }
            aws.watcher = nullptr;
        }

        aws.received_tok = {};
        aws.stopped_tok = {};
        aws.running = false;
    }

    void StopDiscoveryWatchersOnly() noexcept {
        {
            std::lock_guard lock(queue_mutex_);
            ++active_watcher_gen_;
            pending_watcher_deltas_.clear();
            watcher_flush_scheduled_ = false;
        }

        StopSingleWatcher(classic_watcher_);
        StopSingleWatcher(ble_watcher_);
        StopBleAdvWatcher(ble_adv_watcher_);
        scan_session_active_ = false;
    }

    void ClearDiscoveredCache() noexcept {
        watched_aeps_.clear();
        ble_adv_records_.clear();
    }

    void StopDeviceWatcher() noexcept {
        StopDiscoveryWatchersOnly();
        ClearDiscoveredCache();
    }

    [[nodiscard]] static bool IsSingleWatcherActive(const SingleWatcherState& ws) noexcept {
        if (!ws.running || !ws.watcher) {
            return false;
        }
        try {
            const auto st = ws.watcher.Status();
            return st == DeviceWatcherStatus::Started ||
                   st == DeviceWatcherStatus::EnumerationCompleted;
        } catch (...) {
            return false;
        }
    }

    static void WINAPI OnBatteryDevQueryResult(
        HDEVQUERY,
        PVOID context,
        const DEV_QUERY_RESULT_ACTION_DATA* action_data) noexcept {
        if (context == nullptr || action_data == nullptr) {
            return;
        }
        auto* ctx = static_cast<BatteryDevQueryContext*>(context);
        if (action_data->Action == DevQueryResultStateChange) {
            if (action_data->Data.State == DevQueryStateEnumCompleted) {
                ctx->enum_completed.store(true, std::memory_order_release);
            } else if (action_data->Data.State == DevQueryStateAborted) {
                ctx->aborted.store(true, std::memory_order_release);
                if (ctx->enum_completed.load(std::memory_order_acquire)) {
                    if (auto self = ctx->owner.lock()) {
                        self->SchedulePassiveRefresh(ctx->gen, false);
                    }
                }
            }
            return;
        }
        if ((action_data->Action == DevQueryResultAdd ||
             action_data->Action == DevQueryResultUpdate ||
             action_data->Action == DevQueryResultRemove) &&
            ctx->enum_completed.load(std::memory_order_acquire)) {
            if (auto self = ctx->owner.lock()) {
                self->SchedulePassiveRefresh(ctx->gen, true);
            }
        }
    }

    void StartPairedMonitorWatcher(
        SingleWatcherState& ws,
        const winrt::hstring& selector,
        uint64_t gen) noexcept {
        if (selector.empty()) {
            return;
        }
        StopSingleWatcher(ws);
        try {
            ws.watcher = DeviceInformation::CreateWatcher(
                selector,
                BuildPairedMonitorAepPropertiesIterable(),
                DeviceInformationKind::AssociationEndpoint);
            if (!ws.watcher) {
                return;
            }

            auto weak_self = weak_from_this();
            auto enum_done = std::make_shared<std::atomic<bool>>(false);

            ws.added_tok = ws.watcher.Added(
                [weak_self, enum_done, gen](const DeviceWatcher&, const DeviceInformation&) {
                    if (enum_done->load(std::memory_order_acquire)) {
                        if (auto self = weak_self.lock()) {
                            self->SchedulePassiveRefresh(gen, false);
                        }
                    }
                });

            ws.updated_tok = ws.watcher.Updated(
                [weak_self, enum_done, gen](const DeviceWatcher&, const DeviceInformationUpdate&) {
                    if (enum_done->load(std::memory_order_acquire)) {
                        if (auto self = weak_self.lock()) {
                            self->SchedulePassiveRefresh(gen, false);
                        }
                    }
                });

            ws.removed_tok = ws.watcher.Removed(
                [weak_self, enum_done, gen](const DeviceWatcher&, const DeviceInformationUpdate&) {
                    if (enum_done->load(std::memory_order_acquire)) {
                        if (auto self = weak_self.lock()) {
                            self->SchedulePassiveRefresh(gen, false);
                        }
                    }
                });

            ws.enum_done_tok = ws.watcher.EnumerationCompleted(
                [enum_done](const DeviceWatcher&, const IInspectable&) {
                    enum_done->store(true, std::memory_order_release);
                });

            ws.stopped_tok = ws.watcher.Stopped(
                [weak_self, enum_done, gen](const DeviceWatcher&, const IInspectable&) {
                    if (enum_done->load(std::memory_order_acquire)) {
                        if (auto self = weak_self.lock()) {
                            self->SchedulePassiveRefresh(gen, false);
                        }
                    }
                });

            ws.running = true;
            ws.watcher.Start();
        } catch (...) {
            StopSingleWatcher(ws);
        }
    }

    void CloseBatteryDevQuery() noexcept {
        if (battery_dev_query_ != nullptr) {
            if (dev_query_api_.CloseObjectQuery != nullptr) {
                dev_query_api_.CloseObjectQuery(battery_dev_query_);
            }
            battery_dev_query_ = nullptr;
        }
        battery_dev_query_ctx_.reset();
    }

    void StartBatteryDevQuery(uint64_t gen) noexcept {
        if (!dev_query_api_.IsAvailable()) {
            return;
        }
        if (battery_dev_query_ != nullptr) {
            if (battery_dev_query_ctx_ &&
                battery_dev_query_ctx_->aborted.load(std::memory_order_acquire)) {
                CloseBatteryDevQuery();
            } else {
                return;
            }
        }

        auto ctx = std::make_unique<BatteryDevQueryContext>();
        ctx->owner = weak_from_this();
        ctx->gen = gen;

        const DEVPROPCOMPKEY req_props[] = {
            {kDevPkeyBluetoothBattery, DEVPROP_STORE_SYSTEM, nullptr},
            {kDevPkeyBluetoothBatteryUpdated, DEVPROP_STORE_SYSTEM, nullptr},
        };

        DEVPROP_BOOLEAN is_true = DEVPROP_TRUE;
        const DEVPROP_FILTER_EXPRESSION filters[] = {
            {DEVPROP_OPERATOR_EQUALS,
             {{kDevPkeyDeviceIsPresent, DEVPROP_STORE_SYSTEM, nullptr},
              DEVPROP_TYPE_BOOLEAN,
              sizeof(is_true),
              &is_true}},
            {DEVPROP_OPERATOR_EXISTS,
             {{kDevPkeyBluetoothBattery, DEVPROP_STORE_SYSTEM, nullptr},
              DEVPROP_TYPE_EMPTY,
              0,
              nullptr}},
        };

        HDEVQUERY hq = nullptr;
        const HRESULT hr = dev_query_api_.CreateObjectQuery(
            DevObjectTypeDevice,
            DevQueryFlagUpdateResults,
            static_cast<ULONG>(_countof(req_props)),
            req_props,
            static_cast<ULONG>(_countof(filters)),
            filters,
            &Impl::OnBatteryDevQueryResult,
            ctx.get(),
            &hq);
        if (SUCCEEDED(hr) && hq != nullptr) {
            battery_dev_query_ctx_ = std::move(ctx);
            battery_dev_query_ = hq;
        }
    }

    void EnsurePassiveMonitorsRunning() noexcept {
        const bool classic_ok = IsSingleWatcherActive(paired_classic_watcher_);
        const bool ble_ok = IsSingleWatcherActive(paired_ble_watcher_);
        const bool battery_aborted =
            battery_dev_query_ctx_ != nullptr &&
            battery_dev_query_ctx_->aborted.load(std::memory_order_acquire);
        const bool battery_ok =
            (battery_dev_query_ != nullptr && !battery_aborted) || !dev_query_api_.IsAvailable();
        if (classic_ok && ble_ok && battery_ok) {
            return;
        }

        uint64_t gen = 0;
        {
            std::lock_guard lock(queue_mutex_);
            if (passive_monitor_gen_ == 0) {
                ++passive_monitor_gen_;
            }
            gen = passive_monitor_gen_;
        }

        if (!classic_ok) {
            try {
                StartPairedMonitorWatcher(
                    paired_classic_watcher_,
                    BluetoothDevice::GetDeviceSelectorFromPairingState(true),
                    gen);
            } catch (...) {
            }
        }
        if (!ble_ok) {
            try {
                StartPairedMonitorWatcher(
                    paired_ble_watcher_,
                    BluetoothLEDevice::GetDeviceSelectorFromPairingState(true),
                    gen);
            } catch (...) {
            }
        }
        if (!battery_ok) {
            StartBatteryDevQuery(gen);
        }
    }

    void StopPassiveMonitors() noexcept {
        {
            std::lock_guard lock(queue_mutex_);
            ++passive_monitor_gen_;
            passive_refresh_scheduled_ = false;
            passive_refresh_invalidate_battery_ = false;
        }

        StopSingleWatcher(paired_classic_watcher_);
        StopSingleWatcher(paired_ble_watcher_);
        CloseBatteryDevQuery();
        last_connected_non_host_ids_.clear();
        has_baseline_connections_ = false;
        settle_checks_remaining_ = 0;
    }

    [[nodiscard]] static bool DeviceNeedsPostConnectSettle(
        const BluetoothDeviceEntry& d) noexcept {
        if (!d.is_paired || !d.is_connected || d.IsHostPeer()) {
            return false;
        }
        if (!d.ResolveSummaryBatteryPercent().has_value()) {
            return true;
        }
        if (d.category == BluetoothDeviceCategory::Audio &&
            d.audio_profiles == BluetoothAudioProfileFlags::None) {
            return true;
        }
        return false;
    }

    bool UpdatePostConnectTracking(
        const std::vector<BluetoothDeviceEntry>& devices,
        bool battery_io_ran) noexcept {
        std::unordered_set<std::wstring> curr_connected;
        bool any_newly_connected = false;
        bool any_missing_details = false;

        for (const BluetoothDeviceEntry& d : devices) {
            if (!d.is_paired || !d.is_connected || d.IsHostPeer() || d.id.empty()) {
                continue;
            }
            curr_connected.insert(d.id);
            if (has_baseline_connections_ &&
                last_connected_non_host_ids_.find(d.id) == last_connected_non_host_ids_.end()) {
                any_newly_connected = true;
            }
            if (DeviceNeedsPostConnectSettle(d)) {
                any_missing_details = true;
            }
        }

        const bool had_baseline = has_baseline_connections_;
        has_baseline_connections_ = true;
        last_connected_non_host_ids_ = std::move(curr_connected);

        if (!had_baseline) {
            settle_checks_remaining_ = 0;
            return false;
        }

        if (any_newly_connected) {
            if (!battery_io_ran || any_missing_details) {
                settle_checks_remaining_ = 2;
                settle_deadline_ = std::chrono::steady_clock::now() + kPostConnectSettleFirstDelay;
            } else {
                settle_checks_remaining_ = 0;
            }
        } else if (!any_missing_details || last_connected_non_host_ids_.empty()) {
            settle_checks_remaining_ = 0;
        }

        return any_newly_connected;
    }

    void StartSingleTransportWatcher(
        SingleWatcherState& ws,
        const winrt::hstring& selector,
        uint64_t gen,
        bool is_ble) noexcept {
        if (selector.empty()) {
            return;
        }
        try {
            ws.watcher = DeviceInformation::CreateWatcher(
                selector,
                BuildRequestedAepPropertiesIterable(),
                DeviceInformationKind::AssociationEndpoint);
            if (!ws.watcher) {
                return;
            }

            auto weak_self = weak_from_this();

            ws.added_tok = ws.watcher.Added(
                [weak_self, gen, is_ble](const DeviceWatcher&, const DeviceInformation& info) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::Added;
                        d.from_ble_watcher = is_ble;
                        d.added_info = info;
                        self->EnqueueWatcherDelta(gen, std::move(d), false);
                    }
                });

            ws.updated_tok = ws.watcher.Updated(
                [weak_self, gen, is_ble](const DeviceWatcher&, const DeviceInformationUpdate& upd) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::Updated;
                        d.from_ble_watcher = is_ble;
                        d.update_info = upd;
                        self->EnqueueWatcherDelta(gen, std::move(d), false);
                    }
                });

            ws.removed_tok = ws.watcher.Removed(
                [weak_self, gen, is_ble](const DeviceWatcher&, const DeviceInformationUpdate& upd) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::Removed;
                        d.from_ble_watcher = is_ble;
                        try {
                            d.removed_id = std::wstring(upd.Id());
                        } catch (...) {
                        }
                        self->EnqueueWatcherDelta(gen, std::move(d), false);
                    }
                });

            ws.enum_done_tok = ws.watcher.EnumerationCompleted(
                [weak_self, gen, is_ble](const DeviceWatcher&, const IInspectable&) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::EnumerationCompleted;
                        d.from_ble_watcher = is_ble;
                        self->EnqueueWatcherDelta(gen, std::move(d), true);
                    }
                });

            ws.stopped_tok = ws.watcher.Stopped(
                [weak_self, gen, is_ble](const DeviceWatcher&, const IInspectable&) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::Stopped;
                        d.from_ble_watcher = is_ble;
                        self->EnqueueWatcherDelta(gen, std::move(d), true);
                    }
                });

            ws.running = true;
            ws.watcher.Start();
        } catch (...) {
            StopSingleWatcher(ws);
        }
    }

    void StartBleAdvWatcher(BleAdvWatcherState& aws, uint64_t gen) noexcept {
        try {
            aws.watcher = BluetoothLEAdvertisementWatcher();
            aws.watcher.ScanningMode(BluetoothLEScanningMode::Active);
            try {
                aws.watcher.AllowExtendedAdvertisements(true);
            } catch (...) {
            }

            auto weak_self = weak_from_this();

            aws.received_tok = aws.watcher.Received(
                [weak_self, gen](
                    const BluetoothLEAdvertisementWatcher&,
                    const BluetoothLEAdvertisementReceivedEventArgs& args) {
                    auto self = weak_self.lock();
                    if (!self || !args) {
                        return;
                    }

                    uint64_t addr = 0;
                    try {
                        addr = args.BluetoothAddress();
                    } catch (...) {
                        return;
                    }
                    if (addr == 0) {
                        return;
                    }

                    int16_t rssi = -127;
                    try {
                        const int32_t raw_rssi = args.RawSignalStrengthInDBm();
                        rssi = static_cast<int16_t>(std::clamp<int32_t>(raw_rssi, -127, 127));
                    } catch (...) {
                    }

                    bool connectable = false;
                    try {
                        connectable = args.IsConnectable();
                    } catch (...) {
                        try {
                            const auto adv_type = args.AdvertisementType();
                            connectable =
                                (adv_type == BluetoothLEAdvertisementType::ConnectableUndirected ||
                                 adv_type == BluetoothLEAdvertisementType::ConnectableDirected);
                        } catch (...) {
                        }
                    }

                    std::wstring local_name;
                    uint16_t appearance = 0;
                    try {
                        if (const auto adv = args.Advertisement()) {
                            try {
                                local_name = TrimWhitespace(adv.LocalName());
                            } catch (...) {
                            }
                            try {
                                const auto sections = adv.GetSectionsByType(
                                    BluetoothLEAdvertisementDataTypes::Appearance());
                                if (sections) {
                                    for (const auto& sec : sections) {
                                        if (!sec) {
                                            continue;
                                        }
                                        const auto buf = sec.Data();
                                        if (buf && buf.Length() >= 2) {
                                            auto reader = DataReader::FromBuffer(buf);
                                            reader.ByteOrder(ByteOrder::LittleEndian);
                                            appearance = reader.ReadUInt16();
                                            if (appearance != 0) {
                                                break;
                                            }
                                        }
                                    }
                                }
                            } catch (...) {
                            }
                        }
                    } catch (...) {
                    }

                    if (!connectable && local_name.empty() && appearance == 0) {
                        return;
                    }

                    WatcherDelta d{};
                    d.kind = WatcherDeltaKind::BleAdvReceived;
                    d.adv_address = addr;
                    d.adv_local_name = std::move(local_name);
                    d.adv_rssi = rssi;
                    d.adv_appearance = appearance;
                    d.adv_connectable = connectable;
                    self->EnqueueWatcherDelta(gen, std::move(d), false);
                });

            aws.stopped_tok = aws.watcher.Stopped(
                [weak_self, gen](
                    const BluetoothLEAdvertisementWatcher&,
                    const BluetoothLEAdvertisementWatcherStoppedEventArgs&) {
                    if (auto self = weak_self.lock()) {
                        WatcherDelta d{};
                        d.kind = WatcherDeltaKind::BleAdvStopped;
                        self->EnqueueWatcherDelta(gen, std::move(d), true);
                    }
                });

            aws.running = true;
            aws.watcher.Start();
        } catch (...) {
            StopBleAdvWatcher(aws);
        }
    }

    void StartTimedDiscoveryScan(bool clear_unpaired_cache) noexcept {
        StopDiscoveryWatchersOnly();

        if (clear_unpaired_cache) {
            for (auto it = watched_aeps_.begin(); it != watched_aeps_.end();) {
                bool keep_paired = false;
                if (auto parsed = ParseDeviceInformationAep(it->second)) {
                    keep_paired = parsed->is_paired;
                }
                if (!keep_paired) {
                    it = watched_aeps_.erase(it);
                } else {
                    ++it;
                }
            }
            ble_adv_records_.clear();
        }

        uint64_t gen = 0;
        {
            std::lock_guard lock(queue_mutex_);
            gen = ++active_watcher_gen_;
        }

        try {
            winrt::hstring classic_sel;
            winrt::hstring ble_sel;
            try {
                classic_sel = BluetoothDevice::GetDeviceSelectorFromPairingState(false);
            } catch (...) {
            }
            try {
                ble_sel = BluetoothLEDevice::GetDeviceSelectorFromPairingState(false);
            } catch (...) {
            }

            StartSingleTransportWatcher(classic_watcher_, classic_sel, gen, false);
            StartSingleTransportWatcher(ble_watcher_, ble_sel, gen, true);
            StartBleAdvWatcher(ble_adv_watcher_, gen);

            scan_session_active_ = HasAnyRunningDiscoveryWatcher();
            if (scan_session_active_) {
                scan_deadline_ = std::chrono::steady_clock::now() + kActiveScanDuration;
            } else {
                scan_deadline_ = {};
            }
        } catch (...) {
            StopDiscoveryWatchersOnly();
        }
    }

    void RememberContainerCategory(const GUID& container_id, BluetoothDeviceCategory cat) {
        if (IsNullGuid(container_id) || cat == BluetoothDeviceCategory::Other) {
            return;
        }
        std::wstring key = FormatGuidBraced(container_id);
        if (key.empty()) {
            return;
        }
        auto it = container_category_cache_.find(key);
        if (it == container_category_cache_.end()) {
            container_category_cache_.emplace(std::move(key), cat);
        } else {
            it->second = MergeCategory(it->second, cat);
        }
    }

    [[nodiscard]] BluetoothDeviceCategory QueryContainerCategoryCached(
        const GUID& container_id) noexcept {
        if (IsNullGuid(container_id)) {
            return BluetoothDeviceCategory::Other;
        }
        std::wstring key = FormatGuidBraced(container_id);
        if (key.empty()) {
            return BluetoothDeviceCategory::Other;
        }
        auto it = container_category_cache_.find(key);
        if (it != container_category_cache_.end()) {
            return it->second;
        }

        BluetoothDeviceCategory resolved = BluetoothDeviceCategory::Other;
        try {
            const auto req_props = winrt::single_threaded_vector<winrt::hstring>({
                winrt::hstring(L"System.Devices.CategoryIds"),
                winrt::hstring(L"System.Devices.Category"),
                winrt::hstring(L"System.Devices.PrimaryCategory"),
            });
            if (const auto di = DeviceInformation::CreateFromIdAsync(
                    key, req_props, DeviceInformationKind::DeviceContainer).get()) {
                const auto props = di.Properties();
                std::vector<std::wstring> all_cats =
                    TryLookupStrings(props, L"System.Devices.CategoryIds");
                for (auto& s : TryLookupStrings(props, L"System.Devices.Category")) {
                    all_cats.push_back(std::move(s));
                }
                for (auto& s : TryLookupStrings(props, L"System.Devices.PrimaryCategory")) {
                    all_cats.push_back(std::move(s));
                }
                if (!all_cats.empty()) {
                    resolved = ClassifyAepCategoryStrings(all_cats);
                }
            }
        } catch (...) {
        }

        container_category_cache_.emplace(std::move(key), resolved);
        return resolved;
    }

    [[nodiscard]] std::vector<BluetoothDeviceEntry> BuildMergedDeviceList(
        const std::vector<ParsedAepRecord>& raw_aeps,
        const std::vector<ClassicWin32DeviceRecord>& classic_records,
        bool include_unpaired,
        bool allow_expensive_battery_io,
        bool force_battery_refresh = false) {
        struct MergedBuilder {
            BluetoothDeviceEntry entry{};
            bool has_classic_aep = false;
            bool has_ble_aep = false;
            bool classic_is_paired = false;
            bool ble_is_paired = false;
            bool classic_can_pair = false;
            bool ble_can_pair = false;
            bool classic_is_connected = false;
            bool ble_is_connected = false;
            std::optional<bool> win32_classic_authenticated;
            std::vector<uint64_t> ble_addresses;
            bool has_classic_name = false;
            bool has_paired_name = false;
            std::wstring paired_classic_aep;
            std::wstring paired_ble_aep;
            std::wstring pairable_classic_aep;
            std::wstring pairable_ble_aep;
            std::wstring fallback_classic_aep;
            std::wstring fallback_ble_aep;
        };

        std::vector<MergedBuilder> builders;
        builders.reserve(raw_aeps.size() + (include_unpaired ? ble_adv_records_.size() : 0));

        auto add_unique_aep_id = [](std::vector<std::wstring>& vec, const std::wstring& aep_id) {
            if (aep_id.empty()) {
                return;
            }
            if (std::find(vec.begin(), vec.end(), aep_id) == vec.end()) {
                vec.push_back(aep_id);
            }
        };

        auto add_unique_addr = [](std::vector<uint64_t>& vec, uint64_t addr) {
            if (addr == 0) {
                return;
            }
            if (std::find(vec.begin(), vec.end(), addr) == vec.end()) {
                vec.push_back(addr);
            }
        };

        for (const ParsedAepRecord& rec : raw_aeps) {
            std::wstring rec_name = rec.name;
            if (!rec.is_paired) {
                if (!include_unpaired) {
                    continue;
                }
                if (!rec.can_pair) {
                    continue;
                }
                if (rec.is_ble && rec.le_is_connectable.has_value() && !*rec.le_is_connectable) {
                    continue;
                }
                if (ParseBluetoothMacAddress(rec_name) != 0) {
                    rec_name.clear();
                }
                if (rec_name.empty() && rec.address == 0) {
                    continue;
                }
            }

            // Locate existing builder by matching non-zero address OR matching non-null ContainerId
            auto it = std::find_if(builders.begin(), builders.end(), [&](const MergedBuilder& b) {
                if (rec.address != 0 && b.entry.address != 0 && rec.address == b.entry.address) {
                    return true;
                }
                if (!IsNullGuid(rec.container_id) && !IsNullGuid(b.entry.container_id) &&
                    ::IsEqualGUID(rec.container_id, b.entry.container_id)) {
                    return true;
                }
                return false;
            });

            if (it == builders.end()) {
                MergedBuilder nb{};
                nb.entry.name = rec_name;
                nb.entry.address = rec.address;
                nb.entry.container_id = rec.container_id;
                nb.entry.category = rec.category;
                nb.entry.rssi = rec.rssi;
                nb.has_classic_name = rec.is_classic && !rec_name.empty();
                nb.has_paired_name = rec.is_paired && !rec_name.empty();
                add_unique_aep_id(nb.entry.all_aep_ids, rec.aep_id);

                if (rec.is_classic) {
                    nb.has_classic_aep = true;
                    nb.classic_is_paired = rec.is_paired;
                    nb.classic_can_pair = rec.can_pair;
                    nb.classic_is_connected = rec.is_connected;
                    nb.fallback_classic_aep = rec.aep_id;
                    if (rec.is_paired) {
                        nb.paired_classic_aep = rec.aep_id;
                    }
                    if (rec.can_pair) {
                        nb.pairable_classic_aep = rec.aep_id;
                    }
                } else {
                    nb.has_ble_aep = true;
                    nb.ble_is_paired = rec.is_paired;
                    nb.ble_can_pair = rec.can_pair;
                    nb.ble_is_connected = rec.is_connected;
                    nb.fallback_ble_aep = rec.aep_id;
                    add_unique_addr(nb.ble_addresses, rec.address);
                    if (rec.is_paired) {
                        nb.paired_ble_aep = rec.aep_id;
                    }
                    if (rec.can_pair) {
                        nb.pairable_ble_aep = rec.aep_id;
                    }
                }
                builders.push_back(std::move(nb));
            } else {
                add_unique_aep_id(it->entry.all_aep_ids, rec.aep_id);
                it->entry.category = MergeCategory(it->entry.category, rec.category);
                it->entry.rssi = (std::max)(it->entry.rssi, rec.rssi);

                if (IsNullGuid(it->entry.container_id) && !IsNullGuid(rec.container_id)) {
                    it->entry.container_id = rec.container_id;
                }

                // Prefer Classic BR/EDR public address over BLE random address
                if (rec.address != 0 && (it->entry.address == 0 || (rec.is_classic && !it->has_classic_aep))) {
                    it->entry.address = rec.address;
                }

                // Prefer paired/Classic friendly name over BLE "LE-..." advertisement name
                if (!rec_name.empty()) {
                    const bool upgrade_paired = rec.is_paired && !it->has_paired_name;
                    const bool upgrade_classic = rec.is_classic && !it->has_classic_name &&
                                                 (rec.is_paired || !it->has_paired_name);
                    if (it->entry.name.empty() || upgrade_paired || upgrade_classic) {
                        it->entry.name = rec_name;
                        if (rec.is_classic) {
                            it->has_classic_name = true;
                        }
                        if (rec.is_paired) {
                            it->has_paired_name = true;
                        }
                    }
                }

                if (rec.is_classic) {
                    it->has_classic_aep = true;
                    it->classic_is_paired = it->classic_is_paired || rec.is_paired;
                    it->classic_can_pair = it->classic_can_pair || rec.can_pair;
                    it->classic_is_connected = it->classic_is_connected || rec.is_connected;
                    if (it->fallback_classic_aep.empty()) {
                        it->fallback_classic_aep = rec.aep_id;
                    }
                    if (rec.is_paired && it->paired_classic_aep.empty()) {
                        it->paired_classic_aep = rec.aep_id;
                    }
                    if (rec.can_pair && it->pairable_classic_aep.empty()) {
                        it->pairable_classic_aep = rec.aep_id;
                    }
                } else {
                    it->has_ble_aep = true;
                    it->ble_is_paired = it->ble_is_paired || rec.is_paired;
                    it->ble_can_pair = it->ble_can_pair || rec.can_pair;
                    it->ble_is_connected = it->ble_is_connected || rec.is_connected;
                    add_unique_addr(it->ble_addresses, rec.address);
                    if (it->fallback_ble_aep.empty()) {
                        it->fallback_ble_aep = rec.aep_id;
                    }
                    if (rec.is_paired && it->paired_ble_aep.empty()) {
                        it->paired_ble_aep = rec.aep_id;
                    }
                    if (rec.can_pair && it->pairable_ble_aep.empty()) {
                        it->pairable_ble_aep = rec.aep_id;
                    }
                }
            }
        }

        // Enrich Classic CoD, authenticated pairing state, and connection state from Win32 BTH
        for (const ClassicWin32DeviceRecord& c_rec : classic_records) {
            auto it = std::find_if(builders.begin(), builders.end(), [&](const MergedBuilder& b) {
                return c_rec.address != 0 && b.entry.address == c_rec.address;
            });
            if (it != builders.end()) {
                it->has_classic_aep = true;
                it->win32_classic_authenticated =
                    it->win32_classic_authenticated.value_or(false) || c_rec.is_paired;
                it->classic_is_paired = it->classic_is_paired || c_rec.is_paired;
                if (c_rec.is_paired || include_unpaired) {
                    it->classic_is_connected = it->classic_is_connected || c_rec.is_connected;
                }
                it->entry.category = MergeCategory(it->entry.category, c_rec.category);
                if (it->entry.name.empty() && !c_rec.name.empty()) {
                    it->entry.name = c_rec.name;
                }
            } else if (c_rec.is_paired && !c_rec.name.empty()) {
                MergedBuilder nb{};
                nb.entry.name = c_rec.name;
                nb.entry.address = c_rec.address;
                nb.entry.category = c_rec.category;
                nb.has_classic_aep = true;
                nb.classic_is_paired = true;
                nb.win32_classic_authenticated = true;
                nb.classic_is_connected = c_rec.is_connected;
                builders.push_back(std::move(nb));
            }
        }

        // Enrich or synthesize unpaired BLE devices from active BluetoothLEAdvertisementWatcher
        if (include_unpaired) {
            for (const auto& [adv_addr, adv] : ble_adv_records_) {
                if (adv_addr == 0) {
                    continue;
                }
                const BluetoothDeviceCategory adv_cat = (adv.appearance != 0)
                    ? ClassifyBleAppearance((adv.appearance >> 6) & 0x03FFu, adv.appearance & 0x3Fu)
                    : BluetoothDeviceCategory::Other;

                auto it = std::find_if(builders.begin(), builders.end(), [&](const MergedBuilder& b) {
                    return b.entry.address == adv_addr;
                });
                if (it != builders.end()) {
                    it->has_ble_aep = true;
                    if (it->entry.name.empty() && !adv.local_name.empty() &&
                        ParseBluetoothMacAddress(adv.local_name) == 0) {
                        it->entry.name = adv.local_name;
                    }
                    if (adv.rssi > -127) {
                        it->entry.rssi = (std::max)(it->entry.rssi, adv.rssi);
                    }
                    if (it->entry.category == BluetoothDeviceCategory::Other &&
                        adv_cat != BluetoothDeviceCategory::Other) {
                        it->entry.category = adv_cat;
                    }
                } else if (adv.connectable && !adv.local_name.empty() &&
                           ParseBluetoothMacAddress(adv.local_name) == 0) {
                    MergedBuilder nb{};
                    nb.entry.id = FormatMacColonUpper(adv_addr);
                    nb.entry.address = adv_addr;
                    nb.entry.name = adv.local_name;
                    nb.entry.rssi = adv.rssi;
                    nb.entry.category = adv_cat;
                    nb.has_ble_aep = true;
                    nb.ble_can_pair = true;
                    nb.ble_addresses.push_back(adv_addr);
                    builders.push_back(std::move(nb));
                }
            }
        }

        // Resolve container categories for BLE-only paired entries with Unknown category
        // so orphan system BLE bonds (Phone Link / CrossDeviceService) still identify as Phone/Computer.
        bool need_active_ble_pnp = false;
        for (MergedBuilder& b : builders) {
            if (b.entry.category != BluetoothDeviceCategory::Other) {
                RememberContainerCategory(b.entry.container_id, b.entry.category);
            } else if (!IsNullGuid(b.entry.container_id) && b.ble_is_paired && !b.classic_is_paired) {
                b.entry.category = MergeCategory(
                    b.entry.category, QueryContainerCategoryCached(b.entry.container_id));
            }

            if (!b.entry.IsHostPeer() && !b.classic_is_paired && b.ble_is_paired && b.ble_is_connected) {
                need_active_ble_pnp = true;
            }
        }

        const ActiveBlePnpSnapshot active_ble_pnp = need_active_ble_pnp
            ? QueryActiveBlePnpSnapshot()
            : ActiveBlePnpSnapshot{};

        std::vector<BluetoothDeviceEntry> out;
        out.reserve(builders.size());

        for (MergedBuilder& b : builders) {
            b.entry.name = TrimWhitespace(b.entry.name);
            if (b.entry.name.empty()) {
                continue;
            }

            if (b.entry.IsHostPeer()) {
                const bool classic_paired =
                    b.classic_is_paired && b.win32_classic_authenticated.value_or(true);
                if (classic_paired) {
                    b.entry.is_paired = true;
                    b.entry.can_pair = false;
                    b.entry.is_ble_only = false;
                    // Strictly Classic connection only: ignore passive OS BLE GATT sessions
                    b.entry.is_connected = b.classic_is_connected;
                    b.entry.primary_aep_id = !b.paired_classic_aep.empty()
                        ? b.paired_classic_aep
                        : b.fallback_classic_aep;
                } else if (include_unpaired && b.classic_can_pair &&
                           (!b.pairable_classic_aep.empty() || b.entry.address != 0)) {
                    // Defense 1: Host peer responded to Classic inquiry during active scan -> allow pairing
                    b.entry.is_paired = false;
                    b.entry.can_pair = true;
                    b.entry.is_ble_only = false;
                    b.entry.is_connected = false;
                    b.entry.primary_aep_id = !b.pairable_classic_aep.empty()
                        ? b.pairable_classic_aep
                        : b.fallback_classic_aep;
                } else {
                    // Filter out host peers that only hold background system BLE bonds
                    continue;
                }
            } else {
                b.entry.is_paired = b.classic_is_paired || b.ble_is_paired;
                b.entry.can_pair = b.classic_can_pair || b.ble_can_pair;
                b.entry.is_ble_only = b.entry.is_paired
                    ? !b.classic_is_paired
                    : !b.has_classic_aep;

                if (b.entry.is_paired) {
                    if (!b.entry.is_ble_only) {
                        b.entry.is_connected =
                            b.classic_is_connected || HasOpenPlaybackConnection(b.entry);
                        b.entry.primary_aep_id = !b.paired_classic_aep.empty()
                            ? b.paired_classic_aep
                            : (!b.fallback_classic_aep.empty()
                                   ? b.fallback_classic_aep
                                   : b.paired_ble_aep);
                    } else {
                        b.entry.is_connected =
                            HasConnectedRetainedBleDevice(b.entry.address) ||
                            (b.ble_is_connected &&
                             active_ble_pnp.IsBleDeviceStarted(b.ble_addresses, b.entry.container_id));
                        b.entry.primary_aep_id = !b.paired_ble_aep.empty()
                            ? b.paired_ble_aep
                            : b.fallback_ble_aep;
                    }
                } else {
                    b.entry.is_connected = false;
                    if (!b.pairable_classic_aep.empty()) {
                        b.entry.primary_aep_id = b.pairable_classic_aep;
                    } else if (!b.pairable_ble_aep.empty()) {
                        b.entry.primary_aep_id = b.pairable_ble_aep;
                    } else if (!b.fallback_classic_aep.empty()) {
                        b.entry.primary_aep_id = b.fallback_classic_aep;
                    } else {
                        b.entry.primary_aep_id = b.fallback_ble_aep;
                    }
                }
            }

            b.entry.has_classic = b.has_classic_aep;
            b.entry.has_ble = b.has_ble_aep;

            if (!b.entry.is_paired && ParseBluetoothMacAddress(b.entry.name) != 0) {
                continue;
            }

            if (b.entry.id.empty()) {
                b.entry.id = (b.entry.address != 0)
                    ? FormatMacColonUpper(b.entry.address)
                    : b.entry.primary_aep_id;
            }
            if (b.entry.id.empty()) {
                continue;
            }

            out.push_back(std::move(b.entry));
        }

        const auto now = std::chrono::steady_clock::now();
        bool any_connected_needs_query = false;
        std::vector<uint8_t> needs_battery_query(out.size(), 0);

        for (size_t i = 0; i < out.size(); ++i) {
            BluetoothDeviceEntry& d = out[i];
            if (!d.is_connected || d.IsHostPeer()) {
                d.battery_percent.reset();
                d.batteries.clear();
                battery_cache_.erase(d.id);
                if (d.address != 0) {
                    gatt_battery_attempt_.erase(d.address);
                }
                continue;
            }
            if (!d.is_paired) {
                d.battery_percent.reset();
                d.batteries.clear();
                continue;
            }

            auto cache_it = battery_cache_.find(d.id);
            if (!allow_expensive_battery_io) {
                if (cache_it != battery_cache_.end()) {
                    d.battery_percent = cache_it->second.percent;
                    d.batteries = cache_it->second.batteries;
                } else {
                    d.battery_percent.reset();
                    d.batteries.clear();
                }
            } else if (!force_battery_refresh &&
                       cache_it != battery_cache_.end() &&
                       (now - cache_it->second.updated_at) < kBatteryCacheTtl) {
                d.battery_percent = cache_it->second.percent;
                d.batteries = cache_it->second.batteries;
            } else {
                d.battery_percent.reset();
                d.batteries.clear();
                needs_battery_query[i] = 1;
                any_connected_needs_query = true;
            }
        }

        if (allow_expensive_battery_io && any_connected_needs_query) {
            PopulatePnpBatteryLevels(out, &needs_battery_query);

            for (size_t i = 0; i < out.size(); ++i) {
                if (needs_battery_query[i] == 0) {
                    continue;
                }
                BluetoothDeviceEntry& d = out[i];
                if (!d.is_connected || !d.is_paired || d.IsHostPeer()) {
                    d.battery_percent.reset();
                    d.batteries.clear();
                    continue;
                }
                if (stop_requested_.load(std::memory_order_acquire)) {
                    break;
                }

                // For BLE-capable devices, also check strictly-cached GATT BAS v1.0/v1.1
                // so multi-battery peripherals (split keyboards / dual-battery) and charging
                // status (0x2BED) upgrade single-value PnP readings without radio wakeups.
                const bool pnp_already_multi = d.batteries.size() > 1;
                if (!pnp_already_multi && d.address != 0 && HasBleAepForDevice(d)) {
                    auto gatt_it = gatt_battery_attempt_.find(d.address);
                    const auto gatt_cooldown =
                        (gatt_it != gatt_battery_attempt_.end() && gatt_it->second.had_readings)
                            ? kBatteryCacheTtl
                            : kEmptyGattRetryCooldown;
                    if (force_battery_refresh ||
                        gatt_it == gatt_battery_attempt_.end() ||
                        (now - gatt_it->second.attempted_at) >= gatt_cooldown) {
                        auto gatt_readings = QueryBleGattBatteriesCached(
                            d.address, active_ble_devices_);
                        gatt_battery_attempt_[d.address] = GattBatteryAttempt{
                            now, !gatt_readings.empty()};
                        if (!gatt_readings.empty()) {
                            const bool gatt_richer =
                                d.batteries.empty() ||
                                gatt_readings.size() > d.batteries.size() ||
                                std::any_of(
                                    gatt_readings.begin(),
                                    gatt_readings.end(),
                                    [](const BluetoothBatteryReading& r) {
                                        return r.charging != BluetoothChargingState::Unknown ||
                                               r.role != BluetoothBatteryRole::Primary;
                                    });
                            if (gatt_richer) {
                                d.batteries = std::move(gatt_readings);
                                SyncEntryBatterySummary(d);
                            }
                        }
                    }
                }

                if (d.battery_percent.has_value() || !d.batteries.empty()) {
                    SyncEntryBatterySummary(d);
                    battery_cache_[d.id] = CachedBattery{d.battery_percent, d.batteries, now};
                    continue;
                }

                auto cache_it = battery_cache_.find(d.id);
                if (cache_it != battery_cache_.end()) {
                    if (force_battery_refresh ||
                        (now - cache_it->second.updated_at) >= kBatteryCacheTtl) {
                        battery_cache_.erase(cache_it);
                    } else {
                        d.battery_percent = cache_it->second.percent;
                        d.batteries = cache_it->second.batteries;
                    }
                }
            }
        }

        PopulateBluetoothAudioProfiles(out);
        PopulateBluetoothComPorts(out);

        std::sort(out.begin(), out.end(), [](const BluetoothDeviceEntry& a, const BluetoothDeviceEntry& b) {
            if (a.is_connected != b.is_connected) {
                return a.is_connected > b.is_connected;
            }
            if (a.is_paired != b.is_paired) {
                return a.is_paired > b.is_paired;
            }
            if (!a.is_paired && a.rssi != b.rssi) {
                return a.rssi > b.rssi;
            }
            const int cmp = CompareCaseInsensitive(a.name, b.name);
            if (cmp != 0) {
                return cmp < 0;
            }
            return a.id < b.id;
        });

        return out;
    }

    static void PopulateConnectionSummary(BluetoothSnapshot& snap) {
        snap.connected_count = 0;
        snap.primary_connected_name.clear();
        snap.primary_connected_battery_percent.reset();
        snap.primary_connected_charging = false;
        snap.primary_connected_audio_profiles = BluetoothAudioProfileFlags::None;
        snap.primary_connected_batteries.clear();

        const BluetoothDeviceEntry* first_connected = nullptr;
        const BluetoothDeviceEntry* primary_audio = nullptr;

        for (const BluetoothDeviceEntry& d : snap.devices) {
            if (d.is_paired && d.is_connected) {
                ++snap.connected_count;
                if (first_connected == nullptr) {
                    first_connected = &d;
                }
                if (primary_audio == nullptr &&
                    d.category == BluetoothDeviceCategory::Audio) {
                    primary_audio = &d;
                }
            }
        }

        const BluetoothDeviceEntry* primary =
            (primary_audio != nullptr) ? primary_audio : first_connected;
        if (primary != nullptr) {
            snap.primary_connected_name = primary->name;
            snap.primary_connected_battery_percent = primary->ResolveSummaryBatteryPercent();
            snap.primary_connected_charging = primary->IsAnyBatteryCharging();
            snap.primary_connected_audio_profiles = primary->audio_profiles;
            snap.primary_connected_batteries = primary->batteries;
        }
        snap.connected = (snap.connected_count > 0);
    }

    [[nodiscard]] static bool HasNewlyConnectedDevice(
        const std::vector<BluetoothDeviceEntry>& old_devs,
        const std::vector<BluetoothDeviceEntry>& new_devs) noexcept {
        for (const BluetoothDeviceEntry& nd : new_devs) {
            if (!nd.is_connected) {
                continue;
            }
            bool was_connected = false;
            for (const BluetoothDeviceEntry& od : old_devs) {
                if ((nd.address != 0 && od.address == nd.address) ||
                    (!nd.id.empty() && od.id == nd.id)) {
                    was_connected = od.is_connected;
                    break;
                }
            }
            if (!was_connected) {
                return true;
            }
        }
        return false;
    }

    static bool ClearStaleErrorStatusOnNewConnection(
        BluetoothSnapshot& s,
        const std::vector<BluetoothDeviceEntry>& new_devs) noexcept {
        if (s.status_message.empty() || !HasNewlyConnectedDevice(s.devices, new_devs)) {
            return false;
        }
        if (s.status_message == L"Paired" ||
            s.status_message == L"配对成功" ||
            s.status_message == ZhUi(L"配对成功") ||
            s.status_message == I18n::InternTraditionalUi(L"配对成功")) {
            return false;
        }
        s.status_message.clear();
        return true;
    }

    [[nodiscard]] std::vector<DeviceInformation> QueryPairedAepInfos() noexcept {
        std::vector<DeviceInformation> out;
        auto query_selector = [&](const winrt::hstring& selector) {
            if (selector.empty()) {
                return;
            }
            try {
                const auto infos = DeviceInformation::FindAllAsync(
                    selector,
                    BuildRequestedAepPropertiesIterable(),
                    DeviceInformationKind::AssociationEndpoint).get();
                if (infos) {
                    for (const DeviceInformation& di : infos) {
                        if (di) {
                            out.push_back(di);
                        }
                    }
                }
            } catch (...) {
            }
        };

        try {
            query_selector(BluetoothDevice::GetDeviceSelectorFromPairingState(true));
        } catch (...) {
        }
        try {
            query_selector(BluetoothLEDevice::GetDeviceSelectorFromPairingState(true));
        } catch (...) {
        }
        return out;
    }

    void CheckInboundDisplayPinCompletion() noexcept {
        uint64_t target_addr = 0;
        std::wstring target_dev_id;
        {
            std::lock_guard lock(pairing_mutex_);
            if (!active_pairing_.is_inbound_win32 ||
                active_pairing_.pending_mode != BluetoothPairingMode::DisplayPin) {
                return;
            }
            target_addr = active_pairing_.inbound_params.deviceInfo.Address.ullLong;
            target_dev_id = active_pairing_.device_id;
        }
        if (target_addr == 0) {
            return;
        }

        bool now_paired = false;
        {
            std::lock_guard lock(state_mutex_);
            for (const auto& d : current_snapshot_.devices) {
                if (d.is_paired && d.address == target_addr) {
                    now_paired = true;
                    break;
                }
            }
        }
        if (!now_paired) {
            return;
        }

        {
            std::lock_guard lock(pairing_mutex_);
            if (active_pairing_.is_inbound_win32 &&
                active_pairing_.inbound_params.deviceInfo.Address.ullLong == target_addr) {
                active_pairing_ = ActivePairingSession{};
            }
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.pairing_in_progress = HasActivePairing();
            s.pairing_prompt = {};
            s.busy_device_id.clear();
            s.busy_action_text.clear();
            s.status_message = TrZhEnC(L"配对成功", L"Paired");
            return true;
        });

        EnqueueAutoConnectIfEligible(target_dev_id);
    }

    void EnqueueAutoConnectIfEligible(const std::wstring& device_id) {
        if (device_id.empty()) {
            return;
        }
        const auto dev_opt = FindKnownDevice(device_id);
        if (!dev_opt.has_value() || !dev_opt->CanManualConnect() || dev_opt->is_connected) {
            return;
        }
        Command conn_cmd{};
        conn_cmd.type = CommandType::ConnectDevice;
        conn_cmd.flag = true;
        conn_cmd.device_id = dev_opt->id;
        EnqueueCommand(std::move(conn_cmd));
    }

    void RefreshState(
        bool force_publish,
        bool allow_battery_io = true,
        bool force_battery_refresh = false) noexcept {
        PruneClosedPlaybackConnections();

        bool supported = false;
        bool enabled = false;
        QueryRadioPowerState(supported, enabled);

        if (!enabled) {
            was_radio_enabled_ = false;
            has_radio_adapter_name_ = false;
            EnsureLocalAdapterName(false);
            SyncInboundAuthRegistration(false);
            CloseAllPlaybackConnections();
            CloseAllBleConnections();
            RestoreLocalDiscoverabilityIfModified(true);
            StopDeviceWatcher();
            StopPassiveMonitors();
            AbortActivePairingInternal(false);
            battery_cache_.clear();
            gatt_battery_attempt_.clear();

            std::vector<BluetoothDeviceEntry> paired_devices;
            if (supported) {
                std::vector<ParsedAepRecord> raw_aeps;
                const auto paired_infos = QueryPairedAepInfos();
                raw_aeps.reserve(paired_infos.size());
                for (const DeviceInformation& di : paired_infos) {
                    if (auto parsed = ParseDeviceInformationAep(di)) {
                        parsed->is_connected = false;
                        raw_aeps.push_back(std::move(*parsed));
                    }
                }
                paired_devices = BuildMergedDeviceList(
                    raw_aeps,
                    {},
                    /*include_unpaired=*/false,
                    /*allow_battery_io=*/false,
                    /*force_battery_refresh=*/false);
                for (auto& dev : paired_devices) {
                    dev.is_connected = false;
                    dev.audio_profiles = BluetoothAudioProfileFlags::None;
                    dev.battery_percent.reset();
                    dev.batteries.clear();
                }
            }

            MutateAndPublish(
                [&](BluetoothSnapshot& s) {
                    has_completed_full_probe_ = true;
                    const bool dev_changed = !DeviceListsEqual(s.devices, paired_devices);
                    const bool changed =
                        dev_changed ||
                        s.supported != supported || s.enabled != false || s.scanning != false ||
                        s.discoverable != false || s.local_adapter_name != cached_local_adapter_name_ ||
                        s.connected != false || s.pairing_prompt.IsActive();
                    s.supported = supported;
                    s.enabled = false;
                    s.scanning = false;
                    s.discoverable = false;
                    s.local_adapter_name = cached_local_adapter_name_;
                    s.pairing_in_progress = HasActivePairing();
                    s.connected = false;
                    s.connected_count = 0;
                    s.primary_connected_name.clear();
                    s.primary_connected_battery_percent.reset();
                    s.primary_connected_charging = false;
                    s.primary_connected_audio_profiles = BluetoothAudioProfileFlags::None;
                    s.primary_connected_batteries.clear();
                    s.pairing_prompt = {};
                    s.devices = std::move(paired_devices);
                    return changed;
                },
                force_publish);
            return;
        }

        const bool just_enabled = !was_radio_enabled_;
        was_radio_enabled_ = true;
        EnsureLocalAdapterName(true);
        EnsurePassiveMonitorsRunning();

        if (discovery_active_) {
            EnableLocalDiscoverabilityForSession();
            SyncInboundAuthRegistration(!HasActiveOutboundPairing());
            if (just_enabled && !scan_session_active_) {
                StartTimedDiscoveryScan(true);
            }
        } else {
            SyncInboundAuthRegistration(false);
            RestoreLocalDiscoverabilityIfModified(false);
        }

        // Always query fresh paired AEPs + non-inquiry Classic state on explicit refresh
        std::vector<ParsedAepRecord> raw_aeps;
        const auto paired_infos = QueryPairedAepInfos();
        if (discovery_active_) {
            std::unordered_set<std::wstring> fresh_paired_ids;
            fresh_paired_ids.reserve(paired_infos.size());
            for (const DeviceInformation& di : paired_infos) {
                try {
                    std::wstring id(di.Id());
                    if (!id.empty()) {
                        fresh_paired_ids.insert(id);
                        watched_aeps_.insert_or_assign(std::move(id), di);
                    }
                } catch (...) {
                }
            }

            for (auto it = watched_aeps_.begin(); it != watched_aeps_.end();) {
                auto parsed = ParseDeviceInformationAep(it->second);
                if (!parsed.has_value() ||
                    (parsed->is_paired && fresh_paired_ids.find(it->first) == fresh_paired_ids.end())) {
                    it = watched_aeps_.erase(it);
                } else {
                    raw_aeps.push_back(std::move(*parsed));
                    ++it;
                }
            }
        } else {
            raw_aeps.reserve(paired_infos.size());
            for (const DeviceInformation& di : paired_infos) {
                if (auto parsed = ParseDeviceInformationAep(di)) {
                    raw_aeps.push_back(std::move(*parsed));
                }
            }
        }

        cached_classic_records_ = QueryClassicWin32DevicesNonInquiry(bth_api_);
        cached_classic_time_ = std::chrono::steady_clock::now();

        auto merged_devices = BuildMergedDeviceList(
            raw_aeps,
            cached_classic_records_,
            discovery_active_,
            allow_battery_io,
            force_battery_refresh);

        (void)UpdatePostConnectTracking(merged_devices, allow_battery_io);

        if (scan_session_active_ &&
            (!HasAnyRunningDiscoveryWatcher() ||
             std::chrono::steady_clock::now() >= scan_deadline_)) {
            StopDiscoveryWatchersOnly();
        }

        const bool scanning_now = discovery_active_ && scan_session_active_;
        const bool discoverable_now = discovery_active_ && enabled;
        MutateAndPublish(
            [&](BluetoothSnapshot& s) {
                has_completed_full_probe_ = true;
                const bool status_cleared = ClearStaleErrorStatusOnNewConnection(s, merged_devices);
                const bool dev_changed = !DeviceListsEqual(s.devices, merged_devices);
                const bool meta_changed =
                    s.supported != supported || s.enabled != enabled || s.scanning != scanning_now ||
                    s.discoverable != discoverable_now || s.local_adapter_name != cached_local_adapter_name_;
                s.supported = supported;
                s.enabled = enabled;
                s.scanning = scanning_now;
                s.discoverable = discoverable_now;
                s.local_adapter_name = cached_local_adapter_name_;
                s.devices = std::move(merged_devices);
                PopulateConnectionSummary(s);
                return dev_changed || meta_changed || status_cleared;
            },
            force_publish);

        CheckInboundDisplayPinCompletion();
    }

    void ProcessWatcherDeltas(std::vector<WatcherDelta>& deltas) noexcept {
        if (deltas.empty()) {
            return;
        }

        PruneClosedPlaybackConnections();
        const auto now = std::chrono::steady_clock::now();

        for (WatcherDelta& d : deltas) {
            switch (d.kind) {
                case WatcherDeltaKind::Added:
                    if (d.added_info) {
                        try {
                            watched_aeps_.insert_or_assign(std::wstring(d.added_info.Id()), d.added_info);
                        } catch (...) {
                        }
                    }
                    break;

                case WatcherDeltaKind::Updated:
                    if (d.update_info) {
                        try {
                            const std::wstring id(d.update_info.Id());
                            auto it = watched_aeps_.find(id);
                            if (it != watched_aeps_.end() && it->second) {
                                it->second.Update(d.update_info);
                            }
                        } catch (...) {
                        }
                    }
                    break;

                case WatcherDeltaKind::Removed:
                    if (!d.removed_id.empty()) {
                        watched_aeps_.erase(d.removed_id);
                    }
                    break;

                case WatcherDeltaKind::EnumerationCompleted:
                    // Initial AEP dump finished; keep active 10s scan session alive!
                    break;

                case WatcherDeltaKind::Stopped:
                    if (d.from_ble_watcher) {
                        ble_watcher_.running = false;
                    } else {
                        classic_watcher_.running = false;
                    }
                    break;

                case WatcherDeltaKind::BleAdvReceived:
                    if (d.adv_address != 0) {
                        auto& rec = ble_adv_records_[d.adv_address];
                        if (!d.adv_local_name.empty() &&
                            ParseBluetoothMacAddress(d.adv_local_name) == 0) {
                            rec.local_name = std::move(d.adv_local_name);
                        }
                        if (d.adv_rssi > -127) {
                            rec.rssi = (rec.seen_at == std::chrono::steady_clock::time_point{})
                                ? d.adv_rssi
                                : (std::max)(rec.rssi, d.adv_rssi);
                        }
                        if (d.adv_appearance != 0) {
                            rec.appearance = d.adv_appearance;
                        }
                        rec.connectable = rec.connectable || d.adv_connectable;
                        rec.seen_at = now;
                    }
                    break;

                case WatcherDeltaKind::BleAdvStopped:
                    ble_adv_watcher_.running = false;
                    break;
            }
        }

        if (scan_session_active_) {
            if (!HasAnyRunningDiscoveryWatcher()) {
                scan_session_active_ = false;
            } else if (now >= scan_deadline_) {
                StopDiscoveryWatchersOnly();
            }
        }

        if (!discovery_active_) {
            return;
        }

        bool supported = false;
        bool enabled = false;
        QueryRadioPowerState(supported, enabled);
        if (!enabled) {
            RefreshState(false);
            return;
        }

        if ((now - cached_classic_time_) >= kClassicCacheDuringBurst) {
            cached_classic_records_ = QueryClassicWin32DevicesNonInquiry(bth_api_);
            cached_classic_time_ = now;
        }

        std::vector<ParsedAepRecord> raw_aeps;
        raw_aeps.reserve(watched_aeps_.size());
        for (const auto& kv : watched_aeps_) {
            if (auto parsed = ParseDeviceInformationAep(kv.second)) {
                raw_aeps.push_back(std::move(*parsed));
            }
        }

        auto merged_devices = BuildMergedDeviceList(raw_aeps, cached_classic_records_, true, false);
        const bool newly_connected_in_delta = UpdatePostConnectTracking(merged_devices, false);
        if (newly_connected_in_delta) {
            std::lock_guard lock(queue_mutex_);
            passive_refresh_invalidate_battery_ = true;
            if (!passive_refresh_scheduled_) {
                passive_refresh_scheduled_ = true;
                passive_refresh_deadline_ = now + kPassiveRefreshDebounceWindow;
            }
        }
        const bool scanning_now = discovery_active_ && scan_session_active_;
        const bool discoverable_now = discovery_active_ && enabled;
        EnsureLocalAdapterName(true);

        MutateAndPublish(
            [&](BluetoothSnapshot& s) {
                has_completed_full_probe_ = true;
                const bool status_cleared = ClearStaleErrorStatusOnNewConnection(s, merged_devices);
                const bool dev_changed = !DeviceListsEqual(s.devices, merged_devices);
                const bool meta_changed =
                    s.supported != supported || s.enabled != enabled || s.scanning != scanning_now ||
                    s.discoverable != discoverable_now || s.local_adapter_name != cached_local_adapter_name_;
                if (!dev_changed && !meta_changed && !status_cleared) {
                    return false;
                }
                s.supported = supported;
                s.enabled = enabled;
                s.scanning = scanning_now;
                s.discoverable = discoverable_now;
                s.local_adapter_name = cached_local_adapter_name_;
                s.devices = std::move(merged_devices);
                PopulateConnectionSummary(s);
                return true;
            },
            false);

        CheckInboundDisplayPinCompletion();
    }

    [[nodiscard]] std::optional<BluetoothDeviceEntry> FindKnownDevice(
        std::wstring_view device_id) const {
        std::lock_guard lock(state_mutex_);
        for (const auto& d : current_snapshot_.devices) {
            if (d.id == device_id || d.primary_aep_id == device_id) {
                return d;
            }
        }
        return std::nullopt;
    }

    void InterruptibleSleepMs(uint32_t total_ms) noexcept {
        constexpr uint32_t kStepMs = 50;
        uint32_t elapsed = 0;
        while (elapsed < total_ms && !stop_requested_.load(std::memory_order_acquire)) {
            const uint32_t chunk = (std::min)(kStepMs, total_ms - elapsed);
            ::Sleep(chunk);
            elapsed += chunk;
        }
    }

    void HandleSetRadioPower(bool toggle, bool target_enabled) noexcept {
        bool supported = false;
        bool currently_on = false;
        QueryRadioPowerState(supported, currently_on);
        const bool turn_on = toggle ? !currently_on : target_enabled;

        MutateAndPublish([](BluetoothSnapshot& s) {
            s.radio_busy = true;
            s.status_message.clear();
            return true;
        });
        ClearStatusDeadline();

        if (!turn_on) {
            was_radio_enabled_ = false;
            SyncInboundAuthRegistration(false);
            CloseAllPlaybackConnections();
            CloseAllBleConnections();
            RestoreLocalDiscoverabilityIfModified(true);
            StopDeviceWatcher();
            StopPassiveMonitors();
            AbortActivePairingInternal(false);
            battery_cache_.clear();
            gatt_battery_attempt_.clear();
        }

        const RadioState desired_state = turn_on ? RadioState::On : RadioState::Off;
        for (Radio& r : bt_radios_) {
            try {
                (void)r.SetStateAsync(desired_state).get();
            } catch (...) {
            }
        }

        InterruptibleSleepMs(120);

        MutateAndPublish([](BluetoothSnapshot& s) {
            s.radio_busy = false;
            return false;
        }, false);

        RefreshState(true);
    }

    void HandleSetDiscovery(bool active) noexcept {
        if (discovery_active_ == active) {
            if (active) {
                bool supported = false;
                bool enabled = false;
                QueryRadioPowerState(supported, enabled);
                if (!enabled) {
                    RefreshState(true);
                    return;
                }
                if (!scan_session_active_) {
                    ClearStatusDeadline();
                    EnsureLocalAdapterName(true);
                    MutateAndPublish([&](BluetoothSnapshot& s) {
                        s.supported = supported;
                        s.enabled = true;
                        s.scanning = true;
                        s.discoverable = true;
                        s.local_adapter_name = cached_local_adapter_name_;
                        s.status_message.clear();
                        return true;
                    });
                    EnableLocalDiscoverabilityForSession();
                    SyncInboundAuthRegistration(!HasActiveOutboundPairing());
                    StartTimedDiscoveryScan(false);
                }
                RefreshState(true);
            }
            return;
        }

        discovery_active_ = active;
        if (!active) {
            SyncInboundAuthRegistration(false);
            RestoreLocalDiscoverabilityIfModified(false);
            StopDeviceWatcher();
            RefreshState(true);
            return;
        }

        bool supported = false;
        bool enabled = false;
        QueryRadioPowerState(supported, enabled);
        if (!enabled) {
            RefreshState(true);
            return;
        }

        ClearStatusDeadline();
        EnsureLocalAdapterName(true);
        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.supported = supported;
            s.enabled = true;
            s.scanning = true;
            s.discoverable = true;
            s.local_adapter_name = cached_local_adapter_name_;
            s.status_message.clear();
            return true;
        });

        EnableLocalDiscoverabilityForSession();
        SyncInboundAuthRegistration(!HasActiveOutboundPairing());
        StartTimedDiscoveryScan(true);
        RefreshState(true);
    }

    void HandleRestartDiscovery() noexcept {
        discovery_active_ = true;
        bool supported = false;
        bool enabled = false;
        QueryRadioPowerState(supported, enabled);
        if (!enabled) {
            RefreshState(true);
            return;
        }

        ClearStatusDeadline();
        EnsureLocalAdapterName(true);
        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.supported = supported;
            s.enabled = true;
            s.scanning = true;
            s.discoverable = true;
            s.local_adapter_name = cached_local_adapter_name_;
            s.status_message.clear();
            return true;
        });

        EnableLocalDiscoverabilityForSession();
        SyncInboundAuthRegistration(!HasActiveOutboundPairing());
        StartTimedDiscoveryScan(true);
        RefreshState(true);
    }

    void HandleConnectOrDisconnect(
        const std::wstring& device_id,
        bool connect,
        bool auto_after_pair = false) noexcept {
        if (device_id.empty() || HasActivePairing() || IsDeviceActionBusy()) {
            return;
        }
        bool supported = false;
        bool enabled = false;
        QueryRadioPowerState(supported, enabled);
        if (!enabled) {
            return;
        }

        auto entry_opt = FindKnownDevice(device_id);
        if (!entry_opt.has_value()) {
            RefreshState(false);
            entry_opt = FindKnownDevice(device_id);
            if (!entry_opt.has_value()) {
                return;
            }
        }
        const BluetoothDeviceEntry entry = *entry_opt;
        if (connect && !entry.CanManualConnect()) {
            return;
        }
        if (auto_after_pair && connect && entry.is_connected && entry.is_ble_only) {
            return;
        }
        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.busy_device_id = entry.id;
            s.busy_action_text = connect
                ? TrZhEnC(L"正在连接...", L"Connecting...")
                : TrZhEnC(L"正在断开...", L"Disconnecting...");
            if (!auto_after_pair) {
                s.status_message.clear();
            }
            return true;
        });

        bool audio_ks_handled = false;
        bool apc_handled = false;

        if (connect) {
            if (!entry.is_ble_only) {
                audio_ks_handled =
                    ControlBluetoothAudioTopology(entry.container_id, entry.address, true);
                if (!audio_ks_handled && entry.category == BluetoothDeviceCategory::Audio) {
                    apc_handled = TryOpenAudioPlaybackConnection(entry);
                }
                if (!audio_ks_handled && !apc_handled && entry.address != 0) {
                    (void)WakeClassicBluetoothDevice(bth_api_, entry.address, true);
                }
            } else {
                try {
                    BluetoothLEDevice ble_dev{nullptr};
                    if (entry.address != 0) {
                        auto existing_it = active_ble_devices_.find(entry.address);
                        if (existing_it != active_ble_devices_.end() && existing_it->second) {
                            ble_dev = existing_it->second;
                        } else {
                            ble_dev = BluetoothLEDevice::FromBluetoothAddressAsync(entry.address).get();
                        }
                    } else if (!entry.primary_aep_id.empty()) {
                        ble_dev = BluetoothLEDevice::FromIdAsync(entry.primary_aep_id).get();
                    }
                    if (ble_dev) {
                        uint64_t resolved_addr = entry.address;
                        if (resolved_addr == 0) {
                            try {
                                resolved_addr = ble_dev.BluetoothAddress();
                            } catch (...) {
                            }
                        }
                        if (resolved_addr != 0) {
                            active_ble_devices_.insert_or_assign(resolved_addr, ble_dev);
                            try {
                                if (auto gatt_sess = GattSession::FromDeviceIdAsync(
                                        ble_dev.BluetoothDeviceId()).get()) {
                                    if (gatt_sess.CanMaintainConnection()) {
                                        gatt_sess.MaintainConnection(true);
                                    }
                                    active_gatt_sessions_.insert_or_assign(
                                        resolved_addr, std::move(gatt_sess));
                                }
                            } catch (...) {
                            }
                        }
                        (void)ble_dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
                    }
                } catch (...) {
                }
            }
        } else {
            CloseBleConnectionByAddress(entry.address);
            const bool apc_closed = ClosePlaybackConnectionsForDevice(entry);
            audio_ks_handled =
                ControlBluetoothAudioTopology(entry.container_id, entry.address, false);

            if (!entry.is_ble_only && entry.address != 0) {
                if (audio_ks_handled || apc_closed) {
                    InterruptibleSleepMs(120);
                }
                (void)DisconnectClassicAclViaIoctl(bth_api_, entry.address);
            }
        }

        std::optional<BluetoothDeviceEntry> updated_opt;
        bool achieved = false;
        constexpr uint32_t kPollIntervalMs = 250;
        const uint32_t max_wait_ms = connect ? 4000u : 1500u;
        uint32_t waited_ms = 0;
        bool midway_wake_sent = false;

        while (waited_ms < max_wait_ms && !stop_requested_.load(std::memory_order_acquire)) {
            InterruptibleSleepMs(kPollIntervalMs);
            waited_ms += kPollIntervalMs;
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            RefreshState(false, false);
            updated_opt = FindKnownDevice(entry.id);
            if (updated_opt.has_value() && (updated_opt->is_connected == connect)) {
                achieved = true;
                break;
            }
            if (connect && !midway_wake_sent && waited_ms >= 1000u &&
                !entry.is_ble_only && audio_ks_handled && !apc_handled && entry.address != 0) {
                midway_wake_sent = true;
                (void)WakeClassicBluetoothDevice(bth_api_, entry.address, false);
            }
        }

        if (connect && achieved && !stop_requested_.load(std::memory_order_acquire)) {
            battery_cache_.erase(entry.id);
            if (entry.address != 0) {
                gatt_battery_attempt_.erase(entry.address);
            }
            RefreshState(false, true, true);
        }

        std::wstring result_msg;
        if (auto_after_pair) {
            result_msg = TrZhEnC(L"配对成功", L"Paired");
        } else if (!achieved) {
            if (!connect && entry.is_ble_only && updated_opt.has_value() && updated_opt->is_connected) {
                result_msg = TrZhEnC(
                    L"BLE 外设由系统自动休眠管理",
                    L"BLE input device is managed automatically by Windows");
            } else if (connect) {
                result_msg = TrZhEnC(
                    L"连接失败，请确认设备已开机且在附近",
                    L"Make sure the device is turned on and in range");
            } else {
                result_msg = TrZhEnC(
                    L"无法断开当前设备",
                    L"Unable to disconnect current device");
            }
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.busy_device_id.clear();
            s.busy_action_text.clear();
            s.status_message = std::move(result_msg);
            return true;
        });
    }

    void HandlePairDevice(const std::wstring& device_id) noexcept {
        if (device_id.empty() || HasActivePairing() || IsDeviceActionBusy()) {
            return;
        }

        auto entry_opt = FindKnownDevice(device_id);
        if (!entry_opt.has_value() ||
            (entry_opt->primary_aep_id.empty() && entry_opt->address == 0)) {
            return;
        }
        const BluetoothDeviceEntry entry = *entry_opt;

        // Temporarily suspend Win32 inbound auth hook so WinRT CustomPairing owns the ceremony
        SyncInboundAuthRegistration(false);

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.pairing_in_progress = true;
            s.busy_device_id = entry.id;
            s.busy_action_text = TrZhEnC(L"正在配对...", L"Pairing...");
            s.status_message.clear();
            s.pairing_prompt = {};
            return true;
        });

        DeviceInformation di = ResolveAepDeviceInformation(
            entry.primary_aep_id, entry.address, entry.is_ble_only);
        if (!di) {
            SyncInboundAuthRegistration(discovery_active_);
            MutateAndPublish([&](BluetoothSnapshot& s) {
                s.pairing_in_progress = HasActivePairing();
                s.busy_device_id.clear();
                s.busy_action_text.clear();
                s.status_message = TrZhEnC(
                    L"配对失败，请确认设备处于配对模式",
                    L"Pairing failed");
                return true;
            });
            return;
        }

        try {
            const auto pairing = di.Pairing();
            if (!pairing) {
                SyncInboundAuthRegistration(discovery_active_);
                MutateAndPublish([&](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    s.status_message = TrZhEnC(
                        L"配对失败，请确认设备处于配对模式",
                        L"Pairing failed");
                    return true;
                });
                return;
            }

            if (pairing.IsPaired()) {
                SyncInboundAuthRegistration(discovery_active_);
                MutateAndPublish([this](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    return false;
                }, false);
                RefreshState(true);
                return;
            }

            const auto custom = pairing.Custom();
            if (!custom) {
                SyncInboundAuthRegistration(discovery_active_);
                MutateAndPublish([&](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    s.status_message = TrZhEnC(
                        L"配对失败，请确认设备处于配对模式",
                        L"Pairing failed");
                    return true;
                });
                return;
            }

            const uint64_t session_id =
                next_pairing_session_id_.fetch_add(1, std::memory_order_relaxed) + 1;
            auto weak_self = weak_from_this();

            const winrt::event_token req_token = custom.PairingRequested(
                [weak_self, session_id, dev_id = entry.id, dev_name = entry.name](
                    const DeviceInformationCustomPairing&,
                    const DevicePairingRequestedEventArgs& args) {
                    auto self = weak_self.lock();
                    if (!self || self->stop_requested_.load(std::memory_order_acquire)) {
                        return;
                    }

                    DevicePairingKinds kind = DevicePairingKinds::None;
                    try {
                        kind = args.PairingKind();
                    } catch (...) {
                        return;
                    }

                    if (kind == DevicePairingKinds::ConfirmOnly) {
                        try {
                            args.Accept();
                        } catch (...) {
                        }
                        return;
                    }

                    if (kind == DevicePairingKinds::DisplayPin) {
                        std::wstring pin_str;
                        try {
                            pin_str = std::wstring(args.Pin());
                        } catch (...) {
                        }
                        const uint64_t req_id =
                            self->next_pairing_request_id_.fetch_add(1, std::memory_order_relaxed) + 1;
                        self->MutateAndPublish([&](BluetoothSnapshot& s) {
                            s.pairing_in_progress = self->HasActivePairing();
                            s.pairing_prompt = BluetoothPairingPrompt{
                                req_id,
                                BluetoothPairingMode::DisplayPin,
                                dev_id,
                                dev_name,
                                pin_str};
                            return true;
                        });
                        try {
                            args.Accept();
                        } catch (...) {
                        }
                        return;
                    }

                    if (kind == DevicePairingKinds::ConfirmPinMatch ||
                        kind == DevicePairingKinds::ProvidePin ||
                        kind == DevicePairingKinds::ProvidePasswordCredential) {
                        const BluetoothPairingMode mode =
                            (kind == DevicePairingKinds::ConfirmPinMatch)
                                ? BluetoothPairingMode::ConfirmPinMatch
                                : BluetoothPairingMode::ProvidePin;
                        const bool is_password_cred =
                            (kind == DevicePairingKinds::ProvidePasswordCredential);
                        std::wstring pin_str;
                        if (mode == BluetoothPairingMode::ConfirmPinMatch) {
                            try {
                                pin_str = std::wstring(args.Pin());
                            } catch (...) {
                            }
                        }

                        std::shared_ptr<ScopedPairingDeferral> def_guard;
                        try {
                            def_guard = std::make_shared<ScopedPairingDeferral>(args.GetDeferral());
                        } catch (...) {
                            return;
                        }

                        const uint64_t req_id =
                            self->next_pairing_request_id_.fetch_add(1, std::memory_order_relaxed) + 1;
                        bool stored = false;
                        {
                            std::lock_guard lock(self->pairing_mutex_);
                            if (self->active_pairing_.session_id == session_id) {
                                self->active_pairing_.pending_request_id = req_id;
                                self->active_pairing_.pending_mode = mode;
                                self->active_pairing_.pending_is_password_cred = is_password_cred;
                                self->active_pairing_.pending_args = args;
                                self->active_pairing_.pending_deferral = def_guard;
                                stored = true;
                            }
                        }

                        if (!stored) {
                            def_guard->Complete();
                            return;
                        }

                        self->MutateAndPublish([&](BluetoothSnapshot& s) {
                            s.pairing_in_progress = self->HasActivePairing();
                            s.pairing_prompt = BluetoothPairingPrompt{
                                req_id, mode, dev_id, dev_name, pin_str};
                            return true;
                        });
                        return;
                    }

                    // Unsupported pairing ceremony
                    {
                        std::lock_guard lock(self->pairing_mutex_);
                        if (self->active_pairing_.session_id == session_id) {
                            self->active_pairing_.unsupported_ceremony = true;
                        }
                    }
                });

            {
                std::lock_guard lock(pairing_mutex_);
                active_pairing_ = ActivePairingSession{};
                active_pairing_.session_id = session_id;
                active_pairing_.device_id = entry.id;
                active_pairing_.device_name = entry.name;
                active_pairing_.custom_pairing = custom;
                active_pairing_.requested_token = req_token;
            }

            const DevicePairingKinds ceremonies =
                DevicePairingKinds::ConfirmOnly |
                DevicePairingKinds::DisplayPin |
                DevicePairingKinds::ProvidePin |
                DevicePairingKinds::ConfirmPinMatch |
                DevicePairingKinds::ProvidePasswordCredential;

            auto op = custom.PairAsync(ceremonies, DevicePairingProtectionLevel::Default);
            {
                std::lock_guard lock(pairing_mutex_);
                if (active_pairing_.session_id == session_id) {
                    active_pairing_.pair_op = op;
                }
            }

            op.Completed([weak_self, session_id](
                             const IAsyncOperation<DevicePairingResult>& async_op,
                             AsyncStatus async_st) {
                auto self = weak_self.lock();
                if (!self) {
                    return;
                }
                int32_t pair_st = -1;
                if (async_st == AsyncStatus::Completed) {
                    try {
                        if (const auto res = async_op.GetResults()) {
                            pair_st = static_cast<int32_t>(res.Status());
                        }
                    } catch (...) {
                    }
                }
                Command done_cmd{};
                done_cmd.type = CommandType::PairCompleted;
                done_cmd.request_or_session_id = session_id;
                done_cmd.async_status = static_cast<int32_t>(async_st);
                done_cmd.pairing_status = pair_st;
                self->EnqueueCommand(std::move(done_cmd));
            });
        } catch (...) {
            AbortActivePairingInternal(false);
            SyncInboundAuthRegistration(discovery_active_);
            MutateAndPublish([&](BluetoothSnapshot& s) {
                s.pairing_in_progress = HasActivePairing();
                s.pairing_prompt = {};
                s.busy_device_id.clear();
                s.busy_action_text.clear();
                s.status_message = TrZhEnC(
                    L"配对失败，请确认设备处于配对模式",
                    L"Pairing failed");
                return true;
            });
        }
    }

    void HandleInboundAuthRequest(const BLUETOOTH_AUTHENTICATION_CALLBACK_PARAMS& params) noexcept {
        if (bth_api_.SendAuthenticationResponseEx == nullptr) {
            return;
        }
        const uint64_t addr = params.deviceInfo.Address.ullLong;
        if (addr == 0) {
            return;
        }

        if (!discovery_active_ || HasActivePairing() || IsDeviceActionBusy()) {
            BLUETOOTH_AUTHENTICATE_RESPONSE reject{};
            reject.bthAddressRemote = params.deviceInfo.Address;
            reject.authMethod = params.authenticationMethod;
            reject.negativeResponse = TRUE;
            (void)bth_api_.SendAuthenticationResponseEx(nullptr, &reject);
            return;
        }

        const std::wstring dev_id = FormatMacColonUpper(addr);
        std::wstring dev_name = TrimWhitespace(params.deviceInfo.szName);
        if (dev_name.empty()) {
            if (auto known = FindKnownDevice(dev_id)) {
                dev_name = known->name;
            }
        }
        if (dev_name.empty()) {
            dev_name = dev_id;
        }

        if (params.authenticationMethod == BLUETOOTH_AUTHENTICATION_METHOD_NUMERIC_COMPARISON &&
            params.ioCapability == BLUETOOTH_IO_CAPABILITY_NOINPUTNOOUTPUT) {
            // ConfirmOnly / Just-Works inbound pairing: auto-accept per design decision A2
            BLUETOOTH_AUTHENTICATE_RESPONSE resp{};
            resp.bthAddressRemote = params.deviceInfo.Address;
            resp.authMethod = params.authenticationMethod;
            resp.numericCompInfo.NumericValue = params.Numeric_Value;
            resp.negativeResponse = FALSE;
            if (bth_api_.SendAuthenticationResponseEx(nullptr, &resp) == ERROR_SUCCESS) {
                InterruptibleSleepMs(200);
                RefreshState(true);
            }
            return;
        }

        BluetoothPairingMode mode = BluetoothPairingMode::None;
        std::wstring pin_str;

        switch (params.authenticationMethod) {
            case BLUETOOTH_AUTHENTICATION_METHOD_NUMERIC_COMPARISON:
                mode = BluetoothPairingMode::ConfirmPinMatch;
                pin_str = std::format(
                    L"{:06d}", static_cast<unsigned int>(params.Numeric_Value % 1000000u));
                break;

            case BLUETOOTH_AUTHENTICATION_METHOD_PASSKEY_NOTIFICATION: {
                mode = BluetoothPairingMode::DisplayPin;
                pin_str = std::format(
                    L"{:06d}", static_cast<unsigned int>(params.Passkey % 1000000u));
                BLUETOOTH_AUTHENTICATE_RESPONSE notify_ack{};
                notify_ack.bthAddressRemote = params.deviceInfo.Address;
                notify_ack.authMethod = params.authenticationMethod;
                notify_ack.passkeyInfo.passkey = params.Passkey;
                notify_ack.negativeResponse = FALSE;
                (void)bth_api_.SendAuthenticationResponseEx(nullptr, &notify_ack);
                break;
            }

            case BLUETOOTH_AUTHENTICATION_METHOD_LEGACY:
            case BLUETOOTH_AUTHENTICATION_METHOD_PASSKEY:
                mode = BluetoothPairingMode::ProvidePin;
                break;

            default: {
                BLUETOOTH_AUTHENTICATE_RESPONSE reject{};
                reject.bthAddressRemote = params.deviceInfo.Address;
                reject.authMethod = params.authenticationMethod;
                reject.negativeResponse = TRUE;
                (void)bth_api_.SendAuthenticationResponseEx(nullptr, &reject);
                return;
            }
        }

        const uint64_t session_id =
            next_pairing_session_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t req_id =
            next_pairing_request_id_.fetch_add(1, std::memory_order_relaxed) + 1;

        {
            std::lock_guard lock(pairing_mutex_);
            active_pairing_ = ActivePairingSession{};
            active_pairing_.session_id = session_id;
            active_pairing_.device_id = dev_id;
            active_pairing_.device_name = dev_name;
            active_pairing_.pending_request_id = req_id;
            active_pairing_.pending_mode = mode;
            active_pairing_.is_inbound_win32 = true;
            active_pairing_.inbound_params = params;
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.pairing_in_progress = HasActivePairing();
            s.busy_device_id = dev_id;
            s.busy_action_text = TrZhEnC(L"正在配对...", L"Pairing...");
            s.status_message.clear();
            s.pairing_prompt = BluetoothPairingPrompt{
                req_id, mode, dev_id, dev_name, pin_str};
            return true;
        });
    }

    void HandleSubmitPairing(uint64_t request_id, bool accept, const std::wstring& pin) noexcept {
        if (request_id == 0) {
            return;
        }

        bool is_inbound = false;
        BLUETOOTH_AUTHENTICATION_CALLBACK_PARAMS inbound_params{};
        std::wstring inbound_dev_id;

        BluetoothPairingMode mode = BluetoothPairingMode::None;
        bool is_password_cred = false;
        DevicePairingRequestedEventArgs args{nullptr};
        std::shared_ptr<ScopedPairingDeferral> def_guard;
        IAsyncOperation<DevicePairingResult> op_to_cancel{nullptr};
        bool matched_deferral = false;

        {
            std::lock_guard lock(pairing_mutex_);
            if (active_pairing_.session_id != 0) {
                if (active_pairing_.is_inbound_win32 &&
                    active_pairing_.pending_request_id == request_id) {
                    is_inbound = true;
                    mode = active_pairing_.pending_mode;
                    inbound_params = active_pairing_.inbound_params;
                    inbound_dev_id = active_pairing_.device_id;
                    active_pairing_ = ActivePairingSession{};
                } else {
                    if (active_pairing_.pending_request_id == request_id &&
                        active_pairing_.pending_deferral) {
                        mode = active_pairing_.pending_mode;
                        is_password_cred = active_pairing_.pending_is_password_cred;
                        args = std::move(active_pairing_.pending_args);
                        def_guard = std::move(active_pairing_.pending_deferral);
                        active_pairing_.pending_request_id = 0;
                        active_pairing_.pending_mode = BluetoothPairingMode::None;
                        active_pairing_.pending_is_password_cred = false;
                        matched_deferral = true;
                    }
                    if (!accept) {
                        op_to_cancel = active_pairing_.pair_op;
                    }
                }
            }
        }

        if (is_inbound) {
            DWORD auth_err = ERROR_CANCELLED;
            if (bth_api_.SendAuthenticationResponseEx != nullptr &&
                inbound_params.deviceInfo.Address.ullLong != 0) {
                BLUETOOTH_AUTHENTICATE_RESPONSE resp{};
                resp.bthAddressRemote = inbound_params.deviceInfo.Address;
                resp.authMethod = inbound_params.authenticationMethod;
                resp.negativeResponse = accept ? FALSE : TRUE;

                if (accept) {
                    if (inbound_params.authenticationMethod ==
                        BLUETOOTH_AUTHENTICATION_METHOD_NUMERIC_COMPARISON) {
                        resp.numericCompInfo.NumericValue = inbound_params.Numeric_Value;
                    } else if (inbound_params.authenticationMethod ==
                               BLUETOOTH_AUTHENTICATION_METHOD_PASSKEY) {
                        uint32_t pk = 0;
                        for (wchar_t ch : pin) {
                            if (ch >= L'0' && ch <= L'9') {
                                pk = pk * 10u + static_cast<uint32_t>(ch - L'0');
                            }
                        }
                        resp.passkeyInfo.passkey = pk;
                    } else if (inbound_params.authenticationMethod ==
                               BLUETOOTH_AUTHENTICATION_METHOD_LEGACY) {
                        const size_t max_len = (std::min)(pin.size(), static_cast<size_t>(BTH_MAX_PIN_SIZE));
                        for (size_t i = 0; i < max_len; ++i) {
                            resp.pinInfo.pin[i] = static_cast<UCHAR>(pin[i] & 0xFFu);
                        }
                        resp.pinInfo.pinLength = static_cast<UCHAR>(max_len);
                    }
                }
                auth_err = bth_api_.SendAuthenticationResponseEx(nullptr, &resp);
            }

            if (!accept) {
                MutateAndPublish([this](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.pairing_prompt = {};
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    s.status_message.clear();
                    return true;
                });
                return;
            }

            if (auth_err == ERROR_SUCCESS) {
                InterruptibleSleepMs(250);
                MutateAndPublish([&](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.pairing_prompt = {};
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    s.status_message = TrZhEnC(L"配对成功", L"Paired");
                    return false;
                }, false);
                RefreshState(true);
                EnqueueAutoConnectIfEligible(inbound_dev_id);
            } else {
                MutateAndPublish([&](BluetoothSnapshot& s) {
                    s.pairing_in_progress = HasActivePairing();
                    s.pairing_prompt = {};
                    s.busy_device_id.clear();
                    s.busy_action_text.clear();
                    s.status_message = (auth_err == WAIT_TIMEOUT)
                        ? TrZhEnC(L"配对超时", L"Pairing timed out")
                        : TrZhEnC(L"配对失败，请在设备上重试", L"Pairing failed");
                    return true;
                });
            }
            return;
        }

        if (matched_deferral) {
            if (accept && args) {
                try {
                    if (mode == BluetoothPairingMode::ProvidePin) {
                        if (!pin.empty()) {
                            if (is_password_cred) {
                                PasswordCredential cred;
                                cred.Password(pin);
                                args.AcceptWithPasswordCredential(cred);
                            } else {
                                args.Accept(pin);
                            }
                        }
                    } else if (mode == BluetoothPairingMode::ConfirmPinMatch) {
                        args.Accept();
                    }
                } catch (...) {
                }
            }
            if (def_guard) {
                def_guard->Complete();
            }
        }

        if (!accept && op_to_cancel) {
            try {
                op_to_cancel.Cancel();
            } catch (...) {
            }
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.pairing_in_progress = HasActivePairing();
            if (s.pairing_prompt.request_id == request_id) {
                s.pairing_prompt = {};
                return true;
            }
            return false;
        }, false);
    }

    void HandlePairCompleted(
        uint64_t session_id,
        int32_t raw_async_status,
        int32_t raw_pairing_status) noexcept {
        ActivePairingSession finished{};
        {
            std::lock_guard lock(pairing_mutex_);
            if (active_pairing_.session_id != session_id) {
                return;
            }
            finished = std::move(active_pairing_);
            active_pairing_ = ActivePairingSession{};
        }

        if (finished.pending_deferral) {
            finished.pending_deferral->Complete();
            finished.pending_deferral.reset();
        }
        if (finished.custom_pairing && finished.requested_token.value != 0) {
            try {
                finished.custom_pairing.PairingRequested(finished.requested_token);
            } catch (...) {
            }
        }

        SyncInboundAuthRegistration(discovery_active_);

        const auto async_st = static_cast<AsyncStatus>(raw_async_status);
        const auto pair_st = static_cast<DevicePairingResultStatus>(raw_pairing_status);

        if (async_st == AsyncStatus::Canceled ||
            pair_st == DevicePairingResultStatus::PairingCanceled) {
            MutateAndPublish([this](BluetoothSnapshot& s) {
                s.pairing_in_progress = HasActivePairing();
                s.pairing_prompt = {};
                s.busy_device_id.clear();
                s.busy_action_text.clear();
                s.status_message.clear();
                return true;
            });
            return;
        }

        if (async_st == AsyncStatus::Completed &&
            (pair_st == DevicePairingResultStatus::Paired ||
             pair_st == DevicePairingResultStatus::AlreadyPaired)) {
            MutateAndPublish([&](BluetoothSnapshot& s) {
                s.pairing_in_progress = HasActivePairing();
                s.pairing_prompt = {};
                s.busy_device_id.clear();
                s.busy_action_text.clear();
                s.status_message = TrZhEnC(L"配对成功", L"Paired");
                return false;
            }, false);

            RefreshState(true);
            EnqueueAutoConnectIfEligible(finished.device_id);
            return;
        }

        std::wstring err_msg;
        switch (pair_st) {
            case DevicePairingResultStatus::AuthenticationTimeout:
                err_msg = TrZhEnC(L"配对超时", L"Pairing timed out");
                break;
            case DevicePairingResultStatus::AuthenticationFailure:
            case DevicePairingResultStatus::InvalidCeremonyData:
                err_msg = TrZhEnC(L"PIN 码验证失败", L"PIN verification failed");
                break;
            case DevicePairingResultStatus::RemoteDeviceHasAssociation:
                err_msg = TrZhEnC(
                    L"设备仍保留旧配对记录，请重置设备后重试",
                    L"Reset pairing on the device and try again");
                break;
            case DevicePairingResultStatus::ConnectionRejected:
            case DevicePairingResultStatus::RejectedByHandler:
                err_msg = TrZhEnC(
                    L"设备拒绝了配对请求",
                    L"Pairing rejected by device");
                break;
            default:
                if (finished.unsupported_ceremony) {
                    err_msg = TrZhEnC(
                        L"不支持此设备的配对方式",
                        L"Unsupported pairing method");
                } else {
                    err_msg = TrZhEnC(
                        L"配对失败，请确认设备处于配对模式",
                        L"Pairing failed");
                }
                break;
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.pairing_in_progress = HasActivePairing();
            s.pairing_prompt = {};
            s.busy_device_id.clear();
            s.busy_action_text.clear();
            s.status_message = std::move(err_msg);
            return true;
        });
    }

    void HandleUnpairDevice(const std::wstring& device_id) noexcept {
        if (device_id.empty() || HasActivePairing() || IsDeviceActionBusy()) {
            return;
        }

        auto entry_opt = FindKnownDevice(device_id);
        if (!entry_opt.has_value()) {
            return;
        }
        const BluetoothDeviceEntry entry = *entry_opt;

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.busy_device_id = entry.id;
            s.busy_action_text = TrZhEnC(L"正在取消配对...", L"Removing...");
            s.status_message.clear();
            return true;
        });

        (void)ClosePlaybackConnectionsForDevice(entry);
        CloseBleConnectionByAddress(entry.address);
        RememberContainerCategory(entry.container_id, entry.category);

        std::vector<std::wstring> aep_ids = entry.all_aep_ids;
        if (aep_ids.empty() && !entry.primary_aep_id.empty()) {
            aep_ids.push_back(entry.primary_aep_id);
        }

        bool classic_unpaired = false;
        bool classic_failed = false;
        bool ble_unpaired = false;
        bool ble_failed = false;
        bool had_classic_aep = false;
        bool had_ble_aep = false;

        auto try_unpair_di = [&](const DeviceInformation& di, bool is_ble_aep) {
            bool& target_unpaired = is_ble_aep ? ble_unpaired : classic_unpaired;
            bool& target_failed = is_ble_aep ? ble_failed : classic_failed;
            if (!di) {
                target_failed = true;
                return;
            }
            const auto pairing = di.Pairing();
            if (pairing && pairing.IsPaired()) {
                const auto res = pairing.UnpairAsync().get();
                if (res) {
                    const auto st = res.Status();
                    if (st == DeviceUnpairingResultStatus::Unpaired ||
                        st == DeviceUnpairingResultStatus::AlreadyUnpaired) {
                        target_unpaired = true;
                    } else {
                        target_failed = true;
                    }
                } else {
                    target_failed = true;
                }
            } else {
                target_unpaired = true;
            }
        };

        for (const std::wstring& aep_id : aep_ids) {
            if (aep_id.empty()) {
                continue;
            }
            const bool is_ble_aep =
                StartsWithCaseInsensitive(aep_id, L"BluetoothLE#") ||
                (entry.is_ble_only && !StartsWithCaseInsensitive(aep_id, L"Bluetooth#"));
            if (is_ble_aep) {
                had_ble_aep = true;
            } else {
                had_classic_aep = true;
            }
            try {
                try_unpair_di(ResolveAepDeviceInformation(aep_id, 0, is_ble_aep), is_ble_aep);
            } catch (...) {
                if (is_ble_aep) {
                    ble_failed = true;
                } else {
                    classic_failed = true;
                }
            }
            watched_aeps_.erase(aep_id);
        }

        if (aep_ids.empty() && entry.address != 0) {
            if (entry.is_ble_only) {
                had_ble_aep = true;
            } else {
                had_classic_aep = true;
            }
            try {
                if (const auto di = ResolveAepDeviceInformation(L"", entry.address, entry.is_ble_only)) {
                    try_unpair_di(di, entry.is_ble_only);
                }
            } catch (...) {
                if (entry.is_ble_only) {
                    ble_failed = true;
                } else {
                    classic_failed = true;
                }
            }
        }

        if (!entry.is_ble_only && entry.address != 0 && bth_api_.RemoveDevice != nullptr) {
            BLUETOOTH_ADDRESS bt_addr{};
            bt_addr.ullLong = entry.address;
            const DWORD rm_err = bth_api_.RemoveDevice(&bt_addr);
            if (rm_err == ERROR_SUCCESS || rm_err == ERROR_NOT_FOUND) {
                classic_unpaired = true;
                classic_failed = false;
            } else if (!had_classic_aep && !classic_unpaired) {
                classic_failed = true;
            }
        }

        // Defense 2: For Phone/Computer, succeed whenever Classic unpair succeeded (or was already absent),
        // ignoring failures on OS-locked BLE endpoints (e.g. CrossDeviceService / Phone Link).
        bool unpair_failed = false;
        if (entry.IsHostPeer()) {
            unpair_failed = classic_failed && !classic_unpaired;
        } else if (entry.is_ble_only) {
            unpair_failed = ble_failed || (had_ble_aep && !ble_unpaired);
        } else {
            unpair_failed = classic_failed || ble_failed || (!classic_unpaired && !ble_unpaired);
        }

        battery_cache_.erase(entry.id);
        if (entry.address != 0) {
            gatt_battery_attempt_.erase(entry.address);
            ble_adv_records_.erase(entry.address);
        }

        MutateAndPublish([&](BluetoothSnapshot& s) {
            s.busy_device_id.clear();
            s.busy_action_text.clear();
            if (unpair_failed) {
                s.status_message = TrZhEnC(L"取消配对失败", L"Failed to remove device");
            }
            return false;
        }, false);

        RefreshState(true);
    }

    void WorkerLoop() noexcept {
        const HRESULT ro_hr = ::RoInitialize(RO_INIT_MULTITHREADED);
        const bool should_uninit_ro = SUCCEEDED(ro_hr);
        HRESULT co_hr = E_FAIL;
        if (!should_uninit_ro) {
            co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        }
        const bool should_uninit_co = SUCCEEDED(co_hr);

        EnumerateRadios();

        while (!stop_requested_.load(std::memory_order_acquire)) {
            std::vector<Command> cmd_batch;
            std::vector<WatcherDelta> watcher_batch;
            bool scan_expired = false;
            bool status_expired = false;
            bool passive_refresh_due = false;
            bool passive_invalidate_battery = false;
            bool settle_refresh_due = false;

            {
                std::unique_lock lock(queue_mutex_);
                while (!stop_requested_.load(std::memory_order_relaxed)) {
                    if (!pending_commands_.empty()) {
                        cmd_batch.swap(pending_commands_);
                        break;
                    }

                    const auto now = std::chrono::steady_clock::now();
                    if (watcher_flush_scheduled_ && now >= watcher_flush_deadline_) {
                        watcher_batch.swap(pending_watcher_deltas_);
                        watcher_flush_scheduled_ = false;
                        break;
                    }
                    if (passive_refresh_scheduled_ && now >= passive_refresh_deadline_) {
                        passive_refresh_scheduled_ = false;
                        passive_invalidate_battery = passive_refresh_invalidate_battery_;
                        passive_refresh_invalidate_battery_ = false;
                        passive_refresh_due = true;
                        break;
                    }
                    if (settle_checks_remaining_ > 0 && now >= settle_deadline_) {
                        --settle_checks_remaining_;
                        if (settle_checks_remaining_ > 0) {
                            settle_deadline_ = now + kPostConnectSettleSecondDelay;
                        }
                        settle_refresh_due = true;
                        break;
                    }
                    if (scan_session_active_ && now >= scan_deadline_) {
                        if (!pending_watcher_deltas_.empty()) {
                            watcher_batch.swap(pending_watcher_deltas_);
                        }
                        watcher_flush_scheduled_ = false;
                        scan_expired = true;
                        break;
                    }
                    if (has_status_deadline_ && now >= status_message_deadline_) {
                        has_status_deadline_ = false;
                        status_expired = true;
                        break;
                    }

                    bool has_next_wake = false;
                    std::chrono::steady_clock::time_point next_wake{};
                    auto consider_deadline = [&](std::chrono::steady_clock::time_point tp) {
                        if (!has_next_wake || tp < next_wake) {
                            next_wake = tp;
                            has_next_wake = true;
                        }
                    };

                    if (watcher_flush_scheduled_) {
                        consider_deadline(watcher_flush_deadline_);
                    }
                    if (passive_refresh_scheduled_) {
                        consider_deadline(passive_refresh_deadline_);
                    }
                    if (settle_checks_remaining_ > 0) {
                        consider_deadline(settle_deadline_);
                    }
                    if (scan_session_active_) {
                        consider_deadline(scan_deadline_);
                    }
                    if (has_status_deadline_) {
                        consider_deadline(status_message_deadline_);
                    }

                    if (has_next_wake) {
                        queue_cv_.wait_until(lock, next_wake);
                    } else {
                        queue_cv_.wait(lock);
                    }
                }
            }

            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }

            bool has_discovery_refresh_cmd = false;
            for (const Command& c : cmd_batch) {
                if (c.type == CommandType::SetDiscovery ||
                    c.type == CommandType::RestartDiscovery) {
                    has_discovery_refresh_cmd = true;
                    break;
                }
            }

            for (const Command& cmd : cmd_batch) {
                if (stop_requested_.load(std::memory_order_acquire)) {
                    break;
                }
                switch (cmd.type) {
                    case CommandType::Refresh:
                        if (!has_discovery_refresh_cmd) {
                            RefreshState(true);
                        }
                        break;
                    case CommandType::SetRadioEnabled:
                        HandleSetRadioPower(false, cmd.flag);
                        break;
                    case CommandType::ToggleRadio:
                        HandleSetRadioPower(true, false);
                        break;
                    case CommandType::SetDiscovery:
                        HandleSetDiscovery(cmd.flag);
                        break;
                    case CommandType::RestartDiscovery:
                        HandleRestartDiscovery();
                        break;
                    case CommandType::ConnectDevice:
                        HandleConnectOrDisconnect(cmd.device_id, true, cmd.flag);
                        break;
                    case CommandType::DisconnectDevice:
                        HandleConnectOrDisconnect(cmd.device_id, false);
                        break;
                    case CommandType::PairDevice:
                        HandlePairDevice(cmd.device_id);
                        break;
                    case CommandType::PairCompleted:
                        HandlePairCompleted(
                            cmd.request_or_session_id, cmd.async_status, cmd.pairing_status);
                        break;
                    case CommandType::InboundAuthRequest:
                        HandleInboundAuthRequest(cmd.inbound_auth_params);
                        break;
                    case CommandType::UnpairDevice:
                        HandleUnpairDevice(cmd.device_id);
                        break;
                    case CommandType::SubmitPairing:
                        HandleSubmitPairing(cmd.request_or_session_id, cmd.flag, cmd.pin);
                        break;
                    case CommandType::CancelPairing:
                        AbortActivePairingInternal(true);
                        SyncInboundAuthRegistration(discovery_active_);
                        break;
                }
            }

            if (scan_expired && scan_session_active_) {
                StopDiscoveryWatchersOnly();
            }

            if (!watcher_batch.empty() && !stop_requested_.load(std::memory_order_acquire)) {
                ProcessWatcherDeltas(watcher_batch);
            }

            if (passive_refresh_due && !stop_requested_.load(std::memory_order_acquire)) {
                RefreshState(false, true, passive_invalidate_battery);
            }

            if (settle_refresh_due && !stop_requested_.load(std::memory_order_acquire)) {
                RefreshState(false, true, true);
            }

            if (scan_expired && !stop_requested_.load(std::memory_order_acquire)) {
                MutateAndPublish(
                    [](BluetoothSnapshot& s) {
                        if (!s.scanning) {
                            return false;
                        }
                        s.scanning = false;
                        return true;
                    },
                    false);
            }

            if (status_expired && !stop_requested_.load(std::memory_order_acquire)) {
                MutateAndPublish(
                    [](BluetoothSnapshot& s) {
                        if (s.status_message.empty()) {
                            return false;
                        }
                        s.status_message.clear();
                        return true;
                    },
                    false);
            }
        }

        SyncInboundAuthRegistration(false);
        StopDeviceWatcher();
        StopPassiveMonitors();
        AbortActivePairingInternal(false);
        RestoreLocalDiscoverabilityIfModified(false);
        CloseAllPlaybackConnections();
        CloseAllBleConnections();
        ClearRadioSubscriptions();

        if (should_uninit_co) {
            ::CoUninitialize();
        }
        if (should_uninit_ro) {
            ::RoUninitialize();
        }
    }
};

// ============================================================================
// BluetoothService Public Methods
// ============================================================================

BluetoothService::BluetoothService()
    : impl_(std::make_shared<Impl>()) {}

BluetoothService::~BluetoothService() noexcept {
    Stop();
}

bool BluetoothService::Start(StateChangedCallback callback) {
    if (!impl_) {
        impl_ = std::make_shared<Impl>();
    }
    if (callback) {
        std::lock_guard lock(impl_->state_mutex_);
        impl_->state_changed_callback_ = std::move(callback);
    }
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    if (impl_->worker_thread_.joinable()) {
        try {
            impl_->worker_thread_.join();
        } catch (...) {
        }
    }

    {
        std::lock_guard lock(impl_->queue_mutex_);
        impl_->stop_requested_.store(false, std::memory_order_release);
        impl_->pending_commands_.clear();
        impl_->pending_watcher_deltas_.clear();
        impl_->watcher_flush_scheduled_ = false;
        impl_->passive_refresh_scheduled_ = false;
        impl_->passive_refresh_invalidate_battery_ = false;
        impl_->has_status_deadline_ = false;
        impl_->discovery_active_ = false;
        impl_->scan_session_active_ = false;
        if (impl_->desired_discovery_before_start_) {
            Impl::Command disc_cmd{};
            disc_cmd.type = Impl::CommandType::SetDiscovery;
            disc_cmd.flag = true;
            impl_->pending_commands_.push_back(std::move(disc_cmd));
        } else {
            impl_->pending_commands_.push_back(Impl::Command{Impl::CommandType::Refresh});
        }
    }

    // Worker thread is joined above; reset worker-exclusive passive tracking before respawn.
    impl_->has_baseline_connections_ = false;
    impl_->settle_checks_remaining_ = 0;
    impl_->last_connected_non_host_ids_.clear();

    // Prime initial Bluetooth support & radio power state synchronously via lightweight
    // Win32/CfgMgr32 checks before spawning the async WinRT worker so the first Quick Settings
    // frame renders the Bluetooth tile in its final slot without post-open reordering.
    {
        bool need_seed = false;
        {
            std::lock_guard lock(impl_->state_mutex_);
            need_seed = !impl_->has_completed_full_probe_;
        }
        if (need_seed) {
            const bool win32_radio_on = HasActiveWin32BluetoothRadio(impl_->bth_api_);
            const bool supported = win32_radio_on || HasPresentBluetoothClassDevice();
            std::lock_guard lock(impl_->state_mutex_);
            if (!impl_->has_completed_full_probe_) {
                impl_->current_snapshot_.supported = supported;
                impl_->current_snapshot_.enabled = win32_radio_on;
            }
        }
    }

    running_.store(true, std::memory_order_release);
    try {
        std::shared_ptr<Impl> self = impl_;
        impl_->worker_thread_ = std::thread([self]() {
            self->WorkerLoop();
        });
        return true;
    } catch (...) {
        running_.store(false, std::memory_order_release);
        return false;
    }
}

void BluetoothService::Stop() noexcept {
    if (!impl_) {
        running_.store(false, std::memory_order_release);
        return;
    }
    if (!running_.load(std::memory_order_acquire) && !impl_->worker_thread_.joinable()) {
        return;
    }

    {
        std::lock_guard lock(impl_->queue_mutex_);
        impl_->stop_requested_.store(true, std::memory_order_release);
    }

    std::shared_ptr<ScopedPairingDeferral> pending_def;
    IAsyncOperation<DevicePairingResult> pending_op{nullptr};
    {
        std::lock_guard lock(impl_->pairing_mutex_);
        pending_def = std::move(impl_->active_pairing_.pending_deferral);
        pending_op = impl_->active_pairing_.pair_op;
    }
    if (pending_def) {
        pending_def->Complete();
        pending_def.reset();
    }
    if (pending_op) {
        try {
            pending_op.Cancel();
        } catch (...) {
        }
    }

    impl_->queue_cv_.notify_all();

    if (impl_->worker_thread_.joinable()) {
        try {
            impl_->worker_thread_.join();
        } catch (...) {
        }
    }

    running_.store(false, std::memory_order_release);
}

void BluetoothService::SetStateChangedCallback(StateChangedCallback callback) {
    if (impl_) {
        std::lock_guard lock(impl_->state_mutex_);
        impl_->state_changed_callback_ = std::move(callback);
    }
}

BluetoothSnapshot BluetoothService::GetSnapshot() const {
    if (!impl_) {
        return {};
    }
    std::lock_guard lock(impl_->state_mutex_);
    return impl_->current_snapshot_;
}

void BluetoothService::RequestRefreshAsync() {
    if (impl_ && IsRunning()) {
        impl_->EnqueueCommand(Impl::Command{Impl::CommandType::Refresh});
    }
}

void BluetoothService::SetEnabledAsync(bool enabled) {
    if (impl_ && IsRunning()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::SetRadioEnabled;
        cmd.flag = enabled;
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::ToggleEnabledAsync() {
    if (impl_ && IsRunning()) {
        impl_->EnqueueCommand(Impl::Command{Impl::CommandType::ToggleRadio});
    }
}

void BluetoothService::SetDiscoveryActive(bool active) {
    if (!impl_) {
        return;
    }
    if (IsRunning()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::SetDiscovery;
        cmd.flag = active;
        impl_->EnqueueCommand(std::move(cmd));
    } else {
        std::lock_guard lock(impl_->queue_mutex_);
        impl_->desired_discovery_before_start_ = active;
    }
}

void BluetoothService::RestartDiscoveryScanAsync() {
    if (impl_ && IsRunning()) {
        impl_->EnqueueCommand(Impl::Command{Impl::CommandType::RestartDiscovery});
    }
}

void BluetoothService::ConnectDeviceAsync(std::wstring device_id) {
    if (impl_ && IsRunning() && !device_id.empty()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::ConnectDevice;
        cmd.device_id = std::move(device_id);
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::DisconnectDeviceAsync(std::wstring device_id) {
    if (impl_ && IsRunning() && !device_id.empty()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::DisconnectDevice;
        cmd.device_id = std::move(device_id);
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::PairDeviceAsync(std::wstring device_id) {
    if (impl_ && IsRunning() && !device_id.empty()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::PairDevice;
        cmd.device_id = std::move(device_id);
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::UnpairDeviceAsync(std::wstring device_id) {
    if (impl_ && IsRunning() && !device_id.empty()) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::UnpairDevice;
        cmd.device_id = std::move(device_id);
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::SubmitPairingResponse(uint64_t request_id, bool accept, std::wstring pin) {
    if (impl_ && IsRunning() && request_id != 0) {
        Impl::Command cmd{};
        cmd.type = Impl::CommandType::SubmitPairing;
        cmd.request_or_session_id = request_id;
        cmd.flag = accept;
        cmd.pin = std::move(pin);
        impl_->EnqueueCommand(std::move(cmd));
    }
}

void BluetoothService::CancelActivePairing() {
    if (impl_ && IsRunning()) {
        impl_->EnqueueCommand(Impl::Command{Impl::CommandType::CancelPairing});
    }
}

} // namespace liteshell::os
