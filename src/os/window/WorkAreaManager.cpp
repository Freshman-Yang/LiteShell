#include "os/pch.h"
#include "os/window/WorkAreaManager.h"
#include "os/window/ShellHooks.h"
#include "os/window/Win32Window.h"

namespace liteshell::os {

namespace {

// Wire structures sent by shell32!SHAppBarMessage via WM_COPYDATA (dwData = 0)
#pragma pack(push, 1)
struct AppBarDataWire32 {
    uint32_t cb_size;
    uint32_t hwnd; // 32-bit handle zero-extended in wire protocol
    uint32_t callback_message;
    uint32_t edge;
    RECT rc;
    int64_t lparam;
};

struct AppBarMsgDataWire {
    AppBarDataWire32 abd;
    uint32_t message;
    uint32_t padding;
    uint64_t shared_mem_handle;
    uint32_t source_process_id;
    uint32_t reserved;
};
#pragma pack(pop)

static_assert(sizeof(AppBarDataWire32) == 40, "AppBarDataWire32 must match 40-byte shell32 wire layout");
static_assert(sizeof(AppBarMsgDataWire) == 64, "AppBarMsgDataWire must match 64-byte shell32 wire layout");

constexpr size_t kMaxThirdPartyAppBars = 64;

void WriteAppBarSharedMemory(
    uint64_t shared_mem_handle,
    uint32_t target_pid,
    uint32_t edge,
    const RECT& rc) noexcept {
    if (shared_mem_handle == 0 || target_pid == 0) {
        return;
    }

    const HANDLE h_shared =
        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(shared_mem_handle));
    void* mapped = ::SHLockShared(h_shared, target_pid);
    if (mapped == nullptr) {
        return;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(mapped, &mbi, sizeof(mbi)) == sizeof(mbi) &&
        mbi.State == MEM_COMMIT) {
        const uintptr_t base_addr = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t ptr_addr = reinterpret_cast<uintptr_t>(mapped);
        if (ptr_addr >= base_addr && mbi.RegionSize >= (ptr_addr - base_addr)) {
            const size_t avail = mbi.RegionSize - (ptr_addr - base_addr);
            if (avail >= sizeof(AppBarDataWire32)) {
                auto* out_abd = static_cast<AppBarDataWire32*>(mapped);
                if (out_abd->cb_size == sizeof(AppBarDataWire32)) {
                    out_abd->edge = edge;
                    out_abd->rc = rc;
                }
            }
        }
    }

    (void)::SHUnlockShared(mapped);
}

[[nodiscard]] RectI ClampAppBarRectToMonitor(
    const RectI& req,
    UINT edge,
    const MonitorInfo& mon,
    int32_t own_bottom_reserved_px) noexcept {
    const RectI& m = mon.monitor_rect;
    const int32_t max_w = (std::max)(0, m.Width() / 2);
    const int32_t max_h = (std::max)(0, m.Height() / 2);
    const int32_t avail_bottom = (std::max)(m.top, m.bottom - own_bottom_reserved_px);

    RectI out = req;
    out.left = std::clamp(out.left, m.left, m.right);
    out.right = std::clamp(out.right, out.left, m.right);
    out.top = std::clamp(out.top, m.top, avail_bottom);
    out.bottom = std::clamp(out.bottom, out.top, avail_bottom);

    switch (edge) {
        case ABE_LEFT: {
            const int32_t w = std::clamp(req.Width(), 0, max_w);
            out.left = m.left;
            out.right = m.left + w;
            out.top = m.top;
            out.bottom = avail_bottom;
            break;
        }
        case ABE_RIGHT: {
            const int32_t w = std::clamp(req.Width(), 0, max_w);
            out.right = m.right;
            out.left = m.right - w;
            out.top = m.top;
            out.bottom = avail_bottom;
            break;
        }
        case ABE_TOP: {
            const int32_t h = std::clamp(req.Height(), 0, max_h);
            out.left = m.left;
            out.right = m.right;
            out.top = m.top;
            out.bottom = (std::min)(avail_bottom, m.top + h);
            break;
        }
        case ABE_BOTTOM:
        default: {
            const int32_t h = std::clamp(req.Height(), 0, max_h);
            out.left = m.left;
            out.right = m.right;
            out.bottom = avail_bottom;
            out.top = (std::max)(m.top, avail_bottom - h);
            break;
        }
    }
    return out;
}

[[nodiscard]] bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

} // namespace

