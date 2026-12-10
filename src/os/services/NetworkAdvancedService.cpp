#include "os/pch.h"
#include "os/services/NetworkAdvancedService.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netlistmgr.h>
#include <objbase.h>
#include <ras.h>
#include <rasdlg.h>
#include <raserror.h>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "ws2_32.lib")

namespace liteshell::os {

namespace {

std::wstring TrimW(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::iswspace(sv[start])) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::iswspace(sv[end - 1])) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

bool IsZeroGuid(const GUID& g) noexcept {
    return g.Data1 == 0 && g.Data2 == 0 && g.Data3 == 0 &&
           std::all_of(std::begin(g.Data4), std::end(g.Data4), [](unsigned char b) { return b == 0; });
}

bool IsSameGuid(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

bool ParseGuidStringW(std::wstring_view text, GUID& out_guid) noexcept {
    out_guid = {};
    const std::wstring trimmed = TrimW(text);
    if (trimmed.empty()) {
        return false;
    }
    if (SUCCEEDED(::CLSIDFromString(trimmed.c_str(), &out_guid)) && !IsZeroGuid(out_guid)) {
        return true;
    }
    if (trimmed.front() != L'{') {
        const std::wstring braced = L"{" + trimmed + L"}";
        if (SUCCEEDED(::CLSIDFromString(braced.c_str(), &out_guid)) && !IsZeroGuid(out_guid)) {
            return true;
        }
    }
    return false;
}

std::wstring FormatGuidBracedUpperW(const GUID& g) {
    wchar_t buf[64]{};
    const int n = ::StringFromGUID2(g, buf, 64);
    if (n <= 1) {
        return {};
    }
    std::wstring s(buf, static_cast<size_t>(n - 1));
    for (wchar_t& ch : s) {
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    return s;
}

bool AdapterNameMatchesGuid(const char* adapter_name, const GUID& target_guid) noexcept {
    if (adapter_name == nullptr || adapter_name[0] == '\0') {
        return false;
    }
    std::wstring wide_name;
    for (const char* p = adapter_name; *p != '\0'; ++p) {
        wide_name.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    GUID parsed{};
    return ParseGuidStringW(wide_name, parsed) && IsSameGuid(parsed, target_guid);
}

std::wstring FormatIpv4Address(const SOCKADDR_IN* sin) {
    if (sin == nullptr) {
        return {};
    }
    wchar_t buf[INET_ADDRSTRLEN]{};
    if (::InetNtopW(AF_INET, &sin->sin_addr, buf, INET_ADDRSTRLEN) == nullptr) {
        return {};
    }
    return std::wstring(buf);
}

std::wstring FormatIpv6Address(const SOCKADDR_IN6* sin6) {
    if (sin6 == nullptr) {
        return {};
    }
    wchar_t buf[INET6_ADDRSTRLEN]{};
    if (::InetNtopW(AF_INET6, &sin6->sin6_addr, buf, INET6_ADDRSTRLEN) == nullptr) {
        return {};
    }
    return std::wstring(buf);
}

bool IsIpv6WindowsSiteLocalDnsPlaceholder(const SOCKADDR_IN6* sin6) noexcept {
    if (sin6 == nullptr) {
        return false;
    }
    const auto& b = sin6->sin6_addr.u.Byte;
    // fec0:0:0:ffff::1 / ::2 / ::3
    return b[0] == 0xFE && b[1] == 0xC0 && b[2] == 0 && b[3] == 0 &&
           b[4] == 0 && b[5] == 0 && b[6] == 0xFF && b[7] == 0xFF;
}

std::wstring FormatMacAddress(const BYTE* bytes, ULONG len) {
    if (bytes == nullptr || len == 0) {
        return {};
    }
    std::wstring out;
    out.reserve(len * 3);
    for (ULONG i = 0; i < len; ++i) {
        if (i > 0) {
            out.push_back(L'-');
        }
        wchar_t hex[4]{};
        ::swprintf_s(hex, L"%02X", bytes[i]);
        out.append(hex);
    }
    return out;
}

std::wstring PrefixLengthToIpv4Mask(uint8_t prefix_len) {
    if (prefix_len > 32) {
        return {};
    }
    ULONG mask_net = 0;
    if (::ConvertLengthToIpv4Mask(prefix_len, &mask_net) != NO_ERROR) {
        return {};
    }
    IN_ADDR addr{};
    addr.S_un.S_addr = mask_net;
    wchar_t buf[INET_ADDRSTRLEN]{};
    if (::InetNtopW(AF_INET, &addr, buf, INET_ADDRSTRLEN) == nullptr) {
        return {};
    }
    return std::wstring(buf);
}

struct ScopedHKey {
    HKEY key{nullptr};
    explicit ScopedHKey(HKEY k = nullptr) noexcept : key(k) {}
    ~ScopedHKey() noexcept {
        if (key != nullptr) {
            ::RegCloseKey(key);
        }
    }
    ScopedHKey(const ScopedHKey&) = delete;
    ScopedHKey& operator=(const ScopedHKey&) = delete;
};

struct ScopedModule {
    HMODULE mod{nullptr};
    explicit ScopedModule(HMODULE m = nullptr) noexcept : mod(m) {}
    ~ScopedModule() noexcept {
        if (mod != nullptr) {
            ::FreeLibrary(mod);
        }
    }
    ScopedModule(const ScopedModule&) = delete;
    ScopedModule& operator=(const ScopedModule&) = delete;
};

std::optional<DWORD> ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value_name) noexcept {
    DWORD val = 0;
    DWORD sz = sizeof(val);
    DWORD type = 0;
    const LSTATUS st = ::RegGetValueW(
        root, subkey, value_name, RRF_RT_REG_DWORD, &type, &val, &sz);
    if (st == ERROR_SUCCESS) {
        return val;
    }
    return std::nullopt;
}

std::wstring ReadRegString(HKEY root, const wchar_t* subkey, const wchar_t* value_name) {
    DWORD sz = 0;
    DWORD type = 0;
    if (::RegGetValueW(root, subkey, value_name, RRF_RT_REG_SZ, &type, nullptr, &sz) != ERROR_SUCCESS ||
        sz <= sizeof(wchar_t)) {
        return {};
    }
    std::wstring out(sz / sizeof(wchar_t), L'\0');
    if (::RegGetValueW(root, subkey, value_name, RRF_RT_REG_SZ, &type, out.data(), &sz) != ERROR_SUCCESS) {
        return {};
    }
    while (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

std::wstring GetSystem32BinaryPath(const wchar_t* file_name) {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    std::wstring path(sys_dir, len);
    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path.append(file_name);
    return path;
}

bool RunProcessHiddenWait(const std::wstring& exe_path, const std::wstring& args, DWORD timeout_ms, DWORD* out_exit_code = nullptr) noexcept {
    if (exe_path.empty()) {
        return false;
    }
    try {
        std::wstring cmd;
        cmd.reserve(exe_path.size() + args.size() + 4u);
        cmd.push_back(L'"');
        cmd.append(exe_path);
        cmd.push_back(L'"');
        if (!args.empty()) {
            cmd.push_back(L' ');
            cmd.append(args);
        }
        std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
        cmd_buf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(
                exe_path.c_str(),
                cmd_buf.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_NO_WINDOW,
                nullptr,
                nullptr,
                &si,
                &pi)) {
            return false;
        }
        const DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, timeout_ms);
        DWORD exit_code = 1;
        bool ok = false;
        if (wait_rc == WAIT_OBJECT_0) {
            if (::GetExitCodeProcess(pi.hProcess, &exit_code)) {
                ok = (exit_code == 0);
            }
        } else {
            ::TerminateProcess(pi.hProcess, 1);
        }
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        if (out_exit_code != nullptr) {
            *out_exit_code = exit_code;
        }
        return ok;
    } catch (...) {
        return false;
    }
}

struct ScopedStaCom {
    bool should_uninit{false};
    ScopedStaCom() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (hr == S_OK || hr == S_FALSE) {
            should_uninit = true;
        }
    }
    ~ScopedStaCom() noexcept {
        if (should_uninit) {
            ::CoUninitialize();
        }
    }
};

std::wstring QuoteWin32CliArg(std::wstring_view arg) {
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

bool IsInterfaceIpv4DhcpEnabled(uint32_t if_index) noexcept {
    if (if_index == 0) {
        return false;
    }
    constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                             GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME;
    ULONG buf_len = 16384u;
    std::vector<uint8_t> buf;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buf.resize(buf_len);
        const ULONG rc = ::GetAdaptersAddresses(
            AF_INET, kFlags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
        if (rc == ERROR_SUCCESS) {
            for (const auto* ad = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data());
                 ad != nullptr;
                 ad = ad->Next) {
                if (ad->IfIndex == if_index) {
                    return (ad->Flags & IP_ADAPTER_DHCP_ENABLED) != 0;
                }
            }
            return false;
        }
        if (rc != ERROR_BUFFER_OVERFLOW || buf_len > 2u * 1024u * 1024u) {
            return false;
        }
    }
    return false;
}

bool IsInterfaceDnsDhcpEnabled(uint32_t if_index) noexcept {
    if (if_index == 0) {
        return false;
    }
    constexpr ULONG kFlags = GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST |
                             GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                             GAA_FLAG_SKIP_FRIENDLY_NAME;
    ULONG buf_len = 16384u;
    std::vector<uint8_t> buf;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buf.resize(buf_len);
        const ULONG rc = ::GetAdaptersAddresses(
            AF_INET, kFlags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &buf_len);
        if (rc == ERROR_SUCCESS) {
            for (const auto* ad = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data());
                 ad != nullptr;
                 ad = ad->Next) {
                if (ad->IfIndex == if_index && ad->AdapterName != nullptr) {
                    int wlen = ::MultiByteToWideChar(CP_UTF8, 0, ad->AdapterName, -1, nullptr, 0);
                    if (wlen <= 1) return false;
                    std::wstring guid_w(static_cast<size_t>(wlen - 1), L'\0');
                    ::MultiByteToWideChar(CP_UTF8, 0, ad->AdapterName, -1, guid_w.data(), wlen);
                    GUID g{};
                    if (!ParseGuidStringW(guid_w, g)) return false;
                    const std::wstring iface_key =
                        L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\" +
                        FormatGuidBracedUpperW(g);
                    const std::wstring ns1 = TrimW(ReadRegString(HKEY_LOCAL_MACHINE, iface_key.c_str(), L"NameServer"));
                    const std::wstring ns2 = TrimW(ReadRegString(HKEY_LOCAL_MACHINE, iface_key.c_str(), L"ProfileNameServer"));
                    return ns1.empty() && ns2.empty();
                }
            }
            return false;
        }
        if (rc != ERROR_BUFFER_OVERFLOW || buf_len > 2u * 1024u * 1024u) {
            return false;
        }
    }
    return false;
}

