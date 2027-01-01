#include "TaskbarUiaProvider.h"

#include <UIAutomation.h>

#include <atomic>
#include <memory>

namespace liteshell::modules::taskbar {

namespace {

struct UiaCoreApi {
    using ReturnRawElementProviderFn = LRESULT(WINAPI*)(
        HWND, WPARAM, LPARAM, IRawElementProviderSimple*);
    using HostProviderFromHwndFn = HRESULT(WINAPI*)(
        HWND, IRawElementProviderSimple**);
    using DisconnectProviderFn = HRESULT(WINAPI*)(
        IRawElementProviderSimple*);

    HMODULE module = nullptr;
    ReturnRawElementProviderFn return_raw_provider = nullptr;
    HostProviderFromHwndFn host_provider_from_hwnd = nullptr;
    DisconnectProviderFn disconnect_provider = nullptr;
    bool resolved = false;

    bool EnsureLoaded() noexcept {
        if (resolved) {
            return return_raw_provider != nullptr && host_provider_from_hwnd != nullptr;
        }
        resolved = true;
        // Always use LoadLibraryExW so our process pins a reference count on UIAutomationCore.dll
        // even if another in-process shell extension loaded and later unloads it.
        module = ::LoadLibraryExW(
            L"UIAutomationCore.dll",
            nullptr,
            LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) {
            return false;
        }
        return_raw_provider = reinterpret_cast<ReturnRawElementProviderFn>(
            ::GetProcAddress(module, "UiaReturnRawElementProvider"));
        host_provider_from_hwnd = reinterpret_cast<HostProviderFromHwndFn>(
            ::GetProcAddress(module, "UiaHostProviderFromHwnd"));
        disconnect_provider = reinterpret_cast<DisconnectProviderFn>(
            ::GetProcAddress(module, "UiaDisconnectProvider"));
        return return_raw_provider != nullptr && host_provider_from_hwnd != nullptr;
    }
};

UiaCoreApi& GetUiaCoreApi() noexcept {
    static UiaCoreApi api{};
    return api;
}

class TaskbarUiaRootProvider;

class TaskbarUiaItemProvider final
    : public IRawElementProviderSimple
    , public IRawElementProviderFragment {
public:
    using SnapshotPtr = std::shared_ptr<const std::vector<TaskbarUiaControlInfo>>;

    TaskbarUiaItemProvider(
        TaskbarUiaRootProvider* root,
        SnapshotPtr snapshot,
        size_t index) noexcept;
    ~TaskbarUiaItemProvider();

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IRawElementProviderSimple)) {
            *ppv = static_cast<IRawElementProviderSimple*>(this);
        } else if (riid == __uuidof(IRawElementProviderFragment)) {
            *ppv = static_cast<IRawElementProviderFragment*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG count = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    // IRawElementProviderSimple
    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = static_cast<ProviderOptions>(
            ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    IFACEMETHODIMP GetPatternProvider(PATTERNID /*patternId*/, IUnknown** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        ::VariantInit(pRetVal);

        if (!snapshot_ || index_ >= snapshot_->size()) {
            return S_OK;
        }
        const TaskbarUiaControlInfo& item = (*snapshot_)[index_];

        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                pRetVal->vt = VT_I4;
                pRetVal->lVal = UIA_ButtonControlTypeId;
                break;
            case UIA_NamePropertyId:
                if (!item.name.empty()) {
                    pRetVal->vt = VT_BSTR;
                    pRetVal->bstrVal = ::SysAllocString(item.name.c_str());
                }
                break;
            case UIA_AutomationIdPropertyId:
                if (!item.automation_id.empty()) {
                    pRetVal->vt = VT_BSTR;
                    pRetVal->bstrVal = ::SysAllocString(item.automation_id.c_str());
                }
                break;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
            case UIA_IsEnabledPropertyId:
                pRetVal->vt = VT_BOOL;
                pRetVal->boolVal = VARIANT_TRUE;
                break;
            case UIA_IsOffscreenPropertyId:
                pRetVal->vt = VT_BOOL;
                pRetVal->boolVal = item.screen_rect_px.IsEmpty() ? VARIANT_TRUE : VARIANT_FALSE;
                break;
            case UIA_ProcessIdPropertyId:
                pRetVal->vt = VT_I4;
                pRetVal->lVal = static_cast<LONG>(::GetCurrentProcessId());
                break;
            default:
                break;
        }
        return S_OK;
    }

    IFACEMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    // IRawElementProviderFragment
    IFACEMETHODIMP Navigate(
        NavigateDirection direction,
        IRawElementProviderFragment** pRetVal) override;

    IFACEMETHODIMP GetRuntimeId(SAFEARRAY** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        if (!snapshot_ || index_ >= snapshot_->size()) {
            return S_OK;
        }
        const int rId[2] = {
            UiaAppendRuntimeId,
            static_cast<int>((*snapshot_)[index_].runtime_id),
        };
        SAFEARRAY* psa = ::SafeArrayCreateVector(VT_I4, 0, 2);
        if (!psa) {
            return E_OUTOFMEMORY;
        }
        for (LONG i = 0; i < 2; ++i) {
            const HRESULT hr = ::SafeArrayPutElement(psa, &i, const_cast<int*>(&rId[i]));
            if (FAILED(hr)) {
                ::SafeArrayDestroy(psa);
                return hr;
            }
        }
        *pRetVal = psa;
        return S_OK;
    }

    IFACEMETHODIMP get_BoundingRectangle(UiaRect* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = UiaRect{0.0, 0.0, 0.0, 0.0};
        if (!snapshot_ || index_ >= snapshot_->size()) {
            return S_OK;
        }
        const RectI& rc = (*snapshot_)[index_].screen_rect_px;
        if (!rc.IsEmpty()) {
            pRetVal->left = static_cast<double>(rc.left);
            pRetVal->top = static_cast<double>(rc.top);
            pRetVal->width = static_cast<double>(rc.Width());
            pRetVal->height = static_cast<double>(rc.Height());
        }
        return S_OK;
    }

    IFACEMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP SetFocus() override {
        return S_OK;
    }

    IFACEMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** pRetVal) override;

private:
    std::atomic<LONG> ref_count_{1};
    TaskbarUiaRootProvider* root_ = nullptr;
    SnapshotPtr snapshot_;
    size_t index_ = 0;
};

