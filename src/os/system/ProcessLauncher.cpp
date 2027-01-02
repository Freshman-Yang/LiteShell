#include "os/pch.h"
#include "common/DetachedLaunchProtocol.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/system/DriveStorageUtils.h"
#include "os/window/ShellHooks.h"
#include "os/services/DefenderSecurityService.h"

#include <appmodel.h>
#include <chrono>
#include <cwctype>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <vector>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Management.Deployment.h>
#include <winrt/Windows.System.h>

namespace liteshell::os {

namespace {

constexpr wchar_t kWindowsSettingsAumid[] =
    L"windows.immersivecontrolpanel_cw5n1h2txyewy!microsoft.windows.immersivecontrolpanel";
constexpr wchar_t kScreenSketchAumid[] =
    L"Microsoft.ScreenSketch_8wekyb3d8bbwe!App";

[[nodiscard]] bool StartsWithCaseInsensitive(
    std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t ca = str[i];
        wchar_t cb = prefix[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ContainsCaseInsensitive(
    std::wstring_view haystack, std::wstring_view needle) noexcept {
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

[[nodiscard]] std::wstring_view TrimWideWhitespace(std::wstring_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool EqualsCaseInsensitiveWide(
    std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() && StartsWithCaseInsensitive(a, b);
}

[[nodiscard]] bool EndsWithCaseInsensitive(
    std::wstring_view str, std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    const size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        wchar_t ca = str[offset + i];
        wchar_t cb = suffix[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] const std::wstring& GetCachedSystem32Dir() {
    static const std::wstring s_sys_dir = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetSystemDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
    }();
    return s_sys_dir;
}

[[nodiscard]] const std::wstring& GetCachedWindowsDir() {
    static const std::wstring s_win_dir = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring{};
    }();
    return s_win_dir;
}

// Resolves bare system executables (e.g. "control", "rundll32.exe", "mmc.exe", "msconfig")
// strictly inside %SystemRoot%\System32 or %SystemRoot% first to prevent PATH hijacking.
[[nodiscard]] std::wstring TryResolveTrustedSystemBinary(std::wstring_view target) {
    if (target.empty() ||
        target.find(L':') != std::wstring_view::npos ||
        target.find(L'\\') != std::wstring_view::npos ||
        target.find(L'/') != std::wstring_view::npos) {
        return {};
    }

    auto try_in_dir = [&](const std::wstring& base_dir) -> std::wstring {
        if (base_dir.empty()) {
            return {};
        }
        std::wstring candidate = base_dir;
        if (candidate.back() != L'\\' && candidate.back() != L'/') {
            candidate.push_back(L'\\');
        }
        candidate.append(target);
        if (target.find(L'.') == std::wstring_view::npos) {
            candidate.append(L".exe");
        }
        const DWORD attr = ::GetFileAttributesW(candidate.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return candidate;
        }
        return {};
    };

    if (std::wstring sys_hit = try_in_dir(GetCachedSystem32Dir()); !sys_hit.empty()) {
        return sys_hit;
    }
    if (std::wstring win_hit = try_in_dir(GetCachedWindowsDir()); !win_hit.empty()) {
        return win_hit;
    }
    return {};
}

[[nodiscard]] uint64_t HashLaunchKeyCaseInsensitive(
    std::wstring_view target, std::wstring_view args, bool run_as_admin) noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](wchar_t c) noexcept {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    };
    for (wchar_t c : target) mix(c);
    mix(L'|');
    for (wchar_t c : args) mix(c);
    mix(run_as_admin ? L'1' : L'0');
    return h;
}

struct ActiveCountGuard {
    std::atomic<int>& counter;
    ~ActiveCountGuard() noexcept {
        counter.fetch_sub(1, std::memory_order_acq_rel);
    }
};

struct AtomicBoolGuard {
    std::atomic<bool>& flag;
    ~AtomicBoolGuard() noexcept {
        flag.store(false, std::memory_order_release);
    }
};

[[nodiscard]] bool TryAcquireActionSlot(
    std::atomic<ULONGLONG>& last_tick,
    std::atomic<int>& active_count,
    ULONGLONG cooldown_ms,
    int max_concurrent) noexcept {
    const ULONGLONG now = ::GetTickCount64();
    ULONGLONG last = last_tick.load(std::memory_order_relaxed);
    do {
        if (last != 0 && now >= last && (now - last) < cooldown_ms) {
            return false;
        }
    } while (!last_tick.compare_exchange_weak(
        last, now, std::memory_order_acq_rel, std::memory_order_relaxed));

    if (active_count.fetch_add(1, std::memory_order_acq_rel) >= max_concurrent) {
        active_count.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }
    return true;
}

struct UnpackedShortcutTarget {
    std::wstring target_path;
    std::wstring arguments;
    std::wstring working_dir;
};

[[nodiscard]] UnpackedShortcutTarget UnpackLnkForLaunchInSta(const std::wstring& lnk_path) {
    UnpackedShortcutTarget out{};
    Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
    if (FAILED(::CoCreateInstance(
            CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) ||
        !shell_link) {
        return out;
    }
    Microsoft::WRL::ComPtr<IPersistFile> persist_file;
    if (FAILED(shell_link.As(&persist_file)) || !persist_file) {
        return out;
    }
    if (FAILED(persist_file->Load(lnk_path.c_str(), STGM_READ))) {
        return out;
    }

    wchar_t target_buf[MAX_PATH]{};
    if (SUCCEEDED(shell_link->GetPath(target_buf, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
        target_buf[0] != L'\0') {
        out.target_path = ProcessLauncher::ExpandEnvStrings(target_buf);
    } else {
        target_buf[0] = L'\0';
        if (SUCCEEDED(shell_link->GetPath(target_buf, MAX_PATH, nullptr, 0)) &&
            target_buf[0] != L'\0') {
            out.target_path = ProcessLauncher::ExpandEnvStrings(target_buf);
        }
    }

    if (out.target_path.empty()) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(shell_link->GetIDList(&pidl)) && pidl != nullptr) {
            PWSTR parsing = nullptr;
            if (SUCCEEDED(::SHGetNameFromIDList(
                    pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parsing)) &&
                parsing != nullptr) {
                out.target_path = ProcessLauncher::ExpandEnvStrings(parsing);
                ::CoTaskMemFree(parsing);
            }
            ::ILFree(pidl);
        }
    }

    wchar_t args_buf[INFOTIPSIZE]{};
    if (SUCCEEDED(shell_link->GetArguments(args_buf, INFOTIPSIZE)) && args_buf[0] != L'\0') {
        out.arguments = ProcessLauncher::ExpandEnvStrings(args_buf);
    }

    wchar_t dir_buf[MAX_PATH]{};
    if (SUCCEEDED(shell_link->GetWorkingDirectory(dir_buf, MAX_PATH)) && dir_buf[0] != L'\0') {
        std::wstring expanded_dir =
            std::wstring(TrimWideWhitespace(ProcessLauncher::ExpandEnvStrings(dir_buf)));
        if (!expanded_dir.empty()) {
            const DWORD attrs = ::GetFileAttributesW(expanded_dir.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                out.working_dir = std::move(expanded_dir);
            }
        }
    }

    return out;
}

[[nodiscard]] std::wstring ResolveLnkTargetInSta(const std::wstring& lnk_path) {
    return UnpackLnkForLaunchInSta(lnk_path).target_path;
}

[[nodiscard]] bool LooksLikeUri(std::wstring_view target) noexcept {
    if (StartsWithCaseInsensitive(target, L"::")) {
        return true;
    }
    // e.g. "ms-settings:", "ms-windows-store:", "http://", "https://", "shell:AppsFolder\..."
    const size_t colon = target.find(L':');
    if (colon == std::wstring_view::npos || colon <= 1) {
        return false; // Drive letter like "C:\..." has colon at index 1
    }
    for (size_t i = 0; i < colon; ++i) {
        const wchar_t ch = target[i];
        const bool valid = (ch >= L'a' && ch <= L'z') ||
                           (ch >= L'A' && ch <= L'Z') ||
                           (ch >= L'0' && ch <= L'9') ||
                           ch == L'+' || ch == L'-' || ch == L'.';
        if (!valid) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool LooksLikeUwpAumid(std::wstring_view target) noexcept {
    if (LooksLikeUri(target)) {
        return false;
    }
    if (target.find(L'\\') != std::wstring_view::npos ||
        target.find(L'/') != std::wstring_view::npos) {
        return false;
    }
    return target.find(L'!') != std::wstring_view::npos;
}

[[nodiscard]] LaunchTargetKind DetectTargetKind(std::wstring_view expanded_target) noexcept {
    if (LooksLikeUwpAumid(expanded_target)) {
        return LaunchTargetKind::UwpApp;
    }
    if (LooksLikeUri(expanded_target)) {
        return LaunchTargetKind::UriScheme;
    }
    const DWORD attrs = ::GetFileAttributesW(std::wstring(expanded_target).c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return LaunchTargetKind::FolderPath;
    }
    return LaunchTargetKind::Win32App;
}

struct ScopedComInitializer {
    HRESULT hr = E_FAIL;
    explicit ScopedComInitializer(
        DWORD coinit = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept
        : hr(::CoInitializeEx(nullptr, coinit)) {}
    ~ScopedComInitializer() noexcept {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
    [[nodiscard]] bool IsApartmentInitialized() const noexcept {
        return SUCCEEDED(hr);
    }
};

struct ScopedMtaComInitializer {
    HRESULT hr = E_FAIL;
    ScopedMtaComInitializer() noexcept
        : hr(::CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ScopedMtaComInitializer() noexcept {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
    [[nodiscard]] bool IsMta() const noexcept {
        return SUCCEEDED(hr);
    }
};

[[nodiscard]] Microsoft::WRL::ComPtr<IApplicationActivationManager> CreateActivationManager() noexcept {
    Microsoft::WRL::ComPtr<IApplicationActivationManager> aam;
    HRESULT hr = ::CoCreateInstance(
        CLSID_ApplicationActivationManager,
        nullptr,
        CLSCTX_LOCAL_SERVER,
        IID_PPV_ARGS(&aam));
    if (FAILED(hr) || !aam) {
        hr = ::CoCreateInstance(
            CLSID_ApplicationActivationManager,
            nullptr,
            CLSCTX_INPROC_SERVER | CLSCTX_LOCAL_SERVER,
            IID_PPV_ARGS(&aam));
    }
    if (SUCCEEDED(hr) && aam) {
        (void)::CoAllowSetForegroundWindow(aam.Get(), nullptr);
    }
    return aam;
}

[[nodiscard]] bool TryLaunchUriViaWinRtOnMta(
    std::wstring_view uri_view, bool caller_is_mta) noexcept {
    if (uri_view.empty()) {
        return false;
    }

    auto invoke_winrt = [](std::wstring uri_copy) noexcept -> bool {
        try {
            winrt::Windows::Foundation::Uri uri(uri_copy);
            return winrt::Windows::System::Launcher::LaunchUriAsync(uri).get();
        } catch (...) {
            return false;
        }
    };

    if (caller_is_mta) {
        return invoke_winrt(std::wstring(uri_view));
    }

    // Never call WinRT .get() synchronously on an STA thread; hop to a short-lived MTA worker.
    bool launched = false;
    try {
        std::thread([&launched, &invoke_winrt, copy = std::wstring(uri_view)]() mutable {
            ScopedMtaComInitializer mta_guard;
            launched = invoke_winrt(std::move(copy));
        }).join();
    } catch (...) {
        launched = false;
    }
    return launched;
}

// ============================================================================
// Lightweight IFolderView2 + IPersistIDList + IColumnManager ShellExecute Site
// ============================================================================
// Supplies parent folder identity & active sort order to shell32/windows.storage
// so UWP viewers (Windows Photos, Media Player, Movies & TV) receive
// NeighboringFilesQuery (Next/Previous navigation) with O(1) cost and zero
// directory enumeration. Traditional Win32 apps ignore this site completely.
constexpr PROPERTYKEY kPkeyNull = {
    {0x00000000, 0x0000, 0x0000, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
    0};
constexpr PROPERTYKEY kPkeyItemTypeText = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}},
    4};
constexpr PROPERTYKEY kPkeyItemNameDisplay = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}},
    10};
constexpr PROPERTYKEY kPkeySize = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}},
    12};
constexpr PROPERTYKEY kPkeyDateModified = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}},
    14};
constexpr PROPERTYKEY kPkeyDateCreated = {
    {0xB725F130, 0x47EF, 0x101A, {0xA5, 0xF1, 0x02, 0x60, 0x8C, 0x9E, 0xEB, 0xAC}},
    15};

[[nodiscard]] constexpr PROPERTYKEY MapFolderViewSortKey(FolderViewSortField field) noexcept {
    switch (field) {
        case FolderViewSortField::Size:         return kPkeySize;
        case FolderViewSortField::ItemType:     return kPkeyItemTypeText;
        case FolderViewSortField::DateModified: return kPkeyDateModified;
        case FolderViewSortField::DateCreated:  return kPkeyDateCreated;
        case FolderViewSortField::Name:
        default:                                return kPkeyItemNameDisplay;
    }
}