bool RunElevatedSelfHelper(
    const std::wstring& parameters,
    bool& out_uac_cancelled,
    DWORD timeout_ms = 30000u) noexcept {
    out_uac_cancelled = false;
    ScopedStaCom sta_com;
    wchar_t exe_path[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = exe_path;
    sei.lpParameters = parameters.c_str();
    sei.nShow = SW_HIDE;

    if (!::ShellExecuteExW(&sei)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_CANCELLED) {
            out_uac_cancelled = true;
        }
        return false;
    }
    if (sei.hProcess == nullptr) {
        return false;
    }

    const DWORD wait_rc = ::WaitForSingleObject(sei.hProcess, timeout_ms);
    DWORD exit_code = 1;
    bool ok = false;
    if (wait_rc == WAIT_OBJECT_0) {
        if (::GetExitCodeProcess(sei.hProcess, &exit_code)) {
            ok = (exit_code == 0);
        }
    }
    ::CloseHandle(sei.hProcess);
    return ok;
}

bool ParseStrictPositiveUint32(std::wstring_view text, uint32_t& out_val) noexcept {
    if (text.empty() || text.size() > 10) {
        return false;
    }
    uint64_t acc = 0;
    for (wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        acc = acc * 10u + static_cast<uint64_t>(ch - L'0');
        if (acc > 0xFFFFFFFFULL) {
            return false;
        }
    }
    if (acc == 0) {
        return false;
    }
    out_val = static_cast<uint32_t>(acc);
    return true;
}

int ApplyNetworkCategoryViaNlmInternal(const GUID& adapter_guid, WifiNetworkCategory target_cat) noexcept {
    if (IsZeroGuid(adapter_guid) ||
        (target_cat != WifiNetworkCategory::Public && target_cat != WifiNetworkCategory::Private)) {
        return 1;
    }
    struct ScopedCom {
        bool should_uninit{false};
        bool usable{false};
        ScopedCom() noexcept {
            const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (hr == S_OK || hr == S_FALSE) {
                should_uninit = true;
                usable = true;
            } else if (hr == RPC_E_CHANGED_MODE) {
                usable = true;
            }
        }
        ~ScopedCom() noexcept {
            if (should_uninit) {
                ::CoUninitialize();
            }
        }
    } com;
    if (!com.usable) {
        return 1;
    }
    Microsoft::WRL::ComPtr<INetworkListManager> nlm;
    if (FAILED(::CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm))) || !nlm) {
        return 1;
    }
    Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
    if (FAILED(nlm->GetNetworkConnections(&enum_conn)) || !enum_conn) {
        return 1;
    }
    const NLM_NETWORK_CATEGORY nlm_cat = (target_cat == WifiNetworkCategory::Private)
        ? NLM_NETWORK_CATEGORY_PRIVATE
        : NLM_NETWORK_CATEGORY_PUBLIC;

    // Returns: 0 = succeeded, 2 = E_ACCESSDENIED (needs elevation), 1 = other failure (disconnected/domain/etc.)
    bool saw_access_denied = false;
    for (int i = 0; i < 64; ++i) {
        Microsoft::WRL::ComPtr<INetworkConnection> conn;
        ULONG fetched = 0;
        if (enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched) != S_OK || fetched == 0 || !conn) {
            break;
        }
        VARIANT_BOOL is_conn = VARIANT_FALSE;
        if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
            continue;
        }
        GUID conn_adapter{};
        if (FAILED(conn->GetAdapterId(&conn_adapter)) || !IsSameGuid(conn_adapter, adapter_guid)) {
            continue;
        }
        Microsoft::WRL::ComPtr<INetwork> net;
        if (SUCCEEDED(conn->GetNetwork(&net)) && net) {
            NLM_NETWORK_CATEGORY cur_cat = NLM_NETWORK_CATEGORY_PUBLIC;
            if (SUCCEEDED(net->GetCategory(&cur_cat))) {
                if (cur_cat == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED) {
                    return 1;
                }
                if (cur_cat == nlm_cat) {
                    return 0;
                }
            }
            const HRESULT hr_set = net->SetCategory(nlm_cat);
            if (SUCCEEDED(hr_set)) {
                return 0;
            }
            if (hr_set == E_ACCESSDENIED) {
                saw_access_denied = true;
            }
        }
    }
    return saw_access_denied ? 2 : 1;
}

// --- RAS Dynamic API Loader (Loaded ONLY when .pbk exists or user interacts with VPN) ---

struct RasDynamicApi {
    HMODULE rasapi{nullptr};
    HMODULE rasdlg{nullptr};

