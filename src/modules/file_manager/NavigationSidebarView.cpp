#include "os/pch.h"
#include "modules/file_manager/NavigationSidebarView.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/TabBarController.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "ui/controls/PopupMenuWindow.h"
#include <cfgmgr32.h>
#include <cwctype>
#include <restartmanager.h>
#include <setupapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winioctl.h>
#include <winnetwk.h>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "mpr.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "rstrtmgr.lib")

namespace liteshell::modules::file_manager {

namespace {

constexpr size_t kMaxSidebarSubfoldersPerNode = 2048;
constexpr uint64_t kSidebarSubfolderScanTimeoutMs = 2500;

[[nodiscard]] bool IsSystemDriveLetter(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(::towupper(drive_letter));
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetSystemWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const wchar_t sys_letter =
        (len >= 2 && win_dir[1] == L':')
            ? static_cast<wchar_t>(::towupper(win_dir[0]))
            : L'C';
    return upper == sys_letter;
}

[[nodiscard]] bool TryEjectCdRomDrive(wchar_t drive_letter) noexcept {
    wchar_t vol_dev[16]{};
    std::swprintf(vol_dev, std::size(vol_dev), L"\\\\.\\%c:", drive_letter);
    HANDLE hVol = ::CreateFileW(
        vol_dev,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        hVol = ::CreateFileW(
            vol_dev,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
    }
    if (hVol == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD bytes_ret = 0;
    const bool locked =
        (::DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) != FALSE);
    if (locked) {
        (void)::DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    }
    PREVENT_MEDIA_REMOVAL pmr{};
    pmr.PreventMediaRemoval = FALSE;
    (void)::DeviceIoControl(
        hVol,
        IOCTL_STORAGE_MEDIA_REMOVAL,
        &pmr,
        sizeof(pmr),
        nullptr,
        0,
        &bytes_ret,
        nullptr);
    const BOOL ejected = ::DeviceIoControl(
        hVol,
        IOCTL_STORAGE_EJECT_MEDIA,
        nullptr,
        0,
        nullptr,
        0,
        &bytes_ret,
        nullptr);
    if (locked) {
        (void)::DeviceIoControl(hVol, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr);
    }
    ::CloseHandle(hVol);
    return ejected != FALSE;
}

[[nodiscard]] std::wstring QueryKnownFolderSafe(const KNOWNFOLDERID& rfid) {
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
}

[[nodiscard]] std::wstring NormalizePathForMatch(std::wstring_view raw) {
    std::wstring s = os::FileSystemUtils::StripExtendedLengthPrefix(raw);
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (s.size() == 2 && s[1] == L':') {
        s[0] = static_cast<wchar_t>(std::towupper(s[0]));
        s.push_back(L'\\');
    } else if (s.size() >= 3 && s[1] == L':' && s[2] == L'\\') {
        s[0] = static_cast<wchar_t>(std::towupper(s[0]));
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

[[nodiscard]] uint64_t ComputeTreeNodeKey(std::wstring_view raw_path) {
    return HashNormalizedPathFnv1a64(NormalizePathForMatch(raw_path));
}

[[nodiscard]] bool PathsMatch(std::wstring_view a, std::wstring_view b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    return ComputeTreeNodeKey(a) == ComputeTreeNodeKey(b);
}

[[nodiscard]] bool IsPathEqualOrDescendant(
    std::wstring_view candidate_path,
    std::wstring_view ancestor_path) {
    if (candidate_path.empty() || ancestor_path.empty()) {
        return false;
    }
    std::wstring cand = NormalizePathForMatch(candidate_path);
    std::wstring anc = NormalizePathForMatch(ancestor_path);
    if (cand.size() < anc.size()) {
        return false;
    }
    for (size_t i = 0; i < anc.size(); ++i) {
        if (std::towupper(cand[i]) != std::towupper(anc[i])) {
            return false;
        }
    }
    if (cand.size() == anc.size()) {
        return true;
    }
    return (anc.back() == L'\\') || (cand[anc.size()] == L'\\');
}

[[nodiscard]] bool TryEjectViaCfgMgr32(wchar_t drive_letter) {
    wchar_t vol_dev[16]{};
    std::swprintf(vol_dev, std::size(vol_dev), L"\\\\.\\%c:", drive_letter);
    HANDLE hVol = ::CreateFileW(
        vol_dev,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hVol == INVALID_HANDLE_VALUE) {
        return false;
    }

    STORAGE_DEVICE_NUMBER sdn{};
    DWORD bytes_ret = 0;
    const BOOL got_sdn = ::DeviceIoControl(
        hVol,
        IOCTL_STORAGE_GET_DEVICE_NUMBER,
        nullptr,
        0,
        &sdn,
        sizeof(sdn),
        &bytes_ret,
        nullptr);
    ::CloseHandle(hVol);
    if (!got_sdn) {
        return false;
    }

    HDEVINFO hDevInfo = ::SetupDiGetClassDevsW(
        &GUID_DEVINTERFACE_DISK,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hDevInfo == INVALID_HANDLE_VALUE) {
        return false;
    }

    DEVINST target_devinst = 0;
    SP_DEVICE_INTERFACE_DATA if_data{};
    if_data.cbSize = sizeof(if_data);

    for (DWORD idx = 0; ::SetupDiEnumDeviceInterfaces(hDevInfo, nullptr, &GUID_DEVINTERFACE_DISK, idx, &if_data); ++idx) {
        DWORD req_size = 0;
        (void)::SetupDiGetDeviceInterfaceDetailW(hDevInfo, &if_data, nullptr, 0, &req_size, nullptr);
        if (req_size == 0 || req_size > 4096) {
            continue;
        }
        std::vector<uint8_t> detail_buf(req_size, 0);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detail_buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        SP_DEVINFO_DATA dev_info{};
        dev_info.cbSize = sizeof(dev_info);
        if (!::SetupDiGetDeviceInterfaceDetailW(hDevInfo, &if_data, detail, req_size, nullptr, &dev_info)) {
            continue;
        }

        HANDLE hDisk = ::CreateFileW(
            detail->DevicePath,
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (hDisk == INVALID_HANDLE_VALUE) {
            continue;
        }
        STORAGE_DEVICE_NUMBER disk_sdn{};
        const BOOL disk_ok = ::DeviceIoControl(
            hDisk,
            IOCTL_STORAGE_GET_DEVICE_NUMBER,
            nullptr,
            0,
            &disk_sdn,
            sizeof(disk_sdn),
            &bytes_ret,
            nullptr);
        ::CloseHandle(hDisk);

        if (disk_ok && disk_sdn.DeviceNumber == sdn.DeviceNumber && disk_sdn.DeviceType == sdn.DeviceType) {
            target_devinst = dev_info.DevInst;
            break;
        }
    }
    ::SetupDiDestroyDeviceInfoList(hDevInfo);

    if (target_devinst == 0) {
        return false;
    }

    // Walk up at most 3 parent nodes to find the removable USB parent DEVINST
    DEVINST eject_inst = target_devinst;
    DEVINST cur = target_devinst;
    for (int depth = 0; depth < 3; ++depth) {
        ULONG status = 0;
        ULONG problem = 0;
        DWORD caps = 0;
        ULONG len = sizeof(caps);
        if (::CM_Get_DevNode_Registry_PropertyW(cur, CM_DRP_CAPABILITIES, nullptr, &caps, &len, 0) == CR_SUCCESS &&
            (caps & CM_DEVCAP_REMOVABLE) != 0 &&
            ::CM_Get_DevNode_Status(&status, &problem, cur, 0) == CR_SUCCESS) {
            eject_inst = cur;
            break;
        }
        DEVINST parent = 0;
        if (::CM_Get_Parent(&parent, cur, 0) != CR_SUCCESS || parent == 0) {
            break;
        }
        cur = parent;
    }

    PNP_VETO_TYPE veto_type = PNP_VetoTypeUnknown;
    wchar_t veto_name[MAX_PATH]{};
    const CONFIGRET cr = ::CM_Request_Device_EjectW(
        eject_inst,
        &veto_type,
        veto_name,
        MAX_PATH,
        0);
    return (cr == CR_SUCCESS && veto_type == PNP_VetoTypeUnknown);
}

[[nodiscard]] std::wstring DiagnoseDriveLockingProcessViaRestartManager(wchar_t drive_letter) {
    std::vector<std::wstring> sample_files;
    sample_files.reserve(64);
    const uint64_t start_tick = ::GetTickCount64();

    auto collect_dir = [&](const std::wstring& dir_path, bool recurse_one_level) {
        if (sample_files.size() >= 64 || (::GetTickCount64() - start_tick) > 80) {
            return;
        }
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = dir_path + L"*";
        HANDLE hFind = ::FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            return;
        }
        std::vector<std::wstring> child_dirs;
        do {
            const std::wstring_view name(fd.cFileName);
            if (name == L"." || name == L"..") {
                continue;
            }
            std::wstring full = dir_path;
            full.append(name);
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                if (recurse_one_level && child_dirs.size() < 8) {
                    full.push_back(L'\\');
                    child_dirs.push_back(std::move(full));
                }
            } else {
                sample_files.push_back(std::move(full));
            }
        } while (sample_files.size() < 64 &&
                 (::GetTickCount64() - start_tick) <= 80 &&
                 ::FindNextFileW(hFind, &fd) != FALSE);
        ::FindClose(hFind);

        if (recurse_one_level) {
            for (const auto& sub : child_dirs) {
                if (sample_files.size() >= 64 || (::GetTickCount64() - start_tick) > 80) {
                    break;
                }
                WIN32_FIND_DATAW sub_fd{};
                const std::wstring sub_pat = sub + L"*";
                HANDLE hSub = ::FindFirstFileExW(
                    sub_pat.c_str(),
                    FindExInfoBasic,
                    &sub_fd,
                    FindExSearchNameMatch,
                    nullptr,
                    FIND_FIRST_EX_LARGE_FETCH);
                if (hSub != INVALID_HANDLE_VALUE) {
                    do {
                        const std::wstring_view sname(sub_fd.cFileName);
                        if (sname != L"." && sname != L".." &&
                            (sub_fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                            sample_files.push_back(sub + std::wstring(sname));
                        }
                    } while (sample_files.size() < 64 &&
                             (::GetTickCount64() - start_tick) <= 80 &&
                             ::FindNextFileW(hSub, &sub_fd) != FALSE);
                    ::FindClose(hSub);
                }
            }
        }
    };

    wchar_t root_dir[4] = {drive_letter, L':', L'\\', L'\0'};
    collect_dir(root_dir, true);
    if (sample_files.empty()) {
        return {};
    }

    DWORD rm_session = 0;
    wchar_t session_key[CCH_RM_SESSION_KEY + 1]{};
    if (::RmStartSession(&rm_session, 0, session_key) != ERROR_SUCCESS) {
        return {};
    }

    std::wstring blocker_name;
    std::vector<LPCWSTR> ptrs;
    ptrs.reserve(sample_files.size());
    for (const auto& f : sample_files) {
        ptrs.push_back(f.c_str());
    }

    if (::RmRegisterResources(
            rm_session,
            static_cast<UINT>(ptrs.size()),
            ptrs.data(),
            0,
            nullptr,
            0,
            nullptr) == ERROR_SUCCESS) {
        UINT proc_needed = 0;
        UINT proc_count = 8;
        DWORD reboot_reasons = RmRebootReasonNone;
        std::vector<RM_PROCESS_INFO> procs(proc_count);
        DWORD res = ::RmGetList(rm_session, &proc_needed, &proc_count, procs.data(), &reboot_reasons);
        if (res == ERROR_MORE_DATA && proc_needed > 0 && proc_needed <= 64) {
            proc_count = proc_needed;
            procs.resize(proc_count);
            res = ::RmGetList(rm_session, &proc_needed, &proc_count, procs.data(), &reboot_reasons);
        }
        if (res == ERROR_SUCCESS && proc_count > 0) {
            const DWORD self_pid = ::GetCurrentProcessId();
            for (UINT i = 0; i < proc_count; ++i) {
                if (procs[i].Process.dwProcessId != self_pid && procs[i].strAppName[0] != L'\0') {
                    blocker_name = procs[i].strAppName;
                    break;
                }
            }
        }
    }

    ::RmEndSession(rm_session);
    return blocker_name;
}

[[nodiscard]] std::wstring ResolveQuickAccessDisplayName(std::wstring_view path) {
    if (auto known = shell_view::PinnedItemsManager::TryResolveKnownFolderLocalizedName(path)) {
        return std::move(*known);
    }
    return TabBarController::ResolvePathDisplayTitle(path);
}

[[nodiscard]] FluentIconGlyph ResolveSidebarFolderIconGlyph(std::wstring_view path) {
    if (path == shell_view::kVirtualPathDesktop) {
        return FluentIconGlyph::DesktopMonitor;
    }
    static const std::wstring s_desk = QueryKnownFolderSafe(FOLDERID_Desktop);
    static const std::wstring s_down = QueryKnownFolderSafe(FOLDERID_Downloads);
    static const std::wstring s_docs = QueryKnownFolderSafe(FOLDERID_Documents);
    static const std::wstring s_pics = QueryKnownFolderSafe(FOLDERID_Pictures);
    static const std::wstring s_music = QueryKnownFolderSafe(FOLDERID_Music);
    static const std::wstring s_videos = QueryKnownFolderSafe(FOLDERID_Videos);

    if (!s_desk.empty() && PathsMatch(path, s_desk)) return FluentIconGlyph::DesktopMonitor;
    if (!s_down.empty() && PathsMatch(path, s_down)) return FluentIconGlyph::Download;
    if (!s_docs.empty() && PathsMatch(path, s_docs)) return FluentIconGlyph::Document;
    if (!s_pics.empty() && PathsMatch(path, s_pics)) return FluentIconGlyph::Pictures;
    if (!s_music.empty() && PathsMatch(path, s_music)) return FluentIconGlyph::MusicNote;
    if (!s_videos.empty() && PathsMatch(path, s_videos)) return FluentIconGlyph::Video;
    return TabBarController::ResolvePathIconGlyph(path);
}

} // namespace

NavigationSidebarView::NavigationSidebarView()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)) {
    SetId("filemgr.nav_sidebar");
    SetClipToBounds(true);
    SetFocusable(true);

    v_scrollbar_ = std::make_shared<ui::ScrollBarControl>(ui::ScrollOrientation::Vertical);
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
        LayoutEntryRects();
        Invalidate();
    });
    AddChild(v_scrollbar_);
    if (auto edit_widget = rename_controller_.GetEditBoxWidget()) {
        AddChild(edit_widget);
    }
}

