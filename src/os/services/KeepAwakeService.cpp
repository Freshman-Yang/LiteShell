#include "os/pch.h"
#include "os/services/KeepAwakeService.h"

namespace liteshell::os {

namespace {

constexpr wchar_t kRegistrySubKey[] = L"Software\\LiteShell\\QuickSettings";
constexpr wchar_t kRegValueIndefinite[] = L"KeepAwakeIndefinite";
constexpr wchar_t kRegValueKeepScreenOn[] = L"KeepAwakeKeepScreenOn";
constexpr wchar_t kPowerRequestReason[] = L"LiteShell Keep Awake";

constexpr uint64_t kMsPerMinute = 60000ULL;
constexpr uint64_t kTimerPollIntervalMs = 15000ULL;
constexpr int64_t kFileTimeTicksPerMs = 10000LL;

[[nodiscard]] bool IsValidPowerHandle(HANDLE handle) noexcept {
    return handle != nullptr && handle != INVALID_HANDLE_VALUE;
}

[[nodiscard]] uint32_t ComputeRemainingMinutes(uint64_t remaining_ms) noexcept {
    if (remaining_ms == 0) {
        return 0;
    }
    const uint64_t rounded = (remaining_ms + (kMsPerMinute - 1ULL)) / kMsPerMinute;
    return static_cast<uint32_t>(
        std::min<uint64_t>(rounded, static_cast<uint64_t>(KeepAwakeService::kMaxIntervalMinutes)));
}

void LoadPersistedState(bool& out_indefinite, bool& out_keep_screen_on) noexcept {
    out_indefinite = false;
    out_keep_screen_on = true;

    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kRegistrySubKey, 0, KEY_READ, &key) != ERROR_SUCCESS ||
        key == nullptr) {
        return;
    }

    DWORD indefinite_dw = 0;
    DWORD indefinite_size = sizeof(indefinite_dw);
    if (::RegGetValueW(
            key,
            nullptr,
            kRegValueIndefinite,
            RRF_RT_REG_DWORD,
            nullptr,
            &indefinite_dw,
            &indefinite_size) == ERROR_SUCCESS) {
        out_indefinite = (indefinite_dw != 0);
    }

    DWORD screen_on_dw = 1;
    DWORD screen_on_size = sizeof(screen_on_dw);
    if (::RegGetValueW(
            key,
            nullptr,
            kRegValueKeepScreenOn,
            RRF_RT_REG_DWORD,
            nullptr,
            &screen_on_dw,
            &screen_on_size) == ERROR_SUCCESS) {
        out_keep_screen_on = (screen_on_dw != 0);
    }

    (void)::RegCloseKey(key);
}

void SavePersistedState(bool indefinite, bool keep_screen_on) noexcept {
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

    const DWORD indefinite_dw = indefinite ? 1u : 0u;
    const DWORD screen_on_dw = keep_screen_on ? 1u : 0u;

    (void)::RegSetValueExW(
        key,
        kRegValueIndefinite,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&indefinite_dw),
        sizeof(indefinite_dw));
    (void)::RegSetValueExW(
        key,
        kRegValueKeepScreenOn,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&screen_on_dw),
        sizeof(screen_on_dw));

    (void)::RegCloseKey(key);
}

} // namespace

// ============================================================================
// KeepAwakeService::Impl Definition
// ============================================================================

struct KeepAwakeService::Impl final {
    Impl() = default;
    ~Impl() noexcept {
        Shutdown();
    }

    bool Initialize(StateChangedCallback cb) {
        bool loaded_indefinite = false;
        bool loaded_keep_screen_on = true;
        LoadPersistedState(loaded_indefinite, loaded_keep_screen_on);

        PTP_TIMER new_timer = ::CreateThreadpoolTimer(&Impl::OnTimerCallback, this, nullptr);
        if (new_timer == nullptr) {
            return false;
        }

        KeepAwakeSnapshot init_snap{};
        StateChangedCallback init_cb;

        {
            std::lock_guard lock(mutex_);
            stopping_ = false;
            timer_ = new_timer;

            if (cb) {
                state_changed_cb_ = std::move(cb);
            }

            snapshot_.mode = loaded_indefinite ? KeepAwakeMode::Indefinite : KeepAwakeMode::Off;
            snapshot_.keep_screen_on = loaded_keep_screen_on;
            snapshot_.total_minutes = 0;
            snapshot_.remaining_minutes = 0;
            target_tick_ms_ = 0;

            EnsurePowerRequestHandleLocked();
            SyncPowerRequestsLocked(snapshot_.IsActive(), snapshot_.keep_screen_on);

            init_snap = snapshot_;
            init_cb = state_changed_cb_;
        }

        InvokeCallback(init_cb, init_snap);
        return true;
    }