    using PfnRasEnumEntriesW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR, LPRASENTRYNAMEW, LPDWORD, LPDWORD);
    using PfnRasEnumConnectionsW = DWORD(WINAPI*)(LPRASCONNW, LPDWORD, LPDWORD);
    using PfnRasGetConnectStatusW = DWORD(WINAPI*)(HRASCONN, LPRASCONNSTATUSW);
    using PfnRasGetEntryPropertiesW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR, LPRASENTRYW, LPDWORD, LPBYTE, LPDWORD);
    using PfnRasSetEntryPropertiesW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR, LPRASENTRYW, DWORD, LPBYTE, DWORD);
    using PfnRasGetEntryDialParamsW = DWORD(WINAPI*)(LPCWSTR, LPRASDIALPARAMSW, LPBOOL);
    using PfnRasSetEntryDialParamsW = DWORD(WINAPI*)(LPCWSTR, LPRASDIALPARAMSW, BOOL);
    using PfnRasSetCredentialsW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR, LPRASCREDENTIALSW, BOOL);
    using PfnRasValidateEntryNameW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR);
    using PfnRasDialW = DWORD(WINAPI*)(LPRASDIALEXTENSIONS, LPCWSTR, LPRASDIALPARAMSW, DWORD, LPVOID, LPHRASCONN);
    using PfnRasHangUpW = DWORD(WINAPI*)(HRASCONN);
    using PfnRasDeleteEntryW = DWORD(WINAPI*)(LPCWSTR, LPCWSTR);
    using PfnRasGetErrorStringW = DWORD(WINAPI*)(UINT, LPWSTR, DWORD);
    using PfnRasGetProjectionInfoEx = DWORD(WINAPI*)(HRASCONN, PRAS_PROJECTION_INFO, LPDWORD);
    using PfnRasEntryDlgW = BOOL(WINAPI*)(LPWSTR, LPWSTR, LPRASENTRYDLGW);
    using PfnRasDialDlgW = BOOL(WINAPI*)(LPWSTR, LPWSTR, LPWSTR, LPRASDIALDLG);

    PfnRasEnumEntriesW EnumEntries{nullptr};
    PfnRasEnumConnectionsW EnumConnections{nullptr};
    PfnRasGetConnectStatusW GetConnectStatus{nullptr};
    PfnRasGetEntryPropertiesW GetEntryProperties{nullptr};
    PfnRasSetEntryPropertiesW SetEntryProperties{nullptr};
    PfnRasGetEntryDialParamsW GetEntryDialParams{nullptr};
    PfnRasSetEntryDialParamsW SetEntryDialParams{nullptr};
    PfnRasSetCredentialsW SetCredentials{nullptr};
    PfnRasValidateEntryNameW ValidateEntryName{nullptr};
    PfnRasDialW Dial{nullptr};
    PfnRasHangUpW HangUp{nullptr};
    PfnRasDeleteEntryW DeleteEntry{nullptr};
    PfnRasGetErrorStringW GetErrorString{nullptr};
    PfnRasGetProjectionInfoEx GetProjectionInfoEx{nullptr};
    PfnRasEntryDlgW EntryDlg{nullptr};
    PfnRasDialDlgW DialDlg{nullptr};

    RasDynamicApi() noexcept {
        rasapi = ::LoadLibraryExW(L"rasapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (rasapi != nullptr) {
            EnumEntries = reinterpret_cast<PfnRasEnumEntriesW>(::GetProcAddress(rasapi, "RasEnumEntriesW"));
            EnumConnections = reinterpret_cast<PfnRasEnumConnectionsW>(::GetProcAddress(rasapi, "RasEnumConnectionsW"));
            GetConnectStatus = reinterpret_cast<PfnRasGetConnectStatusW>(::GetProcAddress(rasapi, "RasGetConnectStatusW"));
            GetEntryProperties = reinterpret_cast<PfnRasGetEntryPropertiesW>(::GetProcAddress(rasapi, "RasGetEntryPropertiesW"));
            SetEntryProperties = reinterpret_cast<PfnRasSetEntryPropertiesW>(::GetProcAddress(rasapi, "RasSetEntryPropertiesW"));
            GetEntryDialParams = reinterpret_cast<PfnRasGetEntryDialParamsW>(::GetProcAddress(rasapi, "RasGetEntryDialParamsW"));
            SetEntryDialParams = reinterpret_cast<PfnRasSetEntryDialParamsW>(::GetProcAddress(rasapi, "RasSetEntryDialParamsW"));
            SetCredentials = reinterpret_cast<PfnRasSetCredentialsW>(::GetProcAddress(rasapi, "RasSetCredentialsW"));
            ValidateEntryName = reinterpret_cast<PfnRasValidateEntryNameW>(::GetProcAddress(rasapi, "RasValidateEntryNameW"));
            Dial = reinterpret_cast<PfnRasDialW>(::GetProcAddress(rasapi, "RasDialW"));
            HangUp = reinterpret_cast<PfnRasHangUpW>(::GetProcAddress(rasapi, "RasHangUpW"));
            DeleteEntry = reinterpret_cast<PfnRasDeleteEntryW>(::GetProcAddress(rasapi, "RasDeleteEntryW"));
            GetErrorString = reinterpret_cast<PfnRasGetErrorStringW>(::GetProcAddress(rasapi, "RasGetErrorStringW"));
            GetProjectionInfoEx = reinterpret_cast<PfnRasGetProjectionInfoEx>(::GetProcAddress(rasapi, "RasGetProjectionInfoEx"));
        }
    }

    bool LoadDialogs() noexcept {
        if (rasdlg == nullptr) {
            rasdlg = ::LoadLibraryExW(L"rasdlg.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (rasdlg != nullptr) {
                EntryDlg = reinterpret_cast<PfnRasEntryDlgW>(::GetProcAddress(rasdlg, "RasEntryDlgW"));
                DialDlg = reinterpret_cast<PfnRasDialDlgW>(::GetProcAddress(rasdlg, "RasDialDlgW"));
            }
        }
        return rasdlg != nullptr;
    }

    ~RasDynamicApi() noexcept {
        if (rasdlg != nullptr) {
            ::FreeLibrary(rasdlg);
        }
        if (rasapi != nullptr) {
            ::FreeLibrary(rasapi);
        }
    }

    RasDynamicApi(const RasDynamicApi&) = delete;
    RasDynamicApi& operator=(const RasDynamicApi&) = delete;
};

std::wstring GetKnownFolderSubPath(REFKNOWNFOLDERID folder_id, const wchar_t* rel_path) {
    PWSTR base = nullptr;
    if (FAILED(::SHGetKnownFolderPath(folder_id, KF_FLAG_DEFAULT, nullptr, &base)) || base == nullptr) {
        return {};
    }
    std::wstring full(base);
    ::CoTaskMemFree(base);
    if (!full.empty() && full.back() != L'\\') {
        full.push_back(L'\\');
    }
    full.append(rel_path);
    return full;
}