NavigationSidebarView::~NavigationSidebarView() {
    Shutdown();
}

void NavigationSidebarView::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    shell_view::PinnedItemsManager* pinned_mgr,
    shell_view::DesktopNamespaceModel* desktop_model,
    shell_view::FileOperationEngine* file_op_engine,
    shell_view::NativeContextMenuHost* context_menu_host) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    pinned_mgr_ = pinned_mgr;
    desktop_model_ = desktop_model;
    file_op_engine_ = file_op_engine;
    context_menu_host_ = context_menu_host;

    if (desktop_model_ != nullptr) {
        recycle_bin_empty_ = desktop_model_->IsRecycleBinEmpty();
    }

    if (!alive_token_ || !alive_token_->load(std::memory_order_acquire)) {
        alive_token_ = std::make_shared<std::atomic<bool>>(true);
    }

    const auto alive = alive_token_;
    rename_controller_.BindServices(file_op_engine_, config_center_, event_bus_, nullptr);
    rename_controller_.SetOnCommitRename(
        [this, alive](const shell_view::InlineRenameTarget& target, const std::wstring& new_name) -> bool {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return false;
            }
            if (target.full_path_or_id.size() == 3 &&
                target.full_path_or_id[1] == L':' &&
                target.full_path_or_id[2] == L'\\') {
                CommitDriveVolumeRenameAsync(target.full_path_or_id[0], new_name);
                return true;
            }
            if (file_op_engine_ != nullptr && !target.full_path_or_id.empty()) {
                HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
                const std::wstring old_path = target.full_path_or_id;
                const bool was_active = PathsMatch(old_path, active_path_);
                file_op_engine_->RenameItemAsync(
                    old_path,
                    new_name,
                    hwnd,
                    [this, alive, old_path, was_active](const Result<shell_view::FileOperationOutcome>& res) {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (res.IsOk() && res.Value().succeeded) {
                            const uint64_t old_key = ComputeTreeNodeKey(old_path);
                            bool was_expanded = false;
                            if (auto it = tree_nodes_.find(old_key); it != tree_nodes_.end()) {
                                was_expanded = it->second.is_expanded;
                                tree_nodes_.erase(it);
                            }
                            if (!res.Value().created_or_affected_paths.empty()) {
                                const std::wstring& new_full = res.Value().created_or_affected_paths.front();
                                if (was_expanded) {
                                    SetTreeNodeExpanded(new_full, true);
                                }
                                if (was_active && on_navigate_) {
                                    on_navigate_(new_full, SidebarOpenDisposition::CurrentTab);
                                }
                            }
                            RefreshParentTreeNodeOfPath(old_path);
                        }
                    });
                return true;
            }
            return false;
        });

    if (event_bus_ != nullptr) {
        pinned_changed_sub_ = event_bus_->SubscribeScoped<events::PinnedItemsChangedEvent>(
            [this, alive](const events::PinnedItemsChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (events::HasPinTargetArea(ev.affectedAreasMask, events::PinTargetArea::QuickAccess)) {
                    RebuildVisibleEntries();
                }
            });

        recycle_bin_sub_ = event_bus_->SubscribeScoped<events::RecycleBinStateChangedEvent>(
            [this, alive](const events::RecycleBinStateChangedEvent& ev) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                recycle_bin_empty_ = ev.isEmpty;
                RebuildVisibleEntries();
            });

        view_options_sub_ = event_bus_->SubscribeScoped<events::ShellViewOptionsChangedEvent>(
            [this, alive](const events::ShellViewOptionsChangedEvent&) {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                for (const auto& [key, node] : tree_nodes_) {
                    (void)key;
                    if (node.is_expanded && !node.path.empty()) {
                        RequestTreeSubfoldersAsync(node.path, true);
                    }
                }
            });
    }

    RefreshSidebarEntries();
}

void NavigationSidebarView::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    pinned_changed_sub_.Reset();
    recycle_bin_sub_.Reset();
    view_options_sub_.Reset();
    rename_controller_.CancelRename();
    on_navigate_ = nullptr;
    on_before_eject_drive_ = nullptr;
}

void NavigationSidebarView::SetActivePath(std::wstring path) {
    active_path_ = std::move(path);
    Invalidate();
}

void NavigationSidebarView::PruneRemovedDriveTreeNodes(DWORD present_drive_mask) {
    std::erase_if(tree_nodes_, [present_drive_mask](const auto& kv) {
        const std::wstring& p = kv.second.path;
        if (p.size() >= 2 && p[1] == L':') {
            const wchar_t upper = static_cast<wchar_t>(std::towupper(p[0]));
            if (upper >= L'A' && upper <= L'Z') {
                const uint32_t bit = 1u << static_cast<uint32_t>(upper - L'A');
                return (present_drive_mask & bit) == 0;
            }
        }
        return false;
    });
}

void NavigationSidebarView::RefreshParentTreeNodeOfPath(std::wstring_view child_path) {
    const std::wstring parent = TabBarController::ResolveParentPath(child_path);
    if (parent.empty() ||
        parent == shell_view::kVirtualPathThisPc ||
        parent == shell_view::kClsidThisPc) {
        RebuildVisibleEntries();
        return;
    }
    const uint64_t pkey = ComputeTreeNodeKey(parent);
    if (auto it = tree_nodes_.find(pkey); it != tree_nodes_.end() && it->second.is_expanded) {
        RequestTreeSubfoldersAsync(it->second.path, true);
    } else {
        RebuildVisibleEntries();
    }
}

void NavigationSidebarView::RefreshSidebarEntries() {
    const DWORD drive_mask = ::GetLogicalDrives();
    PruneRemovedDriveTreeNodes(drive_mask);

    RebuildVisibleEntries();

    // Refresh drive volume labels asynchronously without blocking UI or calling GetDiskFreeSpaceExW
    const auto alive = alive_token_;
    DirectoryEnumerator::RefreshDriveLabelsAsync(
        thread_pool_,
        event_bus_,
        [this, alive]() {
            if (alive && alive->load(std::memory_order_acquire)) {
                RebuildVisibleEntries();
            }
        });

    // Re-validate any currently expanded tree nodes in the background
    std::vector<std::wstring> expanded_paths;
    expanded_paths.reserve(tree_nodes_.size());
    for (const auto& [key, node] : tree_nodes_) {
        (void)key;
        if (node.is_expanded && !node.path.empty()) {
            expanded_paths.push_back(node.path);
        }
    }
    for (const auto& path : expanded_paths) {
        RequestTreeSubfoldersAsync(path, true);
    }
}

