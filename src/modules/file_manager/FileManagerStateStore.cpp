#include "os/pch.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "modules/file_manager/DirectoryEnumerator.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "common/Constants.h"
#include "os/system/FileSystemUtils.h"
#include <charconv>
#include <sstream>

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] std::string_view TrimAsciiWhitespace(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::string_view StripInlineComment(std::string_view line) noexcept {
    bool in_quotes = false;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"' && (i == 0 || line[i - 1] != '\\')) {
            in_quotes = !in_quotes;
        } else if (line[i] == '#' && !in_quotes) {
            return TrimAsciiWhitespace(line.substr(0, i));
        }
    }
    return TrimAsciiWhitespace(line);
}

[[nodiscard]] std::string_view UnquoteString(std::string_view val) noexcept {
    val = TrimAsciiWhitespace(val);
    if (val.size() >= 2 &&
        ((val.front() == '"' && val.back() == '"') ||
         (val.front() == '\'' && val.back() == '\''))) {
        return val.substr(1, val.size() - 2);
    }
    return val;
}

bool TryParseInt32(std::string_view sv, int32_t& out_val) noexcept {
    sv = TrimAsciiWhitespace(sv);
    if (sv.empty()) {
        return false;
    }
    int32_t parsed = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec == std::errc{} && ptr == sv.data() + sv.size()) {
        out_val = parsed;
        return true;
    }
    return false;
}

bool TryParseFloat(std::string_view sv, float& out_val) noexcept {
    sv = TrimAsciiWhitespace(sv);
    if (sv.empty()) {
        return false;
    }
    float parsed = 0.0f;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), parsed);
    if (ec == std::errc{} && std::isfinite(parsed)) {
        out_val = parsed;
        return true;
    }
    return false;
}

