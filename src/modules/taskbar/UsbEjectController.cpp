#include "UsbEjectController.h"

#include <cfgmgr32.h>
#include <dbt.h>
#include <setupapi.h>
#include <winioctl.h>

#include <algorithm>
#include <cwctype>
#include <map>
#include <unordered_set>

#include "common/I18n.h"
#include "common/Logger.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "os/protocol/TrayProtocolParser.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules::taskbar {

namespace {

constexpr wchar_t kUsbEjectWndClass[] = L"LiteShell_UsbEjectTrayWnd";
constexpr UINT kWmUsbTrayCallback = WM_APP + 0x41;
constexpr UINT kWmUsbScanComplete = WM_APP + 0x42;
constexpr UINT kWmUsbEjectComplete = WM_APP + 0x43;
constexpr UINT_PTR kTimerIdDebounceScan = 0x5101;
constexpr UINT kTrayIconUid = 1226u;

// Standard Windows HotPlug tray icon GUID so user pin preferences remain stable.
constexpr GUID kHotPlugTrayGuid = {
    0x7820AE78, 0x23E3, 0x4229, {0x82, 0xC1, 0xE4, 0x1C, 0xB6, 0x7D, 0x5B, 0x9C}};

constexpr GUID kGuidDevInterfaceDisk = {
    0x53F56307, 0xB6BF, 0x11D0, {0x94, 0xF2, 0x00, 0xA0, 0xC9, 0x1E, 0xFB, 0x8B}};
constexpr GUID kGuidDevInterfaceVolume = {
    0x53F5630D, 0xB6BF, 0x11D0, {0x94, 0xF2, 0x00, 0xA0, 0xC9, 0x1E, 0xFB, 0x8B}};
constexpr GUID kGuidDevInterfaceCdRom = {
    0x53F56308, 0xB6BF, 0x11D0, {0x94, 0xF2, 0x00, 0xA0, 0xC9, 0x1E, 0xFB, 0x8B}};

// DEVPKEY_Device_BusReportedDeviceDesc = {540B947E-8B40-45BC-A8A2-6A0B894CBDA2}, 4
constexpr DEVPROPKEY kDevPkeyBusReportedDeviceDesc = {
    {0x540B947E, 0x8B40, 0x45BC, {0xA8, 0xA2, 0x6A, 0x0B, 0x89, 0x4C, 0xBD, 0xA2}},
    4};

[[nodiscard]] bool IsZhLocale() noexcept {
    const auto lang = I18n::GetLanguage();
    return lang == Language::ZhCN || lang == Language::ZhTW;
}

[[nodiscard]] std::wstring LocalizeText(const wchar_t* zh_cn, const wchar_t* en_us) {
    if (IsZhLocale()) {
        return ZhUiStr(zh_cn);
    }
    return en_us ? std::wstring(en_us) : std::wstring{};
}

[[nodiscard]] std::wstring GetDevNodeRegistryString(DEVINST dev, ULONG prop) {
    ULONG len = 0;
    const CONFIGRET cr = ::CM_Get_DevNode_Registry_PropertyW(
        dev, prop, nullptr, nullptr, &len, 0);
    if (cr != CR_BUFFER_SMALL || len < sizeof(wchar_t) || len > 4096u) {
        return {};
    }
    std::wstring buf(len / sizeof(wchar_t), L'\0');
    if (::CM_Get_DevNode_Registry_PropertyW(
            dev, prop, nullptr, buf.data(), &len, 0) != CR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] bool IsUsbHubService(DEVINST dev) {
    const std::wstring svc = GetDevNodeRegistryString(dev, CM_DRP_SERVICE);
    return ::_wcsicmp(svc.c_str(), L"USBHUB") == 0 ||
           ::_wcsicmp(svc.c_str(), L"USBHUB3") == 0 ||
           ::_wcsicmp(svc.c_str(), L"USBXHCI") == 0 ||
           ::_wcsicmp(svc.c_str(), L"USBEHCI") == 0;
}

// Virtual disk images (ISO/IMG/VHD/VHDX) mounted via Microsoft's VHD loopback HBA
// (service "vhdmp" / root "vdrvroot") expose CM_DEVCAP_EJECTSUPPORTED without
// CM_DEVCAP_REMOVABLE and reject CM_Request_Device_EjectW with PNP_VetoIllegalDeviceRequest.
// Match Windows 11 native Safely Remove Hardware: exclude them from the USB hardware tray
// (they are ejected cleanly from File Manager via virtdisk.dll DetachVirtualDisk).
[[nodiscard]] bool IsVirtualDiskLoopbackDevice(DEVINST dev) {
    DEVINST cur = dev;
    for (int depth = 0; depth < 4 && cur != 0; ++depth) {
        const std::wstring svc = GetDevNodeRegistryString(cur, CM_DRP_SERVICE);
        if (::_wcsicmp(svc.c_str(), L"vhdmp") == 0 ||
            ::_wcsicmp(svc.c_str(), L"vdrvroot") == 0) {
            return true;
        }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS) {
            break;
        }
        cur = parent;
    }
    return false;
}

// CM_Get_Device_IDW returns uppercase device instance IDs while CM_Get_Device_ID_ListW
// returns mixed-case IDs; normalize to uppercase before map lookups/deduplication.
[[nodiscard]] std::wstring NormalizeDevInstKey(std::wstring_view id) {
    std::wstring key(id);
    for (wchar_t& ch : key) {
        ch = static_cast<wchar_t>(::towupper(ch));
    }
    return key;
}

[[nodiscard]] bool HasRemovableStorageCap(DEVINST dev) noexcept {
    ULONG status = 0;
    ULONG problem = 0;
    if (::CM_Get_DevNode_Status(&status, &problem, dev, 0) != CR_SUCCESS) {
        return false;
    }
    if ((status & DN_STARTED) == 0) {
        return false;
    }
    ULONG caps = 0;
    ULONG len = sizeof(caps);
    if (::CM_Get_DevNode_Registry_PropertyW(
            dev, CM_DRP_CAPABILITIES, nullptr, &caps, &len, 0) != CR_SUCCESS) {
        return false;
    }
    if ((caps & CM_DEVCAP_DOCKDEVICE) != 0) {
        return false;
    }
    return (caps & (CM_DEVCAP_REMOVABLE | CM_DEVCAP_EJECTSUPPORTED)) != 0 ||
           (status & DN_REMOVABLE) != 0;
}

[[nodiscard]] bool IsStrictNonStorageHotPlug(DEVINST dev) noexcept {
    ULONG status = 0;
    ULONG problem = 0;
    if (::CM_Get_DevNode_Status(&status, &problem, dev, 0) != CR_SUCCESS) {
        return false;
    }
    if ((status & DN_STARTED) == 0) {
        return false;
    }
    ULONG caps = 0;
    ULONG len = sizeof(caps);
    if (::CM_Get_DevNode_Registry_PropertyW(
            dev, CM_DRP_CAPABILITIES, nullptr, &caps, &len, 0) != CR_SUCCESS) {
        return false;
    }
    if ((caps & CM_DEVCAP_DOCKDEVICE) != 0) {
        return false;
    }
    const bool removable = (caps & CM_DEVCAP_REMOVABLE) != 0;
    const bool surprise_ok = (caps & CM_DEVCAP_SURPRISEREMOVALOK) != 0;
    const bool eject_supported = (caps & CM_DEVCAP_EJECTSUPPORTED) != 0;
    return (removable && !surprise_ok) || eject_supported;
}

[[nodiscard]] std::wstring GetDevNodeBusReportedDesc(DEVINST dev) {
    DEVPROPTYPE prop_type = 0;
    ULONG len = 0;
    const CONFIGRET cr = ::CM_Get_DevNode_PropertyW(
        dev, &kDevPkeyBusReportedDeviceDesc, &prop_type, nullptr, &len, 0);
    if (cr != CR_BUFFER_SMALL || prop_type != DEVPROP_TYPE_STRING ||
        len < sizeof(wchar_t) || len > 4096u) {
        return {};
    }
    std::wstring buf(len / sizeof(wchar_t), L'\0');
    if (::CM_Get_DevNode_PropertyW(
            dev,
            &kDevPkeyBusReportedDeviceDesc,
            &prop_type,
            reinterpret_cast<PBYTE>(buf.data()),
            &len,
            0) != CR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] std::wstring StripGenericDiskSuffix(std::wstring name) {
    auto trim_right = [](std::wstring& s) {
        while (!s.empty() && std::iswspace(s.back())) {
            s.pop_back();
        }
    };
    trim_right(name);
    static constexpr std::wstring_view kSuffixes[] = {
        L" SCSI Disk Device",
        L" USB Device",
        L" Disk Device",
    };
    for (std::wstring_view suf : kSuffixes) {
        if (name.size() > suf.size() &&
            ::_wcsicmp(name.c_str() + (name.size() - suf.size()), suf.data()) == 0) {
            name.resize(name.size() - suf.size());
            trim_right(name);
            break;
        }
    }
    return name;
}

[[nodiscard]] std::wstring GetBestDeviceDisplayName(DEVINST preferred_child, DEVINST target) {
    // Match stock Windows Safely Remove Hardware naming: prefer the USB/bus-reported
    // product string on the eject target (e.g. "USB DISK 2.0", "Samsung PSSD T7"),
    // falling back to child friendly name with generic "USB Device"/"SCSI Disk Device" stripped.
    if (target != 0) {
        std::wstring bus_desc = GetDevNodeBusReportedDesc(target);
        if (!bus_desc.empty()) {
            return StripGenericDiskSuffix(std::move(bus_desc));
        }
        std::wstring target_friendly = GetDevNodeRegistryString(target, CM_DRP_FRIENDLYNAME);
        if (!target_friendly.empty()) {
            return StripGenericDiskSuffix(std::move(target_friendly));
        }
    }
    if (preferred_child != 0) {
        std::wstring child_friendly = GetDevNodeRegistryString(preferred_child, CM_DRP_FRIENDLYNAME);
        if (!child_friendly.empty()) {
            return StripGenericDiskSuffix(std::move(child_friendly));
        }
        std::wstring child_bus = GetDevNodeBusReportedDesc(preferred_child);
        if (!child_bus.empty()) {
            return StripGenericDiskSuffix(std::move(child_bus));
        }
        std::wstring child_desc = GetDevNodeRegistryString(preferred_child, CM_DRP_DEVICEDESC);
        if (!child_desc.empty()) {
            return StripGenericDiskSuffix(std::move(child_desc));
        }
    }
    if (target != 0) {
        std::wstring target_desc = GetDevNodeRegistryString(target, CM_DRP_DEVICEDESC);
        if (!target_desc.empty()) {
            return target_desc;
        }
    }
    return LocalizeText(L"USB 设备", L"USB Device");
}

[[nodiscard]] int32_t SelectOptimalStockIconPx(HWND ref_hwnd) noexcept {
    UINT dpi = 96;
    if (ref_hwnd && ::IsWindow(ref_hwnd)) {
        const UINT wdpi = ::GetDpiForWindow(ref_hwnd);
        if (wdpi >= 96) {
            dpi = wdpi;
        }
    }
    // Tray renders at 16 DIP. stobject.dll #210 provides hand-hinted 1px-stroke native
    // 32bpp frames at 16, 20, 24, 32, 40, 48, 64 px. Loading the exact 1:1 physical
    // pixel frame (100%->16, 125%->20, 150%->24, 200%->32, ...) avoids any resampling
    // blur and matches Windows 11's crisp thin stroke.
    const int32_t render_px = static_cast<int32_t>((16u * dpi + 48u) / 96u);
    static constexpr int32_t kNativeFrames[] = {16, 20, 24, 32, 40, 48, 64};
    int32_t best = 16;
    int32_t best_diff = std::abs(render_px - best);
    for (int32_t cand : kNativeFrames) {
        const int32_t diff = std::abs(render_px - cand);
        if (diff < best_diff) {
            best = cand;
            best_diff = diff;
        }
    }
    return best;
}

[[nodiscard]] HICON LoadStockHotPlugIcon(int32_t icon_px) noexcept {
    const wchar_t* const candidates[][2] = {
        {L"stobject.dll", reinterpret_cast<const wchar_t*>(static_cast<uintptr_t>(210))},
        {L"hotplug.dll", reinterpret_cast<const wchar_t*>(static_cast<uintptr_t>(100))},
    };
    for (const auto& cand : candidates) {
        HMODULE mod = ::LoadLibraryExW(
            cand[0], nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE | LOAD_LIBRARY_AS_DATAFILE);
        if (!mod) {
            continue;
        }
        HICON hi = static_cast<HICON>(::LoadImageW(
            mod, cand[1], IMAGE_ICON, icon_px, icon_px, LR_DEFAULTCOLOR));
        ::FreeLibrary(mod);
        if (hi != nullptr) {
            return hi;
        }
    }
    return nullptr;
}

[[nodiscard]] HICON RecolorMonochromeIconForLightTheme(HICON src_icon) noexcept {
    if (!src_icon) {
        return nullptr;
    }

    ICONINFO src_ii{};
    if (!::GetIconInfo(src_icon, &src_ii)) {
        return nullptr;
    }
    struct ScopedSrcCleanup {
        HBITMAP mask = nullptr;
        HBITMAP color = nullptr;
        ~ScopedSrcCleanup() noexcept {
            if (mask) ::DeleteObject(mask);
            if (color) ::DeleteObject(color);
        }
    } src_cleanup{src_ii.hbmMask, src_ii.hbmColor};

    if (!src_ii.hbmColor) {
        return nullptr;
    }

    BITMAP bm{};
    if (::GetObjectW(src_ii.hbmColor, sizeof(bm), &bm) == 0 ||
        bm.bmWidth <= 0 || bm.bmHeight == 0) {
        return nullptr;
    }
    const int32_t w = bm.bmWidth;
    const int32_t h = std::abs(bm.bmHeight);
    if (w > 256 || h > 256) {
        return nullptr;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dst_bits = nullptr;
    HDC screen_dc = ::GetDC(nullptr);
    HBITMAP color_bmp = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dst_bits, nullptr, 0);

    HICON tinted = nullptr;
    if (screen_dc && color_bmp && dst_bits) {
        // Read lossless straight-alpha 32bpp pixels directly from src_ii.hbmColor without
        // DrawIconEx double-blending, and reuse the stock icon's valid monochrome mask.
        const int lines = ::GetDIBits(
            screen_dc, src_ii.hbmColor, 0, static_cast<UINT>(h), dst_bits, &bmi, DIB_RGB_COLORS);
        if (lines == h) {
            auto* px = static_cast<uint8_t*>(dst_bits);
            const size_t total_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
            for (size_t i = 0; i < total_bytes; i += 4) {
                const uint8_t a = px[i + 3];
                if (a > 0) {
                    px[i + 0] = 24u;
                    px[i + 1] = 24u;
                    px[i + 2] = 24u;
                } else {
                    px[i + 0] = 0u;
                    px[i + 1] = 0u;
                    px[i + 2] = 0u;
                }
            }

            ICONINFO dst_ii{};
            dst_ii.fIcon = TRUE;
            dst_ii.hbmColor = color_bmp;
            dst_ii.hbmMask = src_ii.hbmMask;
            tinted = ::CreateIconIndirect(&dst_ii);
        }
    }

    if (color_bmp) ::DeleteObject(color_bmp);
    if (screen_dc) ::ReleaseDC(nullptr, screen_dc);
    return tinted;
}

[[nodiscard]] std::string WideToUtf8Safe(const std::wstring& w) {
    if (w.empty()) {
        return {};
    }
    const int n = ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(n), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

} // namespace

UsbEjectController::~UsbEjectController() noexcept {
    Shutdown();
}

bool UsbEjectController::Initialize(const ShellHostContext& ctx) {
    if (initialized_) {
        return true;
    }
    ctx_ = ctx;
    async_state_ = std::make_shared<AsyncState>();
    initialized_ = true;
    return true;
}

void UsbEjectController::Start(HWND primary_taskbar_hwnd) {
    if (!initialized_ || started_) {
        return;
    }
    primary_taskbar_hwnd_ = primary_taskbar_hwnd;
    started_ = true;

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    if (!::GetClassInfoExW(hinst, kUsbEjectWndClass, &wc)) {
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &StaticWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = kUsbEjectWndClass;
        (void)::RegisterClassExW(&wc);
    }

    // Top-level invisible WS_POPUP window (NOT HWND_MESSAGE) so Windows delivers
    // broadcast WM_DEVICECHANGE / DBT_DEVNODES_CHANGED notifications reliably.
    hwnd_ = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kUsbEjectWndClass,
        L"",
        WS_POPUP,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hinst,
        this);

    if (hwnd_ != nullptr) {
        async_state_->notify_hwnd = hwnd_;
        RegisterDeviceNotifications();
        ScheduleDebouncedScan(150);
    }
}

void UsbEjectController::OnThemeChanged() {
    if (!started_ || !tray_icon_added_) {
        return;
    }
    const bool dark = IsDarkTheme();
    if (dark != last_icon_dark_) {
        UpdateTrayIcon(/*show=*/true, /*force_icon_refresh=*/true);
    }
}

void UsbEjectController::Shutdown() noexcept {
    if (async_state_) {
        async_state_->alive.store(false, std::memory_order_release);
        async_state_->notify_hwnd = nullptr;
    }

    UpdateTrayIcon(/*show=*/false, /*force_icon_refresh=*/false);
    UnregisterDeviceNotifications();

    if (primary_taskbar_hwnd_) {
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(primary_taskbar_hwnd_);
    }
    if (hwnd_ != nullptr) {
        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(hwnd_);
        if (::IsWindow(hwnd_)) {
            ::KillTimer(hwnd_, kTimerIdDebounceScan);
            ::SetWindowLongPtrW(hwnd_, GWLP_USERDATA, 0);
            ::DestroyWindow(hwnd_);
        }
        hwnd_ = nullptr;
    }

    devices_.clear();
    primary_taskbar_hwnd_ = nullptr;
    started_ = false;
    initialized_ = false;
    ctx_ = {};
}

LRESULT CALLBACK UsbEjectController::StaticWndProc(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    UsbEjectController* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        self = static_cast<UsbEjectController*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<UsbEjectController*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self != nullptr) {
        return self->HandleMessage(hwnd, msg, wparam, lparam);
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT UsbEjectController::HandleMessage(
    HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_DEVICECHANGE:
            if (wparam == DBT_DEVICEARRIVAL ||
                wparam == DBT_DEVICEREMOVECOMPLETE ||
                wparam == DBT_DEVNODES_CHANGED) {
                ScheduleDebouncedScan(300);
            }
            return TRUE;

        case WM_TIMER:
            if (wparam == kTimerIdDebounceScan) {
                ::KillTimer(hwnd, kTimerIdDebounceScan);
                TriggerAsyncDeviceScan();
                return 0;
            }
            break;

        case kWmUsbScanComplete: {
            const uint64_t completed_gen = static_cast<uint64_t>(wparam);
            if (async_state_ &&
                completed_gen == async_state_->scan_gen.load(std::memory_order_acquire)) {
                ApplyScanResult();
            }
            return 0;
        }

        case kWmUsbEjectComplete:
            HandleEjectResult();
            return 0;

        case kWmUsbTrayCallback: {
            const UINT mouse_msg = LOWORD(static_cast<DWORD>(lparam));
            if (mouse_msg == WM_LBUTTONUP || mouse_msg == WM_RBUTTONUP) {
                POINT pt{};
                ::GetCursorPos(&pt);
                ShowEjectPopupMenu(PointI{pt.x, pt.y});
            }
            return 0;
        }

        default:
            break;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

void UsbEjectController::RegisterDeviceNotifications() noexcept {
    if (!hwnd_) {
        return;
    }
    auto reg = [this](const GUID& guid) noexcept -> HDEVNOTIFY {
        DEV_BROADCAST_DEVICEINTERFACE_W dbi{};
        dbi.dbcc_size = sizeof(dbi);
        dbi.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        dbi.dbcc_classguid = guid;
        return ::RegisterDeviceNotificationW(hwnd_, &dbi, DEVICE_NOTIFY_WINDOW_HANDLE);
    };
    dev_notify_disk_ = reg(kGuidDevInterfaceDisk);
    dev_notify_vol_ = reg(kGuidDevInterfaceVolume);
    dev_notify_cdrom_ = reg(kGuidDevInterfaceCdRom);
}

void UsbEjectController::UnregisterDeviceNotifications() noexcept {
    if (dev_notify_disk_) {
        ::UnregisterDeviceNotification(dev_notify_disk_);
        dev_notify_disk_ = nullptr;
    }
    if (dev_notify_vol_) {
        ::UnregisterDeviceNotification(dev_notify_vol_);
        dev_notify_vol_ = nullptr;
    }
    if (dev_notify_cdrom_) {
        ::UnregisterDeviceNotification(dev_notify_cdrom_);
        dev_notify_cdrom_ = nullptr;
    }
}

void UsbEjectController::ScheduleDebouncedScan(UINT delay_ms) noexcept {
    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::SetTimer(hwnd_, kTimerIdDebounceScan, delay_ms, nullptr);
    }
}

void UsbEjectController::TriggerAsyncDeviceScan() {
    if (!started_ || !async_state_ || !async_state_->alive.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t gen = async_state_->scan_gen.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    auto state = async_state_;

    auto work = [state, gen]() {
        if (!state->alive.load(std::memory_order_acquire)) {
            return;
        }
        std::vector<EjectableUsbDevice> found = EnumerateEjectableDevices();
        if (!state->alive.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (gen == state->scan_gen.load(std::memory_order_acquire)) {
                state->latest_devices = std::move(found);
            }
        }
        const HWND target = state->notify_hwnd;
        if (target && ::IsWindow(target)) {
            ::PostMessageW(target, kWmUsbScanComplete, static_cast<WPARAM>(gen), 0);
        }
    };

    if (ctx_.threadPool) {
        ctx_.threadPool->SubmitMta(std::move(work));
    } else {
        work();
    }
}

void UsbEjectController::ApplyScanResult() {
    if (!async_state_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(async_state_->mutex);
        devices_ = async_state_->latest_devices;
    }
    UpdateTrayIcon(/*show=*/!devices_.empty(), /*force_icon_refresh=*/false);
}

bool UsbEjectController::IsDarkTheme() const noexcept {
    if (ctx_.themeManager) {
        return ctx_.themeManager->IsDarkMode();
    }
    return true;
}

HICON UsbEjectController::BuildThemeMatchedTrayIcon() const noexcept {
    const int32_t icon_px = SelectOptimalStockIconPx(primary_taskbar_hwnd_);
    HICON stock = LoadStockHotPlugIcon(icon_px);
    if (!stock) {
        return nullptr;
    }
    if (IsDarkTheme()) {
        return stock;
    }
    HICON dark_glyph = RecolorMonochromeIconForLightTheme(stock);
    if (dark_glyph) {
        ::DestroyIcon(stock);
        return dark_glyph;
    }
    return stock;
}

void UsbEjectController::UpdateTrayIcon(bool show, bool force_icon_refresh) noexcept {
    if (!hwnd_ || !::IsWindow(hwnd_)) {
        return;
    }
    if (!show) {
        if (tray_icon_added_) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd_;
            nid.uID = kTrayIconUid;
            nid.uFlags = NIF_GUID;
            nid.guidItem = kHotPlugTrayGuid;
            (void)::Shell_NotifyIconW(NIM_DELETE, &nid);
            tray_icon_added_ = false;
            last_icon_px_ = 0;
        }
        return;
    }

    const bool is_dark = IsDarkTheme();
    const int32_t target_icon_px = SelectOptimalStockIconPx(primary_taskbar_hwnd_);
    if (tray_icon_added_ && !force_icon_refresh &&
        is_dark == last_icon_dark_ && target_icon_px == last_icon_px_) {
        return;
    }

    HICON hicon = BuildThemeMatchedTrayIcon();
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = kTrayIconUid;
    nid.uFlags = NIF_MESSAGE | NIF_TIP | NIF_GUID | (hicon ? NIF_ICON : 0u);
    nid.uCallbackMessage = kWmUsbTrayCallback;
    nid.hIcon = hicon;
    nid.guidItem = kHotPlugTrayGuid;
    const std::wstring tip = LocalizeText(
        L"安全删除硬件并弹出媒体",
        L"Safely Remove Hardware and Eject Media");
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);

    const DWORD cmd = tray_icon_added_ ? NIM_MODIFY : NIM_ADD;
    if (::Shell_NotifyIconW(cmd, &nid) != FALSE) {
        tray_icon_added_ = true;
        last_icon_dark_ = is_dark;
        last_icon_px_ = target_icon_px;
    } else if (cmd == NIM_MODIFY) {
        if (::Shell_NotifyIconW(NIM_ADD, &nid) != FALSE) {
            tray_icon_added_ = true;
            last_icon_dark_ = is_dark;
            last_icon_px_ = target_icon_px;
        }
    }

    if (hicon) {
        ::DestroyIcon(hicon);
    }
}

void UsbEjectController::ShowEjectPopupMenu(PointI screen_pt) {
    if (!started_) {
        return;
    }

    // Refresh synchronously if somehow empty, otherwise use live snapshot.
    if (devices_.empty()) {
        devices_ = EnumerateEjectableDevices();
        if (devices_.empty()) {
            UpdateTrayIcon(false, false);
            return;
        }
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    ui::PopupMenuServices svcs{};
    svcs.render_engine = ctx_.renderEngine;
    svcs.brush_cache = ctx_.brushFontCache;
    svcs.texture_pool = ctx_.texturePool;
    svcs.theme_manager = ctx_.themeManager;
    svcs.event_bus = ctx_.eventBus;
    (void)popup.Initialize(svcs);

    std::vector<ui::PopupMenuItem> items;
    items.reserve(devices_.size() * 2u);

    // Match Windows 11 Safely Remove Hardware two-line menu structure:
    //   [Eject] 弹出 USB DISK 2.0        (clickable)
    //             ESD-USB (D:)           (disabled volume row(s), one per partition)
    for (const auto& dev : devices_) {
        ui::PopupMenuItem eject_item{};
        eject_item.label = LocalizeText(L"弹出 ", L"Eject ") + dev.display_name;
        eject_item.icon = core::FluentIconGlyph::Eject;
        EjectableUsbDevice dev_copy = dev;
        eject_item.on_invoke = [this, dev_copy = std::move(dev_copy)]() {
            EjectDeviceAsync(dev_copy);
        };
        items.push_back(std::move(eject_item));

        for (const auto& vol_label : dev.drive_labels) {
            ui::PopupMenuItem vol_item{};
            vol_item.label = L"  " + vol_label;
            vol_item.is_enabled = false;
            items.push_back(std::move(vol_item));
        }
    }

    // Do NOT broadcast RequestDismissAllFlyoutsEvent when opening from the tray so
    // TrayOverflowFlyout remains visible underneath, matching third-party tray menus.
    ui::PopupMenuPlacement placement{};
    placement.anchor_pt = screen_pt;
    placement.monitor =
        ::MonitorFromPoint(POINT{screen_pt.x, screen_pt.y}, MONITOR_DEFAULTTONEAREST);
    placement.h_align = ui::PopupMenuAlignHorizontal::LeftAlign;
    placement.v_align = ui::PopupMenuAlignVertical::BottomAlign;
    placement.min_width_dip = 204.0f;
    placement.max_width_dip = 320.0f;
    placement.dismiss_other_flyouts = false;
    (void)popup.ShowWithPlacement(hwnd_, placement, std::move(items));
}

void UsbEjectController::EjectDeviceAsync(const EjectableUsbDevice& dev) {
    if (!async_state_ || !async_state_->alive.load(std::memory_order_acquire)) {
        return;
    }
    auto state = async_state_;
    std::wstring dev_id = dev.dev_inst_id;
    std::wstring dev_name = dev.display_name;

    auto work = [state, dev_id = std::move(dev_id), dev_name = std::move(dev_name)]() {
        if (!state->alive.load(std::memory_order_acquire)) {
            return;
        }
        bool ejected = false;
        std::wstring veto_str;

        DEVINST dev_inst = 0;
        if (::CM_Locate_DevNodeW(
                &dev_inst,
                const_cast<DEVINSTID_W>(dev_id.c_str()),
                CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS) {
            PNP_VETO_TYPE veto_type = PNP_VetoTypeUnknown;
            wchar_t veto_buf[MAX_PATH]{};
            const CONFIGRET cr = ::CM_Request_Device_EjectW(
                dev_inst, &veto_type, veto_buf, static_cast<ULONG>(std::size(veto_buf)), 0);
            if (cr == CR_SUCCESS && veto_type == PNP_VetoTypeUnknown) {
                ejected = true;
            } else if (veto_buf[0] != L'\0') {
                veto_str = veto_buf;
            }
        }

        if (!state->alive.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->last_eject_device_name = dev_name;
            state->last_eject_success = ejected;
            state->last_eject_veto_name = std::move(veto_str);
            state->has_eject_result = true;
        }
        const HWND target = state->notify_hwnd;
        if (target && ::IsWindow(target)) {
            ::PostMessageW(target, kWmUsbEjectComplete, 0, 0);
        }
    };

    if (ctx_.threadPool) {
        ctx_.threadPool->SubmitMta(std::move(work));
    } else {
        work();
    }
}

void UsbEjectController::HandleEjectResult() {
    if (!async_state_) {
        return;
    }
    std::wstring dev_name;
    bool success = false;
    std::wstring veto_name;
    {
        std::lock_guard<std::mutex> lock(async_state_->mutex);
        if (!async_state_->has_eject_result) {
            return;
        }
        dev_name = std::move(async_state_->last_eject_device_name);
        success = async_state_->last_eject_success;
        veto_name = std::move(async_state_->last_eject_veto_name);
        async_state_->has_eject_result = false;
    }

    if (ctx_.eventBus) {
        events::ShowNotificationToastEvent ev{};
        ev.source = events::NotificationToastSource::TrayBalloon;
        ev.appName = LocalizeText(L"安全删除硬件", L"Safely Remove Hardware");
        ev.appId = L"LiteShell.UsbEject";
        if (success) {
            ev.infoFlags = NIIF_INFO;
            ev.title = LocalizeText(L"安全地移除硬件", L"Safe To Remove Hardware");
            ev.body = LocalizeText(
                          L"现在可以安全地从计算机移除“",
                          L"The '") +
                      dev_name +
                      LocalizeText(
                          L"”设备。",
                          L"' device can now be safely removed from the computer.");
        } else {
            ev.infoFlags = NIIF_WARNING;
            ev.title = LocalizeText(L"弹出设备时出现问题", L"Problem Ejecting Device");
            ev.body = LocalizeText(
                          L"Windows 无法停止“",
                          L"Windows can't stop your '") +
                      dev_name +
                      LocalizeText(
                          L"”设备，因为某个程序仍在使用它。请关闭可能使用该设备的所有程序，然后重试。",
                          L"' device because a program is still using it. Close any programs that might be using the device, and then try again.");
            if (!veto_name.empty()) {
                LS_LOG_WARN("UsbEject", "Eject vetoed for device (veto={})",
                    WideToUtf8Safe(veto_name));
            }
        }
        ctx_.eventBus->Publish(ev);
    }

    ScheduleDebouncedScan(250);
}

std::vector<EjectableUsbDevice> UsbEjectController::EnumerateEjectableDevices() {
    // 1. Build map: (DeviceType, DeviceNumber) -> mounted drive labels (e.g., "ESD-USB (D:)")
    std::map<std::pair<DWORD, DWORD>, std::vector<std::wstring>> storage_to_drives;
    const DWORD drive_mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drive_mask & (1u << i)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        const wchar_t root[] = {letter, L':', L'\\', L'\0'};
        const UINT drive_type = ::GetDriveTypeW(root);
        if (drive_type != DRIVE_REMOVABLE && drive_type != DRIVE_FIXED && drive_type != DRIVE_CDROM) {
            continue;
        }
        const wchar_t vol_path[] = {L'\\', L'\\', L'.', L'\\', letter, L':', L'\0'};
        HANDLE h = ::CreateFileW(
            vol_path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }
        wchar_t label[MAX_PATH]{};
        (void)::GetVolumeInformationW(
            root, label, static_cast<DWORD>(std::size(label)),
            nullptr, nullptr, nullptr, nullptr, 0);
        std::wstring entry;
        if (label[0] != L'\0') {
            entry = std::wstring(label) + L" (" + letter + L":)";
        } else if (drive_type == DRIVE_REMOVABLE) {
            entry = LocalizeText(L"U 盘", L"USB Drive") + L" (" + letter + L":)";
        } else if (drive_type == DRIVE_CDROM) {
            entry = LocalizeText(L"CD 驱动器", L"CD Drive") + L" (" + letter + L":)";
        } else {
            entry = LocalizeText(L"本地磁盘", L"Local Disk") + L" (" + letter + L":)";
        }

        STORAGE_DEVICE_NUMBER sdn{};
        DWORD bytes = 0;
        if (::DeviceIoControl(
                h, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0, &sdn, sizeof(sdn), &bytes, nullptr) &&
            (sdn.DeviceType == FILE_DEVICE_DISK || sdn.DeviceType == FILE_DEVICE_CD_ROM) &&
            sdn.DeviceNumber != MAXDWORD) {
            storage_to_drives[{sdn.DeviceType, sdn.DeviceNumber}].push_back(std::move(entry));
        } else {
            // Fallback for multi-extent / dynamic volumes on external HDDs/SSDs
            alignas(VOLUME_DISK_EXTENTS) uint8_t ext_buf[sizeof(VOLUME_DISK_EXTENTS) + sizeof(DISK_EXTENT) * 8]{};
            if (::DeviceIoControl(
                    h,
                    IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                    nullptr,
                    0,
                    ext_buf,
                    static_cast<DWORD>(sizeof(ext_buf)),
                    &bytes,
                    nullptr) &&
                bytes >= offsetof(VOLUME_DISK_EXTENTS, Extents)) {
                const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(ext_buf);
                const DWORD max_fit = static_cast<DWORD>(
                    (bytes - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT));
                const DWORD count = (std::min)({extents->NumberOfDiskExtents, max_fit, static_cast<DWORD>(8u)});
                for (DWORD ei = 0; ei < count; ++ei) {
                    if (extents->Extents[ei].ExtentLength.QuadPart <= 0) {
                        continue;
                    }
                    auto& dst = storage_to_drives[{FILE_DEVICE_DISK, extents->Extents[ei].DiskNumber}];
                    if (std::find(dst.begin(), dst.end(), entry) == dst.end()) {
                        dst.push_back(entry);
                    }
                }
            }
        }
        ::CloseHandle(h);
    }

    // Deduplicate by top-level ejectable DevInst ID
    std::map<std::wstring, EjectableUsbDevice> by_target_id;
    std::vector<std::wstring> insertion_order;

    auto scan_storage_interface = [&](const GUID& iface_guid, DWORD expected_dev_type) {
        HDEVINFO hdi = ::SetupDiGetClassDevsW(
            &iface_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (hdi == INVALID_HANDLE_VALUE) {
            return;
        }
        SP_DEVICE_INTERFACE_DATA did{};
        did.cbSize = sizeof(did);
        for (DWORD idx = 0;
             ::SetupDiEnumDeviceInterfaces(hdi, nullptr, &iface_guid, idx, &did);
             ++idx) {
            DWORD req_size = 0;
            (void)::SetupDiGetDeviceInterfaceDetailW(hdi, &did, nullptr, 0, &req_size, nullptr);
            if (req_size == 0 || req_size > 8192u) {
                continue;
            }
            std::vector<uint8_t> buf(req_size);
            auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            SP_DEVINFO_DATA dev_data{};
            dev_data.cbSize = sizeof(dev_data);
            if (!::SetupDiGetDeviceInterfaceDetailW(
                    hdi, &did, detail, req_size, nullptr, &dev_data)) {
                continue;
            }

            if (IsVirtualDiskLoopbackDevice(dev_data.DevInst)) {
                continue;
            }

            // Walk up parent chain to find top-level removable ancestor (stopping before USB hubs)
            DEVINST cur = dev_data.DevInst;
            DEVINST eject_target = HasRemovableStorageCap(cur) ? cur : 0;
            DEVINST parent = 0;
            for (int depth = 0; depth < 6 && ::CM_Get_Parent(&parent, cur, 0) == CR_SUCCESS; ++depth) {
                if (IsUsbHubService(parent)) {
                    break;
                }
                if (HasRemovableStorageCap(parent)) {
                    eject_target = parent;
                }
                cur = parent;
            }
            if (eject_target == 0) {
                continue;
            }

            wchar_t target_id_buf[MAX_DEVICE_ID_LEN]{};
            if (::CM_Get_Device_IDW(eject_target, target_id_buf, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
                target_id_buf[0] == L'\0') {
                continue;
            }
            std::wstring target_id(target_id_buf);
            const std::wstring target_key = NormalizeDevInstKey(target_id);

            auto it = by_target_id.find(target_key);
            if (it == by_target_id.end()) {
                EjectableUsbDevice dev{};
                dev.dev_inst_id = target_id;
                dev.display_name = GetBestDeviceDisplayName(dev_data.DevInst, eject_target);
                insertion_order.push_back(target_key);
                it = by_target_id.emplace(target_key, std::move(dev)).first;
            }

            HANDLE hd = ::CreateFileW(
                detail->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr, OPEN_EXISTING, 0, nullptr);
            if (hd != INVALID_HANDLE_VALUE) {
                STORAGE_DEVICE_NUMBER sdn{};
                DWORD bytes = 0;
                if (::DeviceIoControl(
                        hd, IOCTL_STORAGE_GET_DEVICE_NUMBER, nullptr, 0,
                        &sdn, sizeof(sdn), &bytes, nullptr)) {
                    auto drv_it = storage_to_drives.find({expected_dev_type, sdn.DeviceNumber});
                    if (drv_it != storage_to_drives.end()) {
                        for (const auto& lbl : drv_it->second) {
                            auto& dst = it->second.drive_labels;
                            if (std::find(dst.begin(), dst.end(), lbl) == dst.end()) {
                                dst.push_back(lbl);
                            }
                        }
                    }
                }
                ::CloseHandle(hd);
            }
        }
        ::SetupDiDestroyDeviceInfoList(hdi);
    };

    scan_storage_interface(kGuidDevInterfaceDisk, FILE_DEVICE_DISK);
    scan_storage_interface(kGuidDevInterfaceCdRom, FILE_DEVICE_CD_ROM);

    // 2. Also detect non-storage hotplug devices that explicitly forbid surprise removal
    //    (e.g. external PCIe / Thunderbolt devices, docks requiring safe eject).
    ULONG id_list_len = 0;
    if (::CM_Get_Device_ID_List_SizeW(&id_list_len, nullptr, CM_GETIDLIST_FILTER_PRESENT) == CR_SUCCESS &&
        id_list_len > 0 && id_list_len <= 1024u * 1024u) {
        std::vector<wchar_t> id_list(id_list_len);
        if (::CM_Get_Device_ID_ListW(
                nullptr, id_list.data(), id_list_len, CM_GETIDLIST_FILTER_PRESENT) == CR_SUCCESS) {
            for (const wchar_t* p = id_list.data(); *p != L'\0'; p += std::wcslen(p) + 1) {
                DEVINST dev = 0;
                if (::CM_Locate_DevNodeW(
                        &dev, const_cast<DEVINSTID_W>(p), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
                    continue;
                }
                if (!IsStrictNonStorageHotPlug(dev) ||
                    IsUsbHubService(dev) ||
                    IsVirtualDiskLoopbackDevice(dev)) {
                    continue;
                }
                // Skip if an ancestor is already listed (e.g. a storage USB parent) or hotplug
                DEVINST cur = dev;
                DEVINST parent = 0;
                bool has_hotplug_ancestor = false;
                for (int depth = 0; depth < 6 && ::CM_Get_Parent(&parent, cur, 0) == CR_SUCCESS; ++depth) {
                    wchar_t parent_id_buf[MAX_DEVICE_ID_LEN]{};
                    if (::CM_Get_Device_IDW(parent, parent_id_buf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS &&
                        by_target_id.find(NormalizeDevInstKey(parent_id_buf)) != by_target_id.end()) {
                        has_hotplug_ancestor = true;
                        break;
                    }
                    if (IsStrictNonStorageHotPlug(parent) && !IsUsbHubService(parent)) {
                        has_hotplug_ancestor = true;
                        break;
                    }
                    cur = parent;
                }
                if (has_hotplug_ancestor) {
                    continue;
                }
                std::wstring id_str(p);
                const std::wstring id_key = NormalizeDevInstKey(id_str);
                if (by_target_id.find(id_key) == by_target_id.end()) {
                    EjectableUsbDevice item{};
                    item.dev_inst_id = std::move(id_str);
                    item.display_name = GetBestDeviceDisplayName(dev, dev);
                    insertion_order.push_back(id_key);
                    by_target_id.emplace(id_key, std::move(item));
                }
            }
        }
    }

    std::vector<EjectableUsbDevice> result;
    result.reserve(insertion_order.size());
    for (const auto& id : insertion_order) {
        auto it = by_target_id.find(id);
        if (it != by_target_id.end()) {
            result.push_back(std::move(it->second));
        }
    }

    // Keep multi-device ordering stable across rescans (by first drive letter, then display name)
    auto extract_first_drive_letter = [](const EjectableUsbDevice& d) -> wchar_t {
        if (d.drive_labels.empty()) {
            return L'~';
        }
        const std::wstring& s = d.drive_labels.front();
        const size_t colon = s.rfind(L':');
        if (colon != std::wstring::npos && colon > 0) {
            return static_cast<wchar_t>(std::towupper(s[colon - 1]));
        }
        return L'~';
    };
    std::stable_sort(result.begin(), result.end(),
        [&](const EjectableUsbDevice& a, const EjectableUsbDevice& b) {
            const wchar_t la = extract_first_drive_letter(a);
            const wchar_t lb = extract_first_drive_letter(b);
            if (la != lb) {
                return la < lb;
            }
            return ::_wcsicmp(a.display_name.c_str(), b.display_name.c_str()) < 0;
        });
    return result;
}

} // namespace liteshell::modules::taskbar