TaskbarVisibilityMode ParseTaskbarVisibilityMode(
    std::string_view mode_str, TaskbarVisibilityMode fallback) noexcept {
    if (EqualsIgnoreCaseAscii(mode_str, "always_visible") ||
        EqualsIgnoreCaseAscii(mode_str, "always")) {
        return TaskbarVisibilityMode::AlwaysVisible;
    }
    if (EqualsIgnoreCaseAscii(mode_str, "half_hidden") ||
        EqualsIgnoreCaseAscii(mode_str, "half")) {
        return TaskbarVisibilityMode::HalfHidden;
    }
    if (EqualsIgnoreCaseAscii(mode_str, "auto_hide") ||
        EqualsIgnoreCaseAscii(mode_str, "autohide")) {
        return TaskbarVisibilityMode::AutoHide;
    }
    return fallback;
}

TaskbarVisibilityMode ParseTaskbarVisibilityMode(
    std::wstring_view mode_str, TaskbarVisibilityMode fallback) noexcept {
    if (EqualsIgnoreCaseWide(mode_str, L"always_visible") ||
        EqualsIgnoreCaseWide(mode_str, L"always")) {
        return TaskbarVisibilityMode::AlwaysVisible;
    }
    if (EqualsIgnoreCaseWide(mode_str, L"half_hidden") ||
        EqualsIgnoreCaseWide(mode_str, L"half")) {
        return TaskbarVisibilityMode::HalfHidden;
    }
    if (EqualsIgnoreCaseWide(mode_str, L"auto_hide") ||
        EqualsIgnoreCaseWide(mode_str, L"autohide")) {
        return TaskbarVisibilityMode::AutoHide;
    }
    return fallback;
}

WorkAreaManager::~WorkAreaManager() noexcept {
    Shutdown();
}

void WorkAreaManager::Initialize(
    TaskbarVisibilityMode visibility_mode,
    float full_height_dip,
    float half_height_dip,
    bool show_on_secondary_monitors) {
    visibility_mode_ = visibility_mode;
    full_height_dip_ = full_height_dip > 0.0f ? full_height_dip : kDefaultFullTaskbarHeightDip;
    half_height_dip_ = half_height_dip > 0.0f ? half_height_dip : kDefaultHalfTaskbarHeightDip;
    show_on_secondary_monitors_ = show_on_secondary_monitors;
    initialized_ = true;

    RefreshMonitors(true);
}

void WorkAreaManager::Shutdown() noexcept {
    if (!initialized_) {
        return;
    }
    if (work_areas_claimed_) {
        RestoreDefaultWorkAreas();
    }
    appbars_.clear();
    autohide_appbars_.clear();
    topology_callbacks_.clear();
    legacy_topology_callback_id_ = 0;
    initialized_ = false;
}

uint64_t WorkAreaManager::AddTopologyChangedCallback(TopologyChangedCallback callback) {
    if (!callback) {
        return 0;
    }
    const uint64_t id = next_topology_callback_id_++;
    topology_callbacks_.emplace_back(id, std::move(callback));
    return id;
}

void WorkAreaManager::RemoveTopologyChangedCallback(uint64_t callback_id) noexcept {
    if (callback_id == 0) {
        return;
    }
    topology_callbacks_.erase(
        std::remove_if(
            topology_callbacks_.begin(),
            topology_callbacks_.end(),
            [callback_id](const auto& entry) { return entry.first == callback_id; }),
        topology_callbacks_.end());
    if (legacy_topology_callback_id_ == callback_id) {
        legacy_topology_callback_id_ = 0;
    }
}

void WorkAreaManager::SetTopologyChangedCallback(TopologyChangedCallback callback) {
    if (legacy_topology_callback_id_ != 0) {
        RemoveTopologyChangedCallback(legacy_topology_callback_id_);
        legacy_topology_callback_id_ = 0;
    }
    if (callback) {
        legacy_topology_callback_id_ = AddTopologyChangedCallback(std::move(callback));
    }
}