bool FileExistsNoThrow(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetUserRasPhonebookPath() {
    return GetKnownFolderSubPath(FOLDERID_RoamingAppData, L"Microsoft\\Network\\Connections\\Pbk\\rasphone.pbk");
}

std::wstring GetAllUsersRasPhonebookPath() {
    return GetKnownFolderSubPath(FOLDERID_ProgramData, L"Microsoft\\Network\\Connections\\Pbk\\rasphone.pbk");
}

VpnTunnelType StrategyToTunnelType(DWORD vpn_strategy) noexcept {
    switch (vpn_strategy) {
        case VS_Ikev2Only:
        case VS_Ikev2First:
        case VS_Ikev2Sstp:
            return VpnTunnelType::Ikev2;
        case VS_L2tpOnly:
        case VS_L2tpFirst:
        case VS_L2tpSstp:
            return VpnTunnelType::L2tp;
        case VS_SstpOnly:
        case VS_SstpFirst:
            return VpnTunnelType::Sstp;
        case VS_PptpOnly:
        case VS_PptpFirst:
        case VS_PptpSstp:
            return VpnTunnelType::Pptp;
        default:
            return VpnTunnelType::Auto;
    }
}

DWORD TunnelTypeToStrategy(VpnTunnelType t) noexcept {
    switch (t) {
        case VpnTunnelType::Ikev2: return VS_Ikev2Only;
        case VpnTunnelType::L2tp:  return VS_L2tpOnly;
        case VpnTunnelType::Sstp:  return VS_SstpOnly;
        case VpnTunnelType::Pptp:  return VS_PptpOnly;
        case VpnTunnelType::Auto:
        default:                   return VS_Default;
    }
}

std::wstring FormatRasErrorText(const RasDynamicApi& ras, DWORD err, bool is_english) {
    if (ras.GetErrorString != nullptr) {
        wchar_t buf[512]{};
        if (ras.GetErrorString(static_cast<UINT>(err), buf, 512) == ERROR_SUCCESS && buf[0] != L'\0') {
            return TrimW(buf);
        }
    }
    return is_english
        ? std::format(L"VPN error (code {})", err)
        : std::format(L"VPN 错误（代码 {}）", err);
}

std::wstring QueryRasConnectionIp(const RasDynamicApi& ras, HRASCONN hconn) {
    if (ras.GetProjectionInfoEx == nullptr || hconn == nullptr) {
        return {};
    }
    RAS_PROJECTION_INFO info{};
    info.version = RASAPIVERSION_CURRENT;
    DWORD sz = sizeof(info);
    if (ras.GetProjectionInfoEx(hconn, &info, &sz) != ERROR_SUCCESS) {
        return {};
    }
    wchar_t buf[INET6_ADDRSTRLEN]{};
    if (info.type == PROJECTION_INFO_TYPE_PPP) {
        if (info.ppp.dwIPv4NegotiationError == 0 && info.ppp.ipv4Address.S_un.S_addr != 0) {
            if (::InetNtopW(AF_INET, &info.ppp.ipv4Address, buf, INET_ADDRSTRLEN) != nullptr) {
                return std::wstring(buf);
            }
        }
    } else if (info.type == PROJECTION_INFO_TYPE_IKEv2) {
        if (info.ikev2.dwIPv4NegotiationError == 0 && info.ikev2.ipv4Address.S_un.S_addr != 0) {
            if (::InetNtopW(AF_INET, &info.ikev2.ipv4Address, buf, INET_ADDRSTRLEN) != nullptr) {
                return std::wstring(buf);
            }
        }
        if (info.ikev2.dwIPv6NegotiationError == 0) {
            bool any_nonzero = false;
            for (unsigned char b : info.ikev2.ipv6Address.u.Byte) {
                if (b != 0) {
                    any_nonzero = true;
                    break;
                }
            }
            if (any_nonzero &&
                ::InetNtopW(AF_INET6, &info.ikev2.ipv6Address, buf, INET6_ADDRSTRLEN) != nullptr) {
                return std::wstring(buf);
            }
        }
    }
    return {};
}

bool HangUpAndWait(const RasDynamicApi& ras, HRASCONN hconn) noexcept {
    if (ras.HangUp == nullptr || hconn == nullptr) {
        return false;
    }
    const DWORD rc = ras.HangUp(hconn);
    if (rc != ERROR_SUCCESS && rc != ERROR_INVALID_HANDLE) {
        return false;
    }
    if (ras.GetConnectStatus != nullptr) {
        RASCONNSTATUSW st{};
        st.dwSize = sizeof(st);
        for (int i = 0; i < 60; ++i) {
            if (ras.GetConnectStatus(hconn, &st) == ERROR_INVALID_HANDLE) {
                break;
            }
            ::Sleep(50);
        }
    }
    return true;
}

bool ParseIpv4HostOrder(std::wstring_view ip, uint32_t& out_host_order) noexcept {
    const std::wstring trimmed = TrimW(ip);
    if (trimmed.empty() || trimmed.size() > 15) {
        return false;
    }
    int dot_count = 0;
    for (wchar_t ch : trimmed) {
        if (ch == L'.') {
            ++dot_count;
        } else if (ch < L'0' || ch > L'9') {
            return false;
        }
    }
    if (dot_count != 3) {
        return false;
    }
    IN_ADDR addr{};
    if (::InetPtonW(AF_INET, trimmed.c_str(), &addr) != 1) {
        return false;
    }
    out_host_order = ::ntohl(addr.S_un.S_addr);
    return true;
}

bool IsValidIpv4HostAddress(std::wstring_view ip) noexcept {
    uint32_t host = 0;
    if (!ParseIpv4HostOrder(ip, host)) {
        return false;
    }
    const uint32_t first_octet = (host >> 24) & 0xFFu;
    // Reject 0.0.0.0/8, 127.0.0.0/8 (loopback), 224.0.0.0/4 (multicast), 240.0.0.0/4 (reserved/broadcast)
    if (first_octet == 0u || first_octet == 127u || first_octet >= 224u) {
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Validators
// ============================================================================

bool IsValidIpv4Address(std::wstring_view ip) noexcept {
    uint32_t host = 0;
    if (!ParseIpv4HostOrder(ip, host)) {
        return false;
    }
    const uint32_t first_octet = (host >> 24) & 0xFFu;
    // Allows 127.x.x.x (valid for local DNS resolvers), rejects 0.x.x.x and >= 224.x.x.x (multicast/reserved/broadcast)
    if (first_octet == 0u || first_octet >= 224u) {
        return false;
    }
    return true;
}

bool IsValidIpv4SubnetMask(std::wstring_view mask) noexcept {
    uint32_t host_order = 0;
    if (!ParseIpv4HostOrder(mask, host_order)) {
        return false;
    }
    if (host_order == 0 || host_order == 0xFFFFFFFFu) {
        return false;
    }
    // Contiguous 1s followed by contiguous 0s: (~host_order + 1) is a power of 2
    const uint32_t inv = ~host_order;
    return (inv & (inv + 1u)) == 0u;
}

// ============================================================================
// One-shot Elevated CLI Dispatcher (`--net-adv ...`)
// ============================================================================

int ExecuteElevatedNetAdvCommand(int argc, wchar_t** argv) noexcept {
    if (argc < 3 || argv == nullptr || argv[1] == nullptr || argv[2] == nullptr) {
        return 2;
    }
    if (::_wcsicmp(argv[1], L"--net-adv") != 0) {
        return 2;
    }

    const wchar_t* cmd = argv[2];
    const std::wstring netsh = GetSystem32BinaryPath(L"netsh.exe");

    // --net-adv category <guid> <public|private>
    if (argc == 5 && ::_wcsicmp(cmd, L"category") == 0) {
        GUID guid{};
        if (!ParseGuidStringW(argv[3], guid)) {
            return 2;
        }
        WifiNetworkCategory target = WifiNetworkCategory::Unknown;
        if (::_wcsicmp(argv[4], L"private") == 0) {
            target = WifiNetworkCategory::Private;
        } else if (::_wcsicmp(argv[4], L"public") == 0) {
            target = WifiNetworkCategory::Public;
        } else {
            return 2;
        }
        return ApplyNetworkCategoryViaNlmInternal(guid, target);
    }

    // --net-adv ip-dhcp <if_index>
    if (argc == 4 && ::_wcsicmp(cmd, L"ip-dhcp") == 0) {
        uint32_t if_index = 0;
        if (!ParseStrictPositiveUint32(argv[3], if_index)) {
            return 2;
        }
        const std::wstring args = std::format(L"interface ipv4 set address name={} source=dhcp", if_index);
        if (RunProcessHiddenWait(netsh, args, 15000u)) {
            return 0;
        }
        // netsh returns exit code 1 ("DHCP is already enabled on this interface.") when already DHCP
        return IsInterfaceIpv4DhcpEnabled(if_index) ? 0 : 1;
    }

    // --net-adv ip-static <if_index> <ipv4> <mask> [gateway]
    if ((argc == 6 || argc == 7) && ::_wcsicmp(cmd, L"ip-static") == 0) {
        uint32_t if_index = 0;
        if (!ParseStrictPositiveUint32(argv[3], if_index) ||
            !IsValidIpv4HostAddress(argv[4]) ||
            !IsValidIpv4SubnetMask(argv[5])) {
            return 2;
        }
        std::wstring args = std::format(
            L"interface ipv4 set address name={} source=static address={} mask={}",
            if_index,
            argv[4],
            argv[5]);
        if (argc == 7 && argv[6] != nullptr && argv[6][0] != L'\0') {
            if (!IsValidIpv4HostAddress(argv[6])) {
                return 2;
            }
            args += std::format(L" gateway={}", argv[6]);
        } else {
            args += L" gateway=none";
        }
        return RunProcessHiddenWait(netsh, args, 15000u) ? 0 : 1;
    }

    // --net-adv dns-dhcp <if_index>
    if (argc == 4 && ::_wcsicmp(cmd, L"dns-dhcp") == 0) {
        uint32_t if_index = 0;
        if (!ParseStrictPositiveUint32(argv[3], if_index)) {
            return 2;
        }
        const std::wstring args = std::format(
            L"interface ipv4 set dnsservers name={} source=dhcp validate=no",
            if_index);
        if (RunProcessHiddenWait(netsh, args, 15000u)) {
            return 0;
        }
        return IsInterfaceDnsDhcpEnabled(if_index) ? 0 : 1;
    }

    // --net-adv dns-static <if_index> <dns1> [dns2]
    if ((argc == 5 || argc == 6) && ::_wcsicmp(cmd, L"dns-static") == 0) {
        uint32_t if_index = 0;
        if (!ParseStrictPositiveUint32(argv[3], if_index) || !IsValidIpv4Address(argv[4])) {
            return 2;
        }
        const bool has_dns2 = (argc == 6 && argv[5] != nullptr && argv[5][0] != L'\0');
        if (has_dns2 && (!IsValidIpv4Address(argv[5]) || ::_wcsicmp(argv[4], argv[5]) == 0)) {
            return 2;
        }
        const std::wstring args1 = std::format(
            L"interface ipv4 set dnsservers name={} source=static address={} validate=no",
            if_index,
            argv[4]);
        if (!RunProcessHiddenWait(netsh, args1, 15000u)) {
            return 1;
        }
        if (has_dns2) {
            const std::wstring args2 = std::format(
                L"interface ipv4 add dnsservers name={} address={} index=2 validate=no",
                if_index,
                argv[5]);
            if (!RunProcessHiddenWait(netsh, args2, 15000u)) {
                return 1;
            }
        }
        return 0;
    }

    // --net-adv vpn-delete-allusers <entry_name>
    if (argc == 4 && ::_wcsicmp(cmd, L"vpn-delete-allusers") == 0) {
        const std::wstring name = TrimW(argv[3]);
        if (name.empty() || name.size() > RAS_MaxEntryName) {
            return 2;
        }
        const std::wstring all_pbk = GetAllUsersRasPhonebookPath();
        if (all_pbk.empty()) {
            return 1;
        }
        RasDynamicApi ras;
        if (ras.DeleteEntry == nullptr) {
            return 1;
        }
        const DWORD rc = ras.DeleteEntry(all_pbk.c_str(), name.c_str());
        return (rc == ERROR_SUCCESS) ? 0 : 1;
    }

    // --net-adv reset-stack
    if (argc == 3 && ::_wcsicmp(cmd, L"reset-stack") == 0) {
        const bool ok1 = RunProcessHiddenWait(netsh, L"winsock reset", 20000u);
        const bool ok2 = RunProcessHiddenWait(netsh, L"int ip reset", 20000u);
        (void)RunProcessHiddenWait(netsh, L"int ipv6 reset", 20000u);
        return (ok1 || ok2) ? 0 : 1;
    }

    // --net-adv reset-full
    if (argc == 3 && ::_wcsicmp(cmd, L"reset-full") == 0) {
        const std::wstring netcfg = GetSystem32BinaryPath(L"netcfg.exe");
        const bool ok_cfg = RunProcessHiddenWait(netcfg, L"-d", 45000u);
        (void)RunProcessHiddenWait(netsh, L"winsock reset", 20000u);
        (void)RunProcessHiddenWait(netsh, L"int ip reset", 20000u);
        return ok_cfg ? 0 : 1;
    }

    return 2;
}

// ============================================================================
// Adapter Details & IP / DNS / Category
// ============================================================================

AdapterNetDetails QueryAdapterNetDetails(std::wstring_view adapter_guid_str) {
    AdapterNetDetails details{};
    GUID target_guid{};
    if (!ParseGuidStringW(adapter_guid_str, target_guid)) {
        return details;
    }
    details.adapter_guid = FormatGuidBracedUpperW(target_guid);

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
            GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_INCLUDE_PREFIX,
            nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()),
            &buf_len);
    }

    if (ga_err == ERROR_SUCCESS && !buf.empty()) {
        for (PIP_ADAPTER_ADDRESSES ad = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
             ad != nullptr;
             ad = ad->Next) {
            if (!AdapterNameMatchesGuid(ad->AdapterName, target_guid)) {
                continue;
            }
            details.valid = true;
            details.if_index = ad->IfIndex;
            if (ad->FriendlyName != nullptr) {
                details.alias = ad->FriendlyName;
            }
            if (ad->Description != nullptr) {
                details.description = ad->Description;
            }
            const uint64_t rx_bps = (ad->ReceiveLinkSpeed < (1ULL << 60)) ? ad->ReceiveLinkSpeed : 0ULL;
            const uint64_t tx_bps = (ad->TransmitLinkSpeed < (1ULL << 60)) ? ad->TransmitLinkSpeed : 0ULL;
            const uint64_t speed_bps = (std::max)(rx_bps, tx_bps);
            if (speed_bps > 0) {
                details.link_speed_mbps = speed_bps / 1000000ULL;
            }
            details.ipv4_dhcp_enabled = (ad->Flags & IP_ADAPTER_DHCP_ENABLED) != 0;

            if (ad->PhysicalAddressLength > 0) {
                details.mac_address = FormatMacAddress(ad->PhysicalAddress, ad->PhysicalAddressLength);
            }

            std::wstring fallback_ipv4;
            std::wstring fallback_ipv4_mask;
            int best_ipv4_rank = -1;
            std::wstring fallback_ipv6;
            for (const auto* ua = ad->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (ua->Address.lpSockaddr == nullptr) {
                    continue;
                }
                const ADDRESS_FAMILY fam = ua->Address.lpSockaddr->sa_family;
                if (fam == AF_INET) {
                    const auto* sin = reinterpret_cast<const SOCKADDR_IN*>(ua->Address.lpSockaddr);
                    const uint32_t host = ::ntohl(sin->sin_addr.S_un.S_addr);
                    const bool is_apipa = ((host & 0xFFFF0000u) == 0xA9FE0000u);
                    const bool is_preferred = (ua->DadState == IpDadStatePreferred);
                    const int rank = (is_preferred ? 2 : 0) + (!is_apipa ? 1 : 0);
                    std::wstring addr4 = FormatIpv4Address(sin);
                    if (!addr4.empty() && rank > best_ipv4_rank) {
                        best_ipv4_rank = rank;
                        details.ipv4_address = std::move(addr4);
                        details.ipv4_subnet_mask = PrefixLengthToIpv4Mask(ua->OnLinkPrefixLength);
                    } else if (!addr4.empty() && fallback_ipv4.empty()) {
                        fallback_ipv4 = std::move(addr4);
                        fallback_ipv4_mask = PrefixLengthToIpv4Mask(ua->OnLinkPrefixLength);
                    }
                } else if (fam == AF_INET6) {
                    const auto* sin6 = reinterpret_cast<const SOCKADDR_IN6*>(ua->Address.lpSockaddr);
                    const bool is_link_local =
                        (sin6->sin6_addr.u.Byte[0] == 0xFE && (sin6->sin6_addr.u.Byte[1] & 0xC0) == 0x80);
                    std::wstring addr6 = FormatIpv6Address(sin6);
                    if (!addr6.empty()) {
                        if (!is_link_local && details.ipv6_address.empty()) {
                            details.ipv6_address = std::move(addr6);
                        } else if (fallback_ipv6.empty()) {
                            fallback_ipv6 = std::move(addr6);
                        }
                    }
                }
            }
            if (details.ipv4_address.empty() && !fallback_ipv4.empty()) {
                details.ipv4_address = std::move(fallback_ipv4);
                details.ipv4_subnet_mask = std::move(fallback_ipv4_mask);
            }
            if (details.ipv6_address.empty() && !fallback_ipv6.empty()) {
                details.ipv6_address = std::move(fallback_ipv6);
            }

            for (const auto* gw = ad->FirstGatewayAddress; gw != nullptr; gw = gw->Next) {
                if (gw->Address.lpSockaddr == nullptr) {
                    continue;
                }
                if (gw->Address.lpSockaddr->sa_family == AF_INET && details.ipv4_gateway.empty()) {
                    details.ipv4_gateway = FormatIpv4Address(
                        reinterpret_cast<const SOCKADDR_IN*>(gw->Address.lpSockaddr));
                    break;
                }
            }

            std::vector<std::wstring> dns_v4;
            std::vector<std::wstring> dns_v6;
            auto append_unique = [](std::vector<std::wstring>& vec, std::wstring addr) {
                if (!addr.empty() && std::find(vec.begin(), vec.end(), addr) == vec.end()) {
                    vec.push_back(std::move(addr));
                }
            };
            for (const auto* dns = ad->FirstDnsServerAddress; dns != nullptr; dns = dns->Next) {
                if (dns->Address.lpSockaddr == nullptr) {
                    continue;
                }
                const ADDRESS_FAMILY fam = dns->Address.lpSockaddr->sa_family;
                if (fam == AF_INET) {
                    append_unique(
                        dns_v4,
                        FormatIpv4Address(reinterpret_cast<const SOCKADDR_IN*>(dns->Address.lpSockaddr)));
                } else if (fam == AF_INET6) {
                    const auto* sin6 = reinterpret_cast<const SOCKADDR_IN6*>(dns->Address.lpSockaddr);
                    if (!IsIpv6WindowsSiteLocalDnsPlaceholder(sin6)) {
                        append_unique(dns_v6, FormatIpv6Address(sin6));
                    }
                }
            }
            if (!dns_v4.empty()) {
                details.dns_primary = dns_v4[0];
                if (dns_v4.size() >= 2) {
                    details.dns_secondary = dns_v4[1];
                }
            }
            std::vector<std::wstring> combined;
            for (const auto& s : dns_v4) {
                if (combined.size() >= 3) break;
                combined.push_back(s);
            }
            for (const auto& s : dns_v6) {
                if (combined.size() >= 3) break;
                combined.push_back(s);
            }
            for (size_t i = 0; i < combined.size(); ++i) {
                if (i > 0) details.dns_display.append(L", ");
                details.dns_display.append(combined[i]);
            }
            break;
        }
    }

    if (!details.valid) {
        return details;
    }

    // Authoritative DHCP / Static DNS check via Tcpip\Parameters\Interfaces\{GUID}
    const std::wstring iface_key =
        L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\" + details.adapter_guid;
    if (const auto enable_dhcp = ReadRegDword(HKEY_LOCAL_MACHINE, iface_key.c_str(), L"EnableDHCP");
        enable_dhcp.has_value()) {
        details.ipv4_dhcp_enabled = (*enable_dhcp != 0u);
    }
    std::wstring static_ns = TrimW(ReadRegString(HKEY_LOCAL_MACHINE, iface_key.c_str(), L"NameServer"));
    if (static_ns.empty()) {
        static_ns = TrimW(ReadRegString(HKEY_LOCAL_MACHINE, iface_key.c_str(), L"ProfileNameServer"));
    }
    if (!static_ns.empty()) {
        details.dns_dhcp_enabled = false;
        // Static NameServer uses comma or space separators
        std::vector<std::wstring> parsed_ns;
        size_t pos = 0;
        while (pos < static_ns.size()) {
            while (pos < static_ns.size() && (static_ns[pos] == L',' || std::iswspace(static_ns[pos]))) {
                ++pos;
            }
            size_t end = pos;
            while (end < static_ns.size() && static_ns[end] != L',' && !std::iswspace(static_ns[end])) {
                ++end;
            }
            if (end > pos) {
                parsed_ns.push_back(static_ns.substr(pos, end - pos));
            }
            pos = end;
        }
        if (!parsed_ns.empty()) {
            details.dns_primary = parsed_ns[0];
            details.dns_secondary = (parsed_ns.size() >= 2) ? parsed_ns[1] : L"";
            // Keep dns_display synchronized with static DNS (preserving any non-duplicate IPv6 DNS)
            std::wstring rebuilt = details.dns_primary;
            if (!details.dns_secondary.empty()) {
                rebuilt.append(L", ");
                rebuilt.append(details.dns_secondary);
            }
            if (details.dns_display.empty() || details.dns_display.find(details.dns_primary) == std::wstring::npos) {
                details.dns_display = std::move(rebuilt);
            }
        }
    } else {
        details.dns_dhcp_enabled = true;
    }

    // Query NLM NetworkCategory (Public / Private / DomainAuthenticated)
    try {
        struct ScopedCom {
            bool should_uninit{false};
            bool usable{false};
            ScopedCom() noexcept {
                const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                if (hr == S_OK || hr == S_FALSE) {
                    should_uninit = true;
                    usable = true;
                } else if (hr == RPC_E_CHANGED_MODE) {
                    usable = true;
                }
            }
            ~ScopedCom() noexcept {
                if (should_uninit) {
                    ::CoUninitialize();
                }
            }
        } com;
        if (com.usable) {
            Microsoft::WRL::ComPtr<INetworkListManager> nlm;
            Microsoft::WRL::ComPtr<IEnumNetworkConnections> enum_conn;
            if (SUCCEEDED(::CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm))) &&
                nlm && SUCCEEDED(nlm->GetNetworkConnections(&enum_conn)) && enum_conn) {
                for (int i = 0; i < 64; ++i) {
                    Microsoft::WRL::ComPtr<INetworkConnection> conn;
                    ULONG fetched = 0;
                    if (enum_conn->Next(1, conn.ReleaseAndGetAddressOf(), &fetched) != S_OK || fetched == 0 || !conn) {
                        break;
                    }
                    VARIANT_BOOL is_conn = VARIANT_FALSE;
                    if (FAILED(conn->get_IsConnected(&is_conn)) || is_conn == VARIANT_FALSE) {
                        continue;
                    }
                    GUID conn_guid{};
                    if (FAILED(conn->GetAdapterId(&conn_guid)) || !IsSameGuid(conn_guid, target_guid)) {
                        continue;
                    }
                    Microsoft::WRL::ComPtr<INetwork> net;
                    NLM_NETWORK_CATEGORY cat = NLM_NETWORK_CATEGORY_PUBLIC;
                    if (SUCCEEDED(conn->GetNetwork(&net)) && net && SUCCEEDED(net->GetCategory(&cat))) {
                        if (cat == NLM_NETWORK_CATEGORY_PRIVATE) {
                            details.network_category = WifiNetworkCategory::Private;
                        } else if (cat == NLM_NETWORK_CATEGORY_PUBLIC) {
                            details.network_category = WifiNetworkCategory::Public;
                        } else if (cat == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED) {
                            details.network_category = WifiNetworkCategory::DomainAuthenticated;
                        }
                    }
                    break;
                }
            }
        }
    } catch (...) {
    }

    return details;
}

