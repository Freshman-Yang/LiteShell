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
constexpr wchar_t kRegValueScheduleEnabled[] = L"NightLightScheduleEnabled";
constexpr wchar_t kRegValueScheduleStartHour[] = L"NightLightScheduleStartHour";
constexpr wchar_t kRegValueScheduleEndHour[] = L"NightLightScheduleEndHour";

constexpr int32_t kKelvinStepPerPercent = 42; // (6000 - 1800) / 100
constexpr float kMinDriverKelvin = 1200.0f;
constexpr float kNeutralKelvinF = static_cast<float>(NightLightService::kNeutralKelvin);

constexpr int kTransitionSteps = 14;
constexpr auto kTransitionStepInterval = std::chrono::milliseconds(20); // ~280ms total

[[nodiscard]] constexpr int32_t NormalizeHour(int32_t h) noexcept {
    return ((h % 24) + 24) % 24;
}

[[nodiscard]] bool IsHourInWindow(int32_t hour, int32_t start_hour, int32_t end_hour) noexcept {
    if (start_hour == end_hour) {
        return false;
    }
    return (start_hour < end_hour)
        ? (hour >= start_hour && hour < end_hour)
        : (hour >= start_hour || hour < end_hour);
}

[[nodiscard]] uint32_t MsUntilNextBoundary(
    const SYSTEMTIME& local, int32_t start_hour, int32_t end_hour, bool in_window) noexcept {
    constexpr int64_t kMsPerDay = 86400000LL;
    const int64_t now_ms =
        ((static_cast<int64_t>(local.wHour) * 60LL + local.wMinute) * 60LL + local.wSecond) * 1000LL +
        local.wMilliseconds;
    const int64_t target_ms = static_cast<int64_t>(in_window ? end_hour : start_hour) * 3600000LL;
    int64_t delta = target_ms - now_ms;
    if (delta <= 0) {
        delta += kMsPerDay;
    }
    return static_cast<uint32_t>(std::clamp<int64_t>(delta + 100LL, 250LL, 60000LL));
}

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

struct PersistedNightLightState {
    bool manual_enabled = false;
    int32_t kelvin = NightLightService::kDefaultWarmKelvin;
    bool schedule_enabled = false;
    int32_t schedule_start_hour = NightLightService::kDefaultScheduleStartHour;
    int32_t schedule_end_hour = NightLightService::kDefaultScheduleEndHour;
};

void LoadPersistedState(PersistedNightLightState& out) noexcept {
    out = {};

    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kRegistrySubKey, 0, KEY_READ, &key) != ERROR_SUCCESS ||
        key == nullptr) {
        return;
    }

    auto read_dword = [key](const wchar_t* name, DWORD& value) noexcept -> bool {
        DWORD sz = sizeof(value);
        return ::RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &value, &sz) == ERROR_SUCCESS;
    };

    DWORD dw = 0;
    if (read_dword(kRegValueEnabled, dw)) {
        out.manual_enabled = (dw != 0);
    }
    if (read_dword(kRegValueKelvin, dw)) {
        out.kelvin = std::clamp(
            static_cast<int32_t>(dw),
            NightLightService::kMinWarmKelvin,
            NightLightService::kMaxWarmKelvin);
    }
    if (read_dword(kRegValueScheduleEnabled, dw)) {
        out.schedule_enabled = (dw != 0);
    }
    if (read_dword(kRegValueScheduleStartHour, dw)) {
        out.schedule_start_hour = NormalizeHour(static_cast<int32_t>(dw));
    }
    if (read_dword(kRegValueScheduleEndHour, dw)) {
        out.schedule_end_hour = NormalizeHour(static_cast<int32_t>(dw));
    }
    if (out.schedule_start_hour == out.schedule_end_hour) {
        out.schedule_end_hour = (out.schedule_start_hour + 10) % 24;
    }

    (void)::RegCloseKey(key);
}