void WorkAreaManager::NotifyTopologyChanged() {
    if (topology_callbacks_.empty()) {
        return;
    }
    const auto snapshot = topology_callbacks_;
    for (const auto& [id, cb] : snapshot) {
        if (cb) {
            cb(monitors_);
        }
    }
}

bool WorkAreaManager::HasTaskbarOnMonitor(const MonitorInfo& mon) const noexcept {
    return mon.is_primary || show_on_secondary_monitors_;
}

void WorkAreaManager::UpdateMonitorTaskbarRects(MonitorInfo& mon) const noexcept {
    if (!HasTaskbarOnMonitor(mon)) {
        mon.taskbar_full_rect = {};
        mon.taskbar_collapsed_rect = {};
        return;
    }

    const int32_t full_px = DipToPhysical(full_height_dip_, mon.dpi);
    const int32_t collapsed_px =
        (visibility_mode_ == TaskbarVisibilityMode::HalfHidden)
            ? DipToPhysical(half_height_dip_, mon.dpi)
            : ((visibility_mode_ == TaskbarVisibilityMode::AutoHide)
                   ? kAutoHideWakeTriggerPx
                   : full_px);

    mon.taskbar_full_rect = RectI{
        mon.monitor_rect.left,
        mon.monitor_rect.bottom - full_px,
        mon.monitor_rect.right,
        mon.monitor_rect.bottom,
    };
    mon.taskbar_collapsed_rect = RectI{
        mon.monitor_rect.left,
        mon.monitor_rect.bottom - collapsed_px,
        mon.monitor_rect.right,
        mon.monitor_rect.bottom,
    };
}

void WorkAreaManager::RefreshMonitors(bool broadcast_setting_change) {
    std::vector<MonitorInfo> discovered;
    discovered.reserve(4);

    ::EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hmon, HDC /*hdc*/, LPRECT /*lprc*/, LPARAM lparam) noexcept -> BOOL {
            auto* list = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
            if (!list || !hmon) {
                return TRUE;
            }

            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(MONITORINFOEXW);
            if (!::GetMonitorInfoW(hmon, &mi)) {
                return TRUE;
            }

            MonitorInfo info{};
            info.handle = hmon;
            info.device_name = mi.szDevice;
            info.monitor_rect = Win32Window::FromWin32Rect(mi.rcMonitor);
            info.work_area_rect = Win32Window::FromWin32Rect(mi.rcWork);
            info.dpi = Win32Window::GetDpiForMonitorSafe(hmon);
            info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            info.is_portrait = info.monitor_rect.Height() > info.monitor_rect.Width();

            list->push_back(std::move(info));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&discovered));

    // Ensure primary monitor is placed first for deterministic ordering
    std::stable_sort(
        discovered.begin(),
        discovered.end(),
        [](const MonitorInfo& a, const MonitorInfo& b) {
            return a.is_primary && !b.is_primary;
        });

    for (auto& mon : discovered) {
        UpdateMonitorTaskbarRects(mon);
    }

    monitors_ = std::move(discovered);
    ApplyWorkAreas(broadcast_setting_change);
    NotifyTopologyChanged();
}

bool WorkAreaManager::SetVisibilityMode(
    TaskbarVisibilityMode mode,
    float full_height_dip,
    float half_height_dip,
    bool show_on_secondary_monitors) {
    const float next_full = (full_height_dip > 0.0f) ? full_height_dip : full_height_dip_;
    const float next_half = (half_height_dip > 0.0f) ? half_height_dip : half_height_dip_;
    if (visibility_mode_ == mode &&
        full_height_dip_ == next_full &&
        half_height_dip_ == next_half &&
        show_on_secondary_monitors_ == show_on_secondary_monitors) {
        return true;
    }

    visibility_mode_ = mode;
    full_height_dip_ = next_full;
    half_height_dip_ = next_half;
    show_on_secondary_monitors_ = show_on_secondary_monitors;

    for (auto& mon : monitors_) {
        UpdateMonitorTaskbarRects(mon);
    }

    const bool ok = ApplyWorkAreas(true);
    NotifyTopologyChanged();
    return ok;
}

