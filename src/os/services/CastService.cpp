#include "os/pch.h"
#include "os/services/CastService.h"

#include <devpkey.h>
#include <devpropdef.h>
#include <devquery.h>

#include <cwctype>
#include <deque>

namespace liteshell::os {

namespace {

// ============================================================================
// Verified AEP Protocol GUIDs
// ============================================================================

// Wi-Fi Direct AEP protocol: {0407d24e-53de-4c9a-9ba1-9ced54641188}
constexpr GUID kProtocolWiFiDirect = {
    0x0407d24e, 0x53de, 0x4c9a, {0x9b, 0xa1, 0x9c, 0xed, 0x54, 0x64, 0x11, 0x88}};

// Miracast-over-Infrastructure (MS-MICE / _display._tcp.local):
// {67aecac7-23ef-4c2b-8cf1-ff94c012ce60}
constexpr GUID kProtocolInfraCast = {
    0x67aecac7, 0x23ef, 0x4c2b, {0x8c, 0xf1, 0xff, 0x94, 0xc0, 0x12, 0xce, 0x60}};

// ============================================================================
// Verified WFDSConMgr.dll C ABI Types & Function Signatures
// ============================================================================

enum class WfdsEventType : uint32_t {
    CeremonyRequired            = 0,
    CeremonyComplete            = 1,
    TransportConnectionComplete = 2,
    GlobalSessionStarted        = 3,
    SessionDisconnected         = 4,
    TransportDisconnected       = 5,
    SessionConnectionFailed     = 6,
    TransportConnectionFailed   = 7,
    SessionAborted              = 8,
    TransportAborted            = 9,
    AllowRemoteInputChanged     = 10,
    SessionConnected            = 11,
    UibcSupportStateChanged     = 12,
};

enum class WfdsCeremonyType : uint32_t {
    JustWorks  = 0,
    PushButton = 1,
    PinDisplay = 2,
    PinEntry   = 3,
};

enum class WfdsSessionState : uint32_t {
    Disconnected   = 0,
    Connecting1    = 1,
    Connecting2    = 2,
    Connected      = 3,
    Disconnecting1 = 4,
    Disconnecting2 = 5,
    Error          = 6,
};

enum class WfdsUibcState : uint32_t {
    Unknown           = 0,
    NotSupported      = 1,
    DisabledByPolicy  = 2,
    SupportedDisabled = 3,
    SupportedEnabled  = 4,
    SupportedActive   = 5,
};

struct WfdsNotification {
    uint32_t TotalSizeBytes;
    WfdsEventType Type;
    union {
        WfdsCeremonyType Ceremony;
        WfdsUibcState Uibc;
        uint32_t ErrorCode;
        uint32_t RawU32[3];
        uint8_t RawBytes[12];
    } Data;
    uint32_t DeviceIdOffset;
    uint32_t DeviceIdLengthBytes;
    uint8_t Flag;
    uint8_t Reserved[3];
};

static_assert(sizeof(WfdsNotification) == 0x20);
static_assert(offsetof(WfdsNotification, Type) == 0x04);
static_assert(offsetof(WfdsNotification, Data) == 0x08);
static_assert(offsetof(WfdsNotification, DeviceIdOffset) == 0x14);
static_assert(offsetof(WfdsNotification, DeviceIdLengthBytes) == 0x18);
static_assert(offsetof(WfdsNotification, Flag) == 0x1C);

using PFN_WfdsNotificationCallback = VOID(WINAPI*)(
    const WfdsNotification* notification,
    void* context);

struct WfdsOpenSessionParams {
    uint8_t Version = 1;
    uint8_t Pad0[7]{};
    PFN_WfdsNotificationCallback Callback = nullptr;
    void* Context = nullptr;
    uint8_t EnableNotifications = 1;
    uint8_t DisablePairingUi = 0;
    uint8_t Pad1[6]{};
};

static_assert(sizeof(WfdsOpenSessionParams) == 0x20);
static_assert(offsetof(WfdsOpenSessionParams, Callback) == 0x08);
static_assert(offsetof(WfdsOpenSessionParams, Context) == 0x10);
static_assert(offsetof(WfdsOpenSessionParams, EnableNotifications) == 0x18);
static_assert(offsetof(WfdsOpenSessionParams, DisablePairingUi) == 0x19);

struct WfdsConnectParams {
    uint8_t Version = 1;
    uint8_t Pad[3]{};
    uint32_t TransportBitmask = 0x01;
    uint32_t ConnectionSource = 0;
    GUID CorrelationId{};
};

static_assert(sizeof(WfdsConnectParams) == 0x1C);
static_assert(offsetof(WfdsConnectParams, TransportBitmask) == 0x04);
static_assert(offsetof(WfdsConnectParams, ConnectionSource) == 0x08);
static_assert(offsetof(WfdsConnectParams, CorrelationId) == 0x0C);

struct WfdsAllowRemoteInputParams {
    uint8_t Version = 1;
    uint8_t AllowRemoteInput = 0;
};

static_assert(sizeof(WfdsAllowRemoteInputParams) == 2);
static_assert(offsetof(WfdsAllowRemoteInputParams, AllowRemoteInput) == 1);

struct WfdsTransportInfo {
    uint32_t Type;
    uint32_t State;
    uint32_t InterfaceIdOffset;
    uint32_t InterfaceIdLengthBytes;
};

static_assert(sizeof(WfdsTransportInfo) == 0x10);

struct WfdsSessionStatus {
    WfdsSessionState State;
    WfdsUibcState Uibc;
    uint32_t TransportInfoOffset;
    uint32_t TransportInfoCount;
    uint32_t TransportDataSizeBytes;
    WfdsTransportInfo Transports[2];
};

static_assert(sizeof(WfdsSessionStatus) == 0x34);
static_assert(offsetof(WfdsSessionStatus, Uibc) == 0x04);
static_assert(offsetof(WfdsSessionStatus, Transports) == 0x14);

struct WfdsOpenSessionInfo {
    uint32_t DeviceIdOffset;
    uint32_t DeviceIdLengthBytes;
    WfdsSessionState State;
    WfdsUibcState Uibc;
    uint32_t TransportInfoOffset;
    uint32_t TransportInfoCount;
    uint32_t TransportDataSizeBytes;
};

static_assert(sizeof(WfdsOpenSessionInfo) == 0x1C);

struct WfdsOpenSessionList {
    uint8_t Version;
    uint8_t Pad[3];
    uint32_t TotalSizeBytes;
    uint32_t SessionCount;
    WfdsOpenSessionInfo Sessions[1];
};

static_assert(offsetof(WfdsOpenSessionList, TotalSizeBytes) == 0x04);
static_assert(offsetof(WfdsOpenSessionList, SessionCount) == 0x08);
static_assert(offsetof(WfdsOpenSessionList, Sessions) == 0x0C);

using PFN_WFDSConMgrOpenSessionContext = DWORD(WINAPI*)(
    PCWSTR device_id,
    const WfdsOpenSessionParams* params,
    HANDLE* session_handle_out);

using PFN_WFDSConMgrOpenSessionContextForNotification = DWORD(WINAPI*)(
    const WfdsOpenSessionParams* params,
    HANDLE* session_handle_out);

using PFN_WFDSConMgrCloseSessionContext = DWORD(WINAPI*)(HANDLE session_handle);

using PFN_WFDSConMgrConnect = DWORD(WINAPI*)(
    HANDLE session_handle,
    const WfdsConnectParams* connect_params);

using PFN_WFDSConMgrDisconnect = DWORD(WINAPI*)(HANDLE session_handle);

using PFN_WFDSConMgrQueryStatus = DWORD(WINAPI*)(
    HANDLE session_handle,
    uint32_t* status_size_bytes_out,
    WfdsSessionStatus** status_out);

using PFN_WFDSConMgrGetOpenSessionList = DWORD(WINAPI*)(
    WfdsOpenSessionList** session_list_out);

using PFN_WFDSConMgrFreeMemory = DWORD(WINAPI*)(void* memory);

using PFN_WFDSConMgrSetAllowRemoteInput = DWORD(WINAPI*)(
    HANDLE session_handle,
    const WfdsAllowRemoteInputParams* params);

using PFN_WFDSConMgrReadCeremonyData = DWORD(WINAPI*)(
    HANDLE session_handle,
    uint32_t* data_size_bytes_out,
    void** data_out);

using PFN_WFDSConMgrWriteCeremonyData = DWORD(WINAPI*)(
    HANDLE session_handle,
    uint32_t data_size_bytes,
    const void* data);

// Optional hardware Miracast capability probes
using PFN_D3DKMTNetDispQueryMiracastDisplayDeviceSupport = LONG(WINAPI*)(void* out_support);
using PFN_IsMiracastSupportedByWlan = BOOLEAN(WINAPI*)();

struct WfdsApiTable {
    HMODULE module = nullptr;
    PFN_WFDSConMgrOpenSessionContext OpenSessionContext = nullptr;
    PFN_WFDSConMgrOpenSessionContextForNotification OpenSessionContextForNotification = nullptr;
    PFN_WFDSConMgrCloseSessionContext CloseSessionContext = nullptr;
    PFN_WFDSConMgrConnect Connect = nullptr;
    PFN_WFDSConMgrDisconnect Disconnect = nullptr;
    PFN_WFDSConMgrQueryStatus QueryStatus = nullptr;
    PFN_WFDSConMgrGetOpenSessionList GetOpenSessionList = nullptr;
    PFN_WFDSConMgrFreeMemory FreeMemory = nullptr;
    PFN_WFDSConMgrSetAllowRemoteInput SetAllowRemoteInput = nullptr;
    PFN_WFDSConMgrReadCeremonyData ReadCeremonyData = nullptr;
    PFN_WFDSConMgrWriteCeremonyData WriteCeremonyData = nullptr;