void SavePersistedState(const PersistedNightLightState& state) noexcept {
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

    auto write_dword = [key](const wchar_t* name, DWORD value) noexcept {
        (void)::RegSetValueExW(
            key,
            name,
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&value),
            sizeof(value));
    };

    const int32_t start_h = NormalizeHour(state.schedule_start_hour);
    int32_t end_h = NormalizeHour(state.schedule_end_hour);
    if (start_h == end_h) {
        end_h = (start_h + 10) % 24;
    }

    write_dword(kRegValueEnabled, state.manual_enabled ? 1u : 0u);
    write_dword(
        kRegValueKelvin,
        static_cast<DWORD>(std::clamp(
            state.kelvin,
            NightLightService::kMinWarmKelvin,
            NightLightService::kMaxWarmKelvin)));
    write_dword(kRegValueScheduleEnabled, state.schedule_enabled ? 1u : 0u);
    write_dword(kRegValueScheduleStartHour, static_cast<DWORD>(start_h));
    write_dword(kRegValueScheduleEndHour, static_cast<DWORD>(end_h));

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

    void QueuePersistLocked() noexcept {
        pending_persist_ = true;
        persist_state_.manual_enabled = manual_enabled_;
        persist_state_.kelvin = snapshot_.temperature_kelvin;
        persist_state_.schedule_enabled = snapshot_.schedule_enabled;
        persist_state_.schedule_start_hour = snapshot_.schedule_start_hour;
        persist_state_.schedule_end_hour = snapshot_.schedule_end_hour;
    }

    bool Initialize(StateChangedCallback cb) {
        LoadMscmsExports();

        PersistedNightLightState loaded{};
        LoadPersistedState(loaded);
        const int32_t loaded_strength = KelvinToStrengthPercent(loaded.kelvin);

        SYSTEMTIME st{};
        ::GetLocalTime(&st);

        {
            std::lock_guard lock(mutex_);
            if (cb) {
                state_changed_cb_ = std::move(cb);
            }
            manual_enabled_ = loaded.manual_enabled;
            bool initial_enabled = manual_enabled_;
            if (loaded.schedule_enabled && loaded.schedule_start_hour != loaded.schedule_end_hour) {
                const bool in_win = IsHourInWindow(
                    static_cast<int32_t>(st.wHour),
                    loaded.schedule_start_hour,
                    loaded.schedule_end_hour);
                last_schedule_in_window_ = in_win;
                initial_enabled = in_win;
            } else {
                last_schedule_in_window_.reset();
            }

            snapshot_.is_supported = true;
            snapshot_.enabled = initial_enabled;
            snapshot_.temperature_kelvin = loaded.kelvin;
            snapshot_.strength_percent = loaded_strength;
            snapshot_.schedule_enabled = loaded.schedule_enabled;
            snapshot_.schedule_start_hour = loaded.schedule_start_hour;
            snapshot_.schedule_end_hour = loaded.schedule_end_hour;

            stop_requested_ = false;
            current_applied_kelvin_ = kNeutralKelvinF;
            target_kelvin_ = initial_enabled ? static_cast<float>(loaded.kelvin) : kNeutralKelvinF;
            pending_apply_ = initial_enabled;
            pending_animate_ = initial_enabled;
            pending_persist_ = false;
            pending_schedule_check_ = false;
            persist_state_ = loaded;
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
        PersistedNightLightState flush_state{};
        {
            std::lock_guard lock(mutex_);
            if (pending_persist_) {
                flush_persist = true;
                flush_state = persist_state_;
                pending_persist_ = false;
            }
        }
        if (flush_persist) {
            SavePersistedState(flush_state);
        }

        UnloadMscmsExports();
    }

    void ApplyManualEnabledLocked(bool next_enabled, bool animate) noexcept {
        if (!snapshot_.schedule_enabled || snapshot_.schedule_start_hour == snapshot_.schedule_end_hour) {
            manual_enabled_ = next_enabled;
            QueuePersistLocked();
        } else if (!next_enabled && manual_enabled_) {
            manual_enabled_ = false;
            QueuePersistLocked();
        }

        snapshot_.enabled = next_enabled;
        target_kelvin_ =
            next_enabled ? static_cast<float>(snapshot_.temperature_kelvin) : kNeutralKelvinF;
        pending_apply_ = true;
        pending_animate_ = animate;
        ++request_generation_;
    }

    void SetEnabled(bool enabled, bool animate) {
        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;
        PersistedNightLightState sync_state{};

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.enabled == enabled) {
                return;
            }
            ApplyManualEnabledLocked(enabled, animate);

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker && pending_persist_;
            if (persist_sync) {
                sync_state = persist_state_;
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(sync_state);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void ToggleEnabled(bool animate) {
        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;
        PersistedNightLightState sync_state{};

        {
            std::lock_guard lock(mutex_);
            ApplyManualEnabledLocked(!snapshot_.enabled, animate);

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker && pending_persist_;
            if (persist_sync) {
                sync_state = persist_state_;
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(sync_state);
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
        PersistedNightLightState sync_state{};

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.strength_percent == clamped && snapshot_.temperature_kelvin == kelvin) {
                return;
            }

            snapshot_.strength_percent = clamped;
            snapshot_.temperature_kelvin = kelvin;
            QueuePersistLocked();

            if (snapshot_.enabled) {
                target_kelvin_ = static_cast<float>(kelvin);
                pending_apply_ = true;
                pending_animate_ = false;
                ++request_generation_;
            }

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker && pending_persist_;
            if (persist_sync) {
                sync_state = persist_state_;
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(sync_state);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void SetScheduleEnabled(bool enabled) {
        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;
        PersistedNightLightState sync_state{};

        SYSTEMTIME st{};
        ::GetLocalTime(&st);

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.schedule_enabled == enabled) {
                return;
            }
            bool next_enabled = false;
            if (enabled) {
                manual_enabled_ = false;
                const bool in_win = IsHourInWindow(
                    static_cast<int32_t>(st.wHour),
                    snapshot_.schedule_start_hour,
                    snapshot_.schedule_end_hour);
                last_schedule_in_window_ = in_win;
                next_enabled = in_win;
            } else {
                const bool keep_manual_on =
                    (snapshot_.enabled && !last_schedule_in_window_.value_or(false));
                manual_enabled_ = keep_manual_on;
                last_schedule_in_window_.reset();
                next_enabled = manual_enabled_;
            }

            snapshot_.schedule_enabled = enabled;
            if (next_enabled != snapshot_.enabled) {
                snapshot_.enabled = next_enabled;
                target_kelvin_ =
                    next_enabled ? static_cast<float>(snapshot_.temperature_kelvin) : kNeutralKelvinF;
                pending_apply_ = true;
                pending_animate_ = true;
                ++request_generation_;
            }
            QueuePersistLocked();

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker && pending_persist_;
            if (persist_sync) {
                sync_state = persist_state_;
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(sync_state);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void SetScheduleHours(int32_t start_hour, int32_t end_hour) {
        const int32_t s = NormalizeHour(start_hour);
        const int32_t e = NormalizeHour(end_hour);
        if (s == e) {
            return;
        }

        NightLightSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool notify_worker = false;
        bool persist_sync = false;
        PersistedNightLightState sync_state{};

        SYSTEMTIME st{};
        ::GetLocalTime(&st);

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.schedule_start_hour == s && snapshot_.schedule_end_hour == e) {
                return;
            }
            snapshot_.schedule_start_hour = s;
            snapshot_.schedule_end_hour = e;

            if (snapshot_.schedule_enabled) {
                const bool in_win = IsHourInWindow(static_cast<int32_t>(st.wHour), s, e);
                last_schedule_in_window_ = in_win;
                if (in_win != snapshot_.enabled) {
                    snapshot_.enabled = in_win;
                    target_kelvin_ =
                        in_win ? static_cast<float>(snapshot_.temperature_kelvin) : kNeutralKelvinF;
                    pending_apply_ = true;
                    pending_animate_ = true;
                    ++request_generation_;
                }
            }
            QueuePersistLocked();

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            notify_worker = worker_thread_.joinable();
            persist_sync = !notify_worker && pending_persist_;
            if (persist_sync) {
                sync_state = persist_state_;
                pending_persist_ = false;
            }
        }

        if (notify_worker) {
            cv_.notify_one();
        } else if (persist_sync) {
            SavePersistedState(sync_state);
        }

        InvokeCallback(cb_copy, snap_copy);
    }

    void OnTimeChanged() {
        bool should_notify = false;
        {
            std::lock_guard lock(mutex_);
            if (snapshot_.schedule_enabled && worker_thread_.joinable()) {
                pending_schedule_check_ = true;
                should_notify = true;
            }
        }
        if (should_notify) {
            cv_.notify_one();
        }
    }

    void OnDisplayChange() {
        bool should_notify = false;
        {
            std::lock_guard lock(mutex_);
            if (worker_thread_.joinable()) {
                if (snapshot_.schedule_enabled) {
                    pending_schedule_check_ = true;
                    should_notify = true;
                }
                if (snapshot_.enabled) {
                    target_kelvin_ = static_cast<float>(snapshot_.temperature_kelvin);
                    pending_apply_ = true;
                    pending_animate_ = false;
                    ++request_generation_;
                    should_notify = true;
                }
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
            PersistedNightLightState persist_copy{};

            bool notify_schedule_change = false;
            NightLightSnapshot schedule_snap_copy{};
            StateChangedCallback schedule_cb_copy;

            {
                std::unique_lock lock(mutex_);
                auto has_work = [this]() {
                    return stop_requested_ || pending_apply_ || pending_persist_ || pending_schedule_check_;
                };

                if (!has_work()) {
                    if (snapshot_.schedule_enabled &&
                        snapshot_.schedule_start_hour != snapshot_.schedule_end_hour) {
                        SYSTEMTIME st{};
                        ::GetLocalTime(&st);
                        const bool in_win = IsHourInWindow(
                            static_cast<int32_t>(st.wHour),
                            snapshot_.schedule_start_hour,
                            snapshot_.schedule_end_hour);
                        if (last_schedule_in_window_.has_value() &&
                            *last_schedule_in_window_ == in_win) {
                            const uint32_t wait_ms = MsUntilNextBoundary(
                                st, snapshot_.schedule_start_hour, snapshot_.schedule_end_hour, in_win);
                            (void)cv_.wait_for(lock, std::chrono::milliseconds(wait_ms), has_work);
                        }
                    } else {
                        cv_.wait(lock, has_work);
                    }
                }

                if (stop_requested_) {
                    if (pending_persist_) {
                        do_persist = true;
                        persist_copy = persist_state_;
                        pending_persist_ = false;
                    }
                    lock.unlock();
                    if (do_persist) {
                        SavePersistedState(persist_copy);
                    }
                    break;
                }

                pending_schedule_check_ = false;
                if (snapshot_.schedule_enabled &&
                    snapshot_.schedule_start_hour != snapshot_.schedule_end_hour) {
                    SYSTEMTIME st{};
                    ::GetLocalTime(&st);
                    const bool in_win = IsHourInWindow(
                        static_cast<int32_t>(st.wHour),
                        snapshot_.schedule_start_hour,
                        snapshot_.schedule_end_hour);
                    if (!last_schedule_in_window_.has_value() || *last_schedule_in_window_ != in_win) {
                        last_schedule_in_window_ = in_win;
                        if (in_win != snapshot_.enabled) {
                            snapshot_.enabled = in_win;
                            target_kelvin_ = in_win
                                ? static_cast<float>(snapshot_.temperature_kelvin)
                                : kNeutralKelvinF;
                            pending_apply_ = true;
                            pending_animate_ = true;
                            ++request_generation_;
                            notify_schedule_change = (state_changed_cb_ != nullptr);
                            schedule_snap_copy = snapshot_;
                            schedule_cb_copy = state_changed_cb_;
                        }
                    }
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
                    persist_copy = persist_state_;
                    pending_persist_ = false;
                }
            }

            if (notify_schedule_change) {
                InvokeCallback(schedule_cb_copy, schedule_snap_copy);
            }

            if (do_apply) {
                const float start_kelvin = current_applied_kelvin_;
                if (!do_animate || std::fabs(target - start_kelvin) < 1.0f) {
                    ApplyTemperatureToAllMonitors(target);
                    current_applied_kelvin_ = target;
                    if (do_persist) {
                        SavePersistedState(persist_copy);
                        do_persist = false;
                    }
                } else {
                    if (do_persist) {
                        SavePersistedState(persist_copy);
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
                SavePersistedState(persist_copy);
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
    bool manual_enabled_ = false;
    std::optional<bool> last_schedule_in_window_;

    float current_applied_kelvin_ = kNeutralKelvinF;
    float target_kelvin_ = kNeutralKelvinF;
    bool stop_requested_ = false;
    bool pending_apply_ = false;
    bool pending_animate_ = false;
    bool pending_persist_ = false;
    bool pending_schedule_check_ = false;
    PersistedNightLightState persist_state_{};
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

void NightLightService::SetScheduleEnabled(bool enabled) {
    impl_->SetScheduleEnabled(enabled);
}

void NightLightService::SetScheduleHours(int32_t start_hour, int32_t end_hour) {
    impl_->SetScheduleHours(start_hour, end_hour);
}

void NightLightService::OnTimeChanged() {
    impl_->OnTimeChanged();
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