RectI WorkAreaManager::ComputeMonitorWorkArea(const MonitorInfo& mon) const noexcept {
    RectI work = mon.monitor_rect;

    const float reserved_dip = HasTaskbarOnMonitor(mon)
        ? GetReservedHeightDip(visibility_mode_, full_height_dip_, half_height_dip_)
        : 0.0f;
    const int32_t reserved_px =
        reserved_dip > 0.0f ? DipToPhysical(reserved_dip, mon.dpi) : 0;

    work.bottom = (std::max)(work.top, work.bottom - reserved_px);

    // Subtract any third-party registered AppBars docked on this monitor
    for (const auto& bar : appbars_) {
        if (!bar.is_registered || !bar.is_pos_set || bar.monitor != mon.handle) {
            continue;
        }
        switch (bar.edge) {
            case ABE_LEFT:
                work.left = (std::max)(work.left, bar.docked_rect.right);
                break;
            case ABE_TOP:
                work.top = (std::max)(work.top, bar.docked_rect.bottom);
                break;
            case ABE_RIGHT:
                work.right = (std::min)(work.right, bar.docked_rect.left);
                break;
            case ABE_BOTTOM:
                work.bottom = (std::min)(work.bottom, bar.docked_rect.top);
                break;
            default:
                break;
        }
    }

    if (work.right < work.left) {
        work.right = work.left;
    }
    if (work.bottom < work.top) {
        work.bottom = work.top;
    }
    return work;
}

bool WorkAreaManager::ApplyWorkAreas(bool broadcast_setting_change) {
    if (applying_work_areas_) {
        return true;
    }
    struct ScopedFlagReset {
        bool& ref;
        ~ScopedFlagReset() noexcept { ref = false; }
    } apply_guard{applying_work_areas_};
    applying_work_areas_ = true;

    PruneDeadAppBars();

    bool all_ok = true;
    for (auto& mon : monitors_) {
        const RectI desired = ComputeMonitorWorkArea(mon);
        mon.work_area_rect = desired;

        RECT win_rc = Win32Window::ToWin32Rect(desired);
        if (!::SystemParametersInfoW(SPI_SETWORKAREA, 0, &win_rc, 0)) {
            all_ok = false;
        } else {
            work_areas_claimed_ = true;
        }
    }

    if (broadcast_setting_change && !monitors_.empty()) {
        ::SendNotifyMessageW(
            HWND_BROADCAST,
            WM_SETTINGCHANGE,
            SPI_SETWORKAREA,
            0);
    }

    return all_ok;
}

void WorkAreaManager::RestoreDefaultWorkAreas() noexcept {
    for (const auto& mon : monitors_) {
        RECT full_rc = Win32Window::ToWin32Rect(mon.monitor_rect);
        ::SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
    }
    ::SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
    work_areas_claimed_ = false;
}

void WorkAreaManager::OnDisplayOrSettingChange(
    UINT msg, WPARAM wparam, LPARAM /*lparam*/) {
    if (msg == WM_DISPLAYCHANGE) {
        RefreshMonitors(true);
        return;
    }
    if (msg == WM_SETTINGCHANGE && wparam == SPI_SETWORKAREA && !applying_work_areas_) {
        // Re-assert taskbar work area if an external process overwrote SPI_SETWORKAREA
        for (const auto& mon : monitors_) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(mon.handle, &mi)) {
                const RectI actual_work = Win32Window::FromWin32Rect(mi.rcWork);
                const RectI expected_work = ComputeMonitorWorkArea(mon);
                if (actual_work != expected_work) {
                    ApplyWorkAreas(true);
                    NotifyTopologyChanged();
                    break;
                }
            }
        }
    }
}

void WorkAreaManager::PruneDeadAppBars() noexcept {
    std::erase_if(appbars_, [](const DockedAppBarEntry& entry) {
        return entry.hwnd == nullptr || !::IsWindow(entry.hwnd);
    });
}

