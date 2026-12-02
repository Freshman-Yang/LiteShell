#include "os/pch.h"
#include "common/Logger.h"
#include "core/bus/EventBus.h"
#include <exception>

namespace liteshell::core {

namespace {

LogRateLimiter g_event_bus_ex_limiter{5, 10000};

void LogEventBusException(const char* context, const char* detail) noexcept {
    uint32_t suppressed = 0;
    if (!g_event_bus_ex_limiter.Allow(suppressed)) {
        return;
    }
    if (suppressed > 0) {
        LS_LOG_ERROR(
            "EventBus",
            "Unhandled exception in {}: {} (suppressed {} prior errors)",
            context,
            detail != nullptr ? detail : "unknown",
            suppressed);
    } else {
        LS_LOG_ERROR(
            "EventBus",
            "Unhandled exception in {}: {}",
            context,
            detail != nullptr ? detail : "unknown");
    }
}

inline constexpr wchar_t kEventBusDispatchWndClass[] = L"LiteShell_EventBusDispatcherWnd";
inline constexpr UINT kWmDispatchPostedEvents = WM_APP + 0x45;

std::once_flag g_register_dispatch_class_once;

void EnsureDispatchWindowClassRegistered(WNDPROC wnd_proc) noexcept {
    std::call_once(g_register_dispatch_class_once, [wnd_proc]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = kEventBusDispatchWndClass;
        ::RegisterClassExW(&wc);
    });
}

} // namespace

EventBus::EventBus() {
    BindMainThread();
}

EventBus::~EventBus() {
    Shutdown();
}

bool EventBus::BindMainThread() {
    shutting_down_.store(false, std::memory_order_release);
    main_thread_id_.store(::GetCurrentThreadId(), std::memory_order_release);
    const bool ok = EnsureDispatchWindowCreated();
    if (ok) {
        const HWND hwnd = dispatch_hwnd_.load(std::memory_order_acquire);
        bool should_wake = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            should_wake = !posted_tasks_.empty() && !wake_message_pending_;
        }
        if (should_wake && hwnd != nullptr &&
            ::PostMessageW(hwnd, kWmDispatchPostedEvents, 0, 0) != FALSE) {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!posted_tasks_.empty()) {
                wake_message_pending_ = true;
            }
        }
    }
    return ok;
}

void EventBus::SetMainThreadDispatcher(std::function<void(std::function<void()>)> dispatcher) {
    std::function<void(std::function<void()>)> old_dispatcher;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        old_dispatcher = std::exchange(custom_dispatcher_, std::move(dispatcher));
    }
}

void EventBus::Shutdown() noexcept {
    shutting_down_.store(true, std::memory_order_release);

    DestroyDispatchWindow();

    std::vector<std::function<void()>> tasks_to_drop;
    std::function<void(std::function<void()>)> dispatcher_to_drop;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        wake_message_pending_ = false;
        tasks_to_drop.swap(posted_tasks_);
        dispatcher_to_drop = std::move(custom_dispatcher_);
    }
    tasks_to_drop.clear();
    dispatcher_to_drop = nullptr;

    std::unordered_map<std::type_index, std::vector<std::shared_ptr<SubscriberSlot>>> subs_to_drop;
    std::unordered_map<SubscriptionId, std::type_index> ids_to_drop;
    {
        std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
        for (auto& [type, vec] : subscribers_by_type_) {
            for (auto& slot : vec) {
                if (slot) {
                    slot->active.store(false, std::memory_order_release);
                }
            }
        }
        subs_to_drop.swap(subscribers_by_type_);
        ids_to_drop.swap(id_to_type_);
    }
    subs_to_drop.clear();
    ids_to_drop.clear();
}

EventBus::SubscriptionId EventBus::SubscribeErased(
    std::type_index type, ErasedCallback callback) {
    if (shutting_down_.load(std::memory_order_acquire) || !callback) {
        return kInvalidSubscriptionId;
    }

    const SubscriptionId id =
        next_subscription_id_.fetch_add(1, std::memory_order_relaxed);

    auto slot = std::make_shared<SubscriberSlot>(id, type, std::move(callback));

    std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
    if (shutting_down_.load(std::memory_order_acquire)) {
        return kInvalidSubscriptionId;
    }
    auto& list = subscribers_by_type_[type];
    list.push_back(std::move(slot));
    id_to_type_.emplace(id, type);
    return id;
}

void EventBus::Unsubscribe(SubscriptionId id) noexcept {
    if (id == kInvalidSubscriptionId) {
        return;
    }

    // Hold removed slot until subscribers_mutex_ is released so a callback functor
    // whose destructor triggers nested Unsubscribe() can never self-deadlock.
    std::shared_ptr<SubscriberSlot> removed_slot;
    {
        std::unique_lock<std::shared_mutex> lock(subscribers_mutex_);
        const auto id_it = id_to_type_.find(id);
        if (id_it == id_to_type_.end()) {
            return;
        }

        const std::type_index type = id_it->second;
        id_to_type_.erase(id_it);

        const auto list_it = subscribers_by_type_.find(type);
        if (list_it != subscribers_by_type_.end()) {
            auto& vec = list_it->second;
            for (auto it = vec.begin(); it != vec.end(); ++it) {
                if (*it && (*it)->id == id) {
                    (*it)->active.store(false, std::memory_order_release);
                    removed_slot = std::move(*it);
                    vec.erase(it);
                    break;
                }
            }
        }
    }
    removed_slot.reset();
}

