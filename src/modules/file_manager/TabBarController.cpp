#include "os/pch.h"
#include "modules/file_manager/TabBarController.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "shell_view/PortableDeviceManager.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "shell_view/CloudSyncRootManager.h"
#include "ui/LayoutEngine.h"
#include "ui/controls/PopupMenuWindow.h"
#include <cwctype>

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] std::wstring CanonicalizeTabPath(std::wstring_view raw_path) {
    std::wstring s(raw_path);
    while (!s.empty() && std::iswspace(s.front())) {
        s.erase(s.begin());
    }
    while (!s.empty() && std::iswspace(s.back())) {
        s.pop_back();
    }
    if (s.empty() || s.starts_with(L"shell:")) {
        return s;
    }
    if (shell_view::IsLinuxWslPath(s)) {
        return shell_view::CanonicalizeLinuxWslPath(s);
    }
    if (shell_view::IsUncHostRootPath(s)) {
        return shell_view::CanonicalizeUncHostRootPath(s);
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(s)) {
        return shell_view::PortableDeviceManager::CanonicalizePath(s);
    }
    if (s.starts_with(L"::{")) {
        return s;
    }
    if (s.starts_with(L"\\\\?\\UNC\\")) {
        s = L"\\\\" + s.substr(8);
    } else if (s.starts_with(L"\\\\?\\")) {
        s = s.substr(4);
    }
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (s.size() == 2 && s[1] == L':') {
        s[0] = static_cast<wchar_t>(std::towupper(s[0]));
        s.push_back(L'\\');
        return s;
    }
    if (s.size() >= 3 && s[1] == L':' && s[2] == L'\\') {
        s[0] = static_cast<wchar_t>(std::towupper(s[0]));
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

[[nodiscard]] bool PathsEqualCaseInsensitive(std::wstring_view a, std::wstring_view b) {
    return HashNormalizedPathFnv1a64(CanonicalizeTabPath(a)) ==
           HashNormalizedPathFnv1a64(CanonicalizeTabPath(b));
}

[[nodiscard]] bool IsDirectChildOfFolder(
    std::wstring_view child_path,
    std::wstring_view parent_path) {
    if (child_path.empty() || parent_path.empty()) {
        return false;
    }
    const std::wstring resolved_parent = TabBarController::ResolveParentPath(child_path);
    return !resolved_parent.empty() && PathsEqualCaseInsensitive(resolved_parent, parent_path);
}

[[nodiscard]] bool IsOrdinaryDirectoryTabPath(std::wstring_view raw_path) {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    if (stripped.empty()) {
        return false;
    }
    if (EqualsCaseInsensitiveAsciiW(stripped, shell_view::kVirtualPathDesktop) ||
        EqualsCaseInsensitiveAsciiW(stripped, shell_view::kVirtualPathUserFiles) ||
        EqualsCaseInsensitiveAsciiW(stripped, shell_view::kClsidUserFiles)) {
        return true;
    }
    if ((stripped.size() >= 6 &&
         EqualsCaseInsensitiveAsciiW(std::wstring_view(stripped).substr(0, 6), L"shell:")) ||
        stripped.starts_with(L"::{") ||
        shell_view::IsControlPanelVirtualPath(stripped)) {
        return false;
    }
    if (stripped.size() >= 2 && stripped[1] == L':') {
        return true;
    }
    if (stripped.size() >= 3 && stripped[0] == L'\\' && stripped[1] == L'\\') {
        const size_t host_end = stripped.find_first_of(L"\\/", 2);
        return host_end != std::wstring::npos && (host_end + 1) < stripped.size();
    }
    return false;
}

} // namespace

TabBarController::TabBarController() {
    SetId("filemgr.tab_bar");
    SetFocusable(true);
    MutableLayoutConstraint().preferred_height_dip = kTabBarHeightDip;
}

bool TabBarController::TryDrawSystemPathIcon(
    const ui::PaintContext& ctx,
    shell_view::IconExtractionPipeline* icon_pipeline,
    ui::Widget* owner_widget,
    std::wstring_view target_path,
    const RectF& slot_rect_dip,
    float icon_size_dip,
    float opacity) {
    if (icon_pipeline == nullptr ||
        ctx.dc == nullptr ||
        owner_widget == nullptr ||
        icon_size_dip <= 0.0f) {
        return false;
    }

    const bool is_linux_root = shell_view::IsLinuxWslRootPath(target_path);
    std::wstring ns_clsid;
    const bool is_this_pc_ns =
        !is_linux_root &&
        shell_view::ThisPcNamespaceManager::TryParseIconRequestPath(target_path, ns_clsid);
    std::wstring wpd_icon_req;
    if (!is_linux_root && !is_this_pc_ns) {
        std::wstring dev_tok;
        if (shell_view::PortableDeviceManager::TryParseDeviceIconRequestPath(target_path, dev_tok)) {
            wpd_icon_req = std::wstring(target_path);
        } else if (shell_view::PortableDeviceParsedPath parsed{};
                   shell_view::PortableDeviceManager::TryParsePath(target_path, parsed) &&
                   parsed.is_device_root) {
            wpd_icon_req = shell_view::PortableDeviceManager::BuildDeviceIconRequestPath(parsed.device_token);
        }
    }
    const bool is_wpd_dev = !wpd_icon_req.empty();
    shell_view::CloudSyncRootInfo sync_root{};
    const bool is_cloud_root =
        !is_linux_root &&
        !is_this_pc_ns &&
        !is_wpd_dev &&
        shell_view::CloudSyncRootManager::IsExactSyncRootPath(target_path, &sync_root) &&
        !sync_root.icon_resource.empty();
    if (!is_linux_root && !is_this_pc_ns && !is_wpd_dev && !is_cloud_root) {
        return false;
    }

    const uint32_t target_px = static_cast<uint32_t>(
        std::clamp(DipToPhysical(icon_size_dip, ctx.dpi), 16, 256));
    shell_view::IconExtractionRequest req{};
    if (is_linux_root) {
        req.path_or_aumid = std::wstring(shell_view::kVirtualPathLinux);
        req.item_kind = shell_view::ShellItemKind::VirtualLinux;
    } else if (is_this_pc_ns) {
        req.path_or_aumid = std::wstring(target_path);
        req.item_kind = shell_view::ShellItemKind::Directory;
    } else if (is_wpd_dev) {
        req.path_or_aumid = std::move(wpd_icon_req);
        req.item_kind = shell_view::ShellItemKind::Directory;
    } else {
        req.path_or_aumid = sync_root.root_path;
        req.item_kind = shell_view::ShellItemKind::Directory;
    }
    req.target_size_px = target_px;
    req.file_attributes = INVALID_FILE_ATTRIBUTES;
    req.allow_content_thumbnail = false;
    req.suppress_auto_overlays = true;
    req.callback_owner_id = reinterpret_cast<uint64_t>(owner_widget);

    std::weak_ptr<ui::Widget> weak_owner = owner_widget->weak_from_this();
    ID2D1Bitmap1* bmp = icon_pipeline->RequestIconAsync(
        req,
        is_this_pc_ns ? core::TextureCacheTier::DynamicLru : core::TextureCacheTier::Pinned,
        [weak_owner](uint64_t, ID2D1Bitmap1*) {
            if (auto locked = weak_owner.lock()) {
                locked->Invalidate();
            }
        });
    if (bmp == nullptr || icon_pipeline->IsPlaceholderBitmap(bmp)) {
        return false;
    }

    const PointF c = slot_rect_dip.Center();
    const RectF raw_box = RectF::FromXYWH(
        c.x - icon_size_dip * 0.5f,
        c.y - icon_size_dip * 0.5f,
        icon_size_dip,
        icon_size_dip);
    const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
    const D2D1_SIZE_F bmp_sz = bmp->GetSize();
    const bool is_square_bmp = (bmp_px.width == bmp_px.height);
    const RectF draw_rc = is_square_bmp
                              ? ui::LayoutEngine::SnapRectSizePreservingToPixels(raw_box, ctx.dpi)
                              : ui::LayoutEngine::FitBitmapRectInSlot(
                                    raw_box, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
    const uint32_t dest_w_px =
        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
    const uint32_t dest_h_px =
        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
    const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
    const D2D1_RECT_F d2d_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
    ctx.dc->DrawBitmap(
        bmp,
        &d2d_rc,
        std::clamp(opacity, 0.0f, 1.0f),
        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
        nullptr);
    return true;
}

std::wstring TabBarController::ResolvePathDisplayTitle(std::wstring_view path) {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    if (stripped.empty() ||
        stripped == shell_view::kVirtualPathThisPc ||
        stripped == shell_view::kClsidThisPc) {
        return std::wstring(Tr(StringId::FileMgrThisPc));
    }
    if (stripped == shell_view::kVirtualPathRecycleBin ||
        stripped == shell_view::kClsidRecycleBin) {
        return std::wstring(Tr(StringId::FileMgrRecycleBin));
    }
    if (stripped == shell_view::kVirtualPathDesktop) {
        return std::wstring(TrZhEn(L"桌面", L"Desktop"));
    }
    if (stripped == shell_view::kVirtualPathUserFiles ||
        stripped == shell_view::kClsidUserFiles) {
        return std::wstring(Tr(StringId::DesktopUserFolder));
    }
    if (stripped == shell_view::kVirtualPathNetwork ||
        stripped == shell_view::kClsidNetwork) {
        return std::wstring(Tr(StringId::DesktopNetwork));
    }
    if (shell_view::IsLinuxWslRootPath(stripped)) {
        return L"Linux";
    }
    if (shell_view::IsUncHostRootPath(stripped)) {
        return shell_view::CanonicalizeUncHostRootPath(stripped);
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(stripped)) {
        return shell_view::PortableDeviceManager::GetLeafDisplayName(stripped);
    }

    shell_view::CloudSyncRootInfo sync_root{};
    if (shell_view::CloudSyncRootManager::IsExactSyncRootPath(stripped, &sync_root) &&
        !sync_root.display_name.empty()) {
        return sync_root.display_name;
    }

    // Drive root check (e.g. "C:\" or "C:") — pure O(1) memory lookup, zero UI thread disk/SMB stall!
    if ((stripped.size() == 2 && stripped[1] == L':') ||
        (stripped.size() == 3 && stripped[1] == L':' &&
         (stripped[2] == L'\\' || stripped[2] == L'/'))) {
        return DirectoryEnumerator::GetCachedDriveDisplayLabel(stripped[0]);
    }

    std::wstring trimmed = stripped;
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    const size_t slash_pos = trimmed.find_last_of(L"\\/");
    if (slash_pos != std::wstring::npos && slash_pos + 1 < trimmed.size()) {
        return trimmed.substr(slash_pos + 1);
    }
    return trimmed;
}

FluentIconGlyph TabBarController::ResolvePathIconGlyph(std::wstring_view path) {
    if (path == shell_view::kVirtualPathThisPc || path == shell_view::kClsidThisPc) {
        return FluentIconGlyph::ThisPC;
    }
    if (path == shell_view::kVirtualPathRecycleBin || path == shell_view::kClsidRecycleBin) {
        return FluentIconGlyph::RecycleBinEmpty;
    }
    if (path == shell_view::kVirtualPathNetwork || path == shell_view::kClsidNetwork) {
        return FluentIconGlyph::NetworkGlobe;
    }
    if (path == shell_view::kVirtualPathUserFiles || path == shell_view::kClsidUserFiles) {
        return FluentIconGlyph::UserFolder;
    }
    if (shell_view::IsLinuxWslRootPath(path)) {
        return FluentIconGlyph::Terminal;
    }
    if (shell_view::IsLinuxWslDistroRootPath(path)) {
        return FluentIconGlyph::Folder;
    }
    if (shell_view::IsUncHostRootPath(path)) {
        return FluentIconGlyph::NetworkGlobe;
    }
    if (shell_view::IsUncShareRootPath(path)) {
        return FluentIconGlyph::Folder;
    }
    if (shell_view::PortableDeviceParsedPath wpd_p{};
        shell_view::PortableDeviceManager::TryParsePath(path, wpd_p)) {
        if (wpd_p.is_device_root) {
            return FluentIconGlyph::UsbDrive;
        }
        if (wpd_p.is_storage_root) {
            return FluentIconGlyph::HardDrive;
        }
        return FluentIconGlyph::Folder;
    }
    if (shell_view::CloudSyncRootManager::IsExactSyncRootPath(path)) {
        return FluentIconGlyph::Cloud;
    }
    if ((path.size() == 2 && path[1] == L':') ||
        (path.size() == 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'))) {
        const auto media = os::DriveStorageUtils::GetDriveMediaKindCached(path[0]);
        switch (media) {
            case os::DriveMediaKind::OpticalPhysical:
            case os::DriveMediaKind::OpticalVirtual:
                return FluentIconGlyph::OpticalDisc;
            case os::DriveMediaKind::RemovableUsb:
                return FluentIconGlyph::UsbDrive;
            case os::DriveMediaKind::NetworkRemote:
                return FluentIconGlyph::NetworkDrive;
            default:
                return FluentIconGlyph::HardDrive;
        }
    }
    return FluentIconGlyph::Folder;
}

std::wstring TabBarController::ResolveParentPath(std::wstring_view path) {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    if (stripped.empty() ||
        stripped == shell_view::kVirtualPathThisPc ||
        stripped == shell_view::kClsidThisPc ||
        stripped == shell_view::kVirtualPathRecycleBin ||
        stripped == shell_view::kClsidRecycleBin ||
        stripped == shell_view::kVirtualPathDesktop ||
        shell_view::IsLinuxWslRootPath(stripped) ||
        shell_view::IsUncHostRootPath(stripped)) {
        return {};
    }

    if (shell_view::IsLinuxWslDistroRootPath(stripped)) {
        return std::wstring(shell_view::kVirtualPathLinux);
    }
    if (std::wstring unc_host; shell_view::TryParseUncShareRootPath(stripped, &unc_host)) {
        return L"\\\\" + unc_host;
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(stripped)) {
        return shell_view::PortableDeviceManager::GetParentPath(stripped);
    }

    std::wstring trimmed = stripped;
    while (trimmed.size() > 3 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }

    // Drive root (e.g., "C:\") goes up to "This PC"
    if ((trimmed.size() == 2 && trimmed[1] == L':') ||
        (trimmed.size() == 3 && trimmed[1] == L':' &&
         (trimmed[2] == L'\\' || trimmed[2] == L'/'))) {
        return std::wstring(shell_view::kVirtualPathThisPc);
    }

    // UNC host root ("\\Server") has no parent; share root ("\\Server\Share") goes up to "\\Server"
    if (trimmed.size() >= 2 && trimmed[0] == L'\\' && trimmed[1] == L'\\') {
        const size_t first_sep = trimmed.find(L'\\', 2);
        if (first_sep == std::wstring::npos) {
            return {};
        }
    }

    const size_t last_sep = trimmed.find_last_of(L"\\/");
    if (last_sep == std::wstring::npos) {
        return {};
    }
    if (last_sep == 2 && trimmed[1] == L':') {
        return trimmed.substr(0, 3); // "C:\"
    }
    return trimmed.substr(0, last_sep);
}

// ============================================================================
// Tab Management
// ============================================================================

uint64_t TabBarController::AddNewTab(
    std::wstring path,
    bool activate,
    std::shared_ptr<const DirectorySnapshot> preloaded_snapshot) {
    if (activate && !tabs_.empty()) {
        CaptureCurrentTabViewportState();
    }

    path = CanonicalizeTabPath(path);
    if (path.empty()) {
        path = shell_view::kVirtualPathThisPc;
    }

    ExplorerTabState tab{};
    tab.tab_id = next_tab_id_++;
    tab.current_path = std::move(path);
    tab.title = ResolvePathDisplayTitle(tab.current_path);
    tab.icon_glyph = ResolvePathIconGlyph(tab.current_path);
    tab.cached_snapshot = std::move(preloaded_snapshot);

    tabs_.push_back(std::move(tab));
    const size_t new_index = tabs_.size() - 1;
    const uint64_t created_id = tabs_[new_index].tab_id;

    if (activate || tabs_.size() == 1) {
        active_index_ = new_index;
        if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, active_index_};
        }
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(false);
    } else {
        ClampScrollOffset();
    }

    Invalidate();
    return created_id;
}

uint64_t TabBarController::AdoptTransferredTab(ExplorerTabState transferred_tab, bool activate) {
    return AdoptTransferredTabAt(std::move(transferred_tab), tabs_.size(), activate);
}

uint64_t TabBarController::AdoptTransferredTabAt(
    ExplorerTabState transferred_tab,
    size_t insert_index,
    bool activate) {
    external_merge_preview_.reset();
    if (activate && !tabs_.empty()) {
        CaptureCurrentTabViewportState();
    }

    if (transferred_tab.tab_id == 0) {
        transferred_tab.tab_id = next_tab_id_++;
    } else if (transferred_tab.tab_id >= next_tab_id_) {
        next_tab_id_ = transferred_tab.tab_id + 1;
    }
    transferred_tab.current_path = CanonicalizeTabPath(transferred_tab.current_path);
    if (transferred_tab.current_path.empty()) {
        transferred_tab.current_path = shell_view::kVirtualPathThisPc;
    }
    if (transferred_tab.title.empty()) {
        transferred_tab.title = ResolvePathDisplayTitle(transferred_tab.current_path);
    }
    transferred_tab.icon_glyph = ResolvePathIconGlyph(transferred_tab.current_path);

    const size_t clamped_idx = (std::min)(insert_index, tabs_.size());
    if (!activate && !tabs_.empty() && clamped_idx <= active_index_) {
        ++active_index_;
    }
    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton &&
        !tabs_.empty() && clamped_idx <= focused_stop_->tab_index) {
        ++focused_stop_->tab_index;
    }

    const uint64_t id = transferred_tab.tab_id;
    tabs_.insert(tabs_.begin() + static_cast<ptrdiff_t>(clamped_idx), std::move(transferred_tab));

    if (activate || tabs_.size() == 1) {
        active_index_ = clamped_idx;
        if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, active_index_};
        }
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(true);
    } else {
        ClampScrollOffset();
    }
    Invalidate();
    return id;
}