class ShellFolderViewNeighboringStub final
    : public IFolderView2,
      public IPersistIDList,
      public IColumnManager {
public:
    ShellFolderViewNeighboringStub(
        PIDLIST_ABSOLUTE folder_pidl,
        PROPERTYKEY sort_key,
        bool sort_ascending) noexcept
        : folder_pidl_(folder_pidl),
          sort_key_(sort_key),
          sort_dir_(sort_ascending ? SORT_ASCENDING : SORT_DESCENDING) {}

    ~ShellFolderViewNeighboringStub() noexcept {
        if (folder_pidl_ != nullptr) {
            ::CoTaskMemFree(folder_pidl_);
            folder_pidl_ = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IFolderView || riid == IID_IFolderView2) {
            *ppv = static_cast<IFolderView2*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IPersist || riid == IID_IPersistIDList) {
            *ppv = static_cast<IPersistIDList*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_IColumnManager) {
            *ppv = static_cast<IColumnManager*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG next = ::InterlockedDecrement(&ref_count_);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    // IPersist / IPersistIDList
    STDMETHODIMP GetClassID(CLSID* pClassID) noexcept override {
        if (pClassID == nullptr) {
            return E_POINTER;
        }
        *pClassID = CLSID_NULL;
        return S_OK;
    }
    STDMETHODIMP SetIDList(PCIDLIST_ABSOLUTE) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetIDList(PIDLIST_ABSOLUTE* ppidl) noexcept override {
        if (ppidl == nullptr) {
            return E_POINTER;
        }
        *ppidl = (folder_pidl_ != nullptr) ? ::ILCloneFull(folder_pidl_) : nullptr;
        return (*ppidl != nullptr) ? S_OK : E_FAIL;
    }

    // IColumnManager
    STDMETHODIMP SetColumnInfo(REFPROPERTYKEY, const CM_COLUMNINFO*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetColumnInfo(REFPROPERTYKEY, CM_COLUMNINFO* pcmci) noexcept override {
        if (pcmci == nullptr) {
            return E_POINTER;
        }
        if ((pcmci->dwMask & CM_MASK_STATE) != 0) pcmci->dwState = CM_STATE_VISIBLE;
        if ((pcmci->dwMask & CM_MASK_WIDTH) != 0) pcmci->uWidth = 200;
        if ((pcmci->dwMask & CM_MASK_DEFAULTWIDTH) != 0) pcmci->uDefaultWidth = 200;
        if ((pcmci->dwMask & CM_MASK_IDEALWIDTH) != 0) pcmci->uIdealWidth = 200;
        if ((pcmci->dwMask & CM_MASK_NAME) != 0) ::wcsncpy_s(pcmci->wszName, L"Name", _TRUNCATE);
        return S_OK;
    }
    STDMETHODIMP GetColumnCount(CM_ENUM_FLAGS, UINT* puCount) noexcept override {
        if (puCount == nullptr) {
            return E_POINTER;
        }
        *puCount = (sort_key_.pid != kPkeyItemNameDisplay.pid) ? 2u : 1u;
        return S_OK;
    }
    STDMETHODIMP GetColumns(CM_ENUM_FLAGS, PROPERTYKEY* rgkeyOrder, UINT cColumns) noexcept override {
        if (rgkeyOrder == nullptr || cColumns == 0) {
            return E_INVALIDARG;
        }
        rgkeyOrder[0] = kPkeyItemNameDisplay;
        if (cColumns >= 2 && sort_key_.pid != kPkeyItemNameDisplay.pid) {
            rgkeyOrder[1] = sort_key_;
        }
        return S_OK;
    }
    STDMETHODIMP SetColumns(const PROPERTYKEY*, UINT) noexcept override { return E_NOTIMPL; }

    // IFolderView
    STDMETHODIMP GetCurrentViewMode(UINT* pViewMode) noexcept override {
        if (pViewMode == nullptr) {
            return E_POINTER;
        }
        *pViewMode = FVM_DETAILS;
        return S_OK;
    }
    STDMETHODIMP SetCurrentViewMode(UINT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetFolder(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (folder_pidl_ == nullptr) {
            return E_FAIL;
        }
        if (riid == IID_IPersistFolder2 || riid == IID_IShellFolder || riid == IID_IShellFolder2) {
            return ::SHBindToObject(nullptr, folder_pidl_, nullptr, riid, ppv);
        }
        return ::SHCreateItemFromIDList(folder_pidl_, riid, ppv);
    }
    STDMETHODIMP Item(int, PITEMID_CHILD* ppidl) noexcept override {
        if (ppidl != nullptr) *ppidl = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP ItemCount(UINT, int* pcItems) noexcept override {
        if (pcItems == nullptr) return E_POINTER;
        *pcItems = 1;
        return S_OK;
    }
    STDMETHODIMP Items(UINT, REFIID, void** ppv) noexcept override {
        if (ppv != nullptr) *ppv = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetSelectionMarkedItem(int* piItem) noexcept override {
        if (piItem == nullptr) return E_POINTER;
        *piItem = 0;
        return S_OK;
    }
    STDMETHODIMP GetFocusedItem(int* piItem) noexcept override {
        if (piItem == nullptr) return E_POINTER;
        *piItem = 0;
        return S_OK;
    }
    STDMETHODIMP GetItemPosition(PCUITEMID_CHILD, POINT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetSpacing(POINT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetDefaultSpacing(POINT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetAutoArrange() noexcept override { return S_FALSE; }
    STDMETHODIMP SelectItem(int, DWORD) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SelectAndPositionItems(UINT, PCUITEMID_CHILD_ARRAY, POINT*, DWORD) noexcept override { return E_NOTIMPL; }

    // IFolderView2
    STDMETHODIMP SetGroupBy(REFPROPERTYKEY, BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetGroupBy(PROPERTYKEY* pkey, BOOL* pfAscending) noexcept override {
        if (pkey != nullptr) *pkey = kPkeyNull;
        if (pfAscending != nullptr) *pfAscending = TRUE;
        return S_OK;
    }
    STDMETHODIMP SetViewProperty(PCUITEMID_CHILD, REFPROPERTYKEY, REFPROPVARIANT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetViewProperty(PCUITEMID_CHILD, REFPROPERTYKEY, PROPVARIANT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetTileViewProperties(PCUITEMID_CHILD, LPCWSTR) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetExtendedTileViewProperties(PCUITEMID_CHILD, LPCWSTR) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetText(FVTEXTTYPE, LPCWSTR) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetCurrentFolderFlags(DWORD, DWORD) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetCurrentFolderFlags(DWORD* pdwFlags) noexcept override {
        if (pdwFlags == nullptr) return E_POINTER;
        *pdwFlags = 0;
        return S_OK;
    }
    STDMETHODIMP GetSortColumnCount(int* pcColumns) noexcept override {
        if (pcColumns == nullptr) return E_POINTER;
        *pcColumns = 1;
        return S_OK;
    }
    STDMETHODIMP SetSortColumns(const SORTCOLUMN*, int) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetSortColumns(SORTCOLUMN* rgSortColumns, int cColumns) noexcept override {
        if (rgSortColumns == nullptr || cColumns < 1) {
            return E_INVALIDARG;
        }
        rgSortColumns[0].propkey = sort_key_;
        rgSortColumns[0].direction = sort_dir_;
        return S_OK;
    }
    STDMETHODIMP GetItem(int, REFIID, void** ppv) noexcept override {
        if (ppv != nullptr) *ppv = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetVisibleItem(int, BOOL, int* piItem) noexcept override {
        if (piItem != nullptr) *piItem = -1;
        return S_FALSE;
    }
    STDMETHODIMP GetSelectedItem(int iStart, int* piItem) noexcept override {
        if (piItem == nullptr) {
            return E_POINTER;
        }
        if (iStart <= 0) {
            *piItem = 0;
            return S_OK;
        }
        *piItem = -1;
        return S_FALSE;
    }
    STDMETHODIMP GetSelection(BOOL, IShellItemArray** ppsia) noexcept override {
        if (ppsia != nullptr) *ppsia = nullptr;
        return E_NOTIMPL;
    }
    STDMETHODIMP GetSelectionState(PCUITEMID_CHILD, DWORD* pdwFlags) noexcept override {
        if (pdwFlags != nullptr) *pdwFlags = 0;
        return S_OK;
    }
    STDMETHODIMP InvokeVerbOnSelection(LPCSTR) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetViewModeAndIconSize(FOLDERVIEWMODE, int) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetViewModeAndIconSize(FOLDERVIEWMODE* puViewMode, int* piImageSize) noexcept override {
        if (puViewMode != nullptr) *puViewMode = FVM_DETAILS;
        if (piImageSize != nullptr) *piImageSize = 16;
        return S_OK;
    }
    STDMETHODIMP SetGroupSubsetCount(UINT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetGroupSubsetCount(UINT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetRedraw(BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP IsMoveInSameFolder() noexcept override { return S_FALSE; }
    STDMETHODIMP DoRename() noexcept override { return E_NOTIMPL; }

private:
    volatile ULONG ref_count_ = 1;
    PIDLIST_ABSOLUTE folder_pidl_ = nullptr;
    PROPERTYKEY sort_key_ = kPkeyItemNameDisplay;
    int sort_dir_ = SORT_ASCENDING;
};

class ShellExecuteFolderSite final : public IServiceProvider {
public:
    explicit ShellExecuteFolderSite(ShellFolderViewNeighboringStub* view) noexcept : view_(view) {
        if (view_ != nullptr) {
            view_->AddRef();
        }
    }

    ~ShellExecuteFolderSite() noexcept {
        if (view_ != nullptr) {
            view_->Release();
            view_ = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IServiceProvider) {
            *ppv = static_cast<IServiceProvider*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG next = ::InterlockedDecrement(&ref_count_);
        if (next == 0) {
            delete this;
        }
        return next;
    }

    STDMETHODIMP QueryService(REFGUID guidService, REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        *ppv = nullptr;
        if (view_ != nullptr &&
            (guidService == IID_IFolderView || guidService == IID_IFolderView2)) {
            return view_->QueryInterface(riid, ppv);
        }
        return E_NOINTERFACE;
    }

private:
    volatile ULONG ref_count_ = 1;
    ShellFolderViewNeighboringStub* view_ = nullptr;
};

[[nodiscard]] bool IsMediaNeighboringExtension(std::wstring_view ext) noexcept {
    if (ext.size() < 2 || ext.size() > 64 || ext.front() != L'.') {
        return false;
    }
    static constexpr std::wstring_view kKnownMediaExts[] = {
        L".jpg",  L".jpeg", L".png",  L".bmp",  L".gif",  L".webp", L".tif",  L".tiff",
        L".ico",  L".heic", L".heif", L".avif", L".jxl",  L".jxr",  L".wdp",  L".hdp",
        L".raw",  L".cr2",  L".cr3",  L".nef",  L".arw",  L".dng",  L".orf",  L".rw2",
        L".raf",  L".pef",  L".srw",
        L".mp4",  L".m4v",  L".mkv",  L".avi",  L".mov",  L".wmv",  L".webm", L".flv",
        L".mpg",  L".mpeg", L".3gp",  L".3g2",  L".m2ts", L".mts",  L".asf",
        L".mp3",  L".wav",  L".flac", L".aac",  L".ogg",  L".opus", L".m4a",  L".wma",
        L".alac", L".aiff", L".aif",
    };
    for (const std::wstring_view known : kKnownMediaExts) {
        if (ext == known) {
            return true;
        }
    }
    wchar_t ext_key[65]{};
    std::memcpy(ext_key, ext.data(), ext.size() * sizeof(wchar_t));
    ext_key[ext.size()] = L'\0';
    wchar_t val[128]{};
    DWORD cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CLASSES_ROOT, ext_key, L"PerceivedType",
            RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, val, &cb) == ERROR_SUCCESS &&
        cb >= sizeof(wchar_t)) {
        if (::_wcsicmp(val, L"image") == 0 ||
            ::_wcsicmp(val, L"video") == 0 ||
            ::_wcsicmp(val, L"audio") == 0) {
            return true;
        }
    }
    cb = sizeof(val);
    if (::RegGetValueW(
            HKEY_CLASSES_ROOT, ext_key, L"Content Type",
            RRF_RT_REG_SZ | RRF_NOEXPAND, nullptr, val, &cb) == ERROR_SUCCESS &&
        cb >= sizeof(wchar_t)) {
        if (::_wcsnicmp(val, L"image/", 6) == 0 ||
            ::_wcsnicmp(val, L"video/", 6) == 0 ||
            ::_wcsnicmp(val, L"audio/", 6) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] Microsoft::WRL::ComPtr<IUnknown> TryCreateFolderViewSiteForFile(
    std::wstring_view file_path,
    FolderViewSortField sort_field,
    bool sort_ascending) noexcept {
    Microsoft::WRL::ComPtr<IUnknown> result;
    try {
        const std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(file_path);
        const std::filesystem::path parent = std::filesystem::path(clean).parent_path();
        if (parent.empty()) {
            return result;
        }
        const std::wstring parent_str = parent.wstring();
        const DWORD attrs = ::GetFileAttributesW(
            FileSystemUtils::ToExtendedLengthPath(parent_str).c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return result;
        }
        PIDLIST_ABSOLUTE folder_pidl = nullptr;
        if (FAILED(::SHParseDisplayName(parent_str.c_str(), nullptr, &folder_pidl, 0, nullptr)) ||
            folder_pidl == nullptr) {
            return result;
        }
        auto* view = new (std::nothrow) ShellFolderViewNeighboringStub(
            folder_pidl, MapFolderViewSortKey(sort_field), sort_ascending);
        if (view == nullptr) {
            ::CoTaskMemFree(folder_pidl);
            return result;
        }
        auto* site = new (std::nothrow) ShellExecuteFolderSite(view);
        view->Release();
        if (site == nullptr) {
            return result;
        }
        result.Attach(static_cast<IUnknown*>(site));
    } catch (...) {
        result.Reset();
    }
    return result;
}

[[nodiscard]] bool DoesAssocKeyUseDelegateExecute(const std::wstring& assoc_key) noexcept {
    if (assoc_key.empty()) {
        return false;
    }
    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        wchar_t del_buf[256]{};
        DWORD del_cch = static_cast<DWORD>(std::size(del_buf));
        if (SUCCEEDED(::AssocQueryStringW(
                ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
                ASSOCSTR_DELEGATEEXECUTE,
                assoc_key.c_str(),
                verb,
                del_buf,
                &del_cch)) &&
            del_buf[0] != L'\0') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring GetSiblingWatchdogExePath() noexcept {
    static std::mutex s_path_mutex;
    static std::wstring s_cached_path;
    {
        std::lock_guard<std::mutex> lock(s_path_mutex);
        if (!s_cached_path.empty()) {
            return s_cached_path;
        }
    }
    try {
        std::wstring module_path(MAX_PATH, L'\0');
        for (;;) {
            const DWORD len = ::GetModuleFileNameW(
                nullptr, module_path.data(), static_cast<DWORD>(module_path.size()));
            if (len == 0) {
                return {};
            }
            if (len < module_path.size()) {
                module_path.resize(len);
                break;
            }
            if (module_path.size() >= 32768u) {
                return {};
            }
            module_path.resize(module_path.size() * 2u);
        }
        const size_t slash = module_path.find_last_of(L"\\/");
        if (slash == std::wstring::npos) {
            return {};
        }
        std::wstring candidate = module_path.substr(0, slash + 1) + L"LiteShell.Watchdog.exe";
        const DWORD attrs = ::GetFileAttributesW(candidate.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return {};
        }
        std::lock_guard<std::mutex> lock(s_path_mutex);
        s_cached_path = candidate;
        return candidate;
    } catch (...) {
        return {};
    }
}

struct ScopedPipeHandle {
    HANDLE handle = nullptr;
    ~ScopedPipeHandle() noexcept { Reset(); }
    void Reset() noexcept {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle);
        }
        handle = nullptr;
    }
};

struct ScopedProcThreadAttrList {
    LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;
    ~ScopedProcThreadAttrList() noexcept { Reset(); }
    void Reset() noexcept {
        if (list != nullptr) {
            ::DeleteProcThreadAttributeList(list);
            list = nullptr;
        }
    }
};

[[nodiscard]] bool ShowCmdAllowsForeground(int show_cmd) noexcept {
    return show_cmd != SW_HIDE &&
           show_cmd != SW_SHOWNOACTIVATE &&
           show_cmd != SW_SHOWMINNOACTIVE;
}

[[nodiscard]] bool WriteAllPipeBytes(HANDLE h, const void* data, DWORD bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(data);
    DWORD done = 0;
    while (done < bytes) {
        DWORD chunk = 0;
        if (::WriteFile(h, ptr + done, bytes - done, &chunk, nullptr) == FALSE || chunk == 0) {
            return false;
        }
        done += chunk;
    }
    return true;
}

[[nodiscard]] bool ReadAllPipeBytes(HANDLE h, void* data, DWORD bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(data);
    DWORD done = 0;
    while (done < bytes) {
        DWORD chunk = 0;
        if (::ReadFile(h, ptr + done, bytes - done, &chunk, nullptr) == FALSE || chunk == 0) {
            return false;
        }
        done += chunk;
    }
    return true;
}

[[nodiscard]] DetachedLaunchStatus InvokeDetachedTrampoline(
    const liteshell::detached_launch::RequestHeader& header,
    std::wstring_view verb,
    std::wstring_view file,
    std::wstring_view params,
    std::wstring_view dir,
    std::wstring_view cls,
    uint32_t& out_pid,
    DWORD& out_err) noexcept {
    namespace dl = liteshell::detached_launch;
    out_pid = 0;
    out_err = ERROR_SUCCESS;

    const std::wstring watchdog_exe = GetSiblingWatchdogExePath();
    if (watchdog_exe.empty()) {
        return DetachedLaunchStatus::TrampolineUnavailable;
    }

    const uint64_t total_chars =
        static_cast<uint64_t>(verb.size()) +
        static_cast<uint64_t>(file.size()) +
        static_cast<uint64_t>(params.size()) +
        static_cast<uint64_t>(dir.size()) +
        static_cast<uint64_t>(cls.size());
    const uint64_t payload_bytes = total_chars * sizeof(wchar_t);
    if (payload_bytes > dl::kMaxPayloadBytes) {
        return DetachedLaunchStatus::TrampolineUnavailable;
    }

    try {
        std::vector<uint8_t> wire_buf;
        wire_buf.reserve(sizeof(dl::RequestHeader) + static_cast<size_t>(payload_bytes));
        const auto append_bytes = [&](const void* src, size_t n) {
            if (n == 0) {
                return;
            }
            const auto* p = static_cast<const uint8_t*>(src);
            wire_buf.insert(wire_buf.end(), p, p + n);
        };
        append_bytes(&header, sizeof(header));
        append_bytes(verb.data(), verb.size() * sizeof(wchar_t));
        append_bytes(file.data(), file.size() * sizeof(wchar_t));
        append_bytes(params.data(), params.size() * sizeof(wchar_t));
        append_bytes(dir.data(), dir.size() * sizeof(wchar_t));
        append_bytes(cls.data(), cls.size() * sizeof(wchar_t));

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = FALSE;

        const DWORD pipe_buf_size = static_cast<DWORD>(
            (wire_buf.size() + 1024u) > 4096u ? (wire_buf.size() + 1024u) : 4096u);
        ScopedPipeHandle in_read;
        ScopedPipeHandle in_write;
        ScopedPipeHandle out_read;
        ScopedPipeHandle out_write;
        if (!::CreatePipe(&in_read.handle, &in_write.handle, &sa, pipe_buf_size)) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }
        if (!::CreatePipe(&out_read.handle, &out_write.handle, &sa, 4096u)) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }

        if (!::SetHandleInformation(in_read.handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
            !::SetHandleInformation(out_write.handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }

        SIZE_T attr_size = 0;
        (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<uint8_t> attr_storage(attr_size);
        auto* raw_attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
        if (attr_size == 0 ||
            !::InitializeProcThreadAttributeList(raw_attr_list, 1, 0, &attr_size)) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }
        ScopedProcThreadAttrList attr_guard{raw_attr_list};

        HANDLE inherit_handles[2] = {in_read.handle, out_write.handle};
        if (!::UpdateProcThreadAttribute(
                attr_guard.list,
                0,
                PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherit_handles,
                sizeof(inherit_handles),
                nullptr,
                nullptr)) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }

        STARTUPINFOEXW siex{};
        siex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        siex.StartupInfo.wShowWindow = SW_HIDE;
        siex.StartupInfo.hStdInput = in_read.handle;
        siex.StartupInfo.hStdOutput = out_write.handle;
        siex.StartupInfo.hStdError = nullptr;
        siex.lpAttributeList = attr_guard.list;

        std::wstring cmd_line;
        cmd_line.reserve(watchdog_exe.size() + 32u);
        cmd_line.push_back(L'"');
        cmd_line += watchdog_exe;
        cmd_line += L"\" ";
        cmd_line += dl::kExecDetachedArg;

        // Grant foreground handoff only for foreground user launches (never for
        // StartupPipeline / non-activating launches), and keep ASFW_ANY broad so
        // Watchdog + DelegateExecute / Store / single-instance apps all keep focus.
        if ((header.flags & dl::kFlagAllowForeground) != 0) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
        }

        PROCESS_INFORMATION pi{};
        const BOOL spawned = ::CreateProcessW(
            watchdog_exe.c_str(),
            cmd_line.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
            nullptr,
            nullptr,
            &siex.StartupInfo,
            &pi);

        attr_guard.Reset();
        in_read.Reset();
        out_write.Reset();

        if (!spawned) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }

        ScopedPipeHandle child_thread{pi.hThread};
        ScopedPipeHandle child_proc{pi.hProcess};
        child_thread.Reset();

        const bool wrote_ok = WriteAllPipeBytes(
            in_write.handle, wire_buf.data(), static_cast<DWORD>(wire_buf.size()));
        in_write.Reset();

        dl::Response resp{};
        const bool read_ok = wrote_ok && ReadAllPipeBytes(
            out_read.handle, &resp, static_cast<DWORD>(sizeof(resp)));
        out_read.Reset();
        child_proc.Reset();

        if (!read_ok || resp.magic != dl::kProtocolMagic) {
            return DetachedLaunchStatus::TrampolineUnavailable;
        }

        if (resp.succeeded != 0) {
            out_pid = resp.child_pid;
            out_err = ERROR_SUCCESS;
            return DetachedLaunchStatus::Succeeded;
        }

        out_err = resp.win32_error != 0 ? resp.win32_error : ERROR_GEN_FAILURE;
        return DetachedLaunchStatus::TargetFailed;
    } catch (...) {
        return DetachedLaunchStatus::TrampolineUnavailable;
    }
}

[[nodiscard]] bool ExecuteShellExHelper(
    const wchar_t* verb,
    const wchar_t* file,
    const wchar_t* params,
    const wchar_t* working_dir,
    int show_cmd,
    uint32_t& out_pid,
    DWORD& out_err,
    IUnknown* shell_site = nullptr,
    FolderViewSortField sort_field = FolderViewSortField::Name,
    bool sort_ascending = true,
    HMONITOR target_monitor = nullptr) noexcept {
    (void)sort_field;
    (void)sort_ascending;
    out_pid = 0;
    out_err = ERROR_SUCCESS;

    const bool is_runas = (verb != nullptr && EqualsCaseInsensitiveWide(verb, L"runas"));

    const auto invoke_once = [&](IUnknown* site_ptr) noexcept -> bool {
        // Pass SEE_MASK_FLAG_NO_UI for normal launches so shell32.dll never pops up delayed modal
        // error boxes (such as "文件系统错误 (-2147219195)") on background worker threads, while
        // omitting it on explicit "runas" elevation so SmartScreen / UAC policy prompts are never
        // silently suppressed. SEE_MASK_NOASYNC ensures DelegateExecute handlers complete before
        // the detached worker thread exits.
        ULONG base_mask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_DOENVSUBST | SEE_MASK_NOASYNC;
        if (!is_runas) {
            base_mask |= SEE_MASK_FLAG_NO_UI;
        }

        if (site_ptr == nullptr) {
            const DetachedLaunchStatus status = ProcessLauncher::ExecuteDetachedShellExecute(
                verb,
                file,
                params,
                working_dir,
                nullptr,
                base_mask,
                show_cmd,
                target_monitor,
                out_pid,
                out_err);
            if (status == DetachedLaunchStatus::Succeeded) {
                return true;
            }
            if (status == DetachedLaunchStatus::TargetFailed) {
                return false;
            }
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(SHELLEXECUTEINFOW);
        sei.fMask = base_mask;
        if (site_ptr != nullptr && !is_runas) {
            sei.fMask |= SEE_MASK_FLAG_HINST_IS_SITE;
            sei.hInstApp = reinterpret_cast<HINSTANCE>(site_ptr);
        }
        if (target_monitor != nullptr) {
            sei.fMask |= SEE_MASK_HMONITOR;
            sei.hMonitor = target_monitor;
        }
        sei.hwnd = nullptr;
        sei.lpVerb = verb;
        sei.lpFile = file;
        sei.lpParameters = params;
        sei.lpDirectory = working_dir;
        sei.nShow = show_cmd;

        if (!::ShellExecuteExW(&sei)) {
            out_err = ::GetLastError();
            return false;
        }

        if (sei.hProcess != nullptr) {
            out_pid = ::GetProcessId(sei.hProcess);
            ::CloseHandle(sei.hProcess);
        }
        return true;
    };

    if (shell_site != nullptr && !is_runas) {
        if (invoke_once(shell_site)) {
            return true;
        }
        if (out_err == ERROR_CANCELLED) {
            return false;
        }
        // Defensive fallback: retry without site if an exotic shell handler rejected the site.
        out_err = ERROR_SUCCESS;
    }
    return invoke_once(nullptr);
}

[[nodiscard]] bool IsImmersiveShellAvailable() noexcept {
    // CLSID_ImmersiveShell: {C2F03A33-21F5-47FA-B4BB-156362A2F239}
    static constexpr GUID kClsidImmersiveShell = {
        0xc2f03a33, 0x21f5, 0x47fa, {0xb4, 0xbb, 0x15, 0x63, 0x62, 0xa2, 0xf2, 0x39}};
    Microsoft::WRL::ComPtr<IUnknown> shell;
    const HRESULT hr = ::CoCreateInstance(
        kClsidImmersiveShell,
        nullptr,
        CLSCTX_LOCAL_SERVER | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
        IID_PPV_ARGS(&shell));
    return SUCCEEDED(hr);
}

[[nodiscard]] bool IsCurrentProcessElevated() noexcept {
    static const bool s_elevated = []() noexcept {
        HANDLE token = nullptr;
        if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
            return false;
        }
        TOKEN_ELEVATION elev{};
        DWORD ret_len = 0;
        const BOOL ok = ::GetTokenInformation(
            token, TokenElevation, &elev, sizeof(elev), &ret_len);
        ::CloseHandle(token);
        return ok != FALSE && elev.TokenIsElevated != 0;
    }();
    return s_elevated;
}

[[nodiscard]] bool EqualsIgnoreCaseAsciiSv(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

struct WindowsTerminalTargetInfo {
    bool matched = false;
    bool is_preview = false;
};

[[nodiscard]] WindowsTerminalTargetInfo DetectWindowsTerminalTarget(
    std::wstring_view expanded_target,
    LaunchTargetKind kind) noexcept {
    constexpr std::wstring_view kWtStableAumidPrefix =
        L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!";
    constexpr std::wstring_view kWtPreviewAumidPrefix =
        L"Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe!";

    if (kind == LaunchTargetKind::UwpApp) {
        if (StartsWithCaseInsensitive(expanded_target, kWtStableAumidPrefix)) {
            return {true, false};
        }
        if (StartsWithCaseInsensitive(expanded_target, kWtPreviewAumidPrefix)) {
            return {true, true};
        }
        return {};
    }

    if (kind == LaunchTargetKind::UriScheme) {
        if (StartsWithCaseInsensitive(expanded_target, L"shell:AppsFolder\\") ||
            StartsWithCaseInsensitive(expanded_target, L"shell:AppsFolder/")) {
            const std::wstring_view suffix = expanded_target.substr(17);
            if (StartsWithCaseInsensitive(suffix, kWtStableAumidPrefix)) {
                return {true, false};
            }
            if (StartsWithCaseInsensitive(suffix, kWtPreviewAumidPrefix)) {
                return {true, true};
            }
        }
        return {};
    }

    if (kind == LaunchTargetKind::Win32App) {
        if (EqualsCaseInsensitiveWide(expanded_target, L"wt") ||
            EqualsCaseInsensitiveWide(expanded_target, L"wt.exe") ||
            EndsWithCaseInsensitive(expanded_target, L"\\wt.exe") ||
            EndsWithCaseInsensitive(expanded_target, L"/wt.exe") ||
            EndsWithCaseInsensitive(expanded_target, L"\\WindowsTerminal.exe") ||
            EndsWithCaseInsensitive(expanded_target, L"/WindowsTerminal.exe")) {
            return {true, ContainsCaseInsensitive(expanded_target, L"WindowsTerminalPreview")};
        }
    }
    return {};
}

class WtJsoncCursor {
public:
    explicit WtJsoncCursor(std::string_view text) noexcept : src_(text) {
        if (src_.size() >= 3 &&
            static_cast<unsigned char>(src_[0]) == 0xEFu &&
            static_cast<unsigned char>(src_[1]) == 0xBBu &&
            static_cast<unsigned char>(src_[2]) == 0xBFu) {
            pos_ = 3;
        }
    }

    void SkipWsAndComments() noexcept {
        while (pos_ < src_.size()) {
            const char ch = src_[pos_];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                ++pos_;
                continue;
            }
            if (ch == '/' && pos_ + 1 < src_.size()) {
                if (src_[pos_ + 1] == '/') {
                    pos_ += 2;
                    while (pos_ < src_.size() && src_[pos_] != '\n') {
                        ++pos_;
                    }
                    continue;
                }
                if (src_[pos_ + 1] == '*') {
                    pos_ += 2;
                    while (pos_ + 1 < src_.size() &&
                           !(src_[pos_] == '*' && src_[pos_ + 1] == '/')) {
                        ++pos_;
                    }
                    pos_ = (pos_ + 1 < src_.size()) ? (pos_ + 2) : src_.size();
                    continue;
                }
            }
            break;
        }
    }

    [[nodiscard]] char Peek() noexcept {
        SkipWsAndComments();
        return (pos_ < src_.size()) ? src_[pos_] : '\0';
    }

    bool Consume(char expected) noexcept {
        if (Peek() == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool ParseString(std::string& out) {
        out.clear();
        if (Peek() != '"') {
            return false;
        }
        ++pos_;
        while (pos_ < src_.size()) {
            const char ch = src_[pos_++];
            if (ch == '"') {
                return true;
            }
            if (ch == '\\') {
                if (pos_ >= src_.size()) {
                    return false;
                }
                const char esc = src_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > src_.size()) {
                            return false;
                        }
                        uint32_t cp = 0;
                        bool hex_ok = true;
                        for (size_t i = 0; i < 4; ++i) {
                            const char hc = src_[pos_ + i];
                            cp <<= 4;
                            if (hc >= '0' && hc <= '9') cp |= static_cast<uint32_t>(hc - '0');
                            else if (hc >= 'a' && hc <= 'f') cp |= static_cast<uint32_t>(hc - 'a' + 10);
                            else if (hc >= 'A' && hc <= 'F') cp |= static_cast<uint32_t>(hc - 'A' + 10);
                            else { hex_ok = false; break; }
                        }
                        if (hex_ok) {
                            pos_ += 4;
                            if (cp <= 0x7Fu) {
                                out.push_back(static_cast<char>(cp));
                            } else if (cp <= 0x7FFu) {
                                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            } else {
                                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
                            }
                        }
                        break;
                    }
                    default:
                        out.push_back(esc);
                        break;
                }
            } else {
                out.push_back(ch);
            }
        }
        return false;
    }

    [[nodiscard]] std::optional<bool> ParseBool() noexcept {
        SkipWsAndComments();
        auto is_delim = [&](size_t idx) noexcept {
            if (idx >= src_.size()) return true;
            const char c = src_[idx];
            return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                   c == ',' || c == '}' || c == ']' || c == '/';
        };
        if (pos_ + 4 <= src_.size() && src_.substr(pos_, 4) == "true" && is_delim(pos_ + 4)) {
            pos_ += 4;
            return true;
        }
        if (pos_ + 5 <= src_.size() && src_.substr(pos_, 5) == "false" && is_delim(pos_ + 5)) {
            pos_ += 5;
            return false;
        }
        return std::nullopt;
    }

    bool SkipValue(int depth = 0) noexcept {
        if (depth > 64) {
            return false;
        }
        const char ch = Peek();
        if (ch == '\0') {
            return false;
        }
        if (ch == '"') {
            ++pos_;
            while (pos_ < src_.size()) {
                const char sc = src_[pos_++];
                if (sc == '"') return true;
                if (sc == '\\') {
                    if (pos_ >= src_.size()) return false;
                    ++pos_;
                }
            }
            return false;
        }
        if (ch == '{') {
            ++pos_;
            while (true) {
                const char next = Peek();
                if (next == '\0') return false;
                if (next == '}') { ++pos_; return true; }
                if (next == ',') { ++pos_; continue; }
                if (!SkipValue(depth + 1)) return false;
                if (!Consume(':')) return false;
                if (!SkipValue(depth + 1)) return false;
            }
        }
        if (ch == '[') {
            ++pos_;
            while (true) {
                const char next = Peek();
                if (next == '\0') return false;
                if (next == ']') { ++pos_; return true; }
                if (next == ',') { ++pos_; continue; }
                if (!SkipValue(depth + 1)) return false;
            }
        }
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
                c == ',' || c == '}' || c == ']' || c == '/') {
                break;
            }
            ++pos_;
        }
        return true;
    }

private:
    std::string_view src_;
    size_t pos_ = 0;
};

[[nodiscard]] bool ParseWtSettingsRequiresElevation(std::string_view json_text) {
    struct WtProfileMeta {
        std::string guid;
        std::string name;
        bool hidden = false;
        std::optional<bool> elevate;
    };

    WtJsoncCursor cur(json_text);
    if (!cur.Consume('{')) {
        return false;
    }

    std::string default_profile;
    bool defaults_elevate = false;
    std::vector<WtProfileMeta> profiles;

    auto parse_profile_list = [&](WtJsoncCursor& c) -> bool {
        if (!c.Consume('[')) {
            return c.SkipValue();
        }
        while (true) {
            const char next = c.Peek();
            if (next == '\0') return false;
            if (next == ']') { (void)c.Consume(']'); return true; }
            if (next == ',') { (void)c.Consume(','); continue; }
            if (!c.Consume('{')) {
                if (!c.SkipValue()) return false;
                continue;
            }
            WtProfileMeta entry{};
            std::string pkey;
            while (true) {
                const char pn = c.Peek();
                if (pn == '\0') return false;
                if (pn == '}') { (void)c.Consume('}'); break; }
                if (pn == ',') { (void)c.Consume(','); continue; }
                if (!c.ParseString(pkey) || !c.Consume(':')) return false;
                if (pkey == "guid") {
                    if (!c.ParseString(entry.guid) && !c.SkipValue()) return false;
                } else if (pkey == "name") {
                    if (!c.ParseString(entry.name) && !c.SkipValue()) return false;
                } else if (pkey == "hidden") {
                    if (auto b = c.ParseBool()) entry.hidden = *b;
                    else if (!c.SkipValue()) return false;
                } else if (pkey == "elevate") {
                    if (auto b = c.ParseBool()) entry.elevate = *b;
                    else if (!c.SkipValue()) return false;
                } else {
                    if (!c.SkipValue()) return false;
                }
            }
            profiles.push_back(std::move(entry));
        }
    };

    std::string key;
    while (true) {
        const char next = cur.Peek();
        if (next == '\0' || next == '}') {
            break;
        }
        if (next == ',') {
            (void)cur.Consume(',');
            continue;
        }
        if (!cur.ParseString(key) || !cur.Consume(':')) {
            break;
        }
        if (key == "defaultProfile") {
            if (!cur.ParseString(default_profile) && !cur.SkipValue()) {
                break;
            }
        } else if (key == "profiles") {
            const char pstart = cur.Peek();
            if (pstart == '{') {
                (void)cur.Consume('{');
                std::string sub_key;
                while (true) {
                    const char sn = cur.Peek();
                    if (sn == '\0') break;
                    if (sn == '}') { (void)cur.Consume('}'); break; }
                    if (sn == ',') { (void)cur.Consume(','); continue; }
                    if (!cur.ParseString(sub_key) || !cur.Consume(':')) break;
                    if (sub_key == "defaults" && cur.Peek() == '{') {
                        (void)cur.Consume('{');
                        std::string dkey;
                        while (true) {
                            const char dn = cur.Peek();
                            if (dn == '\0') break;
                            if (dn == '}') { (void)cur.Consume('}'); break; }
                            if (dn == ',') { (void)cur.Consume(','); continue; }
                            if (!cur.ParseString(dkey) || !cur.Consume(':')) break;
                            if (dkey == "elevate") {
                                if (auto b = cur.ParseBool()) defaults_elevate = *b;
                                else if (!cur.SkipValue()) break;
                            } else {
                                if (!cur.SkipValue()) break;
                            }
                        }
                    } else if (sub_key == "list") {
                        if (!parse_profile_list(cur)) break;
                    } else {
                        if (!cur.SkipValue()) break;
                    }
                }
            } else if (pstart == '[') {
                if (!parse_profile_list(cur)) break;
            } else {
                if (!cur.SkipValue()) break;
            }
        } else {
            if (!cur.SkipValue()) {
                break;
            }
        }
    }

    const WtProfileMeta* active = nullptr;
    if (!default_profile.empty()) {
        for (const auto& p : profiles) {
            if ((!p.guid.empty() && EqualsIgnoreCaseAsciiSv(p.guid, default_profile)) ||
                (!p.name.empty() && p.name == default_profile)) {
                active = &p;
                break;
            }
        }
    }
    if (active == nullptr) {
        for (const auto& p : profiles) {
            if (!p.hidden) {
                active = &p;
                break;
            }
        }
    }

    if (active != nullptr && active->elevate.has_value()) {
        return *active->elevate;
    }
    return defaults_elevate;
}

[[nodiscard]] bool DoesWindowsTerminalConfigRequireElevation(bool prefer_preview) noexcept {
    try {
        static constexpr const wchar_t* kStableSettings =
            L"%LOCALAPPDATA%\\Packages\\Microsoft.WindowsTerminal_8wekyb3d8bbwe\\LocalState\\settings.json";
        static constexpr const wchar_t* kPreviewSettings =
            L"%LOCALAPPDATA%\\Packages\\Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe\\LocalState\\settings.json";
        static constexpr const wchar_t* kUnpackagedSettings =
            L"%LOCALAPPDATA%\\Microsoft\\Windows Terminal\\settings.json";

        const wchar_t* candidates[3] = {
            prefer_preview ? kPreviewSettings : kStableSettings,
            prefer_preview ? kStableSettings : kPreviewSettings,
            kUnpackagedSettings,
        };

        for (const wchar_t* raw_path : candidates) {
            const std::wstring path = ProcessLauncher::ExpandEnvStrings(raw_path);
            if (path.empty()) {
                continue;
            }
            HANDLE h_file = ::CreateFileW(
                path.c_str(),
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                nullptr);
            if (h_file == INVALID_HANDLE_VALUE) {
                continue;
            }
            LARGE_INTEGER sz{};
            if (!::GetFileSizeEx(h_file, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (512LL * 1024)) {
                ::CloseHandle(h_file);
                continue;
            }
            std::string content(static_cast<size_t>(sz.QuadPart), '\0');
            DWORD bytes_read = 0;
            const BOOL ok = ::ReadFile(
                h_file, content.data(), static_cast<DWORD>(content.size()), &bytes_read, nullptr);
            ::CloseHandle(h_file);
            if (!ok || bytes_read == 0) {
                continue;
            }
            content.resize(bytes_read);
            return ParseWtSettingsRequiresElevation(content);
        }
    } catch (...) {
    }
    return false;
}

[[nodiscard]] std::wstring ResolveWindowsTerminalAliasExe(
    std::wstring_view expanded_target,
    LaunchTargetKind kind,
    bool is_preview) {
    auto alias_exists = [](const std::wstring& path) noexcept -> bool {
        if (path.empty()) {
            return false;
        }
        const DWORD attrs = ::GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };

    if (kind == LaunchTargetKind::Win32App &&
        (EndsWithCaseInsensitive(expanded_target, L"\\wt.exe") ||
         EndsWithCaseInsensitive(expanded_target, L"/wt.exe")) &&
        !ContainsCaseInsensitive(expanded_target, L"\\Program Files\\WindowsApps\\") &&
        !ContainsCaseInsensitive(expanded_target, L"/Program Files/WindowsApps/")) {
        std::wstring direct(expanded_target);
        if (alias_exists(direct)) {
            return direct;
        }
    }

    const wchar_t* pkg_alias = is_preview
        ? L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\Microsoft.WindowsTerminalPreview_8wekyb3d8bbwe\\wt.exe"
        : L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\Microsoft.WindowsTerminal_8wekyb3d8bbwe\\wt.exe";
    if (std::wstring pkg_wt = ProcessLauncher::ExpandEnvStrings(pkg_alias); alias_exists(pkg_wt)) {
        return pkg_wt;
    }

    if (std::wstring global_wt =
            ProcessLauncher::ExpandEnvStrings(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\wt.exe");
        alias_exists(global_wt)) {
        return global_wt;
    }

    wchar_t found_buf[MAX_PATH]{};
    const DWORD found_len =
        ::SearchPathW(nullptr, L"wt.exe", nullptr, MAX_PATH, found_buf, nullptr);
    if (found_len > 0 && found_len < MAX_PATH) {
        std::wstring searched(found_buf, found_len);
        if (alias_exists(searched)) {
            return searched;
        }
    }
    return {};
}

[[nodiscard]] const wchar_t* MapMsSettingsUriToControlPanelParams(
    std::wstring_view uri_str) noexcept {
    std::wstring_view page = TrimWideWhitespace(uri_str);
    if (StartsWithCaseInsensitive(page, L"ms-settings:")) {
        page.remove_prefix(12);
    }
    while (!page.empty() && page.front() == L'/') {
        page.remove_prefix(1);
    }
    if (const size_t q = page.find(L'?'); q != std::wstring_view::npos) {
        page = page.substr(0, q);
    }
    while (!page.empty() && page.back() == L'/') {
        page.remove_suffix(1);
    }
    page = TrimWideWhitespace(page);
    if (page.empty()) {
        return nullptr;
    }

    auto matches = [&](std::wstring_view token) noexcept {
        return EqualsCaseInsensitiveWide(page, token) ||
               StartsWithCaseInsensitive(page, token) ||
               ContainsCaseInsensitive(page, token);
    };

    if (matches(L"display") || matches(L"screenrotation")) {
        return L"desk.cpl";
    }
    if (matches(L"personalization") || matches(L"colors") || matches(L"themes") ||
        matches(L"lockscreen") || matches(L"background")) {
        return L"/name Microsoft.Personalization";
    }
    if (matches(L"sound") || matches(L"apps-volume")) {
        return L"mmsys.cpl";
    }
    if (matches(L"network") || matches(L"wifi") || matches(L"ethernet")) {
        return L"ncpa.cpl";
    }
    if (matches(L"bluetooth") || matches(L"connecteddevices") || matches(L"printers")) {
        return L"/name Microsoft.DeviceManager";
    }
    if (matches(L"devices-touchpad") || matches(L"mousetouchpad") || matches(L"touchpad")) {
        return L"main.cpl";
    }
    if (matches(L"appsfeatures") || matches(L"optionalfeatures")) {
        return L"appwiz.cpl";
    }
    if (matches(L"powersleep") || matches(L"batterysaver")) {
        return L"powercfg.cpl";
    }
    if (matches(L"dateandtime")) {
        return L"timedate.cpl";
    }
    if (matches(L"regionformatting") || matches(L"regionlanguage")) {
        return L"intl.cpl";
    }
    if (matches(L"about") || matches(L"developers")) {
        return L"sysdm.cpl";
    }
    if (matches(L"windowsdefender")) {
        return L"firewall.cpl";
    }
    if (matches(L"yourinfo") || matches(L"otherusers") || matches(L"accounts")) {
        return L"/name Microsoft.UserAccounts";
    }
    return nullptr;
}

[[nodiscard]] Result<LaunchOutcome> LaunchMsSettingsUri(
    std::wstring_view raw_uri,
    [[maybe_unused]] bool caller_is_mta,
    HMONITOR target_monitor = nullptr) {
    const std::wstring_view trimmed = TrimWideWhitespace(raw_uri);
    const std::wstring uri_str(trimmed.empty() ? L"ms-settings:" : trimmed);

    const bool is_bare_home =
        EqualsCaseInsensitiveWide(uri_str, L"ms-settings:") ||
        EqualsCaseInsensitiveWide(uri_str, L"ms-settings:/") ||
        EqualsCaseInsensitiveWide(uri_str, L"ms-settings://") ||
        EqualsCaseInsensitiveWide(uri_str, L"ms-settings:///");

    if (IsImmersiveShellAvailable()) {
        uint32_t shellex_pid = 0;
        DWORD shellex_err = ERROR_SUCCESS;
        if (ExecuteShellExHelper(
                L"open",
                uri_str.c_str(),
                nullptr,
                nullptr,
                SW_SHOWNORMAL,
                shellex_pid,
                shellex_err,
                nullptr,
                FolderViewSortField::Name,
                true,
                target_monitor)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{shellex_pid, false});
        }
        if (auto aam = CreateActivationManager()) {
            if (is_bare_home) {
                DWORD pid = 0;
                const HRESULT hr = aam->ActivateApplication(
                    kWindowsSettingsAumid,
                    L"",
                    AO_NONE,
                    &pid);
                if (SUCCEEDED(hr)) {
                    return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false});
                }
            }
        }
    }

    // Immediate (<50ms) Control Panel fallback when ImmersiveShell is absent or activation fails.
    // Never invoke ShellExecuteExW(L"ms-settings:...") or explorer.exe ms-settings:... which hang 45s.
    const wchar_t* ctrl_params = MapMsSettingsUriToControlPanelParams(uri_str);
    const std::wstring& sys_dir = GetCachedSystem32Dir();

    std::wstring control_exe = TryResolveTrustedSystemBinary(L"control.exe");
    if (control_exe.empty()) {
        control_exe = L"control.exe";
    }

    uint32_t ctrl_pid = 0;
    DWORD ctrl_err = ERROR_SUCCESS;
    if (ExecuteShellExHelper(
            nullptr,
            control_exe.c_str(),
            ctrl_params,
            sys_dir.empty() ? nullptr : sys_dir.c_str(),
            SW_SHOWNORMAL,
            ctrl_pid,
            ctrl_err,
            nullptr,
            FolderViewSortField::Name,
            true,
            target_monitor)) {
        return Result<LaunchOutcome>::Ok(LaunchOutcome{ctrl_pid, false});
    }

    return Result<LaunchOutcome>::Err(
        ErrorCode::Win32Error,
        L"Failed to launch Windows Settings or Control Panel fallback",
        static_cast<int32_t>(ctrl_err));
}

[[nodiscard]] Result<LaunchOutcome> LaunchMsScreenClipUri(
    std::wstring_view raw_uri, [[maybe_unused]] bool caller_is_mta) {
    const std::wstring_view trimmed = TrimWideWhitespace(raw_uri);
    std::wstring uri_str(trimmed.empty() ? L"ms-screenclip:" : trimmed);
    if (!ContainsCaseInsensitive(uri_str, L"source=")) {
        uri_str = L"ms-screenclip://?source=HotKey";
    }

    // 1. Primary path: activate Microsoft.ScreenSketch!App with L"new-snip" via
    // IApplicationActivationManager::ActivateApplication.
    // SnippingTool.exe is a Windows.FullTrustApplication Desktop Bridge app (so ActivateForProtocol
    // fails with 0x80270254), and its AppActivationArgs parser recognizes L"new-snip" to directly
    // enter SnipOverlay mode (kind = 2, delaySeconds = 0) on both cold start and warm instances
    // without requiring explorer.exe's ImmersiveShell or ScreenClippingHost.exe.
    if (auto aam = CreateActivationManager()) {
        DWORD pid = 0;
        const HRESULT hr = aam->ActivateApplication(
            kScreenSketchAumid,
            L"new-snip",
            AO_NONE,
            &pid);
        if (SUCCEEDED(hr)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false});
        }
    }

    // 2. Secondary fallback: launch the SnippingTool.exe AppExecutionAlias with L"new-snip".
    // Note: AppExecutionAlias wraps command-line arguments into ILaunchActivatedEventArgs (Kind=0),
    // where SnippingTool.exe strictly matches L"new-snip" (passing "ms-screenclip:..." sets mode=0
    // and leaves a windowless background process).
    const std::wstring snipping_alias =
        ProcessLauncher::ExpandEnvStrings(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\SnippingTool.exe");
    if (!snipping_alias.empty() && ::GetFileAttributesW(snipping_alias.c_str()) != INVALID_FILE_ATTRIBUTES) {
        uint32_t pid = 0;
        DWORD err = ERROR_SUCCESS;
        if (ExecuteShellExHelper(
                nullptr,
                snipping_alias.c_str(),
                L"new-snip",
                nullptr,
                SW_SHOWNORMAL,
                pid,
                err)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false});
        }
    }

    // 3. Tertiary fallback: if ImmersiveShell is running, delegate the ms-screenclip: URI verb.
    if (IsImmersiveShellAvailable()) {
        uint32_t shellex_pid = 0;
        DWORD shellex_err = ERROR_SUCCESS;
        if (ExecuteShellExHelper(
                L"open",
                uri_str.c_str(),
                nullptr,
                nullptr,
                SW_SHOWNORMAL,
                shellex_pid,
                shellex_err)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{shellex_pid, false});
        }
    }

    // 4. Final fallback: classic System32 SnippingTool.exe /clip (never launch ScreenClippingHost.exe
    // directly as a raw Win32 process, as it is a UWP CoreApplication that triggers __fastfail(7)).
    const std::wstring classic_snip = TryResolveTrustedSystemBinary(L"snippingtool.exe");
    if (!classic_snip.empty()) {
        const std::wstring& sys_dir = GetCachedSystem32Dir();
        uint32_t pid = 0;
        DWORD err = ERROR_SUCCESS;
        if (ExecuteShellExHelper(
                nullptr,
                classic_snip.c_str(),
                L"/clip",
                sys_dir.empty() ? nullptr : sys_dir.c_str(),
                SW_SHOWNORMAL,
                pid,
                err)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false});
        }
    }

    return Result<LaunchOutcome>::Err(
        ErrorCode::NotFound,
        L"Failed to activate Screen Snipping",
        ERROR_FILE_NOT_FOUND);
}

[[nodiscard]] std::wstring ExtractLowercaseFileExtension(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    const size_t sep = path.find_last_of(L"\\/:");
    const std::wstring_view filename =
        (sep == std::wstring_view::npos) ? path : path.substr(sep + 1);
    const size_t dot = filename.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= filename.size()) {
        return {};
    }
    std::wstring ext(filename.substr(dot));
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 128) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    return ext;
}

[[nodiscard]] bool IsSelfExecutingOrSystemExtension(std::wstring_view lower_ext) noexcept {
    return lower_ext == L".exe" || lower_ext == L".com" || lower_ext == L".bat" ||
           lower_ext == L".cmd" || lower_ext == L".msi" || lower_ext == L".msc" ||
           lower_ext == L".cpl" || lower_ext == L".scr" || lower_ext == L".pif" ||
           lower_ext == L".lnk" || lower_ext == L".url";
}

[[nodiscard]] bool IsSafeRegistryExtensionKey(std::wstring_view lower_ext) noexcept {
    if (lower_ext.size() < 2 || lower_ext.size() > 64 || lower_ext.front() != L'.') {
        return false;
    }
    for (size_t i = 1; i < lower_ext.size(); ++i) {
        const wchar_t ch = lower_ext[i];
        if (ch < 0x20 || ch == L'\\' || ch == L'/' || ch == L':') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ReadHkcuRegSzValue(HKEY hkey, const wchar_t* value_name) {
    if (hkey == nullptr) {
        return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) ||
        cb == 0 || cb > 16384) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t) + 1, L'\0');
    if (::RegQueryValueExW(
            hkey,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(buf.data()),
            &cb) != ERROR_SUCCESS) {
        return {};
    }
    const size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) {
        buf.resize(nul);
    }
    if (type == REG_EXPAND_SZ) {
        return ProcessLauncher::ExpandEnvStrings(buf);
    }
    return buf;
}

