#include "os/pch.h"
#include "modules/file_manager/ThisPcDrivesView.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "common/I18n.h"
#include "os/system/DriveStorageUtils.h"
#include "os/system/ProcessLauncher.h"
#include "ui/controls/PopupMenuWindow.h"

#include <cfgmgr32.h>
#include <dbt.h>
#include <restartmanager.h>
#include <setupapi.h>
#include <shlobj.h>
#include <winevt.h>
#include <winioctl.h>
#include <winnetwk.h>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "mpr.lib")
#pragma comment(lib, "rstrtmgr.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "wevtapi.lib")

namespace liteshell::modules::file_manager {

namespace {

// Guards per-drive detached network probes so repeated refreshes on an unreachable SMB share
// never accumulate unbounded kernel-blocked threads.
std::array<std::atomic<bool>, 26> g_remote_drive_probe_inflight{};

struct CachedDriveMetrics {
    bool valid = false;
    UINT drive_type = DRIVE_UNKNOWN;
    std::wstring volume_label;
    std::wstring fs_name;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    bool space_ok = false;
    bool is_locked_bitlocker = false;
    bool is_removable_ejectable = false;
    bool is_virtual_disk = false;
    bool is_read_only_volume = false;
    os::DriveMediaKind media_kind = os::DriveMediaKind::FixedLocal;
};

std::mutex g_drive_metrics_cache_mutex;
std::array<CachedDriveMetrics, 26> g_drive_metrics_cache{};

void UpdateCachedDriveMetricsSlot(wchar_t letter, const CachedDriveMetrics& metrics) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    std::lock_guard lock(g_drive_metrics_cache_mutex);
    g_drive_metrics_cache[static_cast<size_t>(upper - L'A')] = metrics;
}

void UpdateCachedDriveLabelSlot(wchar_t letter, const std::wstring& new_label) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    std::lock_guard lock(g_drive_metrics_cache_mutex);
    auto& slot = g_drive_metrics_cache[static_cast<size_t>(upper - L'A')];
    if (slot.valid) {
        slot.volume_label = new_label;
    }
}

void InvalidateCachedDriveMetricsSlot(wchar_t letter) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    std::lock_guard lock(g_drive_metrics_cache_mutex);
    g_drive_metrics_cache[static_cast<size_t>(upper - L'A')] = CachedDriveMetrics{};
}

[[nodiscard]] std::optional<CachedDriveMetrics> TryGetCachedDriveMetricsSlot(
    wchar_t letter,
    UINT expected_drive_type) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(letter));
    if (upper < L'A' || upper > L'Z') {
        return std::nullopt;
    }
    std::lock_guard lock(g_drive_metrics_cache_mutex);
    const auto& slot = g_drive_metrics_cache[static_cast<size_t>(upper - L'A')];
    if (!slot.valid || slot.drive_type != expected_drive_type) {
        return std::nullopt;
    }
    return slot;
}

[[nodiscard]] std::wstring FormatBytesUnit(uint64_t bytes) {
    constexpr double kKB = 1024.0;
    constexpr double kMB = kKB * 1024.0;
    constexpr double kGB = kMB * 1024.0;
    constexpr double kTB = kGB * 1024.0;

    wchar_t buf[64]{};
    const double val = static_cast<double>(bytes);
    if (val >= kTB) {
        std::swprintf(buf, std::size(buf), L"%.2f TB", val / kTB);
    } else if (val >= kGB) {
        std::swprintf(buf, std::size(buf), L"%.1f GB", val / kGB);
    } else if (val >= kMB) {
        std::swprintf(buf, std::size(buf), L"%.1f MB", val / kMB);
    } else if (val >= kKB) {
        std::swprintf(buf, std::size(buf), L"%.0f KB", val / kKB);
    } else {
        std::swprintf(buf, std::size(buf), L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

[[nodiscard]] std::wstring DefaultVolumeTypeLabel(UINT drive_type) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    switch (drive_type) {
        case DRIVE_REMOVABLE:
            return is_en ? L"USB Drive" : ZhUiC(L"可移动磁盘");
        case DRIVE_REMOTE:
            return is_en ? L"Network Drive" : ZhUiC(L"网络驱动器");
        case DRIVE_CDROM:
            return is_en ? L"CD/DVD Drive" : ZhUiC(L"DVD 驱动器");
        case DRIVE_RAMDISK:
            return is_en ? L"RAM Disk" : ZhUiC(L"内存盘");
        case DRIVE_FIXED:
        default:
            return is_en ? L"Local Disk" : ZhUiC(L"本地磁盘");
    }
}

[[nodiscard]] bool IsSystemDriveLetter(wchar_t drive_letter) noexcept {
    return os::DriveStorageUtils::IsSystemDriveLetter(drive_letter);
}

[[nodiscard]] DriveBitLockerState MapBitLockerStatusToState(os::DriveBitLockerStatus status) noexcept {
    switch (status) {
        case os::DriveBitLockerStatus::Unlocked:
            return DriveBitLockerState::Unlocked;
        case os::DriveBitLockerStatus::Suspended:
            return DriveBitLockerState::Suspended;
        case os::DriveBitLockerStatus::Locked:
            return DriveBitLockerState::Locked;
        default:
            return DriveBitLockerState::Unencrypted;
    }
}

[[nodiscard]] FluentIconGlyph ResolveDriveFallbackGlyph(
    UINT drive_type,
    os::DriveMediaKind media_kind) noexcept {
    if (drive_type == DRIVE_REMOTE || media_kind == os::DriveMediaKind::NetworkRemote) {
        return FluentIconGlyph::NetworkDrive;
    }
    if (drive_type == DRIVE_CDROM ||
        media_kind == os::DriveMediaKind::OpticalPhysical ||
        media_kind == os::DriveMediaKind::OpticalVirtual) {
        return FluentIconGlyph::OpticalDisc;
    }
    if (media_kind == os::DriveMediaKind::VirtualFileSystem) {
        return FluentIconGlyph::HardDrive;
    }
    if (drive_type == DRIVE_REMOVABLE || media_kind == os::DriveMediaKind::RemovableUsb) {
        return FluentIconGlyph::UsbDrive;
    }
    return FluentIconGlyph::HardDrive;
}

[[nodiscard]] uint64_t GetCurrentUtcFileTime() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

[[nodiscard]] std::wstring QueryDevInstId(DEVINST inst) {
    if (inst == 0) {
        return {};
    }
    wchar_t buf[MAX_PATH]{};
    if (::CM_Get_Device_IDW(inst, buf, MAX_PATH, 0) == CR_SUCCESS && buf[0] != L'\0') {
        return std::wstring(buf);
    }
    return {};
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towupper(a[i]) != ::towupper(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] std::wstring ExtractExecutableFileName(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/' || path.back() == L' ')) {
        path.remove_suffix(1);
    }
    while (!path.empty() && path.front() == L' ') {
        path.remove_prefix(1);
    }
    if (path.empty()) {
        return {};
    }
    const size_t sep = path.find_last_of(L"\\/");
    return std::wstring(sep == std::wstring_view::npos ? path : path.substr(sep + 1));
}

void AppendUniqueCaseInsensitive(std::vector<std::wstring>& list, std::wstring value) {
    if (value.empty()) {
        return;
    }
    for (const auto& existing : list) {
        if (EqualsIgnoreCase(existing, value)) {
            return;
        }
    }
    list.push_back(std::move(value));
}

[[nodiscard]] std::wstring ResolveBlockerNameFromPidAndPath(DWORD pid, std::wstring_view nt_path) {
    if (pid == 4 || EqualsIgnoreCase(nt_path, L"System")) {
        return L"System";
    }
    std::wstring name = ExtractExecutableFileName(nt_path);
    if (!name.empty()) {
        return name;
    }
    if (pid > 4) {
        HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hproc != nullptr) {
            wchar_t exe_path[MAX_PATH]{};
            DWORD cch = MAX_PATH;
            if (::QueryFullProcessImageNameW(hproc, 0, exe_path, &cch) && cch > 0) {
                name = ExtractExecutableFileName(std::wstring_view(exe_path, cch));
            }
            ::CloseHandle(hproc);
        }
    }
    return name;
}

[[nodiscard]] std::vector<std::wstring> QueryKernelPnp225Blockers(
    const ThisPcDrivesView::DriveEjectVetoInfo& veto_info) {
    // Kernel-PnP Event ID 225 records the exact blocking process PID/image path whenever
    // CM_Request_Device_EjectW is vetoed, including deep subdirectories, terminal CWD handles,
    // elevated processes, and Windows Defender.
    static constexpr LPCWSTR kQuery =
        L"*[System[Provider[@Name='Microsoft-Windows-Kernel-PnP'] and EventID=225 and TimeCreated[timediff(@SystemTime) <= 10000]]]";
    LPCWSTR props[] = {
        L"Event/System/TimeCreated/@SystemTime",
        L"Event/EventData/Data[@Name='ProcessId']",
        L"Event/EventData/Data[@Name='ProcessName']",
        L"Event/EventData/Data[@Name='DeviceInstance']",
    };

    EVT_HANDLE hQuery = ::EvtQuery(
        nullptr,
        L"System",
        kQuery,
        EvtQueryChannelPath | EvtQueryReverseDirection);
    if (hQuery == nullptr) {
        return {};
    }

    EVT_HANDLE hContext = ::EvtCreateRenderContext(
        static_cast<DWORD>(std::size(props)),
        props,
        EvtRenderContextValues);
    if (hContext == nullptr) {
        ::EvtClose(hQuery);
        return {};
    }

    constexpr uint64_t kPreEjectSlack100ns = 5'000'000ULL; // 0.5s slack for clock granularity
    const DWORD self_pid = ::GetCurrentProcessId();
    const bool has_target_ids =
        !veto_info.target_device_instance_id.empty() || !veto_info.disk_device_instance_id.empty();

    std::vector<std::wstring> exact_external;
    std::vector<std::wstring> exact_self;
    std::vector<std::wstring> window_external;
    std::vector<std::wstring> window_self;

    EVT_HANDLE events[16]{};
    DWORD returned = 0;
    std::vector<uint8_t> render_buf(2048);

    if (::EvtNext(hQuery, static_cast<DWORD>(std::size(events)), events, 500, 0, &returned)) {
        for (DWORD i = 0; i < returned; ++i) {
            EVT_HANDLE hEvent = events[i];
            if (hEvent == nullptr) {
                continue;
            }

            DWORD buf_used = 0;
            DWORD prop_count = 0;
            BOOL ok = ::EvtRender(
                hContext,
                hEvent,
                EvtRenderEventValues,
                static_cast<DWORD>(render_buf.size()),
                render_buf.data(),
                &buf_used,
                &prop_count);
            if (!ok && ::GetLastError() == ERROR_INSUFFICIENT_BUFFER && buf_used <= 65536) {
                render_buf.resize(buf_used);
                ok = ::EvtRender(
                    hContext,
                    hEvent,
                    EvtRenderEventValues,
                    static_cast<DWORD>(render_buf.size()),
                    render_buf.data(),
                    &buf_used,
                    &prop_count);
            }
            ::EvtClose(hEvent);

            if (!ok || prop_count < 4) {
                continue;
            }

            const auto* vals = reinterpret_cast<const EVT_VARIANT*>(render_buf.data());
            uint64_t event_ft = 0;
            if (vals[0].Type == EvtVarTypeFileTime) {
                event_ft = vals[0].FileTimeVal;
            }
            if (veto_info.eject_start_ft != 0 && event_ft != 0 &&
                (event_ft + kPreEjectSlack100ns) < veto_info.eject_start_ft) {
                continue;
            }

            DWORD pid = 0;
            switch (vals[1].Type) {
                case EvtVarTypeUInt32:
                case EvtVarTypeHexInt32:
                    pid = vals[1].UInt32Val;
                    break;
                case EvtVarTypeInt32:
                    pid = static_cast<DWORD>(vals[1].Int32Val);
                    break;
                case EvtVarTypeUInt64:
                case EvtVarTypeHexInt64:
                    pid = static_cast<DWORD>(vals[1].UInt64Val);
                    break;
                default:
                    break;
            }

            std::wstring_view proc_path;
            if (vals[2].Type == EvtVarTypeString && vals[2].StringVal != nullptr) {
                proc_path = vals[2].StringVal;
            }

            std::wstring_view dev_inst_id;
            if (vals[3].Type == EvtVarTypeString && vals[3].StringVal != nullptr) {
                dev_inst_id = vals[3].StringVal;
            }

            std::wstring proc_name = ResolveBlockerNameFromPidAndPath(pid, proc_path);
            if (proc_name.empty()) {
                continue;
            }

            const bool device_matches =
                !has_target_ids ||
                (!dev_inst_id.empty() &&
                 ((!veto_info.target_device_instance_id.empty() &&
                   EqualsIgnoreCase(dev_inst_id, veto_info.target_device_instance_id)) ||
                  (!veto_info.disk_device_instance_id.empty() &&
                   EqualsIgnoreCase(dev_inst_id, veto_info.disk_device_instance_id))));

            if (device_matches) {
                AppendUniqueCaseInsensitive(pid == self_pid ? exact_self : exact_external, std::move(proc_name));
            } else {
                AppendUniqueCaseInsensitive(pid == self_pid ? window_self : window_external, std::move(proc_name));
            }
        }
    }

    ::EvtClose(hContext);
    ::EvtClose(hQuery);

    if (!exact_external.empty()) return exact_external;
    if (!window_external.empty()) return window_external;
    if (!exact_self.empty()) return exact_self;
    return window_self;
}

[[nodiscard]] std::wstring FormatHumanReadableVetoName(const ThisPcDrivesView::DriveEjectVetoInfo& veto_info) {
    if (veto_info.veto_name.empty()) {
        return {};
    }
    const auto vtype = static_cast<PNP_VETO_TYPE>(veto_info.veto_type);
    if (vtype != PNP_VetoWindowsApp &&
        vtype != PNP_VetoWindowsService &&
        vtype != PNP_VetoDriver &&
        vtype != PNP_VetoLegacyDevice &&
        vtype != PNP_VetoOutstandingOpen) {
        return {};
    }
    const std::wstring_view raw = veto_info.veto_name;
    // Skip raw PnP hardware/volume instance IDs (e.g. USB\VID_..., STORAGE\Volume\...)
    if (StartsWithIgnoreCase(raw, L"USB\\") ||
        StartsWithIgnoreCase(raw, L"USBSTOR\\") ||
        StartsWithIgnoreCase(raw, L"STORAGE\\") ||
        StartsWithIgnoreCase(raw, L"PCI\\") ||
        StartsWithIgnoreCase(raw, L"SCSI\\") ||
        StartsWithIgnoreCase(raw, L"SWD\\") ||
        StartsWithIgnoreCase(raw, L"HTREE\\") ||
        StartsWithIgnoreCase(raw, L"ROOT\\") ||
        StartsWithIgnoreCase(raw, L"ACPI\\") ||
        StartsWithIgnoreCase(raw, L"HID\\") ||
        raw.find(L"#{") != std::wstring_view::npos) {
        return {};
    }
    return ExtractExecutableFileName(raw);
}

// Delegates hardware eject / virtual disk detachment to the unified os::DriveStorageUtils helper.
[[nodiscard]] os::DriveEjectResult TryEjectDriveHardware(
    wchar_t drive_letter,
    HWND owner_hwnd,
    ThisPcDrivesView::DriveEjectVetoInfo* out_veto) {
    os::DriveEjectResult res = os::DriveStorageUtils::TryEjectOrDetachDrive(drive_letter, owner_hwnd);
    if (out_veto != nullptr) {
        out_veto->eject_start_ft = res.veto.eject_start_ft;
        out_veto->target_device_instance_id = res.veto.target_device_instance_id;
        out_veto->disk_device_instance_id = res.veto.disk_device_instance_id;
        out_veto->veto_type = res.veto.veto_type;
        out_veto->veto_name = res.veto.veto_name;
    }
    return res;
}

} // namespace

ThisPcDrivesView::ThisPcDrivesView()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)),
      refresh_gen_token_(std::make_shared<std::atomic<uint64_t>>(0)) {
    SetId("this_pc_drives_view");
    SetFocusable(true);
    SetClipToBounds(true);

    v_scrollbar_ = std::make_shared<ui::ScrollBarControl>(ui::ScrollOrientation::Vertical);
    v_scrollbar_->SetDelegateWheelToParent(true);
    v_scrollbar_->SetOnScrollOffsetChanged([this](float new_offset) {
        if (rename_controller_.IsRenaming()) {
            rename_controller_.CommitCurrentRename();
            if (rename_controller_.IsRenaming()) {
                if (v_scrollbar_) {
                    v_scrollbar_->SetScrollOffset(scroll_offset_y_dip_);
                }
                return;
            }
        }
        scroll_offset_y_dip_ = new_offset;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_dip_);
        Invalidate();
    });
    AddChild(v_scrollbar_);
    if (auto edit_widget = rename_controller_.GetEditBoxWidget()) {
        AddChild(edit_widget);
    }
}

ThisPcDrivesView::~ThisPcDrivesView() {
    Shutdown();
}

void ThisPcDrivesView::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    shell_view::IconExtractionPipeline* icon_pipeline,
    shell_view::NativeContextMenuHost* context_menu_host,
    shell_view::FileOperationEngine* file_op_engine,
    shell_view::PinnedItemsManager* pinned_mgr,
    shell_view::DesktopNamespaceModel* desktop_model) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    icon_pipeline_ = icon_pipeline;
    context_menu_host_ = context_menu_host;
    file_op_engine_ = file_op_engine;
    pinned_mgr_ = pinned_mgr;
    desktop_model_ = desktop_model;
    if (!alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        alive_token_ = std::make_shared<std::atomic<bool>>(true);
    }
    if (!refresh_gen_token_) {
        refresh_gen_token_ = std::make_shared<std::atomic<uint64_t>>(
            refresh_generation_.load(std::memory_order_acquire));
    }

    rename_controller_.BindServices(file_op_engine_, config_center_, event_bus_, nullptr);
    rename_controller_.SetOnCommitRename(
        [this](const shell_view::InlineRenameTarget& target, const std::wstring& new_label) -> bool {
            if (!file_op_engine_) {
                return false;
            }
            HWND hwnd = GetHost() ? GetHost()->GetHwnd() : nullptr;
            file_op_engine_->RenameItemAsync(
                target.full_path_or_id,
                new_label,
                hwnd,
                nullptr,
                false);
            return true;
        });

    drive_label_sub_.Reset();
    pinned_changed_sub_.Reset();
    namespace_changed_sub_.Reset();
    portable_devices_changed_sub_.Reset();
    if (event_bus_ != nullptr) {
        const auto alive = alive_token_;
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        drive_label_sub_ = event_bus_->SubscribeScoped<events::ShellDriveLabelChangedEvent>(
            [weak_self, alive](const events::ShellDriveLabelChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                auto locked = weak_self.lock();
                if (!locked) {
                    return;
                }
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                const wchar_t upper = static_cast<wchar_t>(std::towupper(ev.drive_letter));
                UpdateCachedDriveLabelSlot(upper, ev.new_label);
                for (auto& drv : self->drives_) {
                    if (!drv.is_namespace_entry && !drv.is_portable_device && drv.drive_letter == upper) {
                        drv.volume_label = ev.new_label.empty()
                                               ? DefaultVolumeTypeLabel(drv.drive_type)
                                               : ev.new_label;
                        drv.display_title =
                            drv.volume_label + L" (" + std::wstring(1, upper) + L":)";
                        self->Invalidate();
                        break;
                    }
                }
            });
        pinned_changed_sub_ = event_bus_->SubscribeScoped<events::PinnedItemsChangedEvent>(
            [weak_self, alive](const events::PinnedItemsChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (!events::HasPinTargetArea(ev.affectedAreasMask, events::PinTargetArea::QuickAccess)) {
                    return;
                }
                if (auto locked = weak_self.lock()) {
                    static_cast<ThisPcDrivesView*>(locked.get())->RefreshQuickFolders();
                }
            });
        namespace_changed_sub_ = event_bus_->SubscribeScoped<events::ShellThisPcNamespaceChangedEvent>(
            [weak_self, alive](const events::ShellThisPcNamespaceChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (auto locked = weak_self.lock()) {
                    static_cast<ThisPcDrivesView*>(locked.get())->RefreshNamespaceEntriesFromCache();
                }
            });
        portable_devices_changed_sub_ = event_bus_->SubscribeScoped<events::ShellPortableDevicesChangedEvent>(
            [weak_self, alive](const events::ShellPortableDevicesChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (auto locked = weak_self.lock()) {
                    static_cast<ThisPcDrivesView*>(locked.get())->RefreshPortableDevicesFromCache();
                }
            });
    }
    PopulateQuickFolders();
}

void ThisPcDrivesView::Shutdown() noexcept {
    drive_label_sub_.Reset();
    pinned_changed_sub_.Reset();
    namespace_changed_sub_.Reset();
    portable_devices_changed_sub_.Reset();
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    rename_controller_.CancelRename();
    const uint64_t next_gen = refresh_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (refresh_gen_token_) {
        refresh_gen_token_->store(next_gen, std::memory_order_release);
    }
    on_navigate_drive_ = nullptr;
    on_selection_summary_ = nullptr;
    on_prepare_eject_ = nullptr;
    is_quick_access_section_visible_ = nullptr;
    on_toggle_quick_access_section_ = nullptr;
}

std::wstring ThisPcDrivesView::FormatCapacitySummaryText(
    uint64_t free_bytes,
    uint64_t total_bytes) {
    const std::wstring free_str = FormatBytesUnit(free_bytes);
    const std::wstring total_str = FormatBytesUnit(total_bytes);
    if (I18n::GetLanguage() == Language::EnUS) {
        return free_str + L" free of " + total_str;
    }
    return free_str + ZhUiC(L" 可用，共 ") + total_str;
}

