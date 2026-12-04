#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/bus/IShellModule.h"
#include "os/pch.h"

namespace liteshell::modules::taskbar {

struct EjectableUsbDevice {
    std::wstring dev_inst_id;   // Top-level ejectable DevInst ID (e.g., USB\VID_...\...)
    std::wstring display_name;  // Friendly name (e.g., "USB DISK 2.0 USB Device")
    std::vector<std::wstring> drive_labels; // e.g., {"ESD-USB (D:)"} or {"E:"}
};

// Native lightweight USB "Safely Remove Hardware and Eject Media" tray component.
// Replaces the heavyweight stobject.dll ShellServiceObject (+29 MB / 84 DLLs + duplicate
// legacy Volume/Battery/Bluetooth icons) with direct CfgMgr32/SetupAPI device enumeration,
// async CM_Request_Device_EjectW, and LiteShell's Fluent PopupMenuWindow + Toast notifications.
class UsbEjectController {
public:
    UsbEjectController() = default;
    ~UsbEjectController() noexcept;

    UsbEjectController(const UsbEjectController&) = delete;
    UsbEjectController& operator=(const UsbEjectController&) = delete;

    bool Initialize(const ShellHostContext& ctx);
    void Start(HWND primary_taskbar_hwnd);
    void SetPrimaryTaskbarHwnd(HWND primary_taskbar_hwnd) noexcept {
        primary_taskbar_hwnd_ = primary_taskbar_hwnd;
    }
    void OnThemeChanged();
    void Shutdown() noexcept;

private:
    struct AsyncState {
        std::atomic<bool> alive{true};
        std::atomic<uint64_t> scan_gen{0};
        HWND notify_hwnd{nullptr};
        std::mutex mutex;
        std::vector<EjectableUsbDevice> latest_devices;
        std::wstring last_eject_device_name;
        bool last_eject_success{false};
        std::wstring last_eject_veto_name;
        bool has_eject_result{false};
    };

    static LRESULT CALLBACK StaticWndProc(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept;
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    void RegisterDeviceNotifications() noexcept;
    void UnregisterDeviceNotifications() noexcept;
    void ScheduleDebouncedScan(UINT delay_ms) noexcept;
    void TriggerAsyncDeviceScan();
    void ApplyScanResult();
    void UpdateTrayIcon(bool show, bool force_icon_refresh) noexcept;
    void ShowEjectPopupMenu(PointI screen_pt);
    void EjectDeviceAsync(const EjectableUsbDevice& dev);
    void HandleEjectResult();

    [[nodiscard]] static std::vector<EjectableUsbDevice> EnumerateEjectableDevices();
    [[nodiscard]] HICON BuildThemeMatchedTrayIcon() const noexcept;
    [[nodiscard]] bool IsDarkTheme() const noexcept;

    ShellHostContext ctx_{};
    HWND hwnd_{nullptr};
    HWND primary_taskbar_hwnd_{nullptr};
    HDEVNOTIFY dev_notify_disk_{nullptr};
    HDEVNOTIFY dev_notify_vol_{nullptr};
    HDEVNOTIFY dev_notify_cdrom_{nullptr};
    bool initialized_{false};
    bool started_{false};
    bool tray_icon_added_{false};
    bool last_icon_dark_{true};
    int32_t last_icon_px_{0};
    std::vector<EjectableUsbDevice> devices_;
    std::shared_ptr<AsyncState> async_state_;
};

} // namespace liteshell::modules::taskbar