uint64_t TabBarController::DuplicateTab(size_t tab_index) {
    if (tab_index >= tabs_.size()) {
        return 0;
    }
    if (tab_index == active_index_) {
        CaptureCurrentTabViewportState();
    }

    ExplorerTabState copy = tabs_[tab_index];
    copy.tab_id = next_tab_id_++;
    const size_t insert_pos = tab_index + 1;
    tabs_.insert(tabs_.begin() + static_cast<ptrdiff_t>(insert_pos), std::move(copy));
    active_index_ = insert_pos;
    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
        focused_stop_ = FocusStop{FocusStopKind::Tab, active_index_};
    }
    EnsureTabVisible(active_index_);
    NotifyActiveTabChanged(true);
    Invalidate();
    return tabs_[insert_pos].tab_id;
}

bool TabBarController::CloseTabByIndex(size_t tab_index) {
    if (tab_index >= tabs_.size()) {
        return false;
    }
    (void)CancelActiveTabDrag();

    if (tabs_.size() == 1) {
        tabs_.clear();
        active_index_ = 0;
        focused_stop_.reset();
        scroll_offset_x_dip_ = 0.0f;
        pending_ensure_active_visible_ = false;
        Invalidate();
        if (on_last_tab_closed_) {
            on_last_tab_closed_();
        }
        return true;
    }

    const bool closing_active = (tab_index == active_index_);
    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(tab_index));

    if (active_index_ >= tabs_.size()) {
        active_index_ = tabs_.size() - 1;
    } else if (tab_index < active_index_) {
        --active_index_;
    }

    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
        if (focused_stop_->tab_index == tab_index) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, (std::min)(tab_index, tabs_.size() - 1)};
        } else if (focused_stop_->tab_index >= tabs_.size()) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, tabs_.size() - 1};
        } else if (tab_index < focused_stop_->tab_index) {
            --focused_stop_->tab_index;
        }
    }

    if (closing_active) {
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(true);
    } else {
        ClampScrollOffset();
    }
    Invalidate();
    return true;
}

bool TabBarController::CloseTabById(uint64_t tab_id) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].tab_id == tab_id) {
            return CloseTabByIndex(i);
        }
    }
    return false;
}

void TabBarController::CloseOtherTabs(size_t keep_index) {
    if (keep_index >= tabs_.size() || tabs_.size() <= 1) {
        return;
    }
    if (keep_index == active_index_) {
        CaptureCurrentTabViewportState();
    }
    ExplorerTabState kept = std::move(tabs_[keep_index]);
    tabs_.clear();
    tabs_.push_back(std::move(kept));
    active_index_ = 0;
    EnsureValidFocusStop();
    scroll_offset_x_dip_ = 0.0f;
    pending_ensure_active_visible_ = false;
    NotifyActiveTabChanged(true);
    Invalidate();
}

void TabBarController::CloseTabsToRight(size_t base_index) {
    if (base_index + 1 >= tabs_.size()) {
        return;
    }
    const bool active_was_right = (active_index_ > base_index);
    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(base_index + 1), tabs_.end());
    if (active_was_right) {
        active_index_ = base_index;
        EnsureValidFocusStop();
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(true);
    } else {
        EnsureValidFocusStop();
        ClampScrollOffset();
    }
    Invalidate();
}

std::optional<ExplorerTabState> TabBarController::DetachTabByIndex(size_t tab_index) {
    if (tab_index >= tabs_.size()) {
        return std::nullopt;
    }
    (void)CancelActiveTabDrag();

    if (tab_index == active_index_) {
        CaptureCurrentTabViewportState();
    }

    ExplorerTabState detached = std::move(tabs_[tab_index]);
    const bool was_active = (tab_index == active_index_);
    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(tab_index));

    if (tabs_.empty()) {
        active_index_ = 0;
        focused_stop_.reset();
        scroll_offset_x_dip_ = 0.0f;
        pending_ensure_active_visible_ = false;
        Invalidate();
        if (on_last_tab_closed_) {
            on_last_tab_closed_();
        }
        return detached;
    }

    if (active_index_ >= tabs_.size()) {
        active_index_ = tabs_.size() - 1;
    } else if (tab_index < active_index_) {
        --active_index_;
    }
    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
        if (focused_stop_->tab_index == tab_index) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, (std::min)(tab_index, tabs_.size() - 1)};
        } else if (focused_stop_->tab_index >= tabs_.size()) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, tabs_.size() - 1};
        } else if (tab_index < focused_stop_->tab_index) {
            --focused_stop_->tab_index;
        }
    }

    if (was_active) {
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(true);
    } else {
        ClampScrollOffset();
    }
    Invalidate();
    return detached;
}

void TabBarController::MoveTabToNewWindow(size_t tab_index) {
    if (tab_index >= tabs_.size() || !on_move_to_new_window_) {
        return;
    }
    (void)CancelActiveTabDrag();

    if (tab_index == active_index_) {
        CaptureCurrentTabViewportState();
    }

    ExplorerTabState detached = std::move(tabs_[tab_index]);
    const bool was_active = (tab_index == active_index_);
    tabs_.erase(tabs_.begin() + static_cast<ptrdiff_t>(tab_index));

    if (tabs_.empty()) {
        active_index_ = 0;
        focused_stop_.reset();
        scroll_offset_x_dip_ = 0.0f;
        pending_ensure_active_visible_ = false;
        on_move_to_new_window_(std::move(detached));
        if (on_last_tab_closed_) {
            on_last_tab_closed_();
        }
        return;
    }

    if (active_index_ >= tabs_.size()) {
        active_index_ = tabs_.size() - 1;
    } else if (tab_index < active_index_) {
        --active_index_;
    }
    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
        if (focused_stop_->tab_index == tab_index) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, (std::min)(tab_index, tabs_.size() - 1)};
        } else if (focused_stop_->tab_index >= tabs_.size()) {
            focused_stop_ = FocusStop{FocusStopKind::Tab, tabs_.size() - 1};
        } else if (tab_index < focused_stop_->tab_index) {
            --focused_stop_->tab_index;
        }
    }

    if (was_active) {
        EnsureTabVisible(active_index_);
        NotifyActiveTabChanged(true);
    } else {
        ClampScrollOffset();
    }
    Invalidate();
    on_move_to_new_window_(std::move(detached));
}

bool TabBarController::ActivateTabByIndex(size_t tab_index) {
    if (tab_index >= tabs_.size()) {
        return false;
    }
    if (tab_index == active_index_) {
        const float before_scroll = scroll_offset_x_dip_;
        EnsureTabVisible(active_index_);
        if (std::abs(scroll_offset_x_dip_ - before_scroll) > 0.25f) {
            Invalidate();
        }
        return true;
    }
    CaptureCurrentTabViewportState();
    active_index_ = tab_index;
    if (focused_stop_.has_value() && focused_stop_->kind != FocusStopKind::NewTabButton) {
        focused_stop_ = FocusStop{FocusStopKind::Tab, active_index_};
    }
    EnsureTabVisible(active_index_);
    NotifyActiveTabChanged(true);
    Invalidate();
    return true;
}

bool TabBarController::ActivateTabById(uint64_t tab_id) {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (tabs_[i].tab_id == tab_id) {
            return ActivateTabByIndex(i);
        }
    }
    return false;
}

void TabBarController::CycleNextTab(bool forward) {
    if (tabs_.size() <= 1) {
        return;
    }
    if (forward) {
        ActivateTabByIndex((active_index_ + 1) % tabs_.size());
    } else {
        ActivateTabByIndex((active_index_ + tabs_.size() - 1) % tabs_.size());
    }
}

ExplorerTabState* TabBarController::GetActiveTab() noexcept {
    if (active_index_ < tabs_.size()) {
        return &tabs_[active_index_];
    }
    return nullptr;
}

const ExplorerTabState* TabBarController::GetActiveTab() const noexcept {
    if (active_index_ < tabs_.size()) {
        return &tabs_[active_index_];
    }
    return nullptr;
}

ExplorerTabState* TabBarController::FindTabById(uint64_t tab_id) noexcept {
    for (auto& tab : tabs_) {
        if (tab.tab_id == tab_id) {
            return &tab;
        }
    }
    return nullptr;
}

// ============================================================================
// Navigation History Stack (Scroll & Selection Snapshot)
// ============================================================================