void ThisPcDrivesView::PopulateQuickFolders() {
    std::wstring prev_selected_path;
    if (selected_quick_folder_index_.has_value() &&
        *selected_quick_folder_index_ < quick_folders_.size()) {
        prev_selected_path = quick_folders_[*selected_quick_folder_index_].target_path;
    }

    auto resolve_colors = [](FluentIconGlyph glyph) -> std::pair<ColorRgba, ColorRgba> {
        switch (glyph) {
            case FluentIconGlyph::DesktopMonitor:
                return {ColorRgba::FromHex("#4CC2FF"), ColorRgba::FromHex("#0078D4")};
            case FluentIconGlyph::Download:
                return {ColorRgba::FromHex("#24C6DC"), ColorRgba::FromHex("#0097A7")};
            case FluentIconGlyph::Document:
                return {ColorRgba::FromHex("#6EA8FE"), ColorRgba::FromHex("#2B6CB0")};
            case FluentIconGlyph::Pictures:
                return {ColorRgba::FromHex("#B784FF"), ColorRgba::FromHex("#7B2CBF")};
            case FluentIconGlyph::MusicNote:
                return {ColorRgba::FromHex("#FF7B89"), ColorRgba::FromHex("#D6336C")};
            case FluentIconGlyph::Video:
                return {ColorRgba::FromHex("#FF9E5E"), ColorRgba::FromHex("#D9531E")};
            case FluentIconGlyph::HardDrive:
            case FluentIconGlyph::UsbDrive:
            case FluentIconGlyph::NetworkDrive:
            case FluentIconGlyph::OpticalDisc:
                return {ColorRgba::FromHex("#4CC2FF"), ColorRgba::FromHex("#0078D4")};
            default:
                return {ColorRgba::FromHex("#F5BA45"), ColorRgba::FromHex("#D9961A")};
        }
    };

    auto query_kf = [](const KNOWNFOLDERID& rfid) -> std::wstring {
        PWSTR raw = nullptr;
        std::wstring res;
        if (SUCCEEDED(::SHGetKnownFolderPath(rfid, KF_FLAG_DONT_VERIFY, nullptr, &raw)) &&
            raw != nullptr) {
            res = raw;
        }
        if (raw != nullptr) {
            ::CoTaskMemFree(raw);
        }
        return res;
    };

    const bool has_backing_store = (pinned_mgr_ != nullptr || config_center_ != nullptr);
    std::vector<core::QuickAccessItem> qa_items;
    if (pinned_mgr_ != nullptr) {
        pinned_mgr_->EnsureDefaultQuickAccessSeeded();
        qa_items = pinned_mgr_->GetQuickAccessItems();
    } else if (config_center_ != nullptr) {
        qa_items = config_center_->GetPinnedConfig().quick_access_items;
    }

    quick_folders_.clear();

    auto canonical_known_leaf = [](FluentIconGlyph glyph) -> std::wstring_view {
        switch (glyph) {
            case FluentIconGlyph::DesktopMonitor: return L"Desktop";
            case FluentIconGlyph::Download:       return L"Downloads";
            case FluentIconGlyph::Document:       return L"Documents";
            case FluentIconGlyph::Pictures:       return L"Pictures";
            case FluentIconGlyph::MusicNote:      return L"Music";
            case FluentIconGlyph::Video:          return L"Videos";
            default:                              return {};
        }
    };

    auto format_subtitle_path = [&](const std::wstring& fs_path,
                                    const std::wstring& display_title,
                                    FluentIconGlyph glyph) -> std::wstring {
        if (fs_path.empty() || StartsWithIgnoreCase(fs_path, L"shell:")) {
            return {};
        }
        std::wstring p = fs_path;
        for (wchar_t& ch : p) {
            if (ch == L'/') {
                ch = L'\\';
            }
        }
        // Trim trailing backslashes while preserving drive root like "C:\\"
        while (p.size() > 3 && p.back() == L'\\') {
            p.pop_back();
        }
        // Drive root (e.g. "C:\\") has no parent to shorten to
        if (p.size() <= 3) {
            return p;
        }
        const size_t last_sep = p.find_last_of(L'\\');
        if (last_sep == std::wstring::npos || last_sep + 1 >= p.size()) {
            return p;
        }
        // Preserve UNC share root "\\\\Server\\Share" (do not truncate to "\\\\Server")
        if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') {
            const size_t server_end = p.find(L'\\', 2);
            if (server_end == std::wstring::npos || last_sep <= server_end) {
                return p;
            }
        }

        const std::wstring_view leaf(p.c_str() + last_sep + 1, p.size() - last_sep - 1);
        const std::wstring_view known_leaf = canonical_known_leaf(glyph);
        const bool leaf_matches_title =
            (!display_title.empty() && EqualsIgnoreCase(leaf, display_title)) ||
            (!known_leaf.empty() && EqualsIgnoreCase(leaf, known_leaf));
        if (!leaf_matches_title) {
            return p;
        }
        if (last_sep == 2 && p[1] == L':') {
            return p.substr(0, 3); // Keep trailing backslash for drive root, e.g. "D:\\"
        }
        return p.substr(0, last_sep);
    };

    auto append_path = [&](const std::wstring& path) {
        if (path.empty()) {
            return;
        }
        QuickFolderTileEntry entry{};
        entry.target_path = path;
        if (EqualsIgnoreCase(path, shell_view::kVirtualPathDesktop)) {
            std::wstring desktop_fs = query_kf(FOLDERID_Desktop);
            entry.icon_path = desktop_fs.empty() ? path : std::move(desktop_fs);
        } else {
            entry.icon_path = path;
        }
        entry.display_title = NavigationSidebarView::ResolveQuickAccessDisplayName(path);
        entry.icon_glyph = NavigationSidebarView::ResolveQuickAccessIconGlyph(path);
        entry.subtitle_path = format_subtitle_path(entry.icon_path, entry.display_title, entry.icon_glyph);
        const auto [dark_col, light_col] = resolve_colors(entry.icon_glyph);
        entry.icon_color_dark = dark_col;
        entry.icon_color_light = light_col;
        quick_folders_.push_back(std::move(entry));
    };

    if (!has_backing_store) {
        const std::array<std::wstring, 6> fallback_paths = {{
            std::wstring(shell_view::kVirtualPathDesktop),
            query_kf(FOLDERID_Downloads),
            query_kf(FOLDERID_Documents),
            query_kf(FOLDERID_Pictures),
            query_kf(FOLDERID_Music),
            query_kf(FOLDERID_Videos),
        }};
        for (const auto& p : fallback_paths) {
            append_path(p);
        }
    } else {
        quick_folders_.reserve(qa_items.size());
        for (const auto& qa : qa_items) {
            append_path(qa.target_path);
        }
    }

    selected_quick_folder_index_.reset();
    if (!prev_selected_path.empty() && show_quick_access_section_) {
        for (size_t i = 0; i < quick_folders_.size(); ++i) {
            if (EqualsIgnoreCase(quick_folders_[i].target_path, prev_selected_path)) {
                selected_quick_folder_index_ = i;
                break;
            }
        }
    }
    if (hovered_quick_folder_index_.has_value() &&
        *hovered_quick_folder_index_ >= quick_folders_.size()) {
        hovered_quick_folder_index_.reset();
    }
    if (right_pressed_quick_folder_index_.has_value() &&
        *right_pressed_quick_folder_index_ >= quick_folders_.size()) {
        right_pressed_quick_folder_index_.reset();
    }
}

void ThisPcDrivesView::WarmUpLocalDrivesCacheAsync(core::ThreadPool* thread_pool) {
    if (thread_pool == nullptr) {
        return;
    }
    thread_pool->SubmitMta([]() {
        os::ScopedThreadErrorMode err_guard{};
        const DWORD mask = ::GetLogicalDrives();
        for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
            if ((mask & (1u << (letter - L'A'))) == 0) {
                continue;
            }
            const std::wstring root = {letter, L':', L'\\'};
            const UINT dtype = ::GetDriveTypeW(root.c_str());
            if (dtype != DRIVE_FIXED) {
                continue;
            }

            CachedDriveMetrics cached{};
            cached.valid = true;
            cached.drive_type = dtype;
            cached.media_kind = os::DriveMediaKind::FixedLocal;

            wchar_t vol_name[MAX_PATH + 1]{};
            wchar_t fs_name[MAX_PATH + 1]{};
            DWORD serial = 0;
            DWORD max_comp = 0;
            DWORD fs_flags = 0;
            if (::GetVolumeInformationW(
                    root.c_str(),
                    vol_name,
                    MAX_PATH,
                    &serial,
                    &max_comp,
                    &fs_flags,
                    fs_name,
                    MAX_PATH)) {
                cached.volume_label = vol_name;
                cached.fs_name = fs_name;
                if ((fs_flags & FILE_READ_ONLY_VOLUME) != 0) {
                    cached.is_read_only_volume = true;
                }
            } else if (::GetLastError() == static_cast<DWORD>(0x80310000u)) {
                cached.is_locked_bitlocker = true;
            }

            ULARGE_INTEGER free_avail{};
            ULARGE_INTEGER total_num{};
            ULARGE_INTEGER total_free{};
            if (::GetDiskFreeSpaceExW(root.c_str(), &free_avail, &total_num, &total_free)) {
                cached.total_bytes = total_num.QuadPart;
                cached.free_bytes = free_avail.QuadPart;
                cached.space_ok = (cached.total_bytes > 0);
            } else if (::GetLastError() == static_cast<DWORD>(0x80310000u)) {
                cached.is_locked_bitlocker = true;
            }

            const auto sinfo = os::DriveStorageUtils::QueryStorageDriveInfo(letter, nullptr, false);
            cached.is_removable_ejectable = sinfo.is_ejectable;
            cached.is_virtual_disk = sinfo.is_virtual_disk;
            cached.is_read_only_volume = cached.is_read_only_volume || sinfo.is_read_only_volume;
            cached.media_kind = sinfo.media_kind;

            const auto bl_status =
                (cached.media_kind == os::DriveMediaKind::VirtualFileSystem)
                    ? os::DriveBitLockerStatus::Unencrypted
                    : os::DriveStorageUtils::QueryVolumeBitLockerStatus(letter, dtype);
            if (bl_status == os::DriveBitLockerStatus::Locked) {
                cached.is_locked_bitlocker = true;
            }
            os::DriveStorageUtils::UpdateCachedBitLockerStatus(letter, bl_status);
            os::DriveStorageUtils::UpdateCachedDriveInfo(
                letter,
                dtype,
                cached.media_kind,
                cached.is_virtual_disk,
                cached.is_removable_ejectable,
                cached.is_read_only_volume);
            DirectoryEnumerator::UpdateCachedDriveLabel(letter, cached.volume_label);
            if (!cached.is_removable_ejectable &&
                !cached.is_virtual_disk &&
                cached.media_kind != os::DriveMediaKind::VirtualFileSystem &&
                (cached.space_ok || cached.is_locked_bitlocker)) {
                UpdateCachedDriveMetricsSlot(letter, cached);
            }
        }
    });
}

void ThisPcDrivesView::PrefetchVisibleIcons() {
    if (!icon_pipeline_ || GetHost() == nullptr || !IsEffectivelyVisible()) {
        return;
    }

    uint32_t dpi = 96u;
    if (const auto* host = GetHost(); host != nullptr && host->GetDpi() > 0) {
        dpi = host->GetDpi();
    } else if (const uint32_t sys_dpi = ::GetDpiForSystem(); sys_dpi > 0) {
        dpi = sys_dpi;
    }

    const uint32_t drive_icon_px = shell_view::ResolveTierPhysicalSizePx(
        shell_view::IconSizeTier::Medium,
        dpi);
    const uint32_t qf_icon_px = static_cast<uint32_t>(std::clamp(DipToPhysical(34.0f, dpi), 16, 256));
    const uint64_t owner_id = reinterpret_cast<uint64_t>(this);
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    auto make_on_ready = [weak_self, alive]() {
        return [weak_self, alive](uint64_t, ID2D1Bitmap1*) {
            if (alive && alive->load(std::memory_order_acquire)) {
                if (auto locked = weak_self.lock()) {
                    locked->Invalidate();
                }
            }
        };
    };

    if (drives_section_expanded_) {
        for (const auto& drv : drives_) {
            if (drv.is_offline_or_timeout && drv.drive_type == DRIVE_REMOTE) {
                continue;
            }
            std::wstring icon_req_path = drv.is_namespace_entry
                ? shell_view::ThisPcNamespaceManager::BuildIconRequestPath(drv.namespace_clsid)
                : (drv.is_portable_device
                       ? shell_view::PortableDeviceManager::BuildDeviceIconRequestPath(drv.portable_device_token)
                       : drv.root_path);
            if (icon_req_path.empty()) {
                continue;
            }
            shell_view::IconExtractionRequest req{};
            req.path_or_aumid = std::move(icon_req_path);
            req.item_kind = shell_view::ShellItemKind::Directory;
            req.target_size_px = drive_icon_px;
            req.allow_content_thumbnail = false;
            req.callback_owner_id = owner_id;
            (void)icon_pipeline_->RequestIconAsync(
                req,
                core::TextureCacheTier::DynamicLru,
                make_on_ready());
        }
    }

    if (HasExpandedQuickFolders()) {
        for (const auto& qf : quick_folders_) {
            if (qf.icon_path.empty()) {
                continue;
            }
            shell_view::IconExtractionRequest req{};
            req.path_or_aumid = qf.icon_path;
            req.item_kind = shell_view::ShellItemKind::Directory;
            req.target_size_px = qf_icon_px;
            req.allow_content_thumbnail = false;
            req.callback_owner_id = owner_id;
            (void)icon_pipeline_->RequestIconAsync(
                req,
                core::TextureCacheTier::DynamicLru,
                make_on_ready());
        }
    }
}

void ThisPcDrivesView::RefreshQuickFolders() {
    PopulateQuickFolders();
    LayoutDriveCards();
    PrefetchVisibleIcons();
    NotifySelectionSummary();
    Invalidate();
}

void ThisPcDrivesView::SetShowQuickAccessSection(bool show) {
    if (show_quick_access_section_ == show) {
        return;
    }
    show_quick_access_section_ = show;
    if (!show_quick_access_section_) {
        selected_quick_folder_index_.reset();
        hovered_quick_folder_index_.reset();
        right_pressed_quick_folder_index_.reset();
        right_pressed_folders_header_ = false;
    }
    LayoutDriveCards();
    if (show_quick_access_section_) {
        PrefetchVisibleIcons();
    }
    NotifySelectionSummary();
    Invalidate();
}

