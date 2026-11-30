#include "os/pch.h"
#include "os/services/NightLightService.h"

namespace liteshell::os {

namespace {

using PFN_InternalGetDeviceGammaCapability = BOOL(WINAPI*)(HDC hDC);
using PFN_InternalSetDeviceTemperature =
    BOOL(WINAPI*)(HDC hDC, float temperatureKelvin, DWORD reserved1, DWORD reserved2);

constexpr wchar_t kRegistrySubKey[] = L"Software\\LiteShell\\QuickSettings";
constexpr wchar_t kRegValueEnabled[] = L"NightLightEnabled";
constexpr wchar_t kRegValueKelvin[] = L"NightLightKelvin";

constexpr int32_t kKelvinStepPerPercent = 42; // (6000 - 1800) / 100
constexpr float kMinDriverKelvin = 1200.0f;
constexpr float kNeutralKelvinF = static_cast<float>(NightLightService::kNeutralKelvin);

constexpr int kTransitionSteps = 14;
constexpr auto kTransitionStepInterval = std::chrono::milliseconds(20); // ~280ms total

class ScopedDC final {
public:
    explicit ScopedDC(HDC hdc) noexcept : hdc_(hdc) {}
    ~ScopedDC() noexcept {
        if (hdc_ != nullptr) {
            (void)::DeleteDC(hdc_);
        }
    }

    ScopedDC(const ScopedDC&) = delete;
    ScopedDC& operator=(const ScopedDC&) = delete;

    [[nodiscard]] HDC Get() const noexcept { return hdc_; }
    [[nodiscard]] explicit operator bool() const noexcept { return hdc_ != nullptr; }

private:
    HDC hdc_ = nullptr;
};

struct GammaRamp {
    WORD red[256];
    WORD green[256];
    WORD blue[256];
};

// Tanner Helland Planckian color-temperature approximation, normalized so 6500K produces an
// exact neutral identity ramp and gently clamped so low temperatures remain readable.
void BuildGammaRampForKelvin(float kelvin, GammaRamp& out_ramp) noexcept {
    double r_mult = 1.0;
    double g_mult = 1.0;
    double b_mult = 1.0;

    if (kelvin < kNeutralKelvinF - 0.5f) {
        const double temp =
            static_cast<double>(std::clamp(kelvin, kMinDriverKelvin, kNeutralKelvinF)) / 100.0;

        // Reference values at 6500K (temp = 65.0) for exact neutral normalization
        constexpr double kRefGreen6500 = 254.1112775; // 99.4708025861 * ln(65) - 161.1195681661
        constexpr double kRefBlue6500 = 250.0419752;  // 138.5177312231 * ln(55) - 305.0447927307

        const double raw_g = 99.4708025861 * std::log(temp) - 161.1195681661;
        const double raw_b =
            (temp <= 19.0) ? 0.0 : (138.5177312231 * std::log(temp - 10.0) - 305.0447927307);

        r_mult = 1.0;
        g_mult = std::clamp(raw_g / kRefGreen6500, 0.38, 1.0);
        b_mult = std::clamp(raw_b / kRefBlue6500, 0.16, 1.0);
    }

    for (int i = 0; i < 256; ++i) {
        const double base = static_cast<double>(i) * 257.0;
        out_ramp.red[i] = static_cast<WORD>(std::clamp(std::lround(base * r_mult), 0L, 65535L));
        out_ramp.green[i] = static_cast<WORD>(std::clamp(std::lround(base * g_mult), 0L, 65535L));
        out_ramp.blue[i] = static_cast<WORD>(std::clamp(std::lround(base * b_mult), 0L, 65535L));
    }
}

BOOL CALLBACK CollectMonitorDevicesProc(
    HMONITOR hmon,
    HDC /*hdc*/,
    LPRECT /*rect*/,
    LPARAM lparam) noexcept {
    auto* devices = reinterpret_cast<std::vector<std::wstring>*>(lparam);
    if (devices == nullptr) {
        return FALSE;
    }

    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(hmon, &mi) != FALSE && mi.szDevice[0] != L'\0') {
        const std::wstring_view name(mi.szDevice);
        const bool exists = std::any_of(
            devices->begin(),
            devices->end(),
            [name](const std::wstring& item) { return item == name; });
        if (!exists) {
            try {
                devices->emplace_back(name);
            } catch (...) {
            }
        }
    }
    return TRUE;
}

std::vector<std::wstring> EnumerateMonitorDeviceNames() noexcept {
    std::vector<std::wstring> devices;
    devices.reserve(4);
    (void)::EnumDisplayMonitors(
        nullptr,
        nullptr,
        &CollectMonitorDevicesProc,
        reinterpret_cast<LPARAM>(&devices));
    return devices;
}

void LoadPersistedState(bool& out_enabled, int32_t& out_kelvin) noexcept {
    out_enabled = false;
    out_kelvin = NightLightService::kDefaultWarmKelvin;

    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kRegistrySubKey, 0, KEY_READ, &key) != ERROR_SUCCESS ||
        key == nullptr) {
        return;
    }

    DWORD enabled_dw = 0;
    DWORD enabled_size = sizeof(enabled_dw);
    if (::RegGetValueW(
            key,
            nullptr,
            kRegValueEnabled,
            RRF_RT_REG_DWORD,
            nullptr,
            &enabled_dw,
            &enabled_size) == ERROR_SUCCESS) {
        out_enabled = (enabled_dw != 0);
    }

    DWORD kelvin_dw = 0;
    DWORD kelvin_size = sizeof(kelvin_dw);
    if (::RegGetValueW(
            key,
            nullptr,
            kRegValueKelvin,
            RRF_RT_REG_DWORD,
            nullptr,
            &kelvin_dw,
            &kelvin_size) == ERROR_SUCCESS) {
        out_kelvin = std::clamp(
            static_cast<int32_t>(kelvin_dw),
            NightLightService::kMinWarmKelvin,
            NightLightService::kMaxWarmKelvin);
    }

    (void)::RegCloseKey(key);
}

