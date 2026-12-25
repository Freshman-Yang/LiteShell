#include "os/pch.h"
#include "modules/file_manager/NavigationSidebarView.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "modules/file_manager/TabBarController.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "modules/file_manager/ThisPcDrivesView.h"
#include "shell_view/CloudSyncRootManager.h"
#include "ui/controls/PopupMenuWindow.h"
#include <cfgmgr32.h>
#include <cwctype>
#include <setupapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winioctl.h>
#include <winnetwk.h>

#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "mpr.lib")
#pragma comment(lib, "setupapi.lib")

namespace liteshell::modules::file_manager {

namespace {

constexpr size_t kMaxSidebarSubfoldersPerNode = 2048;
constexpr uint64_t kSidebarSubfolderScanTimeoutMs = 2500;
constexpr size_t kSidebarInlineProbeMaxCount = 48;
constexpr uint64_t kSidebarInlineProbeBudgetMs = 80;
constexpr size_t kMaxVisibleProbeBatchSize = 64;
constexpr size_t kMaxConcurrentVisibleProbes = 96;
constexpr uint64_t kSidebarVisibleProbeTimeoutMs = 1500;
constexpr size_t kMaxProbeEntriesPerChild = 4096;
constexpr DWORD kFileAttributeRecallOnOpen = 0x00040000u;

enum class ProbeResult : uint8_t {
    Cancelled = 0,
    HasSubfolders = 1,
    NoSubfolders = 2,
    Indeterminate = 3,
};

[[nodiscard]] bool IsDriveRootPath(std::wstring_view norm_dir) noexcept {
    return norm_dir.size() == 3 &&
           ((norm_dir[0] >= L'A' && norm_dir[0] <= L'Z') ||
            (norm_dir[0] >= L'a' && norm_dir[0] <= L'z')) &&
           norm_dir[1] == L':' &&
           norm_dir[2] == L'\\';
}

[[nodiscard]] bool ShouldAutoProbeDriveRoot(UINT dtype, wchar_t drive_letter) noexcept {
    if (drive_letter != 0 &&
        os::DriveStorageUtils::IsDriveVirtualFileSystemCached(drive_letter)) {
        return false;
    }
    return dtype == DRIVE_FIXED ||
           dtype == DRIVE_REMOVABLE ||
           dtype == DRIVE_RAMDISK ||
           dtype == DRIVE_CDROM;
}

[[nodiscard]] bool ShouldAutoProbeChildSubfolders(std::wstring_view norm_dir) noexcept {
    // Allow asynchronous visible-slice probing for WPD (MTP/PTP) portable devices and folders
    // using PortableDeviceManager::ProbeHasSubfolder (bounded, lightweight, foreground-yielding).
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(norm_dir)) {
        return true;
    }
    // Allow probing children inside an already-expanded WSL distro (local 9p loopback; VM is
    // already running because the parent was explicitly expanded). Still block the Linux root
    // itself and all non-WSL UNC shares to avoid VM cold-boots or network stalls.
    if (norm_dir.size() >= 2 && norm_dir[0] == L'\\' && norm_dir[1] == L'\\') {
        return shell_view::IsLinuxWslPath(norm_dir) &&
               !shell_view::IsLinuxWslRootPath(norm_dir);
    }
    if (norm_dir.size() >= 2 && norm_dir[1] == L':') {
        const wchar_t upper = static_cast<wchar_t>(std::towupper(norm_dir[0]));
        const wchar_t root[4] = {upper, L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root);
        if (dtype == DRIVE_REMOTE) {
            return false;
        }
        if (os::DriveStorageUtils::IsDriveVirtualFileSystemCached(upper)) {
            return false;
        }
        if (dtype == DRIVE_CDROM) {
            return os::DriveStorageUtils::GetDriveMediaKindCached(upper) ==
                   os::DriveMediaKind::OpticalVirtual;
        }
        return true;
    }
    return false;
}

[[nodiscard]] bool ShouldAutoProbeNode(std::wstring_view norm_dir) noexcept {
    if (IsDriveRootPath(norm_dir)) {
        const wchar_t upper = static_cast<wchar_t>(std::towupper(norm_dir[0]));
        const wchar_t root[4] = {upper, L':', L'\\', L'\0'};
        return ShouldAutoProbeDriveRoot(::GetDriveTypeW(root), upper);
    }
    // Never auto-probe a collapsed WSL distro root (would cold-boot a stopped WSL2 VM).
    if (shell_view::IsLinuxWslDistroRootPath(norm_dir)) {
        return false;
    }
    return ShouldAutoProbeChildSubfolders(norm_dir);
}

// Fast non-invasive optical media presence check (0ms on empty physical/virtual DVD-ROM drives).
[[nodiscard]] bool HasOpticalDriveMediaPresent(wchar_t drive_letter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return false;
    }
    const wchar_t dev_path[7] = {L'\\', L'\\', L'.', L'\\', upper, L':', L'\0'};
    HANDLE hDev = ::CreateFileW(
        dev_path,
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (hDev == INVALID_HANDLE_VALUE) {
        const DWORD err = ::GetLastError();
        return err != ERROR_NOT_READY && err != ERROR_NO_MEDIA_IN_DRIVE;
    }
    DWORD bytes_ret = 0;
    const BOOL ok = ::DeviceIoControl(
        hDev,
        IOCTL_STORAGE_CHECK_VERIFY2,
        nullptr,
        0,
        nullptr,
        0,
        &bytes_ret,
        nullptr);
    const DWORD err = ok ? ERROR_SUCCESS : ::GetLastError();
    ::CloseHandle(hDev);
    if (ok != FALSE) {
        return true;
    }
    return err != ERROR_NOT_READY && err != ERROR_NO_MEDIA_IN_DRIVE;
}

// Probes whether a directory contains at least one visible subfolder matching current view filters.
[[nodiscard]] ProbeResult ProbeFolderHasVisibleSubfolder(
    const std::wstring& norm_dir,
    bool show_hidden,
    bool show_super_hidden,
    const std::shared_ptr<std::atomic<bool>>& alive) {
    if (norm_dir.empty()) {
        return ProbeResult::NoSubfolders;
    }
    if (alive && !alive->load(std::memory_order_acquire)) {
        return ProbeResult::Cancelled;
    }

    if (shell_view::PortableDeviceManager::IsPortableDevicePath(norm_dir)) {
        switch (shell_view::PortableDeviceManager::ProbeHasSubfolder(
            norm_dir, show_hidden, alive)) {
            case shell_view::PortableDeviceProbeResult::Cancelled:
                return ProbeResult::Cancelled;
            case shell_view::PortableDeviceProbeResult::HasSubfolders:
                return ProbeResult::HasSubfolders;
            case shell_view::PortableDeviceProbeResult::NoSubfolders:
                return ProbeResult::NoSubfolders;
            case shell_view::PortableDeviceProbeResult::Indeterminate:
            default:
                return ProbeResult::Indeterminate;
        }
    }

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
    if (hFind == INVALID_HANDLE_VALUE) {
        return ProbeResult::NoSubfolders;
    }

    size_t inspected = 0;
    ProbeResult result = ProbeResult::NoSubfolders;
    do {
        if (alive && !alive->load(std::memory_order_acquire)) {
            result = ProbeResult::Cancelled;
            break;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            const std::wstring_view name(fd.cFileName);
            if (name != L"." && name != L"..") {
                bool visible = true;
                if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(name, fd.dwFileAttributes)) {
                    visible = show_super_hidden;
                } else if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
                    visible = false;
                }
                if (visible) {
                    result = ProbeResult::HasSubfolders;
                    break;
                }
            }
        }
        if (++inspected >= kMaxProbeEntriesPerChild) {
            // Directory has too many non-folder entries before any subfolder; stay conservative.
            result = ProbeResult::Indeterminate;
            break;
        }
    } while (::FindNextFileW(hFind, &fd) != FALSE);

    ::FindClose(hFind);
    return result;
}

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

[[nodiscard]] FluentIconGlyph ResolveSidebarDriveGlyph(
    UINT dtype,
    wchar_t drive_letter) noexcept {
    if (dtype == DRIVE_REMOTE) {
        return FluentIconGlyph::NetworkDrive;
    }
    if (dtype == DRIVE_CDROM) {
        return FluentIconGlyph::OpticalDisc;
    }
    if (dtype == DRIVE_REMOVABLE) {
        return FluentIconGlyph::UsbDrive;
    }
    const auto media = os::DriveStorageUtils::GetDriveMediaKindCached(drive_letter);
    if (media == os::DriveMediaKind::RemovableUsb) {
        return FluentIconGlyph::UsbDrive;
    }
    return FluentIconGlyph::HardDrive;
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
    if (shell_view::IsLinuxWslPath(raw)) {
        return shell_view::CanonicalizeLinuxWslPath(raw);
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(raw)) {
        return shell_view::PortableDeviceManager::CanonicalizePath(raw);
    }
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
    const std::wstring cand = NormalizePathForMatch(candidate_path);
    const std::wstring anc = NormalizePathForMatch(ancestor_path);
    return shell_view::IsPathEqualOrDescendantCaseAware(cand, anc);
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

std::wstring NavigationSidebarView::ResolveQuickAccessDisplayName(std::wstring_view path) {
    if (auto known = shell_view::PinnedItemsManager::TryResolveKnownFolderLocalizedName(path)) {
        return std::move(*known);
    }
    return TabBarController::ResolvePathDisplayTitle(path);
}

FluentIconGlyph NavigationSidebarView::ResolveQuickAccessIconGlyph(std::wstring_view path) {
    return ResolveSidebarFolderIconGlyph(path);
}

std::wstring NavigationSidebarView::ResolveEffectiveQuickAccessFolderPath(
    std::wstring_view target_path,
    shell_view::DesktopNamespaceModel* desktop_model) {
    if (target_path == shell_view::kVirtualPathDesktop) {
        if (desktop_model != nullptr && !desktop_model->GetPersonalDesktopPath().empty()) {
            return desktop_model->GetPersonalDesktopPath().wstring();
        }
        return QueryKnownFolderSafe(FOLDERID_Desktop);
    }
    return std::wstring(target_path);
}

std::vector<ui::PopupMenuItem> NavigationSidebarView::BuildQuickAccessFolderContextMenuItems(
    const QuickAccessContextMenuParams& params) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::vector<ui::PopupMenuItem> items;

    std::wstring resolved_target_path = params.target_path;
    if (params.pinned_mgr != nullptr && !resolved_target_path.empty()) {
        resolved_target_path = params.pinned_mgr->ResolveQuickAccessTargetForOpen(resolved_target_path);
    }
    const std::wstring effective_folder =
        ResolveEffectiveQuickAccessFolderPath(resolved_target_path, params.desktop_model);

    {
        ui::PopupMenuItem open_cur{};
        open_cur.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_cur.shortcut_hint = L"Enter";
        open_cur.icon = params.icon_glyph;
        open_cur.on_invoke = [cb = params.on_navigate, path = resolved_target_path]() {
            if (cb) {
                cb(path, SidebarOpenDisposition::CurrentTab);
            }
        };
        items.push_back(std::move(open_cur));
    }
    {
        ui::PopupMenuItem open_tab{};
        open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
        open_tab.icon = core::FluentIconGlyph::Add;
        open_tab.on_invoke = [cb = params.on_navigate, path = resolved_target_path]() {
            if (cb) {
                cb(path, SidebarOpenDisposition::NewForegroundTab);
            }
        };
        items.push_back(std::move(open_tab));
    }
    {
        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [cb = params.on_navigate, path = resolved_target_path]() {
            if (cb) {
                cb(path, SidebarOpenDisposition::NewWindow);
            }
        };
        items.push_back(std::move(open_win));
    }
    const bool is_unc_host = shell_view::IsUncHostRootPath(effective_folder);
    if (!is_unc_host) {
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [effective_folder]() {
            shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(effective_folder);
        };
        items.push_back(std::move(term_it));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    if (params.pinned_mgr != nullptr) {
        ui::PopupMenuItem unpin_qa{};
        unpin_qa.label = is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定");
        unpin_qa.icon = core::FluentIconGlyph::Unpin;
        unpin_qa.on_invoke = [pinned_mgr = params.pinned_mgr,
                              path = resolved_target_path,
                              on_after_unpin = params.on_after_unpin]() {
            (void)pinned_mgr->UnpinItem(events::PinTargetArea::QuickAccess, path);
            if (on_after_unpin) {
                on_after_unpin();
            }
        };
        items.push_back(std::move(unpin_qa));
    }

    if (params.pinned_mgr != nullptr && !effective_folder.empty()) {
        const bool pinned =
            params.pinned_mgr->IsPinned(events::PinTargetArea::StartMenu, effective_folder);
        ui::PopupMenuItem pin_start{};
        pin_start.label = pinned ? (is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定"))
                                 : (is_en ? L"Pin to Start" : ZhUiC(L"固定到开始菜单"));
        pin_start.icon = pinned ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
        pin_start.on_invoke = [pinned_mgr = params.pinned_mgr,
                               effective_folder,
                               label = params.display_name]() {
            (void)pinned_mgr->TogglePinItem(
                events::PinTargetArea::StartMenu, effective_folder, label);
        };
        items.push_back(std::move(pin_start));
    }

    if (!is_unc_host) {
        if (auto send_to = shell_view::NativeContextMenuHost::BuildSendToSubmenuItem(
                std::span<const std::wstring>(&effective_folder, 1),
                params.owner_hwnd,
                params.thread_pool,
                params.file_op_engine,
                params.desktop_model,
                params.render_engine)) {
            items.push_back(std::move(*send_to));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op = params.file_op_engine,
                                 effective_folder,
                                 hwnd = params.owner_hwnd]() {
                if (effective_folder.empty()) {
                    return;
                }
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync({effective_folder}, valid_owner);
                } else {
                    ::SHObjectProperties(valid_owner, SHOP_FILEPATH, effective_folder.c_str(), nullptr);
                }
            };
            items.push_back(std::move(prop_it));
        }
    }

    return items;
}

