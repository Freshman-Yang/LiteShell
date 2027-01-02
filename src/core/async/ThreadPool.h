#pragma once

#include "os/pch.h"
#include <deque>
#include <future>
#include <type_traits>

namespace liteshell::core {

// ============================================================================
// Physically Separated Background ThreadPool:
// 1. MTA Work-Stealing Pool (WIC decode, BFS directory scan, WinRT queries, search)
// 2. Dedicated STA Thread with MsgWaitForMultipleObjectsEx Message Pump
//    (ShellWindows, IPreviewHandler, IFileOperation, RunFileDlg, IContextMenu)
// ============================================================================

class ThreadPool {
public:
    ThreadPool();
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Starts the MTA work-stealing pool and prepares the lazy UI MTA lane and STA pump.
    // If mta_worker_count == 0, automatically chooses clamp(hardware_concurrency / 4, 2, 3).
    bool Start(uint32_t mta_worker_count = 0);

    // Gracefully stops all MTA workers and the STA message-pump thread.
    void Shutdown() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] uint32_t GetMtaWorkerCount() const noexcept {
        std::shared_lock<std::shared_mutex> lock(lifecycle_mutex_);
        return static_cast<uint32_t>(mta_threads_.size());
    }

    [[nodiscard]] DWORD GetStaThreadId() const noexcept {
        return sta_thread_id_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool IsCurrentThreadStaWorker() const noexcept {
        const DWORD sta_tid = GetStaThreadId();
        return sta_tid != 0 && ::GetCurrentThreadId() == sta_tid;
    }

    // ------------------------------------------------------------------------
    // MTA Work-Stealing Pool Submission
    // ------------------------------------------------------------------------

    void SubmitMta(std::function<void()> task);

    void EnqueueMta(std::function<void()> task) {
        SubmitMta(std::move(task));
    }

    void PostMta(std::function<void()> task) {
        SubmitMta(std::move(task));
    }

    // Dedicated lazy-spawned Interactive/UI MTA lane (up to 2 workers, auto-retiring
    // after idle timeout so steady-state idle overhead is zero). Isolated from heavy
    // blocking MTA jobs (Windows Update, Defender WMI, OCR, bulk thumbnails) so UI
    // icon decodes and small interactive assets are never starved.
    void SubmitUiMta(std::function<void()> task);

    template <typename F, typename... Args>
    [[nodiscard]] auto SubmitMtaFuture(F&& func, Args&&... args)
        -> std::future<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>> {
        using ReturnT = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;

        auto packaged = std::make_shared<std::packaged_task<ReturnT()>>(
            std::bind(std::forward<F>(func), std::forward<Args>(args)...));
        std::future<ReturnT> future = packaged->get_future();

        SubmitMta([packaged]() {
            (*packaged)();
        });
        return future;
    }

    // ------------------------------------------------------------------------
    // Dedicated STA Thread (with MsgWaitForMultipleObjectsEx Pump) Submission
    // ------------------------------------------------------------------------

    void SubmitSta(std::function<void()> task);

    void EnqueueSta(std::function<void()> task) {
        SubmitSta(std::move(task));
    }

    void PostSta(std::function<void()> task) {
        SubmitSta(std::move(task));
    }

    template <typename F, typename... Args>
    [[nodiscard]] auto SubmitStaFuture(F&& func, Args&&... args)
        -> std::future<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>> {
        using ReturnT = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>;

        auto packaged = std::make_shared<std::packaged_task<ReturnT()>>(
            std::bind(std::forward<F>(func), std::forward<Args>(args)...));
        std::future<ReturnT> future = packaged->get_future();

        if (IsCurrentThreadStaWorker()) {
            (*packaged)();
            return future;
        }

        SubmitSta([packaged]() {
            (*packaged)();
        });
        return future;
    }

    // Executes task synchronously on the STA thread (executes inline if already on STA thread).
    void InvokeStaSync(std::function<void()> task);

    // Blocks until all queued and active MTA and STA tasks have completed (safe from non-worker threads).
    void WaitForIdle() noexcept;

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    struct alignas(64) WorkerStealingDeque {
        SRWLOCK lock = SRWLOCK_INIT;
        std::deque<std::function<void()>> tasks;

        void PushBottom(std::function<void()>&& task) {
            ::AcquireSRWLockExclusive(&lock);
            tasks.push_back(std::move(task));
            ::ReleaseSRWLockExclusive(&lock);
        }

        bool PopBottom(std::function<void()>& out_task) {
            ::AcquireSRWLockExclusive(&lock);
            if (tasks.empty()) {
                ::ReleaseSRWLockExclusive(&lock);
                return false;
            }
            out_task = std::move(tasks.back());
            tasks.pop_back();
            ::ReleaseSRWLockExclusive(&lock);
            return true;
        }

        bool StealTop(std::function<void()>& out_task) {
            if (!::TryAcquireSRWLockExclusive(&lock)) {
                return false;
            }
            if (tasks.empty()) {
                ::ReleaseSRWLockExclusive(&lock);
                return false;
            }
            out_task = std::move(tasks.front());
            tasks.pop_front();
            ::ReleaseSRWLockExclusive(&lock);
            return true;
        }

        void Clear() noexcept {
            ::AcquireSRWLockExclusive(&lock);
            tasks.clear();
            ::ReleaseSRWLockExclusive(&lock);
        }
    };
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    void MtaWorkerLoop(uint32_t worker_index);
    bool TryPopOrStealMtaTask(uint32_t worker_index, std::function<void()>& out_task);
    void UiMtaWorkerLoop(uint32_t worker_id);
    void NotifyIdleIfDrained() noexcept;

    bool EnsureStaThreadStarted();
    void StaWorkerLoop();
    static bool PumpPendingWin32Messages(uint32_t max_messages = 256) noexcept;
    [[nodiscard]] bool HasPendingStaTasks() noexcept;
    void ClearPendingStaTasks() noexcept;

    mutable std::shared_mutex lifecycle_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};