void NavigationSidebarView::RebuildVisibleEntries() {
    entries_.clear();
    if (!is_reordering_quick_access_) {
        qa_insert_indicator_index_.reset();
    }

    // ------------------------------------------------------------------------
    // Root 1: Quick Access (Collapsible Root -> Pinned Folders at depth = 1)
    // ------------------------------------------------------------------------
    {
        SidebarEntry qa_root{};
        qa_root.kind = SidebarItemKind::QuickAccessRoot;
        qa_root.depth = 0;
        qa_root.has_chevron = true;
        qa_root.is_expanded = quick_access_expanded_;
        qa_root.display_name = std::wstring(Tr(StringId::FileMgrQuickAccess));
        qa_root.icon_glyph = FluentIconGlyph::Pinned;
        entries_.push_back(std::move(qa_root));

        if (quick_access_expanded_) {
            std::vector<core::QuickAccessItem> qa_items;
            if (pinned_mgr_ != nullptr) {
                if (pinned_mgr_->GetQuickAccessItems().empty()) {
                    pinned_mgr_->EnsureDefaultQuickAccessSeeded();
                }
                qa_items = pinned_mgr_->GetQuickAccessItems();
            } else if (config_center_ != nullptr) {
                qa_items = config_center_->GetPinnedConfig().quick_access_items;
            }

            if (qa_items.empty()) {
                const std::array<std::wstring, 4> default_paths = {{
                    std::wstring(shell_view::kVirtualPathDesktop),
                    QueryKnownFolderSafe(FOLDERID_Downloads),
                    QueryKnownFolderSafe(FOLDERID_Documents),
                    QueryKnownFolderSafe(FOLDERID_Pictures),
                }};

                size_t idx = 0;
                for (const auto& d_path : default_paths) {
                    if (d_path.empty()) {
                        continue;
                    }
                    SidebarEntry item{};
                    item.kind = SidebarItemKind::QuickAccessFolder;
                    item.depth = 1;
                    item.has_chevron = false;
                    item.pinned_id = ComputeShortHashId(d_path);
                    item.display_name = ResolveQuickAccessDisplayName(d_path);
                    item.target_path = d_path;
                    item.icon_glyph = ResolveSidebarFolderIconGlyph(d_path);
                    item.quick_access_index = idx++;
                    entries_.push_back(std::move(item));
                }
            } else {
                for (size_t i = 0; i < qa_items.size(); ++i) {
                    SidebarEntry item{};
                    item.kind = SidebarItemKind::QuickAccessFolder;
                    item.depth = 1;
                    item.has_chevron = false;
                    item.pinned_id = qa_items[i].id;
                    item.display_name = ResolveQuickAccessDisplayName(qa_items[i].target_path);
                    item.target_path = qa_items[i].target_path;
                    item.icon_glyph = ResolveSidebarFolderIconGlyph(qa_items[i].target_path);
                    item.quick_access_index = i;
                    entries_.push_back(std::move(item));
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Root 2: This PC (Collapsible Tree Root -> Drives at depth = 1 -> Lazy Subfolders at depth = 2..N)
    // ------------------------------------------------------------------------
    {
        SidebarEntry this_pc{};
        this_pc.kind = SidebarItemKind::ThisPcRoot;
        this_pc.depth = 0;
        this_pc.has_chevron = true;
        this_pc.is_expanded = this_pc_expanded_;
        this_pc.display_name = std::wstring(Tr(StringId::FileMgrThisPc));
        this_pc.target_path = shell_view::kVirtualPathThisPc;
        this_pc.icon_glyph = FluentIconGlyph::ThisPC;
        entries_.push_back(std::move(this_pc));

        if (this_pc_expanded_) {
            const DWORD drive_mask = ::GetLogicalDrives();
            for (int i = 0; i < 26; ++i) {
                if ((drive_mask & (1u << i)) == 0) {
                    continue;
                }
                const wchar_t letter = static_cast<wchar_t>(L'A' + i);
                const wchar_t root_path[4] = {letter, L':', L'\\', L'\0'};
                const UINT dtype = ::GetDriveTypeW(root_path);
                if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
                    continue;
                }

                std::wstring label = DirectoryEnumerator::GetCachedDriveDisplayLabel(letter, dtype);
                const uint64_t drive_key = ComputeTreeNodeKey(root_path);
                const auto node_it = tree_nodes_.find(drive_key);
                const bool drv_expanded = (node_it != tree_nodes_.end() && node_it->second.is_expanded);
                const bool drv_loading = (node_it != tree_nodes_.end() && node_it->second.is_loading);
                const bool drv_has_chev =
                    (node_it == tree_nodes_.end() || !node_it->second.children_loaded)
                        ? true
                        : (!node_it->second.children.empty());

                SidebarEntry drive_entry{};
                drive_entry.kind = SidebarItemKind::DriveVolume;
                drive_entry.depth = 1;
                drive_entry.has_chevron = drv_has_chev;
                drive_entry.is_expanded = drv_expanded;
                drive_entry.is_loading = drv_loading;
                drive_entry.display_name = std::move(label);
                drive_entry.target_path = root_path;
                drive_entry.icon_glyph = (dtype == DRIVE_REMOTE)
                    ? FluentIconGlyph::NetworkGlobe
                    : FluentIconGlyph::HardDrive;
                drive_entry.drive_letter = letter;
                drive_entry.drive_type = dtype;
                entries_.push_back(std::move(drive_entry));

                if (drv_expanded) {
                    AppendExpandedSubtreeEntries(root_path, 2, 32);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Root 3: Recycle Bin (depth = 0, no redundant section header)
    // ------------------------------------------------------------------------
    {
        SidebarEntry rb{};
        rb.kind = SidebarItemKind::RecycleBin;
        rb.depth = 0;
        rb.has_chevron = false;
        rb.display_name = std::wstring(Tr(StringId::FileMgrRecycleBin));
        rb.target_path = shell_view::kVirtualPathRecycleBin;
        rb.icon_glyph = recycle_bin_empty_
            ? FluentIconGlyph::RecycleBinEmpty
            : FluentIconGlyph::RecycleBinFull;
        entries_.push_back(std::move(rb));
    }

    LayoutEntryRects();
    Invalidate();
}

void NavigationSidebarView::AppendExpandedSubtreeEntries(
    const std::wstring& parent_path,
    uint16_t child_depth,
    uint32_t max_recursion_guard) {
    if (max_recursion_guard == 0) {
        return;
    }

    const uint64_t pkey = ComputeTreeNodeKey(parent_path);
    const auto it = tree_nodes_.find(pkey);
    if (it == tree_nodes_.end() || !it->second.is_expanded) {
        return;
    }

    for (const auto& child : it->second.children) {
        const uint64_t ckey = ComputeTreeNodeKey(child.full_path);
        const auto cit = tree_nodes_.find(ckey);
        const bool is_exp = (cit != tree_nodes_.end() && cit->second.is_expanded);
        const bool is_load = (cit != tree_nodes_.end() && cit->second.is_loading);
        const bool has_chev =
            (cit == tree_nodes_.end() || !cit->second.children_loaded)
                ? true
                : (!cit->second.children.empty());

        SidebarEntry dir_entry{};
        dir_entry.kind = SidebarItemKind::TreeDirectory;
        dir_entry.depth = child_depth;
        dir_entry.has_chevron = has_chev;
        dir_entry.is_expanded = is_exp;
        dir_entry.is_loading = is_load;
        dir_entry.display_name = child.name;
        dir_entry.target_path = child.full_path;
        dir_entry.icon_glyph = is_exp ? FluentIconGlyph::FolderOpen : FluentIconGlyph::Folder;
        entries_.push_back(std::move(dir_entry));

        if (is_exp) {
            AppendExpandedSubtreeEntries(
                child.full_path,
                static_cast<uint16_t>(child_depth + 1u),
                max_recursion_guard - 1u);
        }
    }
}

void NavigationSidebarView::ToggleEntryExpanded(size_t entry_index) {
    if (entry_index >= entries_.size()) {
        return;
    }
    const SidebarEntry& entry = entries_[entry_index];
    if (entry.kind == SidebarItemKind::QuickAccessRoot) {
        quick_access_expanded_ = !quick_access_expanded_;
        RebuildVisibleEntries();
        return;
    }
    if (entry.kind == SidebarItemKind::ThisPcRoot) {
        this_pc_expanded_ = !this_pc_expanded_;
        RebuildVisibleEntries();
        return;
    }
    if (entry.kind == SidebarItemKind::DriveVolume ||
        entry.kind == SidebarItemKind::TreeDirectory) {
        const uint64_t key = ComputeTreeNodeKey(entry.target_path);
        const bool currently_expanded =
            (tree_nodes_.contains(key) && tree_nodes_[key].is_expanded);
        SetTreeNodeExpanded(entry.target_path, !currently_expanded);
    }
}

void NavigationSidebarView::SetTreeNodeExpanded(const std::wstring& folder_path, bool expanded) {
    if (folder_path.empty()) {
        return;
    }
    const std::wstring norm = NormalizePathForMatch(folder_path);
    const uint64_t key = ComputeTreeNodeKey(norm);
    TreeNodeState& node = tree_nodes_[key];
    if (node.path.empty()) {
        node.path = norm;
    }

    if (!expanded) {
        if (node.is_expanded) {
            node.is_expanded = false;
            node.is_loading = false;
            ++node.request_gen;
            RebuildVisibleEntries();
        }
        return;
    }

    node.is_expanded = true;
    if (!node.children_loaded) {
        RequestTreeSubfoldersAsync(norm, true);
    }
    RebuildVisibleEntries();
}

void NavigationSidebarView::RequestTreeSubfoldersAsync(
    const std::wstring& folder_path,
    bool force_reload) {
    if (folder_path.empty() || thread_pool_ == nullptr || event_bus_ == nullptr) {
        return;
    }

    const std::wstring norm_dir = NormalizePathForMatch(folder_path);
    const uint64_t key = ComputeTreeNodeKey(norm_dir);
    TreeNodeState& node = tree_nodes_[key];
    if (node.path.empty()) {
        node.path = norm_dir;
    }
    if (!force_reload && (node.children_loaded || node.is_loading)) {
        return;
    }

    node.is_loading = true;
    const uint64_t req_gen = ++node.request_gen;

    bool show_hidden = false;
    bool show_super_hidden = false;
    if (config_center_ != nullptr) {
        const auto cfg = config_center_->GetConfig().file_manager;
        show_hidden = cfg.show_hidden_files;
        show_super_hidden = cfg.show_super_hidden_files;
    }

    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;

    auto worker = [this, alive, ev_bus, key, req_gen, norm_dir, show_hidden, show_super_hidden]() {
        if (!alive || !alive->load(std::memory_order_acquire) || ev_bus == nullptr) {
            return;
        }

        const UINT prev_err_mode = ::SetThreadErrorMode(
            SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX,
            nullptr);

        std::vector<TreeChildFolder> children;
        const uint64_t start_tick = ::GetTickCount64();

        std::wstring ext_dir = os::FileSystemUtils::ToExtendedLengthPath(norm_dir);
        if (!ext_dir.empty() && ext_dir.back() != L'\\') {
            ext_dir.push_back(L'\\');
        }
        const std::wstring pattern = ext_dir + L"*";

        WIN32_FIND_DATAW fd{};
        HANDLE hFind = ::FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchLimitToDirectories,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (!alive->load(std::memory_order_acquire)) {
                    break;
                }
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    continue;
                }
                const std::wstring_view name(fd.cFileName);
                if (name == L"." || name == L"..") {
                    continue;
                }
                if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(name, fd.dwFileAttributes)) {
                    if (!show_super_hidden) {
                        continue;
                    }
                } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
                    continue;
                }

                std::wstring child_full = norm_dir;
                if (!child_full.empty() && child_full.back() != L'\\') {
                    child_full.push_back(L'\\');
                }
                child_full.append(name);

                TreeChildFolder item{};
                item.name = std::wstring(name);
                item.full_path = std::move(child_full);
                children.push_back(std::move(item));

                if (children.size() >= kMaxSidebarSubfoldersPerNode ||
                    (::GetTickCount64() - start_tick) >= kSidebarSubfolderScanTimeoutMs) {
                    break;
                }
            } while (::FindNextFileW(hFind, &fd) != FALSE);
            ::FindClose(hFind);
        }

        ::SetThreadErrorMode(prev_err_mode, nullptr);

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }

        std::sort(children.begin(), children.end(), [](const TreeChildFolder& a, const TreeChildFolder& b) {
            return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });

        ev_bus->PostCallbackToMainThread(
            [this, alive, key, req_gen, norm_dir, fetched = std::move(children)]() mutable {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                auto it = tree_nodes_.find(key);
                if (it == tree_nodes_.end() || it->second.request_gen != req_gen) {
                    return;
                }
                it->second.path = norm_dir;
                it->second.is_loading = false;
                it->second.children_loaded = true;
                it->second.children = std::move(fetched);
                RebuildVisibleEntries();
            });
    };

    if (thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
}

ui::CursorType NavigationSidebarView::GetCursorAt(PointF local_pos_dip) const noexcept {
    const float w = GetBounds().Width();
    if (w > 16.0f && local_pos_dip.x >= w - 3.5f) {
        return ui::CursorType::SizeWE;
    }
    return Widget::GetCursorAt(local_pos_dip);
}

void NavigationSidebarView::Arrange(const RectF& final_rect_dip) {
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
    LayoutEntryRects();
}

void NavigationSidebarView::LayoutEntryRects() {
    const RectF local = GetLocalBounds();
    const float sb_reserve =
        (v_scrollbar_ && v_scrollbar_->IsScrollable()) ? 6.0f : 0.0f;
    const float w = (std::max)(0.0f, local.Width() - kHorizontalPaddingDip * 2.0f - sb_reserve);

    float y = 6.0f;
    for (size_t i = 0; i < entries_.size(); ++i) {
        auto& entry = entries_[i];
        if (i > 0 &&
            (entry.kind == SidebarItemKind::ThisPcRoot ||
             entry.kind == SidebarItemKind::RecycleBin)) {
            y += 9.0f; // Space for subtle group divider line
        }

        entry.row_rect_local = RectF::FromXYWH(
            kHorizontalPaddingDip,
            y - scroll_offset_y_dip_,
            w,
            kRowHeightDip);

        const float max_indent = (std::max)(24.0f, w - 76.0f);
        const float indent = (std::min)(
            static_cast<float>(entry.depth) * kTreeIndentStepDip,
            max_indent);

        const float chev_left = entry.row_rect_local.left + indent + 2.0f;
        const float chev_top =
            entry.row_rect_local.top + (kRowHeightDip - kChevronBoxSizeDip) * 0.5f;

        if (entry.has_chevron) {
            entry.chevron_rect_local =
                RectF::FromXYWH(chev_left, chev_top, kChevronBoxSizeDip, kChevronBoxSizeDip);
        } else {
            entry.chevron_rect_local = {};
        }

        // Reserve the 20 DIP chevron column on tree nodes & root items so icons align cleanly
        float icon_left = chev_left + kChevronBoxSizeDip + 2.0f;
        if (entry.kind == SidebarItemKind::QuickAccessFolder) {
            icon_left = entry.row_rect_local.left + kTreeIndentStepDip + kChevronBoxSizeDip + 4.0f;
        }
        entry.text_left_local = icon_left + 20.0f + 6.0f;

        y += kRowHeightDip + 2.0f;
    }
    total_content_height_dip_ = y + 6.0f;

    if (v_scrollbar_) {
        v_scrollbar_->SetMetrics(total_content_height_dip_, local.Height(), scroll_offset_y_dip_);
        const float clamped_scroll = v_scrollbar_->GetScrollOffset();
        if (std::abs(clamped_scroll - scroll_offset_y_dip_) > 0.05f) {
            const float delta = clamped_scroll - scroll_offset_y_dip_;
            scroll_offset_y_dip_ = clamped_scroll;
            for (auto& entry : entries_) {
                entry.row_rect_local = entry.row_rect_local.Offset(0.0f, -delta);
                if (!entry.chevron_rect_local.IsEmpty()) {
                    entry.chevron_rect_local = entry.chevron_rect_local.Offset(0.0f, -delta);
                }
            }
        }
        const float sb_w = ui::ScrollBarControl::kTrackSlotThicknessDip;
        v_scrollbar_->Arrange(RectF::FromXYWH(local.Width() - sb_w, 0.0f, sb_w, local.Height()));
        v_scrollbar_->SetVisible(v_scrollbar_->IsScrollable());
    }
}

std::wstring NavigationSidebarView::GetTooltipTextAt(PointF local_pos_dip) const {
    const auto hit_idx = HitTestEntryIndex(local_pos_dip);
    if (!hit_idx.has_value()) {
        return {};
    }
    const SidebarEntry& entry = entries_[*hit_idx];
    if (entry.kind == SidebarItemKind::QuickAccessRoot) {
        return {};
    }
    if (entry.kind == SidebarItemKind::ThisPcRoot ||
        entry.kind == SidebarItemKind::RecycleBin) {
        return entry.display_name;
    }
    if (!entry.target_path.empty() && !entry.target_path.starts_with(L"shell:")) {
        return entry.display_name + L"\n" + entry.target_path;
    }
    return entry.display_name;
}

RectF NavigationSidebarView::GetEntryRowRectDip(size_t entry_index) const noexcept {
    if (entry_index < entries_.size()) {
        return entries_[entry_index].row_rect_local;
    }
    return {};
}

void NavigationSidebarView::UpdateQuickAccessInsertIndicator(
    std::optional<size_t> index,
    float y_dip) const noexcept {
    const bool changed =
        (qa_insert_indicator_index_ != index) ||
        (index.has_value() && std::abs(qa_insert_indicator_y_dip_ - y_dip) > 0.25f);
    qa_insert_indicator_index_ = index;
    qa_insert_indicator_y_dip_ = y_dip;
    if (changed) {
        const_cast<NavigationSidebarView*>(this)->Invalidate();
    }
}

void NavigationSidebarView::ClearDropIndicator() noexcept {
    drag_pin_cache_valid_ = false;
    drag_pin_cache_count_ = 0;
    drag_pin_cache_first_.clear();
    drag_pin_cache_result_ = false;
    if (!is_reordering_quick_access_) {
        UpdateQuickAccessInsertIndicator(std::nullopt);
    }
}

bool NavigationSidebarView::CancelActiveReorder() noexcept {
    if (!is_reordering_quick_access_ && !qa_insert_indicator_index_.has_value()) {
        return false;
    }
    is_reordering_quick_access_ = false;
    qa_insert_indicator_index_.reset();
    pressed_index_.reset();
    pressed_on_chevron_ = false;
    ReleaseMouseCapture();
    Invalidate();
    return true;
}

std::optional<NavigationSidebarView::QuickAccessGapHit>
NavigationSidebarView::HitTestQuickAccessInsertGap(
    PointF local_pt,
    bool snap_nearest) const noexcept {
    const RectF bounds = GetLocalBounds();
    if (local_pt.x < 0.0f || local_pt.x > bounds.Width() || entries_.empty()) {
        return std::nullopt;
    }

    std::optional<size_t> qa_root_idx;
    std::optional<size_t> first_qa_idx;
    std::optional<size_t> last_qa_idx;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].kind == SidebarItemKind::QuickAccessRoot) {
            qa_root_idx = i;
        } else if (entries_[i].kind == SidebarItemKind::QuickAccessFolder) {
            if (!first_qa_idx.has_value()) {
                first_qa_idx = i;
            }
            last_qa_idx = i;
        }
    }

    if (!qa_root_idx.has_value()) {
        return std::nullopt;
    }

    const RectF root_rc = GetEntryRowRectDip(*qa_root_idx);
    const float section_top = root_rc.top;
    const float section_bottom =
        (last_qa_idx.has_value() ? GetEntryRowRectDip(*last_qa_idx).bottom : root_rc.bottom) + 8.0f;

    if (local_pt.y < section_top || local_pt.y > section_bottom) {
        return std::nullopt;
    }

    if (!first_qa_idx.has_value() || !last_qa_idx.has_value()) {
        return QuickAccessGapHit{0, root_rc.bottom + 1.0f};
    }

    const RectF first_rc = GetEntryRowRectDip(*first_qa_idx);
    if (local_pt.y < first_rc.top) {
        return QuickAccessGapHit{entries_[*first_qa_idx].quick_access_index, first_rc.top - 1.0f};
    }

    for (size_t idx = *first_qa_idx; idx <= *last_qa_idx; ++idx) {
        if (entries_[idx].kind != SidebarItemKind::QuickAccessFolder) {
            continue;
        }
        const size_t qa_index = entries_[idx].quick_access_index;
        const RectF row_rc = GetEntryRowRectDip(idx);
        const float next_top = (idx < *last_qa_idx)
            ? GetEntryRowRectDip(idx + 1).top
            : (row_rc.bottom + 8.0f);

        if (snap_nearest) {
            if (local_pt.y < (row_rc.top + row_rc.bottom) * 0.5f) {
                return QuickAccessGapHit{qa_index, row_rc.top - 1.0f};
            }
            if (idx == *last_qa_idx || local_pt.y < next_top) {
                return QuickAccessGapHit{qa_index + 1, row_rc.bottom + 1.0f};
            }
        } else {
            if (local_pt.y < row_rc.top + row_rc.Height() * 0.35f) {
                return QuickAccessGapHit{qa_index, row_rc.top - 1.0f};
            }
            if (local_pt.y >= row_rc.bottom - row_rc.Height() * 0.35f && local_pt.y <= next_top) {
                return QuickAccessGapHit{qa_index + 1, row_rc.bottom + 1.0f};
            }
            if (local_pt.y < row_rc.bottom) {
                return std::nullopt;
            }
        }
    }

    const RectF last_rc = GetEntryRowRectDip(*last_qa_idx);
    return QuickAccessGapHit{
        entries_[*last_qa_idx].quick_access_index + 1,
        last_rc.bottom + 1.0f};
}