NavigationSidebarView::NavigationSidebarView()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)) {
    SetId("filemgr.nav_sidebar");
    SetClipToBounds(true);
    SetFocusable(true);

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
    shell_view::NativeContextMenuHost* context_menu_host,
    shell_view::IconExtractionPipeline* icon_pipeline) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    pinned_mgr_ = pinned_mgr;
    desktop_model_ = desktop_model;
    file_op_engine_ = file_op_engine;
    context_menu_host_ = context_menu_host;
    icon_pipeline_ = icon_pipeline;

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
                if (file_op_engine_ != nullptr) {
                    HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
                    file_op_engine_->RenameItemAsync(
                        target.full_path_or_id,
                        new_name,
                        hwnd,
                        nullptr,
                        false);
                }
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

    if (pinned_mgr_ != nullptr) {
        pinned_mgr_->EnsureDefaultQuickAccessSeeded();
    }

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
                ++drive_probe_gen_;
                ++visible_probe_gen_;
                in_flight_visible_probes_.clear();
                active_visible_probe_batches_ = 0;
                bool any_non_auto_reset = false;
                std::vector<std::wstring> expanded_paths;
                expanded_paths.reserve(tree_nodes_.size());
                for (auto& [key, node] : tree_nodes_) {
                    (void)key;
                    if (node.is_expanded && !node.path.empty()) {
                        expanded_paths.push_back(node.path);
                    } else {
                        node.children_loaded = false;
                        node.children.clear();
                        if (!ShouldAutoProbeNode(node.path)) {
                            if (node.probe_state != SubfolderProbeState::Unknown) {
                                any_non_auto_reset = true;
                            }
                            node.probe_state = SubfolderProbeState::Unknown;
                            node.probe_stale = false;
                        } else {
                            node.probe_stale = true;
                        }
                    }
                }
                if (any_non_auto_reset) {
                    RebuildVisibleEntries();
                }
                for (const auto& path : expanded_paths) {
                    RequestTreeSubfoldersAsync(path, true);
                }
                if (this_pc_expanded_) {
                    RequestDriveRootProbesAsync(true);
                }
            });
    }

    RefreshSidebarEntries();
}

void NavigationSidebarView::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    ++drive_probe_gen_;
    ++visible_probe_gen_;
    in_flight_visible_probes_.clear();
    active_visible_probe_batches_ = 0;
    pinned_changed_sub_.Reset();
    recycle_bin_sub_.Reset();
    view_options_sub_.Reset();
    rename_controller_.CancelRename();
    on_navigate_ = nullptr;
    on_before_eject_drive_ = nullptr;
    icon_pipeline_ = nullptr;
}

void NavigationSidebarView::SetActivePath(std::wstring path) {
    active_path_ = std::move(path);
    Invalidate();
}

void NavigationSidebarView::PruneRemovedDriveTreeNodes(DWORD present_drive_mask) {
    std::unordered_set<std::wstring> present_wpd_tokens;
    for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
        present_wpd_tokens.insert(wpd.device_token);
    }

    const size_t erased = std::erase_if(tree_nodes_, [present_drive_mask, &present_wpd_tokens](const auto& kv) {
        const std::wstring& p = kv.second.path;
        if (p.size() >= 2 && p[1] == L':') {
            const wchar_t upper = static_cast<wchar_t>(std::towupper(p[0]));
            if (upper >= L'A' && upper <= L'Z') {
                const uint32_t bit = 1u << static_cast<uint32_t>(upper - L'A');
                return (present_drive_mask & bit) == 0;
            }
        }
        shell_view::PortableDeviceParsedPath parsed{};
        if (shell_view::PortableDeviceManager::TryParsePath(p, parsed)) {
            return !present_wpd_tokens.contains(parsed.device_token);
        }
        return false;
    });
    if (erased > 0) {
        ++drive_probe_gen_;
    }
}