std::mutex& GetUnassociatedFileCallbackMutex() {
    static std::mutex s_mutex;
    return s_mutex;
}

ProcessLauncher::UnassociatedFileCallback& GetUnassociatedFileCallbackSlot() {
    static ProcessLauncher::UnassociatedFileCallback s_callback;
    return s_callback;
}

[[nodiscard]] ProcessLauncher::UnassociatedFileCallback CopyUnassociatedFileCallback() {
    std::lock_guard<std::mutex> lock(GetUnassociatedFileCallbackMutex());
    return GetUnassociatedFileCallbackSlot();
}

std::mutex& GetWindowsDefenderUiCallbackMutex() {
    static std::mutex s_mutex;
    return s_mutex;
}

ProcessLauncher::WindowsDefenderUiCallback& GetWindowsDefenderUiCallbackSlot() {
    static ProcessLauncher::WindowsDefenderUiCallback s_callback;
    return s_callback;
}

[[nodiscard]] ProcessLauncher::WindowsDefenderUiCallback CopyWindowsDefenderUiCallback() {
    std::lock_guard<std::mutex> lock(GetWindowsDefenderUiCallbackMutex());
    return GetWindowsDefenderUiCallbackSlot();
}

std::mutex& GetDiskImageMountResultCallbackMutex() {
    static std::mutex s_mutex;
    return s_mutex;
}