std::optional<LRESULT> WorkAreaManager::HandleAppBarCopyData(
    HWND tray_hwnd, WPARAM /*wparam*/, const COPYDATASTRUCT* cds) {
    constexpr size_t kMinAppBarPayloadBytes =
        offsetof(AppBarMsgDataWire, padding); // abd (40) + message (4)
    if (cds == nullptr || cds->dwData != 0 || cds->lpData == nullptr ||
        cds->cbData < kMinAppBarPayloadBytes) {
        return std::nullopt;
    }

    PruneDeadAppBars();

    AppBarMsgDataWire wire{};
    const size_t copy_bytes =
        (std::min)(static_cast<size_t>(cds->cbData), sizeof(AppBarMsgDataWire));
    std::memcpy(&wire, cds->lpData, copy_bytes);

    if (wire.abd.cb_size != sizeof(AppBarDataWire32)) {
        return FALSE;
    }

    const uint32_t abm_cmd = wire.message;
    const HWND bar_hwnd =
        reinterpret_cast<HWND>(static_cast<uintptr_t>(wire.abd.hwnd));
    const UINT edge = (wire.abd.edge <= ABE_BOTTOM) ? wire.abd.edge : ABE_TOP;
    const RectI req_rect = Win32Window::FromWin32Rect(wire.abd.rc);
    const bool has_shared_mem = copy_bytes >= sizeof(AppBarMsgDataWire) &&
                                wire.shared_mem_handle != 0 &&
                                wire.source_process_id != 0;

    auto find_entry = [&](HWND hwnd) -> DockedAppBarEntry* {
        for (auto& item : appbars_) {
            if (item.hwnd == hwnd) {
                return &item;
            }
        }
        return nullptr;
    };

    switch (abm_cmd) {
        case ABM_NEW: {
            if (bar_hwnd == nullptr || !::IsWindow(bar_hwnd) || find_entry(bar_hwnd) != nullptr) {
                return FALSE;
            }
            if (appbars_.size() >= kMaxThirdPartyAppBars) {
                return FALSE;
            }
            DockedAppBarEntry entry{};
            entry.hwnd = bar_hwnd;
            entry.callback_message = wire.abd.callback_message;
            entry.edge = edge;
            entry.monitor = ::MonitorFromWindow(bar_hwnd, MONITOR_DEFAULTTONEAREST);
            entry.is_registered = true;
            appbars_.push_back(entry);
            return TRUE;
        }

        case ABM_REMOVE: {
            const auto erased = std::erase_if(appbars_, [&](const DockedAppBarEntry& e) {
                return e.hwnd == bar_hwnd;
            });
            if (erased > 0) {
                ApplyWorkAreas(true);
            }
            return TRUE;
        }

        case ABM_QUERYPOS:
        case ABM_SETPOS: {
            HMONITOR hmon = ::MonitorFromRect(&wire.abd.rc, MONITOR_DEFAULTTONEAREST);
            const MonitorInfo* mon = FindMonitor(hmon);
            RectI adjusted = req_rect;
            if (mon != nullptr) {
                const float reserved_dip = HasTaskbarOnMonitor(*mon)
                    ? GetReservedHeightDip(visibility_mode_, full_height_dip_, half_height_dip_)
                    : 0.0f;
                const int32_t reserved_px =
                    reserved_dip > 0.0f ? DipToPhysical(reserved_dip, mon->dpi) : 0;
                adjusted = ClampAppBarRectToMonitor(req_rect, edge, *mon, reserved_px);
            }

            if (auto* entry = find_entry(bar_hwnd)) {
                entry->edge = edge;
                entry->docked_rect = adjusted;
                entry->monitor = hmon;
                entry->is_pos_set = (abm_cmd == ABM_SETPOS);
                if (abm_cmd == ABM_SETPOS) {
                    ApplyWorkAreas(true);
                }
            }

            if (has_shared_mem) {
                const RECT out_rc = Win32Window::ToWin32Rect(adjusted);
                WriteAppBarSharedMemory(
                    wire.shared_mem_handle, wire.source_process_id, edge, out_rc);
            }
            return TRUE;
        }

        case ABM_GETSTATE: {
            LRESULT state = ABS_ALWAYSONTOP;
            if (visibility_mode_ == TaskbarVisibilityMode::AutoHide) {
                state |= ABS_AUTOHIDE;
            }
            return state;
        }

        case ABM_GETTASKBARPOS: {
            const MonitorInfo* mon =
                (bar_hwnd != nullptr && ::IsWindow(bar_hwnd))
                    ? FindMonitorFromWindow(bar_hwnd)
                    : GetPrimaryMonitor();
            if (mon != nullptr && !HasTaskbarOnMonitor(*mon)) {
                mon = GetPrimaryMonitor();
            }
            if (mon == nullptr) {
                return FALSE;
            }
            if (has_shared_mem) {
                const RECT taskbar_rc = Win32Window::ToWin32Rect(mon->taskbar_full_rect);
                WriteAppBarSharedMemory(
                    wire.shared_mem_handle, wire.source_process_id, ABE_BOTTOM, taskbar_rc);
            }
            return TRUE;
        }

        case ABM_ACTIVATE:
        case ABM_WINDOWPOSCHANGED:
        case ABM_SETSTATE:
            return TRUE;

        case ABM_GETAUTOHIDEBAR:
        case ABM_GETAUTOHIDEBAREX: {
            HMONITOR hmon = (abm_cmd == ABM_GETAUTOHIDEBAREX)
                                ? ::MonitorFromRect(&wire.abd.rc, MONITOR_DEFAULTTONEAREST)
                                : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            if (edge == ABE_BOTTOM && visibility_mode_ == TaskbarVisibilityMode::AutoHide &&
                tray_hwnd != nullptr && ::IsWindow(tray_hwnd)) {
                const MonitorInfo* primary = GetPrimaryMonitor();
                if (primary != nullptr && primary->handle == hmon) {
                    return reinterpret_cast<LRESULT>(tray_hwnd);
                }
            }
            auto it = autohide_appbars_.find(hmon);
            if (it == autohide_appbars_.end()) {
                return 0;
            }
            HWND current = it->second[edge];
            if (current != nullptr && !::IsWindow(current)) {
                it->second[edge] = nullptr;
                return 0;
            }
            return reinterpret_cast<LRESULT>(current);
        }

        case ABM_SETAUTOHIDEBAR:
        case ABM_SETAUTOHIDEBAREX: {
            if (bar_hwnd == nullptr || !::IsWindow(bar_hwnd)) {
                return FALSE;
            }
            HMONITOR hmon = (abm_cmd == ABM_SETAUTOHIDEBAREX)
                                ? ::MonitorFromRect(&wire.abd.rc, MONITOR_DEFAULTTONEAREST)
                                : ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            auto& slots = autohide_appbars_[hmon];
            if (wire.abd.lparam != 0) {
                if (slots[edge] != nullptr && ::IsWindow(slots[edge]) &&
                    slots[edge] != bar_hwnd) {
                    return FALSE;
                }
                slots[edge] = bar_hwnd;
            } else if (slots[edge] == bar_hwnd) {
                slots[edge] = nullptr;
            }
            return TRUE;
        }

        default:
            return FALSE;
    }
}

