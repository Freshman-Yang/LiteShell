#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "os/window/ShellHooks.h"
#include "ui/controls/MessageDialogWindow.h"

#include <shlobj.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <wrl/client.h>

namespace liteshell::shell_view {

namespace {

[[nodiscard]] std::wstring ToLowerAscii(std::wstring_view str) {
    std::wstring out(str);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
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

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCase(str.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool IsVirtualFolderNavigationPath(std::wstring_view path) noexcept {
    if (StartsWithIgnoreCase(path, L"shell:AppsFolder")) {
        return false; // AppsFolder launches UWP/packaged apps rather than opening a folder view
    }
    return StartsWithIgnoreCase(path, L"shell:") ||
           path.starts_with(L"::{") ||
           IsUncHostRootPath(path);
}

[[nodiscard]] bool IsExecutableExtension(std::wstring_view lower_ext) noexcept {
    return lower_ext == L".exe" || lower_ext == L".bat" || lower_ext == L".cmd" ||
           lower_ext == L".msi" || lower_ext == L".com" || lower_ext == L".msc";
}

[[nodiscard]] bool IsMissingFileWin32Error(DWORD err) noexcept {
    return err == ERROR_FILE_NOT_FOUND ||
           err == ERROR_PATH_NOT_FOUND;
}

[[nodiscard]] bool IsLocalDriveRootReady(std::wstring_view path) noexcept {
    if (path.size() < 3 || std::iswalpha(path[0]) == 0 ||
        path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
        return false;
    }
    const wchar_t drive_root[4] = {path[0], L':', L'\\', L'\0'};
    const UINT drive_type = ::GetDriveTypeW(drive_root);
    if (drive_type == DRIVE_UNKNOWN ||
        drive_type == DRIVE_NO_ROOT_DIR ||
        drive_type == DRIVE_REMOTE) {
        return false;
    }
    return ::GetFileAttributesW(drive_root) != INVALID_FILE_ATTRIBUTES;
}

[[nodiscard]] bool IsPathInsideRecycleBin(std::wstring_view path) noexcept {
    for (size_t i = 0; i + 13 <= path.size(); ++i) {
        if ((path[i] == L'\\' || path[i] == L'/') &&
            EqualsIgnoreCase(path.substr(i + 1, 12), L"$RECYCLE.BIN") &&
            (i + 13 == path.size() || path[i + 13] == L'\\' || path[i + 13] == L'/')) {
            return true;
        }
    }
    return false;
}

// Secondary verification via IShellLinkW (SLR_NO_UI | SLR_NOSEARCH | SLR_NOTRACK | SLR_NOUPDATE)
// to handle shortcuts whose LinkInfo is stale but whose RelativePath / IDList still resolves to
// a valid existing target (e.g. when both shortcut and target were moved together into a subfolder).
[[nodiscard]] bool TryResolveWorkingShortcutTarget(
    const std::wstring& lnk_path,
    std::wstring& out_expanded,
    DWORD& out_attrs) noexcept {
    out_expanded.clear();
    out_attrs = INVALID_FILE_ATTRIBUTES;

    const HRESULT hr_co = ::CoInitializeEx(
        nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool need_uninit = (hr_co == S_OK || hr_co == S_FALSE);
    struct ScopedCoUninit {
        bool active = false;
        ~ScopedCoUninit() noexcept {
            if (active) {
                ::CoUninitialize();
            }
        }
    } co_guard{need_uninit};

    Microsoft::WRL::ComPtr<IShellLinkW> shell_link;
    if (FAILED(::CoCreateInstance(
            CLSID_ShellLink,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&shell_link))) ||
        !shell_link) {
        return false;
    }

    Microsoft::WRL::ComPtr<IPersistFile> persist_file;
    if (FAILED(shell_link.As(&persist_file)) || !persist_file) {
        return false;
    }

    if (FAILED(persist_file->Load(lnk_path.c_str(), STGM_READ))) {
        return false;
    }

    (void)shell_link->Resolve(
        nullptr,
        SLR_NO_UI | SLR_NOUPDATE | SLR_NOSEARCH | SLR_NOTRACK);

    wchar_t resolved_buf[MAX_PATH * 4]{};
    if (shell_link->GetPath(
            resolved_buf,
            static_cast<int>(std::size(resolved_buf)),
            nullptr,
            0) != S_OK ||
        resolved_buf[0] == L'\0') {
        return false;
    }

    const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(resolved_buf);
    if (expanded.empty() || IsPathInsideRecycleBin(expanded)) {
        return false;
    }

    const std::wstring ext_resolved = FileSystemUtils::ToExtendedLengthPath(expanded);
    const DWORD attrs = ::GetFileAttributesW(ext_resolved.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        out_expanded = expanded;
        out_attrs = attrs;
        return true;
    }
    const DWORD err = ::GetLastError();
    return !IsMissingFileWin32Error(err);
}

constexpr wchar_t kNewStartPanelRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel";
constexpr wchar_t kClassicStartMenuRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\ClassicStartMenu";
constexpr wchar_t kRegValThisPc[] = L"{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
constexpr wchar_t kRegValRecycleBin[] = L"{645FF040-5081-101B-9F08-00AA002F954E}";
constexpr wchar_t kRegValControlPanel[] = L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}";
constexpr wchar_t kRegValUserFolder[] = L"{59031a47-3f72-44a7-89c5-5595fe6b30ee}";
constexpr wchar_t kRegValNetwork[] = L"{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}";

[[nodiscard]] std::optional<DWORD> QueryNewStartPanelIconValue(const wchar_t* clsid) noexcept {
    DWORD val = 0;
    DWORD cb = sizeof(val);
    const LSTATUS status = ::RegGetValueW(
        HKEY_CURRENT_USER,
        kNewStartPanelRegSubKey,
        clsid,
        RRF_RT_REG_DWORD,
        nullptr,
        &val,
        &cb);
    if (status == ERROR_SUCCESS && cb == sizeof(DWORD)) {
        return val;
    }
    return std::nullopt;
}

void WriteNewStartPanelIconValue(const wchar_t* clsid, bool show_icon) noexcept {
    const DWORD val = show_icon ? 0u : 1u;
    constexpr const wchar_t* kSubKeys[] = {
        kNewStartPanelRegSubKey,
        kClassicStartMenuRegSubKey,
    };
    for (const wchar_t* sub_key : kSubKeys) {
        HKEY hkey = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                sub_key,
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE,
                nullptr,
                &hkey,
                nullptr) == ERROR_SUCCESS &&
            hkey != nullptr) {
            (void)::RegSetValueExW(
                hkey,
                clsid,
                0,
                REG_DWORD,
                reinterpret_cast<const BYTE*>(&val),
                sizeof(val));
            ::RegCloseKey(hkey);
        }
    }
}

[[nodiscard]] std::wstring ExtractExtensionLower(std::wstring_view file_name) {
    const size_t dot_pos = file_name.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0) {
        return {};
    }
    return ToLowerAscii(file_name.substr(dot_pos));
}

struct TypeDescriptionCache {
    std::shared_mutex mutex;
    Language cached_lang = Language::ZhCN;
    std::unordered_map<std::wstring, std::wstring> ext_to_type;
};

[[nodiscard]] TypeDescriptionCache& GetTypeDescriptionCache() {
    static TypeDescriptionCache cache;
    return cache;
}

[[nodiscard]] std::wstring QueryFileTypeDescription(
    std::wstring_view extension_lower,
    bool is_directory) {
    const Language cur_lang = I18n::GetLanguage();
    if (is_directory) {
        return std::wstring(TrZhEn(L"文件夹", L"File folder"));
    }
    if (extension_lower == L".lnk") {
        return std::wstring(TrZhEn(L"快捷方式", L"Shortcut"));
    }
    if (extension_lower == L".url") {
        return std::wstring(TrZhEn(L"Internet 快捷方式", L"Internet Shortcut"));
    }
    if (extension_lower.empty()) {
        return std::wstring(TrZhEn(L"文件", L"File"));
    }

    auto& cache = GetTypeDescriptionCache();
    const std::wstring key(extension_lower);
    {
        std::shared_lock read_lock(cache.mutex);
        if (cache.cached_lang == cur_lang) {
            const auto it = cache.ext_to_type.find(key);
            if (it != cache.ext_to_type.end()) {
                return it->second;
            }
        }
    }

    std::wstring resolved;
    SHFILEINFOW sfi{};
    const std::wstring dummy_name = L"item" + key;
    if (::SHGetFileInfoW(
            dummy_name.c_str(),
            FILE_ATTRIBUTE_NORMAL,
            &sfi,
            sizeof(sfi),
            SHGFI_TYPENAME | SHGFI_USEFILEATTRIBUTES) != 0 &&
        sfi.szTypeName[0] != L'\0') {
        resolved = sfi.szTypeName;
    } else {
        resolved.assign(extension_lower.substr(1));
        for (wchar_t& ch : resolved) {
            if (ch >= L'a' && ch <= L'z') {
                ch = static_cast<wchar_t>(ch - L'a' + L'A');
            }
        }
        resolved += (cur_lang == Language::EnUS) ? L" File" : ZhUiC(L" 文件");
    }

    {
        std::unique_lock write_lock(cache.mutex);
        if (cache.cached_lang != cur_lang) {
            cache.ext_to_type.clear();
            cache.cached_lang = cur_lang;
        }
        if (cache.ext_to_type.size() < 2048) {
            cache.ext_to_type[key] = resolved;
        }
    }
    return resolved;
}