std::optional<size_t> NavigationSidebarView::HitTestEntryIndex(PointF local_pos_dip) const noexcept {
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].row_rect_local.Contains(local_pos_dip)) {
            return i;
        }
    }
    return std::nullopt;
}

shell_view::DropTargetHitResult NavigationSidebarView::HitTestDropTarget(
    PointF window_pos_dip,
    std::span<const std::wstring> dragged_files) const {
    shell_view::DropTargetHitResult res{};
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!GetLocalBounds().Contains(local_pt)) {
        UpdateQuickAccessInsertIndicator(std::nullopt);
        return res;
    }

    bool can_pin_quick_access = false;
    if (!dragged_files.empty()) {
        if (drag_pin_cache_valid_ &&
            drag_pin_cache_count_ == dragged_files.size() &&
            drag_pin_cache_first_ == dragged_files.front()) {
            can_pin_quick_access = drag_pin_cache_result_;
        } else {
            can_pin_quick_access =
                shell_view::OleDragDropEngine::CanPinItemsToQuickAccess(dragged_files);
            drag_pin_cache_valid_ = true;
            drag_pin_cache_count_ = dragged_files.size();
            drag_pin_cache_first_ = dragged_files.front();
            drag_pin_cache_result_ = can_pin_quick_access;
        }
    }

    if (can_pin_quick_access) {
        if (const auto gap = HitTestQuickAccessInsertGap(local_pt, false); gap.has_value()) {
            UpdateQuickAccessInsertIndicator(gap->insert_index, gap->indicator_y_dip);
            res.kind = shell_view::DropEntityKind::PinTargetArea;
            res.pin_area = events::PinTargetArea::QuickAccess;
            res.pin_insert_index = gap->insert_index;
            return res;
        }
    }

    UpdateQuickAccessInsertIndicator(std::nullopt);

    const auto hit_idx = HitTestEntryIndex(local_pt);
    if (hit_idx.has_value()) {
        const SidebarEntry& entry = entries_[*hit_idx];
        if (entry.kind == SidebarItemKind::RecycleBin) {
            res.kind = shell_view::DropEntityKind::RecycleBinItem;
            res.target_path = shell_view::kVirtualPathRecycleBin;
            res.target_display_name = entry.display_name;
            return res;
        }
        if (entry.kind == SidebarItemKind::QuickAccessFolder) {
            res.kind = shell_view::DropEntityKind::SubFolderItem;
            res.target_path = entry.target_path;
            res.target_display_name = entry.display_name;
            return res;
        }
        if (entry.kind == SidebarItemKind::DriveVolume ||
            entry.kind == SidebarItemKind::TreeDirectory) {
            res.kind = shell_view::DropEntityKind::SubFolderItem;
            res.target_path = entry.target_path;
            res.target_display_name = entry.display_name;
            if (entry.has_chevron && !entry.is_expanded) {
                res.hover_dwell_id =
                    kNavHoverDwellTagPrefix | (ComputeTreeNodeKey(entry.target_path) & 0x00FFFFFFFFFFFFFFULL);
            }
            return res;
        }
        if (entry.kind == SidebarItemKind::ThisPcRoot) {
            res.target_display_name = entry.display_name;
            if (!this_pc_expanded_) {
                res.hover_dwell_id =
                    kNavHoverDwellTagPrefix | (ComputeTreeNodeKey(shell_view::kVirtualPathThisPc) & 0x00FFFFFFFFFFFFFFULL);
            }
            return res;
        }
        if (entry.kind == SidebarItemKind::QuickAccessRoot) {
            if (can_pin_quick_access) {
                res.kind = shell_view::DropEntityKind::PinTargetArea;
                res.pin_area = events::PinTargetArea::QuickAccess;
                res.pin_insert_index = 0;
            }
            return res;
        }
    }

    return res;
}

bool NavigationSidebarView::HandleHoverDwellTrigger(uint64_t hover_dwell_id) {
    if ((hover_dwell_id & 0xFF00000000000000ULL) != kNavHoverDwellTagPrefix) {
        return false;
    }
    const uint64_t target_low = hover_dwell_id & 0x00FFFFFFFFFFFFFFULL;
    for (size_t i = 0; i < entries_.size(); ++i) {
        const SidebarEntry& entry = entries_[i];
        if (entry.target_path.empty()) {
            continue;
        }
        if ((ComputeTreeNodeKey(entry.target_path) & 0x00FFFFFFFFFFFFFFULL) != target_low) {
            continue;
        }
        // Hovering dragged files over a collapsed tree node auto-expands its folder tree!
        if ((entry.kind == SidebarItemKind::DriveVolume ||
             entry.kind == SidebarItemKind::TreeDirectory) &&
            entry.has_chevron && !entry.is_expanded) {
            SetTreeNodeExpanded(entry.target_path, true);
            return true;
        }
        if (entry.kind == SidebarItemKind::ThisPcRoot && !this_pc_expanded_) {
            this_pc_expanded_ = true;
            RebuildVisibleEntries();
            return true;
        }
    }
    return false;
}

bool NavigationSidebarView::BeginInlineRenameForEntry(const SidebarEntry& entry) {
    const float sb_reserve =
        (v_scrollbar_ && v_scrollbar_->IsScrollable())
            ? ui::ScrollBarControl::kTrackSlotThicknessDip
            : 4.0f;
    const float max_right = (std::max)(
        24.0f,
        (std::min)(entry.row_rect_local.right - 2.0f, GetLocalBounds().Width() - sb_reserve - 2.0f));
    const float min_left = entry.row_rect_local.left + 4.0f;
    const float desired_left = entry.text_left_local - 4.0f;
    const float min_usable_w = (std::min)(72.0f, (std::max)(24.0f, max_right - min_left));
    const float edit_left = std::clamp(desired_left, min_left, (std::max)(min_left, max_right - min_usable_w));
    const float edit_w = (std::max)(24.0f, max_right - edit_left);
    const RectF edit_bounds = RectF::FromXYWH(
        edit_left,
        entry.row_rect_local.top + 2.0f,
        edit_w,
        entry.row_rect_local.Height() - 4.0f);

    if (entry.kind == SidebarItemKind::DriveVolume &&
        entry.drive_type != DRIVE_REMOTE &&
        entry.drive_type != DRIVE_CDROM) {
        shell_view::InlineRenameTarget target{};
        target.full_path_or_id = entry.target_path;
        const size_t paren = entry.display_name.rfind(L" (");
        target.raw_file_name = (paren != std::wstring::npos)
            ? entry.display_name.substr(0, paren)
            : entry.display_name;
        target.edit_bounds_dip = edit_bounds;
        target.is_directory = true;
        target.is_pinned_item_only = false;
        return rename_controller_.BeginRename(target, this);
    }

    if (entry.kind == SidebarItemKind::TreeDirectory && !entry.target_path.empty()) {
        shell_view::InlineRenameTarget target{};
        target.full_path_or_id = entry.target_path;
        target.raw_file_name = entry.display_name;
        target.edit_bounds_dip = edit_bounds;
        target.is_directory = true;
        target.is_pinned_item_only = false;
        return rename_controller_.BeginRename(target, this);
    }

    return false;
}

