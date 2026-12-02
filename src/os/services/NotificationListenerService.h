#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"

namespace liteshell::os {

// ============================================================================
// Modern Windows 10/11 Toast Listener (WinRT UserNotificationListener)
// Captures incoming WinRT toasts (Chrome/Edge/Electron/UWP/System) on a
// dedicated MTA worker thread and supports async queue consumption via
// RemoveNotification() so notifications do not pile up on Shell exit.
// ============================================================================

struct SystemToastNotification {
    uint32_t id = 0;
    std::wstring app_name;
    std::wstring app_id;          // AUMID (fallback to app_name)
    std::wstring title;
    std::wstring body;
    std::wstring launch_args;     // <toast launch="..."> from wpndatabase.db
    std::wstring activation_type; // <toast activationType="..."> (e.g. "protocol")
    bool audio_silent = false;    // <audio silent="true"/> from wpndatabase.db
    std::wstring audio_src;       // <audio src="ms-winsoundevent:..."/> from wpndatabase.db
    uint64_t created_filetime = 0; // UTC FILETIME (100ns ticks since 1601-01-01)
    DecodedIconBitmap app_icon;
};

struct ToastActivationRequest {
    std::wstring app_id;
    std::wstring app_name;
    std::wstring launch_args;
    std::wstring activation_type;
};

class NotificationListenerService {
public:
    using ToastAddedCallback = std::function<void(SystemToastNotification&&)>;
    using ToastRemovedCallback = std::function<void(uint32_t)>;

    NotificationListenerService();
    ~NotificationListenerService() noexcept;

    NotificationListenerService(const NotificationListenerService&) = delete;
    NotificationListenerService& operator=(const NotificationListenerService&) = delete;
    NotificationListenerService(NotificationListenerService&&) = delete;
    NotificationListenerService& operator=(NotificationListenerService&&) = delete;

    bool Start();
    void Stop() noexcept;

    [[nodiscard]] bool IsRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

    void SetCallbacks(ToastAddedCallback on_added, ToastRemovedCallback on_removed = nullptr);

    // Asynchronously removes a notification from Windows' WpnUserService store
    // (safe to call from UI thread; never blocks on WinRT IPC).
    void RemoveNotificationAsync(uint32_t notification_id);

    // Asynchronously activates a clicked WinRT toast on a detached background worker
    // (Protocol URI -> COM INotificationActivationCallback -> UWP AUMID -> Window fallback).
    static void ActivateToastAsync(ToastActivationRequest request);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace liteshell::os

namespace liteshell {
using os::NotificationListenerService;
using os::SystemToastNotification;
using os::ToastActivationRequest;
} // namespace liteshell