void PublishNavigateEvent(
    core::EventBus* event_bus,
    std::wstring folder_or_virtual_path,
    bool force_new_window) {
    if (event_bus == nullptr || folder_or_virtual_path.empty()) {
        return;
    }
    events::RequestNavigateAndSelectEvent nav{};
    nav.folderOrVirtualPath = std::move(folder_or_virtual_path);
    nav.forceNewWindow = force_new_window;
    nav.openInNewTab = true;
    POINT cursor_pt{};
    if (::GetCursorPos(&cursor_pt) != FALSE) {
        nav.preferredMonitor = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
    }
    if (event_bus->IsMainThread()) {
        event_bus->Publish(nav);
    } else {
        event_bus->PostToMainThread(std::move(nav));
    }
}

[[nodiscard]] int VirtualNodeSortOrder(ShellItemKind kind) noexcept {
    switch (kind) {
        case ShellItemKind::VirtualThisPc:
            return 0;
        case ShellItemKind::VirtualUserFolder:
            return 1;
        case ShellItemKind::VirtualNetwork:
            return 2;
        case ShellItemKind::VirtualRecycleBin:
            return 3;
        case ShellItemKind::VirtualControlPanel:
            return 4;
        default:
            return 100;
    }
}

} // namespace

DesktopNamespaceModel::DesktopNamespaceModel() = default;

DesktopNamespaceModel::~DesktopNamespaceModel() {
    Shutdown();
}

bool DesktopNamespaceModel::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    bool start_directory_watchers) {
    if (initialized_.load(std::memory_order_acquire)) {
        return true;
    }

    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    async_lifetime_ = std::make_shared<AsyncLifetime>();

    ResolveDesktopDirectories();
    RefreshRecycleBinState(false);
    RefreshNow(false);

    if (event_bus_ != nullptr) {
        view_options_sub_ = event_bus_->SubscribeScoped<events::ShellViewOptionsChangedEvent>(
            [this](const events::ShellViewOptionsChangedEvent&) {
                RequestRefreshAsync();
            });

        config_reload_sub_ = event_bus_->SubscribeScoped<events::ConfigReloadedEvent>(
            [this](const events::ConfigReloadedEvent& ev) {
                if (HasReloadDomain(ev.domainMask, ConfigReloadDomain::Config)) {
                    RequestRefreshAsync();
                }
            });

        recycle_bin_sub_ = event_bus_->SubscribeScoped<events::RecycleBinStateChangedEvent>(
            [this](const events::RecycleBinStateChangedEvent& ev) {
                recycle_bin_empty_.store(ev.isEmpty, std::memory_order_release);
                recycle_bin_count_.store(ev.itemCount, std::memory_order_release);
                std::unique_lock lock(items_mutex_);
                for (auto& item : items_) {
                    if (item.kind == ShellItemKind::VirtualRecycleBin) {
                        item.is_recycle_bin_empty = ev.isEmpty;
                    }
                }
            });
    }

    if (start_directory_watchers) {
        StartWatchers();
    }

    initialized_.store(true, std::memory_order_release);
    return true;
}

void DesktopNamespaceModel::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
    }
    file_op_engine_ = nullptr;
    StopWatchers();

    view_options_sub_.Reset();
    config_reload_sub_.Reset();
    recycle_bin_sub_.Reset();

    {
        std::unique_lock sync_lock(virtual_icon_sync_mutex_);
        virtual_icon_sync_initialized_ = false;
    }

    std::unique_lock lock(items_mutex_);
    items_.clear();
}

void DesktopNamespaceModel::SetDesktopDirectoryOverrides(
    std::filesystem::path personal_desktop,
    std::filesystem::path public_desktop,
    std::filesystem::path user_profile) {
    personal_desktop_path_ = std::move(personal_desktop);
    public_desktop_path_ = std::move(public_desktop);
    user_profile_path_ = std::move(user_profile);
    has_directory_overrides_ = true;
}

void DesktopNamespaceModel::ResolveDesktopDirectories() {
    if (has_directory_overrides_) {
        return;
    }

    PWSTR path_ptr = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &path_ptr)) &&
        path_ptr != nullptr) {
        personal_desktop_path_ = path_ptr;
        ::CoTaskMemFree(path_ptr);
        path_ptr = nullptr;
    }

    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_PublicDesktop, KF_FLAG_DEFAULT, nullptr, &path_ptr)) &&
        path_ptr != nullptr) {
        public_desktop_path_ = path_ptr;
        ::CoTaskMemFree(path_ptr);
        path_ptr = nullptr;
    }

    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DEFAULT, nullptr, &path_ptr)) &&
        path_ptr != nullptr) {
        user_profile_path_ = path_ptr;
        ::CoTaskMemFree(path_ptr);
        path_ptr = nullptr;
    }
}

std::filesystem::path DesktopNamespaceModel::GetPersonalDesktopPath() const {
    return personal_desktop_path_;
}

std::filesystem::path DesktopNamespaceModel::GetPublicDesktopPath() const {
    return public_desktop_path_;
}

std::filesystem::path DesktopNamespaceModel::GetUserProfilePath() const {
    return user_profile_path_;
}

bool DesktopNamespaceModel::IsDesktopFolderPath(std::wstring_view folder_path) const {
    if (folder_path.empty()) {
        return false;
    }
    if (EqualsIgnoreCase(folder_path, kVirtualPathDesktop) ||
        EqualsIgnoreCase(folder_path, L"Desktop") ||
        EqualsIgnoreCase(folder_path, L"桌面")) {
        return true;
    }
    const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(folder_path);
    const uint64_t target_hash = HashNormalizedPathFnv1a64(stripped);
    if (!personal_desktop_path_.empty() &&
        target_hash == HashNormalizedPathFnv1a64(personal_desktop_path_.wstring())) {
        return true;
    }
    if (!public_desktop_path_.empty() &&
        target_hash == HashNormalizedPathFnv1a64(public_desktop_path_.wstring())) {
        return true;
    }
    return false;
}

bool DesktopNamespaceModel::IsPathUnderPublicDesktop(std::wstring_view item_path) const {
    if (public_desktop_path_.empty() || item_path.empty()) {
        return false;
    }
    const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(item_path);
    const std::wstring pub_str = public_desktop_path_.wstring();
    if (stripped.size() < pub_str.size()) {
        return false;
    }
    if (!EqualsIgnoreCase(std::wstring_view(stripped).substr(0, pub_str.size()), pub_str)) {
        return false;
    }
    return stripped.size() == pub_str.size() ||
           stripped[pub_str.size()] == L'\\' ||
           stripped[pub_str.size()] == L'/';
}

std::vector<ShellNamespaceItem> DesktopNamespaceModel::GetItemsSnapshot() const {
    std::shared_lock lock(items_mutex_);
    return items_;
}

std::vector<ShellNamespaceItem> DesktopNamespaceModel::GetVirtualItemsSnapshot() const {
    std::shared_lock lock(items_mutex_);
    std::vector<ShellNamespaceItem> virtuals;
    virtuals.reserve(8);
    for (const auto& item : items_) {
        if (!item.is_virtual_node) {
            break; // Virtual nodes are always sorted first
        }
        virtuals.push_back(item);
    }
    return virtuals;
}

std::vector<ShellNamespaceItem> DesktopNamespaceModel::GetSortedItems(
    ShellSortField sort_field,
    bool ascending) const {
    std::vector<ShellNamespaceItem> copy;
    bool already_sorted = false;
    {
        std::shared_lock lock(items_mutex_);
        copy = items_;
        already_sorted = (items_sort_field_ == sort_field && items_sort_ascending_ == ascending);
    }
    if (!already_sorted) {
        SortItemsInPlace(copy, sort_field, ascending);
    }
    return copy;
}

std::optional<ShellNamespaceItem> DesktopNamespaceModel::FindItemByPath(
    std::wstring_view path) const {
    const uint64_t target_hash = HashNormalizedPathFnv1a64(
        FileSystemUtils::StripExtendedLengthPrefix(path));
    return FindItemByHash(target_hash);
}

std::optional<ShellNamespaceItem> DesktopNamespaceModel::FindItemByHash(uint64_t id_hash) const {
    std::shared_lock lock(items_mutex_);
    if (auto it = item_index_by_hash_.find(id_hash);
        it != item_index_by_hash_.end() && it->second < items_.size()) {
        return items_[it->second];
    }
    return std::nullopt;
}

void DesktopNamespaceModel::RefreshNow(bool broadcast_event) {
    RefreshRecycleBinState(false);
    ShellSortField scanned_sort_field = ShellSortField::Name;
    bool scanned_sort_ascending = true;
    if (config_center_ != nullptr) {
        const auto desktop_cfg = config_center_->GetConfig().desktop;
        scanned_sort_field = ParseShellSortField(desktop_cfg.default_sort_by);
        scanned_sort_ascending = desktop_cfg.default_sort_ascending;
    }
    std::vector<ShellNamespaceItem> scanned = ScanAllItemsSnapshot();
    std::unordered_map<uint64_t, size_t> new_index;
    new_index.reserve(scanned.size());
    for (size_t i = 0; i < scanned.size(); ++i) {
        new_index.emplace(scanned[i].id_hash, i);
    }
    {
        std::unique_lock lock(items_mutex_);
        items_ = std::move(scanned);
        item_index_by_hash_ = std::move(new_index);
        items_sort_field_ = scanned_sort_field;
        items_sort_ascending_ = scanned_sort_ascending;
    }

    if (broadcast_event && event_bus_ != nullptr) {
        events::DesktopNamespaceChangedEvent ev{};
        ev.kind = events::DesktopChangeKind::FullRefresh;
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(ev);
        } else {
            event_bus_->PostToMainThread(std::move(ev));
        }
    }
}