void TabBarController::NavigateActiveTabTo(
    std::wstring target_path,
    std::vector<std::wstring> initial_select_paths) {
    target_path = CanonicalizeTabPath(target_path);
    if (target_path.empty()) {
        return;
    }
    if (tabs_.empty()) {
        AddNewTab(std::move(target_path), true);
        return;
    }

    CaptureCurrentTabViewportState();
    ExplorerTabState& active = tabs_[active_index_];

    if (!active.current_path.empty() &&
        !PathsEqualCaseInsensitive(active.current_path, target_path)) {
        NavigationHistoryEntry entry{};
        entry.path = active.current_path;
        entry.scroll_offset_y_dip = active.scroll_offset_y_dip;
        entry.selected_item_paths = active.selected_item_paths;
        entry.focused_item_path = active.focused_item_path;
        active.back_stack.push_back(std::move(entry));
        active.forward_stack.clear();
    }

    active.current_path = std::move(target_path);
    active.title = ResolvePathDisplayTitle(active.current_path);
    active.icon_glyph = ResolvePathIconGlyph(active.current_path);
    active.scroll_offset_y_dip = 0.0f;
    active.selected_item_paths = std::move(initial_select_paths);
    active.focused_item_path =
        active.selected_item_paths.empty() ? std::wstring{} : active.selected_item_paths.front();
    active.search_query.clear();
    active.cached_snapshot.reset();

    NotifyActiveTabChanged(!active.selected_item_paths.empty());
    Invalidate();
}

bool TabBarController::CanGoBack() const noexcept {
    const auto* active = GetActiveTab();
    return active != nullptr && !active->back_stack.empty();
}

bool TabBarController::CanGoForward() const noexcept {
    const auto* active = GetActiveTab();
    return active != nullptr && !active->forward_stack.empty();
}

bool TabBarController::CanGoUp() const noexcept {
    const auto* active = GetActiveTab();
    return active != nullptr && !ResolveParentPath(active->current_path).empty();
}

bool TabBarController::GoBack() {
    if (!CanGoBack()) {
        return false;
    }

    CaptureCurrentTabViewportState();
    ExplorerTabState& active = tabs_[active_index_];

    const std::wstring exited_path = active.current_path;
    NavigationHistoryEntry forward_entry{};
    forward_entry.path = active.current_path;
    forward_entry.scroll_offset_y_dip = active.scroll_offset_y_dip;
    forward_entry.selected_item_paths = active.selected_item_paths;
    forward_entry.focused_item_path = active.focused_item_path;
    active.forward_stack.push_back(std::move(forward_entry));

    NavigationHistoryEntry target = std::move(active.back_stack.back());
    active.back_stack.pop_back();

    active.current_path = std::move(target.path);
    active.title = ResolvePathDisplayTitle(active.current_path);
    active.icon_glyph = ResolvePathIconGlyph(active.current_path);
    active.scroll_offset_y_dip = target.scroll_offset_y_dip;
    active.selected_item_paths = std::move(target.selected_item_paths);
    active.focused_item_path = std::move(target.focused_item_path);
    active.search_query.clear();
    active.cached_snapshot.reset();

    // When returning from a child folder to its parent directory,
    // automatically highlight and focus the exited child folder while preserving scroll offset!
    if (IsDirectChildOfFolder(exited_path, active.current_path)) {
        active.selected_item_paths = {exited_path};
        active.focused_item_path = exited_path;
    }

    NotifyActiveTabChanged(true);
    Invalidate();
    return true;
}

bool TabBarController::GoForward() {
    if (!CanGoForward()) {
        return false;
    }

    CaptureCurrentTabViewportState();
    ExplorerTabState& active = tabs_[active_index_];

    NavigationHistoryEntry back_entry{};
    back_entry.path = active.current_path;
    back_entry.scroll_offset_y_dip = active.scroll_offset_y_dip;
    back_entry.selected_item_paths = active.selected_item_paths;
    back_entry.focused_item_path = active.focused_item_path;
    active.back_stack.push_back(std::move(back_entry));

    NavigationHistoryEntry target = std::move(active.forward_stack.back());
    active.forward_stack.pop_back();

    active.current_path = std::move(target.path);
    active.title = ResolvePathDisplayTitle(active.current_path);
    active.icon_glyph = ResolvePathIconGlyph(active.current_path);
    active.scroll_offset_y_dip = target.scroll_offset_y_dip;
    active.selected_item_paths = std::move(target.selected_item_paths);
    active.focused_item_path = std::move(target.focused_item_path);
    active.search_query.clear();
    active.cached_snapshot.reset();

    NotifyActiveTabChanged(true);
    Invalidate();
    return true;
}

bool TabBarController::GoUp() {
    const auto* active = GetActiveTab();
    if (active == nullptr) {
        return false;
    }
    const std::wstring parent_path = ResolveParentPath(active->current_path);
    if (parent_path.empty()) {
        return false;
    }

    // Check if the immediate back_stack entry is already this parent_path;
    // if so, GoBack() restores the exact previous scroll offset and selects the exited folder!
    if (!active->back_stack.empty() &&
        PathsEqualCaseInsensitive(active->back_stack.back().path, parent_path)) {
        return GoBack();
    }

    const std::wstring exited_child = active->current_path;
    NavigateActiveTabTo(parent_path, {exited_child});
    return true;
}

void TabBarController::UpdateActiveTabSnapshot(std::shared_ptr<const DirectorySnapshot> snapshot) {
    if (auto* active = GetActiveTab()) {
        active->cached_snapshot = std::move(snapshot);
    }
}

void TabBarController::InvalidateInactiveTabSnapshots() noexcept {
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (i != active_index_) {
            tabs_[i].cached_snapshot.reset();
        }
    }
}

bool TabBarController::EvacuateTabsOnDrive(wchar_t drive_letter) {
    const wchar_t target_upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (target_upper < L'A' || target_upper > L'Z') {
        return false;
    }

    auto is_on_drive = [target_upper](std::wstring_view path) -> bool {
        const std::wstring canon = CanonicalizeTabPath(path);
        return canon.size() >= 2 &&
               canon[1] == L':' &&
               static_cast<wchar_t>(std::towupper(canon[0])) == target_upper;
    };

    bool active_evacuated = false;
    bool any_evacuated = false;

    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto& tab = tabs_[i];
        std::erase_if(tab.back_stack, [&](const NavigationHistoryEntry& e) {
            return is_on_drive(e.path);
        });
        std::erase_if(tab.forward_stack, [&](const NavigationHistoryEntry& e) {
            return is_on_drive(e.path);
        });

        if (is_on_drive(tab.current_path)) {
            tab.current_path = std::wstring(shell_view::kVirtualPathThisPc);
            tab.title = ResolvePathDisplayTitle(tab.current_path);
            tab.icon_glyph = ResolvePathIconGlyph(tab.current_path);
            tab.scroll_offset_y_dip = 0.0f;
            tab.selected_item_paths.clear();
            tab.focused_item_path.clear();
            tab.search_query.clear();
            tab.cached_snapshot.reset();
            any_evacuated = true;
            if (i == active_index_) {
                active_evacuated = true;
            }
        }
    }

    if (active_evacuated) {
        NotifyActiveTabChanged(false);
    }
    if (any_evacuated) {
        Invalidate();
    }
    return any_evacuated;
}

bool TabBarController::EvacuateTabsOnPortableDevice(std::wstring_view device_token) {
    if (device_token.empty()) {
        return false;
    }
    std::wstring target_lower;
    target_lower.reserve(device_token.size());
    for (wchar_t ch : device_token) {
        target_lower.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }

    auto is_on_device = [&target_lower](std::wstring_view path) -> bool {
        shell_view::PortableDeviceParsedPath parsed{};
        return shell_view::PortableDeviceManager::TryParsePath(path, parsed) &&
               parsed.device_token == target_lower;
    };

    bool active_evacuated = false;
    bool any_evacuated = false;

    for (size_t i = 0; i < tabs_.size(); ++i) {
        auto& tab = tabs_[i];
        std::erase_if(tab.back_stack, [&](const NavigationHistoryEntry& e) {
            return is_on_device(e.path);
        });
        std::erase_if(tab.forward_stack, [&](const NavigationHistoryEntry& e) {
            return is_on_device(e.path);
        });

        if (is_on_device(tab.current_path)) {
            tab.current_path = std::wstring(shell_view::kVirtualPathThisPc);
            tab.title = ResolvePathDisplayTitle(tab.current_path);
            tab.icon_glyph = ResolvePathIconGlyph(tab.current_path);
            tab.scroll_offset_y_dip = 0.0f;
            tab.selected_item_paths.clear();
            tab.focused_item_path.clear();
            tab.search_query.clear();
            tab.cached_snapshot.reset();
            any_evacuated = true;
            if (i == active_index_) {
                active_evacuated = true;
            }
        }
    }

    if (active_evacuated) {
        NotifyActiveTabChanged(false);
    }
    if (any_evacuated) {
        Invalidate();
    }
    return any_evacuated;
}

void TabBarController::RefreshTabTitles() {
    bool changed = false;
    for (auto& tab : tabs_) {
        const std::wstring next_title = ResolvePathDisplayTitle(tab.current_path);
        if (tab.title != next_title) {
            tab.title = next_title;
            changed = true;
        }
        const FluentIconGlyph next_glyph = ResolvePathIconGlyph(tab.current_path);
        if (tab.icon_glyph != next_glyph) {
            tab.icon_glyph = next_glyph;
            changed = true;
        }
    }
    if (changed) {
        Invalidate();
    }
}

void TabBarController::CaptureCurrentTabViewportState() {
    if (on_capture_viewport_ && active_index_ < tabs_.size()) {
        on_capture_viewport_(tabs_[active_index_]);
    }
}

void TabBarController::NotifyActiveTabChanged(bool restore_viewport_anchor) {
    if (on_active_tab_changed_ && active_index_ < tabs_.size()) {
        on_active_tab_changed_(tabs_[active_index_], restore_viewport_anchor);
    }
}

// ============================================================================
// Geometry & Win11 WM_NCHITTEST Support
// ============================================================================

void TabBarController::SetWindowMaximizedState(bool is_maximized) noexcept {
    if (is_window_maximized_ != is_maximized) {
        is_window_maximized_ = is_maximized;
        Invalidate();
    }
}

void TabBarController::SetMaximizeButtonNcState(bool hovered, bool pressed) noexcept {
    const CaptionButtonKind next_hov =
        hovered ? CaptionButtonKind::MaximizeRestore
                : ((hovered_caption_btn_ == CaptionButtonKind::MaximizeRestore)
                       ? CaptionButtonKind::None
                       : hovered_caption_btn_);
    const CaptionButtonKind next_prs =
        pressed ? CaptionButtonKind::MaximizeRestore
                : ((pressed_caption_btn_ == CaptionButtonKind::MaximizeRestore)
                       ? CaptionButtonKind::None
                       : pressed_caption_btn_);
    if (hovered_caption_btn_ != next_hov || pressed_caption_btn_ != next_prs) {
        hovered_caption_btn_ = next_hov;
        pressed_caption_btn_ = next_prs;
        Invalidate();
    }
}

void TabBarController::Arrange(const RectF& final_rect_dip) {
    const float prev_width = GetBounds().Width();
    ui::Widget::Arrange(final_rect_dip);
    const float new_width = GetBounds().Width();
    if (pending_ensure_active_visible_ || new_width < prev_width - 0.5f) {
        EnsureTabVisible(active_index_);
    } else {
        ClampScrollOffset();
    }
}