    bool Load() noexcept {
        if (module != nullptr) {
            return IsCoreReady();
        }
        module = ::LoadLibraryExW(L"WFDSConMgr.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            return false;
        }
        OpenSessionContext = reinterpret_cast<PFN_WFDSConMgrOpenSessionContext>(
            ::GetProcAddress(module, "WFDSConMgrOpenSessionContext"));
        OpenSessionContextForNotification =
            reinterpret_cast<PFN_WFDSConMgrOpenSessionContextForNotification>(
                ::GetProcAddress(module, "WFDSConMgrOpenSessionContextForNotification"));
        CloseSessionContext = reinterpret_cast<PFN_WFDSConMgrCloseSessionContext>(
            ::GetProcAddress(module, "WFDSConMgrCloseSessionContext"));
        Connect = reinterpret_cast<PFN_WFDSConMgrConnect>(
            ::GetProcAddress(module, "WFDSConMgrConnect"));
        Disconnect = reinterpret_cast<PFN_WFDSConMgrDisconnect>(
            ::GetProcAddress(module, "WFDSConMgrDisconnect"));
        QueryStatus = reinterpret_cast<PFN_WFDSConMgrQueryStatus>(
            ::GetProcAddress(module, "WFDSConMgrQueryStatus"));
        GetOpenSessionList = reinterpret_cast<PFN_WFDSConMgrGetOpenSessionList>(
            ::GetProcAddress(module, "WFDSConMgrGetOpenSessionList"));
        FreeMemory = reinterpret_cast<PFN_WFDSConMgrFreeMemory>(
            ::GetProcAddress(module, "WFDSConMgrFreeMemory"));
        SetAllowRemoteInput = reinterpret_cast<PFN_WFDSConMgrSetAllowRemoteInput>(
            ::GetProcAddress(module, "WFDSConMgrSetAllowRemoteInput"));
        ReadCeremonyData = reinterpret_cast<PFN_WFDSConMgrReadCeremonyData>(
            ::GetProcAddress(module, "WFDSConMgrReadCeremonyData"));
        WriteCeremonyData = reinterpret_cast<PFN_WFDSConMgrWriteCeremonyData>(
            ::GetProcAddress(module, "WFDSConMgrWriteCeremonyData"));
        return IsCoreReady();
    }

    void Unload() noexcept {
        OpenSessionContext = nullptr;
        OpenSessionContextForNotification = nullptr;
        CloseSessionContext = nullptr;
        Connect = nullptr;
        Disconnect = nullptr;
        QueryStatus = nullptr;
        GetOpenSessionList = nullptr;
        FreeMemory = nullptr;
        SetAllowRemoteInput = nullptr;
        ReadCeremonyData = nullptr;
        WriteCeremonyData = nullptr;
        if (module != nullptr) {
            ::FreeLibrary(module);
            module = nullptr;
        }
    }

    [[nodiscard]] bool IsCoreReady() const noexcept {
        return module != nullptr &&
               OpenSessionContext != nullptr &&
               CloseSessionContext != nullptr &&
               Connect != nullptr &&
               Disconnect != nullptr &&
               GetOpenSessionList != nullptr &&
               FreeMemory != nullptr;
    }
};

// ============================================================================
// Property Key Resolution & Utility Helpers
// ============================================================================

struct AepPropertyKeys {
    DEVPROPKEY protocol_id{};
    DEVPROPKEY item_name_display{};
    DEVPROPKEY is_paired{};
    DEVPROPKEY is_connected{};
    DEVPROPKEY is_present{};
    DEVPROPKEY wfd_services{};
    bool has_protocol_id = false;
    bool has_item_name_display = false;
    bool has_is_paired = false;
    bool has_is_connected = false;
    bool has_is_present = false;
    bool has_wfd_services = false;

    static bool ResolveKey(PCWSTR canonical_name, DEVPROPKEY& out_key) noexcept {
        PROPERTYKEY pk{};
        if (FAILED(::PSGetPropertyKeyFromName(canonical_name, &pk))) {
            return false;
        }
        out_key.fmtid = pk.fmtid;
        out_key.pid = pk.pid;
        return true;
    }

    void Initialize() noexcept {
        has_protocol_id = ResolveKey(L"System.Devices.Aep.ProtocolId", protocol_id);
        has_item_name_display = ResolveKey(L"System.ItemNameDisplay", item_name_display);
        if (!has_item_name_display) {
            item_name_display.fmtid = PKEY_ItemNameDisplay.fmtid;
            item_name_display.pid = PKEY_ItemNameDisplay.pid;
            has_item_name_display = true;
        }
        has_is_paired = ResolveKey(L"System.Devices.Aep.IsPaired", is_paired);
        has_is_connected = ResolveKey(L"System.Devices.Aep.IsConnected", is_connected);
        has_is_present = ResolveKey(L"System.Devices.Aep.IsPresent", is_present);
        has_wfd_services = ResolveKey(L"System.Devices.WiFiDirect.Services", wfd_services);
    }
};

[[nodiscard]] std::wstring ToLowerCopy(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ContainsIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view text) {
    size_t start = 0;
    while (start < text.size() && std::iswspace(text[start]) != 0) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && std::iswspace(text[end - 1]) != 0) {
        --end;
    }
    return std::wstring(text.substr(start, end - start));
}

[[nodiscard]] std::wstring FallbackDisplayNameFromAepId(std::wstring_view aep_id) {
    if (aep_id.empty()) {
        return {};
    }
    const size_t hash_pos = aep_id.find_last_of(L"#\\/");
    if (hash_pos != std::wstring_view::npos && hash_pos + 1 < aep_id.size()) {
        return std::wstring(aep_id.substr(hash_pos + 1));
    }
    return std::wstring(aep_id);
}

[[nodiscard]] std::wstring ExtractWideStringBounded(
    const void* base_ptr,
    size_t total_size_bytes,
    uint32_t offset_bytes,
    uint32_t length_bytes) noexcept {
    if (base_ptr == nullptr || length_bytes < sizeof(wchar_t)) {
        return {};
    }
    if (total_size_bytes != 0) {
        if (offset_bytes > total_size_bytes ||
            length_bytes > total_size_bytes - offset_bytes) {
            return {};
        }
    }
    const auto* byte_ptr = static_cast<const uint8_t*>(base_ptr) + offset_bytes;
    const size_t char_count = static_cast<size_t>(length_bytes) / sizeof(wchar_t);
    std::wstring result(char_count, L'\0');
    std::memcpy(result.data(), byte_ptr, char_count * sizeof(wchar_t));
    while (!result.empty() && result.back() == L'\0') {
        result.pop_back();
    }
    return result;
}

[[nodiscard]] std::wstring DecodeCeremonyPinBuffer(const void* data, uint32_t byte_len) {
    if (data == nullptr || byte_len == 0) {
        return {};
    }
    const auto* bytes = static_cast<const uint8_t*>(data);

    // Detect UTF-16LE (even length, ASCII code unit followed by NUL high byte)
    const bool looks_utf16 =
        (byte_len >= 2) &&
        ((byte_len % sizeof(wchar_t)) == 0) &&
        (bytes[0] >= 0x20 && bytes[0] <= 0x7E) &&
        (bytes[1] == 0x00);

    if (looks_utf16) {
        const size_t count = static_cast<size_t>(byte_len) / sizeof(wchar_t);
        std::wstring wide(count, L'\0');
        std::memcpy(wide.data(), bytes, count * sizeof(wchar_t));
        while (!wide.empty() && wide.back() == L'\0') {
            wide.pop_back();
        }
        return TrimWhitespace(wide);
    }

    // Fallback: UTF-8 / ASCII byte buffer
    size_t len = byte_len;
    while (len > 0 && bytes[len - 1] == 0) {
        --len;
    }
    if (len == 0) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, reinterpret_cast<const char*>(bytes), static_cast<int>(len), nullptr, 0);
    if (needed > 0) {
        std::wstring wide(static_cast<size_t>(needed), L'\0');
        (void)::MultiByteToWideChar(
            CP_UTF8, 0, reinterpret_cast<const char*>(bytes), static_cast<int>(len), wide.data(), needed);
        return TrimWhitespace(wide);
    }
    return {};
}