void ThisPcDrivesView::RefreshDrivesAsync() {
    PopulateQuickFolders();
    const uint64_t gen = refresh_generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!refresh_gen_token_) {
        refresh_gen_token_ = std::make_shared<std::atomic<uint64_t>>(gen);
    } else {
        refresh_gen_token_->store(gen, std::memory_order_release);
    }
    const bool is_subsequent_refresh = !drives_.empty();
    const DWORD mask = ::GetLogicalDrives();

    std::vector<DriveTileEntry> initial_drives;
    initial_drives.reserve(8);
    std::vector<wchar_t> hidden_virtual_letters;

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if ((mask & (1u << (letter - L'A'))) == 0) {
            continue;
        }

        std::wstring root = {letter, L':', L'\\'};
        const UINT dtype = ::GetDriveTypeW(root.c_str());
        if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
            continue;
        }

        const auto cached_media_kind = os::DriveStorageUtils::GetDriveMediaKindCached(letter);
        if (cached_media_kind == os::DriveMediaKind::VirtualFileSystem &&
            state_store_ != nullptr &&
            !state_store_->IsVirtualDriveVisibleInThisPc(letter)) {
            hidden_virtual_letters.push_back(letter);
            continue;
        }

        DriveTileEntry tile;
        tile.drive_letter = letter;
        tile.root_path = root;
        tile.drive_type = dtype;
        tile.volume_label = DefaultVolumeTypeLabel(dtype);
        tile.display_title = tile.volume_label + L" (" + std::wstring(1, letter) + L":)";
        tile.capacity_text = (dtype == DRIVE_CDROM)
                                 ? std::wstring{}
                                 : (is_en ? L"Querying capacity..." : ZhUiC(L"正在读取容量..."));
        tile.is_removable_ejectable =
            (dtype == DRIVE_CDROM) ||
            (dtype == DRIVE_REMOVABLE &&
             cached_media_kind != os::DriveMediaKind::VirtualFileSystem);
        tile.is_read_only_volume = (dtype == DRIVE_CDROM);
        tile.media_kind = cached_media_kind;
        tile.bitlocker_state = MapBitLockerStatusToState(
            os::DriveStorageUtils::GetDriveBitLockerStatusCached(letter));
        // Preserve already-known capacity/label on subsequent refreshes (or process-wide cache on
        // first open / new windows) instead of flashing "Querying capacity..." while probing.
        bool seeded_from_prev = false;
        for (const auto& prev_drive : drives_) {
            if (!prev_drive.is_namespace_entry &&
                !prev_drive.is_portable_device &&
                prev_drive.drive_letter == letter && prev_drive.drive_type == dtype) {
                tile.volume_label = prev_drive.volume_label;
                tile.display_title = prev_drive.display_title;
                tile.file_system_name = prev_drive.file_system_name;
                tile.total_bytes = prev_drive.total_bytes;
                tile.free_bytes = prev_drive.free_bytes;
                tile.used_ratio = prev_drive.used_ratio;
                tile.capacity_text = prev_drive.capacity_text;
                tile.capacity_ready = prev_drive.capacity_ready;
                tile.is_low_space_danger = prev_drive.is_low_space_danger;
                tile.is_offline_or_timeout = prev_drive.is_offline_or_timeout;
                tile.is_removable_ejectable = prev_drive.is_removable_ejectable;
                tile.is_virtual_disk = prev_drive.is_virtual_disk;
                tile.is_read_only_volume = prev_drive.is_read_only_volume;
                seeded_from_prev = true;
                break;
            }
        }
        if (!seeded_from_prev) {
            if (auto cached = TryGetCachedDriveMetricsSlot(letter, dtype); cached.has_value()) {
                tile.volume_label = cached->volume_label.empty()
                                        ? DefaultVolumeTypeLabel(dtype)
                                        : cached->volume_label;
                tile.display_title = tile.volume_label + L" (" + std::wstring(1, letter) + L":)";
                tile.file_system_name = cached->fs_name;
                tile.is_removable_ejectable = cached->is_removable_ejectable;
                tile.is_virtual_disk = cached->is_virtual_disk;
                tile.is_read_only_volume = cached->is_read_only_volume;
                tile.media_kind = cached->media_kind;
                if (cached->is_locked_bitlocker) {
                    tile.bitlocker_state = DriveBitLockerState::Locked;
                    tile.capacity_ready = false;
                    tile.capacity_text = is_en
                                             ? L"BitLocker Encrypted (Double-click to unlock)"
                                             : ZhUiC(L"BitLocker 已锁定（双击解锁）");
                } else if (cached->space_ok && cached->total_bytes > 0) {
                    tile.total_bytes = cached->total_bytes;
                    tile.free_bytes = cached->free_bytes;
                    tile.capacity_ready = true;
                    const double free_ratio =
                        static_cast<double>(tile.free_bytes) / static_cast<double>(tile.total_bytes);
                    tile.used_ratio = static_cast<float>(std::clamp(1.0 - free_ratio, 0.0, 1.0));
                    tile.is_low_space_danger =
                        (dtype != DRIVE_CDROM) &&
                        (free_ratio < static_cast<double>(kLowSpaceWarningThreshold));
                    tile.capacity_text = FormatCapacitySummaryText(tile.free_bytes, tile.total_bytes);
                }
            }
        }
        initial_drives.push_back(std::move(tile));
    }

    // Append standard WPD (MTP / PTP) portable devices from cache.
    auto resolve_wpd_subtitle = [is_en](uint32_t device_type) -> std::wstring {
        switch (device_type) {
            case 3: // WPD_DEVICE_TYPE_PHONE
                return is_en ? L"Mobile phone" : std::wstring(ZhUiC(L"移动电话"));
            case 1: // WPD_DEVICE_TYPE_CAMERA
                return is_en ? L"Digital camera" : std::wstring(ZhUiC(L"数码相机"));
            case 2: // WPD_DEVICE_TYPE_MEDIA_PLAYER
                return is_en ? L"Media player" : std::wstring(ZhUiC(L"媒体播放器"));
            case 4: // WPD_DEVICE_TYPE_VIDEO
                return is_en ? L"Video camera" : std::wstring(ZhUiC(L"摄像机"));
            default:
                return is_en ? L"Portable device" : std::wstring(ZhUiC(L"便携设备"));
        }
    };
    for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
        DriveTileEntry tile{};
        tile.drive_letter = 0;
        tile.root_path = wpd.root_path;
        tile.display_title = wpd.friendly_name;
        tile.capacity_text = resolve_wpd_subtitle(wpd.device_type);
        tile.drive_type = DRIVE_UNKNOWN;
        tile.capacity_ready = false;
        tile.is_removable_ejectable = false;
        tile.is_read_only_volume = false;
        tile.is_portable_device = true;
        tile.portable_device_token = wpd.device_token;
        tile.portable_device_type = wpd.device_type;
        initial_drives.push_back(std::move(tile));
    }

    // Append visible drive-letterless MyComputer\NameSpace virtual entries from cache.
    for (const auto& ns : shell_view::ThisPcNamespaceManager::GetCachedEntries()) {
        if (state_store_ != nullptr && !state_store_->IsThisPcNamespaceVisible(ns.clsid)) {
            continue;
        }
        DriveTileEntry tile{};
        tile.drive_letter = 0;
        tile.root_path = (ns.kind == shell_view::ThisPcNamespaceKind::FolderBacked)
                             ? ns.target_folder_path
                             : std::wstring{};
        tile.display_title = ns.display_name;
        tile.capacity_text = ns.subtitle_text;
        tile.drive_type = DRIVE_UNKNOWN;
        tile.capacity_ready = false;
        tile.is_removable_ejectable = false;
        tile.is_read_only_volume = false;
        tile.is_namespace_entry = true;
        tile.namespace_kind = ns.kind;
        tile.namespace_clsid = ns.clsid;
        tile.open_exe_path = ns.open_exe_path;
        tile.open_arguments = ns.open_arguments;
        initial_drives.push_back(std::move(tile));
    }

    drives_ = std::move(initial_drives);
    if (selected_index_.has_value() && *selected_index_ >= drives_.size()) {
        selected_index_.reset();
    }
    LayoutDriveCards();
    NotifySelectionSummary();
    Invalidate();

    if (!thread_pool_ || !event_bus_) {
        PrefetchVisibleIcons();
        return;
    }

    // Refresh MyComputer\NameSpace entries & WPD portable devices asynchronously on F5 / full
    // refresh so changes outside active watches (or newly unlocked MTP phones) are discovered cleanly.
    shell_view::ThisPcNamespaceManager::RefreshAsync(thread_pool_, event_bus_, nullptr, true);
    shell_view::PortableDeviceManager::RefreshAsync(thread_pool_, event_bus_, nullptr, true);

    // Keep cached volume labels warm for hidden virtual filesystem drives so the
    // "This PC display" menu always displays their real label (e.g. "Google Drive (G:)").
    if (!hidden_virtual_letters.empty()) {
        thread_pool_->SubmitMta([letters = std::move(hidden_virtual_letters)]() {
            os::ScopedThreadErrorMode err_guard{};
            for (wchar_t letter : letters) {
                const wchar_t root[4]{letter, L':', L'\\', L'\0'};
                wchar_t vol_name[MAX_PATH + 1]{};
                if (::GetVolumeInformationW(
                        root, vol_name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) {
                    DirectoryEnumerator::UpdateCachedDriveLabel(letter, vol_name);
                }
            }
        });
    }

    // Dispatch independent asynchronous capacity + BitLocker queries per drive with timeout guard
    // so an offline network drive or sleeping HDD never blocks other drives.
    const auto alive = alive_token_;
    const auto gen_token = refresh_gen_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;

    for (size_t idx = 0; idx < drives_.size(); ++idx) {
        if (drives_[idx].is_namespace_entry || drives_[idx].is_portable_device) {
            continue;
        }
        const wchar_t letter = drives_[idx].drive_letter;
        const std::wstring root = drives_[idx].root_path;
        const UINT dtype = drives_[idx].drive_type;

        thread_pool_->SubmitMta([weak_self, alive, gen_token, ev_bus, gen, idx, letter, root, dtype, is_subsequent_refresh]() {
            if (!alive || !gen_token || !alive->load(std::memory_order_acquire) ||
                gen_token->load(std::memory_order_acquire) != gen || !ev_bus) {
                return;
            }

            struct DriveProbeResult {
                std::wstring volume_label;
                std::wstring fs_name;
                uint64_t total_bytes = 0;
                uint64_t free_bytes = 0;
                bool space_ok = false;
                bool is_locked_bitlocker = false;
                bool bitlocker_changed = false;
                os::DriveBitLockerStatus bitlocker_status = os::DriveBitLockerStatus::Unencrypted;
                bool is_usb_ejectable = false;
                bool is_virtual_disk = false;
                bool is_read_only_volume = false;
                os::DriveMediaKind media_kind = os::DriveMediaKind::FixedLocal;
            };

            auto probe_promise = std::make_shared<std::promise<DriveProbeResult>>();
            std::future<DriveProbeResult> probe_future = probe_promise->get_future();

            const size_t drv_slot =
                (letter >= L'A' && letter <= L'Z') ? static_cast<size_t>(letter - L'A') : 0;

            auto probe_task = [weak_self, alive, gen_token, ev_bus, gen, idx, letter, root, dtype, drv_slot, probe_promise]() {
                struct InflightResetGuard {
                    size_t slot = 0;
                    bool active = false;
                    ~InflightResetGuard() {
                        if (active && slot < g_remote_drive_probe_inflight.size()) {
                            g_remote_drive_probe_inflight[slot].store(false, std::memory_order_release);
                        }
                    }
                } reset_guard{drv_slot, dtype == DRIVE_REMOTE};

                DriveProbeResult res;
                res.is_usb_ejectable = (dtype == DRIVE_REMOVABLE || dtype == DRIVE_CDROM);
                res.is_read_only_volume = (dtype == DRIVE_CDROM);
                res.media_kind = (dtype == DRIVE_REMOTE)
                    ? os::DriveMediaKind::NetworkRemote
                    : (dtype == DRIVE_RAMDISK)
                        ? os::DriveMediaKind::RamDisk
                        : (dtype == DRIVE_REMOVABLE)
                            ? os::DriveMediaKind::RemovableUsb
                            : (dtype == DRIVE_CDROM)
                                ? os::DriveMediaKind::OpticalPhysical
                                : os::DriveMediaKind::FixedLocal;

                os::ScopedThreadErrorMode err_guard{};

                // Stage 1: Fast volume label + capacity query first (~0.05ms on local SSD) so
                // C: / local drive capacity paints immediately without waiting for Shell COM BitLocker queries.
                wchar_t vol_name[MAX_PATH + 1]{};
                wchar_t fs_name[MAX_PATH + 1]{};
                DWORD serial = 0;
                DWORD max_comp = 0;
                DWORD fs_flags = 0;
                if (::GetVolumeInformationW(
                        root.c_str(),
                        vol_name,
                        MAX_PATH,
                        &serial,
                        &max_comp,
                        &fs_flags,
                        fs_name,
                        MAX_PATH)) {
                    res.volume_label = vol_name;
                    res.fs_name = fs_name;
                    if ((fs_flags & FILE_READ_ONLY_VOLUME) != 0) {
                        res.is_read_only_volume = true;
                    }
                } else {
                    const DWORD err = ::GetLastError();
                    if (err == static_cast<DWORD>(0x80310000u)) { // FVE_E_LOCKED_VOLUME
                        res.is_locked_bitlocker = true;
                        res.bitlocker_status = os::DriveBitLockerStatus::Locked;
                    }
                }

                ULARGE_INTEGER free_avail{};
                ULARGE_INTEGER total_num{};
                ULARGE_INTEGER total_free{};
                if (::GetDiskFreeSpaceExW(root.c_str(), &free_avail, &total_num, &total_free)) {
                    res.total_bytes = total_num.QuadPart;
                    res.free_bytes = free_avail.QuadPart;
                    res.space_ok = (res.total_bytes > 0);
                } else {
                    const DWORD err = ::GetLastError();
                    if (err == static_cast<DWORD>(0x80310000u)) { // FVE_E_LOCKED_VOLUME
                        res.is_locked_bitlocker = true;
                        res.bitlocker_status = os::DriveBitLockerStatus::Locked;
                    }
                }

                // Publish fast Stage-1 capacity/label immediately for local volumes before slower
                // DeviceIoControl / Shell COM BitLocker queries execute.
                if (dtype != DRIVE_REMOTE && ev_bus != nullptr &&
                    (res.space_ok || res.is_locked_bitlocker) &&
                    alive->load(std::memory_order_acquire) &&
                    gen_token->load(std::memory_order_acquire) == gen) {
                    const std::wstring fast_vol = res.volume_label;
                    const std::wstring fast_fs = res.fs_name;
                    const uint64_t fast_total = res.total_bytes;
                    const uint64_t fast_free = res.free_bytes;
                    const bool fast_ok = res.space_ok;
                    const bool fast_locked = res.is_locked_bitlocker;
                    ev_bus->PostCallbackToMainThread(
                        [weak_self, alive, gen_token, gen, idx, letter, dtype,
                         fast_vol, fast_fs, fast_total, fast_free, fast_ok, fast_locked]() {
                            auto locked = weak_self.lock();
                            if (!locked || !alive || !gen_token ||
                                !alive->load(std::memory_order_acquire) ||
                                gen_token->load(std::memory_order_acquire) != gen) {
                                return;
                            }
                            auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                            if (idx >= self->drives_.size() || self->drives_[idx].drive_letter != letter) {
                                return;
                            }
                            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                            auto& entry = self->drives_[idx];
                            entry.file_system_name = fast_fs;
                            entry.volume_label = fast_vol.empty() ? DefaultVolumeTypeLabel(dtype) : fast_vol;
                            entry.display_title = entry.volume_label + L" (" + std::wstring(1, letter) + L":)";
                            if (fast_locked) {
                                entry.bitlocker_state = DriveBitLockerState::Locked;
                                entry.capacity_ready = false;
                                entry.is_offline_or_timeout = false;
                                entry.is_low_space_danger = false;
                                entry.total_bytes = 0;
                                entry.free_bytes = 0;
                                entry.used_ratio = 0.0f;
                                entry.capacity_text = is_en
                                                          ? L"BitLocker Encrypted (Double-click to unlock)"
                                                          : ZhUiC(L"BitLocker 已锁定（双击解锁）");
                            } else if (fast_ok) {
                                entry.total_bytes = fast_total;
                                entry.free_bytes = fast_free;
                                entry.capacity_ready = true;
                                entry.is_offline_or_timeout = false;
                                const double free_ratio =
                                    (entry.total_bytes > 0)
                                        ? (static_cast<double>(entry.free_bytes) /
                                           static_cast<double>(entry.total_bytes))
                                        : 1.0;
                                entry.used_ratio = static_cast<float>(std::clamp(1.0 - free_ratio, 0.0, 1.0));
                                entry.is_low_space_danger =
                                    (dtype != DRIVE_CDROM) &&
                                    (free_ratio < static_cast<double>(kLowSpaceWarningThreshold));
                                entry.capacity_text = FormatCapacitySummaryText(entry.free_bytes, entry.total_bytes);
                            }
                            self->NotifySelectionSummary();
                            self->Invalidate();
                        });
                }

                // Stage 2: Query storage bus topology and BitLocker protection status.
                if (dtype == DRIVE_FIXED || dtype == DRIVE_CDROM || dtype == DRIVE_REMOVABLE) {
                    const auto sinfo = os::DriveStorageUtils::QueryStorageDriveInfo(letter, nullptr, false);
                    res.is_usb_ejectable = sinfo.is_ejectable;
                    res.is_virtual_disk = sinfo.is_virtual_disk;
                    res.is_read_only_volume = res.is_read_only_volume || sinfo.is_read_only_volume;
                    res.media_kind = sinfo.media_kind;
                }

                if ((dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE) &&
                    res.media_kind != os::DriveMediaKind::VirtualFileSystem) {
                    res.bitlocker_status = os::DriveStorageUtils::QueryVolumeBitLockerStatus(letter, dtype);
                    if (res.bitlocker_status == os::DriveBitLockerStatus::Locked) {
                        res.is_locked_bitlocker = true;
                    }
                }

                const auto prev_bl = os::DriveStorageUtils::GetDriveBitLockerStatusCached(letter);
                res.bitlocker_changed =
                    (prev_bl != os::DriveBitLockerStatus::Unknown && prev_bl != res.bitlocker_status);
                os::DriveStorageUtils::UpdateCachedBitLockerStatus(letter, res.bitlocker_status);

                os::DriveStorageUtils::UpdateCachedDriveInfo(
                    letter,
                    dtype,
                    res.media_kind,
                    res.is_virtual_disk,
                    res.is_usb_ejectable,
                    res.is_read_only_volume);
                if (dtype != DRIVE_REMOTE) {
                    DirectoryEnumerator::UpdateCachedDriveLabel(letter, res.volume_label);
                }
                if (dtype == DRIVE_FIXED &&
                    !res.is_usb_ejectable &&
                    !res.is_virtual_disk &&
                    res.media_kind != os::DriveMediaKind::VirtualFileSystem &&
                    (res.space_ok || res.is_locked_bitlocker)) {
                    CachedDriveMetrics cached{};
                    cached.valid = true;
                    cached.drive_type = dtype;
                    cached.volume_label = res.volume_label;
                    cached.fs_name = res.fs_name;
                    cached.total_bytes = res.total_bytes;
                    cached.free_bytes = res.free_bytes;
                    cached.space_ok = res.space_ok;
                    cached.is_locked_bitlocker = res.is_locked_bitlocker;
                    cached.is_removable_ejectable = res.is_usb_ejectable;
                    cached.is_virtual_disk = res.is_virtual_disk;
                    cached.is_read_only_volume = res.is_read_only_volume;
                    cached.media_kind = res.media_kind;
                    UpdateCachedDriveMetricsSlot(letter, cached);
                } else {
                    InvalidateCachedDriveMetricsSlot(letter);
                }

                try {
                    probe_promise->set_value(std::move(res));
                } catch (...) {
                }
            };

            DriveProbeResult final_res;
            bool timed_out = false;
            if (dtype == DRIVE_REMOTE) {
                // Network drives may hang on unreachable SMB servers; guard against duplicate
                // detached threads on the same letter and run with strict timeout.
                bool expected = false;
                if (g_remote_drive_probe_inflight[drv_slot].compare_exchange_strong(
                        expected,
                        true,
                        std::memory_order_acq_rel)) {
                    std::thread(std::move(probe_task)).detach();
                    if (probe_future.wait_for(std::chrono::milliseconds(kDriveSpaceTimeoutMs)) ==
                        std::future_status::ready) {
                        final_res = probe_future.get();
                    } else {
                        timed_out = true;
                    }
                } else {
                    timed_out = true;
                }
            } else {
                probe_task();
                if (probe_future.wait_for(std::chrono::milliseconds(kDriveSpaceTimeoutMs)) ==
                    std::future_status::ready) {
                    final_res = probe_future.get();
                } else {
                    timed_out = true;
                }
            }

            if (!alive->load(std::memory_order_acquire) ||
                gen_token->load(std::memory_order_acquire) != gen) {
                return;
            }

            ev_bus->PostCallbackToMainThread(
                [weak_self, alive, gen_token, gen, letter, dtype, final_res, timed_out, is_subsequent_refresh]() {
                    auto locked = weak_self.lock();
                    if (!locked || !alive || !gen_token ||
                        !alive->load(std::memory_order_acquire) ||
                        gen_token->load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    size_t cur_idx = self->drives_.size();
                    for (size_t di = 0; di < self->drives_.size(); ++di) {
                        if (!self->drives_[di].is_namespace_entry &&
                            !self->drives_[di].is_portable_device &&
                            self->drives_[di].drive_letter == letter) {
                            cur_idx = di;
                            break;
                        }
                    }
                    if (cur_idx >= self->drives_.size()) {
                        return;
                    }

                    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                    if (final_res.media_kind == os::DriveMediaKind::VirtualFileSystem &&
                        self->state_store_ != nullptr &&
                        !self->state_store_->IsVirtualDriveVisibleInThisPc(letter)) {
                        self->drives_.erase(self->drives_.begin() + static_cast<ptrdiff_t>(cur_idx));
                        auto adjust_idx = [cur_idx](std::optional<size_t>& slot) noexcept {
                            if (!slot.has_value()) {
                                return;
                            }
                            if (*slot == cur_idx) {
                                slot.reset();
                            } else if (*slot > cur_idx) {
                                --(*slot);
                            }
                        };
                        adjust_idx(self->selected_index_);
                        adjust_idx(self->hovered_index_);
                        adjust_idx(self->right_pressed_card_index_);
                        adjust_idx(self->hovered_eject_index_);
                        self->LayoutDriveCards();
                        self->NotifySelectionSummary();
                        self->Invalidate();
                        return;
                    }
                    auto& entry = self->drives_[cur_idx];
                    const bool ejectable_changed = (entry.is_removable_ejectable != final_res.is_usb_ejectable);
                    entry.is_removable_ejectable = final_res.is_usb_ejectable;
                    entry.is_virtual_disk = final_res.is_virtual_disk;
                    entry.is_read_only_volume = final_res.is_read_only_volume;
                    entry.media_kind = final_res.media_kind;
                    entry.file_system_name = final_res.fs_name;

                    if (!final_res.volume_label.empty()) {
                        entry.volume_label = final_res.volume_label;
                    } else {
                        entry.volume_label = DefaultVolumeTypeLabel(dtype);
                    }
                    entry.display_title = entry.volume_label + L" (" + std::wstring(1, letter) + L":)";

                    entry.bitlocker_state = MapBitLockerStatusToState(final_res.bitlocker_status);

                    if (final_res.is_locked_bitlocker) {
                        entry.bitlocker_state = DriveBitLockerState::Locked;
                        entry.capacity_ready = false;
                        entry.is_offline_or_timeout = false;
                        entry.is_low_space_danger = false;
                        entry.total_bytes = 0;
                        entry.free_bytes = 0;
                        entry.used_ratio = 0.0f;
                        entry.capacity_text = is_en
                                                  ? L"BitLocker Encrypted (Double-click to unlock)"
                                                  : ZhUiC(L"BitLocker 已锁定（双击解锁）");
                    } else if (timed_out || !final_res.space_ok) {
                        InvalidateCachedDriveMetricsSlot(letter);
                        entry.is_offline_or_timeout = true;
                        entry.capacity_ready = false;
                        entry.total_bytes = 0;
                        entry.free_bytes = 0;
                        entry.used_ratio = 0.0f;
                        if (dtype == DRIVE_CDROM) {
                            entry.capacity_text.clear();
                        } else {
                            entry.capacity_text = is_en ? L"Offline or unavailable" : ZhUiC(L"已断开连接或不可用");
                        }
                    } else {
                        entry.total_bytes = final_res.total_bytes;
                        entry.free_bytes = final_res.free_bytes;
                        entry.capacity_ready = true;
                        entry.is_offline_or_timeout = false;

                        const double free_ratio =
                            (entry.total_bytes > 0)
                                ? (static_cast<double>(entry.free_bytes) /
                                   static_cast<double>(entry.total_bytes))
                                : 1.0;
                        entry.used_ratio = static_cast<float>(std::clamp(1.0 - free_ratio, 0.0, 1.0));
                        entry.is_low_space_danger =
                            (dtype != DRIVE_CDROM) &&
                            (free_ratio < static_cast<double>(kLowSpaceWarningThreshold));
                        entry.capacity_text = FormatCapacitySummaryText(entry.free_bytes, entry.total_bytes);
                    }

                    if (self->icon_pipeline_ != nullptr) {
                        const bool is_removable_optical_or_virtual =
                            (dtype == DRIVE_REMOVABLE || dtype == DRIVE_CDROM ||
                             final_res.media_kind == os::DriveMediaKind::RemovableUsb ||
                             final_res.media_kind == os::DriveMediaKind::VirtualFileSystem);
                        if (final_res.bitlocker_changed || (is_subsequent_refresh && is_removable_optical_or_virtual)) {
                            self->icon_pipeline_->InvalidatePath(entry.root_path);
                        }
                    }

                    if (ejectable_changed) {
                        self->LayoutDriveCards();
                    }
                    self->NotifySelectionSummary();
                    self->Invalidate();
                });
        });
    }

    // Submit icon prefetch AFTER drive probes so LIFO worker deques decode visible
    // Quick Access & drive icons first without waiting behind BitLocker/storage queries.
    PrefetchVisibleIcons();
}

void ThisPcDrivesView::OnDeviceChange(WPARAM wparam, LPARAM lparam) {
    if (wparam == DBT_DEVICEARRIVAL ||
        wparam == DBT_DEVICEREMOVECOMPLETE ||
        wparam == DBT_DEVNODES_CHANGED) {
        DWORD unit_mask = 0;
        bool is_media_event = false;
        if (os::DriveStorageUtils::TryParseDeviceChangeVolumeBroadcast(lparam, unit_mask, is_media_event) &&
            unit_mask != 0) {
            for (int i = 0; i < 26; ++i) {
                if ((unit_mask & (1u << i)) != 0) {
                    const wchar_t letter = static_cast<wchar_t>(L'A' + i);
                    InvalidateCachedDriveMetricsSlot(letter);
                    os::DriveStorageUtils::InvalidateCachedDriveInfo(letter);
                    if (icon_pipeline_ != nullptr) {
                        icon_pipeline_->InvalidatePath(std::wstring{letter, L':', L'\\'});
                    }
                }
            }
        }
        RefreshDrivesAsync();
    }
}

void ThisPcDrivesView::RefreshNamespaceEntriesFromCache() {
    std::wstring prev_selected_clsid;
    if (selected_index_.has_value() && *selected_index_ < drives_.size() &&
        drives_[*selected_index_].is_namespace_entry) {
        prev_selected_clsid = drives_[*selected_index_].namespace_clsid;
    }

    drives_.erase(
        std::remove_if(
            drives_.begin(),
            drives_.end(),
            [](const DriveTileEntry& e) { return e.is_namespace_entry; }),
        drives_.end());

    for (const auto& ns : shell_view::ThisPcNamespaceManager::GetCachedEntries()) {
        if (state_store_ != nullptr && !state_store_->IsThisPcNamespaceVisible(ns.clsid)) {
            continue;
        }
        DriveTileEntry tile{};
        tile.drive_letter = 0;
        tile.root_path = (ns.kind == shell_view::ThisPcNamespaceKind::FolderBacked)
                             ? ns.target_folder_path
                             : std::wstring{};
        tile.display_title = ns.display_name;
        tile.capacity_text = ns.subtitle_text;
        tile.drive_type = DRIVE_UNKNOWN;
        tile.capacity_ready = false;
        tile.is_removable_ejectable = false;
        tile.is_read_only_volume = false;
        tile.is_namespace_entry = true;
        tile.namespace_kind = ns.kind;
        tile.namespace_clsid = ns.clsid;
        tile.open_exe_path = ns.open_exe_path;
        tile.open_arguments = ns.open_arguments;
        drives_.push_back(std::move(tile));
    }

    if (!prev_selected_clsid.empty()) {
        selected_index_.reset();
        for (size_t i = 0; i < drives_.size(); ++i) {
            if (drives_[i].is_namespace_entry && drives_[i].namespace_clsid == prev_selected_clsid) {
                selected_index_ = i;
                break;
            }
        }
    } else if (selected_index_.has_value() && *selected_index_ >= drives_.size()) {
        selected_index_.reset();
    }

    if (hovered_index_.has_value() && *hovered_index_ >= drives_.size()) {
        hovered_index_.reset();
    }
    if (hovered_eject_index_.has_value() && *hovered_eject_index_ >= drives_.size()) {
        hovered_eject_index_.reset();
    }
    if (right_pressed_card_index_.has_value() &&
        (*right_pressed_card_index_ >= drives_.size() ||
         drives_[*right_pressed_card_index_].is_namespace_entry)) {
        right_pressed_card_index_.reset();
    }

    LayoutDriveCards();
    PrefetchVisibleIcons();
    NotifySelectionSummary();
    Invalidate();
}

void ThisPcDrivesView::RefreshPortableDevicesFromCache() {
    struct TileIdentity {
        bool valid = false;
        bool is_portable = false;
        bool is_namespace = false;
        wchar_t drive_letter = 0;
        std::wstring key;
    };
    auto capture_identity = [this](const std::optional<size_t>& idx) -> TileIdentity {
        TileIdentity id{};
        if (!idx.has_value() || *idx >= drives_.size()) {
            return id;
        }
        const auto& e = drives_[*idx];
        id.valid = true;
        id.is_portable = e.is_portable_device;
        id.is_namespace = e.is_namespace_entry;
        id.drive_letter = e.drive_letter;
        if (e.is_portable_device) {
            id.key = e.portable_device_token;
        } else if (e.is_namespace_entry) {
            id.key = !e.namespace_clsid.empty() ? e.namespace_clsid : e.root_path;
        }
        return id;
    };
    auto resolve_identity = [this](const TileIdentity& id) -> std::optional<size_t> {
        if (!id.valid) {
            return std::nullopt;
        }
        for (size_t i = 0; i < drives_.size(); ++i) {
            const auto& e = drives_[i];
            if (id.is_portable) {
                if (e.is_portable_device && e.portable_device_token == id.key) {
                    return i;
                }
            } else if (id.is_namespace) {
                const std::wstring& k = !e.namespace_clsid.empty() ? e.namespace_clsid : e.root_path;
                if (e.is_namespace_entry && k == id.key) {
                    return i;
                }
            } else {
                if (!e.is_portable_device && !e.is_namespace_entry && e.drive_letter == id.drive_letter) {
                    return i;
                }
            }
        }
        return std::nullopt;
    };

    const TileIdentity prev_selected = capture_identity(selected_index_);
    const TileIdentity prev_hovered = capture_identity(hovered_index_);

    drives_.erase(
        std::remove_if(
            drives_.begin(),
            drives_.end(),
            [](const DriveTileEntry& e) { return e.is_portable_device; }),
        drives_.end());

    // Insert WPD portable devices right after logical drives (before MyComputer\NameSpace entries).
    auto insert_it = std::find_if(
        drives_.begin(),
        drives_.end(),
        [](const DriveTileEntry& e) { return e.is_namespace_entry; });

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    auto resolve_wpd_subtitle = [is_en](uint32_t device_type) -> std::wstring {
        switch (device_type) {
            case 3: // WPD_DEVICE_TYPE_PHONE
                return is_en ? L"Mobile phone" : std::wstring(ZhUiC(L"移动电话"));
            case 1: // WPD_DEVICE_TYPE_CAMERA
                return is_en ? L"Digital camera" : std::wstring(ZhUiC(L"数码相机"));
            case 2: // WPD_DEVICE_TYPE_MEDIA_PLAYER
                return is_en ? L"Media player" : std::wstring(ZhUiC(L"媒体播放器"));
            case 4: // WPD_DEVICE_TYPE_VIDEO
                return is_en ? L"Video camera" : std::wstring(ZhUiC(L"摄像机"));
            default:
                return is_en ? L"Portable device" : std::wstring(ZhUiC(L"便携设备"));
        }
    };

    std::vector<DriveTileEntry> wpd_tiles;
    for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
        DriveTileEntry tile{};
        tile.drive_letter = 0;
        tile.root_path = wpd.root_path;
        tile.display_title = wpd.friendly_name;
        tile.capacity_text = resolve_wpd_subtitle(wpd.device_type);
        tile.drive_type = DRIVE_UNKNOWN;
        tile.capacity_ready = false;
        tile.is_removable_ejectable = false;
        tile.is_read_only_volume = false;
        tile.is_portable_device = true;
        tile.portable_device_token = wpd.device_token;
        tile.portable_device_type = wpd.device_type;
        wpd_tiles.push_back(std::move(tile));
    }
    drives_.insert(
        insert_it,
        std::make_move_iterator(wpd_tiles.begin()),
        std::make_move_iterator(wpd_tiles.end()));

    selected_index_ = resolve_identity(prev_selected);
    hovered_index_ = resolve_identity(prev_hovered);
    if (hovered_eject_index_.has_value() && *hovered_eject_index_ >= drives_.size()) {
        hovered_eject_index_.reset();
    }
    if (right_pressed_card_index_.has_value() &&
        (*right_pressed_card_index_ >= drives_.size() ||
         drives_[*right_pressed_card_index_].is_portable_device)) {
        right_pressed_card_index_.reset();
    }

    LayoutDriveCards();
    PrefetchVisibleIcons();
    NotifySelectionSummary();
    Invalidate();
}