std::wstring TabBarController::GetTooltipTextAt(PointF local_pos_dip) const {
    if (tabs_.empty() ||
        is_tab_press_armed_ ||
        is_dragging_tab_ ||
        is_detached_tab_drag_ ||
        external_merge_preview_.has_value() ||
        ole_drop_tab_index_.has_value() ||
        pressed_scroll_btn_ != ScrollButtonKind::None ||
        is_new_tab_pressed_ ||
        pressed_caption_btn_ != CaptionButtonKind::None) {
        return {};
    }

    if ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
        (::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
        (::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) {
        return {};
    }

    if (ui::PopupMenuWindow::Shared().IsMenuOpen()) {
        return {};
    }
    if (const auto* host = GetHost();
        host != nullptr && host->GetHwnd() != nullptr &&
        ui::PopupMenuWindow::IsSharedMenuOpenForOwner(host->GetHwnd())) {
        return {};
    }

    if (HitTestCaptionButton(local_pos_dip) != CaptionButtonKind::None) {
        return {};
    }

    const TabStripLayout layout = ComputeTabStripLayout();
    if (HitTestScrollButton(local_pos_dip, layout) != ScrollButtonKind::None ||
        layout.new_tab_btn_rect.Contains(local_pos_dip)) {
        return {};
    }

    const auto hit_idx = HitTestTabIndex(local_pos_dip, layout);
    if (!hit_idx.has_value() || *hit_idx >= tabs_.size()) {
        return {};
    }

    const RectF tab_rc = GetTabSlotRectLocal(*hit_idx, layout);
    const RectF close_rc = GetTabCloseButtonRectLocal(tab_rc);
    if (IsTabCloseButtonInteractive(close_rc, layout) && close_rc.Contains(local_pos_dip)) {
        return {};
    }

    const ExplorerTabState& tab = tabs_[*hit_idx];
    if (tab.title.empty()) {
        return {};
    }

    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(tab.current_path);
    const bool is_virtual =
        stripped.empty() ||
        (stripped.size() >= 6 &&
         EqualsCaseInsensitiveAsciiW(std::wstring_view(stripped).substr(0, 6), L"shell:")) ||
        stripped.starts_with(L"::{") ||
        shell_view::IsControlPanelVirtualPath(stripped);
    if (!is_virtual && stripped != tab.title) {
        return tab.title + L"\n" + stripped;
    }
    return tab.title;
}

size_t TabBarController::GetEffectiveVisualSlotCount() const noexcept {
    if (is_dragging_tab_ && is_detached_tab_drag_ && tabs_.size() > 1) {
        return tabs_.size() - 1;
    }
    if (external_merge_preview_.has_value()) {
        return tabs_.size() + 1;
    }
    return tabs_.size();
}

TabBarController::TabStripLayout TabBarController::ComputeTabStripLayoutForCount(
    size_t slot_count) const noexcept {
    TabStripLayout layout{};
    const RectF bounds = GetLocalBounds();
    const float total_w = bounds.Width();
    const float tab_top = is_window_maximized_ ? 3.0f : kTabTopMarginDip;
    const float avail_h = (std::max)(kNewTabButtonHeightDip, bounds.Height() - tab_top);
    const float btn_y = tab_top + (avail_h - kNewTabButtonHeightDip) * 0.5f;

    const float caption_left = (std::max)(0.0f, total_w - kCaptionButtonWidthDip * 3.0f);
    const float drag_reserve = (total_w >= 420.0f) ? kMinDragSpaceDip : 8.0f;
    const float max_plus_right = (std::max)(0.0f, caption_left - drag_reserve);
    const float max_plus_left = (std::max)(kTabLeftMarginDip, max_plus_right - kNewTabButtonWidthDip);
    const float avail_no_scroll = (std::max)(0.0f, max_plus_left - kNewTabButtonGapDip - kTabLeftMarginDip);

    if (slot_count == 0) {
        layout.tab_w = kTabMaxWidthDip;
        layout.viewport_left = kTabLeftMarginDip;
        layout.viewport_right = kTabLeftMarginDip + avail_no_scroll;
        layout.new_tab_btn_rect = RectF::FromXYWH(
            (std::min)(kTabLeftMarginDip + kNewTabButtonGapDip, max_plus_left),
            btn_y,
            kNewTabButtonWidthDip,
            kNewTabButtonHeightDip);
        return layout;
    }

    const float gaps_w = static_cast<float>(slot_count - 1) * kTabGapDip;
    const float min_content_w = static_cast<float>(slot_count) * kTabMinWidthDip + gaps_w;

    if (slot_count == 1 || min_content_w <= avail_no_scroll + 0.5f) {
        const float raw_tab_w = (slot_count == 1)
            ? (std::min)(kTabMaxWidthDip, (std::max)(0.0f, avail_no_scroll))
            : ((avail_no_scroll - gaps_w) / static_cast<float>(slot_count));
        layout.tab_w = (slot_count == 1)
            ? raw_tab_w
            : std::clamp(raw_tab_w, kTabMinWidthDip, kTabMaxWidthDip);
        layout.content_w = static_cast<float>(slot_count) * layout.tab_w + gaps_w;
        layout.viewport_left = kTabLeftMarginDip;
        layout.viewport_right = kTabLeftMarginDip + avail_no_scroll;
        const float plus_x = (std::min)(
            layout.viewport_left + layout.content_w + kNewTabButtonGapDip,
            max_plus_left);
        layout.new_tab_btn_rect = RectF::FromXYWH(
            plus_x,
            btn_y,
            kNewTabButtonWidthDip,
            kNewTabButtonHeightDip);
        return layout;
    }

    layout.overflowing = true;
    layout.tab_w = kTabMinWidthDip;
    layout.content_w = min_content_w;

    constexpr float kScrollBtnLeftEdgeDip = 6.0f;
    const float scroll_btn_y = tab_top + (avail_h - kTabScrollButtonHeightDip) * 0.5f;

    layout.new_tab_btn_rect = RectF::FromXYWH(
        max_plus_left,
        btn_y,
        kNewTabButtonWidthDip,
        kNewTabButtonHeightDip);

    const float right_scroll_x = (std::max)(
        kScrollBtnLeftEdgeDip + kTabScrollButtonWidthDip + kTabScrollButtonGapDip,
        layout.new_tab_btn_rect.left - kNewTabButtonGapDip - kTabScrollButtonWidthDip);

    layout.scroll_left_btn_rect = RectF::FromXYWH(
        kScrollBtnLeftEdgeDip,
        scroll_btn_y,
        kTabScrollButtonWidthDip,
        kTabScrollButtonHeightDip);
    layout.scroll_right_btn_rect = RectF::FromXYWH(
        right_scroll_x,
        scroll_btn_y,
        kTabScrollButtonWidthDip,
        kTabScrollButtonHeightDip);

    layout.viewport_left = layout.scroll_left_btn_rect.right + kTabScrollButtonGapDip;
    layout.viewport_right = (std::max)(
        layout.viewport_left,
        layout.scroll_right_btn_rect.left - kTabScrollButtonGapDip);

    const float viewport_w = layout.viewport_right - layout.viewport_left;
    layout.max_scroll_x = (std::max)(0.0f, layout.content_w - viewport_w);
    layout.scroll_offset_x = std::clamp(scroll_offset_x_dip_, 0.0f, layout.max_scroll_x);
    layout.can_scroll_left = (layout.scroll_offset_x > 0.5f);
    layout.can_scroll_right = (layout.scroll_offset_x < layout.max_scroll_x - 0.5f);
    return layout;
}

TabBarController::TabStripLayout TabBarController::ComputeTabStripLayout() const noexcept {
    return ComputeTabStripLayoutForCount(GetEffectiveVisualSlotCount());
}

RectF TabBarController::GetTabSlotRectLocal(
    size_t index,
    const TabStripLayout& layout) const noexcept {
    const float x = layout.viewport_left - layout.scroll_offset_x +
                    static_cast<float>(index) * (layout.tab_w + kTabGapDip);
    const float y = is_window_maximized_ ? 3.0f : kTabTopMarginDip;
    const float h = GetBounds().Height() - y;
    return RectF::FromXYWH(x, y, layout.tab_w, h);
}

RectF TabBarController::GetTabCloseButtonRectLocal(const RectF& tab_rect) const noexcept {
    const float x = tab_rect.right - kTabCloseButtonSizeDip - 7.0f;
    const float y = tab_rect.top + (tab_rect.Height() - kTabCloseButtonSizeDip) * 0.5f;
    return RectF::FromXYWH(x, y, kTabCloseButtonSizeDip, kTabCloseButtonSizeDip);
}

bool TabBarController::IsTabCloseButtonInteractive(
    const RectF& close_rc,
    const TabStripLayout& layout) const noexcept {
    const float cx = close_rc.Center().x;
    return cx >= layout.viewport_left && cx <= layout.viewport_right;
}

RectF TabBarController::GetCaptionButtonRectLocal(CaptionButtonKind kind) const noexcept {
    const float w = GetBounds().Width();
    const float h = (std::min)(32.0f, GetBounds().Height());
    switch (kind) {
        case CaptionButtonKind::Close:
            return RectF::FromXYWH(w - kCaptionButtonWidthDip, 0.0f, kCaptionButtonWidthDip, h);
        case CaptionButtonKind::MaximizeRestore:
            return RectF::FromXYWH(w - kCaptionButtonWidthDip * 2.0f, 0.0f, kCaptionButtonWidthDip, h);
        case CaptionButtonKind::Minimize:
            return RectF::FromXYWH(w - kCaptionButtonWidthDip * 3.0f, 0.0f, kCaptionButtonWidthDip, h);
        case CaptionButtonKind::None:
        default:
            return {};
    }
}

void TabBarController::ClampScrollOffset() noexcept {
    const TabStripLayout layout = ComputeTabStripLayout();
    scroll_offset_x_dip_ = layout.overflowing ? layout.scroll_offset_x : 0.0f;
}

void TabBarController::EnsureTabVisible(size_t index) noexcept {
    if (tabs_.empty() || index >= tabs_.size()) {
        ClampScrollOffset();
        return;
    }
    if (GetLocalBounds().Width() <= 1.0f) {
        pending_ensure_active_visible_ = true;
        return;
    }
    pending_ensure_active_visible_ = false;
    const TabStripLayout layout = ComputeTabStripLayout();
    if (!layout.overflowing) {
        scroll_offset_x_dip_ = 0.0f;
        return;
    }
    const float viewport_w = layout.viewport_right - layout.viewport_left;
    if (viewport_w <= 1.0f) {
        scroll_offset_x_dip_ = 0.0f;
        return;
    }
    const float stride = layout.tab_w + kTabGapDip;
    const float tab_start = static_cast<float>(index) * stride;
    const float tab_end = tab_start + layout.tab_w;
    float next_scroll = layout.scroll_offset_x;
    if (tab_start < next_scroll) {
        next_scroll = tab_start;
    } else if (tab_end > next_scroll + viewport_w) {
        next_scroll = tab_end - viewport_w;
    }
    scroll_offset_x_dip_ = std::clamp(next_scroll, 0.0f, layout.max_scroll_x);
}

void TabBarController::ScrollStripByDip(float delta_x_dip) noexcept {
    const TabStripLayout layout = ComputeTabStripLayout();
    if (!layout.overflowing || layout.max_scroll_x <= 0.5f) {
        scroll_offset_x_dip_ = 0.0f;
        return;
    }
    const float next_scroll = std::clamp(
        layout.scroll_offset_x + delta_x_dip,
        0.0f,
        layout.max_scroll_x);
    if (std::abs(next_scroll - scroll_offset_x_dip_) > 0.25f) {
        scroll_offset_x_dip_ = next_scroll;
        Invalidate();
    }
}

std::optional<size_t> TabBarController::HitTestTabIndex(
    PointF local_pos_dip,
    const TabStripLayout& layout) const noexcept {
    if (local_pos_dip.x < layout.viewport_left || local_pos_dip.x >= layout.viewport_right) {
        return std::nullopt;
    }
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (GetTabSlotRectLocal(i, layout).Contains(local_pos_dip)) {
            return i;
        }
    }
    return std::nullopt;
}

std::optional<size_t> TabBarController::HitTestTabIndex(PointF local_pos_dip) const noexcept {
    return HitTestTabIndex(local_pos_dip, ComputeTabStripLayout());
}

TabBarController::ScrollButtonKind TabBarController::HitTestScrollButton(
    PointF local_pos_dip,
    const TabStripLayout& layout) const noexcept {
    if (!layout.overflowing) {
        return ScrollButtonKind::None;
    }
    if (layout.scroll_left_btn_rect.Contains(local_pos_dip)) {
        return ScrollButtonKind::Left;
    }
    if (layout.scroll_right_btn_rect.Contains(local_pos_dip)) {
        return ScrollButtonKind::Right;
    }
    return ScrollButtonKind::None;
}

TabBarController::CaptionButtonKind TabBarController::HitTestCaptionButton(
    PointF local_pos_dip) const noexcept {
    if (GetCaptionButtonRectLocal(CaptionButtonKind::Close).Contains(local_pos_dip)) {
        return CaptionButtonKind::Close;
    }
    if (GetCaptionButtonRectLocal(CaptionButtonKind::MaximizeRestore).Contains(local_pos_dip)) {
        return CaptionButtonKind::MaximizeRestore;
    }
    if (GetCaptionButtonRectLocal(CaptionButtonKind::Minimize).Contains(local_pos_dip)) {
        return CaptionButtonKind::Minimize;
    }
    return CaptionButtonKind::None;
}

LRESULT TabBarController::HitTestNonClientZone(PointF window_pos_dip) const noexcept {
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!GetLocalBounds().Contains(local_pt)) {
        return HTCLIENT;
    }

    // Return HTMAXBUTTON on the Maximize/Restore button so Windows 11
    // natively pops up the Snap Layouts flyout when hovering over it!
    const CaptionButtonKind cap_btn = HitTestCaptionButton(local_pt);
    if (cap_btn == CaptionButtonKind::MaximizeRestore) {
        return HTMAXBUTTON;
    }
    if (cap_btn == CaptionButtonKind::Minimize || cap_btn == CaptionButtonKind::Close) {
        return HTCLIENT;
    }

    const TabStripLayout layout = ComputeTabStripLayout();
    if (HitTestScrollButton(local_pt, layout) != ScrollButtonKind::None) {
        return HTCLIENT;
    }
    if (layout.new_tab_btn_rect.Contains(local_pt)) {
        return HTCLIENT;
    }
    if (HitTestTabIndex(local_pt, layout).has_value()) {
        return HTCLIENT;
    }

    // Blank non-tab area in the integrated title/tab bar acts as native window caption (HTCAPTION)
    return HTCAPTION;
}