void DesktopNamespaceModel::RequestRefreshAsync() {
    auto lifetime = async_lifetime_;
    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta([this, lifetime]() {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            RefreshRecycleBinState(false);
            RefreshNow(true);
        });
    } else {
        RefreshRecycleBinState(false);
        RefreshNow(true);
    }
}

void DesktopNamespaceModel::RefreshRecycleBinState(bool force_broadcast) {
    SHQUERYRBINFO rb_info{};
    rb_info.cbSize = sizeof(rb_info);
    uint64_t count = 0;
    int64_t total_size = 0;
    bool queried_ok = false;

    if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb_info))) {
        count = static_cast<uint64_t>(rb_info.i64NumItems > 0 ? rb_info.i64NumItems : 0);
        total_size = rb_info.i64Size;
        queried_ok = true;
    } else {
        // Fallback: query each fixed logical drive individually so one locked/inaccessible
        // volume cannot force the Recycle Bin to report empty.
        const DWORD drive_mask = ::GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if ((drive_mask & (1u << i)) == 0) {
                continue;
            }
            wchar_t root[4] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
            if (::GetDriveTypeW(root) != DRIVE_FIXED) {
                continue;
            }
            SHQUERYRBINFO drv_info{};
            drv_info.cbSize = sizeof(drv_info);
            if (SUCCEEDED(::SHQueryRecycleBinW(root, &drv_info))) {
                queried_ok = true;
                if (drv_info.i64NumItems > 0) {
                    count += static_cast<uint64_t>(drv_info.i64NumItems);
                }
                if (drv_info.i64Size > 0) {
                    total_size += drv_info.i64Size;
                }
            }
        }
    }

    const bool is_empty = queried_ok ? (count == 0 && total_size <= 0) : true;

    const bool prev_empty = recycle_bin_empty_.exchange(is_empty, std::memory_order_acq_rel);
    const uint64_t prev_count = recycle_bin_count_.exchange(count, std::memory_order_acq_rel);

    {
        std::unique_lock lock(items_mutex_);
        for (auto& item : items_) {
            if (item.kind == ShellItemKind::VirtualRecycleBin) {
                item.is_recycle_bin_empty = is_empty;
            }
        }
    }

    if ((force_broadcast || prev_empty != is_empty || prev_count != count) && event_bus_ != nullptr) {
        events::RecycleBinStateChangedEvent ev{};
        ev.isEmpty = is_empty;
        ev.itemCount = count;
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(ev);
        } else {
            event_bus_->PostToMainThread(std::move(ev));
        }
    }
}

bool DesktopNamespaceModel::RefreshVirtualIconConfig() {
    DesktopConfig desktop_cfg{};
    if (config_center_ != nullptr) {
        desktop_cfg = config_center_->GetConfig().desktop;
    }

    if (config_center_ == nullptr || has_directory_overrides_) {
        const bool prev_pc = show_this_pc_.exchange(desktop_cfg.show_this_pc, std::memory_order_acq_rel);
        const bool prev_rb = show_recycle_bin_.exchange(desktop_cfg.show_recycle_bin, std::memory_order_acq_rel);
        const bool prev_cp = show_control_panel_.exchange(desktop_cfg.show_control_panel, std::memory_order_acq_rel);
        const bool prev_uf = show_user_folder_.exchange(desktop_cfg.show_user_folder, std::memory_order_acq_rel);
        const bool prev_net = show_network_.exchange(desktop_cfg.show_network, std::memory_order_acq_rel);
        return (prev_pc != desktop_cfg.show_this_pc) ||
               (prev_rb != desktop_cfg.show_recycle_bin) ||
               (prev_cp != desktop_cfg.show_control_panel) ||
               (prev_uf != desktop_cfg.show_user_folder) ||
               (prev_net != desktop_cfg.show_network);
    }

    bool any_changed = false;
    bool need_persist_config = false;

    {
        std::unique_lock sync_lock(virtual_icon_sync_mutex_);

        auto sync_one = [&](const wchar_t* clsid,
                            bool cfg_show,
                            bool& last_cfg_show,
                            std::optional<DWORD>& last_reg_val,
                            std::atomic<bool>& state_atom,
                            bool& out_effective_show) {
            const std::optional<DWORD> cur_reg = QueryNewStartPanelIconValue(clsid);
            bool effective = state_atom.load(std::memory_order_acquire);

            if (!virtual_icon_sync_initialized_) {
                // Initial load: adopt config.toml (which inherits Windows' HideDesktopIcons on first deploy),
                // and only write NewStartPanel if Windows' effective visibility actually differs.
                effective = cfg_show;
                const DWORD desired_reg = effective ? 0u : 1u;
                const DWORD win_default_reg =
                    (::_wcsicmp(clsid, kRegValRecycleBin) == 0) ? 0u : 1u;
                const DWORD effective_cur_reg = cur_reg.value_or(win_default_reg);
                if (effective_cur_reg != desired_reg) {
                    WriteNewStartPanelIconValue(clsid, effective);
                    last_reg_val = desired_reg;
                } else {
                    last_reg_val = cur_reg;
                }
                last_cfg_show = effective;
            } else {
                const bool cfg_changed = (cfg_show != last_cfg_show);
                const bool reg_changed = (cur_reg != last_reg_val && cur_reg.has_value());
                const bool reg_deleted = (!cur_reg.has_value() && last_reg_val.has_value());

                if (cfg_changed) {
                    effective = cfg_show;
                    const DWORD desired_reg = effective ? 0u : 1u;
                    if (!cur_reg.has_value() || *cur_reg != desired_reg) {
                        WriteNewStartPanelIconValue(clsid, effective);
                    }
                    last_cfg_show = effective;
                    last_reg_val = desired_reg;
                } else if (reg_changed) {
                    effective = (*cur_reg == 0u);
                    last_reg_val = *cur_reg;
                    last_cfg_show = effective;
                    if (cfg_show != effective) {
                        need_persist_config = true;
                    }
                } else if (reg_deleted) {
                    effective = false;
                    WriteNewStartPanelIconValue(clsid, false);
                    last_reg_val = 1u;
                    last_cfg_show = false;
                    if (cfg_show != effective) {
                        need_persist_config = true;
                    }
                }
            }

            out_effective_show = effective;
            const bool prev = state_atom.exchange(effective, std::memory_order_acq_rel);
            if (prev != effective) {
                any_changed = true;
            }
        };

        bool eff_pc = false;
        bool eff_rb = false;
        bool eff_cp = false;
        bool eff_uf = false;
        bool eff_net = false;

        sync_one(
            kRegValThisPc,
            desktop_cfg.show_this_pc,
            last_cfg_show_this_pc_,
            last_reg_this_pc_,
            show_this_pc_,
            eff_pc);
        sync_one(
            kRegValRecycleBin,
            desktop_cfg.show_recycle_bin,
            last_cfg_show_recycle_bin_,
            last_reg_recycle_bin_,
            show_recycle_bin_,
            eff_rb);
        sync_one(
            kRegValControlPanel,
            desktop_cfg.show_control_panel,
            last_cfg_show_control_panel_,
            last_reg_control_panel_,
            show_control_panel_,
            eff_cp);
        sync_one(
            kRegValUserFolder,
            desktop_cfg.show_user_folder,
            last_cfg_show_user_folder_,
            last_reg_user_folder_,
            show_user_folder_,
            eff_uf);
        sync_one(
            kRegValNetwork,
            desktop_cfg.show_network,
            last_cfg_show_network_,
            last_reg_network_,
            show_network_,
            eff_net);

        virtual_icon_sync_initialized_ = true;

        if (need_persist_config) {
            AppConfig updated_cfg = config_center_->GetConfig();
            updated_cfg.desktop.show_this_pc = eff_pc;
            updated_cfg.desktop.show_recycle_bin = eff_rb;
            updated_cfg.desktop.show_control_panel = eff_cp;
            updated_cfg.desktop.show_user_folder = eff_uf;
            updated_cfg.desktop.show_network = eff_net;
            (void)config_center_->SaveConfig(updated_cfg);
        }
    }

    return any_changed;
}