    void Shutdown() noexcept {
        PTP_TIMER timer_to_close = nullptr;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            timer_to_close = timer_;
            if (timer_to_close != nullptr) {
                ::SetThreadpoolTimer(timer_to_close, nullptr, 0, 0);
            }
        }

        if (timer_to_close != nullptr) {
            ::WaitForThreadpoolTimerCallbacks(timer_to_close, TRUE);
            ::CloseThreadpoolTimer(timer_to_close);
        }

        {
            std::lock_guard lock(mutex_);
            timer_ = nullptr;
            target_tick_ms_ = 0;
            ClearAllPowerRequestsLocked();
            ClosePowerRequestHandleLocked();
        }
    }

    [[nodiscard]] KeepAwakeSnapshot GetSnapshot() const {
        std::lock_guard lock(mutex_);
        KeepAwakeSnapshot snap = snapshot_;
        if (snap.mode == KeepAwakeMode::Interval) {
            const uint64_t now = ::GetTickCount64();
            if (now >= target_tick_ms_) {
                snap.mode = KeepAwakeMode::Off;
                snap.total_minutes = 0;
                snap.remaining_minutes = 0;
            } else {
                snap.remaining_minutes = ComputeRemainingMinutes(target_tick_ms_ - now);
            }
        }
        return snap;
    }

    void ToggleIndefinite() {
        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool persist_indefinite = false;
        bool persist_screen_on = true;

        {
            std::lock_guard lock(mutex_);
            const bool activate = (snapshot_.mode == KeepAwakeMode::Off);
            snapshot_.mode = activate ? KeepAwakeMode::Indefinite : KeepAwakeMode::Off;
            snapshot_.total_minutes = 0;
            snapshot_.remaining_minutes = 0;
            target_tick_ms_ = 0;

            DisarmTimerLocked();
            SyncPowerRequestsLocked(activate, snapshot_.keep_screen_on);

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            persist_indefinite = activate;
            persist_screen_on = snapshot_.keep_screen_on;
        }

        SavePersistedState(persist_indefinite, persist_screen_on);
        InvokeCallback(cb_copy, snap_copy);
    }

    void SetOff() {
        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool changed = false;
        bool persist_screen_on = true;

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.mode != KeepAwakeMode::Off ||
                snapshot_.total_minutes != 0 ||
                snapshot_.remaining_minutes != 0) {
                snapshot_.mode = KeepAwakeMode::Off;
                snapshot_.total_minutes = 0;
                snapshot_.remaining_minutes = 0;
                target_tick_ms_ = 0;
                changed = true;
            }

            DisarmTimerLocked();
            SyncPowerRequestsLocked(false, snapshot_.keep_screen_on);

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            persist_screen_on = snapshot_.keep_screen_on;
        }

        if (changed) {
            SavePersistedState(false, persist_screen_on);
            InvokeCallback(cb_copy, snap_copy);
        }
    }

    void SetIndefinite() {
        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool changed = false;
        bool persist_screen_on = true;

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.mode != KeepAwakeMode::Indefinite ||
                snapshot_.total_minutes != 0 ||
                snapshot_.remaining_minutes != 0) {
                snapshot_.mode = KeepAwakeMode::Indefinite;
                snapshot_.total_minutes = 0;
                snapshot_.remaining_minutes = 0;
                target_tick_ms_ = 0;
                changed = true;
            }

            DisarmTimerLocked();
            SyncPowerRequestsLocked(true, snapshot_.keep_screen_on);

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            persist_screen_on = snapshot_.keep_screen_on;
        }

        if (changed) {
            SavePersistedState(true, persist_screen_on);
            InvokeCallback(cb_copy, snap_copy);
        }
    }

    void SetIntervalMinutes(uint32_t minutes) {
        const uint32_t clamped =
            std::clamp(minutes, kMinIntervalMinutes, kMaxIntervalMinutes);

        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool persist_screen_on = true;

        {
            std::lock_guard lock(mutex_);
            const uint64_t duration_ms = static_cast<uint64_t>(clamped) * kMsPerMinute;
            target_tick_ms_ = ::GetTickCount64() + duration_ms;

            snapshot_.mode = KeepAwakeMode::Interval;
            snapshot_.total_minutes = clamped;
            snapshot_.remaining_minutes = clamped;

            SyncPowerRequestsLocked(true, snapshot_.keep_screen_on);
            ScheduleTimerLocked(std::min<uint64_t>(duration_ms, kTimerPollIntervalMs));

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            persist_screen_on = snapshot_.keep_screen_on;
        }

        // Timed Interval intentionally resets to Off on restart.
        SavePersistedState(false, persist_screen_on);
        InvokeCallback(cb_copy, snap_copy);
    }

    void SetKeepScreenOn(bool keep_screen_on) {
        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool changed = false;
        bool persist_indefinite = false;

        {
            std::lock_guard lock(mutex_);
            if (snapshot_.keep_screen_on == keep_screen_on) {
                return;
            }

            snapshot_.keep_screen_on = keep_screen_on;
            changed = true;

            if (snapshot_.IsActive()) {
                SyncPowerRequestsLocked(true, keep_screen_on);
            }

            snap_copy = snapshot_;
            cb_copy = state_changed_cb_;
            persist_indefinite = (snapshot_.mode == KeepAwakeMode::Indefinite);
        }

        if (changed) {
            SavePersistedState(persist_indefinite, keep_screen_on);
            InvokeCallback(cb_copy, snap_copy);
        }
    }

    void RefreshRemainingTime() {
        EvaluateIntervalProgress(/*reschedule_timer=*/false);
    }

    static void CALLBACK OnTimerCallback(
        PTP_CALLBACK_INSTANCE /*instance*/,
        PVOID context,
        PTP_TIMER /*timer*/) noexcept {
        auto* self = static_cast<Impl*>(context);
        if (self != nullptr) {
            self->EvaluateIntervalProgress(/*reschedule_timer=*/true);
        }
    }

    void EvaluateIntervalProgress(bool reschedule_timer) noexcept {
        KeepAwakeSnapshot snap_copy{};
        StateChangedCallback cb_copy;
        bool should_notify = false;

        {
            std::lock_guard lock(mutex_);
            if (stopping_ || snapshot_.mode != KeepAwakeMode::Interval) {
                return;
            }

            const uint64_t now = ::GetTickCount64();
            if (now >= target_tick_ms_) {
                snapshot_.mode = KeepAwakeMode::Off;
                snapshot_.total_minutes = 0;
                snapshot_.remaining_minutes = 0;
                target_tick_ms_ = 0;

                DisarmTimerLocked();
                SyncPowerRequestsLocked(false, snapshot_.keep_screen_on);

                snap_copy = snapshot_;
                cb_copy = state_changed_cb_;
                should_notify = true;
            } else {
                const uint64_t remaining_ms = target_tick_ms_ - now;
                const uint32_t new_remaining_minutes = ComputeRemainingMinutes(remaining_ms);
                if (new_remaining_minutes != snapshot_.remaining_minutes) {
                    snapshot_.remaining_minutes = new_remaining_minutes;
                    snap_copy = snapshot_;
                    cb_copy = state_changed_cb_;
                    should_notify = true;
                }

                if (reschedule_timer) {
                    ScheduleTimerLocked(std::min<uint64_t>(remaining_ms, kTimerPollIntervalMs));
                }
            }
        }

        if (should_notify) {
            InvokeCallback(cb_copy, snap_copy);
        }
    }

    void EnsurePowerRequestHandleLocked() noexcept {
        if (IsValidPowerHandle(power_request_)) {
            return;
        }

        REASON_CONTEXT ctx{};
        ctx.Version = POWER_REQUEST_CONTEXT_VERSION;
        ctx.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        ctx.Reason.SimpleReasonString = const_cast<LPWSTR>(kPowerRequestReason);

        const HANDLE handle = ::PowerCreateRequest(&ctx);
        if (IsValidPowerHandle(handle)) {
            power_request_ = handle;
        }
    }

    void ClearAllPowerRequestsLocked() noexcept {
        if (!IsValidPowerHandle(power_request_)) {
            execution_req_active_ = false;
            system_req_active_ = false;
            display_req_active_ = false;
            return;
        }

        if (display_req_active_) {
            (void)::PowerClearRequest(power_request_, PowerRequestDisplayRequired);
            display_req_active_ = false;
        }
        if (execution_req_active_) {
            (void)::PowerClearRequest(power_request_, PowerRequestExecutionRequired);
            execution_req_active_ = false;
        }
        if (system_req_active_) {
            (void)::PowerClearRequest(power_request_, PowerRequestSystemRequired);
            system_req_active_ = false;
        }
    }

    void ClosePowerRequestHandleLocked() noexcept {
        if (IsValidPowerHandle(power_request_)) {
            (void)::CloseHandle(power_request_);
            power_request_ = INVALID_HANDLE_VALUE;
        }
    }

    void SyncPowerRequestsLocked(bool want_active, bool want_screen_on) noexcept {
        if (!want_active) {
            ClearAllPowerRequestsLocked();
            return;
        }

        EnsurePowerRequestHandleLocked();
        if (!IsValidPowerHandle(power_request_)) {
            return;
        }

        if (!execution_req_active_ && !system_req_active_) {
            if (::PowerSetRequest(power_request_, PowerRequestExecutionRequired) != FALSE) {
                execution_req_active_ = true;
            } else if (::PowerSetRequest(power_request_, PowerRequestSystemRequired) != FALSE) {
                system_req_active_ = true;
            }
        }

        if (want_screen_on) {
            if (!display_req_active_) {
                if (::PowerSetRequest(power_request_, PowerRequestDisplayRequired) != FALSE) {
                    display_req_active_ = true;
                }
            }
        } else if (display_req_active_) {
            (void)::PowerClearRequest(power_request_, PowerRequestDisplayRequired);
            display_req_active_ = false;
        }
    }

    void ScheduleTimerLocked(uint64_t delay_ms) noexcept {
        if (stopping_ || timer_ == nullptr) {
            return;
        }

        const uint64_t clamped_delay = std::max<uint64_t>(delay_ms, 1ULL);
        ULARGE_INTEGER due{};
        due.QuadPart = static_cast<ULONGLONG>(
            -static_cast<int64_t>(clamped_delay) * kFileTimeTicksPerMs);

        FILETIME ft{};
        ft.dwLowDateTime = due.LowPart;
        ft.dwHighDateTime = due.HighPart;

        ::SetThreadpoolTimer(timer_, &ft, 0, 0);
    }

    void DisarmTimerLocked() noexcept {
        if (timer_ != nullptr) {
            ::SetThreadpoolTimer(timer_, nullptr, 0, 0);
        }
    }

    static void InvokeCallback(
        const StateChangedCallback& cb,
        const KeepAwakeSnapshot& snap) noexcept {
        if (!cb) {
            return;
        }
        try {
            cb(snap);
        } catch (...) {
        }
    }

    mutable std::mutex mutex_;
    PTP_TIMER timer_ = nullptr;
    HANDLE power_request_ = INVALID_HANDLE_VALUE;

    bool stopping_ = false;
    bool execution_req_active_ = false;
    bool system_req_active_ = false;
    bool display_req_active_ = false;

    uint64_t target_tick_ms_ = 0;
    KeepAwakeSnapshot snapshot_{};
    StateChangedCallback state_changed_cb_;
};

