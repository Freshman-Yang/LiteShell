#include "os/pch.h"
#include "os/services/DisplayBrightnessService.h"

#include <highlevelmonitorconfigurationapi.h>
#include <physicalmonitorenumerationapi.h>
#include <wbemidl.h>
#include <winioctl.h>
#include <ntddvdeo.h>

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kDdcCiThrottleIntervalMs = 45;
constexpr uint64_t kSuppressOsdWindowMs = 250;

[[nodiscard]] HANDLE OpenInternalLcdDevice() noexcept {
    // IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS and IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS use
    // FILE_ANY_ACCESS; opening with access = 0 avoids extra ACL overhead under user tokens.
    HANDLE h = ::CreateFileW(
        L"\\\\.\\LCD",
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        h = ::CreateFileW(
            L"\\\\.\\LCD",
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
    }
    return h;
}

[[nodiscard]] bool QueryLcdBrightnessWithHandle(HANDLE lcd_handle, int32_t& out_percent) noexcept {
    if (lcd_handle == nullptr || lcd_handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    DISPLAY_BRIGHTNESS db{};
    DWORD bytes_returned = 0;
    if (::DeviceIoControl(
            lcd_handle,
            IOCTL_VIDEO_QUERY_DISPLAY_BRIGHTNESS,
            nullptr,
            0,
            &db,
            sizeof(db),
            &bytes_returned,
            nullptr) == FALSE ||
        bytes_returned < sizeof(DISPLAY_BRIGHTNESS)) {
        return false;
    }

    UCHAR raw_pct = db.ucDCBrightness;
    if ((db.ucDisplayPolicy & DISPLAYPOLICY_AC) != 0 &&
        (db.ucDisplayPolicy & DISPLAYPOLICY_DC) == 0) {
        raw_pct = db.ucACBrightness;
    } else if ((db.ucDisplayPolicy & DISPLAYPOLICY_DC) != 0 &&
               (db.ucDisplayPolicy & DISPLAYPOLICY_AC) == 0) {
        raw_pct = db.ucDCBrightness;
    } else {
        SYSTEM_POWER_STATUS sps{};
        if (::GetSystemPowerStatus(&sps) != FALSE && sps.ACLineStatus == 1) {
            raw_pct = db.ucACBrightness;
        }
    }
    out_percent = std::clamp(static_cast<int32_t>(raw_pct), 0, 100);
    return true;
}

[[nodiscard]] bool TryQueryInternalLcdBrightnessOnce(int32_t& out_percent) noexcept {
    const HANDLE h = OpenInternalLcdDevice();
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool ok = QueryLcdBrightnessWithHandle(h, out_percent);
    ::CloseHandle(h);
    return ok;
}

[[nodiscard]] bool WriteLcdBrightnessWithHandle(HANDLE lcd_handle, int32_t target_percent) noexcept {
    if (lcd_handle == nullptr || lcd_handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const UCHAR clamped = static_cast<UCHAR>(std::clamp(target_percent, 0, 100));
    DISPLAY_BRIGHTNESS db{};
    db.ucDisplayPolicy = DISPLAYPOLICY_BOTH;
    db.ucACBrightness = clamped;
    db.ucDCBrightness = clamped;
    DWORD bytes_returned = 0;
    return ::DeviceIoControl(
               lcd_handle,
               IOCTL_VIDEO_SET_DISPLAY_BRIGHTNESS,
               &db,
               sizeof(db),
               nullptr,
               0,
               &bytes_returned,
               nullptr) != FALSE;
}

class ScopedBstr {
public:
    explicit ScopedBstr(const wchar_t* str) noexcept
        : bstr_(str ? ::SysAllocString(str) : nullptr) {}
    ~ScopedBstr() noexcept {
        if (bstr_ != nullptr) {
            ::SysFreeString(bstr_);
        }
    }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;

    [[nodiscard]] BSTR Get() const noexcept { return bstr_; }

private:
    BSTR bstr_ = nullptr;
};

class ScopedVariant {
public:
    ScopedVariant() noexcept { ::VariantInit(&var_); }
    ~ScopedVariant() noexcept { (void)::VariantClear(&var_); }
    ScopedVariant(const ScopedVariant&) = delete;
    ScopedVariant& operator=(const ScopedVariant&) = delete;

    [[nodiscard]] VARIANT* Address() noexcept { return &var_; }
    [[nodiscard]] const VARIANT& Get() const noexcept { return var_; }
    [[nodiscard]] VARIANT& Get() noexcept { return var_; }

private:
    VARIANT var_{};
};

[[nodiscard]] HMONITOR GetPrimaryMonitorHandle() noexcept {
    const POINT pt_zero{0, 0};
    return ::MonitorFromPoint(pt_zero, MONITOR_DEFAULTTOPRIMARY);
}

[[nodiscard]] bool ExtractVariantInt32(const VARIANT& v, int32_t& out_val) noexcept {
    switch (v.vt) {
        case VT_UI1:
            out_val = static_cast<int32_t>(v.bVal);
            return true;
        case VT_I1:
            out_val = static_cast<int32_t>(v.cVal);
            return true;
        case VT_UI2:
            out_val = static_cast<int32_t>(v.uiVal);
            return true;
        case VT_I2:
            out_val = static_cast<int32_t>(v.iVal);
            return true;
        case VT_UI4:
        case VT_UINT:
            out_val = static_cast<int32_t>(v.ulVal);
            return true;
        case VT_I4:
        case VT_INT:
            out_val = static_cast<int32_t>(v.lVal);
            return true;
        default:
            return false;
    }
}

struct CachedPhysicalMonitorGroup {
    HMONITOR hmonitor = nullptr;
    std::vector<PHYSICAL_MONITOR> monitors;
    DWORD min_brightness = 0;
    DWORD max_brightness = 100;
    DWORD current_brightness = 100;
    bool supports_ddc_brightness = false;
};

} // namespace

// ============================================================================
// DisplayBrightnessService::Impl Definition
// ============================================================================

struct DisplayBrightnessService::Impl final {
    // Asynchronous WMI Event Sink for WmiMonitorBrightnessEvent
    class WmiBrightnessEventSink final : public IWbemObjectSink {
    public:
        explicit WmiBrightnessEventSink(Impl* owner) noexcept : owner_(owner) {}

        ULONG STDMETHODCALLTYPE AddRef() noexcept override {
            return ref_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        }

        ULONG STDMETHODCALLTYPE Release() noexcept override {
            const ULONG count = ref_count_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (count == 0) {
                delete this;
            }
            return count;
        }

        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) noexcept override {
            if (ppv == nullptr) {
                return E_POINTER;
            }
            if (::IsEqualIID(riid, __uuidof(IUnknown)) ||
                ::IsEqualIID(riid, __uuidof(IWbemObjectSink))) {
                *ppv = static_cast<IWbemObjectSink*>(this);
                AddRef();
                return S_OK;
            }
            *ppv = nullptr;
            return E_NOINTERFACE;
        }

        HRESULT STDMETHODCALLTYPE Indicate(
            LONG object_count,
            IWbemClassObject** object_array) noexcept override {
            Impl* owner = owner_.load(std::memory_order_acquire);
            if (owner == nullptr || object_array == nullptr || object_count <= 0) {
                return WBEM_S_NO_ERROR;
            }

            for (LONG i = 0; i < object_count; ++i) {
                IWbemClassObject* obj = object_array[i];
                if (obj == nullptr) {
                    continue;
                }
                ScopedVariant val;
                if (SUCCEEDED(obj->Get(L"Brightness", 0, val.Address(), nullptr, nullptr))) {
                    int32_t b_val = 0;
                    if (ExtractVariantInt32(val.Get(), b_val)) {
                        owner->OnWmiKernelBrightnessEvent(std::clamp(b_val, 0, 100));
                    }
                }
            }
            return WBEM_S_NO_ERROR;
        }

        HRESULT STDMETHODCALLTYPE SetStatus(LONG, HRESULT, BSTR, IWbemClassObject*) noexcept override {
            return WBEM_S_NO_ERROR;
        }

        void DetachOwner() noexcept {
            owner_.store(nullptr, std::memory_order_release);
        }

    private:
        std::atomic<ULONG> ref_count_{1};
        std::atomic<Impl*> owner_{nullptr};
    };

    Impl() = default;
    ~Impl() noexcept {
        Shutdown();
    }

    bool Initialize(StateChangedCallback callback) {
        {
            std::lock_guard lock(state_mutex_);
            if (callback) {
                state_changed_cb_ = std::move(callback);
            }
            if (target_monitor_ == nullptr) {
                target_monitor_ = GetPrimaryMonitorHandle();
            }
        }

        stop_requested_.store(false, std::memory_order_release);
        reprobe_requested_.store(true, std::memory_order_release);
        invalidate_handles_requested_.store(false, std::memory_order_release);
        has_pending_write_.store(false, std::memory_order_release);

        // Prime initial snapshot synchronously (~0.15ms via \\.\LCD) so the very first UI frame
        // renders the real panel brightness without waiting for async WMI initialization.
        TrySyncInternalLcdSnapshot();

        try {
            worker_thread_ = std::thread(&Impl::WorkerLoop, this);
            return true;
        } catch (...) {
            return false;
        }
    }

    void Shutdown() noexcept {
        stop_requested_.store(true, std::memory_order_release);
        worker_cv_.notify_all();
        if (worker_thread_.joinable()) {
            try {
                worker_thread_.join();
            } catch (...) {
            }
        }
    }

    void TrySyncInternalLcdSnapshot() noexcept {
        if (has_pending_write_.load(std::memory_order_acquire)) {
            return;
        }
        const uint64_t now_tick = ::GetTickCount64();
        const uint64_t last_suppressed =
            last_suppressed_write_tick_ms_.load(std::memory_order_acquire);
        if (last_suppressed != 0 && now_tick >= last_suppressed &&
            (now_tick - last_suppressed) <= kSuppressOsdWindowMs) {
            return;
        }

        HMONITOR active_mon = nullptr;
        {
            std::lock_guard lock(state_mutex_);
            if (target_monitor_ == nullptr) {
                target_monitor_ = GetPrimaryMonitorHandle();
            }
            active_mon = target_monitor_;
        }
        if (active_mon != GetPrimaryMonitorHandle()) {
            return;
        }

        int32_t lcd_percent = 100;
        if (!TryQueryInternalLcdBrightnessOnce(lcd_percent)) {
            return;
        }
        if (has_pending_write_.load(std::memory_order_acquire)) {
            return;
        }

        is_supported_.store(true, std::memory_order_release);
        brightness_percent_.store(lcd_percent, std::memory_order_release);

        std::lock_guard lock(state_mutex_);
        if (target_monitor_ == active_mon) {
            snapshot_.is_supported = true;
            snapshot_.backend = BrightnessBackend::InternalWmi;
            snapshot_.brightness_percent = lcd_percent;
            snapshot_.trigger_osd = false;
            snapshot_.active_monitor = active_mon;
            has_known_brightness_ = true;
        }
    }

    void OnWmiKernelBrightnessEvent(int32_t new_brightness_percent) noexcept {
        const uint64_t now_tick = ::GetTickCount64();
        const uint64_t last_suppressed =
            last_suppressed_write_tick_ms_.load(std::memory_order_acquire);
        const bool is_suppressed =
            (last_suppressed != 0 && now_tick >= last_suppressed &&
             (now_tick - last_suppressed) <= kSuppressOsdWindowMs);

        if (is_suppressed || has_pending_write_.load(std::memory_order_acquire)) {
            return;
        }

        brightness_percent_.store(new_brightness_percent, std::memory_order_release);
        is_supported_.store(true, std::memory_order_release);

        DisplayBrightnessSnapshot snap_copy;
        StateChangedCallback cb_copy;
        {
            std::lock_guard lock(state_mutex_);
            snapshot_.is_supported = true;
            snapshot_.backend = BrightnessBackend::InternalWmi;
            snapshot_.brightness_percent = new_brightness_percent;
            snapshot_.trigger_osd = true;
            has_known_brightness_ = true;
            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
        }

        if (cb_copy) {
            try {
                cb_copy(snap_copy);
            } catch (...) {
            }
        }
    }

    void ScheduleBrightnessWrite(
        int32_t brightness_percent,
        bool suppress_osd,
        HMONITOR target_monitor) noexcept {
        const int32_t clamped = std::clamp(brightness_percent, 0, 100);
        if (suppress_osd) {
            last_suppressed_write_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        }

        // Optimistic immediate state update so UI sliders render with zero latency
        brightness_percent_.store(clamped, std::memory_order_release);

        DisplayBrightnessSnapshot snap_copy;
        StateChangedCallback cb_copy;
        {
            std::lock_guard lock(state_mutex_);
            if (target_monitor != nullptr) {
                target_monitor_ = target_monitor;
                snapshot_.active_monitor = target_monitor;
            }
            snapshot_.brightness_percent = clamped;
            snapshot_.trigger_osd = !suppress_osd;
            snap_copy = snapshot_;
            if (!suppress_osd) {
                cb_copy = state_changed_cb_;
            }
        }

        if (cb_copy && snap_copy.is_supported) {
            try {
                cb_copy(snap_copy);
            } catch (...) {
            }
        }

        // Enqueue coalesced hardware write (only the latest value is kept)
        {
            std::lock_guard lock(worker_mutex_);
            pending_write_percent_ = clamped;
            pending_write_suppress_osd_ = suppress_osd;
            if (target_monitor != nullptr) {
                pending_write_monitor_ = target_monitor;
            }
            has_pending_write_.store(true, std::memory_order_release);
        }
        worker_cv_.notify_one();
    }

    void WorkerLoop() {
        const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool should_uninit_com = SUCCEEDED(co_hr);

        ComPtr<IWbemServices> wmi_services;
        ComPtr<WmiBrightnessEventSink> wmi_sink;

        // Connect to ROOT\WMI namespace
        ComPtr<IWbemLocator> locator;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_WbemLocator,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&locator))) &&
            locator) {
            ScopedBstr ns_wmi(L"ROOT\\WMI");
            if (SUCCEEDED(locator->ConnectServer(
                    ns_wmi.Get(),
                    nullptr,
                    nullptr,
                    nullptr,
                    0,
                    nullptr,
                    nullptr,
                    &wmi_services)) &&
                wmi_services) {
                (void)::CoSetProxyBlanket(
                    wmi_services.Get(),
                    RPC_C_AUTHN_WINNT,
                    RPC_C_AUTHZ_NONE,
                    nullptr,
                    RPC_C_AUTHN_LEVEL_CALL,
                    RPC_C_IMP_LEVEL_IMPERSONATE,
                    nullptr,
                    EOAC_NONE);

                wmi_sink.Attach(new WmiBrightnessEventSink(this));
                ScopedBstr wql_lang(L"WQL");
                ScopedBstr event_query(L"SELECT * FROM WmiMonitorBrightnessEvent");
                (void)wmi_services->ExecNotificationQueryAsync(
                    wql_lang.Get(),
                    event_query.Get(),
                    WBEM_FLAG_SEND_STATUS,
                    nullptr,
                    wmi_sink.Get());
            }
        }

        std::vector<CachedPhysicalMonitorGroup> ddc_cache;
        HANDLE lcd_handle = OpenInternalLcdDevice();
        bool internal_supported = (lcd_handle != INVALID_HANDLE_VALUE);

        auto close_lcd_handle = [&]() noexcept {
            if (lcd_handle != nullptr && lcd_handle != INVALID_HANDLE_VALUE) {
                ::CloseHandle(lcd_handle);
            }
            lcd_handle = INVALID_HANDLE_VALUE;
        };

        auto ensure_lcd_handle = [&]() noexcept -> HANDLE {
            if (lcd_handle == nullptr || lcd_handle == INVALID_HANDLE_VALUE) {
                lcd_handle = OpenInternalLcdDevice();
            }
            return lcd_handle;
        };

        auto destroy_ddc_cache = [&]() noexcept {
            for (auto& group : ddc_cache) {
                if (!group.monitors.empty()) {
                    (void)::DestroyPhysicalMonitors(
                        static_cast<DWORD>(group.monitors.size()),
                        group.monitors.data());
                    group.monitors.clear();
                }
            }
            ddc_cache.clear();
        };

        auto query_wmi_brightness = [&](int32_t& out_percent) noexcept -> bool {
            if (!wmi_services) {
                return false;
            }
            ScopedBstr wql_lang(L"WQL");
            ScopedBstr query_str(L"SELECT CurrentBrightness FROM WmiMonitorBrightness WHERE Active=TRUE");
            ComPtr<IEnumWbemClassObject> enumerator;
            if (FAILED(wmi_services->ExecQuery(
                    wql_lang.Get(),
                    query_str.Get(),
                    WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                    nullptr,
                    &enumerator)) ||
                !enumerator) {
                return false;
            }

            ComPtr<IWbemClassObject> obj;
            ULONG returned = 0;
            if (SUCCEEDED(enumerator->Next(2000, 1, &obj, &returned)) && returned > 0 && obj) {
                ScopedVariant val;
                if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, val.Address(), nullptr, nullptr))) {
                    int32_t b_val = 0;
                    if (ExtractVariantInt32(val.Get(), b_val)) {
                        out_percent = std::clamp(b_val, 0, 100);
                        return true;
                    }
                }
            }
            return false;
        };

        auto write_wmi_brightness = [&](int32_t target_percent) noexcept -> bool {
            if (!wmi_services) {
                return false;
            }
            ScopedBstr class_name(L"WmiMonitorBrightnessMethods");
            ComPtr<IWbemClassObject> method_class;
            if (FAILED(wmi_services->GetObject(
                    class_name.Get(), 0, nullptr, &method_class, nullptr)) ||
                !method_class) {
                return false;
            }

            ComPtr<IWbemClassObject> in_params_def;
            if (FAILED(method_class->GetMethod(
                    L"WmiSetBrightness", 0, &in_params_def, nullptr)) ||
                !in_params_def) {
                return false;
            }

            ComPtr<IWbemClassObject> in_params;
            if (FAILED(in_params_def->SpawnInstance(0, &in_params)) || !in_params) {
                return false;
            }

            VARIANT var_timeout{};
            var_timeout.vt = VT_I4;
            var_timeout.lVal = 0;
            (void)in_params->Put(L"Timeout", 0, &var_timeout, CIM_UINT32);

            VARIANT var_brightness{};
            var_brightness.vt = VT_UI1;
            var_brightness.bVal = static_cast<BYTE>(std::clamp(target_percent, 0, 100));
            (void)in_params->Put(L"Brightness", 0, &var_brightness, CIM_UINT8);

            ComPtr<IEnumWbemClassObject> inst_enum;
            if (FAILED(wmi_services->CreateInstanceEnum(
                    class_name.Get(),
                    WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                    nullptr,
                    &inst_enum)) ||
                !inst_enum) {
                return false;
            }

            bool any_succeeded = false;
            ScopedBstr method_name(L"WmiSetBrightness");
            while (true) {
                ComPtr<IWbemClassObject> inst;
                ULONG returned = 0;
                if (FAILED(inst_enum->Next(2000, 1, &inst, &returned)) || returned == 0 || !inst) {
                    break;
                }
                ScopedVariant path_var;
                if (SUCCEEDED(inst->Get(L"__PATH", 0, path_var.Address(), nullptr, nullptr)) &&
                    path_var.Get().vt == VT_BSTR && path_var.Get().bstrVal != nullptr) {
                    if (SUCCEEDED(wmi_services->ExecMethod(
                            path_var.Get().bstrVal,
                            method_name.Get(),
                            0,
                            nullptr,
                            in_params.Get(),
                            nullptr,
                            nullptr))) {
                        any_succeeded = true;
                    }
                }
            }
            return any_succeeded;
        };

        auto find_or_probe_ddc_group = [&](HMONITOR hmon) noexcept -> CachedPhysicalMonitorGroup* {
            if (hmon == nullptr) {
                hmon = GetPrimaryMonitorHandle();
            }
            for (auto& group : ddc_cache) {
                if (group.hmonitor == hmon) {
                    return &group;
                }
            }

            DWORD num_phys = 0;
            if (!::GetNumberOfPhysicalMonitorsFromHMONITOR(hmon, &num_phys) || num_phys == 0) {
                return nullptr;
            }

            CachedPhysicalMonitorGroup new_group{};
            new_group.hmonitor = hmon;
            new_group.monitors.resize(num_phys);
            if (!::GetPhysicalMonitorsFromHMONITOR(hmon, num_phys, new_group.monitors.data())) {
                return nullptr;
            }

            for (const auto& phys : new_group.monitors) {
                DWORD min_b = 0;
                DWORD cur_b = 0;
                DWORD max_b = 0;
                if (::GetMonitorBrightness(phys.hPhysicalMonitor, &min_b, &cur_b, &max_b) != FALSE &&
                    max_b > min_b) {
                    new_group.supports_ddc_brightness = true;
                    new_group.min_brightness = min_b;
                    new_group.max_brightness = max_b;
                    new_group.current_brightness = std::clamp(cur_b, min_b, max_b);
                    break;
                }
            }

            if (!new_group.supports_ddc_brightness) {
                if (!new_group.monitors.empty()) {
                    (void)::DestroyPhysicalMonitors(
                        static_cast<DWORD>(new_group.monitors.size()),
                        new_group.monitors.data());
                    new_group.monitors.clear();
                }
                // Do NOT negative-cache failed DDC/CI probes: external DP/HDMI monitors reject
                // I2C requests while blanked during refresh-rate / link-training transitions.
                return nullptr;
            }

            ddc_cache.push_back(std::move(new_group));
            return &ddc_cache.back();
        };

        auto query_internal_brightness = [&](int32_t& out_percent) noexcept -> bool {
            if (QueryLcdBrightnessWithHandle(ensure_lcd_handle(), out_percent)) {
                return true;
            }
            close_lcd_handle();
            if (QueryLcdBrightnessWithHandle(ensure_lcd_handle(), out_percent)) {
                return true;
            }
            return query_wmi_brightness(out_percent);
        };

        auto write_internal_brightness = [&](int32_t target_percent) noexcept -> bool {
            if (WriteLcdBrightnessWithHandle(ensure_lcd_handle(), target_percent)) {
                return true;
            }
            close_lcd_handle();
            if (WriteLcdBrightnessWithHandle(ensure_lcd_handle(), target_percent)) {
                return true;
            }
            return write_wmi_brightness(target_percent);
        };

        auto probe_capabilities = [&](bool suppress_unsupported_publish = false,
                                      bool preserve_pending_write_percent = false) noexcept -> bool {
            HMONITOR active_mon = nullptr;
            DisplayBrightnessSnapshot prev_snap{};
            bool had_known = false;
            {
                std::lock_guard lock(state_mutex_);
                if (target_monitor_ == nullptr) {
                    target_monitor_ = GetPrimaryMonitorHandle();
                }
                active_mon = target_monitor_;
                prev_snap = snapshot_;
                had_known = has_known_brightness_;
            }

            DisplayBrightnessSnapshot snap{};
            snap.active_monitor = active_mon;
            snap.brightness_percent = had_known ? prev_snap.brightness_percent : 100;

            // 1. Prefer direct \\.\LCD IOCTL (+ WMI fallback) for built-in laptop/Surface panels
            const bool is_primary = (active_mon == GetPrimaryMonitorHandle());
            int32_t internal_percent = snap.brightness_percent;
            if (is_primary && query_internal_brightness(internal_percent)) {
                internal_supported = true;
                snap.is_supported = true;
                snap.backend = BrightnessBackend::InternalWmi;
                snap.brightness_percent = internal_percent;
            } else {
                // 2. Try DDC/CI on target monitor
                if (auto* ddc_group = find_or_probe_ddc_group(active_mon);
                    ddc_group != nullptr && ddc_group->supports_ddc_brightness) {
                    snap.is_supported = true;
                    snap.backend = BrightnessBackend::ExternalDdcCi;
                    const DWORD span = ddc_group->max_brightness - ddc_group->min_brightness;
                    snap.brightness_percent = std::clamp(
                        static_cast<int32_t>(
                            ((ddc_group->current_brightness - ddc_group->min_brightness) * 100u + span / 2u) /
                            span),
                        0,
                        100);
                } else if (!is_primary && query_internal_brightness(internal_percent)) {
                    // Fallback to internal panel if external monitor does not support DDC/CI
                    internal_supported = true;
                    snap.is_supported = true;
                    snap.backend = BrightnessBackend::InternalWmi;
                    snap.brightness_percent = internal_percent;
                }
            }

            if (!snap.is_supported && suppress_unsupported_publish) {
                return false;
            }

            const bool write_pending_now =
                preserve_pending_write_percent ||
                has_pending_write_.load(std::memory_order_acquire);
            if (write_pending_now) {
                if (!snap.is_supported) {
                    return false;
                }
                // Keep the optimistic target brightness intact while updating live backend & support.
                is_supported_.store(true, std::memory_order_release);
                std::lock_guard lock(state_mutex_);
                snapshot_.is_supported = true;
                snapshot_.backend = snap.backend;
                snapshot_.active_monitor = snap.active_monitor;
                has_known_brightness_ = true;
                return true;
            }

            is_supported_.store(snap.is_supported, std::memory_order_release);
            brightness_percent_.store(snap.brightness_percent, std::memory_order_release);

            StateChangedCallback cb_copy;
            {
                std::lock_guard lock(state_mutex_);
                snapshot_ = snap;
                if (snap.is_supported) {
                    has_known_brightness_ = true;
                }
                cb_copy = state_changed_cb_;
            }
            if (cb_copy) {
                try {
                    cb_copy(snap);
                } catch (...) {
                }
            }
            return snap.is_supported;
        };

        while (!stop_requested_.load(std::memory_order_acquire)) {
            bool do_invalidate = false;
            bool do_reprobe = false;
            bool do_write = false;
            int32_t write_percent = 100;
            bool write_suppress_osd = true;
            HMONITOR write_monitor = nullptr;

            {
                std::unique_lock lock(worker_mutex_);
                worker_cv_.wait(lock, [this]() {
                    return stop_requested_.load(std::memory_order_relaxed) ||
                           invalidate_handles_requested_.load(std::memory_order_relaxed) ||
                           reprobe_requested_.load(std::memory_order_relaxed) ||
                           has_pending_write_.load(std::memory_order_relaxed);
                });

                if (stop_requested_.load(std::memory_order_relaxed)) {
                    break;
                }

                do_invalidate =
                    invalidate_handles_requested_.exchange(false, std::memory_order_acq_rel);
                do_reprobe = reprobe_requested_.exchange(false, std::memory_order_acq_rel);
                do_write = has_pending_write_.exchange(false, std::memory_order_acq_rel);
                if (do_write) {
                    write_percent = pending_write_percent_;
                    write_suppress_osd = pending_write_suppress_osd_;
                    write_monitor = pending_write_monitor_;
                }
            }

            if (do_invalidate) {
                // High-refresh external DP/HDMI monitors can take 1.5~3s to finish link training
                // after a refresh-rate change (e.g. 180Hz <-> 60Hz). Retry with bounded backoff
                // before declaring brightness unsupported, and absorb any pending writes queued
                // during the blackout so hardware brightness updates are never dropped.
                constexpr uint32_t kInvalidateRetryDelaysMs[] = {250u, 600u, 1000u, 1500u};
                const bool prev_was_supported = is_supported_.load(std::memory_order_acquire);
                bool probe_ok = false;
                int invalidate_resets = 0;

                destroy_ddc_cache();
                close_lcd_handle();

                for (size_t attempt = 0; attempt < std::size(kInvalidateRetryDelaysMs); ++attempt) {
                    {
                        std::unique_lock lock(worker_mutex_);
                        (void)worker_cv_.wait_for(
                            lock,
                            std::chrono::milliseconds(kInvalidateRetryDelaysMs[attempt]),
                            [this]() { return stop_requested_.load(std::memory_order_relaxed); });
                        if (stop_requested_.load(std::memory_order_relaxed)) {
                            break;
                        }
                        if (has_pending_write_.exchange(false, std::memory_order_acq_rel)) {
                            do_write = true;
                            write_percent = pending_write_percent_;
                            write_suppress_osd = pending_write_suppress_osd_;
                            write_monitor = pending_write_monitor_;
                        }
                        if (invalidate_handles_requested_.exchange(false, std::memory_order_acq_rel)) {
                            destroy_ddc_cache();
                            close_lcd_handle();
                            if (invalidate_resets < 2) {
                                ++invalidate_resets;
                                attempt = 0;
                            }
                        }
                    }

                    const bool is_last_attempt =
                        (attempt + 1u == std::size(kInvalidateRetryDelaysMs));
                    probe_ok = probe_capabilities(
                        /*suppress_unsupported_publish=*/prev_was_supported && !is_last_attempt,
                        /*preserve_pending_write_percent=*/do_write);
                    if (probe_ok) {
                        break;
                    }
                }
                if (stop_requested_.load(std::memory_order_relaxed)) {
                    break;
                }
                do_reprobe = false;
            }

            if (do_reprobe) {
                (void)probe_capabilities(false, do_write);
            }

            if (do_write && !stop_requested_.load(std::memory_order_acquire)) {
                HMONITOR target_mon = write_monitor;
                BrightnessBackend current_backend = BrightnessBackend::None;
                {
                    std::lock_guard lock(state_mutex_);
                    if (target_mon == nullptr) {
                        target_mon = target_monitor_;
                    }
                    current_backend = snapshot_.backend;
                }

                if (write_suppress_osd) {
                    last_suppressed_write_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
                }

                bool wrote_internal = false;
                if (current_backend == BrightnessBackend::InternalWmi ||
                    (internal_supported && target_mon == GetPrimaryMonitorHandle())) {
                    wrote_internal = write_internal_brightness(write_percent);
                }

                if (!wrote_internal) {
                    if (auto* ddc_group = find_or_probe_ddc_group(target_mon);
                        ddc_group != nullptr && ddc_group->supports_ddc_brightness) {
                        const DWORD span = ddc_group->max_brightness - ddc_group->min_brightness;
                        const DWORD raw_target =
                            ddc_group->min_brightness +
                            (span * static_cast<DWORD>(std::clamp(write_percent, 0, 100))) / 100u;

                        for (const auto& phys : ddc_group->monitors) {
                            (void)::SetMonitorBrightness(phys.hPhysicalMonitor, raw_target);
                        }
                        ddc_group->current_brightness = raw_target;

                        // I2C DDC/CI tail-coalescing throttle window (~45ms)
                        std::unique_lock lock(worker_mutex_);
                        (void)worker_cv_.wait_for(
                            lock,
                            std::chrono::milliseconds(kDdcCiThrottleIntervalMs),
                            [this]() { return stop_requested_.load(std::memory_order_relaxed); });
                    } else if (internal_supported) {
                        (void)write_internal_brightness(write_percent);
                    }
                }

                if (write_suppress_osd) {
                    last_suppressed_write_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
                }
            }
        }

        destroy_ddc_cache();
        close_lcd_handle();

        if (wmi_sink) {
            wmi_sink->DetachOwner();
            if (wmi_services) {
                (void)wmi_services->CancelAsyncCall(wmi_sink.Get());
            }
            wmi_sink.Reset();
        }
        wmi_services.Reset();
        locator.Reset();

        if (should_uninit_com) {
            ::CoUninitialize();
        }
    }

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> invalidate_handles_requested_{false};
    std::atomic<bool> reprobe_requested_{false};
    std::atomic<bool> has_pending_write_{false};

    std::atomic<bool> is_supported_{false};
    std::atomic<int32_t> brightness_percent_{100};
    std::atomic<uint64_t> last_suppressed_write_tick_ms_{0};

    std::mutex worker_mutex_;
    std::condition_variable worker_cv_;
    int32_t pending_write_percent_ = 100;
    bool pending_write_suppress_osd_ = true;
    HMONITOR pending_write_monitor_ = nullptr;
    std::thread worker_thread_;

    mutable std::mutex state_mutex_;
    HMONITOR target_monitor_ = nullptr;
    DisplayBrightnessSnapshot snapshot_;
    bool has_known_brightness_ = false;
    StateChangedCallback state_changed_cb_;
};

