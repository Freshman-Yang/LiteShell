#include "os/pch.h"
#include "common/Logger.h"
#include "core/async/ThreadPool.h"
#include <exception>
#include <process.h>

namespace liteshell::core {

namespace {

LogRateLimiter g_thread_pool_ex_limiter{5, 10000};

void LogThreadPoolException(const char* context, const char* detail) noexcept {
    uint32_t suppressed = 0;
    if (!g_thread_pool_ex_limiter.Allow(suppressed)) {
        return;
    }
    if (suppressed > 0) {
        LS_LOG_ERROR(
            "ThreadPool",
            "Unhandled exception in {}: {} (suppressed {} prior errors)",
            context,
            detail != nullptr ? detail : "unknown",
            suppressed);
    } else {
        LS_LOG_ERROR(
            "ThreadPool",
            "Unhandled exception in {}: {}",
            context,
            detail != nullptr ? detail : "unknown");
    }
}

constexpr unsigned kCompactWorkerStackReservationBytes = 512u * 1024u;

template <typename Fn>
[[nodiscard]] HANDLE SpawnWorkerThread(
    Fn&& fn,
    unsigned stack_reservation_bytes = kCompactWorkerStackReservationBytes) noexcept {
    using DecayFn = std::decay_t<Fn>;
    auto* heap_fn = new (std::nothrow) DecayFn(std::forward<Fn>(fn));
    if (heap_fn == nullptr) {
        return nullptr;
    }

    auto entry = [](void* raw) noexcept -> unsigned {
        std::unique_ptr<DecayFn> owned(static_cast<DecayFn*>(raw));
        try {
            (*owned)();
        } catch (const std::exception& ex) {
            LogThreadPoolException("worker_entry", ex.what());
        } catch (...) {
            LogThreadPoolException("worker_entry", "non-std exception");
        }
        return 0u;
    };

    const unsigned init_flag =
        (stack_reservation_bytes > 0) ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0u;
    const uintptr_t handle_val = ::_beginthreadex(
        nullptr,
        stack_reservation_bytes,
        entry,
        heap_fn,
        init_flag,
        nullptr);
    if (handle_val == 0) {
        delete heap_fn;
        return nullptr;
    }
    return reinterpret_cast<HANDLE>(handle_val);
}

void JoinAndCloseThreadHandle(HANDLE thread_handle) noexcept {
    if (thread_handle == nullptr) {
        return;
    }
    if (::GetThreadId(thread_handle) != ::GetCurrentThreadId()) {
        ::WaitForSingleObject(thread_handle, INFINITE);
    }
    ::CloseHandle(thread_handle);
}

constexpr uint32_t kMaxUiMtaWorkers = 2u;
constexpr auto kUiMtaIdleTimeout = std::chrono::seconds(30);

thread_local const ThreadPool* tl_current_mta_pool = nullptr;
thread_local uint32_t tl_current_mta_worker_index = 0;
thread_local const ThreadPool* tl_current_ui_mta_pool = nullptr;

struct ScopedComInitialization {
    HRESULT hr{E_FAIL};
    bool used_ole{false};