[[nodiscard]] bool ReadDevPropBool(
    const DEVPROPERTY* prop,
    bool default_value) noexcept {
    if (prop == nullptr || prop->Buffer == nullptr) {
        return default_value;
    }
    if (prop->Type == DEVPROP_TYPE_BOOLEAN && prop->BufferSize >= sizeof(DEVPROP_BOOLEAN)) {
        const auto val = *static_cast<const DEVPROP_BOOLEAN*>(prop->Buffer);
        return val != DEVPROP_FALSE;
    }
    return default_value;
}

[[nodiscard]] std::wstring ReadDevPropString(const DEVPROPERTY* prop) {
    if (prop == nullptr || prop->Buffer == nullptr || prop->BufferSize < sizeof(wchar_t)) {
        return {};
    }
    if (prop->Type != DEVPROP_TYPE_STRING) {
        return {};
    }
    const size_t char_count = prop->BufferSize / sizeof(wchar_t);
    std::wstring text(char_count, L'\0');
    std::memcpy(text.data(), prop->Buffer, char_count * sizeof(wchar_t));
    while (!text.empty() && text.back() == L'\0') {
        text.pop_back();
    }
    return TrimWhitespace(text);
}

[[nodiscard]] bool HasMiracastWfdService(const DEVPROPERTY* prop) noexcept {
    if (prop == nullptr || prop->Buffer == nullptr || prop->BufferSize < sizeof(wchar_t)) {
        return false;
    }
    if (prop->Type == DEVPROP_TYPE_STRING) {
        const size_t char_count = prop->BufferSize / sizeof(wchar_t);
        std::wstring_view sv(static_cast<const wchar_t*>(prop->Buffer), char_count);
        if (const size_t nul = sv.find(L'\0'); nul != std::wstring_view::npos) {
            sv = sv.substr(0, nul);
        }
        return ContainsIgnoreCase(sv, L"miracast") || ContainsIgnoreCase(sv, L"wifidisplay");
    }
    if (prop->Type == DEVPROP_TYPE_STRING_LIST) {
        const auto* chars = static_cast<const wchar_t*>(prop->Buffer);
        const size_t total_chars = prop->BufferSize / sizeof(wchar_t);
        size_t pos = 0;
        while (pos < total_chars) {
            if (chars[pos] == L'\0') {
                break;
            }
            size_t end = pos;
            while (end < total_chars && chars[end] != L'\0') {
                ++end;
            }
            const std::wstring_view item(chars + pos, end - pos);
            if (ContainsIgnoreCase(item, L"miracast") || ContainsIgnoreCase(item, L"wifidisplay")) {
                return true;
            }
            pos = end + 1;
        }
    }
    return false;
}

[[nodiscard]] CastSessionState MapSessionState(WfdsSessionState state) noexcept {
    switch (state) {
        case WfdsSessionState::Disconnected:   return CastSessionState::Disconnected;
        case WfdsSessionState::Connecting1:
        case WfdsSessionState::Connecting2:    return CastSessionState::Connecting;
        case WfdsSessionState::Connected:      return CastSessionState::Connected;
        case WfdsSessionState::Disconnecting1:
        case WfdsSessionState::Disconnecting2: return CastSessionState::Disconnecting;
        case WfdsSessionState::Error:          return CastSessionState::Error;
        default:                               return CastSessionState::Disconnected;
    }
}

void ApplyUibcState(WfdsUibcState uibc, bool& out_supported, bool& out_enabled) noexcept {
    const uint32_t v = static_cast<uint32_t>(uibc);
    out_supported = (v > 2u);
    out_enabled = (v == 4u || v == 5u);
}

[[nodiscard]] std::wstring FormatSystemError(DWORD code) {
    if (code == 0) {
        return {};
    }
    LPWSTR msg_buf = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER |
                        FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD len = ::FormatMessageW(
        flags,
        nullptr,
        code,
        0,
        reinterpret_cast<LPWSTR>(&msg_buf),
        0,
        nullptr);
    std::wstring result;
    if (len > 0 && msg_buf != nullptr) {
        result = TrimWhitespace(std::wstring_view(msg_buf, len));
        ::LocalFree(msg_buf);
    }
    if (result.empty()) {
        result = std::format(L"0x{:08X}", code);
    }
    return result;
}

[[nodiscard]] bool ProbeCastSupport(bool wfds_loaded) noexcept {
    // 1. Display adapter Miracast support via gdi32.dll
    if (HMODULE gdi32 = ::GetModuleHandleW(L"gdi32.dll"); gdi32 != nullptr) {
        const auto query_fn = reinterpret_cast<PFN_D3DKMTNetDispQueryMiracastDisplayDeviceSupport>(
            ::GetProcAddress(gdi32, "D3DKMTNetDispQueryMiracastDisplayDeviceSupport"));
        if (query_fn != nullptr) {
            alignas(8) std::array<uint8_t, 16> support_buf{};
            if (query_fn(support_buf.data()) == 0 && support_buf[0] != 0) {
                return true;
            }
        }
    }

    // 2. WLAN adapter Miracast support via WiFiDisplay.dll (transient load)
    if (HMODULE wfd_dll = ::LoadLibraryExW(
            L"WiFiDisplay.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        wfd_dll != nullptr) {
        const auto wlan_fn = reinterpret_cast<PFN_IsMiracastSupportedByWlan>(
            ::GetProcAddress(wfd_dll, "IsMiracastSupportedByWlan"));
        const bool wlan_supported = (wlan_fn != nullptr) && (wlan_fn() != FALSE);
        ::FreeLibrary(wfd_dll);
        if (wlan_supported) {
            return true;
        }
    }

    // 3. Fallback: true whenever WFDSConMgr.dll loaded so InfraCast (MS-MICE) still works
    return wfds_loaded;
}

} // namespace

// ============================================================================
// CastService::Impl
// ============================================================================

struct CastService::Impl final {
    enum class CommandKind : uint8_t {
        StartDiscovery = 0,
        StopDiscovery,
        RefreshActiveSessions,
        ConnectDevice,
        DisconnectActiveSession,
        SubmitCeremonyPin,
        SetAllowRemoteInput,
        DevQueryUpdate,
        WfdsEvent,
    };

    struct DevQueryPayload {
        uint64_t generation = 0;
        DEV_QUERY_RESULT_ACTION action = DevQueryResultStateChange;
        bool is_infra = false;
        bool is_miracast_service = false;
        bool is_present = true;
        bool is_paired = false;
        bool is_connected = false;
        std::wstring aep_id;
        std::wstring display_name;
    };

    struct WfdsEventPayload {
        WfdsEventType type = WfdsEventType::SessionDisconnected;
        uint32_t data_u32[3]{};
        uint8_t data_bytes[12]{};
        uint8_t flag = 0;
        std::wstring device_id;
    };

    struct Command {
        CommandKind kind = CommandKind::RefreshActiveSessions;
        std::wstring text_a; // aep_id or pin_text
        std::wstring text_b; // display_name
        bool bool_flag = false;
        DevQueryPayload dev_query{};
        WfdsEventPayload wfds_event{};
    };

    struct QueryContext {
        Impl* owner = nullptr;
        bool is_infra = false;
        uint64_t generation = 0;
    };