void DesktopNamespaceModel::ShowBrokenShortcutDialog(
    const std::wstring& lnk_path,
    const std::wstring& target_path) {
    if (broken_shortcut_dialog_open_) {
        return;
    }

    const std::wstring ext_lnk = FileSystemUtils::ToExtendedLengthPath(lnk_path);
    if (::GetFileAttributesW(ext_lnk.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }

    broken_shortcut_dialog_open_ = true;
    struct ScopedDialogFlagReset {
        bool& flag;
        ~ScopedDialogFlagReset() { flag = false; }
    } dialog_guard{broken_shortcut_dialog_open_};

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = nullptr;
    dlg.tone = ui::MessageDialogTone::Warning;
    dlg.title = is_en
        ? L"Target Not Found"
        : std::wstring(ZhUiC(L"找不到目标项目"));
    dlg.message = is_en
        ? L"The target item for this shortcut has been moved or deleted."
        : std::wstring(ZhUiC(L"该快捷方式指向的项目已移动或删除。"));
    dlg.detail_box = target_path;
    dlg.detail_monospace = true;
    dlg.buttons = {
        {IDYES, is_en ? L"Delete Shortcut" : std::wstring(ZhUiC(L"删除快捷方式")), ui::MessageDialogButtonStyle::Primary},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Secondary},
    };
    dlg.default_button_id = IDYES;
    dlg.cancel_button_id = IDCANCEL;

    const int choice = ui::MessageDialogWindow::ShowModal(dlg).button_id;
    if (choice != IDYES) {
        return;
    }

    if (file_op_engine_ != nullptr) {
        file_op_engine_->DeleteItemsAsync(
            {lnk_path},
            false,
            nullptr,
            nullptr,
            true);
    } else {
        std::wstring double_null = FileSystemUtils::StripExtendedLengthPrefix(lnk_path);
        double_null.push_back(L'\0');
        double_null.push_back(L'\0');
        SHFILEOPSTRUCTW fo{};
        fo.wFunc = FO_DELETE;
        fo.pFrom = double_null.c_str();
        fo.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        (void)::SHFileOperationW(&fo);
    }
}

bool DesktopNamespaceModel::OpenItem(const ShellNamespaceItem& item, bool force_new_window) {
    if (item.kind == ShellItemKind::VirtualControlPanel ||
        IsControlPanelVirtualPath(item.full_path)) {
        LaunchRequest req{};
        req.target = L"control.exe";
        req.kind = LaunchTargetKind::Win32App;
        ProcessLauncher::LaunchAsync(std::move(req));
        return true;
    }

    // 1. Virtual nodes and physical directories are always routed to LiteShell File Manager.
    if (item.is_virtual_node || item.kind == ShellItemKind::Directory) {
        if (event_bus_ == nullptr) {
            return false;
        }
        std::wstring dest =
            (item.kind == ShellItemKind::VirtualUserFolder && !user_profile_path_.empty())
                ? user_profile_path_.wstring()
                : item.full_path;
        PublishNavigateEvent(event_bus_, std::move(dest), force_new_window);
        return true;
    }

    // 2. .lnk shortcut: pure in-memory [MS-SHLLINK] parsing + Internet MOTW remote UNC defense +
    //    async directory probe off the UI thread so sleeping/network targets never freeze UI!
    if (item.kind == ShellItemKind::ShortcutLnk) {
        ParsedBinaryLnk parsed{};
        const bool parsed_ok =
            IconExtractionPipeline::ParseLnkBinaryInMemory(item.full_path, parsed);
        if (parsed_ok &&
            !IconExtractionPipeline::ConfirmOpenInternetRemoteShortcut(item.full_path, parsed)) {
            return false;
        }

        if (parsed_ok && !parsed.aumid.empty() && !parsed.run_as_admin) {
            ProcessLauncher::LaunchUwpByAumidAsync(parsed.aumid, parsed.arguments);
            return true;
        }

        if (parsed_ok && parsed.arguments.empty() && !parsed.run_as_admin &&
            IsVirtualFolderNavigationPath(parsed.target_path)) {
            if (event_bus_ == nullptr) {
                return false;
            }
            std::wstring nav_dest = IsUncHostRootPath(parsed.target_path)
                ? CanonicalizeUncHostRootPath(parsed.target_path)
                : parsed.target_path;
            PublishNavigateEvent(event_bus_, std::move(nav_dest), force_new_window);
            return true;
        }

        // Grant foreground activation rights & arm ShellHooks launch handoff on the UI thread
        // before offloading the target probe & ShellExecute launch to the background worker.
        (void)::AllowSetForegroundWindow(ASFW_ANY);
        const uint64_t launch_token = os::ShellHooks::NotifyUserLaunchStarted();

        auto lifetime = async_lifetime_;
        core::EventBus* bus = event_bus_;
        std::wstring lnk_path = item.full_path;
        auto work = [this, lifetime, bus, launch_token, lnk_path = std::move(lnk_path), parsed = std::move(parsed), parsed_ok, force_new_window]() {
            static constexpr uint32_t kLnkFlagHasDarwinId = 0x00001000u;

            if (parsed_ok && !parsed.target_path.empty()) {
                std::wstring expanded =
                    ProcessLauncher::ExpandEnvStrings(parsed.target_path);
                const bool can_navigate_in_fm =
                    parsed.arguments.empty() && !parsed.run_as_admin;
                const bool is_virtual_target = IsVirtualFolderNavigationPath(expanded);
                if (can_navigate_in_fm && is_virtual_target) {
                    os::ShellHooks::CancelUserLaunch(launch_token);
                    if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                        std::wstring nav_dest = IsUncHostRootPath(expanded)
                            ? CanonicalizeUncHostRootPath(expanded)
                            : expanded;
                        PublishNavigateEvent(bus, std::move(nav_dest), force_new_window);
                    }
                    return;
                }

                const bool is_local_drive_path =
                    expanded.size() >= 3 && std::iswalpha(expanded[0]) != 0 &&
                    expanded[1] == L':' && (expanded[2] == L'\\' || expanded[2] == L'/');
                const bool is_msi_advertised = (parsed.link_flags & kLnkFlagHasDarwinId) != 0;
                const bool is_remote_target =
                    parsed.target_is_remote ||
                    IconExtractionPipeline::AnalyzePathRemoteCharacteristics(expanded).is_remote;
                const bool can_check_broken_local =
                    parsed.aumid.empty() &&
                    is_local_drive_path &&
                    !is_msi_advertised &&
                    !is_remote_target &&
                    !is_virtual_target;

                DWORD attrs = INVALID_FILE_ATTRIBUTES;
                DWORD attr_err = ERROR_SUCCESS;
                if (can_navigate_in_fm || can_check_broken_local) {
                    const std::wstring ext_target =
                        FileSystemUtils::ToExtendedLengthPath(expanded);
                    attrs = ::GetFileAttributesW(ext_target.c_str());
                    attr_err = (attrs == INVALID_FILE_ATTRIBUTES) ? ::GetLastError() : ERROR_SUCCESS;
                }

                if (can_check_broken_local &&
                    attrs == INVALID_FILE_ATTRIBUTES &&
                    IsMissingFileWin32Error(attr_err) &&
                    IsLocalDriveRootReady(expanded)) {
                    std::wstring resolved_expanded;
                    DWORD resolved_attrs = INVALID_FILE_ATTRIBUTES;
                    if (TryResolveWorkingShortcutTarget(
                            lnk_path, resolved_expanded, resolved_attrs)) {
                        if (resolved_attrs != INVALID_FILE_ATTRIBUTES &&
                            !resolved_expanded.empty()) {
                            expanded = std::move(resolved_expanded);
                            attrs = resolved_attrs;
                        }
                    } else {
                        os::ShellHooks::CancelUserLaunch(launch_token);
                        const std::wstring display_target =
                            FileSystemUtils::StripExtendedLengthPrefix(expanded);
                        if (lifetime &&
                            lifetime->alive.load(std::memory_order_acquire) &&
                            bus != nullptr) {
                            if (!bus->IsMainThread()) {
                                bus->PostCallbackToMainThread(
                                    [this, lifetime, lnk_path, display_target]() {
                                        if (lifetime &&
                                            lifetime->alive.load(std::memory_order_acquire) &&
                                            initialized_.load(std::memory_order_acquire)) {
                                            ShowBrokenShortcutDialog(lnk_path, display_target);
                                        }
                                    });
                            } else if (initialized_.load(std::memory_order_acquire)) {
                                ShowBrokenShortcutDialog(lnk_path, display_target);
                            }
                        }
                        return;
                    }
                }

                if (can_navigate_in_fm) {
                    const bool target_is_dir =
                        (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
                    auto is_browsable_zip_target = [&](const std::wstring& p, DWORD a) noexcept -> bool {
                        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY) != 0 || p.size() < 4) {
                            return false;
                        }
                        const size_t n = p.size();
                        if (!(p[n - 4] == L'.' && ::towlower(p[n - 3]) == L'z' &&
                              ::towlower(p[n - 2]) == L'i' && ::towlower(p[n - 1]) == L'p')) {
                            return false;
                        }
                        auto read_hkcu = [](const wchar_t* subkey, const wchar_t* val) -> std::wstring {
                            HKEY k = nullptr;
                            if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_READ, &k) != ERROR_SUCCESS || !k) {
                                return {};
                            }
                            DWORD t = 0, cb = 0;
                            std::wstring out;
                            if (::RegQueryValueExW(k, val, nullptr, &t, nullptr, &cb) == ERROR_SUCCESS &&
                                (t == REG_SZ || t == REG_EXPAND_SZ) && cb >= sizeof(wchar_t) && cb <= 1024) {
                                out.resize(cb / sizeof(wchar_t));
                                if (::RegQueryValueExW(k, val, nullptr, &t, reinterpret_cast<LPBYTE>(out.data()), &cb) == ERROR_SUCCESS) {
                                    while (!out.empty() && out.back() == L'\0') out.pop_back();
                                } else {
                                    out.clear();
                                }
                            }
                            ::RegCloseKey(k);
                            return out;
                        };
                        if (!read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"Program").empty() ||
                            !read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"AppUserModelId").empty()) {
                            return false;
                        }
                        std::wstring pid = read_hkcu(
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoiceLatest\\ProgId", L"ProgId");
                        if (pid.empty()) {
                            pid = read_hkcu(
                                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoice", L"ProgId");
                        }
                        return pid.empty() ||
                               ::_wcsicmp(pid.c_str(), L"CompressedFolder") == 0 ||
                               ::_wcsicmp(pid.c_str(), L"ArchiveFolder") == 0 ||
                               pid.starts_with(L"LiteShell.");
                    };
                    if (target_is_dir || is_browsable_zip_target(expanded, attrs)) {
                        os::ShellHooks::CancelUserLaunch(launch_token);
                        if (lifetime && lifetime->alive.load(std::memory_order_acquire)) {
                            PublishNavigateEvent(
                                bus,
                                FileSystemUtils::StripExtendedLengthPrefix(expanded),
                                force_new_window);
                        }
                        return;
                    }
                }
            }

            LaunchRequest req{};
            req.target = lnk_path;
            req.kind = LaunchTargetKind::Win32App;
            const auto res = ProcessLauncher::LaunchSync(req);
            if (res.IsOk()) {
                if (res.Value().process_id != 0 ||
                    !res.Value().resolved_exe_path.empty() ||
                    !res.Value().aumid.empty()) {
                    os::ShellHooks::UpdateUserLaunchPid(
                        launch_token,
                        res.Value().process_id,
                        res.Value().resolved_exe_path,
                        res.Value().aumid);
                }
            } else {
                os::ShellHooks::CancelUserLaunch(launch_token);
            }
        };

        if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
            thread_pool_->SubmitMta(std::move(work));
        } else {
            std::thread(std::move(work)).detach();
        }
        return true;
    }

    // 3. .url shortcut: parse URL directly in memory without letting url.dll open remote IconFile!
    if (item.kind == ShellItemKind::ShortcutUrl) {
        ParsedUrlShortcut parsed_url{};
        if (IconExtractionPipeline::ParseUrlFileBounded(item.full_path, parsed_url) &&
            !parsed_url.url.empty()) {
            // Guard against MOTW .url pointing to a remote file:// or UNC share
            if (StartsWithIgnoreCase(parsed_url.url, L"file:") ||
                parsed_url.url.starts_with(L"\\\\") ||
                parsed_url.url.starts_with(L"//")) {
                const RemotePathAnalysis remote_info =
                    IconExtractionPipeline::AnalyzePathRemoteCharacteristics(parsed_url.url);
                if (remote_info.is_remote) {
                    ParsedBinaryLnk synth{};
                    synth.target_path = parsed_url.url;
                    synth.target_is_remote = true;
                    if (!IconExtractionPipeline::ConfirmOpenInternetRemoteShortcut(
                            item.full_path, synth)) {
                        return false;
                    }
                }
            }
            ProcessLauncher::OpenUriAsync(std::move(parsed_url.url));
            return true;
        }
    }

    // 4. Browse .zip directly in LiteShell when configured to use built-in/CompressedFolder handling.
    if (event_bus_ != nullptr && item.full_path.size() >= 4) {
        const size_t n = item.full_path.size();
        if (item.full_path[n - 4] == L'.' && ::towlower(item.full_path[n - 3]) == L'z' &&
            ::towlower(item.full_path[n - 2]) == L'i' && ::towlower(item.full_path[n - 1]) == L'p') {
            auto read_hkcu = [](const wchar_t* subkey, const wchar_t* val) -> std::wstring {
                HKEY k = nullptr;
                if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_READ, &k) != ERROR_SUCCESS || !k) {
                    return {};
                }
                DWORD t = 0, cb = 0;
                std::wstring out;
                if (::RegQueryValueExW(k, val, nullptr, &t, nullptr, &cb) == ERROR_SUCCESS &&
                    (t == REG_SZ || t == REG_EXPAND_SZ) && cb >= sizeof(wchar_t) && cb <= 1024) {
                    out.resize(cb / sizeof(wchar_t));
                    if (::RegQueryValueExW(k, val, nullptr, &t, reinterpret_cast<LPBYTE>(out.data()), &cb) == ERROR_SUCCESS) {
                        while (!out.empty() && out.back() == L'\0') out.pop_back();
                    } else {
                        out.clear();
                    }
                }
                ::RegCloseKey(k);
                return out;
            };
            const bool no_override =
                read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"Program").empty() &&
                read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"AppUserModelId").empty();
            if (no_override) {
                std::wstring pid = read_hkcu(
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoiceLatest\\ProgId", L"ProgId");
                if (pid.empty()) {
                    pid = read_hkcu(
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoice", L"ProgId");
                }
                if (pid.empty() ||
                    ::_wcsicmp(pid.c_str(), L"CompressedFolder") == 0 ||
                    ::_wcsicmp(pid.c_str(), L"ArchiveFolder") == 0 ||
                    pid.starts_with(L"LiteShell.")) {
                    PublishNavigateEvent(event_bus_, item.full_path, force_new_window);
                    return true;
                }
            }
        }
    }

    // 5. Ordinary executable / document launched asynchronously via ProcessLauncher.
    LaunchRequest req{};
    req.target = item.full_path;
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
    return true;
}