void EventBus::PublishErased(std::type_index type, const void* payload) {
    if (shutting_down_.load(std::memory_order_acquire) || payload == nullptr) {
        return;
    }

    // Snapshot weak_ptrs so:
    // 1. Re-entrant Subscribe() during dispatch does not invalidate iterators or fire mid-flight;
    // 2. Re-entrant Unsubscribe() of a sibling listener immediately invalidates its weak_ptr
    //    and active flag, preventing Use-After-Free on destroyed listeners;
    // 3. Self-Unsubscribe() inside the currently executing callback keeps the active functor
    //    alive via the local shared_ptr until that single callback returns.
    std::vector<std::weak_ptr<SubscriberSlot>> slots_snapshot;
    {
        std::shared_lock<std::shared_mutex> lock(subscribers_mutex_);
        const auto it = subscribers_by_type_.find(type);
        if (it == subscribers_by_type_.end() || it->second.empty()) {
            return;
        }
        slots_snapshot.reserve(it->second.size());
        for (const auto& slot : it->second) {
            if (slot && slot->active.load(std::memory_order_acquire)) {
                slots_snapshot.emplace_back(slot);
            }
        }
    }

    for (const auto& weak_slot : slots_snapshot) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            break;
        }
        auto slot = weak_slot.lock();
        if (!slot || !slot->active.load(std::memory_order_acquire) || !slot->callback) {
            continue;
        }
        try {
            slot->callback(payload);
        } catch (const std::exception& ex) {
            LogEventBusException("subscriber", ex.what());
        } catch (...) {
            // Isolate subscriber exceptions so a single faulty listener never aborts the bus.
            LogEventBusException("subscriber", "non-std exception");
        }
    }
}

void EventBus::PostCallbackToMainThread(std::function<void()> task) {
    if (shutting_down_.load(std::memory_order_acquire) || !task) {
        return;
    }

    std::function<void(std::function<void()>)> dispatcher_copy;
    bool should_post_hwnd_wake = false;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (shutting_down_.load(std::memory_order_acquire)) {
            return;
        }
        posted_tasks_.push_back(std::move(task));
        should_post_hwnd_wake = !wake_message_pending_;
        dispatcher_copy = custom_dispatcher_;
    }

    if (dispatcher_copy) {
        try {
            dispatcher_copy([this]() {
                this->DrainPostedEvents();
            });
            return;
        } catch (const std::exception& ex) {
            LogEventBusException("custom_dispatcher", ex.what());
        } catch (...) {
            LogEventBusException("custom_dispatcher", "non-std exception");
        }
    }

    const HWND hwnd = dispatch_hwnd_.load(std::memory_order_acquire);
    if (hwnd != nullptr && should_post_hwnd_wake) {
        if (::PostMessageW(hwnd, kWmDispatchPostedEvents, 0, 0) != FALSE) {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (!posted_tasks_.empty()) {
                wake_message_pending_ = true;
            }
        }
    }
}

size_t EventBus::DrainPostedEvents() {
    if (shutting_down_.load(std::memory_order_acquire)) {
        return 0;
    }

    std::vector<std::function<void()>> batch;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        wake_message_pending_ = false;
        if (posted_tasks_.empty()) {
            return 0;
        }
        batch.swap(posted_tasks_);
    }

    size_t executed = 0;
    for (auto& task : batch) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            break;
        }
        if (task) {
            try {
                task();
            } catch (const std::exception& ex) {
                LogEventBusException("DrainPostedEvents", ex.what());
            } catch (...) {
                LogEventBusException("DrainPostedEvents", "non-std exception");
            }
            ++executed;
        }
    }
    return executed;
}

bool EventBus::EnsureDispatchWindowCreated() noexcept {
    HWND existing = dispatch_hwnd_.load(std::memory_order_acquire);
    if (existing != nullptr && ::IsWindow(existing)) {
        if (::GetWindowThreadProcessId(existing, nullptr) == ::GetCurrentThreadId()) {
            return true;
        }
        DestroyDispatchWindow();
    } else if (existing != nullptr) {
        dispatch_hwnd_.compare_exchange_strong(existing, nullptr, std::memory_order_acq_rel);
    }

    EnsureDispatchWindowClassRegistered(&EventBus::DispatchWndProc);

    HWND hwnd = ::CreateWindowExW(
        0,
        kEventBusDispatchWndClass,
        L"LiteShell_EventBusDispatcher",
        0,
        0,
        0,
        0,
        0,
        HWND_MESSAGE,
        nullptr,
        ::GetModuleHandleW(nullptr),
        this);

    if (hwnd == nullptr) {
        return false;
    }

    dispatch_hwnd_.store(hwnd, std::memory_order_release);
    return true;
}

void EventBus::DestroyDispatchWindow() noexcept {
    HWND hwnd = dispatch_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        if (::GetCurrentThreadId() == ::GetWindowThreadProcessId(hwnd, nullptr)) {
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            ::DestroyWindow(hwnd);
        } else {
            ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
    }
}

LRESULT CALLBACK EventBus::DispatchWndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        if (cs != nullptr) {
            ::SetWindowLongPtrW(
                hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        return TRUE;
    }

    auto* self = reinterpret_cast<EventBus*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == kWmDispatchPostedEvents) {
        if (self != nullptr) {
            self->DrainPostedEvents();
        }
        return 0;
    }

    if (msg == WM_CLOSE) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        ::DestroyWindow(hwnd);
        return 0;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace liteshell::core