    Impl() = default;
    ~Impl() noexcept {
        Shutdown();
    }

    bool Initialize(StateChangedCallback cb) {
        {
            std::lock_guard lock(state_mutex_);
            if (cb) {
                state_changed_cb_ = std::move(cb);
            }
        }

        prop_keys_.Initialize();
        const bool wfds_loaded = wfds_.Load();
        const bool supported = ProbeCastSupport(wfds_loaded);

        {
            std::lock_guard lock(state_mutex_);
            snapshot_ = CastSnapshot{};
            snapshot_.is_supported = supported;
        }

        stop_requested_.store(false, std::memory_order_release);
        try {
            worker_thread_ = std::thread(&Impl::WorkerLoop, this);
        } catch (...) {
            wfds_.Unload();
            return false;
        }

        // Fast-path check for any pre-existing active Cast session (does not wake stopped service)
        EnqueueSimple(CommandKind::RefreshActiveSessions);
        return true;
    }

    void Shutdown() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        queue_cv_.notify_all();

        if (worker_thread_.joinable()) {
            if (worker_thread_.get_id() != std::this_thread::get_id()) {
                try {
                    worker_thread_.join();
                } catch (...) {
                }
            } else {
                worker_thread_.detach();
            }
        }

        // All queries & WFDS handles were closed inside WorkerLoop before exit.
        wfds_.Unload();

