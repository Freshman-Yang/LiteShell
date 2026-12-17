#include "os/pch.h"
#include "os/services/PrivacyAccessService.h"

#include <appmodel.h>
#include <audiopolicy.h>
#include <knownfolders.h>
#include <mmdeviceapi.h>
#include <roapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <winstring.h>

#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace liteshell::os {

namespace {

// ============================================================================
// NTDLL WNF dynamic imports (zero polling, works on Win10/11 x64 & ARM64)
// ============================================================================

using PfnWnfCallback = LONG(NTAPI*)(
    uint64_t state_name,
    uint32_t change_stamp,
    void* type_id,
    void* callback_context,
    const void* buffer,
    uint32_t length);

using PfnRtlSubscribeWnfStateChangeNotification = LONG(NTAPI*)(
    void** subscription,
    uint64_t state_name,
    uint32_t change_stamp,
    PfnWnfCallback callback,
    void* callback_context,
    void* type_id,
    uint32_t serialization_group,
    uint32_t flags);

using PfnRtlUnsubscribeWnfNotificationWaitForCompletion = LONG(NTAPI*)(void* subscription);

struct WnfApi {
    PfnRtlSubscribeWnfStateChangeNotification subscribe = nullptr;
    PfnRtlUnsubscribeWnfNotificationWaitForCompletion unsubscribe = nullptr;
};

[[nodiscard]] const WnfApi& GetWnfApi() noexcept {
    static const WnfApi api = []() noexcept {
        WnfApi a{};
        if (HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll")) {
            a.subscribe = reinterpret_cast<PfnRtlSubscribeWnfStateChangeNotification>(
                ::GetProcAddress(ntdll, "RtlSubscribeWnfStateChangeNotification"));
            a.unsubscribe = reinterpret_cast<PfnRtlUnsubscribeWnfNotificationWaitForCompletion>(
                ::GetProcAddress(ntdll, "RtlUnsubscribeWnfNotificationWaitForCompletion"));
        }
        return a;
    }();
    return api;
}

// ============================================================================
// Windows.Internal.CapabilityAccess.Management WinRT ABI definitions
// Empirically verified identical on Win11 24H2 (26100.1742) & 26H2 (26100.10248)
// ============================================================================

static constexpr GUID kIidICamUsageStatics = {
    0x42947746, 0x4ea0, 0x48c2, {0x92, 0x74, 0x06, 0x2e, 0xd6, 0x1f, 0x8d, 0xaa}};
static constexpr GUID kIidICamConsentStatics = {
    0xef1a89c8, 0x29b1, 0x4ab0, {0x94, 0xa7, 0x85, 0x1b, 0x33, 0x52, 0x7a, 0x2e}};

struct ProcessDisplayInformationWire {
    HSTRING display_name;
    uint32_t process_id;
    uint32_t padding;
};
static_assert(sizeof(ProcessDisplayInformationWire) == 16, "Unexpected ABI layout");

template <typename T>
struct IVectorViewRaw : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(uint32_t index, T* item) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(uint32_t* size) = 0;
    virtual HRESULT STDMETHODCALLTYPE IndexOf(T value, uint32_t* index, boolean* found) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(
        uint32_t start_index,
        uint32_t capacity,
        T* value,
        uint32_t* actual) = 0;
};