bool DesktopNamespaceModel::OpenPathOrVirtualNode(
    std::wstring_view path_or_virtual,
    bool force_new_window) {
    if (path_or_virtual.empty()) {
        return false;
    }

    if (auto found = FindItemByPath(path_or_virtual); found.has_value()) {
        return OpenItem(*found, force_new_window);
    }

    if (IsVirtualFolderNavigationPath(path_or_virtual)) {
        if (event_bus_ == nullptr) {
            return false;
        }
        std::wstring nav_dest = IsUncHostRootPath(path_or_virtual)
            ? CanonicalizeUncHostRootPath(path_or_virtual)
            : std::wstring(path_or_virtual);
        PublishNavigateEvent(event_bus_, std::move(nav_dest), force_new_window);
        return true;
    }

    const std::wstring ext_lower = ExtractExtensionLower(path_or_virtual);
    if (ext_lower == L".lnk") {
        ShellNamespaceItem synth{};
        synth.kind = ShellItemKind::ShortcutLnk;
        synth.full_path = std::wstring(path_or_virtual);
        synth.is_shortcut = true;
        return OpenItem(synth, force_new_window);
    }
    if (ext_lower == L".url") {
        ShellNamespaceItem synth{};
        synth.kind = ShellItemKind::ShortcutUrl;
        synth.full_path = std::wstring(path_or_virtual);
        synth.is_shortcut = true;
        return OpenItem(synth, force_new_window);
    }

    // Grant foreground activation rights & arm ShellHooks launch handoff on the UI thread
    // before offloading the filesystem probe & ShellExecute launch to the background worker.
    (void)::AllowSetForegroundWindow(ASFW_ANY);
    const uint64_t launch_token = os::ShellHooks::NotifyUserLaunchStarted();

    // Offload filesystem attribute probe & launch so UI thread never blocks on slow/remote drives.
    auto lifetime = async_lifetime_;
    core::EventBus* bus = event_bus_;
    std::wstring raw_target(path_or_virtual);
    auto work = [lifetime, bus, launch_token, target = std::move(raw_target), force_new_window]() {
        const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(target);
        const DWORD attrs = ::GetFileAttributesW(ext_path.c_str());
        bool open_in_fm = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
        if (!open_in_fm && attrs != INVALID_FILE_ATTRIBUTES && target.size() >= 4) {
            const size_t n = target.size();
            if (target[n - 4] == L'.' && ::towlower(target[n - 3]) == L'z' &&
                ::towlower(target[n - 2]) == L'i' && ::towlower(target[n - 1]) == L'p') {
                auto read_hkcu = [](const wchar_t* subkey, const wchar_t* val) -> std::wstring {
                    HKEY k = nullptr;
                    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_READ, &k) != ERROR_SUCCESS || !k) {
                        return {};
                    }
                    DWORD t = 0, cb = 0;
                    std::wstring out;
                    if (::RegQueryValueExW(k, val, nullptr, &t, nullptr, &cb) == ERROR_SUCCESS &&
                        (t == REG_SZ || t == REG_EXPAND_SZ) && cb >= sizeof(wchar_t) && cb <= 1024) {
                        out.resize(cb / sizeof(wchar_t));
                        if (::RegQueryValueExW(k, val, nullptr, &t, reinterpret_cast<LPBYTE>(out.data()), &cb) == ERROR_SUCCESS) {
                            while (!out.empty() && out.back() == L'\0') out.pop_back();
                        } else {
                            out.clear();
                        }
                    }
                    ::RegCloseKey(k);
                    return out;
                };
                if (read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"Program").empty() &&
                    read_hkcu(L"Software\\LiteShell\\FileAssociations\\.zip", L"AppUserModelId").empty()) {
                    std::wstring pid = read_hkcu(
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoiceLatest\\ProgId", L"ProgId");
                    if (pid.empty()) {
                        pid = read_hkcu(
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoice", L"ProgId");
                    }
                    if (pid.empty() ||
                        ::_wcsicmp(pid.c_str(), L"CompressedFolder") == 0 ||
                        ::_wcsicmp(pid.c_str(), L"ArchiveFolder") == 0 ||
                        pid.starts_with(L"LiteShell.")) {
                        open_in_fm = true;
                    }
                }
            }
        }
        if (open_in_fm) {
            os::ShellHooks::CancelUserLaunch(launch_token);
            if (lifetime && lifetime->alive.load(std::memory_order_acquire) && bus != nullptr) {
                PublishNavigateEvent(
                    bus,
                    FileSystemUtils::StripExtendedLengthPrefix(target),
                    force_new_window);
            }
            return;
        }

        LaunchRequest req{};
        req.target = target;
        const auto res = ProcessLauncher::LaunchSync(req);
        if (res.IsOk()) {
            if (res.Value().process_id != 0 ||
                !res.Value().resolved_exe_path.empty() ||
                !res.Value().aumid.empty()) {
                os::ShellHooks::UpdateUserLaunchPid(
                    launch_token,
                    res.Value().process_id,
                    res.Value().resolved_exe_path,
                    res.Value().aumid);
            }
        } else {
            os::ShellHooks::CancelUserLaunch(launch_token);
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(work));
    } else {
        std::thread(std::move(work)).detach();
    }
    return true;
}