class TaskbarUiaRootProvider final
    : public IRawElementProviderSimple
    , public IRawElementProviderFragment
    , public IRawElementProviderFragmentRoot {
public:
    TaskbarUiaRootProvider(
        HWND hwnd,
        TaskbarUiaProviderHost::CollectControlsCallback collect_cb) noexcept
        : hwnd_(hwnd)
        , collect_cb_(std::move(collect_cb)) {}

    void DetachOwner() noexcept {
        collect_cb_ = nullptr;
        hwnd_ = nullptr;
    }

    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) ||
            riid == __uuidof(IRawElementProviderSimple)) {
            *ppv = static_cast<IRawElementProviderSimple*>(this);
        } else if (riid == __uuidof(IRawElementProviderFragment)) {
            *ppv = static_cast<IRawElementProviderFragment*>(this);
        } else if (riid == __uuidof(IRawElementProviderFragmentRoot)) {
            *ppv = static_cast<IRawElementProviderFragmentRoot*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(ref_count_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG count = static_cast<ULONG>(ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    // IRawElementProviderSimple
    IFACEMETHODIMP get_ProviderOptions(ProviderOptions* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = static_cast<ProviderOptions>(
            ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    IFACEMETHODIMP GetPatternProvider(PATTERNID /*patternId*/, IUnknown** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        ::VariantInit(pRetVal);

        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                pRetVal->vt = VT_I4;
                pRetVal->lVal = UIA_PaneControlTypeId;
                break;
            case UIA_NamePropertyId:
                pRetVal->vt = VT_BSTR;
                pRetVal->bstrVal = ::SysAllocString(L"Taskbar");
                break;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                pRetVal->vt = VT_BOOL;
                pRetVal->boolVal = VARIANT_TRUE;
                break;
            case UIA_IsOffscreenPropertyId:
                pRetVal->vt = VT_BOOL;
                pRetVal->boolVal = (!hwnd_ || !::IsWindowVisible(hwnd_))
                                       ? VARIANT_TRUE
                                       : VARIANT_FALSE;
                break;
            case UIA_ProcessIdPropertyId:
                pRetVal->vt = VT_I4;
                pRetVal->lVal = static_cast<LONG>(::GetCurrentProcessId());
                break;
            case UIA_NativeWindowHandlePropertyId:
                if (hwnd_) {
                    pRetVal->vt = VT_I4;
                    pRetVal->lVal = static_cast<LONG>(reinterpret_cast<INT_PTR>(hwnd_));
                }
                break;
            default:
                break;
        }
        return S_OK;
    }

    IFACEMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        if (!hwnd_ || !::IsWindow(hwnd_)) {
            return S_OK;
        }
        auto& api = GetUiaCoreApi();
        if (!api.EnsureLoaded()) {
            return S_OK;
        }
        return api.host_provider_from_hwnd(hwnd_, pRetVal);
    }

    // IRawElementProviderFragment
    IFACEMETHODIMP Navigate(
        NavigateDirection direction,
        IRawElementProviderFragment** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;

        if (!collect_cb_ || !hwnd_ || !::IsWindowVisible(hwnd_)) {
            return S_OK;
        }

        if (direction == NavigateDirection_FirstChild ||
            direction == NavigateDirection_LastChild) {
            auto snapshot = std::make_shared<std::vector<TaskbarUiaControlInfo>>(collect_cb_());
            if (snapshot->empty()) {
                return S_OK;
            }
            const size_t idx =
                (direction == NavigateDirection_FirstChild) ? 0u : (snapshot->size() - 1u);
            *pRetVal = new (std::nothrow) TaskbarUiaItemProvider(this, std::move(snapshot), idx);
            return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
        }

        return S_OK;
    }

    IFACEMETHODIMP GetRuntimeId(SAFEARRAY** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP get_BoundingRectangle(UiaRect* pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = UiaRect{0.0, 0.0, 0.0, 0.0};
        RECT rc{};
        if (hwnd_ && ::IsWindow(hwnd_) && ::GetWindowRect(hwnd_, &rc)) {
            pRetVal->left = static_cast<double>(rc.left);
            pRetVal->top = static_cast<double>(rc.top);
            pRetVal->width = static_cast<double>(rc.right - rc.left);
            pRetVal->height = static_cast<double>(rc.bottom - rc.top);
        }
        return S_OK;
    }

    IFACEMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

    IFACEMETHODIMP SetFocus() override {
        return S_OK;
    }

    IFACEMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        AddRef();
        *pRetVal = static_cast<IRawElementProviderFragmentRoot*>(this);
        return S_OK;
    }

    // IRawElementProviderFragmentRoot
    IFACEMETHODIMP ElementProviderFromPoint(
        double x,
        double y,
        IRawElementProviderFragment** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        if (!collect_cb_ || !hwnd_ || !::IsWindowVisible(hwnd_)) {
            return S_OK;
        }
        auto snapshot = std::make_shared<std::vector<TaskbarUiaControlInfo>>(collect_cb_());
        const PointI pt{static_cast<int32_t>(x), static_cast<int32_t>(y)};
        for (size_t i = 0; i < snapshot->size(); ++i) {
            if ((*snapshot)[i].screen_rect_px.Contains(pt)) {
                *pRetVal = new (std::nothrow) TaskbarUiaItemProvider(this, std::move(snapshot), i);
                return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
            }
        }
        return S_OK;
    }

    IFACEMETHODIMP GetFocus(IRawElementProviderFragment** pRetVal) override {
        if (!pRetVal) {
            return E_POINTER;
        }
        *pRetVal = nullptr;
        return S_OK;
    }

private:
    std::atomic<LONG> ref_count_{1};
    HWND hwnd_ = nullptr;
    TaskbarUiaProviderHost::CollectControlsCallback collect_cb_;
};

TaskbarUiaItemProvider::TaskbarUiaItemProvider(
    TaskbarUiaRootProvider* root,
    SnapshotPtr snapshot,
    size_t index) noexcept
    : root_(root)
    , snapshot_(std::move(snapshot))
    , index_(index) {
    if (root_) {
        root_->AddRef();
    }
}

TaskbarUiaItemProvider::~TaskbarUiaItemProvider() {
    if (root_) {
        root_->Release();
        root_ = nullptr;
    }
}

IFACEMETHODIMP TaskbarUiaItemProvider::Navigate(
    NavigateDirection direction,
    IRawElementProviderFragment** pRetVal) {
    if (!pRetVal) {
        return E_POINTER;
    }
    *pRetVal = nullptr;
    if (!root_ || !snapshot_) {
        return S_OK;
    }

    switch (direction) {
        case NavigateDirection_Parent:
            root_->AddRef();
            *pRetVal = static_cast<IRawElementProviderFragment*>(root_);
            return S_OK;
        case NavigateDirection_NextSibling:
            if (index_ + 1u < snapshot_->size()) {
                *pRetVal = new (std::nothrow) TaskbarUiaItemProvider(root_, snapshot_, index_ + 1u);
                return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
            }
            return S_OK;
        case NavigateDirection_PreviousSibling:
            if (index_ > 0u) {
                *pRetVal = new (std::nothrow) TaskbarUiaItemProvider(root_, snapshot_, index_ - 1u);
                return (*pRetVal != nullptr) ? S_OK : E_OUTOFMEMORY;
            }
            return S_OK;
        default:
            return S_OK;
    }
}

IFACEMETHODIMP TaskbarUiaItemProvider::get_FragmentRoot(
    IRawElementProviderFragmentRoot** pRetVal) {
    if (!pRetVal) {
        return E_POINTER;
    }
    if (!root_) {
        *pRetVal = nullptr;
        return S_OK;
    }
    root_->AddRef();
    *pRetVal = static_cast<IRawElementProviderFragmentRoot*>(root_);
    return S_OK;
}

} // namespace

struct TaskbarUiaProviderHost::Impl {
    Microsoft::WRL::ComPtr<TaskbarUiaRootProvider> root;
};

TaskbarUiaProviderHost::TaskbarUiaProviderHost() = default;

TaskbarUiaProviderHost::~TaskbarUiaProviderHost() {
    Shutdown();
}

std::optional<LRESULT> TaskbarUiaProviderHost::HandleGetObject(
    HWND hwnd,
    WPARAM wparam,
    LPARAM lparam,
    const CollectControlsCallback& collect_controls_cb) {
    if (shutting_down_ || static_cast<long>(lparam) != UiaRootObjectId || !hwnd || !::IsWindow(hwnd)) {
        return std::nullopt;
    }

    auto& api = GetUiaCoreApi();
    if (!api.EnsureLoaded()) {
        return std::nullopt;
    }

    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    if (!impl_->root || impl_->root->GetHwnd() != hwnd) {
        if (impl_->root) {
            impl_->root->DetachOwner();
            if (api.disconnect_provider) {
                (void)api.disconnect_provider(
                    static_cast<IRawElementProviderSimple*>(impl_->root.Get()));
            }
            impl_->root.Reset();
        }
        impl_->root.Attach(new (std::nothrow) TaskbarUiaRootProvider(hwnd, collect_controls_cb));
        if (!impl_->root) {
            return std::nullopt;
        }
    }

    return api.return_raw_provider(
        hwnd,
        wparam,
        lparam,
        static_cast<IRawElementProviderSimple*>(impl_->root.Get()));
}

void TaskbarUiaProviderHost::Shutdown() noexcept {
    shutting_down_ = true;
    if (!impl_ || !impl_->root) {
        impl_.reset();
        return;
    }
    const HWND hwnd = impl_->root->GetHwnd();
    impl_->root->DetachOwner();
    auto& api = GetUiaCoreApi();
    if (api.return_raw_provider && hwnd != nullptr && ::IsWindow(hwnd)) {
        (void)api.return_raw_provider(hwnd, 0, 0, nullptr);
    }
    if (api.disconnect_provider) {
        (void)api.disconnect_provider(
            static_cast<IRawElementProviderSimple*>(impl_->root.Get()));
    }
    impl_->root.Reset();
    impl_.reset();
}

} // namespace liteshell::modules::taskbar