struct ICamUsage : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE CreateSession(uint32_t, HSTRING, IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUsage(HSTRING, HSTRING, IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUsageForNonPackagedClient(
        HSTRING,
        HSTRING,
        IInspectable**) = 0;
    // NOTE: Do NOT call slots [9], [10], [13] — slot [10] triggers FailFast on 26H2 Wave2.
    virtual HRESULT STDMETHODCALLTYPE DeprecatedSlot9(HSTRING, IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE DeprecatedSlot10(HSTRING, IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetWNFStateNameForChanges(uint64_t* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE RecordCompletedSession(
        uint32_t,
        HSTRING,
        int64_t,
        int64_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE DeprecatedSlot13(IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessDisplayInformationForAppsUsingCapability(
        uint32_t* count,
        ProcessDisplayInformationWire** items) = 0;
};

struct ICamUsageStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Create(HSTRING capability, ICamUsage** out) = 0;
};

struct ICamConsent : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_UserSid(HSTRING* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Capability(HSTRING* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ConsentId(HSTRING* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_PackageFamilyName(HSTRING* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Value(int32_t* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Value(int32_t val) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsSetByHigherAuthority(boolean* out) = 0;
};

struct ICamConsentMgr : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetSystemGlobalConsent(ICamConsent** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserGlobalConsent(
        HSTRING sid,
        ICamConsent** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserGlobalConsentWithConsentId(
        HSTRING sid,
        HSTRING consent_id,
        ICamConsent** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserNonPackagedConsentForAllUsers(IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserGlobalConsentForSessionActiveUser(
        uint32_t,
        IInspectable**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserAppConsent(
        HSTRING sid,
        HSTRING pfn,
        ICamConsent** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserAppConsentWithConsentId(
        HSTRING sid,
        HSTRING pfn,
        HSTRING consent_id,
        ICamConsent** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetUserAppConsentList(
        HSTRING sid,
        IVectorViewRaw<ICamConsent*>** out) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetSystemGlobalConsent(int32_t val) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetUserGlobalConsent(
        HSTRING sid,
        int32_t val) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetUserGlobalConsentWithConsentId(
        HSTRING sid,
        HSTRING consent_id,
        int32_t val) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReservedSlot17(void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetUserAppConsent(
        HSTRING sid,
        HSTRING pfn,
        int32_t val) = 0;
};

struct ICamConsentStatics : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Create(HSTRING capability, ICamConsentMgr** out) = 0;
};

class ScopedHString {
public:
    explicit ScopedHString(const wchar_t* s) noexcept {
        if (s != nullptr) {
            (void)::WindowsCreateString(s, static_cast<UINT32>(::wcslen(s)), &h_);
        }
    }
    explicit ScopedHString(const std::wstring& s) noexcept {
        (void)::WindowsCreateString(s.c_str(), static_cast<UINT32>(s.size()), &h_);
    }
    ~ScopedHString() noexcept {
        if (h_ != nullptr) {
            ::WindowsDeleteString(h_);
        }
    }
    ScopedHString(const ScopedHString&) = delete;
    ScopedHString& operator=(const ScopedHString&) = delete;

    [[nodiscard]] HSTRING Get() const noexcept { return h_; }

private:
    HSTRING h_ = nullptr;
};

class ScopedRoMta {
public:
    ScopedRoMta() noexcept {
        const HRESULT hr = ::RoInitialize(RO_INIT_MULTITHREADED);
        should_uninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedRoMta() noexcept {
        if (should_uninit_) {
            ::RoUninitialize();
        }
    }
    ScopedRoMta(const ScopedRoMta&) = delete;
    ScopedRoMta& operator=(const ScopedRoMta&) = delete;

private:
    bool should_uninit_ = false;
};

[[nodiscard]] PrivacyConsentValue ToConsentValue(int32_t raw) noexcept {
    switch (raw) {
        case 1: return PrivacyConsentValue::Allow;
        case 2: return PrivacyConsentValue::Deny;
        case 3: return PrivacyConsentValue::Prompt;
        default: return PrivacyConsentValue::Unknown;
    }
}

[[nodiscard]] std::wstring GetCurrentUserSidString() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }
    DWORD size = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::wstring sid_str;
    if (size > 0) {
        std::vector<uint8_t> buf(size);
        if (::GetTokenInformation(token, TokenUser, buf.data(), size, &size)) {
            LPWSTR raw_sid = nullptr;
            const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
            if (::ConvertSidToStringSidW(user->User.Sid, &raw_sid) && raw_sid != nullptr) {
                sid_str = raw_sid;
                ::LocalFree(raw_sid);
            }
        }
    }
    ::CloseHandle(token);
    return sid_str;
}

[[nodiscard]] bool IsProcessElevatedAdmin() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    bool elevated = false;
    if (::GetTokenInformation(token, TokenElevation, &elev, sz, &sz) && elev.TokenIsElevated != 0) {
        BYTE admin_sid[SECURITY_MAX_SID_SIZE]{};
        DWORD sid_sz = sizeof(admin_sid);
        if (::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid, &sid_sz)) {
            BOOL is_member = FALSE;
            if (::CheckTokenMembership(nullptr, admin_sid, &is_member) && is_member) {
                elevated = true;
            }
        }
    }
    ::CloseHandle(token);
    return elevated;
}

[[nodiscard]] bool IsCamStorageHardenedWave2Present() noexcept {
    PWSTR prog_data = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &prog_data)) &&
        prog_data != nullptr) {
        std::wstring db_path =
            std::wstring(prog_data) +
            L"\\Microsoft\\Windows\\CapabilityAccessManager\\CapabilityConsentStorage.db";
        ::CoTaskMemFree(prog_data);
        const DWORD attrs = ::GetFileAttributesW(db_path.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES || ::GetLastError() == ERROR_ACCESS_DENIED) {
            return true;
        }
    } else if (prog_data != nullptr) {
        ::CoTaskMemFree(prog_data);
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring dll_path =
            std::wstring(sys_dir, n) + L"\\CapabilityAccessManager.Desktop.Storage.dll";
        if (::GetFileAttributesW(dll_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] uint64_t ReadCapabilityWnfFromRegistry(
    PrivacyCapability cap,
    const wchar_t* value_name) noexcept {
    const std::wstring subkey =
        std::wstring(
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\Capabilities\\") +
        PrivacyAccessService::CapabilityApiName(cap);
    uint64_t val = 0;
    DWORD sz = sizeof(val);
    if (::RegGetValueW(
            HKEY_LOCAL_MACHINE,
            subkey.c_str(),
            value_name,
            RRF_RT_REG_QWORD,
            nullptr,
            &val,
            &sz) == ERROR_SUCCESS) {
        return val;
    }
    return 0;
}

[[nodiscard]] std::wstring ResolveProcessFallbackName(uint32_t pid) noexcept {
    if (pid == 0) {
        return {};
    }
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }
    wchar_t path_buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(path_buf));
    std::wstring name;
    if (::QueryFullProcessImageNameW(proc, 0, path_buf, &len) && len > 0) {
        try {
            name = std::filesystem::path(path_buf).stem().wstring();
        } catch (...) {
        }
    }
    ::CloseHandle(proc);
    return name;
}

[[nodiscard]] std::wstring TryResolveAppsFolderDisplayName(const std::wstring& aumid) noexcept {
    if (aumid.empty()) {
        return {};
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(::SHCreateItemInKnownFolder(
            FOLDERID_AppsFolder, 0, aumid.c_str(), IID_PPV_ARGS(&item))) ||
        !item) {
        return {};
    }
    PWSTR raw_name = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &raw_name)) || raw_name == nullptr) {
        return {};
    }
    std::wstring name(raw_name);
    ::CoTaskMemFree(raw_name);
    return name;
}

[[nodiscard]] std::wstring ResolveAppxFriendlyName(const std::wstring& pfn) noexcept {
    if (pfn.empty()) {
        return {};
    }

    // 1. Official AppModel + AppsFolder lookup -> returns localized Start Menu name (e.g. "相机", "截图工具")
    UINT32 pkg_count = 0;
    UINT32 pkg_buf_len = 0;
    if (::GetPackagesByPackageFamily(
            pfn.c_str(), &pkg_count, nullptr, &pkg_buf_len, nullptr) == ERROR_INSUFFICIENT_BUFFER &&
        pkg_count > 0 && pkg_buf_len > 0) {
        std::vector<PWSTR> pkg_names(pkg_count, nullptr);
        std::vector<wchar_t> pkg_buf(pkg_buf_len, L'\0');
        if (::GetPackagesByPackageFamily(
                pfn.c_str(), &pkg_count, pkg_names.data(), &pkg_buf_len, pkg_buf.data()) ==
                ERROR_SUCCESS &&
            pkg_count > 0 && pkg_names[0] != nullptr) {
            PACKAGE_INFO_REFERENCE pkg_info = nullptr;
            if (::OpenPackageInfoByFullName(pkg_names[0], 0, &pkg_info) == ERROR_SUCCESS &&
                pkg_info != nullptr) {
                UINT32 id_buf_bytes = 0;
                UINT32 app_count = 0;
                if (::GetPackageApplicationIds(pkg_info, &id_buf_bytes, nullptr, &app_count) ==
                        ERROR_INSUFFICIENT_BUFFER &&
                    app_count > 0 && id_buf_bytes > 0) {
                    std::vector<BYTE> id_buf(id_buf_bytes, 0);
                    if (::GetPackageApplicationIds(
                            pkg_info, &id_buf_bytes, id_buf.data(), &app_count) == ERROR_SUCCESS &&
                        app_count > 0) {
                        const auto* app_ids = reinterpret_cast<const wchar_t* const*>(id_buf.data());
                        for (UINT32 i = 0; i < app_count; ++i) {
                            if (app_ids[i] != nullptr && app_ids[i][0] != L'\0') {
                                std::wstring resolved = TryResolveAppsFolderDisplayName(app_ids[i]);
                                if (!resolved.empty()) {
                                    ::ClosePackageInfo(pkg_info);
                                    return resolved;
                                }
                            }
                        }
                    }
                }
                ::ClosePackageInfo(pkg_info);
            }
        }
    }

    // 2. Direct AppsFolder fallback with conventional "!App" entry point
    if (std::wstring resolved = TryResolveAppsFolderDisplayName(pfn + L"!App"); !resolved.empty()) {
        return resolved;
    }

    // 3. Fallback: strip "_publisherId" and common vendor prefix
    std::wstring clean = pfn;
    if (const size_t us = clean.rfind(L'_'); us != std::wstring::npos && us > 0) {
        clean.resize(us);
    }
    if (clean.rfind(L"Microsoft.", 0) == 0 && clean.size() > 10) {
        clean = clean.substr(10);
    } else if (clean.rfind(L"MicrosoftWindows.", 0) == 0 && clean.size() > 17) {
        clean = clean.substr(17);
    }
    return clean;
}

[[nodiscard]] std::vector<PrivacyActiveApp> QueryMicrophoneFallbackCoreAudio() noexcept {
    std::vector<PrivacyActiveApp> out;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return out;
    }

    Microsoft::WRL::ComPtr<IMMDeviceCollection> devices;
    if (FAILED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devices)) ||
        !devices) {
        return out;
    }

    UINT dev_count = 0;
    if (FAILED(devices->GetCount(&dev_count))) {
        return out;
    }

    std::unordered_set<uint32_t> seen_pids;
    for (UINT d = 0; d < dev_count; ++d) {
        Microsoft::WRL::ComPtr<IMMDevice> dev;
        if (FAILED(devices->Item(d, &dev)) || !dev) {
            continue;
        }
        Microsoft::WRL::ComPtr<IAudioSessionManager2> mgr;
        if (FAILED(dev->Activate(
                __uuidof(IAudioSessionManager2),
                CLSCTX_ALL,
                nullptr,
                reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
            !mgr) {
            continue;
        }
        Microsoft::WRL::ComPtr<IAudioSessionEnumerator> sess_enum;
        if (FAILED(mgr->GetSessionEnumerator(&sess_enum)) || !sess_enum) {
            continue;
        }
        int sess_count = 0;
        if (FAILED(sess_enum->GetCount(&sess_count))) {
            continue;
        }
        for (int s = 0; s < sess_count; ++s) {
            Microsoft::WRL::ComPtr<IAudioSessionControl> ctrl;
            if (FAILED(sess_enum->GetSession(s, &ctrl)) || !ctrl) {
                continue;
            }
            AudioSessionState state = AudioSessionStateInactive;
            if (FAILED(ctrl->GetState(&state)) || state != AudioSessionStateActive) {
                continue;
            }
            Microsoft::WRL::ComPtr<IAudioSessionControl2> ctrl2;
            if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) {
                continue;
            }
            DWORD pid = 0;
            if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0) {
                continue;
            }
            if (!seen_pids.insert(pid).second) {
                continue;
            }
            std::wstring name;
            LPWSTR disp = nullptr;
            if (SUCCEEDED(ctrl->GetDisplayName(&disp)) && disp != nullptr) {
                if (disp[0] != L'\0' && disp[0] != L'@') {
                    name = disp;
                }
                ::CoTaskMemFree(disp);
            }
            if (name.empty()) {
                name = ResolveProcessFallbackName(pid);
            }
            if (!name.empty()) {
                out.push_back(PrivacyActiveApp{pid, std::move(name)});
            }
        }
    }
    return out;
}

[[nodiscard]] std::wstring GetSelfExePath() noexcept {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::wstring(buf, len);
}

[[nodiscard]] PrivacyOpResult RunElevatedSelfPrivacyOp(
    const std::wstring& params,
    DWORD timeout_ms = 20000) noexcept {
    PrivacyOpResult res{};
    const std::wstring exe = GetSelfExePath();
    if (exe.empty()) {
        res.error_code = ERROR_FILE_NOT_FOUND;
        return res;
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!::ShellExecuteExW(&sei)) {
        const DWORD err = ::GetLastError();
        res.user_cancelled = (err == ERROR_CANCELLED);
        res.error_code = static_cast<int32_t>(err);
        return res;
    }

    if (sei.hProcess == nullptr) {
        return res;
    }

    const DWORD wait_r = ::WaitForSingleObject(sei.hProcess, timeout_ms);
    DWORD exit_code = 1;
    if (wait_r == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    }
    ::CloseHandle(sei.hProcess);

    res.ok = (wait_r == WAIT_OBJECT_0 && exit_code == 0);
    res.access_denied = (exit_code == ERROR_ACCESS_DENIED);
    res.error_code = static_cast<int32_t>(exit_code);
    return res;
}

[[nodiscard]] bool ParseCapabilityArg(const wchar_t* arg, PrivacyCapability& out_cap) noexcept {
    if (arg == nullptr) {
        return false;
    }
    if (::_wcsicmp(arg, L"location") == 0) {
        out_cap = PrivacyCapability::Location;
        return true;
    }
    if (::_wcsicmp(arg, L"microphone") == 0) {
        out_cap = PrivacyCapability::Microphone;
        return true;
    }
    if (::_wcsicmp(arg, L"webcam") == 0 || ::_wcsicmp(arg, L"camera") == 0) {
        out_cap = PrivacyCapability::Camera;
        return true;
    }
    return false;
}

[[nodiscard]] HRESULT DirectSetSystemGlobalConsent(PrivacyCapability cap, bool allow) noexcept {
    ScopedRoMta ro;
    ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityConsentManager");
    Microsoft::WRL::ComPtr<ICamConsentStatics> factory;
    HRESULT hr = ::RoGetActivationFactory(
        cls.Get(), kIidICamConsentStatics, reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        return hr;
    }
    ScopedHString hcap(PrivacyAccessService::CapabilityApiName(cap));
    Microsoft::WRL::ComPtr<ICamConsentMgr> mgr;
    hr = factory->Create(hcap.Get(), &mgr);
    if (FAILED(hr) || !mgr) {
        return hr;
    }
    return mgr->SetSystemGlobalConsent(allow ? 1 : 2);
}

constexpr wchar_t kAppPrivacyPolicySubkey[] =
    L"SOFTWARE\\Policies\\Microsoft\\Windows\\AppPrivacy";

[[nodiscard]] const wchar_t* AppPrivacyPolicyPrefix(PrivacyCapability cap) noexcept {
    switch (cap) {
        case PrivacyCapability::Location: return L"LetAppsAccessLocation";
        case PrivacyCapability::Microphone: return L"LetAppsAccessMicrophone";
        case PrivacyCapability::Camera: return L"LetAppsAccessCamera";
        default: return L"LetAppsAccessLocation";
    }
}

[[nodiscard]] bool IsValidPackageFamilyName(std::wstring_view pfn) noexcept {
    if (pfn.empty() || pfn.size() > 128) {
        return false;
    }
    for (wchar_t ch : pfn) {
        const bool ok = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                        (ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'-' || ch == L'_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::vector<std::wstring> ReadRegMultiSzList(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name) noexcept {
    std::vector<std::wstring> out;
    DWORD type = 0;
    DWORD bytes = 0;
    const LONG q1 =
        ::RegGetValueW(root, subkey, value_name, RRF_RT_REG_MULTI_SZ, &type, nullptr, &bytes);
    if (q1 != ERROR_SUCCESS || bytes < sizeof(wchar_t) * 2) {
        return out;
    }
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 2, L'\0');
    DWORD read_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (::RegGetValueW(
            root, subkey, value_name, RRF_RT_REG_MULTI_SZ, &type, buf.data(), &read_bytes) !=
        ERROR_SUCCESS) {
        return out;
    }
    const wchar_t* p = buf.data();
    const wchar_t* end = buf.data() + (read_bytes / sizeof(wchar_t));
    while (p < end && *p != L'\0') {
        const size_t len = ::wcsnlen(p, static_cast<size_t>(end - p));
        if (len > 0) {
            out.emplace_back(p, len);
        }
        p += len + 1;
    }
    return out;
}

[[nodiscard]] LONG WriteRegMultiSzList(
    HKEY key,
    const wchar_t* value_name,
    const std::vector<std::wstring>& items) noexcept {
    if (items.empty()) {
        const LONG rc = ::RegDeleteValueW(key, value_name);
        return (rc == ERROR_FILE_NOT_FOUND) ? ERROR_SUCCESS : rc;
    }
    std::vector<wchar_t> buf;
    for (const auto& s : items) {
        if (s.empty()) {
            continue;
        }
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(L'\0');
    }
    if (buf.empty()) {
        const LONG rc = ::RegDeleteValueW(key, value_name);
        return (rc == ERROR_FILE_NOT_FOUND) ? ERROR_SUCCESS : rc;
    }
    buf.push_back(L'\0');
    return ::RegSetValueExW(
        key,
        value_name,
        0,
        REG_MULTI_SZ,
        reinterpret_cast<const BYTE*>(buf.data()),
        static_cast<DWORD>(buf.size() * sizeof(wchar_t)));
}

[[nodiscard]] bool ContainsIgnoreCase(
    const std::vector<std::wstring>& list,
    std::wstring_view target) noexcept {
    for (const auto& s : list) {
        if (s.size() == target.size() && ::_wcsnicmp(s.c_str(), target.data(), target.size()) == 0) {
            return true;
        }
    }
    return false;
}

void EraseIgnoreCase(std::vector<std::wstring>& list, std::wstring_view target) noexcept {
    list.erase(
        std::remove_if(
            list.begin(),
            list.end(),
            [target](const std::wstring& s) {
                return s.size() == target.size() &&
                       ::_wcsnicmp(s.c_str(), target.data(), target.size()) == 0;
            }),
        list.end());
}

[[nodiscard]] HRESULT DirectSetAppPrivacyPolicy(
    PrivacyCapability cap,
    const std::wstring& pfn,
    bool allow) noexcept {
    if (!IsValidPackageFamilyName(pfn)) {
        return E_INVALIDARG;
    }

    HKEY key = nullptr;
    const LONG open_rc = ::RegCreateKeyExW(
        HKEY_LOCAL_MACHINE,
        kAppPrivacyPolicySubkey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_READ | KEY_SET_VALUE,
        nullptr,
        &key,
        nullptr);
    if (open_rc != ERROR_SUCCESS || key == nullptr) {
        return HRESULT_FROM_WIN32(open_rc);
    }

    const std::wstring prefix = AppPrivacyPolicyPrefix(cap);
    const std::wstring allow_name = prefix + L"_ForceAllowTheseApps";
    const std::wstring deny_name = prefix + L"_ForceDenyTheseApps";
    const std::wstring user_ctrl_name = prefix + L"_UserInControlOfTheseApps";

    std::vector<std::wstring> allow_list =
        ReadRegMultiSzList(HKEY_LOCAL_MACHINE, kAppPrivacyPolicySubkey, allow_name.c_str());
    std::vector<std::wstring> deny_list =
        ReadRegMultiSzList(HKEY_LOCAL_MACHINE, kAppPrivacyPolicySubkey, deny_name.c_str());
    std::vector<std::wstring> user_ctrl_list =
        ReadRegMultiSzList(HKEY_LOCAL_MACHINE, kAppPrivacyPolicySubkey, user_ctrl_name.c_str());

    const bool had_user_ctrl = ContainsIgnoreCase(user_ctrl_list, pfn);
    if (had_user_ctrl) {
        EraseIgnoreCase(user_ctrl_list, pfn);
    }

    if (allow) {
        EraseIgnoreCase(deny_list, pfn);
        if (!ContainsIgnoreCase(allow_list, pfn)) {
            allow_list.push_back(pfn);
        }
    } else {
        EraseIgnoreCase(allow_list, pfn);
        if (!ContainsIgnoreCase(deny_list, pfn)) {
            deny_list.push_back(pfn);
        }
    }

    LONG rc = WriteRegMultiSzList(key, allow_name.c_str(), allow_list);
    if (rc == ERROR_SUCCESS) {
        rc = WriteRegMultiSzList(key, deny_name.c_str(), deny_list);
    }
    if (rc == ERROR_SUCCESS && had_user_ctrl) {
        rc = WriteRegMultiSzList(key, user_ctrl_name.c_str(), user_ctrl_list);
    }

    ::RegCloseKey(key);
    return (rc == ERROR_SUCCESS) ? S_OK : HRESULT_FROM_WIN32(rc);
}

constexpr wchar_t kConsentStoreSubkeyPrefix[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\";
constexpr wchar_t kCapabilitiesSubkeyPrefix[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\Capabilities\\";
constexpr wchar_t kLocationAndSensorsPolicySubkey[] =
    L"SOFTWARE\\Policies\\Microsoft\\Windows\\LocationAndSensors";

[[nodiscard]] PrivacyConsentValue ParseConsentStoreValueString(std::wstring_view raw) noexcept {
    if (raw.size() == 5 && ::_wcsnicmp(raw.data(), L"Allow", 5) == 0) {
        return PrivacyConsentValue::Allow;
    }
    if (raw.size() == 4 && ::_wcsnicmp(raw.data(), L"Deny", 4) == 0) {
        return PrivacyConsentValue::Deny;
    }
    if (raw.size() == 6 && ::_wcsnicmp(raw.data(), L"Prompt", 6) == 0) {
        return PrivacyConsentValue::Prompt;
    }
    return PrivacyConsentValue::Unknown;
}

[[nodiscard]] bool ReadConsentStoreValue(
    HKEY root,
    const wchar_t* cap_name,
    const wchar_t* sub_id,
    PrivacyConsentValue* out_val = nullptr) noexcept {
    if (cap_name == nullptr || cap_name[0] == L'\0') {
        return false;
    }
    std::wstring path = std::wstring(kConsentStoreSubkeyPrefix) + cap_name;
    if (sub_id != nullptr && sub_id[0] != L'\0') {
        path.push_back(L'\\');
        path += sub_id;
    }

    wchar_t buf[32]{};
    DWORD bytes = sizeof(buf);
    if (::RegGetValueW(root, path.c_str(), L"Value", RRF_RT_REG_SZ, nullptr, buf, &bytes) !=
        ERROR_SUCCESS) {
        return false;
    }
    const size_t len = ::wcsnlen(buf, std::size(buf));
    const PrivacyConsentValue parsed = ParseConsentStoreValueString(std::wstring_view(buf, len));
    if (parsed == PrivacyConsentValue::Unknown) {
        return false;
    }
    if (out_val != nullptr) {
        *out_val = parsed;
    }
    return true;
}

[[nodiscard]] bool ReadCapabilityInitDenied(
    const wchar_t* cap_name,
    const wchar_t* value_name) noexcept {
    if (cap_name == nullptr || value_name == nullptr) {
        return false;
    }
    const std::wstring path = std::wstring(kCapabilitiesSubkeyPrefix) + cap_name;
    DWORD val = 0;
    DWORD bytes = sizeof(val);
    return ::RegGetValueW(
               HKEY_LOCAL_MACHINE,
               path.c_str(),
               value_name,
               RRF_RT_REG_DWORD,
               nullptr,
               &val,
               &bytes) == ERROR_SUCCESS &&
           val != 0;
}

[[nodiscard]] bool ReadAppPrivacyGlobalPolicy(
    PrivacyCapability cap,
    PrivacyConsentValue& out_val) noexcept {
    DWORD val = 0;
    DWORD bytes = sizeof(val);
    if (::RegGetValueW(
            HKEY_LOCAL_MACHINE,
            kAppPrivacyPolicySubkey,
            AppPrivacyPolicyPrefix(cap),
            RRF_RT_REG_DWORD,
            nullptr,
            &val,
            &bytes) != ERROR_SUCCESS) {
        return false;
    }
    if (val == 1u) {
        out_val = PrivacyConsentValue::Allow;
        return true;
    }
    if (val == 2u) {
        out_val = PrivacyConsentValue::Deny;
        return true;
    }
    return false;
}

[[nodiscard]] bool IsLocationDisabledByPolicy() noexcept {
    DWORD val = 0;
    DWORD bytes = sizeof(val);
    return ::RegGetValueW(
               HKEY_LOCAL_MACHINE,
               kLocationAndSensorsPolicySubkey,
               L"DisableLocation",
               RRF_RT_REG_DWORD,
               nullptr,
               &val,
               &bytes) == ERROR_SUCCESS &&
           val != 0;
}

void EnumerateUserAppConsentsFromRegistryReadOnly(
    PrivacyCapability cap,
    const wchar_t* cap_name,
    bool storage_hardened_wave2,
    const std::vector<std::wstring>& policy_allow_apps,
    const std::vector<std::wstring>& policy_deny_apps,
    const std::vector<std::wstring>& policy_user_ctrl_apps,
    std::vector<PrivacyAppConsentItem>& out_apps) noexcept {
    if (cap_name == nullptr || cap_name[0] == L'\0') {
        return;
    }
    const std::wstring base_path = std::wstring(kConsentStoreSubkeyPrefix) + cap_name;
    HKEY cap_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, base_path.c_str(), 0, KEY_READ, &cap_key) !=
            ERROR_SUCCESS ||
        cap_key == nullptr) {
        return;
    }

    PrivacyConsentValue global_policy_val = PrivacyConsentValue::Unknown;
    const bool has_global_policy = ReadAppPrivacyGlobalPolicy(cap, global_policy_val);

    wchar_t subkey_name[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(subkey_name));
        const LONG rc = ::RegEnumKeyExW(
            cap_key, idx, subkey_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc != ERROR_SUCCESS || name_len == 0) {
            continue;
        }
        const std::wstring_view sub_view(subkey_name, name_len);
        if (::_wcsicmp(subkey_name, L"NonPackaged") == 0 || !IsValidPackageFamilyName(sub_view)) {
            continue;
        }

        PrivacyConsentValue val = PrivacyConsentValue::Unknown;
        if (!ReadConsentStoreValue(HKEY_CURRENT_USER, cap_name, subkey_name, &val)) {
            continue;
        }

        PrivacyAppConsentItem entry{};
        entry.package_family_name.assign(subkey_name, name_len);
        entry.display_name = ResolveAppxFriendlyName(entry.package_family_name);
        entry.value = val;

        if (ContainsIgnoreCase(policy_allow_apps, entry.package_family_name)) {
            entry.value = PrivacyConsentValue::Allow;
            entry.locked_by_policy = !storage_hardened_wave2;
        } else if (ContainsIgnoreCase(policy_deny_apps, entry.package_family_name)) {
            entry.value = PrivacyConsentValue::Deny;
            entry.locked_by_policy = !storage_hardened_wave2;
        } else if (has_global_policy &&
                   !ContainsIgnoreCase(policy_user_ctrl_apps, entry.package_family_name)) {
            entry.value = global_policy_val;
            entry.locked_by_policy = true;
        }

        out_apps.push_back(std::move(entry));
    }

    ::RegCloseKey(cap_key);
    std::sort(
        out_apps.begin(),
        out_apps.end(),
        [](const PrivacyAppConsentItem& a, const PrivacyAppConsentItem& b) {
            return ::_wcsicmp(a.display_name.c_str(), b.display_name.c_str()) < 0;
        });
}

constexpr uint64_t kSelfWlanLocationSuppressWindowMs = 8000ULL;
std::atomic<uint64_t> g_self_wlan_location_suppress_until_ms{0};

void ExtendSelfWlanLocationSuppression() noexcept {
    const uint64_t target = ::GetTickCount64() + kSelfWlanLocationSuppressWindowMs;
    uint64_t cur = g_self_wlan_location_suppress_until_ms.load(std::memory_order_acquire);
    while (cur < target &&
           !g_self_wlan_location_suppress_until_ms.compare_exchange_weak(
               cur, target, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
}

[[nodiscard]] bool IsSelfWlanLocationSuppressedNow() noexcept {
    const uint64_t until = g_self_wlan_location_suppress_until_ms.load(std::memory_order_acquire);
    return (until != 0) && (::GetTickCount64() <= until);
}

} // namespace

// ============================================================================
// PrivacyAccessService Implementation
// ============================================================================

const wchar_t* PrivacyAccessService::CapabilityApiName(PrivacyCapability cap) noexcept {
    switch (cap) {
        case PrivacyCapability::Location: return L"location";
        case PrivacyCapability::Microphone: return L"microphone";
        case PrivacyCapability::Camera: return L"webcam";
        default: return L"location";
    }
}

void PrivacyAccessService::NotifyExpectedSelfWlanLocationAccess() noexcept {
    ExtendSelfWlanLocationSuppression();
}

PrivacyAccessService::PrivacyAccessService() = default;

PrivacyAccessService::~PrivacyAccessService() noexcept {
    Stop();
}

void PrivacyAccessService::Start() {
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    stop_requested_.store(false, std::memory_order_release);
    usage_dirty_.store(true, std::memory_order_release);
    consent_dirty_.store(false, std::memory_order_release);

    wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (wake_event_ == nullptr) {
        started_.store(false, std::memory_order_release);
        return;
    }

    usage_wnf_ctx_ = WnfContext{this, false};
    access_wnf_ctx_ = WnfContext{this, true};

    // Subscribe to UsageChangeWnf & AccessChangeWnf for Location, Microphone, Camera.
    const WnfApi& wnf = GetWnfApi();
    if (wnf.subscribe != nullptr && wnf.unsubscribe != nullptr) {
        for (size_t i = 0; i < kCapCount; ++i) {
            const auto cap = static_cast<PrivacyCapability>(i);
            const uint64_t usage_wnf = ReadCapabilityWnfFromRegistry(cap, L"UsageChangeWnf");
            if (usage_wnf != 0) {
                const LONG st = wnf.subscribe(
                    &usage_wnf_subs_[i],
                    usage_wnf,
                    0,
                    &PrivacyAccessService::OnWnfNotification,
                    &usage_wnf_ctx_,
                    nullptr,
                    0,
                    0);
                if (st < 0) {
                    usage_wnf_subs_[i] = nullptr;
                }
            }
            const uint64_t access_wnf = ReadCapabilityWnfFromRegistry(cap, L"AccessChangeWnf");
            if (access_wnf != 0) {
                const LONG st = wnf.subscribe(
                    &access_wnf_subs_[i],
                    access_wnf,
                    0,
                    &PrivacyAccessService::OnWnfNotification,
                    &access_wnf_ctx_,
                    nullptr,
                    0,
                    0);
                if (st < 0) {
                    access_wnf_subs_[i] = nullptr;
                }
            }
        }
    }

    worker_thread_ = std::thread([this]() noexcept { WorkerLoop(); });
}

void PrivacyAccessService::Stop() noexcept {
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    stop_requested_.store(true, std::memory_order_release);

    // Unsubscribe WNF first and wait for any in-flight callbacks to drain.
    const WnfApi& wnf = GetWnfApi();
    if (wnf.unsubscribe != nullptr) {
        for (void*& sub : usage_wnf_subs_) {
            if (sub != nullptr) {
                (void)wnf.unsubscribe(sub);
                sub = nullptr;
            }
        }
        for (void*& sub : access_wnf_subs_) {
            if (sub != nullptr) {
                (void)wnf.unsubscribe(sub);
                sub = nullptr;
            }
        }
    }

    if (wake_event_ != nullptr) {
        ::SetEvent(wake_event_);
    }
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    if (wake_event_ != nullptr) {
        ::CloseHandle(wake_event_);
        wake_event_ = nullptr;
    }

    std::lock_guard<std::mutex> lk(state_mutex_);
    cached_usage_ = {};
    cached_recent_ = {};
    usage_changed_cb_ = nullptr;
    consent_changed_cb_ = nullptr;
}

void PrivacyAccessService::SetUsageChangedCallback(UsageChangedCallback cb) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    usage_changed_cb_ = std::move(cb);
}

void PrivacyAccessService::SetConsentChangedCallback(ConsentChangedCallback cb) {
    std::lock_guard<std::mutex> lk(state_mutex_);
    consent_changed_cb_ = std::move(cb);
}

PrivacyUsageSnapshot PrivacyAccessService::GetUsageSnapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return cached_usage_;
}

PrivacyRecentSnapshot PrivacyAccessService::GetRecentSnapshot() const {
    std::lock_guard<std::mutex> lk(state_mutex_);
    return cached_recent_;
}

void PrivacyAccessService::UpdateRecentLocked(
    const PrivacyUsageSnapshot& prev,
    const PrivacyUsageSnapshot& next) noexcept {
    try {
        SYSTEMTIME now{};
        ::GetLocalTime(&now);

        auto same_name = [](const std::wstring& a, const std::wstring& b) noexcept -> bool {
            return _wcsicmp(a.c_str(), b.c_str()) == 0;
        };

        auto contains_name = [&](const std::vector<PrivacyActiveApp>& list,
                                 const std::wstring& name) noexcept -> bool {
            for (const auto& item : list) {
                if (same_name(item.display_name, name)) {
                    return true;
                }
            }
            return false;
        };

        for (size_t i = 0; i < kCapCount; ++i) {
            const auto& prev_apps = prev.active_apps[i];
            const auto& next_apps = next.active_apps[i];
            auto& recent = cached_recent_.recent_apps[i];

            for (const auto& old_app : prev_apps) {
                if (old_app.display_name.empty() ||
                    contains_name(next_apps, old_app.display_name)) {
                    continue;
                }
                auto it = std::find_if(recent.begin(), recent.end(), [&](const PrivacyRecentApp& r) {
                    return same_name(r.display_name, old_app.display_name);
                });
                if (it != recent.end()) {
                    recent.erase(it);
                }
                recent.insert(recent.begin(), PrivacyRecentApp{old_app.display_name, now, false});
            }

            for (const auto& cur_app : next_apps) {
                if (cur_app.display_name.empty()) {
                    continue;
                }
                const bool was_active = contains_name(prev_apps, cur_app.display_name);
                auto it = std::find_if(recent.begin(), recent.end(), [&](const PrivacyRecentApp& r) {
                    return same_name(r.display_name, cur_app.display_name);
                });
                if (!was_active) {
                    if (it != recent.end()) {
                        recent.erase(it);
                    }
                    recent.insert(recent.begin(), PrivacyRecentApp{cur_app.display_name, now, true});
                } else if (it != recent.end()) {
                    it->is_active = true;
                } else {
                    recent.insert(recent.begin(), PrivacyRecentApp{cur_app.display_name, now, true});
                }
            }

            for (auto& r : recent) {
                if (r.is_active && !contains_name(next_apps, r.display_name)) {
                    r.is_active = false;
                    r.last_seen_local = now;
                }
            }

            std::stable_partition(
                recent.begin(), recent.end(), [](const PrivacyRecentApp& r) noexcept {
                    return r.is_active;
                });

            if (recent.size() > PrivacyRecentSnapshot::kMaxRecentPerCap) {
                recent.resize(PrivacyRecentSnapshot::kMaxRecentPerCap);
            }
        }
    } catch (...) {
    }
}

LONG NTAPI PrivacyAccessService::OnWnfNotification(
    uint64_t /*state_name*/,
    uint32_t /*change_stamp*/,
    void* /*type_id*/,
    void* callback_context,
    const void* /*buffer*/,
    uint32_t /*length*/) noexcept {
    auto* ctx = static_cast<WnfContext*>(callback_context);
    if (ctx == nullptr || ctx->self == nullptr) {
        return 0;
    }
    if (ctx->is_access_change) {
        ctx->self->SignalConsentChanged();
    } else {
        ctx->self->SignalUsageRefresh();
    }
    return 0;
}

void PrivacyAccessService::SignalUsageRefresh() noexcept {
    if (stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    usage_dirty_.store(true, std::memory_order_release);
    if (wake_event_ != nullptr) {
        ::SetEvent(wake_event_);
    }
}

void PrivacyAccessService::SignalConsentChanged() noexcept {
    if (stop_requested_.load(std::memory_order_acquire)) {
        return;
    }
    consent_dirty_.store(true, std::memory_order_release);
    if (wake_event_ != nullptr) {
        ::SetEvent(wake_event_);
    }
}

void PrivacyAccessService::WorkerLoop() noexcept {
    ScopedRoMta ro;
    bool first_run = true;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (!first_run) {
            const DWORD wait_r = ::WaitForSingleObject(wake_event_, INFINITE);
            if (wait_r != WAIT_OBJECT_0 || stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            // Brief 40ms coalesce when an app activates mic + camera simultaneously.
            ::Sleep(40);
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
        }
        first_run = false;

        if (usage_dirty_.exchange(false, std::memory_order_acq_rel)) {
            PrivacyUsageSnapshot next = QueryUsageSnapshotMta();
            UsageChangedCallback cb_copy;
            bool changed = false;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                if (!(next == cached_usage_)) {
                    UpdateRecentLocked(cached_usage_, next);
                    cached_usage_ = next;
                    changed = true;
                    cb_copy = usage_changed_cb_;
                }
            }
            if (changed && cb_copy) {
                try {
                    cb_copy(next);
                } catch (...) {
                }
            }
        }

        if (consent_dirty_.exchange(false, std::memory_order_acq_rel)) {
            ConsentChangedCallback cb_copy;
            {
                std::lock_guard<std::mutex> lk(state_mutex_);
                cb_copy = consent_changed_cb_;
            }
            if (cb_copy) {
                try {
                    cb_copy();
                } catch (...) {
                }
            }
        }
    }
}

PrivacyUsageSnapshot PrivacyAccessService::QueryUsageSnapshotMta() noexcept {
    PrivacyUsageSnapshot snap{};

    ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityUsage");
    Microsoft::WRL::ComPtr<ICamUsageStatics> factory;
    const HRESULT hr_fac = ::RoGetActivationFactory(
        cls.Get(), kIidICamUsageStatics, reinterpret_cast<void**>(factory.GetAddressOf()));

    bool mic_queried_ok = false;

    if (SUCCEEDED(hr_fac) && factory) {
        for (size_t i = 0; i < kCapCount; ++i) {
            const auto cap = static_cast<PrivacyCapability>(i);
            ScopedHString hcap(CapabilityApiName(cap));
            Microsoft::WRL::ComPtr<ICamUsage> usage;
            if (FAILED(factory->Create(hcap.Get(), &usage)) || !usage) {
                continue;
            }

            uint32_t count = 0;
            ProcessDisplayInformationWire* items = nullptr;
            const HRESULT hr_q =
                usage->GetProcessDisplayInformationForAppsUsingCapability(&count, &items);
            if (SUCCEEDED(hr_q)) {
                if (cap == PrivacyCapability::Microphone) {
                    mic_queried_ok = true;
                }
                if (items != nullptr && count > 0) {
                    const uint32_t self_pid = static_cast<uint32_t>(::GetCurrentProcessId());
                    const bool suppress_self_location =
                        (cap == PrivacyCapability::Location) && IsSelfWlanLocationSuppressedNow();
                    std::unordered_set<uint32_t> seen_pids;
                    auto& dst = snap.active_apps[i];
                    dst.reserve(count);
                    for (uint32_t idx = 0; idx < count; ++idx) {
                        const uint32_t pid = items[idx].process_id;
                        std::wstring name;
                        if (items[idx].display_name != nullptr) {
                            UINT32 len = 0;
                            const wchar_t* raw =
                                ::WindowsGetStringRawBuffer(items[idx].display_name, &len);
                            if (raw != nullptr && len > 0) {
                                name.assign(raw, len);
                            }
                            ::WindowsDeleteString(items[idx].display_name);
                            items[idx].display_name = nullptr;
                        }
                        if (suppress_self_location && pid == self_pid) {
                            continue;
                        }
                        if (name.empty() && pid != 0) {
                            name = ResolveProcessFallbackName(pid);
                        }
                        if (pid != 0 && !seen_pids.insert(pid).second) {
                            continue;
                        }
                        if (!name.empty()) {
                            const bool dup_name = std::any_of(
                                dst.begin(), dst.end(), [&](const PrivacyActiveApp& a) noexcept {
                                    return _wcsicmp(a.display_name.c_str(), name.c_str()) == 0;
                                });
                            if (!dup_name) {
                                dst.push_back(PrivacyActiveApp{pid, std::move(name)});
                            }
                        }
                    }
                    ::CoTaskMemFree(items);
                } else if (items != nullptr) {
                    ::CoTaskMemFree(items);
                }
            }
        }
    }

    // Fallback for microphone when camsvc/CapabilityUsage is unavailable.
    if (!mic_queried_ok) {
        snap.active_apps[static_cast<size_t>(PrivacyCapability::Microphone)] =
            QueryMicrophoneFallbackCoreAudio();
    }

    return snap;
}

PrivacyConsentSnapshot PrivacyAccessService::QueryConsentSnapshot() noexcept {
    PrivacyConsentSnapshot snap{};
    snap.storage_hardened_wave2 = IsCamStorageHardenedWave2Present();
    snap.user_writes_allowed = !snap.storage_hardened_wave2;
    snap.app_writes_require_elevation = snap.storage_hardened_wave2;

    for (size_t i = 0; i < kCapCount; ++i) {
        snap.capabilities[i].capability = static_cast<PrivacyCapability>(i);
    }

    ScopedRoMta ro;
    const std::wstring sid = GetCurrentUserSidString();
    if (sid.empty()) {
        return snap;
    }

    ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityConsentManager");
    Microsoft::WRL::ComPtr<ICamConsentStatics> factory;
    if (FAILED(::RoGetActivationFactory(
            cls.Get(),
            kIidICamConsentStatics,
            reinterpret_cast<void**>(factory.GetAddressOf()))) ||
        !factory) {
        return snap;
    }

    ScopedHString hsid(sid);
    ScopedHString hnp(L"NonPackaged");

    for (size_t i = 0; i < kCapCount; ++i) {
        const auto cap = static_cast<PrivacyCapability>(i);
        auto& out = snap.capabilities[i];
        const wchar_t* cap_name = CapabilityApiName(cap);
        ScopedHString hcap(cap_name);
        Microsoft::WRL::ComPtr<ICamConsentMgr> mgr;
        const bool has_mgr = SUCCEEDED(factory->Create(hcap.Get(), &mgr)) && mgr;

        auto read_consent = [](ICamConsent* c,
                               PrivacyConsentValue& out_val,
                               bool& out_locked) noexcept {
            if (c == nullptr) {
                return;
            }
            int32_t v = 0;
            if (SUCCEEDED(c->get_Value(&v))) {
                out_val = ToConsentValue(v);
            }
            boolean hi = 0;
            if (SUCCEEDED(c->get_IsSetByHigherAuthority(&hi))) {
                out_locked = (hi != 0);
            }
        };

        // Guard every CapabilityConsentManager::Get* call with a pure read-only
        // ConsentStore registry Value existence check. Calling Get* when Value is
        // missing triggers camsvc lazy-init (SetDefaultConsent) which persists
        // defaults to both DB and registry — notably writing location\NonPackaged=Deny
        // (due to InitUserGlobalConsentDenied=1) and breaking desktop Wi-Fi scanning.
        // Note: Desktop ("NonPackaged") consent maps to Settings' ClassicGlobal switch
        // and must use GetUserAppConsent / SetUserAppConsent (not *WithConsentId,
        // which targets a separate UserGlobalWithConsentID table on Win11 26H2+).
        const bool has_sys_val = ReadConsentStoreValue(HKEY_LOCAL_MACHINE, cap_name, nullptr);
        const bool has_usr_val = ReadConsentStoreValue(HKEY_CURRENT_USER, cap_name, nullptr);
        const bool has_np_val = ReadConsentStoreValue(HKEY_CURRENT_USER, cap_name, L"NonPackaged");

        PrivacyConsentValue app_privacy_global_val = PrivacyConsentValue::Unknown;
        const bool has_app_privacy_global_policy =
            ReadAppPrivacyGlobalPolicy(cap, app_privacy_global_val);
        const bool init_usr_denied =
            ReadCapabilityInitDenied(cap_name, L"InitUserGlobalConsentDenied");

        if (has_sys_val && has_mgr) {
            Microsoft::WRL::ComPtr<ICamConsent> sys_c;
            if (SUCCEEDED(mgr->GetSystemGlobalConsent(&sys_c)) && sys_c) {
                read_consent(sys_c.Get(), out.system_global, out.system_locked_by_policy);
                out.queried = true;
            }
        } else {
            if (cap == PrivacyCapability::Location && IsLocationDisabledByPolicy()) {
                out.system_global = PrivacyConsentValue::Deny;
                out.system_locked_by_policy = true;
            } else {
                const bool init_sys_denied =
                    ReadCapabilityInitDenied(cap_name, L"InitSystemGlobalConsentDenied");
                out.system_global =
                    init_sys_denied ? PrivacyConsentValue::Deny : PrivacyConsentValue::Allow;
                out.system_locked_by_policy = false;
            }
            out.queried = true;
        }

        if (has_usr_val && has_mgr) {
            Microsoft::WRL::ComPtr<ICamConsent> usr_c;
            if (SUCCEEDED(mgr->GetUserGlobalConsent(hsid.Get(), &usr_c)) && usr_c) {
                read_consent(usr_c.Get(), out.user_global, out.user_locked_by_policy);
                out.queried = true;
            }
        } else {
            if (has_app_privacy_global_policy) {
                out.user_global = app_privacy_global_val;
                out.user_locked_by_policy = true;
            } else if (init_usr_denied) {
                out.user_global = (out.system_global == PrivacyConsentValue::Allow)
                                      ? PrivacyConsentValue::Allow
                                      : PrivacyConsentValue::Deny;
                out.user_locked_by_policy = false;
            } else {
                out.user_global = PrivacyConsentValue::Allow;
                out.user_locked_by_policy = false;
            }
            out.queried = true;
        }

        if (has_np_val && has_mgr) {
            Microsoft::WRL::ComPtr<ICamConsent> np_c;
            if (SUCCEEDED(mgr->GetUserAppConsent(hsid.Get(), hnp.Get(), &np_c)) && np_c) {
                read_consent(np_c.Get(), out.non_packaged, out.non_packaged_locked_by_policy);
                out.queried = true;
            }
        } else {
            if (has_app_privacy_global_policy) {
                out.non_packaged = app_privacy_global_val;
                out.non_packaged_locked_by_policy = true;
            } else if (out.user_global != PrivacyConsentValue::Unknown) {
                out.non_packaged = out.user_global;
                out.non_packaged_locked_by_policy = false;
            } else {
                out.non_packaged =
                    init_usr_denied ? PrivacyConsentValue::Deny : PrivacyConsentValue::Allow;
                out.non_packaged_locked_by_policy = false;
            }
            out.queried = true;
        }

        const std::wstring policy_prefix = AppPrivacyPolicyPrefix(cap);
        const std::vector<std::wstring> policy_allow_apps = ReadRegMultiSzList(
            HKEY_LOCAL_MACHINE,
            kAppPrivacyPolicySubkey,
            (policy_prefix + L"_ForceAllowTheseApps").c_str());
        const std::vector<std::wstring> policy_deny_apps = ReadRegMultiSzList(
            HKEY_LOCAL_MACHINE,
            kAppPrivacyPolicySubkey,
            (policy_prefix + L"_ForceDenyTheseApps").c_str());

        // GetUserAppConsentList also triggers camsvc lazy-init of HKCU\<cap>\Value when
        // app subkeys exist without a parent Value (observed on Clean Win11 24H2).
        // Only invoke it when HKCU\<cap>\Value already exists; otherwise enumerate read-only.
        if (has_usr_val && has_mgr) {
            Microsoft::WRL::ComPtr<IVectorViewRaw<ICamConsent*>> app_list;
            if (SUCCEEDED(mgr->GetUserAppConsentList(hsid.Get(), &app_list)) && app_list) {
                uint32_t app_count = 0;
                if (SUCCEEDED(app_list->get_Size(&app_count)) && app_count > 0) {
                    out.app_consents.reserve(app_count);
                    for (uint32_t idx = 0; idx < app_count; ++idx) {
                        ICamConsent* raw_item = nullptr;
                        if (FAILED(app_list->GetAt(idx, &raw_item)) || raw_item == nullptr) {
                            continue;
                        }
                        Microsoft::WRL::ComPtr<ICamConsent> item;
                        item.Attach(raw_item);

                        HSTRING h_pfn = nullptr;
                        if (FAILED(item->get_PackageFamilyName(&h_pfn)) || h_pfn == nullptr) {
                            continue;
                        }
                        UINT32 pfn_len = 0;
                        const wchar_t* pfn_raw = ::WindowsGetStringRawBuffer(h_pfn, &pfn_len);
                        std::wstring pfn = (pfn_raw != nullptr && pfn_len > 0)
                                               ? std::wstring(pfn_raw, pfn_len)
                                               : std::wstring{};
                        ::WindowsDeleteString(h_pfn);
                        if (pfn.empty()) {
                            continue;
                        }

                        PrivacyAppConsentItem entry{};
                        entry.package_family_name = std::move(pfn);
                        entry.display_name = ResolveAppxFriendlyName(entry.package_family_name);
                        read_consent(item.Get(), entry.value, entry.locked_by_policy);
                        if (snap.storage_hardened_wave2 &&
                            (ContainsIgnoreCase(policy_allow_apps, entry.package_family_name) ||
                             ContainsIgnoreCase(policy_deny_apps, entry.package_family_name))) {
                            entry.locked_by_policy = false;
                        }
                        out.app_consents.push_back(std::move(entry));
                    }

                    std::sort(
                        out.app_consents.begin(),
                        out.app_consents.end(),
                        [](const PrivacyAppConsentItem& a, const PrivacyAppConsentItem& b) {
                            return ::_wcsicmp(a.display_name.c_str(), b.display_name.c_str()) < 0;
                        });
                }
            }
        } else {
            const std::vector<std::wstring> policy_user_ctrl_apps = ReadRegMultiSzList(
                HKEY_LOCAL_MACHINE,
                kAppPrivacyPolicySubkey,
                (policy_prefix + L"_UserInControlOfTheseApps").c_str());
            EnumerateUserAppConsentsFromRegistryReadOnly(
                cap,
                cap_name,
                snap.storage_hardened_wave2,
                policy_allow_apps,
                policy_deny_apps,
                policy_user_ctrl_apps,
                out.app_consents);
        }
    }

    snap.queried = true;
    return snap;
}

PrivacyOpResult PrivacyAccessService::SetSystemGlobalConsent(
    PrivacyCapability cap,
    bool allow) noexcept {
    PrivacyOpResult res{};
    if (IsProcessElevatedAdmin()) {
        const HRESULT hr = DirectSetSystemGlobalConsent(cap, allow);
        res.ok = SUCCEEDED(hr);
        res.access_denied = (hr == E_ACCESSDENIED);
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }

    const std::wstring params = std::wstring(L"--privacy-op set-system ") +
                                CapabilityApiName(cap) + (allow ? L" allow" : L" deny");
    return RunElevatedSelfPrivacyOp(params, 25000);
}

PrivacyOpResult PrivacyAccessService::SetUserGlobalConsent(
    PrivacyCapability cap,
    bool allow) noexcept {
    PrivacyOpResult res{};
    ScopedRoMta ro;
    const std::wstring sid = GetCurrentUserSidString();
    if (sid.empty()) {
        res.error_code = E_FAIL;
        return res;
    }

    ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityConsentManager");
    Microsoft::WRL::ComPtr<ICamConsentStatics> factory;
    HRESULT hr = ::RoGetActivationFactory(
        cls.Get(), kIidICamConsentStatics, reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }
    ScopedHString hcap(CapabilityApiName(cap));
    Microsoft::WRL::ComPtr<ICamConsentMgr> mgr;
    hr = factory->Create(hcap.Get(), &mgr);
    if (FAILED(hr) || !mgr) {
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }
    ScopedHString hsid(sid);
    hr = mgr->SetUserGlobalConsent(hsid.Get(), allow ? 1 : 2);
    res.ok = SUCCEEDED(hr);
    res.access_denied = (hr == E_ACCESSDENIED);
    res.error_code = static_cast<int32_t>(hr);
    return res;
}

PrivacyOpResult PrivacyAccessService::SetNonPackagedConsent(
    PrivacyCapability cap,
    bool allow) noexcept {
    PrivacyOpResult res{};
    ScopedRoMta ro;
    const std::wstring sid = GetCurrentUserSidString();
    if (sid.empty()) {
        res.error_code = E_FAIL;
        return res;
    }

    ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityConsentManager");
    Microsoft::WRL::ComPtr<ICamConsentStatics> factory;
    HRESULT hr = ::RoGetActivationFactory(
        cls.Get(), kIidICamConsentStatics, reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }
    ScopedHString hcap(CapabilityApiName(cap));
    Microsoft::WRL::ComPtr<ICamConsentMgr> mgr;
    hr = factory->Create(hcap.Get(), &mgr);
    if (FAILED(hr) || !mgr) {
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }
    ScopedHString hsid(sid);
    ScopedHString hnp(L"NonPackaged");
    hr = mgr->SetUserAppConsent(hsid.Get(), hnp.Get(), allow ? 1 : 2);
    res.ok = SUCCEEDED(hr);
    res.access_denied = (hr == E_ACCESSDENIED);
    res.error_code = static_cast<int32_t>(hr);
    return res;
}

PrivacyOpResult PrivacyAccessService::SetAppConsent(
    PrivacyCapability cap,
    const std::wstring& package_family_name,
    bool allow) noexcept {
    PrivacyOpResult res{};
    if (!IsValidPackageFamilyName(package_family_name)) {
        res.error_code = E_INVALIDARG;
        return res;
    }

    // Win11 24H2 (unhardened): write directly at Medium-IL without UAC or policy keys.
    if (!IsCamStorageHardenedWave2Present()) {
        ScopedRoMta ro;
        const std::wstring sid = GetCurrentUserSidString();
        if (sid.empty()) {
            res.error_code = E_FAIL;
            return res;
        }

        ScopedHString cls(L"Windows.Internal.CapabilityAccess.Management.CapabilityConsentManager");
        Microsoft::WRL::ComPtr<ICamConsentStatics> factory;
        HRESULT hr = ::RoGetActivationFactory(
            cls.Get(), kIidICamConsentStatics, reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(hr) || !factory) {
            res.error_code = static_cast<int32_t>(hr);
            return res;
        }
        ScopedHString hcap(CapabilityApiName(cap));
        Microsoft::WRL::ComPtr<ICamConsentMgr> mgr;
        hr = factory->Create(hcap.Get(), &mgr);
        if (FAILED(hr) || !mgr) {
            res.error_code = static_cast<int32_t>(hr);
            return res;
        }
        ScopedHString hsid(sid);
        ScopedHString hpfn(package_family_name);
        hr = mgr->SetUserAppConsent(hsid.Get(), hpfn.Get(), allow ? 1 : 2);
        if (SUCCEEDED(hr) || hr != E_ACCESSDENIED) {
            res.ok = SUCCEEDED(hr);
            res.access_denied = (hr == E_ACCESSDENIED);
            res.error_code = static_cast<int32_t>(hr);
            return res;
        }
    }

    // Win11 26H2 (CAM_Hardening_Wave2): write via official AppPrivacy per-app policy.
    if (IsProcessElevatedAdmin()) {
        const HRESULT hr = DirectSetAppPrivacyPolicy(cap, package_family_name, allow);
        res.ok = SUCCEEDED(hr);
        res.access_denied = (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
        res.error_code = static_cast<int32_t>(hr);
        return res;
    }

    const std::wstring params = std::wstring(L"--privacy-op set-app-policy ") +
                                CapabilityApiName(cap) + L" " + package_family_name +
                                (allow ? L" allow" : L" deny");
    return RunElevatedSelfPrivacyOp(params, 25000);
}

int PrivacyAccessService::ExecuteElevatedPrivacyOpCommand(int argc, LPWSTR* argv) noexcept {
    // Supported:
    //   <exe> --privacy-op set-system <location|microphone|webcam> <allow|deny>
    //   <exe> --privacy-op set-app-policy <location|microphone|webcam> <pfn> <allow|deny>
    if (argc < 5 || argv == nullptr) {
        return ERROR_INVALID_PARAMETER;
    }
    if (::_wcsicmp(argv[2], L"set-system") == 0) {
        PrivacyCapability cap = PrivacyCapability::Location;
        if (!ParseCapabilityArg(argv[3], cap)) {
            return ERROR_INVALID_PARAMETER;
        }
        bool allow = false;
        if (::_wcsicmp(argv[4], L"allow") == 0) {
            allow = true;
        } else if (::_wcsicmp(argv[4], L"deny") == 0) {
            allow = false;
        } else {
            return ERROR_INVALID_PARAMETER;
        }

        const HRESULT hr = DirectSetSystemGlobalConsent(cap, allow);
        if (SUCCEEDED(hr)) {
            return 0;
        }
        if (hr == E_ACCESSDENIED) {
            return ERROR_ACCESS_DENIED;
        }
        return static_cast<int>(hr);
    }

    if (::_wcsicmp(argv[2], L"set-app-policy") == 0) {
        if (argc < 6) {
            return ERROR_INVALID_PARAMETER;
        }
        PrivacyCapability cap = PrivacyCapability::Location;
        if (!ParseCapabilityArg(argv[3], cap)) {
            return ERROR_INVALID_PARAMETER;
        }
        const std::wstring pfn = (argv[4] != nullptr) ? std::wstring(argv[4]) : std::wstring{};
        if (!IsValidPackageFamilyName(pfn)) {
            return ERROR_INVALID_PARAMETER;
        }
        bool allow = false;
        if (::_wcsicmp(argv[5], L"allow") == 0) {
            allow = true;
        } else if (::_wcsicmp(argv[5], L"deny") == 0) {
            allow = false;
        } else {
            return ERROR_INVALID_PARAMETER;
        }

        const HRESULT hr = DirectSetAppPrivacyPolicy(cap, pfn, allow);
        if (SUCCEEDED(hr)) {
            return 0;
        }
        if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
            return ERROR_ACCESS_DENIED;
        }
        return static_cast<int>(hr);
    }

    return ERROR_INVALID_PARAMETER;
}

} // namespace liteshell::os