void NavigationSidebarView::RefreshParentTreeNodeOfPath(std::wstring_view child_path) {
    const std::wstring parent = TabBarController::ResolveParentPath(child_path);
    if (parent.empty() ||
        parent == shell_view::kVirtualPathThisPc ||
        parent == shell_view::kClsidThisPc ||
        shell_view::IsLinuxWslRootPath(parent)) {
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

    // Refresh installed WSL distros asynchronously via Plan 9 Network Provider (zero VM wakeup)
    DirectoryEnumerator::RefreshWslDistrosAsync(
        thread_pool_,
        event_bus_,
        [this, alive]() {
            if (alive && alive->load(std::memory_order_acquire)) {
                RebuildVisibleEntries();
            }
        });

    // Refresh OS-standard Cloud Filter sync roots (OneDrive, iCloud Drive, etc.) asynchronously
    shell_view::CloudSyncRootManager::RefreshSyncRootsAsync(
        thread_pool_,
        event_bus_,
        [this, alive]() {
            if (alive && alive->load(std::memory_order_acquire)) {
                RebuildVisibleEntries();
            }
        });

    // Refresh drive-letterless MyComputer\NameSpace entries asynchronously
    if (event_bus_ != nullptr) {
        shell_view::ThisPcNamespaceManager::RefreshAsync(
            thread_pool_,
            event_bus_,
            [this, alive]() {
                if (alive && alive->load(std::memory_order_acquire)) {
                    RebuildVisibleEntries();
                }
            },
            true);
    }

    // Re-validate any currently expanded tree nodes in the background, and invalidate
    // collapsed caches (retaining local probe_state with probe_stale=true to avoid flicker,
    // while immediately resetting non-auto-probed remote/optical nodes to Unknown).
    ++drive_probe_gen_;
    ++visible_probe_gen_;
    in_flight_visible_probes_.clear();
    active_visible_probe_batches_ = 0;
    bool any_non_auto_reset = false;
    std::vector<std::wstring> expanded_paths;
    expanded_paths.reserve(tree_nodes_.size());
    for (auto& [key, node] : tree_nodes_) {
        (void)key;
        if (node.is_expanded && !node.path.empty()) {
            expanded_paths.push_back(node.path);
        } else {
            node.children_loaded = false;
            node.children.clear();
            if (!ShouldAutoProbeNode(node.path)) {
                if (node.probe_state != SubfolderProbeState::Unknown) {
                    any_non_auto_reset = true;
                }
                node.probe_state = SubfolderProbeState::Unknown;
                node.probe_stale = false;
            } else {
                node.probe_stale = true;
            }
        }
    }
    if (any_non_auto_reset) {
        RebuildVisibleEntries();
    }
    for (const auto& path : expanded_paths) {
        RequestTreeSubfoldersAsync(path, true);
    }
    if (this_pc_expanded_) {
        RequestDriveRootProbesAsync(true);
    }
}

void NavigationSidebarView::SyncDirectoryHasSubfolders(
    std::wstring_view folder_path,
    bool has_subfolders,
    bool is_watcher_update) {
    if (folder_path.empty()) {
        return;
    }
    const std::wstring norm = NormalizePathForMatch(folder_path);
    const uint64_t key = ComputeTreeNodeKey(norm);
    const SubfolderProbeState new_probe =
        has_subfolders ? SubfolderProbeState::HasSubfolders : SubfolderProbeState::NoSubfolders;

    if (auto it = tree_nodes_.find(key); it != tree_nodes_.end()) {
        TreeNodeState& node = it->second;
        if (node.is_expanded) {
            if (!has_subfolders) {
                node.children.clear();
                node.children_loaded = true;
                node.probe_state = SubfolderProbeState::NoSubfolders;
                node.probe_stale = false;
                node.is_expanded = false;
                node.is_loading = false;
                ++node.request_gen;
                RebuildVisibleEntries();
            } else if (is_watcher_update && !node.path.empty()) {
                RequestTreeSubfoldersAsync(node.path, true);
            }
            return;
        }

        const bool old_has_chev = ResolveHasChevron(&node);
        node.path = norm;
        node.probe_state = new_probe;
        node.probe_stale = false;
        if (node.children_loaded && (has_subfolders == node.children.empty())) {
            node.children_loaded = false;
            node.children.clear();
        }
        const bool new_has_chev = ResolveHasChevron(&node);
        bool visible_chevron_mismatch = false;
        for (auto& entry : entries_) {
            if ((entry.kind == SidebarItemKind::DriveVolume ||
                 entry.kind == SidebarItemKind::PortableDevice ||
                 entry.kind == SidebarItemKind::CloudSyncRoot ||
                 entry.kind == SidebarItemKind::LinuxDistro ||
                 entry.kind == SidebarItemKind::TreeDirectory) &&
                !entry.target_path.empty() &&
                ComputeTreeNodeKey(entry.target_path) == key) {
                if (entry.has_chevron != new_has_chev) {
                    visible_chevron_mismatch = true;
                } else {
                    entry.needs_subfolder_probe = false;
                }
            }
        }
        if (old_has_chev != new_has_chev || visible_chevron_mismatch) {
            RebuildVisibleEntries();
        }
        return;
    }

    // Only materialize a TreeNodeState if this directory is currently visible in the sidebar tree.
    for (auto& entry : entries_) {
        if ((entry.kind == SidebarItemKind::DriveVolume ||
             entry.kind == SidebarItemKind::PortableDevice ||
             entry.kind == SidebarItemKind::CloudSyncRoot ||
             entry.kind == SidebarItemKind::LinuxDistro ||
             entry.kind == SidebarItemKind::TreeDirectory) &&
            !entry.target_path.empty() &&
            ComputeTreeNodeKey(entry.target_path) == key) {
            TreeNodeState& node = tree_nodes_[key];
            node.path = norm;
            node.probe_state = new_probe;
            node.probe_stale = false;
            if (entry.has_chevron != has_subfolders) {
                RebuildVisibleEntries();
            } else {
                entry.needs_subfolder_probe = false;
            }
            return;
        }
    }
}

void NavigationSidebarView::RebuildVisibleEntries() {
    bool had_kb_focus = false;
    SidebarItemKind prev_kb_kind = SidebarItemKind::QuickAccessRoot;
    std::wstring prev_kb_path;
    std::string prev_kb_pinned_id;
    size_t prev_kb_idx = 0;
    if (keyboard_focused_index_.has_value() && *keyboard_focused_index_ < entries_.size()) {
        had_kb_focus = true;
        prev_kb_idx = *keyboard_focused_index_;
        prev_kb_kind = entries_[prev_kb_idx].kind;
        prev_kb_path = entries_[prev_kb_idx].target_path;
        prev_kb_pinned_id = entries_[prev_kb_idx].pinned_id;
    }

    if (pinned_mgr_ != nullptr) {
        pinned_mgr_->EnsureDefaultQuickAccessSeeded();
    }

    entries_.clear();
    has_any_unprobed_entries_ = false;
    if (!is_reordering_quick_access_) {
        qa_insert_indicator_index_.reset();
    }

    // ------------------------------------------------------------------------
    // Root 1: Quick Access (Collapsible Root -> Pinned Folders at depth = 1)
    // ------------------------------------------------------------------------
    const bool show_nav_quick_access =
        (state_store_ == nullptr) || state_store_->GetLayoutState().show_nav_quick_access;
    if (show_nav_quick_access) {
        SidebarEntry qa_root{};
        qa_root.kind = SidebarItemKind::QuickAccessRoot;
        qa_root.depth = 0;
        qa_root.has_chevron = true;
        qa_root.is_expanded = quick_access_expanded_;
        qa_root.display_name = std::wstring(Tr(StringId::FileMgrQuickAccess));
        qa_root.icon_glyph = FluentIconGlyph::Pinned;
        entries_.push_back(std::move(qa_root));

        if (quick_access_expanded_) {
            const bool has_backing_store = (pinned_mgr_ != nullptr || config_center_ != nullptr);
            std::vector<core::QuickAccessItem> qa_items;
            if (pinned_mgr_ != nullptr) {
                qa_items = pinned_mgr_->GetQuickAccessItems();
            } else if (config_center_ != nullptr) {
                qa_items = config_center_->GetPinnedConfig().quick_access_items;
            }

            if (!has_backing_store) {
                const std::array<std::wstring, 6> default_paths = {{
                    std::wstring(shell_view::kVirtualPathDesktop),
                    QueryKnownFolderSafe(FOLDERID_Downloads),
                    QueryKnownFolderSafe(FOLDERID_Documents),
                    QueryKnownFolderSafe(FOLDERID_Pictures),
                    QueryKnownFolderSafe(FOLDERID_Music),
                    QueryKnownFolderSafe(FOLDERID_Videos),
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
    // Root 1.5: Cloud Sync Roots (OneDrive, iCloud Drive, standard CFAPI roots)
    // ------------------------------------------------------------------------
    if (const auto sync_roots = shell_view::CloudSyncRootManager::GetCachedSyncRoots();
        !sync_roots.empty()) {
        for (const auto& root : sync_roots) {
            if (!root.is_nav_pane_registered) {
                continue;
            }
            const bool show_root = (state_store_ != nullptr)
                ? state_store_->IsCloudRootVisibleInNavPane(root.root_path, root.show_in_nav_pane)
                : root.show_in_nav_pane;
            if (!show_root) {
                continue;
            }
            const uint64_t root_key = ComputeTreeNodeKey(root.root_path);
            const auto node_it = tree_nodes_.find(root_key);
            const TreeNodeState* node_ptr =
                (node_it != tree_nodes_.end()) ? &node_it->second : nullptr;
            const bool root_has_chev = ResolveHasChevron(node_ptr);
            const bool root_expanded =
                root_has_chev && (node_ptr != nullptr && node_ptr->is_expanded);
            const bool root_loading = (node_ptr != nullptr && node_ptr->is_loading);

            SidebarEntry cloud_entry{};
            cloud_entry.kind = SidebarItemKind::CloudSyncRoot;
            cloud_entry.depth = 0;
            cloud_entry.has_chevron = root_has_chev;
            cloud_entry.is_expanded = root_expanded;
            cloud_entry.is_loading = root_loading;
            cloud_entry.needs_subfolder_probe = false;
            cloud_entry.display_name = root.display_name;
            cloud_entry.target_path = root.root_path;
            cloud_entry.icon_glyph = FluentIconGlyph::Cloud;
            entries_.push_back(std::move(cloud_entry));

            if (root_expanded) {
                AppendExpandedSubtreeEntries(root.root_path, 1, 32);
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
                if (state_store_ != nullptr &&
                    os::DriveStorageUtils::IsDriveVirtualFileSystemCached(letter) &&
                    !state_store_->IsVirtualDriveVisibleInThisPc(letter)) {
                    continue;
                }

                std::wstring label = DirectoryEnumerator::GetCachedDriveDisplayLabel(letter, dtype);
                const uint64_t drive_key = ComputeTreeNodeKey(root_path);
                const auto node_it = tree_nodes_.find(drive_key);
                const TreeNodeState* node_ptr = (node_it != tree_nodes_.end()) ? &node_it->second : nullptr;
                const bool drv_has_chev = ResolveHasChevron(node_ptr);
                const bool drv_expanded = drv_has_chev && (node_ptr != nullptr && node_ptr->is_expanded);
                const bool drv_loading = (node_ptr != nullptr && node_ptr->is_loading);

                SidebarEntry drive_entry{};
                drive_entry.kind = SidebarItemKind::DriveVolume;
                drive_entry.depth = 1;
                drive_entry.has_chevron = drv_has_chev;
                drive_entry.is_expanded = drv_expanded;
                drive_entry.is_loading = drv_loading;
                drive_entry.display_name = std::move(label);
                drive_entry.target_path = root_path;
                drive_entry.icon_glyph = ResolveSidebarDriveGlyph(dtype, letter);
                drive_entry.drive_letter = letter;
                drive_entry.drive_type = dtype;
                entries_.push_back(std::move(drive_entry));

                if (drv_expanded) {
                    AppendExpandedSubtreeEntries(root_path, 2, 32);
                }
            }

            // Append standard WPD (MTP / PTP) portable devices under This PC
            for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
                const uint64_t wpd_key = ComputeTreeNodeKey(wpd.root_path);
                const auto node_it = tree_nodes_.find(wpd_key);
                const TreeNodeState* node_ptr =
                    (node_it != tree_nodes_.end()) ? &node_it->second : nullptr;
                const bool wpd_has_chev = ResolveHasChevron(node_ptr);
                const bool wpd_expanded =
                    wpd_has_chev && (node_ptr != nullptr && node_ptr->is_expanded);
                const bool wpd_loading = (node_ptr != nullptr && node_ptr->is_loading);

                SidebarEntry wpd_entry{};
                wpd_entry.kind = SidebarItemKind::PortableDevice;
                wpd_entry.depth = 1;
                wpd_entry.has_chevron = wpd_has_chev;
                wpd_entry.is_expanded = wpd_expanded;
                wpd_entry.is_loading = wpd_loading;
                wpd_entry.needs_subfolder_probe = false;
                wpd_entry.display_name = wpd.friendly_name;
                wpd_entry.target_path = wpd.root_path;
                wpd_entry.portable_device_token = wpd.device_token;
                wpd_entry.icon_glyph = FluentIconGlyph::UsbDrive;
                entries_.push_back(std::move(wpd_entry));

                if (wpd_expanded) {
                    AppendExpandedSubtreeEntries(wpd.root_path, 2, 32);
                }
            }

            // Append visible drive-letterless MyComputer\NameSpace entries under This PC
            for (const auto& ns : shell_view::ThisPcNamespaceManager::GetCachedEntries()) {
                if (state_store_ != nullptr && !state_store_->IsThisPcNamespaceVisible(ns.clsid)) {
                    continue;
                }
                SidebarEntry ns_entry{};
                ns_entry.kind = SidebarItemKind::ThisPcNamespace;
                ns_entry.depth = 1;
                ns_entry.needs_subfolder_probe = false;
                ns_entry.display_name = ns.display_name;
                ns_entry.subtitle_text = ns.subtitle_text;
                ns_entry.namespace_clsid = ns.clsid;
                ns_entry.namespace_kind = ns.kind;
                ns_entry.open_exe_path = ns.open_exe_path;
                ns_entry.open_arguments = ns.open_arguments;

                if (ns.kind == shell_view::ThisPcNamespaceKind::FolderBacked &&
                    !ns.target_folder_path.empty()) {
                    const uint64_t ns_key = ComputeTreeNodeKey(ns.target_folder_path);
                    const auto node_it = tree_nodes_.find(ns_key);
                    const TreeNodeState* node_ptr =
                        (node_it != tree_nodes_.end()) ? &node_it->second : nullptr;
                    const bool ns_has_chev = ResolveHasChevron(node_ptr);
                    const bool ns_expanded =
                        ns_has_chev && (node_ptr != nullptr && node_ptr->is_expanded);
                    const bool ns_loading = (node_ptr != nullptr && node_ptr->is_loading);

                    ns_entry.has_chevron = ns_has_chev;
                    ns_entry.is_expanded = ns_expanded;
                    ns_entry.is_loading = ns_loading;
                    ns_entry.target_path = ns.target_folder_path;
                    ns_entry.icon_glyph =
                        ns_expanded ? FluentIconGlyph::FolderOpen : FluentIconGlyph::Folder;
                    entries_.push_back(std::move(ns_entry));

                    if (ns_expanded) {
                        AppendExpandedSubtreeEntries(ns.target_folder_path, 2, 32);
                    }
                } else {
                    ns_entry.has_chevron = false;
                    ns_entry.is_expanded = false;
                    ns_entry.is_loading = false;
                    ns_entry.target_path.clear();
                    ns_entry.icon_glyph = FluentIconGlyph::HardDrive;
                    entries_.push_back(std::move(ns_entry));
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Root 3: Linux / WSL (Shown only when installed distros are detected; zero VM wakeup)
    // ------------------------------------------------------------------------
    const bool show_nav_linux =
        (state_store_ == nullptr) || state_store_->GetLayoutState().show_nav_linux;
    if (const auto wsl_distros = DirectoryEnumerator::GetCachedWslDistros();
        show_nav_linux && !wsl_distros.empty()) {
        SidebarEntry linux_root{};
        linux_root.kind = SidebarItemKind::LinuxRoot;
        linux_root.depth = 0;
        linux_root.has_chevron = true;
        linux_root.is_expanded = linux_expanded_;
        linux_root.display_name = L"Linux";
        linux_root.target_path = shell_view::kVirtualPathLinux;
        linux_root.icon_glyph = FluentIconGlyph::Terminal;
        entries_.push_back(std::move(linux_root));

        if (linux_expanded_) {
            for (const auto& distro : wsl_distros) {
                const uint64_t distro_key = ComputeTreeNodeKey(distro.root_path);
                const auto node_it = tree_nodes_.find(distro_key);
                const TreeNodeState* node_ptr =
                    (node_it != tree_nodes_.end()) ? &node_it->second : nullptr;
                const bool distro_has_chev = ResolveHasChevron(node_ptr);
                const bool distro_expanded =
                    distro_has_chev && (node_ptr != nullptr && node_ptr->is_expanded);
                const bool distro_loading = (node_ptr != nullptr && node_ptr->is_loading);

                SidebarEntry distro_entry{};
                distro_entry.kind = SidebarItemKind::LinuxDistro;
                distro_entry.depth = 1;
                distro_entry.has_chevron = distro_has_chev;
                distro_entry.is_expanded = distro_expanded;
                distro_entry.is_loading = distro_loading;
                distro_entry.needs_subfolder_probe = false; // Never auto-probe (avoid cold-booting stopped WSL2 VM)
                distro_entry.display_name = distro.name;
                distro_entry.target_path = distro.root_path;
                distro_entry.icon_glyph =
                    distro_expanded ? FluentIconGlyph::FolderOpen : FluentIconGlyph::Folder;
                entries_.push_back(std::move(distro_entry));

                if (distro_expanded) {
                    AppendExpandedSubtreeEntries(distro.root_path, 2, 32);
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Root 4: Recycle Bin (depth = 0, no redundant section header)
    // ------------------------------------------------------------------------
    const bool show_nav_recycle_bin =
        (state_store_ == nullptr) || state_store_->GetLayoutState().show_nav_recycle_bin;
    if (show_nav_recycle_bin) {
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

    if (had_kb_focus) {
        std::optional<size_t> remapped;
        for (size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].kind == prev_kb_kind) {
                if (!prev_kb_pinned_id.empty() && entries_[i].pinned_id == prev_kb_pinned_id) {
                    remapped = i;
                    break;
                }
                if (!prev_kb_path.empty() && PathsMatch(entries_[i].target_path, prev_kb_path)) {
                    remapped = i;
                    break;
                }
                if (prev_kb_path.empty() && prev_kb_pinned_id.empty()) {
                    remapped = i;
                    break;
                }
            }
        }
        if (remapped.has_value()) {
            keyboard_focused_index_ = remapped;
        } else if (!entries_.empty()) {
            keyboard_focused_index_ = (std::min)(prev_kb_idx, entries_.size() - 1);
        } else {
            keyboard_focused_index_.reset();
        }
    } else if (keyboard_focused_index_.has_value() && *keyboard_focused_index_ >= entries_.size()) {
        if (!entries_.empty()) {
            keyboard_focused_index_ = entries_.size() - 1;
        } else {
            keyboard_focused_index_.reset();
        }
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

    const bool parent_auto_probe = ShouldAutoProbeChildSubfolders(parent_path);
    const uint64_t parent_req_gen = it->second.request_gen;
    for (size_t idx = 0; idx < it->second.children.size(); ++idx) {
        const auto& child = it->second.children[idx];
        const uint64_t ckey = ComputeTreeNodeKey(child.full_path);
        const auto cit = tree_nodes_.find(ckey);
        const TreeNodeState* cnode_ptr = (cit != tree_nodes_.end()) ? &cit->second : nullptr;
        const bool has_chev = ResolveHasChevron(cnode_ptr, child.probe_state);
        const bool is_exp = has_chev && (cnode_ptr != nullptr && cnode_ptr->is_expanded);
        const bool is_load = (cnode_ptr != nullptr && cnode_ptr->is_loading);
        const bool needs_probe =
            parent_auto_probe &&
            !child.skip_auto_probe &&
            child.probe_state == SubfolderProbeState::Unknown &&
            (cnode_ptr == nullptr ||
             (!cnode_ptr->children_loaded &&
              (cnode_ptr->probe_state == SubfolderProbeState::Unknown || cnode_ptr->probe_stale)));
        if (needs_probe) {
            has_any_unprobed_entries_ = true;
        }

        SidebarEntry dir_entry{};
        dir_entry.kind = SidebarItemKind::TreeDirectory;
        dir_entry.depth = child_depth;
        dir_entry.has_chevron = has_chev;
        dir_entry.is_expanded = is_exp;
        dir_entry.is_loading = is_load;
        dir_entry.is_hidden = child.is_hidden;
        dir_entry.needs_subfolder_probe = needs_probe;
        dir_entry.parent_tree_key = pkey;
        dir_entry.parent_request_gen = parent_req_gen;
        dir_entry.child_index_in_parent = idx;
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

bool NavigationSidebarView::ResolveHasChevron(
    const TreeNodeState* node,
    SubfolderProbeState child_hint) noexcept {
    if (node != nullptr) {
        if (node->children_loaded) {
            return !node->children.empty();
        }
        if (node->probe_state != SubfolderProbeState::Unknown) {
            return node->probe_state == SubfolderProbeState::HasSubfolders;
        }
    }
    if (child_hint != SubfolderProbeState::Unknown) {
        return child_hint == SubfolderProbeState::HasSubfolders;
    }
    return true;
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
        if (this_pc_expanded_) {
            RequestDriveRootProbesAsync(false);
        }
        return;
    }
    if (entry.kind == SidebarItemKind::LinuxRoot) {
        linux_expanded_ = !linux_expanded_;
        RebuildVisibleEntries();
        return;
    }
    if (entry.kind == SidebarItemKind::DriveVolume ||
        entry.kind == SidebarItemKind::PortableDevice ||
        entry.kind == SidebarItemKind::CloudSyncRoot ||
        entry.kind == SidebarItemKind::LinuxDistro ||
        entry.kind == SidebarItemKind::TreeDirectory ||
        (entry.kind == SidebarItemKind::ThisPcNamespace &&
         entry.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked)) {
        const uint64_t key = ComputeTreeNodeKey(entry.target_path);
        const bool currently_expanded =
            (tree_nodes_.contains(key) && tree_nodes_[key].is_expanded);
        if (!currently_expanded && !entry.has_chevron) {
            return;
        }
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

    if ((node.children_loaded && node.children.empty()) ||
        (!node.children_loaded && !node.probe_stale &&
         node.probe_state == SubfolderProbeState::NoSubfolders)) {
        const bool was_expanded = node.is_expanded;
        node.is_expanded = false;
        node.is_loading = false;
        if (was_expanded) {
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

void NavigationSidebarView::RequestDriveRootProbesAsync(bool force_reprobe) {
    if (thread_pool_ == nullptr || event_bus_ == nullptr) {
        return;
    }

    struct DriveProbeTarget {
        uint64_t key = 0;
        std::wstring path;
        wchar_t letter = 0;
        UINT dtype = DRIVE_UNKNOWN;
    };
    std::vector<DriveProbeTarget> targets;
    const DWORD drive_mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drive_mask & (1u << i)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        const wchar_t root_path[4] = {letter, L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root_path);
        if (!ShouldAutoProbeDriveRoot(dtype, letter)) {
            continue;
        }
        if (os::DriveStorageUtils::GetDriveBitLockerStatusCached(letter) ==
            os::DriveBitLockerStatus::Locked) {
            continue;
        }

        const uint64_t key = ComputeTreeNodeKey(root_path);
        if (const auto it = tree_nodes_.find(key); it != tree_nodes_.end()) {
            if (it->second.is_expanded || it->second.is_loading) {
                continue;
            }
            if (!force_reprobe &&
                (it->second.children_loaded ||
                 (it->second.probe_state != SubfolderProbeState::Unknown && !it->second.probe_stale))) {
                continue;
            }
        }
        targets.push_back(DriveProbeTarget{key, std::wstring(root_path), letter, dtype});
    }

    for (const auto& wpd : shell_view::PortableDeviceManager::GetCachedDevices()) {
        if (wpd.root_path.empty()) {
            continue;
        }
        const uint64_t key = ComputeTreeNodeKey(wpd.root_path);
        if (const auto it = tree_nodes_.find(key); it != tree_nodes_.end()) {
            if (it->second.is_expanded || it->second.is_loading) {
                continue;
            }
            if (!force_reprobe &&
                (it->second.children_loaded ||
                 (it->second.probe_state != SubfolderProbeState::Unknown && !it->second.probe_stale))) {
                continue;
            }
        }
        targets.push_back(DriveProbeTarget{key, wpd.root_path, 0, DRIVE_UNKNOWN});
    }

    if (targets.empty()) {
        return;
    }

    bool show_hidden = false;
    bool show_super_hidden = false;
    if (config_center_ != nullptr) {
        const auto cfg = config_center_->GetConfig().file_manager;
        show_hidden = cfg.show_hidden_files;
        show_super_hidden = cfg.show_super_hidden_files;
    }

    const uint64_t probe_gen = ++drive_probe_gen_;
    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;

    auto worker = [this, alive, ev_bus, probe_gen, show_hidden, show_super_hidden,
                   targets = std::move(targets)]() {
        if (!alive || !alive->load(std::memory_order_acquire) || ev_bus == nullptr) {
            return;
        }

        os::ScopedThreadErrorMode err_guard{};
        struct DriveProbeOutcome {
            uint64_t key = 0;
            std::wstring path;
            ProbeResult result = ProbeResult::Cancelled;
        };

        std::vector<DriveProbeOutcome> outcomes;
        outcomes.reserve(targets.size());
        for (const auto& t : targets) {
            if (!alive->load(std::memory_order_acquire)) {
                return;
            }
            ProbeResult probed = ProbeResult::NoSubfolders;
            if (t.dtype == DRIVE_CDROM) {
                if (!HasOpticalDriveMediaPresent(t.letter)) {
                    probed = ProbeResult::NoSubfolders;
                } else {
                    (void)os::DriveStorageUtils::QueryStorageDriveInfo(t.letter, nullptr, false);
                    probed = ProbeFolderHasVisibleSubfolder(t.path, show_hidden, show_super_hidden, alive);
                }
            } else {
                probed = ProbeFolderHasVisibleSubfolder(t.path, show_hidden, show_super_hidden, alive);
            }
            if (probed == ProbeResult::Cancelled) {
                return;
            }
            outcomes.push_back(DriveProbeOutcome{t.key, t.path, probed});
        }

        if (!alive->load(std::memory_order_acquire) || outcomes.empty()) {
            return;
        }

        ev_bus->PostCallbackToMainThread(
            [this, alive, probe_gen, outcomes = std::move(outcomes)]() {
                if (!alive || !alive->load(std::memory_order_acquire) || drive_probe_gen_ != probe_gen) {
                    return;
                }
                bool any_changed = false;
                for (const auto& out : outcomes) {
                    TreeNodeState& node = tree_nodes_[out.key];
                    if (node.path.empty()) {
                        node.path = out.path;
                    }
                    if (node.is_expanded || node.is_loading) {
                        continue;
                    }
                    const bool old_chev = ResolveHasChevron(&node);
                    if (out.result == ProbeResult::Indeterminate) {
                        if (node.probe_stale) {
                            node.probe_state = SubfolderProbeState::Unknown;
                            node.probe_stale = false;
                        }
                    } else {
                        const SubfolderProbeState st =
                            (out.result == ProbeResult::HasSubfolders)
                                ? SubfolderProbeState::HasSubfolders
                                : SubfolderProbeState::NoSubfolders;
                        node.probe_state = st;
                        node.probe_stale = false;
                        if (node.children_loaded &&
                            ((st == SubfolderProbeState::HasSubfolders) == node.children.empty())) {
                            node.children_loaded = false;
                            node.children.clear();
                        }
                    }
                    if (ResolveHasChevron(&node) != old_chev) {
                        any_changed = true;
                    }
                }
                if (any_changed) {
                    RebuildVisibleEntries();
                }
            });
    };

    if (thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
}

void NavigationSidebarView::ScheduleVisibleSubfolderProbes() {
    if (!has_any_unprobed_entries_ ||
        thread_pool_ == nullptr ||
        !thread_pool_->IsRunning() ||
        event_bus_ == nullptr) {
        return;
    }

    const RectF local = GetLocalBounds();
    if (local.Height() <= 1.0f || entries_.empty()) {
        return;
    }

    if (active_visible_probe_batches_ > 0 ||
        in_flight_visible_probes_.size() >= kMaxConcurrentVisibleProbes) {
        return;
    }

    struct VisibleProbeTarget {
        uint64_t parent_key = 0;
        uint64_t parent_req_gen = 0;
        size_t child_index = 0;
        uint64_t child_key = 0;
        std::wstring child_path;
    };

    const float overscan = kRowHeightDip * 8.0f;
    const float min_y = -overscan;
    const float max_y = local.Height() + overscan;
    const size_t remaining_capacity =
        (std::min)(kMaxVisibleProbeBatchSize, kMaxConcurrentVisibleProbes - in_flight_visible_probes_.size());

    std::vector<VisibleProbeTarget> batch;
    batch.reserve((std::min)(remaining_capacity, size_t{32}));

    for (const auto& entry : entries_) {
        if (entry.row_rect_local.bottom < min_y) {
            continue;
        }
        if (entry.row_rect_local.top > max_y) {
            break;
        }
        if (!entry.needs_subfolder_probe || entry.target_path.empty()) {
            continue;
        }
        const uint64_t ckey = ComputeTreeNodeKey(entry.target_path);
        if (in_flight_visible_probes_.contains(ckey)) {
            continue;
        }
        in_flight_visible_probes_.insert(ckey);
        batch.push_back(VisibleProbeTarget{
            entry.parent_tree_key,
            entry.parent_request_gen,
            entry.child_index_in_parent,
            ckey,
            entry.target_path});
        if (batch.size() >= remaining_capacity) {
            break;
        }
    }

    if (batch.empty()) {
        return;
    }

    bool show_hidden = false;
    bool show_super_hidden = false;
    if (config_center_ != nullptr) {
        const auto cfg = config_center_->GetConfig().file_manager;
        show_hidden = cfg.show_hidden_files;
        show_super_hidden = cfg.show_super_hidden_files;
    }

    const uint64_t batch_gen = visible_probe_gen_;
    const auto alive = alive_token_;
    core::EventBus* const ev_bus = event_bus_;
    ++active_visible_probe_batches_;

    thread_pool_->SubmitMta(
        [this, alive, ev_bus, batch_gen, show_hidden, show_super_hidden,
         targets = std::move(batch)]() mutable {
            if (!alive || !alive->load(std::memory_order_acquire) || ev_bus == nullptr) {
                return;
            }

            os::ScopedThreadErrorMode err_guard{};
            const uint64_t start_tick = ::GetTickCount64();

            struct VisibleProbeOutcome {
                uint64_t parent_key = 0;
                uint64_t parent_req_gen = 0;
                size_t child_index = 0;
                uint64_t child_key = 0;
                ProbeResult result = ProbeResult::Cancelled;
            };

            std::vector<uint64_t> submitted_keys;
            submitted_keys.reserve(targets.size());
            for (const auto& t : targets) {
                submitted_keys.push_back(t.child_key);
            }

            std::vector<VisibleProbeOutcome> outcomes;
            outcomes.reserve(targets.size());
            for (const auto& t : targets) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                if ((::GetTickCount64() - start_tick) >= kSidebarVisibleProbeTimeoutMs) {
                    break;
                }
                const ProbeResult res = ProbeFolderHasVisibleSubfolder(
                    t.child_path, show_hidden, show_super_hidden, alive);
                if (res == ProbeResult::Cancelled) {
                    return;
                }
                outcomes.push_back(VisibleProbeOutcome{
                    t.parent_key, t.parent_req_gen, t.child_index, t.child_key, res});
            }

            if (!alive->load(std::memory_order_acquire)) {
                return;
            }

            ev_bus->PostCallbackToMainThread(
                [this, alive, batch_gen, submitted = std::move(submitted_keys),
                 outcomes = std::move(outcomes)]() {
                    if (!alive || !alive->load(std::memory_order_acquire)) {
                        return;
                    }
                    if (visible_probe_gen_ != batch_gen) {
                        return;
                    }
                    if (active_visible_probe_batches_ > 0) {
                        --active_visible_probe_batches_;
                    }
                    for (const uint64_t ckey : submitted) {
                        in_flight_visible_probes_.erase(ckey);
                    }

                    bool any_chevron_added = false;
                    bool any_chevron_removed = false;
                    std::unordered_set<uint64_t> resolved_keys;
                    std::unordered_set<uint64_t> removed_chevron_keys;
                    resolved_keys.reserve(outcomes.size());

                    for (const auto& out : outcomes) {
                        auto pit = tree_nodes_.find(out.parent_key);
                        if (pit == tree_nodes_.end() ||
                            pit->second.request_gen != out.parent_req_gen ||
                            out.child_index >= pit->second.children.size()) {
                            continue;
                        }
                        auto& child = pit->second.children[out.child_index];
                        if (ComputeTreeNodeKey(child.full_path) != out.child_key) {
                            continue;
                        }

                        resolved_keys.insert(out.child_key);
                        const auto cit = tree_nodes_.find(out.child_key);
                        const TreeNodeState* cnode_ptr =
                            (cit != tree_nodes_.end()) ? &cit->second : nullptr;
                        const bool old_chev = ResolveHasChevron(cnode_ptr, child.probe_state);

                        if (out.result == ProbeResult::Indeterminate) {
                            child.skip_auto_probe = true;
                            if (cit != tree_nodes_.end() &&
                                !cit->second.is_expanded &&
                                !cit->second.is_loading &&
                                cit->second.probe_stale) {
                                cit->second.probe_state = SubfolderProbeState::Unknown;
                                cit->second.probe_stale = false;
                            }
                        } else {
                            const SubfolderProbeState new_state =
                                (out.result == ProbeResult::HasSubfolders)
                                    ? SubfolderProbeState::HasSubfolders
                                    : SubfolderProbeState::NoSubfolders;

                            child.probe_state = new_state;
                            if (cit != tree_nodes_.end() &&
                                !cit->second.is_expanded &&
                                !cit->second.is_loading) {
                                cit->second.probe_state = new_state;
                                cit->second.probe_stale = false;
                                if (cit->second.children_loaded &&
                                    ((new_state == SubfolderProbeState::HasSubfolders) ==
                                     cit->second.children.empty())) {
                                    cit->second.children_loaded = false;
                                    cit->second.children.clear();
                                }
                            }
                        }

                        const bool new_chev = ResolveHasChevron(cnode_ptr, child.probe_state);
                        if (!old_chev && new_chev) {
                            any_chevron_added = true;
                        } else if (old_chev && !new_chev) {
                            any_chevron_removed = true;
                            removed_chevron_keys.insert(out.child_key);
                        }
                    }

                    if (any_chevron_added) {
                        RebuildVisibleEntries();
                    } else {
                        if (!resolved_keys.empty()) {
                            bool any_remaining = false;
                            for (auto& entry : entries_) {
                                if (!entry.needs_subfolder_probe &&
                                    !(any_chevron_removed &&
                                      entry.has_chevron &&
                                      entry.kind == SidebarItemKind::TreeDirectory)) {
                                    continue;
                                }
                                const uint64_t ekey = ComputeTreeNodeKey(entry.target_path);
                                if (any_chevron_removed && removed_chevron_keys.contains(ekey)) {
                                    entry.has_chevron = false;
                                    entry.chevron_rect_local = {};
                                    entry.needs_subfolder_probe = false;
                                } else if (entry.needs_subfolder_probe) {
                                    if (resolved_keys.contains(ekey)) {
                                        entry.needs_subfolder_probe = false;
                                    } else {
                                        any_remaining = true;
                                    }
                                }
                            }
                            has_any_unprobed_entries_ = any_remaining;
                            if (any_chevron_removed) {
                                Invalidate();
                            }
                        }
                        if (has_any_unprobed_entries_) {
                            ScheduleVisibleSubfolderProbes();
                        }
                    }
                });
        });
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

        os::ScopedThreadErrorMode err_guard{};

        std::vector<TreeChildFolder> children;
        const uint64_t start_tick = ::GetTickCount64();

        if (shell_view::PortableDeviceManager::IsPortableDevicePath(norm_dir)) {
            std::vector<shell_view::PortableDeviceItem> wpd_items;
            if (shell_view::PortableDeviceManager::ListDirectory(norm_dir, wpd_items)) {
                for (auto& wi : wpd_items) {
                    if (!wi.is_directory) {
                        continue;
                    }
                    if (wi.is_hidden && !show_hidden) {
                        continue;
                    }
                    TreeChildFolder item{};
                    item.name = std::move(wi.name);
                    item.full_path = std::move(wi.full_path);
                    item.is_hidden = wi.is_hidden;
                    item.skip_auto_probe = false;
                    children.push_back(std::move(item));
                    if (children.size() >= kMaxSidebarSubfoldersPerNode) {
                        break;
                    }
                }
            }
        } else {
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
                item.is_hidden = (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
                item.skip_auto_probe =
                    shell_view::CloudSyncRootManager::IsUnhydratedCloudDirectoryAttributes(
                        fd.dwFileAttributes);
                children.push_back(std::move(item));

                if (children.size() >= kMaxSidebarSubfoldersPerNode ||
                    (::GetTickCount64() - start_tick) >= kSidebarSubfolderScanTimeoutMs) {
                    break;
                }
            } while (::FindNextFileW(hFind, &fd) != FALSE);
            ::FindClose(hFind);
        }
        }

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }

        std::sort(children.begin(), children.end(), [](const TreeChildFolder& a, const TreeChildFolder& b) {
            return ::StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
        });

        // Fast inline probe for the initial visible slice (capped by count & tight time budget) so
        // normal folders and the first screen of huge directories render with zero chevron flicker;
        // any remaining off-screen items stay Unknown and are probed on demand when scrolled into view.
        // For WPD (MTP/PTP) paths, skip inline probing so parent expansion renders immediately, and
        // let ScheduleVisibleSubfolderProbes probe visible children asynchronously with foreground yield.
        if (!children.empty() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(norm_dir) &&
            ShouldAutoProbeChildSubfolders(norm_dir)) {
            const uint64_t probe_start = ::GetTickCount64();
            size_t probed_count = 0;
            for (auto& item : children) {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                if (item.skip_auto_probe) {
                    continue;
                }
                if (probed_count >= kSidebarInlineProbeMaxCount ||
                    (::GetTickCount64() - probe_start) >= kSidebarInlineProbeBudgetMs) {
                    break;
                }
                ++probed_count;
                const ProbeResult probed = ProbeFolderHasVisibleSubfolder(
                    item.full_path, show_hidden, show_super_hidden, alive);
                if (probed == ProbeResult::Cancelled) {
                    return;
                }
                if (probed == ProbeResult::HasSubfolders) {
                    item.probe_state = SubfolderProbeState::HasSubfolders;
                } else if (probed == ProbeResult::NoSubfolders) {
                    item.probe_state = SubfolderProbeState::NoSubfolders;
                } else if (probed == ProbeResult::Indeterminate) {
                    item.skip_auto_probe = true;
                }
            }
        }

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
                it->second.probe_state = it->second.children.empty()
                    ? SubfolderProbeState::NoSubfolders
                    : SubfolderProbeState::HasSubfolders;
                it->second.probe_stale = false;
                if (it->second.children.empty()) {
                    it->second.is_expanded = false;
                }

                for (const auto& child : it->second.children) {
                    if (child.probe_state == SubfolderProbeState::Unknown && !child.skip_auto_probe) {
                        continue;
                    }
                    const uint64_t ckey = ComputeTreeNodeKey(child.full_path);
                    if (auto cit = tree_nodes_.find(ckey);
                        cit != tree_nodes_.end() && !cit->second.is_expanded && !cit->second.is_loading) {
                        if (child.probe_state == SubfolderProbeState::Unknown) {
                            if (cit->second.probe_stale) {
                                cit->second.probe_state = SubfolderProbeState::Unknown;
                                cit->second.probe_stale = false;
                            }
                        } else {
                            cit->second.probe_state = child.probe_state;
                            cit->second.probe_stale = false;
                            if (cit->second.children_loaded &&
                                ((child.probe_state == SubfolderProbeState::HasSubfolders) ==
                                 cit->second.children.empty())) {
                                cit->second.children_loaded = false;
                                cit->second.children.clear();
                            }
                        }
                    }
                }
                RebuildVisibleEntries();
            });
    };

    if (thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker));
    } else {
        worker();
    }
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
        const bool is_first_cloud_root =
            (entry.kind == SidebarItemKind::CloudSyncRoot &&
             i > 0 &&
             (entries_[i - 1].kind == SidebarItemKind::QuickAccessRoot ||
              entries_[i - 1].kind == SidebarItemKind::QuickAccessFolder));
        if (i > 0 &&
            (is_first_cloud_root ||
             entry.kind == SidebarItemKind::ThisPcRoot ||
             entry.kind == SidebarItemKind::LinuxRoot ||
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
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, v_scrollbar_->GetMaxScrollOffset());
    }

    if (has_any_unprobed_entries_) {
        ScheduleVisibleSubfolderProbes();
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
        entry.kind == SidebarItemKind::RecycleBin ||
        entry.kind == SidebarItemKind::PortableDevice) {
        return entry.display_name;
    }
    if (entry.kind == SidebarItemKind::ThisPcNamespace) {
        if (!entry.subtitle_text.empty()) {
            return entry.display_name + L"\n" + entry.subtitle_text;
        }
        if (!entry.target_path.empty()) {
            return entry.display_name + L"\n" + entry.target_path;
        }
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
            if (!shell_view::IsUncHostRootPath(entry.target_path)) {
                res.kind = shell_view::DropEntityKind::SubFolderItem;
                res.target_path = entry.target_path;
                res.target_display_name = entry.display_name;
            }
            return res;
        }
        if (entry.kind == SidebarItemKind::DriveVolume ||
            entry.kind == SidebarItemKind::CloudSyncRoot ||
            entry.kind == SidebarItemKind::LinuxDistro ||
            entry.kind == SidebarItemKind::TreeDirectory ||
            (entry.kind == SidebarItemKind::ThisPcNamespace &&
             entry.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked &&
             !entry.target_path.empty())) {
            if (!shell_view::PortableDeviceManager::IsPortableDevicePath(entry.target_path) &&
                !os::DriveStorageUtils::IsPathOnReadOnlyVolume(entry.target_path)) {
                res.kind = shell_view::DropEntityKind::SubFolderItem;
                res.target_path = entry.target_path;
                res.target_display_name = entry.display_name;
            }
            if (entry.has_chevron && !entry.is_expanded) {
                res.hover_dwell_id =
                    kNavHoverDwellTagPrefix | (ComputeTreeNodeKey(entry.target_path) & 0x00FFFFFFFFFFFFFFULL);
            }
            return res;
        }
        if (entry.kind == SidebarItemKind::LinuxRoot) {
            res.target_display_name = entry.display_name;
            if (!linux_expanded_) {
                res.hover_dwell_id =
                    kNavHoverDwellTagPrefix |
                    (ComputeTreeNodeKey(shell_view::kVirtualPathLinux) & 0x00FFFFFFFFFFFFFFULL);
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
             entry.kind == SidebarItemKind::CloudSyncRoot ||
             entry.kind == SidebarItemKind::LinuxDistro ||
             entry.kind == SidebarItemKind::TreeDirectory ||
             (entry.kind == SidebarItemKind::ThisPcNamespace &&
              entry.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked)) &&
            entry.has_chevron && !entry.is_expanded) {
            SetTreeNodeExpanded(entry.target_path, true);
            return true;
        }
        if (entry.kind == SidebarItemKind::LinuxRoot && !linux_expanded_) {
            linux_expanded_ = true;
            RebuildVisibleEntries();
            return true;
        }
        if (entry.kind == SidebarItemKind::ThisPcRoot && !this_pc_expanded_) {
            this_pc_expanded_ = true;
            RebuildVisibleEntries();
            RequestDriveRootProbesAsync(false);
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
        (entry.drive_type == DRIVE_FIXED || entry.drive_type == DRIVE_REMOVABLE) &&
        !(entry.drive_letter != 0 &&
          os::DriveStorageUtils::IsDriveVirtualFileSystemCached(entry.drive_letter)) &&
        !(entry.drive_letter != 0 && os::DriveStorageUtils::IsDriveReadOnlyCached(entry.drive_letter)) &&
        !(entry.drive_letter != 0 &&
          os::DriveStorageUtils::GetDriveBitLockerStatusCached(entry.drive_letter) ==
              os::DriveBitLockerStatus::Locked)) {
        shell_view::InlineRenameTarget target{};
        target.full_path_or_id = entry.target_path;
        const size_t paren = entry.display_name.rfind(L" (");
        target.raw_file_name = (paren != std::wstring::npos)
            ? entry.display_name.substr(0, paren)
            : entry.display_name;
        target.edit_bounds_dip = edit_bounds;
        target.is_directory = true;
        target.is_pinned_item_only = false;
        target.is_volume_label = true;
        return rename_controller_.BeginRename(target, this);
    }

    if (entry.kind == SidebarItemKind::TreeDirectory && !entry.target_path.empty() &&
        !shell_view::PortableDeviceManager::IsPortableDevicePath(entry.target_path)) {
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
    if (IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
        keyboard_focused_index_.has_value() && *keyboard_focused_index_ < entries_.size()) {
        return BeginInlineRenameForEntry(entries_[*keyboard_focused_index_]);
    }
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
    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    RectF local_clip{};
    if (has_clip) {
        const RectF win_bounds = GetWindowBounds();
        local_clip = ctx.clip_rect_dip.Offset(-win_bounds.left, -win_bounds.top);
        if (!local_bounds.Inflate(2.0f, 2.0f).Intersects(local_clip)) {
            return;
        }
    }

    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (surf_pal.nav_sidebar.a > 0.001f) {
        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.nav_sidebar)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(local_bounds.left, local_bounds.top, local_bounds.right, local_bounds.bottom),
                bg_br);
        }
    }
    ID2D1SolidColorBrush* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle);
    if (border_brush != nullptr) {
        ctx.dc->DrawLine(
            D2D1::Point2F(local_bounds.right - 1.0f, local_bounds.top),
            D2D1::Point2F(local_bounds.right - 1.0f, local_bounds.bottom),
            border_brush,
            1.0f);
    }

    const bool kb_mode = IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
    const std::optional<size_t> kb_cur_idx = kb_mode
        ? ((keyboard_focused_index_.has_value() && *keyboard_focused_index_ < entries_.size())
               ? keyboard_focused_index_
               : ResolveKeyboardCursorIndex())
        : std::nullopt;
    const ColorRgba txt_pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (txt_pri_col.r > 0.5f);

    for (size_t i = 0; i < entries_.size(); ++i) {
        const SidebarEntry& entry = entries_[i];
        const RectF& rc = entry.row_rect_local;

        // Subtle group separator above Cloud Sync Roots, "This PC", "Linux", and "Recycle Bin"
        const bool is_first_cloud_root =
            (entry.kind == SidebarItemKind::CloudSyncRoot &&
             i > 0 &&
             (entries_[i - 1].kind == SidebarItemKind::QuickAccessRoot ||
              entries_[i - 1].kind == SidebarItemKind::QuickAccessFolder));
        if (i > 0 &&
            (is_first_cloud_root ||
             entry.kind == SidebarItemKind::ThisPcRoot ||
             entry.kind == SidebarItemKind::LinuxRoot ||
             entry.kind == SidebarItemKind::RecycleBin) &&
            border_brush != nullptr) {
            const float sep_y = rc.top - 4.5f;
            const bool sep_in_clip =
                !has_clip || (sep_y >= local_clip.top - 2.0f && sep_y <= local_clip.bottom + 2.0f);
            if (sep_y >= 0.0f && sep_y <= local_bounds.Height() && sep_in_clip) {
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
        if (has_clip && !rc.Inflate(2.0f, 2.0f).Intersects(local_clip)) {
            continue;
        }

        const bool is_kb_cur = kb_cur_idx.has_value() && (*kb_cur_idx == i);
        const bool is_active =
            (!entry.target_path.empty() && PathsMatch(entry.target_path, active_path_));
        // Keep mouse navigation (!kb_mode) untouched: active folder always keeps full SelectionFill + Accent bar.
        // Only during keyboard navigation (kb_mode) does focus shift to is_kb_cur with a single focus ring,
        // while softening the non-cursor active folder so the two never visually collide.
        const bool show_accent_bar = kb_mode ? is_kb_cur : is_active;
        const bool show_muted_active_bar = kb_mode && is_active && !is_kb_cur;
        const bool is_hov = (hovered_index_.has_value() && *hovered_index_ == i);
        const bool is_prs = (pressed_index_.has_value() && *pressed_index_ == i && !pressed_on_chevron_);
        const bool is_cut_ghost =
            (entry.kind == SidebarItemKind::TreeDirectory &&
             file_op_engine_ != nullptr &&
             file_op_engine_->IsPathInCutGhostState(entry.target_path));
        const float item_opacity = (is_cut_ghost || entry.is_hidden) ? 0.50f : 1.0f;
        const bool is_renaming_entry =
            rename_controller_.IsRenaming() &&
            entry.kind != SidebarItemKind::QuickAccessFolder &&
            !entry.target_path.empty() &&
            shell_view::ArePathsEqualCaseAware(
                rename_controller_.GetActiveTarget().full_path_or_id,
                entry.target_path);

        if (is_active || is_kb_cur || is_hov || is_prs) {
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                6.0f,
                6.0f);
            const ThemeBrushRole fill_role = is_prs
                ? ThemeBrushRole::PressedOverlay
                : (show_accent_bar ? ThemeBrushRole::SelectionFill : ThemeBrushRole::HoverOverlay);
            if (auto* b = ctx.brushes->GetBrush(fill_role)) {
                ctx.dc->FillRoundedRectangle(rr, b);
            }
        }

        if (show_accent_bar) {
            if (auto* accent = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(rc.left + 2.0f, rc.top + 8.0f, rc.left + 5.0f, rc.bottom - 8.0f),
                    accent);
            }
        } else if (show_muted_active_bar) {
            const ColorRgba muted_accent =
                ctx.brushes->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(0.45f * ctx.accumulated_opacity);
            if (auto* accent = ctx.brushes->GetOrCreateSolidBrush(muted_accent)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(rc.left + 2.0f, rc.top + 8.0f, rc.left + 5.0f, rc.bottom - 8.0f),
                    accent);
            }
        }

        if (is_kb_cur && !is_renaming_entry) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                    D2D1::RectF(rc.left + 0.75f, rc.top + 0.75f, rc.right - 0.75f, rc.bottom - 0.75f),
                    5.25f,
                    5.25f);
                ctx.dc->DrawRoundedRectangle(focus_rr, focus_brush, 1.5f);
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

        ColorRgba icon_col = txt_pri_col;
        switch (entry.icon_glyph) {
            case FluentIconGlyph::Pinned:
                icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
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
            case FluentIconGlyph::Cloud:
                icon_col = is_dark_theme ? ColorRgba::FromHex("#4CC2FF") : ColorRgba::FromHex("#0078D4");
                break;
            case FluentIconGlyph::ThisPC:
            case FluentIconGlyph::HardDrive:
            case FluentIconGlyph::UsbDrive:
            case FluentIconGlyph::OpticalDisc:
            case FluentIconGlyph::NetworkDrive:
            case FluentIconGlyph::NetworkGlobe:
            case FluentIconGlyph::Terminal:
            case FluentIconGlyph::RecycleBinEmpty:
            case FluentIconGlyph::RecycleBinFull:
                icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
                break;
            default:
                if (is_active) {
                    icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
                }
                break;
        }
        icon_col.a *= item_opacity * ctx.accumulated_opacity;
        const std::wstring icon_lookup_path =
            (entry.kind == SidebarItemKind::ThisPcNamespace)
                ? shell_view::ThisPcNamespaceManager::BuildIconRequestPath(entry.namespace_clsid)
                : ((entry.kind == SidebarItemKind::PortableDevice)
                       ? shell_view::PortableDeviceManager::BuildDeviceIconRequestPath(entry.portable_device_token)
                       : entry.target_path);
        if (!TabBarController::TryDrawSystemPathIcon(
                ctx,
                icon_pipeline_,
                this,
                icon_lookup_path,
                icon_rc,
                16.0f,
                item_opacity * ctx.accumulated_opacity)) {
            if (auto* icon_b = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    entry.icon_glyph,
                    icon_rc,
                    icon_b,
                    16.0f);
            }
        }

        // Entry label text (suppress underneath InlineRenameController edit box when actively renaming)
        const float text_left = entry.text_left_local;
        const float text_w = (std::max)(0.0f, rc.right - text_left - 6.0f);
        if (text_w > 4.0f && !is_renaming_entry) {
            const TextFormatRole fmt_role = TextFormatRole::Body;
            auto layout = ctx.brushes->GetOrCreateTextLayout(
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
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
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
        const auto prev_hov = hovered_index_;
        hovered_index_ = new_hov;
        hovered_chevron_ = new_hov_chev;
        const RectF r1 = (prev_hov.has_value() && *prev_hov < entries_.size())
            ? entries_[*prev_hov].row_rect_local
            : RectF{};
        const RectF r2 = (hovered_index_.has_value() && *hovered_index_ < entries_.size())
            ? entries_[*hovered_index_].row_rect_local
            : RectF{};
        if (!r1.IsEmpty() && !r2.IsEmpty()) {
            const RectF combined{
                (std::min)(r1.left, r2.left),
                (std::min)(r1.top, r2.top),
                (std::max)(r1.right, r2.right),
                (std::max)(r1.bottom, r2.bottom),
            };
            InvalidateLocalRect(combined.Inflate(2.0f, 2.0f));
        } else if (!r1.IsEmpty()) {
            InvalidateLocalRect(r1.Inflate(2.0f, 2.0f));
        } else if (!r2.IsEmpty()) {
            InvalidateLocalRect(r2.Inflate(2.0f, 2.0f));
        }
    }
}

void NavigationSidebarView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (!is_reordering_quick_access_ && qa_insert_indicator_index_.has_value()) {
        qa_insert_indicator_index_.reset();
        Invalidate();
    }
    if (hovered_index_.has_value() || hovered_chevron_) {
        const auto prev_hov = hovered_index_;
        hovered_index_.reset();
        hovered_chevron_ = false;
        if (prev_hov.has_value() && *prev_hov < entries_.size() &&
            !entries_[*prev_hov].row_rect_local.IsEmpty()) {
            InvalidateLocalRect(entries_[*prev_hov].row_rect_local.Inflate(2.0f, 2.0f));
        }
    }
}

void NavigationSidebarView::OnMouseDown(ui::MouseEvent& event) {
    keyboard_focused_index_.reset();
    if (rename_controller_.IsRenaming()) {
        rename_controller_.CommitCurrentRename();
    }

    const auto hit_idx = HitTestEntryIndex(event.local_pos_dip);
    if (!hit_idx.has_value()) {
        if (event.button == ui::MouseButton::Right &&
            GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
            POINT screen_pt{
                DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
                DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
            ::ClientToScreen(GetHost()->GetHwnd(), &screen_pt);
            ShowBackgroundContextMenu(PointI{screen_pt.x, screen_pt.y});
            event.handled = true;
        }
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
        if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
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

        if (!was_chevron_press &&
            entry.kind == SidebarItemKind::ThisPcNamespace &&
            entry.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            shell_view::ThisPcNamespaceManager::LaunchCommandAsync(
                entry.open_exe_path,
                entry.open_arguments);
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
    // Double-clicking an expandable drive, folder, Linux, or This PC label toggles its tree expansion!
    if (entry.has_chevron &&
        (entry.kind == SidebarItemKind::ThisPcRoot ||
         entry.kind == SidebarItemKind::CloudSyncRoot ||
         entry.kind == SidebarItemKind::DriveVolume ||
         entry.kind == SidebarItemKind::PortableDevice ||
         entry.kind == SidebarItemKind::LinuxRoot ||
         entry.kind == SidebarItemKind::LinuxDistro ||
         entry.kind == SidebarItemKind::TreeDirectory ||
         (entry.kind == SidebarItemKind::ThisPcNamespace &&
          entry.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked)) &&
        !entry.chevron_rect_local.Contains(event.local_pos_dip)) {
        ToggleEntryExpanded(*hit_idx);
        event.handled = true;
    }
}

void NavigationSidebarView::OnMouseWheel(ui::MouseEvent& event) {
    if (event.is_horizontal_wheel) {
        return;
    }
    if (v_scrollbar_ && v_scrollbar_->IsScrollable()) {
        if (rename_controller_.IsRenaming()) {
            rename_controller_.CommitCurrentRename();
            if (rename_controller_.IsRenaming()) {
                event.handled = true;
                return;
            }
        }
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            kRowHeightDip + 2.0f, GetLocalBounds().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_offset_y_dip_,
            v_scrollbar_->GetMaxScrollOffset(),
            event.wheel_delta,
            notch_dist,
            [this](float new_offset) {
                if (std::abs(new_offset - scroll_offset_y_dip_) > 0.05f) {
                    scroll_offset_y_dip_ = new_offset;
                    LayoutEntryRects();
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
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

std::optional<size_t> NavigationSidebarView::ResolveKeyboardCursorIndex() const noexcept {
    if (entries_.empty()) {
        return std::nullopt;
    }
    if (keyboard_focused_index_.has_value() && *keyboard_focused_index_ < entries_.size()) {
        return keyboard_focused_index_;
    }
    // 1. Exact match with active_path_
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].target_path.empty() && PathsMatch(entries_[i].target_path, active_path_)) {
            return i;
        }
    }
    // 2. Deepest visible ancestor of active_path_ (e.g. when viewing an unexpanded deep subfolder)
    std::optional<size_t> best_ancestor;
    size_t best_len = 0;
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].target_path.empty() &&
            IsPathEqualOrDescendant(active_path_, entries_[i].target_path) &&
            entries_[i].target_path.size() >= best_len) {
            best_ancestor = i;
            best_len = entries_[i].target_path.size();
        }
    }
    if (best_ancestor.has_value()) {
        return best_ancestor;
    }
    return 0;
}

void NavigationSidebarView::EnsureEntryVisible(size_t entry_index) {
    if (entry_index >= entries_.size()) {
        return;
    }
    const RectF local = GetLocalBounds();
    if (local.Height() <= 1.0f) {
        return;
    }
    const RectF row_rc = entries_[entry_index].row_rect_local;
    const float doc_top = row_rc.top + scroll_offset_y_dip_;
    const float doc_bottom = row_rc.bottom + scroll_offset_y_dip_;
    float target_scroll = scroll_offset_y_dip_;
    if (doc_top < scroll_offset_y_dip_ + 4.0f) {
        target_scroll = (std::max)(0.0f, doc_top - 4.0f);
    } else if (doc_bottom > scroll_offset_y_dip_ + local.Height() - 4.0f) {
        target_scroll = doc_bottom - local.Height() + 4.0f;
    }
    const float max_scroll = (std::max)(0.0f, total_content_height_dip_ - local.Height());
    target_scroll = std::clamp(target_scroll, 0.0f, max_scroll);
    if (std::abs(target_scroll - scroll_offset_y_dip_) > 0.05f) {
        scroll_offset_y_dip_ = target_scroll;
        smooth_scroll_.Cancel(GetHost(), scroll_offset_y_dip_);
        if (v_scrollbar_) {
            v_scrollbar_->SetScrollOffset(scroll_offset_y_dip_);
        }
        LayoutEntryRects();
    }
}

bool NavigationSidebarView::OpenPropertiesForEntry(size_t entry_index) {
    if (entry_index >= entries_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return false;
    }

    const SidebarEntry& cur = entries_[entry_index];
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
        std::wstring qa_path = cur.target_path;
        if (pinned_mgr_ != nullptr && !qa_path.empty()) {
            qa_path = pinned_mgr_->ResolveQuickAccessTargetForOpen(qa_path);
        }
        const std::wstring effective_folder =
            ResolveEffectiveQuickAccessFolderPath(qa_path, desktop_model_);
        if (!effective_folder.empty() && !shell_view::IsUncHostRootPath(effective_folder)) {
            file_op_engine_->ShowNativePropertiesDialogAsync({effective_folder}, hwnd);
            return true;
        }
        return false;
    }
    if (cur.kind == SidebarItemKind::DriveVolume ||
        cur.kind == SidebarItemKind::CloudSyncRoot ||
        cur.kind == SidebarItemKind::LinuxDistro ||
        cur.kind == SidebarItemKind::TreeDirectory ||
        (cur.kind == SidebarItemKind::ThisPcNamespace &&
         cur.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked)) {
        if (!cur.target_path.empty() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(cur.target_path)) {
            file_op_engine_->ShowNativePropertiesDialogAsync({cur.target_path}, hwnd);
            return true;
        }
    }
    return false;
}

bool NavigationSidebarView::OpenPropertiesForActiveEntry() {
    if (entries_.empty()) {
        return false;
    }
    if (IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard() &&
        keyboard_focused_index_.has_value() && *keyboard_focused_index_ < entries_.size()) {
        return OpenPropertiesForEntry(*keyboard_focused_index_);
    }
    for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].target_path.empty() && PathsMatch(entries_[i].target_path, active_path_)) {
            return OpenPropertiesForEntry(i);
        }
    }
    return false;
}

void NavigationSidebarView::OnFocusGained() {
    if (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
        keyboard_focused_index_ = ResolveKeyboardCursorIndex();
        if (keyboard_focused_index_.has_value()) {
            EnsureEntryVisible(*keyboard_focused_index_);
        }
    } else {
        keyboard_focused_index_.reset();
    }
    Invalidate();
}

void NavigationSidebarView::OnFocusLost() {
    if (keyboard_focused_index_.has_value()) {
        keyboard_focused_index_.reset();
    }
    type_ahead_buf_.clear();
    Invalidate();
}

void NavigationSidebarView::OnChar(ui::CharEvent& event) {
    if (rename_controller_.IsRenaming() || entries_.empty()) {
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

    const size_t cur = ResolveKeyboardCursorIndex().value_or(0);
    const size_t start = single_repeat ? ((cur + 1) % entries_.size()) : cur;

    auto matches = [](const std::wstring& label, const std::wstring& prefix) -> bool {
        if (label.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (static_cast<wchar_t>(::towlower(label[i])) != prefix[i]) {
                return false;
            }
        }
        return true;
    };

    for (size_t offset = 0; offset < entries_.size(); ++offset) {
        const size_t idx = (start + offset) % entries_.size();
        if (matches(entries_[idx].display_name, type_ahead_buf_)) {
            if (auto* h = GetHost()) {
                h->SetFocusFromKeyboard(true);
            }
            keyboard_focused_index_ = idx;
            EnsureEntryVisible(idx);
            Invalidate();
            event.handled = true;
            return;
        }
    }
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
    const std::optional<size_t> active_idx = ResolveKeyboardCursorIndex();
    if (!active_idx.has_value()) {
        return;
    }

    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);
    const SidebarEntry cur = entries_[*active_idx];
    const HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;

    if (event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift && !ctrl && !alt)) {
        if (hwnd != nullptr && GetHost() != nullptr) {
            const uint32_t dpi = GetHost()->GetDpi();
            const RectF rc = cur.row_rect_local;
            const PointF win_pt = LocalToWindow(PointF{rc.left + 32.0f, rc.top + rc.Height() * 0.5f});
            POINT pt{DipToPhysical(win_pt.x, dpi), DipToPhysical(win_pt.y, dpi)};
            ::ClientToScreen(hwnd, &pt);
            ShowEntryContextMenu(*active_idx, PointI{pt.x, pt.y});
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_RETURN) {
        if (alt && !ctrl && !shift) {
            if (OpenPropertiesForEntry(*active_idx)) {
                event.handled = true;
            }
            return;
        }
        if (!alt && cur.kind == SidebarItemKind::ThisPcNamespace &&
            cur.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            shell_view::ThisPcNamespaceManager::LaunchCommandAsync(
                cur.open_exe_path,
                cur.open_arguments);
            event.handled = true;
            return;
        }
        if (!alt && !cur.target_path.empty() && on_navigate_) {
            const SidebarOpenDisposition disp =
                ctrl ? SidebarOpenDisposition::NewBackgroundTab
                     : (shift ? SidebarOpenDisposition::NewWindow : SidebarOpenDisposition::CurrentTab);
            on_navigate_(cur.target_path, disp);
            event.handled = true;
        } else if (!alt && cur.has_chevron) {
            ToggleEntryExpanded(*active_idx);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_SPACE && !ctrl && !alt && !shift) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        keyboard_focused_index_ = *active_idx;
        if (cur.has_chevron) {
            ToggleEntryExpanded(*active_idx);
        } else if (cur.kind == SidebarItemKind::ThisPcNamespace &&
                   cur.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            shell_view::ThisPcNamespaceManager::LaunchCommandAsync(
                cur.open_exe_path,
                cur.open_arguments);
        } else if (!cur.target_path.empty() && on_navigate_) {
            on_navigate_(cur.target_path, SidebarOpenDisposition::CurrentTab);
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_DELETE && !ctrl && !alt) {
        if (cur.kind == SidebarItemKind::TreeDirectory &&
            file_op_engine_ != nullptr && !cur.target_path.empty() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(cur.target_path)) {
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
            file_op_engine_ != nullptr && !cur.target_path.empty() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(cur.target_path)) {
            const std::wstring p = cur.target_path;
            (void)file_op_engine_->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), false, hwnd);
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'X' &&
            cur.kind == SidebarItemKind::TreeDirectory &&
            file_op_engine_ != nullptr && !cur.target_path.empty() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(cur.target_path)) {
            const std::wstring p = cur.target_path;
            (void)file_op_engine_->WriteFilesToClipboard(std::span<const std::wstring>(&p, 1), true, hwnd);
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.virtual_key == 'V' &&
            file_op_engine_ != nullptr &&
            shell_view::FileOperationEngine::CanPasteFilesFromClipboard() &&
            !shell_view::PortableDeviceManager::IsPortableDevicePath(cur.target_path)) {
            std::wstring dest_path;
            if (cur.kind == SidebarItemKind::DriveVolume && cur.drive_type != DRIVE_CDROM) {
                dest_path = cur.target_path;
            } else if (cur.kind == SidebarItemKind::CloudSyncRoot ||
                       cur.kind == SidebarItemKind::LinuxDistro ||
                       cur.kind == SidebarItemKind::TreeDirectory ||
                       (cur.kind == SidebarItemKind::ThisPcNamespace &&
                        cur.namespace_kind == shell_view::ThisPcNamespaceKind::FolderBacked)) {
                dest_path = cur.target_path;
            } else if (cur.kind == SidebarItemKind::QuickAccessFolder) {
                if (!shell_view::IsUncHostRootPath(cur.target_path)) {
                    dest_path =
                        (cur.target_path == shell_view::kVirtualPathDesktop)
                            ? ((desktop_model_ != nullptr && !desktop_model_->GetPersonalDesktopPath().empty())
                                   ? desktop_model_->GetPersonalDesktopPath().wstring()
                                   : QueryKnownFolderSafe(FOLDERID_Desktop))
                            : cur.target_path;
                }
            }
            if (!dest_path.empty()) {
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)file_op_engine_->PasteFilesFromClipboardAsync(dest_path, valid_owner);
                event.handled = true;
                return;
            }
        }
    }

    auto move_cursor_to = [&](size_t target_idx) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        keyboard_focused_index_ = (std::min)(target_idx, entries_.size() - 1);
        EnsureEntryVisible(*keyboard_focused_index_);
        Invalidate();
        event.handled = true;
    };

    if (event.virtual_key == VK_RIGHT && !ctrl && !alt) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        keyboard_focused_index_ = *active_idx;
        if (cur.has_chevron && !cur.is_expanded) {
            ToggleEntryExpanded(*active_idx);
            EnsureEntryVisible(*active_idx);
            Invalidate();
            event.handled = true;
        } else if (*active_idx + 1 < entries_.size() && entries_[*active_idx + 1].depth > cur.depth) {
            move_cursor_to(*active_idx + 1);
        } else {
            event.handled = true;
        }
    } else if (event.virtual_key == VK_LEFT && !ctrl && !alt) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        keyboard_focused_index_ = *active_idx;
        if (cur.has_chevron && cur.is_expanded) {
            ToggleEntryExpanded(*active_idx);
            EnsureEntryVisible(*active_idx);
            Invalidate();
            event.handled = true;
        } else if (cur.depth > 0) {
            for (size_t i = *active_idx; i > 0; --i) {
                if (entries_[i - 1].depth < cur.depth) {
                    move_cursor_to(i - 1);
                    return;
                }
            }
            event.handled = true;
        } else {
            event.handled = true;
        }
    } else if (event.virtual_key == VK_UP && !ctrl && !alt) {
        move_cursor_to((*active_idx > 0) ? (*active_idx - 1) : 0);
    } else if (event.virtual_key == VK_DOWN && !ctrl && !alt) {
        move_cursor_to((*active_idx + 1 < entries_.size()) ? (*active_idx + 1) : (entries_.size() - 1));
    } else if (event.virtual_key == VK_HOME && !ctrl && !alt) {
        move_cursor_to(0);
    } else if (event.virtual_key == VK_END && !ctrl && !alt) {
        move_cursor_to(entries_.size() - 1);
    } else if (event.virtual_key == VK_PRIOR && !ctrl && !alt) {
        const size_t page = (std::max)(size_t{1}, static_cast<size_t>(GetLocalBounds().Height() / kRowHeightDip));
        move_cursor_to((*active_idx > page) ? (*active_idx - page) : 0);
    } else if (event.virtual_key == VK_NEXT && !ctrl && !alt) {
        const size_t page = (std::max)(size_t{1}, static_cast<size_t>(GetLocalBounds().Height() / kRowHeightDip));
        move_cursor_to((std::min)(entries_.size() - 1, *active_idx + page));
    }
}