bool ApplyAdapterNetworkCategory(
    std::wstring_view adapter_guid_str,
    WifiNetworkCategory target_category,
    bool& out_uac_cancelled) {
    out_uac_cancelled = false;
    GUID guid{};
    if (!ParseGuidStringW(adapter_guid_str, guid) ||
        (target_category != WifiNetworkCategory::Public && target_category != WifiNetworkCategory::Private)) {
        return false;
    }
    const int direct_rc = ApplyNetworkCategoryViaNlmInternal(guid, target_category);
    if (direct_rc == 0) {
        return true;
    }
    if (direct_rc != 2) {
        // Non-permission failure (disconnected, domain-authenticated, etc.) — elevation cannot help.
        return false;
    }
    const std::wstring params = std::format(
        L"--net-adv category \"{}\" {}",
        FormatGuidBracedUpperW(guid),
        (target_category == WifiNetworkCategory::Private) ? L"private" : L"public");
    return RunElevatedSelfHelper(params, out_uac_cancelled, 25000u);
}

bool ApplyAdapterIpConfig(
    uint32_t if_index,
    bool dhcp,
    std::wstring_view ipv4,
    std::wstring_view mask,
    std::wstring_view gateway,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english) {
    out_uac_cancelled = false;
    out_error.clear();
    if (if_index == 0) {
        out_error = is_english ? L"Invalid network adapter" : L"网络适配器无效";
        return false;
    }
    std::wstring params;
    if (dhcp) {
        if (IsInterfaceIpv4DhcpEnabled(if_index)) {
            return true;
        }
        params = std::format(L"--net-adv ip-dhcp {}", if_index);
    } else {
        const std::wstring ip_s = TrimW(ipv4);
        const std::wstring mask_s = TrimW(mask);
        const std::wstring gw_s = TrimW(gateway);
        if (!IsValidIpv4HostAddress(ip_s)) {
            out_error = is_english ? L"Invalid IPv4 address" : L"IPv4 地址格式无效";
            return false;
        }
        if (!IsValidIpv4SubnetMask(mask_s)) {
            out_error = is_english ? L"Invalid subnet mask" : L"子网掩码格式无效";
            return false;
        }
        if (!gw_s.empty() && !IsValidIpv4HostAddress(gw_s)) {
            out_error = is_english ? L"Invalid default gateway" : L"默认网关格式无效";
            return false;
        }
        params = gw_s.empty()
            ? std::format(L"--net-adv ip-static {} {} {}", if_index, ip_s, mask_s)
            : std::format(L"--net-adv ip-static {} {} {} {}", if_index, ip_s, mask_s, gw_s);
    }

    if (!RunElevatedSelfHelper(params, out_uac_cancelled, 25000u)) {
        if (!out_uac_cancelled) {
            out_error = is_english ? L"Failed to apply IP settings" : L"应用 IP 设置失败";
        }
        return false;
    }
    return true;
}