    explicit ScopedComInitialization(bool apartment_threaded) noexcept {
        if (apartment_threaded) {
            hr = ::OleInitialize(nullptr);
            if (SUCCEEDED(hr)) {
                used_ole = true;
                return;
            }
            hr = ::CoInitializeEx(
                nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        } else {
            hr = ::CoInitializeEx(
                nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        }
    }

    ~ScopedComInitialization() noexcept {
        if (used_ole) {
            ::OleUninitialize();
        } else if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
};

void SetCurrentThreadName(const wchar_t* thread_name) noexcept {
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto pfn_set_thread_description = []() noexcept -> SetThreadDescriptionFn {
        HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
        if (kernel32 == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<SetThreadDescriptionFn>(
            ::GetProcAddress(kernel32, "SetThreadDescription"));
    }();

    if (pfn_set_thread_description != nullptr && thread_name != nullptr) {
        pfn_set_thread_description(::GetCurrentThread(), thread_name);
    }
}

} // namespace

ThreadPool::ThreadPool() = default;

ThreadPool::~ThreadPool() {
    Shutdown();
}

bool ThreadPool::Start(uint32_t mta_worker_count) {
    std::unique_lock<std::shared_mutex> lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_requested_.store(false, std::memory_order_release);
    pending_mta_tasks_.store(0, std::memory_order_relaxed);
    active_mta_tasks_.store(0, std::memory_order_relaxed);
    pending_ui_mta_tasks_.store(0, std::memory_order_relaxed);
    active_ui_mta_tasks_.store(0, std::memory_order_relaxed);
    in_flight_sta_tasks_.store(0, std::memory_order_relaxed);
    sta_started_.store(false, std::memory_order_release);

    if (mta_worker_count == 0) {
        const uint32_t hw = (std::max)(1u, std::thread::hardware_concurrency());
        mta_worker_count = std::clamp(hw / 4u, 2u, 3u);
    }

    sta_wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    sta_ready_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (sta_wake_event_ == nullptr || sta_ready_event_ == nullptr) {
        if (sta_wake_event_ != nullptr) {
            ::CloseHandle(sta_wake_event_);
            sta_wake_event_ = nullptr;
        }
        if (sta_ready_event_ != nullptr) {
            ::CloseHandle(sta_ready_event_);
            sta_ready_event_ = nullptr;
        }
        return false;
    }

    mta_queues_.clear();
    mta_queues_.reserve(mta_worker_count);
    for (uint32_t i = 0; i < mta_worker_count; ++i) {
        mta_queues_.push_back(std::make_unique<WorkerStealingDeque>());
    }

    running_.store(true, std::memory_order_release);

    mta_threads_.reserve(mta_worker_count);
    for (uint32_t i = 0; i < mta_worker_count; ++i) {
        HANDLE h = SpawnWorkerThread([this, i]() {
            MtaWorkerLoop(i);
        });
        if (h != nullptr) {
            mta_threads_.push_back(h);
        }
    }

    if (mta_threads_.empty()) {
        running_.store(false, std::memory_order_release);
        mta_queues_.clear();
        ::CloseHandle(sta_wake_event_);
        sta_wake_event_ = nullptr;
        ::CloseHandle(sta_ready_event_);
        sta_ready_event_ = nullptr;
        return false;
    }

    // Defer STA thread creation until first SubmitSta() call to save an idle STA apartment at boot!
    return true;
}

bool ThreadPool::EnsureStaThreadStarted() {
    if (sta_started_.load(std::memory_order_acquire)) {
        return true;
    }

    HANDLE ready_evt_to_wait = nullptr;
    {
        std::unique_lock<std::shared_mutex> lock(lifecycle_mutex_);
        if (!running_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        if (sta_started_.load(std::memory_order_relaxed)) {
            return true;
        }

        // Give the persistent COM STA thread standard default 1 MB stack reservation (0)
        // because ShellExecuteExW("properties"), IFileOperation, and third-party shell
        // extensions execute deep Win32/COM call frames on this apartment.
        sta_thread_handle_ = SpawnWorkerThread(
            [this]() {
                StaWorkerLoop();
            },
            0u);
        if (sta_thread_handle_ == nullptr) {
            return false;
        }
        sta_started_.store(true, std::memory_order_release);
        ready_evt_to_wait = sta_ready_event_;
    }

    if (ready_evt_to_wait != nullptr) {
        ::WaitForSingleObject(ready_evt_to_wait, 5000);
    }
    return true;
}

void ThreadPool::Shutdown() noexcept {
    std::vector<HANDLE> mta_to_join;
    std::vector<HANDLE> ui_mta_to_join;
    std::deque<std::function<void()>> ui_tasks_to_clear;
    HANDLE sta_to_join = nullptr;

    {
        std::unique_lock<std::shared_mutex> lock(lifecycle_mutex_);
        bool has_ui_threads = false;
        {
            std::lock_guard<std::mutex> ui_lock(ui_mta_mutex_);
            has_ui_threads = !ui_mta_threads_.empty() || !ui_mta_retired_handles_.empty();
        }
        if (!running_.load(std::memory_order_acquire) &&
            mta_threads_.empty() &&
            !has_ui_threads &&
            sta_thread_handle_ == nullptr) {
            return;
        }

        stop_requested_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);

        if (sta_wake_event_ != nullptr) {
            ::SetEvent(sta_wake_event_);
        }

        mta_to_join.swap(mta_threads_);
        sta_to_join = std::exchange(sta_thread_handle_, nullptr);
        sta_started_.store(false, std::memory_order_release);

        {
            std::lock_guard<std::mutex> ui_lock(ui_mta_mutex_);
            ui_mta_to_join.reserve(ui_mta_threads_.size() + ui_mta_retired_handles_.size());
            for (auto& [id, h] : ui_mta_threads_) {
                if (h != nullptr) {
                    ui_mta_to_join.push_back(h);
                }
            }
            ui_mta_threads_.clear();
            for (HANDLE h : ui_mta_retired_handles_) {
                if (h != nullptr) {
                    ui_mta_to_join.push_back(h);
                }
            }
            ui_mta_retired_handles_.clear();
            ui_tasks_to_clear.swap(ui_mta_tasks_);
        }
    }

    // Synchronize under mta_wake_mutex_ before notify_all() to prevent lost wakeups.
    {
        std::lock_guard<std::mutex> wake_lock(mta_wake_mutex_);
    }
    mta_wake_cv_.notify_all();
    ui_mta_cv_.notify_all();
    idle_cv_.notify_all();

    // Join STA thread first; StaWorkerLoop cancels any remaining STA
    // packaged_tasks on exit so MTA threads blocked in InvokeStaSync unblock immediately.
    JoinAndCloseThreadHandle(sta_to_join);
    ClearPendingStaTasks();

    for (HANDLE worker : mta_to_join) {
        JoinAndCloseThreadHandle(worker);
    }
    for (HANDLE worker : ui_mta_to_join) {
        JoinAndCloseThreadHandle(worker);
    }
    ui_tasks_to_clear.clear();

    HANDLE wake_evt = nullptr;
    HANDLE ready_evt = nullptr;
    std::vector<std::unique_ptr<WorkerStealingDeque>> queues_to_destroy;
    {
        std::unique_lock<std::shared_mutex> lock(lifecycle_mutex_);
        queues_to_destroy.swap(mta_queues_);
        wake_evt = std::exchange(sta_wake_event_, nullptr);
        ready_evt = std::exchange(sta_ready_event_, nullptr);
        pending_mta_tasks_.store(0, std::memory_order_relaxed);
        active_mta_tasks_.store(0, std::memory_order_relaxed);
        pending_ui_mta_tasks_.store(0, std::memory_order_relaxed);
        active_ui_mta_tasks_.store(0, std::memory_order_relaxed);
        in_flight_sta_tasks_.store(0, std::memory_order_relaxed);
        sta_thread_id_.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> ui_lock(ui_mta_mutex_);
            ui_mta_live_workers_ = 0;
            ui_mta_idle_workers_ = 0;
        }
    }
    idle_cv_.notify_all();

    for (auto& q : queues_to_destroy) {
        if (q) {
            q->Clear();
        }
    }
    queues_to_destroy.clear();
    ClearPendingStaTasks();

    if (wake_evt != nullptr) {
        ::CloseHandle(wake_evt);
    }
    if (ready_evt != nullptr) {
        ::CloseHandle(ready_evt);
    }
}

void ThreadPool::SubmitMta(std::function<void()> task) {
    if (!task) {
        return;
    }

    if (!running_.load(std::memory_order_acquire)) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        if (!Start()) {
            return;
        }
    }

    {
        std::shared_lock<std::shared_mutex> lock(lifecycle_mutex_);
        if (!running_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return;
        }

        const size_t queue_count = mta_queues_.size();
        if (queue_count == 0) {
            return;
        }

        uint32_t target_idx = 0;
        if (tl_current_mta_pool == this && tl_current_mta_worker_index < queue_count) {
            target_idx = tl_current_mta_worker_index;
        } else {
            target_idx = mta_round_robin_.fetch_add(1, std::memory_order_relaxed) %
                         static_cast<uint32_t>(queue_count);
        }

        mta_queues_[target_idx]->PushBottom(std::move(task));
        pending_mta_tasks_.fetch_add(1, std::memory_order_release);
    }

    // Acquire mta_wake_mutex_ briefly before notify_one() so a worker transitioning
    // between predicate evaluation and condition_variable::wait cannot miss the wakeup.
    {
        std::lock_guard<std::mutex> wake_lock(mta_wake_mutex_);
    }
    mta_wake_cv_.notify_one();
}

void ThreadPool::SubmitUiMta(std::function<void()> task) {
    if (!task) {
        return;
    }

    if (!running_.load(std::memory_order_acquire)) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        if (!Start()) {
            return;
        }
    }