// ============================================================================
// Sidebar Context Menu Matrix (Quick Access, This PC, Drives, Tree Folders, Recycle Bin)
// ============================================================================

std::vector<ui::PopupMenuItem> NavigationSidebarView::BuildNavPaneDisplayMenuItems(
    FileManagerStateStore* state_store,
    std::function<void()> on_changed) {
    std::vector<ui::PopupMenuItem> items;
    if (state_store == nullptr) {
        return items;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // Group 1: Built-in navigation pane sections (symmetric with This PC display)
    {
        const auto layout = state_store->GetLayoutState();
        const bool cur_qa = layout.show_nav_quick_access;
        const bool next_qa = !cur_qa;
        ui::PopupMenuItem qa_it{};
        qa_it.label = is_en ? L"Quick access" : ZhUiC(L"快速访问");
        qa_it.is_checked = cur_qa;
        qa_it.on_invoke = [state_store, next_qa, on_changed]() {
            state_store->SetShowNavQuickAccess(next_qa);
            if (on_changed) {
                on_changed();
            }
        };
        items.push_back(std::move(qa_it));

        if (!DirectoryEnumerator::GetCachedWslDistros().empty()) {
            const bool cur_linux = layout.show_nav_linux;
            const bool next_linux = !cur_linux;
            ui::PopupMenuItem linux_it{};
            linux_it.label = L"Linux";
            linux_it.is_checked = cur_linux;
            linux_it.on_invoke = [state_store, next_linux, on_changed]() {
                state_store->SetShowNavLinux(next_linux);
                if (on_changed) {
                    on_changed();
                }
            };
            items.push_back(std::move(linux_it));
        }

        const bool cur_rb = layout.show_nav_recycle_bin;
        const bool next_rb = !cur_rb;
        ui::PopupMenuItem rb_it{};
        rb_it.label = std::wstring(Tr(StringId::FileMgrRecycleBin));
        rb_it.is_checked = cur_rb;
        rb_it.on_invoke = [state_store, next_rb, on_changed]() {
            state_store->SetShowNavRecycleBin(next_rb);
            if (on_changed) {
                on_changed();
            }
        };
        items.push_back(std::move(rb_it));
    }

    // Group 2: Detected OS-standard CFAPI cloud sync roots actively registered in Explorer Desktop\NameSpace
    const auto sync_roots = shell_view::CloudSyncRootManager::GetCachedSyncRoots();
    std::vector<const shell_view::CloudSyncRootInfo*> nav_sync_roots;
    nav_sync_roots.reserve(sync_roots.size());
    for (const auto& root : sync_roots) {
        if (root.is_nav_pane_registered) {
            nav_sync_roots.push_back(&root);
        }
    }
    if (!nav_sync_roots.empty()) {
        items.push_back(ui::PopupMenuItem::Separator());
        for (const auto* root : nav_sync_roots) {
            const bool is_visible =
                state_store->IsCloudRootVisibleInNavPane(root->root_path, root->show_in_nav_pane);
            const bool next_visible = !is_visible;

            ui::PopupMenuItem it{};
            it.label = root->display_name;
            it.is_checked = is_visible;
            it.on_invoke = [state_store, root_path = root->root_path, next_visible, on_changed]() {
                state_store->SetCloudRootNavVisibility(root_path, next_visible);
                if (on_changed) {
                    on_changed();
                }
            };
            items.push_back(std::move(it));
        }
    }
    return items;
}

void NavigationSidebarView::ShowBackgroundContextMenu(PointI screen_pt) {
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    auto on_nav_display_changed = on_cloud_nav_visibility_changed_;

    std::vector<ui::PopupMenuItem> items;
    auto nav_display_items = BuildNavPaneDisplayMenuItems(
        state_store_,
        [weak_self, on_nav_display_changed]() {
            if (auto locked = weak_self.lock()) {
                static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
            }
            if (on_nav_display_changed) {
                on_nav_display_changed();
            }
        });
    if (!nav_display_items.empty()) {
        ui::PopupMenuItem nav_sub{};
        nav_sub.label = is_en ? L"Navigation pane display" : ZhUiC(L"导航窗格显示");
        nav_sub.icon = core::FluentIconGlyph::GlobalNavButton;
        nav_sub.submenu_items = std::move(nav_display_items);
        items.push_back(std::move(nav_sub));
        items.push_back(ui::PopupMenuItem::Separator());
    }

    ui::PopupMenuItem refresh_it{};
    refresh_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
    refresh_it.icon = core::FluentIconGlyph::Refresh;
    refresh_it.on_invoke = [weak_self]() {
        if (auto locked = weak_self.lock()) {
            static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
        }
    };
    items.push_back(std::move(refresh_it));

    popup.ShowAtScreenPoint(GetHost()->GetHwnd(), screen_pt, std::move(items));
}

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

    if (entry.kind == SidebarItemKind::PortableDevice ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(entry.target_path)) {
        std::vector<ui::PopupMenuItem> wpd_items;
        if (entry.has_chevron) {
            ui::PopupMenuItem exp_it{};
            exp_it.label = entry.is_expanded
                ? (is_en ? L"Collapse" : ZhUiC(L"折叠"))
                : (is_en ? L"Expand" : ZhUiC(L"展开"));
            exp_it.icon = entry.is_expanded
                ? core::FluentIconGlyph::ChevronDown
                : core::FluentIconGlyph::ChevronRight;
            exp_it.on_invoke = [weak_self, path = entry.target_path, cur_exp = entry.is_expanded]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->SetTreeNodeExpanded(
                        path, !cur_exp);
                }
            };
            wpd_items.push_back(std::move(exp_it));
            wpd_items.push_back(ui::PopupMenuItem::Separator());
        }
        {
            ui::PopupMenuItem open_it{};
            open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_it.icon = core::FluentIconGlyph::Folder;
            open_it.on_invoke = [weak_self, path = entry.target_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
                    if (self->on_navigate_ && !path.empty()) {
                        self->on_navigate_(path, SidebarOpenDisposition::CurrentTab);
                    }
                }
            };
            wpd_items.push_back(std::move(open_it));
        }
        {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [weak_self, path = entry.target_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
                    if (self->on_navigate_ && !path.empty()) {
                        self->on_navigate_(path, SidebarOpenDisposition::NewForegroundTab);
                    }
                }
            };
            wpd_items.push_back(std::move(open_tab));
        }
        {
            ui::PopupMenuItem open_win{};
            open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
            open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
            open_win.on_invoke = [weak_self, path = entry.target_path]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
                    if (self->on_navigate_ && !path.empty()) {
                        self->on_navigate_(path, SidebarOpenDisposition::NewWindow);
                    }
                }
            };
            wpd_items.push_back(std::move(open_win));
        }
        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(wpd_items));
        return;
    }

    if (entry.kind == SidebarItemKind::ThisPcNamespace) {
        std::vector<ui::PopupMenuItem> ns_items;
        if (entry.namespace_kind == shell_view::ThisPcNamespaceKind::CommandLaunch) {
            {
                ui::PopupMenuItem open_it{};
                open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
                open_it.shortcut_hint = L"Enter";
                open_it.icon = core::FluentIconGlyph::OpenInNewWindow;
                open_it.on_invoke = [exe = entry.open_exe_path, args = entry.open_arguments]() {
                    shell_view::ThisPcNamespaceManager::LaunchCommandAsync(exe, args);
                };
                ns_items.push_back(std::move(open_it));
            }
            if (state_store_ != nullptr && !entry.namespace_clsid.empty()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem hide_it{};
                hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
                hide_it.icon = core::FluentIconGlyph::Hide;
                hide_it.on_invoke = [weak_self, store = state_store_, clsid = entry.namespace_clsid,
                                     on_changed = on_this_pc_drive_visibility_changed_]() {
                    store->SetThisPcNamespaceVisibility(clsid, false);
                    if (on_changed) {
                        on_changed();
                    } else if (auto locked = weak_self.lock()) {
                        static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                    }
                };
                ns_items.push_back(std::move(hide_it));
            }
        } else {
            if (entry.has_chevron) {
                ui::PopupMenuItem exp_it{};
                exp_it.label = entry.is_expanded
                    ? (is_en ? L"Collapse" : ZhUiC(L"折叠"))
                    : (is_en ? L"Expand" : ZhUiC(L"展开"));
                exp_it.icon = entry.is_expanded
                    ? core::FluentIconGlyph::ChevronDown
                    : core::FluentIconGlyph::ChevronRight;
                exp_it.on_invoke = [weak_self, path = entry.target_path, cur_exp = entry.is_expanded]() {
                    if (auto locked = weak_self.lock()) {
                        static_cast<NavigationSidebarView*>(locked.get())->SetTreeNodeExpanded(
                            path, !cur_exp);
                    }
                };
                ns_items.push_back(std::move(exp_it));
            }
            {
                ui::PopupMenuItem open_it{};
                open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
                open_it.shortcut_hint = L"Enter";
                open_it.icon = core::FluentIconGlyph::Folder;
                open_it.on_invoke = [weak_self, path = entry.target_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<NavigationSidebarView*>(locked.get());
                        if (self->on_navigate_ && !path.empty()) {
                            self->on_navigate_(path, SidebarOpenDisposition::CurrentTab);
                        }
                    }
                };
                ns_items.push_back(std::move(open_it));
            }
            {
                ui::PopupMenuItem open_tab{};
                open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
                open_tab.icon = core::FluentIconGlyph::Add;
                open_tab.on_invoke = [weak_self, path = entry.target_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<NavigationSidebarView*>(locked.get());
                        if (self->on_navigate_ && !path.empty()) {
                            self->on_navigate_(path, SidebarOpenDisposition::NewForegroundTab);
                        }
                    }
                };
                ns_items.push_back(std::move(open_tab));
            }
            {
                ui::PopupMenuItem open_win{};
                open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
                open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
                open_win.on_invoke = [weak_self, path = entry.target_path]() {
                    if (auto locked = weak_self.lock()) {
                        auto* self = static_cast<NavigationSidebarView*>(locked.get());
                        if (self->on_navigate_ && !path.empty()) {
                            self->on_navigate_(path, SidebarOpenDisposition::NewWindow);
                        }
                    }
                };
                ns_items.push_back(std::move(open_win));
            }

            ns_items.push_back(ui::PopupMenuItem::Separator());

            if (pinned_mgr != nullptr && !entry.target_path.empty()) {
                const bool in_qa =
                    pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, entry.target_path);
                ui::PopupMenuItem qa_it{};
                qa_it.label = in_qa ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                                    : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
                qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
                qa_it.on_invoke = [pinned_mgr, path = entry.target_path, title = entry.display_name]() {
                    (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, path, title);
                };
                ns_items.push_back(std::move(qa_it));
            }

            if (state_store_ != nullptr && !entry.namespace_clsid.empty()) {
                ui::PopupMenuItem hide_it{};
                hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
                hide_it.icon = core::FluentIconGlyph::Hide;
                hide_it.on_invoke = [weak_self, store = state_store_, clsid = entry.namespace_clsid,
                                     on_changed = on_this_pc_drive_visibility_changed_]() {
                    store->SetThisPcNamespaceVisibility(clsid, false);
                    if (on_changed) {
                        on_changed();
                    } else if (auto locked = weak_self.lock()) {
                        static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                    }
                };
                ns_items.push_back(std::move(hide_it));
            }

            if (!entry.target_path.empty()) {
                {
                    ui::PopupMenuItem term_it{};
                    term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
                    term_it.icon = core::FluentIconGlyph::Terminal;
                    term_it.on_invoke = [path = entry.target_path]() {
                        shell_view::NativeContextMenuHost::LaunchTerminalInDirectory(path);
                    };
                    ns_items.push_back(std::move(term_it));
                }
                {
                    ui::PopupMenuItem copy_path{};
                    copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
                    copy_path.shortcut_hint = L"Ctrl+Shift+C";
                    copy_path.icon = core::FluentIconGlyph::ClipboardList;
                    copy_path.on_invoke = [path = entry.target_path, hwnd]() {
                        const std::array<std::wstring, 1> single{path};
                        const HWND valid_owner =
                            (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                        (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(
                            single, valid_owner);
                    };
                    ns_items.push_back(std::move(copy_path));
                }
            }

            if (!entry.target_path.empty() && file_op != nullptr &&
                shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem paste_it{};
                paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
                paste_it.shortcut_hint = L"Ctrl+V";
                paste_it.icon = core::FluentIconGlyph::Paste;
                paste_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                    const HWND valid_owner =
                        (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                    (void)file_op->PasteFilesFromClipboardAsync(path, valid_owner);
                };
                ns_items.push_back(std::move(paste_it));
            }

            if (!entry.target_path.empty()) {
                ns_items.push_back(ui::PopupMenuItem::Separator());
                ui::PopupMenuItem prop_it{};
                prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
                prop_it.shortcut_hint = L"Alt+Enter";
                prop_it.icon = core::FluentIconGlyph::Properties;
                prop_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                    const HWND valid_owner =
                        (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                    if (file_op != nullptr) {
                        file_op->ShowNativePropertiesDialogAsync({path}, valid_owner);
                    } else {
                        ::SHObjectProperties(valid_owner, SHOP_FILEPATH, path.c_str(), nullptr);
                    }
                };
                ns_items.push_back(std::move(prop_it));
            }
        }

        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(ns_items));
        return;
    }

    if (entry.kind == SidebarItemKind::QuickAccessRoot) {
        std::vector<ui::PopupMenuItem> items;
        {
            ui::PopupMenuItem toggle_it{};
            toggle_it.label = quick_access_expanded_
                                  ? (is_en ? L"Collapse" : ZhUiC(L"折叠"))
                                  : (is_en ? L"Expand" : ZhUiC(L"展开"));
            toggle_it.icon = quick_access_expanded_
                                 ? core::FluentIconGlyph::ChevronUp
                                 : core::FluentIconGlyph::ChevronDown;
            toggle_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
                    self->quick_access_expanded_ = !self->quick_access_expanded_;
                    self->RebuildVisibleEntries();
                }
            };
            items.push_back(std::move(toggle_it));
        }

        if (state_store_ != nullptr) {
            ui::PopupMenuItem hide_it{};
            hide_it.label = is_en ? L"Hide from navigation pane" : ZhUiC(L"从导航窗格隐藏");
            hide_it.icon = core::FluentIconGlyph::Hide;
            hide_it.on_invoke = [weak_self, store = state_store_,
                                 on_nav_display_changed = on_cloud_nav_visibility_changed_]() {
                store->SetShowNavQuickAccess(false);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
                if (on_nav_display_changed) {
                    on_nav_display_changed();
                }
            };
            items.push_back(std::move(hide_it));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem refresh_it{};
            refresh_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
            refresh_it.icon = core::FluentIconGlyph::Refresh;
            refresh_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
                }
            };
            items.push_back(std::move(refresh_it));
        }

        (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
        return;
    }

    if (entry.kind == SidebarItemKind::QuickAccessFolder) {
        QuickAccessContextMenuParams params{};
        params.target_path = entry.target_path;
        params.display_name = entry.display_name;
        params.icon_glyph = entry.icon_glyph;
        params.owner_hwnd = hwnd;
        params.pinned_mgr = pinned_mgr;
        params.desktop_model = desktop_model;
        params.file_op_engine = file_op;
        params.thread_pool = thread_pool;
        params.render_engine = render_engine;
        params.on_navigate = [weak_self](const std::wstring& path, SidebarOpenDisposition disp) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<NavigationSidebarView*>(locked.get());
                if (self->on_navigate_) {
                    self->on_navigate_(path, disp);
                }
            }
        };
        params.on_after_unpin = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
            }
        };
        (void)popup.ShowAtScreenPoint(
            hwnd, screen_pt, BuildQuickAccessFolderContextMenuItems(params));
        return;
    }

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

    // Optional Expand / Collapse item for expandable tree nodes (This PC, CloudSyncRoot, Drive, Linux, Distro, TreeDirectory)
    if (entry.has_chevron &&
        (entry.kind == SidebarItemKind::ThisPcRoot ||
         entry.kind == SidebarItemKind::CloudSyncRoot ||
         entry.kind == SidebarItemKind::DriveVolume ||
         entry.kind == SidebarItemKind::PortableDevice ||
         entry.kind == SidebarItemKind::LinuxRoot ||
         entry.kind == SidebarItemKind::LinuxDistro ||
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
                    if (self->this_pc_expanded_) {
                        self->RequestDriveRootProbesAsync(false);
                    }
                } else if (kind == SidebarItemKind::LinuxRoot) {
                    self->linux_expanded_ = !cur_exp;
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
        open_cur.icon = (entry.kind == SidebarItemKind::RecycleBin ||
                         entry.kind == SidebarItemKind::LinuxRoot)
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

    if (entry.kind == SidebarItemKind::TreeDirectory ||
        entry.kind == SidebarItemKind::CloudSyncRoot ||
        entry.kind == SidebarItemKind::LinuxDistro) {
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [term_dir = entry.target_path]() {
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
                            const std::wstring norm_parent = NormalizePathForMatch(parent_dir);
                            auto& pnode = self->tree_nodes_[ComputeTreeNodeKey(norm_parent)];
                            pnode.path = norm_parent;
                            pnode.children_loaded = false;
                            pnode.probe_state = SubfolderProbeState::HasSubfolders;
                            pnode.probe_stale = false;
                            self->SetTreeNodeExpanded(norm_parent, true);
                        }
                    }
                });
        };
        return nf;
    };

    if (entry.kind == SidebarItemKind::ThisPcRoot) {
        {
            ui::PopupMenuItem mgmt{};
            mgmt.label = is_en ? L"Manage" : ZhUiC(L"管理");
            mgmt.icon = core::FluentIconGlyph::ComputerManage;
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
            map_drv.icon = core::FluentIconGlyph::NetworkDrive;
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
            disc_drv.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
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
        const bool is_drive_virtual_fs =
            (entry.drive_letter != 0) &&
            os::DriveStorageUtils::IsDriveVirtualFileSystemCached(entry.drive_letter);
        const bool is_drive_ejectable =
            (entry.drive_letter != 0) &&
            os::DriveStorageUtils::IsDriveEjectableCached(entry.drive_letter);
        const bool is_drive_read_only =
            (entry.drive_type == DRIVE_CDROM) ||
            ((entry.drive_letter != 0) &&
             os::DriveStorageUtils::IsDriveReadOnlyCached(entry.drive_letter));

        // Group 2: Device & quick actions (Eject / Disconnect / Pin to Quick access [fixed & network] / Terminal / Copy path)
        if (is_drive_ejectable) {
            ui::PopupMenuItem eject_it{};
            eject_it.label = is_en ? L"Eject" : ZhUiC(L"弹出");
            eject_it.icon = core::FluentIconGlyph::Eject;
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
            disc_it.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
            disc_it.on_invoke = [weak_self, letter = entry.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->DisconnectNetworkDriveAsync(letter);
                }
            };
            items.push_back(std::move(disc_it));
        }

        if (pinned_mgr != nullptr && !entry.target_path.empty()) {
            const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, entry.target_path);
            const bool allow_pin_qa = (entry.drive_type == DRIVE_FIXED || entry.drive_type == DRIVE_REMOTE);
            if (allow_pin_qa || in_qa) {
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
        }

        if (is_drive_virtual_fs && state_store_ != nullptr) {
            ui::PopupMenuItem hide_it{};
            hide_it.label = is_en ? L"Hide from This PC" : ZhUiC(L"从此电脑隐藏");
            hide_it.icon = core::FluentIconGlyph::Hide;
            hide_it.on_invoke = [weak_self, store = state_store_, letter = entry.drive_letter,
                                 on_changed = on_this_pc_drive_visibility_changed_]() {
                store->SetVirtualDriveThisPcVisibility(letter, false);
                if (on_changed) {
                    on_changed();
                } else if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
            };
            items.push_back(std::move(hide_it));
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

        if (!entry.target_path.empty()) {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [path = entry.target_path, hwnd]() {
                const std::array<std::wstring, 1> single{path};
                const HWND valid_owner = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
                (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, valid_owner);
            };
            items.push_back(std::move(copy_path));
        }

        // Group 3: Edit (Paste / Rename)
        const bool show_paste =
            (!is_drive_read_only && file_op != nullptr &&
             shell_view::FileOperationEngine::CanPasteFilesFromClipboard());
        const bool show_rename =
            ((entry.drive_type == DRIVE_FIXED || entry.drive_type == DRIVE_REMOVABLE) &&
             !is_drive_virtual_fs &&
             !is_drive_read_only &&
             !(entry.drive_letter != 0 &&
               os::DriveStorageUtils::GetDriveBitLockerStatusCached(entry.drive_letter) ==
                   os::DriveBitLockerStatus::Locked));
        if (show_paste || show_rename) {
            items.push_back(ui::PopupMenuItem::Separator());
            if (show_paste) {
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
            if (show_rename) {
                items.push_back(make_rename_item());
            }
        }

        // Group 4: Maintenance (Format...)
        if (entry.drive_letter >= L'A' && entry.drive_letter <= L'Z' &&
            entry.drive_type != DRIVE_REMOTE &&
            entry.drive_type != DRIVE_RAMDISK &&
            !is_drive_virtual_fs &&
            !is_drive_read_only &&
            !IsSystemDriveLetter(entry.drive_letter)) {
            items.push_back(ui::PopupMenuItem::Separator());
            ui::PopupMenuItem fmt_it{};
            fmt_it.label = is_en ? L"Format..." : ZhUiC(L"格式化...");
            fmt_it.icon = core::FluentIconGlyph::HardDrive;
            fmt_it.is_danger = false;
            fmt_it.on_invoke = [weak_self, thread_pool, hwnd, letter = entry.drive_letter]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<NavigationSidebarView*>(locked.get());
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
            prop_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                if (file_op != nullptr) {
                    file_op->ShowNativePropertiesDialogAsync({path}, hwnd);
                }
            };
            items.push_back(std::move(prop_it));
        }
    } else if (entry.kind == SidebarItemKind::LinuxRoot) {
        if (state_store_ != nullptr) {
            ui::PopupMenuItem hide_it{};
            hide_it.label = is_en ? L"Hide from navigation pane" : ZhUiC(L"从导航窗格隐藏");
            hide_it.icon = core::FluentIconGlyph::Hide;
            hide_it.on_invoke = [weak_self, store = state_store_,
                                 on_nav_display_changed = on_cloud_nav_visibility_changed_]() {
                store->SetShowNavLinux(false);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
                if (on_nav_display_changed) {
                    on_nav_display_changed();
                }
            };
            items.push_back(std::move(hide_it));
        }

        ui::PopupMenuItem refresh_it{};
        refresh_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
        refresh_it.icon = core::FluentIconGlyph::Refresh;
        refresh_it.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
            }
        };
        items.push_back(std::move(refresh_it));
    } else if (entry.kind == SidebarItemKind::CloudSyncRoot) {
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

        if (state_store_ != nullptr) {
            ui::PopupMenuItem hide_it{};
            hide_it.label = is_en ? L"Hide from navigation pane" : ZhUiC(L"从导航窗格隐藏");
            hide_it.icon = core::FluentIconGlyph::Hide;
            hide_it.on_invoke = [weak_self, store = state_store_, path = entry.target_path,
                                 on_cloud_changed = on_cloud_nav_visibility_changed_]() {
                store->SetCloudRootNavVisibility(path, false);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
                if (on_cloud_changed) {
                    on_cloud_changed();
                }
            };
            items.push_back(std::move(hide_it));
        }

        items.push_back(make_new_folder_item(entry.target_path));

        if (file_op != nullptr && shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                (void)file_op->PasteFilesFromClipboardAsync(path, hwnd);
            };
            items.push_back(std::move(paste_it));
        }

        {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [path = entry.target_path, hwnd]() {
                const std::array<std::wstring, 1> single{path};
                (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, hwnd);
            };
            items.push_back(std::move(copy_path));
        }

        items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem refresh_it{};
            refresh_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
            refresh_it.icon = core::FluentIconGlyph::Refresh;
            refresh_it.on_invoke = [weak_self]() {
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RefreshSidebarEntries();
                }
            };
            items.push_back(std::move(refresh_it));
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
    } else if (entry.kind == SidebarItemKind::LinuxDistro) {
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

        items.push_back(make_new_folder_item(entry.target_path));

        if (file_op != nullptr && shell_view::FileOperationEngine::CanPasteFilesFromClipboard()) {
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, path = entry.target_path, hwnd]() {
                (void)file_op->PasteFilesFromClipboardAsync(path, hwnd);
            };
            items.push_back(std::move(paste_it));
        }

        {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [path = entry.target_path, hwnd]() {
                const std::array<std::wstring, 1> single{path};
                (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(single, hwnd);
            };
            items.push_back(std::move(copy_path));
        }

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

        if (state_store_ != nullptr) {
            ui::PopupMenuItem hide_it{};
            hide_it.label = is_en ? L"Hide from navigation pane" : ZhUiC(L"从导航窗格隐藏");
            hide_it.icon = core::FluentIconGlyph::Hide;
            hide_it.on_invoke = [weak_self, store = state_store_,
                                 on_nav_display_changed = on_cloud_nav_visibility_changed_]() {
                store->SetShowNavRecycleBin(false);
                if (auto locked = weak_self.lock()) {
                    static_cast<NavigationSidebarView*>(locked.get())->RebuildVisibleEntries();
                }
                if (on_nav_display_changed) {
                    on_nav_display_changed();
                }
            };
            items.push_back(std::move(hide_it));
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
    const HWND owner_hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;

    auto task = [this, alive, ev_bus, owner_hwnd, drive_letter = upper_letter]() {
        if (!alive || !alive->load(std::memory_order_acquire)) {
            return;
        }
        const wchar_t root[4]{drive_letter, L':', L'\\', L'\0'};
        const bool is_cdrom = (::GetDriveTypeW(root) == DRIVE_CDROM);
        const bool is_virtual = os::DriveStorageUtils::IsDriveVirtualDiskCached(drive_letter);

        const os::DriveEjectResult eject_res =
            os::DriveStorageUtils::TryEjectOrDetachDrive(drive_letter, owner_hwnd);

        if (eject_res.user_cancelled) {
            return;
        }

        ThisPcDrivesView::DriveEjectVetoInfo veto_info{};
        veto_info.eject_start_ft = eject_res.veto.eject_start_ft;
        veto_info.target_device_instance_id = eject_res.veto.target_device_instance_id;
        veto_info.disk_device_instance_id = eject_res.veto.disk_device_instance_id;
        veto_info.veto_type = eject_res.veto.veto_type;
        veto_info.veto_name = eject_res.veto.veto_name;

        std::wstring blocker_app;
        if (!eject_res.succeeded && eject_res.is_in_use_error) {
            const auto blockers =
                ThisPcDrivesView::DiagnoseDriveEjectBlockers(drive_letter, veto_info);
            const bool is_en_join = (I18n::GetLanguage() == Language::EnUS);
            const wchar_t* sep = is_en_join ? L", " : L"、";
            for (size_t i = 0; i < blockers.size() && i < 3; ++i) {
                if (i > 0) {
                    blocker_app += sep;
                }
                blocker_app += blockers[i];
            }
        }

        if (!alive->load(std::memory_order_acquire)) {
            return;
        }

        if (ev_bus != nullptr) {
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            events::ShowMiniOsdEvent osd{};
            osd.kind = eject_res.succeeded ? events::MiniOsdKind::ToastWarning : events::MiniOsdKind::ToastError;
            osd.durationMs = 3500;
            if (eject_res.succeeded) {
                if (is_cdrom || is_virtual) {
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
            } else if (eject_res.is_in_use_error) {
                osd.messageText = is_en
                    ? (std::wstring(L"Cannot eject: Drive (") + drive_letter + L":) is currently in use")
                    : (std::wstring(ZhUi(L"无法弹出：设备 (")) + drive_letter + std::wstring(ZhUi(L":) 正在被占用")));
            } else {
                osd.messageText = is_en
                    ? (std::wstring(L"Unable to eject drive (") + drive_letter + L":)")
                    : (std::wstring(ZhUi(L"无法弹出驱动器 (")) + drive_letter + L":)");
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

} // namespace liteshell::modules::file_manager