ViewportSelectionSummary ThisPcDrivesView::ComputeSelectionSummary() const {
    ViewportSelectionSummary summary;
    summary.total_items = (HasVisibleQuickFolders() ? quick_folders_.size() : 0) + drives_.size();
    if (selected_index_.has_value() && *selected_index_ < drives_.size()) {
        summary.selected_count = 1;
        summary.single_selected_path = drives_[*selected_index_].root_path;
    } else if (HasVisibleQuickFolders() &&
               selected_quick_folder_index_.has_value() &&
               *selected_quick_folder_index_ < quick_folders_.size()) {
        summary.selected_count = 1;
        summary.single_selected_path = quick_folders_[*selected_quick_folder_index_].target_path;
    }
    return summary;
}

namespace {

[[nodiscard]] bool IsDriveTileRenameable(const DriveTileEntry& drv) noexcept {
    if (drv.is_namespace_entry || drv.is_portable_device) {
        return false;
    }
    return (drv.drive_type == DRIVE_FIXED || drv.drive_type == DRIVE_REMOVABLE) &&
           drv.media_kind != os::DriveMediaKind::VirtualFileSystem &&
           !drv.is_read_only_volume &&
           drv.bitlocker_state != DriveBitLockerState::Locked &&
           !drv.is_offline_or_timeout;
}

} // namespace

bool ThisPcDrivesView::CanRenameSelectedDrive() const noexcept {
    if (!selected_index_.has_value() || *selected_index_ >= drives_.size()) {
        return false;
    }
    return IsDriveTileRenameable(drives_[*selected_index_]);
}

wchar_t ThisPcDrivesView::GetSelectedEjectableDriveLetter() const noexcept {
    if (!selected_index_.has_value() || *selected_index_ >= drives_.size()) {
        return 0;
    }
    const auto& drv = drives_[*selected_index_];
    if (drv.is_namespace_entry) {
        return 0;
    }
    if (drv.is_removable_ejectable || drv.drive_type == DRIVE_CDROM) {
        return drv.drive_letter;
    }
    return 0;
}

wchar_t ThisPcDrivesView::GetSelectedFormattableDriveLetter() const noexcept {
    if (!selected_index_.has_value() || *selected_index_ >= drives_.size()) {
        return 0;
    }
    const auto& drv = drives_[*selected_index_];
    if (drv.is_namespace_entry) {
        return 0;
    }
    if (drv.drive_type != DRIVE_REMOTE &&
        drv.drive_type != DRIVE_CDROM &&
        drv.drive_type != DRIVE_RAMDISK &&
        drv.media_kind != os::DriveMediaKind::VirtualFileSystem &&
        !drv.is_read_only_volume &&
        !IsSystemDriveLetter(drv.drive_letter)) {
        return drv.drive_letter;
    }
    return 0;
}

bool ThisPcDrivesView::IsDriveEjectable(wchar_t drive_letter) const noexcept {
    const wchar_t upper = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    for (const auto& drv : drives_) {
        if (drv.drive_letter == upper) {
            return drv.is_removable_ejectable || drv.drive_type == DRIVE_CDROM;
        }
    }
    return os::DriveStorageUtils::IsDriveEjectableCached(upper);
}

std::vector<std::wstring> ThisPcDrivesView::DiagnoseDriveEjectBlockers(
    wchar_t drive_letter,
    const DriveEjectVetoInfo& veto_info) {
    // 1. Fast check: Kernel-PnP Event ID 225 (already present if the 1s ETW flush tick fired)
    auto blockers = QueryKernelPnp225Blockers(veto_info);
    if (!blockers.empty()) {
        return blockers;
    }

    // 2. Fast check: Restart Manager open-file scan
    blockers = DiagnoseLockingProcessesWithRestartManager(drive_letter);
    if (!blockers.empty()) {
        return blockers;
    }

    // 3. Wait for Windows EventLog-System's periodic ~1s ETW buffer flush so Kernel-PnP 225
    //    lands in System.evtx (covers terminal CWD handles, deep paths, elevated/system procs).
    if (veto_info.eject_start_ft != 0) {
        constexpr uint64_t kEtwFlushDeadline100ns = 14'000'000ULL; // 1.4s from eject start
        const uint64_t deadline_ft = veto_info.eject_start_ft + kEtwFlushDeadline100ns;
        while (GetCurrentUtcFileTime() < deadline_ft) {
            ::Sleep(100);
            blockers = QueryKernelPnp225Blockers(veto_info);
            if (!blockers.empty()) {
                return blockers;
            }
        }
    }

    // 4. Tertiary: Human-readable CM_Request_Device_EjectW veto name (if not a raw PnP ID)
    std::wstring veto_display = FormatHumanReadableVetoName(veto_info);
    if (!veto_display.empty()) {
        blockers.push_back(std::move(veto_display));
    }
    return blockers;
}

std::vector<std::wstring> ThisPcDrivesView::DiagnoseLockingProcessesWithRestartManager(
    wchar_t drive_letter) {
    std::vector<std::wstring> process_names;

    DWORD session_handle = 0;
    wchar_t session_key[CCH_RM_SESSION_KEY + 1]{};
    if (::RmStartSession(&session_handle, 0, session_key) != ERROR_SUCCESS) {
        return process_names;
    }

    // Collect candidate file paths on the drive to register with Restart Manager
    std::vector<std::wstring> candidate_paths;
    const std::wstring root_path = {drive_letter, L':', L'\\'};
    candidate_paths.push_back(root_path);

    // Also sample top-level openable files in case RmRegisterResources needs concrete file paths
    WIN32_FIND_DATAW ffd{};
    const std::wstring pattern = root_path + L"*";
    HANDLE hfind = ::FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &ffd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hfind != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring_view name(ffd.cFileName);
            if (name == L"." || name == L"..") {
                continue;
            }
            if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                candidate_paths.push_back(root_path + std::wstring(name));
            } else if (candidate_paths.size() < 48) {
                // Check immediate child files of top-level folder
                const std::wstring sub_dir = root_path + std::wstring(name) + L"\\";
                WIN32_FIND_DATAW sub_ffd{};
                HANDLE hsub = ::FindFirstFileExW(
                    (sub_dir + L"*").c_str(),
                    FindExInfoBasic,
                    &sub_ffd,
                    FindExSearchNameMatch,
                    nullptr,
                    0);
                if (hsub != INVALID_HANDLE_VALUE) {
                    do {
                        const std::wstring_view sname(sub_ffd.cFileName);
                        if (sname != L"." && sname != L".." &&
                            (sub_ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                            candidate_paths.push_back(sub_dir + std::wstring(sname));
                        }
                    } while (candidate_paths.size() < 64 && ::FindNextFileW(hsub, &sub_ffd));
                    ::FindClose(hsub);
                }
            }
        } while (candidate_paths.size() < 64 && ::FindNextFileW(hfind, &ffd));
        ::FindClose(hfind);
    }

    std::vector<LPCWSTR> raw_ptrs;
    raw_ptrs.reserve(candidate_paths.size());
    for (const auto& p : candidate_paths) {
        raw_ptrs.push_back(p.c_str());
    }

    if (::RmRegisterResources(
            session_handle,
            static_cast<UINT>(raw_ptrs.size()),
            raw_ptrs.data(),
            0,
            nullptr,
            0,
            nullptr) == ERROR_SUCCESS) {
        UINT proc_info_needed = 0;
        UINT proc_info_count = 16;
        DWORD reboot_reasons = RmRebootReasonNone;
        std::vector<RM_PROCESS_INFO> proc_infos(proc_info_count);

        DWORD rm_res = ::RmGetList(
            session_handle,
            &proc_info_needed,
            &proc_info_count,
            proc_infos.data(),
            &reboot_reasons);
        if (rm_res == ERROR_MORE_DATA && proc_info_needed > 0) {
            proc_info_count = proc_info_needed;
            proc_infos.resize(proc_info_count);
            rm_res = ::RmGetList(
                session_handle,
                &proc_info_needed,
                &proc_info_count,
                proc_infos.data(),
                &reboot_reasons);
        }

        if (rm_res == ERROR_SUCCESS) {
            const DWORD self_pid = ::GetCurrentProcessId();
            for (UINT i = 0; i < proc_info_count; ++i) {
                if (proc_infos[i].Process.dwProcessId == self_pid) {
                    continue;
                }
                std::wstring app_name = proc_infos[i].strAppName;
                // Try to resolve EXE image name (e.g. WINWORD.EXE) for clear diagnostic output
                HANDLE hproc = ::OpenProcess(
                    PROCESS_QUERY_LIMITED_INFORMATION,
                    FALSE,
                    proc_infos[i].Process.dwProcessId);
                if (hproc) {
                    wchar_t exe_path[MAX_PATH]{};
                    DWORD cch = MAX_PATH;
                    if (::QueryFullProcessImageNameW(hproc, 0, exe_path, &cch)) {
                        std::filesystem::path p(exe_path);
                        std::wstring fname = p.filename().wstring();
                        if (!fname.empty()) {
                            if (!app_name.empty() && app_name != fname) {
                                app_name += L" (" + fname + L")";
                            } else {
                                app_name = std::move(fname);
                            }
                        }
                    }
                    ::CloseHandle(hproc);
                }

                if (!app_name.empty() &&
                    std::find(process_names.begin(), process_names.end(), app_name) ==
                        process_names.end()) {
                    process_names.push_back(std::move(app_name));
                }
            }
        }
    }

    ::RmEndSession(session_handle);
    return process_names;
}

void ThisPcDrivesView::EjectDriveSafelyAsync(wchar_t drive_letter) {
    const wchar_t upper_letter = static_cast<wchar_t>(::towupper(drive_letter));

    // Step 1: Internal Handle Automatic Yielding
    // Redirect all tabs on this removable drive back to "This PC", stop directory watchers,
    // and unload any active preview handler before requesting hardware eject.
    if (on_prepare_eject_) {
        on_prepare_eject_(upper_letter);
    }

    if (!thread_pool_ || !event_bus_) {
        return;
    }

    // Step 2: Hardware Eject / Virtual Disk Detach & Restart Manager Occupation Diagnostics
    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    const HWND owner_hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
    thread_pool_->SubmitMta([weak_self, alive, ev_bus, upper_letter, owner_hwnd]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !ev_bus) {
            return;
        }
        const wchar_t root[4]{upper_letter, L':', L'\\', L'\0'};
        const bool is_cdrom = (::GetDriveTypeW(root) == DRIVE_CDROM);
        const bool is_virtual = os::DriveStorageUtils::IsDriveVirtualDiskCached(upper_letter);
        DriveEjectVetoInfo veto_info{};
        const os::DriveEjectResult eject_res =
            TryEjectDriveHardware(upper_letter, owner_hwnd, &veto_info);
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);

        if (eject_res.succeeded) {
            events::ShowMiniOsdEvent osd{};
            osd.kind = events::MiniOsdKind::ToastWarning;
            osd.durationMs = 1500;
            if (is_cdrom || is_virtual) {
                osd.messageText = is_en
                                      ? (std::wstring(L"Ejected drive (") + upper_letter + L":)")
                                      : (std::wstring(ZhUi(L"已弹出驱动器 (")) + upper_letter + L":)");
            } else {
                osd.messageText = is_en
                                      ? (std::wstring(L"Safe to Remove Hardware (") + upper_letter + L":)")
                                      : (std::wstring(ZhUi(L"已安全弹出可移动磁盘 (")) + upper_letter + L":)");
            }
            ev_bus->PostToMainThread(std::move(osd));
            ev_bus->PostCallbackToMainThread([weak_self, alive]() {
                if (alive && alive->load(std::memory_order_acquire)) {
                    if (auto locked = weak_self.lock()) {
                        static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                    }
                }
            });
            return;
        }

        if (eject_res.user_cancelled) {
            return;
        }

        // Eject failed -> Diagnose locking processes via Kernel-PnP Event 225 + Restart Manager + Veto fallback
        const std::vector<std::wstring> locking_procs = eject_res.is_in_use_error
            ? DiagnoseDriveEjectBlockers(upper_letter, veto_info)
            : std::vector<std::wstring>{};

        std::wstring proc_list_str;
        const wchar_t* sep = is_en ? L", " : L"、";
        for (size_t i = 0; i < locking_procs.size() && i < 3; ++i) {
            if (i > 0) {
                proc_list_str += sep;
            }
            proc_list_str += locking_procs[i];
        }

        events::ShowMiniOsdEvent osd{};
        osd.kind = events::MiniOsdKind::ToastWarning;
        osd.durationMs = 3000;
        if (!proc_list_str.empty()) {
            osd.messageText = is_en
                                  ? (L"Cannot eject: Device is in use by " + proc_list_str)
                                  : (std::wstring(ZhUi(L"无法弹出：设备正被 ")) + proc_list_str + std::wstring(ZhUi(L" 占用")));
        } else if (eject_res.is_in_use_error) {
            osd.messageText = is_en
                                  ? (std::wstring(L"Cannot eject: Drive (") + upper_letter +
                                     L":) is currently in use by another program")
                                  : (std::wstring(ZhUi(L"无法弹出：设备 (")) + upper_letter +
                                     std::wstring(ZhUi(L":) 正被其他程序占用")));
        } else {
            osd.messageText = is_en
                                  ? (std::wstring(L"Unable to eject drive (") + upper_letter + L":)")
                                  : (std::wstring(ZhUi(L"无法弹出驱动器 (")) + upper_letter + L":)");
        }
        ev_bus->PostToMainThread(std::move(osd));
    });
}

void ThisPcDrivesView::DisconnectNetworkDriveAsync(wchar_t drive_letter) {
    const wchar_t upper_letter = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper_letter < L'A' || upper_letter > L'Z') {
        return;
    }

    if (on_prepare_eject_) {
        on_prepare_eject_(upper_letter);
    }

    if (!thread_pool_ || !event_bus_) {
        return;
    }

    const auto alive = alive_token_;
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* const ev_bus = event_bus_;
    thread_pool_->SubmitSta([weak_self, alive, ev_bus, upper_letter]() {
        if (!alive || !alive->load(std::memory_order_acquire) || !ev_bus) {
            return;
        }
        const wchar_t local_name[3]{upper_letter, L':', L'\0'};
        const DWORD rc = ::WNetCancelConnection2W(local_name, CONNECT_UPDATE_PROFILE, FALSE);
        const bool is_en = (I18n::GetLanguage() == Language::EnUS);

        events::ShowMiniOsdEvent osd{};
        osd.kind = (rc == NO_ERROR) ? events::MiniOsdKind::ToastWarning : events::MiniOsdKind::ToastError;
        osd.durationMs = (rc == NO_ERROR) ? 1500 : 3000;
        if (rc == NO_ERROR) {
            osd.messageText = is_en
                                  ? (std::wstring(L"Disconnected network drive (") + upper_letter + L":)")
                                  : (std::wstring(ZhUi(L"已断开网络驱动器 (")) + upper_letter + L":)");
        } else if (rc == ERROR_OPEN_FILES) {
            osd.messageText = is_en
                                  ? (std::wstring(L"Cannot disconnect: Drive (") + upper_letter + L":) has open files")
                                  : (std::wstring(ZhUi(L"无法断开：驱动器 (")) + upper_letter +
                                     std::wstring(ZhUi(L":) 存在正在使用的文件")));
        } else {
            osd.messageText = is_en
                                  ? (std::wstring(L"Failed to disconnect network drive (") + upper_letter + L":)")
                                  : (std::wstring(ZhUi(L"断开网络驱动器失败 (")) + upper_letter + L":)");
        }
        ev_bus->PostToMainThread(std::move(osd));
        if (rc == NO_ERROR) {
            ev_bus->PostCallbackToMainThread([weak_self, alive]() {
                if (alive && alive->load(std::memory_order_acquire)) {
                    if (auto locked = weak_self.lock()) {
                        static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                    }
                }
            });
        }
    });
}

shell_view::DropTargetHitResult ThisPcDrivesView::HitTestOleDropTarget(PointF window_pos_dip) {
    shell_view::DropTargetHitResult result{};
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!ContainsLocalPoint(local_pt)) {
        ClearOleDragHover();
        return result;
    }

    std::optional<size_t> next_qf_hov;
    std::optional<size_t> next_drv_hov;

    const auto qf_idx = HitTestQuickFolderIndex(local_pt);
    if (qf_idx.has_value() && *qf_idx < quick_folders_.size()) {
        next_qf_hov = qf_idx;
        result.kind = shell_view::DropEntityKind::SubFolderItem;
        result.target_path = quick_folders_[*qf_idx].target_path;
        result.target_display_name = quick_folders_[*qf_idx].display_title;
    } else {
        const auto hit_idx = HitTestCardIndex(local_pt);
        if (hit_idx.has_value() && *hit_idx < drives_.size()) {
            const auto& drv = drives_[*hit_idx];
            const bool can_drop_on_tile = drv.is_portable_device
                ? false
                : (drv.is_namespace_entry
                       ? (drv.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked &&
                          !drv.root_path.empty())
                       : (drv.bitlocker_state != DriveBitLockerState::Locked &&
                          !drv.is_offline_or_timeout &&
                          !drv.is_read_only_volume &&
                          drv.drive_type != DRIVE_CDROM));
            if (can_drop_on_tile) {
                next_drv_hov = hit_idx;
                result.kind = shell_view::DropEntityKind::SubFolderItem;
                result.target_path = drv.root_path;
                result.target_display_name = drv.display_title;
            }
        }
    }

    if (hovered_quick_folder_index_ != next_qf_hov ||
        hovered_index_ != next_drv_hov ||
        hovered_eject_index_.has_value()) {
        hovered_quick_folder_index_ = next_qf_hov;
        hovered_index_ = next_drv_hov;
        hovered_eject_index_.reset();
        Invalidate();
    }
    return result;
}

void ThisPcDrivesView::ClearOleDragHover() noexcept {
    if (hovered_quick_folder_index_.has_value() ||
        hovered_index_.has_value() ||
        hovered_eject_index_.has_value()) {
        hovered_quick_folder_index_.reset();
        hovered_index_.reset();
        hovered_eject_index_.reset();
        Invalidate();
    }
}

void ThisPcDrivesView::Arrange(const RectF& final_rect_dip) {
    const RectF prev_bounds = GetBounds();
    Widget::Arrange(final_rect_dip);
    if (rename_controller_.IsRenaming() &&
        (std::abs(prev_bounds.Width() - final_rect_dip.Width()) > 0.5f ||
         std::abs(prev_bounds.Height() - final_rect_dip.Height()) > 0.5f)) {
        rename_controller_.CommitCurrentRename();
        if (rename_controller_.IsRenaming()) {
            rename_controller_.CancelRename();
        }
    }
    LayoutDriveCards();

    if (v_scrollbar_) {
        const float sb_w = ui::ScrollBarControl::kTrackSlotThicknessDip;
        v_scrollbar_->Arrange(RectF::FromXYWH(
             (std::max)(0.0f, final_rect_dip.Width() - sb_w),
            0.0f,
            sb_w,
            final_rect_dip.Height()));
        v_scrollbar_->SetMetrics(total_content_height_dip_, final_rect_dip.Height(), scroll_offset_y_dip_);
        scroll_offset_y_dip_ = v_scrollbar_->GetScrollOffset();
        v_scrollbar_->SetVisible(v_scrollbar_->IsScrollable());
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, v_scrollbar_->GetMaxScrollOffset());
    }
}