    std::function<void()> fallback_task;
    {
        std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
        if (!running_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return;
        }

        std::lock_guard<std::mutex> ui_lock(ui_mta_mutex_);

        // Reap any previously idle-retired UI worker handles whose OS threads have finished exiting.
        if (!ui_mta_retired_handles_.empty()) {
            auto write_it = ui_mta_retired_handles_.begin();
            for (HANDLE h : ui_mta_retired_handles_) {
                if (h == nullptr) {
                    continue;
                }
                if (::WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
                    ::CloseHandle(h);
                } else {
                    *write_it++ = h;
                }
            }
            ui_mta_retired_handles_.erase(write_it, ui_mta_retired_handles_.end());
        }

        ui_mta_tasks_.push_back(std::move(task));
        pending_ui_mta_tasks_.fetch_add(1, std::memory_order_release);

        if (ui_mta_tasks_.size() > ui_mta_idle_workers_ &&
            ui_mta_live_workers_ < kMaxUiMtaWorkers) {
            const uint32_t worker_id = ++ui_mta_next_worker_id_;
            ++ui_mta_live_workers_;
            HANDLE h = SpawnWorkerThread([this, worker_id]() {
                UiMtaWorkerLoop(worker_id);
            });
            if (h != nullptr) {
                ui_mta_threads_.emplace_back(worker_id, h);
            } else {
                --ui_mta_live_workers_;
                if (ui_mta_live_workers_ == 0 && !ui_mta_tasks_.empty()) {
                    fallback_task = std::move(ui_mta_tasks_.back());
                    ui_mta_tasks_.pop_back();
                    pending_ui_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        }
    }

    if (fallback_task) {
        SubmitMta(std::move(fallback_task));
        return;
    }

    ui_mta_cv_.notify_one();
}

void ThreadPool::SubmitSta(std::function<void()> task) {
    if (!task) {
        return;
    }

    if (!running_.load(std::memory_order_acquire)) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            return;
        }
        if (!Start()) {
            return;
        }
    }