std::optional<size_t> TabBarController::HitTestExternalTabInsertIndex(
    PointF window_pos_dip) const noexcept {
    const PointF local_pt = WindowToLocal(window_pos_dip);
    const RectF bounds = GetLocalBounds();
    if (bounds.IsEmpty()) {
        return std::nullopt;
    }
    const float max_x = (std::max)(0.0f, bounds.right - kCaptionButtonWidthDip * 3.0f);
    if (local_pt.x < -8.0f || local_pt.x > max_x ||
        local_pt.y < -6.0f || local_pt.y > bounds.bottom + 12.0f) {
        return std::nullopt;
    }

    // Compute slot boundaries purely from existing tabs_.size() (independent of active preview)
    // so the insert index threshold is strictly monotonic and never oscillates.
    const TabStripLayout base_layout = ComputeTabStripLayoutForCount(tabs_.size());
    if (is_window_maximized_) {
        if (local_pt.y <= 3.0f && local_pt.x > base_layout.new_tab_btn_rect.right + 32.0f) {
            // Leave the empty right roof of a maximized background window open for top-edge Maximize.
            return std::nullopt;
        }
    }

    for (size_t i = 0; i < tabs_.size(); ++i) {
        const RectF slot_rc = GetTabSlotRectLocal(i, base_layout);
        if (local_pt.x < slot_rc.Center().x) {
            return i;
        }
    }
    return tabs_.size();
}

void TabBarController::SetExternalMergePreview(std::optional<ExternalTabMergePreview> preview) {
    const bool same =
        (external_merge_preview_.has_value() == preview.has_value()) &&
        (!preview.has_value() ||
         (external_merge_preview_->insert_index == preview->insert_index &&
          external_merge_preview_->icon_glyph == preview->icon_glyph &&
          external_merge_preview_->title == preview->title));
    if (!same) {
        external_merge_preview_ = std::move(preview);
        if (external_merge_preview_.has_value() && GetHost() != nullptr) {
            GetHost()->DismissTooltipWithInvalidate();
        }
        Invalidate();
    }
}

bool TabBarController::CancelActiveTabDrag() noexcept {
    if (!is_tab_press_armed_ && !is_dragging_tab_) {
        return false;
    }
    const bool was_detached = is_detached_tab_drag_;
    const size_t idx = dragged_tab_index_;
    is_tab_press_armed_ = false;
    is_dragging_tab_ = false;
    is_detached_tab_drag_ = false;
    if (was_detached && on_detached_drag_end_) {
        on_detached_drag_end_(idx, PointI{}, 0.5f, 0.5f, true);
    }
    Invalidate();
    return true;
}

shell_view::DropTargetHitResult TabBarController::HitTestOleDropTarget(PointF window_pos_dip) {
    shell_view::DropTargetHitResult res{};
    if (GetHost() != nullptr) {
        GetHost()->DismissTooltipWithInvalidate();
    }
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (!GetLocalBounds().Contains(local_pt)) {
        ClearOleDragHover();
        return res;
    }

    const std::optional<size_t> raw_hit_idx = HitTestTabIndex(local_pt);
    std::optional<size_t> valid_drop_idx;
    if (raw_hit_idx.has_value() && *raw_hit_idx < tabs_.size() &&
        IsOrdinaryDirectoryTabPath(tabs_[*raw_hit_idx].current_path)) {
        valid_drop_idx = raw_hit_idx;
    }

    if (hovered_tab_index_ != valid_drop_idx ||
        ole_drop_tab_index_ != valid_drop_idx ||
        hovered_close_tab_index_.has_value() ||
        hovered_scroll_btn_ != ScrollButtonKind::None ||
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_ = valid_drop_idx;
        ole_drop_tab_index_ = valid_drop_idx;
        hovered_close_tab_index_.reset();
        hovered_scroll_btn_ = ScrollButtonKind::None;
        is_new_tab_hovered_ = false;
        hovered_caption_btn_ = CaptionButtonKind::None;
        Invalidate();
    }

    if (!valid_drop_idx.has_value()) {
        return res;
    }

    const ExplorerTabState& target_tab = tabs_[*valid_drop_idx];
    res.kind = shell_view::DropEntityKind::SubFolderItem;
    res.target_path = target_tab.current_path;
    res.target_display_name = target_tab.title;
    return res;
}

void TabBarController::ClearOleDragHover() noexcept {
    if (hovered_tab_index_.has_value() ||
        ole_drop_tab_index_.has_value() ||
        hovered_close_tab_index_.has_value() ||
        hovered_scroll_btn_ != ScrollButtonKind::None ||
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_.reset();
        ole_drop_tab_index_.reset();
        hovered_close_tab_index_.reset();
        hovered_scroll_btn_ = ScrollButtonKind::None;
        is_new_tab_hovered_ = false;
        hovered_caption_btn_ = CaptionButtonKind::None;
        Invalidate();
    }
}

// ============================================================================
// Rendering & Mouse Interaction (Horizontal Reorder & Context Menu)
// ============================================================================