// ============================================================================
// KeepAwakeService Public Interface
// ============================================================================

KeepAwakeService::KeepAwakeService() : impl_(std::make_unique<Impl>()) {}

KeepAwakeService::~KeepAwakeService() noexcept {
    Stop();
}

bool KeepAwakeService::Start(StateChangedCallback cb) {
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

void KeepAwakeService::Stop() noexcept {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (impl_) {
        impl_->Shutdown();
    }
}

void KeepAwakeService::SetStateChangedCallback(StateChangedCallback cb) {
    std::lock_guard lock(impl_->mutex_);
    impl_->state_changed_cb_ = std::move(cb);
}

KeepAwakeSnapshot KeepAwakeService::GetSnapshot() const {
    return impl_->GetSnapshot();
}

void KeepAwakeService::ToggleIndefinite() {
    impl_->ToggleIndefinite();
}

void KeepAwakeService::SetOff() {
    impl_->SetOff();
}

void KeepAwakeService::SetIndefinite() {
    impl_->SetIndefinite();
}

void KeepAwakeService::SetIntervalMinutes(uint32_t minutes) {
    impl_->SetIntervalMinutes(minutes);
}

void KeepAwakeService::SetKeepScreenOn(bool keep_screen_on) {
    impl_->SetKeepScreenOn(keep_screen_on);
}

void KeepAwakeService::RefreshRemainingTime() {
    impl_->RefreshRemainingTime();
}

} // namespace liteshell::os