ProcessLauncher::DiskImageMountResultCallback& GetDiskImageMountResultCallbackSlot() {
    static ProcessLauncher::DiskImageMountResultCallback s_callback;
    return s_callback;
}

[[nodiscard]] ProcessLauncher::DiskImageMountResultCallback CopyDiskImageMountResultCallback() {
    std::lock_guard<std::mutex> lock(GetDiskImageMountResultCallbackMutex());
    return GetDiskImageMountResultCallbackSlot();
}

[[nodiscard]] bool TryInvokeWindowsDefenderFallbackUi() {
    if (!IsDefenderAvailable()) {
        return false;
    }
    if (auto cb = CopyWindowsDefenderUiCallback(); cb) {
        cb();
        return true;
    }
    return false;
}

[[nodiscard]] bool TryLaunchWithProgIdClass(
    const std::wstring& clean_doc,
    const std::wstring& prog_id,
    const std::wstring& working_dir,
    int show_cmd,
    uint32_t& out_pid,
    IUnknown* shell_site = nullptr,
    FolderViewSortField sort_field = FolderViewSortField::Name,
    bool sort_ascending = true,
    HMONITOR target_monitor = nullptr) noexcept {
    out_pid = 0;
    (void)sort_field;
    (void)sort_ascending;
    if (clean_doc.empty() || prog_id.empty()) {
        return false;
    }

    const auto invoke_once = [&](const wchar_t* verb, IUnknown* site_ptr) noexcept -> bool {
        constexpr ULONG kBaseMask =
            SEE_MASK_CLASSNAME | SEE_MASK_NOCLOSEPROCESS |
            SEE_MASK_DOENVSUBST | SEE_MASK_FLAG_NO_UI |
            SEE_MASK_NOASYNC;
        if (site_ptr == nullptr) {
            DWORD err = ERROR_SUCCESS;
            const DetachedLaunchStatus status = ProcessLauncher::ExecuteDetachedShellExecute(
                verb,
                clean_doc.c_str(),
                nullptr,
                working_dir.empty() ? nullptr : working_dir.c_str(),
                prog_id.c_str(),
                kBaseMask,
                show_cmd,
                target_monitor,
                out_pid,
                err);
            if (status == DetachedLaunchStatus::Succeeded) {
                return true;
            }
            if (status == DetachedLaunchStatus::TargetFailed) {
                return false;
            }
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(SHELLEXECUTEINFOW);
        sei.fMask = kBaseMask;
        if (site_ptr != nullptr) {
            sei.fMask |= SEE_MASK_FLAG_HINST_IS_SITE;
            sei.hInstApp = reinterpret_cast<HINSTANCE>(site_ptr);
        }
        if (target_monitor != nullptr) {
            sei.fMask |= SEE_MASK_HMONITOR;
            sei.hMonitor = target_monitor;
        }
        sei.lpVerb = verb;
        sei.lpClass = prog_id.c_str();
        sei.lpFile = clean_doc.c_str();
        sei.lpDirectory = working_dir.empty() ? nullptr : working_dir.c_str();
        sei.nShow = show_cmd;
        if (::ShellExecuteExW(&sei)) {
            if (sei.hProcess != nullptr) {
                out_pid = ::GetProcessId(sei.hProcess);
                ::CloseHandle(sei.hProcess);
            }
            return true;
        }
        return false;
    };

    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        if (shell_site != nullptr && invoke_once(verb, shell_site)) {
            return true;
        }
        if (invoke_once(verb, nullptr)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool TryInvokeAssocHandlerOnStaWorker(
    const std::wstring& clean_doc,
    const std::wstring& lower_ext,
    const std::wstring& target_aumid_or_name,
    const std::wstring& target_prog_id) noexcept {
    if (clean_doc.empty() || lower_ext.empty()) {
        return false;
    }

    bool invoked = false;
    try {
        std::thread([&invoked,
                     doc = clean_doc,
                     ext = lower_ext,
                     aumid_or_name = target_aumid_or_name,
                     prog_id = target_prog_id]() noexcept {
            ScopedComInitializer sta_guard(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ::AllowSetForegroundWindow(ASFW_ANY);

            Microsoft::WRL::ComPtr<IShellItem> shell_item;
            if (FAILED(::SHCreateItemFromParsingName(
                    doc.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) ||
                !shell_item) {
                return;
            }
            Microsoft::WRL::ComPtr<IDataObject> data_obj;
            if (FAILED(shell_item->BindToHandler(
                    nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) ||
                !data_obj) {
                return;
            }

            Microsoft::WRL::ComPtr<IEnumAssocHandlers> handlers;
            if (FAILED(::SHAssocEnumHandlers(
                    ext.c_str(), ASSOC_FILTER_NONE, &handlers)) ||
                !handlers) {
                return;
            }

            Microsoft::WRL::ComPtr<IAssocHandler> cand;
            ULONG got = 0;
            while (handlers->Next(1, &cand, &got) == S_OK && got == 1 && cand) {
                std::wstring cand_name;
                if (PWSTR p = nullptr; SUCCEEDED(cand->GetName(&p)) && p != nullptr) {
                    cand_name = std::wstring(TrimWideWhitespace(p));
                    ::CoTaskMemFree(p);
                }

                std::wstring cand_aumid;
                Microsoft::WRL::ComPtr<IObjectWithAppUserModelID> obj_aumid;
                if (SUCCEEDED(cand->QueryInterface(__uuidof(IObjectWithAppUserModelID), &obj_aumid)) &&
                    obj_aumid) {
                    if (PWSTR p = nullptr; SUCCEEDED(obj_aumid->GetAppID(&p)) && p != nullptr) {
                        cand_aumid = std::wstring(TrimWideWhitespace(p));
                        ::CoTaskMemFree(p);
                    }
                }

                std::wstring cand_prog_id;
                Microsoft::WRL::ComPtr<IObjectWithProgID> obj_prog_id;
                if (SUCCEEDED(cand->QueryInterface(__uuidof(IObjectWithProgID), &obj_prog_id)) &&
                    obj_prog_id) {
                    if (PWSTR p = nullptr; SUCCEEDED(obj_prog_id->GetProgID(&p)) && p != nullptr) {
                        cand_prog_id = std::wstring(TrimWideWhitespace(p));
                        ::CoTaskMemFree(p);
                    }
                }

                const bool match_aumid =
                    !aumid_or_name.empty() && !cand_aumid.empty() &&
                    EqualsCaseInsensitiveWide(cand_aumid, aumid_or_name);
                const bool match_prog =
                    !prog_id.empty() && !cand_prog_id.empty() &&
                    EqualsCaseInsensitiveWide(cand_prog_id, prog_id);
                const bool match_name =
                    !aumid_or_name.empty() && !cand_name.empty() &&
                    EqualsCaseInsensitiveWide(cand_name, aumid_or_name);

                if (match_aumid || match_prog || match_name) {
                    if (SUCCEEDED(cand->Invoke(data_obj.Get()))) {
                        invoked = true;
                        return;
                    }
                }
                cand.Reset();
            }
        }).join();
    } catch (...) {
        invoked = false;
    }
    return invoked;
}

constexpr std::wstring_view kClsidExecuteUnknown = L"{e44e9428-bdbc-4987-a099-40dc8fd255e7}";
constexpr std::wstring_view kClsidUwpAssocLaunch = L"{4ed3a719-cea8-4bd9-910d-e252f997afc2}";
constexpr std::wstring_view kClsidExecuteFolder = L"{11dbb47c-a525-400b-9e80-a54615a090c0}";
constexpr std::wstring_view kClsidCompressedFolderSearch = L"{a015411a-f97d-4ef3-8425-8a38d022aebc}";

struct ScopedAssocRegKey {
    HKEY key{nullptr};
    ScopedAssocRegKey() noexcept = default;
    explicit ScopedAssocRegKey(HKEY k) noexcept : key(k) {}
    ~ScopedAssocRegKey() noexcept {
        if (key != nullptr) {
            ::RegCloseKey(key);
        }
    }
    ScopedAssocRegKey(const ScopedAssocRegKey&) = delete;
    ScopedAssocRegKey& operator=(const ScopedAssocRegKey&) = delete;
    [[nodiscard]] explicit operator bool() const noexcept { return key != nullptr; }
};

[[nodiscard]] bool IsUnsupportedDelegateClsid(std::wstring_view del_sv) noexcept {
    del_sv = TrimWideWhitespace(del_sv);
    return EqualsCaseInsensitiveWide(del_sv, kClsidExecuteUnknown) ||
           EqualsCaseInsensitiveWide(del_sv, kClsidUwpAssocLaunch) ||
           EqualsCaseInsensitiveWide(del_sv, kClsidExecuteFolder) ||
           EqualsCaseInsensitiveWide(del_sv, kClsidCompressedFolderSearch);
}

[[nodiscard]] bool IsExplorerExecutablePath(std::wstring_view raw_sv) {
    std::wstring_view sv = TrimWideWhitespace(raw_sv);
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv = TrimWideWhitespace(sv.substr(1, sv.size() - 2));
    }
    if (sv.empty()) {
        return false;
    }
    const std::wstring expanded =
        (sv.find(L'%') != std::wstring_view::npos) ? ProcessLauncher::ExpandEnvStrings(sv) : std::wstring(sv);
    const std::wstring_view exp_sv = TrimWideWhitespace(expanded);
    return EqualsCaseInsensitiveWide(exp_sv, L"explorer.exe") ||
           EqualsCaseInsensitiveWide(exp_sv, L"explorer") ||
           EndsWithCaseInsensitive(exp_sv, L"\\explorer.exe") ||
           EndsWithCaseInsensitive(exp_sv, L"/explorer.exe");
}

[[nodiscard]] bool IsUnsupportedShellAppIdentifier(std::wstring_view sv) noexcept {
    return ContainsCaseInsensitive(sv, L"Microsoft.ZuneMusic") ||
           ContainsCaseInsensitive(sv, L"Microsoft.ZuneVideo") ||
           EqualsCaseInsensitiveWide(TrimWideWhitespace(sv), L"Microsoft.Windows.Explorer");
}

[[nodiscard]] bool IsUnsupportedLegacyExplorerProgId(std::wstring_view sv) noexcept {
    sv = TrimWideWhitespace(sv);
    return EqualsCaseInsensitiveWide(sv, L"CompressedFolder") ||
           EqualsCaseInsensitiveWide(sv, L"ArchiveFolder") ||
           EqualsCaseInsensitiveWide(sv, L"CABFolder") ||
           EqualsCaseInsensitiveWide(sv, L"SearchFolder") ||
           EqualsCaseInsensitiveWide(sv, L"LibraryFolder");
}

[[nodiscard]] bool IsProgIdUnsupportedShellHandler(std::wstring_view raw_prog_id) {
    const std::wstring_view prog_id_sv = TrimWideWhitespace(raw_prog_id);
    if (prog_id_sv.empty() || prog_id_sv.size() > 255 ||
        prog_id_sv.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    if (IsUnsupportedShellAppIdentifier(prog_id_sv) ||
        IsUnsupportedLegacyExplorerProgId(prog_id_sv)) {
        return true;
    }
    const std::wstring prog_id(prog_id_sv);
    for (const wchar_t* sub : {L"\\Application", L"\\Shell\\open"}) {
        const std::wstring key_path = prog_id + sub;
        HKEY raw_key = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, key_path.c_str(), 0, KEY_READ, &raw_key) == ERROR_SUCCESS &&
            raw_key != nullptr) {
            ScopedAssocRegKey guard(raw_key);
            if (IsUnsupportedShellAppIdentifier(ReadHkcuRegSzValue(guard.key, L"AppUserModelID")) ||
                IsUnsupportedShellAppIdentifier(ReadHkcuRegSzValue(guard.key, L"PackageId"))) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool RegValueExists(HKEY hkey, const wchar_t* value_name) noexcept {
    return hkey != nullptr &&
           ::RegQueryValueExW(hkey, value_name, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

[[nodiscard]] bool IsRegDwordEqualToOne(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name) noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    return ::RegGetValueW(
               root,
               subkey,
               value_name,
               RRF_RT_REG_DWORD,
               nullptr,
               &val,
               &cb) == ERROR_SUCCESS &&
           val == 1;
}

[[nodiscard]] bool IsNewAppAlertDisabledByPolicy() noexcept {
    static constexpr wchar_t kExplorerPolicySubKey[] =
        L"Software\\Policies\\Microsoft\\Windows\\Explorer";
    static constexpr wchar_t kExplorerAdvancedSubKey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";

    return IsRegDwordEqualToOne(HKEY_LOCAL_MACHINE, kExplorerPolicySubKey, L"NoNewAppAlert") ||
           IsRegDwordEqualToOne(HKEY_CURRENT_USER, kExplorerPolicySubKey, L"NoNewAppAlert") ||
           IsRegDwordEqualToOne(HKEY_CURRENT_USER, kExplorerAdvancedSubKey, L"NoRecentlyInstalledPrompt");
}

[[nodiscard]] bool DoesCandidateCommandExecutableExist(
    const std::wstring& prog_id,
    const wchar_t* verb,
    std::wstring_view raw_cmd) {
    auto check_exe_token = [](std::wstring_view raw_exe) -> bool {
        raw_exe = TrimWideWhitespace(raw_exe);
        if (raw_exe.size() >= 2 && raw_exe.front() == L'"' && raw_exe.back() == L'"') {
            raw_exe = TrimWideWhitespace(raw_exe.substr(1, raw_exe.size() - 2));
        }
        if (raw_exe.empty()) {
            return false;
        }
        const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(raw_exe);
        if (expanded.empty()) {
            return false;
        }
        if (expanded.find_first_of(L"\\/:") != std::wstring::npos) {
            const DWORD attrs =
                ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(expanded).c_str());
            return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
        }
        if (!TryResolveTrustedSystemBinary(expanded).empty()) {
            return true;
        }
        const wchar_t* def_ext =
            (expanded.find(L'.') == std::wstring::npos) ? L".exe" : nullptr;
        return ::SearchPathW(nullptr, expanded.c_str(), def_ext, 0, nullptr, nullptr) > 0;
    };

    wchar_t exe_buf[MAX_PATH * 2]{};
    DWORD exe_cch = static_cast<DWORD>(std::size(exe_buf));
    if (SUCCEEDED(::AssocQueryStringW(
            ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
            ASSOCSTR_EXECUTABLE,
            prog_id.c_str(),
            verb,
            exe_buf,
            &exe_cch)) &&
        exe_buf[0] != L'\0') {
        if (check_exe_token(exe_buf)) {
            return true;
        }
    }

    std::wstring_view cmd = TrimWideWhitespace(raw_cmd);
    if (cmd.empty()) {
        return false;
    }
    if (cmd.front() == L'"') {
        cmd.remove_prefix(1);
        const size_t close_q = cmd.find(L'"');
        return check_exe_token(close_q == std::wstring_view::npos ? cmd : cmd.substr(0, close_q));
    }

    const std::wstring expanded_cmd = ProcessLauncher::ExpandEnvStrings(cmd);
    std::wstring_view exp_sv(expanded_cmd);
    size_t pos = 0;
    while (pos < exp_sv.size()) {
        const size_t sp = exp_sv.find_first_of(L" \t", pos);
        const std::wstring_view prefix =
            (sp == std::wstring_view::npos) ? exp_sv : exp_sv.substr(0, sp);
        if (check_exe_token(prefix)) {
            return true;
        }
        if (sp == std::wstring_view::npos) {
            break;
        }
        pos = sp + 1;
    }
    return false;
}

[[nodiscard]] bool IsValidToastCandidateProgId(std::wstring_view raw_prog_id) {
    const std::wstring_view prog_id_sv = TrimWideWhitespace(raw_prog_id);
    if (prog_id_sv.empty() || prog_id_sv.size() > 255 ||
        prog_id_sv.find_first_of(L"\\/") != std::wstring_view::npos ||
        EqualsCaseInsensitiveWide(prog_id_sv, L"Unknown") ||
        ContainsCaseInsensitive(prog_id_sv, L"OpenWith.exe") ||
        IsProgIdUnsupportedShellHandler(prog_id_sv)) {
        return false;
    }

    const std::wstring prog_id(prog_id_sv);
    HKEY raw_prog_key = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, prog_id.c_str(), 0, KEY_READ, &raw_prog_key) != ERROR_SUCCESS ||
        raw_prog_key == nullptr) {
        return false;
    }
    ScopedAssocRegKey prog_key(raw_prog_key);

    if (RegValueExists(prog_key.key, L"NoOpenWith") ||
        RegValueExists(prog_key.key, L"NoRecentlyInstalledPrompt") ||
        RegValueExists(prog_key.key, L"LegacyDisable")) {
        return false;
    }

    std::wstring verb_name = L"open";
    HKEY raw_verb_key = nullptr;
    if (::RegOpenKeyExW(prog_key.key, L"shell\\open", 0, KEY_READ, &raw_verb_key) != ERROR_SUCCESS ||
        raw_verb_key == nullptr) {
        raw_verb_key = nullptr;
        HKEY raw_shell_key = nullptr;
        if (::RegOpenKeyExW(prog_key.key, L"shell", 0, KEY_READ, &raw_shell_key) == ERROR_SUCCESS &&
            raw_shell_key != nullptr) {
            ScopedAssocRegKey shell_key(raw_shell_key);
            const std::wstring raw_def_verb = ReadHkcuRegSzValue(shell_key.key, nullptr);
            const std::wstring_view def_verb = TrimWideWhitespace(raw_def_verb);
            if (!def_verb.empty() &&
                def_verb.find_first_of(L"\\/") == std::wstring_view::npos &&
                !EqualsCaseInsensitiveWide(def_verb, L"print") &&
                !EqualsCaseInsensitiveWide(def_verb, L"printto")) {
                verb_name.assign(def_verb);
                (void)::RegOpenKeyExW(
                    shell_key.key, verb_name.c_str(), 0, KEY_READ, &raw_verb_key);
            }
        }
    }

    if (raw_verb_key == nullptr) {
        return false;
    }
    ScopedAssocRegKey verb_key(raw_verb_key);

    if (RegValueExists(verb_key.key, L"NeverDefault") ||
        RegValueExists(verb_key.key, L"LegacyDisable")) {
        return false;
    }

    HKEY raw_cmd_key = nullptr;
    if (::RegOpenKeyExW(verb_key.key, L"command", 0, KEY_READ, &raw_cmd_key) != ERROR_SUCCESS ||
        raw_cmd_key == nullptr) {
        return false;
    }
    ScopedAssocRegKey cmd_key(raw_cmd_key);

    const std::wstring raw_del = ReadHkcuRegSzValue(cmd_key.key, L"DelegateExecute");
    const std::wstring_view del_sv = TrimWideWhitespace(raw_del);
    if (!del_sv.empty()) {
        return !IsUnsupportedDelegateClsid(del_sv);
    }

    const std::wstring raw_cmd = ReadHkcuRegSzValue(cmd_key.key, nullptr);
    const std::wstring_view cmd_sv = TrimWideWhitespace(raw_cmd);
    if (cmd_sv.empty() ||
        ContainsCaseInsensitive(cmd_sv, L"OpenWith.exe") ||
        ContainsCaseInsensitive(cmd_sv, L"OpenAs_RunDLL")) {
        return false;
    }

    wchar_t cand_exe_buf[MAX_PATH]{};
    DWORD cand_exe_cch = MAX_PATH;
    if (SUCCEEDED(::AssocQueryStringW(
            ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
            ASSOCSTR_EXECUTABLE,
            prog_id.c_str(),
            verb_name.c_str(),
            cand_exe_buf,
            &cand_exe_cch)) &&
        cand_exe_buf[0] != L'\0' &&
        IsExplorerExecutablePath(cand_exe_buf)) {
        return false;
    }

    return DoesCandidateCommandExecutableExist(prog_id, verb_name.c_str(), cmd_sv);
}

[[nodiscard]] std::wstring QueryCurrentDefaultProgIdForExt(const std::wstring& lower_ext) {
    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        wchar_t prog_buf[260]{};
        DWORD prog_cch = static_cast<DWORD>(std::size(prog_buf));
        if (SUCCEEDED(::AssocQueryStringW(
                ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
                ASSOCSTR_PROGID,
                lower_ext.c_str(),
                verb,
                prog_buf,
                &prog_cch)) &&
            prog_buf[0] != L'\0') {
            return std::wstring(TrimWideWhitespace(prog_buf));
        }
    }

    for (const wchar_t* suffix : {L"\\UserChoiceLatest\\ProgId", L"\\UserChoice"}) {
        const std::wstring uc_subkey =
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" +
            lower_ext + suffix;
        HKEY raw_uc = nullptr;
        if (::RegOpenKeyExW(HKEY_CURRENT_USER, uc_subkey.c_str(), 0, KEY_QUERY_VALUE, &raw_uc) == ERROR_SUCCESS &&
            raw_uc != nullptr) {
            ScopedAssocRegKey uc_guard(raw_uc);
            std::wstring uc_prog = std::wstring(TrimWideWhitespace(ReadHkcuRegSzValue(uc_guard.key, L"ProgId")));
            if (!uc_prog.empty()) {
                return uc_prog;
            }
        }
    }

    HKEY raw_ext = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, lower_ext.c_str(), 0, KEY_QUERY_VALUE, &raw_ext) == ERROR_SUCCESS &&
        raw_ext != nullptr) {
        ScopedAssocRegKey ext_guard(raw_ext);
        return std::wstring(TrimWideWhitespace(ReadHkcuRegSzValue(ext_guard.key, nullptr)));
    }
    return {};
}

[[nodiscard]] bool HasPendingAppAssociationToast(const std::wstring& lower_ext) noexcept {
    try {
        if (!IsSafeRegistryExtensionKey(lower_ext) || IsNewAppAlertDisabledByPolicy()) {
            return false;
        }

        const std::wstring owp_subkey = lower_ext + L"\\OpenWithProgids";
        HKEY raw_owp = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, owp_subkey.c_str(), 0, KEY_QUERY_VALUE, &raw_owp) != ERROR_SUCCESS ||
            raw_owp == nullptr) {
            return false;
        }
        ScopedAssocRegKey owp_guard(raw_owp);

        const std::wstring current_def_prog_id = QueryCurrentDefaultProgIdForExt(lower_ext);

        HKEY raw_toasts = nullptr;
        (void)::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\ApplicationAssociationToasts",
            0,
            KEY_QUERY_VALUE,
            &raw_toasts);
        ScopedAssocRegKey toasts_guard(raw_toasts);

        for (DWORD idx = 0; idx < 256; ++idx) {
            wchar_t val_name[260]{};
            DWORD name_cch = static_cast<DWORD>(std::size(val_name));
            const LSTATUS st = ::RegEnumValueW(
                owp_guard.key,
                idx,
                val_name,
                &name_cch,
                nullptr,
                nullptr,
                nullptr,
                nullptr);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st != ERROR_SUCCESS || name_cch == 0) {
                continue;
            }

            const std::wstring_view cand_prog_id =
                TrimWideWhitespace(std::wstring_view(val_name, name_cch));
            if (cand_prog_id.empty()) {
                continue;
            }
            if (!current_def_prog_id.empty() &&
                EqualsCaseInsensitiveWide(cand_prog_id, current_def_prog_id)) {
                continue;
            }

            std::wstring toast_val_name;
            toast_val_name.reserve(cand_prog_id.size() + 1 + lower_ext.size());
            toast_val_name.append(cand_prog_id);
            toast_val_name.push_back(L'_');
            toast_val_name.append(lower_ext);

            if (RegValueExists(toasts_guard.key, toast_val_name.c_str())) {
                continue;
            }

            if (IsValidToastCandidateProgId(cand_prog_id)) {
                return true;
            }
        }
    } catch (...) {
        return false;
    }
    return false;
}

