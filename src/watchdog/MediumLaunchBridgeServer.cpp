#include "watchdog/MediumLaunchBridgeServer.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/Logger.h"
#include "common/MediumLaunchBridgeProtocol.h"
#include "watchdog/ShellInstaller.h"

namespace liteshell::watchdog {

namespace {

inline constexpr int kMaxConcurrentLaunches = 16;

// Inline PROPERTYKEY definitions (zero propsys.lib / uuid.lib linkage).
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

constexpr GUID kClsidNull = {
    0x00000000, 0x0000, 0x0000, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}};

[[nodiscard]] constexpr PROPERTYKEY MapSortFieldToPkey(uint8_t sort_field) noexcept {
    switch (sort_field) {
        case 1: return kPkeySize;
        case 2: return kPkeyItemTypeText;
        case 3: return kPkeyDateModified;
        case 4: return kPkeyDateCreated;
        case 0:
        default: return kPkeyItemNameDisplay;
    }
}

struct DynamicLaunchApis {
    using FnCoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
    using FnCoUninitialize = void(WINAPI*)();
    using FnCoTaskMemFree = void(WINAPI*)(LPVOID);
    using FnShellExecuteExW = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);
    using FnSHParseDisplayName = HRESULT(WINAPI*)(PCWSTR, IBindCtx*, PIDLIST_ABSOLUTE*, SFGAOF, SFGAOF*);
    using FnSHBindToObject = HRESULT(WINAPI*)(IShellFolder*, PCUIDLIST_RELATIVE, IBindCtx*, REFIID, void**);
    using FnSHCreateItemFromIDList = HRESULT(WINAPI*)(PCIDLIST_ABSOLUTE, REFIID, void**);
    // Note: ILCloneFull is an inline header wrapper in shlobj_core.h; shell32.dll exports "ILClone".
    using FnILClone = PIDLIST_ABSOLUTE(WINAPI*)(PCUIDLIST_ABSOLUTE);

    HMODULE hole32{nullptr};
    HMODULE hshell32{nullptr};
    FnCoInitializeEx co_init{nullptr};
    FnCoUninitialize co_uninit{nullptr};
    FnCoTaskMemFree co_task_mem_free{nullptr};
    FnShellExecuteExW shell_execute_ex{nullptr};
    FnSHParseDisplayName sh_parse_display_name{nullptr};
    FnSHBindToObject sh_bind_to_object{nullptr};
    FnSHCreateItemFromIDList sh_create_item_from_idlist{nullptr};
    FnILClone il_clone{nullptr};

    bool Load() noexcept {
        hole32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hshell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (hole32 != nullptr) {
            co_init = reinterpret_cast<FnCoInitializeEx>(::GetProcAddress(hole32, "CoInitializeEx"));
            co_uninit = reinterpret_cast<FnCoUninitialize>(::GetProcAddress(hole32, "CoUninitialize"));
            co_task_mem_free = reinterpret_cast<FnCoTaskMemFree>(::GetProcAddress(hole32, "CoTaskMemFree"));
        }
        if (hshell32 != nullptr) {
            shell_execute_ex = reinterpret_cast<FnShellExecuteExW>(::GetProcAddress(hshell32, "ShellExecuteExW"));
            sh_parse_display_name = reinterpret_cast<FnSHParseDisplayName>(::GetProcAddress(hshell32, "SHParseDisplayName"));
            sh_bind_to_object = reinterpret_cast<FnSHBindToObject>(::GetProcAddress(hshell32, "SHBindToObject"));
            sh_create_item_from_idlist = reinterpret_cast<FnSHCreateItemFromIDList>(::GetProcAddress(hshell32, "SHCreateItemFromIDList"));
            il_clone = reinterpret_cast<FnILClone>(::GetProcAddress(hshell32, "ILClone"));
        }
        return shell_execute_ex != nullptr;
    }

    void Unload() noexcept {
        if (hshell32 != nullptr) {
            ::FreeLibrary(hshell32);
            hshell32 = nullptr;
        }
        if (hole32 != nullptr) {
            ::FreeLibrary(hole32);
            hole32 = nullptr;
        }
    }
};

struct DynamicFolderViewApis {
    DynamicLaunchApis::FnCoTaskMemFree co_task_mem_free{nullptr};
    DynamicLaunchApis::FnSHBindToObject sh_bind_to_object{nullptr};
    DynamicLaunchApis::FnSHCreateItemFromIDList sh_create_item_from_idlist{nullptr};
    DynamicLaunchApis::FnILClone il_clone{nullptr};
};

// Process-lifetime cached APIs for persistent Watchdog in-proc launches so ole32.dll/shell32.dll
// are never FreeLibrary'd while windows.storage.dll COM brokers or concurrent workers use them.
[[nodiscard]] const DynamicLaunchApis& GetPersistentLaunchApis() noexcept {
    static const DynamicLaunchApis s_apis = []() noexcept {
        DynamicLaunchApis apis{};
        (void)apis.Load();
        return apis;
    }();
    return s_apis;
}