    if (!EnsureStaThreadStarted()) {
        return;
    }

    std::shared_lock<std::shared_mutex> lock(lifecycle_mutex_);
    if (!running_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire) ||
        sta_wake_event_ == nullptr) {
        return;
    }

    ::AcquireSRWLockExclusive(&sta_queue_lock_);
    sta_tasks_.push_back(std::move(task));
    in_flight_sta_tasks_.fetch_add(1, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&sta_queue_lock_);

    ::SetEvent(sta_wake_event_);
}

void ThreadPool::InvokeStaSync(std::function<void()> task) {
    if (!task) {
        return;
    }

    if (IsCurrentThreadStaWorker()) {
        try {
            task();
        } catch (const std::exception& ex) {
            LogThreadPoolException("InvokeStaSync", ex.what());
        } catch (...) {
            LogThreadPoolException("InvokeStaSync", "non-std exception");
        }
        return;
    }

    auto future = SubmitStaFuture(std::move(task));
    if (future.valid()) {
        future.wait();
    }
}

void ThreadPool::WaitForIdle() noexcept {
    if (tl_current_mta_pool == this || tl_current_ui_mta_pool == this || IsCurrentThreadStaWorker()) {
        return;
    }
    std::unique_lock<std::mutex> wait_lock(mta_wake_mutex_);
    idle_cv_.wait(wait_lock, [this]() {
        if (!running_.load(std::memory_order_acquire) ||
            stop_requested_.load(std::memory_order_acquire)) {
            return true;
        }
        return pending_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
               active_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
               pending_ui_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
               active_ui_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
               in_flight_sta_tasks_.load(std::memory_order_acquire) <= 0;
    });
}

void ThreadPool::NotifyIdleIfDrained() noexcept {
    if (pending_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
        active_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
        pending_ui_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
        active_ui_mta_tasks_.load(std::memory_order_acquire) <= 0 &&
        in_flight_sta_tasks_.load(std::memory_order_acquire) <= 0) {
        {
            std::lock_guard<std::mutex> wake_lock(mta_wake_mutex_);
        }
        idle_cv_.notify_all();
    }
}

void ThreadPool::UiMtaWorkerLoop(uint32_t worker_id) {
    ScopedComInitialization com_scope(/*apartment_threaded=*/false);

    const std::wstring worker_name = std::format(L"LiteShell.MTA.UI.{}", worker_id);
    SetCurrentThreadName(worker_name.c_str());

    tl_current_ui_mta_pool = this;

    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(ui_mta_mutex_);
            while (ui_mta_tasks_.empty() && !stop_requested_.load(std::memory_order_acquire)) {
                ++ui_mta_idle_workers_;
                const bool woken = ui_mta_cv_.wait_for(lock, kUiMtaIdleTimeout, [this]() {
                    return stop_requested_.load(std::memory_order_acquire) ||
                           !ui_mta_tasks_.empty();
                });
                --ui_mta_idle_workers_;

                if (!woken && ui_mta_tasks_.empty() &&
                    !stop_requested_.load(std::memory_order_acquire)) {
                    for (auto it = ui_mta_threads_.begin(); it != ui_mta_threads_.end(); ++it) {
                        if (it->first == worker_id) {
                            if (it->second != nullptr) {
                                ui_mta_retired_handles_.push_back(it->second);
                            }
                            ui_mta_threads_.erase(it);
                            break;
                        }
                    }
                    if (ui_mta_live_workers_ > 0) {
                        --ui_mta_live_workers_;
                    }
                    tl_current_ui_mta_pool = nullptr;
                    return;
                }
            }

            if (stop_requested_.load(std::memory_order_acquire)) {
                if (ui_mta_live_workers_ > 0) {
                    --ui_mta_live_workers_;
                }
                tl_current_ui_mta_pool = nullptr;
                return;
            }

            task = std::move(ui_mta_tasks_.front());
            ui_mta_tasks_.pop_front();
            active_ui_mta_tasks_.fetch_add(1, std::memory_order_acq_rel);
            pending_ui_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel);
        }

        if (task) {
            try {
                task();
            } catch (const std::exception& ex) {
                LogThreadPoolException("UiMtaWorker", ex.what());
            } catch (...) {
                LogThreadPoolException("UiMtaWorker", "non-std exception");
            }
            task = nullptr;
        }

        if (active_ui_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            NotifyIdleIfDrained();
        }
    }
}