bool DesktopNamespaceModel::IsNeverShowExtension(std::wstring_view extension_with_dot) noexcept {
    return EqualsIgnoreCase(extension_with_dot, L".lnk") ||
           EqualsIgnoreCase(extension_with_dot, L".url") ||
           EqualsIgnoreCase(extension_with_dot, L".pif") ||
           EqualsIgnoreCase(extension_with_dot, L".scf") ||
           EqualsIgnoreCase(extension_with_dot, L".library-ms");
}

bool DesktopNamespaceModel::IsSuperHiddenFile(
    std::wstring_view file_name,
    uint32_t file_attributes) noexcept {
    constexpr uint32_t kSuperHiddenMask = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
    if (file_attributes != INVALID_FILE_ATTRIBUTES &&
        (file_attributes & kSuperHiddenMask) == kSuperHiddenMask) {
        return true;
    }

    const size_t sep_pos = file_name.find_last_of(L"\\/");
    if (sep_pos != std::wstring_view::npos) {
        file_name.remove_prefix(sep_pos + 1);
    }

    return EqualsIgnoreCase(file_name, L"desktop.ini") ||
           EqualsIgnoreCase(file_name, L"thumbs.db") ||
           EqualsIgnoreCase(file_name, L"ehthumbs.db") ||
           EqualsIgnoreCase(file_name, L"ehthumbs_vista.db") ||
           EqualsIgnoreCase(file_name, L"$RECYCLE.BIN") ||
           EqualsIgnoreCase(file_name, L"System Volume Information");
}

std::wstring DesktopNamespaceModel::ComputeDisplayName(
    std::wstring_view raw_file_name,
    bool is_directory,
    bool show_file_extensions) {
    if (is_directory || raw_file_name.empty()) {
        return std::wstring(raw_file_name);
    }

    const size_t dot_pos = raw_file_name.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0) {
        return std::wstring(raw_file_name);
    }

    const std::wstring_view ext = raw_file_name.substr(dot_pos);
    if (IsNeverShowExtension(ext) || !show_file_extensions) {
        return std::wstring(raw_file_name.substr(0, dot_pos));
    }
    return std::wstring(raw_file_name);
}

void DesktopNamespaceModel::SortItemsInPlace(
    std::vector<ShellNamespaceItem>& items,
    ShellSortField sort_field,
    bool ascending) {
    if (items.size() <= 1u) {
        return;
    }
    // Sort lightweight index array instead of repeatedly moving 6-wstring ShellNamespaceItem structs.
    std::vector<size_t> indices(items.size());
    for (size_t i = 0; i < indices.size(); ++i) {
        indices[i] = i;
    }
    std::sort(indices.begin(), indices.end(), [&](size_t ia, size_t ib) {
        const ShellNamespaceItem& a = items[ia];
        const ShellNamespaceItem& b = items[ib];
        // 1. Virtual nodes always stay at the top in canonical order
        if (a.is_virtual_node != b.is_virtual_node) {
            return a.is_virtual_node;
        }
        if (a.is_virtual_node && b.is_virtual_node) {
            return VirtualNodeSortOrder(a.kind) < VirtualNodeSortOrder(b.kind);
        }

        // 2. Directories before ordinary files
        const bool a_is_dir = (a.kind == ShellItemKind::Directory);
        const bool b_is_dir = (b.kind == ShellItemKind::Directory);
        if (a_is_dir != b_is_dir) {
            return ascending ? a_is_dir : b_is_dir;
        }

        int cmp = 0;
        switch (sort_field) {
            case ShellSortField::Size:
                if (a.file_size != b.file_size) {
                    cmp = (a.file_size < b.file_size) ? -1 : 1;
                }
                break;
            case ShellSortField::ItemType:
                cmp = ::StrCmpLogicalW(a.type_description.c_str(), b.type_description.c_str());
                break;
            case ShellSortField::DateModified:
            case ShellSortField::DateAdded:
                if (a.last_write_time_100ns != b.last_write_time_100ns) {
                    cmp = (a.last_write_time_100ns < b.last_write_time_100ns) ? -1 : 1;
                }
                break;
            case ShellSortField::CloudStatus:
            case ShellSortField::Name:
            default:
                break;
        }

        if (cmp == 0) {
            cmp = ::StrCmpLogicalW(a.display_name.c_str(), b.display_name.c_str());
        }
        if (cmp == 0) {
            cmp = ::StrCmpLogicalW(a.raw_name.c_str(), b.raw_name.c_str());
        }
        return ascending ? (cmp < 0) : (cmp > 0);
    });

    std::vector<ShellNamespaceItem> reordered;
    reordered.reserve(items.size());
    for (size_t idx : indices) {
        reordered.push_back(std::move(items[idx]));
    }
    items = std::move(reordered);
}

std::vector<ShellNamespaceItem> DesktopNamespaceModel::ScanAllItemsSnapshot() const {
    DesktopConfig desktop_cfg{};
    FileManagerConfig filemgr_cfg{};
    if (config_center_ != nullptr) {
        const AppConfig app_cfg = config_center_->GetConfig();
        desktop_cfg = app_cfg.desktop;
        filemgr_cfg = app_cfg.file_manager;
    }

    std::vector<ShellNamespaceItem> result;
    result.reserve(64);

    auto add_virtual_node = [&](ShellItemKind kind, std::wstring_view virtual_path, StringId title_id) {
        ShellNamespaceItem node{};
        node.kind = kind;
        node.full_path = std::wstring(virtual_path);
        node.id_hash = HashNormalizedPathFnv1a64(node.full_path);
        node.raw_name = std::wstring(Tr(title_id));
        node.display_name = node.raw_name;
        node.type_description = TrZhEn(L"系统文件夹", L"System Folder");
        node.is_virtual_node = true;
        node.is_recycle_bin_empty = recycle_bin_empty_.load(std::memory_order_acquire);
        result.push_back(std::move(node));
    };

    (void)const_cast<DesktopNamespaceModel*>(this)->RefreshVirtualIconConfig();

    if (ShowThisPc()) {
        add_virtual_node(ShellItemKind::VirtualThisPc, kVirtualPathThisPc, StringId::DesktopThisPc);
    }
    if (ShowUserFolder()) {
        add_virtual_node(ShellItemKind::VirtualUserFolder, kVirtualPathUserFiles, StringId::DesktopUserFolder);
    }
    if (ShowNetwork()) {
        add_virtual_node(ShellItemKind::VirtualNetwork, kVirtualPathNetwork, StringId::DesktopNetwork);
    }
    if (ShowRecycleBin()) {
        add_virtual_node(ShellItemKind::VirtualRecycleBin, kVirtualPathRecycleBin, StringId::DesktopRecycleBin);
    }
    if (ShowControlPanel()) {
        add_virtual_node(ShellItemKind::VirtualControlPanel, kVirtualPathControlPanel, StringId::DesktopControlPanel);
    }

    if (!personal_desktop_path_.empty()) {
        ScanPhysicalDesktopDirectory(
            personal_desktop_path_,
            false,
            filemgr_cfg.show_file_extensions,
            filemgr_cfg.show_hidden_files,
            filemgr_cfg.show_super_hidden_files,
            result);
    }

    if (!public_desktop_path_.empty() && public_desktop_path_ != personal_desktop_path_) {
        ScanPhysicalDesktopDirectory(
            public_desktop_path_,
            true,
            filemgr_cfg.show_file_extensions,
            filemgr_cfg.show_hidden_files,
            filemgr_cfg.show_super_hidden_files,
            result);
    }

    const ShellSortField sort_field = ParseShellSortField(desktop_cfg.default_sort_by);
    SortItemsInPlace(result, sort_field, desktop_cfg.default_sort_ascending);
    return result;
}