[[nodiscard]] bool ExtensionHasValidSystemAssociation(const std::wstring& lower_ext) noexcept {
    if (lower_ext.empty()) {
        return false;
    }

    bool has_valid_base = false;
    for (const wchar_t* verb : {static_cast<const wchar_t*>(nullptr), L"open"}) {
        wchar_t del_buf[256]{};
        DWORD del_cch = static_cast<DWORD>(std::size(del_buf));
        const bool has_del =
            SUCCEEDED(::AssocQueryStringW(
                ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
                ASSOCSTR_DELEGATEEXECUTE,
                lower_ext.c_str(),
                verb,
                del_buf,
                &del_cch)) &&
            del_buf[0] != L'\0';
        if (has_del) {
            if (IsUnsupportedDelegateClsid(del_buf) ||
                IsProgIdUnsupportedShellHandler(QueryCurrentDefaultProgIdForExt(lower_ext))) {
                return false;
            }
        }

        wchar_t cmd_buf[1024]{};
        DWORD cmd_cch = static_cast<DWORD>(std::size(cmd_buf));
        const bool has_cmd =
            SUCCEEDED(::AssocQueryStringW(
                ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
                ASSOCSTR_COMMAND,
                lower_ext.c_str(),
                verb,
                cmd_buf,
                &cmd_cch)) &&
            cmd_buf[0] != L'\0';
        if (has_cmd) {
            if (ContainsCaseInsensitive(cmd_buf, L"OpenWith.exe") ||
                ContainsCaseInsensitive(cmd_buf, L"OpenAs_RunDLL")) {
                return false;
            }
            if (!has_del) {
                wchar_t exe_buf[MAX_PATH]{};
                DWORD exe_cch = MAX_PATH;
                const bool has_exe =
                    SUCCEEDED(::AssocQueryStringW(
                        ASSOCF_NOTRUNCATE | ASSOCF_INIT_IGNOREUNKNOWN,
                        ASSOCSTR_EXECUTABLE,
                        lower_ext.c_str(),
                        verb,
                        exe_buf,
                        &exe_cch)) &&
                    exe_buf[0] != L'\0';
                if ((has_exe && IsExplorerExecutablePath(exe_buf)) ||
                    IsProgIdUnsupportedShellHandler(QueryCurrentDefaultProgIdForExt(lower_ext))) {
                    return false;
                }
            }
        }

        if (has_cmd || has_del) {
            has_valid_base = true;
            break;
        }
    }

    if (!has_valid_base) {
        return false;
    }

    if (DriveStorageUtils::IsDiskImageExtension(lower_ext)) {
        const std::wstring cur_prog_id = QueryCurrentDefaultProgIdForExt(lower_ext);
        if (EqualsCaseInsensitiveWide(cur_prog_id, L"Windows.IsoFile") ||
            EqualsCaseInsensitiveWide(cur_prog_id, L"Windows.VhdFile")) {
            return true;
        }
    }

    return !HasPendingAppAssociationToast(lower_ext);
}

} // namespace

LaunchTargetKind ParseLaunchTargetKind(
    std::string_view type_str, LaunchTargetKind fallback) noexcept {
    if (type_str == "win32_app" || type_str == "win32") {
        return LaunchTargetKind::Win32App;
    }
    if (type_str == "uwp_app" || type_str == "uwp") {
        return LaunchTargetKind::UwpApp;
    }
    if (type_str == "uri_scheme" || type_str == "uri") {
        return LaunchTargetKind::UriScheme;
    }
    if (type_str == "folder" || type_str == "directory") {
        return LaunchTargetKind::FolderPath;
    }
    return fallback;
}

void ProcessLauncher::SetUnassociatedFileCallback(UnassociatedFileCallback callback) {
    std::lock_guard<std::mutex> lock(GetUnassociatedFileCallbackMutex());
    GetUnassociatedFileCallbackSlot() = std::move(callback);
}

void ProcessLauncher::SetWindowsDefenderUiCallback(WindowsDefenderUiCallback callback) {
    std::lock_guard<std::mutex> lock(GetWindowsDefenderUiCallbackMutex());
    GetWindowsDefenderUiCallbackSlot() = std::move(callback);
}

void ProcessLauncher::SetDiskImageMountResultCallback(DiskImageMountResultCallback callback) {
    std::lock_guard<std::mutex> lock(GetDiskImageMountResultCallbackMutex());
    GetDiskImageMountResultCallbackSlot() = std::move(callback);
}

bool ProcessLauncher::ShouldMountDiskImageOnOpen(std::wstring_view ext_lower) {
    std::wstring ext(ext_lower);
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    if (!DriveStorageUtils::IsDiskImageExtension(ext)) {
        return false;
    }

    // Respect LiteShell's own "Open with -> Always" association override first
    // (same priority as LaunchSync Step A) so File Manager and Desktop stay consistent.
    if (IsSafeRegistryExtensionKey(ext)) {
        const std::wstring assoc_subkey = L"Software\\LiteShell\\FileAssociations\\" + ext;
        HKEY raw_assoc = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                assoc_subkey.c_str(),
                0,
                KEY_READ,
                &raw_assoc) == ERROR_SUCCESS &&
            raw_assoc != nullptr) {
            const std::wstring def_kind = ReadHkcuRegSzValue(raw_assoc, L"DefaultKind");
            const std::wstring def_target =
                ExpandEnvStrings(ReadHkcuRegSzValue(raw_assoc, L"DefaultTarget"));
            const std::wstring def_prog_id = ReadHkcuRegSzValue(raw_assoc, L"DefaultProgId");
            ::RegCloseKey(raw_assoc);

            const bool unsupported_override =
                (EqualsCaseInsensitiveWide(def_kind, L"exe") &&
                 IsExplorerExecutablePath(def_target)) ||
                (!EqualsCaseInsensitiveWide(def_kind, L"exe") &&
                 (IsUnsupportedShellAppIdentifier(def_target) ||
                  IsProgIdUnsupportedShellHandler(def_prog_id)));
            if (!unsupported_override && (!def_target.empty() || !def_prog_id.empty())) {
                return !EqualsCaseInsensitiveWide(def_kind, L"exe") &&
                       (EqualsCaseInsensitiveWide(def_prog_id, L"Windows.IsoFile") ||
                        EqualsCaseInsensitiveWide(def_prog_id, L"Windows.VhdFile"));
            }
        }
    }

    const std::wstring cur_prog_id = QueryCurrentDefaultProgIdForExt(ext);
    return cur_prog_id.empty() ||
           EqualsCaseInsensitiveWide(cur_prog_id, L"Windows.IsoFile") ||
           EqualsCaseInsensitiveWide(cur_prog_id, L"Windows.VhdFile");
}

std::wstring ProcessLauncher::ExpandEnvStrings(std::wstring_view input) {
    if (input.empty()) {
        return {};
    }
    if (input.find(L'%') == std::wstring_view::npos) {
        return std::wstring(input);
    }

    const std::wstring src(input);
    const DWORD needed = ::ExpandEnvironmentStringsW(src.c_str(), nullptr, 0);
    if (needed == 0) {
        return src;
    }

    std::wstring expanded(static_cast<size_t>(needed), L'\0');
    const DWORD written =
        ::ExpandEnvironmentStringsW(src.c_str(), expanded.data(), needed);
    if (written == 0) {
        return src;
    }
    while (!expanded.empty() && expanded.back() == L'\0') {
        expanded.pop_back();
    }
    return expanded;
}

Microsoft::WRL::ComPtr<IUnknown> ProcessLauncher::TryCreateMediaFolderViewSite(
    std::wstring_view file_path,
    FolderViewSortField sort_field,
    bool sort_ascending,
    std::wstring_view explicit_prog_id) noexcept {
    if (file_path.empty()) {
        return {};
    }
    const std::wstring lower_ext = ExtractLowercaseFileExtension(file_path);
    if (!IsMediaNeighboringExtension(lower_ext)) {
        return {};
    }
    // Only attach an in-process IFolderView site when the target handler uses
    // DelegateExecute (e.g. Microsoft Photos / Media Player). Ordinary Win32 media
    // apps (VLC, PotPlayer, IrfanView, Photoshop) do not consume IFolderView sites
    // and should route through the detached Watchdog trampoline instead.
    const std::wstring assoc_key =
        explicit_prog_id.empty() ? lower_ext : std::wstring(explicit_prog_id);
    if (!DoesAssocKeyUseDelegateExecute(assoc_key)) {
        return {};
    }
    return TryCreateFolderViewSiteForFile(file_path, sort_field, sort_ascending);
}

std::wstring ProcessLauncher::ResolveWorkingDirectory(
    std::wstring_view expanded_target,
    std::wstring_view explicit_working_dir) {
    if (!explicit_working_dir.empty()) {
        std::wstring expanded_wd = ExpandEnvStrings(explicit_working_dir);
        const DWORD attrs = ::GetFileAttributesW(expanded_wd.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return expanded_wd;
        }
    }

    // Never force Start Menu / Desktop parent folder as working directory for .lnk shortcuts:
    // passing nullptr lets ShellExecuteExW honor the shortcut's internal StartIn directory.
    if (expanded_target.empty() ||
        LooksLikeUri(expanded_target) ||
        LooksLikeUwpAumid(expanded_target) ||
        EndsWithCaseInsensitive(expanded_target, L".lnk")) {
        return {};
    }

    if (!TryResolveTrustedSystemBinary(expanded_target).empty()) {
        return GetCachedSystem32Dir();
    }

    // Never default working directory to the restricted AppExecutionAlias reparse directory
    // (%LOCALAPPDATA%\Microsoft\WindowsApps); use %USERPROFILE% so terminals start in user home.
    if (ContainsCaseInsensitive(expanded_target, L"\\Microsoft\\WindowsApps\\") ||
        ContainsCaseInsensitive(expanded_target, L"/Microsoft/WindowsApps/")) {
        std::wstring user_home = ExpandEnvStrings(L"%USERPROFILE%");
        const DWORD attrs = ::GetFileAttributesW(user_home.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return user_home;
        }
        return {};
    }

    std::error_code ec;
    const std::filesystem::path target_path(expanded_target);
    if (std::filesystem::is_directory(target_path, ec)) {
        return target_path.wstring();
    }
    const std::filesystem::path parent = target_path.parent_path();
    if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
        return parent.wstring();
    }
    return {};
}