void ThreadPool::MtaWorkerLoop(uint32_t worker_index) {
    ScopedComInitialization com_scope(/*apartment_threaded=*/false);

    const std::wstring worker_name = std::format(L"LiteShell.MTA.Worker.{}", worker_index);
    SetCurrentThreadName(worker_name.c_str());

    tl_current_mta_pool = this;
    tl_current_mta_worker_index = worker_index;

    std::function<void()> task;
    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (TryPopOrStealMtaTask(worker_index, task)) {
            if (task) {
                try {
                    task();
                } catch (const std::exception& ex) {
                    LogThreadPoolException("MtaWorker", ex.what());
                } catch (...) {
                    LogThreadPoolException("MtaWorker", "non-std exception");
                }
                task = nullptr;
            }
            if (active_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                NotifyIdleIfDrained();
            }
            continue;
        }

        std::unique_lock<std::mutex> wait_lock(mta_wake_mutex_);
        mta_wake_cv_.wait(wait_lock, [this]() {
            return stop_requested_.load(std::memory_order_acquire) ||
                   pending_mta_tasks_.load(std::memory_order_acquire) > 0;
        });
    }

    tl_current_mta_pool = nullptr;
    tl_current_mta_worker_index = 0;
}

bool ThreadPool::TryPopOrStealMtaTask(uint32_t worker_index, std::function<void()>& out_task) {
    if (pending_mta_tasks_.load(std::memory_order_acquire) <= 0) {
        return false;
    }

    const size_t count = mta_queues_.size();
    if (count == 0 || worker_index >= count) {
        return false;
    }

    // 1. Pop LIFO from own local work-stealing deque first for hot cache locality.
    if (mta_queues_[worker_index]->PopBottom(out_task)) {
        active_mta_tasks_.fetch_add(1, std::memory_order_acq_rel);
        pending_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel);
        return true;
    }

    // 2. Steal FIFO from peer workers' deques.
    for (size_t offset = 1; offset < count; ++offset) {
        const size_t victim = (worker_index + offset) % count;
        if (mta_queues_[victim]->StealTop(out_task)) {
            active_mta_tasks_.fetch_add(1, std::memory_order_acq_rel);
            pending_mta_tasks_.fetch_sub(1, std::memory_order_acq_rel);
            return true;
        }
    }

    return false;
}