const MonitorInfo* WorkAreaManager::GetPrimaryMonitor() const noexcept {
    for (const auto& mon : monitors_) {
        if (mon.is_primary) {
            return &mon;
        }
    }
    return monitors_.empty() ? nullptr : &monitors_.front();
}

const MonitorInfo* WorkAreaManager::FindMonitor(HMONITOR handle) const noexcept {
    for (const auto& mon : monitors_) {
        if (mon.handle == handle) {
            return &mon;
        }
    }
    return GetPrimaryMonitor();
}

const MonitorInfo* WorkAreaManager::FindMonitorFromWindow(HWND hwnd) const noexcept {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return GetPrimaryMonitor();
    }
    HMONITOR hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    return FindMonitor(hmon);
}

const MonitorInfo* WorkAreaManager::FindMonitorFromPoint(PointI screen_pt) const noexcept {
    HMONITOR hmon = ::MonitorFromPoint(
        POINT{screen_pt.x, screen_pt.y}, MONITOR_DEFAULTTONEAREST);
    return FindMonitor(hmon);
}

float WorkAreaManager::GetReservedHeightDip(
    TaskbarVisibilityMode mode,
    float full_height_dip,
    float half_height_dip) noexcept {
    switch (mode) {
        case TaskbarVisibilityMode::AlwaysVisible:
            return full_height_dip;
        case TaskbarVisibilityMode::HalfHidden:
            // HalfHidden permanently reserves only 24 DIP work area
            // and expands the full 48 DIP taskbar as an overlay to eliminate resize jitter.
            return half_height_dip;
        case TaskbarVisibilityMode::AutoHide:
        default:
            return 0.0f;
    }
}