bool NavigationSidebarView::BeginInlineRenameActiveItem() {
    // Prefer TreeDirectory or DriveVolume over QuickAccessFolder if active_path_ matches a physical folder,
    // or rename whichever active entry is visible.
    for (const auto& entry : entries_) {
        if (!entry.target_path.empty() && PathsMatch(entry.target_path, active_path_)) {
            if (BeginInlineRenameForEntry(entry)) {
                return true;
            }
        }
    }
    return false;
}

// ============================================================================
// Painting & Mouse / Keyboard Events
// ============================================================================

void NavigationSidebarView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local_bounds = GetLocalBounds();
    ID2D1SolidColorBrush* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle);
    if (border_brush != nullptr) {
        ctx.dc->DrawLine(
            D2D1::Point2F(local_bounds.right - 1.0f, local_bounds.top),
            D2D1::Point2F(local_bounds.right - 1.0f, local_bounds.bottom),
            border_brush,
            1.0f);
    }

    for (size_t i = 0; i < entries_.size(); ++i) {
        const SidebarEntry& entry = entries_[i];
        const RectF& rc = entry.row_rect_local;

        // Subtle group separator above "This PC" and "Recycle Bin" roots
        if (i > 0 &&
            (entry.kind == SidebarItemKind::ThisPcRoot ||
             entry.kind == SidebarItemKind::RecycleBin) &&
            border_brush != nullptr) {
            const float sep_y = rc.top - 4.5f;
            if (sep_y >= 0.0f && sep_y <= local_bounds.Height()) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(rc.left + 6.0f, sep_y),
                    D2D1::Point2F(rc.right - 6.0f, sep_y),
                    border_brush,
                    1.0f);
            }
        }

        if (rc.bottom < 0.0f || rc.top > local_bounds.Height()) {
            continue;
        }

        const bool is_active =
            (!entry.target_path.empty() && PathsMatch(entry.target_path, active_path_));
        const bool is_hov = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_prs = (pressed_index_.has_value() && *pressed_index_ == i && !pressed_on_chevron_);
        const bool is_cut_ghost =
            (entry.kind == SidebarItemKind::TreeDirectory &&
             file_op_engine_ != nullptr &&
             file_op_engine_->IsPathInCutGhostState(entry.target_path));
        const float item_opacity = is_cut_ghost ? 0.50f : 1.0f;

        if (is_active || is_hov || is_prs) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                6.0f,
                6.0f);
            const ThemeBrushRole fill_role = is_prs
                ? ThemeBrushRole::PressedOverlay
                : (is_active ? ThemeBrushRole::SelectionFill : ThemeBrushRole::HoverOverlay);
            if (auto* b = ctx.brushes->GetBrush(fill_role)) {
                ctx.dc->FillRoundedRectangle(rr, b);
            }
        }

        if (is_active) {
            if (auto* accent = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(rc.left + 2.0f, rc.top + 8.0f, rc.left + 5.0f, rc.bottom - 8.0f),
                    accent);
            }
        }

        // Expand/Collapse Chevron
        if (entry.has_chevron && !entry.chevron_rect_local.IsEmpty()) {
            const bool chev_hov = is_hov && hovered_chevron_;
            if (chev_hov) {
                if (auto* hov_b = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                entry.chevron_rect_local.left,
                                entry.chevron_rect_local.top,
                                entry.chevron_rect_local.right,
                                entry.chevron_rect_local.bottom),
                            4.0f,
                            4.0f),
                        hov_b);
                }
            }
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                entry.is_expanded ? FluentIconGlyph::ChevronDown : FluentIconGlyph::ChevronRight,
                entry.chevron_rect_local,
                chev_hov ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary,
                10.0f);
        }

        // Crisp 16 DIP Fluent / Colored Section Icon
        const float icon_left = entry.text_left_local - 26.0f;
        const RectF icon_rc = RectF::FromXYWH(icon_left, rc.top, 20.0f, rc.Height());
        const ColorRgba txt_pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const bool is_dark_theme = (txt_pri_col.r > 0.5f);

        ColorRgba icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        switch (entry.icon_glyph) {
            case FluentIconGlyph::Pinned:
                icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                break;
            case FluentIconGlyph::DesktopMonitor:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#4CC2FF") : ColorRgba::FromHex("#0078D4");
                break;
            case FluentIconGlyph::Download:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#24C6DC") : ColorRgba::FromHex("#0097A7");
                break;
            case FluentIconGlyph::Document:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#6EA8FE") : ColorRgba::FromHex("#2B6CB0");
                break;
            case FluentIconGlyph::Pictures:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#B784FF") : ColorRgba::FromHex("#7B2CBF");
                break;
            case FluentIconGlyph::MusicNote:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#FF7B89") : ColorRgba::FromHex("#D6336C");
                break;
            case FluentIconGlyph::Video:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#FF9E5E") : ColorRgba::FromHex("#D9531E");
                break;
            case FluentIconGlyph::Folder:
            case FluentIconGlyph::FolderOpen:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#F5BA45") : ColorRgba::FromHex("#D9961A");
                break;
            case FluentIconGlyph::ThisPC:
            case FluentIconGlyph::HardDrive:
            case FluentIconGlyph::NetworkGlobe:
                icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                break;
            case FluentIconGlyph::RecycleBinEmpty:
                icon_col = is_active
                    ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                    : ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
                break;
            default:
                if (is_active) {
                    icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                }
                break;
        }
        icon_col.a *= item_opacity * ctx.accumulated_opacity;
        if (auto* icon_b = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                entry.icon_glyph,
                icon_rc,
                icon_b,
                16.0f);
        }

        // Entry label text (suppress underneath InlineRenameController edit box when actively renaming)
        const bool is_renaming_entry =
            rename_controller_.IsRenaming() &&
            entry.kind != SidebarItemKind::QuickAccessFolder &&
            !entry.target_path.empty() &&
            _wcsicmp(rename_controller_.GetActiveTarget().full_path_or_id.c_str(), entry.target_path.c_str()) == 0;
        const float text_left = entry.text_left_local;
        const float text_w = (std::max)(0.0f, rc.right - text_left - 6.0f);
        if (text_w > 4.0f && !is_renaming_entry) {
            const TextFormatRole fmt_role = TextFormatRole::Body;
            auto layout = ctx.brushes->CreateTextLayout(
                entry.display_name,
                fmt_role,
                text_w,
                rc.Height(),
                true);
            if (layout) {
                const ThemeBrushRole txt_role =
                    (entry.kind == SidebarItemKind::QuickAccessRoot)
                        ? ThemeBrushRole::TextSecondary
                        : ThemeBrushRole::TextPrimary;
                ColorRgba txt_col = ctx.brushes->GetBrushColor(txt_role);
                txt_col.a *= item_opacity * ctx.accumulated_opacity;
                if (auto* fg = ctx.brushes->GetOrCreateSolidBrush(txt_col)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, rc.top),
                        layout.Get(),
                        fg,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
        }
    }

    // Crisp 2.0f DIP endpoint-free rounded capsule insertion bar aligned with row inner straight edges
    if (qa_insert_indicator_index_.has_value()) {
        ColorRgba acc_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        acc_col.a *= ctx.accumulated_opacity;
        if (auto* accent = ctx.brushes->GetOrCreateSolidBrush(acc_col)) {
            const float sb_reserve =
                (v_scrollbar_ && v_scrollbar_->IsScrollable()) ? 6.0f : 0.0f;
            const float pill_left = kHorizontalPaddingDip + 6.0f;
            const float pill_right =
                local_bounds.Width() - kHorizontalPaddingDip - sb_reserve - 6.0f;
            const float pill_h = (std::max)(1.0f, ui::LayoutEngine::SnapDipToPixel(2.0f, ctx.dpi));
            const float pill_top = ui::LayoutEngine::SnapDipToPixel(
                qa_insert_indicator_y_dip_ - pill_h * 0.5f,
                ctx.dpi);
            const float pill_bottom = pill_top + pill_h;
            if (pill_right > pill_left + 4.0f &&
                pill_bottom > 0.0f &&
                pill_top < local_bounds.Height()) {
                const float r = pill_h * 0.5f;
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(pill_left, pill_top, pill_right, pill_bottom),
                        r,
                        r),
                    accent);
            }
        }
    }
}

void NavigationSidebarView::OnMouseMove(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;

    if (v_scrollbar_ && v_scrollbar_->IsScrollable()) {
        v_scrollbar_->SetProximityExpanded((GetBounds().Width() - pt.x) <= 28.0f);
    }

    // Handle Quick Access vertical drag reordering
    if (is_reordering_quick_access_ &&
        reorder_source_entry_index_ < entries_.size()) {
        if (std::abs(pt.y - press_down_local_y_dip_) >= 6.0f) {
            const auto gap = HitTestQuickAccessInsertGap(pt, true);
            const size_t src_qa_idx = entries_[reorder_source_entry_index_].quick_access_index;
            if (gap.has_value() &&
                gap->insert_index != src_qa_idx &&
                gap->insert_index != (src_qa_idx + 1)) {
                UpdateQuickAccessInsertIndicator(gap->insert_index, gap->indicator_y_dip);
            } else {
                UpdateQuickAccessInsertIndicator(std::nullopt);
            }
        } else {
            UpdateQuickAccessInsertIndicator(std::nullopt);
        }
        event.handled = true;
        return;
    }

    if (!is_reordering_quick_access_ && qa_insert_indicator_index_.has_value()) {
        UpdateQuickAccessInsertIndicator(std::nullopt);
    }

    const auto new_hov = HitTestEntryIndex(pt);
    bool new_hov_chev = false;
    if (new_hov.has_value() && entries_[*new_hov].has_chevron &&
        entries_[*new_hov].chevron_rect_local.Contains(pt)) {
        new_hov_chev = true;
    }

    if (new_hov != hovered_index_ || new_hov_chev != hovered_chevron_) {
        hovered_index_ = new_hov;
        hovered_chevron_ = new_hov_chev;
        Invalidate();
    }
}

void NavigationSidebarView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (v_scrollbar_) {
        v_scrollbar_->SetProximityExpanded(false);
    }
    if (!is_reordering_quick_access_ && qa_insert_indicator_index_.has_value()) {
        qa_insert_indicator_index_.reset();
        Invalidate();
    }
    if (hovered_index_.has_value() || hovered_chevron_) {
        hovered_index_.reset();
        hovered_chevron_ = false;
        Invalidate();
    }
}

void NavigationSidebarView::OnMouseDown(ui::MouseEvent& event) {
    if (rename_controller_.IsRenaming()) {
        rename_controller_.CommitCurrentRename();
    }

    const auto hit_idx = HitTestEntryIndex(event.local_pos_dip);
    if (!hit_idx.has_value()) {
        return;
    }

    const SidebarEntry& hit_entry = entries_[*hit_idx];

    if (event.button == ui::MouseButton::Middle) {
        if (on_navigate_ && !hit_entry.target_path.empty()) {
            on_navigate_(hit_entry.target_path, SidebarOpenDisposition::NewBackgroundTab);
        }
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        if (hit_entry.kind != SidebarItemKind::QuickAccessRoot &&
            GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
            POINT screen_pt{
                DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
                DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
            ::ClientToScreen(GetHost()->GetHwnd(), &screen_pt);
            ShowEntryContextMenu(*hit_idx, PointI{screen_pt.x, screen_pt.y});
        }
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Left) {
        pressed_index_ = *hit_idx;
        pressed_on_chevron_ =
            hit_entry.has_chevron && hit_entry.chevron_rect_local.Contains(event.local_pos_dip);
        press_down_local_y_dip_ = event.local_pos_dip.y;
        if (hit_entry.kind == SidebarItemKind::QuickAccessFolder && !pressed_on_chevron_) {
            is_reordering_quick_access_ = true;
            reorder_source_entry_index_ = *hit_idx;
        }
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void NavigationSidebarView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left) {
        return;
    }

    const bool was_reordering =
        is_reordering_quick_access_ &&
        std::abs(event.local_pos_dip.y - press_down_local_y_dip_) >= 6.0f;
    const auto insert_gap_idx = qa_insert_indicator_index_;
    is_reordering_quick_access_ = false;
    qa_insert_indicator_index_.reset();

    if (was_reordering &&
        insert_gap_idx.has_value() &&
        reorder_source_entry_index_ < entries_.size() &&
        entries_[reorder_source_entry_index_].kind == SidebarItemKind::QuickAccessFolder &&
        pinned_mgr_ != nullptr) {
        const std::wstring source_path = entries_[reorder_source_entry_index_].target_path;
        (void)pinned_mgr_->InsertOrMoveQuickAccessItem(source_path, *insert_gap_idx);
        RebuildVisibleEntries();
    }

    const auto hit_idx = HitTestEntryIndex(event.local_pos_dip);
    const auto prev_pressed = pressed_index_;
    const bool was_chevron_press = pressed_on_chevron_;
    pressed_index_.reset();
    pressed_on_chevron_ = false;
    ReleaseMouseCapture();
    Invalidate();

    if (!was_reordering && prev_pressed.has_value() && hit_idx == prev_pressed &&
        *hit_idx < entries_.size()) {
        const SidebarEntry& entry = entries_[*hit_idx];
        const bool released_on_chevron =
            entry.has_chevron && entry.chevron_rect_local.Contains(event.local_pos_dip);

        if (entry.kind == SidebarItemKind::QuickAccessRoot ||
            (was_chevron_press && released_on_chevron)) {
            ToggleEntryExpanded(*hit_idx);
            event.handled = true;
            return;
        }

        if (!was_chevron_press && on_navigate_ && !entry.target_path.empty()) {
            SidebarOpenDisposition disp = SidebarOpenDisposition::CurrentTab;
            if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift)) {
                disp = SidebarOpenDisposition::NewWindow;
            } else if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
                disp = SidebarOpenDisposition::NewBackgroundTab;
            }
            on_navigate_(entry.target_path, disp);
        }
    }
    event.handled = true;
}