void TabBarController::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    const RectF local_bounds = GetLocalBounds();
    if (local_bounds.IsEmpty()) {
        return;
    }
    const TabStripLayout layout = ComputeTabStripLayout();
    const float tab_w = layout.tab_w;
    ID2D1SolidColorBrush* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle);

    const bool hiding_detached_source_tab =
        is_dragging_tab_ && is_detached_tab_drag_ && tabs_.size() > 1 && dragged_tab_index_ < tabs_.size();
    const bool has_merge_preview = external_merge_preview_.has_value();
    const size_t merge_ins_slot = has_merge_preview
        ? (std::min)(external_merge_preview_->insert_index, tabs_.size())
        : 0;

    auto map_real_tab_to_visual_slot = [&](size_t real_idx) -> size_t {
        if (hiding_detached_source_tab) {
            return (real_idx > dragged_tab_index_) ? (real_idx - 1) : real_idx;
        }
        if (has_merge_preview) {
            return (real_idx >= merge_ins_slot) ? (real_idx + 1) : real_idx;
        }
        return real_idx;
    };

    std::optional<size_t> visual_active_real_idx;
    if (!has_merge_preview && active_index_ < tabs_.size()) {
        if (hiding_detached_source_tab && active_index_ == dragged_tab_index_) {
            visual_active_real_idx = (dragged_tab_index_ + 1 < tabs_.size())
                ? (dragged_tab_index_ + 1)
                : (dragged_tab_index_ - 1);
        } else {
            visual_active_real_idx = active_index_;
        }
    }

    // Resolve active tab horizontal span (including in-bar merge preview or active tab reorder) so the
    // bottom 1px hairline stops cleanly at the active tab's visible edges and seamlessly merges into the Nav Row.
    RectF active_tab_rect{};
    if (has_merge_preview) {
        active_tab_rect = GetTabSlotRectLocal(merge_ins_slot, layout);
    } else if (visual_active_real_idx.has_value()) {
        active_tab_rect = GetTabSlotRectLocal(map_real_tab_to_visual_slot(*visual_active_real_idx), layout);
        if (is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ == *visual_active_real_idx) {
            const float min_x = layout.viewport_left;
            const float max_x = (std::max)(min_x, layout.viewport_right - tab_w);
            const float clamped_x = std::clamp(current_drag_local_x_dip_ - drag_tab_offset_x_dip_, min_x, max_x);
            active_tab_rect = RectF::FromXYWH(clamped_x, active_tab_rect.top, active_tab_rect.Width(), active_tab_rect.Height());
        }
    }

    if (border_brush != nullptr) {
        const float line_y = local_bounds.bottom - 0.5f;
        const float vis_active_left = active_tab_rect.IsEmpty()
            ? 0.0f
            : (std::max)(active_tab_rect.left, layout.viewport_left);
        const float vis_active_right = active_tab_rect.IsEmpty()
            ? 0.0f
            : (std::min)(active_tab_rect.right, layout.viewport_right);
        if (vis_active_right > vis_active_left) {
            if (vis_active_left > local_bounds.left) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(local_bounds.left, line_y),
                    D2D1::Point2F(vis_active_left, line_y),
                    border_brush,
                    1.0f);
            }
            if (vis_active_right < local_bounds.right) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(vis_active_right, line_y),
                    D2D1::Point2F(local_bounds.right, line_y),
                    border_brush,
                    1.0f);
            }
        } else {
            ctx.dc->DrawLine(
                D2D1::Point2F(local_bounds.left, line_y),
                D2D1::Point2F(local_bounds.right, line_y),
                border_brush,
                1.0f);
        }
    }

    const ColorRgba txt_pri_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
    const bool is_dark_theme = (txt_pri_col.r > 0.5f);
    const bool is_glass_mode =
        !ctx.force_opaque_surface &&
        (ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary).a < 0.95f);
    const ColorRgba folder_gold_col = is_dark_theme
        ? ColorRgba::FromHex("#F5BA45")
        : ColorRgba::FromHex("#D9961A");

    auto resolve_tab_icon_brush = [&](FluentIconGlyph glyph, bool is_active) -> ID2D1Brush* {
        if (glyph == FluentIconGlyph::Folder || glyph == FluentIconGlyph::FolderOpen) {
            return ctx.brushes->GetOrCreateSolidBrush(
                is_active ? folder_gold_col : folder_gold_col.WithAlpha(0.85f));
        }
        if (glyph == FluentIconGlyph::ThisPC || glyph == FluentIconGlyph::HardDrive ||
            glyph == FluentIconGlyph::UsbDrive || glyph == FluentIconGlyph::OpticalDisc ||
            glyph == FluentIconGlyph::NetworkDrive || glyph == FluentIconGlyph::NetworkGlobe ||
            glyph == FluentIconGlyph::RecycleBinEmpty || glyph == FluentIconGlyph::RecycleBinFull ||
            glyph == FluentIconGlyph::UserFolder) {
            return ctx.brushes->GetBrush(
                is_active ? ThemeBrushRole::AccentTextFill : ThemeBrushRole::TextSecondary);
        }
        return ctx.brushes->GetBrush(
            is_active ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
    };

    const RectF tab_clip_rect = RectF::FromXYWH(
        layout.viewport_left,
        local_bounds.top,
        (std::max)(0.0f, layout.viewport_right - layout.viewport_left),
        local_bounds.Height());
    core::PushPixelSnappedClip(ctx.dc, tab_clip_rect, ctx.scale_factor);

    const bool kb_mode =
        IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard();
    const std::optional<FocusStop> kb_stop = kb_mode ? ResolveEffectiveFocusStop() : std::nullopt;
    const std::optional<size_t> kb_focused_tab_idx =
        (kb_stop.has_value() && kb_stop->kind == FocusStopKind::Tab && kb_stop->tab_index < tabs_.size())
            ? std::optional<size_t>(kb_stop->tab_index)
            : std::nullopt;
    const std::optional<size_t> kb_focused_close_tab_idx =
        (kb_stop.has_value() && kb_stop->kind == FocusStopKind::TabCloseButton && kb_stop->tab_index < tabs_.size())
            ? std::optional<size_t>(kb_stop->tab_index)
            : std::nullopt;
    const bool kb_focused_new_tab =
        kb_stop.has_value() && kb_stop->kind == FocusStopKind::NewTabButton;

    auto draw_tab_visual = [&](
        std::wstring_view tab_path,
        FluentIconGlyph icon_glyph,
        const std::wstring& title,
        const RectF& rect,
        bool is_active,
        bool is_hovered,
        bool is_kb_focused,
        bool is_kb_close_focused,
        bool is_ole_drop_target,
        bool close_hov,
        bool draw_right_separator,
        bool is_merge_preview) {
        // Extend bottom past local_bounds.bottom so bottom corners are clipped square and top corners have crisp 8 DIP radius!
        const D2D1_ROUNDED_RECT rr_fill = D2D1::RoundedRect(
            D2D1::RectF(rect.left, rect.top, rect.right, rect.bottom + 10.0f),
            8.0f,
            8.0f);
        const D2D1_ROUNDED_RECT rr_stroke = D2D1::RoundedRect(
            D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom + 10.0f),
            8.0f,
            8.0f);

        if (is_active) {
            // Active tab (and incoming merge preview tab) shares the unified toolbar deck surface
            // of AddressBreadcrumbBar & ExplorerCommandBar below it and leaves its bottom edge open.
            const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
            if (auto* elev_brush = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
                ctx.dc->FillRoundedRectangle(rr_fill, elev_brush);
            }
            ID2D1Brush* stroke_b = border_brush;
            if (is_merge_preview) {
                const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                stroke_b = ctx.brushes->GetOrCreateSolidBrush(accent_col.WithAlpha(is_dark_theme ? 0.65f : 0.55f));
            }
            if (stroke_b != nullptr) {
                ctx.dc->DrawRoundedRectangle(rr_stroke, stroke_b, 1.0f);
            }
        } else if (is_ole_drop_target) {
            const D2D1_ROUNDED_RECT rr_drop = D2D1::RoundedRect(
                D2D1::RectF(rect.left + 1.0f, rect.top + 2.0f, rect.right - 1.0f, rect.bottom - 3.0f),
                6.0f,
                6.0f);
            const ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
            if (auto* drop_fill = ctx.brushes->GetOrCreateSolidBrush(
                    accent_col.WithAlpha(is_dark_theme ? 0.24f : 0.16f))) {
                ctx.dc->FillRoundedRectangle(rr_drop, drop_fill);
            }
            if (auto* drop_border = ctx.brushes->GetOrCreateSolidBrush(
                    accent_col.WithAlpha(is_dark_theme ? 0.55f : 0.45f))) {
                const D2D1_ROUNDED_RECT rr_drop_stroke = D2D1::RoundedRect(
                    D2D1::RectF(rect.left + 1.5f, rect.top + 2.5f, rect.right - 1.5f, rect.bottom - 3.5f),
                    5.5f,
                    5.5f);
                ctx.dc->DrawRoundedRectangle(rr_drop_stroke, drop_border, 1.0f);
            }
        } else if (is_hovered || is_kb_focused || is_kb_close_focused) {
            const D2D1_ROUNDED_RECT rr_hov = D2D1::RoundedRect(
                D2D1::RectF(rect.left + 1.0f, rect.top + 2.0f, rect.right - 1.0f, rect.bottom - 3.0f),
                6.0f,
                6.0f);
            const bool kb_highlight = (is_kb_focused || is_kb_close_focused);
            const ColorRgba hov_fill = is_glass_mode
                ? (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, kb_highlight ? 0.06f : 0.03f}
                                 : ColorRgba{1.0f, 1.0f, 1.0f, kb_highlight ? 0.30f : 0.20f})
                : ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            if (auto* hov_brush = ctx.brushes->GetOrCreateSolidBrush(hov_fill)) {
                ctx.dc->FillRoundedRectangle(rr_hov, hov_brush);
            }
        }

        if (draw_right_separator && border_brush != nullptr) {
            const float div_x = rect.right + kTabGapDip * 0.5f;
            const float sep_top = rect.top + (rect.Height() - 14.0f) * 0.5f;
            ctx.dc->DrawLine(
                D2D1::Point2F(div_x, sep_top),
                D2D1::Point2F(div_x, sep_top + 14.0f),
                border_brush,
                1.0f);
        }

        // Crisp 16 DIP Tab Icon Glyph (or Pinned native system icon via IconExtractionPipeline)
        const RectF icon_rect = RectF::FromXYWH(rect.left + 11.0f, rect.top, 18.0f, rect.Height());
        if (!TryDrawSystemPathIcon(
                ctx, icon_pipeline_, this, tab_path, icon_rect, 16.0f, ctx.accumulated_opacity)) {
            if (ID2D1Brush* icon_b = resolve_tab_icon_brush(icon_glyph, is_active)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rect, icon_b, 16.0f);
            }
        }

        // 20x20 DIP Rounded Hover / Keyboard-Focused 'x' Close Button
        const RectF close_rc = GetTabCloseButtonRectLocal(rect);
        if (close_hov || is_kb_close_focused) {
            if (auto* hov_brush = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(close_rc.left, close_rc.top, close_rc.right, close_rc.bottom),
                        4.0f,
                        4.0f),
                    hov_brush);
            }
        }
        if (is_active || is_hovered || is_kb_focused || is_kb_close_focused || close_hov || rect.Width() >= 145.0f) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::ChromeClose,
                close_rc,
                (close_hov || is_kb_close_focused) ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary,
                9.5f);
        }
        if (is_kb_close_focused) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const D2D1_ROUNDED_RECT close_focus_rr = D2D1::RoundedRect(
                    D2D1::RectF(close_rc.left + 0.75f, close_rc.top + 0.75f, close_rc.right - 0.75f, close_rc.bottom - 0.75f),
                    4.0f,
                    4.0f);
                ctx.dc->DrawRoundedRectangle(close_focus_rr, focus_brush, 1.5f);
            }
        }

        // Tab title text
        const float text_left = icon_rect.right + 7.0f;
        const float text_right = close_rc.left - 4.0f;
        if (text_right > text_left && !title.empty()) {
            auto layout = ctx.brushes->GetOrCreateTextLayout(
                title,
                TextFormatRole::Body,
                text_right - text_left,
                rect.Height(),
                true);
            if (layout) {
                ID2D1SolidColorBrush* txt_brush = ctx.brushes->GetBrush(
                    (is_active || is_kb_focused || is_kb_close_focused)
                        ? ThemeBrushRole::TextPrimary
                        : ThemeBrushRole::TextSecondary);
                if (txt_brush != nullptr) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, rect.top),
                        layout.Get(),
                        txt_brush,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        // Crisp keyboard-only focus ring (strictly gated on IsFocusFromKeyboard)
        if (is_kb_focused) {
            ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const D2D1_ROUNDED_RECT rr_focus = is_active
                    ? D2D1::RoundedRect(
                          D2D1::RectF(rect.left + 1.25f, rect.top + 1.25f, rect.right - 1.25f, rect.bottom - 1.5f),
                          6.75f,
                          6.75f)
                    : D2D1::RoundedRect(
                          D2D1::RectF(rect.left + 1.5f, rect.top + 2.5f, rect.right - 1.5f, rect.bottom - 3.5f),
                          5.5f,
                          5.5f);
                ctx.dc->DrawRoundedRectangle(rr_focus, focus_brush, 1.5f);
            }
        }
    };

    const size_t total_vis_slots = GetEffectiveVisualSlotCount();
    const std::optional<size_t> active_vis_slot = has_merge_preview
        ? std::optional<size_t>(merge_ins_slot)
        : (visual_active_real_idx.has_value()
               ? std::optional<size_t>(map_real_tab_to_visual_slot(*visual_active_real_idx))
               : std::nullopt);

    auto draw_single_tab = [&](size_t idx, const RectF& rect) {
        const ExplorerTabState& tab = tabs_[idx];
        const bool is_active = (visual_active_real_idx.has_value() && *visual_active_real_idx == idx);
        const bool is_hovered = !has_merge_preview && (hovered_tab_index_.has_value() && *hovered_tab_index_ == idx);
        const bool is_kb_focused = !has_merge_preview && (kb_focused_tab_idx.has_value() && *kb_focused_tab_idx == idx);
        const bool is_kb_close_focused =
            !has_merge_preview && (kb_focused_close_tab_idx.has_value() && *kb_focused_close_tab_idx == idx);
        const bool is_ole_drop_target = (ole_drop_tab_index_.has_value() && *ole_drop_tab_index_ == idx);
        const bool close_hov = !has_merge_preview && (hovered_close_tab_index_.has_value() && *hovered_close_tab_index_ == idx);

        const size_t vis_slot = map_real_tab_to_visual_slot(idx);
        const bool next_slot_is_active =
            (active_vis_slot.has_value() && *active_vis_slot == vis_slot + 1);
        const bool next_is_hovered =
            !has_merge_preview && hovered_tab_index_.has_value() &&
            !(hiding_detached_source_tab && *hovered_tab_index_ == dragged_tab_index_) &&
            (map_real_tab_to_visual_slot(*hovered_tab_index_) == vis_slot + 1);
        const std::optional<size_t> kb_any_tab_idx =
            kb_focused_tab_idx.has_value() ? kb_focused_tab_idx : kb_focused_close_tab_idx;
        const bool next_is_kb_focused =
            !has_merge_preview && kb_any_tab_idx.has_value() &&
            !(hiding_detached_source_tab && *kb_any_tab_idx == dragged_tab_index_) &&
            (map_real_tab_to_visual_slot(*kb_any_tab_idx) == vis_slot + 1);
        const bool draw_sep =
            !is_active && !is_hovered && !is_kb_focused && !is_kb_close_focused &&
            !next_is_hovered && !next_is_kb_focused && !next_slot_is_active &&
            (vis_slot + 1 < total_vis_slots) &&
            !(is_dragging_tab_ && !is_detached_tab_drag_ &&
              (dragged_tab_index_ == idx || dragged_tab_index_ == idx + 1));

        draw_tab_visual(
            tab.current_path,
            tab.icon_glyph,
            tab.title,
            rect,
            is_active,
            is_hovered,
            is_kb_focused,
            is_kb_close_focused,
            is_ole_drop_target,
            close_hov,
            draw_sep,
            false);
    };

    // Paint inactive non-dragged tabs first, then active/preview tab, then in-bar dragged tab on top
    auto is_rect_in_viewport = [&](const RectF& rc) -> bool {
        return rc.right > layout.viewport_left && rc.left < layout.viewport_right;
    };

    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (hiding_detached_source_tab && i == dragged_tab_index_) {
            continue;
        }
        if ((is_dragging_tab_ && !is_detached_tab_drag_ && i == dragged_tab_index_) ||
            (visual_active_real_idx.has_value() && i == *visual_active_real_idx)) {
            continue;
        }
        const RectF rc = GetTabSlotRectLocal(map_real_tab_to_visual_slot(i), layout);
        if (is_rect_in_viewport(rc)) {
            draw_single_tab(i, rc);
        }
    }
    if (visual_active_real_idx.has_value() &&
        !(is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ == *visual_active_real_idx)) {
        const RectF rc = GetTabSlotRectLocal(map_real_tab_to_visual_slot(*visual_active_real_idx), layout);
        if (is_rect_in_viewport(rc)) {
            draw_single_tab(*visual_active_real_idx, rc);
        }
    }
    if (has_merge_preview) {
        const RectF rc = GetTabSlotRectLocal(merge_ins_slot, layout);
        if (is_rect_in_viewport(rc)) {
            draw_tab_visual(
                std::wstring_view{},
                external_merge_preview_->icon_glyph,
                external_merge_preview_->title,
                rc,
                true,
                false,
                false,
                false,
                false,
                false,
                false,
                true);
        }
    }
    if (is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ < tabs_.size()) {
        RectF drag_rc = GetTabSlotRectLocal(dragged_tab_index_, layout);
        const float min_x = layout.viewport_left;
        const float max_x = (std::max)(min_x, layout.viewport_right - tab_w);
        const float clamped_x = std::clamp(current_drag_local_x_dip_ - drag_tab_offset_x_dip_, min_x, max_x);
        drag_rc = RectF::FromXYWH(clamped_x, drag_rc.top, drag_rc.Width(), drag_rc.Height());
        draw_single_tab(dragged_tab_index_, drag_rc);
    }

    ctx.dc->PopAxisAlignedClip();

    // Draw '<' and '>' horizontal tab-strip scroll buttons only when overflowing (Win11 TabView pattern)
    if (layout.overflowing) {
        auto draw_scroll_btn = [&](ScrollButtonKind kind, const RectF& rc, FluentIconGlyph glyph, bool enabled) {
            const bool hov = enabled && (hovered_scroll_btn_ == kind);
            const bool prs = enabled && (pressed_scroll_btn_ == kind);
            if (hov || prs) {
                if (auto* b = ctx.brushes->GetBrush(
                        prs ? ThemeBrushRole::PressedOverlay : ThemeBrushRole::HoverOverlay)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f),
                        b);
                }
            }
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                glyph,
                rc,
                enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled,
                10.5f);
        };

        draw_scroll_btn(
            ScrollButtonKind::Left,
            layout.scroll_left_btn_rect,
            FluentIconGlyph::ChevronLeft,
            layout.can_scroll_left);
        draw_scroll_btn(
            ScrollButtonKind::Right,
            layout.scroll_right_btn_rect,
            FluentIconGlyph::ChevronRight,
            layout.can_scroll_right);
    }

    // Draw 28x28 DIP '+' New Tab button
    const RectF new_btn_rc = layout.new_tab_btn_rect;
    if (is_new_tab_hovered_ || is_new_tab_pressed_) {
        if (auto* b = ctx.brushes->GetBrush(
                is_new_tab_pressed_ ? ThemeBrushRole::PressedOverlay : ThemeBrushRole::HoverOverlay)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(new_btn_rc.left, new_btn_rc.top, new_btn_rc.right, new_btn_rc.bottom),
                    6.0f,
                    6.0f),
                b);
        }
    }
    ctx.brushes->DrawIconGlyph(
        ctx.dc,
        FluentIconGlyph::Add,
        new_btn_rc,
        ThemeBrushRole::TextPrimary,
        12.0f);
    if (kb_focused_new_tab && !new_btn_rc.IsEmpty()) {
        ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
        focus_col.a *= (0.90f * ctx.accumulated_opacity);
        if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
            const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                D2D1::RectF(new_btn_rc.left + 0.75f, new_btn_rc.top + 0.75f, new_btn_rc.right - 0.75f, new_btn_rc.bottom - 0.75f),
                5.25f,
                5.25f);
            ctx.dc->DrawRoundedRectangle(focus_rr, focus_brush, 1.5f);
        }
    }

    // Draw authentic Win11 right-side window caption buttons (Minimize / Maximize-Restore / Close #C42B1C)
    auto draw_caption_btn = [&](CaptionButtonKind kind, FluentIconGlyph glyph) {
        const RectF rc = GetCaptionButtonRectLocal(kind);
        const bool hov = (hovered_caption_btn_ == kind);
        const bool prs = (pressed_caption_btn_ == kind);
        if (hov || prs) {
            ID2D1Brush* bg_brush = nullptr;
            if (kind == CaptionButtonKind::Close) {
                const ColorRgba win11_close_red = prs
                    ? ColorRgba::FromHex("#B22517")
                    : ColorRgba::FromHex("#C42B1C");
                bg_brush = ctx.brushes->GetOrCreateSolidBrush(win11_close_red);
            } else {
                bg_brush = ctx.brushes->GetBrush(
                    prs ? ThemeBrushRole::PressedOverlay : ThemeBrushRole::HoverOverlay);
            }
            if (bg_brush != nullptr) {
                ctx.dc->FillRectangle(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), bg_brush);
            }
        }
        const ThemeBrushRole fg_role = (kind == CaptionButtonKind::Close && (hov || prs))
            ? ThemeBrushRole::White
            : ThemeBrushRole::TextPrimary;
        ctx.brushes->DrawIconGlyph(ctx.dc, glyph, rc, fg_role, 10.0f);
    };

    draw_caption_btn(CaptionButtonKind::Minimize, FluentIconGlyph::ChromeMinimize);
    draw_caption_btn(
        CaptionButtonKind::MaximizeRestore,
        is_window_maximized_ ? FluentIconGlyph::ChromeRestore : FluentIconGlyph::ChromeMaximize);
    draw_caption_btn(CaptionButtonKind::Close, FluentIconGlyph::ChromeClose);
}