void DesktopNamespaceModel::ScanPhysicalDesktopDirectory(
    const std::filesystem::path& dir_path,
    bool is_public_desktop,
    bool show_extensions,
    bool show_hidden,
    bool show_super_hidden,
    std::vector<ShellNamespaceItem>& out_items) const {
    const std::wstring search_pattern =
        FileSystemUtils::ToExtendedLengthPath((dir_path / L"*").wstring());

    WIN32_FIND_DATAW find_data{};
    HANDLE find_handle = ::FindFirstFileExW(
        search_pattern.c_str(),
        FindExInfoBasic,
        &find_data,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (find_handle == INVALID_HANDLE_VALUE) {
        return;
    }

    do {
        const std::wstring_view file_name(find_data.cFileName);
        if (file_name == L"." || file_name == L"..") {
            continue;
        }

        const uint32_t attrs = find_data.dwFileAttributes;
        const bool is_super_hidden = IsSuperHiddenFile(file_name, attrs);
        if (is_super_hidden) {
            if (!show_super_hidden) {
                continue;
            }
        } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0) {
            if (!show_hidden) {
                continue;
            }
        }

        const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const std::wstring ext_lower = is_dir ? std::wstring{} : ExtractExtensionLower(file_name);

        ShellNamespaceItem item{};
        item.full_path = (dir_path / file_name).wstring();
        item.id_hash = HashNormalizedPathFnv1a64(item.full_path);
        item.raw_name = std::wstring(file_name);
        item.display_name = ComputeDisplayName(file_name, is_dir, show_extensions);
        item.extension = ext_lower;
        item.type_description = QueryFileTypeDescription(ext_lower, is_dir);
        item.file_size = is_dir ? 0ULL
                                : ((static_cast<uint64_t>(find_data.nFileSizeHigh) << 32) |
                                   static_cast<uint64_t>(find_data.nFileSizeLow));
        item.last_write_time_100ns =
            (static_cast<uint64_t>(find_data.ftLastWriteTime.dwHighDateTime) << 32) |
            static_cast<uint64_t>(find_data.ftLastWriteTime.dwLowDateTime);
        item.file_attributes = attrs;
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            item.reparse_tag = find_data.dwReserved0;
            item.is_reparse_link =
                (item.reparse_tag == IO_REPARSE_TAG_SYMLINK ||
                 item.reparse_tag == IO_REPARSE_TAG_MOUNT_POINT);
        }
        item.is_public_desktop = is_public_desktop;
        item.is_virtual_node = false;
        item.is_hidden = ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0) || is_super_hidden;

        if (is_dir) {
            item.kind = ShellItemKind::Directory;
        } else if (ext_lower == L".lnk") {
            item.kind = ShellItemKind::ShortcutLnk;
            item.is_shortcut = true;
        } else if (ext_lower == L".url") {
            item.kind = ShellItemKind::ShortcutUrl;
            item.is_shortcut = true;
        } else {
            item.kind = ShellItemKind::File;
            item.is_executable = IsExecutableExtension(ext_lower);
        }

        out_items.push_back(std::move(item));
    } while (::FindNextFileW(find_handle, &find_data) != FALSE);

    ::FindClose(find_handle);
}

void DesktopNamespaceModel::StartWatchers() {
    StopWatchers();
    watcher_stop_requested_.store(false, std::memory_order_release);
    watcher_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!watcher_stop_event_) {
        return;
    }

    if (!personal_desktop_path_.empty()) {
        watcher_threads_.emplace_back(&DesktopNamespaceModel::WatcherLoop, this, personal_desktop_path_, false);
    }
    if (!public_desktop_path_.empty() && public_desktop_path_ != personal_desktop_path_) {
        watcher_threads_.emplace_back(&DesktopNamespaceModel::WatcherLoop, this, public_desktop_path_, true);
    }
    if (!has_directory_overrides_ && config_center_ != nullptr) {
        watcher_threads_.emplace_back(&DesktopNamespaceModel::RegistryWatcherLoop, this);
    }
    if (!has_directory_overrides_) {
        watcher_threads_.emplace_back(&DesktopNamespaceModel::RecycleBinWatcherLoop, this);
    }
}

void DesktopNamespaceModel::StopWatchers() noexcept {
    watcher_stop_requested_.store(true, std::memory_order_release);
    if (watcher_stop_event_) {
        ::SetEvent(watcher_stop_event_);
    }
    for (auto& t : watcher_threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    watcher_threads_.clear();
    if (watcher_stop_event_) {
        ::CloseHandle(watcher_stop_event_);
        watcher_stop_event_ = nullptr;
    }
}

void DesktopNamespaceModel::WatcherLoop(std::filesystem::path dir_path, bool is_public_desktop) {
    const std::wstring ext_dir = FileSystemUtils::ToExtendedLengthPath(dir_path.wstring());
    HANDLE dir_handle = ::CreateFileW(
        ext_dir.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (dir_handle == INVALID_HANDLE_VALUE) {
        return;
    }

    HANDLE io_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!io_event) {
        ::CloseHandle(dir_handle);
        return;
    }

    alignas(DWORD) std::array<uint8_t, 65536> buffer{};
    constexpr size_t kInstantSingleBurstLimit = 16u;
    constexpr uint64_t kQuietWindowMs = 120u;
    constexpr DWORD kStormTrailingDebounceMs = 120u;
    constexpr uint64_t kStormMaxWaitMs = 400u;
    constexpr size_t kMaxBatchMetadataEntries = 16384u;

    uint64_t last_flush_tick_ms = 0;
    bool pending_dirty = false;
    bool pending_overflow = false;
    uint64_t pending_first_tick_ms = 0;
    uint64_t pending_last_tick_ms = 0;
    size_t pending_total_structural = 0;
    std::vector<events::DesktopChangeDeltaEntry> pending_batch;

    auto issue_read = [&](OVERLAPPED& ov) -> bool {
        ::ResetEvent(io_event);
        ov = OVERLAPPED{};
        ov.hEvent = io_event;
        return ::ReadDirectoryChangesW(
                   dir_handle,
                   buffer.data(),
                   static_cast<DWORD>(buffer.size()),
                   FALSE,
                   FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                       FILE_NOTIFY_CHANGE_ATTRIBUTES | FILE_NOTIFY_CHANGE_SIZE |
                       FILE_NOTIFY_CHANGE_LAST_WRITE,
                   nullptr,
                   &ov,
                   nullptr) != FALSE;
    };

    auto flush_pending = [&]() {
        if (!pending_dirty) {
            return;
        }

        // Refresh our in-memory snapshot once for the entire coalesced burst, then emit ONE event
        // to the main thread so DesktopModule & FileExplorerWindow never get flooded 1:1.
        RefreshNow(false);

        if (event_bus_ != nullptr) {
            events::DesktopNamespaceChangedEvent out_ev{};
            if (!pending_overflow && pending_total_structural == 1u && pending_batch.size() == 1u) {
                out_ev.kind = pending_batch[0].kind;
                out_ev.oldName = std::move(pending_batch[0].oldName);
                out_ev.newName = std::move(pending_batch[0].newName);
                out_ev.isPublicDesktop = pending_batch[0].isPublicDesktop;
            } else if (!pending_batch.empty()) {
                out_ev.kind = events::DesktopChangeKind::BatchDelta;
                out_ev.isPublicDesktop = is_public_desktop;
                out_ev.batch = std::move(pending_batch);
            } else {
                out_ev.kind = events::DesktopChangeKind::FullRefresh;
                out_ev.isPublicDesktop = is_public_desktop;
            }
            event_bus_->PostToMainThread(std::move(out_ev));
        }

        pending_dirty = false;
        pending_overflow = false;
        pending_first_tick_ms = 0;
        pending_last_tick_ms = 0;
        pending_total_structural = 0;
        pending_batch.clear();
        last_flush_tick_ms = ::GetTickCount64();
    };

    OVERLAPPED ov{};
    bool read_armed = false;

    while (!watcher_stop_requested_.load(std::memory_order_acquire)) {
        if (!read_armed) {
            if (!issue_read(ov)) {
                break;
            }
            read_armed = true;
        }

        DWORD timeout_ms = INFINITE;
        if (pending_dirty) {
            const uint64_t now = ::GetTickCount64();
            const uint64_t since_last = (now >= pending_last_tick_ms) ? (now - pending_last_tick_ms) : 0;
            const uint64_t since_first = (now >= pending_first_tick_ms) ? (now - pending_first_tick_ms) : 0;
            const uint64_t rem_trailing = (since_last < kStormTrailingDebounceMs)
                                              ? (kStormTrailingDebounceMs - since_last)
                                              : 0;
            const uint64_t rem_max = (since_first < kStormMaxWaitMs)
                                         ? (kStormMaxWaitMs - since_first)
                                         : 0;
            timeout_ms = static_cast<DWORD>((std::min)(rem_trailing, rem_max));
        }

        HANDLE wait_handles[2] = {watcher_stop_event_, io_event};
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, timeout_ms);
        if (wait_res == WAIT_TIMEOUT) {
            flush_pending();
            continue;
        }
        if (wait_res != WAIT_OBJECT_0 + 1) {
            ::CancelIoEx(dir_handle, &ov);
            DWORD ignored = 0;
            ::GetOverlappedResult(dir_handle, &ov, &ignored, TRUE);
            read_armed = false;
            break;
        }

        read_armed = false;
        DWORD bytes_transferred = 0;
        const BOOL ov_ok = ::GetOverlappedResult(dir_handle, &ov, &bytes_transferred, FALSE);
        const DWORD ov_err = ov_ok ? ERROR_SUCCESS : ::GetLastError();
        if (!ov_ok && ov_err != ERROR_NOTIFY_ENUM_DIR) {
            if (::WaitForSingleObject(watcher_stop_event_, 50) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        const uint64_t now_tick = ::GetTickCount64();
        if (!pending_dirty) {
            pending_dirty = true;
            pending_first_tick_ms = now_tick;
        }
        pending_last_tick_ms = now_tick;

        // Kernel notification buffer overflow: fold into storm debounce and trigger FullRefresh.
        if (bytes_transferred == 0 || ov_err == ERROR_NOTIFY_ENUM_DIR) {
            pending_overflow = true;
            continue;
        }

        std::wstring pending_old_name;
        size_t batch_structural_added_this_read = 0;

        const bool allow_super_hidden_notify =
            (config_center_ != nullptr) &&
            config_center_->GetConfig().file_manager.show_super_hidden_files;

        auto push_delta = [&](events::DesktopChangeDeltaEntry&& entry) {
            ++pending_total_structural;
            ++batch_structural_added_this_read;
            // Always preserve renames and removals (needed by DesktopStateStore for in-place
            // rename migration & tombstone cleanup), while capping bulk ItemAdded metadata
            // because Reconcile reads the full snapshot directly.
            const bool is_meta_critical =
                (entry.kind == events::DesktopChangeKind::ItemRenamed ||
                 entry.kind == events::DesktopChangeKind::ItemRemoved);
            if (is_meta_critical) {
                if (pending_batch.size() < kMaxBatchMetadataEntries) {
                    pending_batch.push_back(std::move(entry));
                }
            } else if (pending_batch.size() < kInstantSingleBurstLimit) {
                pending_batch.push_back(std::move(entry));
            }
        };

        const uint8_t* ptr = buffer.data();
        const uint8_t* const buf_end = buffer.data() + bytes_transferred;
        while (ptr + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= buf_end) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr);
            const size_t max_name_bytes =
                static_cast<size_t>(buf_end - reinterpret_cast<const uint8_t*>(info->FileName));
            const size_t actual_name_bytes =
                (std::min)(static_cast<size_t>(info->FileNameLength), max_name_bytes);
            const std::wstring file_name(
                info->FileName, actual_name_bytes / sizeof(wchar_t));

            // Flush any unmatched RENAMED_OLD_NAME (e.g. item moved out of Desktop to another folder)
            if (!pending_old_name.empty() && info->Action != FILE_ACTION_RENAMED_NEW_NAME) {
                events::DesktopChangeDeltaEntry orphan_ev{};
                orphan_ev.kind = events::DesktopChangeKind::ItemRemoved;
                orphan_ev.oldName = std::move(pending_old_name);
                orphan_ev.isPublicDesktop = is_public_desktop;
                push_delta(std::move(orphan_ev));
                pending_old_name.clear();
            }

            if (allow_super_hidden_notify || !IsSuperHiddenFile(file_name, 0)) {
                if (info->Action == FILE_ACTION_RENAMED_OLD_NAME) {
                    pending_old_name = file_name;
                } else if (info->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                    events::DesktopChangeDeltaEntry ev{};
                    if (!pending_old_name.empty()) {
                        ev.kind = events::DesktopChangeKind::ItemRenamed;
                        ev.oldName = std::move(pending_old_name);
                        ev.newName = file_name;
                        pending_old_name.clear();
                    } else {
                        ev.kind = events::DesktopChangeKind::ItemAdded;
                        ev.newName = file_name;
                    }
                    ev.isPublicDesktop = is_public_desktop;
                    push_delta(std::move(ev));
                } else if (info->Action == FILE_ACTION_ADDED) {
                    events::DesktopChangeDeltaEntry ev{};
                    ev.kind = events::DesktopChangeKind::ItemAdded;
                    ev.newName = file_name;
                    ev.isPublicDesktop = is_public_desktop;
                    push_delta(std::move(ev));
                } else if (info->Action == FILE_ACTION_REMOVED) {
                    events::DesktopChangeDeltaEntry ev{};
                    ev.kind = events::DesktopChangeKind::ItemRemoved;
                    ev.oldName = file_name;
                    ev.isPublicDesktop = is_public_desktop;
                    push_delta(std::move(ev));
                }
            }

            if (info->NextEntryOffset == 0 ||
                info->NextEntryOffset > static_cast<DWORD>(buf_end - ptr)) {
                break;
            }
            ptr += info->NextEntryOffset;
        }

        if (!pending_old_name.empty()) {
            events::DesktopChangeDeltaEntry orphan_ev{};
            orphan_ev.kind = events::DesktopChangeKind::ItemRemoved;
            orphan_ev.oldName = std::move(pending_old_name);
            orphan_ev.isPublicDesktop = is_public_desktop;
            push_delta(std::move(orphan_ev));
            pending_old_name.clear();
        }

        // Fast path for everyday single/small file actions outside a storm: 0ms latency!
        // Pure modify-only notifications (batch_structural_added_this_read == 0) always coalesce
        // via the debounce window so streaming downloads do not trigger scan storms.
        const bool is_quiet_small_structural =
            !pending_overflow &&
            batch_structural_added_this_read > 0u &&
            pending_total_structural <= kInstantSingleBurstLimit &&
            (last_flush_tick_ms == 0 || (now_tick - last_flush_tick_ms) >= kQuietWindowMs);
        if (is_quiet_small_structural) {
            flush_pending();
        } else if (now_tick >= pending_first_tick_ms &&
                   (now_tick - pending_first_tick_ms) >= kStormMaxWaitMs) {
            flush_pending();
        }
    }

    ::CloseHandle(io_event);
    ::CloseHandle(dir_handle);
}