void SavePersistedState(bool enabled, int32_t kelvin) noexcept {
    HKEY key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kRegistrySubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &key,
            nullptr) != ERROR_SUCCESS ||
        key == nullptr) {
        return;
    }

    const DWORD enabled_dw = enabled ? 1u : 0u;
    const DWORD kelvin_dw = static_cast<DWORD>(std::clamp(
        kelvin,
        NightLightService::kMinWarmKelvin,
        NightLightService::kMaxWarmKelvin));

    (void)::RegSetValueExW(
        key,
        kRegValueEnabled,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&enabled_dw),
        sizeof(enabled_dw));
    (void)::RegSetValueExW(
        key,
        kRegValueKelvin,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&kelvin_dw),
        sizeof(kelvin_dw));

    (void)::RegCloseKey(key);
}

} // namespace

// ============================================================================
// NightLightService::Impl Definition
// ============================================================================

struct NightLightService::Impl final {
    Impl() = default;
    ~Impl() noexcept {
        Shutdown();
    }

    bool Initialize(StateChangedCallback cb) {
        LoadMscmsExports();

        bool loaded_enabled = false;
        int32_t loaded_kelvin = kDefaultWarmKelvin;
        LoadPersistedState(loaded_enabled, loaded_kelvin);
        const int32_t loaded_strength = KelvinToStrengthPercent(loaded_kelvin);

        {
            std::lock_guard lock(mutex_);
            if (cb) {
                state_changed_cb_ = std::move(cb);
            }
            snapshot_.is_supported = true;
            snapshot_.enabled = loaded_enabled;
            snapshot_.temperature_kelvin = loaded_kelvin;
            snapshot_.strength_percent = loaded_strength;

            stop_requested_ = false;
            current_applied_kelvin_ = kNeutralKelvinF;
            target_kelvin_ = loaded_enabled ? static_cast<float>(loaded_kelvin) : kNeutralKelvinF;
            pending_apply_ = loaded_enabled;
            pending_animate_ = loaded_enabled;
            pending_persist_ = false;
            persist_enabled_ = loaded_enabled;
            persist_kelvin_ = loaded_kelvin;
            notify_initial_snapshot_ = (state_changed_cb_ != nullptr);
            ++request_generation_;
        }

        try {
            worker_thread_ = std::thread(&Impl::WorkerLoop, this);
            return true;
        } catch (...) {
            UnloadMscmsExports();
            return false;
        }
    }