bool TryParseBool(std::string_view sv, bool& out_val) noexcept {
    sv = TrimAsciiWhitespace(sv);
    if (sv == "true" || sv == "1") {
        out_val = true;
        return true;
    }
    if (sv == "false" || sv == "0") {
        out_val = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool PathsEqualOrdinalIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    return shell_view::ArePathsEqualCaseAware(a, b);
}

[[nodiscard]] std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    (void)::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    (void)::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::string EscapeTomlBasicString(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size() + 8);
    for (char ch : utf8) {
        switch (ch) {
            case '\\':
                out.append("\\\\");
                break;
            case '"':
                out.append("\\\"");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

[[nodiscard]] std::string UnescapeTomlBasicString(std::string_view raw_val) {
    const std::string_view unquoted = UnquoteString(raw_val);
    std::string out;
    out.reserve(unquoted.size());
    for (size_t i = 0; i < unquoted.size(); ++i) {
        if (unquoted[i] == '\\' && i + 1 < unquoted.size()) {
            ++i;
            switch (unquoted[i]) {
                case '\\':
                    out.push_back('\\');
                    break;
                case '"':
                    out.push_back('"');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                default:
                    out.push_back(unquoted[i]);
                    break;
            }
        } else {
            out.push_back(unquoted[i]);
        }
    }
    return out;
}

[[nodiscard]] FolderSortPreference ResolveDefaultSortForFolder(
    bool is_downloads_root) noexcept {
    if (is_downloads_root) {
        return FolderSortPreference{shell_view::ShellSortField::DateAdded, false};
    }
    return FolderSortPreference{shell_view::ShellSortField::Name, true};
}

} // namespace

FileManagerStateStore::~FileManagerStateStore() {
    Shutdown();
}

bool FileManagerStateStore::Initialize(
    core::ConfigCenter* config_center,
    const std::filesystem::path& explicit_state_file_path) {
    {
        std::unique_lock lock(mutex_);
        if (!explicit_state_file_path.empty()) {
            state_file_path_ = explicit_state_file_path;
        } else if (config_center != nullptr && !config_center->GetStateDir().empty()) {
            state_file_path_ = config_center->GetStateDir() / kFileMgrStateTomlFileName;
        } else {
            const auto root_dir = os::FileSystemUtils::ResolveDataRootDirectory();
            state_file_path_ = root_dir / kStateSubDirName / kFileMgrStateTomlFileName;
        }

        const auto parent_dir = state_file_path_.parent_path();
        if (!parent_dir.empty()) {
            (void)os::FileSystemUtils::EnsureDirectoryExists(parent_dir);
        }

        state_ = FileManagerPersistentState{};
        std::string utf8_content;
        if (os::FileSystemUtils::ReadTextFileUtf8(state_file_path_, utf8_content)) {
            FileManagerPersistentState parsed_state{};
            if (ParseFromToml(utf8_content, parsed_state)) {
                state_ = parsed_state;
            }
        } else {
            const std::string initial_toml = SerializeToToml(state_);
            (void)os::FileSystemUtils::WriteTextFileAtomic(state_file_path_, initial_toml);
        }
    }

    dirty_.store(false, std::memory_order_release);
    last_mutation_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
    initialized_.store(true, std::memory_order_release);
    return true;
}

void FileManagerStateStore::Shutdown() noexcept {
    if (!initialized_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    (void)FlushNow(false);
}

FileManagerPersistentState FileManagerStateStore::GetState() const {
    std::shared_lock lock(mutex_);
    return state_;
}

FileManagerWindowState FileManagerStateStore::GetWindowState() const {
    std::shared_lock lock(mutex_);
    return state_.window;
}

FileManagerLayoutState FileManagerStateStore::GetLayoutState() const {
    std::shared_lock lock(mutex_);
    return state_.layout;
}

FileManagerColumnsState FileManagerStateStore::GetColumnsState() const {
    std::shared_lock lock(mutex_);
    return state_.columns;
}

void FileManagerStateStore::UpdateWindowState(const FileManagerWindowState& window_state) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        FileManagerWindowState clamped = window_state;
        clamped.width_dip = std::clamp(clamped.width_dip, 560.0f, 7680.0f);
        clamped.height_dip = std::clamp(clamped.height_dip, 360.0f, 4320.0f);
        if (state_.window != clamped) {
            state_.window = clamped;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::UpdateLayoutState(const FileManagerLayoutState& layout_state) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        FileManagerLayoutState clamped = layout_state;
        clamped.nav_sidebar_width_dip = std::clamp(
            clamped.nav_sidebar_width_dip,
            FileManagerLayoutState::kMinNavSidebarWidthDip,
            FileManagerLayoutState::kMaxNavSidebarWidthDip);
        clamped.preview_pane_width_dip = std::clamp(
            clamped.preview_pane_width_dip,
            FileManagerLayoutState::kMinPreviewPaneWidthDip,
            FileManagerLayoutState::kMaxPreviewPaneWidthDip);
        if (state_.layout != clamped) {
            state_.layout = clamped;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::UpdateColumnsState(const FileManagerColumnsState& columns_state) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        FileManagerColumnsState clamped = columns_state;
        clamped.ClampAll();
        if (state_.columns != clamped) {
            state_.columns = clamped;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetNavSidebarWidthDip(float width_dip) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const float clamped = std::clamp(
            width_dip,
            FileManagerLayoutState::kMinNavSidebarWidthDip,
            FileManagerLayoutState::kMaxNavSidebarWidthDip);
        if (std::abs(state_.layout.nav_sidebar_width_dip - clamped) > 0.25f) {
            state_.layout.nav_sidebar_width_dip = clamped;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowNavPane(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_nav_pane != show) {
            state_.layout.show_nav_pane = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowCommandBar(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_command_bar != show) {
            state_.layout.show_command_bar = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowNavQuickAccess(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_nav_quick_access != show) {
            state_.layout.show_nav_quick_access = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowNavLinux(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_nav_linux != show) {
            state_.layout.show_nav_linux = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowNavRecycleBin(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_nav_recycle_bin != show) {
            state_.layout.show_nav_recycle_bin = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetShowThisPcQuickAccess(bool show) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.show_this_pc_quick_access != show) {
            state_.layout.show_this_pc_quick_access = show;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetPreviewPaneOpen(bool open) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.preview_pane_open != open) {
            state_.layout.preview_pane_open = open;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetPreviewPaneWidthDip(float width_dip) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const float clamped = std::clamp(
            width_dip,
            FileManagerLayoutState::kMinPreviewPaneWidthDip,
            FileManagerLayoutState::kMaxPreviewPaneWidthDip);
        if (std::abs(state_.layout.preview_pane_width_dip - clamped) > 0.25f) {
            state_.layout.preview_pane_width_dip = clamped;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetViewMode(FileExplorerViewMode mode) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.view_mode != mode) {
            state_.layout.view_mode = mode;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

FolderSortPreference FileManagerStateStore::GetSortOrderForFolder(std::wstring_view folder_path) const {
    const std::wstring norm_path = DirectoryEnumerator::NormalizeDirectoryPath(folder_path);
    const bool is_downloads = DirectoryEnumerator::IsDownloadsRootPath(norm_path);
    std::shared_lock lock(mutex_);
    if (!norm_path.empty()) {
        for (const auto& entry : state_.folder_sorts) {
            if (PathsEqualOrdinalIgnoreCase(entry.normalized_path, norm_path)) {
                return FolderSortPreference{entry.sort_by, entry.sort_ascending};
            }
        }
    }
    return ResolveDefaultSortForFolder(is_downloads);
}

std::optional<bool> FileManagerStateStore::GetCloudRootNavVisibilityOverride(
    std::wstring_view root_path) const {
    const std::wstring norm_path = DirectoryEnumerator::NormalizeDirectoryPath(root_path);
    if (norm_path.empty()) {
        return std::nullopt;
    }
    std::shared_lock lock(mutex_);
    for (const auto& entry : state_.cloud_nav_overrides) {
        if (PathsEqualOrdinalIgnoreCase(entry.normalized_path, norm_path)) {
            return entry.visible;
        }
    }
    return std::nullopt;
}

bool FileManagerStateStore::IsCloudRootVisibleInNavPane(
    std::wstring_view root_path,
    bool system_default_visible) const {
    if (const auto ov = GetCloudRootNavVisibilityOverride(root_path); ov.has_value()) {
        return *ov;
    }
    return system_default_visible;
}

std::optional<bool> FileManagerStateStore::GetVirtualDriveThisPcVisibilityOverride(
    wchar_t drive_letter) const {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return std::nullopt;
    }
    const std::wstring norm_path{upper, L':', L'\\'};
    std::shared_lock lock(mutex_);
    for (const auto& entry : state_.this_pc_drive_overrides) {
        if (PathsEqualOrdinalIgnoreCase(entry.normalized_path, norm_path)) {
            return entry.visible;
        }
    }
    return std::nullopt;
}

bool FileManagerStateStore::IsVirtualDriveVisibleInThisPc(wchar_t drive_letter) const {
    if (const auto ov = GetVirtualDriveThisPcVisibilityOverride(drive_letter); ov.has_value()) {
        return *ov;
    }
    return true;
}

std::optional<bool> FileManagerStateStore::GetThisPcNamespaceVisibilityOverride(
    std::wstring_view clsid) const {
    const std::wstring canonical = shell_view::ThisPcNamespaceManager::CanonicalizeClsid(clsid);
    if (canonical.empty()) {
        return std::nullopt;
    }
    std::shared_lock lock(mutex_);
    for (const auto& entry : state_.this_pc_namespace_overrides) {
        if (PathsEqualOrdinalIgnoreCase(entry.clsid, canonical)) {
            return entry.visible;
        }
    }
    return std::nullopt;
}

bool FileManagerStateStore::IsThisPcNamespaceVisible(std::wstring_view clsid) const {
    if (const auto ov = GetThisPcNamespaceVisibilityOverride(clsid); ov.has_value()) {
        return *ov;
    }
    return true;
}

void FileManagerStateStore::SetSortOrder(shell_view::ShellSortField sort_by, bool ascending) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        if (state_.layout.sort_by != sort_by || state_.layout.sort_ascending != ascending) {
            state_.layout.sort_by = sort_by;
            state_.layout.sort_ascending = ascending;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetSortOrderForFolder(
    std::wstring_view folder_path,
    shell_view::ShellSortField sort_by,
    bool ascending) {
    const std::wstring norm_path = DirectoryEnumerator::NormalizeDirectoryPath(folder_path);
    if (norm_path.empty()) {
        SetSortOrder(sort_by, ascending);
        return;
    }

    const bool is_downloads = DirectoryEnumerator::IsDownloadsRootPath(norm_path);
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const FolderSortPreference default_pref =
            ResolveDefaultSortForFolder(is_downloads);

        auto it = std::find_if(
            state_.folder_sorts.begin(),
            state_.folder_sorts.end(),
            [&](const FolderSortOverrideEntry& e) {
                return PathsEqualOrdinalIgnoreCase(e.normalized_path, norm_path);
            });

        if (sort_by == default_pref.sort_by && ascending == default_pref.sort_ascending) {
            if (it != state_.folder_sorts.end()) {
                state_.folder_sorts.erase(it);
                MarkDirtyLocked();
                mutated = true;
            }
        } else {
            const bool already_mru_same =
                (it == state_.folder_sorts.begin()) &&
                (it != state_.folder_sorts.end()) &&
                (it->sort_by == sort_by) &&
                (it->sort_ascending == ascending);
            if (!already_mru_same) {
                if (it != state_.folder_sorts.end()) {
                    state_.folder_sorts.erase(it);
                }
                state_.folder_sorts.insert(
                    state_.folder_sorts.begin(),
                    FolderSortOverrideEntry{norm_path, sort_by, ascending});
                if (state_.folder_sorts.size() > FileManagerPersistentState::kMaxFolderSortOverrides) {
                    state_.folder_sorts.resize(FileManagerPersistentState::kMaxFolderSortOverrides);
                }
                MarkDirtyLocked();
                mutated = true;
            }
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetCloudRootNavVisibility(
    std::wstring_view root_path,
    bool visible) {
    const std::wstring norm_path = DirectoryEnumerator::NormalizeDirectoryPath(root_path);
    if (norm_path.empty()) {
        return;
    }

    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        auto it = std::find_if(
            state_.cloud_nav_overrides.begin(),
            state_.cloud_nav_overrides.end(),
            [&](const CloudNavVisibilityOverride& e) {
                return PathsEqualOrdinalIgnoreCase(e.normalized_path, norm_path);
            });
        if (it != state_.cloud_nav_overrides.end()) {
            if (it->visible != visible) {
                it->visible = visible;
                MarkDirtyLocked();
                mutated = true;
            }
        } else {
            if (state_.cloud_nav_overrides.size() >= FileManagerPersistentState::kMaxCloudNavOverrides) {
                state_.cloud_nav_overrides.erase(state_.cloud_nav_overrides.begin());
            }
            state_.cloud_nav_overrides.push_back(CloudNavVisibilityOverride{norm_path, visible});
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetVirtualDriveThisPcVisibility(
    wchar_t drive_letter,
    bool visible) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    const std::wstring norm_path{upper, L':', L'\\'};

    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        auto it = std::find_if(
            state_.this_pc_drive_overrides.begin(),
            state_.this_pc_drive_overrides.end(),
            [&](const ThisPcDriveVisibilityOverride& e) {
                return PathsEqualOrdinalIgnoreCase(e.normalized_path, norm_path);
            });
        if (it != state_.this_pc_drive_overrides.end()) {
            if (it->visible != visible) {
                it->visible = visible;
                MarkDirtyLocked();
                mutated = true;
            }
        } else {
            if (state_.this_pc_drive_overrides.size() >=
                FileManagerPersistentState::kMaxThisPcDriveOverrides) {
                state_.this_pc_drive_overrides.erase(state_.this_pc_drive_overrides.begin());
            }
            state_.this_pc_drive_overrides.push_back(
                ThisPcDriveVisibilityOverride{norm_path, visible});
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetThisPcNamespaceVisibility(
    std::wstring_view clsid,
    bool visible) {
    const std::wstring canonical = shell_view::ThisPcNamespaceManager::CanonicalizeClsid(clsid);
    if (canonical.empty()) {
        return;
    }

    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        auto it = std::find_if(
            state_.this_pc_namespace_overrides.begin(),
            state_.this_pc_namespace_overrides.end(),
            [&](const ThisPcNamespaceVisibilityOverride& e) {
                return PathsEqualOrdinalIgnoreCase(e.clsid, canonical);
            });
        if (it != state_.this_pc_namespace_overrides.end()) {
            if (it->visible != visible) {
                it->visible = visible;
                MarkDirtyLocked();
                mutated = true;
            }
        } else {
            if (state_.this_pc_namespace_overrides.size() >=
                FileManagerPersistentState::kMaxThisPcNamespaceOverrides) {
                state_.this_pc_namespace_overrides.erase(state_.this_pc_namespace_overrides.begin());
            }
            state_.this_pc_namespace_overrides.push_back(
                ThisPcNamespaceVisibilityOverride{canonical, visible});
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetDetailsColumnWidths(
    float name_dip,
    float date_dip,
    float type_dip,
    float size_dip) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const float c_name = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, name_dip);
        const float c_date = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, date_dip);
        const float c_type = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, type_dip);
        const float c_size = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, size_dip);

        if (std::abs(state_.columns.col_name_width_dip - c_name) > 0.25f ||
            std::abs(state_.columns.col_date_width_dip - c_date) > 0.25f ||
            std::abs(state_.columns.col_type_width_dip - c_type) > 0.25f ||
            std::abs(state_.columns.col_size_width_dip - c_size) > 0.25f) {
            state_.columns.col_name_width_dip = c_name;
            state_.columns.col_date_width_dip = c_date;
            state_.columns.col_type_width_dip = c_type;
            state_.columns.col_size_width_dip = c_size;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetSearchLocationColumnWidth(float location_dip) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const float c_loc = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, location_dip);
        if (std::abs(state_.columns.col_location_width_dip - c_loc) > 0.25f) {
            state_.columns.col_location_width_dip = c_loc;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

void FileManagerStateStore::SetRecycleBinColumnWidths(
    float orig_loc_dip,
    float date_del_dip) {
    bool mutated = false;
    {
        std::unique_lock lock(mutex_);
        const float c_orig = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, orig_loc_dip);
        const float c_date = (std::max)(FileManagerColumnsState::kMinColumnWidthDip, date_del_dip);
        if (std::abs(state_.columns.recycle_orig_loc_width_dip - c_orig) > 0.25f ||
            std::abs(state_.columns.recycle_date_del_width_dip - c_date) > 0.25f) {
            state_.columns.recycle_orig_loc_width_dip = c_orig;
            state_.columns.recycle_date_del_width_dip = c_date;
            MarkDirtyLocked();
            mutated = true;
        }
    }
    if (mutated) {
        NotifyDirtyListeners();
    }
}

uint64_t FileManagerStateStore::AddDirtyListener(DirtyScheduledCallback callback) {
    if (!callback) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(listener_mutex_);
    const uint64_t id = next_listener_id_++;
    dirty_listeners_.emplace_back(id, std::move(callback));
    return id;
}

void FileManagerStateStore::RemoveDirtyListener(uint64_t listener_id) noexcept {
    if (listener_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(listener_mutex_);
    std::erase_if(dirty_listeners_, [listener_id](const auto& item) {
        return item.first == listener_id;
    });
}

void FileManagerStateStore::MarkDirtyLocked() noexcept {
    last_mutation_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
    dirty_.store(true, std::memory_order_release);
}

void FileManagerStateStore::NotifyDirtyListeners() const {
    std::vector<DirtyScheduledCallback> cbs;
    {
        std::lock_guard<std::mutex> lock(listener_mutex_);
        cbs.reserve(dirty_listeners_.size());
        for (const auto& [id, cb] : dirty_listeners_) {
            if (cb) {
                cbs.push_back(cb);
            }
        }
    }
    for (const auto& cb : cbs) {
        cb();
    }
}

bool FileManagerStateStore::FlushIfDue() {
    if (!dirty_.load(std::memory_order_acquire)) {
        return false;
    }
    const uint64_t now_ms = ::GetTickCount64();
    const uint64_t last_ms = last_mutation_tick_ms_.load(std::memory_order_acquire);
    if (now_ms >= last_ms && (now_ms - last_ms) >= kDebounceIntervalMs) {
        return FlushNow(false);
    }
    return false;
}

bool FileManagerStateStore::FlushNow(bool force) noexcept {
    if (!force && !dirty_.load(std::memory_order_acquire)) {
        return true;
    }

    FileManagerPersistentState snapshot;
    std::filesystem::path target_path;
    {
        std::shared_lock lock(mutex_);
        if (state_file_path_.empty()) {
            return false;
        }
        snapshot = state_;
        target_path = state_file_path_;
    }

    const std::string toml_text = SerializeToToml(snapshot);
    if (os::FileSystemUtils::WriteTextFileAtomic(target_path, toml_text)) {
        dirty_.store(false, std::memory_order_release);
        return true;
    }
    return false;
}

std::string FileManagerStateStore::SerializeToToml(const FileManagerPersistentState& state) {
    std::ostringstream oss;
    oss << "# LiteShell File Manager State (state/filemgr_state.toml)\n\n";
    oss << "[window]\n";
    oss << "pos_x = " << state.window.pos_x << "\n";
    oss << "pos_y = " << state.window.pos_y << "\n";
    oss << "width_dip = " << static_cast<int32_t>(std::lround(state.window.width_dip)) << "\n";
    oss << "height_dip = " << static_cast<int32_t>(std::lround(state.window.height_dip)) << "\n";
    oss << "is_maximized = " << (state.window.is_maximized ? "true" : "false") << "\n\n";

    oss << "[layout]\n";
    oss << "nav_sidebar_width_dip = "
        << static_cast<int32_t>(std::lround(state.layout.nav_sidebar_width_dip)) << "\n";
    oss << "show_nav_pane = " << (state.layout.show_nav_pane ? "true" : "false") << "\n";
    oss << "show_command_bar = " << (state.layout.show_command_bar ? "true" : "false") << "\n";
    oss << "show_nav_quick_access = " << (state.layout.show_nav_quick_access ? "true" : "false") << "\n";
    oss << "show_nav_linux = " << (state.layout.show_nav_linux ? "true" : "false") << "\n";
    oss << "show_nav_recycle_bin = " << (state.layout.show_nav_recycle_bin ? "true" : "false") << "\n";
    oss << "show_this_pc_quick_access = " << (state.layout.show_this_pc_quick_access ? "true" : "false") << "\n";
    oss << "preview_pane_open = " << (state.layout.preview_pane_open ? "true" : "false") << "\n";
    oss << "preview_pane_width_dip = "
        << static_cast<int32_t>(std::lround(state.layout.preview_pane_width_dip)) << "\n";
    oss << "view_mode = \"" << ToFileExplorerViewModeString(state.layout.view_mode) << "\"\n";
    oss << "sort_by = \"" << shell_view::ToShellSortFieldString(state.layout.sort_by) << "\"\n";
    oss << "sort_ascending = " << (state.layout.sort_ascending ? "true" : "false") << "\n\n";

    oss << "[columns]\n";
    oss << "col_name_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.col_name_width_dip)) << "\n";
    oss << "col_location_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.col_location_width_dip)) << "\n";
    oss << "col_date_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.col_date_width_dip)) << "\n";
    oss << "col_type_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.col_type_width_dip)) << "\n";
    oss << "col_size_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.col_size_width_dip)) << "\n";
    oss << "recycle_orig_loc_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.recycle_orig_loc_width_dip)) << "\n";
    oss << "recycle_date_del_width_dip = "
        << static_cast<int32_t>(std::lround(state.columns.recycle_date_del_width_dip)) << "\n";

    for (const auto& entry : state.folder_sorts) {
        if (entry.normalized_path.empty()) {
            continue;
        }
        oss << "\n[[folder_sorts]]\n";
        oss << "path = \"" << EscapeTomlBasicString(WideToUtf8(entry.normalized_path)) << "\"\n";
        oss << "sort_by = \"" << shell_view::ToShellSortFieldString(entry.sort_by) << "\"\n";
        oss << "sort_ascending = " << (entry.sort_ascending ? "true" : "false") << "\n";
    }

    for (const auto& entry : state.cloud_nav_overrides) {
        if (entry.normalized_path.empty()) {
            continue;
        }
        oss << "\n[[cloud_nav_overrides]]\n";
        oss << "path = \"" << EscapeTomlBasicString(WideToUtf8(entry.normalized_path)) << "\"\n";
        oss << "visible = " << (entry.visible ? "true" : "false") << "\n";
    }

    for (const auto& entry : state.this_pc_drive_overrides) {
        if (entry.normalized_path.empty()) {
            continue;
        }
        oss << "\n[[this_pc_drive_overrides]]\n";
        oss << "path = \"" << EscapeTomlBasicString(WideToUtf8(entry.normalized_path)) << "\"\n";
        oss << "visible = " << (entry.visible ? "true" : "false") << "\n";
    }

    for (const auto& entry : state.this_pc_namespace_overrides) {
        if (entry.clsid.empty()) {
            continue;
        }
        oss << "\n[[this_pc_namespace_overrides]]\n";
        oss << "clsid = \"" << EscapeTomlBasicString(WideToUtf8(entry.clsid)) << "\"\n";
        oss << "visible = " << (entry.visible ? "true" : "false") << "\n";
    }
    return oss.str();
}

bool FileManagerStateStore::ParseFromToml(
    std::string_view utf8_toml,
    FileManagerPersistentState& out_state) {
    FileManagerPersistentState parsed = out_state;
    parsed.folder_sorts.clear();
    parsed.cloud_nav_overrides.clear();
    parsed.this_pc_drive_overrides.clear();
    parsed.this_pc_namespace_overrides.clear();
    std::string current_section;
    bool has_pending_folder_sort = false;
    FolderSortOverrideEntry pending_folder_sort{};
    bool has_pending_cloud_nav = false;
    CloudNavVisibilityOverride pending_cloud_nav{};
    bool has_pending_this_pc_drive = false;
    ThisPcDriveVisibilityOverride pending_this_pc_drive{};
    bool has_pending_this_pc_ns = false;
    ThisPcNamespaceVisibilityOverride pending_this_pc_ns{};

    auto flush_pending_folder_sort = [&]() {
        if (!has_pending_folder_sort) {
            return;
        }
        has_pending_folder_sort = false;
        if (pending_folder_sort.normalized_path.empty() ||
            parsed.folder_sorts.size() >= FileManagerPersistentState::kMaxFolderSortOverrides) {
            pending_folder_sort = FolderSortOverrideEntry{};
            return;
        }
        const bool duplicate = std::any_of(
            parsed.folder_sorts.begin(),
            parsed.folder_sorts.end(),
            [&](const FolderSortOverrideEntry& existing) {
                return PathsEqualOrdinalIgnoreCase(
                    existing.normalized_path, pending_folder_sort.normalized_path);
            });
        if (!duplicate) {
            parsed.folder_sorts.push_back(std::move(pending_folder_sort));
        }
        pending_folder_sort = FolderSortOverrideEntry{};
    };

    auto flush_pending_cloud_nav = [&]() {
        if (!has_pending_cloud_nav) {
            return;
        }
        has_pending_cloud_nav = false;
        if (pending_cloud_nav.normalized_path.empty() ||
            parsed.cloud_nav_overrides.size() >= FileManagerPersistentState::kMaxCloudNavOverrides) {
            pending_cloud_nav = CloudNavVisibilityOverride{};
            return;
        }
        const bool duplicate = std::any_of(
            parsed.cloud_nav_overrides.begin(),
            parsed.cloud_nav_overrides.end(),
            [&](const CloudNavVisibilityOverride& existing) {
                return PathsEqualOrdinalIgnoreCase(
                    existing.normalized_path, pending_cloud_nav.normalized_path);
            });
        if (!duplicate) {
            parsed.cloud_nav_overrides.push_back(std::move(pending_cloud_nav));
        }
        pending_cloud_nav = CloudNavVisibilityOverride{};
    };

    auto flush_pending_this_pc_drive = [&]() {
        if (!has_pending_this_pc_drive) {
            return;
        }
        has_pending_this_pc_drive = false;
        if (pending_this_pc_drive.normalized_path.empty() ||
            parsed.this_pc_drive_overrides.size() >=
                FileManagerPersistentState::kMaxThisPcDriveOverrides) {
            pending_this_pc_drive = ThisPcDriveVisibilityOverride{};
            return;
        }
        const bool duplicate = std::any_of(
            parsed.this_pc_drive_overrides.begin(),
            parsed.this_pc_drive_overrides.end(),
            [&](const ThisPcDriveVisibilityOverride& existing) {
                return PathsEqualOrdinalIgnoreCase(
                    existing.normalized_path, pending_this_pc_drive.normalized_path);
            });
        if (!duplicate) {
            parsed.this_pc_drive_overrides.push_back(std::move(pending_this_pc_drive));
        }
        pending_this_pc_drive = ThisPcDriveVisibilityOverride{};
    };

    auto flush_pending_this_pc_ns = [&]() {
        if (!has_pending_this_pc_ns) {
            return;
        }
        has_pending_this_pc_ns = false;
        if (pending_this_pc_ns.clsid.empty() ||
            parsed.this_pc_namespace_overrides.size() >=
                FileManagerPersistentState::kMaxThisPcNamespaceOverrides) {
            pending_this_pc_ns = ThisPcNamespaceVisibilityOverride{};
            return;
        }
        const bool duplicate = std::any_of(
            parsed.this_pc_namespace_overrides.begin(),
            parsed.this_pc_namespace_overrides.end(),
            [&](const ThisPcNamespaceVisibilityOverride& existing) {
                return PathsEqualOrdinalIgnoreCase(existing.clsid, pending_this_pc_ns.clsid);
            });
        if (!duplicate) {
            parsed.this_pc_namespace_overrides.push_back(std::move(pending_this_pc_ns));
        }
        pending_this_pc_ns = ThisPcNamespaceVisibilityOverride{};
    };

    size_t pos = 0;
    while (pos < utf8_toml.size()) {
        size_t line_end = utf8_toml.find('\n', pos);
        if (line_end == std::string_view::npos) {
            line_end = utf8_toml.size();
        }
        std::string_view line = StripInlineComment(utf8_toml.substr(pos, line_end - pos));
        pos = line_end + 1;

        if (line.empty()) {
            continue;
        }

        if (line.size() >= 4 && line.starts_with("[[") && line.ends_with("]]")) {
            flush_pending_folder_sort();
            flush_pending_cloud_nav();
            flush_pending_this_pc_drive();
            flush_pending_this_pc_ns();
            const std::string_view array_section =
                TrimAsciiWhitespace(line.substr(2, line.size() - 4));
            current_section = std::string(array_section);
            if (current_section == "folder_sorts") {
                pending_folder_sort = FolderSortOverrideEntry{};
                has_pending_folder_sort = true;
            } else if (current_section == "cloud_nav_overrides") {
                pending_cloud_nav = CloudNavVisibilityOverride{};
                has_pending_cloud_nav = true;
            } else if (current_section == "this_pc_drive_overrides") {
                pending_this_pc_drive = ThisPcDriveVisibilityOverride{};
                has_pending_this_pc_drive = true;
            } else if (current_section == "this_pc_namespace_overrides") {
                pending_this_pc_ns = ThisPcNamespaceVisibilityOverride{};
                has_pending_this_pc_ns = true;
            }
            continue;
        }

        if (line.front() == '[' && line.back() == ']') {
            flush_pending_folder_sort();
            flush_pending_cloud_nav();
            flush_pending_this_pc_drive();
            flush_pending_this_pc_ns();
            current_section = std::string(TrimAsciiWhitespace(line.substr(1, line.size() - 2)));
            continue;
        }

        const size_t eq_pos = line.find('=');
        if (eq_pos == std::string_view::npos) {
            continue;
        }

        const std::string_view key = TrimAsciiWhitespace(line.substr(0, eq_pos));
        const std::string_view raw_val = TrimAsciiWhitespace(line.substr(eq_pos + 1));

        if (current_section == "window") {
            if (key == "pos_x") {
                (void)TryParseInt32(raw_val, parsed.window.pos_x);
            } else if (key == "pos_y") {
                (void)TryParseInt32(raw_val, parsed.window.pos_y);
            } else if (key == "width_dip") {
                (void)TryParseFloat(raw_val, parsed.window.width_dip);
            } else if (key == "height_dip") {
                (void)TryParseFloat(raw_val, parsed.window.height_dip);
            } else if (key == "is_maximized") {
                (void)TryParseBool(raw_val, parsed.window.is_maximized);
            }
        } else if (current_section == "layout") {
            if (key == "nav_sidebar_width_dip") {
                (void)TryParseFloat(raw_val, parsed.layout.nav_sidebar_width_dip);
            } else if (key == "show_nav_pane") {
                (void)TryParseBool(raw_val, parsed.layout.show_nav_pane);
            } else if (key == "show_command_bar") {
                (void)TryParseBool(raw_val, parsed.layout.show_command_bar);
            } else if (key == "show_nav_quick_access") {
                (void)TryParseBool(raw_val, parsed.layout.show_nav_quick_access);
            } else if (key == "show_nav_linux") {
                (void)TryParseBool(raw_val, parsed.layout.show_nav_linux);
            } else if (key == "show_nav_recycle_bin") {
                (void)TryParseBool(raw_val, parsed.layout.show_nav_recycle_bin);
            } else if (key == "show_this_pc_quick_access") {
                (void)TryParseBool(raw_val, parsed.layout.show_this_pc_quick_access);
            } else if (key == "preview_pane_open") {
                (void)TryParseBool(raw_val, parsed.layout.preview_pane_open);
            } else if (key == "preview_pane_width_dip") {
                (void)TryParseFloat(raw_val, parsed.layout.preview_pane_width_dip);
            } else if (key == "view_mode") {
                parsed.layout.view_mode = ParseFileExplorerViewMode(UnquoteString(raw_val));
            } else if (key == "sort_by") {
                parsed.layout.sort_by = shell_view::ParseShellSortField(UnquoteString(raw_val));
            } else if (key == "sort_ascending") {
                (void)TryParseBool(raw_val, parsed.layout.sort_ascending);
            }
        } else if (current_section == "columns") {
            if (key == "col_name_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.col_name_width_dip);
            } else if (key == "col_location_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.col_location_width_dip);
            } else if (key == "col_date_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.col_date_width_dip);
            } else if (key == "col_type_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.col_type_width_dip);
            } else if (key == "col_size_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.col_size_width_dip);
            } else if (key == "recycle_orig_loc_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.recycle_orig_loc_width_dip);
            } else if (key == "recycle_date_del_width_dip") {
                (void)TryParseFloat(raw_val, parsed.columns.recycle_date_del_width_dip);
            }
        } else if (current_section == "folder_sorts" && has_pending_folder_sort) {
            if (key == "path") {
                pending_folder_sort.normalized_path =
                    DirectoryEnumerator::NormalizeDirectoryPath(
                        Utf8ToWide(UnescapeTomlBasicString(raw_val)));
            } else if (key == "sort_by") {
                pending_folder_sort.sort_by =
                    shell_view::ParseShellSortField(UnquoteString(raw_val));
            } else if (key == "sort_ascending") {
                (void)TryParseBool(raw_val, pending_folder_sort.sort_ascending);
            }
        } else if (current_section == "cloud_nav_overrides" && has_pending_cloud_nav) {
            if (key == "path") {
                pending_cloud_nav.normalized_path =
                    DirectoryEnumerator::NormalizeDirectoryPath(
                        Utf8ToWide(UnescapeTomlBasicString(raw_val)));
            } else if (key == "visible") {
                (void)TryParseBool(raw_val, pending_cloud_nav.visible);
            }
        } else if (current_section == "this_pc_drive_overrides" && has_pending_this_pc_drive) {
            if (key == "path") {
                pending_this_pc_drive.normalized_path =
                    DirectoryEnumerator::NormalizeDirectoryPath(
                        Utf8ToWide(UnescapeTomlBasicString(raw_val)));
            } else if (key == "visible") {
                (void)TryParseBool(raw_val, pending_this_pc_drive.visible);
            }
        } else if (current_section == "this_pc_namespace_overrides" && has_pending_this_pc_ns) {
            if (key == "clsid") {
                pending_this_pc_ns.clsid =
                    shell_view::ThisPcNamespaceManager::CanonicalizeClsid(
                        Utf8ToWide(UnescapeTomlBasicString(raw_val)));
            } else if (key == "visible") {
                (void)TryParseBool(raw_val, pending_this_pc_ns.visible);
            }
        }
    }
    flush_pending_folder_sort();
    flush_pending_cloud_nav();
    flush_pending_this_pc_drive();
    flush_pending_this_pc_ns();

    parsed.window.width_dip = std::clamp(parsed.window.width_dip, 560.0f, 7680.0f);
    parsed.window.height_dip = std::clamp(parsed.window.height_dip, 360.0f, 4320.0f);
    parsed.layout.nav_sidebar_width_dip = std::clamp(
        parsed.layout.nav_sidebar_width_dip,
        FileManagerLayoutState::kMinNavSidebarWidthDip,
        FileManagerLayoutState::kMaxNavSidebarWidthDip);
    parsed.layout.preview_pane_width_dip = std::clamp(
        parsed.layout.preview_pane_width_dip,
        FileManagerLayoutState::kMinPreviewPaneWidthDip,
        FileManagerLayoutState::kMaxPreviewPaneWidthDip);
    parsed.columns.ClampAll();

    out_state = parsed;
    return true;
}

} // namespace liteshell::modules::file_manager