bool WorkAreaManager::DoesWindowCoverMonitor(HWND hwnd, HMONITOR monitor) noexcept {
    if (hwnd == nullptr || monitor == nullptr || !::IsWindow(hwnd) ||
        !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return false;
    }

    if (ShellHooks::IsWindowCloaked(hwnd)) {
        return false;
    }

    HMONITOR wnd_mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
    if (wnd_mon != monitor) {
        return false;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(MONITORINFO);
    if (!::GetMonitorInfoW(monitor, &mi)) {
        return false;
    }

    RECT vis_rc{};
    if (FAILED(::DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &vis_rc, sizeof(vis_rc)))) {
        if (!::GetWindowRect(hwnd, &vis_rc)) {
            return false;
        }
    }

    return vis_rc.left <= mi.rcMonitor.left &&
           vis_rc.top <= mi.rcMonitor.top &&
           vis_rc.right >= mi.rcMonitor.right &&
           vis_rc.bottom >= mi.rcMonitor.bottom;
}

bool WorkAreaManager::IsMonitorRunningFullscreenApp(HMONITOR monitor) noexcept {
    if (monitor == nullptr) {
        return false;
    }

    HWND fg = ::GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }

    wchar_t class_buf[256]{};
    const int class_len =
        ::GetClassNameW(fg, class_buf, static_cast<int>(std::size(class_buf)));
    if (class_len > 0) {
        std::wstring_view class_name(class_buf, static_cast<size_t>(class_len));
        if (ShellHooks::IsShellOwnedClass(class_name)) {
            return false;
        }
    }

    // Ignore our own transient popup/tool surfaces (StartMenu, Launcher, Flyouts, OSD)
    DWORD fg_pid = 0;
    ::GetWindowThreadProcessId(fg, &fg_pid);
    const LONG_PTR ex_style = ::GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (fg_pid == ::GetCurrentProcessId() &&
        ((ex_style & WS_EX_TOOLWINDOW) != 0 || (ex_style & WS_EX_NOACTIVATE) != 0)) {
        return false;
    }

    // Exclude standard maximized desktop windows (WS_MAXIMIZE + WS_CAPTION):
    // In AutoHide taskbar mode (rcWork == rcMonitor), maximized normal windows cover
    // the full monitor rect but are NOT fullscreen games/videos.
    const LONG_PTR style = ::GetWindowLongPtrW(fg, GWL_STYLE);
    if ((style & WS_MAXIMIZE) != 0 && (style & WS_CAPTION) == WS_CAPTION) {
        return false;
    }

    return DoesWindowCoverMonitor(fg, monitor);
}

bool WorkAreaManager::HasVisibleNormalWindowsOnMonitor(HMONITOR monitor) noexcept {
    if (monitor == nullptr) {
        return false;
    }

    struct EnumCtx {
        HMONITOR target_monitor = nullptr;
        bool found_visible_unminimized = false;
    } ctx{monitor, false};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) noexcept -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lparam);
            if (!c) {
                return FALSE;
            }
            if (!ShellHooks::IsEligibleTaskbarWindow(hwnd) || ::IsIconic(hwnd)) {
                return TRUE;
            }
            HMONITOR hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (hmon == c->target_monitor) {
                c->found_visible_unminimized = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return ctx.found_visible_unminimized;
}

} // namespace liteshell::os