        {
            std::lock_guard lock(state_mutex_);
            state_changed_cb_ = nullptr;
        }
    }

    void SetCallback(StateChangedCallback cb) {
        std::lock_guard lock(state_mutex_);
        state_changed_cb_ = std::move(cb);
    }

    [[nodiscard]] CastSnapshot GetSnapshot() const {
        std::lock_guard lock(state_mutex_);
        return snapshot_;
    }

    void Enqueue(Command cmd) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard lock(queue_mutex_);
            cmd_queue_.push_back(std::move(cmd));
        }
        queue_cv_.notify_one();
    }

    void EnqueueSimple(CommandKind kind) {
        Command cmd{};
        cmd.kind = kind;
        Enqueue(std::move(cmd));
    }

    // ------------------------------------------------------------------------
    // Static C Callbacks (NEVER call Close* or blocking APIs synchronously!)
    // ------------------------------------------------------------------------

    static VOID WINAPI StaticDevQueryCallback(
        HDEVQUERY /*query*/,
        PVOID context,
        const DEV_QUERY_RESULT_ACTION_DATA* action_data) noexcept {
        if (context == nullptr || action_data == nullptr) {
            return;
        }
        const auto* qctx = static_cast<const QueryContext*>(context);
        Impl* self = qctx->owner;
        if (self == nullptr || self->stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        if (qctx->generation != self->discovery_generation_.load(std::memory_order_acquire)) {
            return;
        }
        if (action_data->Action == DevQueryResultStateChange) {
            return;
        }

        const DEV_OBJECT& obj = action_data->Data.DeviceObject;
        if (obj.pszObjectId == nullptr || obj.pszObjectId[0] == L'\0') {
            return;
        }

        try {
            Command cmd{};
            cmd.kind = CommandKind::DevQueryUpdate;
            cmd.dev_query.generation = qctx->generation;
            cmd.dev_query.action = action_data->Action;
            cmd.dev_query.is_infra = qctx->is_infra;
            cmd.dev_query.aep_id = obj.pszObjectId;

            if (action_data->Action == DevQueryResultAdd ||
                action_data->Action == DevQueryResultUpdate) {
                const auto find_prop = [&](const DEVPROPKEY& key, bool has_key) noexcept
                    -> const DEVPROPERTY* {
                    if (!has_key || obj.pProperties == nullptr || obj.cPropertyCount == 0) {
                        return nullptr;
                    }
                    for (ULONG i = 0; i < obj.cPropertyCount; ++i) {
                        const DEVPROPERTY& p = obj.pProperties[i];
                        if (p.CompKey.Store == DEVPROP_STORE_SYSTEM &&
                            p.CompKey.Key.pid == key.pid &&
                            ::IsEqualGUID(p.CompKey.Key.fmtid, key.fmtid)) {
                            return &p;
                        }
                    }
                    return nullptr;
                };

                const auto* name_prop =
                    find_prop(self->prop_keys_.item_name_display, self->prop_keys_.has_item_name_display);
                const auto* paired_prop =
                    find_prop(self->prop_keys_.is_paired, self->prop_keys_.has_is_paired);
                const auto* connected_prop =
                    find_prop(self->prop_keys_.is_connected, self->prop_keys_.has_is_connected);
                const auto* present_prop =
                    find_prop(self->prop_keys_.is_present, self->prop_keys_.has_is_present);
                const auto* wfd_svc_prop =
                    find_prop(self->prop_keys_.wfd_services, self->prop_keys_.has_wfd_services);

                cmd.dev_query.display_name = ReadDevPropString(name_prop);
                cmd.dev_query.is_paired = ReadDevPropBool(paired_prop, false);
                cmd.dev_query.is_connected = ReadDevPropBool(connected_prop, false);
                cmd.dev_query.is_present = ReadDevPropBool(present_prop, true);
                cmd.dev_query.is_miracast_service =
                    qctx->is_infra ? true : HasMiracastWfdService(wfd_svc_prop);
            }

            self->Enqueue(std::move(cmd));
        } catch (...) {
        }
    }

    static VOID WINAPI StaticWfdsNotificationCallback(
        const WfdsNotification* notification,
        void* context) noexcept {
        if (notification == nullptr || context == nullptr) {
            return;
        }
        auto* self = static_cast<Impl*>(context);
        if (self->stop_requested_.load(std::memory_order_acquire)) {
            return;
        }

        // Strictly non-blocking: copy payload & post to worker thread.
        // NEVER invoke WFDSConMgrCloseSessionContext or RPC calls synchronously here!
        try {
            Command cmd{};
            cmd.kind = CommandKind::WfdsEvent;
            cmd.wfds_event.type = notification->Type;
            std::memcpy(cmd.wfds_event.data_u32, notification->Data.RawU32, sizeof(cmd.wfds_event.data_u32));
            std::memcpy(cmd.wfds_event.data_bytes, notification->Data.RawBytes, sizeof(cmd.wfds_event.data_bytes));
            cmd.wfds_event.flag = notification->Flag;
            if (notification->DeviceIdLengthBytes >= sizeof(wchar_t) &&
                notification->TotalSizeBytes >= sizeof(WfdsNotification)) {
                cmd.wfds_event.device_id = ExtractWideStringBounded(
                    notification,
                    notification->TotalSizeBytes,
                    notification->DeviceIdOffset,
                    notification->DeviceIdLengthBytes);
            }
            self->Enqueue(std::move(cmd));
        } catch (...) {
        }
    }

    // ------------------------------------------------------------------------
    // Worker Thread Main Loop (serializes all DevQuery & WFDSConMgr calls)
    // ------------------------------------------------------------------------

    void WorkerLoop() {
        const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool should_uninit_com = SUCCEEDED(co_hr);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            Command cmd{};
            {
                std::unique_lock lock(queue_mutex_);
                queue_cv_.wait(lock, [this]() {
                    return stop_requested_.load(std::memory_order_relaxed) || !cmd_queue_.empty();
                });
                if (stop_requested_.load(std::memory_order_relaxed)) {
                    break;
                }
                cmd = std::move(cmd_queue_.front());
                cmd_queue_.pop_front();
            }

            try {
                DispatchCommand(std::move(cmd));
            } catch (...) {
            }
        }

        // Tear down all active OS handles cleanly on worker thread before exiting
        CloseDiscoveryQueries();
        CloseActiveSessionHandle();
        CloseGlobalNotifyHandle();

        if (should_uninit_com) {
            ::CoUninitialize();
        }
    }

    void DispatchCommand(Command cmd) {
        switch (cmd.kind) {
            case CommandKind::StartDiscovery:
                HandleStartDiscovery();
                break;
            case CommandKind::StopDiscovery:
                HandleStopDiscovery();
                break;
            case CommandKind::RefreshActiveSessions:
                HandleRefreshActiveSessions();
                break;
            case CommandKind::ConnectDevice:
                HandleConnectDevice(std::move(cmd.text_a), std::move(cmd.text_b));
                break;
            case CommandKind::DisconnectActiveSession:
                HandleDisconnectActiveSession();
                break;
            case CommandKind::SubmitCeremonyPin:
                HandleSubmitCeremonyPin(std::move(cmd.text_a));
                break;
            case CommandKind::SetAllowRemoteInput:
                HandleSetAllowRemoteInput(cmd.bool_flag);
                break;
            case CommandKind::DevQueryUpdate:
                HandleDevQueryUpdate(std::move(cmd.dev_query));
                break;
            case CommandKind::WfdsEvent:
                HandleWfdsEvent(std::move(cmd.wfds_event));
                break;
        }
    }

    // ------------------------------------------------------------------------
    // Handle Lifecycle Helpers (Worker Thread Only)
    // ------------------------------------------------------------------------

    void CloseDiscoveryQueries() noexcept {
        discovery_generation_.fetch_add(1, std::memory_order_acq_rel);
        if (wfd_query_ != nullptr) {
            ::DevCloseObjectQuery(wfd_query_);
            wfd_query_ = nullptr;
        }
        if (infra_query_ != nullptr) {
            ::DevCloseObjectQuery(infra_query_);
            infra_query_ = nullptr;
        }
        is_scanning_ = false;
    }

    void CloseActiveSessionHandle() noexcept {
        if (active_session_handle_ != nullptr) {
            HANDLE h = active_session_handle_;
            active_session_handle_ = nullptr;
            if (wfds_.CloseSessionContext != nullptr) {
                (void)wfds_.CloseSessionContext(h);
            }
        }
    }

    void EnsureGlobalNotifyHandle() noexcept {
        if (global_notify_handle_ != nullptr ||
            wfds_.OpenSessionContextForNotification == nullptr) {
            return;
        }
        WfdsOpenSessionParams params{};
        params.Version = 1;
        params.Callback = &Impl::StaticWfdsNotificationCallback;
        params.Context = this;
        params.EnableNotifications = 1;
        params.DisablePairingUi = 0;

        HANDLE h = nullptr;
        if (wfds_.OpenSessionContextForNotification(&params, &h) == 0 && h != nullptr) {
            global_notify_handle_ = h;
        }
    }

    void CloseGlobalNotifyHandle() noexcept {
        if (global_notify_handle_ != nullptr) {
            HANDLE h = global_notify_handle_;
            global_notify_handle_ = nullptr;
            if (wfds_.CloseSessionContext != nullptr) {
                (void)wfds_.CloseSessionContext(h);
            }
        }
    }

    [[nodiscard]] std::wstring ResolveFriendlyName(const std::wstring& aep_id) {
        if (aep_id.empty()) {
            return {};
        }

        // 1. Check live discovered device cache first
        const std::wstring key = ToLowerCopy(aep_id);
        if (const auto it = discovered_devices_.find(key);
            it != discovered_devices_.end() && !it->second.display_name.empty()) {
            return it->second.display_name;
        }

        // 2. Query AEP System.ItemNameDisplay via public DevGetObjectProperties (dynamic cfgmgr32.dll)
        if (prop_keys_.has_item_name_display) {
            using PFN_DevGetObjectProperties = HRESULT(WINAPI*)(
                DEV_OBJECT_TYPE, PCWSTR, ULONG, ULONG, const DEVPROPCOMPKEY*, PULONG, const DEVPROPERTY**);
            using PFN_DevFreeObjectProperties = VOID(WINAPI*)(ULONG, const DEVPROPERTY*);

            static const auto s_dev_api = []() noexcept {
                struct Api {
                    PFN_DevGetObjectProperties get_props = nullptr;
                    PFN_DevFreeObjectProperties free_props = nullptr;
                } api{};
                HMODULE mod = ::GetModuleHandleW(L"cfgmgr32.dll");
                if (mod == nullptr) {
                    mod = ::LoadLibraryExW(L"cfgmgr32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                }
                if (mod != nullptr) {
                    api.get_props = reinterpret_cast<PFN_DevGetObjectProperties>(
                        ::GetProcAddress(mod, "DevGetObjectProperties"));
                    api.free_props = reinterpret_cast<PFN_DevFreeObjectProperties>(
                        ::GetProcAddress(mod, "DevFreeObjectProperties"));
                }
                return api;
            }();

            if (s_dev_api.get_props != nullptr && s_dev_api.free_props != nullptr) {
                DEVPROPCOMPKEY req{};
                req.Key = prop_keys_.item_name_display;
                req.Store = DEVPROP_STORE_SYSTEM;
                req.LocaleName = nullptr;

                ULONG prop_count = 0;
                const DEVPROPERTY* props = nullptr;
                if (SUCCEEDED(s_dev_api.get_props(
                        DevObjectTypeAEP,
                        aep_id.c_str(),
                        DevQueryFlagNone,
                        1,
                        &req,
                        &prop_count,
                        &props)) &&
                    props != nullptr) {
                    const DEVPROPERTY* found = nullptr;
                    for (ULONG i = 0; i < prop_count; ++i) {
                        if (props[i].CompKey.Store == DEVPROP_STORE_SYSTEM &&
                            props[i].CompKey.Key.pid == prop_keys_.item_name_display.pid &&
                            ::IsEqualGUID(props[i].CompKey.Key.fmtid, prop_keys_.item_name_display.fmtid)) {
                            found = &props[i];
                            break;
                        }
                    }
                    std::wstring name = ReadDevPropString(found);
                    s_dev_api.free_props(prop_count, props);
                    if (!name.empty()) {
                        return name;
                    }
                }
            }
        }

        // 3. Fallback to trimmed AEP ID
        return FallbackDisplayNameFromAepId(aep_id);
    }

    void QueryActiveSessionStatusInternal() {
        if (active_session_handle_ == nullptr ||
            wfds_.QueryStatus == nullptr ||
            wfds_.FreeMemory == nullptr) {
            return;
        }

        uint32_t size_bytes = 0;
        WfdsSessionStatus* status = nullptr;
        const DWORD rc = wfds_.QueryStatus(active_session_handle_, &size_bytes, &status);
        if (rc != 0 || status == nullptr) {
            if (status != nullptr) {
                (void)wfds_.FreeMemory(status);
            }
            return;
        }

        if (size_bytes == 0 || size_bytes >= offsetof(WfdsSessionStatus, TransportInfoOffset)) {
            session_state_ = MapSessionState(status->State);
            ApplyUibcState(status->Uibc, uibc_supported_, uibc_enabled_);
        }
        (void)wfds_.FreeMemory(status);
    }

    // ------------------------------------------------------------------------
    // Command Handlers (Worker Thread Only)
    // ------------------------------------------------------------------------

    void HandleStartDiscovery() {
        if (is_scanning_) {
            HandleRefreshActiveSessions();
            return;
        }

        CloseDiscoveryQueries();
        const uint64_t gen = discovery_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;

        // Prune stale disconnected devices before a fresh scan
        for (auto it = discovered_devices_.begin(); it != discovered_devices_.end();) {
            const bool is_active =
                !active_aep_id_.empty() && EqualsIgnoreCase(it->second.aep_id, active_aep_id_);
            if (!is_active && !it->second.is_connected) {
                it = discovered_devices_.erase(it);
            } else {
                ++it;
            }
        }

        is_scanning_ = true;
        if (session_state_ != CastSessionState::Error) {
            status_is_error_ = false;
            status_message_.clear();
        }

        EnsureGlobalNotifyHandle();
        HandleRefreshActiveSessions();

        if (!prop_keys_.has_protocol_id) {
            PublishSnapshot();
            return;
        }

        // Build requested AEP property list
        std::vector<DEVPROPCOMPKEY> req_props;
        auto add_req = [&](const DEVPROPKEY& key, bool available) {
            if (available) {
                DEVPROPCOMPKEY ck{};
                ck.Key = key;
                ck.Store = DEVPROP_STORE_SYSTEM;
                ck.LocaleName = nullptr;
                req_props.push_back(ck);
            }
        };
        add_req(prop_keys_.item_name_display, prop_keys_.has_item_name_display);
        add_req(prop_keys_.protocol_id, prop_keys_.has_protocol_id);
        add_req(prop_keys_.is_paired, prop_keys_.has_is_paired);
        add_req(prop_keys_.is_connected, prop_keys_.has_is_connected);
        add_req(prop_keys_.is_present, prop_keys_.has_is_present);
        add_req(prop_keys_.wfd_services, prop_keys_.has_wfd_services);

        // Query 1: Wi-Fi Direct Miracast sinks (ProtocolId == WFD; Miracast service verified in callback)
        {
            wfd_ctx_ = QueryContext{this, false, gen};
            GUID wfd_guid = kProtocolWiFiDirect;
            DEVPROP_FILTER_EXPRESSION filter{};
            filter.Operator = DEVPROP_OPERATOR_EQUALS;
            filter.Property.CompKey.Key = prop_keys_.protocol_id;
            filter.Property.CompKey.Store = DEVPROP_STORE_SYSTEM;
            filter.Property.CompKey.LocaleName = nullptr;
            filter.Property.Type = DEVPROP_TYPE_GUID;
            filter.Property.BufferSize = sizeof(GUID);
            filter.Property.Buffer = &wfd_guid;

            (void)::DevCreateObjectQuery(
                DevObjectTypeAEP,
                DevQueryFlagUpdateResults,
                static_cast<ULONG>(req_props.size()),
                req_props.empty() ? nullptr : req_props.data(),
                1,
                &filter,
                &Impl::StaticDevQueryCallback,
                &wfd_ctx_,
                &wfd_query_);
        }

        // Query 2: Miracast-over-Infrastructure (MS-MICE / _display._tcp.local)
        {
            infra_ctx_ = QueryContext{this, true, gen};
            GUID infra_guid = kProtocolInfraCast;
            DEVPROP_FILTER_EXPRESSION filter{};
            filter.Operator = DEVPROP_OPERATOR_EQUALS;
            filter.Property.CompKey.Key = prop_keys_.protocol_id;
            filter.Property.CompKey.Store = DEVPROP_STORE_SYSTEM;
            filter.Property.CompKey.LocaleName = nullptr;
            filter.Property.Type = DEVPROP_TYPE_GUID;
            filter.Property.BufferSize = sizeof(GUID);
            filter.Property.Buffer = &infra_guid;

            (void)::DevCreateObjectQuery(
                DevObjectTypeAEP,
                DevQueryFlagUpdateResults,
                static_cast<ULONG>(req_props.size()),
                req_props.empty() ? nullptr : req_props.data(),
                1,
                &filter,
                &Impl::StaticDevQueryCallback,
                &infra_ctx_,
                &infra_query_);
        }

        PublishSnapshot();
    }

    void HandleStopDiscovery() {
        CloseDiscoveryQueries();
        if (session_state_ == CastSessionState::Disconnected &&
            active_session_handle_ == nullptr) {
            CloseGlobalNotifyHandle();
        }
        PublishSnapshot();
    }

    void HandleRefreshActiveSessions() {
        if (wfds_.GetOpenSessionList == nullptr || wfds_.FreeMemory == nullptr) {
            return;
        }

        WfdsOpenSessionList* list = nullptr;
        const DWORD rc = wfds_.GetOpenSessionList(&list);
        if (rc != 0 || list == nullptr) {
            if (list != nullptr) {
                (void)wfds_.FreeMemory(list);
            }
            // Fast-path returned error (e.g. service stopped) -> no open session
            if (active_session_handle_ == nullptr &&
                session_state_ != CastSessionState::Disconnected &&
                session_state_ != CastSessionState::Error) {
                ResetSessionState(CastSessionState::Disconnected);
                if (!is_scanning_) {
                    CloseGlobalNotifyHandle();
                }
                PublishSnapshot();
            }
            return;
        }

        struct ScopedWfdsMem {
            PFN_WFDSConMgrFreeMemory free_fn;
            void* ptr;
            ~ScopedWfdsMem() noexcept {
                if (ptr != nullptr && free_fn != nullptr) {
                    (void)free_fn(ptr);
                }
            }
        } guard{wfds_.FreeMemory, list};

        bool found_active = false;
        std::wstring best_aep_id;
        WfdsSessionState best_state = WfdsSessionState::Disconnected;
        WfdsUibcState best_uibc = WfdsUibcState::Unknown;
        int best_priority = -1;

        if (list->Version == 1 &&
            list->TotalSizeBytes >= offsetof(WfdsOpenSessionList, Sessions)) {
            const size_t max_entries =
                (list->TotalSizeBytes - offsetof(WfdsOpenSessionList, Sessions)) /
                sizeof(WfdsOpenSessionInfo);
            const size_t count = std::min<size_t>(list->SessionCount, max_entries);

            for (size_t i = 0; i < count; ++i) {
                const WfdsOpenSessionInfo& info = list->Sessions[i];
                const CastSessionState mapped = MapSessionState(info.State);
                if (mapped == CastSessionState::Disconnected) {
                    continue;
                }
                int priority = 1;
                if (mapped == CastSessionState::Connected) {
                    priority = 3;
                } else if (mapped == CastSessionState::Connecting) {
                    priority = 2;
                }
                if (priority > best_priority) {
                    best_priority = priority;
                    best_state = info.State;
                    best_uibc = info.Uibc;
                    best_aep_id = ExtractWideStringBounded(
                        list,
                        list->TotalSizeBytes,
                        info.DeviceIdOffset,
                        info.DeviceIdLengthBytes);
                    found_active = true;
                }
            }
        }

        if (found_active) {
            session_state_ = MapSessionState(best_state);
            ApplyUibcState(best_uibc, uibc_supported_, uibc_enabled_);
            if (!best_aep_id.empty()) {
                if (!EqualsIgnoreCase(active_aep_id_, best_aep_id) ||
                    active_device_name_.empty()) {
                    active_aep_id_ = best_aep_id;
                    active_device_name_ = ResolveFriendlyName(best_aep_id);
                }
            }
            if (session_state_ == CastSessionState::Connected) {
                ceremony_kind_ = CastCeremonyKind::None;
                ceremony_pin_.clear();
                status_is_error_ = false;
                status_message_.clear();
            }
            EnsureGlobalNotifyHandle();
        } else {
            // Preserve an in-flight local connect attempt until WFDSConMgr finishes or fails it
            const bool local_connect_pending =
                (active_session_handle_ != nullptr &&
                 session_state_ == CastSessionState::Connecting);
            if (!local_connect_pending) {
                CloseActiveSessionHandle();
                if (session_state_ != CastSessionState::Error) {
                    ResetSessionState(CastSessionState::Disconnected);
                }
                if (!is_scanning_) {
                    CloseGlobalNotifyHandle();
                }
            }
        }

        PublishSnapshot();
    }

    void HandleConnectDevice(std::wstring aep_id, std::wstring display_name) {
        if (aep_id.empty() || !wfds_.IsCoreReady()) {
            return;
        }

        CloseActiveSessionHandle();

        active_aep_id_ = aep_id;
        active_device_name_ =
            display_name.empty() ? ResolveFriendlyName(aep_id) : std::move(display_name);
        session_state_ = CastSessionState::Connecting;
        uibc_supported_ = false;
        uibc_enabled_ = false;
        ceremony_kind_ = CastCeremonyKind::None;
        ceremony_pin_.clear();
        status_is_error_ = false;
        status_message_.clear();
        PublishSnapshot();

        WfdsOpenSessionParams open_params{};
        open_params.Version = 1;
        open_params.Callback = &Impl::StaticWfdsNotificationCallback;
        open_params.Context = this;
        open_params.EnableNotifications = 1;
        open_params.DisablePairingUi = 0;

        HANDLE session_handle = nullptr;
        DWORD rc = wfds_.OpenSessionContext(
            active_aep_id_.c_str(), &open_params, &session_handle);
        if (rc != 0 || session_handle == nullptr) {
            session_state_ = CastSessionState::Error;
            status_is_error_ = true;
            status_message_ = FormatSystemError(rc != 0 ? rc : ERROR_GEN_FAILURE);
            PublishSnapshot();
            return;
        }

        active_session_handle_ = session_handle;

        WfdsConnectParams connect_params{};
        connect_params.Version = 1;
        connect_params.TransportBitmask = 0x01;
        connect_params.ConnectionSource = 0;
        (void)::CoCreateGuid(&connect_params.CorrelationId);

        rc = wfds_.Connect(active_session_handle_, &connect_params);
        if (rc != 0) {
            CloseActiveSessionHandle();
            session_state_ = CastSessionState::Error;
            status_is_error_ = true;
            status_message_ = FormatSystemError(rc);
            PublishSnapshot();
        }
    }

    void HandleDisconnectActiveSession() {
        if (wfds_.Disconnect == nullptr) {
            return;
        }

        // Attach to an externally started session if we don't own a handle yet
        if (active_session_handle_ == nullptr &&
            !active_aep_id_.empty() &&
            wfds_.OpenSessionContext != nullptr) {
            WfdsOpenSessionParams open_params{};
            open_params.Version = 1;
            open_params.Callback = &Impl::StaticWfdsNotificationCallback;
            open_params.Context = this;
            open_params.EnableNotifications = 1;
            open_params.DisablePairingUi = 0;

            HANDLE h = nullptr;
            if (wfds_.OpenSessionContext(active_aep_id_.c_str(), &open_params, &h) == 0 &&
                h != nullptr) {
                active_session_handle_ = h;
            }
        }

        if (active_session_handle_ == nullptr) {
            HandleRefreshActiveSessions();
            return;
        }

        session_state_ = CastSessionState::Disconnecting;
        ceremony_kind_ = CastCeremonyKind::None;
        ceremony_pin_.clear();
        status_is_error_ = false;
        status_message_.clear();
        PublishSnapshot();

        const DWORD rc = wfds_.Disconnect(active_session_handle_);
        if (rc != 0) {
            CloseActiveSessionHandle();
            ResetSessionState(CastSessionState::Disconnected);
            if (!is_scanning_) {
                CloseGlobalNotifyHandle();
            }
            PublishSnapshot();
        }
    }

    void HandleSubmitCeremonyPin(std::wstring pin_text) {
        const std::wstring clean_pin = TrimWhitespace(pin_text);
        if (clean_pin.empty() ||
            active_session_handle_ == nullptr ||
            wfds_.WriteCeremonyData == nullptr) {
            return;
        }

        const uint32_t byte_len =
            static_cast<uint32_t>((clean_pin.size() + 1) * sizeof(wchar_t));
        const DWORD rc = wfds_.WriteCeremonyData(
            active_session_handle_, byte_len, clean_pin.c_str());
        if (rc != 0) {
            status_is_error_ = true;
            status_message_ = FormatSystemError(rc);
        } else {
            ceremony_kind_ = CastCeremonyKind::None;
            ceremony_pin_.clear();
            status_is_error_ = false;
            status_message_.clear();
        }
        PublishSnapshot();
    }

    void HandleSetAllowRemoteInput(bool allow) {
        if (wfds_.SetAllowRemoteInput == nullptr) {
            return;
        }

        if (active_session_handle_ == nullptr &&
            !active_aep_id_.empty() &&
            wfds_.OpenSessionContext != nullptr) {
            WfdsOpenSessionParams open_params{};
            open_params.Version = 1;
            open_params.Callback = &Impl::StaticWfdsNotificationCallback;
            open_params.Context = this;
            open_params.EnableNotifications = 1;
            open_params.DisablePairingUi = 0;

            HANDLE h = nullptr;
            if (wfds_.OpenSessionContext(active_aep_id_.c_str(), &open_params, &h) == 0 &&
                h != nullptr) {
                active_session_handle_ = h;
            }
        }

        if (active_session_handle_ == nullptr) {
            return;
        }

        WfdsAllowRemoteInputParams params{};
        params.Version = 1;
        params.AllowRemoteInput = allow ? 1 : 0;

        const DWORD rc = wfds_.SetAllowRemoteInput(active_session_handle_, &params);
        if (rc == 0) {
            uibc_enabled_ = allow;
            status_is_error_ = false;
            status_message_.clear();
            QueryActiveSessionStatusInternal();
        } else {
            status_is_error_ = true;
            status_message_ = FormatSystemError(rc);
        }
        PublishSnapshot();
    }

    void HandleDevQueryUpdate(DevQueryPayload payload) {
        if (!is_scanning_ ||
            payload.generation != discovery_generation_.load(std::memory_order_acquire)) {
            return;
        }
        if (payload.aep_id.empty()) {
            return;
        }

        const std::wstring key = ToLowerCopy(payload.aep_id);
        const bool is_active =
            !active_aep_id_.empty() && EqualsIgnoreCase(payload.aep_id, active_aep_id_);

        if (payload.action == DevQueryResultRemove) {
            if (!is_active) {
                if (discovered_devices_.erase(key) > 0) {
                    PublishSnapshot();
                }
            }
            return;
        }

        // For Wi-Fi Direct AEPs, filter to Miracast sinks (unless currently active)
        if (!payload.is_infra && !payload.is_miracast_service && !is_active) {
            if (discovered_devices_.erase(key) > 0) {
                PublishSnapshot();
            }
            return;
        }

        // Ignore stale non-present devices unless connected or currently active
        if (!payload.is_present && !payload.is_connected && !is_active) {
            if (discovered_devices_.erase(key) > 0) {
                PublishSnapshot();
            }
            return;
        }

        CastDeviceEntry& entry = discovered_devices_[key];
        entry.aep_id = payload.aep_id;
        if (!payload.display_name.empty()) {
            entry.display_name = payload.display_name;
        } else if (entry.display_name.empty()) {
            entry.display_name = FallbackDisplayNameFromAepId(payload.aep_id);
        }
        entry.is_infra_cast = payload.is_infra;
        entry.is_paired = payload.is_paired;
        entry.is_connected = payload.is_connected;

        // Upgrade active_device_name if we previously fell back to raw AEP ID
        if (is_active && !entry.display_name.empty()) {
            active_device_name_ = entry.display_name;
        }

        PublishSnapshot();
    }

    void HandleWfdsEvent(WfdsEventPayload ev) {
        switch (ev.type) {
            case WfdsEventType::CeremonyRequired: {
                const auto ceremony = static_cast<WfdsCeremonyType>(ev.data_u32[0]);
                ceremony_pin_.clear();
                switch (ceremony) {
                    case WfdsCeremonyType::PushButton:
                        ceremony_kind_ = CastCeremonyKind::PushButton;
                        break;
                    case WfdsCeremonyType::PinEntry:
                        ceremony_kind_ = CastCeremonyKind::PinEntry;
                        break;
                    case WfdsCeremonyType::PinDisplay:
                        ceremony_kind_ = CastCeremonyKind::PinDisplay;
                        if (active_session_handle_ != nullptr &&
                            wfds_.ReadCeremonyData != nullptr &&
                            wfds_.FreeMemory != nullptr) {
                            uint32_t data_size = 0;
                            void* data_buf = nullptr;
                            if (wfds_.ReadCeremonyData(
                                    active_session_handle_, &data_size, &data_buf) == 0 &&
                                data_buf != nullptr) {
                                ceremony_pin_ = DecodeCeremonyPinBuffer(data_buf, data_size);
                                (void)wfds_.FreeMemory(data_buf);
                            }
                        }
                        break;
                    case WfdsCeremonyType::JustWorks:
                    default:
                        ceremony_kind_ = CastCeremonyKind::None;
                        break;
                }
                PublishSnapshot();
                break;
            }

            case WfdsEventType::CeremonyComplete:
                ceremony_kind_ = CastCeremonyKind::None;
                ceremony_pin_.clear();
                PublishSnapshot();
                break;

            case WfdsEventType::TransportConnectionComplete:
                QueryActiveSessionStatusInternal();
                PublishSnapshot();
                break;

            case WfdsEventType::GlobalSessionStarted:
                if (!ev.device_id.empty()) {
                    active_aep_id_ = ev.device_id;
                    active_device_name_ = ResolveFriendlyName(ev.device_id);
                }
                HandleRefreshActiveSessions();
                break;

            case WfdsEventType::SessionConnected:
                session_state_ = CastSessionState::Connected;
                ceremony_kind_ = CastCeremonyKind::None;
                ceremony_pin_.clear();
                status_is_error_ = false;
                status_message_.clear();
                if (!ev.device_id.empty()) {
                    if (!EqualsIgnoreCase(active_aep_id_, ev.device_id) ||
                        active_device_name_.empty()) {
                        active_aep_id_ = ev.device_id;
                        active_device_name_ = ResolveFriendlyName(ev.device_id);
                    }
                }
                QueryActiveSessionStatusInternal();
                PublishSnapshot();
                break;

            case WfdsEventType::SessionDisconnected:
                if (ev.device_id.empty() ||
                    active_aep_id_.empty() ||
                    EqualsIgnoreCase(ev.device_id, active_aep_id_)) {
                    CloseActiveSessionHandle();
                    ResetSessionState(CastSessionState::Disconnected);
                    if (!is_scanning_) {
                        CloseGlobalNotifyHandle();
                    }
                    PublishSnapshot();
                }
                break;

            case WfdsEventType::TransportDisconnected:
                HandleRefreshActiveSessions();
                break;

            case WfdsEventType::SessionConnectionFailed:
            case WfdsEventType::TransportConnectionFailed:
            case WfdsEventType::SessionAborted:
            case WfdsEventType::TransportAborted:
                if (ev.device_id.empty() ||
                    active_aep_id_.empty() ||
                    EqualsIgnoreCase(ev.device_id, active_aep_id_)) {
                    CloseActiveSessionHandle();
                    session_state_ = CastSessionState::Error;
                    uibc_supported_ = false;
                    uibc_enabled_ = false;
                    ceremony_kind_ = CastCeremonyKind::None;
                    ceremony_pin_.clear();
                    status_is_error_ = true;
                    status_message_ = (ev.data_u32[0] != 0)
                                          ? FormatSystemError(ev.data_u32[0])
                                          : std::wstring(L"Connection failed");
                    if (!is_scanning_) {
                        CloseGlobalNotifyHandle();
                    }
                    PublishSnapshot();
                }
                break;

            case WfdsEventType::AllowRemoteInputChanged:
                uibc_enabled_ = (ev.data_bytes[0] != 0);
                QueryActiveSessionStatusInternal();
                PublishSnapshot();
                break;

            case WfdsEventType::UibcSupportStateChanged:
                ApplyUibcState(
                    static_cast<WfdsUibcState>(ev.data_u32[0]),
                    uibc_supported_,
                    uibc_enabled_);
                PublishSnapshot();
                break;

            default:
                break;
        }
    }

    void ResetSessionState(CastSessionState target_state) noexcept {
        session_state_ = target_state;
        active_aep_id_.clear();
        active_device_name_.clear();
        uibc_supported_ = false;
        uibc_enabled_ = false;
        ceremony_kind_ = CastCeremonyKind::None;
        ceremony_pin_.clear();
        status_is_error_ = false;
        status_message_.clear();
    }

    void PublishSnapshot() {
        CastSnapshot next{};
        StateChangedCallback cb_copy;

        {
            std::lock_guard lock(state_mutex_);
            next.is_supported = snapshot_.is_supported;
            next.is_scanning = is_scanning_;
            next.session_state = session_state_;
            next.active_aep_id = active_aep_id_;
            next.active_device_name = active_device_name_;
            next.uibc_supported = uibc_supported_;
            next.uibc_enabled = uibc_enabled_;
            next.ceremony_kind = ceremony_kind_;
            next.ceremony_pin = ceremony_pin_;
            next.status_message = status_message_;
            next.status_is_error = status_is_error_;

            next.devices.reserve(discovered_devices_.size());
            for (const auto& [key, entry] : discovered_devices_) {
                CastDeviceEntry out = entry;
                const bool is_active =
                    !active_aep_id_.empty() && EqualsIgnoreCase(out.aep_id, active_aep_id_);
                if (is_active) {
                    out.is_connected = (session_state_ == CastSessionState::Connected ||
                                        session_state_ == CastSessionState::Disconnecting);
                    out.is_connecting = (session_state_ == CastSessionState::Connecting);
                } else {
                    out.is_connecting = false;
                }
                next.devices.push_back(std::move(out));
            }

            std::sort(
                next.devices.begin(),
                next.devices.end(),
                [](const CastDeviceEntry& a, const CastDeviceEntry& b) {
                    if (a.is_connected != b.is_connected) {
                        return a.is_connected > b.is_connected;
                    }
                    if (a.is_connecting != b.is_connecting) {
                        return a.is_connecting > b.is_connecting;
                    }
                    if (a.is_paired != b.is_paired) {
                        return a.is_paired > b.is_paired;
                    }
                    const std::wstring la = ToLowerCopy(a.display_name);
                    const std::wstring lb = ToLowerCopy(b.display_name);
                    if (la != lb) {
                        return la < lb;
                    }
                    return a.aep_id < b.aep_id;
                });

            snapshot_ = next;
            cb_copy = state_changed_cb_;
        }

        if (cb_copy) {
            try {
                cb_copy(next);
            } catch (...) {
            }
        }
    }

    // Dynamic API & Property Keys
    WfdsApiTable wfds_{};
    AepPropertyKeys prop_keys_{};

    // Worker thread & command queue
    std::atomic<bool> stop_requested_{false};
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<Command> cmd_queue_;
    std::thread worker_thread_;

    // OS handles (accessed exclusively on worker_thread_)
    std::atomic<uint64_t> discovery_generation_{0};
    HDEVQUERY wfd_query_ = nullptr;
    HDEVQUERY infra_query_ = nullptr;
    QueryContext wfd_ctx_{};
    QueryContext infra_ctx_{};
    HANDLE global_notify_handle_ = nullptr;
    HANDLE active_session_handle_ = nullptr;

    // Worker-thread authoritative state
    bool is_scanning_ = false;
    CastSessionState session_state_ = CastSessionState::Disconnected;
    std::wstring active_aep_id_;
    std::wstring active_device_name_;
    bool uibc_supported_ = false;
    bool uibc_enabled_ = false;
    CastCeremonyKind ceremony_kind_ = CastCeremonyKind::None;
    std::wstring ceremony_pin_;
    std::wstring status_message_;
    bool status_is_error_ = false;
    std::unordered_map<std::wstring, CastDeviceEntry> discovered_devices_;

    // Published snapshot & callback
    mutable std::mutex state_mutex_;
    CastSnapshot snapshot_{};
    StateChangedCallback state_changed_cb_;
};

// ============================================================================
// CastService Public Facade
// ============================================================================

CastService::CastService() = default;

CastService::~CastService() noexcept {
    Stop();
}

bool CastService::Start(StateChangedCallback cb) {
    if (running_.load(std::memory_order_acquire)) {
        if (cb && impl_) {
            impl_->SetCallback(std::move(cb));
        }
        return true;
    }

    auto next_impl = std::make_shared<Impl>();
    if (!next_impl->Initialize(std::move(cb))) {
        return false;
    }
    impl_ = std::move(next_impl);
    running_.store(true, std::memory_order_release);
    return true;
}

void CastService::Stop() noexcept {
    running_.store(false, std::memory_order_release);
    auto local_impl = std::move(impl_);
    if (local_impl) {
        local_impl->Shutdown();
    }
}

void CastService::SetStateChangedCallback(StateChangedCallback cb) {
    if (auto local_impl = impl_) {
        local_impl->SetCallback(std::move(cb));
    }
}

CastSnapshot CastService::GetSnapshot() const {
    if (auto local_impl = impl_) {
        return local_impl->GetSnapshot();
    }
    return CastSnapshot{};
}

void CastService::StartDiscovery() {
    if (auto local_impl = impl_) {
        local_impl->EnqueueSimple(Impl::CommandKind::StartDiscovery);
    }
}

void CastService::StopDiscovery() {
    if (auto local_impl = impl_) {
        local_impl->EnqueueSimple(Impl::CommandKind::StopDiscovery);
    }
}

void CastService::RefreshActiveSessionsAsync() {
    if (auto local_impl = impl_) {
        local_impl->EnqueueSimple(Impl::CommandKind::RefreshActiveSessions);
    }
}

void CastService::ConnectDeviceAsync(std::wstring aep_id, std::wstring display_name) {
    if (auto local_impl = impl_) {
        Impl::Command cmd{};
        cmd.kind = Impl::CommandKind::ConnectDevice;
        cmd.text_a = std::move(aep_id);
        cmd.text_b = std::move(display_name);
        local_impl->Enqueue(std::move(cmd));
    }
}

void CastService::DisconnectActiveSessionAsync() {
    if (auto local_impl = impl_) {
        local_impl->EnqueueSimple(Impl::CommandKind::DisconnectActiveSession);
    }
}

void CastService::SubmitCeremonyPinAsync(std::wstring pin_text) {
    if (auto local_impl = impl_) {
        Impl::Command cmd{};
        cmd.kind = Impl::CommandKind::SubmitCeremonyPin;
        cmd.text_a = std::move(pin_text);
        local_impl->Enqueue(std::move(cmd));
    }
}

void CastService::SetAllowRemoteInputAsync(bool allow) {
    if (auto local_impl = impl_) {
        Impl::Command cmd{};
        cmd.kind = Impl::CommandKind::SetAllowRemoteInput;
        cmd.bool_flag = allow;
        local_impl->Enqueue(std::move(cmd));
    }
}

} // namespace liteshell::os