    // MTA work-stealing pool state (compact 512 KB stack reservation per worker)
    std::vector<std::unique_ptr<WorkerStealingDeque>> mta_queues_;
    std::vector<HANDLE> mta_threads_;
    std::atomic<uint32_t> mta_round_robin_{0};
    std::atomic<int64_t> pending_mta_tasks_{0};
    std::atomic<int64_t> active_mta_tasks_{0};
    std::mutex mta_wake_mutex_;
    std::condition_variable mta_wake_cv_;
    std::condition_variable idle_cv_;

    // Lazy Interactive/UI MTA lane (compact 512 KB stack, up to 2 workers, idle-retired)
    std::mutex ui_mta_mutex_;
    std::condition_variable ui_mta_cv_;
    std::deque<std::function<void()>> ui_mta_tasks_;
    std::vector<std::pair<uint32_t, HANDLE>> ui_mta_threads_;
    std::vector<HANDLE> ui_mta_retired_handles_;
    uint32_t ui_mta_live_workers_{0};
    uint32_t ui_mta_idle_workers_{0};
    uint32_t ui_mta_next_worker_id_{0};
    std::atomic<int64_t> pending_ui_mta_tasks_{0};
    std::atomic<int64_t> active_ui_mta_tasks_{0};

    // Lazy STA message-pumping thread state (spawned on first SubmitSta, stays alive until Shutdown)
    HANDLE sta_thread_handle_{nullptr};
    std::atomic<bool> sta_started_{false};
    std::atomic<DWORD> sta_thread_id_{0};
    std::atomic<int64_t> in_flight_sta_tasks_{0};
    HANDLE sta_wake_event_{nullptr};
    HANDLE sta_ready_event_{nullptr};
    SRWLOCK sta_queue_lock_ = SRWLOCK_INIT;
    std::deque<std::function<void()>> sta_tasks_;
};

} // namespace liteshell::core

namespace liteshell {
using core::ThreadPool;
} // namespace liteshell