// Minimal dynamic-API IFolderView2 site so UWP photo/media viewers retain Next/Previous navigation
// when launched through Medium-IL Watchdog.
class DynamicFolderViewStub final
    : public IFolderView2,
      public IPersistIDList,
      public IColumnManager {
public:
    DynamicFolderViewStub(
        DynamicFolderViewApis apis,
        PIDLIST_ABSOLUTE folder_pidl,
        PROPERTYKEY sort_key,
        bool sort_ascending) noexcept
        : apis_(apis),
          folder_pidl_(folder_pidl),
          sort_key_(sort_key),
          sort_dir_(sort_ascending ? SORT_ASCENDING : SORT_DESCENDING) {}

    ~DynamicFolderViewStub() noexcept {
        if (folder_pidl_ != nullptr && apis_.co_task_mem_free != nullptr) {
            apis_.co_task_mem_free(folder_pidl_);
            folder_pidl_ = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IFolderView) || riid == __uuidof(IFolderView2)) {
            *ppv = static_cast<IFolderView2*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IPersist) || riid == __uuidof(IPersistIDList)) {
            *ppv = static_cast<IPersistIDList*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == __uuidof(IColumnManager)) {
            *ppv = static_cast<IColumnManager*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_count_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG next = ::InterlockedDecrement(&ref_count_);
        if (next == 0) delete this;
        return next;
    }

    // IPersist / IPersistIDList
    STDMETHODIMP GetClassID(CLSID* pClassID) noexcept override {
        if (pClassID == nullptr) return E_POINTER;
        *pClassID = kClsidNull;
        return S_OK;
    }
    STDMETHODIMP SetIDList(PCIDLIST_ABSOLUTE) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetIDList(PIDLIST_ABSOLUTE* ppidl) noexcept override {
        if (ppidl == nullptr) return E_POINTER;
        *ppidl = (folder_pidl_ != nullptr && apis_.il_clone != nullptr)
            ? apis_.il_clone(folder_pidl_)
            : nullptr;
        return (*ppidl != nullptr) ? S_OK : E_FAIL;
    }

    // IColumnManager
    STDMETHODIMP SetColumnInfo(REFPROPERTYKEY, const CM_COLUMNINFO*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetColumnInfo(REFPROPERTYKEY, CM_COLUMNINFO* pcmci) noexcept override {
        if (pcmci == nullptr) return E_POINTER;
        if ((pcmci->dwMask & CM_MASK_STATE) != 0) pcmci->dwState = CM_STATE_VISIBLE;
        if ((pcmci->dwMask & CM_MASK_WIDTH) != 0) pcmci->uWidth = 200;
        if ((pcmci->dwMask & CM_MASK_DEFAULTWIDTH) != 0) pcmci->uDefaultWidth = 200;
        if ((pcmci->dwMask & CM_MASK_IDEALWIDTH) != 0) pcmci->uIdealWidth = 200;
        if ((pcmci->dwMask & CM_MASK_NAME) != 0) ::wcsncpy_s(pcmci->wszName, L"Name", _TRUNCATE);
        return S_OK;
    }
    STDMETHODIMP GetColumnCount(CM_ENUM_FLAGS, UINT* puCount) noexcept override {
        if (puCount == nullptr) return E_POINTER;
        *puCount = (sort_key_.pid != kPkeyItemNameDisplay.pid) ? 2u : 1u;
        return S_OK;
    }
    STDMETHODIMP GetColumns(CM_ENUM_FLAGS, PROPERTYKEY* rgkeyOrder, UINT cColumns) noexcept override {
        if (rgkeyOrder == nullptr || cColumns == 0) return E_INVALIDARG;
        rgkeyOrder[0] = kPkeyItemNameDisplay;
        if (cColumns >= 2 && sort_key_.pid != kPkeyItemNameDisplay.pid) {
            rgkeyOrder[1] = sort_key_;
        }
        return S_OK;
    }
    STDMETHODIMP SetColumns(const PROPERTYKEY*, UINT) noexcept override { return E_NOTIMPL; }

    // IFolderView
    STDMETHODIMP GetCurrentViewMode(UINT* pViewMode) noexcept override {
        if (pViewMode == nullptr) return E_POINTER;
        *pViewMode = FVM_DETAILS;
        return S_OK;
    }
    STDMETHODIMP SetCurrentViewMode(UINT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetFolder(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (folder_pidl_ == nullptr) return E_FAIL;
        if (riid == __uuidof(IPersistFolder2) || riid == __uuidof(IShellFolder) || riid == __uuidof(IShellFolder2)) {
            return (apis_.sh_bind_to_object != nullptr)
                ? apis_.sh_bind_to_object(nullptr, folder_pidl_, nullptr, riid, ppv)
                : E_NOTIMPL;
        }
        return (apis_.sh_create_item_from_idlist != nullptr)
            ? apis_.sh_create_item_from_idlist(folder_pidl_, riid, ppv)
            : E_NOTIMPL;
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
        if (rgSortColumns == nullptr || cColumns < 1) return E_INVALIDARG;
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
        if (piItem == nullptr) return E_POINTER;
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
    DynamicFolderViewApis apis_{};
    volatile ULONG ref_count_{1};
    PIDLIST_ABSOLUTE folder_pidl_{nullptr};
    PROPERTYKEY sort_key_{kPkeyItemNameDisplay};
    int sort_dir_{SORT_ASCENDING};
};

class DynamicFolderSite final : public IServiceProvider {
public:
    explicit DynamicFolderSite(DynamicFolderViewStub* view) noexcept : view_(view) {
        if (view_ != nullptr) view_->AddRef();
    }
    ~DynamicFolderSite() noexcept {
        if (view_ != nullptr) {
            view_->Release();
            view_ = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IServiceProvider)) {
            *ppv = static_cast<IServiceProvider*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_count_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG next = ::InterlockedDecrement(&ref_count_);
        if (next == 0) delete this;
        return next;
    }
    STDMETHODIMP QueryService(REFGUID guidService, REFIID riid, void** ppv) noexcept override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (view_ != nullptr &&
            (guidService == __uuidof(IFolderView) || guidService == __uuidof(IFolderView2))) {
            return view_->QueryInterface(riid, ppv);
        }
        return E_NOINTERFACE;
    }

private:
    volatile ULONG ref_count_{1};
    DynamicFolderViewStub* view_{nullptr};
};

[[nodiscard]] IUnknown* TryCreateDynamicFolderSite(
    const DynamicLaunchApis& apis,
    const std::wstring& file_path,
    uint8_t sort_field,
    bool sort_ascending) noexcept {
    if (apis.sh_parse_display_name == nullptr ||
        apis.co_task_mem_free == nullptr ||
        apis.il_clone == nullptr) {
        return nullptr;
    }
    try {
        std::wstring clean = file_path;
        if (clean.starts_with(L"\\\\?\\UNC\\")) {
            clean = L"\\\\" + clean.substr(8);
        } else if (clean.starts_with(L"\\\\?\\")) {
            clean = clean.substr(4);
        }
        const std::filesystem::path parent = std::filesystem::path(clean).parent_path();
        if (parent.empty()) {
            return nullptr;
        }
        const std::wstring parent_str = parent.wstring();
        const DWORD attrs = ::GetFileAttributesW(parent_str.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return nullptr;
        }
        PIDLIST_ABSOLUTE folder_pidl = nullptr;
        if (FAILED(apis.sh_parse_display_name(parent_str.c_str(), nullptr, &folder_pidl, 0, nullptr)) ||
            folder_pidl == nullptr) {
            return nullptr;
        }
        DynamicFolderViewApis view_apis{};
        view_apis.co_task_mem_free = apis.co_task_mem_free;
        view_apis.sh_bind_to_object = apis.sh_bind_to_object;
        view_apis.sh_create_item_from_idlist = apis.sh_create_item_from_idlist;
        view_apis.il_clone = apis.il_clone;
        auto* view = new (std::nothrow) DynamicFolderViewStub(
            view_apis, folder_pidl, MapSortFieldToPkey(sort_field), sort_ascending);
        if (view == nullptr) {
            apis.co_task_mem_free(folder_pidl);
            return nullptr;
        }
        auto* site = new (std::nothrow) DynamicFolderSite(view);
        view->Release();
        return site;
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] bool ReadAllPipeSync(HANDLE pipe, HANDLE io_ev, void* buf, DWORD bytes) noexcept {
    auto* ptr = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        (void)::ResetEvent(io_ev);
        OVERLAPPED ov{};
        ov.hEvent = io_ev;
        DWORD chunk = 0;
        if (::ReadFile(pipe, ptr + total, bytes - total, &chunk, &ov) == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            if (::WaitForSingleObject(io_ev, 5000) != WAIT_OBJECT_0) {
                (void)::CancelIoEx(pipe, &ov);
                return false;
            }
            if (::GetOverlappedResult(pipe, &ov, &chunk, FALSE) == FALSE) {
                return false;
            }
        }
        if (chunk == 0) {
            return false;
        }
        total += chunk;
    }
    return true;
}

[[nodiscard]] bool WriteAllPipeSync(HANDLE pipe, HANDLE io_ev, const void* buf, DWORD bytes) noexcept {
    const auto* ptr = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        (void)::ResetEvent(io_ev);
        OVERLAPPED ov{};
        ov.hEvent = io_ev;
        DWORD chunk = 0;
        if (::WriteFile(pipe, ptr + total, bytes - total, &chunk, &ov) == FALSE) {
            if (::GetLastError() != ERROR_IO_PENDING) {
                return false;
            }
            if (::WaitForSingleObject(io_ev, 5000) != WAIT_OBJECT_0) {
                (void)::CancelIoEx(pipe, &ov);
                return false;
            }
            if (::GetOverlappedResult(pipe, &ov, &chunk, FALSE) == FALSE) {
                return false;
            }
        }
        if (chunk == 0) {
            return false;
        }
        total += chunk;
    }
    return true;
}