void ThisPcDrivesView::LayoutDriveCards() {
    const float view_w = GetBounds().Width();
    const float sb_w = ui::ScrollBarControl::kTrackSlotThicknessDip;
    const float normal_min_view_w = kTileWidthDip + kContentPaddingDip * 2.0f + sb_w;

    float pad_x = kContentPaddingDip;
    float avail_w = kTileWidthDip;
    if (view_w > 1.0f) {
        if (view_w >= normal_min_view_w) {
            pad_x = kContentPaddingDip;
            avail_w = view_w - kContentPaddingDip * 2.0f - sb_w;
        } else {
            pad_x = std::clamp((view_w - 220.0f) * 0.1f + 10.0f, 8.0f, kContentPaddingDip);
            const float right_reserve = sb_w + (std::min)(pad_x, 8.0f);
            avail_w = (std::max)(0.0f, view_w - pad_x - right_reserve);
        }
    }

    const float start_x = pad_x;
    const float pill_left = (std::max)(0.0f, start_x - 4.0f);
    const float max_pill_w = (std::max)(1.0f, start_x + avail_w - pill_left);
    float cur_y = 18.0f;

    // 1. Quick Access Section ("快速访问")
    if (HasVisibleQuickFolders()) {
        const float prev_w = folders_header_rect_doc_.IsEmpty() ? 120.0f : folders_header_rect_doc_.Width();
        folders_header_rect_doc_ = RectF::FromXYWH(
            pill_left,
            cur_y + 1.0f,
            (std::min)(max_pill_w, prev_w),
            26.0f);
        cur_y += kSectionHeaderHeightDip;

        if (folders_section_expanded_) {
            constexpr float kQfGapXDip = 12.0f;
            constexpr float kQfGapYDip = 12.0f;
            const float qf_tile_w = (avail_w > 0.0f)
                ? (std::min)(kQuickFolderTileWidthDip, avail_w)
                : kQuickFolderTileWidthDip;
            const int32_t qf_cols = (std::max)(
                1,
                static_cast<int32_t>((avail_w + kQfGapXDip) / (qf_tile_w + kQfGapXDip)));
            for (size_t i = 0; i < quick_folders_.size(); ++i) {
                const int32_t col = static_cast<int32_t>(i) % qf_cols;
                const int32_t row = static_cast<int32_t>(i) / qf_cols;
                const float x = start_x + static_cast<float>(col) * (qf_tile_w + kQfGapXDip);
                const float y = cur_y + static_cast<float>(row) * (kQuickFolderTileHeightDip + kQfGapYDip);
                quick_folders_[i].card_rect_local =
                    RectF::FromXYWH(x, y, qf_tile_w, kQuickFolderTileHeightDip);
            }
            const int32_t qf_rows =
                (static_cast<int32_t>(quick_folders_.size()) + qf_cols - 1) / qf_cols;
            cur_y += static_cast<float>(qf_rows) * (kQuickFolderTileHeightDip + kQfGapYDip) + 16.0f;
        } else {
            for (auto& qf : quick_folders_) {
                qf.card_rect_local = {};
            }
            cur_y += 10.0f;
        }
    } else {
        folders_header_rect_doc_ = {};
        for (auto& qf : quick_folders_) {
            qf.card_rect_local = {};
        }
    }

    // 2. Devices and Drives Section ("设备和驱动器")
    const float prev_drives_w = drives_header_rect_doc_.IsEmpty() ? 140.0f : drives_header_rect_doc_.Width();
    drives_header_rect_doc_ = RectF::FromXYWH(
        pill_left,
        cur_y + 1.0f,
        (std::min)(max_pill_w, prev_drives_w),
        26.0f);
    cur_y += kSectionHeaderHeightDip;

    if (drives_section_expanded_) {
        const float tile_w = (avail_w > 0.0f)
            ? (std::min)(kTileWidthDip, avail_w)
            : kTileWidthDip;
        const int32_t cols = (std::max)(
            1,
            static_cast<int32_t>((avail_w + kTileGapDip) / (tile_w + kTileGapDip)));

        for (size_t i = 0; i < drives_.size(); ++i) {
            const int32_t col = static_cast<int32_t>(i) % cols;
            const int32_t row = static_cast<int32_t>(i) / cols;

            const float x = start_x + static_cast<float>(col) * (tile_w + kTileGapDip);
            const float y = cur_y + static_cast<float>(row) * (kTileHeightDip + kTileGapDip);
            drives_[i].card_rect_local = RectF::FromXYWH(x, y, tile_w, kTileHeightDip);

            if (drives_[i].is_removable_ejectable) {
                drives_[i].eject_btn_rect_local = RectF::FromXYWH(
                    drives_[i].card_rect_local.right - 32.0f,
                    drives_[i].card_rect_local.top + 8.0f,
                    24.0f,
                    24.0f);
            } else {
                drives_[i].eject_btn_rect_local = {};
            }
        }

        const int32_t total_rows =
            drives_.empty()
                ? 1
                : ((static_cast<int32_t>(drives_.size()) + cols - 1) / cols);
        cur_y += static_cast<float>(total_rows) * (kTileHeightDip + kTileGapDip);
    } else {
        for (auto& d : drives_) {
            d.card_rect_local = {};
            d.eject_btn_rect_local = {};
        }
    }

    total_content_height_dip_ = cur_y + kContentPaddingDip;

    if (v_scrollbar_) {
        v_scrollbar_->SetMetrics(total_content_height_dip_, GetBounds().Height(), scroll_offset_y_dip_);
        scroll_offset_y_dip_ = v_scrollbar_->GetScrollOffset();
        v_scrollbar_->SetVisible(v_scrollbar_->IsScrollable());
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, v_scrollbar_->GetMaxScrollOffset());
    }
}

std::optional<size_t> ThisPcDrivesView::HitTestQuickFolderIndex(PointF local_pos_dip) const noexcept {
    if (!HasExpandedQuickFolders()) {
        return std::nullopt;
    }
    const PointF doc_pt{local_pos_dip.x, local_pos_dip.y + scroll_offset_y_dip_};
    for (size_t i = 0; i < quick_folders_.size(); ++i) {
        if (quick_folders_[i].card_rect_local.Contains(doc_pt)) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<size_t> ThisPcDrivesView::HitTestCardIndex(PointF local_pos_dip) const noexcept {
    if (!drives_section_expanded_) {
        return std::nullopt;
    }
    const PointF doc_pt{local_pos_dip.x, local_pos_dip.y + scroll_offset_y_dip_};
    for (size_t i = 0; i < drives_.size(); ++i) {
        if (drives_[i].card_rect_local.Contains(doc_pt)) {
            return i;
        }
    }
    return std::nullopt;
}

bool ThisPcDrivesView::HitTestCardEjectButton(size_t card_index, PointF local_pos_dip) const noexcept {
    if (card_index >= drives_.size() || !drives_[card_index].is_removable_ejectable) {
        return false;
    }
    const PointF doc_pt{local_pos_dip.x, local_pos_dip.y + scroll_offset_y_dip_};
    return drives_[card_index].eject_btn_rect_local.Contains(doc_pt);
}

void ThisPcDrivesView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local_bounds = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    const bool is_glass_mode = surf_pal.is_glass_mode;
    if (auto* bg = ctx.brushes->GetOrCreateSolidBrush(surf_pal.content_canvas)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(local_bounds.left, local_bounds.top, local_bounds.right, local_bounds.bottom),
            bg);
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const ColorRgba txt_pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (txt_pri_col.r > 0.5f);
    const bool pane_focused = IsFocused();

    const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
    const ColorRgba inactive_tint_col = ctx.brushes->GetBrushColor(
        is_dark_theme ? ThemeBrushRole::AccentLight : ThemeBrushRole::Accent);

    // Unified porcelain-white frosted Fluent 2 card material shared by both Quick Access & Drive cards
    auto resolve_card_fill_brush = [&](bool is_sel, bool is_hov) -> ID2D1Brush* {
        if (is_glass_mode) {
            ColorRgba base = is_dark_theme
                ? ColorRgba{1.0f, 1.0f, 1.0f, is_hov ? 0.112f : 0.068f}
                : ColorRgba{1.0f, 1.0f, 1.0f, is_hov ? 0.78f : 0.62f};
            if (is_sel) {
                if (pane_focused) {
                    const float mix = is_hov ? 0.20f : 0.14f;
                    base = ColorRgba{
                        LerpFloat(base.r, accent_col.r, mix),
                        LerpFloat(base.g, accent_col.g, mix),
                        LerpFloat(base.b, accent_col.b, mix),
                        is_dark_theme ? (is_hov ? 0.20f : 0.16f) : (is_hov ? 0.82f : 0.72f),
                    };
                } else {
                    if (is_dark_theme) {
                        const float mix = is_hov ? 0.18f : 0.14f;
                        base = ColorRgba{
                            LerpFloat(base.r, inactive_tint_col.r, mix),
                            LerpFloat(base.g, inactive_tint_col.g, mix),
                            LerpFloat(base.b, inactive_tint_col.b, mix),
                            is_hov ? 0.205f : 0.165f,
                        };
                    } else {
                        const ColorRgba slate_target{
                            LerpFloat(0.18f, accent_col.r, 0.30f),
                            LerpFloat(0.18f, accent_col.g, 0.30f),
                            LerpFloat(0.22f, accent_col.b, 0.30f),
                            1.0f,
                        };
                        const float mix = is_hov ? 0.20f : 0.15f;
                        base = ColorRgba{
                            LerpFloat(base.r, slate_target.r, mix),
                            LerpFloat(base.g, slate_target.g, mix),
                            LerpFloat(base.b, slate_target.b, mix),
                            is_hov ? 0.84f : 0.76f,
                        };
                    }
                }
            }
            return ctx.brushes->GetOrCreateSolidBrush(base);
        }

        // Opaque Fluent 2 subtle card elevation (never brighter than toolbar_deck in dark mode)
        ColorRgba base = is_dark_theme
            ? ColorRgba::FromHex(is_hov ? "#2D2D32" : "#242428")
            : ColorRgba::FromHex(is_hov ? "#EEF0F4" : "#F7F8FA");
        if (is_sel) {
            if (pane_focused) {
                const float mix = is_dark_theme ? (is_hov ? 0.24f : 0.18f) : (is_hov ? 0.17f : 0.12f);
                base = ColorRgba{
                    LerpFloat(base.r, accent_col.r, mix),
                    LerpFloat(base.g, accent_col.g, mix),
                    LerpFloat(base.b, accent_col.b, mix),
                    1.0f,
                };
            } else {
                const ColorRgba anchor = is_dark_theme
                    ? ColorRgba::FromHex(is_hov ? "#3E4148" : "#36383E")
                    : ColorRgba::FromHex(is_hov ? "#D2D7DF" : "#DCE0E6");
                const float mix = is_dark_theme ? 0.12f : 0.14f;
                base = ColorRgba{
                    LerpFloat(anchor.r, inactive_tint_col.r, mix),
                    LerpFloat(anchor.g, inactive_tint_col.g, mix),
                    LerpFloat(anchor.b, inactive_tint_col.b, mix),
                    1.0f,
                };
            }
        }
        return ctx.brushes->GetOrCreateSolidBrush(base);
    };

    // Count viewport-visible cards to stay strictly below Adreno's ~20-curve dynamic VB cliff.
    size_t visible_qf_count = 0;
    if (HasExpandedQuickFolders()) {
        for (const auto& qf : quick_folders_) {
            const RectF rc = qf.card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
            if (!rc.IsEmpty() && rc.bottom >= 0.0f && rc.top <= local_bounds.Height()) {
                ++visible_qf_count;
            }
        }
    }
    size_t visible_drive_count = 0;
    if (drives_section_expanded_) {
        for (const auto& drv : drives_) {
            const RectF rc = drv.card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
            if (!rc.IsEmpty() && rc.bottom >= 0.0f && rc.top <= local_bounds.Height()) {
                ++visible_drive_count;
            }
        }
    }
    const size_t total_visible_cards = visible_qf_count + visible_drive_count;
    const bool use_rounded_resting_cards = (total_visible_cards <= 16);
    const bool use_pill_progress_bar =
        use_rounded_resting_cards && (total_visible_cards + visible_drive_count * 2u <= 18u);

    const ColorRgba section_title_col = is_dark_theme
        ? ColorRgba::FromHex("#D6D9E2")
        : ColorRgba::FromHex("#3A3E4A");
    ID2D1Brush* section_title_brush = ctx.brushes->GetOrCreateSolidBrush(section_title_col);

    auto draw_section_header = [&](RectF& doc_rc,
                                   const std::wstring& title,
                                   size_t item_count,
                                   bool expanded,
                                   bool hovered) {
        if (doc_rc.IsEmpty()) {
            return;
        }
        const float row_top = doc_rc.top - 1.0f - scroll_offset_y_dip_;
        const float row_bottom = row_top + 28.0f;
        if (row_bottom < 0.0f || row_top > local_bounds.Height()) {
            return;
        }

        const float hdr_left = doc_rc.left + 4.0f;
        const float row_right = (std::max)(
            hdr_left + 16.0f,
            local_bounds.Width() - ui::ScrollBarControl::kTrackSlotThicknessDip - 8.0f);
        const float title_x = hdr_left + 22.0f;
        const float max_title_w = (std::max)(16.0f, (row_right - hdr_left) - 60.0f);
        auto title_layout = ctx.brushes->GetOrCreateTextLayout(
            title,
            TextFormatRole::BodyStrong,
            max_title_w,
            28.0f,
            true);

        float count_x = title_x + 4.0f;
        if (title_layout) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(title_layout->GetMetrics(&tm))) {
                count_x = title_x + tm.widthIncludingTrailingWhitespace + 7.0f;
            }
        }

        const std::wstring count_str = std::to_wstring(item_count);
        const float max_count_w = (std::max)(12.0f, row_right - count_x - 8.0f);
        auto count_layout = ctx.brushes->GetOrCreateTextLayout(
            count_str,
            TextFormatRole::Caption,
            max_count_w,
            28.0f,
            true);

        float content_right = count_x + 12.0f;
        if (count_layout) {
            DWRITE_TEXT_METRICS cm{};
            if (SUCCEEDED(count_layout->GetMetrics(&cm))) {
                content_right = count_x + cm.widthIncludingTrailingWhitespace + 8.0f;
            }
        }

        const float pill_right = (std::max)(doc_rc.left + 1.0f, (std::min)(row_right, content_right));
        doc_rc.right = pill_right;

        if (hovered) {
            const ColorRgba hov_col = is_glass_mode
                ? (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.07f} : ColorRgba{1.0f, 1.0f, 1.0f, 0.40f})
                : (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.042f});
            if (auto* hov_b = ctx.brushes->GetOrCreateSolidBrush(hov_col)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(doc_rc.left, row_top + 1.0f, pill_right, row_bottom - 1.0f),
                        5.0f,
                        5.0f),
                    hov_b);
            }
        }

        const RectF chev_rc = RectF::FromXYWH(hdr_left, row_top + 4.0f, 20.0f, 20.0f);
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            expanded ? FluentIconGlyph::ChevronDown : FluentIconGlyph::ChevronRight,
            chev_rc,
            hovered ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary,
            10.0f);

        if (title_layout) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(title_x, row_top),
                title_layout.Get(),
                section_title_brush ? section_title_brush : ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }

        if (count_layout && count_x < row_right - 8.0f) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(count_x, row_top + 0.5f),
                count_layout.Get(),
                ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    };

    // 1. Paint Quick Access Section ("快速访问") — unified porcelain frosted dual-line cards with native Win11 icons
    const uint32_t icon_px = shell_view::ResolveTierPhysicalSizePx(
        shell_view::IconSizeTier::Medium,
        ctx.dpi);
    const uint32_t qf_icon_px = static_cast<uint32_t>(std::clamp(DipToPhysical(34.0f, ctx.dpi), 16, 256));

    if (HasVisibleQuickFolders()) {
        draw_section_header(
            folders_header_rect_doc_,
            std::wstring(Tr(StringId::FileMgrQuickAccess)),
            quick_folders_.size(),
            folders_section_expanded_,
            hovered_folders_header_);

        if (folders_section_expanded_) {
            for (size_t i = 0; i < quick_folders_.size(); ++i) {
                const auto& qf = quick_folders_[i];
                const RectF rc = qf.card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
                if (rc.IsEmpty() || rc.bottom < 0.0f || rc.top > local_bounds.Height()) {
                    continue;
                }
                const bool is_sel =
                    (selected_quick_folder_index_.has_value() && *selected_quick_folder_index_ == i);
                const bool is_hov =
                    (hovered_quick_folder_index_.has_value() && *hovered_quick_folder_index_ == i);

                const D2D1_RECT_F card_d2d_rc = D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
                if (ID2D1Brush* fill = resolve_card_fill_brush(is_sel, is_hov)) {
                    if (use_rounded_resting_cards || is_sel || is_hov) {
                        ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(card_d2d_rc, 9.0f, 9.0f), fill);
                    } else {
                        ctx.dc->FillRectangle(card_d2d_rc, fill);
                    }
                }
                if (is_sel && pane_focused) {
                    if (ID2D1Brush* border_b = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                        const D2D1_ROUNDED_RECT rr_stroke = D2D1::RoundedRect(
                            D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f),
                            8.5f,
                            8.5f);
                        ctx.dc->DrawRoundedRectangle(rr_stroke, border_b, 1.5f);
                    }
                }

                // Crisp 34x34 DIP native Win11 folder/known-folder icon (fallback to bare colored glyph while loading)
                const RectF icon_rc = RectF::FromXYWH(
                    rc.left + 14.0f,
                    rc.top + (rc.Height() - 34.0f) * 0.5f,
                    34.0f,
                    34.0f);
                ID2D1Bitmap1* qf_bmp = nullptr;
                if (icon_pipeline_ && !qf.icon_path.empty()) {
                    shell_view::IconExtractionRequest req{};
                    req.path_or_aumid = qf.icon_path;
                    req.item_kind = shell_view::ShellItemKind::Directory;
                    req.target_size_px = qf_icon_px;
                    req.allow_content_thumbnail = false;
                    req.callback_owner_id = reinterpret_cast<uint64_t>(this);
                    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
                    const auto alive = alive_token_;
                    qf_bmp = icon_pipeline_->RequestIconAsync(
                        req,
                        core::TextureCacheTier::DynamicLru,
                        [weak_self, alive](uint64_t, ID2D1Bitmap1*) {
                            if (alive && alive->load(std::memory_order_acquire)) {
                                if (auto locked = weak_self.lock()) {
                                    locked->Invalidate();
                                }
                            }
                        });
                    if (qf_bmp && icon_pipeline_->IsPlaceholderBitmap(qf_bmp)) {
                        qf_bmp = nullptr;
                    }
                }

                if (qf_bmp) {
                    const D2D1_SIZE_U bmp_px = qf_bmp->GetPixelSize();
                    const D2D1_SIZE_F bmp_sz = qf_bmp->GetSize();
                    const bool is_square_bmp = (bmp_px.width == bmp_px.height);
                    const RectF draw_rc = is_square_bmp
                                              ? ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi)
                                              : ui::LayoutEngine::FitBitmapRectInSlot(
                                                    icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
                    const uint32_t dest_w_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
                    const uint32_t dest_h_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
                    const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
                    const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
                    ctx.dc->DrawBitmap(
                        qf_bmp,
                        &d2d_rc,
                        1.0f,
                        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                        nullptr);
                } else {
                    const ColorRgba ico_col = is_dark_theme ? qf.icon_color_dark : qf.icon_color_light;
                    if (auto* ico_b = ctx.brushes->GetOrCreateSolidBrush(ico_col)) {
                        ctx.brushes->DrawIconGlyph(ctx.dc, qf.icon_glyph, icon_rc, ico_b, 22.0f);
                    }
                }

                const float txt_x = icon_rc.right + 11.0f;
                const float txt_w = (std::max)(8.0f, rc.right - 12.0f - txt_x);
                const bool has_sub = !qf.subtitle_path.empty();
                const float title_y = has_sub ? (rc.top + 12.0f) : rc.top;
                const float title_h = has_sub ? 20.0f : rc.Height();
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        qf.display_title,
                        TextFormatRole::Body,
                        txt_w,
                        title_h,
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(txt_x, title_y),
                        layout.Get(),
                        ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
                if (has_sub) {
                    if (auto sub_layout = ctx.brushes->GetOrCreateTextLayout(
                            qf.subtitle_path,
                            TextFormatRole::Caption,
                            txt_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(txt_x, rc.top + 34.0f),
                            sub_layout.Get(),
                            ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    }
                }
            }
        }
    }

    // 2. Paint Section Header: "设备和驱动器"
    draw_section_header(
        drives_header_rect_doc_,
        is_en ? L"Devices and drives" : std::wstring(ZhUiC(L"设备和驱动器")),
        drives_.size(),
        drives_section_expanded_,
        hovered_drives_header_);

    if (!drives_section_expanded_) {
        return;
    }

    // 3. Paint Grouped Win11 Drive Capacity Cards
    for (size_t i = 0; i < drives_.size(); ++i) {
        const auto& drv = drives_[i];
        const RectF card_rc = drv.card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
        if (card_rc.IsEmpty() || card_rc.bottom < 0.0f || card_rc.top > local_bounds.Height()) {
            continue;
        }

        const bool is_sel = (selected_index_.has_value() && *selected_index_ == i);
        const bool is_hov = (hovered_index_.has_value() && *hovered_index_ == i);

        const D2D1_RECT_F card_d2d_rc = D2D1::RectF(card_rc.left, card_rc.top, card_rc.right, card_rc.bottom);
        if (ID2D1Brush* bg_brush = resolve_card_fill_brush(is_sel, is_hov)) {
            if (use_rounded_resting_cards || is_sel || is_hov) {
                ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(card_d2d_rc, 9.0f, 9.0f), bg_brush);
            } else {
                ctx.dc->FillRectangle(card_d2d_rc, bg_brush);
            }
        }

        if (is_sel && pane_focused) {
            if (ID2D1Brush* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
                    D2D1::RectF(card_rc.left + 0.5f, card_rc.top + 0.5f, card_rc.right - 0.5f, card_rc.bottom - 0.5f),
                    8.5f,
                    8.5f);
                ctx.dc->DrawRoundedRectangle(stroke_rr, border_brush, 1.5f);
            }
        }

        // Crisp 48x48 DIP Drive Icon (1:1 aligned with IconSizeTier::Medium 48px/96px at 100%/200% DPI)
        const RectF icon_rc = RectF::FromXYWH(
            card_rc.left + 14.0f,
            card_rc.top + (card_rc.Height() - 48.0f) * 0.5f,
            48.0f,
            48.0f);
        ID2D1Bitmap1* icon_bmp = nullptr;
        const bool skip_shell_icon = (!drv.is_namespace_entry && !drv.is_portable_device && drv.is_offline_or_timeout && drv.drive_type == DRIVE_REMOTE);
        const std::wstring icon_req_path = drv.is_namespace_entry
            ? shell_view::ThisPcNamespaceManager::BuildIconRequestPath(drv.namespace_clsid)
            : (drv.is_portable_device
                   ? shell_view::PortableDeviceManager::BuildDeviceIconRequestPath(drv.portable_device_token)
                   : drv.root_path);
        if (icon_pipeline_ && !skip_shell_icon && !icon_req_path.empty()) {
            shell_view::IconExtractionRequest req{};
            req.path_or_aumid = icon_req_path;
            req.item_kind = shell_view::ShellItemKind::Directory;
            req.target_size_px = icon_px;
            req.allow_content_thumbnail = false;
            req.callback_owner_id = reinterpret_cast<uint64_t>(this);
            std::weak_ptr<ui::Widget> weak_self = weak_from_this();
            const auto alive = alive_token_;
            icon_bmp = icon_pipeline_->RequestIconAsync(
                req,
                core::TextureCacheTier::DynamicLru,
                [weak_self, alive](uint64_t, ID2D1Bitmap1*) {
                    if (alive && alive->load(std::memory_order_acquire)) {
                        if (auto locked = weak_self.lock()) {
                            locked->Invalidate();
                        }
                    }
                });
            if (icon_bmp && icon_pipeline_->IsPlaceholderBitmap(icon_bmp)) {
                icon_bmp = nullptr;
            }
        }

        if (icon_bmp) {
            const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
            const D2D1_SIZE_F bmp_sz = icon_bmp->GetSize();
            const bool is_square_bmp = (bmp_px.width == bmp_px.height);
            const RectF draw_rc = is_square_bmp
                                      ? ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi)
                                      : ui::LayoutEngine::FitBitmapRectInSlot(
                                            icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
            const uint32_t dest_w_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
            const uint32_t dest_h_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
            const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
            const float icon_opacity =
                (drv.is_offline_or_timeout && drv.drive_type != DRIVE_CDROM) ? 0.5f : 1.0f;
            ctx.dc->DrawBitmap(
                icon_bmp,
                &d2d_rc,
                icon_opacity,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                nullptr);
        } else {
            const FluentIconGlyph fallback = drv.is_namespace_entry
                ? (drv.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked
                       ? FluentIconGlyph::Folder
                       : FluentIconGlyph::HardDrive)
                : ResolveDriveFallbackGlyph(drv.drive_type, drv.media_kind);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                fallback,
                icon_rc,
                ThemeBrushRole::AccentTextFill,
                40.0f);
        }

        // Fallback BitLocker badge when shell bitmap has not loaded yet
        // (native imageres.dll drive bitmaps already include the official Win11 padlock overlay).
        if (!icon_bmp && drv.bitlocker_state != DriveBitLockerState::Unencrypted) {
            const RectF badge_rc = RectF::FromXYWH(icon_rc.right - 16.0f, icon_rc.bottom - 16.0f, 16.0f, 16.0f);
            if (auto* badge_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.address_well)) {
                ctx.dc->FillEllipse(
                    D2D1::Ellipse(
                        D2D1::Point2F(badge_rc.Center().x, badge_rc.Center().y),
                        9.0f,
                        9.0f),
                    badge_br);
            }
            const ThemeBrushRole lock_role =
                (drv.bitlocker_state == DriveBitLockerState::Unlocked)
                    ? ThemeBrushRole::AccentTextFill
                    : ThemeBrushRole::Warning;
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::Lock,
                badge_rc,
                lock_role,
                11.0f);
        }

        // Right-side content zone
        const float text_left = icon_rc.right + 13.0f;
        const float text_right = drv.is_removable_ejectable
                                     ? (card_rc.right - 36.0f)
                                     : (card_rc.right - 16.0f);
        const float text_w = (std::max)(0.0f, text_right - text_left);

        // Only show the capacity bar when the volume reports valid writable capacity (matches native Win11
        // Explorer: read-only optical drives like CDFS/UDF, empty optical drives, locked BitLocker volumes,
        // portable devices, and offline/unready drives have no capacity bar).
        const bool is_optical_no_bar =
            !drv.is_namespace_entry &&
            !drv.is_portable_device &&
            drv.drive_type == DRIVE_CDROM &&
            (drv.is_read_only_volume || drv.free_bytes == 0);
        const bool show_capacity_bar = drv.capacity_ready && drv.total_bytes > 0 && !is_optical_no_bar;
        const std::wstring optical_fs_label =
            (is_optical_no_bar && drv.capacity_ready && !drv.file_system_name.empty())
                ? drv.file_system_name
                : std::wstring{};
        const bool has_secondary_text = !drv.capacity_text.empty();
        const bool has_optical_two_captions = !show_capacity_bar && has_secondary_text && !optical_fs_label.empty();
        const float title_y = (show_capacity_bar || has_optical_two_captions)
                                  ? (card_rc.top + 13.0f)
                                  : ((has_secondary_text || !optical_fs_label.empty())
                                         ? (card_rc.top + 22.0f)
                                         : (card_rc.top + (card_rc.Height() - 20.0f) * 0.5f));

        // Clean Regular Drive Title: "本地磁盘 (C:)" (suppress underneath InlineRenameController edit box when actively renaming)
        const bool is_renaming_drive =
            !drv.is_namespace_entry &&
            !drv.is_portable_device &&
            rename_controller_.IsRenaming() &&
            _wcsicmp(rename_controller_.GetActiveTarget().full_path_or_id.c_str(), drv.root_path.c_str()) == 0;
        if (!is_renaming_drive && text_w > 4.0f) {
            if (auto title_layout = ctx.brushes->GetOrCreateTextLayout(
                    drv.display_title,
                    TextFormatRole::Body,
                    text_w,
                    20.0f,
                    true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_left, title_y),
                    title_layout.Get(),
                    ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary),
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }

        // Sleek 5 DIP Accent Usage Bar (2.5px pill radius when within Adreno curve budget, else crisp flat bar)
        const float bar_w = (std::max)(0.0f, card_rc.right - 16.0f - text_left);
        if (bar_w > 4.0f) {
            if (show_capacity_bar) {
                const RectF bar_track_rc = RectF::FromXYWH(
                    text_left,
                    card_rc.top + 40.0f,
                    bar_w,
                    5.0f);
                const ColorRgba track_col = is_dark_theme
                    ? ColorRgba{1.0f, 1.0f, 1.0f, 0.13f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.105f};
                if (auto* track_b = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
                    const D2D1_RECT_F track_d2d =
                        D2D1::RectF(bar_track_rc.left, bar_track_rc.top, bar_track_rc.right, bar_track_rc.bottom);
                    if (use_pill_progress_bar) {
                        ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(track_d2d, 2.5f, 2.5f), track_b);
                    } else {
                        ctx.dc->FillRectangle(track_d2d, track_b);
                    }
                }

                if (drv.used_ratio > 0.0f) {
                    const float fill_w = (std::max)(5.0f, bar_track_rc.Width() * drv.used_ratio);
                    const ThemeBrushRole fill_role = drv.is_low_space_danger
                                                         ? ThemeBrushRole::Danger
                                                         : ThemeBrushRole::Accent;
                    if (auto* fill_b = ctx.brushes->GetBrush(fill_role)) {
                        const D2D1_RECT_F fill_d2d = D2D1::RectF(
                            bar_track_rc.left,
                            bar_track_rc.top,
                            (std::min)(bar_track_rc.right, bar_track_rc.left + fill_w),
                            bar_track_rc.bottom);
                        if (use_pill_progress_bar) {
                            ctx.dc->FillRoundedRectangle(D2D1::RoundedRect(fill_d2d, 2.5f, 2.5f), fill_b);
                        } else {
                            ctx.dc->FillRectangle(fill_d2d, fill_b);
                        }
                    }
                }
            }

            // Secondary Label: "XX.X GB 可用，共 XXX GB" (or BitLocker / offline / portable device type)
            if (has_secondary_text) {
                const float secondary_y = show_capacity_bar
                                              ? (card_rc.top + 52.0f)
                                              : (has_optical_two_captions ? (card_rc.top + 36.0f) : (card_rc.top + 44.0f));
                const float secondary_w = show_capacity_bar ? bar_w : text_w;
                if (secondary_w > 4.0f) {
                    if (auto cap_layout = ctx.brushes->GetOrCreateTextLayout(
                            drv.capacity_text,
                            TextFormatRole::Caption,
                            secondary_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_left, secondary_y),
                            cap_layout.Get(),
                            ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    }
                }
            }
            if (!optical_fs_label.empty()) {
                const float fs_y = has_secondary_text ? (card_rc.top + 54.0f) : (card_rc.top + 44.0f);
                if (text_w > 4.0f) {
                    if (auto fs_layout = ctx.brushes->GetOrCreateTextLayout(
                            optical_fs_label,
                            TextFormatRole::Caption,
                            text_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_left, fs_y),
                            fs_layout.Get(),
                            ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary),
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    }
                }
            }
        }

        // Inline Eject Button for Removable / USB Drives
        if (drv.is_removable_ejectable) {
            const RectF ej_rc = drv.eject_btn_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
            const bool ej_hov = (hovered_eject_index_.has_value() && *hovered_eject_index_ == i);
            if (ej_hov) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(ej_rc.left, ej_rc.top, ej_rc.right, ej_rc.bottom),
                        5.0f,
                        5.0f),
                    ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay));
            }
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::Eject,
                ej_rc,
                ej_hov ? ThemeBrushRole::AccentTextFill : ThemeBrushRole::TextSecondary,
                13.0f);
        }
    }
}