void NavigationSidebarView::OnMouseDoubleClick(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left) {
        return;
    }
    const auto hit_idx = HitTestEntryIndex(event.local_pos_dip);
    if (!hit_idx.has_value()) {
        return;
    }
    const SidebarEntry& entry = entries_[*hit_idx];
    // Double-clicking a drive, folder, or This PC label toggles its tree expansion!
    if ((entry.kind == SidebarItemKind::ThisPcRoot ||
         entry.kind == SidebarItemKind::DriveVolume ||
         entry.kind == SidebarItemKind::TreeDirectory) &&
        !entry.chevron_rect_local.Contains(event.local_pos_dip)) {
        ToggleEntryExpanded(*hit_idx);
        event.handled = true;
    }
}

void NavigationSidebarView::OnMouseWheel(ui::MouseEvent& event) {
    if (v_scrollbar_ && v_scrollbar_->IsScrollable()) {
        const float next_offset = std::clamp(
            scroll_offset_y_dip_ - event.wheel_delta * 48.0f,
            0.0f,
            v_scrollbar_->GetMaxScrollOffset());
        if (std::abs(next_offset - scroll_offset_y_dip_) > 0.1f) {
            if (rename_controller_.IsRenaming()) {
                rename_controller_.CommitCurrentRename();
                if (rename_controller_.IsRenaming()) {
                    event.handled = true;
                    return;
                }
            }
            scroll_offset_y_dip_ = next_offset;
            LayoutEntryRects();
            Invalidate();
        }
        event.handled = true;
    }
}

void NavigationSidebarView::OnMouseCaptureLost() {
    is_reordering_quick_access_ = false;
    qa_insert_indicator_index_.reset();
    if (pressed_index_.has_value() || pressed_on_chevron_) {
        pressed_index_.reset();
        pressed_on_chevron_ = false;
    }
    Invalidate();
}

bool NavigationSidebarView::OpenPropertiesForActiveEntry() {
    if (entries_.empty() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return false;
    }
    std::optional<size_t> active_idx;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].target_path.empty() && PathsMatch(entries_[i].target_path, active_path_)) {
            active_idx = i;
            break;
        }
    }
    if (!active_idx.has_value()) {
        return false;
    }

    const SidebarEntry& cur = entries_[*active_idx];
    const HWND hwnd = GetHost()->GetHwnd();

    if (cur.kind == SidebarItemKind::ThisPcRoot) {
        os::ProcessLauncher::OpenUriAsync(L"ms-settings:about");
        return true;
    }
    if (file_op_engine_ == nullptr) {
        return false;
    }
    if (cur.kind == SidebarItemKind::RecycleBin) {
        file_op_engine_->ShowNativePropertiesDialogAsync(
            {std::wstring(shell_view::kClsidRecycleBin)}, hwnd);
        return true;
    }
    if (cur.kind == SidebarItemKind::QuickAccessFolder) {
        const std::wstring effective_folder =
            (cur.target_path == shell_view::kVirtualPathDesktop)
                ? ((desktop_model_ != nullptr && !desktop_model_->GetPersonalDesktopPath().empty())
                       ? desktop_model_->GetPersonalDesktopPath().wstring()
                       : QueryKnownFolderSafe(FOLDERID_Desktop))
                : cur.target_path;
        if (!effective_folder.empty()) {
            file_op_engine_->ShowNativePropertiesDialogAsync({effective_folder}, hwnd);
            return true;
        }
        return false;
    }
    if (cur.kind == SidebarItemKind::DriveVolume || cur.kind == SidebarItemKind::TreeDirectory) {
        if (!cur.target_path.empty()) {
            file_op_engine_->ShowNativePropertiesDialogAsync({cur.target_path}, hwnd);
            return true;
        }
    }
    return false;
}

void NavigationSidebarView::OnKeyDown(ui::KeyEvent& event) {
    if (rename_controller_.IsRenaming() && rename_controller_.HandleKeyDown(event)) {
        return;
    }
    if (event.virtual_key == VK_ESCAPE && CancelActiveReorder()) {
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_F2) {
        if (BeginInlineRenameActiveItem()) {
            event.handled = true;
        }
        return;
    }

    // Keyboard tree navigation & file shortcuts
    if (entries_.empty()) {
        return;
    }
    std::optional<size_t> active_idx;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].target_path.empty() && PathsMatch(entries_[i].target_path, active_path_)) {
            active_idx = i;
            break;
        }
    }
    if (!active_idx.has_value()) {
        return;
    }

    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);
    const SidebarEntry cur = entries_[*active_idx];
    const HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;

    if (event.virtual_key == VK_RETURN) {
        if (alt && !ctrl && !shift) {
            if (OpenPropertiesForActiveEntry()) {
                event.handled = true;
            }
            return;
        }
        if (!alt && !cur.target_path.empty() && on_navigate_) {
            const SidebarOpenDisposition disp =
                ctrl ? SidebarOpenDisposition::NewBackgroundTab
                     : (shift ? SidebarOpenDisposition::NewWindow : SidebarOpenDisposition::CurrentTab);
            on_navigate_(cur.target_path, disp);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_DELETE && !ctrl && !alt) {
        if (cur.kind == SidebarItemKind::TreeDirectory &&
            file_op_engine_ != nullptr && !cur.target_path.empty()) {
            if (IsPathEqualOrDescendant(active_path_, cur.target_path) && on_navigate_) {
                const std::wstring parent = TabBarController::ResolveParentPath(cur.target_path);
                if (!parent.empty()) {
                    on_navigate_(parent, SidebarOpenDisposition::CurrentTab);
                }
            }
            std::weak_ptr<ui::Widget> weak_self = weak_from_this();
            const std::wstring target_path = cur.target_path;
            file_op_engine_->DeleteItemsAsync(
                {target_path},
                shift,
                hwnd,
                [weak_self, target_path](const Result<shell_view::FileOperationOutcome>& res) {
                    if (auto locked = weak_self.lock()) {
                        if (res.IsOk() && res.Value().succeeded) {
                            auto* self = static_cast<NavigationSidebarView*>(locked.get());
                            self->tree_nodes_.erase(ComputeTreeNodeKey(target_path));
                            self->RefreshParentTreeNodeOfPath(target_path);
                        }
                    }
                });
            event.handled = true;
        }
        return;
    }

    if (ctrl && !alt && !shift) {
        if (event.virtual_key == 'C' &&
            cur.kind == SidebarItemKind::TreeDirectory &&
            file_op_engine_ != nullptr && !cur.target_path.empty()) {
            const std::wstring p = cur.target_path;
            (void)file_op_engine_->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), false, hwnd);
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'X' &&
            cur.kind == SidebarItemKind::TreeDirectory &&
            file_op_engine_ != nullptr && !cur.target_path.empty()) {
            const std::wstring p = cur.target_path;
            (void)file_op_engine_->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), true, hwnd);
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'V' &&
            file_op_engine_ != nullptr &&
            shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
            std::wstring dest_path;
            if (cur.kind == SidebarItemKind::DriveVolume && cur.drive_type != DRIVE_CDROM) {
                dest_path = cur.target_path;
            } else if (cur.kind == SidebarItemKind::TreeDirectory) {
                dest_path = cur.target_path;
            } else if (cur.kind == SidebarItemKind::QuickAccessFolder) {
                dest_path =
                    (cur.target_path == shell_view::kVirtualPathDesktop)
                        ? ((desktop_model_ != nullptr && !desktop_model_->GetPersonalDesktopPath().empty())
                               ? desktop_model_->GetPersonalDesktopPath().wstring()
                               : QueryKnownFolderSafe(FOLDERID_Desktop))
                        : cur.target_path;
            }
            if (!dest_path.empty()) {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)file_op_engine_->PasteFilesFromClipboardAsync(dest_path, valid_owner);
                event.handled = true;
                return;
            }
        }
    }

    if (event.virtual_key == VK_RIGHT) {
        if (cur.has_chevron && !cur.is_expanded) {
            ToggleEntryExpanded(*active_idx);
            event.handled = true;
        }
    } else if (event.virtual_key == VK_LEFT) {
        if (cur.has_chevron && cur.is_expanded) {
            ToggleEntryExpanded(*active_idx);
            event.handled = true;
        } else if (cur.kind == SidebarItemKind::TreeDirectory ||
                   cur.kind == SidebarItemKind::DriveVolume) {
            const std::wstring parent = TabBarController::ResolveParentPath(cur.target_path);
            if (!parent.empty() && on_navigate_) {
                on_navigate_(parent, SidebarOpenDisposition::CurrentTab);
                event.handled = true;
            }
        }
    } else if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
        const int64_t step = (event.virtual_key == VK_DOWN) ? 1 : -1;
        int64_t next = static_cast<int64_t>(*active_idx) + step;
        while (next >= 0 && next < static_cast<int64_t>(entries_.size())) {
            const auto& cand = entries_[static_cast<size_t>(next)];
            if (!cand.target_path.empty()) {
                if (on_navigate_) {
                    on_navigate_(cand.target_path, SidebarOpenDisposition::CurrentTab);
                }
                event.handled = true;
                break;
            }
            next += step;
        }
    }
}

// ============================================================================
// Sidebar Context Menu Matrix (Quick Access, This PC, Drives, Tree Folders, Recycle Bin)
// ============================================================================