bool ReadAllHandleSync(HANDLE h, void* buf, DWORD size) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    auto* dst = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < size) {
        DWORD got = 0;
        if (::ReadFile(h, dst + total, size - total, &got, nullptr) == FALSE || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

bool WriteAllHandleSync(HANDLE h, const void* buf, DWORD size) noexcept {
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const auto* src = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < size) {
        DWORD written = 0;
        if (::WriteFile(h, src + total, size - total, &written, nullptr) == FALSE || written == 0) {
            return false;
        }
        total += written;
    }
    return true;
}

void PumpStaMessagesForMs(uint32_t duration_ms) noexcept {
    const ULONGLONG deadline = ::GetTickCount64() + duration_ms;
    for (;;) {
        MSG msg{};
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
            if (msg.message == WM_QUIT) {
                return;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        const ULONGLONG now = ::GetTickCount64();
        if (now >= deadline) {
            break;
        }
        const DWORD rem = static_cast<DWORD>(deadline - now);
        (void)::MsgWaitForMultipleObjectsEx(0, nullptr, rem, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
}

struct LaunchExecutionContext {
    DynamicLaunchApis owned_apis{};
    const DynamicLaunchApis* apis{nullptr};
    HRESULT co_hr{E_FAIL};
    IUnknown* folder_site{nullptr};
    uint32_t com_grace_ms{0};

    void Cleanup() noexcept {
        if (folder_site != nullptr) {
            folder_site->Release();
            folder_site = nullptr;
        }
        if (SUCCEEDED(co_hr) && apis != nullptr && apis->co_uninit != nullptr) {
            apis->co_uninit();
            co_hr = E_FAIL;
        }
        apis = nullptr;
        owned_apis.Unload();
    }
};

void ExecuteLaunchPayload(
    const liteshell::launch_bridge::LaunchBridgeRequestHeader& hdr,
    const std::vector<wchar_t>& blob,
    liteshell::launch_bridge::LaunchBridgeResponse& resp,
    LaunchExecutionContext& exec_ctx,
    bool persistent_process) noexcept {
    using namespace liteshell::launch_bridge;

    size_t pos = 0;
    auto slice_str = [&](uint32_t count) -> std::wstring {
        if (count == 0 || pos + count > blob.size()) return {};
        std::wstring s(blob.data() + pos, count);
        pos += count;
        return s;
    };
    const std::wstring verb = slice_str(hdr.verb_chars);
    const std::wstring file = slice_str(hdr.file_chars);
    const std::wstring params = slice_str(hdr.params_chars);
    const std::wstring dir = slice_str(hdr.dir_chars);
    const std::wstring cls = slice_str(hdr.class_chars);

    if (hdr.op == static_cast<uint32_t>(LaunchBridgeOp::ShellExecute)) {
        const DynamicLaunchApis* apis = nullptr;
        bool apis_loaded = false;
        if (persistent_process) {
            apis = &GetPersistentLaunchApis();
            apis_loaded = (apis->shell_execute_ex != nullptr);
        } else {
            apis_loaded = exec_ctx.owned_apis.Load();
            apis = &exec_ctx.owned_apis;
        }
        exec_ctx.apis = apis;
        if (apis->co_init != nullptr) {
            exec_ctx.co_hr = apis->co_init(
                nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        }
        if (apis_loaded && apis->shell_execute_ex != nullptr && !file.empty()) {
            IUnknown* folder_site = nullptr;
            if ((hdr.flags & kFlagAttachFolderSite) != 0) {
                folder_site = TryCreateDynamicFolderSite(
                    *apis,
                    file,
                    hdr.folder_sort_field,
                    (hdr.flags & kFlagFolderSortAscending) != 0);
            }

            HMONITOR target_monitor = nullptr;
            if ((hdr.flags & kFlagHasTargetMonitor) != 0) {
                using FnSetThreadDpiAwarenessContext = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
                static const FnSetThreadDpiAwarenessContext s_set_dpi_ctx = []() noexcept {
                    HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
                    return (user32 != nullptr)
                        ? reinterpret_cast<FnSetThreadDpiAwarenessContext>(
                              ::GetProcAddress(user32, "SetThreadDpiAwarenessContext"))
                        : nullptr;
                }();
                DPI_AWARENESS_CONTEXT prev_dpi_ctx = nullptr;
                if (s_set_dpi_ctx != nullptr) {
                    prev_dpi_ctx = s_set_dpi_ctx(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
                }
                target_monitor = ::MonitorFromPoint(
                    POINT{hdr.monitor_pt_x, hdr.monitor_pt_y},
                    MONITOR_DEFAULTTONEAREST);
                if (s_set_dpi_ctx != nullptr && prev_dpi_ctx != nullptr) {
                    (void)s_set_dpi_ctx(prev_dpi_ctx);
                }
            }

            auto invoke_once = [&](IUnknown* site_ptr, DWORD& err_out, uint32_t& pid_out, bool& has_process) noexcept -> bool {
                SHELLEXECUTEINFOW sei{};
                sei.cbSize = sizeof(SHELLEXECUTEINFOW);
                sei.fMask = (hdr.f_mask & kSafeShellExecuteMask) | SEE_MASK_NOCLOSEPROCESS;
                if (!cls.empty()) {
                    sei.fMask |= SEE_MASK_CLASSNAME;
                    sei.lpClass = cls.c_str();
                }
                if (site_ptr != nullptr) {
                    // Force SEE_MASK_NOASYNC whenever a non-agile STA folder_site is attached so
                    // DelegateExecute finishes querying IFolderView2 before worker STA teardown.
                    sei.fMask = (sei.fMask & ~SEE_MASK_ASYNCOK) |
                                SEE_MASK_FLAG_HINST_IS_SITE |
                                SEE_MASK_NOASYNC;
                    sei.hInstApp = reinterpret_cast<HINSTANCE>(site_ptr);
                }
                if (target_monitor != nullptr) {
                    sei.fMask |= SEE_MASK_HMONITOR;
                    sei.hMonitor = target_monitor;
                }
                sei.hwnd = nullptr;
                sei.lpVerb = verb.empty() ? nullptr : verb.c_str();
                sei.lpFile = file.c_str();
                sei.lpParameters = params.empty() ? nullptr : params.c_str();
                sei.lpDirectory = dir.empty() ? nullptr : dir.c_str();
                sei.nShow = hdr.show_cmd;

                if (apis->shell_execute_ex(&sei) == FALSE) {
                    err_out = ::GetLastError();
                    return false;
                }
                if (sei.hProcess != nullptr) {
                    has_process = true;
                    pid_out = ::GetProcessId(sei.hProcess);
                    ::CloseHandle(sei.hProcess);
                }
                err_out = ERROR_SUCCESS;
                return true;
            };

            DWORD exec_err = ERROR_SUCCESS;
            uint32_t child_pid = 0;
            bool has_process = false;
            bool ok = false;
            bool used_folder_site = false;
            if (folder_site != nullptr) {
                ok = invoke_once(folder_site, exec_err, child_pid, has_process);
                if (ok) {
                    used_folder_site = true;
                } else if (exec_err != ERROR_CANCELLED) {
                    exec_err = ERROR_SUCCESS;
                    child_pid = 0;
                    has_process = false;
                    ok = invoke_once(nullptr, exec_err, child_pid, has_process);
                }
                if (used_folder_site && !persistent_process) {
                    // Keep folder_site alive during post-response COM grace period in --exec-detached.
                    exec_ctx.folder_site = folder_site;
                    folder_site = nullptr;
                } else {
                    folder_site->Release();
                    folder_site = nullptr;
                }
            } else {
                ok = invoke_once(nullptr, exec_err, child_pid, has_process);
            }

            resp.succeeded = ok ? 1u : 0u;
            resp.win32_error = ok ? ERROR_SUCCESS : exec_err;
            resp.child_pid = child_pid;
            // Safety net for --exec-detached trampoline launches that still trigger async COM/DDE
            // or packaged DelegateExecute activations without kFlagAttachFolderSite (e.g. URI
            // protocols or .lnk shortcuts targeting AppX apps). Packaged document opens with
            // kFlagAttachFolderSite are routed directly in persistent Watchdog so their
            // StorageFileQueryResult COM broker lives for the full viewer session.
            if (ok && !persistent_process) {
                const bool packaged_launcher_loaded =
                    (::GetModuleHandleW(L"windows.system.launcher.dll") != nullptr);
                if (!has_process) {
                    exec_ctx.com_grace_ms = packaged_launcher_loaded ? 5000u : 400u;
                } else if (used_folder_site) {
                    exec_ctx.com_grace_ms = 500u;
                }
            }
        } else {
            resp.win32_error = ERROR_MOD_NOT_FOUND;
        }
    } else if (hdr.op == static_cast<uint32_t>(LaunchBridgeOp::CreateProcessCmd)) {
        if (!file.empty()) {
            std::wstring mutable_cmd = file;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = static_cast<WORD>(hdr.show_cmd);
            PROCESS_INFORMATION pi{};
            const wchar_t* cwd = dir.empty() ? nullptr : dir.c_str();
            if (::CreateProcessW(
                    nullptr,
                    mutable_cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_DEFAULT_ERROR_MODE | (hdr.show_cmd == SW_HIDE ? CREATE_NO_WINDOW : 0),
                    nullptr,
                    cwd,
                    &si,
                    &pi) != FALSE) {
                resp.succeeded = 1u;
                resp.win32_error = ERROR_SUCCESS;
                resp.child_pid = pi.dwProcessId;
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
            } else {
                resp.succeeded = 0u;
                resp.win32_error = ::GetLastError();
            }
        }
    }
}

// Spawns a short-lived `LiteShell.Watchdog.exe --exec-detached` trampoline so launched apps and
// logon startup items have a terminated parent PID (just like explorer.exe under userinit.exe)
// and therefore appear as independent top-level processes in Windows Task Manager rather than
// collapsing under the long-lived LiteShell Watchdog process tree.
bool TryExecuteViaDetachedTrampoline(
    const liteshell::launch_bridge::LaunchBridgeRequestHeader& hdr,
    const std::vector<wchar_t>& blob,
    liteshell::launch_bridge::LaunchBridgeResponse& resp) noexcept {
    wchar_t self_path[MAX_PATH * 2]{};
    const DWORD self_len = ::GetModuleFileNameW(
        nullptr, self_path, static_cast<DWORD>(sizeof(self_path) / sizeof(self_path[0])));
    if (self_len == 0 || self_len >= (sizeof(self_path) / sizeof(self_path[0]))) {
        return false;
    }

    SECURITY_ATTRIBUTES inherit_sa{};
    inherit_sa.nLength = sizeof(inherit_sa);
    inherit_sa.bInheritHandle = TRUE;

    HANDLE req_rd = nullptr;
    HANDLE req_wr = nullptr;
    HANDLE resp_rd = nullptr;
    HANDLE resp_wr = nullptr;
    if (::CreatePipe(&req_rd, &req_wr, &inherit_sa, 0) == FALSE) {
        return false;
    }
    if (::CreatePipe(&resp_rd, &resp_wr, &inherit_sa, 0) == FALSE) {
        ::CloseHandle(req_rd);
        ::CloseHandle(req_wr);
        return false;
    }

    (void)::SetHandleInformation(req_wr, HANDLE_FLAG_INHERIT, 0);
    (void)::SetHandleInformation(resp_rd, HANDLE_FLAG_INHERIT, 0);

    SIZE_T attr_size = 0;
    (void)::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf;
    try {
        attr_buf.resize(attr_size);
    } catch (...) {
        ::CloseHandle(req_rd);
        ::CloseHandle(req_wr);
        ::CloseHandle(resp_rd);
        ::CloseHandle(resp_wr);
        return false;
    }

    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) == FALSE) {
        ::CloseHandle(req_rd);
        ::CloseHandle(req_wr);
        ::CloseHandle(resp_rd);
        ::CloseHandle(resp_wr);
        return false;
    }

    HANDLE inherited_handles[2] = {req_rd, resp_wr};
    const bool attr_ok = ::UpdateProcThreadAttribute(
        attr_list,
        0,
        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        inherited_handles,
        sizeof(inherited_handles),
        nullptr,
        nullptr) != FALSE;

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // STARTF_FORCEOFFFEEDBACK prevents Win32 from flashing the app-starting wait cursor
    // for the invisible trampoline process.
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
    si.StartupInfo.hStdInput = req_rd;
    si.StartupInfo.hStdOutput = resp_wr;
    si.StartupInfo.hStdError = nullptr;
    si.lpAttributeList = attr_list;

    std::wstring cmd = L"\"";
    cmd.append(self_path, self_len);
    cmd.append(L"\" --exec-detached");

    PROCESS_INFORMATION pi{};
    BOOL created = FALSE;
    if (attr_ok) {
        const DWORD base_flags =
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_DEFAULT_ERROR_MODE;
        // Best-effort breakaway when Watchdog itself runs inside a breakaway-capable Job
        // (falls back automatically if the enclosing Job forbids breakaway).
        std::wstring cmd_try = cmd;
        created = ::CreateProcessW(
            self_path,
            cmd_try.data(),
            nullptr,
            nullptr,
            TRUE,
            base_flags | CREATE_BREAKAWAY_FROM_JOB,
            nullptr,
            nullptr,
            &si.StartupInfo,
            &pi);
        if (created == FALSE && ::GetLastError() == ERROR_ACCESS_DENIED) {
            std::wstring cmd_fallback = cmd;
            created = ::CreateProcessW(
                self_path,
                cmd_fallback.data(),
                nullptr,
                nullptr,
                TRUE,
                base_flags,
                nullptr,
                nullptr,
                &si.StartupInfo,
                &pi);
        }
    }

    ::DeleteProcThreadAttributeList(attr_list);
    ::CloseHandle(req_rd);
    ::CloseHandle(resp_wr);

    if (created == FALSE) {
        ::CloseHandle(req_wr);
        ::CloseHandle(resp_rd);
        return false;
    }

    ::CloseHandle(pi.hThread);

    bool io_ok = WriteAllHandleSync(req_wr, &hdr, static_cast<DWORD>(sizeof(hdr)));
    if (io_ok && !blob.empty()) {
        io_ok = WriteAllHandleSync(
            req_wr, blob.data(), static_cast<DWORD>(blob.size() * sizeof(wchar_t)));
    }
    ::CloseHandle(req_wr);

    liteshell::launch_bridge::LaunchBridgeResponse child_resp{};
    if (io_ok) {
        io_ok = ReadAllHandleSync(
            resp_rd, &child_resp, static_cast<DWORD>(sizeof(child_resp))) &&
            child_resp.magic == liteshell::launch_bridge::kProtocolMagic;
    }
    ::CloseHandle(resp_rd);
    ::CloseHandle(pi.hProcess);

    if (!io_ok) {
        return false;
    }

    resp = child_resp;
    return true;
}

[[nodiscard]] std::wstring ReadRegStringValueBounded(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name) noexcept {
    wchar_t buf[512]{};
    DWORD cb = sizeof(buf);
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey,
        value_name,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
        nullptr,
        buf,
        &cb);
    if (st != ERROR_SUCCESS || cb < sizeof(wchar_t)) {
        return {};
    }
    try {
        return std::wstring(buf);
    } catch (...) {
        return {};
    }
}

[[nodiscard]] bool RegKeyHasAnyValue(HKEY root, const wchar_t* subkey, const wchar_t* value_name) noexcept {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS || key == nullptr) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    const bool exists =
        (::RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS);
    ::RegCloseKey(key);
    return exists;
}

[[nodiscard]] bool IsSafeRegSubkeySegment(std::wstring_view s, size_t max_len) noexcept {
    if (s.empty() || s.size() > max_len) {
        return false;
    }
    for (wchar_t ch : s) {
        if (ch == L'\\' || ch == L'/' || ch == L'\0') {
            return false;
        }
    }
    return true;
}

// Checks whether a ShellExecute request with kFlagAttachFolderSite targets a packaged media
// viewer (e.g. Windows Photos, Windows Media Player) that hosts StorageFileQueryResult
// (NeighboringFilesQuery) in-process via windows.storage.dll for the entire viewer session.
// Non-media DesktopAppX apps (such as Notepad, Paint, or Snipping Tool) MUST NOT take this
// path: DesktopAppX spawns child processes directly under the caller, and windowless launcher
// stubs (like Notepad's forwarder) would collapse under LiteShell.Watchdog.exe in Task Manager.
[[nodiscard]] bool RequiresPersistentComHost(
    const liteshell::launch_bridge::LaunchBridgeRequestHeader& hdr,
    const std::vector<wchar_t>& blob) noexcept {
    using namespace liteshell::launch_bridge;
    if (hdr.op != static_cast<uint32_t>(LaunchBridgeOp::ShellExecute) ||
        (hdr.flags & kFlagAttachFolderSite) == 0) {
        return false;
    }

    size_t pos = 0;
    auto slice_sv = [&](uint32_t count) noexcept -> std::wstring_view {
        if (count == 0 || pos + count > blob.size()) {
            return {};
        }
        const std::wstring_view sv(blob.data() + pos, count);
        pos += count;
        return sv;
    };
    const std::wstring_view verb_sv = slice_sv(hdr.verb_chars);
    const std::wstring_view file_sv = slice_sv(hdr.file_chars);
    (void)slice_sv(hdr.params_chars);
    (void)slice_sv(hdr.dir_chars);
    const std::wstring_view cls_sv = slice_sv(hdr.class_chars);

    if (!IsMediaNeighboringPath(file_sv)) {
        return false;
    }

    try {
        std::wstring prog_id(cls_sv);
        if (prog_id.empty()) {
            const std::wstring_view ext_sv = detail::ExtractFileExtensionView(file_sv);
            if (ext_sv.size() < 2 || !IsSafeRegSubkeySegment(ext_sv, 64)) {
                return false;
            }
            const std::wstring ext(ext_sv);
            const std::wstring base =
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\" + ext;
            prog_id = ReadRegStringValueBounded(
                HKEY_CURRENT_USER, (base + L"\\UserChoiceLatest\\ProgId").c_str(), L"ProgId");
            if (prog_id.empty()) {
                prog_id = ReadRegStringValueBounded(
                    HKEY_CURRENT_USER, (base + L"\\UserChoice").c_str(), L"ProgId");
            }
            if (prog_id.empty()) {
                prog_id = ReadRegStringValueBounded(HKEY_CLASSES_ROOT, ext.c_str(), nullptr);
            }
        }
        if (!IsSafeRegSubkeySegment(prog_id, 256)) {
            return false;
        }

        std::wstring verb_name(verb_sv);
        if (verb_name.empty()) {
            verb_name = ReadRegStringValueBounded(
                HKEY_CLASSES_ROOT, (prog_id + L"\\Shell").c_str(), nullptr);
            if (const size_t comma = verb_name.find(L','); comma != std::wstring::npos) {
                verb_name.resize(comma);
            }
            while (!verb_name.empty() && (verb_name.front() == L' ' || verb_name.front() == L'\t')) {
                verb_name.erase(verb_name.begin());
            }
            while (!verb_name.empty() && (verb_name.back() == L' ' || verb_name.back() == L'\t')) {
                verb_name.pop_back();
            }
            if (verb_name.empty()) {
                verb_name = L"open";
            }
        }
        if (!IsSafeRegSubkeySegment(verb_name, 64)) {
            return false;
        }
        const std::wstring verb_key = prog_id + L"\\Shell\\" + verb_name;
        const std::wstring cmd_key = verb_key + L"\\command";
        const std::wstring delegate_clsid =
            ReadRegStringValueBounded(HKEY_CLASSES_ROOT, cmd_key.c_str(), L"DelegateExecute");

        // Positive match for pure UWP / AppContainer file activation ({4ED3A719-...}):
        // Windows activates these out-of-proc via svchost.exe (never parented under Watchdog),
        // and they rely on an in-proc windows.storage.dll StorageFileQueryResult broker.
        constexpr std::wstring_view kUwpAssocLaunchClsid =
            L"{4ED3A719-CEA8-4BD9-910D-E252F997AFC2}";
        if (detail::EqualsAsciiIgnoreCaseW(delegate_clsid, kUwpAssocLaunchClsid) &&
            RegKeyHasAnyValue(HKEY_CLASSES_ROOT, verb_key.c_str(), L"ActivatableClassId")) {
            return true;
        }

        // DesktopAppX file activation ({BFEC0C93-...}) spawns directly under the caller;
        // only allow Windows Photos (which consumes NeighboringFilesQuery, owns a top-level
        // window on cold start, exits cleanly on close / warm handoff, and never collapses
        // under LiteShell in Task Manager). All other DesktopAppX apps (Notepad, Paint,
        // Snipping Tool, third-party editors/viewers) always use --exec-detached.
        constexpr std::wstring_view kDesktopAppXFileClsid =
            L"{BFEC0C93-0B7D-4F2C-B09C-AFFFC4BDAE78}";
        if (!detail::EqualsAsciiIgnoreCaseW(delegate_clsid, kDesktopAppXFileClsid)) {
            return false;
        }
        const std::wstring package_id =
            ReadRegStringValueBounded(HKEY_CLASSES_ROOT, verb_key.c_str(), L"PackageId");
        const std::wstring aumid =
            ReadRegStringValueBounded(HKEY_CLASSES_ROOT, verb_key.c_str(), L"AppUserModelID");
        return detail::StartsWithAsciiIgnoreCaseW(package_id, L"Microsoft.Windows.Photos_") ||
               detail::StartsWithAsciiIgnoreCaseW(aumid, L"Microsoft.Windows.Photos_");
    } catch (...) {
        return false;
    }
}

void HandleClientPipeConnection(HANDLE pipe) noexcept {
    using namespace liteshell::launch_bridge;

    HANDLE io_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (io_ev == nullptr) {
        ::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    LaunchBridgeRequestHeader hdr{};
    if (!ReadAllPipeSync(pipe, io_ev, &hdr, static_cast<DWORD>(sizeof(hdr))) ||
        hdr.magic != kProtocolMagic) {
        ::CloseHandle(io_ev);
        ::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
        return;
    }

    const uint64_t total_chars =
        static_cast<uint64_t>(hdr.verb_chars) +
        static_cast<uint64_t>(hdr.file_chars) +
        static_cast<uint64_t>(hdr.params_chars) +
        static_cast<uint64_t>(hdr.dir_chars) +
        static_cast<uint64_t>(hdr.class_chars);

    LaunchBridgeResponse resp{};
    resp.magic = kProtocolMagic;
    resp.succeeded = 0;
    resp.win32_error = ERROR_INVALID_PARAMETER;
    resp.child_pid = 0;

    if (total_chars * sizeof(wchar_t) <= kMaxPayloadBytes) {
        std::vector<wchar_t> blob;
        bool payload_ok = true;
        if (total_chars > 0) {
            try {
                blob.resize(static_cast<size_t>(total_chars));
                payload_ok = ReadAllPipeSync(
                    pipe,
                    io_ev,
                    blob.data(),
                    static_cast<DWORD>(total_chars * sizeof(wchar_t)));
            } catch (...) {
                payload_ok = false;
            }
        }

        if (payload_ok) {
            const bool stay_in_watchdog = RequiresPersistentComHost(hdr, blob);
            if (stay_in_watchdog || !TryExecuteViaDetachedTrampoline(hdr, blob, resp)) {
                LaunchExecutionContext inproc_ctx{};
                ExecuteLaunchPayload(hdr, blob, resp, inproc_ctx, true);
                inproc_ctx.Cleanup();
            }
        }
    }

    (void)WriteAllPipeSync(pipe, io_ev, &resp, static_cast<DWORD>(sizeof(resp)));
    (void)::FlushFileBuffers(pipe);
    ::CloseHandle(io_ev);
    (void)::DisconnectNamedPipe(pipe);
    ::CloseHandle(pipe);
}

} // namespace

int MediumLaunchBridgeServer::RunDetachedLauncherFromStdHandles() noexcept {
    using namespace liteshell::launch_bridge;

    HANDLE h_in = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE h_out = ::GetStdHandle(STD_OUTPUT_HANDLE);

    LaunchBridgeResponse resp{};
    resp.magic = kProtocolMagic;
    resp.succeeded = 0;
    resp.win32_error = ERROR_INVALID_PARAMETER;
    resp.child_pid = 0;

    LaunchExecutionContext exec_ctx{};
    LaunchBridgeRequestHeader hdr{};
    if (ReadAllHandleSync(h_in, &hdr, static_cast<DWORD>(sizeof(hdr))) &&
        hdr.magic == kProtocolMagic) {
        const uint64_t total_chars =
            static_cast<uint64_t>(hdr.verb_chars) +
            static_cast<uint64_t>(hdr.file_chars) +
            static_cast<uint64_t>(hdr.params_chars) +
            static_cast<uint64_t>(hdr.dir_chars) +
            static_cast<uint64_t>(hdr.class_chars);
        if (total_chars * sizeof(wchar_t) <= kMaxPayloadBytes) {
            std::vector<wchar_t> blob;
            bool payload_ok = true;
            if (total_chars > 0) {
                try {
                    blob.resize(static_cast<size_t>(total_chars));
                    payload_ok = ReadAllHandleSync(
                        h_in,
                        blob.data(),
                        static_cast<DWORD>(total_chars * sizeof(wchar_t)));
                } catch (...) {
                    payload_ok = false;
                }
            }
            if (payload_ok) {
                ExecuteLaunchPayload(hdr, blob, resp, exec_ctx, false);
            }
        }
    }

    // Write response and close stdout BEFORE any post-launch COM grace period so
    // Watchdog and Host return immediately with zero added latency.
    (void)WriteAllHandleSync(h_out, &resp, static_cast<DWORD>(sizeof(resp)));
    if (h_out != nullptr && h_out != INVALID_HANDLE_VALUE) {
        (void)::FlushFileBuffers(h_out);
        ::CloseHandle(h_out);
        (void)::SetStdHandle(STD_OUTPUT_HANDLE, nullptr);
    }

    if (exec_ctx.com_grace_ms > 0) {
        PumpStaMessagesForMs(exec_ctx.com_grace_ms);
    }
    exec_ctx.Cleanup();
    return resp.succeeded ? 0 : 1;
}

void MediumLaunchBridgeServer::Start() noexcept {
    if (accept_thread_ != nullptr) {
        return;
    }
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr) {
        return;
    }
    DWORD tid = 0;
    accept_thread_ = ::CreateThread(nullptr, 0, &MediumLaunchBridgeServer::AcceptThreadProc, this, 0, &tid);
    if (accept_thread_ == nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void MediumLaunchBridgeServer::Stop() noexcept {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (accept_thread_ != nullptr) {
        (void)::WaitForSingleObject(accept_thread_, 1500);
        ::CloseHandle(accept_thread_);
        accept_thread_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    const ULONGLONG deadline = ::GetTickCount64() + 1000ULL;
    while (active_workers_.load(std::memory_order_acquire) > 0 && ::GetTickCount64() < deadline) {
        ::Sleep(20);
    }
}

DWORD WINAPI MediumLaunchBridgeServer::AcceptThreadProc(LPVOID param) noexcept {
    if (auto* self = static_cast<MediumLaunchBridgeServer*>(param)) {
        self->RunAcceptLoop();
    }
    return 0;
}

void MediumLaunchBridgeServer::RunAcceptLoop() noexcept {
    DWORD session_id = 0;
    (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring pipe_name =
        liteshell::launch_bridge::BuildSessionLaunchBridgePipeName(static_cast<uint32_t>(session_id));

    HANDLE connect_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (connect_event == nullptr) {
        return;
    }

    PSECURITY_DESCRIPTOR sd = nullptr;
    SECURITY_ATTRIBUTES sa{};
    LPSECURITY_ATTRIBUTES psa = nullptr;
    if (ShellInstaller::BuildSameUserSecurityDescriptor(&sd, /*include_medium_il_label=*/true) &&
        sd != nullptr) {
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        psa = &sa;
    }

    while (::WaitForSingleObject(stop_event_, 0) != WAIT_OBJECT_0) {
        HANDLE pipe = ::CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            static_cast<DWORD>(kMaxConcurrentLaunches),
            4096,
            65536,
            0,
            psa);
        if (pipe == INVALID_HANDLE_VALUE) {
            LS_LOG_ERROR("LaunchBridge", "CreateNamedPipeW failed (err={})",
                static_cast<unsigned long>(::GetLastError()));
            ::Sleep(200);
            continue;
        }

        (void)::ResetEvent(connect_event);
        OVERLAPPED ov{};
        ov.hEvent = connect_event;

        bool connected = false;
        if (::ConnectNamedPipe(pipe, &ov) != FALSE) {
            connected = true;
        } else {
            const DWORD err = ::GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING) {
                const HANDLE wait_handles[2] = {stop_event_, connect_event};
                const DWORD wr = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0 + 1) {
                    DWORD transferred = 0;
                    if (::GetOverlappedResult(pipe, &ov, &transferred, FALSE) != FALSE) {
                        connected = true;
                    }
                } else {
                    (void)::CancelIoEx(pipe, &ov);
                    ::CloseHandle(pipe);
                    break;
                }
            }
        }

        if (!connected) {
            ::CloseHandle(pipe);
            continue;
        }

        // Dispatch on a detached worker thread so slow ShellExecuteExW calls never stall accept().
        if (active_workers_.load(std::memory_order_acquire) < kMaxConcurrentLaunches) {
            active_workers_.fetch_add(1, std::memory_order_acq_rel);
            try {
                std::thread([this, pipe]() noexcept {
                    HandleClientPipeConnection(pipe);
                    active_workers_.fetch_sub(1, std::memory_order_acq_rel);
                }).detach();
            } catch (...) {
                active_workers_.fetch_sub(1, std::memory_order_acq_rel);
                HandleClientPipeConnection(pipe);
            }
        } else {
            HandleClientPipeConnection(pipe);
        }
    }

    if (sd != nullptr) {
        ::LocalFree(sd);
    }
    ::CloseHandle(connect_event);
}

} // namespace liteshell::watchdog