// ============================================================================
// DisplayBrightnessService Public Interface Forwarding
// ============================================================================

DisplayBrightnessService::DisplayBrightnessService() : impl_(std::make_unique<Impl>()) {}

DisplayBrightnessService::~DisplayBrightnessService() noexcept {
    Stop();
}

bool DisplayBrightnessService::Start(StateChangedCallback on_state_changed) {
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

void DisplayBrightnessService::Stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (impl_) {
        impl_->Shutdown();
    }
}

void DisplayBrightnessService::SetStateChangedCallback(StateChangedCallback callback) {
    std::lock_guard lock(impl_->state_mutex_);
    impl_->state_changed_cb_ = std::move(callback);
}

DisplayBrightnessSnapshot DisplayBrightnessService::GetSnapshot() const {
    std::lock_guard lock(impl_->state_mutex_);
    return impl_->snapshot_;
}

bool DisplayBrightnessService::IsSupported() const noexcept {
    return impl_->is_supported_.load(std::memory_order_acquire);
}

int32_t DisplayBrightnessService::GetBrightnessPercent() const noexcept {
    return impl_->brightness_percent_.load(std::memory_order_acquire);
}

void DisplayBrightnessService::SetTargetMonitor(HMONITOR monitor) {
    {
        std::lock_guard lock(impl_->state_mutex_);
        if (impl_->target_monitor_ == monitor) {
            return;
        }
        impl_->target_monitor_ = monitor;
    }
    RefreshStateAsync();
}

void DisplayBrightnessService::SetBrightnessPercent(
    int32_t brightness_percent,
    bool suppressOsd,
    HMONITOR target_monitor) {
    impl_->ScheduleBrightnessWrite(brightness_percent, suppressOsd, target_monitor);
}

void DisplayBrightnessService::StepBrightness(
    int32_t delta_percent,
    bool suppressOsd,
    HMONITOR target_monitor) {
    const int32_t current = GetBrightnessPercent();
    const int32_t target = std::clamp(current + delta_percent, 0, 100);
    impl_->ScheduleBrightnessWrite(target, suppressOsd, target_monitor);
}

void DisplayBrightnessService::OnDisplayChange() {
    impl_->invalidate_handles_requested_.store(true, std::memory_order_release);
    impl_->worker_cv_.notify_one();
}

void DisplayBrightnessService::RefreshStateAsync() {
    impl_->TrySyncInternalLcdSnapshot();
    impl_->reprobe_requested_.store(true, std::memory_order_release);
    impl_->worker_cv_.notify_one();
}

} // namespace liteshell::os