    void Shutdown() noexcept {
        {
            std::lock_guard lock(mutex_);
            stop_requested_ = true;
        }
        cv_.notify_all();

        if (worker_thread_.joinable()) {
            try {
                worker_thread_.join();
            } catch (...) {
            }
        }

        // Flush any unpersisted preference change before releasing resources.
        bool flush_persist = false;
        bool flush_enabled = false;
        int32_t flush_kelvin = kDefaultWarmKelvin;
        {
            std::lock_guard lock(mutex_);
            if (pending_persist_) {
                flush_persist = true;
                flush_enabled = persist_enabled_;
                flush_kelvin = persist_kelvin_;
                pending_persist_ = false;
            }
        }
        if (flush_persist) {
            SavePersistedState(flush_enabled, flush_kelvin);
        }

        UnloadMscmsExports();
    }

    void SetEnabled(bool enabled, bool animate) {
        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.enabled == enabled) {
                return;
            }
            snapshot_.enabled = enabled;
            target_kelvin_ =
                enabled ? static_cast<float>(snapshot_.temperature_kelvin) : kNeutralKelvinF;
            pending_apply_ = true;
            pending_animate_ = animate;
            pending_persist_ = true;
            persist_enabled_ = enabled;
            persist_kelvin_ = snapshot_.temperature_kelvin;
            ++request_generation_;

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker;
            if (persist_sync) {
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(snap_copy.enabled, snap_copy.temperature_kelvin);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void ToggleEnabled(bool animate) {
        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;

        {
            std::lock_guard lock(mutex_);
            const bool next_enabled = !snapshot_.enabled;
            snapshot_.enabled = next_enabled;
            target_kelvin_ =
                next_enabled ? static_cast<float>(snapshot_.temperature_kelvin) : kNeutralKelvinF;
            pending_apply_ = true;
            pending_animate_ = animate;
            pending_persist_ = true;
            persist_enabled_ = next_enabled;
            persist_kelvin_ = snapshot_.temperature_kelvin;
            ++request_generation_;

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker;
            if (persist_sync) {
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(snap_copy.enabled, snap_copy.temperature_kelvin);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void SetStrengthPercent(int32_t strength_percent) {
        const int32_t clamped = std::clamp(strength_percent, 0, 100);
        const int32_t kelvin = StrengthPercentToKelvin(clamped);

        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.strength_percent == clamped && snapshot_.temperature_kelvin == kelvin) {
                return;
            }

            snapshot_.strength_percent = clamped;
            snapshot_.temperature_kelvin = kelvin;
            pending_persist_ = true;
            persist_enabled_ = snapshot_.enabled;
            persist_kelvin_ = kelvin;

            if (snapshot_.enabled) {
                target_kelvin_ = static_cast<float>(kelvin);
                pending_apply_ = true;
                pending_animate_ = false;
                ++request_generation_;
            }

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker;
            if (persist_sync) {
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(snap_copy.enabled, snap_copy.temperature_kelvin);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void OnDisplayChange() {
        bool should_notify = false;
        {
            std::lock_guard lock(mutex_);
            if (snapshot_.enabled && worker_thread_.joinable()) {
                target_kelvin_ = static_cast<float>(snapshot_.temperature_kelvin);
                pending_apply_ = true;
                pending_animate_ = false;
                ++request_generation_;
                should_notify = true;
            }
        }
        if (should_notify) {
            cv_.notify_one();
        }
    }

    void LoadMscmsExports() noexcept {
        if (mscms_module_ != nullptr) {
            return;
        }
        mscms_module_ = ::LoadLibraryExW(L"mscms.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mscms_module_ != nullptr) {
            pfn_get_gamma_cap_ = reinterpret_cast<PFN_InternalGetDeviceGammaCapability>(
                ::GetProcAddress(mscms_module_, "InternalGetDeviceGammaCapability"));
            pfn_set_temp_ = reinterpret_cast<PFN_InternalSetDeviceTemperature>(
                ::GetProcAddress(mscms_module_, "InternalSetDeviceTemperature"));
        }
    }

    void UnloadMscmsExports() noexcept {
        pfn_get_gamma_cap_ = nullptr;
        pfn_set_temp_ = nullptr;
        if (mscms_module_ != nullptr) {
            (void)::FreeLibrary(mscms_module_);
            mscms_module_ = nullptr;
        }
    }

    void ApplyTemperatureToAllMonitors(float kelvin) const noexcept {
        const float clamped_kelvin = std::clamp(kelvin, kMinDriverKelvin, kNeutralKelvinF);
        const std::vector<std::wstring> devices = EnumerateMonitorDeviceNames();
        if (devices.empty()) {
            return;
        }

        bool fallback_ramp_built = false;
        GammaRamp fallback_ramp{};

        for (const std::wstring& device : devices) {
            ScopedDC dc(::CreateDCW(L"DISPLAY", device.c_str(), nullptr, nullptr));
            if (!dc) {
                continue;
            }

            bool applied = false;
            if (pfn_set_temp_ != nullptr) {
                const bool gamma_capable =
                    (pfn_get_gamma_cap_ == nullptr) || (pfn_get_gamma_cap_(dc.Get()) != FALSE);
                if (gamma_capable && pfn_set_temp_(dc.Get(), clamped_kelvin, 0, 0) != FALSE) {
                    applied = true;
                }
            }

            if (!applied) {
                if (!fallback_ramp_built) {
                    BuildGammaRampForKelvin(clamped_kelvin, fallback_ramp);
                    fallback_ramp_built = true;
                }
                (void)::SetDeviceGammaRamp(dc.Get(), &fallback_ramp);
            }
        }
    }

    static void InvokeCallback(
        const StateChangedCallback& cb,
        const NightLightSnapshot& snap) noexcept {
        if (!cb) {
            return;
        }
        try {
            cb(snap);
        } catch (...) {
        }
    }

    void WorkerLoop() {
        {
            NightLightSnapshot init_snap{};
            StateChangedCallback init_cb;
            bool should_notify = false;
            {
                std::lock_guard lock(mutex_);
                if (notify_initial_snapshot_ && !stop_requested_) {
                    notify_initial_snapshot_ = false;
                    init_snap = snapshot_;
                    init_cb = state_changed_cb_;
                    should_notify = (init_cb != nullptr);
                }
            }
            if (should_notify) {
                InvokeCallback(init_cb, init_snap);
            }
        }

        while (true) {
            bool do_apply = false;
            bool do_animate = false;
            float target = kNeutralKelvinF;
            uint64_t gen = 0;

            bool do_persist = false;
            bool persist_enabled = false;
            int32_t persist_kelvin = kDefaultWarmKelvin;

            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stop_requested_ || pending_apply_ || pending_persist_;
                });

                if (stop_requested_) {
                    if (pending_persist_) {
                        do_persist = true;
                        persist_enabled = persist_enabled_;
                        persist_kelvin = persist_kelvin_;
                        pending_persist_ = false;
                    }
                    lock.unlock();
                    if (do_persist) {
                        SavePersistedState(persist_enabled, persist_kelvin);
                    }
                    break;
                }

                if (pending_apply_) {
                    do_apply = true;
                    do_animate = pending_animate_;
                    target = target_kelvin_;
                    gen = request_generation_;
                    pending_apply_ = false;
                    pending_animate_ = false;
                }

                if (pending_persist_) {
                    do_persist = true;
                    persist_enabled = persist_enabled_;
                    persist_kelvin = persist_kelvin_;
                    pending_persist_ = false;
                }
            }

            if (do_apply) {
                const float start_kelvin = current_applied_kelvin_;
                if (!do_animate || std::fabs(target - start_kelvin) < 1.0f) {
                    ApplyTemperatureToAllMonitors(target);
                    current_applied_kelvin_ = target;
                    if (do_persist) {
                        SavePersistedState(persist_enabled, persist_kelvin);
                        do_persist = false;
                    }
                } else {
                    if (do_persist) {
                        SavePersistedState(persist_enabled, persist_kelvin);
                        do_persist = false;
                    }
                    for (int step = 1; step <= kTransitionSteps; ++step) {
                        const float t =
                            static_cast<float>(step) / static_cast<float>(kTransitionSteps);
                        const float eased = t * t * (3.0f - 2.0f * t);
                        const float step_kelvin = start_kelvin + (target - start_kelvin) * eased;

                        ApplyTemperatureToAllMonitors(step_kelvin);
                        current_applied_kelvin_ = step_kelvin;

                        if (step < kTransitionSteps) {
                            std::unique_lock lock(mutex_);
                            const bool interrupted = cv_.wait_for(
                                lock,
                                kTransitionStepInterval,
                                [this, gen]() {
                                    return stop_requested_ || request_generation_ != gen;
                                });
                            if (interrupted) {
                                break;
                            }
                        }
                    }
                }
            }

            if (do_persist) {
                SavePersistedState(persist_enabled, persist_kelvin);
            }
        }
    }

    HMODULE mscms_module_ = nullptr;
    PFN_InternalGetDeviceGammaCapability pfn_get_gamma_cap_ = nullptr;
    PFN_InternalSetDeviceTemperature pfn_set_temp_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_thread_;

    NightLightSnapshot snapshot_{};
    StateChangedCallback state_changed_cb_;

    float current_applied_kelvin_ = kNeutralKelvinF;
    float target_kelvin_ = kNeutralKelvinF;
    bool stop_requested_ = false;
    bool pending_apply_ = false;
    bool pending_animate_ = false;
    bool pending_persist_ = false;
    bool persist_enabled_ = false;
    int32_t persist_kelvin_ = kDefaultWarmKelvin;
    bool notify_initial_snapshot_ = false;
    uint64_t request_generation_ = 0;
};

// ============================================================================
// NightLightService Public Interface
// ============================================================================

NightLightService::NightLightService() : impl_(std::make_unique<Impl>()) {}

NightLightService::~NightLightService() noexcept {
    Stop();
}

bool NightLightService::Start(StateChangedCallback cb) {
    if (running_.load(std::memory_order_acquire)) {
        if (cb) {
            SetStateChangedCallback(std::move(cb));
        }
        return true;
    }
    if (impl_->Initialize(std::move(cb))) {
        running_.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

void NightLightService::Stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (impl_) {
        impl_->Shutdown();
    }
}

void NightLightService::SetStateChangedCallback(StateChangedCallback cb) {
    std::lock_guard lock(impl_->mutex_);
    impl_->state_changed_cb_ = std::move(cb);
}

NightLightSnapshot NightLightService::GetSnapshot() const {
    std::lock_guard lock(impl_->mutex_);
    return impl_->snapshot_;
}

void NightLightService::SetEnabled(bool enabled, bool animate) {
    impl_->SetEnabled(enabled, animate);
}

void NightLightService::ToggleEnabled(bool animate) {
    impl_->ToggleEnabled(animate);
}

void NightLightService::SetStrengthPercent(int32_t strength_percent) {
    impl_->SetStrengthPercent(strength_percent);
}

void NightLightService::OnDisplayChange() {
    impl_->OnDisplayChange();
}

int32_t NightLightService::StrengthPercentToKelvin(int32_t strength_percent) noexcept {
    const int32_t clamped = std::clamp(strength_percent, 0, 100);
    return kMaxWarmKelvin - (clamped * kKelvinStepPerPercent);
}

int32_t NightLightService::KelvinToStrengthPercent(int32_t kelvin) noexcept {
    const int32_t clamped = std::clamp(kelvin, kMinWarmKelvin, kMaxWarmKelvin);
    return std::clamp(
        (kMaxWarmKelvin - clamped + (kKelvinStepPerPercent / 2)) / kKelvinStepPerPercent,
        0,
        100);
}

} // namespace liteshell::os