void TabBarController::RefreshHoverFromPoint(PointF local_pos_dip) noexcept {
    const TabStripLayout layout = ComputeTabStripLayout();
    const auto new_hov_tab = HitTestTabIndex(local_pos_dip, layout);
    std::optional<size_t> new_hov_close;
    if (new_hov_tab.has_value()) {
        const RectF tab_rc = GetTabSlotRectLocal(*new_hov_tab, layout);
        const RectF close_rc = GetTabCloseButtonRectLocal(tab_rc);
        if (IsTabCloseButtonInteractive(close_rc, layout) && close_rc.Contains(local_pos_dip)) {
            new_hov_close = *new_hov_tab;
        }
    }

    ScrollButtonKind new_scroll_hov = HitTestScrollButton(local_pos_dip, layout);
    if ((new_scroll_hov == ScrollButtonKind::Left && !layout.can_scroll_left) ||
        (new_scroll_hov == ScrollButtonKind::Right && !layout.can_scroll_right)) {
        new_scroll_hov = ScrollButtonKind::None;
    }

    const bool new_plus_hov = layout.new_tab_btn_rect.Contains(local_pos_dip);
    const CaptionButtonKind new_cap_hov = HitTestCaptionButton(local_pos_dip);

    if (new_hov_tab != hovered_tab_index_ ||
        new_hov_close != hovered_close_tab_index_ ||
        new_scroll_hov != hovered_scroll_btn_ ||
        new_plus_hov != is_new_tab_hovered_ ||
        new_cap_hov != hovered_caption_btn_) {
        hovered_tab_index_ = new_hov_tab;
        hovered_close_tab_index_ = new_hov_close;
        hovered_scroll_btn_ = new_scroll_hov;
        is_new_tab_hovered_ = new_plus_hov;
        hovered_caption_btn_ = new_cap_hov;
        Invalidate();
    }
}

void TabBarController::OnMouseMove(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;

    if ((is_tab_press_armed_ || is_dragging_tab_) &&
        (::GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
        (void)CancelActiveTabDrag();
        ReleaseMouseCapture();
        event.handled = true;
        return;
    }

    if (is_tab_press_armed_ && !is_dragging_tab_ && !tabs_.empty()) {
        const float dx = pt.x - drag_press_local_pos_dip_.x;
        const float dy = pt.y - drag_press_local_pos_dip_.y;
        if ((dx * dx + dy * dy) >= 25.0f) {
            is_dragging_tab_ = true;
            is_detached_tab_drag_ = (tabs_.size() == 1);
        }
    }

    // Handle active horizontal tab drag-reordering & Win11 tab-header-only detached intermediate state
    if (is_dragging_tab_ && dragged_tab_index_ < tabs_.size()) {
        auto query_screen_pt = [&]() -> PointI {
            POINT sp{};
            if (::GetCursorPos(&sp) != FALSE) {
                return PointI{sp.x, sp.y};
            }
            if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
                sp = POINT{
                    DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
                    DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
                ::ClientToScreen(GetHost()->GetHwnd(), &sp);
                return PointI{sp.x, sp.y};
            }
            return PointI{};
        };

        const float anchor_ratio_x = std::clamp(
            drag_tab_offset_x_dip_ / (std::max)(1.0f, drag_initial_tab_width_dip_),
            0.02f,
            0.98f);
        const float anchor_ratio_y = std::clamp(
            drag_tab_offset_y_dip_ / (std::max)(1.0f, drag_initial_tab_height_dip_),
            0.02f,
            0.98f);

        bool should_detach = (tabs_.size() == 1);
        if (!should_detach) {
            const RectF bounds = GetLocalBounds();
            constexpr float kTearOffTopTolDip = 14.0f;
            constexpr float kTearOffBotTolDip = 20.0f;
            constexpr float kTearOffSideTolDip = 28.0f;
            should_detach =
                (pt.y < bounds.top - kTearOffTopTolDip) ||
                (pt.y > bounds.bottom + kTearOffBotTolDip) ||
                (pt.x < bounds.left - kTearOffSideTolDip) ||
                (pt.x > bounds.right + kTearOffSideTolDip);
        }

        if (should_detach) {
            is_detached_tab_drag_ = true;
            if (on_detached_drag_update_) {
                TabDragPreviewInfo info{};
                info.icon_glyph = tabs_[dragged_tab_index_].icon_glyph;
                info.title = tabs_[dragged_tab_index_].title;
                info.cursor_screen_px = query_screen_pt();
                info.anchor_ratio_x = anchor_ratio_x;
                info.anchor_ratio_y = anchor_ratio_y;
                on_detached_drag_update_(info);
            }
            Invalidate();
            event.handled = true;
            return;
        }

        if (is_detached_tab_drag_) {
            is_detached_tab_drag_ = false;
            if (on_detached_drag_end_) {
                on_detached_drag_end_(
                    dragged_tab_index_,
                    query_screen_pt(),
                    anchor_ratio_x,
                    anchor_ratio_y,
                    true);
            }
        }

        const TabStripLayout full_layout = ComputeTabStripLayoutForCount(tabs_.size());
        const float full_tab_w = full_layout.tab_w;
        current_drag_local_x_dip_ = pt.x;
        const float drag_center_x =
            (current_drag_local_x_dip_ - drag_tab_offset_x_dip_) + full_tab_w * 0.5f;

        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (i == dragged_tab_index_) {
                continue;
            }
            const RectF slot_rc = GetTabSlotRectLocal(i, full_layout);
            const float slot_mid = slot_rc.Center().x;
            if ((dragged_tab_index_ < i && drag_center_x > slot_mid) ||
                (dragged_tab_index_ > i && drag_center_x < slot_mid)) {
                std::swap(tabs_[dragged_tab_index_], tabs_[i]);
                if (active_index_ == dragged_tab_index_) {
                    active_index_ = i;
                } else if (active_index_ == i) {
                    active_index_ = dragged_tab_index_;
                }
                dragged_tab_index_ = i;
                EnsureTabVisible(dragged_tab_index_);
                break;
            }
        }
        Invalidate();
        event.handled = true;
        return;
    }

    RefreshHoverFromPoint(pt);
}

void TabBarController::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_tab_index_.has_value() ||
        hovered_close_tab_index_.has_value() ||
        hovered_scroll_btn_ != ScrollButtonKind::None ||
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_.reset();
        hovered_close_tab_index_.reset();
        hovered_scroll_btn_ = ScrollButtonKind::None;
        is_new_tab_hovered_ = false;
        hovered_caption_btn_ = CaptionButtonKind::None;
        Invalidate();
    }
}