bool ProcessLauncher::TargetExists(
    std::wstring_view target, LaunchTargetKind kind) {
    if (target.empty()) {
        return false;
    }
    const std::wstring expanded = ExpandEnvStrings(target);
    const LaunchTargetKind actual_kind =
        (kind == LaunchTargetKind::AutoDetect) ? DetectTargetKind(expanded) : kind;

    if (actual_kind == LaunchTargetKind::UriScheme ||
        actual_kind == LaunchTargetKind::UwpApp) {
        return true;
    }

    // GetFileAttributesW succeeds for 0-byte IO_REPARSE_TAG_APPEXECLINK aliases (e.g. wt.exe).
    if (::GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    // Check System32 / Windows first, then PATH for bare executable / snap-in names
    if (expanded.find(L'\\') == std::wstring::npos &&
        expanded.find(L'/') == std::wstring::npos) {
        if (!TryResolveTrustedSystemBinary(expanded).empty()) {
            return true;
        }
        const wchar_t* default_ext =
            (expanded.find(L'.') == std::wstring::npos) ? L".exe" : nullptr;
        if (::SearchPathW(nullptr, expanded.c_str(), default_ext, 0, nullptr, nullptr) > 0) {
            return true;
        }
    }

    return false;
}

Result<LaunchOutcome> ProcessLauncher::LaunchSync(const LaunchRequest& request) {
    if (request.target.empty()) {
        return Result<LaunchOutcome>::Err(
            ErrorCode::InvalidArgument, L"Launch target is empty");
    }

    const std::wstring expanded_target =
        std::wstring(TrimWideWhitespace(ExpandEnvStrings(request.target)));
    const std::wstring expanded_args = ExpandEnvStrings(request.arguments);
    if (expanded_target.empty()) {
        return Result<LaunchOutcome>::Err(
            ErrorCode::InvalidArgument, L"Launch target is empty");
    }

    LaunchTargetKind kind =
        (request.kind == LaunchTargetKind::AutoDetect)
            ? DetectTargetKind(expanded_target)
            : request.kind;

    // Auto-upgrade explicit Win32App requests if the target is actually a URI or UWP AUMID
    if (kind == LaunchTargetKind::Win32App) {
        if (LooksLikeUwpAumid(expanded_target)) {
            kind = LaunchTargetKind::UwpApp;
        } else if (LooksLikeUri(expanded_target)) {
            kind = LaunchTargetKind::UriScheme;
        }
    }

    // Grant universal foreground permission before spawning or activating target
    ::AllowSetForegroundWindow(ASFW_ANY);

    bool effective_run_as_admin = request.run_as_admin;
    std::wstring launch_target = expanded_target;

    // Unified Windows Terminal elevation defense when ImmersiveShell (explorer.exe) is absent:
    // - UWP / shell:AppsFolder launches with run_as_admin=true cannot elevate via ActivateApplication.
    // - When WT settings.json configures "elevate": true on the default profile (or profiles.defaults)
    //   and current process is unelevated, launching WT unelevated causes WT to invoke elevate-shim.exe,
    //   which calls ShellExecuteExW("runas", "shell:AppsFolder\\Microsoft.WindowsTerminal..."), failing
    //   with REGDB_E_CLASSNOTREG ("没有注册类") when ImmersiveShell is absent.
    // Promoting directly to "runas" on the wt.exe AppExecutionAlias elevates via AppInfo without explorer.exe.
    if (const auto wt_info = DetectWindowsTerminalTarget(launch_target, kind); wt_info.matched) {
        bool promote_wt_to_runas = effective_run_as_admin;
        if (!promote_wt_to_runas &&
            !IsCurrentProcessElevated() &&
            DoesWindowsTerminalConfigRequireElevation(wt_info.is_preview)) {
            ScopedComInitializer probe_com;
            if (!IsImmersiveShellAvailable()) {
                promote_wt_to_runas = true;
            }
        }
        if (promote_wt_to_runas) {
            std::wstring wt_alias =
                ResolveWindowsTerminalAliasExe(launch_target, kind, wt_info.is_preview);
            if (!wt_alias.empty()) {
                launch_target = std::move(wt_alias);
                kind = LaunchTargetKind::Win32App;
                effective_run_as_admin = true;
            }
        }
    }

    // 1. UWP App Activation via DCOM IApplicationActivationManager (works without explorer.exe)
    if (kind == LaunchTargetKind::UwpApp) {
        ScopedMtaComInitializer com_init;
        if (EqualsCaseInsensitiveWide(expanded_target, kWindowsSettingsAumid) ||
            ContainsCaseInsensitive(expanded_target, L"windows.immersivecontrolpanel")) {
            return LaunchMsSettingsUri(
                expanded_args.empty() ? L"ms-settings:" : expanded_args,
                com_init.IsMta(),
                request.target_monitor);
        }
        if (ContainsCaseInsensitive(expanded_target, L"microsoft.sechealthui") &&
            !IsImmersiveShellAvailable()) {
            if (TryInvokeWindowsDefenderFallbackUi()) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
            }
            return Result<LaunchOutcome>::Err(
                ErrorCode::NotSupported,
                L"Windows Security UWP requires ImmersiveShell");
        }

        auto activation_mgr = CreateActivationManager();
        if (!activation_mgr) {
            return Result<LaunchOutcome>::Err(
                ErrorCode::ComError, L"Failed to create IApplicationActivationManager");
        }

        DWORD pid = 0;
        const HRESULT hr = activation_mgr->ActivateApplication(
            expanded_target.c_str(),
            expanded_args.empty() ? nullptr : expanded_args.c_str(),
            AO_NONE,
            &pid);

        if (FAILED(hr)) {
            const bool target_missing =
                (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
                 hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) ||
                 hr == REGDB_E_CLASSNOTREG);
            return Result<LaunchOutcome>::Err(
                target_missing ? ErrorCode::NotFound : ErrorCode::ComError,
                L"ActivateApplication failed",
                hr);
        }

        return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false, {}, expanded_target});
    }

    // 2. URI Schemes (ms-settings:*, ms-screenclip:, https://, shell:AppsFolder\..., etc.)
    if (kind == LaunchTargetKind::UriScheme) {
        ScopedMtaComInitializer com_init;
        if (StartsWithCaseInsensitive(expanded_target, L"ms-settings:")) {
            // Never fall through to ShellExecuteExW on ms-settings: URIs, as shell32 blocks
            // for 45 seconds and shows "文件系统错误 (-2147219195)" when ImmersiveShell is absent.
            if (ContainsCaseInsensitive(expanded_target, L"windowsdefender") &&
                !IsImmersiveShellAvailable() &&
                TryInvokeWindowsDefenderFallbackUi()) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
            }
            return LaunchMsSettingsUri(expanded_target, com_init.IsMta(), request.target_monitor);
        } else if (StartsWithCaseInsensitive(expanded_target, L"windowsdefender:")) {
            if (!IsImmersiveShellAvailable()) {
                if (TryInvokeWindowsDefenderFallbackUi()) {
                    return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
                }
                return Result<LaunchOutcome>::Err(
                    ErrorCode::NotSupported,
                    L"windowsdefender: URI requires ImmersiveShell");
            }
        } else if (StartsWithCaseInsensitive(expanded_target, L"ms-screenclip:")) {
            return LaunchMsScreenClipUri(expanded_target, com_init.IsMta());
        } else if (StartsWithCaseInsensitive(expanded_target, L"shell:AppsFolder\\")) {
            const std::wstring_view suffix =
                std::wstring_view(expanded_target).substr(17); // strlen("shell:AppsFolder\")
            if (ContainsCaseInsensitive(suffix, L"windows.immersivecontrolpanel")) {
                return LaunchMsSettingsUri(L"ms-settings:", com_init.IsMta(), request.target_monitor);
            }
            if (ContainsCaseInsensitive(suffix, L"microsoft.sechealthui") &&
                !IsImmersiveShellAvailable()) {
                if (TryInvokeWindowsDefenderFallbackUi()) {
                    return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
                }
                return Result<LaunchOutcome>::Err(
                    ErrorCode::NotSupported,
                    L"Windows Security UWP requires ImmersiveShell");
            }
            if (LooksLikeUwpAumid(suffix)) {
                if (auto aam = CreateActivationManager()) {
                    DWORD pid = 0;
                    const std::wstring aumid_str(suffix);
                    if (SUCCEEDED(aam->ActivateApplication(
                            aumid_str.c_str(),
                            expanded_args.empty() ? nullptr : expanded_args.c_str(),
                            AO_NONE,
                            &pid))) {
                        return Result<LaunchOutcome>::Ok(LaunchOutcome{pid, false});
                    }
                }
            }
        } else if (StartsWithCaseInsensitive(expanded_target, L"shell:") ||
                   StartsWithCaseInsensitive(expanded_target, L"::")) {
            const std::wstring& sys_dir = GetCachedSystem32Dir();
            uint32_t uri_pid = 0;
            DWORD uri_err = ERROR_SUCCESS;
            if (ExecuteShellExHelper(
                    L"open",
                    expanded_target.c_str(),
                    expanded_args.empty() ? nullptr : expanded_args.c_str(),
                    sys_dir.empty() ? nullptr : sys_dir.c_str(),
                    request.show_cmd,
                    uri_pid,
                    uri_err,
                    nullptr,
                    FolderViewSortField::Name,
                    true,
                    request.target_monitor)) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{uri_pid, false});
            }

            const bool is_missing =
                (uri_err == ERROR_FILE_NOT_FOUND || uri_err == ERROR_PATH_NOT_FOUND);
            return Result<LaunchOutcome>::Err(
                is_missing ? ErrorCode::NotFound
                           : (uri_err == ERROR_CANCELLED ? ErrorCode::Cancelled : ErrorCode::Win32Error),
                L"Shell namespace URI launch failed",
                static_cast<int32_t>(uri_err));
        } else {
            // Standard protocol URIs (http/https, steam://, etc.):
            // Prefer WinRT Windows.System.Launcher on MTA first (works without explorer.exe),
            // falling back to MTA ShellExecuteExW for legacy Win32 URL protocol handlers.
            if (TryLaunchUriViaWinRtOnMta(expanded_target, com_init.IsMta())) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
            }
        }

        uint32_t uri_pid = 0;
        DWORD uri_err = ERROR_SUCCESS;
        if (ExecuteShellExHelper(
                nullptr,
                expanded_target.c_str(),
                expanded_args.empty() ? nullptr : expanded_args.c_str(),
                nullptr,
                request.show_cmd,
                uri_pid,
                uri_err,
                nullptr,
                FolderViewSortField::Name,
                true,
                request.target_monitor)) {
            return Result<LaunchOutcome>::Ok(LaunchOutcome{uri_pid, false});
        }

        const bool is_missing =
            (uri_err == ERROR_FILE_NOT_FOUND || uri_err == ERROR_PATH_NOT_FOUND);
        return Result<LaunchOutcome>::Err(
            is_missing ? ErrorCode::NotFound
                       : (uri_err == ERROR_CANCELLED ? ErrorCode::Cancelled : ErrorCode::Win32Error),
            L"URI launch failed",
            static_cast<int32_t>(uri_err));
    }

    // 3. Win32App (.exe, .msc, .cpl, .lnk, .bat, .cmd) & FolderPath
    // ShellExecuteExW requires an STA COM apartment (MSDN explicitly states COINIT_MULTITHREADED
    // is unsupported because STA shell extensions like CLSID_ShellLink fail or activate broken
    // out-of-process context menu surrogates).
    ScopedComInitializer sta_init(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    struct ScopedStaMessageDrain {
        bool active = false;
        ~ScopedStaMessageDrain() noexcept {
            if (!active) {
                return;
            }
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
        }
    } sta_drain{sta_init.IsApartmentInitialized()};

    std::wstring effective_target = launch_target;
    std::wstring effective_args = expanded_args;
    std::wstring effective_explicit_work_dir = request.working_dir;

    // When elevating a .lnk shortcut ("runas"), HKCR\lnkfile has no static shell\runas verb;
    // passing a raw .lnk to ShellExecuteExW("runas") forces shell32 to enumerate ContextMenuHandlers
    // (including OOPContextMenuExt.dll -> DllHost.exe surrogate). Unpack the .lnk in-proc first so
    // we elevate the real target executable directly with its shortcut arguments & working directory.
    if (effective_run_as_admin &&
        kind == LaunchTargetKind::Win32App &&
        EndsWithCaseInsensitive(effective_target, L".lnk") &&
        ::GetFileAttributesW(effective_target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        UnpackedShortcutTarget unpacked = UnpackLnkForLaunchInSta(effective_target);
        const std::wstring unpacked_trimmed(TrimWideWhitespace(unpacked.target_path));
        if (!unpacked_trimmed.empty() &&
            !LooksLikeUri(unpacked_trimmed) &&
            !LooksLikeUwpAumid(unpacked_trimmed)) {
            std::wstring candidate = unpacked_trimmed;
            if (std::wstring sys_cand = TryResolveTrustedSystemBinary(candidate); !sys_cand.empty()) {
                candidate = std::move(sys_cand);
            }
            if (TargetExists(candidate, LaunchTargetKind::Win32App)) {
                effective_target = std::move(candidate);
                if (!unpacked.arguments.empty()) {
                    effective_args = effective_args.empty()
                        ? std::move(unpacked.arguments)
                        : (unpacked.arguments + L" " + effective_args);
                }
                if (effective_explicit_work_dir.empty() && !unpacked.working_dir.empty()) {
                    effective_explicit_work_dir = std::move(unpacked.working_dir);
                }
            }
        }
    }

    // Lock bare system binaries/applets (e.g. "control", "mmc.exe", "devmgmt.msc", "ncpa.cpl")
    // to System32/Windows before checking existence or invoking ShellExecuteExW.
    bool resolved_trusted_sys_bin = false;
    if (kind == LaunchTargetKind::Win32App) {
        std::wstring sys_bin = TryResolveTrustedSystemBinary(effective_target);
        if (!sys_bin.empty()) {
            effective_target = std::move(sys_bin);
            resolved_trusted_sys_bin = true;
        }
    }

    if ((kind == LaunchTargetKind::Win32App || kind == LaunchTargetKind::FolderPath) &&
        !TargetExists(effective_target, kind)) {
        return Result<LaunchOutcome>::Err(
            ErrorCode::NotFound,
            L"Target executable or path does not exist",
            ERROR_FILE_NOT_FOUND);
    }

    std::wstring working_dir;
    if (resolved_trusted_sys_bin && effective_explicit_work_dir.empty()) {
        working_dir = GetCachedSystem32Dir();
    } else {
        working_dir = ResolveWorkingDirectory(effective_target, effective_explicit_work_dir);
    }

    const bool is_msc = EndsWithCaseInsensitive(effective_target, L".msc");
    const bool is_cpl = EndsWithCaseInsensitive(effective_target, L".cpl");
    const bool is_msi = EndsWithCaseInsensitive(effective_target, L".msi");
    const bool is_ps1 = EndsWithCaseInsensitive(effective_target, L".ps1");

    auto build_host_wrapped_args = [&](const std::wstring& doc_path) -> std::wstring {
        std::wstring wrapped = L"\"" + doc_path + L"\"";
        if (!effective_args.empty()) {
            wrapped += L" ";
            wrapped += effective_args;
        }
        return wrapped;
    };

    // For .msc / .cpl / .msi / .ps1 when run_as_admin is requested, invoke their trusted host binary
    // directly because their document classes may lack a registered "runas" shell verb.
    if (effective_run_as_admin && (is_msc || is_cpl || is_msi || is_ps1)) {
        const wchar_t* host_name = L"control.exe";
        if (is_msc) host_name = L"mmc.exe";
        else if (is_msi) host_name = L"msiexec.exe";
        else if (is_ps1) host_name = L"WindowsPowerShell\\v1.0\\powershell.exe";

        std::wstring host_bin = is_ps1
            ? (GetCachedSystem32Dir().empty()
                   ? std::wstring(L"powershell.exe")
                   : (GetCachedSystem32Dir() + L"\\WindowsPowerShell\\v1.0\\powershell.exe"))
            : TryResolveTrustedSystemBinary(host_name);
        if (is_ps1 && ::GetFileAttributesW(host_bin.c_str()) == INVALID_FILE_ATTRIBUTES) {
            host_bin = L"powershell.exe";
        }
        if (!host_bin.empty()) {
            std::wstring wrapped_args;
            if (is_msi) {
                wrapped_args = L"/i " + build_host_wrapped_args(effective_target);
            } else if (is_ps1) {
                wrapped_args =
                    L"-NoProfile -ExecutionPolicy Bypass -File " + build_host_wrapped_args(effective_target);
            } else {
                wrapped_args = build_host_wrapped_args(effective_target);
            }
            const wchar_t* host_work_dir =
                !working_dir.empty()
                    ? working_dir.c_str()
                    : (GetCachedSystem32Dir().empty() ? nullptr : GetCachedSystem32Dir().c_str());
            uint32_t host_pid = 0;
            DWORD host_err = ERROR_SUCCESS;
            if (ExecuteShellExHelper(
                    L"runas",
                    host_bin.c_str(),
                    wrapped_args.c_str(),
                    host_work_dir,
                    request.show_cmd,
                    host_pid,
                    host_err,
                    nullptr,
                    FolderViewSortField::Name,
                    true,
                    request.target_monitor)) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{host_pid, false});
            }
            if (host_err == ERROR_CANCELLED) {
                return Result<LaunchOutcome>::Err(
                    ErrorCode::Cancelled, L"UAC elevation cancelled", static_cast<int32_t>(host_err));
            }
        }
    }

    // Document association override & unassociated-file interception for ordinary data files
    Microsoft::WRL::ComPtr<IUnknown> folder_view_site;
    if (kind == LaunchTargetKind::Win32App && !effective_run_as_admin && effective_args.empty()) {
        const DWORD file_attrs =
            ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(effective_target).c_str());
        if (file_attrs != INVALID_FILE_ATTRIBUTES &&
            (file_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const std::wstring lower_ext = ExtractLowercaseFileExtension(effective_target);
            if (!IsSelfExecutingOrSystemExtension(lower_ext)) {
                const bool is_media_ext = IsMediaNeighboringExtension(lower_ext);
                // Step A: LiteShell user-bound "Always" override
                bool has_liteshell_override = false;
                if (IsSafeRegistryExtensionKey(lower_ext)) {
                    const std::wstring assoc_subkey =
                        L"Software\\LiteShell\\FileAssociations\\" + lower_ext;
                    HKEY raw_assoc = nullptr;
                    if (::RegOpenKeyExW(
                            HKEY_CURRENT_USER,
                            assoc_subkey.c_str(),
                            0,
                            KEY_READ,
                            &raw_assoc) == ERROR_SUCCESS &&
                        raw_assoc != nullptr) {
                        const std::wstring def_kind = ReadHkcuRegSzValue(raw_assoc, L"DefaultKind");
                        const std::wstring def_target =
                            ExpandEnvStrings(ReadHkcuRegSzValue(raw_assoc, L"DefaultTarget"));
                        const std::wstring def_prog_id =
                            ReadHkcuRegSzValue(raw_assoc, L"DefaultProgId");
                        ::RegCloseKey(raw_assoc);

                        const bool unsupported_override =
                            (EqualsCaseInsensitiveWide(def_kind, L"exe") &&
                             IsExplorerExecutablePath(def_target)) ||
                            (!EqualsCaseInsensitiveWide(def_kind, L"exe") &&
                             (IsUnsupportedShellAppIdentifier(def_target) ||
                              IsProgIdUnsupportedShellHandler(def_prog_id)));
                        if (!unsupported_override && (!def_target.empty() || !def_prog_id.empty())) {
                            has_liteshell_override = true;
                            const std::wstring clean_doc =
                                FileSystemUtils::StripExtendedLengthPrefix(effective_target);

                            if (EqualsCaseInsensitiveWide(def_kind, L"exe") && !def_target.empty()) {
                                const DWORD exe_attrs = ::GetFileAttributesW(
                                    FileSystemUtils::ToExtendedLengthPath(def_target).c_str());
                                if (exe_attrs != INVALID_FILE_ATTRIBUTES &&
                                    (exe_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                                    const std::wstring quoted_doc = L"\"" + clean_doc + L"\"";
                                    uint32_t ovr_pid = 0;
                                    DWORD ovr_err = ERROR_SUCCESS;
                                    if (ExecuteShellExHelper(
                                            nullptr,
                                            def_target.c_str(),
                                            quoted_doc.c_str(),
                                            working_dir.empty() ? nullptr : working_dir.c_str(),
                                            request.show_cmd,
                                            ovr_pid,
                                            ovr_err,
                                            nullptr,
                                            FolderViewSortField::Name,
                                            true,
                                            request.target_monitor)) {
                                        return Result<LaunchOutcome>::Ok(LaunchOutcome{ovr_pid, false});
                                    }
                                }
                            } else {
                                // Packaged / UWP / AppX / Handler association:
                                // Never call IApplicationActivationManager::ActivateForFile here, as it
                                // blocks waiting for ImmersiveShell (explorer.exe) when absent.
                                uint32_t cls_pid = 0;
                                if (!def_prog_id.empty()) {
                                    Microsoft::WRL::ComPtr<IUnknown> override_site;
                                    if (is_media_ext && DoesAssocKeyUseDelegateExecute(def_prog_id)) {
                                        override_site = TryCreateFolderViewSiteForFile(
                                            effective_target,
                                            request.folder_sort_field,
                                            request.folder_sort_ascending);
                                    }
                                    if (TryLaunchWithProgIdClass(
                                            clean_doc,
                                            def_prog_id,
                                            working_dir,
                                            request.show_cmd,
                                            cls_pid,
                                            override_site.Get(),
                                            request.folder_sort_field,
                                            request.folder_sort_ascending,
                                            request.target_monitor)) {
                                        return Result<LaunchOutcome>::Ok(LaunchOutcome{cls_pid, false});
                                    }
                                }
                                if (TryInvokeAssocHandlerOnStaWorker(
                                        clean_doc,
                                        lower_ext,
                                        def_target,
                                        def_prog_id)) {
                                    return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
                                }
                            }
                        }
                    }
                }

                // Step B: Intercept unassociated, extensionless, or unsupported stock-shell files -> Custom Open-With Dialog
                if (!has_liteshell_override) {
                    // Disk images (.iso/.img/.vhd/.vhdx) with stock Windows.IsoFile / Windows.VhdFile
                    // (or no) association mount via pure Win32 virtdisk.dll (zero explorer.exe).
                    if (!effective_run_as_admin && ShouldMountDiskImageOnOpen(lower_ext)) {
                        const DiskImageMountResult mount_res =
                            DriveStorageUtils::MountDiskImageSync(
                                effective_target, ::GetForegroundWindow());
                        if (auto cb = CopyDiskImageMountResultCallback(); cb) {
                            cb(mount_res, effective_target);
                        }
                        if (mount_res.succeeded || mount_res.user_cancelled) {
                            return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
                        }
                        return Result<LaunchOutcome>::Err(
                            ErrorCode::Win32Error,
                            L"MountDiskImageSync failed",
                            static_cast<int32_t>(mount_res.last_error));
                    }

                    const bool is_unassociated =
                        lower_ext.empty() || !ExtensionHasValidSystemAssociation(lower_ext);
                    if (is_unassociated) {
                        if (auto unassoc_cb = CopyUnassociatedFileCallback(); unassoc_cb) {
                            unassoc_cb(FileSystemUtils::StripExtendedLengthPrefix(effective_target));
                            return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
                        }
                    }
                }

                if (is_media_ext && DoesAssocKeyUseDelegateExecute(lower_ext)) {
                    folder_view_site = TryCreateFolderViewSiteForFile(
                        effective_target,
                        request.folder_sort_field,
                        request.folder_sort_ascending);
                }
            }
        }
    }

    uint32_t child_pid = 0;
    DWORD exec_err = ERROR_SUCCESS;
    if (ExecuteShellExHelper(
            effective_run_as_admin ? L"runas" : nullptr,
            effective_target.c_str(),
            effective_args.empty() ? nullptr : effective_args.c_str(),
            working_dir.empty() ? nullptr : working_dir.c_str(),
            request.show_cmd,
            child_pid,
            exec_err,
            folder_view_site.Get(),
            request.folder_sort_field,
            request.folder_sort_ascending,
            request.target_monitor)) {
        std::wstring resolved_exe;
        if (child_pid != 0) {
            HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid);
            if (hp != nullptr) {
                wchar_t img[MAX_PATH * 4]{};
                DWORD len = static_cast<DWORD>(std::size(img));
                if (::QueryFullProcessImageNameW(hp, 0, img, &len) != FALSE && len > 0) {
                    resolved_exe.assign(img, len);
                }
                ::CloseHandle(hp);
            }
        }
        if (resolved_exe.empty()) {
            const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(effective_target);
            if (EndsWithCaseInsensitive(stripped, L".exe")) {
                resolved_exe = stripped;
            } else if (EndsWithCaseInsensitive(stripped, L".lnk") &&
                       ::GetFileAttributesW(effective_target.c_str()) != INVALID_FILE_ATTRIBUTES) {
                const UnpackedShortcutTarget unpacked = UnpackLnkForLaunchInSta(effective_target);
                const std::wstring unpacked_trimmed(TrimWideWhitespace(unpacked.target_path));
                if (EndsWithCaseInsensitive(unpacked_trimmed, L".exe")) {
                    resolved_exe = unpacked_trimmed;
                }
            }
        }
        return Result<LaunchOutcome>::Ok(LaunchOutcome{child_pid, false, std::move(resolved_exe), {}});
    }

    if ((exec_err == ERROR_NO_ASSOCIATION ||
         exec_err == ERROR_INVALID_FUNCTION ||
         exec_err == ERROR_CLASS_DOES_NOT_EXIST) &&
        !is_msc && !is_cpl && !effective_run_as_admin) {
        const DWORD fallback_attrs =
            ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(effective_target).c_str());
        if (fallback_attrs != INVALID_FILE_ATTRIBUTES &&
            (fallback_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (auto unassoc_cb = CopyUnassociatedFileCallback(); unassoc_cb) {
                unassoc_cb(FileSystemUtils::StripExtendedLengthPrefix(effective_target));
                return Result<LaunchOutcome>::Ok(LaunchOutcome{0, false});
            }
        }
    }

    // Fallback for .msc / .cpl if direct shell document verb association failed (and wasn't UAC-cancelled)
    if (exec_err != ERROR_CANCELLED && (is_msc || is_cpl)) {
        const std::wstring host_bin = TryResolveTrustedSystemBinary(is_msc ? L"mmc.exe" : L"control.exe");
        if (!host_bin.empty()) {
            const std::wstring wrapped_args = build_host_wrapped_args(effective_target);
            uint32_t fb_pid = 0;
            DWORD fb_err = ERROR_SUCCESS;
            if (ExecuteShellExHelper(
                    effective_run_as_admin ? L"runas" : nullptr,
                    host_bin.c_str(),
                    wrapped_args.c_str(),
                    GetCachedSystem32Dir().empty() ? nullptr : GetCachedSystem32Dir().c_str(),
                    request.show_cmd,
                    fb_pid,
                    fb_err,
                    nullptr,
                    FolderViewSortField::Name,
                    true,
                    request.target_monitor)) {
                return Result<LaunchOutcome>::Ok(LaunchOutcome{fb_pid, false});
            }
        }
    }

    const bool is_missing =
        (exec_err == ERROR_FILE_NOT_FOUND || exec_err == ERROR_PATH_NOT_FOUND);
    return Result<LaunchOutcome>::Err(
        is_missing ? ErrorCode::NotFound
                   : (exec_err == ERROR_CANCELLED ? ErrorCode::Cancelled : ErrorCode::Win32Error),
        L"ShellExecuteExW failed",
        static_cast<int32_t>(exec_err));
}