bool ApplyAdapterDnsConfig(
    uint32_t if_index,
    bool dhcp,
    std::wstring_view primary_dns,
    std::wstring_view secondary_dns,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english) {
    out_uac_cancelled = false;
    out_error.clear();
    if (if_index == 0) {
        out_error = is_english ? L"Invalid network adapter" : L"网络适配器无效";
        return false;
    }
    std::wstring params;
    if (dhcp) {
        if (IsInterfaceDnsDhcpEnabled(if_index)) {
            return true;
        }
        params = std::format(L"--net-adv dns-dhcp {}", if_index);
    } else {
        const std::wstring d1 = TrimW(primary_dns);
        const std::wstring d2 = TrimW(secondary_dns);
        if (!IsValidIpv4Address(d1)) {
            out_error = is_english ? L"Invalid primary DNS address" : L"首选 DNS 格式无效";
            return false;
        }
        if (!d2.empty() && !IsValidIpv4Address(d2)) {
            out_error = is_english ? L"Invalid secondary DNS address" : L"备用 DNS 格式无效";
            return false;
        }
        if (!d2.empty() && ::_wcsicmp(d1.c_str(), d2.c_str()) == 0) {
            out_error = is_english
                ? L"Alternate DNS cannot match preferred DNS"
                : L"备用 DNS 不能与首选 DNS 相同";
            return false;
        }
        params = d2.empty()
            ? std::format(L"--net-adv dns-static {} {}", if_index, d1)
            : std::format(L"--net-adv dns-static {} {} {}", if_index, d1, d2);
    }

    if (!RunElevatedSelfHelper(params, out_uac_cancelled, 40000u)) {
        if (!out_uac_cancelled) {
            out_error = is_english ? L"Failed to apply DNS settings" : L"应用 DNS 设置失败";
        }
        return false;
    }
    return true;
}

// ============================================================================
// Windows Built-in VPN (RAS)
// ============================================================================

std::wstring FormatVpnTunnelType(VpnTunnelType type, bool is_english) {
    switch (type) {
        case VpnTunnelType::Ikev2: return L"IKEv2";
        case VpnTunnelType::L2tp:  return L"L2TP/IPsec";
        case VpnTunnelType::Sstp:  return L"SSTP";
        case VpnTunnelType::Pptp:  return L"PPTP";
        case VpnTunnelType::Auto:
        default:                   return is_english ? L"Auto" : L"自动";
    }
}

