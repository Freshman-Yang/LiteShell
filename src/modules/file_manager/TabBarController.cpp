#include "os/pch.h"
#include "modules/file_manager/TabBarController.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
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
    if (s.empty() || s.starts_with(L"shell:") || s.starts_with(L"::{")) {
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
    MutableLayoutConstraint().preferred_height_dip = kTabBarHeightDip;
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

FluentIconGlyph TabBarController::ResolvePathIconGlyph(std::wstring_view path) noexcept {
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
    if ((path.size() == 2 && path[1] == L':') ||
        (path.size() == 3 && path[1] == L':' && (path[2] == L'\\' || path[2] == L'/'))) {
        return FluentIconGlyph::HardDrive;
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
        stripped == shell_view::kVirtualPathDesktop) {
        return {};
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

    // UNC root check ("\\Server\Share")
    if (trimmed.size() >= 2 && trimmed[0] == L'\\' && trimmed[1] == L'\\') {
        const size_t first_sep = trimmed.find(L'\\', 2);
        if (first_sep == std::wstring::npos) {
            return {};
        }
        const size_t second_sep = trimmed.find(L'\\', first_sep + 1);
        if (second_sep == std::wstring::npos) {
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
        NotifyActiveTabChanged(false);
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

    const uint64_t id = transferred_tab.tab_id;
    tabs_.insert(tabs_.begin() + static_cast<ptrdiff_t>(clamped_idx), std::move(transferred_tab));

    if (activate || tabs_.size() == 1) {
        active_index_ = clamped_idx;
        NotifyActiveTabChanged(true);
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

    if (closing_active) {
        NotifyActiveTabChanged(true);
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
        NotifyActiveTabChanged(true);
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

    if (was_active) {
        NotifyActiveTabChanged(true);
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

    if (was_active) {
        NotifyActiveTabChanged(true);
    }
    Invalidate();
    on_move_to_new_window_(std::move(detached));
}

bool TabBarController::ActivateTabByIndex(size_t tab_index) {
    if (tab_index >= tabs_.size()) {
        return false;
    }
    if (tab_index == active_index_) {
        return true;
    }
    CaptureCurrentTabViewportState();
    active_index_ = tab_index;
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

void TabBarController::RefreshTabTitles() {
    bool changed = false;
    for (auto& tab : tabs_) {
        const std::wstring next_title = ResolvePathDisplayTitle(tab.current_path);
        if (tab.title != next_title) {
            tab.title = next_title;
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

size_t TabBarController::GetEffectiveVisualSlotCount() const noexcept {
    if (is_dragging_tab_ && is_detached_tab_drag_ && tabs_.size() > 1) {
        return tabs_.size() - 1;
    }
    if (external_merge_preview_.has_value()) {
        return tabs_.size() + 1;
    }
    return tabs_.size();
}

float TabBarController::ComputeSingleTabWidthForCountDip(size_t slot_count) const noexcept {
    if (slot_count == 0) {
        return kTabMaxWidthDip;
    }
    const float total_w = GetBounds().Width();
    const float reserved_right = kCaptionButtonWidthDip * 3.0f + kNewTabButtonWidthDip + 48.0f;
    const float left_margin = 10.0f;
    const float avail_w = (std::max)(
        kTabMinWidthDip,
        total_w - left_margin - reserved_right - static_cast<float>(slot_count - 1) * kTabGapDip);
    const float raw_tab_w = avail_w / static_cast<float>(slot_count);
    return std::clamp(raw_tab_w, kTabMinWidthDip, kTabMaxWidthDip);
}

float TabBarController::ComputeSingleTabWidthDip() const noexcept {
    return ComputeSingleTabWidthForCountDip(GetEffectiveVisualSlotCount());
}

RectF TabBarController::GetTabSlotRectLocal(size_t index, float tab_width_dip) const noexcept {
    const float left_margin = 10.0f;
    const float x = left_margin + static_cast<float>(index) * (tab_width_dip + kTabGapDip);
    const float y = is_window_maximized_ ? 3.0f : kTabTopMarginDip;
    const float h = GetBounds().Height() - y;
    return RectF::FromXYWH(x, y, tab_width_dip, h);
}

RectF TabBarController::GetTabCloseButtonRectLocal(const RectF& tab_rect) const noexcept {
    const float x = tab_rect.right - kTabCloseButtonSizeDip - 7.0f;
    const float y = tab_rect.top + (tab_rect.Height() - kTabCloseButtonSizeDip) * 0.5f;
    return RectF::FromXYWH(x, y, kTabCloseButtonSizeDip, kTabCloseButtonSizeDip);
}

RectF TabBarController::GetNewTabButtonRectForCountLocal(
    size_t slot_count,
    float tab_width_dip) const noexcept {
    const float left_margin = 10.0f;
    const float x = left_margin + static_cast<float>(slot_count) * (tab_width_dip + kTabGapDip) + 4.0f;
    const float tab_top = is_window_maximized_ ? 3.0f : kTabTopMarginDip;
    const float avail_h = (std::max)(kNewTabButtonHeightDip, GetBounds().Height() - tab_top);
    const float y = tab_top + (avail_h - kNewTabButtonHeightDip) * 0.5f;
    return RectF::FromXYWH(x, y, kNewTabButtonWidthDip, kNewTabButtonHeightDip);
}

RectF TabBarController::GetNewTabButtonRectLocal(float tab_width_dip) const noexcept {
    return GetNewTabButtonRectForCountLocal(GetEffectiveVisualSlotCount(), tab_width_dip);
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

std::optional<size_t> TabBarController::HitTestTabIndex(PointF local_pos_dip) const noexcept {
    const float tab_w = ComputeSingleTabWidthDip();
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (GetTabSlotRectLocal(i, tab_w).Contains(local_pos_dip)) {
            return i;
        }
    }
    return std::nullopt;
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

    const float tab_w = ComputeSingleTabWidthDip();
    if (GetNewTabButtonRectLocal(tab_w).Contains(local_pt)) {
        return HTCLIENT;
    }

    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (GetTabSlotRectLocal(i, tab_w).Contains(local_pt)) {
            return HTCLIENT;
        }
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
    const float base_tab_w = ComputeSingleTabWidthForCountDip(tabs_.size());
    if (is_window_maximized_) {
        const RectF plus_rc = GetNewTabButtonRectForCountLocal(tabs_.size(), base_tab_w);
        if (local_pt.y <= 3.0f && local_pt.x > plus_rc.right + 32.0f) {
            // Leave the empty right roof of a maximized background window open for top-edge Maximize.
            return std::nullopt;
        }
    }

    for (size_t i = 0; i < tabs_.size(); ++i) {
        const RectF slot_rc = GetTabSlotRectLocal(i, base_tab_w);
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
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_ = valid_drop_idx;
        ole_drop_tab_index_ = valid_drop_idx;
        hovered_close_tab_index_.reset();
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
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_.reset();
        ole_drop_tab_index_.reset();
        hovered_close_tab_index_.reset();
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

    const RectF local_bounds = GetLocalBounds();
    if (local_bounds.IsEmpty()) {
        return;
    }
    const float tab_w = ComputeSingleTabWidthDip();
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
    // bottom 1px hairline stops cleanly at the active tab's edges and seamlessly merges into the Nav Row.
    RectF active_tab_rect{};
    if (has_merge_preview) {
        active_tab_rect = GetTabSlotRectLocal(merge_ins_slot, tab_w);
    } else if (visual_active_real_idx.has_value()) {
        active_tab_rect = GetTabSlotRectLocal(map_real_tab_to_visual_slot(*visual_active_real_idx), tab_w);
        if (is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ == *visual_active_real_idx) {
            const float min_x = 8.0f;
            const float max_x = (std::max)(
                min_x,
                local_bounds.Width() - kCaptionButtonWidthDip * 3.0f - kNewTabButtonWidthDip - tab_w - 16.0f);
            const float clamped_x = std::clamp(current_drag_local_x_dip_ - drag_tab_offset_x_dip_, min_x, max_x);
            active_tab_rect = RectF::FromXYWH(clamped_x, active_tab_rect.top, active_tab_rect.Width(), active_tab_rect.Height());
        }
    }

    if (border_brush != nullptr) {
        const float line_y = local_bounds.bottom - 0.5f;
        if (!active_tab_rect.IsEmpty()) {
            if (active_tab_rect.left > local_bounds.left) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(local_bounds.left, line_y),
                    D2D1::Point2F(active_tab_rect.left, line_y),
                    border_brush,
                    1.0f);
            }
            if (active_tab_rect.right < local_bounds.right) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(active_tab_rect.right, line_y),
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
    const bool is_glass_mode = (ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary).a < 0.95f);
    const ColorRgba folder_gold_col = is_dark_theme
        ? ColorRgba::FromHex("#F5BA45")
        : ColorRgba::FromHex("#D9961A");

    auto resolve_tab_icon_brush = [&](FluentIconGlyph glyph, bool is_active) -> ID2D1Brush* {
        if (glyph == FluentIconGlyph::Folder || glyph == FluentIconGlyph::FolderOpen) {
            return ctx.brushes->GetOrCreateSolidBrush(
                is_active ? folder_gold_col : folder_gold_col.WithAlpha(0.85f));
        }
        if (glyph == FluentIconGlyph::ThisPC || glyph == FluentIconGlyph::HardDrive ||
            glyph == FluentIconGlyph::NetworkGlobe || glyph == FluentIconGlyph::UserFolder) {
            return ctx.brushes->GetBrush(
                is_active ? ThemeBrushRole::Accent : ThemeBrushRole::TextSecondary);
        }
        return ctx.brushes->GetBrush(
            is_active ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
    };

    core::PushPixelSnappedClip(ctx.dc, local_bounds, ctx.scale_factor);

    auto draw_tab_visual = [&](
        FluentIconGlyph icon_glyph,
        const std::wstring& title,
        const RectF& rect,
        bool is_active,
        bool is_hovered,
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
            // Active tab (and incoming merge preview tab) shares the surface tint of AddressBreadcrumbBar
            // below it and leaves its bottom edge open so they form a single connected surface.
            const ColorRgba active_fill = is_glass_mode
                ? (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f} : ColorRgba{1.0f, 1.0f, 1.0f, 0.44f})
                : ctx.brushes->GetBrushColor(ThemeBrushRole::BgSurface);
            if (auto* elev_brush = ctx.brushes->GetOrCreateSolidBrush(active_fill)) {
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
        } else if (is_hovered) {
            const D2D1_ROUNDED_RECT rr_hov = D2D1::RoundedRect(
                D2D1::RectF(rect.left + 1.0f, rect.top + 2.0f, rect.right - 1.0f, rect.bottom - 3.0f),
                6.0f,
                6.0f);
            const ColorRgba hov_fill = is_glass_mode
                ? (is_dark_theme ? ColorRgba{1.0f, 1.0f, 1.0f, 0.03f} : ColorRgba{1.0f, 1.0f, 1.0f, 0.20f})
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

        // Crisp 16 DIP Tab Icon Glyph
        const RectF icon_rect = RectF::FromXYWH(rect.left + 11.0f, rect.top, 18.0f, rect.Height());
        if (ID2D1Brush* icon_b = resolve_tab_icon_brush(icon_glyph, is_active)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rect, icon_b, 16.0f);
        }

        // 20x20 DIP Rounded Hover 'x' Close Button
        const RectF close_rc = GetTabCloseButtonRectLocal(rect);
        if (close_hov) {
            if (auto* hov_brush = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(close_rc.left, close_rc.top, close_rc.right, close_rc.bottom),
                        4.0f,
                        4.0f),
                    hov_brush);
            }
        }
        if (is_active || is_hovered || close_hov || rect.Width() >= 145.0f) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::ChromeClose,
                close_rc,
                close_hov ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary,
                9.5f);
        }

        // Tab title text
        const float text_left = icon_rect.right + 7.0f;
        const float text_right = close_rc.left - 4.0f;
        if (text_right > text_left && !title.empty()) {
            auto layout = ctx.brushes->CreateTextLayout(
                title,
                TextFormatRole::Body,
                text_right - text_left,
                rect.Height(),
                true);
            if (layout) {
                ID2D1SolidColorBrush* txt_brush = ctx.brushes->GetBrush(
                    is_active ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
                if (txt_brush != nullptr) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, rect.top),
                        layout.Get(),
                        txt_brush,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT | D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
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
        const bool is_ole_drop_target = (ole_drop_tab_index_.has_value() && *ole_drop_tab_index_ == idx);
        const bool close_hov = !has_merge_preview && (hovered_close_tab_index_.has_value() && *hovered_close_tab_index_ == idx);

        const size_t vis_slot = map_real_tab_to_visual_slot(idx);
        const bool next_slot_is_active =
            (active_vis_slot.has_value() && *active_vis_slot == vis_slot + 1);
        const bool next_is_hovered =
            !has_merge_preview && hovered_tab_index_.has_value() &&
            !(hiding_detached_source_tab && *hovered_tab_index_ == dragged_tab_index_) &&
            (map_real_tab_to_visual_slot(*hovered_tab_index_) == vis_slot + 1);
        const bool draw_sep =
            !is_active && !is_hovered && !next_is_hovered && !next_slot_is_active &&
            (vis_slot + 1 < total_vis_slots) &&
            !(is_dragging_tab_ && !is_detached_tab_drag_ &&
              (dragged_tab_index_ == idx || dragged_tab_index_ == idx + 1));

        draw_tab_visual(
            tab.icon_glyph,
            tab.title,
            rect,
            is_active,
            is_hovered,
            is_ole_drop_target,
            close_hov,
            draw_sep,
            false);
    };

    // Paint inactive non-dragged tabs first, then active/preview tab, then in-bar dragged tab on top
    for (size_t i = 0; i < tabs_.size(); ++i) {
        if (hiding_detached_source_tab && i == dragged_tab_index_) {
            continue;
        }
        if ((is_dragging_tab_ && !is_detached_tab_drag_ && i == dragged_tab_index_) ||
            (visual_active_real_idx.has_value() && i == *visual_active_real_idx)) {
            continue;
        }
        draw_single_tab(i, GetTabSlotRectLocal(map_real_tab_to_visual_slot(i), tab_w));
    }
    if (visual_active_real_idx.has_value() &&
        !(is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ == *visual_active_real_idx)) {
        draw_single_tab(
            *visual_active_real_idx,
            GetTabSlotRectLocal(map_real_tab_to_visual_slot(*visual_active_real_idx), tab_w));
    }
    if (has_merge_preview) {
        draw_tab_visual(
            external_merge_preview_->icon_glyph,
            external_merge_preview_->title,
            GetTabSlotRectLocal(merge_ins_slot, tab_w),
            true,
            false,
            false,
            false,
            false,
            true);
    }
    if (is_dragging_tab_ && !is_detached_tab_drag_ && dragged_tab_index_ < tabs_.size()) {
        RectF drag_rc = GetTabSlotRectLocal(dragged_tab_index_, tab_w);
        const float min_x = 8.0f;
        const float max_x = (std::max)(
            min_x,
            local_bounds.Width() - kCaptionButtonWidthDip * 3.0f - kNewTabButtonWidthDip - tab_w - 16.0f);
        const float clamped_x = std::clamp(current_drag_local_x_dip_ - drag_tab_offset_x_dip_, min_x, max_x);
        drag_rc = RectF::FromXYWH(clamped_x, drag_rc.top, drag_rc.Width(), drag_rc.Height());
        draw_single_tab(dragged_tab_index_, drag_rc);
    }

    ctx.dc->PopAxisAlignedClip();

    // Draw 28x28 DIP '+' New Tab button
    const RectF new_btn_rc = GetNewTabButtonRectLocal(tab_w);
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

void TabBarController::OnMouseMove(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;
    const float tab_w = ComputeSingleTabWidthDip();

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

        const float full_tab_w = ComputeSingleTabWidthForCountDip(tabs_.size());
        current_drag_local_x_dip_ = pt.x;
        const float drag_center_x =
            (current_drag_local_x_dip_ - drag_tab_offset_x_dip_) + full_tab_w * 0.5f;

        for (size_t i = 0; i < tabs_.size(); ++i) {
            if (i == dragged_tab_index_) {
                continue;
            }
            const RectF slot_rc = GetTabSlotRectLocal(i, full_tab_w);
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
                break;
            }
        }
        Invalidate();
        event.handled = true;
        return;
    }

    const auto new_hov_tab = HitTestTabIndex(pt);
    std::optional<size_t> new_hov_close;
    if (new_hov_tab.has_value()) {
        const RectF tab_rc = GetTabSlotRectLocal(*new_hov_tab, tab_w);
        if (GetTabCloseButtonRectLocal(tab_rc).Contains(pt)) {
            new_hov_close = *new_hov_tab;
        }
    }

    const bool new_plus_hov = GetNewTabButtonRectLocal(tab_w).Contains(pt);
    const CaptionButtonKind new_cap_hov = HitTestCaptionButton(pt);

    if (new_hov_tab != hovered_tab_index_ ||
        new_hov_close != hovered_close_tab_index_ ||
        new_plus_hov != is_new_tab_hovered_ ||
        new_cap_hov != hovered_caption_btn_) {
        hovered_tab_index_ = new_hov_tab;
        hovered_close_tab_index_ = new_hov_close;
        is_new_tab_hovered_ = new_plus_hov;
        hovered_caption_btn_ = new_cap_hov;
        Invalidate();
    }
}

void TabBarController::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_tab_index_.has_value() ||
        hovered_close_tab_index_.has_value() ||
        is_new_tab_hovered_ ||
        hovered_caption_btn_ != CaptionButtonKind::None) {
        hovered_tab_index_.reset();
        hovered_close_tab_index_.reset();
        is_new_tab_hovered_ = false;
        hovered_caption_btn_ = CaptionButtonKind::None;
        Invalidate();
    }
}

void TabBarController::OnMouseDown(ui::MouseEvent& event) {
    const PointF pt = event.local_pos_dip;
    const float tab_w = ComputeSingleTabWidthDip();

    if (event.button == ui::MouseButton::Middle) {
        const auto hit_idx = HitTestTabIndex(pt);
        if (hit_idx.has_value()) {
            CloseTabByIndex(*hit_idx);
            event.handled = true;
        }
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        const auto hit_idx = HitTestTabIndex(pt);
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

    if (GetNewTabButtonRectLocal(tab_w).Contains(pt)) {
        is_new_tab_pressed_ = true;
        CaptureMouse();
        Invalidate();
        event.handled = true;
        return;
    }

    const auto hit_idx = HitTestTabIndex(pt);
    if (hit_idx.has_value()) {
        const RectF tab_rc = GetTabSlotRectLocal(*hit_idx, tab_w);
        if (GetTabCloseButtonRectLocal(tab_rc).Contains(pt)) {
            CloseTabByIndex(*hit_idx);
            event.handled = true;
            return;
        }

        ActivateTabByIndex(*hit_idx);
        is_tab_press_armed_ = true;
        is_dragging_tab_ = false;
        is_detached_tab_drag_ = false;
        dragged_tab_index_ = *hit_idx;
        drag_press_local_pos_dip_ = pt;
        drag_press_local_x_dip_ = pt.x;
        drag_tab_offset_x_dip_ = pt.x - tab_rc.left;
        drag_tab_offset_y_dip_ = pt.y - tab_rc.top;
        drag_initial_tab_width_dip_ = tab_w;
        drag_initial_tab_height_dip_ = (std::max)(1.0f, tab_rc.Height());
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
    const float tab_w = ComputeSingleTabWidthDip();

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

    if (is_new_tab_pressed_) {
        is_new_tab_pressed_ = false;
        ReleaseMouseCapture();
        if (GetNewTabButtonRectLocal(tab_w).Contains(pt)) {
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
        if (!HitTestTabIndex(pt).has_value() &&
            HitTestCaptionButton(pt) == CaptionButtonKind::None &&
            !GetNewTabButtonRectLocal(ComputeSingleTabWidthDip()).Contains(pt)) {
            if (on_window_command_) {
                on_window_command_(is_window_maximized_ ? SC_RESTORE : SC_MAXIMIZE);
                event.handled = true;
            }
        }
    }
}

void TabBarController::OnMouseWheel(ui::MouseEvent& event) {
    if (tabs_.size() > 1 && std::abs(event.wheel_delta) > 0.1f) {
        CycleNextTab(event.wheel_delta < 0.0f);
        event.handled = true;
    }
}

void TabBarController::OnMouseCaptureLost() {
    (void)CancelActiveTabDrag();
    is_new_tab_pressed_ = false;
    pressed_caption_btn_ = CaptionButtonKind::None;
    Invalidate();
}

void TabBarController::ShowTabContextMenu(size_t tab_index, PointI screen_pt) {
    if (tab_index >= tabs_.size() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }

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