void TabBarController::OnMouseDown(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;
    const TabStripLayout layout = ComputeTabStripLayout();

    if (event.button == ui::MouseButton::Middle) {
        const auto hit_idx = HitTestTabIndex(pt, layout);
        if (hit_idx.has_value()) {
            CloseTabByIndex(*hit_idx);
            event.handled = true;
        }
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        const auto hit_idx = HitTestTabIndex(pt, layout);
        if (hit_idx.has_value() && GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
            POINT screen_pt{
                DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
                DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
            ::ClientToScreen(GetHost()->GetHwnd(), &screen_pt);
            ShowTabContextMenu(*hit_idx, PointI{screen_pt.x, screen_pt.y});
            event.handled = true;
        }
        return;
    }

    if (event.button != ui::MouseButton::Left) {
        return;
    }

    const CaptionButtonKind cap_btn = HitTestCaptionButton(pt);
    if (cap_btn != CaptionButtonKind::None) {
        pressed_caption_btn_ = cap_btn;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const ScrollButtonKind scroll_btn = HitTestScrollButton(pt, layout);
    if (scroll_btn != ScrollButtonKind::None) {
        const bool enabled = (scroll_btn == ScrollButtonKind::Left)
            ? layout.can_scroll_left
            : layout.can_scroll_right;
        if (enabled) {
            pressed_scroll_btn_ = scroll_btn;
            CaptureMouse();
            Invalidate();
        }
        event.handled = true;
        return;
    }

    if (layout.new_tab_btn_rect.Contains(pt)) {
        is_new_tab_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const auto hit_idx = HitTestTabIndex(pt, layout);
    if (hit_idx.has_value()) {
        const RectF tab_rc = GetTabSlotRectLocal(*hit_idx, layout);
        const RectF close_rc = GetTabCloseButtonRectLocal(tab_rc);
        if (IsTabCloseButtonInteractive(close_rc, layout) && close_rc.Contains(pt)) {
            CloseTabByIndex(*hit_idx);
            event.handled = true;
            return;
        }

        ActivateTabByIndex(*hit_idx);
        const TabStripLayout post_layout = ComputeTabStripLayout();
        const RectF post_tab_rc = GetTabSlotRectLocal(*hit_idx, post_layout);
        is_tab_press_armed_ = true;
        is_dragging_tab_ = false;
        is_detached_tab_drag_ = false;
        dragged_tab_index_ = *hit_idx;
        drag_press_local_pos_dip_ = pt;
        drag_press_local_x_dip_ = pt.x;
        drag_tab_offset_x_dip_ = std::clamp(
            pt.x - post_tab_rc.left,
            0.0f,
            (std::max)(1.0f, post_tab_rc.Width()));
        drag_tab_offset_y_dip_ = pt.y - post_tab_rc.top;
        drag_initial_tab_width_dip_ = post_layout.tab_w;
        drag_initial_tab_height_dip_ = (std::max)(1.0f, post_tab_rc.Height());
        current_drag_local_x_dip_ = pt.x;
        CaptureMouse();
        Invalidate();
        event.handled = true;
    }
}

void TabBarController::OnMouseUp(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left) {
        return;
    }

    const PointF pt = event.local_pos_dip;
    const TabStripLayout layout = ComputeTabStripLayout();

    if (is_tab_press_armed_ || is_dragging_tab_) {
        const bool was_detached = is_dragging_tab_ && is_detached_tab_drag_ &&
                                  dragged_tab_index_ < tabs_.size();
        const size_t detached_idx = dragged_tab_index_;
        const float anchor_ratio_x = std::clamp(
            drag_tab_offset_x_dip_ / (std::max)(1.0f, drag_initial_tab_width_dip_),
            0.02f,
            0.98f);
        const float anchor_ratio_y = std::clamp(
            drag_tab_offset_y_dip_ / (std::max)(1.0f, drag_initial_tab_height_dip_),
            0.02f,
            0.98f);

        PointI screen_pt{};
        if (was_detached) {
            POINT sp{};
            if (::GetCursorPos(&sp) != FALSE) {
                screen_pt = PointI{sp.x, sp.y};
            } else if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
                sp = POINT{
                    DipToPhysical(event.window_pos_dip.x, GetHost()->GetDpi()),
                    DipToPhysical(event.window_pos_dip.y, GetHost()->GetDpi())};
                ::ClientToScreen(GetHost()->GetHwnd(), &sp);
                screen_pt = PointI{sp.x, sp.y};
            }
        }

        is_tab_press_armed_ = false;
        is_dragging_tab_ = false;
        is_detached_tab_drag_ = false;
        ReleaseMouseCapture();
        Invalidate();

        if (was_detached && on_detached_drag_end_) {
            on_detached_drag_end_(
                detached_idx,
                screen_pt,
                anchor_ratio_x,
                anchor_ratio_y,
                false);
        }
        event.handled = true;
        return;
    }

    if (pressed_scroll_btn_ != ScrollButtonKind::None) {
        const ScrollButtonKind target = pressed_scroll_btn_;
        pressed_scroll_btn_ = ScrollButtonKind::None;
        ReleaseMouseCapture();
        if (HitTestScrollButton(pt, layout) == target) {
            const float viewport_w = layout.viewport_right - layout.viewport_left;
            const float single_stride = kTabMinWidthDip + kTabGapDip;
            const float step = std::clamp(
                viewport_w * 0.65f,
                single_stride,
                single_stride * 3.0f);
            ScrollStripByDip((target == ScrollButtonKind::Left) ? -step : step);
        }
        RefreshHoverFromPoint(pt);
        Invalidate();
        event.handled = true;
        return;
    }

    if (is_new_tab_pressed_) {
        is_new_tab_pressed_ = false;
        ReleaseMouseCapture();
        if (layout.new_tab_btn_rect.Contains(pt)) {
            AddNewTab(shell_view::kVirtualPathThisPc, true);
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (pressed_caption_btn_ != CaptionButtonKind::None) {
        const CaptionButtonKind released_on = HitTestCaptionButton(pt);
        const CaptionButtonKind target = pressed_caption_btn_;
        pressed_caption_btn_ = CaptionButtonKind::None;
        ReleaseMouseCapture();
        Invalidate();

        if (released_on == target && on_window_command_) {
            if (target == CaptionButtonKind::Minimize) {
                on_window_command_(SC_MINIMIZE);
            } else if (target == CaptionButtonKind::MaximizeRestore) {
                on_window_command_(is_window_maximized_ ? SC_RESTORE : SC_MAXIMIZE);
            } else if (target == CaptionButtonKind::Close) {
                on_window_command_(SC_CLOSE);
            }
        }
        event.handled = true;
    }
}

void TabBarController::OnMouseDoubleClick(ui::MouseEvent& event) {
    if (event.button == ui::MouseButton::Left) {
        const PointF pt = event.local_pos_dip;
        const TabStripLayout layout = ComputeTabStripLayout();
        const ScrollButtonKind scroll_btn = HitTestScrollButton(pt, layout);
        if (scroll_btn != ScrollButtonKind::None) {
            const bool enabled = (scroll_btn == ScrollButtonKind::Left)
                ? layout.can_scroll_left
                : layout.can_scroll_right;
            if (enabled) {
                pressed_scroll_btn_ = scroll_btn;
                CaptureMouse();
                Invalidate();
            }
            event.handled = true;
            return;
        }
        if (layout.new_tab_btn_rect.Contains(pt)) {
            is_new_tab_pressed_ = true;
            CaptureMouse();
            Invalidate();
            event.handled = true;
            return;
        }
        if (!HitTestTabIndex(pt, layout).has_value() &&
            HitTestCaptionButton(pt) == CaptionButtonKind::None) {
            if (on_window_command_) {
                on_window_command_(is_window_maximized_ ? SC_RESTORE : SC_MAXIMIZE);
                event.handled = true;
            }
        }
    }
}

void TabBarController::OnMouseWheel(ui::MouseEvent& event) {
    const TabStripLayout layout = ComputeTabStripLayout();
    if (layout.overflowing && std::abs(event.wheel_delta) > 0.01f) {
        constexpr float kWheelScrollStepDip = 72.0f;
        const float signed_delta = event.is_horizontal_wheel
            ? (event.wheel_delta * kWheelScrollStepDip)
            : (-event.wheel_delta * kWheelScrollStepDip);
        ScrollStripByDip(signed_delta);
        RefreshHoverFromPoint(event.local_pos_dip);
        event.handled = true;
        return;
    }
    if (!event.is_horizontal_wheel && tabs_.size() > 1 && std::abs(event.wheel_delta) > 0.1f) {
        CycleNextTab(event.wheel_delta < 0.0f);
        event.handled = true;
    }
}

void TabBarController::OnMouseCaptureLost() {
    (void)CancelActiveTabDrag();
    pressed_scroll_btn_ = ScrollButtonKind::None;
    is_new_tab_pressed_ = false;
    pressed_caption_btn_ = CaptionButtonKind::None;
    Invalidate();
}

void TabBarController::EnsureValidFocusStop() noexcept {
    if (tabs_.empty()) {
        focused_stop_.reset();
        return;
    }
    if (!focused_stop_.has_value()) {
        focused_stop_ = FocusStop{FocusStopKind::Tab, (active_index_ < tabs_.size()) ? active_index_ : 0};
        return;
    }
    if (focused_stop_->kind != FocusStopKind::NewTabButton && focused_stop_->tab_index >= tabs_.size()) {
        focused_stop_ = FocusStop{
            FocusStopKind::Tab,
            (active_index_ < tabs_.size()) ? active_index_ : (tabs_.size() - 1)};
    }
}

std::optional<TabBarController::FocusStop> TabBarController::ResolveEffectiveFocusStop() const noexcept {
    if (tabs_.empty()) {
        return std::nullopt;
    }
    if (focused_stop_.has_value()) {
        if (focused_stop_->kind == FocusStopKind::NewTabButton) {
            return focused_stop_;
        }
        if (focused_stop_->tab_index < tabs_.size()) {
            return focused_stop_;
        }
    }
    return FocusStop{FocusStopKind::Tab, (active_index_ < tabs_.size()) ? active_index_ : 0};
}

void TabBarController::OnFocusGained() {
    if (!tabs_.empty()) {
        const size_t idx = (active_index_ < tabs_.size()) ? active_index_ : 0;
        focused_stop_ = FocusStop{FocusStopKind::Tab, idx};
        EnsureTabVisible(idx);
    } else {
        focused_stop_.reset();
    }
    Invalidate();
}

void TabBarController::OnFocusLost() {
    Invalidate();
}

void TabBarController::OnKeyDown(ui::KeyEvent& event) {
    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    if (event.virtual_key == VK_ESCAPE && !ctrl && !alt && !shift) {
        if (CancelActiveTabDrag()) {
            event.handled = true;
            return;
        }
        if (on_escape_to_content_) {
            on_escape_to_content_();
            event.handled = true;
        }
        return;
    }

    if (tabs_.empty()) {
        return;
    }

    EnsureValidFocusStop();
    if (!focused_stop_.has_value()) {
        return;
    }

    // Linear stop order: [Tab(0), Close(0), Tab(1), Close(1), ..., Tab(n-1), Close(n-1), NewTabButton]
    const size_t stop_count = tabs_.size() * 2 + 1;
    auto stop_to_linear = [&]() -> size_t {
        if (focused_stop_->kind == FocusStopKind::NewTabButton) {
            return tabs_.size() * 2;
        }
        const size_t idx = (std::min)(focused_stop_->tab_index, tabs_.size() - 1);
        return idx * 2 + ((focused_stop_->kind == FocusStopKind::TabCloseButton) ? 1u : 0u);
    };
    auto apply_linear_stop = [&](size_t linear_idx) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        if (linear_idx >= tabs_.size() * 2) {
            focused_stop_ = FocusStop{FocusStopKind::NewTabButton, 0};
        } else {
            const size_t tab_idx = linear_idx / 2;
            const bool is_close = ((linear_idx % 2) == 1);
            focused_stop_ = FocusStop{
                is_close ? FocusStopKind::TabCloseButton : FocusStopKind::Tab,
                tab_idx};
            EnsureTabVisible(tab_idx);
        }
        Invalidate();
        event.handled = true;
    };

    if ((event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) && !ctrl && !alt) {
        const size_t cur = stop_to_linear();
        const size_t next = (event.virtual_key == VK_RIGHT)
            ? ((cur + 1) % stop_count)
            : ((cur + stop_count - 1) % stop_count);
        apply_linear_stop(next);
        return;
    }

    if (event.virtual_key == VK_HOME && !ctrl && !alt) {
        apply_linear_stop(0);
        return;
    }

    if (event.virtual_key == VK_END && !ctrl && !alt) {
        apply_linear_stop(stop_count - 1);
        return;
    }

    auto close_focused_tab = [&](size_t target_idx) {
        if (target_idx >= tabs_.size()) {
            return;
        }
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        CloseTabByIndex(target_idx);
        if (!tabs_.empty()) {
            const size_t next_tab = (std::min)(target_idx, tabs_.size() - 1);
            focused_stop_ = FocusStop{FocusStopKind::Tab, next_tab};
            EnsureTabVisible(next_tab);
            Invalidate();
        }
        event.handled = true;
    };

    if ((event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) && !ctrl && !alt && !shift) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const FocusStop cur_stop = *focused_stop_;
        if (cur_stop.kind == FocusStopKind::NewTabButton) {
            AddNewTab(shell_view::kVirtualPathThisPc, true);
            focused_stop_ = FocusStop{FocusStopKind::NewTabButton, 0};
            Invalidate();
            event.handled = true;
        } else if (cur_stop.kind == FocusStopKind::TabCloseButton && cur_stop.tab_index < tabs_.size()) {
            close_focused_tab(cur_stop.tab_index);
        } else if (cur_stop.kind == FocusStopKind::Tab && cur_stop.tab_index < tabs_.size()) {
            ActivateTabByIndex(cur_stop.tab_index);
            focused_stop_ = FocusStop{FocusStopKind::Tab, cur_stop.tab_index};
            EnsureTabVisible(cur_stop.tab_index);
            Invalidate();
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_DELETE && !ctrl && !alt && !shift) {
        if (focused_stop_->kind != FocusStopKind::NewTabButton && focused_stop_->tab_index < tabs_.size()) {
            close_focused_tab(focused_stop_->tab_index);
        }
        return;
    }

    if ((event.virtual_key == VK_APPS || (event.virtual_key == VK_F10 && shift && !ctrl && !alt)) &&
        focused_stop_->kind != FocusStopKind::NewTabButton &&
        focused_stop_->tab_index < tabs_.size() &&
        GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
        const size_t idx = focused_stop_->tab_index;
        EnsureTabVisible(idx);
        const TabStripLayout layout = ComputeTabStripLayout();
        const RectF tab_rc = GetTabSlotRectLocal(idx, layout);
        const float anchor_x = std::clamp(
            tab_rc.left + 16.0f,
            layout.viewport_left + 4.0f,
            (std::max)(layout.viewport_left + 4.0f, layout.viewport_right - 4.0f));
        const PointF win_pt = LocalToWindow(PointF{anchor_x, tab_rc.bottom + 2.0f});
        const uint32_t dpi = GetHost()->GetDpi();
        POINT pt{DipToPhysical(win_pt.x, dpi), DipToPhysical(win_pt.y, dpi)};
        ::ClientToScreen(GetHost()->GetHwnd(), &pt);
        ShowTabContextMenu(idx, PointI{pt.x, pt.y});
        event.handled = true;
    }
}

void TabBarController::ShowTabContextMenu(size_t tab_index, PointI screen_pt) {
    if (tab_index >= tabs_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

    GetHost()->DismissTooltipWithInvalidate();
    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());

    const HWND hwnd = GetHost()->GetHwnd();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const uint64_t target_tab_id = tabs_[tab_index].tab_id;
    const bool has_multiple_tabs = tabs_.size() > 1;
    const bool has_right_tabs = (tab_index + 1 < tabs_.size());
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    auto find_index_by_id = [](TabBarController* self, uint64_t id) -> std::optional<size_t> {
        for (size_t i = 0; i < self->tabs_.size(); ++i) {
            if (self->tabs_[i].tab_id == id) {
                return i;
            }
        }
        return std::nullopt;
    };

    std::vector<ui::PopupMenuItem> items;

    {
        ui::PopupMenuItem new_tab{};
        new_tab.label = is_en ? L"New tab" : ZhUiC(L"新建标签页");
        new_tab.shortcut_hint = L"Ctrl+T";
        new_tab.icon = core::FluentIconGlyph::Add;
        new_tab.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                static_cast<TabBarController*>(locked.get())->AddNewTab(
                    shell_view::kVirtualPathThisPc, true);
            }
        };
        items.push_back(std::move(new_tab));
    }
    {
        ui::PopupMenuItem dup_tab{};
        dup_tab.label = is_en ? L"Duplicate tab" : ZhUiC(L"复制标签页");
        dup_tab.icon = core::FluentIconGlyph::Copy;
        dup_tab.on_invoke = [weak_self, target_tab_id, find_index_by_id]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<TabBarController*>(locked.get());
                if (auto idx = find_index_by_id(self, target_tab_id)) {
                    (void)self->DuplicateTab(*idx);
                }
            }
        };
        items.push_back(std::move(dup_tab));
    }
    {
        ui::PopupMenuItem move_win{};
        move_win.label = is_en ? L"Move tab to new window" : ZhUiC(L"将该标签页移至新窗口");
        move_win.icon = core::FluentIconGlyph::FolderOpen;
        move_win.is_enabled = has_multiple_tabs;
        move_win.on_invoke = [weak_self, target_tab_id, find_index_by_id]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<TabBarController*>(locked.get());
                if (auto idx = find_index_by_id(self, target_tab_id)) {
                    self->MoveTabToNewWindow(*idx);
                }
            }
        };
        items.push_back(std::move(move_win));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    {
        ui::PopupMenuItem close_tab{};
        close_tab.label = is_en ? L"Close tab" : ZhUiC(L"关闭标签页");
        close_tab.shortcut_hint = L"Ctrl+W";
        close_tab.icon = core::FluentIconGlyph::ChromeClose;
        close_tab.on_invoke = [weak_self, target_tab_id]() {
            if (auto locked = weak_self.lock()) {
                (void)static_cast<TabBarController*>(locked.get())->CloseTabById(target_tab_id);
            }
        };
        items.push_back(std::move(close_tab));
    }
    {
        ui::PopupMenuItem close_others{};
        close_others.label = is_en ? L"Close other tabs" : ZhUiC(L"关闭其他标签页");
        close_others.is_enabled = has_multiple_tabs;
        close_others.on_invoke = [weak_self, target_tab_id, find_index_by_id]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<TabBarController*>(locked.get());
                if (auto idx = find_index_by_id(self, target_tab_id)) {
                    self->CloseOtherTabs(*idx);
                }
            }
        };
        items.push_back(std::move(close_others));
    }
    {
        ui::PopupMenuItem close_right{};
        close_right.label = is_en ? L"Close tabs to the right" : ZhUiC(L"关闭右侧标签页");
        close_right.is_enabled = has_right_tabs;
        close_right.on_invoke = [weak_self, target_tab_id, find_index_by_id]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<TabBarController*>(locked.get());
                if (auto idx = find_index_by_id(self, target_tab_id)) {
                    self->CloseTabsToRight(*idx);
                }
            }
        };
        items.push_back(std::move(close_right));
    }

    (void)popup.ShowAtScreenPoint(hwnd, screen_pt, std::move(items));
}

} // namespace liteshell::modules::file_manager