void ThisPcDrivesView::OnMouseMove(ui::MouseEvent& event) {
    const PointF doc_pt{event.local_pos_dip.x, event.local_pos_dip.y + scroll_offset_y_dip_};
    const bool folders_hdr_hit =
        !folders_header_rect_doc_.IsEmpty() && folders_header_rect_doc_.Contains(doc_pt);
    const bool drives_hdr_hit =
        !folders_hdr_hit &&
        !drives_header_rect_doc_.IsEmpty() &&
        drives_header_rect_doc_.Contains(doc_pt);

    const auto qf_hit = (folders_hdr_hit || drives_hdr_hit)
                            ? std::nullopt
                            : HitTestQuickFolderIndex(event.local_pos_dip);
    const auto hit = (folders_hdr_hit || drives_hdr_hit || qf_hit.has_value())
                         ? std::nullopt
                         : HitTestCardIndex(event.local_pos_dip);
    std::optional<size_t> ej_hit;
    if (hit.has_value() && HitTestCardEjectButton(*hit, event.local_pos_dip)) {
        ej_hit = *hit;
    }

    if (folders_hdr_hit != hovered_folders_header_ ||
        drives_hdr_hit != hovered_drives_header_ ||
        qf_hit != hovered_quick_folder_index_ ||
        hit != hovered_index_ ||
        ej_hit != hovered_eject_index_) {
        hovered_folders_header_ = folders_hdr_hit;
        hovered_drives_header_ = drives_hdr_hit;
        hovered_quick_folder_index_ = qf_hit;
        hovered_index_ = hit;
        hovered_eject_index_ = ej_hit;
        if (ej_hit.has_value()) {
            SetTooltipText(TrZhEnC(L"弹出", L"Eject"));
        } else if (qf_hit.has_value() && *qf_hit < quick_folders_.size()) {
            const auto& qf = quick_folders_[*qf_hit];
            const std::wstring& full_path =
                (!qf.icon_path.empty() && !StartsWithIgnoreCase(qf.icon_path, L"shell:"))
                    ? qf.icon_path
                    : qf.target_path;
            if (!full_path.empty() && !StartsWithIgnoreCase(full_path, L"shell:")) {
                SetTooltipText(qf.display_title + L"\n" + full_path);
            } else {
                SetTooltipText(qf.display_title);
            }
        } else {
            SetTooltipText(L"");
        }
        Invalidate();
    }
}

void ThisPcDrivesView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_folders_header_ ||
        hovered_drives_header_ ||
        hovered_quick_folder_index_.has_value() ||
        hovered_index_.has_value() ||
        hovered_eject_index_.has_value()) {
        hovered_folders_header_ = false;
        hovered_drives_header_ = false;
        hovered_quick_folder_index_.reset();
        hovered_index_.reset();
        hovered_eject_index_.reset();
        SetTooltipText(L"");
        Invalidate();
    }
}

void ThisPcDrivesView::OnMouseDown(ui::MouseEvent& event) {
    RequestFocus();
    const PointF doc_pt{event.local_pos_dip.x, event.local_pos_dip.y + scroll_offset_y_dip_};

    if (event.button == ui::MouseButton::Left) {
        if (!folders_header_rect_doc_.IsEmpty() && folders_header_rect_doc_.Contains(doc_pt)) {
            folders_section_expanded_ = !folders_section_expanded_;
            if (!folders_section_expanded_ && selected_quick_folder_index_.has_value()) {
                selected_quick_folder_index_.reset();
                NotifySelectionSummary();
            }
            LayoutDriveCards();
            Invalidate();
            event.handled = true;
            return;
        }
        if (!drives_header_rect_doc_.IsEmpty() && drives_header_rect_doc_.Contains(doc_pt)) {
            drives_section_expanded_ = !drives_section_expanded_;
            if (!drives_section_expanded_ && selected_index_.has_value()) {
                selected_index_.reset();
                NotifySelectionSummary();
            }
            LayoutDriveCards();
            Invalidate();
            event.handled = true;
            return;
        }
    } else if (event.button == ui::MouseButton::Right) {
        if (!folders_header_rect_doc_.IsEmpty() && folders_header_rect_doc_.Contains(doc_pt)) {
            RequestFocus();
            right_pressed_ = true;
            right_pressed_folders_header_ = true;
            right_pressed_quick_folder_index_.reset();
            right_pressed_card_index_.reset();
            CaptureMouse();
            event.handled = true;
            return;
        }
    }

    const auto qf_hit = HitTestQuickFolderIndex(event.local_pos_dip);
    if (qf_hit.has_value()) {
        if (event.button == ui::MouseButton::Left) {
            if (selected_quick_folder_index_ != qf_hit || selected_index_.has_value()) {
                selected_quick_folder_index_ = qf_hit;
                selected_index_.reset();
                NotifySelectionSummary();
                Invalidate();
            }
            event.handled = true;
            return;
        }
        if (event.button == ui::MouseButton::Middle) {
            selected_quick_folder_index_ = qf_hit;
            selected_index_.reset();
            NotifySelectionSummary();
            if (on_navigate_drive_) {
                on_navigate_drive_(
                    quick_folders_[*qf_hit].target_path,
                    SidebarOpenDisposition::NewBackgroundTab);
            }
            event.handled = true;
            return;
        }
        if (event.button == ui::MouseButton::Right) {
            RequestFocus();
            right_pressed_ = true;
            right_pressed_folders_header_ = false;
            right_pressed_quick_folder_index_ = qf_hit;
            right_pressed_card_index_.reset();
            CaptureMouse();
            event.handled = true;
            return;
        }
    }

    const auto hit = HitTestCardIndex(event.local_pos_dip);

    if (event.button == ui::MouseButton::Left) {
        if (hit.has_value() && HitTestCardEjectButton(*hit, event.local_pos_dip)) {
            EjectDriveSafelyAsync(drives_[*hit].drive_letter);
            event.handled = true;
            return;
        }
        if (selected_index_ != hit || selected_quick_folder_index_.has_value()) {
            selected_index_ = hit;
            selected_quick_folder_index_.reset();
            NotifySelectionSummary();
            Invalidate();
        }
        event.handled = true;
    } else if (event.button == ui::MouseButton::Middle && hit.has_value()) {
        selected_index_ = hit;
        selected_quick_folder_index_.reset();
        NotifySelectionSummary();
        ActivateDriveAtIndex(*hit, SidebarOpenDisposition::NewBackgroundTab);
        event.handled = true;
    } else if (event.button == ui::MouseButton::Right) {
        RequestFocus();
        right_pressed_ = true;
        right_pressed_folders_header_ = false;
        right_pressed_quick_folder_index_.reset();
        right_pressed_card_index_ = hit;
        CaptureMouse();
        event.handled = true;
    }
}

void ThisPcDrivesView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button == ui::MouseButton::Right) {
        const bool was_right_pressed = right_pressed_;
        const bool was_right_folders_header = right_pressed_folders_header_;
        const auto down_qf = right_pressed_quick_folder_index_;
        const auto down_card = right_pressed_card_index_;
        right_pressed_ = false;
        right_pressed_folders_header_ = false;
        right_pressed_quick_folder_index_.reset();
        right_pressed_card_index_.reset();
        if (!was_right_pressed) {
            return;
        }
        ReleaseMouseCapture();
        if (!ContainsLocalPoint(event.local_pos_dip)) {
            event.handled = true;
            return;
        }

        POINT pt{
            static_cast<LONG>(event.window_pos_dip.x),
            static_cast<LONG>(event.window_pos_dip.y)};
        if (GetHost() && GetHost()->GetHwnd()) {
            const uint32_t dpi = GetHost()->GetDpi();
            pt.x = DipToPhysical(event.window_pos_dip.x, dpi);
            pt.y = DipToPhysical(event.window_pos_dip.y, dpi);
            ::ClientToScreen(GetHost()->GetHwnd(), &pt);
        }

        const PointF doc_pt{event.local_pos_dip.x, event.local_pos_dip.y + scroll_offset_y_dip_};
        const bool on_folders_header =
            !folders_header_rect_doc_.IsEmpty() && folders_header_rect_doc_.Contains(doc_pt);
        const auto qf_hit = HitTestQuickFolderIndex(event.local_pos_dip);
        const auto hit = HitTestCardIndex(event.local_pos_dip);
        if (was_right_folders_header && on_folders_header) {
            ShowQuickAccessHeaderContextMenu(PointI{pt.x, pt.y});
        } else if (qf_hit.has_value() && qf_hit == down_qf && *qf_hit < quick_folders_.size()) {
            selected_quick_folder_index_ = qf_hit;
            selected_index_.reset();
            NotifySelectionSummary();
            Invalidate();
            ShowQuickFolderContextMenu(*qf_hit, PointI{pt.x, pt.y}, nullptr);
        } else if (hit.has_value() && hit == down_card && *hit < drives_.size()) {
            selected_index_ = hit;
            selected_quick_folder_index_.reset();
            NotifySelectionSummary();
            Invalidate();
            ShowDriveContextMenu(*hit, PointI{pt.x, pt.y}, nullptr);
        } else if (!was_right_folders_header && !on_folders_header &&
                   !qf_hit.has_value() && !down_qf.has_value() &&
                   !hit.has_value() && !down_card.has_value()) {
            if (selected_index_.has_value() || selected_quick_folder_index_.has_value()) {
                selected_index_.reset();
                selected_quick_folder_index_.reset();
                NotifySelectionSummary();
                Invalidate();
            }
            ShowBackgroundContextMenu(PointI{pt.x, pt.y}, nullptr);
        }
        event.handled = true;
    }
}

void ThisPcDrivesView::OnMouseCaptureLost() {
    right_pressed_ = false;
    right_pressed_folders_header_ = false;
    right_pressed_quick_folder_index_.reset();
    right_pressed_card_index_.reset();
}

void ThisPcDrivesView::OnMouseDoubleClick(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left) {
        return;
    }

    SidebarOpenDisposition disp = SidebarOpenDisposition::CurrentTab;
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
        disp = SidebarOpenDisposition::NewBackgroundTab;
    } else if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift)) {
        disp = SidebarOpenDisposition::NewWindow;
    }

    const auto qf_hit = HitTestQuickFolderIndex(event.local_pos_dip);
    if (qf_hit.has_value() && *qf_hit < quick_folders_.size()) {
        if (on_navigate_drive_) {
            on_navigate_drive_(quick_folders_[*qf_hit].target_path, disp);
        }
        event.handled = true;
        return;
    }

    const auto hit = HitTestCardIndex(event.local_pos_dip);
    if (!hit.has_value()) {
        return;
    }
    if (HitTestCardEjectButton(*hit, event.local_pos_dip)) {
        return;
    }

    ActivateDriveAtIndex(*hit, disp);
    event.handled = true;
}

void ThisPcDrivesView::OnMouseWheel(ui::MouseEvent& event) {
    if (!v_scrollbar_ || !v_scrollbar_->IsScrollable()) {
        return;
    }
    if (rename_controller_.IsRenaming()) {
        rename_controller_.CommitCurrentRename();
        if (rename_controller_.IsRenaming()) {
            event.handled = true;
            return;
        }
    }
    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
        32.0f, GetLocalBounds().Height());
    smooth_scroll_.HandleWheel(
        this,
        scroll_offset_y_dip_,
        v_scrollbar_->GetMaxScrollOffset(),
        event.wheel_delta,
        notch_dist,
        [this](float new_y) {
            if (std::abs(new_y - scroll_offset_y_dip_) > 0.05f) {
                scroll_offset_y_dip_ = new_y;
                if (v_scrollbar_) {
                    v_scrollbar_->SetScrollOffset(scroll_offset_y_dip_);
                }
                Invalidate();
            }
        },
        event.raw_wheel_delta);
    event.handled = true;
}

void ThisPcDrivesView::EnsureSelectionVisible() {
    RectF target_doc_rc{};
    if (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
        *selected_quick_folder_index_ < quick_folders_.size()) {
        target_doc_rc = quick_folders_[*selected_quick_folder_index_].card_rect_local;
    } else if (drives_section_expanded_ && selected_index_.has_value() &&
               *selected_index_ < drives_.size()) {
        target_doc_rc = drives_[*selected_index_].card_rect_local;
    } else {
        return;
    }
    const RectF local = GetLocalBounds();
    if (local.Height() <= 1.0f || target_doc_rc.IsEmpty()) {
        return;
    }
    float target_scroll = scroll_offset_y_dip_;
    if (target_doc_rc.top < scroll_offset_y_dip_ + 12.0f) {
        target_scroll = (std::max)(0.0f, target_doc_rc.top - 12.0f);
    } else if (target_doc_rc.bottom > scroll_offset_y_dip_ + local.Height() - 12.0f) {
        target_scroll = target_doc_rc.bottom - local.Height() + 12.0f;
    }
    const float max_scroll = v_scrollbar_ ? v_scrollbar_->GetMaxScrollOffset() : (std::max)(0.0f, total_content_height_dip_ - local.Height());
    target_scroll = std::clamp(target_scroll, 0.0f, max_scroll);
    if (std::abs(target_scroll - scroll_offset_y_dip_) > 0.05f) {
        scroll_offset_y_dip_ = target_scroll;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_dip_);
        if (v_scrollbar_) {
            v_scrollbar_->SetScrollOffset(scroll_offset_y_dip_);
        }
    }
}

void ThisPcDrivesView::OnFocusGained() {
    const bool has_visible_sel =
        (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
         *selected_quick_folder_index_ < quick_folders_.size()) ||
        (drives_section_expanded_ && selected_index_.has_value() &&
         *selected_index_ < drives_.size());
    if (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() && !has_visible_sel) {
        selected_quick_folder_index_.reset();
        selected_index_.reset();
        if (HasExpandedQuickFolders()) {
            selected_quick_folder_index_ = 0;
        } else if (drives_section_expanded_ && !drives_.empty()) {
            selected_index_ = 0;
        }
        EnsureSelectionVisible();
        NotifySelectionSummary();
    }
    Invalidate();
}

void ThisPcDrivesView::OnFocusLost() {
    type_ahead_buf_.clear();
    Invalidate();
}