std::vector<VpnEntry> QueryVpnEntries() {
    std::vector<VpnEntry> result;

    // Zero-cost fast path: if neither user nor all-users rasphone.pbk exists,
    // do not load rasapi32.dll and never wake RasMan service.
    const std::wstring user_pbk = GetUserRasPhonebookPath();
    const std::wstring all_pbk = GetAllUsersRasPhonebookPath();
    const bool has_user_pbk = FileExistsNoThrow(user_pbk);
    const bool has_all_pbk = FileExistsNoThrow(all_pbk);
    if (!has_user_pbk && !has_all_pbk) {
        return result;
    }

    RasDynamicApi ras;
    if (ras.EnumEntries == nullptr || ras.GetEntryProperties == nullptr) {
        return result;
    }

    // Active RAS connections map: lower(entry_name) -> connected_ip
    std::unordered_map<std::wstring, std::wstring> active_map;
    if (ras.EnumConnections != nullptr) {
        DWORD conn_cb = sizeof(RASCONNW) * 8u;
        DWORD conn_count = 0;
        std::vector<uint8_t> conn_buf(conn_cb);
        auto* conns = reinterpret_cast<LPRASCONNW>(conn_buf.data());
        conns[0].dwSize = sizeof(RASCONNW);
        DWORD rc = ras.EnumConnections(conns, &conn_cb, &conn_count);
        if (rc == ERROR_BUFFER_TOO_SMALL && conn_cb > 0 && conn_cb < 4u * 1024u * 1024u) {
            conn_buf.resize(conn_cb);
            conns = reinterpret_cast<LPRASCONNW>(conn_buf.data());
            conns[0].dwSize = sizeof(RASCONNW);
            rc = ras.EnumConnections(conns, &conn_cb, &conn_count);
        }
        if (rc == ERROR_SUCCESS) {
            for (DWORD i = 0; i < conn_count; ++i) {
                if (ras.GetConnectStatus != nullptr) {
                    RASCONNSTATUSW st{};
                    st.dwSize = sizeof(st);
                    if (ras.GetConnectStatus(conns[i].hrasconn, &st) != ERROR_SUCCESS ||
                        st.rasconnstate != RASCS_Connected) {
                        continue;
                    }
                }
                std::wstring key = conns[i].szEntryName;
                for (wchar_t& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
                active_map[std::move(key)] = QueryRasConnectionIp(ras, conns[i].hrasconn);
            }
        }
    }

    std::unordered_set<std::wstring> seen_names;
    auto scan_phonebook = [&](const std::wstring& pbk_path, bool is_all_users) {
        if (pbk_path.empty()) {
            return;
        }
        // Always pass explicit pbk_path.c_str() — passing nullptr merges All-Users entries into the user pass!
        LPCWSTR pbk_arg = pbk_path.c_str();
        DWORD cb = sizeof(RASENTRYNAMEW) * 16u;
        DWORD count = 0;
        std::vector<uint8_t> buf(cb);
        auto* names = reinterpret_cast<LPRASENTRYNAMEW>(buf.data());
        names[0].dwSize = sizeof(RASENTRYNAMEW);
        DWORD rc = ras.EnumEntries(nullptr, pbk_arg, names, &cb, &count);
        if (rc == ERROR_BUFFER_TOO_SMALL && cb > 0 && cb < 4u * 1024u * 1024u) {
            buf.resize(cb);
            names = reinterpret_cast<LPRASENTRYNAMEW>(buf.data());
            names[0].dwSize = sizeof(RASENTRYNAMEW);
            rc = ras.EnumEntries(nullptr, pbk_arg, names, &cb, &count);
        }
        if (rc != ERROR_SUCCESS || count == 0) {
            return;
        }
        for (DWORD i = 0; i < count; ++i) {
            const std::wstring entry_name = names[i].szEntryName;
            if (entry_name.empty()) {
                continue;
            }
            std::wstring lower_key = entry_name;
            for (wchar_t& ch : lower_key) ch = static_cast<wchar_t>(std::towlower(ch));
            if (seen_names.contains(lower_key)) {
                continue;
            }

            DWORD entry_sz = 0;
            (void)ras.GetEntryProperties(pbk_arg, entry_name.c_str(), nullptr, &entry_sz, nullptr, nullptr);
            if (entry_sz < sizeof(RASENTRYW)) {
                entry_sz = sizeof(RASENTRYW);
            }
            if (entry_sz > 1024u * 1024u) {
                continue;
            }
            std::vector<uint8_t> prop_buf(entry_sz, 0);
            auto* prop = reinterpret_cast<LPRASENTRYW>(prop_buf.data());
            prop->dwSize = sizeof(RASENTRYW);
            if (ras.GetEntryProperties(pbk_arg, entry_name.c_str(), prop, &entry_sz, nullptr, nullptr) != ERROR_SUCCESS) {
                continue;
            }
            if (prop->dwType != RASET_Vpn) {
                continue;
            }
            seen_names.insert(lower_key);

            VpnEntry e{};
            e.name = entry_name;
            e.phonebook_path = is_all_users ? pbk_path : L"";
            e.is_all_users = is_all_users;
            e.server_address = TrimW(prop->szLocalPhoneNumber);
            e.tunnel_type = StrategyToTunnelType(prop->dwVpnStrategy);
            if (const auto it = active_map.find(lower_key); it != active_map.end()) {
                e.is_connected = true;
                e.connected_ip = it->second;
            }
            result.push_back(std::move(e));
        }
    };

    if (has_user_pbk) {
        scan_phonebook(user_pbk, false);
    }
    if (has_all_pbk) {
        scan_phonebook(all_pbk, true);
    }
    return result;
}

bool ConnectVpnEntry(
    std::wstring_view entry_name,
    std::wstring_view phonebook_path,
    HWND owner_hwnd,
    std::wstring& out_error,
    bool is_english) {
    out_error.clear();
    const std::wstring name(entry_name);
    if (name.empty()) {
        out_error = is_english ? L"Invalid VPN name" : L"VPN 名称无效";
        return false;
    }

    RasDynamicApi ras;
    if (ras.Dial == nullptr || ras.GetEntryDialParams == nullptr) {
        out_error = is_english ? L"RAS service unavailable" : L"系统 VPN 组件不可用";
        return false;
    }

    const std::wstring pbk(phonebook_path);
    LPCWSTR pbk_arg = pbk.empty() ? nullptr : pbk.c_str();

    RASDIALPARAMSW params{};
    params.dwSize = sizeof(params);
    ::wcsncpy_s(params.szEntryName, name.c_str(), _TRUNCATE);

    BOOL has_password = FALSE;
    (void)ras.GetEntryDialParams(pbk_arg, &params, &has_password);

    // Attempt silent background dial only when credentials are actually stored.
    // Otherwise go straight to native RasDialDlgW so the user can enter credentials / MFA immediately.
    if (has_password != FALSE) {
        HRASCONN hconn = nullptr;
        const DWORD rc = ras.Dial(nullptr, pbk_arg, &params, 0, nullptr, &hconn);
        if (rc == ERROR_SUCCESS) {
            return true;
        }
        if (hconn != nullptr) {
            HangUpAndWait(ras, hconn);
        }
        // Fall back to interactive RasDialDlgW on auth/credential/cert/EAP failures
        const bool is_auth_err =
            (rc == ERROR_AUTHENTICATION_FAILURE ||
             rc == ERROR_INTERACTIVE_MODE ||
             rc == ERROR_NO_USER_SESSION_KEY ||
             rc == ERROR_PASSWD_EXPIRED ||
             rc == ERROR_ACCT_EXPIRED ||
             rc == ERROR_CHANGING_PASSWORD ||
             rc == ERROR_PPP_LCP_TERMINATED ||
             rc == ERROR_ACCESS_DENIED ||
             rc == ERROR_LOGON_FAILURE ||
             rc == ERROR_INVALID_PASSWORD ||
             rc == ERROR_BAD_USERNAME ||
             rc == ERROR_NO_SUCH_USER ||
             rc == 798u ||   // ERROR_NO_USER_CERT
             rc == 1168u ||  // ERROR_NOT_FOUND / credential not found
             rc == 812u);    // ERROR_AUTHENTICATION_FAILURE (policy/EAP)
        if (!is_auth_err) {
            out_error = FormatRasErrorText(ras, rc, is_english);
            return false;
        }
    }

    // Fallback to native Windows RasDialDlgW for interactive credentials / MFA.
    // Pass hwndOwner = nullptr on worker thread to avoid cross-thread modal input deadlocks.
    (void)owner_hwnd;
    if (ras.LoadDialogs() && ras.DialDlg != nullptr) {
        ScopedStaCom sta_com;
        RASDIALDLG dlg{};
        dlg.dwSize = sizeof(dlg);
        dlg.hwndOwner = nullptr;
        std::wstring pbk_mut = pbk;
        std::wstring name_mut = name;
        const BOOL ok = ras.DialDlg(
            pbk_mut.empty() ? nullptr : pbk_mut.data(),
            name_mut.data(),
            nullptr,
            &dlg);
        if (ok) {
            return true;
        }
        if (dlg.dwError != 0) {
            out_error = FormatRasErrorText(ras, dlg.dwError, is_english);
        }
        return false;
    }

    out_error = is_english ? L"Authentication required" : L"需要输入凭据";
    return false;
}

bool DisconnectVpnEntry(
    std::wstring_view entry_name,
    std::wstring& out_error,
    bool is_english,
    std::wstring_view phonebook_path) {
    out_error.clear();
    const std::wstring target(entry_name);
    if (target.empty()) {
        return false;
    }
    const std::wstring target_pbk(phonebook_path);
    RasDynamicApi ras;
    if (ras.EnumConnections == nullptr || ras.HangUp == nullptr) {
        out_error = is_english ? L"RAS service unavailable" : L"系统 VPN 组件不可用";
        return false;
    }

    DWORD conn_cb = sizeof(RASCONNW) * 8u;
    DWORD conn_count = 0;
    std::vector<uint8_t> conn_buf(conn_cb);
    auto* conns = reinterpret_cast<LPRASCONNW>(conn_buf.data());
    conns[0].dwSize = sizeof(RASCONNW);
    DWORD rc = ras.EnumConnections(conns, &conn_cb, &conn_count);
    if (rc == ERROR_BUFFER_TOO_SMALL && conn_cb > 0 && conn_cb < 4u * 1024u * 1024u) {
        conn_buf.resize(conn_cb);
        conns = reinterpret_cast<LPRASCONNW>(conn_buf.data());
        conns[0].dwSize = sizeof(RASCONNW);
        rc = ras.EnumConnections(conns, &conn_cb, &conn_count);
    }
    if (rc != ERROR_SUCCESS) {
        out_error = FormatRasErrorText(ras, rc, is_english);
        return false;
    }

    bool all_ok = true;
    for (DWORD i = 0; i < conn_count; ++i) {
        if (::_wcsicmp(conns[i].szEntryName, target.c_str()) != 0) {
            continue;
        }
        if (!target_pbk.empty() && conns[i].szPhonebook[0] != L'\0' &&
            ::_wcsicmp(conns[i].szPhonebook, target_pbk.c_str()) != 0) {
            continue;
        }
        if (!HangUpAndWait(ras, conns[i].hrasconn)) {
            all_ok = false;
        }
    }
    if (!all_ok) {
        out_error = is_english ? L"Failed to disconnect VPN" : L"断开 VPN 失败";
        return false;
    }
    return true;
}

bool CreateVpnEntry(
    const VpnCreateRequest& req,
    std::wstring& out_error,
    bool is_english) {
    out_error.clear();
    const std::wstring name = TrimW(req.name);
    const std::wstring server = TrimW(req.server_address);
    const std::wstring username = TrimW(req.username);
    const std::wstring psk = TrimW(req.preshared_key);

    if (name.empty() || name.size() > RAS_MaxEntryName) {
        out_error = is_english ? L"Enter a valid connection name" : L"请输入有效的连接名称";
        return false;
    }
    if (server.empty() || server.size() > RAS_MaxPhoneNumber) {
        out_error = is_english ? L"Enter a valid server address" : L"请输入有效的服务器地址";
        return false;
    }
    for (wchar_t ch : server) {
        if (std::iswspace(ch)) {
            out_error = is_english ? L"Server address cannot contain spaces" : L"服务器地址不能包含空格";
            return false;
        }
    }
    if (username.size() > UNLEN) {
        out_error = is_english ? L"Username is too long" : L"用户名过长";
        return false;
    }
    if (req.password.size() > PWLEN) {
        out_error = is_english ? L"Password is too long" : L"密码过长";
        return false;
    }
    if (psk.size() > PWLEN) {
        out_error = is_english ? L"Pre-shared key is too long" : L"预共享密钥过长";
        return false;
    }

    RasDynamicApi ras;
    if (ras.SetEntryProperties == nullptr || ras.ValidateEntryName == nullptr) {
        out_error = is_english ? L"RAS service unavailable" : L"系统 VPN 组件不可用";
        return false;
    }

    const DWORD val_rc = ras.ValidateEntryName(nullptr, name.c_str());
    if (val_rc == ERROR_ALREADY_EXISTS) {
        out_error = is_english ? L"A VPN with this name already exists" : L"已存在同名的 VPN 连接";
        return false;
    }
    if (val_rc != ERROR_SUCCESS) {
        out_error = is_english ? L"Invalid connection name" : L"连接名称包含无效字符";
        return false;
    }

    RASENTRYW entry{};
    entry.dwSize = sizeof(RASENTRYW);
    entry.dwType = RASET_Vpn;
    entry.dwVpnStrategy = TunnelTypeToStrategy(req.tunnel_type);
    entry.dwfNetProtocols = RASNP_Ip | RASNP_Ipv6;
    entry.dwFramingProtocol = RASFP_Ppp;
    entry.dwEncryptionType = ET_Require;
    entry.dwfOptions = RASEO_RemoteDefaultGateway | RASEO_PreviewUserPw | RASEO_SwCompression;
    if (req.tunnel_type == VpnTunnelType::Ikev2) {
        entry.dwfOptions |= RASEO_RequireEAP;
        entry.dwCustomAuthKey = 26u; // EAP-MSCHAPv2
    } else {
        entry.dwfOptions |= RASEO_RequireMsCHAP2;
    }
    entry.dwfOptions2 = RASEO2_DontNegotiateMultilink | RASEO2_ReconnectIfDropped;
    if (!username.empty() || !req.password.empty()) {
        entry.dwfOptions2 |= RASEO2_CacheCredentials;
    }
    if (req.tunnel_type == VpnTunnelType::L2tp && !psk.empty()) {
        entry.dwfOptions2 |= RASEO2_UsePreSharedKey;
    }
    ::wcsncpy_s(entry.szDeviceType, RASDT_Vpn, _TRUNCATE);
    ::wcsncpy_s(entry.szLocalPhoneNumber, server.c_str(), _TRUNCATE);

    const DWORD rc = ras.SetEntryProperties(nullptr, name.c_str(), &entry, sizeof(entry), nullptr, 0);
    if (rc != ERROR_SUCCESS) {
        out_error = FormatRasErrorText(ras, rc, is_english);
        return false;
    }

    if (ras.SetEntryDialParams != nullptr && (!username.empty() || !req.password.empty())) {
        RASDIALPARAMSW dp{};
        dp.dwSize = sizeof(dp);
        ::wcsncpy_s(dp.szEntryName, name.c_str(), _TRUNCATE);
        ::wcsncpy_s(dp.szUserName, username.c_str(), _TRUNCATE);
        ::wcsncpy_s(dp.szPassword, req.password.c_str(), _TRUNCATE);
        const DWORD dp_rc = ras.SetEntryDialParams(nullptr, &dp, FALSE);
        if (dp_rc != ERROR_SUCCESS) {
            if (ras.DeleteEntry != nullptr) {
                (void)ras.DeleteEntry(nullptr, name.c_str());
            }
            out_error = FormatRasErrorText(ras, dp_rc, is_english);
            return false;
        }
    }

    if (ras.SetCredentials != nullptr && req.tunnel_type == VpnTunnelType::L2tp && !psk.empty()) {
        RASCREDENTIALSW cred{};
        cred.dwSize = sizeof(cred);
        cred.dwMask = RASCM_PreSharedKey;
        ::wcsncpy_s(cred.szPassword, psk.c_str(), _TRUNCATE);
        const DWORD cred_rc = ras.SetCredentials(nullptr, name.c_str(), &cred, FALSE);
        if (cred_rc != ERROR_SUCCESS) {
            if (ras.DeleteEntry != nullptr) {
                (void)ras.DeleteEntry(nullptr, name.c_str());
            }
            out_error = FormatRasErrorText(ras, cred_rc, is_english);
            return false;
        }
    }

    return true;
}

bool DeleteVpnEntry(
    std::wstring_view entry_name,
    std::wstring_view phonebook_path,
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english) {
    out_uac_cancelled = false;
    out_error.clear();
    const std::wstring name(entry_name);
    if (name.empty()) {
        return false;
    }
    std::wstring dummy_err;
    (void)DisconnectVpnEntry(name, dummy_err, is_english, phonebook_path);

    RasDynamicApi ras;
    if (ras.DeleteEntry == nullptr) {
        out_error = is_english ? L"RAS service unavailable" : L"系统 VPN 组件不可用";
        return false;
    }
    const std::wstring pbk(phonebook_path);
    const DWORD rc = ras.DeleteEntry(pbk.empty() ? nullptr : pbk.c_str(), name.c_str());
    if (rc == ERROR_SUCCESS) {
        return true;
    }
    const std::wstring all_pbk = GetAllUsersRasPhonebookPath();
    if (rc == ERROR_ACCESS_DENIED && !pbk.empty() && !all_pbk.empty() &&
        ::_wcsicmp(pbk.c_str(), all_pbk.c_str()) == 0) {
        const std::wstring params = L"--net-adv vpn-delete-allusers " + QuoteWin32CliArg(name);
        if (RunElevatedSelfHelper(params, out_uac_cancelled, 20000u)) {
            return true;
        }
        if (!out_uac_cancelled) {
            out_error = is_english ? L"Failed to delete VPN connection" : L"删除 VPN 连接失败";
        }
        return false;
    }
    out_error = FormatRasErrorText(ras, rc, is_english);
    return false;
}

bool OpenVpnPropertiesDialog(
    HWND owner_hwnd,
    std::wstring_view entry_name,
    std::wstring_view phonebook_path) {
    const std::wstring name(entry_name);
    if (name.empty()) {
        return false;
    }
    RasDynamicApi ras;
    if (!ras.LoadDialogs() || ras.EntryDlg == nullptr) {
        return false;
    }
    // Pass hwndOwner = nullptr on worker thread to avoid cross-thread modal input deadlocks.
    (void)owner_hwnd;
    ScopedStaCom sta_com;
    RASENTRYDLGW dlg{};
    dlg.dwSize = sizeof(dlg);
    dlg.hwndOwner = nullptr;
    std::wstring pbk_mut(phonebook_path);
    std::wstring name_mut = name;
    return ras.EntryDlg(
        pbk_mut.empty() ? nullptr : pbk_mut.data(),
        name_mut.data(),
        &dlg) != FALSE;
}

// ============================================================================
// Network Maintenance / Reset
// ============================================================================

bool FlushDnsResolverCache(std::wstring& out_error, bool is_english) {
    out_error.clear();
    ScopedModule dnsapi(::LoadLibraryExW(L"dnsapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (dnsapi.mod == nullptr) {
        out_error = is_english ? L"Failed to load dnsapi.dll" : L"无法加载系统 DNS 模块";
        return false;
    }
    using PfnDnsFlushResolverCache = BOOL(WINAPI*)();
    auto pfn = reinterpret_cast<PfnDnsFlushResolverCache>(
        ::GetProcAddress(dnsapi.mod, "DnsFlushResolverCache"));
    if (pfn == nullptr || !pfn()) {
        out_error = is_english ? L"Failed to flush DNS cache" : L"清除 DNS 缓存失败";
        return false;
    }
    return true;
}

bool ResetNetworkStack(
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english) {
    out_uac_cancelled = false;
    out_error.clear();
    if (!RunElevatedSelfHelper(L"--net-adv reset-stack", out_uac_cancelled, 70000u)) {
        if (!out_uac_cancelled) {
            out_error = is_english ? L"Failed to reset network stack" : L"重置网络协议栈失败";
        }
        return false;
    }
    return true;
}

bool ResetNetworkFull(
    bool& out_uac_cancelled,
    std::wstring& out_error,
    bool is_english) {
    out_uac_cancelled = false;
    out_error.clear();
    if (!RunElevatedSelfHelper(L"--net-adv reset-full", out_uac_cancelled, 95000u)) {
        if (!out_uac_cancelled) {
            out_error = is_english ? L"Network reset failed" : L"网络重置失败";
        }
        return false;
    }
    return true;
}

} // namespace liteshell::os