void ProcessLauncher::LaunchAsync(LaunchRequest request, LaunchCallback on_complete) {
    if (request.target.empty()) {
        return;
    }

    const bool wants_foreground =
        request.show_cmd != SW_HIDE &&
        request.show_cmd != SW_SHOWMINIMIZED &&
        request.show_cmd != SW_SHOWMINNOACTIVE &&
        request.show_cmd != SW_SHOWNOACTIVATE &&
        request.show_cmd != SW_SHOWNA;

    // Grant universal foreground activation permission synchronously on the caller (UI) thread
    // while LiteShell still holds foreground ownership or the last input event (e.g. taskbar
    // WS_EX_NOACTIVATE click, desktop/file manager double-click, Start Menu / Launcher).
    if (wants_foreground) {
        (void)::AllowSetForegroundWindow(ASFW_ANY);
        if (request.target_monitor == nullptr) {
            POINT cursor_pt{};
            if (::GetCursorPos(&cursor_pt) != FALSE) {
                request.target_monitor = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
            }
        }
    }

    static std::mutex s_debounce_mutex;
    static uint64_t s_last_key = 0;
    static ULONGLONG s_last_tick = 0;
    static std::atomic<int> s_active_launch_count{0};

    const uint64_t key =
        HashLaunchKeyCaseInsensitive(request.target, request.arguments, request.run_as_admin);
    const ULONGLONG cooldown_ms = request.run_as_admin ? 250ULL : 100ULL;
    const ULONGLONG now = ::GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(s_debounce_mutex);
        if (key == s_last_key && s_last_tick != 0 && now >= s_last_tick &&
            (now - s_last_tick) < cooldown_ms) {
            return;
        }
        s_last_key = key;
        s_last_tick = now;
    }

    if (s_active_launch_count.fetch_add(1, std::memory_order_acq_rel) >= 8) {
        s_active_launch_count.fetch_sub(1, std::memory_order_acq_rel);
        return;
    }

    const uint64_t launch_token =
        wants_foreground ? ShellHooks::NotifyUserLaunchStarted() : 0;

    if (launch_token != 0 && request.target_monitor != nullptr) {
        const std::wstring_view trimmed_target = TrimWideWhitespace(request.target);
        const size_t slash = trimmed_target.find_last_of(L"\\/");
        const std::wstring_view base =
            (slash != std::wstring_view::npos) ? trimmed_target.substr(slash + 1) : trimmed_target;

        ShellHooks::LaunchRelocateMatcher matcher = ShellHooks::LaunchRelocateMatcher::None;
        if (EndsWithCaseInsensitive(base, L".msc")) {
            matcher = ShellHooks::LaunchRelocateMatcher::MmcConsole;
        } else if (EndsWithCaseInsensitive(base, L".cpl") ||
                   EqualsCaseInsensitiveWide(base, L"control.exe") ||
                   EqualsCaseInsensitiveWide(base, L"control") ||
                   EqualsCaseInsensitiveWide(trimmed_target, L"shell:ControlPanelFolder")) {
            matcher = ShellHooks::LaunchRelocateMatcher::ControlPanelCpl;
        } else if (EqualsCaseInsensitiveWide(base, L"taskmgr.exe") ||
                   EqualsCaseInsensitiveWide(base, L"taskmgr")) {
            matcher = ShellHooks::LaunchRelocateMatcher::TaskManager;
        } else if (request.relocate_to_target_monitor &&
                   (EqualsCaseInsensitiveWide(base, L"wt.exe") ||
                    EqualsCaseInsensitiveWide(base, L"wt") ||
                    EqualsCaseInsensitiveWide(base, L"windowsterminal.exe") ||
                    EqualsCaseInsensitiveWide(base, L"powershell.exe") ||
                    EqualsCaseInsensitiveWide(base, L"powershell") ||
                    EqualsCaseInsensitiveWide(base, L"pwsh.exe") ||
                    EqualsCaseInsensitiveWide(base, L"pwsh") ||
                    EqualsCaseInsensitiveWide(base, L"cmd.exe") ||
                    EqualsCaseInsensitiveWide(base, L"cmd"))) {
            matcher = ShellHooks::LaunchRelocateMatcher::Terminal;
        }

        if (matcher != ShellHooks::LaunchRelocateMatcher::None) {
            const uint32_t timeout_ms = request.run_as_admin ? 15000u : 10000u;
            ShellHooks::ArmLaunchMonitorRelocation(
                launch_token, request.target_monitor, matcher, timeout_ms);
        }
    }

    try {
        std::thread([req = std::move(request), cb = std::move(on_complete), launch_token]() mutable {
            ActiveCountGuard slot_guard{s_active_launch_count};
            Result<LaunchOutcome> res = LaunchSync(req);
            if (launch_token != 0) {
                if (res.IsOk()) {
                    if (res.Value().process_id != 0 ||
                        !res.Value().resolved_exe_path.empty() ||
                        !res.Value().aumid.empty()) {
                        ShellHooks::UpdateUserLaunchPid(
                            launch_token,
                            res.Value().process_id,
                            res.Value().resolved_exe_path,
                            res.Value().aumid);
                    }
                } else {
                    ShellHooks::CancelUserLaunch(launch_token);
                }
            }
            if (cb) {
                try {
                    cb(res);
                } catch (...) {
                }
            }
        }).detach();
    } catch (...) {
        if (launch_token != 0) {
            ShellHooks::CancelUserLaunch(launch_token);
        }
        s_active_launch_count.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void ProcessLauncher::LaunchUwpByAumidAsync(
    std::wstring aumid,
    std::wstring arguments,
    LaunchCallback on_complete,
    HMONITOR target_monitor) {
    LaunchRequest req{};
    req.target = std::move(aumid);
    req.arguments = std::move(arguments);
    req.kind = LaunchTargetKind::UwpApp;
    req.target_monitor = target_monitor;
    LaunchAsync(std::move(req), std::move(on_complete));
}

void ProcessLauncher::OpenUriAsync(
    std::wstring uri,
    LaunchCallback on_complete,
    HMONITOR target_monitor) {
    LaunchRequest req{};
    req.target = std::move(uri);
    req.kind = LaunchTargetKind::UriScheme;
    req.target_monitor = target_monitor;
    LaunchAsync(std::move(req), std::move(on_complete));
}

void ProcessLauncher::MountDiskImageAsync(std::wstring image_path, HWND owner_hwnd) {
    if (image_path.empty()) {
        return;
    }

    static std::atomic<ULONGLONG> s_last_mount_tick{0};
    static std::atomic<int> s_active_mount_count{0};
    if (!TryAcquireActionSlot(s_last_mount_tick, s_active_mount_count, 150ULL, 4)) {
        return;
    }

    try {
        std::thread([path = std::move(image_path), owner_hwnd]() mutable {
            struct Guard {
                ~Guard() noexcept {
                    s_active_mount_count.fetch_sub(1, std::memory_order_acq_rel);
                }
            } guard;

            ScopedComInitializer com_guard;
            const std::wstring effective = ExpandEnvStrings(path);
            const HWND effective_owner = owner_hwnd ? owner_hwnd : ::GetForegroundWindow();
            const DiskImageMountResult res =
                DriveStorageUtils::MountDiskImageSync(effective, effective_owner);
            if (auto cb = CopyDiskImageMountResultCallback(); cb) {
                try {
                    cb(res, effective);
                } catch (...) {
                }
            }
        }).detach();
    } catch (...) {
        s_active_mount_count.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void ProcessLauncher::RunAsAdminAsync(
    std::wstring file_path, std::wstring arguments, LaunchCallback on_complete) {
    LaunchRequest req{};
    req.target = std::move(file_path);
    req.arguments = std::move(arguments);
    req.run_as_admin = true;
    LaunchAsync(std::move(req), std::move(on_complete));
}

void ProcessLauncher::OpenFileLocationAsync(std::wstring file_path) {
    if (file_path.empty()) {
        return;
    }

    static std::atomic<ULONGLONG> s_last_open_loc_tick{0};
    static std::atomic<int> s_active_open_loc_count{0};
    if (!TryAcquireActionSlot(s_last_open_loc_tick, s_active_open_loc_count, 250ULL, 4)) {
        return;
    }

    try {
        std::thread([path = std::move(file_path)]() {
            ActiveCountGuard slot_guard{s_active_open_loc_count};
            const std::wstring expanded = ExpandEnvStrings(path);
            if (expanded.empty()) {
                return;
            }

            ScopedComInitializer com_init;
            std::wstring target = expanded;
            if (EndsWithCaseInsensitive(target, L".lnk")) {
                std::wstring resolved = ResolveLnkTargetInSta(target);
                if (!resolved.empty()) {
                    target = std::move(resolved);
                }
            }

            const std::wstring preferred =
                std::filesystem::path(target).make_preferred().wstring();
            PIDLIST_ABSOLUTE pidl = ::ILCreateFromPathW(preferred.c_str());
            if (pidl == nullptr && target != expanded) {
                const std::wstring fallback_pref =
                    std::filesystem::path(expanded).make_preferred().wstring();
                pidl = ::ILCreateFromPathW(fallback_pref.c_str());
            }
            if (pidl != nullptr) {
                ::AllowSetForegroundWindow(ASFW_ANY);
                ::SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
                ::ILFree(pidl);
            }
        }).detach();
    } catch (...) {
        s_active_open_loc_count.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void ProcessLauncher::OpenProgramsAndFeaturesAsync() {
    LaunchRequest req{};
    req.target = L"appwiz.cpl";
    req.kind = LaunchTargetKind::Win32App;
    LaunchAsync(std::move(req));
}

namespace {

[[nodiscard]] std::wstring NormalizePathLower(std::wstring_view raw) {
    raw = TrimWideWhitespace(raw);
    while (raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"') {
        raw.remove_prefix(1);
        raw.remove_suffix(1);
        raw = TrimWideWhitespace(raw);
    }
    if (raw.empty()) {
        return {};
    }

    std::wstring expanded = ProcessLauncher::ExpandEnvStrings(raw);
    std::wstring out;
    out.reserve(expanded.size());
    const bool is_unc = expanded.size() >= 2 &&
                        (expanded[0] == L'\\' || expanded[0] == L'/') &&
                        (expanded[1] == L'\\' || expanded[1] == L'/');
    for (wchar_t ch : expanded) {
        if (ch == L'/') {
            ch = L'\\';
        }
        if (ch == L'\\' && !out.empty() && out.back() == L'\\') {
            if (!(is_unc && out.size() == 1)) {
                continue;
            }
        }
        out.push_back(static_cast<wchar_t>(::towlower(ch)));
    }
    while (out.size() > 3 && out.back() == L'\\') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] bool IsDriveOrUncPathLower(std::wstring_view p) noexcept {
    if (p.size() >= 3 && p[0] >= L'a' && p[0] <= L'z' && p[1] == L':' && p[2] == L'\\') {
        return true;
    }
    return p.size() >= 5 && p[0] == L'\\' && p[1] == L'\\';
}

[[nodiscard]] bool IsUnderPathPrefixLower(std::wstring_view path, std::wstring_view prefix) noexcept {
    if (prefix.empty() || path.size() < prefix.size()) {
        return false;
    }
    if (path.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    return path.size() == prefix.size() || path[prefix.size()] == L'\\';
}

[[nodiscard]] const std::wstring& GetWindowsRootLower() {
    static const std::wstring s_win_root = []() {
        wchar_t buf[MAX_PATH + 1]{};
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return std::wstring(L"c:\\windows");
        }
        return NormalizePathLower(std::wstring_view(buf, len));
    }();
    return s_win_root;
}

[[nodiscard]] const std::unordered_set<std::wstring>& GetGenericContainerDirsLower() {
    static const std::unordered_set<std::wstring> s_dirs = []() {
        std::unordered_set<std::wstring> dirs;
        auto add_env = [&](const wchar_t* expr) {
            std::wstring p = NormalizePathLower(expr);
            if (!p.empty()) {
                dirs.insert(std::move(p));
            }
        };
        add_env(L"%ProgramFiles%");
        add_env(L"%ProgramFiles(x86)%");
        add_env(L"%ProgramW6432%");
        add_env(L"%CommonProgramFiles%");
        add_env(L"%CommonProgramFiles(x86)%");
        add_env(L"%CommonProgramW6432%");
        add_env(L"%ProgramFiles%\\Common Files");
        add_env(L"%ProgramFiles(x86)%\\Common Files");
        add_env(L"%ProgramData%");
        add_env(L"%ProgramData%\\Package Cache");
        add_env(L"%USERPROFILE%");
        add_env(L"%USERPROFILE%\\Desktop");
        add_env(L"%USERPROFILE%\\Downloads");
        add_env(L"%USERPROFILE%\\Documents");
        add_env(L"%LOCALAPPDATA%");
        add_env(L"%LOCALAPPDATA%\\Programs");
        add_env(L"%LOCALAPPDATA%\\Temp");
        add_env(L"%APPDATA%");
        add_env(L"%PUBLIC%");
        add_env(L"%PUBLIC%\\Desktop");
        return dirs;
    }();
    return s_dirs;
}

[[nodiscard]] bool IsSafeSpecificAppRootDir(std::wstring_view norm_dir) {
    if (!IsDriveOrUncPathLower(norm_dir)) {
        return false;
    }
    // Reject drive roots like "c:\"
    if (norm_dir.size() <= 3 && norm_dir[1] == L':') {
        return false;
    }
    // Reject anything under Windows directory
    if (IsUnderPathPrefixLower(norm_dir, GetWindowsRootLower())) {
        return false;
    }
    // Reject Package Cache staging directories
    if (norm_dir.find(L"\\package cache") != std::wstring_view::npos) {
        return false;
    }
    const auto& generic_dirs = GetGenericContainerDirsLower();
    if (generic_dirs.find(std::wstring(norm_dir)) != generic_dirs.end()) {
        return false;
    }
    return true;
}

[[nodiscard]] std::wstring ParentDirLower(std::wstring_view norm_path) {
    const size_t slash = norm_path.find_last_of(L'\\');
    if (slash == std::wstring_view::npos || slash <= 2) {
        return {};
    }
    return std::wstring(norm_path.substr(0, slash));
}

[[nodiscard]] std::wstring_view LeafNameLower(std::wstring_view norm_path) noexcept {
    const size_t slash = norm_path.find_last_of(L'\\');
    return (slash == std::wstring_view::npos) ? norm_path : norm_path.substr(slash + 1);
}

[[nodiscard]] bool IsUninstallerSubfolderName(std::wstring_view leaf) noexcept {
    return leaf == L"uninstall" || leaf == L"uninst" || leaf == L"installer" || leaf == L"setup";
}

[[nodiscard]] bool IsGenericSystemUninstallerExe(std::wstring_view leaf) noexcept {
    return leaf == L"msiexec.exe" || leaf == L"rundll32.exe" || leaf == L"cmd.exe" ||
           leaf == L"powershell.exe" || leaf == L"pwsh.exe" || leaf == L"wscript.exe" ||
           leaf == L"cscript.exe" || leaf == L"explorer.exe";
}

[[nodiscard]] std::wstring ExtractExeFromCommandLine(std::wstring_view cmd) {
    cmd = TrimWideWhitespace(cmd);
    if (cmd.empty()) {
        return {};
    }
    if (cmd.front() == L'"') {
        const size_t end_q = cmd.find(L'"', 1);
        if (end_q != std::wstring_view::npos && end_q > 1) {
            return NormalizePathLower(cmd.substr(1, end_q - 1));
        }
        return {};
    }
    std::wstring lower_cmd(cmd.size(), L'\0');
    for (size_t i = 0; i < cmd.size(); ++i) {
        lower_cmd[i] = static_cast<wchar_t>(::towlower(cmd[i]));
    }
    size_t pos = 0;
    while ((pos = lower_cmd.find(L".exe", pos)) != std::wstring::npos) {
        const size_t end = pos + 4;
        if (end == lower_cmd.size() || lower_cmd[end] == L' ' || lower_cmd[end] == L'\t' ||
            lower_cmd[end] == L',' || lower_cmd[end] == L';') {
            return NormalizePathLower(cmd.substr(0, end));
        }
        pos = end;
    }
    return {};
}

[[nodiscard]] std::wstring ExtractPathFromDisplayIcon(std::wstring_view icon_val) {
    icon_val = TrimWideWhitespace(icon_val);
    if (icon_val.empty()) {
        return {};
    }
    const size_t last_slash = icon_val.find_last_of(L"\\/");
    const size_t last_comma = icon_val.find_last_of(L',');
    if (last_comma != std::wstring_view::npos &&
        (last_slash == std::wstring_view::npos || last_comma > last_slash)) {
        std::wstring_view suffix = TrimWideWhitespace(icon_val.substr(last_comma + 1));
        if (!suffix.empty()) {
            size_t idx = (suffix.front() == L'-') ? 1 : 0;
            bool all_digits = (idx < suffix.size());
            for (; idx < suffix.size(); ++idx) {
                if (suffix[idx] < L'0' || suffix[idx] > L'9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                icon_val = icon_val.substr(0, last_comma);
            }
        }
    }
    return NormalizePathLower(icon_val);
}

[[nodiscard]] std::wstring ReadRegStringValue(HKEY key, const wchar_t* value_name) {
    DWORD type = 0;
    DWORD byte_len = 0;
    if (::RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &byte_len) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || byte_len < sizeof(wchar_t)) {
        return {};
    }
    std::wstring buf(byte_len / sizeof(wchar_t), L'\0');
    if (::RegQueryValueExW(
            key,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(buf.data()),
            &byte_len) != ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] DWORD ReadRegDwordValue(HKEY key, const wchar_t* value_name, DWORD fallback = 0) noexcept {
    DWORD type = 0;
    DWORD value = 0;
    DWORD byte_len = sizeof(value);
    if (::RegQueryValueExW(
            key,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&value),
            &byte_len) == ERROR_SUCCESS &&
        type == REG_DWORD) {
        return value;
    }
    return fallback;
}

struct PwaUninstallEntry {
    std::wstring app_id_lower;
    std::wstring exe_dir_lower;
    std::wstring profile_dir_lower;
    std::wstring command_line;
};

struct UninstallRegistrySnapshot {
    std::unordered_set<std::wstring> exact_exes;
    std::vector<std::wstring> install_root_prefixes; // normalized lowercase ending with '\'
    std::vector<PwaUninstallEntry> pwa_entries;
    std::chrono::steady_clock::time_point refreshed_at{};
    bool valid = false;
};

[[nodiscard]] std::wstring ToLowerWideCopy(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    for (wchar_t ch : sv) {
        out.push_back(static_cast<wchar_t>(::towlower(ch)));
    }
    return out;
}

[[nodiscard]] std::vector<std::wstring> SplitArgsTokens(std::wstring_view args) {
    std::vector<std::wstring> tokens;
    args = TrimWideWhitespace(args);
    if (args.empty()) {
        return tokens;
    }
    std::wstring synthetic;
    synthetic.reserve(args.size() + 2);
    synthetic.append(L"x ");
    synthetic.append(args);

    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(synthetic.c_str(), &argc);
    if (argv == nullptr) {
        return tokens;
    }
    if (argc > 1) {
        tokens.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            if (argv[i] != nullptr && argv[i][0] != L'\0') {
                tokens.emplace_back(argv[i]);
            }
        }
    }
    ::LocalFree(argv);
    return tokens;
}

[[nodiscard]] bool TryExtractPwaUninstallEntry(
    const std::wstring& cmd_str,
    PwaUninstallEntry& out) {
    const std::wstring_view trimmed = TrimWideWhitespace(cmd_str);
    if (trimmed.empty() || !ContainsCaseInsensitive(trimmed, L"--uninstall-app-id")) {
        return false;
    }

    std::wstring cmd_copy(trimmed);
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(cmd_copy.c_str(), &argc);
    if (argv == nullptr || argc <= 1) {
        if (argv != nullptr) {
            ::LocalFree(argv);
        }
        return false;
    }

    std::wstring app_id;
    std::wstring profile_dir;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view tok(argv[i] != nullptr ? argv[i] : L"");
        if (StartsWithCaseInsensitive(tok, L"--uninstall-app-id=")) {
            app_id = ToLowerWideCopy(TrimWideWhitespace(tok.substr(19)));
        } else if (EqualsCaseInsensitiveWide(tok, L"--uninstall-app-id") && i + 1 < argc &&
                   argv[i + 1] != nullptr) {
            app_id = ToLowerWideCopy(TrimWideWhitespace(argv[++i]));
        } else if (StartsWithCaseInsensitive(tok, L"--profile-directory=")) {
            profile_dir = ToLowerWideCopy(TrimWideWhitespace(tok.substr(20)));
        } else if (EqualsCaseInsensitiveWide(tok, L"--profile-directory") && i + 1 < argc &&
                   argv[i + 1] != nullptr) {
            profile_dir = ToLowerWideCopy(TrimWideWhitespace(argv[++i]));
        }
    }
    ::LocalFree(argv);

    if (app_id.empty()) {
        return false;
    }

    out.app_id_lower = std::move(app_id);
    out.exe_dir_lower = ParentDirLower(ExtractExeFromCommandLine(cmd_copy));
    out.profile_dir_lower = std::move(profile_dir);
    out.command_line = std::move(cmd_copy);
    return true;
}

[[nodiscard]] std::wstring ReadLnkArgumentsBestEffort(std::wstring_view lnk_path) {
    const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(TrimWideWhitespace(lnk_path));
    if (expanded.empty() || !EndsWithCaseInsensitive(expanded, L".lnk")) {
        return {};
    }

    const HRESULT hr_co =
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);
    if (FAILED(hr_co) && hr_co != RPC_E_CHANGED_MODE) {
        return {};
    }

    std::wstring result;
    {
        Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) &&
            shell_link) {
            Microsoft::WRL::ComPtr<IPersistFile> persist_file;
            if (SUCCEEDED(shell_link.As(&persist_file)) && persist_file &&
                SUCCEEDED(persist_file->Load(expanded.c_str(), STGM_READ))) {
                wchar_t args_buf[4096]{};
                if (SUCCEEDED(shell_link->GetArguments(
                        args_buf, static_cast<int>(std::size(args_buf)))) &&
                    args_buf[0] != L'\0') {
                    result = ProcessLauncher::ExpandEnvStrings(args_buf);
                }
            }
        }
    }

    if (need_uninit) {
        ::CoUninitialize();
    }
    return result;
}

[[nodiscard]] bool IsChromiumPwaProxyExe(std::wstring_view leaf) noexcept {
    return leaf == L"chrome_proxy.exe" || leaf == L"msedge_proxy.exe" ||
           leaf == L"brave_proxy.exe" || leaf == L"vivaldi_proxy.exe" ||
           leaf == L"opera_proxy.exe";
}

void PopulateUninstallSnapshotFromHive(
    HKEY root_hive,
    REGSAM wow_flags,
    std::unordered_set<std::wstring>& exact_exes,
    std::unordered_set<std::wstring>& root_dirs,
    std::vector<PwaUninstallEntry>& pwa_entries) {
    HKEY uninstall_key = nullptr;
    if (::RegOpenKeyExW(
            root_hive,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall",
            0,
            KEY_READ | wow_flags,
            &uninstall_key) != ERROR_SUCCESS ||
        uninstall_key == nullptr) {
        return;
    }

    auto add_dir_candidate = [&](const std::wstring& dir) {
        if (IsSafeSpecificAppRootDir(dir)) {
            root_dirs.insert(dir + L"\\");
        }
    };

    wchar_t subkey_name[256]{};
    for (DWORD idx = 0;; ++idx) {
        DWORD name_len = static_cast<DWORD>(std::size(subkey_name));
        const LONG enum_rc = ::RegEnumKeyExW(
            uninstall_key, idx, subkey_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (enum_rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (enum_rc != ERROR_SUCCESS) {
            continue;
        }

        HKEY app_key = nullptr;
        if (::RegOpenKeyExW(
                uninstall_key, subkey_name, 0, KEY_READ | wow_flags, &app_key) != ERROR_SUCCESS ||
            app_key == nullptr) {
            continue;
        }

        const bool is_system_component = (ReadRegDwordValue(app_key, L"SystemComponent", 0) != 0);
        const bool is_no_remove = (ReadRegDwordValue(app_key, L"NoRemove", 0) != 0);
        const bool is_windows_installer = (ReadRegDwordValue(app_key, L"WindowsInstaller", 0) != 0);
        const std::wstring parent_key_name = ReadRegStringValue(app_key, L"ParentKeyName");
        const std::wstring display_name = ReadRegStringValue(app_key, L"DisplayName");
        const std::wstring uninstall_str = ReadRegStringValue(app_key, L"UninstallString");
        const std::wstring quiet_uninstall_str = ReadRegStringValue(app_key, L"QuietUninstallString");

        const bool is_visible_entry =
            !is_system_component && !is_no_remove && parent_key_name.empty() &&
            !display_name.empty() &&
            (!uninstall_str.empty() || !quiet_uninstall_str.empty() || is_windows_installer);

        if (is_visible_entry) {
            // 1. InstallLocation
            const std::wstring install_loc =
                NormalizePathLower(ReadRegStringValue(app_key, L"InstallLocation"));
            add_dir_candidate(install_loc);

            // 2. DisplayIcon
            const std::wstring icon_path =
                ExtractPathFromDisplayIcon(ReadRegStringValue(app_key, L"DisplayIcon"));
            if (IsDriveOrUncPathLower(icon_path) &&
                !IsUnderPathPrefixLower(icon_path, GetWindowsRootLower()) &&
                icon_path.find(L"\\package cache") == std::wstring::npos) {
                if (icon_path.size() > 4 && icon_path.ends_with(L".exe")) {
                    exact_exes.insert(icon_path);
                }
                const std::wstring icon_dir = ParentDirLower(icon_path);
                add_dir_candidate(icon_dir);
                if (IsUninstallerSubfolderName(LeafNameLower(icon_dir))) {
                    add_dir_candidate(ParentDirLower(icon_dir));
                }
            }

            // 3. UninstallString / QuietUninstallString executable directory
            auto process_uninst_cmd = [&](const std::wstring& cmd_str) {
                const std::wstring uninst_exe = ExtractExeFromCommandLine(cmd_str);
                if (!IsDriveOrUncPathLower(uninst_exe) ||
                    !uninst_exe.ends_with(L".exe") ||
                    IsUnderPathPrefixLower(uninst_exe, GetWindowsRootLower()) ||
                    uninst_exe.find(L"\\package cache") != std::wstring::npos ||
                    IsGenericSystemUninstallerExe(LeafNameLower(uninst_exe))) {
                    return;
                }
                const std::wstring uninst_dir = ParentDirLower(uninst_exe);
                add_dir_candidate(uninst_dir);
                if (IsUninstallerSubfolderName(LeafNameLower(uninst_dir))) {
                    add_dir_candidate(ParentDirLower(uninst_dir));
                }
            };
            process_uninst_cmd(uninstall_str);
            process_uninst_cmd(quiet_uninstall_str);

            // 4. Chromium-family PWA independent uninstall commands (--uninstall-app-id=...)
            PwaUninstallEntry pwa_entry{};
            if (TryExtractPwaUninstallEntry(uninstall_str, pwa_entry) ||
                TryExtractPwaUninstallEntry(quiet_uninstall_str, pwa_entry)) {
                pwa_entries.push_back(std::move(pwa_entry));
            }
        }

        ::RegCloseKey(app_key);
    }

    ::RegCloseKey(uninstall_key);
}

[[nodiscard]] bool IsProtectedSystemUwpPrefix(std::wstring_view aumid) noexcept {
    static constexpr std::wstring_view kProtectedPrefixes[] = {
        L"windows.immersivecontrolpanel_",
        L"Microsoft.WindowsStore_",
        L"Microsoft.SecHealthUI_",
        L"Microsoft.DesktopAppInstaller_",
        L"Microsoft.Windows.ShellExperienceHost_",
        L"Microsoft.Windows.StartMenuExperienceHost_",
        L"Microsoft.Windows.Search_",
        L"Microsoft.Windows.CloudExperienceHost_",
        L"Microsoft.Windows.ParentalControls_",
        L"Microsoft.AccountsControl_",
        L"Microsoft.BioEnrollment_",
        L"Microsoft.CredDialogHost_",
        L"Microsoft.LockApp_",
        L"Microsoft.Win32WebViewHost_",
        L"MicrosoftWindows.Client.",
        L"Windows.PrintDialog_",
        L"Windows.CBSPreview_",
    };
    for (std::wstring_view prefix : kProtectedPrefixes) {
        if (StartsWithCaseInsensitive(aumid, prefix)) {
            return true;
        }
    }
    return false;
}

} // namespace

Win32UninstallInfo ProcessLauncher::ResolveWin32AppUninstall(
    std::wstring_view exe_path,
    std::wstring_view source_path,
    std::wstring_view launch_args) {
    Win32UninstallInfo result{};

    const std::wstring norm_exe = NormalizePathLower(exe_path);
    if (!IsDriveOrUncPathLower(norm_exe) ||
        norm_exe.size() <= 4 || !norm_exe.ends_with(L".exe") ||
        IsUnderPathPrefixLower(norm_exe, GetWindowsRootLower())) {
        return result;
    }

    std::wstring effective_args(TrimWideWhitespace(launch_args));
    if (effective_args.empty() && !source_path.empty()) {
        effective_args = ReadLnkArgumentsBestEffort(source_path);
    }

    std::wstring pwa_app_id_lower;
    std::wstring pwa_profile_dir_lower;
    bool has_app_url_flag = false;

    if (!effective_args.empty()) {
        const auto tokens = SplitArgsTokens(effective_args);
        for (size_t i = 0; i < tokens.size(); ++i) {
            const std::wstring_view tok = tokens[i];
            // Firefox Taskbar Tabs ("Firefox Web Apps") do not register in Windows Uninstall
            // and must not inherit Mozilla Firefox's Control Panel uninstall entry.
            if (EqualsCaseInsensitiveWide(tok, L"-taskbar-tab") ||
                EqualsCaseInsensitiveWide(tok, L"--taskbar-tab") ||
                StartsWithCaseInsensitive(tok, L"-taskbar-tab=") ||
                StartsWithCaseInsensitive(tok, L"--taskbar-tab=")) {
                return result;
            }
            if (StartsWithCaseInsensitive(tok, L"--app-id=")) {
                pwa_app_id_lower = ToLowerWideCopy(TrimWideWhitespace(tok.substr(9)));
            } else if (EqualsCaseInsensitiveWide(tok, L"--app-id") && i + 1 < tokens.size()) {
                pwa_app_id_lower = ToLowerWideCopy(TrimWideWhitespace(tokens[++i]));
            } else if (StartsWithCaseInsensitive(tok, L"--profile-directory=")) {
                pwa_profile_dir_lower = ToLowerWideCopy(TrimWideWhitespace(tok.substr(20)));
            } else if (EqualsCaseInsensitiveWide(tok, L"--profile-directory") &&
                       i + 1 < tokens.size()) {
                pwa_profile_dir_lower = ToLowerWideCopy(TrimWideWhitespace(tokens[++i]));
            } else if (StartsWithCaseInsensitive(tok, L"--app=") ||
                       EqualsCaseInsensitiveWide(tok, L"--app")) {
                has_app_url_flag = true;
            }
        }
    }

    const std::wstring_view exe_leaf = LeafNameLower(norm_exe);
    const bool is_pwa_proxy = IsChromiumPwaProxyExe(exe_leaf);

    if (pwa_app_id_lower.empty() && (has_app_url_flag || is_pwa_proxy)) {
        return result;
    }

    static std::mutex s_cache_mutex;
    static UninstallRegistrySnapshot s_snapshot;
    constexpr auto kCacheTtl = std::chrono::seconds(15);

    std::lock_guard<std::mutex> lock(s_cache_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (!s_snapshot.valid || (now - s_snapshot.refreshed_at) >= kCacheTtl) {
        std::unordered_set<std::wstring> exact_exes;
        std::unordered_set<std::wstring> root_dirs;
        std::vector<PwaUninstallEntry> pwa_entries;
        PopulateUninstallSnapshotFromHive(
            HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, exact_exes, root_dirs, pwa_entries);
        PopulateUninstallSnapshotFromHive(
            HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, exact_exes, root_dirs, pwa_entries);
        PopulateUninstallSnapshotFromHive(
            HKEY_CURRENT_USER, KEY_WOW64_64KEY, exact_exes, root_dirs, pwa_entries);
        PopulateUninstallSnapshotFromHive(
            HKEY_CURRENT_USER, KEY_WOW64_32KEY, exact_exes, root_dirs, pwa_entries);

        s_snapshot.exact_exes = std::move(exact_exes);
        s_snapshot.install_root_prefixes.assign(root_dirs.begin(), root_dirs.end());
        s_snapshot.pwa_entries = std::move(pwa_entries);
        s_snapshot.refreshed_at = now;
        s_snapshot.valid = true;
    }

    if (!pwa_app_id_lower.empty()) {
        const std::wstring target_dir = ParentDirLower(norm_exe);
        const PwaUninstallEntry* best_match = nullptr;
        int best_score = -1;
        for (const auto& entry : s_snapshot.pwa_entries) {
            if (entry.app_id_lower != pwa_app_id_lower) {
                continue;
            }
            int score = 0;
            if (!target_dir.empty() && entry.exe_dir_lower == target_dir) {
                score += 2;
            }
            if (!pwa_profile_dir_lower.empty() &&
                entry.profile_dir_lower == pwa_profile_dir_lower) {
                score += 1;
            }
            if (score > best_score) {
                best_score = score;
                best_match = &entry;
            }
        }
        if (best_match != nullptr && !best_match->command_line.empty()) {
            result.action = Win32UninstallAction::DirectCommand;
            result.uninstall_command = best_match->command_line;
        }
        return result;
    }

    if (s_snapshot.exact_exes.find(norm_exe) != s_snapshot.exact_exes.end()) {
        result.action = Win32UninstallAction::ControlPanel;
        return result;
    }
    for (const auto& root_prefix : s_snapshot.install_root_prefixes) {
        if (norm_exe.size() > root_prefix.size() &&
            norm_exe.compare(0, root_prefix.size(), root_prefix) == 0) {
            result.action = Win32UninstallAction::ControlPanel;
            return result;
        }
    }
    return result;
}

bool ProcessLauncher::IsWin32AppUninstallable(std::wstring_view exe_path) {
    return ResolveWin32AppUninstall(exe_path).action != Win32UninstallAction::None;
}

void ProcessLauncher::RunWin32UninstallCommandAsync(
    std::wstring command_line,
    std::function<void()> on_complete) {
    const std::wstring expanded =
        ExpandEnvStrings(TrimWideWhitespace(command_line));
    if (expanded.empty()) {
        return;
    }

    try {
        std::thread([cmd = expanded, cb = std::move(on_complete)]() mutable {
            std::wstring mutable_cmd = cmd;
            mutable_cmd.push_back(L'\0');

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};

            ::AllowSetForegroundWindow(ASFW_ANY);
            if (::CreateProcessW(
                    nullptr,
                    mutable_cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_DEFAULT_ERROR_MODE,
                    nullptr,
                    nullptr,
                    &si,
                    &pi) != FALSE) {
                if (pi.hThread != nullptr) {
                    ::CloseHandle(pi.hThread);
                }
                if (pi.hProcess != nullptr) {
                    constexpr DWORD kMaxWaitMs = 5u * 60u * 1000u;
                    (void)::WaitForSingleObject(pi.hProcess, kMaxWaitMs);
                    ::CloseHandle(pi.hProcess);
                }
                if (cb) {
                    cb();
                }
            }
        }).detach();
    } catch (...) {
    }
}

bool ProcessLauncher::IsUwpAppUninstallable(std::wstring_view aumid) {
    aumid = TrimWideWhitespace(aumid);
    if (aumid.empty() || IsProtectedSystemUwpPrefix(aumid)) {
        return false;
    }

    const size_t bang = aumid.find(L'!');
    if (bang == std::wstring_view::npos || bang == 0) {
        return false;
    }
    const std::wstring family_name(aumid.substr(0, bang));

    UINT32 count = 0;
    UINT32 buffer_len = 0;
    const LONG probe_rc =
        ::GetPackagesByPackageFamily(family_name.c_str(), &count, nullptr, &buffer_len, nullptr);
    if (probe_rc == ERROR_SUCCESS && count == 0) {
        return false;
    }
    if (probe_rc != ERROR_INSUFFICIENT_BUFFER || count == 0 || buffer_len == 0) {
        return false;
    }

    std::vector<PWSTR> full_names(count, nullptr);
    std::vector<wchar_t> name_buf(buffer_len, L'\0');
    const LONG rc = ::GetPackagesByPackageFamily(
        family_name.c_str(), &count, full_names.data(), &buffer_len, name_buf.data());
    if (rc != ERROR_SUCCESS || count == 0) {
        return false;
    }

    const std::wstring& win_root = GetWindowsRootLower();
    bool has_removable_package = false;
    for (UINT32 i = 0; i < count; ++i) {
        if (full_names[i] == nullptr) {
            continue;
        }
        UINT32 path_len = 0;
        const LONG path_probe = ::GetPackagePathByFullName(full_names[i], &path_len, nullptr);
        if (path_probe != ERROR_INSUFFICIENT_BUFFER || path_len == 0) {
            continue;
        }
        std::wstring pkg_path(path_len, L'\0');
        if (::GetPackagePathByFullName(full_names[i], &path_len, pkg_path.data()) != ERROR_SUCCESS) {
            continue;
        }
        while (!pkg_path.empty() && pkg_path.back() == L'\0') {
            pkg_path.pop_back();
        }
        const std::wstring norm_pkg_path = NormalizePathLower(pkg_path);
        if (!norm_pkg_path.empty() && !IsUnderPathPrefixLower(norm_pkg_path, win_root)) {
            has_removable_package = true;
            break;
        }
    }
    return has_removable_package;
}

void ProcessLauncher::UninstallUwpByAumidAsync(
    std::wstring aumid, std::function<void()> on_complete) {
    if (aumid.empty()) {
        return;
    }

    static std::atomic<bool> s_is_uninstalling{false};
    bool expected = false;
    if (!s_is_uninstalling.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }

    try {
        std::thread([id = std::move(aumid), cb = std::move(on_complete)]() {
            AtomicBoolGuard uninstall_guard{s_is_uninstalling};
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            bool uninstalled = false;

            try {
                winrt::Windows::Management::Deployment::PackageManager pkg_manager;
                const size_t bang = id.find(L'!');
                if (bang != std::wstring::npos && bang > 0) {
                    const std::wstring family_name = id.substr(0, bang);
                    auto packages = pkg_manager.FindPackagesForUser(L"", family_name);
                    for (auto const& package : packages) {
                        if (package.IsFramework() || package.IsResourcePackage()) {
                            continue;
                        }
                        auto op = pkg_manager.RemovePackageAsync(package.Id().FullName());
                        op.get();
                        if (op.Status() == winrt::Windows::Foundation::AsyncStatus::Completed) {
                            uninstalled = true;
                            break;
                        }
                    }
                }

                if (!uninstalled && bang == std::wstring::npos) {
                    auto packages = pkg_manager.FindPackagesForUser(L"");
                    for (auto const& package : packages) {
                        if (package.IsFramework() || package.IsResourcePackage()) {
                            continue;
                        }
                        bool matched = false;
                        try {
                            auto entries = package.GetAppListEntriesAsync().get();
                            for (auto const& entry : entries) {
                                if (entry && entry.AppUserModelId() == id) {
                                    matched = true;
                                    break;
                                }
                            }
                        } catch (...) {
                        }

                        if (matched) {
                            auto op = pkg_manager.RemovePackageAsync(package.Id().FullName());
                            op.get();
                            if (op.Status() == winrt::Windows::Foundation::AsyncStatus::Completed) {
                                uninstalled = true;
                            }
                            break;
                        }
                    }
                }
            } catch (...) {
            }

            if (uninstalled) {
                if (cb) {
                    try {
                        cb();
                    } catch (...) {
                    }
                }
            }

            winrt::clear_factory_cache();
            ::CoFreeUnusedLibrariesEx(0, 0);
            winrt::uninit_apartment();
        }).detach();
    } catch (...) {
        s_is_uninstalling.store(false, std::memory_order_release);
    }
}

DetachedLaunchStatus ProcessLauncher::ExecuteDetachedShellExecute(
    const wchar_t* verb,
    const wchar_t* file,
    const wchar_t* params,
    const wchar_t* working_dir,
    const wchar_t* prog_id_class,
    ULONG f_mask,
    int show_cmd,
    HMONITOR target_monitor,
    uint32_t& out_pid,
    DWORD& out_err,
    bool allow_foreground) noexcept {
    namespace dl = liteshell::detached_launch;
    out_pid = 0;
    out_err = ERROR_SUCCESS;

    if (file == nullptr || file[0] == L'\0') {
        out_err = ERROR_INVALID_PARAMETER;
        return DetachedLaunchStatus::TargetFailed;
    }

    const std::wstring_view verb_sv =
        (verb != nullptr) ? std::wstring_view(verb) : std::wstring_view{};
    const std::wstring_view file_sv(file);
    const std::wstring_view params_sv =
        (params != nullptr) ? std::wstring_view(params) : std::wstring_view{};
    const std::wstring_view dir_sv =
        (working_dir != nullptr) ? std::wstring_view(working_dir) : std::wstring_view{};
    const std::wstring_view cls_sv =
        (prog_id_class != nullptr) ? std::wstring_view(prog_id_class) : std::wstring_view{};

    dl::RequestHeader header{};
    header.magic = dl::kProtocolMagic;
    header.op = static_cast<uint32_t>(dl::Op::ShellExecute);
    header.f_mask = static_cast<uint32_t>(f_mask);
    header.show_cmd = static_cast<int32_t>(show_cmd);
    header.verb_chars = static_cast<uint32_t>(verb_sv.size());
    header.file_chars = static_cast<uint32_t>(file_sv.size());
    header.params_chars = static_cast<uint32_t>(params_sv.size());
    header.dir_chars = static_cast<uint32_t>(dir_sv.size());
    header.class_chars = static_cast<uint32_t>(cls_sv.size());
    if (allow_foreground && ShowCmdAllowsForeground(show_cmd)) {
        header.flags |= dl::kFlagAllowForeground;
    }

    if (target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            header.flags |= dl::kFlagHasMonitorPoint;
            header.monitor_x = mi.rcMonitor.left + (mi.rcMonitor.right - mi.rcMonitor.left) / 2;
            header.monitor_y = mi.rcMonitor.top + (mi.rcMonitor.bottom - mi.rcMonitor.top) / 2;
        }
    }

    return InvokeDetachedTrampoline(
        header, verb_sv, file_sv, params_sv, dir_sv, cls_sv, out_pid, out_err);
}

DetachedLaunchStatus ProcessLauncher::ExecuteDetachedCommandLine(
    const std::wstring& cmd_line,
    const std::wstring& working_dir,
    int show_cmd,
    uint32_t& out_pid,
    DWORD& out_err,
    bool allow_foreground) noexcept {
    namespace dl = liteshell::detached_launch;
    out_pid = 0;
    out_err = ERROR_SUCCESS;

    if (cmd_line.empty()) {
        out_err = ERROR_INVALID_PARAMETER;
        return DetachedLaunchStatus::TargetFailed;
    }

    dl::RequestHeader header{};
    header.magic = dl::kProtocolMagic;
    header.op = static_cast<uint32_t>(dl::Op::CreateProcessCmd);
    header.show_cmd = static_cast<int32_t>(show_cmd);
    header.file_chars = static_cast<uint32_t>(cmd_line.size());
    header.dir_chars = static_cast<uint32_t>(working_dir.size());
    if (allow_foreground && ShowCmdAllowsForeground(show_cmd)) {
        header.flags |= dl::kFlagAllowForeground;
    }

    return InvokeDetachedTrampoline(
        header, {}, cmd_line, {}, working_dir, {}, out_pid, out_err);
}

} // namespace liteshell::os