void ThreadPool::StaWorkerLoop() {
    ScopedComInitialization com_scope(/*apartment_threaded=*/true);
    SetCurrentThreadName(L"LiteShell.STA.MessagePump");

    // Force creation of the Win32 thread message queue before signaling readiness.
    MSG init_msg{};
    ::PeekMessageW(&init_msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    sta_thread_id_.store(::GetCurrentThreadId(), std::memory_order_release);
    if (sta_ready_event_ != nullptr) {
        ::SetEvent(sta_ready_event_);
    }

    while (!stop_requested_.load(std::memory_order_acquire)) {
        // 1. Drain a bounded batch of Win32/COM marshaling messages so a chatty
        //    WM_PAINT/WM_TIMER window cannot starve queued STA tasks.
        const bool more_messages_pending = PumpPendingWin32Messages(256);

        // 2. Drain queued STA tasks, pumping messages between tasks so long bursts
        //    never stall cross-apartment COM callbacks or modal Shell progress dialogs.
        bool executed_any = false;
        while (!stop_requested_.load(std::memory_order_acquire)) {
            std::function<void()> task;
            ::AcquireSRWLockExclusive(&sta_queue_lock_);
            if (!sta_tasks_.empty()) {
                task = std::move(sta_tasks_.front());
                sta_tasks_.pop_front();
            }
            ::ReleaseSRWLockExclusive(&sta_queue_lock_);

            if (!task) {
                break;
            }

            executed_any = true;
            try {
                task();
            } catch (const std::exception& ex) {
                LogThreadPoolException("StaWorker", ex.what());
            } catch (...) {
                LogThreadPoolException("StaWorker", "non-std exception");
            }
            task = nullptr;

            if (in_flight_sta_tasks_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                NotifyIdleIfDrained();
            }

            (void)PumpPendingWin32Messages(64);
        }

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        if (executed_any || more_messages_pending || HasPendingStaTasks()) {
            continue;
        }

        // 3. Block indefinitely until sta_wake_event_ is signaled OR Win32/COM message arrives.
        //    Never time out or uninitialize COM until Shutdown() explicitly requests stop!
        const HANDLE wake_handle = sta_wake_event_;
        if (wake_handle == nullptr) {
            break;
        }

        const DWORD wait_res = ::MsgWaitForMultipleObjectsEx(
            1,
            &wake_handle,
            INFINITE,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);

        if (wait_res == WAIT_FAILED) {
            break;
        }
    }

    // Cancel and destroy any remaining STA tasks outside the lock BEFORE thread exit
    // so packaged_tasks break their promises immediately and unblock any waiting futures,
    // then pump remaining COM/window cleanup messages before OleUninitialize()/CoUninitialize().
    ClearPendingStaTasks();
    (void)PumpPendingWin32Messages(1024);
    sta_thread_id_.store(0, std::memory_order_release);
}

bool ThreadPool::PumpPendingWin32Messages(uint32_t max_messages) noexcept {
    MSG msg{};
    uint32_t processed = 0;
    while (processed < max_messages && ::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message != WM_QUIT) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        ++processed;
    }
    return processed >= max_messages;
}

bool ThreadPool::HasPendingStaTasks() noexcept {
    ::AcquireSRWLockShared(&sta_queue_lock_);
    const bool non_empty = !sta_tasks_.empty();
    ::ReleaseSRWLockShared(&sta_queue_lock_);
    return non_empty;
}

void ThreadPool::ClearPendingStaTasks() noexcept {
    std::deque<std::function<void()>> leftover;
    ::AcquireSRWLockExclusive(&sta_queue_lock_);
    leftover.swap(sta_tasks_);
    if (!leftover.empty()) {
        in_flight_sta_tasks_.fetch_sub(
            static_cast<int64_t>(leftover.size()), std::memory_order_acq_rel);
    }
    ::ReleaseSRWLockExclusive(&sta_queue_lock_);
    leftover.clear();
    {
        std::lock_guard<std::mutex> wake_lock(mta_wake_mutex_);
    }
    idle_cv_.notify_all();
}

} // namespace liteshell::core