void ThisPcDrivesView::OnChar(ui::CharEvent& event) {
    if (rename_controller_.IsRenaming()) {
        return;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return;
    }
    const wchar_t ch = event.ch;
    if (ch < 0x20 || (ch == L' ' && type_ahead_buf_.empty())) {
        return;
    }

    const size_t qf_count = HasExpandedQuickFolders() ? quick_folders_.size() : 0;
    const size_t drv_count = drives_section_expanded_ ? drives_.size() : 0;
    const size_t total = qf_count + drv_count;
    if (total == 0) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms - type_ahead_last_tick_ms_ > 700ULL) {
        type_ahead_buf_.clear();
    }
    type_ahead_last_tick_ms_ = now_ms;

    const wchar_t low_ch = static_cast<wchar_t>(::towlower(ch));
    const bool single_repeat = (type_ahead_buf_.size() == 1 && type_ahead_buf_[0] == low_ch);
    if (!single_repeat) {
        type_ahead_buf_.push_back(low_ch);
    }

    size_t cur = 0;
    if (selected_quick_folder_index_.has_value() && *selected_quick_folder_index_ < qf_count) {
        cur = *selected_quick_folder_index_;
    } else if (selected_index_.has_value() && *selected_index_ < drv_count) {
        cur = qf_count + *selected_index_;
    }
    const size_t start = single_repeat ? ((cur + 1) % total) : cur;

    auto starts_with_ci = [](std::wstring_view text, const std::wstring& prefix) -> bool {
        if (text.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (static_cast<wchar_t>(::towlower(text[i])) != prefix[i]) {
                return false;
            }
        }
        return true;
    };

    for (size_t offset = 0; offset < total; ++offset) {
        const size_t idx = (start + offset) % total;
        bool matched = false;
        if (idx < qf_count) {
            const auto& qf = quick_folders_[idx];
            matched = starts_with_ci(qf.display_title, type_ahead_buf_);
        } else {
            const auto& drv = drives_[idx - qf_count];
            const wchar_t letter_str[2] = {drv.drive_letter, L'\0'};
            matched = starts_with_ci(drv.display_title, type_ahead_buf_) ||
                      starts_with_ci(std::wstring_view(letter_str, 1), type_ahead_buf_);
        }
        if (matched) {
            if (auto* h = GetHost()) {
                h->SetFocusFromKeyboard(true);
            }
            if (idx < qf_count) {
                selected_quick_folder_index_ = idx;
                selected_index_.reset();
            } else {
                selected_quick_folder_index_.reset();
                selected_index_ = idx - qf_count;
            }
            EnsureSelectionVisible();
            NotifySelectionSummary();
            Invalidate();
            event.handled = true;
            return;
        }
    }
}

void ThisPcDrivesView::OnKeyDown(ui::KeyEvent& event) {
    if (rename_controller_.IsRenaming() && rename_controller_.HandleKeyDown(event)) {
        return;
    }

    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    if (event.virtual_key == VK_F5) {
        RefreshDrivesAsync();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_RETURN && alt && !ctrl && !shift) {
        OpenPropertiesForSelectionOrThisPc();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift && !ctrl && !alt)) {
        if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
            const uint32_t dpi = GetHost()->GetDpi();
            PointF target_win_pt = LocalToWindow(PointF{24.0f, 24.0f});
            const bool valid_qf =
                HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
                *selected_quick_folder_index_ < quick_folders_.size();
            const bool valid_drv =
                drives_section_expanded_ && selected_index_.has_value() &&
                *selected_index_ < drives_.size();
            if (valid_qf) {
                const RectF card_local = quick_folders_[*selected_quick_folder_index_].card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
                target_win_pt = LocalToWindow(PointF{card_local.left + 36.0f, card_local.top + 36.0f});
            } else if (valid_drv) {
                const RectF card_local = drives_[*selected_index_].card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
                target_win_pt = LocalToWindow(PointF{card_local.left + 36.0f, card_local.top + 36.0f});
            }
            POINT pt{DipToPhysical(target_win_pt.x, dpi), DipToPhysical(target_win_pt.y, dpi)};
            ::ClientToScreen(GetHost()->GetHwnd(), &pt);
            if (valid_qf) {
                ShowQuickFolderContextMenu(*selected_quick_folder_index_, PointI{pt.x, pt.y}, nullptr);
            } else if (valid_drv) {
                ShowDriveContextMenu(*selected_index_, PointI{pt.x, pt.y}, nullptr);
            } else {
                ShowBackgroundContextMenu(PointI{pt.x, pt.y}, nullptr);
            }
            event.handled = true;
        }
        return;
    }

    const size_t qf_count = HasExpandedQuickFolders() ? quick_folders_.size() : 0;
    const size_t drv_count = drives_section_expanded_ ? drives_.size() : 0;
    const size_t total_count = qf_count + drv_count;
    if (total_count == 0) {
        return;
    }

    if (event.virtual_key == VK_F2 && drives_section_expanded_ && selected_index_.has_value() &&
        *selected_index_ < drives_.size()) {
        if (BeginInlineRenameDrive(*selected_index_)) {
            event.handled = true;
        }
        return;
    }

    if (ctrl && !alt && !shift && event.virtual_key == 'V') {
        if (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
            *selected_quick_folder_index_ < quick_folders_.size()) {
            std::wstring raw_qa_path = quick_folders_[*selected_quick_folder_index_].target_path;
            if (pinned_mgr_ != nullptr && !raw_qa_path.empty()) {
                raw_qa_path = pinned_mgr_->ResolveQuickAccessTargetForOpen(raw_qa_path);
            }
            const std::wstring target_dir = NavigationSidebarView::ResolveEffectiveQuickAccessFolderPath(
                raw_qa_path, desktop_model_);
            if (!target_dir.empty() && file_op_engine_ != nullptr &&
                shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
                const HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)file_op_engine_->PasteFilesFromClipboardAsync(target_dir, valid_owner);
                event.handled = true;
            }
            return;
        }
        if (drives_section_expanded_ && selected_index_.has_value() && *selected_index_ < drives_.size()) {
            const auto& drv = drives_[*selected_index_];
            const bool can_paste_here = drv.is_portable_device
                ? false
                : (drv.is_namespace_entry
                    ? (drv.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked &&
                       !drv.root_path.empty())
                    : (drv.bitlocker_state != DriveBitLockerState::Locked &&
                       !drv.is_offline_or_timeout &&
                       !drv.is_read_only_volume &&
                       drv.drive_type != DRIVE_CDROM));
            if (can_paste_here && file_op_engine_ != nullptr &&
                shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
                const HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                std::weak_ptr<ui::Widget> weak_self = weak_from_this();
                (void)file_op_engine_->PasteFilesFromClipboardAsync(
                    drv.root_path,
                    valid_owner,
                    [weak_self](Result<shell_view::FileOperationOutcome> res) {
                        if (res.IsOk()) {
                            if (auto locked = weak_self.lock()) {
                                static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                            }
                        }
                    });
                event.handled = true;
            }
            return;
        }
    }

    if (event.virtual_key == VK_RETURN && !alt) {
        const SidebarOpenDisposition disp =
            ctrl ? SidebarOpenDisposition::NewBackgroundTab
                 : (shift ? SidebarOpenDisposition::NewWindow : SidebarOpenDisposition::CurrentTab);
        if (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
            *selected_quick_folder_index_ < quick_folders_.size()) {
            if (on_navigate_drive_) {
                on_navigate_drive_(quick_folders_[*selected_quick_folder_index_].target_path, disp);
            }
            event.handled = true;
            return;
        }
        if (drives_section_expanded_ && selected_index_.has_value() && *selected_index_ < drives_.size()) {
            ActivateDriveAtIndex(*selected_index_, disp);
            event.handled = true;
            return;
        }
    }

    if (!alt && !ctrl &&
        (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
         event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
         event.virtual_key == VK_HOME || event.virtual_key == VK_END ||
         event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT)) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }

        auto measure_cols = [](const auto& vec) -> size_t {
            if (vec.empty()) return 1;
            const float row0_top = vec[0].card_rect_local.top;
            size_t cols = 0;
            for (const auto& item : vec) {
                if (std::abs(item.card_rect_local.top - row0_top) < 2.0f) {
                    ++cols;
                } else {
                    break;
                }
            }
            return (std::max)(size_t{1}, cols);
        };

        const size_t qf_cols = (qf_count > 0) ? measure_cols(quick_folders_) : 1;
        const size_t drv_cols = (drv_count > 0) ? measure_cols(drives_) : 1;

        const bool in_qf = (selected_quick_folder_index_.has_value() && *selected_quick_folder_index_ < qf_count);
        const bool in_drv = (selected_index_.has_value() && *selected_index_ < drv_count);

        auto select_qf = [&](size_t idx) {
            selected_quick_folder_index_ = (std::min)(idx, qf_count - 1);
            selected_index_.reset();
        };
        auto select_drv = [&](size_t idx) {
            selected_quick_folder_index_.reset();
            selected_index_ = (std::min)(idx, drv_count - 1);
        };
        auto select_linear = [&](size_t linear_idx) {
            if (linear_idx < qf_count) {
                select_qf(linear_idx);
            } else {
                select_drv(linear_idx - qf_count);
            }
        };

        if (!in_qf && !in_drv) {
            select_linear(event.virtual_key == VK_END ? (total_count - 1) : 0);
        } else if (event.virtual_key == VK_HOME) {
            select_linear(0);
        } else if (event.virtual_key == VK_END) {
            select_linear(total_count - 1);
        } else if (event.virtual_key == VK_LEFT) {
            const size_t cur = in_qf ? *selected_quick_folder_index_ : (qf_count + *selected_index_);
            select_linear((cur > 0) ? (cur - 1) : 0);
        } else if (event.virtual_key == VK_RIGHT) {
            const size_t cur = in_qf ? *selected_quick_folder_index_ : (qf_count + *selected_index_);
            select_linear((cur + 1 < total_count) ? (cur + 1) : (total_count - 1));
        } else if (event.virtual_key == VK_UP || event.virtual_key == VK_PRIOR) {
            const size_t rows_jump = (event.virtual_key == VK_PRIOR) ? 3 : 1;
            if (in_qf) {
                const size_t cur = *selected_quick_folder_index_;
                const size_t step = qf_cols * rows_jump;
                select_qf((cur >= step) ? (cur - step) : (cur % qf_cols));
            } else {
                const size_t cur = *selected_index_;
                const size_t step = drv_cols * rows_jump;
                if (cur >= step) {
                    select_drv(cur - step);
                } else if (qf_count > 0) {
                    const size_t col = cur % drv_cols;
                    const size_t last_qf_row = (qf_count - 1) / qf_cols;
                    const size_t target_qf = (std::min)(qf_count - 1, last_qf_row * qf_cols + (std::min)(col, qf_cols - 1));
                    select_qf(target_qf);
                } else {
                    select_drv(0);
                }
            }
        } else if (event.virtual_key == VK_DOWN || event.virtual_key == VK_NEXT) {
            const size_t rows_jump = (event.virtual_key == VK_NEXT) ? 3 : 1;
            if (in_qf) {
                const size_t cur = *selected_quick_folder_index_;
                const size_t step = qf_cols * rows_jump;
                if (cur + step < qf_count) {
                    select_qf(cur + step);
                } else if (drv_count > 0) {
                    const size_t col = cur % qf_cols;
                    select_drv((std::min)(drv_count - 1, (std::min)(col, drv_cols - 1)));
                } else {
                    select_qf(qf_count - 1);
                }
            } else {
                const size_t cur = *selected_index_;
                const size_t step = drv_cols * rows_jump;
                select_drv((cur + step < drv_count) ? (cur + step) : (drv_count - 1));
            }
        }

        EnsureSelectionVisible();
        NotifySelectionSummary();
        Invalidate();
        event.handled = true;
    }
}

void ThisPcDrivesView::ActivateDriveAtIndex(size_t index, SidebarOpenDisposition disposition) {
    if (index >= drives_.size()) {
        return;
    }
    const auto& drv = drives_[index];
    if (drv.is_namespace_entry) {
        if (drv.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            shell_view::ThisPcNamespaceManager::LaunchCommandAsync(
                drv.open_exe_path,
                drv.open_arguments);
        } else if (!drv.root_path.empty() && on_navigate_drive_) {
            on_navigate_drive_(drv.root_path, disposition);
        }
        return;
    }
    if (drv.bitlocker_state == DriveBitLockerState::Locked) {
        LaunchBitLockerUnlockUi(drv.drive_letter);
        return;
    }
    if (on_navigate_drive_) {
        on_navigate_drive_(drv.root_path, disposition);
    }
}

bool ThisPcDrivesView::BeginInlineRenameDrive(size_t index) {
    if (index >= drives_.size() || !file_op_engine_) {
        return false;
    }
    const auto& drv = drives_[index];
    if (!IsDriveTileRenameable(drv)) {
        return false;
    }

    const RectF card_rc = drv.card_rect_local.Offset(0.0f, -scroll_offset_y_dip_);
    const float edit_right = drv.is_removable_ejectable
                                 ? (card_rc.right - 36.0f)
                                 : (card_rc.right - 12.0f);
    const float edit_left = (std::min)(
        card_rc.left + 75.0f,
        (std::max)(card_rc.left + 12.0f, edit_right - 48.0f));
    const float edit_w = (std::max)(32.0f, edit_right - edit_left);

    shell_view::InlineRenameTarget target{};
    target.full_path_or_id = drv.root_path;
    target.raw_file_name = drv.volume_label;
    target.edit_bounds_dip = RectF::FromXYWH(
        edit_left,
        card_rc.top + 10.0f,
        edit_w,
        26.0f);
    target.is_directory = true;
    target.is_volume_label = true;
    return rename_controller_.BeginRename(target, this);
}

void ThisPcDrivesView::LaunchBitLockerUnlockUi(wchar_t drive_letter) {
    // Double-clicking a locked BitLocker volume opens the native unlock UI
    const std::wstring drive_arg = {drive_letter, L':'};
    os::LaunchRequest req{};
    req.target = L"bdeunlock.exe";
    req.arguments = drive_arg;
    req.kind = os::LaunchTargetKind::Win32App;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void ThisPcDrivesView::ShowQuickFolderContextMenu(
    size_t index,
    PointI screen_pt,
    const ui::PopupMenuPlacement* custom_placement) {
    if (index >= quick_folders_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const auto& qf = quick_folders_[index];
    const HWND hwnd = GetHost()->GetHwnd();
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    NavigationSidebarView::QuickAccessContextMenuParams params{};
    params.target_path = qf.target_path;
    params.display_name = qf.display_title;
    params.icon_glyph = qf.icon_glyph;
    params.owner_hwnd = hwnd;
    params.pinned_mgr = pinned_mgr_;
    params.desktop_model = desktop_model_;
    params.file_op_engine = file_op_engine_;
    params.thread_pool = thread_pool_;
    params.render_engine =
        (GetHost() != nullptr && GetHost()->GetRenderEngine() != nullptr)
            ? GetHost()->GetRenderEngine()
            : (context_menu_host_ != nullptr ? context_menu_host_->GetRenderEngine() : nullptr);
    params.on_navigate = [weak_self](const std::wstring& path, SidebarOpenDisposition disp) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<ThisPcDrivesView*>(locked.get());
            if (self->on_navigate_drive_) {
                self->on_navigate_drive_(path, disp);
            }
        }
    };
    params.on_after_unpin = [weak_self]() {
        if (auto locked = weak_self.lock()) {
            static_cast<ThisPcDrivesView*>(locked.get())->RefreshQuickFolders();
        }
    };

    auto items = NavigationSidebarView::BuildQuickAccessFolderContextMenuItems(params);
    if (custom_placement != nullptr) {
        (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
    } else {
        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
    }
}

void ThisPcDrivesView::ShowQuickAccessHeaderContextMenu(PointI screen_pt) {
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const HWND hwnd = GetHost()->GetHwnd();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    std::vector<ui::PopupMenuItem> items;
    {
        ui::PopupMenuItem exp_it{};
        exp_it.label = folders_section_expanded_
                           ? (is_en ? L"Collapse" : ZhUiC(L"折叠"))
                           : (is_en ? L"Expand" : ZhUiC(L"展开"));
        exp_it.icon = folders_section_expanded_
                          ? core::FluentIconGlyph::ChevronDown
                          : core::FluentIconGlyph::ChevronRight;
        exp_it.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                self->folders_section_expanded_ = !self->folders_section_expanded_;
                if (!self->folders_section_expanded_ && self->selected_quick_folder_index_.has_value()) {
                    self->selected_quick_folder_index_.reset();
                    self->NotifySelectionSummary();
                }
                self->LayoutDriveCards();
                self->Invalidate();
            }
        };
        items.push_back(std::move(exp_it));
    }
    {
        ui::PopupMenuItem hide_it{};
        hide_it.label = is_en ? L"Hide Quick access folders" : ZhUiC(L"隐藏快速访问文件夹");
        hide_it.icon = core::FluentIconGlyph::RedEye;
        hide_it.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                if (self->on_toggle_quick_access_section_) {
                    self->on_toggle_quick_access_section_(false);
                } else {
                    self->SetShowQuickAccessSection(false);
                }
            }
        };
        items.push_back(std::move(hide_it));
    }

    (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
}