void NavigationSidebarView::ShowEntryContextMenu(size_t entry_index, PointI screen_pt) {
    if (entry_index >= entries_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const SidebarEntry entry = entries_[entry_index];
    const HWND hwnd = GetHost()->GetHwnd();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    shell_view::PinnedItemsManager* pinned_mgr = pinned_mgr_;
    shell_view::DesktopNamespaceModel* desktop_model = desktop_model_;
    shell_view::FileOperationEngine* file_op = file_op_engine_;
    core::ThreadPool* thread_pool = thread_pool_;
    core::EventBus* ev_bus = event_bus_;
    core::RenderEngine* render_engine =
        (GetHost() != nullptr && GetHost()->GetRenderEngine() != nullptr)
            ? GetHost()->GetRenderEngine()
            : (context_menu_host_ != nullptr ? context_menu_host_->GetRenderEngine() : nullptr);

    auto make_pin_start_item = [pinned_mgr, is_en](
                                   const std::wstring& target,
                                   const std::wstring& label_override = {}) -> std::optional<ui::PopupMenuItem> {
        if (pinned_mgr == nullptr || target.empty()) {
            return std::nullopt;
        }
        const bool pinned = pinned_mgr->IsPinned(events::PinTargetArea::StartMenu, target);
        ui::PopupMenuItem it{};
        it.label = pinned ? (is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定"))
                          : (is_en ? L"Pin to Start" : ZhUiC(L"固定到开始菜单"));
        it.icon = pinned ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
        it.on_invoke = [pinned_mgr, target, label_override]() {
            (void)pinned_mgr->TogglePinItem(events::PinTargetArea::StartMenu, target, label_override);
        };
        return it;
    };

    std::vector<ui::PopupMenuItem> items;

    // Optional Expand / Collapse item for expandable tree nodes (This PC, Drive, TreeDirectory)
    if (entry.has_chevron &&
        (entry.kind == SidebarItemKind::ThisPcRoot ||
         entry.kind == SidebarItemKind::DriveVolume ||
         entry.kind == SidebarItemKind::TreeDirectory)) {
        ui::PopupMenuItem exp_it{};
        exp_it.label = entry.is_expanded
            ? (is_en ? L"Collapse" : ZhUiC(L"折叠"))
            : (is_en ? L"Expand" : ZhUiC(L"展开"));
        exp_it.icon = entry.is_expanded
            ? core::FluentIconGlyph::ChevronDown
            : core::FluentIconGlyph::ChevronRight;
        exp_it.on_invoke = [weak_self, kind = entry.kind, path = entry.target_path, cur_exp = entry.is_expanded]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                if (kind == SidebarItemKind::ThisPcRoot) {
                    self->this_pc_expanded_ = !cur_exp;
                    self->RebuildVisibleEntries();
                } else {
                    self->SetTreeNodeExpanded(path, !cur_exp);
                }
            }
        };
        items.push_back(std::move(exp_it));
    }

    {
        ui::PopupMenuItem open_cur{};
        open_cur.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_cur.shortcut_hint = L"Enter";
        open_cur.icon = (entry.kind == SidebarItemKind::RecycleBin)
                            ? core::FluentIconGlyph::FolderOpen
                            : entry.icon_glyph;
        open_cur.on_invoke = [weak_self, path = entry.target_path]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                if (self->on_navigate_) {
                    self->on_navigate_(path, SidebarOpenDisposition::CurrentTab);
                }
            }
        };
        items.push_back(std::move(open_cur));
    }
    {
        ui::PopupMenuItem open_tab{};
        open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
        open_tab.icon = core::FluentIconGlyph::Add;
        open_tab.on_invoke = [weak_self, path = entry.target_path]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                if (self->on_navigate_) {
                    self->on_navigate_(path, SidebarOpenDisposition::NewForegroundTab);
                }
            }
        };
        items.push_back(std::move(open_tab));
    }
    {
        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [weak_self, path = entry.target_path]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                if (self->on_navigate_) {
                    self->on_navigate_(path, SidebarOpenDisposition::NewWindow);
                }
            }
        };
        items.push_back(std::move(open_win));
    }

    if (entry.kind == SidebarItemKind::QuickAccessFolder ||
        entry.kind == SidebarItemKind::TreeDirectory) {
        const std::wstring term_dir =
            (entry.kind == SidebarItemKind::QuickAccessFolder &&
             entry.target_path == shell_view::kVirtualPathDesktop)
                ? ((desktop_model != nullptr && !desktop_model->GetPersonalDesktopPath().empty())
                       ? desktop_model->GetPersonalDesktopPath().wstring()
                       : QueryKnownFolderSafe(FOLDERID_Desktop))
                : entry.target_path;
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [term_dir]() {
            shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(term_dir);
        };
        items.push_back(std::move(term_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    auto make_rename_item = [weak_self, entry, is_en]() {
        ui::PopupMenuItem ren{};
        ren.label = is_en ? L"Rename" : ZhUiC(L"重命名");
        ren.shortcut_hint = L"F2";
        ren.icon = core::FluentIconGlyph::Rename;
        ren.on_invoke = [weak_self, entry]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                for (const auto& cur : self->entries_) {
                    if (cur.kind == entry.kind && PathsMatch(cur.target_path, entry.target_path)) {
                        (void)self->BeginInlineRenameForEntry(cur);
                        return;
                    }
                }
                (void)self->BeginInlineRenameForEntry(entry);
            }
        };
        return ren;
    };

    auto make_new_folder_item = [weak_self, file_op, hwnd, is_en](const std::wstring& parent_dir) {
        ui::PopupMenuItem nf{};
        nf.label = is_en ? L"New folder" : ZhUiC(L"新建文件夹");
        nf.icon = core::FluentIconGlyph::NewFolder;
        nf.on_invoke = [weak_self, file_op, hwnd, parent_dir, is_en]() {
            if (file_op == nullptr || parent_dir.empty()) {
                return;
            }
            file_op->CreateNewItemAsync(
                parent_dir,
                is_en ? L"New folder" : ZhUiC(L"新建文件夹"),
                true,
                hwnd,
                [weak_self, parent_dir](const Result<shell_view::FileOperationOutcome>& res) {
                    if (auto locked = weak_self.lock()) {
                        if (res.IsOk() && res.Value().succeeded) {
                            auto* self = static_cast<NavigationSidebarView*>(locked.get());
                            self->SetTreeNodeExpanded(parent_dir, true);
                            self->RequestTreeSubfoldersAsync(parent_dir, true);
                        }
                    }
                });
        };
        return nf;
    };

    if (entry.kind == SidebarItemKind::QuickAccessFolder) {
        if (pinned_mgr != nullptr) {
            ui::PopupMenuItem unpin_qa{};
            unpin_qa.label = is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定");
            unpin_qa.icon = core::FluentIconGlyph::Unpin;
            unpin_qa.on_invoke = [weak_self, pinned_mgr, path = entry.target_path]() {
                (void)pinned_mgr->UnpinItem(events::PinTargetArea::QuickAccess, path);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
            };
            items.push_back(std::move(unpin_qa));
        }

        const std::wstring effective_folder =
            (entry.target_path == shell_view::kVirtualPathDesktop)
                ? ((desktop_model != nullptr && !desktop_model->GetPersonalDesktopPath().empty())
                       ? desktop_model->GetPersonalDesktopPath().wstring()
                       : QueryKnownFolderSafe(FOLDERID_Desktop))
                : entry.target_path;

        if (auto pin_start = make_pin_start_item(effective_folder, entry.display_name)) {
            items.push_back(std::move(*pin_start));
        }

        if (auto send_to = shell_view::NativeContextMenuHost::BuildSendToSubmenuItem(
                std::span<const std::wstring>(&effective_folder, 1),
                hwnd,
                thread_pool,
                file_op,
                desktop_model,
                render_engine)) {
            items.push_back(std::move(*send_to));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, effective_folder, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync({effective_folder}, hwnd);
                }
            };
            items.push_back(std::move(prop_it));
        }
    } else if (entry.kind == SidebarItemKind::ThisPcRoot) {
        {
            ui::PopupMenuItem mgmt{};
            mgmt.label = is_en ? L"Manage" : ZhUiC(L"管理");
            mgmt.icon = core::FluentIconGlyph::ShieldAdmin;
            mgmt.on_invoke = []() {
                os::LaunchRequest req{};
                req.target = L"compmgmt.msc";
                req.kind = os::LaunchTargetKind::Win32App;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            };
            items.push_back(std::move(mgmt));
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
            const auto alive = alive_token_;
            ui::PopupMenuItem map_drv{};
            map_drv.label = is_en ? L"Map network drive..." : ZhUiC(L"映射网络驱动器...");
            map_drv.icon = core::FluentIconGlyph::NetworkGlobe;
            map_drv.on_invoke = [weak_self, alive, thread_pool, ev_bus, hwnd]() {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (thread_pool != nullptr && thread_pool->IsRunning()) {
                    thread_pool->SubmitSta([weak_self, alive, ev_bus, hwnd]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (::WNetConnectionDialog(hwnd, RESOURCETYPE_DISK) == NO_ERROR &&
                            alive->load(std::memory_order_acquire) &&
                            ev_bus != nullptr) {
                            ev_bus->PostCallbackToMainThread([weak_self, alive]() {
                                if (!alive || !alive->load(std::memory_order_acquire)) {
                                    return;
                                }
                                if (auto locked = weak_self.lock()) {
                                    static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
                                }
                            });
                        }
                    });
                }
            };
            items.push_back(std::move(map_drv));
        }
        {
            const auto alive = alive_token_;
            ui::PopupMenuItem disc_drv{};
            disc_drv.label = is_en ? L"Disconnect network drive..." : ZhUiC(L"断开网络驱动器...");
            disc_drv.icon = core::FluentIconGlyph::NetworkDisconnect;
            disc_drv.on_invoke = [weak_self, alive, thread_pool, ev_bus, hwnd]() {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (thread_pool != nullptr && thread_pool->IsRunning()) {
                    thread_pool->SubmitSta([weak_self, alive, ev_bus, hwnd]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        if (::WNetDisconnectDialog(hwnd, RESOURCETYPE_DISK) == NO_ERROR &&
                            alive->load(std::memory_order_acquire) &&
                            ev_bus != nullptr) {
                            ev_bus->PostCallbackToMainThread([weak_self, alive]() {
                                if (!alive || !alive->load(std::memory_order_acquire)) {
                                    return;
                                }
                                if (auto locked = weak_self.lock()) {
                                    static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
                                }
                            });
                        }
                    });
                }
            };
            items.push_back(std::move(disc_drv));
        }

        if (auto pin_start = make_pin_start_item(shell_view::kVirtualPathThisPc)) {
            items.push_back(std::move(*pin_start));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = []() { os::ProcessLauncher::OpenUriAsync(L"ms-settings:about"); };
            items.push_back(std::move(prop_it));
        }
    } else if (entry.kind == SidebarItemKind::DriveVolume) {
        if (entry.drive_type == DRIVE_REMOVABLE && entry.drive_letter != 0) {
            ui::PopupMenuItem eject_it{};
            eject_it.label = is_en ? L"Eject" : ZhUiC(L"安全弹出");
            eject_it.icon = core::FluentIconGlyph::ArrowUp;
            eject_it.on_invoke = [weak_self, letter = entry.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->EjectRemovableDriveAsync(letter);
                }
            };
            items.push_back(std::move(eject_it));
        } else if (entry.drive_type == DRIVE_CDROM && entry.drive_letter != 0) {
            ui::PopupMenuItem eject_it{};
            eject_it.label = is_en ? L"Eject" : ZhUiC(L"弹出");
            eject_it.icon = core::FluentIconGlyph::ArrowUp;
            eject_it.on_invoke = [weak_self, letter = entry.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->EjectRemovableDriveAsync(letter);
                }
            };
            items.push_back(std::move(eject_it));
        }

        if (entry.drive_type == DRIVE_REMOTE && entry.drive_letter != 0) {
            ui::PopupMenuItem disc_it{};
            disc_it.label = is_en ? L"Disconnect" : ZhUiC(L"断开");
            disc_it.icon = core::FluentIconGlyph::NetworkDisconnect;
            disc_it.on_invoke = [weak_self, letter = entry.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->DisconnectNetworkDriveAsync(letter);
                }
            };
            items.push_back(std::move(disc_it));
        }

        if (entry.drive_type != DRIVE_CDROM &&
            file_op != nullptr &&
            shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)file_op->PasteFilesFromClipboardAsync(path, valid_owner);
            };
            items.push_back(std::move(paste_it));
        }

        {
            ui::PopupMenuItem term_it{};
            term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
            term_it.icon = core::FluentIconGlyph::Terminal;
            term_it.on_invoke = [path = entry.target_path]() {
                shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(path);
            };
            items.push_back(std::move(term_it));
        }

        if (entry.drive_type != DRIVE_CDROM) {
            items.push_back(make_new_folder_item(entry.target_path));
        }

        if (entry.drive_letter != 0 &&
            (entry.drive_type == DRIVE_FIXED || entry.drive_type == DRIVE_REMOVABLE)) {
            ui::PopupMenuItem clean_it{};
            clean_it.label = is_en ? L"Disk Cleanup" : ZhUiC(L"磁盘清理");
            clean_it.icon = core::FluentIconGlyph::Settings;
            clean_it.on_invoke = [letter = entry.drive_letter]() {
                os::LaunchRequest req{};
                req.target = L"cleanmgr.exe";
                req.arguments = std::wstring(L"/d ") + letter + L":";
                req.kind = os::LaunchTargetKind::Win32App;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            };
            items.push_back(std::move(clean_it));
        }

        if (entry.drive_type != DRIVE_REMOTE && entry.drive_type != DRIVE_CDROM) {
            items.push_back(make_rename_item());
        }

        if (pinned_mgr != nullptr) {
            const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, entry.target_path);
            ui::PopupMenuItem qa_it{};
            qa_it.label = in_qa ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                                : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
            qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
            qa_it.on_invoke = [weak_self, pinned_mgr, path = entry.target_path, name = entry.display_name]() {
                (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, path, name);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
            };
            items.push_back(std::move(qa_it));
        }
        if (auto pin_start = make_pin_start_item(entry.target_path, entry.display_name)) {
            items.push_back(std::move(*pin_start));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        if (entry.drive_letter >= L'A' && entry.drive_letter <= L'Z' &&
            entry.drive_type != DRIVE_REMOTE &&
            entry.drive_type != DRIVE_CDROM &&
            !IsSystemDriveLetter(entry.drive_letter)) {
            ui::PopupMenuItem fmt_it{};
            fmt_it.label = is_en ? L"Format..." : ZhUiC(L"格式化...");
            fmt_it.icon = core::FluentIconGlyph::Delete;
            fmt_it.is_danger = false;
            fmt_it.on_invoke = [thread_pool, hwnd, letter = entry.drive_letter]() {
                const UINT drive_num = static_cast<UINT>(letter - L'A');
                auto fn = [hwnd, drive_num]() {
                    (void)::SHFormatDrive(hwnd, drive_num, SHFMT_ID_DEFAULT, 0);
                };
                if (thread_pool != nullptr && thread_pool->IsRunning()) {
                    thread_pool->SubmitSta(std::move(fn));
                } else {
                    fn();
                }
            };
            items.push_back(std::move(fmt_it));
        }

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync({path}, hwnd);
                }
            };
            items.push_back(std::move(prop_it));
        }
    } else if (entry.kind == SidebarItemKind::TreeDirectory) {
        if (pinned_mgr != nullptr) {
            const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, entry.target_path);
            ui::PopupMenuItem qa_it{};
            qa_it.label = in_qa ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                                : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
            qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
            qa_it.on_invoke = [weak_self, pinned_mgr, path = entry.target_path, name = entry.display_name]() {
                (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, path, name);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
            };
            items.push_back(std::move(qa_it));
        }

        if (auto pin_start = make_pin_start_item(entry.target_path, entry.display_name)) {
            items.push_back(std::move(*pin_start));
        }

        items.push_back(make_new_folder_item(entry.target_path));

        if (auto send_to = shell_view::NativeContextMenuHost::BuildSendToSubmenuItem(
                std::span<const std::wstring>(&entry.target_path, 1),
                hwnd,
                thread_pool,
                file_op,
                desktop_model,
                render_engine)) {
            items.push_back(std::move(*send_to));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem cut_it{};
            cut_it.label = is_en ? L"Cut" : ZhUiC(L"剪切");
            cut_it.shortcut_hint = L"Ctrl+X";
            cut_it.icon = core::FluentIconGlyph::Cut;
            cut_it.on_invoke = [weak_self, file_op, path = entry.target_path, hwnd]() {
                if (file_op != nullptr) {
                    const std::wstring p = path;
                    (void)file_op->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), true, hwnd);
                }
                if (auto locked = weak_self.lock()) {
                    locked->Invalidate();
                }
            };
            items.push_back(std::move(cut_it));
        }
        {
            ui::PopupMenuItem copy_it{};
            copy_it.label = is_en ? L"Copy" : ZhUiC(L"复制");
            copy_it.shortcut_hint = L"Ctrl+C";
            copy_it.icon = core::FluentIconGlyph::Copy;
            copy_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                if (file_op != nullptr) {
                    const std::wstring p = path;
                    (void)file_op->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), false, hwnd);
                }
            };
            items.push_back(std::move(copy_it));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem del_it{};
            del_it.label = is_en ? L"Delete" : ZhUiC(L"删除");
            del_it.shortcut_hint = L"Del";
            del_it.icon = core::FluentIconGlyph::Delete;
            del_it.is_danger = false;
            del_it.on_invoke = [weak_self, file_op, path = entry.target_path, hwnd]() {
                if (file_op == nullptr || path.empty()) {
                    return;
                }
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
                    if (IsPathEqualOrDescendant(self->active_path_, path) && self->on_navigate_) {
                        const std::wstring parent = TabBarController::ResolveParentPath(path);
                        if (!parent.empty()) {
                            self->on_navigate_(parent, SidebarOpenDisposition::CurrentTab);
                        }
                    }
                }
                const bool perm = (::GetAsyncKeyState(VK_SHIFT) < 0);
                file_op->DeleteItemsAsync(
                    {path},
                    perm,
                    hwnd,
                    [weak_self, path](const Result<shell_view::FileOperationOutcome>& res) {
                        if (auto locked = weak_self.lock()) {
                            if (res.IsOk() && res.Value().succeeded) {
                                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                                self->tree_nodes_.erase(ComputeTreeNodeKey(path));
                                self->RefreshParentTreeNodeOfPath(path);
                            }
                        }
                    });
            };
            items.push_back(std::move(del_it));
        }

        items.push_back(make_rename_item());

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync({path}, hwnd);
                }
            };
            items.push_back(std::move(prop_it));
        }
    } else if (entry.kind == SidebarItemKind::RecycleBin) {
        {
            ui::PopupMenuItem empty_it{};
            empty_it.label = std::wstring(Tr(StringId::FileMgrEmptyRecycleBin));
            empty_it.icon = core::FluentIconGlyph::Delete;
            empty_it.is_enabled = !recycle_bin_empty_;
            empty_it.is_danger = false;
            empty_it.on_invoke = [file_op, hwnd]() {
                if (file_op != nullptr) {
                    file_op->EmptyRecycleBinAsync(hwnd, true);
                }
            };
            items.push_back(std::move(empty_it));
        }

        if (auto pin_start = make_pin_start_item(shell_view::kVirtualPathRecycleBin)) {
            items.push_back(std::move(*pin_start));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync(
                        {std::wstring(shell_view::kClsidRecycleBin)}, hwnd);
                }
            };
            items.push_back(std::move(prop_it));
        }
    }

    (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
}