void DesktopNamespaceModel::RegistryWatcherLoop() {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kNewStartPanelRegSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_NOTIFY | KEY_QUERY_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return;
    }

    HANDLE reg_event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!reg_event) {
        ::RegCloseKey(hkey);
        return;
    }

    while (!watcher_stop_requested_.load(std::memory_order_acquire)) {
        ::ResetEvent(reg_event);
        if (::RegNotifyChangeKeyValue(
                hkey,
                FALSE,
                REG_NOTIFY_CHANGE_LAST_SET,
                reg_event,
                TRUE) != ERROR_SUCCESS) {
            break;
        }

        HANDLE wait_handles[2] = {watcher_stop_event_, reg_event};
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res != WAIT_OBJECT_0 + 1) {
            break;
        }

        // Debounce 50ms so all 4 CLSID writes from desk.cpl ("桌面图标设置") commit before we read.
        if (::WaitForSingleObject(watcher_stop_event_, 50) == WAIT_OBJECT_0) {
            break;
        }

        if (RefreshVirtualIconConfig()) {
            RefreshNow(true);
        }
    }

    ::CloseHandle(reg_event);
    ::RegCloseKey(hkey);
}

void DesktopNamespaceModel::RecycleBinWatcherLoop() {
    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool com_inited = SUCCEEDED(com_hr);

    constexpr UINT kMsgShellChange = WM_APP + 0x52;
    constexpr UINT_PTR kTimerDebounce = 1;
    constexpr wchar_t kWatcherClassName[] = L"LiteShellRecycleBinNotifyWnd";

    struct WatcherCtx {
        DesktopNamespaceModel* model = nullptr;
        bool timer_armed = false;
    } wctx{this, false};

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kWatcherClassName;
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        auto* ctx = reinterpret_cast<WatcherCtx*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        if (msg == kMsgShellChange && ctx != nullptr) {
            PIDLIST_ABSOLUTE* ppidl = nullptr;
            LONG event_id = 0;
            if (HANDLE lock = ::SHChangeNotification_Lock(
                    reinterpret_cast<HANDLE>(wp), static_cast<DWORD>(lp), &ppidl, &event_id)) {
                ::SHChangeNotification_Unlock(lock);
            }
            if (!ctx->timer_armed) {
                ctx->timer_armed = true;
                ::SetTimer(hwnd, kTimerDebounce, 120, nullptr);
            }
            return 0;
        }
        if (msg == WM_TIMER && wp == kTimerDebounce && ctx != nullptr) {
            ::KillTimer(hwnd, kTimerDebounce);
            ctx->timer_armed = false;
            if (ctx->model != nullptr &&
                !ctx->model->watcher_stop_requested_.load(std::memory_order_acquire)) {
                ctx->model->RefreshRecycleBinState(false);
            }
            return 0;
        }
        return ::DefWindowProcW(hwnd, msg, wp, lp);
    };
    (void)::RegisterClassExW(&wc);

    HWND msg_hwnd = ::CreateWindowExW(
        0,
        kWatcherClassName,
        L"",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        wc.hInstance,
        &wctx);

    PIDLIST_ABSOLUTE rb_pidl = nullptr;
    ULONG notify_id = 0;
    if (msg_hwnd != nullptr &&
        SUCCEEDED(::SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &rb_pidl)) &&
        rb_pidl != nullptr) {
        SHChangeNotifyEntry entry{};
        entry.pidl = rb_pidl;
        entry.fRecursive = FALSE;
        notify_id = ::SHChangeNotifyRegister(
            msg_hwnd,
            SHCNRF_ShellLevel | SHCNRF_InterruptLevel | SHCNRF_NewDelivery,
            SHCNE_DELETE | SHCNE_RMDIR | SHCNE_CREATE | SHCNE_MKDIR |
                SHCNE_RENAMEITEM | SHCNE_UPDATEITEM | SHCNE_UPDATEDIR |
                SHCNE_UPDATEIMAGE | SHCNE_FREESPACE,
            kMsgShellChange,
            1,
            &entry);
    }

    if (notify_id != 0) {
        while (!watcher_stop_requested_.load(std::memory_order_acquire)) {
            const DWORD wait_res = ::MsgWaitForMultipleObjects(
                1, &watcher_stop_event_, FALSE, INFINITE, QS_ALLINPUT);
            if (wait_res == WAIT_OBJECT_0) {
                break;
            }
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    break;
                }
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
        }
        ::SHChangeNotifyDeregister(notify_id);
    }

    if (rb_pidl != nullptr) {
        ::CoTaskMemFree(rb_pidl);
    }
    if (msg_hwnd != nullptr) {
        ::DestroyWindow(msg_hwnd);
    }
    if (com_inited) {
        ::CoUninitialize();
    }
}

} // namespace liteshell::shell_view