void ThisPcDrivesView::ShowDriveContextMenu(
    size_t index,
    PointI screen_pt,
    const ui::PopupMenuPlacement* custom_placement) {
    if (index >= drives_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const HWND hwnd = GetHost()->GetHwnd();
    const DriveTileEntry drv = drives_[index];
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    shell_view::PinnedItemsManager* pinned_mgr =
        context_menu_host_ ? context_menu_host_->GetPinnedManager() : nullptr;
    shell_view::FileOperationEngine* file_op = file_op_engine_;
    core::ThreadPool* thread_pool = thread_pool_;

    if (drv.is_portable_device) {
        std::vector<ui::PopupMenuItem> wpd_items;
        {
            ui::PopupMenuItem open_it{};
            open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_it.shortcut_hint = L"Enter";
            open_it.icon = core::FluentIconGlyph::Folder;
            open_it.on_invoke = [weak_self, root = drv.root_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (self->on_navigate_drive_ && !root.empty()) {
                        self->on_navigate_drive_(root, SidebarOpenDisposition::CurrentTab);
                    }
                }
            };
            wpd_items.push_back(std::move(open_it));
        }
        {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [weak_self, root = drv.root_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (self->on_navigate_drive_ && !root.empty()) {
                        self->on_navigate_drive_(root, SidebarOpenDisposition::NewForegroundTab);
                    }
                }
            };
            wpd_items.push_back(std::move(open_tab));
        }
        {
            ui::PopupMenuItem open_win{};
            open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
            open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
            open_win.on_invoke = [weak_self, root = drv.root_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (self->on_navigate_drive_ && !root.empty()) {
                        self->on_navigate_drive_(root, SidebarOpenDisposition::NewWindow);
                    }
                }
            };
            wpd_items.push_back(std::move(open_win));
        }
        wpd_items.push_back(ui::PopupMenuItem::Separator());
        {
            ui::PopupMenuItem ref_it{};
            ref_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
            ref_it.icon = core::FluentIconGlyph::Refresh;
            ref_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                }
            };
            wpd_items.push_back(std::move(ref_it));
        }

        if (custom_placement != nullptr) {
            ui::PopupMenuPlacement place = *custom_placement;
            place.min_width_dip = (std::max)(place.min_width_dip, 210.0f);
            (void)popup.ShowWithPlacement(hwnd, place, std::move(wpd_items));
        } else {
            (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(wpd_items));
        }
        return;
    }

    if (drv.is_namespace_entry) {
        std::vector<ui::PopupMenuItem> ns_items;
        if (drv.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            {
                ui::PopupMenuItem open_it{};
                open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
                open_it.shortcut_hint = L"Enter";
                open_it.icon = core::FluentIconGlyph::OpenInNewWindow;
                open_it.on_invoke = [exe = drv.open_exe_path, args = drv.open_arguments]() {
                    shell_view::ThisPcNamespaceManager::LaunchCommandAsync(exe, args);
                };
                ns_items.push_back(std::move(open_it));
            }
            if (state_store_ != nullptr && !drv.namespace_clsid.empty()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem hide_it{};
                hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
                hide_it.icon = core::FluentIconGlyph::Hide;
                hide_it.on_invoke = [weak_self, store = state_store_, clsid = drv.namespace_clsid,
                                     on_changed = on_this_pc_drive_visibility_changed_]() {
                    store->SetThisPcNamespaceVisibility(clsid, false);
                    if (on_changed) {
                        on_changed();
                    } else if (auto locked = weak_self.lock()) {
                        static_cast<ThisPcDrivesView*>(locked.get())->RefreshNamespaceEntriesFromCache();
                    }
                };
                ns_items.push_back(std::move(hide_it));
            }
        } else {
            // FolderBacked MyComputer\NameSpace entry
            {
                ui::PopupMenuItem open_it{};
                open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
                open_it.shortcut_hint = L"Enter";
                open_it.icon = core::FluentIconGlyph::Folder;
                open_it.on_invoke = [weak_self, root = drv.root_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                        if (self->on_navigate_drive_ && !root.empty()) {
                            self->on_navigate_drive_(root, SidebarOpenDisposition::CurrentTab);
                        }
                    }
                };
                ns_items.push_back(std::move(open_it));
            }
            {
                ui::PopupMenuItem open_tab{};
                open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
                open_tab.icon = core::FluentIconGlyph::Add;
                open_tab.on_invoke = [weak_self, root = drv.root_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                        if (self->on_navigate_drive_ && !root.empty()) {
                            self->on_navigate_drive_(root, SidebarOpenDisposition::NewForegroundTab);
                        }
                    }
                };
                ns_items.push_back(std::move(open_tab));
            }
            {
                ui::PopupMenuItem open_win{};
                open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
                open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
                open_win.on_invoke = [weak_self, root = drv.root_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                        if (self->on_navigate_drive_ && !root.empty()) {
                            self->on_navigate_drive_(root, SidebarOpenDisposition::NewWindow);
                        }
                    }
                };
                ns_items.push_back(std::move(open_win));
            }

            ns_items.push_back(ui::PopupMenuItem::Separator());

            if (pinned_mgr != nullptr && !drv.root_path.empty()) {
                const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, drv.root_path);
                ui::PopupMenuItem qa_it{};
                qa_it.label = in_qa ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                                    : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
                qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
                qa_it.on_invoke = [pinned_mgr, root = drv.root_path, title = drv.display_title]() {
                    (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, root, title);
                };
                ns_items.push_back(std::move(qa_it));
            }

            if (state_store_ != nullptr && !drv.namespace_clsid.empty()) {
                ui::PopupMenuItem hide_it{};
                hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
                hide_it.icon = core::FluentIconGlyph::Hide;
                hide_it.on_invoke = [weak_self, store = state_store_, clsid = drv.namespace_clsid,
                                     on_changed = on_this_pc_drive_visibility_changed_]() {
                    store->SetThisPcNamespaceVisibility(clsid, false);
                    if (on_changed) {
                        on_changed();
                    } else if (auto locked = weak_self.lock()) {
                        static_cast<ThisPcDrivesView*>(locked.get())->RefreshNamespaceEntriesFromCache();
                    }
                };
                ns_items.push_back(std::move(hide_it));
            }

            if (!drv.root_path.empty()) {
                {
                    ui::PopupMenuItem term_it{};
                    term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
                    term_it.icon = core::FluentIconGlyph::Terminal;
                    term_it.on_invoke = [root = drv.root_path]() {
                        shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(root);
                    };
                    ns_items.push_back(std::move(term_it));
                }
                {
                    ui::PopupMenuItem copy_path{};
                    copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
                    copy_path.shortcut_hint = L"Ctrl+Shift+C";
                    copy_path.icon = core::FluentIconGlyph::ClipboardList;
                    copy_path.on_invoke = [root = drv.root_path, hwnd]() {
                        const std::array<std::wstring, 1> single{root};
                        const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                        (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, valid_owner);
                    };
                    ns_items.push_back(std::move(copy_path));
                }
            }

            if (!drv.root_path.empty() && file_op != nullptr &&
                shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem paste_it{};
                paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
                paste_it.shortcut_hint = L"Ctrl+V";
                paste_it.icon = core::FluentIconGlyph::Paste;
                paste_it.on_invoke = [file_op, root = drv.root_path, hwnd]() {
                    const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                    (void)file_op->PasteFilesFromClipboardAsync(root, valid_owner);
                };
                ns_items.push_back(std::move(paste_it));
            }

            if (!drv.root_path.empty()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem prop_it{};
                prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
                prop_it.shortcut_hint = L"Alt+Enter";
                prop_it.icon = core::FluentIconGlyph::Properties;
                prop_it.on_invoke = [file_op, root = drv.root_path, hwnd]() {
                    const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                    if (file_op != nullptr) {
                        file_op->ShowNativePropertiesDialogAsync({root}, valid_owner);
                    } else {
                        ::SHObjectProperties(valid_owner, SHOP_FILEPATH, root.c_str(), nullptr);
                    }
                };
                ns_items.push_back(std::move(prop_it));
            }
        }

        if (custom_placement != nullptr) {
            (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(ns_items));
        } else {
            (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(ns_items));
        }
        return;
    }

    auto find_drive_idx = [](ThisPcDrivesView* self, wchar_t letter) -> std::optional<size_t> {
        for (size_t i = 0; i < self->drives_.size(); ++i) {
            if (self->drives_[i].drive_letter == letter) {
                return i;
            }
        }
        return std::nullopt;
    };

    std::vector<ui::PopupMenuItem> items;

    {
        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::HardDrive;
        open_it.on_invoke = [weak_self, find_drive_idx, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                if (auto idx = find_drive_idx(self, letter)) {
                    self->ActivateDriveAtIndex(*idx, SidebarOpenDisposition::CurrentTab);
                }
            }
        };
        items.push_back(std::move(open_it));
    }
    {
        ui::PopupMenuItem open_tab{};
        open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
        open_tab.icon = core::FluentIconGlyph::Add;
        open_tab.on_invoke = [weak_self, find_drive_idx, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                if (auto idx = find_drive_idx(self, letter)) {
                    self->ActivateDriveAtIndex(*idx, SidebarOpenDisposition::NewForegroundTab);
                }
            }
        };
        items.push_back(std::move(open_tab));
    }
    {
        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [weak_self, find_drive_idx, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                if (auto idx = find_drive_idx(self, letter)) {
                    self->ActivateDriveAtIndex(*idx, SidebarOpenDisposition::NewWindow);
                }
            }
        };
        items.push_back(std::move(open_win));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    // Group 2: Device & quick actions (Eject / Disconnect / Unlock / Pin to Quick access [fixed & network] / Terminal / Copy path)
    if (drv.is_removable_ejectable || drv.drive_type == DRIVE_CDROM) {
        ui::PopupMenuItem eject_it{};
        eject_it.label = is_en ? L"Eject" : ZhUiC(L"弹出");
        eject_it.icon = core::FluentIconGlyph::Eject;
        eject_it.on_invoke = [weak_self, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                static_cast<ThisPcDrivesView*>(locked.get())->EjectDriveSafelyAsync(letter);
            }
        };
        items.push_back(std::move(eject_it));
    }

    if (drv.drive_type == DRIVE_REMOTE) {
        ui::PopupMenuItem disc_it{};
        disc_it.label = is_en ? L"Disconnect" : ZhUiC(L"断开");
        disc_it.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
        disc_it.on_invoke = [weak_self, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                static_cast<ThisPcDrivesView*>(locked.get())->DisconnectNetworkDriveAsync(letter);
            }
        };
        items.push_back(std::move(disc_it));
    }

    if (drv.bitlocker_state == DriveBitLockerState::Locked) {
        ui::PopupMenuItem unlock_it{};
        unlock_it.label = is_en ? L"Unlock Drive..." : ZhUiC(L"解锁驱动器...");
        unlock_it.icon = core::FluentIconGlyph::Lock;
        unlock_it.on_invoke = [weak_self, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                static_cast<ThisPcDrivesView*>(locked.get())->LaunchBitLockerUnlockUi(letter);
            }
        };
        items.push_back(std::move(unlock_it));
    }

    if (pinned_mgr != nullptr && !drv.root_path.empty()) {
        const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, drv.root_path);
        const bool allow_pin_qa = (drv.drive_type == DRIVE_FIXED || drv.drive_type == DRIVE_REMOTE);
        if (allow_pin_qa || in_qa) {
            ui::PopupMenuItem qa_it{};
            qa_it.label = in_qa ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                                : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
            qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
            qa_it.on_invoke = [pinned_mgr, root = drv.root_path, title = drv.display_title]() {
                (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, root, title);
            };
            items.push_back(std::move(qa_it));
        }
    }

    if (drv.media_kind == os::DriveMediaKind::VirtualFileSystem && state_store_ != nullptr) {
        ui::PopupMenuItem hide_it{};
        hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
        hide_it.icon = core::FluentIconGlyph::Hide;
        hide_it.on_invoke = [weak_self, store = state_store_, letter = drv.drive_letter,
                             on_changed = on_this_pc_drive_visibility_changed_]() {
            store->SetVirtualDriveThisPcVisibility(letter, false);
            if (on_changed) {
                on_changed();
            } else if (auto locked = weak_self.lock()) {
                static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
            }
        };
        items.push_back(std::move(hide_it));
    }

    if (drv.bitlocker_state != DriveBitLockerState::Locked && !drv.is_offline_or_timeout) {
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [root = drv.root_path]() {
            shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(root);
        };
        items.push_back(std::move(term_it));
    }

    if (!drv.root_path.empty()) {
        ui::PopupMenuItem copy_path{};
        copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
        copy_path.shortcut_hint = L"Ctrl+Shift+C";
        copy_path.icon = core::FluentIconGlyph::ClipboardList;
        copy_path.on_invoke = [root = drv.root_path, hwnd]() {
            const std::array<std::wstring, 1> single{root};
            const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
            (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, valid_owner);
        };
        items.push_back(std::move(copy_path));
    }

    // Group 3: Edit (Paste / Rename)
    const bool show_paste =
        (drv.bitlocker_state != DriveBitLockerState::Locked && !drv.is_offline_or_timeout &&
         drv.drive_type != DRIVE_CDROM && !drv.is_read_only_volume && file_op != nullptr &&
         shell_view::FileOperationEngine::CanPasteFilesFromClipboard());
    const bool show_rename = IsDriveTileRenameable(drv);
    if (show_paste || show_rename) {
        items.push_back(ui::PopupMenuItem::Separator());
        if (show_paste) {
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [weak_self, file_op, root = drv.root_path, hwnd]() {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)file_op->PasteFilesFromClipboardAsync(
                    root,
                    valid_owner,
                    [weak_self](Result<shell_view::FileOperationOutcome> res) {
                        if (res.IsOk()) {
                            if (auto locked = weak_self.lock()) {
                                static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                            }
                        }
                    });
            };
            items.push_back(std::move(paste_it));
        }
        if (show_rename) {
            ui::PopupMenuItem ren_it{};
            ren_it.label = is_en ? L"Rename" : ZhUiC(L"重命名");
            ren_it.shortcut_hint = L"F2";
            ren_it.icon = core::FluentIconGlyph::Rename;
            ren_it.on_invoke = [weak_self, find_drive_idx, letter = drv.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (auto idx = find_drive_idx(self, letter)) {
                        (void)self->BeginInlineRenameDrive(*idx);
                    }
                }
            };
            items.push_back(std::move(ren_it));
        }
    }

    // Group 4: Maintenance (Format...)
    if (drv.drive_type != DRIVE_REMOTE &&
        drv.drive_type != DRIVE_CDROM &&
        drv.drive_type != DRIVE_RAMDISK &&
        drv.media_kind != os::DriveMediaKind::VirtualFileSystem &&
        !drv.is_read_only_volume &&
        !IsSystemDriveLetter(drv.drive_letter)) {
        items.push_back(ui::PopupMenuItem::Separator());
        ui::PopupMenuItem fmt_it{};
        fmt_it.label = is_en ? L"Format..." : ZhUiC(L"格式化...");
        fmt_it.icon = core::FluentIconGlyph::HardDrive;
        fmt_it.is_danger = false;
        fmt_it.on_invoke = [weak_self, thread_pool, hwnd, letter = drv.drive_letter]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                if (self->on_before_format_drive_) {
                    self->on_before_format_drive_(letter);
                }
            }
            shell_view::NativeContextMenuHost::InvokeFormatDriveDialog(thread_pool, hwnd, letter);
        };
        items.push_back(std::move(fmt_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    {
        ui::PopupMenuItem prop_it{};
        prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
        prop_it.shortcut_hint = L"Alt+Enter";
        prop_it.icon = core::FluentIconGlyph::Properties;
        prop_it.on_invoke = [file_op, root = drv.root_path, hwnd]() {
            const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
            if (file_op != nullptr) {
                file_op->ShowNativePropertiesDialogAsync({root}, valid_owner);
            } else {
                ::SHObjectProperties(valid_owner, SHOP_FILEPATH, root.c_str(), nullptr);
            }
        };
        items.push_back(std::move(prop_it));
    }

    if (custom_placement != nullptr) {
        (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
    } else {
        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
    }
}

std::vector<ui::PopupMenuItem> ThisPcDrivesView::BuildThisPcDisplayMenuItems(
    FileManagerStateStore* state_store,
    std::function<void(bool)> on_toggle_quick_access,
    std::function<void()> on_drive_visibility_changed) {
    std::vector<ui::PopupMenuItem> items;
    if (state_store == nullptr) {
        return items;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // Group 1: Built-in This PC sections
    {
        const bool cur_qa = state_store->GetLayoutState().show_this_pc_quick_access;
        const bool next_qa = !cur_qa;
        ui::PopupMenuItem qa_it{};
        qa_it.label = is_en ? L"Quick access" : ZhUiC(L"快速访问");
        qa_it.is_checked = cur_qa;
        qa_it.on_invoke = [state_store, next_qa, on_toggle_quick_access]() {
            if (on_toggle_quick_access) {
                on_toggle_quick_access(next_qa);
            } else {
                state_store->SetShowThisPcQuickAccess(next_qa);
            }
        };
        items.push_back(std::move(qa_it));
    }

    // Group 2: Currently mounted virtual filesystem drives (Dokan/WinFsp/CBFS/Google Drive/subst)
    struct MountedVirtualDrive {
        wchar_t letter = 0;
        std::wstring label;
    };
    std::vector<MountedVirtualDrive> virtual_drives;
    const DWORD mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        const wchar_t root[4]{letter, L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root);
        if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR ||
            dtype == DRIVE_REMOTE || dtype == DRIVE_CDROM || dtype == DRIVE_RAMDISK) {
            continue;
        }
        if (os::DriveStorageUtils::IsDriveVirtualFileSystemCached(letter)) {
            virtual_drives.push_back(MountedVirtualDrive{
                letter,
                DirectoryEnumerator::GetCachedDriveDisplayLabel(letter, dtype)});
        }
    }

    const auto ns_entries = shell_view::ThisPcNamespaceManager::GetCachedEntries();

    if (!virtual_drives.empty() || !ns_entries.empty()) {
        items.push_back(ui::PopupMenuItem::Separator());
        for (const auto& vd : virtual_drives) {
            const bool is_visible = state_store->IsVirtualDriveVisibleInThisPc(vd.letter);
            const bool next_visible = !is_visible;
            ui::PopupMenuItem it{};
            it.label = vd.label;
            it.is_checked = is_visible;
            it.on_invoke = [state_store, letter = vd.letter, next_visible, on_drive_visibility_changed]() {
                state_store->SetVirtualDriveThisPcVisibility(letter, next_visible);
                if (on_drive_visibility_changed) {
                    on_drive_visibility_changed();
                }
            };
            items.push_back(std::move(it));
        }
        for (const auto& ns : ns_entries) {
            const bool is_visible = state_store->IsThisPcNamespaceVisible(ns.clsid);
            const bool next_visible = !is_visible;
            ui::PopupMenuItem it{};
            it.label = ns.display_name;
            it.is_checked = is_visible;
            it.on_invoke = [state_store, clsid = ns.clsid, next_visible, on_drive_visibility_changed]() {
                state_store->SetThisPcNamespaceVisibility(clsid, next_visible);
                if (on_drive_visibility_changed) {
                    on_drive_visibility_changed();
                }
            };
            items.push_back(std::move(it));
        }
    }

    return items;
}

void ThisPcDrivesView::ShowBackgroundContextMenu(
    PointI screen_pt,
    const ui::PopupMenuPlacement* custom_placement) {
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const HWND hwnd = GetHost()->GetHwnd();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::ThreadPool* thread_pool = thread_pool_;

    std::vector<ui::PopupMenuItem> items;

    // Scoped 'This PC display' submenu (mirrors Command Bar -> View -> This PC display).
    {
        ui::PopupMenuItem this_pc_sub{};
        this_pc_sub.label = is_en ? L"This PC display" : ZhUiC(L"此电脑显示");
        this_pc_sub.icon = core::FluentIconGlyph::ThisPC;

        if (state_store_ != nullptr) {
            auto on_toggle_qa = [weak_self](bool next) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (self->on_toggle_quick_access_section_) {
                        self->on_toggle_quick_access_section_(next);
                    } else {
                        self->SetShowQuickAccessSection(next);
                    }
                }
            };
            auto on_drive_vis = [weak_self, on_changed = on_this_pc_drive_visibility_changed_]() {
                if (on_changed) {
                    on_changed();
                } else if (auto locked = weak_self.lock()) {
                    static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
                }
            };
            this_pc_sub.submenu_items = BuildThisPcDisplayMenuItems(
                state_store_,
                std::move(on_toggle_qa),
                std::move(on_drive_vis));
        } else {
            const bool cur_qa = is_quick_access_section_visible_
                                    ? is_quick_access_section_visible_()
                                    : show_quick_access_section_;
            ui::PopupMenuItem qa_it{};
            qa_it.label = is_en ? L"Quick access" : ZhUiC(L"快速访问");
            qa_it.is_checked = cur_qa;
            qa_it.on_invoke = [weak_self, next = !cur_qa]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ThisPcDrivesView*>(locked.get());
                    if (self->on_toggle_quick_access_section_) {
                        self->on_toggle_quick_access_section_(next);
                    } else {
                        self->SetShowQuickAccessSection(next);
                    }
                }
            };
            this_pc_sub.submenu_items.push_back(std::move(qa_it));
        }

        items.push_back(std::move(this_pc_sub));
    }

    if (on_toggle_nav_pane_ || on_toggle_command_bar_) {
        ui::PopupMenuItem view_sub{};
        view_sub.label = is_en ? L"View" : ZhUiC(L"查看");
        view_sub.icon = core::FluentIconGlyph::ViewList;
        if (on_toggle_nav_pane_) {
            const bool cur_nav = is_nav_pane_visible_ ? is_nav_pane_visible_() : true;
            ui::PopupMenuItem nav_it{};
            nav_it.label = is_en ? L"Navigation pane" : ZhUiC(L"导航窗格");
            nav_it.is_checked = cur_nav;
            auto cb = on_toggle_nav_pane_;
            nav_it.on_invoke = [cb, next = !cur_nav]() { cb(next); };
            view_sub.submenu_items.push_back(std::move(nav_it));
        }
        if (on_toggle_command_bar_) {
            const bool cur_cmd = is_command_bar_visible_ ? is_command_bar_visible_() : true;
            ui::PopupMenuItem cmd_it{};
            cmd_it.label = is_en ? L"Command bar" : ZhUiC(L"命令栏");
            cmd_it.is_checked = cur_cmd;
            auto cb = on_toggle_command_bar_;
            cmd_it.on_invoke = [cb, next = !cur_cmd]() { cb(next); };
            view_sub.submenu_items.push_back(std::move(cmd_it));
        }
        items.push_back(std::move(view_sub));
    }

    {
        ui::PopupMenuItem ref_it{};
        ref_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
        ref_it.shortcut_hint = L"F5";
        ref_it.icon = core::FluentIconGlyph::Refresh;
        ref_it.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                static_cast<ThisPcDrivesView*>(locked.get())->RefreshDrivesAsync();
            }
        };
        items.push_back(std::move(ref_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    {
        ui::PopupMenuItem map_it{};
        map_it.label = is_en ? L"Map network drive..." : ZhUiC(L"映射网络驱动器...");
        map_it.icon = core::FluentIconGlyph::NetworkDrive;
        map_it.on_invoke = [thread_pool, hwnd]() {
            auto fn = [hwnd]() {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)::WNetConnectionDialog(valid_owner, RESOURCETYPE_DISK);
            };
            if (thread_pool != nullptr && thread_pool->IsRunning()) {
                thread_pool->SubmitSta(std::move(fn));
            } else {
                fn();
            }
        };
        items.push_back(std::move(map_it));
    }
    {
        ui::PopupMenuItem disc_it{};
        disc_it.label = is_en ? L"Disconnect network drive..." : ZhUiC(L"断开网络驱动器...");
        disc_it.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
        disc_it.on_invoke = [thread_pool, hwnd]() {
            auto fn = [hwnd]() {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)::WNetDisconnectDialog(valid_owner, RESOURCETYPE_DISK);
            };
            if (thread_pool != nullptr && thread_pool->IsRunning()) {
                thread_pool->SubmitSta(std::move(fn));
            } else {
                fn();
            }
        };
        items.push_back(std::move(disc_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    {
        ui::PopupMenuItem mgmt_it{};
        mgmt_it.label = is_en ? L"Manage" : ZhUiC(L"管理");
        mgmt_it.icon = core::FluentIconGlyph::ComputerManage;
        mgmt_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.target = L"compmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        items.push_back(std::move(mgmt_it));
    }
    {
        ui::PopupMenuItem disk_it{};
        disk_it.label = is_en ? L"Disk Management" : ZhUiC(L"磁盘管理");
        disk_it.icon = core::FluentIconGlyph::HardDrive;
        disk_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.target = L"diskmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        items.push_back(std::move(disk_it));
    }
    {
        ui::PopupMenuItem dev_it{};
        dev_it.label = is_en ? L"Device Manager" : ZhUiC(L"设备管理器");
        dev_it.icon = core::FluentIconGlyph::Devices;
        dev_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.target = L"devmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        items.push_back(std::move(dev_it));
    }
    {
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = []() {
            shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(
                os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%"), false);
        };
        items.push_back(std::move(term_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    {
        ui::PopupMenuItem prop_it{};
        prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
        prop_it.shortcut_hint = L"Alt+Enter";
        prop_it.icon = core::FluentIconGlyph::Properties;
        prop_it.on_invoke = []() {
            os::ProcessLauncher::OpenUriAsync(L"ms-settings:about");
        };
        items.push_back(std::move(prop_it));
    }

    if (custom_placement != nullptr) {
        (void)popup.ShowWithPlacement(hwnd, *custom_placement, std::move(items));
    } else {
        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
    }
}

void ThisPcDrivesView::OpenToolbarActionsMenu(const ui::PopupMenuPlacement& placement) {
    if (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
        *selected_quick_folder_index_ < quick_folders_.size()) {
        ShowQuickFolderContextMenu(*selected_quick_folder_index_, placement.anchor_pt, &placement);
    } else if (selected_index_.has_value() && *selected_index_ < drives_.size()) {
        ShowDriveContextMenu(*selected_index_, placement.anchor_pt, &placement);
    } else {
        ShowBackgroundContextMenu(placement.anchor_pt, &placement);
    }
}

void ThisPcDrivesView::OpenPropertiesForSelectionOrThisPc() {
    const HWND hwnd = (GetHost() && GetHost()->GetHwnd() && ::IsWindow(GetHost()->GetHwnd()))
                          ? GetHost()->GetHwnd()
                          : nullptr;
    if (HasExpandedQuickFolders() && selected_quick_folder_index_.has_value() &&
        *selected_quick_folder_index_ < quick_folders_.size()) {
        std::wstring raw_qa_path = quick_folders_[*selected_quick_folder_index_].target_path;
        if (pinned_mgr_ != nullptr && !raw_qa_path.empty()) {
            raw_qa_path = pinned_mgr_->ResolveQuickAccessTargetForOpen(raw_qa_path);
        }
        const std::wstring effective_folder = NavigationSidebarView::ResolveEffectiveQuickAccessFolderPath(
            raw_qa_path, desktop_model_);
        if (!effective_folder.empty()) {
            if (file_op_engine_ != nullptr) {
                file_op_engine_->ShowNativePropertiesDialogAsync({effective_folder}, hwnd);
            } else {
                ::SHObjectProperties(hwnd, SHOP_FILEPATH, effective_folder.c_str(), nullptr);
            }
        }
    } else if (selected_index_.has_value() && *selected_index_ < drives_.size()) {
        const auto& drv = drives_[*selected_index_];
        if (drv.is_portable_device) {
            return;
        }
        if (drv.is_namespace_entry &&
            (drv.namespace_kind != shell_view::ThisPcNamespaceKind::FolderBacked ||
             drv.root_path.empty())) {
            return;
        }
        if (file_op_engine_ != nullptr) {
            file_op_engine_->ShowNativePropertiesDialogAsync({drv.root_path}, hwnd);
        } else {
            ::SHObjectProperties(hwnd, SHOP_FILEPATH, drv.root_path.c_str(), nullptr);
        }
    } else {
        os::ProcessLauncher::OpenUriAsync(L"ms-settings:about");
    }
}

bool ThisPcDrivesView::BeginInlineRenameSelectedDrive() {
    if (selected_index_.has_value() && *selected_index_ < drives_.size()) {
        return BeginInlineRenameDrive(*selected_index_);
    }
    return false;
}

void ThisPcDrivesView::ClearSelection() {
    if (rename_controller_.IsRenaming()) {
        rename_controller_.CancelRename();
    }
    type_ahead_buf_.clear();
    if (selected_index_.has_value() || selected_quick_folder_index_.has_value()) {
        selected_index_.reset();
        selected_quick_folder_index_.reset();
        NotifySelectionSummary();
        Invalidate();
    }
}

void ThisPcDrivesView::NotifySelectionSummary() {
    if (on_selection_summary_) {
        on_selection_summary_(ComputeSelectionSummary());
    }
}

} // namespace liteshell::modules::file_manager