void NavigationSidebarView::EjectRemovableDriveAsync(wchar_t drive_letter) {
    const wchar_t upper_letter = static_cast<wchar_t>(::towupper(drive_letter));
    if (on_before_eject_drive_) {
        on_before_eject_drive_(upper_letter);
    }

    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;

    auto task = [this, alive, ev_bus, drive_letter = upper_letter]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        const wchar_t root[4]{drive_letter, L':', L'\\', L'\0'};
        const bool is_cdrom = (::GetDriveTypeW(root) == DRIVE_CDROM);
        bool ejected = false;

        if (is_cdrom) {
            ejected = TryEjectCdRomDrive(drive_letter);
        } else {
            ejected = TryEjectViaCfgMgr32(drive_letter);

            if (!ejected) {
                wchar_t vol_dev[16]{};
                std::swprintf(vol_dev, std::size(vol_dev), L"\\\\.\\%c:", drive_letter);
                HANDLE hVol = ::CreateFileW(
                    vol_dev,
                    GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
                if (hVol != INVALID_HANDLE_VALUE) {
                    DWORD bytes_ret = 0;
                    if (::DeviceIoControl(hVol, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr) &&
                        ::DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &bytes_ret, nullptr)) {
                        PREVENT_MEDIA_REMOVAL pmr{};
                        pmr.PreventMediaRemoval = FALSE;
                        (void)::DeviceIoControl(
                            hVol,
                            IOCTL_STORAGE_MEDIA_REMOVAL,
                            &pmr,
                            sizeof(pmr),
                            nullptr,
                            0,
                            &bytes_ret,
                            nullptr);
                        ejected = (::DeviceIoControl(
                                       hVol,
                                       IOCTL_STORAGE_EJECT_MEDIA,
                                       nullptr,
                                       0,
                                       nullptr,
                                       0,
                                       &bytes_ret,
                                       nullptr) != FALSE);
                    }
                    ::CloseHandle(hVol);
                }
            }
        }

        std::wstring blocker_app;
        if (!ejected) {
            blocker_app = DiagnoseDriveLockingProcessViaRestartManager(drive_letter);
        }

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }

        if (ev_bus != nullptr) {
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            events::ShowMiniOsdEvent osd{};
            osd.kind = ejected ? events::MiniOsdKind::ToastWarning : events::MiniOsdKind::ToastError;
            osd.durationMs = 3500;
            if (ejected) {
                if (is_cdrom) {
                    osd.messageText = is_en
                        ? (std::wstring(L"Ejected drive (") + drive_letter + L":)")
                        : (std::wstring(ZhUi(L"已弹出驱动器 (")) + drive_letter + L":)");
                } else {
                    osd.messageText = is_en
                        ? (std::wstring(L"Safe to Remove Hardware (") + drive_letter + L":)")
                        : (std::wstring(ZhUi(L"可以安全地移除硬件 (")) + drive_letter + L":)");
                }
            } else if (!blocker_app.empty()) {
                osd.messageText = is_en
                    ? (L"Cannot eject: Device is in use by " + blocker_app)
                    : (std::wstring(ZhUi(L"无法弹出：设备正被 ")) + blocker_app + std::wstring(ZhUi(L" 占用")));
            } else {
                osd.messageText = is_en
                    ? (std::wstring(L"Cannot eject: Drive (") + drive_letter + L":) is currently in use")
                    : (std::wstring(ZhUi(L"无法弹出：设备 (")) + drive_letter + std::wstring(ZhUi(L":) 正在被占用")));
            }
            ev_bus->PostToMainThread(std::move(osd));
            ev_bus->PostCallbackToMainThread([this, alive]() {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                RefreshSidebarEntries();
            });
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(task));
    } else {
        task();
    }
}

void NavigationSidebarView::DisconnectNetworkDriveAsync(wchar_t drive_letter) {
    const wchar_t upper_letter = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper_letter < L'A' || upper_letter > L'Z') {
        return;
    }

    if (on_before_eject_drive_) {
        on_before_eject_drive_(upper_letter);
    }

    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;

    auto task = [this, alive, ev_bus, upper_letter]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        const wchar_t local_name[3]{upper_letter, L':', L'\0'};
        const DWORD rc = ::WNetCancelConnection2W(local_name, CONNECT_UPDATE_PROFILE, FALSE);

        if (!alive->load(std::memory_order_acquire) || ev_bus == nullptr) {
            return;
        }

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
            ev_bus->PostCallbackToMainThread([this, alive]() {
                if (!alive || !alive->load(std::memory_order_acquire)) {
                    return;
                }
                RefreshSidebarEntries();
            });
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitSta(std::move(task));
    } else {
        task();
    }
}

void NavigationSidebarView::CommitDriveVolumeRenameAsync(
    wchar_t drive_letter,
    std::wstring new_label) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z' || new_label.size() > 32) {
        return;
    }
    for (wchar_t ch : new_label) {
        if (ch < 0x20 || ch == L'"' || ch == L'*' || ch == L'?' || ch == L'/' ||
            ch == L'\\' || ch == L'|' || ch == L':' || ch == L'<' || ch == L'>') {
            return;
        }
    }

    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;
    auto task = [this, alive, ev_bus, upper, label = std::move(new_label)]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        const wchar_t root_path[4] = {upper, L':', L'\\', L'\0'};
        if (::SetVolumeLabelW(root_path, label.c_str()) != FALSE) {
            DirectoryEnumerator::UpdateCachedDriveLabel(upper, label);
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            if (ev_bus != nullptr) {
                ev_bus->PostCallbackToMainThread([this, alive]() {
                    if (!alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    RebuildVisibleEntries();
                });
            }
            return;
        }

        if (::GetLastError() == ERROR_ACCESS_DENIED) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            const std::wstring label_exe =
                os::ProcessLauncher::ExpandEnvStrings(L"%SystemRoot%\\System32\\label.exe");
            std::wstring args;
            args.push_back(upper);
            args.push_back(L':');
            args.append(label);
            os::ProcessLauncher::RunAsAdminAsync(
                label_exe,
                std::move(args),
                [this, alive, ev_bus, upper, label](const Result<os::LaunchOutcome>& res) {
                    if (!res.IsOk()) {
                        return;
                    }
                    DirectoryEnumerator::UpdateCachedDriveLabel(upper, label);
                    if (!alive || !alive->load(std::memory_order_acquire) || ev_bus == nullptr) {
                        return;
                    }
                    ev_bus->PostCallbackToMainThread([this, alive]() {
                        if (!alive || !alive->load(std::memory_order_acquire)) {
                            return;
                        }
                        RebuildVisibleEntries();
                    });
                });
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(task));
    } else {
        task();
    }
}

} // namespace liteshell::modules::file_manager
