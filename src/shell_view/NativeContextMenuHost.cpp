#include "shell_view/NativeContextMenuHost.h"
#include "shell_view/PortableDeviceManager.h"
#include "ui/controls/MessageDialogWindow.h"
#include "os/system/DriveStorageUtils.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/OpenWithManager.h"
#include "shell_view/ShellContextExtensionManager.h"

#include <cstdio>
#include <cwctype>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <winioctl.h>
#include <winnetwk.h>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "mpr.lib")

namespace liteshell::shell_view {

namespace {

[[nodiscard]] std::wstring ToLowerExt(std::wstring_view path) {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    const size_t slash = stripped.find_last_of(L"\\/");
    const size_t dot = stripped.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot <= slash) ||
        dot + 1 >= stripped.size()) {
        return {};
    }
    std::wstring ext = stripped.substr(dot);
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return ext;
}

[[nodiscard]] bool IsExecutableOrScriptExt(std::wstring_view ext) noexcept {
    return ext == L".exe" || ext == L".msi" || ext == L".bat" ||
           ext == L".cmd" || ext == L".ps1" || ext == L".msc" || ext == L".com";
}

[[nodiscard]] bool IsVirtualShellNodePath(std::wstring_view path) noexcept {
    if (path.starts_with(L"::{") ||
        IsControlPanelVirtualPath(path) ||
        IsLinuxWslRootPath(path) ||
        IsUncHostRootPath(path) ||
        PortableDeviceManager::IsPortableDevicePath(path)) {
        return true;
    }
    if (path.size() >= 6) {
        std::wstring prefix(path.substr(0, 6));
        for (wchar_t& ch : prefix) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        if (prefix == L"shell:") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsDriveRootPath(std::wstring_view path, wchar_t* out_letter = nullptr) noexcept {
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    if ((stripped.size() == 2 && std::iswalpha(stripped[0]) != 0 && stripped[1] == L':') ||
        (stripped.size() == 3 && std::iswalpha(stripped[0]) != 0 && stripped[1] == L':' &&
         (stripped[2] == L'\\' || stripped[2] == L'/'))) {
        if (out_letter != nullptr) {
            *out_letter = static_cast<wchar_t>(::towupper(stripped[0]));
        }
        return true;
    }
    return false;
}

[[nodiscard]] bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring SafeExtractParentPath(std::wstring_view raw_path) noexcept {
    try {
        if (raw_path.empty() || IsVirtualShellNodePath(raw_path) || IsDriveRootPath(raw_path)) {
            return {};
        }
        const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(raw_path);
        if (stripped.empty() || IsVirtualShellNodePath(stripped) || IsDriveRootPath(stripped)) {
            return {};
        }

        size_t end_pos = stripped.size();
        while (end_pos > 0 && (stripped[end_pos - 1] == L'\\' || stripped[end_pos - 1] == L'/')) {
            --end_pos;
        }
        if (end_pos == 0) {
            return {};
        }

        const std::wstring_view trimmed(stripped.data(), end_pos);
        if (trimmed.size() == 2 && std::iswalpha(trimmed[0]) != 0 && trimmed[1] == L':') {
            return {};
        }

        const size_t slash = trimmed.find_last_of(L"\\/");
        if (slash == std::wstring_view::npos) {
            return {};
        }
        // Guard UNC share root like "\\server\share" (no parent directory on filesystem)
        if (trimmed.starts_with(L"\\\\")) {
            const size_t host_slash = trimmed.find_first_of(L"\\/", 2);
            if (host_slash == std::wstring_view::npos || slash <= host_slash) {
                return {};
            }
        }
        if (slash == 2 && std::iswalpha(trimmed[0]) != 0 && trimmed[1] == L':') {
            return std::wstring{static_cast<wchar_t>(::towupper(trimmed[0])), L':', L'\\'};
        }
        if (slash == 0) {
            return {};
        }
        return std::wstring(trimmed.substr(0, slash));
    } catch (...) {
        return {};
    }
}

[[nodiscard]] std::wstring SafeJoinPath(std::wstring_view dir, std::wstring_view leaf) noexcept {
    try {
        if (dir.empty()) {
            return std::wstring(leaf);
        }
        if (leaf.empty()) {
            return std::wstring(dir);
        }
        std::wstring out(dir);
        if (out.back() != L'\\' && out.back() != L'/') {
            out.push_back(L'\\');
        }
        out.append(leaf);
        return out;
    } catch (...) {
        return {};
    }
}

[[nodiscard]] bool IsUnderDirectoryPrefix(
    std::wstring_view file_path,
    const std::filesystem::path& dir_path) noexcept {
    try {
        if (dir_path.empty() || file_path.empty() || IsVirtualShellNodePath(file_path)) {
            return false;
        }
        std::wstring dir_str = os::FileSystemUtils::StripExtendedLengthPrefix(dir_path.wstring());
        if (!dir_str.empty() && dir_str.back() != L'\\' && dir_str.back() != L'/') {
            dir_str.push_back(L'\\');
        }
        const std::wstring clean_file = os::FileSystemUtils::StripExtendedLengthPrefix(file_path);
        if (clean_file.size() <= dir_str.size()) {
            return false;
        }
        return EqualsIgnoreCaseWide(std::wstring_view(clean_file).substr(0, dir_str.size()), dir_str);
    } catch (...) {
        return false;
    }
}

void RunPathElevated(const std::wstring& clean_path) noexcept {
    try {
        if (clean_path.empty() || IsVirtualShellNodePath(clean_path)) {
            return;
        }
        const std::wstring ext = ToLowerExt(clean_path);
        const std::wstring parent_dir = SafeExtractParentPath(clean_path);
        if (ext == L".ps1") {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"powershell.exe";
            req.arguments = L"-NoProfile -ExecutionPolicy Bypass -File \"" + clean_path + L"\"";
            req.working_dir = parent_dir;
            req.run_as_admin = true;
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        if (ext == L".msi") {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"msiexec.exe";
            req.arguments = L"/i \"" + clean_path + L"\"";
            req.working_dir = parent_dir;
            req.run_as_admin = true;
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        os::ProcessLauncher::RunAsAdminAsync(clean_path);
    } catch (...) {
    }
}

void PublishOpenTargetLocation(core::EventBus* event_bus, const std::wstring& target_path) noexcept {
    try {
        if (event_bus == nullptr || target_path.empty() || IsVirtualShellNodePath(target_path)) {
            return;
        }
        const std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(target_path);
        wchar_t drv = L'\0';
        events::RequestNavigateAndSelectEvent nav{};
        if (IsDriveRootPath(clean, &drv)) {
            nav.folderOrVirtualPath = kVirtualPathThisPc;
            nav.selectItemPaths = {std::wstring{drv, L':', L'\\'}};
        } else {
            nav.folderOrVirtualPath = SafeExtractParentPath(clean);
            if (nav.folderOrVirtualPath.empty()) {
                nav.folderOrVirtualPath = kVirtualPathThisPc;
            }
            nav.selectItemPaths = {clean};
        }
        nav.openInNewTab = true;
        if (event_bus->IsMainThread()) {
            event_bus->Publish(nav);
        } else {
            event_bus->PostToMainThread(std::move(nav));
        }
    } catch (...) {
    }
}

[[nodiscard]] HWND SanitizeOwnerHwnd(HWND hwnd) noexcept {
    return (hwnd != nullptr && ::IsWindow(hwnd) != FALSE) ? hwnd : nullptr;
}

void InvokeNativeFormatDriveDialog(
    core::ThreadPool* thread_pool,
    HWND owner_hwnd,
    wchar_t drive_letter) {
    const wchar_t upper = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    const UINT drive_num = static_cast<UINT>(upper - L'A');
    auto format_fn = [owner_hwnd, drive_num]() noexcept {
        (void)::SHFormatDrive(SanitizeOwnerHwnd(owner_hwnd), drive_num, SHFMT_ID_DEFAULT, 0);
    };
    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(format_fn));
    } else {
        format_fn();
    }
}

void InvokeNetworkDriveDialogAsync(
    core::ThreadPool* thread_pool,
    HWND owner_hwnd,
    bool is_disconnect) {
    auto dialog_fn = [owner_hwnd, is_disconnect]() noexcept {
        const HWND valid_owner = SanitizeOwnerHwnd(owner_hwnd);
        if (is_disconnect) {
            (void)::WNetDisconnectDialog(valid_owner, RESOURCETYPE_DISK);
        } else {
            (void)::WNetConnectionDialog(valid_owner, RESOURCETYPE_DISK);
        }
    };
    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(dialog_fn));
    } else {
        std::thread(std::move(dialog_fn)).detach();
    }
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

void EjectDriveFallbackAsync(core::ThreadPool* thread_pool, HWND owner_hwnd, wchar_t drive_letter) {
    const wchar_t upper = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    const HWND safe_owner = SanitizeOwnerHwnd(owner_hwnd);
    auto eject_fn = [upper, safe_owner]() {
        (void)os::DriveStorageUtils::TryEjectOrDetachDrive(upper, safe_owner);
    };
    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitMta(std::move(eject_fn));
    } else {
        std::thread(std::move(eject_fn)).detach();
    }
}

void DisconnectNetworkDriveByLetterAsync(core::ThreadPool* thread_pool, wchar_t drive_letter) {
    const wchar_t upper = static_cast<wchar_t>(::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z') {
        return;
    }
    auto disc_fn = [upper]() noexcept {
        const wchar_t local_name[3]{upper, L':', L'\0'};
        (void)::WNetCancelConnection2W(local_name, CONNECT_UPDATE_PROFILE, FALSE);
    };
    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(disc_fn));
    } else {
        std::thread(std::move(disc_fn)).detach();
    }
}

void CreateKnownFolderDesktopShortcutFallbackAsync(
    core::ThreadPool* thread_pool,
    DesktopNamespaceModel* desktop_model,
    FileOperationEngine* file_op,
    const KNOWNFOLDERID& kfid,
    std::wstring base_display_name,
    HWND owner_hwnd) {
    std::wstring dest_dir;
    if (desktop_model != nullptr && !desktop_model->GetPersonalDesktopPath().empty()) {
        dest_dir = desktop_model->GetPersonalDesktopPath().wstring();
    }
    if (file_op != nullptr) {
        file_op->CreateKnownFolderShortcutAsync(
            kfid,
            std::move(dest_dir),
            std::move(base_display_name),
            SanitizeOwnerHwnd(owner_hwnd));
        return;
    }

    auto sta_work = [desktop_model,
                     kfid,
                     dest = std::move(dest_dir),
                     stem = std::move(base_display_name)]() noexcept {
        try {
            std::wstring target_dir = dest;
            if (target_dir.empty()) {
                PWSTR kf_desk = nullptr;
                if (SUCCEEDED(::SHGetKnownFolderPath(
                        FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &kf_desk)) &&
                    kf_desk != nullptr) {
                    target_dir = kf_desk;
                    ::CoTaskMemFree(kf_desk);
                }
            }
            if (target_dir.empty()) {
                return;
            }
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (FAILED(::SHGetKnownFolderIDList(kfid, 0, nullptr, &pidl)) || pidl == nullptr) {
                return;
            }
            Microsoft::WRL::ComPtr<IShellLinkW> link;
            if (SUCCEEDED(::CoCreateInstance(
                    CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
                link) {
                if (SUCCEEDED(link->SetIDList(pidl))) {
                    Microsoft::WRL::ComPtr<IPersistFile> pf;
                    if (SUCCEEDED(link.As(&pf)) && pf) {
                        for (uint32_t idx = 1; idx <= 999; ++idx) {
                            const std::wstring leaf =
                                (idx == 1)
                                    ? (stem + L".lnk")
                                    : (stem + L" (" + std::to_wstring(idx) + L").lnk");
                            const std::wstring full = SafeJoinPath(target_dir, leaf);
                            if (!full.empty() &&
                                ::GetFileAttributesW(
                                    os::FileSystemUtils::ToExtendedLengthPath(full).c_str()) ==
                                    INVALID_FILE_ATTRIBUTES) {
                                if (SUCCEEDED(pf->Save(full.c_str(), TRUE))) {
                                    ::SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW, full.c_str(), nullptr);
                                    if (desktop_model != nullptr) {
                                        desktop_model->RefreshNow(true);
                                    }
                                }
                                break;
                            }
                        }
                    }
                }
            }
            ::CoTaskMemFree(pidl);
        } catch (...) {
        }
    };

    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(sta_work));
    } else {
        std::thread([fn = std::move(sta_work)]() mutable {
            const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            fn();
            if (SUCCEEDED(hr)) {
                ::CoUninitialize();
            }
        }).detach();
    }
}

void SubmitPersistentShellMenuStaTask(
    core::ThreadPool* thread_pool,
    std::function<void()> task) {
    if (!task) {
        return;
    }
    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitSta(std::move(task));
        return;
    }

    struct FallbackPersistentStaQueue {
        std::mutex mtx;
        std::condition_variable cv;
        std::deque<std::function<void()>> queue;

        FallbackPersistentStaQueue() {
            std::thread([this]() noexcept {
                (void)::OleInitialize(nullptr);
                for (;;) {
                    std::function<void()> fn;
                    {
                        std::unique_lock lock(mtx);
                        while (queue.empty()) {
                            cv.wait_for(lock, std::chrono::milliseconds(50));
                            lock.unlock();
                            MSG msg{};
                            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                                ::TranslateMessage(&msg);
                                ::DispatchMessageW(&msg);
                            }
                            lock.lock();
                        }
                        fn = std::move(queue.front());
                        queue.pop_front();
                    }
                    try {
                        fn();
                    } catch (...) {
                    }
                    MSG msg{};
                    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE) {
                        ::TranslateMessage(&msg);
                        ::DispatchMessageW(&msg);
                    }
                }
            }).detach();
        }
    };

    static FallbackPersistentStaQueue s_fallback_sta;
    {
        std::lock_guard lock(s_fallback_sta.mtx);
        s_fallback_sta.queue.push_back(std::move(task));
    }
    s_fallback_sta.cv.notify_one();
}

// ============================================================================
// Dynamic HKCR ShellNew Discovery & Valid Template Creation
// ============================================================================

struct DiscoveredShellNewType {
    std::wstring ext;           // e.g. L".docx"
    std::wstring type_label;    // e.g. L"Microsoft Word 文档"
    std::wstring template_path; // Optional template file path
    std::vector<uint8_t> initial_bytes;
};

[[nodiscard]] bool ProbeShellNewKey(
    HKEY root_key,
    const std::wstring& subkey_path,
    std::wstring& out_template_file,
    std::vector<uint8_t>& out_data) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root_key, subkey_path.c_str(), 0, KEY_READ, &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return false;
    }

    bool valid = false;
    if (::RegQueryValueExW(hkey, L"NullFile", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS) {
        valid = true;
    }

    wchar_t file_buf[MAX_PATH + 1]{};
    DWORD file_cb = sizeof(file_buf) - sizeof(wchar_t);
    DWORD reg_type = 0;
    if (::RegQueryValueExW(
            hkey,
            L"FileName",
            nullptr,
            &reg_type,
            reinterpret_cast<LPBYTE>(file_buf),
            &file_cb) == ERROR_SUCCESS &&
        (reg_type == REG_SZ || reg_type == REG_EXPAND_SZ) && file_buf[0] != L'\0') {
        valid = true;
        std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(file_buf);
        if (expanded.find(L'\\') == std::wstring::npos && expanded.find(L'/') == std::wstring::npos) {
            wchar_t win_dir[MAX_PATH]{};
            if (::GetWindowsDirectoryW(win_dir, MAX_PATH) > 0) {
                const std::wstring cand = SafeJoinPath(SafeJoinPath(win_dir, L"ShellNew"), expanded);
                if (!cand.empty() && ::GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    expanded = cand;
                }
            }
        }
        if (::GetFileAttributesW(expanded.c_str()) != INVALID_FILE_ATTRIBUTES) {
            out_template_file = std::move(expanded);
        }
    }

    DWORD data_cb = 0;
    if (::RegQueryValueExW(hkey, L"Data", nullptr, &reg_type, nullptr, &data_cb) == ERROR_SUCCESS &&
        data_cb > 0 && data_cb <= 65536) {
        valid = true;
        out_data.resize(data_cb);
        if (::RegQueryValueExW(hkey, L"Data", nullptr, &reg_type, out_data.data(), &data_cb) ==
            ERROR_SUCCESS) {
            if ((reg_type == REG_SZ || reg_type == REG_EXPAND_SZ) &&
                out_data.size() >= sizeof(wchar_t)) {
                // Convert wide string literal Data to UTF-8 bytes without trailing NUL
                const wchar_t* wstr = reinterpret_cast<const wchar_t*>(out_data.data());
                size_t wlen = out_data.size() / sizeof(wchar_t);
                while (wlen > 0 && wstr[wlen - 1] == L'\0') {
                    --wlen;
                }
                const std::string utf8 = os::FileSystemUtils::WideToUtf8(std::wstring_view(wstr, wlen));
                out_data.assign(utf8.begin(), utf8.end());
            } else {
                out_data.resize(data_cb);
            }
        } else {
            out_data.clear();
        }
    }

    ::RegCloseKey(hkey);
    return valid;
}

[[nodiscard]] const std::vector<DiscoveredShellNewType>& GetCachedShellNewTypes() {
    static std::mutex s_mutex;
    static bool s_initialized = false;
    static std::vector<DiscoveredShellNewType> s_types;

    std::lock_guard lock(s_mutex);
    if (s_initialized) {
        return s_types;
    }
    s_initialized = true;

    constexpr std::array<const wchar_t*, 8> kCandidateExts = {
        L".md", L".docx", L".xlsx", L".pptx", L".rtf", L".bmp", L".zip", L".bat",
    };

    for (const wchar_t* ext_lit : kCandidateExts) {
        const std::wstring ext(ext_lit);
        HKEY ext_key = nullptr;
        if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, ext.c_str(), 0, KEY_READ, &ext_key) != ERROR_SUCCESS ||
            ext_key == nullptr) {
            continue;
        }

        wchar_t prog_id[256]{};
        DWORD prog_cb = sizeof(prog_id) - sizeof(wchar_t);
        DWORD prog_type = 0;
        (void)::RegQueryValueExW(
            ext_key, nullptr, nullptr, &prog_type, reinterpret_cast<LPBYTE>(prog_id), &prog_cb);
        ::RegCloseKey(ext_key);

        std::wstring tmpl_path;
        std::vector<uint8_t> init_bytes;
        bool has_shell_new = ProbeShellNewKey(HKEY_CLASSES_ROOT, ext + L"\\ShellNew", tmpl_path, init_bytes);
        if (!has_shell_new && prog_id[0] != L'\0') {
            has_shell_new = ProbeShellNewKey(
                HKEY_CLASSES_ROOT,
                ext + L"\\" + prog_id + L"\\ShellNew",
                tmpl_path,
                init_bytes);
        }
        if (!has_shell_new && prog_id[0] != L'\0') {
            has_shell_new = ProbeShellNewKey(
                HKEY_CLASSES_ROOT,
                std::wstring(prog_id) + L"\\ShellNew",
                tmpl_path,
                init_bytes);
        }
        // Always allow .md and .zip if extension exists in HKCR
        if (!has_shell_new && ext != L".zip" && ext != L".md") {
            continue;
        }

        if (ext == L".zip" && init_bytes.empty() && tmpl_path.empty()) {
            // Standard 22-byte empty PKZIP End-of-Central-Directory record
            init_bytes = {
                0x50, 0x4B, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            };
        }

        SHFILEINFOW sfi{};
        const std::wstring dummy_name = L"newfile" + ext;
        if (::SHGetFileInfoW(
                dummy_name.c_str(),
                FILE_ATTRIBUTE_NORMAL,
                &sfi,
                sizeof(sfi),
                SHGFI_USEFILEATTRIBUTES | SHGFI_TYPENAME) == 0 ||
            sfi.szTypeName[0] == L'\0') {
            continue;
        }

        DiscoveredShellNewType entry{};
        entry.ext = ext;
        entry.type_label = sfi.szTypeName;
        entry.template_path = std::move(tmpl_path);
        entry.initial_bytes = std::move(init_bytes);
        s_types.push_back(std::move(entry));
    }

    return s_types;
}

void CreateTemplatedShellNewFileAsync(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    DesktopNamespaceModel* desktop_model,
    FileOperationEngine* file_op_engine,
    std::wstring destination_folder,
    DiscoveredShellNewType spec,
    HWND owner_hwnd,
    std::function<void(const std::wstring&)> on_created_cb) {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const std::wstring base_stem = (is_en ? L"New " : ZhUiC(L"新建 ")) + spec.type_label;

    if (spec.template_path.empty() && spec.initial_bytes.empty() && file_op_engine != nullptr) {
        file_op_engine->CreateNewItemAsync(
            std::move(destination_folder),
            base_stem + spec.ext,
            false,
            SanitizeOwnerHwnd(owner_hwnd),
            [on_created = std::move(on_created_cb)](Result<FileOperationOutcome> res) {
                if (res.IsOk() && !res.Value().created_or_affected_paths.empty() && on_created) {
                    on_created(res.Value().created_or_affected_paths.front());
                }
            });
        return;
    }

    auto work = [event_bus,
                 desktop_model,
                 file_op_engine,
                 folder = std::move(destination_folder),
                 base_stem,
                 spec = std::move(spec),
                 on_created = std::move(on_created_cb)]() mutable noexcept {
        try {
            if (folder.empty() || IsVirtualShellNodePath(folder)) {
                return;
            }
            const std::wstring clean_dir = os::FileSystemUtils::StripExtendedLengthPrefix(folder);
            std::wstring target_path_str;
            for (uint32_t idx = 1; idx <= 999; ++idx) {
                const std::wstring candidate_name =
                    (idx == 1)
                        ? (base_stem + spec.ext)
                        : (base_stem + L" (" + std::to_wstring(idx) + L")" + spec.ext);
                const std::wstring cand = SafeJoinPath(clean_dir, candidate_name);
                if (!cand.empty() &&
                    ::GetFileAttributesW(os::FileSystemUtils::ToExtendedLengthPath(cand).c_str()) ==
                        INVALID_FILE_ATTRIBUTES) {
                    target_path_str = cand;
                    break;
                }
            }
            if (target_path_str.empty()) {
                return;
            }

            bool created_ok = false;
            const std::wstring ext_target = os::FileSystemUtils::ToExtendedLengthPath(target_path_str);
            if (!spec.template_path.empty() &&
                ::CopyFileW(spec.template_path.c_str(), ext_target.c_str(), TRUE) != FALSE) {
                created_ok = true;
            } else {
                HANDLE hf = ::CreateFileW(
                    ext_target.c_str(),
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr);
                if (hf != INVALID_HANDLE_VALUE) {
                    if (!spec.initial_bytes.empty()) {
                        DWORD written = 0;
                        (void)::WriteFile(
                            hf,
                            spec.initial_bytes.data(),
                            static_cast<DWORD>(spec.initial_bytes.size()),
                            &written,
                            nullptr);
                    }
                    ::CloseHandle(hf);
                    created_ok = true;
                }
            }

            if (!created_ok) {
                return;
            }

            const std::wstring final_str = target_path_str;
            if (file_op_engine != nullptr) {
                UndoTransaction tx{};
                tx.kind = UndoTransactionKind::NewItem;
                FileOpPairRecord rec{};
                rec.result_path = final_str;
                rec.is_directory = false;
                rec.shell_new_template_path = spec.template_path;
                tx.file_records.push_back(std::move(rec));
                tx.timestamp_ms = ::GetTickCount64();
                file_op_engine->PushUndoTransaction(std::move(tx));
            }

            if (desktop_model != nullptr && desktop_model->IsDesktopFolderPath(clean_dir)) {
                desktop_model->RefreshNow(true);
            }

            if (on_created) {
                if (event_bus != nullptr && !event_bus->IsMainThread()) {
                    event_bus->PostCallbackToMainThread(
                        [cb = std::move(on_created), final_str]() { cb(final_str); });
                } else {
                    on_created(final_str);
                }
            }
        } catch (...) {
        }
    };

    if (thread_pool != nullptr && thread_pool->IsRunning()) {
        thread_pool->SubmitMta(std::move(work));
    } else {
        work();
    }
}

// ============================================================================
// Open-With Associated App Enumeration & Custom Dialog Dispatch
// ============================================================================

std::vector<ui::PopupMenuItem> BuildOpenWithSubmenuItems(
    const std::wstring& clean_file_path,
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    core::RenderEngine* render_engine,
    bool is_en,
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>* out_default_app_icon = nullptr) {
    std::vector<ui::PopupMenuItem> sub;

    auto apps = OpenWithManager::EnumerateSubmenuAppsForFile(
        clean_file_path, render_engine, 12, 32);
    sub.reserve(apps.size() + 2);

    for (auto& app : apps) {
        if (out_default_app_icon != nullptr && !(*out_default_app_icon) &&
            app.is_current_default && app.bitmap_icon) {
            *out_default_app_icon = app.bitmap_icon;
        }
        ui::PopupMenuItem entry{};
        entry.label = app.ui_name;
        entry.owned_bitmap_icon = app.bitmap_icon;
        if (!entry.owned_bitmap_icon) {
            entry.icon = core::FluentIconGlyph::Document;
        }
        app.bitmap_icon.Reset();
        entry.on_invoke = [file_path = clean_file_path,
                           selected_app = std::move(app),
                           thread_pool,
                           event_bus]() {
            OpenWithManager::InvokeAppForFile(
                file_path,
                selected_app,
                /*set_always=*/false,
                thread_pool,
                event_bus,
                nullptr);
        };
        sub.push_back(std::move(entry));
    }

    if (!sub.empty()) {
        sub.push_back(ui::PopupMenuItem::Separator());
    }

    ui::PopupMenuItem choose_other{};
    choose_other.label = is_en ? L"Choose another app..." : ZhUiC(L"选择其他应用...");
    choose_other.icon = core::FluentIconGlyph::Settings;
    choose_other.on_invoke = [file_path = clean_file_path, event_bus]() {
        if (event_bus == nullptr) {
            return;
        }
        POINT click_pt{};
        ::GetCursorPos(&click_pt);
        HMONITOR hmon = ::MonitorFromPoint(click_pt, MONITOR_DEFAULTTONEAREST);
        event_bus->PostToMainThread(events::RequestOpenWithDialogEvent{
            file_path,
            hmon});
    };
    sub.push_back(std::move(choose_other));
    return sub;
}

// ============================================================================
// Third-Party Shell Context Menu Extensions (VSCode & NanaZip)
// ============================================================================

[[nodiscard]] bool FileExistsNotDirectory(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] std::wstring ExtractExecutableFromRegistryCommand(std::wstring_view raw_cmd) {
    while (!raw_cmd.empty() && (raw_cmd.front() == L' ' || raw_cmd.front() == L'\t')) {
        raw_cmd.remove_prefix(1);
    }
    if (raw_cmd.empty()) {
        return {};
    }

    std::wstring candidate;
    if (raw_cmd.front() == L'"') {
        raw_cmd.remove_prefix(1);
        const size_t close_quote = raw_cmd.find(L'"');
        if (close_quote != std::wstring_view::npos) {
            candidate.assign(raw_cmd.substr(0, close_quote));
        }
    } else {
        const size_t space = raw_cmd.find(L' ');
        candidate.assign(space != std::wstring_view::npos ? raw_cmd.substr(0, space) : raw_cmd);
    }

    if (candidate.empty()) {
        return {};
    }
    candidate = os::ProcessLauncher::ExpandEnvStrings(candidate);
    return FileExistsNotDirectory(candidate) ? candidate : std::wstring{};
}

[[nodiscard]] std::wstring TryReadRegistryCommandExecutable(HKEY root, const wchar_t* subkey) {
    wchar_t buf[1024]{};
    DWORD cb = sizeof(buf);
    const LSTATUS st = ::RegGetValueW(
        root,
        subkey,
        nullptr,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
        nullptr,
        buf,
        &cb);
    if (st != ERROR_SUCCESS || buf[0] == L'\0') {
        return {};
    }
    return ExtractExecutableFromRegistryCommand(buf);
}

[[nodiscard]] bool TryResolveAppExecLinkTarget(
    const std::wstring& path,
    std::wstring& out_target_exe,
    std::wstring& out_aumid) noexcept {
    out_target_exe.clear();
    out_aumid.clear();
    if (path.empty()) {
        return false;
    }

    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }

    HANDLE h_file = ::CreateFileW(
        path.c_str(),
        0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (h_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    alignas(uint64_t) uint8_t reparse_buf[4096]{};
    DWORD bytes_ret = 0;
    const BOOL ok = ::DeviceIoControl(
        h_file,
        FSCTL_GET_REPARSE_POINT,
        nullptr,
        0,
        reparse_buf,
        static_cast<DWORD>(sizeof(reparse_buf)),
        &bytes_ret,
        nullptr);
    ::CloseHandle(h_file);

    if (!ok || bytes_ret <= 12) {
        return false;
    }

    uint32_t reparse_tag = 0;
    std::memcpy(&reparse_tag, reparse_buf, sizeof(reparse_tag));
    constexpr uint32_t kIoReparseTagAppExecLink = 0x8000001Bu;
    if (reparse_tag != kIoReparseTagAppExecLink) {
        return false;
    }

    // IO_REPARSE_TAG_APPEXECLINK payload starts at byte 12 (8-byte header + 4-byte version):
    // [0] PackageFamilyName\0 [1] AppUserModelId\0 [2] TargetExePath\0
    const wchar_t* wptr = reinterpret_cast<const wchar_t*>(reparse_buf + 12);
    const size_t max_wchars = (bytes_ret - 12) / sizeof(wchar_t);
    std::vector<std::wstring> parts;
    parts.reserve(4);
    size_t cur_start = 0;
    for (size_t i = 0; i < max_wchars; ++i) {
        if (wptr[i] == L'\0') {
            if (i > cur_start) {
                parts.emplace_back(wptr + cur_start, i - cur_start);
            } else {
                parts.emplace_back();
            }
            cur_start = i + 1;
            if (parts.size() >= 3) {
                break;
            }
        }
    }

    if (parts.size() >= 3) {
        out_aumid = std::move(parts[1]);
        out_target_exe = std::move(parts[2]);
        return !out_target_exe.empty() || !out_aumid.empty();
    }
    return false;
}

[[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractShellMenuExecutableIconBitmap(
    core::RenderEngine* render_engine,
    const std::wstring& exe_path,
    int icon_index = 0) {
    if (render_engine == nullptr || !render_engine->IsInitialized() || exe_path.empty()) {
        return nullptr;
    }

    static std::mutex s_icon_cache_mutex;
    static std::unordered_map<std::wstring, core::CpuBitmapData> s_cpu_icon_cache;

    core::CpuBitmapData cpu_data{};
    {
        std::lock_guard<std::mutex> lock(s_icon_cache_mutex);
        auto it = s_cpu_icon_cache.find(exe_path);
        if (it != s_cpu_icon_cache.end()) {
            cpu_data = it->second;
        }
    }

    if (!cpu_data.IsValid()) {
        std::wstring resolved_target_exe;
        std::wstring resolved_aumid;
        const bool is_app_exec_alias =
            TryResolveAppExecLinkTarget(exe_path, resolved_target_exe, resolved_aumid);
        const std::wstring& effective_exe =
            (!resolved_target_exe.empty() && FileExistsNotDirectory(resolved_target_exe))
                ? resolved_target_exe
                : exe_path;

        HICON hicon = nullptr;
        if (FAILED(::SHDefExtractIconW(effective_exe.c_str(), icon_index, 0, &hicon, nullptr, 32)) ||
            hicon == nullptr) {
            HICON extracted_large = nullptr;
            if (::ExtractIconExW(effective_exe.c_str(), icon_index, &extracted_large, nullptr, 1) > 0 &&
                extracted_large != nullptr) {
                hicon = extracted_large;
            }
        }

        if (hicon == nullptr && !is_app_exec_alias) {
            SHFILEINFOW sfi{};
            if (::SHGetFileInfoW(
                    effective_exe.c_str(),
                    0,
                    &sfi,
                    sizeof(sfi),
                    SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
                sfi.hIcon != nullptr) {
                hicon = sfi.hIcon;
            }
        }

        if (hicon != nullptr) {
            auto cpu_res = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, 32);
            ::DestroyIcon(hicon);
            if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
                cpu_data = std::move(cpu_res.Value());
            }
        }

        // If MSIX package executable had no embedded Win32 RT_GROUP_ICON, probe Assets\*.png
        if (!cpu_data.IsValid() && !resolved_target_exe.empty()) {
            const std::wstring pkg_dir = SafeExtractParentPath(resolved_target_exe);
            if (!pkg_dir.empty()) {
                static constexpr const wchar_t* kAssetRelPaths[] = {
                    L"Assets\\Square44x44Logo.targetsize-32_altform-unplated.png",
                    L"Assets\\Square44x44Logo.targetsize-64_altform-unplated.png",
                    L"Assets\\Square44x44Logo.targetsize-32.png",
                    L"Assets\\Square44x44Logo.scale-200.png",
                    L"Assets\\StoreLogo.scale-200.png",
                };
                for (const wchar_t* rel : kAssetRelPaths) {
                    const std::wstring png_path = SafeJoinPath(pkg_dir, rel);
                    if (FileExistsNotDirectory(png_path)) {
                        auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                            png_path, 32, 32);
                        if (wic_res.IsOk() && wic_res.Value().IsValid()) {
                            cpu_data = std::move(wic_res.Value());
                            break;
                        }
                    }
                }
            }
        }

        // If MSIX App Execution Alias provides an AUMID, extract via shell:AppsFolder\<AUMID>
        if (!cpu_data.IsValid() && !resolved_aumid.empty()) {
            IconExtractionRequest aumid_req{};
            aumid_req.path_or_aumid = resolved_aumid;
            aumid_req.is_uwp_aumid = true;
            aumid_req.target_size_px = 32;
            aumid_req.suppress_auto_overlays = true;
            aumid_req.allow_content_thumbnail = false;
            auto aumid_res = IconExtractionPipeline::ExtractIconCpuBitmapSync(aumid_req);
            if (aumid_res.IsOk() && aumid_res.Value().IsValid()) {
                cpu_data = std::move(aumid_res.Value());
            }
        }

        if (!cpu_data.IsValid()) {
            IconExtractionRequest req{};
            req.path_or_aumid = effective_exe;
            req.item_kind = ShellItemKind::File;
            req.target_size_px = 32;
            req.suppress_auto_overlays = true;
            req.allow_content_thumbnail = false;
            auto pipe_res = IconExtractionPipeline::ExtractIconCpuBitmapSync(req);
            if (pipe_res.IsOk() && pipe_res.Value().IsValid()) {
                cpu_data = std::move(pipe_res.Value());
            }
        }

        if (cpu_data.IsValid()) {
            std::lock_guard<std::mutex> lock(s_icon_cache_mutex);
            if (s_cpu_icon_cache.size() >= 64) {
                s_cpu_icon_cache.clear();
            }
            s_cpu_icon_cache.emplace(exe_path, cpu_data);
        }
    }

    if (!cpu_data.IsValid()) {
        return nullptr;
    }

    auto bmp_res = render_engine->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        cpu_data.stride,
        cpu_data.pixels_pbgra.data());
    if (bmp_res.IsError() || !bmp_res.Value()) {
        return nullptr;
    }
    return bmp_res.Value();
}

// ============================================================================
// "Send to" ("发送到") Submenu Discovery, Icon Extraction & DropTarget Invocation
// ============================================================================

struct ScopedFailCriticalErrorsGuard {
    DWORD old_mode{0};
    BOOL active{FALSE};

    ScopedFailCriticalErrorsGuard() noexcept {
        active = ::SetThreadErrorMode(SEM_FAILCRITICALERRORS, &old_mode);
    }

    ~ScopedFailCriticalErrorsGuard() noexcept {
        if (active != FALSE) {
            (void)::SetThreadErrorMode(old_mode, nullptr);
        }
    }

    ScopedFailCriticalErrorsGuard(const ScopedFailCriticalErrorsGuard&) = delete;
    ScopedFailCriticalErrorsGuard& operator=(const ScopedFailCriticalErrorsGuard&) = delete;
};

[[nodiscard]] std::wstring ToLowerWideCopy(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    return out;
}

[[nodiscard]] std::wstring ExtractLeafFileName(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    const size_t slash = path.find_last_of(L"\\/");
    return std::wstring(slash != std::wstring_view::npos ? path.substr(slash + 1) : path);
}

[[nodiscard]] std::wstring BuildQuotedPathsArgumentString(std::span<const std::wstring> paths) {
    std::wstring out;
    for (const auto& p : paths) {
        if (p.empty()) {
            continue;
        }
        const std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(p);
        if (clean.empty()) {
            continue;
        }
        if (!out.empty()) {
            out.push_back(L' ');
        }
        out.push_back(L'"');
        out.append(clean);
        if (clean.back() == L'\\') {
            out.push_back(L'\\');
        }
        out.push_back(L'"');
    }
    return out;
}

[[nodiscard]] bool CheckLocalSendToTargetExists(const std::wstring& cand_path) noexcept {
    if (cand_path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(
        os::FileSystemUtils::ToExtendedLengthPath(cand_path).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = ::GetLastError();
        return err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        std::wstring alias_exe;
        std::wstring alias_aumid;
        if (TryResolveAppExecLinkTarget(cand_path, alias_exe, alias_aumid) && !alias_exe.empty()) {
            const DWORD target_attrs = ::GetFileAttributesW(
                os::FileSystemUtils::ToExtendedLengthPath(alias_exe).c_str());
            if (target_attrs == INVALID_FILE_ATTRIBUTES) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                    return false;
                }
            }
        }
    }
    return true;
}

[[nodiscard]] bool ResolveExistingSendToTargetPath(
    const ParsedBinaryLnk& parsed,
    std::wstring& out_effective_target) {
    constexpr uint32_t kSldfHasDarwinId = 0x00001000u;
    out_effective_target = parsed.target_path;

    if (!parsed.aumid.empty() ||
        (parsed.link_flags & kSldfHasDarwinId) != 0 ||
        parsed.target_path.empty() ||
        IsVirtualShellNodePath(parsed.target_path) ||
        parsed.target_path.find(L"::") != std::wstring::npos ||
        parsed.target_is_remote ||
        parsed.target_path.starts_with(L"\\\\")) {
        return true;
    }

    if (CheckLocalSendToTargetExists(parsed.target_path)) {
        return true;
    }

    // Handle 32-bit shortcuts whose EnvironmentVariableDataBlock stored "%ProgramFiles%\..."
    const std::wstring pf64 = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles%\\");
    const std::wstring pfx86 = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles(x86)%\\");
    if (!pf64.empty() && !pfx86.empty() && !EqualsIgnoreCaseWide(pf64, pfx86) &&
        parsed.target_path.size() > pf64.size() &&
        EqualsIgnoreCaseWide(std::wstring_view(parsed.target_path).substr(0, pf64.size()), pf64)) {
        std::wstring alt_x86 = pfx86 + parsed.target_path.substr(pf64.size());
        if (CheckLocalSendToTargetExists(alt_x86)) {
            out_effective_target = std::move(alt_x86);
            return true;
        }
    }

    return false;
}

[[nodiscard]] std::wstring ResolveLocalSendExecutablePath() {
    static std::mutex s_ls_mutex;
    static ULONGLONG s_last_probe_tick = 0;
    static std::wstring s_cached_ls_exe;

    std::lock_guard<std::mutex> lock(s_ls_mutex);
    const ULONGLONG now_tick = ::GetTickCount64();
    if (s_last_probe_tick != 0 && (now_tick - s_last_probe_tick) < 3000) {
        return s_cached_ls_exe;
    }
    s_last_probe_tick = now_tick;

    if (!s_cached_ls_exe.empty() &&
        FileExistsNotDirectory(s_cached_ls_exe) &&
        CheckLocalSendToTargetExists(s_cached_ls_exe)) {
        return s_cached_ls_exe;
    }
    s_cached_ls_exe.clear();

    static constexpr const wchar_t* kCandidateEnvPaths[] = {
        L"%ProgramFiles%\\LocalSend\\localsend_app.exe",
        L"%LOCALAPPDATA%\\Programs\\LocalSend\\localsend_app.exe",
        L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\localsend_app.exe",
        L"%ProgramFiles(x86)%\\LocalSend\\localsend_app.exe",
    };
    for (const wchar_t* raw : kCandidateEnvPaths) {
        std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(raw);
        if (FileExistsNotDirectory(expanded) && CheckLocalSendToTargetExists(expanded)) {
            s_cached_ls_exe = std::move(expanded);
            return s_cached_ls_exe;
        }
    }

    static const struct {
        HKEY root;
        const wchar_t* subkey;
    } kAppPathKeys[] = {
        {HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\localsend_app.exe"},
        {HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\localsend_app.exe"},
    };
    for (const auto& rk : kAppPathKeys) {
        std::wstring hit = TryReadRegistryCommandExecutable(rk.root, rk.subkey);
        if (!hit.empty() && CheckLocalSendToTargetExists(hit)) {
            s_cached_ls_exe = std::move(hit);
            return s_cached_ls_exe;
        }
    }

    wchar_t found_buf[MAX_PATH]{};
    const DWORD len = ::SearchPathW(nullptr, L"localsend_app.exe", nullptr, MAX_PATH, found_buf, nullptr);
    if (len > 0 && len < MAX_PATH) {
        std::wstring cand(found_buf, len);
        if (FileExistsNotDirectory(cand) && CheckLocalSendToTargetExists(cand)) {
            s_cached_ls_exe = std::move(cand);
            return s_cached_ls_exe;
        }
    }

    return {};
}

[[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractSendToShortcutBitmapIcon(
    core::RenderEngine* render_engine,
    const std::wstring& lnk_path,
    const ParsedBinaryLnk& parsed,
    const std::wstring& effective_target) {
    if (render_engine == nullptr || !render_engine->IsInitialized() || lnk_path.empty()) {
        return nullptr;
    }

    static std::mutex s_sendto_icon_mutex;
    static std::unordered_map<std::wstring, core::CpuBitmapData> s_sendto_cpu_cache;

    core::CpuBitmapData cpu_data{};
    {
        std::lock_guard<std::mutex> lock(s_sendto_icon_mutex);
        auto it = s_sendto_cpu_cache.find(lnk_path);
        if (it != s_sendto_cpu_cache.end()) {
            cpu_data = it->second;
        }
    }

    if (!cpu_data.IsValid()) {
        if (!parsed.icon_location.empty() && !parsed.icon_is_remote) {
            std::wstring icon_loc = parsed.icon_location;
            if (icon_loc.size() >= 2 && icon_loc.front() == L'"' && icon_loc.back() == L'"') {
                icon_loc = icon_loc.substr(1, icon_loc.size() - 2);
            }
            icon_loc = os::ProcessLauncher::ExpandEnvStrings(icon_loc);
            if (!icon_loc.empty()) {
                HICON hicon = nullptr;
                if (FAILED(::SHDefExtractIconW(icon_loc.c_str(), parsed.icon_index, 0, &hicon, nullptr, 32)) ||
                    hicon == nullptr) {
                    HICON extracted_large = nullptr;
                    if (::ExtractIconExW(icon_loc.c_str(), parsed.icon_index, &extracted_large, nullptr, 1) > 0 &&
                        extracted_large != nullptr) {
                        hicon = extracted_large;
                    }
                }
                if (hicon != nullptr) {
                    auto cpu_res = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, 32);
                    ::DestroyIcon(hicon);
                    if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
                        cpu_data = std::move(cpu_res.Value());
                    }
                } else if (parsed.icon_index == 0 && FileExistsNotDirectory(icon_loc)) {
                    auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(icon_loc, 32, 32);
                    if (wic_res.IsOk() && wic_res.Value().IsValid()) {
                        cpu_data = std::move(wic_res.Value());
                    }
                }
            }
        }

        if (!cpu_data.IsValid() &&
            parsed.icon_location.empty() &&
            parsed.icon_index == 0 &&
            !effective_target.empty() &&
            !parsed.target_is_remote &&
            !IsVirtualShellNodePath(effective_target) &&
            (parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            if (auto exe_bmp = ExtractShellMenuExecutableIconBitmap(render_engine, effective_target, 0)) {
                return exe_bmp;
            }
        }

        if (!cpu_data.IsValid()) {
            IconExtractionRequest req{};
            req.path_or_aumid = lnk_path;
            req.item_kind = ShellItemKind::ShortcutLnk;
            req.target_size_px = 32;
            req.suppress_auto_overlays = true;
            req.allow_content_thumbnail = false;
            auto pipe_res = IconExtractionPipeline::ExtractIconCpuBitmapSync(req);
            if (pipe_res.IsOk() && pipe_res.Value().IsValid()) {
                cpu_data = std::move(pipe_res.Value());
            }
        }

        if (cpu_data.IsValid()) {
            std::lock_guard<std::mutex> lock(s_sendto_icon_mutex);
            if (s_sendto_cpu_cache.size() >= 64) {
                s_sendto_cpu_cache.clear();
            }
            s_sendto_cpu_cache.emplace(lnk_path, cpu_data);
        }
    }

    if (!cpu_data.IsValid()) {
        return nullptr;
    }

    auto bmp_res = render_engine->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        cpu_data.stride,
        cpu_data.pixels_pbgra.data());
    return (bmp_res.IsOk() && bmp_res.Value()) ? bmp_res.Value() : nullptr;
}

[[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractRemovableDriveBitmapIcon(
    core::RenderEngine* render_engine,
    const wchar_t* drive_root,
    const wchar_t* vol_name) {
    if (render_engine == nullptr || !render_engine->IsInitialized() || drive_root == nullptr) {
        return nullptr;
    }

    const std::wstring cache_key =
        std::wstring(drive_root) + L"|" + (vol_name != nullptr ? vol_name : L"");

    static std::mutex s_drv_icon_mutex;
    static std::unordered_map<std::wstring, core::CpuBitmapData> s_drv_cpu_cache;

    core::CpuBitmapData cpu_data{};
    {
        std::lock_guard<std::mutex> lock(s_drv_icon_mutex);
        auto it = s_drv_cpu_cache.find(cache_key);
        if (it != s_drv_cpu_cache.end()) {
            cpu_data = it->second;
        }
    }

    if (!cpu_data.IsValid()) {
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(drive_root, 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
            sfi.hIcon != nullptr) {
            auto cpu_res = core::TextureResourcePool::ConvertHIconToCpuPixels(sfi.hIcon, 32);
            ::DestroyIcon(sfi.hIcon);
            if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
                cpu_data = std::move(cpu_res.Value());
            }
        }
        if (cpu_data.IsValid()) {
            std::lock_guard<std::mutex> lock(s_drv_icon_mutex);
            if (s_drv_cpu_cache.size() >= 32) {
                s_drv_cpu_cache.clear();
            }
            s_drv_cpu_cache.emplace(cache_key, cpu_data);
        }
    }

    if (!cpu_data.IsValid()) {
        return nullptr;
    }

    auto bmp_res = render_engine->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        cpu_data.stride,
        cpu_data.pixels_pbgra.data());
    return (bmp_res.IsOk() && bmp_res.Value()) ? bmp_res.Value() : nullptr;
}

[[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ExtractSendToDesktopShortcutBitmapIcon(
    core::RenderEngine* render_engine) {
    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return nullptr;
    }

    static std::mutex s_desk_icon_mutex;
    static core::CpuBitmapData s_desk_cpu_cache{};
    static bool s_desk_probed = false;

    bool probed = false;
    core::CpuBitmapData cpu_data{};
    {
        std::lock_guard<std::mutex> lock(s_desk_icon_mutex);
        probed = s_desk_probed;
        if (probed) {
            cpu_data = s_desk_cpu_cache;
        }
    }

    if (!probed) {
        HICON hicon = nullptr;
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                L".DeskLink",
                FILE_ATTRIBUTE_NORMAL,
                &sfi,
                sizeof(sfi),
                SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_LARGEICON) != 0 &&
            sfi.hIcon != nullptr) {
            hicon = sfi.hIcon;
        }
        if (hicon == nullptr) {
            SHSTOCKICONINFO sii{};
            sii.cbSize = sizeof(sii);
            if (SUCCEEDED(::SHGetStockIconInfo(
                    SIID_DESKTOPPC, SHGSI_ICON | SHGSI_LARGEICON, &sii)) &&
                sii.hIcon != nullptr) {
                hicon = sii.hIcon;
            }
        }
        if (hicon != nullptr) {
            auto cpu_res = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, 32);
            ::DestroyIcon(hicon);
            if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
                cpu_data = std::move(cpu_res.Value());
            }
        }

        std::lock_guard<std::mutex> lock(s_desk_icon_mutex);
        s_desk_probed = true;
        if (cpu_data.IsValid()) {
            s_desk_cpu_cache = cpu_data;
        }
    }

    if (!cpu_data.IsValid()) {
        return nullptr;
    }

    auto bmp_res = render_engine->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        cpu_data.stride,
        cpu_data.pixels_pbgra.data());
    return (bmp_res.IsOk() && bmp_res.Value()) ? bmp_res.Value() : nullptr;
}

void InvokeSendToLnkTargetAsync(
    core::ThreadPool* thread_pool,
    FileOperationEngine* file_op,
    HWND owner_hwnd,
    std::wstring lnk_path,
    ParsedBinaryLnk parsed,
    std::wstring effective_target,
    bool is_bluetooth,
    std::vector<std::wstring> phys_paths) {
    if (lnk_path.empty() || phys_paths.empty()) {
        return;
    }

    SubmitPersistentShellMenuStaTask(
        thread_pool,
        [file_op,
         owner_hwnd,
         lnk_path = std::move(lnk_path),
         parsed = std::move(parsed),
         effective_target = std::move(effective_target),
         is_bluetooth,
         phys_paths = std::move(phys_paths)]() mutable noexcept {
            try {
                ScopedFailCriticalErrorsGuard err_guard{};
                bool dropped_ok = false;

                std::vector<PIDLIST_ABSOLUTE> pidls;
                pidls.reserve(phys_paths.size());
                for (const auto& p : phys_paths) {
                    if (p.empty()) {
                        continue;
                    }
                    const std::wstring clean_p = os::FileSystemUtils::StripExtendedLengthPrefix(p);
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(::SHParseDisplayName(clean_p.c_str(), nullptr, &pidl, 0, nullptr)) &&
                        pidl != nullptr) {
                        pidls.push_back(pidl);
                    } else {
                        pidl = ::ILCreateFromPathW(clean_p.c_str());
                        if (pidl != nullptr) {
                            pidls.push_back(pidl);
                        }
                    }
                }

                if (!pidls.empty()) {
                    Microsoft::WRL::ComPtr<IShellItemArray> item_array;
                    if (SUCCEEDED(::SHCreateShellItemArrayFromIDLists(
                            static_cast<UINT>(pidls.size()),
                            const_cast<PCIDLIST_ABSOLUTE_ARRAY>(pidls.data()),
                            &item_array)) &&
                        item_array) {
                        Microsoft::WRL::ComPtr<IDataObject> data_obj;
                        if (SUCCEEDED(item_array->BindToHandler(
                                nullptr,
                                BHID_DataObject,
                                IID_PPV_ARGS(&data_obj))) &&
                            data_obj) {
                            Microsoft::WRL::ComPtr<IShellItem> send_target_item;
                            if (SUCCEEDED(::SHCreateItemFromParsingName(
                                    lnk_path.c_str(),
                                    nullptr,
                                    IID_PPV_ARGS(&send_target_item))) &&
                                send_target_item) {
                                Microsoft::WRL::ComPtr<IDropTarget> drop_target;
                                if (SUCCEEDED(send_target_item->BindToHandler(
                                        nullptr,
                                        BHID_SFUIObject,
                                        IID_PPV_ARGS(&drop_target))) &&
                                    drop_target) {
                                    ::AllowSetForegroundWindow(ASFW_ANY);
                                    POINTL pt{0, 0};
                                    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
                                    if (SUCCEEDED(drop_target->DragEnter(
                                            data_obj.Get(), MK_LBUTTON, pt, &effect))) {
                                        if (effect != DROPEFFECT_NONE) {
                                            if (SUCCEEDED(drop_target->Drop(
                                                    data_obj.Get(), 0, pt, &effect))) {
                                                dropped_ok = true;
                                            } else {
                                                (void)drop_target->DragLeave();
                                            }
                                        } else {
                                            (void)drop_target->DragLeave();
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                for (PIDLIST_ABSOLUTE pidl : pidls) {
                    ::CoTaskMemFree(pidl);
                }

                if (dropped_ok) {
                    return;
                }

                // Fallback when IDropTarget is unavailable or rejects the drop
                if (is_bluetooth) {
                    os::LaunchRequest req{};
                    req.kind = os::LaunchTargetKind::Win32App;
                    req.target = !effective_target.empty() ? effective_target : L"fsquirt.exe";
                    req.arguments = L"-send";
                    os::ProcessLauncher::LaunchAsync(std::move(req));
                    return;
                }

                const std::wstring quoted_args = BuildQuotedPathsArgumentString(phys_paths);
                if (!parsed.aumid.empty()) {
                    os::ProcessLauncher::LaunchUwpByAumidAsync(parsed.aumid, quoted_args);
                    return;
                }

                if (!effective_target.empty() &&
                    (parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                    file_op != nullptr) {
                    file_op->CopyItemsAsync(
                        std::move(phys_paths),
                        std::move(effective_target),
                        SanitizeOwnerHwnd(owner_hwnd));
                    return;
                }

                std::wstring full_args = parsed.arguments;
                if (!full_args.empty() && !quoted_args.empty()) {
                    full_args.push_back(L' ');
                }
                full_args.append(quoted_args);

                os::LaunchRequest req{};
                req.kind = os::LaunchTargetKind::Win32App;
                req.target = !effective_target.empty() ? effective_target : lnk_path;
                req.arguments = std::move(full_args);
                req.working_dir = !parsed.working_dir.empty()
                                      ? parsed.working_dir
                                      : SafeExtractParentPath(req.target);
                req.run_as_admin = parsed.run_as_admin;
                req.show_cmd = parsed.show_cmd;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            } catch (...) {
            }
        });
}

} // namespace

// ============================================================================
// NativeContextMenuHost Lifecycle & Static Utilities
// ============================================================================

NativeContextMenuHost::~NativeContextMenuHost() {
    Shutdown();
}

bool NativeContextMenuHost::Initialize(
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    core::ThreadPool* thread_pool,
    DesktopNamespaceModel* desktop_model,
    PinnedItemsManager* pinned_manager,
    FileOperationEngine* file_op_engine,
    const ui::PopupMenuServices& popup_services) {
    config_center_ = config_center;
    event_bus_ = event_bus;
    thread_pool_ = thread_pool;
    desktop_model_ = desktop_model;
    pinned_manager_ = pinned_manager;
    file_op_engine_ = file_op_engine;
    popup_services_ = popup_services;

    if (popup_services_.render_engine != nullptr && popup_services_.brush_cache != nullptr) {
        ui::PopupMenuWindow::InitializeShared(popup_services_);
        ui::MessageDialogServices dlg_services{};
        dlg_services.render_engine = popup_services_.render_engine;
        dlg_services.brush_cache = popup_services_.brush_cache;
        dlg_services.theme_manager = popup_services_.theme_manager;
        dlg_services.event_bus = (popup_services_.event_bus != nullptr) ? popup_services_.event_bus : event_bus_;
        ui::MessageDialogWindow::InitializeShared(dlg_services);
    }

    // Background pre-warm: scan third-party context menu catalog (registry + MSIX manifests)
    // and ShellNew types off the UI thread so the very first file right-click is warm.
    if (thread_pool_ != nullptr) {
        static std::once_flag s_context_menu_prewarm_once;
        std::call_once(s_context_menu_prewarm_once, [pool = thread_pool_]() {
            pool->SubmitMta([]() {
                ShellContextExtensionManager::Instance().Prewarm();
                (void)GetCachedShellNewTypes();
            });
        });
    }
    return true;
}

void NativeContextMenuHost::Shutdown() noexcept {
    ui::MessageDialogWindow::ShutdownShared();
    ui::PopupMenuWindow::ShutdownShared();
    popup_services_ = {};
    file_op_engine_ = nullptr;
    pinned_manager_ = nullptr;
    desktop_model_ = nullptr;
    thread_pool_ = nullptr;
    event_bus_ = nullptr;
    config_center_ = nullptr;
}

std::optional<LRESULT> NativeContextMenuHost::HandleMenuMessage(
    HWND /*hwnd*/,
    UINT /*msg*/,
    WPARAM /*wparam*/,
    LPARAM /*lparam*/) noexcept {
    return std::nullopt;
}

namespace {

std::vector<ui::PopupMenuItem> BuildNewSubmenuItemsInternal(
    core::RenderEngine* render_engine,
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    DesktopNamespaceModel* desktop_model,
    FileOperationEngine* file_op,
    HWND owner_hwnd,
    const std::wstring& folder_path,
    std::function<void(const std::wstring& created_path)> on_new_item_created) {
    std::vector<ui::PopupMenuItem> sub;
    const std::wstring effective_folder = os::FileSystemUtils::StripExtendedLengthPrefix(folder_path);
    if (effective_folder.empty() || IsVirtualShellNodePath(effective_folder)) {
        return sub;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    auto make_type_bitmap_icon = [render_engine](
                                     std::wstring_view ext_or_name,
                                     uint32_t attrs) -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
        if (render_engine == nullptr || !render_engine->IsInitialized()) {
            return nullptr;
        }
        auto cpu_res = IconExtractionPipeline::ExtractCachedTypeIconByAttributes(
            ext_or_name, attrs, 24);
        if (cpu_res.IsError() || !cpu_res.Value().IsValid()) {
            return nullptr;
        }
        const auto& cpu = cpu_res.Value();
        auto bmp_res = render_engine->CreateBitmapFromMemory(
            cpu.width, cpu.height, cpu.stride, cpu.pixels_pbgra.data());
        if (bmp_res.IsError() || !bmp_res.Value()) {
            return nullptr;
        }
        return bmp_res.Value();
    };

    ui::PopupMenuItem new_folder{};
    new_folder.label = is_en ? L"Folder" : ZhUiC(L"文件夹");
    new_folder.shortcut_hint = L"Ctrl+Shift+N";
    new_folder.icon = core::FluentIconGlyph::NewFolder;
    new_folder.owned_bitmap_icon = make_type_bitmap_icon(L"folder", FILE_ATTRIBUTE_DIRECTORY);
    new_folder.on_invoke = [file_op, new_item_cb = on_new_item_created, dest = effective_folder, owner_hwnd, is_en]() {
        if (file_op == nullptr) {
            return;
        }
        file_op->CreateNewItemAsync(
            dest,
            is_en ? L"New folder" : ZhUiC(L"新建文件夹"),
            true,
            SanitizeOwnerHwnd(owner_hwnd),
            [new_item_cb](Result<FileOperationOutcome> res) {
                if (res.IsOk() && !res.Value().created_or_affected_paths.empty() && new_item_cb) {
                    new_item_cb(res.Value().created_or_affected_paths.front());
                }
            });
    };
    sub.push_back(std::move(new_folder));

    ui::PopupMenuItem new_shortcut{};
    new_shortcut.label = is_en ? L"Shortcut" : ZhUiC(L"快捷方式");
    new_shortcut.icon = core::FluentIconGlyph::ShortcutArrow;
    new_shortcut.on_invoke = [dest = effective_folder]() {
        std::wstring wizard_target = dest;
        if (!wizard_target.empty() && wizard_target.back() != L'\\') {
            wizard_target.push_back(L'\\');
        }
        os::LaunchRequest req{};
        req.kind = os::LaunchTargetKind::Win32App;
        req.target = L"rundll32.exe";
        req.arguments = L"appwiz.cpl,NewLinkHere " + wizard_target;
        req.working_dir = dest;
        os::ProcessLauncher::LaunchAsync(std::move(req));
    };
    sub.push_back(std::move(new_shortcut));

    sub.push_back(ui::PopupMenuItem::Separator());

    ui::PopupMenuItem new_txt{};
    new_txt.label = is_en ? L"Text Document" : ZhUiC(L"文本文档");
    new_txt.shortcut_hint = L".txt";
    new_txt.icon = core::FluentIconGlyph::Document;
    new_txt.owned_bitmap_icon = make_type_bitmap_icon(L".txt", FILE_ATTRIBUTE_NORMAL);
    new_txt.on_invoke = [file_op, new_item_cb = on_new_item_created, dest = effective_folder, owner_hwnd, is_en]() {
        if (file_op == nullptr) {
            return;
        }
        file_op->CreateNewItemAsync(
            dest,
            is_en ? L"New Text Document.txt" : ZhUiC(L"新建文本文档.txt"),
            false,
            SanitizeOwnerHwnd(owner_hwnd),
            [new_item_cb](Result<FileOperationOutcome> res) {
                if (res.IsOk() && !res.Value().created_or_affected_paths.empty() && new_item_cb) {
                    new_item_cb(res.Value().created_or_affected_paths.front());
                }
            });
    };
    sub.push_back(std::move(new_txt));

    for (const auto& sn : GetCachedShellNewTypes()) {
        ui::PopupMenuItem sn_item{};
        sn_item.label = sn.type_label;
        sn_item.shortcut_hint = sn.ext;
        sn_item.icon = (sn.ext == L".zip") ? core::FluentIconGlyph::ZipFolder
                                           : core::FluentIconGlyph::Document;
        sn_item.owned_bitmap_icon = make_type_bitmap_icon(sn.ext, FILE_ATTRIBUTE_NORMAL);
        sn_item.on_invoke = [thread_pool,
                             event_bus,
                             desktop_model,
                             file_op,
                             dest = effective_folder,
                             spec = sn,
                             owner_hwnd,
                             new_item_cb = on_new_item_created]() mutable {
            CreateTemplatedShellNewFileAsync(
                thread_pool,
                event_bus,
                desktop_model,
                file_op,
                std::move(dest),
                std::move(spec),
                SanitizeOwnerHwnd(owner_hwnd),
                std::move(new_item_cb));
        };
        sub.push_back(std::move(sn_item));
    }

    return sub;
}

} // namespace

std::vector<ui::PopupMenuItem> NativeContextMenuHost::BuildNewSubmenuItems(
    HWND owner_hwnd,
    const std::wstring& folder_path,
    std::function<void(const std::wstring& created_path)> on_new_item_created) {
    return BuildNewSubmenuItemsInternal(
        popup_services_.render_engine,
        thread_pool_,
        event_bus_,
        desktop_model_,
        file_op_engine_,
        owner_hwnd,
        folder_path,
        std::move(on_new_item_created));
}

void NativeContextMenuHost::InvokeFormatDriveDialog(
    core::ThreadPool* thread_pool,
    HWND owner_hwnd,
    wchar_t drive_letter) {
    InvokeNativeFormatDriveDialog(thread_pool, owner_hwnd, drive_letter);
}

namespace {

// Native Windows 11 zipfldr.dll COM handlers (verified on Win11 24H2/26H2):
// - Compress to > ZIP File:           {888DCA60-FC0A-11CF-8F0F-00C04FD7D062}
// - Compress to > 7z File:            {21DEF7E5-832F-44D1-9109-E1161753B062}
// - Compress to > TAR File:           {3DA1A190-B430-49F5-86BF-765D29F7B9F0}
// - Compress to > Additional options: {812EE37B-5065-4C14-B0D1-A2266454B0C1}
// - Extract all (CompressedFolder):   {B8CDCB65-B1BF-4B42-9428-1DFDB7EE92AF}
// - Extract all (ArchiveFolder):      {EE07CEF5-3441-4CFB-870A-4002C724783A}
constexpr CLSID kClsidZipCompressCommand = {
    0x888DCA60, 0xFC0A, 0x11CF, {0x8F, 0x0F, 0x00, 0xC0, 0x4F, 0xD7, 0xD0, 0x62}};
constexpr CLSID kClsidSevenZipCompressCommand = {
    0x21DEF7E5, 0x832F, 0x44D1, {0x91, 0x09, 0xE1, 0x16, 0x17, 0x53, 0xB0, 0x62}};
constexpr CLSID kClsidTarCompressCommand = {
    0x3DA1A190, 0xB430, 0x49F5, {0x86, 0xBF, 0x76, 0x5D, 0x29, 0xF7, 0xB9, 0xF0}};
constexpr CLSID kClsidCompressWizardCommand = {
    0x812EE37B, 0x5065, 0x4C14, {0xB0, 0xD1, 0xA2, 0x26, 0x64, 0x54, 0xB0, 0xC1}};
constexpr CLSID kClsidZipExtractMenuHandler = {
    0xB8CDCB65, 0xB1BF, 0x4B42, {0x94, 0x28, 0x1D, 0xFD, 0xB7, 0xEE, 0x92, 0xAF}};
constexpr CLSID kClsidArchiveExtractMenuHandler = {
    0xEE07CEF5, 0x3441, 0x4CFB, {0x87, 0x0A, 0x40, 0x02, 0xC7, 0x24, 0x78, 0x3A}};

[[nodiscard]] bool IsInprocComClsidRegistered(const wchar_t* clsid_braced) noexcept {
    if (clsid_braced == nullptr || clsid_braced[0] == L'\0') {
        return false;
    }
    wchar_t subkey[96]{};
    const int n = ::swprintf_s(subkey, L"CLSID\\%ls\\InprocServer32", clsid_braced);
    if (n <= 0) {
        return false;
    }
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CLASSES_ROOT, subkey, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    ::RegCloseKey(hkey);
    return true;
}

struct NativeArchiveCapabilities {
    bool has_zip_compress{false};
    bool has_7z_compress{false};
    bool has_tar_compress{false};
    bool has_wizard_compress{false};
    bool has_zip_extract{false};
    bool has_archive_extract{false};
};

[[nodiscard]] const NativeArchiveCapabilities& GetNativeArchiveCapabilities() noexcept {
    static const NativeArchiveCapabilities caps = []() noexcept {
        NativeArchiveCapabilities c{};
        c.has_zip_compress = IsInprocComClsidRegistered(L"{888DCA60-FC0A-11CF-8F0F-00C04FD7D062}");
        c.has_7z_compress = IsInprocComClsidRegistered(L"{21DEF7E5-832F-44D1-9109-E1161753B062}");
        c.has_tar_compress = IsInprocComClsidRegistered(L"{3DA1A190-B430-49F5-86BF-765D29F7B9F0}");
        c.has_wizard_compress = IsInprocComClsidRegistered(L"{812EE37B-5065-4C14-B0D1-A2266454B0C1}");
        c.has_zip_extract = IsInprocComClsidRegistered(L"{B8CDCB65-B1BF-4B42-9428-1DFDB7EE92AF}");
        c.has_archive_extract = IsInprocComClsidRegistered(L"{EE07CEF5-3441-4CFB-870A-4002C724783A}");
        return c;
    }();
    return caps;
}

[[nodiscard]] bool HasCommonPhysicalParent(std::span<const std::wstring> raw_paths) {
    if (raw_paths.empty()) {
        return false;
    }
    std::wstring common_parent;
    for (const auto& raw_p : raw_paths) {
        if (raw_p.empty() || IsVirtualShellNodePath(raw_p) || IsDriveRootPath(raw_p)) {
            return false;
        }
        std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(raw_p);
        while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
            clean.pop_back();
        }
        if (clean.empty() || IsVirtualShellNodePath(clean) || IsDriveRootPath(clean)) {
            return false;
        }
        const std::wstring parent = SafeExtractParentPath(clean);
        const std::wstring leaf = ExtractLeafFileName(clean);
        if (parent.empty() || leaf.empty()) {
            return false;
        }
        if (common_parent.empty()) {
            common_parent = parent;
        } else if (!ArePathsEqualCaseAware(common_parent, parent)) {
            return false;
        }
    }
    return !common_parent.empty();
}

HRESULT SehInvokeNativeExplorerCommand(
    REFCLSID clsid,
    IShellItemArray* items) noexcept {
    IExplorerCommand* cmd = nullptr;
    HRESULT hr = E_FAIL;
    __try {
        hr = ::CoCreateInstance(
            clsid,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IExplorerCommand,
            reinterpret_cast<void**>(&cmd));
        if (FAILED(hr) || cmd == nullptr) {
            return hr;
        }
        hr = cmd->Invoke(items, nullptr);
        cmd->Release();
        cmd = nullptr;
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (cmd != nullptr) {
            cmd->Release();
        }
        return E_FAIL;
    }
}

// Fallback for Windows 11 builds without Velocity feature 61023838 (21H2/22H2/23H2/early 24H2),
// where CLSID_ZipSendTo ({888DCA60-...}) exposes IDropTarget but not IExplorerCommand.
HRESULT SehInvokeZipSendToDropTarget(IDataObject* data_obj) noexcept {
    IDropTarget* drop_target = nullptr;
    HRESULT hr = E_FAIL;
    __try {
        hr = ::CoCreateInstance(
            kClsidZipCompressCommand,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IDropTarget,
            reinterpret_cast<void**>(&drop_target));
        if (FAILED(hr) || drop_target == nullptr) {
            return hr;
        }
        POINTL pt{0, 0};
        DWORD effect = DROPEFFECT_COPY;
        hr = drop_target->DragEnter(data_obj, 0, pt, &effect);
        if (SUCCEEDED(hr)) {
            effect = DROPEFFECT_COPY;
            hr = drop_target->Drop(data_obj, 0, pt, &effect);
        }
        drop_target->Release();
        drop_target = nullptr;
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (drop_target != nullptr) {
            drop_target->Release();
        }
        return E_FAIL;
    }
}

HRESULT SehInvokeNativeExtractContextMenu(
    REFCLSID clsid,
    IDataObject* data_obj) noexcept {
    IShellExtInit* ext_init = nullptr;
    IContextMenu* cm = nullptr;
    HMENU hmenu = nullptr;
    HRESULT hr = E_FAIL;
    __try {
        hr = ::CoCreateInstance(
            clsid,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_IShellExtInit,
            reinterpret_cast<void**>(&ext_init));
        if (FAILED(hr) || ext_init == nullptr) {
            return hr;
        }
        hr = ext_init->Initialize(nullptr, data_obj, nullptr);
        if (FAILED(hr)) {
            ext_init->Release();
            ext_init = nullptr;
            return hr;
        }
        hr = ext_init->QueryInterface(IID_IContextMenu, reinterpret_cast<void**>(&cm));
        ext_init->Release();
        ext_init = nullptr;
        if (FAILED(hr) || cm == nullptr) {
            return hr;
        }
        hmenu = ::CreatePopupMenu();
        if (hmenu == nullptr) {
            cm->Release();
            cm = nullptr;
            return E_OUTOFMEMORY;
        }
        hr = cm->QueryContextMenu(hmenu, 0, 1, 100, CMF_NORMAL);
        if (SUCCEEDED(hr)) {
            CMINVOKECOMMANDINFOEX ici{};
            ici.cbSize = sizeof(ici);
            ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_ASYNCOK;
            ici.hwnd = nullptr;
            ici.lpVerb = "extract";
            ici.lpVerbW = L"extract";
            ici.nShow = SW_SHOWNORMAL;
            hr = cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
        }
        ::DestroyMenu(hmenu);
        hmenu = nullptr;
        cm->Release();
        cm = nullptr;
        return hr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (hmenu != nullptr) {
            ::DestroyMenu(hmenu);
        }
        if (cm != nullptr) {
            cm->Release();
        }
        if (ext_init != nullptr) {
            ext_init->Release();
        }
        return E_FAIL;
    }
}

} // namespace

bool NativeContextMenuHost::IsExtractableArchivePath(std::wstring_view path) noexcept {
    if (path.empty() || IsVirtualShellNodePath(path) || IsDriveRootPath(path)) {
        return false;
    }
    const auto& caps = GetNativeArchiveCapabilities();
    if (!caps.has_zip_extract && !caps.has_archive_extract) {
        return false;
    }
    std::wstring lower(ExtractLeafFileName(os::FileSystemUtils::StripExtendedLengthPrefix(path)));
    for (wchar_t& ch : lower) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    if (lower.ends_with(L".zip")) {
        return caps.has_zip_extract || caps.has_archive_extract;
    }
    if (!caps.has_archive_extract) {
        return false;
    }
    return lower.ends_with(L".7z") ||
           lower.ends_with(L".tar") ||
           lower.ends_with(L".tgz") ||
           lower.ends_with(L".tbz2") ||
           lower.ends_with(L".txz") ||
           lower.ends_with(L".tzst") ||
           lower.ends_with(L".rar") ||
           lower.ends_with(L".gz") ||
           lower.ends_with(L".bz2") ||
           lower.ends_with(L".xz") ||
           lower.ends_with(L".zst");
}

void NativeContextMenuHost::CompressPathsToArchiveAsync(
    core::ThreadPool* thread_pool,
    std::vector<std::wstring> paths,
    BuiltinArchiveFormat format) {
    if (!HasCommonPhysicalParent(paths)) {
        return;
    }

    CLSID target_clsid = kClsidZipCompressCommand;
    switch (format) {
        case BuiltinArchiveFormat::Zip:
            target_clsid = kClsidZipCompressCommand;
            break;
        case BuiltinArchiveFormat::SevenZip:
            target_clsid = kClsidSevenZipCompressCommand;
            break;
        case BuiltinArchiveFormat::Tar:
            target_clsid = kClsidTarCompressCommand;
            break;
        case BuiltinArchiveFormat::AdditionalOptions:
            target_clsid = kClsidCompressWizardCommand;
            break;
    }

    SubmitPersistentShellMenuStaTask(
        thread_pool,
        [paths = std::move(paths), target_clsid, format]() mutable noexcept {
            try {
                ScopedFailCriticalErrorsGuard err_guard{};
                struct PidlListGuard {
                    std::vector<PCIDLIST_ABSOLUTE> pidls;
                    ~PidlListGuard() noexcept {
                        for (PCIDLIST_ABSOLUTE pidl : pidls) {
                            ::CoTaskMemFree(const_cast<PIDLIST_ABSOLUTE>(pidl));
                        }
                    }
                } guard;
                guard.pidls.reserve(paths.size());
                for (const auto& raw_p : paths) {
                    std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(raw_p);
                    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
                        clean.pop_back();
                    }
                    if (clean.empty()) {
                        continue;
                    }
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(::SHParseDisplayName(clean.c_str(), nullptr, &pidl, 0, nullptr)) &&
                        pidl != nullptr) {
                        guard.pidls.push_back(pidl);
                    }
                }
                if (guard.pidls.empty()) {
                    return;
                }

                IShellItemArray* item_array = nullptr;
                const HRESULT hr_arr = ::SHCreateShellItemArrayFromIDLists(
                    static_cast<UINT>(guard.pidls.size()),
                    guard.pidls.data(),
                    &item_array);
                if (FAILED(hr_arr) || item_array == nullptr) {
                    return;
                }

                const HRESULT hr_cmd = SehInvokeNativeExplorerCommand(target_clsid, item_array);
                if (FAILED(hr_cmd) && format == BuiltinArchiveFormat::Zip) {
                    IDataObject* data_obj = nullptr;
                    if (SUCCEEDED(item_array->BindToHandler(
                            nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj))) &&
                        data_obj != nullptr) {
                        (void)SehInvokeZipSendToDropTarget(data_obj);
                        data_obj->Release();
                    }
                }

                item_array->Release();
            } catch (...) {
            }
        });
}

void NativeContextMenuHost::ExtractArchiveToSubfolderAsync(
    core::ThreadPool* thread_pool,
    std::wstring archive_path) {
    std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(archive_path);
    while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    if (!IsExtractableArchivePath(clean)) {
        return;
    }

    const bool is_zip = (ToLowerExt(clean) == L".zip");

    SubmitPersistentShellMenuStaTask(
        thread_pool,
        [clean = std::move(clean), is_zip]() mutable noexcept {
            try {
                ScopedFailCriticalErrorsGuard err_guard{};
                IShellItem* item = nullptr;
                if (FAILED(::SHCreateItemFromParsingName(
                        clean.c_str(), nullptr, IID_PPV_ARGS(&item))) ||
                    item == nullptr) {
                    return;
                }
                IDataObject* data_obj = nullptr;
                const HRESULT hr_do = item->BindToHandler(
                    nullptr, BHID_DataObject, IID_PPV_ARGS(&data_obj));
                item->Release();
                if (FAILED(hr_do) || data_obj == nullptr) {
                    return;
                }

                const auto& caps = GetNativeArchiveCapabilities();
                if (is_zip) {
                    HRESULT hr = E_FAIL;
                    if (caps.has_zip_extract) {
                        hr = SehInvokeNativeExtractContextMenu(
                            kClsidZipExtractMenuHandler, data_obj);
                    }
                    if (FAILED(hr) && caps.has_archive_extract) {
                        (void)SehInvokeNativeExtractContextMenu(
                            kClsidArchiveExtractMenuHandler, data_obj);
                    }
                } else if (caps.has_archive_extract) {
                    (void)SehInvokeNativeExtractContextMenu(
                        kClsidArchiveExtractMenuHandler, data_obj);
                }

                data_obj->Release();
            } catch (...) {
            }
        });
}

std::optional<ui::PopupMenuItem> NativeContextMenuHost::BuildCompressToSubmenuItem(
    std::span<const std::wstring> selected_paths,
    core::ThreadPool* thread_pool) {
    if (!HasCommonPhysicalParent(selected_paths)) {
        return std::nullopt;
    }

    const auto& caps = GetNativeArchiveCapabilities();
    if (!caps.has_zip_compress && !caps.has_7z_compress &&
        !caps.has_tar_compress && !caps.has_wizard_compress) {
        return std::nullopt;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    auto shared_paths = std::make_shared<std::vector<std::wstring>>(
        selected_paths.begin(), selected_paths.end());

    ui::PopupMenuItem compress_sub{};
    compress_sub.label = is_en ? L"Compress to" : ZhUiC(L"压缩为");
    compress_sub.icon = core::FluentIconGlyph::ZipFolder;

    auto add_fmt = [&](std::wstring label, BuiltinArchiveFormat fmt) {
        ui::PopupMenuItem it{};
        it.label = std::move(label);
        it.icon = core::FluentIconGlyph::ZipFolder;
        it.on_invoke = [thread_pool, shared_paths, fmt]() {
            CompressPathsToArchiveAsync(thread_pool, *shared_paths, fmt);
        };
        compress_sub.submenu_items.push_back(std::move(it));
    };

    if (caps.has_zip_compress) {
        add_fmt(is_en ? L"ZIP file" : ZhUiC(L"ZIP 文件"), BuiltinArchiveFormat::Zip);
    }
    if (caps.has_7z_compress) {
        add_fmt(is_en ? L"7z file" : ZhUiC(L"7z 文件"), BuiltinArchiveFormat::SevenZip);
    }
    if (caps.has_tar_compress) {
        add_fmt(is_en ? L"TAR file" : ZhUiC(L"TAR 文件"), BuiltinArchiveFormat::Tar);
    }
    if (caps.has_wizard_compress) {
        if (!compress_sub.submenu_items.empty()) {
            ui::PopupMenuItem sep{};
            sep.is_separator = true;
            compress_sub.submenu_items.push_back(std::move(sep));
        }
        add_fmt(
            is_en ? L"Additional options" : ZhUiC(L"其他选项"),
            BuiltinArchiveFormat::AdditionalOptions);
    }
    return compress_sub;
}

std::optional<ui::PopupMenuItem> NativeContextMenuHost::BuildExtractAllMenuItem(
    const std::wstring& archive_path,
    core::ThreadPool* thread_pool) {
    if (!IsExtractableArchivePath(archive_path)) {
        return std::nullopt;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::PopupMenuItem ext_it{};
    ext_it.label = is_en ? L"Extract all" : ZhUiC(L"全部解压缩");
    ext_it.icon = core::FluentIconGlyph::ZipFolder;
    ext_it.on_invoke = [thread_pool, archive_path]() {
        ExtractArchiveToSubfolderAsync(thread_pool, archive_path);
    };
    return ext_it;
}

void NativeContextMenuHost::LaunchTerminalInDirectory(
    std::wstring directory_path,
    bool run_as_admin) {
    std::wstring clean_dir = os::FileSystemUtils::StripExtendedLengthPrefix(directory_path);
    const bool unsafe_dir =
        clean_dir.find(L'"') != std::wstring::npos ||
        std::any_of(clean_dir.begin(), clean_dir.end(), [](wchar_t ch) noexcept {
            return ch < 0x20 || ch == 0x7F;
        });
    if (unsafe_dir) {
        clean_dir.clear();
    }
    wchar_t wt_path[MAX_PATH]{};
    const DWORD wt_found = ::SearchPathW(nullptr, L"wt.exe", nullptr, MAX_PATH, wt_path, nullptr);

    auto escape_for_wt_win_dir = [](std::wstring_view raw) {
        std::wstring out;
        out.reserve(raw.size() + 4);
        for (const wchar_t ch : raw) {
            // wt.exe splits subcommands on ';' even inside quotes; escape as '\;'
            if (ch == L';') {
                out += L"\\;";
            } else {
                out.push_back(ch);
            }
        }
        if (out.ends_with(L'\\')) {
            out.push_back(L'.');
        }
        return out;
    };

    auto quote_win32_arg = [](std::wstring_view raw, bool escape_wt_semicolon) {
        std::wstring out;
        out.reserve(raw.size() + 8);
        out.push_back(L'"');
        size_t backslashes = 0;
        for (const wchar_t ch : raw) {
            if (ch == L'\\') {
                ++backslashes;
            } else if (ch == L'"') {
                out.append(backslashes * 2 + 1, L'\\');
                out.push_back(L'"');
                backslashes = 0;
            } else if (escape_wt_semicolon && ch == L';') {
                out.append(backslashes, L'\\');
                backslashes = 0;
                out += L"\\;";
            } else {
                out.append(backslashes, L'\\');
                backslashes = 0;
                out.push_back(ch);
            }
        }
        out.append(backslashes * 2, L'\\');
        out.push_back(L'"');
        return out;
    };

    os::LaunchRequest req{};
    req.kind = os::LaunchTargetKind::Win32App;
    req.run_as_admin = run_as_admin;

    // For WSL paths, open the target distribution's native Linux shell directly in the matching
    // POSIX directory (zero UNC/Z: drive workarounds). Use --distribution instead of -d so wt.exe
    // never confuses it with its own -d (--startingDirectory) option.
    std::wstring wsl_distro;
    std::wstring wsl_posix;
    if (!clean_dir.empty() && TryParseLinuxWslPath(clean_dir, &wsl_distro, &wsl_posix)) {
        req.working_dir = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
        if (wt_found > 0 && wt_found < MAX_PATH) {
            req.target = wt_path;
            req.arguments = L"wsl.exe --distribution " + quote_win32_arg(wsl_distro, true) +
                            L" --cd " + quote_win32_arg(wsl_posix, true);
        } else {
            req.target = L"wsl.exe";
            req.arguments = L"--distribution " + quote_win32_arg(wsl_distro, false) +
                            L" --cd " + quote_win32_arg(wsl_posix, false);
        }
        os::ProcessLauncher::LaunchAsync(std::move(req));
        return;
    }

    if (IsLinuxWslRootPath(clean_dir) || IsUncHostRootPath(clean_dir)) {
        clean_dir.clear();
    }

    req.working_dir = clean_dir;
    if (wt_found > 0 && wt_found < MAX_PATH) {
        req.target = wt_path;
        if (!clean_dir.empty()) {
            req.arguments = L"-d \"" + escape_for_wt_win_dir(clean_dir) + L"\"";
        }
    } else {
        req.target = L"powershell.exe";
    }
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

bool NativeContextMenuHost::IsNetworkUncPath(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    return IconExtractionPipeline::AnalyzePathRemoteCharacteristics(path).is_remote;
}

std::vector<std::wstring> NativeContextMenuHost::ReadClipboardDropPaths(HWND owner_hwnd) {
    std::vector<std::wstring> paths;
    if (::IsClipboardFormatAvailable(CF_HDROP) == FALSE) {
        return paths;
    }
    if (::OpenClipboard(SanitizeOwnerHwnd(owner_hwnd)) == FALSE) {
        return paths;
    }
    HANDLE h_data = ::GetClipboardData(CF_HDROP);
    if (h_data != nullptr) {
        HDROP hdrop = static_cast<HDROP>(::GlobalLock(h_data));
        if (hdrop != nullptr) {
            const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
            paths.reserve((std::min)(count, 4096u));
            for (UINT i = 0; i < count && i < 4096u; ++i) {
                const UINT chars = ::DragQueryFileW(hdrop, i, nullptr, 0);
                if (chars > 0) {
                    std::wstring p(static_cast<size_t>(chars) + 1, L'\0');
                    const UINT copied = ::DragQueryFileW(hdrop, i, p.data(), chars + 1);
                    p.resize(copied);
                    if (!p.empty()) {
                        paths.push_back(std::move(p));
                    }
                }
            }
            ::GlobalUnlock(h_data);
        }
    }
    ::CloseClipboard();
    return paths;
}

namespace {

std::vector<ui::PopupMenuItem> BuildSendToSubmenuChildren(
    std::span<const std::wstring> selected_paths,
    HWND owner_hwnd,
    core::ThreadPool* thread_pool,
    FileOperationEngine* file_op_engine,
    DesktopNamespaceModel* desktop_model,
    core::RenderEngine* render_engine) {
    if (selected_paths.empty()) {
        return {};
    }

    ScopedFailCriticalErrorsGuard err_guard{};

    std::vector<std::wstring> phys_paths;
    phys_paths.reserve(selected_paths.size());
    bool has_directory = false;
    bool all_shortcuts = true;

    for (const auto& raw_p : selected_paths) {
        if (raw_p.empty() || IsVirtualShellNodePath(raw_p) || IsDriveRootPath(raw_p)) {
            continue;
        }
        std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(raw_p);
        while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
            clean.pop_back();
        }
        if (clean.empty() || IsVirtualShellNodePath(clean) || IsDriveRootPath(clean)) {
            continue;
        }

        const std::wstring ext = ToLowerExt(clean);
        if (ext != L".lnk" && ext != L".url") {
            all_shortcuts = false;
        }

        if (!has_directory) {
            const bool is_remote =
                IconExtractionPipeline::AnalyzePathRemoteCharacteristics(clean).is_remote;
            if (!is_remote) {
                const DWORD attrs = ::GetFileAttributesW(
                    os::FileSystemUtils::ToExtendedLengthPath(clean).c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    has_directory = true;
                }
            } else if (raw_p.ends_with(L'\\') || raw_p.ends_with(L'/') || ext.empty()) {
                has_directory = true;
            }
        }

        phys_paths.push_back(std::move(clean));
    }

    if (phys_paths.empty()) {
        return {};
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::vector<ui::PopupMenuItem> submenu_items;

    // 1. Desktop (create shortcut)
    if (!all_shortcuts && file_op_engine != nullptr) {
        std::wstring desktop_dir;
        if (desktop_model != nullptr && !desktop_model->GetPersonalDesktopPath().empty()) {
            desktop_dir = os::FileSystemUtils::StripExtendedLengthPrefix(
                desktop_model->GetPersonalDesktopPath().wstring());
        }
        if (desktop_dir.empty()) {
            PWSTR kf_desk = nullptr;
            if (SUCCEEDED(::SHGetKnownFolderPath(
                    FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &kf_desk)) &&
                kf_desk != nullptr) {
                desktop_dir = os::FileSystemUtils::StripExtendedLengthPrefix(kf_desk);
            }
            if (kf_desk != nullptr) {
                ::CoTaskMemFree(kf_desk);
            }
        }

        if (!desktop_dir.empty()) {
            ui::PopupMenuItem desk_sc{};
            desk_sc.label = is_en ? L"Desktop (create shortcut)" : ZhUiC(L"桌面快捷方式");
            desk_sc.icon = core::FluentIconGlyph::DesktopMonitor;
            desk_sc.owned_bitmap_icon = ExtractSendToDesktopShortcutBitmapIcon(render_engine);
            desk_sc.on_invoke = [file_op_engine,
                                 paths = phys_paths,
                                 dest = std::move(desktop_dir),
                                 owner_hwnd]() mutable {
                if (file_op_engine != nullptr) {
                    file_op_engine->CreateShortcutsAsync(
                        std::move(paths),
                        std::move(dest),
                        SanitizeOwnerHwnd(owner_hwnd));
                }
            };
            submenu_items.push_back(std::move(desk_sc));
        }
    }

    // 2. Scan %APPDATA%\Microsoft\Windows\SendTo (FOLDERID_SendTo) for valid .lnk items
    bool found_localsend = false;
    {
        std::wstring sendto_dir;
        PWSTR kf_sendto = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(
                FOLDERID_SendTo, KF_FLAG_DEFAULT, nullptr, &kf_sendto)) &&
            kf_sendto != nullptr) {
            sendto_dir = os::FileSystemUtils::StripExtendedLengthPrefix(kf_sendto);
        }
        if (kf_sendto != nullptr) {
            ::CoTaskMemFree(kf_sendto);
        }
        if (sendto_dir.empty()) {
            sendto_dir = os::ProcessLauncher::ExpandEnvStrings(
                L"%APPDATA%\\Microsoft\\Windows\\SendTo");
        }

        if (!sendto_dir.empty()) {
            struct RawSendToLnkFile {
                std::wstring stem;
                std::wstring full_path;
            };
            std::vector<RawSendToLnkFile> raw_lnks;

            WIN32_FIND_DATAW fd{};
            const std::wstring pattern =
                os::FileSystemUtils::ToExtendedLengthPath(SafeJoinPath(sendto_dir, L"*"));
            HANDLE h_find = ::FindFirstFileExW(
                pattern.c_str(),
                FindExInfoBasic,
                &fd,
                FindExSearchNameMatch,
                nullptr,
                FIND_FIRST_EX_LARGE_FETCH);
            if (h_find != INVALID_HANDLE_VALUE) {
                do {
                    const std::wstring_view fname(fd.cFileName);
                    if (fname == L"." || fname == L"..") {
                        continue;
                    }
                    if ((fd.dwFileAttributes &
                         (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
                        continue;
                    }
                    if (fname.size() <= 4 || ToLowerExt(fname) != L".lnk") {
                        continue;
                    }
                    std::wstring stem(fname.substr(0, fname.size() - 4));
                    std::wstring full = SafeJoinPath(sendto_dir, fname);
                    if (!stem.empty() && !full.empty()) {
                        raw_lnks.push_back(RawSendToLnkFile{std::move(stem), std::move(full)});
                    }
                } while (::FindNextFileW(h_find, &fd) != FALSE);
                ::FindClose(h_find);
            }

            std::sort(
                raw_lnks.begin(),
                raw_lnks.end(),
                [](const RawSendToLnkFile& a, const RawSendToLnkFile& b) noexcept {
                    return ::_wcsicmp(a.stem.c_str(), b.stem.c_str()) < 0;
                });

            for (auto& entry : raw_lnks) {
                ParsedBinaryLnk parsed{};
                if (!IconExtractionPipeline::ParseLnkBinaryInMemory(entry.full_path, parsed)) {
                    continue;
                }

                std::wstring effective_target;
                if (!ResolveExistingSendToTargetPath(parsed, effective_target)) {
                    continue;
                }

                const std::wstring stem_lower = ToLowerWideCopy(entry.stem);
                const std::wstring target_leaf = ExtractLeafFileName(effective_target);

                if (stem_lower.find(L"localsend") != std::wstring::npos ||
                    EqualsIgnoreCaseWide(target_leaf, L"localsend_app.exe") ||
                    EqualsIgnoreCaseWide(target_leaf, L"localsend.exe")) {
                    found_localsend = true;
                }

                const bool is_bluetooth =
                    EqualsIgnoreCaseWide(target_leaf, L"fsquirt.exe") ||
                    stem_lower.find(L"bluetooth") != std::wstring::npos ||
                    entry.stem.find(L"蓝牙") != std::wstring::npos ||
                    entry.stem.find(L"藍牙") != std::wstring::npos;

                if (is_bluetooth && has_directory) {
                    continue;
                }

                ui::PopupMenuItem lnk_item{};
                lnk_item.label = is_bluetooth
                                     ? (is_en ? L"Bluetooth device" : ZhUiC(L"蓝牙文件传送"))
                                     : entry.stem;
                lnk_item.owned_bitmap_icon = ExtractSendToShortcutBitmapIcon(
                    render_engine,
                    entry.full_path,
                    parsed,
                    effective_target);
                lnk_item.icon = is_bluetooth
                                    ? core::FluentIconGlyph::Bluetooth
                                    : ((parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0
                                           ? core::FluentIconGlyph::Folder
                                           : core::FluentIconGlyph::ShortcutArrow);
                lnk_item.on_invoke = [thread_pool,
                                      file_op_engine,
                                      owner_hwnd,
                                      lnk_path = std::move(entry.full_path),
                                      parsed_copy = std::move(parsed),
                                      eff_target = std::move(effective_target),
                                      is_bluetooth,
                                      paths = phys_paths]() mutable {
                    InvokeSendToLnkTargetAsync(
                        thread_pool,
                        file_op_engine,
                        owner_hwnd,
                        std::move(lnk_path),
                        std::move(parsed_copy),
                        std::move(eff_target),
                        is_bluetooth,
                        std::move(paths));
                };
                submenu_items.push_back(std::move(lnk_item));
            }
        }
    }

    // 3. Fallback LocalSend probe when not already present in SendTo folder
    if (!found_localsend) {
        std::wstring ls_exe = ResolveLocalSendExecutablePath();
        if (!ls_exe.empty()) {
            ui::PopupMenuItem ls_item{};
            ls_item.label = L"LocalSend";
            ls_item.icon = core::FluentIconGlyph::Devices;
            ls_item.owned_bitmap_icon = ExtractShellMenuExecutableIconBitmap(render_engine, ls_exe, 0);
            ls_item.on_invoke = [exe = std::move(ls_exe), paths = phys_paths]() {
                os::LaunchRequest req{};
                req.kind = os::LaunchTargetKind::Win32App;
                req.target = exe;
                req.arguments = BuildQuotedPathsArgumentString(paths);
                req.working_dir = SafeExtractParentPath(exe);
                os::ProcessLauncher::LaunchAsync(std::move(req));
            };
            submenu_items.push_back(std::move(ls_item));
        }
    }

    // 4. Dynamically enumerate ready removable drives (USB flash drives / mounted SD cards)
    if (file_op_engine != nullptr) {
        std::vector<ui::PopupMenuItem> removable_items;
        const DWORD drive_mask = ::GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if ((drive_mask & (1u << i)) == 0) {
                continue;
            }
            const wchar_t letter = static_cast<wchar_t>(L'A' + i);
            const wchar_t root[4] = {letter, L':', L'\\', L'\0'};
            if (::GetDriveTypeW(root) != DRIVE_REMOVABLE) {
                continue;
            }

            wchar_t vol_name[MAX_PATH + 1]{};
            if (::GetVolumeInformationW(
                    root, vol_name, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0) == FALSE) {
                continue;
            }

            std::wstring label = (vol_name[0] != L'\0')
                                     ? std::wstring(vol_name)
                                     : std::wstring(is_en ? L"Removable Disk" : ZhUiC(L"可移动磁盘"));
            label.append(L" (");
            label.push_back(letter);
            label.append(L":)");

            ui::PopupMenuItem drv_item{};
            drv_item.label = std::move(label);
            drv_item.icon = core::FluentIconGlyph::UsbDrive;
            drv_item.owned_bitmap_icon = ExtractRemovableDriveBitmapIcon(render_engine, root, vol_name);
            drv_item.on_invoke = [file_op_engine,
                                  paths = phys_paths,
                                  dest_root = std::wstring(root),
                                  owner_hwnd]() mutable {
                if (file_op_engine != nullptr) {
                    file_op_engine->CopyItemsAsync(
                        std::move(paths),
                        std::move(dest_root),
                        SanitizeOwnerHwnd(owner_hwnd));
                }
            };
            removable_items.push_back(std::move(drv_item));
        }

        if (!removable_items.empty()) {
            if (!submenu_items.empty()) {
                submenu_items.push_back(ui::PopupMenuItem::Separator());
            }
            for (auto& rm_it : removable_items) {
                submenu_items.push_back(std::move(rm_it));
            }
        }
    }

    return submenu_items;
}

} // namespace

std::optional<ui::PopupMenuItem> NativeContextMenuHost::BuildSendToSubmenuItem(
    std::span<const std::wstring> selected_paths,
    HWND owner_hwnd,
    core::ThreadPool* thread_pool,
    FileOperationEngine* file_op_engine,
    DesktopNamespaceModel* desktop_model,
    core::RenderEngine* render_engine) {
    if (selected_paths.empty()) {
        return std::nullopt;
    }

    std::vector<std::wstring> candidate_paths;
    candidate_paths.reserve(selected_paths.size());
    for (const auto& raw_p : selected_paths) {
        if (raw_p.empty() || IsVirtualShellNodePath(raw_p) || IsDriveRootPath(raw_p)) {
            continue;
        }
        std::wstring clean = os::FileSystemUtils::StripExtendedLengthPrefix(raw_p);
        while (clean.size() > 3 && (clean.back() == L'\\' || clean.back() == L'/')) {
            clean.pop_back();
        }
        if (!clean.empty() && !IsVirtualShellNodePath(clean) && !IsDriveRootPath(clean)) {
            candidate_paths.push_back(std::move(clean));
        }
    }
    if (candidate_paths.empty()) {
        return std::nullopt;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::PopupMenuItem send_to{};
    send_to.label = is_en ? L"Send to" : ZhUiC(L"发送到");
    send_to.icon = core::FluentIconGlyph::Send;
    send_to.submenu_builder = [paths = std::move(candidate_paths),
                               owner_hwnd,
                               thread_pool,
                               file_op_engine,
                               desktop_model,
                               render_engine]() {
        return BuildSendToSubmenuChildren(
            paths, owner_hwnd, thread_pool, file_op_engine, desktop_model, render_engine);
    };
    return send_to;
}

// ============================================================================
// Object-Specific Item Context Menus (Objects 3, 4, 5, 6, 7, 8, 9, 10, 11)
// ============================================================================

bool NativeContextMenuHost::ShowItemContextMenu(
    HWND owner_hwnd,
    PointI screen_pt,
    std::span<const std::wstring> selected_paths,
    const ContextMenuCallbacks& callbacks,
    bool shift_extended) {
    std::vector<ui::PopupMenuItem> menu_items = BuildItemContextMenuItems(
        owner_hwnd,
        screen_pt,
        selected_paths,
        callbacks,
        shift_extended);
    if (menu_items.empty()) {
        return false;
    }
    return ui::PopupMenuWindow::Shared().ShowAtScreenPoint(
        SanitizeOwnerHwnd(owner_hwnd),
        screen_pt,
        std::move(menu_items));
}

std::vector<ui::PopupMenuItem> NativeContextMenuHost::BuildItemContextMenuItems(
    HWND owner_hwnd,
    PointI screen_pt,
    std::span<const std::wstring> selected_paths,
    const ContextMenuCallbacks& callbacks,
    bool shift_extended) {
    std::vector<ui::PopupMenuItem> menu_items;
    if (selected_paths.empty()) {
        return menu_items;
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // Copy services and callbacks by value for non-blocking popup invocation safety
    core::ConfigCenter* config_center = config_center_;
    DesktopNamespaceModel* desktop_model = desktop_model_;
    PinnedItemsManager* pinned_mgr = pinned_manager_;
    FileOperationEngine* file_op = file_op_engine_;
    core::EventBus* event_bus = event_bus_;
    core::ThreadPool* thread_pool = thread_pool_;
    core::RenderEngine* render_engine = popup_services_.render_engine;
    (void)screen_pt;

    auto append_separator_if_needed = [](std::vector<ui::PopupMenuItem>& target_items) {
        if (!target_items.empty() && !target_items.back().is_separator) {
            target_items.push_back(ui::PopupMenuItem::Separator());
        }
    };

    auto append_cloud_pin_items =
        [is_en, thread_pool, event_bus, refresh_cb = callbacks.on_refresh,
         append_separator_if_needed](
            std::vector<ui::PopupMenuItem>& target_items,
            const std::vector<std::wstring>& candidate_paths) {
            if (candidate_paths.empty() || CloudSyncRootManager::GetCachedSyncRoots().empty()) {
                return;
            }
            constexpr size_t kMaxSyncCloudProbeCount = 64u;
            const bool is_large_selection = (candidate_paths.size() > kMaxSyncCloudProbeCount);

            std::vector<std::wstring> filtered_paths;
            if (!is_large_selection) {
                filtered_paths.reserve(candidate_paths.size());
            }
            bool any_cloud_item = false;
            bool can_pin_always = false;
            bool can_free_space = false;

            const size_t probe_limit = (std::min)(candidate_paths.size(), kMaxSyncCloudProbeCount);
            for (size_t idx = 0; idx < probe_limit; ++idx) {
                const auto& raw_p = candidate_paths[idx];
                if (raw_p.empty() ||
                    IsVirtualShellNodePath(raw_p) ||
                    CloudSyncRootManager::IsExactSyncRootPath(raw_p) ||
                    !CloudSyncRootManager::MatchSyncRoot(raw_p).has_value() ||
                    os::DriveStorageUtils::IsPathOnReadOnlyVolume(raw_p)) {
                    continue;
                }
                const DWORD attrs = ::GetFileAttributesW(
                    os::FileSystemUtils::ToExtendedLengthPath(raw_p).c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES ||
                    CloudSyncRootManager::IsExcludedCloudAttributes(attrs)) {
                    continue;
                }
                any_cloud_item = true;
                if (!is_large_selection) {
                    filtered_paths.push_back(raw_p);
                }

                const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const bool is_pinned = (attrs & CloudSyncRootManager::kAttrPinned) != 0;
                const bool is_unhydrated =
                    (attrs & (FILE_ATTRIBUTE_OFFLINE |
                              CloudSyncRootManager::kAttrRecallOnOpen |
                              CloudSyncRootManager::kAttrRecallOnDataAccess)) != 0;
                if (is_dir || !is_pinned) {
                    can_pin_always = true;
                }
                if (is_dir || is_pinned || !is_unhydrated) {
                    can_free_space = true;
                }
                if (is_large_selection && can_pin_always && can_free_space) {
                    break;
                }
            }

            if (!any_cloud_item) {
                return;
            }
            if (is_large_selection) {
                // Unprobed tail items in a >64 selection may have mixed pin/hydration states;
                // offer both actions and let SetPinStateForPaths filter per-item on MTA.
                can_pin_always = true;
                can_free_space = true;
            }
            if (!can_pin_always && !can_free_space) {
                return;
            }

            auto shared_cloud_paths = is_large_selection
                ? std::make_shared<std::vector<std::wstring>>(candidate_paths)
                : std::make_shared<std::vector<std::wstring>>(std::move(filtered_paths));

            auto dispatch_pin_op =
                [thread_pool, event_bus, refresh_cb, shared_cloud_paths](
                    bool always_keep) {
                    const bool run_async = (thread_pool != nullptr && thread_pool->IsRunning());
                    auto work = [shared_cloud_paths, always_keep, event_bus, refresh_cb, run_async]() {
                        (void)CloudSyncRootManager::SetPinStateForPaths(*shared_cloud_paths, always_keep);
                        if (refresh_cb) {
                            if (event_bus != nullptr) {
                                event_bus->PostCallbackToMainThread(refresh_cb);
                            } else if (!run_async) {
                                refresh_cb();
                            }
                        }
                    };
                    if (run_async) {
                        thread_pool->SubmitMta(std::move(work));
                    } else {
                        work();
                    }
                };

            append_separator_if_needed(target_items);
            if (can_pin_always) {
                ui::PopupMenuItem pin_it{};
                pin_it.label = is_en ? L"Always keep on this device" : ZhUiC(L"始终保留在此设备上");
                pin_it.icon = core::FluentIconGlyph::CloudDownload;
                pin_it.on_invoke = [dispatch_pin_op]() { dispatch_pin_op(true); };
                target_items.push_back(std::move(pin_it));
            }
            if (can_free_space) {
                ui::PopupMenuItem free_it{};
                free_it.label = is_en ? L"Free up space" : ZhUiC(L"释放空间");
                free_it.icon = core::FluentIconGlyph::Cloud;
                free_it.on_invoke = [dispatch_pin_op]() { dispatch_pin_op(false); };
                target_items.push_back(std::move(free_it));
            }
        };

    auto append_third_party_extensions =
        [config_center, owner_hwnd, render_engine, event_bus, desktop_model, shift_extended,
         refresh_cb = callbacks.on_refresh, append_separator_if_needed](
            std::vector<ui::PopupMenuItem>& target_items,
            std::vector<std::wstring> ext_paths,
            bool is_drive_root,
            bool all_directories,
            bool all_files) {
            if (ext_paths.empty()) {
                return;
            }
            ShellExtensionQueryContext qctx{};
            qctx.paths = std::move(ext_paths);
            qctx.is_background = false;
            qctx.is_desktop_background = false;
            qctx.is_drive_root = is_drive_root;
            qctx.all_directories = all_directories;
            qctx.all_files = all_files;
            qctx.shift_held = shift_extended;
            qctx.owner_hwnd = SanitizeOwnerHwnd(owner_hwnd);
            qctx.render_engine = render_engine;
            qctx.event_bus = event_bus;
            qctx.desktop_model = desktop_model;
            qctx.on_refresh_cb = refresh_cb;
            if (config_center != nullptr) {
                qctx.config = config_center->GetConfig().file_manager;
            }
            auto ext_items = ShellContextExtensionManager::Instance().QueryMenuItems(qctx);
            if (!ext_items.empty()) {
                append_separator_if_needed(target_items);
                for (auto& it : ext_items) {
                    target_items.push_back(std::move(it));
                }
            }
        };

    const bool in_file_manager = callbacks.is_in_file_manager;
    const bool in_search_results = callbacks.is_in_search_results;
    auto open_folder_cb = callbacks.on_open_folder_in_host;
    auto before_mut_cb = callbacks.on_before_file_mutation;
    auto rename_cb = callbacks.on_request_inline_rename;
    const bool is_ejectable = callbacks.is_ejectable_drive;
    auto eject_cb = callbacks.on_eject_drive;

    auto open_path_default = [desktop_model, in_file_manager, open_folder_cb](
                                 const std::wstring& target,
                                 bool is_folder_like,
                                 int disposition) {
        if (IsControlPanelVirtualPath(target)) {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"control.exe";
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        if (is_folder_like && in_file_manager && open_folder_cb) {
            open_folder_cb(target, disposition);
            return;
        }
        if (desktop_model != nullptr) {
            desktop_model->OpenPathOrVirtualNode(target, disposition == 2);
            return;
        }
        os::LaunchRequest req{};
        req.kind = is_folder_like ? os::LaunchTargetKind::FolderPath : os::LaunchTargetKind::Win32App;
        req.target = target;
        os::ProcessLauncher::LaunchAsync(std::move(req));
    };

    auto make_pin_item = [pinned_mgr, is_en](
                             events::PinTargetArea area,
                             const std::wstring& target_path) -> std::optional<ui::PopupMenuItem> {
        if (pinned_mgr == nullptr || target_path.empty()) {
            return std::nullopt;
        }
        const bool already_pinned = pinned_mgr->IsPinned(area, target_path);
        ui::PopupMenuItem item{};
        item.icon = already_pinned ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
        if (area == events::PinTargetArea::StartMenu) {
            item.label = already_pinned
                             ? (is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定"))
                             : (is_en ? L"Pin to Start" : ZhUiC(L"固定到开始菜单"));
        } else if (area == events::PinTargetArea::Taskbar) {
            item.label = already_pinned
                             ? (is_en ? L"Unpin from taskbar" : ZhUiC(L"从任务栏取消固定"))
                             : (is_en ? L"Pin to taskbar" : ZhUiC(L"固定到任务栏"));
        } else {
            item.label = already_pinned
                             ? (is_en ? L"Unpin from Quick access" : ZhUiC(L"从快速访问取消固定"))
                             : (is_en ? L"Pin to Quick access" : ZhUiC(L"固定到快速访问"));
        }
        item.on_invoke = [pinned_mgr, area, target_copy = target_path]() {
            (void)pinned_mgr->TogglePinItem(area, target_copy);
        };
        return item;
    };

    auto append_physical_edit_items = [&](const std::wstring& clean_path, bool include_create_shortcut) {
        const bool is_read_only = os::DriveStorageUtils::IsPathOnReadOnlyVolume(clean_path);
        // Clipboard group: Cut / Copy / Copy as path
        append_separator_if_needed(menu_items);
        if (file_op != nullptr) {
            if (!is_read_only) {
                ui::PopupMenuItem cut_item{};
                cut_item.label = is_en ? L"Cut" : ZhUiC(L"剪切");
                cut_item.shortcut_hint = L"Ctrl+X";
                cut_item.icon = core::FluentIconGlyph::Cut;
                cut_item.on_invoke = [file_op, before_mut_cb, path_copy = clean_path, owner_hwnd]() {
                    std::vector<std::wstring> vec{path_copy};
                    if (before_mut_cb) {
                        before_mut_cb(vec);
                    }
                    (void)file_op->WriteFilesToClipboard(vec, true, SanitizeOwnerHwnd(owner_hwnd));
                };
                menu_items.push_back(std::move(cut_item));
            }

            ui::PopupMenuItem copy_item{};
            copy_item.label = is_en ? L"Copy" : ZhUiC(L"复制");
            copy_item.shortcut_hint = L"Ctrl+C";
            copy_item.icon = core::FluentIconGlyph::Copy;
            copy_item.on_invoke = [file_op, path_copy = clean_path, owner_hwnd]() {
                std::vector<std::wstring> vec{path_copy};
                (void)file_op->WriteFilesToClipboard(vec, false, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(copy_item));
        }

        ui::PopupMenuItem copy_path_item{};
        copy_path_item.label = is_en ? L"Copy as path" : ZhUiC(L"复制文件地址");
        copy_path_item.shortcut_hint = L"Ctrl+Shift+C";
        copy_path_item.icon = core::FluentIconGlyph::ClipboardList;
        copy_path_item.on_invoke = [path_copy = clean_path, owner_hwnd]() {
            const std::array<std::wstring, 1> single{path_copy};
            (void)FileOperationEngine::CopyQuotedPathsToClipboard(single, SanitizeOwnerHwnd(owner_hwnd));
        };
        menu_items.push_back(std::move(copy_path_item));

        if (is_read_only) {
            return;
        }

        // Mutation group: Create shortcut / Delete / Rename (Windows classic bottom anchor)
        const bool has_mutation = (file_op != nullptr) || static_cast<bool>(rename_cb);
        if (has_mutation) {
            append_separator_if_needed(menu_items);
        }
        if (file_op != nullptr && include_create_shortcut) {
            ui::PopupMenuItem sc_item{};
            sc_item.label = is_en ? L"Create shortcut" : ZhUiC(L"创建快捷方式");
            sc_item.icon = core::FluentIconGlyph::ShortcutArrow;
            sc_item.on_invoke = [file_op, desktop_model, path_copy = clean_path, owner_hwnd]() {
                std::wstring dest_dir = SafeExtractParentPath(path_copy);
                if (desktop_model != nullptr &&
                    IsUnderDirectoryPrefix(path_copy, desktop_model->GetPublicDesktopPath())) {
                    dest_dir = desktop_model->GetPersonalDesktopPath().wstring();
                }
                if (!dest_dir.empty()) {
                    file_op->CreateShortcutsAsync(
                        {path_copy}, std::move(dest_dir), SanitizeOwnerHwnd(owner_hwnd));
                }
            };
            menu_items.push_back(std::move(sc_item));
        }

        if (file_op != nullptr) {
            ui::PopupMenuItem del_item{};
            del_item.label = is_en ? L"Delete" : ZhUiC(L"删除");
            del_item.shortcut_hint = L"Del";
            del_item.icon = core::FluentIconGlyph::Delete;
            del_item.is_danger = false;
            del_item.on_invoke = [file_op, before_mut_cb, path_copy = clean_path, owner_hwnd]() {
                std::vector<std::wstring> vec{path_copy};
                if (before_mut_cb) {
                    before_mut_cb(vec);
                }
                const bool perm = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                file_op->DeleteItemsAsync(std::move(vec), perm, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(del_item));
        }

        if (rename_cb) {
            ui::PopupMenuItem ren_item{};
            ren_item.label = is_en ? L"Rename" : ZhUiC(L"重命名");
            ren_item.shortcut_hint = L"F2";
            ren_item.icon = core::FluentIconGlyph::Rename;
            ren_item.on_invoke = [rename_cb, before_mut_cb, path_copy = clean_path]() {
                if (before_mut_cb) {
                    const std::array<std::wstring, 1> single{path_copy};
                    before_mut_cb(single);
                }
                rename_cb(path_copy);
            };
            menu_items.push_back(std::move(ren_item));
        }
    };

    auto append_properties_item = [&](std::vector<std::wstring> target_paths) {
        if (file_op == nullptr || target_paths.empty()) {
            return;
        }
        append_separator_if_needed(menu_items);
        ui::PopupMenuItem prop_item{};
        prop_item.label = is_en ? L"Properties" : ZhUiC(L"属性");
        prop_item.shortcut_hint = L"Alt+Enter";
        prop_item.icon = core::FluentIconGlyph::Properties;
        prop_item.on_invoke = [file_op, paths_copy = std::move(target_paths), owner_hwnd]() mutable {
            file_op->ShowNativePropertiesDialogAsync(std::move(paths_copy), SanitizeOwnerHwnd(owner_hwnd));
        };
        menu_items.push_back(std::move(prop_item));
    };

    // ------------------------------------------------------------------------
    // Object Type 7: Multi-Selection (2+ items)
    // ------------------------------------------------------------------------
    if (selected_paths.size() >= 2) {
        std::vector<std::wstring> all_paths(selected_paths.begin(), selected_paths.end());
        std::vector<std::wstring> physical_paths;
        physical_paths.reserve(all_paths.size());
        for (const auto& p : all_paths) {
            if (!IsVirtualShellNodePath(p) && !IsDriveRootPath(p)) {
                physical_paths.push_back(os::FileSystemUtils::StripExtendedLengthPrefix(p));
            }
        }

        if (all_paths.size() <= 16) {
            ui::PopupMenuItem open_multi{};
            open_multi.label = is_en ? L"Open" : ZhUiC(L"打开");
            open_multi.shortcut_hint = L"Enter";
            open_multi.icon = core::FluentIconGlyph::FolderOpen;
            open_multi.is_default = false;
            open_multi.on_invoke = [all_paths, open_path_default]() {
                for (const auto& p : all_paths) {
                    open_path_default(p, false, 0);
                }
            };
            menu_items.push_back(std::move(open_multi));
        }

        if (!physical_paths.empty()) {
            // Share a single heap-allocated path vector across all menu closures instead of 6x deep copies.
            auto shared_phys = std::make_shared<std::vector<std::wstring>>(physical_paths);
            bool any_read_only = false;
            bool any_wsl_distro_root = false;
            for (const auto& p : *shared_phys) {
                if (IsLinuxWslRootPath(p) ||
                    IsLinuxWslDistroRootPath(p) ||
                    IsUncHostRootPath(p) ||
                    IsUncShareRootPath(p)) {
                    any_read_only = true;
                    any_wsl_distro_root = true;
                    break;
                }
                if (os::DriveStorageUtils::IsPathOnReadOnlyVolume(p)) {
                    any_read_only = true;
                }
            }

            // Avoid O(N) synchronous GetFileAttributesW syscalls on UI thread for large multi-selections
            // and never probe WSL distro roots (would cold-boot stopped WSL2 VMs on UI thread).
            if (!any_wsl_distro_root) {
                constexpr size_t kMaxSyncAttrProbeCount = 64u;
                bool multi_all_dirs = (physical_paths.size() <= kMaxSyncAttrProbeCount);
                bool multi_all_files = (physical_paths.size() <= kMaxSyncAttrProbeCount);
                if (physical_paths.size() <= kMaxSyncAttrProbeCount) {
                    for (const auto& pp : physical_paths) {
                        const DWORD attrs = ::GetFileAttributesW(
                            os::FileSystemUtils::ToExtendedLengthPath(pp).c_str());
                        const bool is_dir = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if (is_dir) {
                            multi_all_files = false;
                        } else {
                            multi_all_dirs = false;
                        }
                        if (!multi_all_dirs && !multi_all_files) {
                            break;
                        }
                    }
                }
                append_cloud_pin_items(menu_items, physical_paths);
                append_third_party_extensions(
                    menu_items, physical_paths, false, multi_all_dirs, multi_all_files);
            }

            // Built-in Windows 11 Compress to > (ZIP / 7z / TAR) & Send to
            {
                std::vector<ui::PopupMenuItem> org_items;
                if (!any_read_only) {
                    if (auto compress_sub = BuildCompressToSubmenuItem(*shared_phys, thread_pool)) {
                        org_items.push_back(std::move(*compress_sub));
                    }
                }
                if (!any_wsl_distro_root) {
                    if (auto send_to = BuildSendToSubmenuItem(
                            *shared_phys,
                            owner_hwnd,
                            thread_pool,
                            file_op,
                            desktop_model,
                            render_engine)) {
                        org_items.push_back(std::move(*send_to));
                    }
                }
                if (!org_items.empty()) {
                    append_separator_if_needed(menu_items);
                    for (auto& it : org_items) {
                        menu_items.push_back(std::move(it));
                    }
                }
            }

            // Clipboard group: Cut / Copy / Copy as path
            append_separator_if_needed(menu_items);
            if (file_op != nullptr) {
                if (!any_read_only) {
                    ui::PopupMenuItem cut_m{};
                    cut_m.label = is_en ? L"Cut" : ZhUiC(L"剪切");
                    cut_m.shortcut_hint = L"Ctrl+X";
                    cut_m.icon = core::FluentIconGlyph::Cut;
                    cut_m.on_invoke = [file_op, before_mut_cb, shared_phys, owner_hwnd]() {
                        if (before_mut_cb) {
                            before_mut_cb(*shared_phys);
                        }
                        (void)file_op->WriteFilesToClipboard(*shared_phys, true, SanitizeOwnerHwnd(owner_hwnd));
                    };
                    menu_items.push_back(std::move(cut_m));
                }

                if (!any_wsl_distro_root) {
                    ui::PopupMenuItem copy_m{};
                    copy_m.label = is_en ? L"Copy" : ZhUiC(L"复制");
                    copy_m.shortcut_hint = L"Ctrl+C";
                    copy_m.icon = core::FluentIconGlyph::Copy;
                    copy_m.on_invoke = [file_op, shared_phys, owner_hwnd]() {
                        (void)file_op->WriteFilesToClipboard(*shared_phys, false, SanitizeOwnerHwnd(owner_hwnd));
                    };
                    menu_items.push_back(std::move(copy_m));
                }
            }

            ui::PopupMenuItem copy_paths_m{};
            copy_paths_m.label = is_en ? L"Copy as path" : ZhUiC(L"复制文件地址");
            copy_paths_m.shortcut_hint = L"Ctrl+Shift+C";
            copy_paths_m.icon = core::FluentIconGlyph::ClipboardList;
            copy_paths_m.on_invoke = [shared_phys, owner_hwnd]() {
                (void)FileOperationEngine::CopyQuotedPathsToClipboard(*shared_phys, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(copy_paths_m));

            // Mutation group: Delete / Multi-Rename
            if (file_op != nullptr && !any_read_only) {
                append_separator_if_needed(menu_items);
                ui::PopupMenuItem del_m{};
                del_m.label = is_en ? L"Delete" : ZhUiC(L"删除");
                del_m.shortcut_hint = L"Del";
                del_m.icon = core::FluentIconGlyph::Delete;
                del_m.is_danger = false;
                del_m.on_invoke = [file_op, before_mut_cb, shared_phys, owner_hwnd]() {
                    if (before_mut_cb) {
                        before_mut_cb(*shared_phys);
                    }
                    const bool perm = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    file_op->DeleteItemsAsync(*shared_phys, perm, SanitizeOwnerHwnd(owner_hwnd));
                };
                menu_items.push_back(std::move(del_m));

                if (callbacks.is_in_file_manager && rename_cb && !any_wsl_distro_root) {
                    ui::PopupMenuItem ren_m{};
                    ren_m.label = is_en ? L"Rename" : ZhUiC(L"重命名");
                    ren_m.shortcut_hint = L"F2";
                    ren_m.icon = core::FluentIconGlyph::Rename;
                    ren_m.on_invoke = [rename_cb, before_mut_cb, shared_phys]() {
                        if (before_mut_cb) {
                            before_mut_cb(*shared_phys);
                        }
                        rename_cb(shared_phys->front());
                    };
                    menu_items.push_back(std::move(ren_m));
                }
            }

            append_properties_item(*shared_phys);
        }

        return menu_items;
    }

    // ------------------------------------------------------------------------
    // Single Item Dispatch
    // ------------------------------------------------------------------------
    const std::wstring raw_primary = selected_paths.front();
    if (raw_primary.empty()) {
        return menu_items;
    }
    const std::wstring clean_primary =
        IsVirtualShellNodePath(raw_primary)
            ? raw_primary
            : os::FileSystemUtils::StripExtendedLengthPrefix(raw_primary);

    // Object Type 8: "此电脑" (This PC)
    if (clean_primary == kVirtualPathThisPc || clean_primary == kClsidThisPc) {
        std::wstring term_dir =
            (desktop_model != nullptr && !desktop_model->GetUserProfilePath().empty())
                ? desktop_model->GetUserProfilePath().wstring()
                : os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
        if (term_dir.empty() || term_dir == L"%USERPROFILE%") {
            term_dir = os::ProcessLauncher::ExpandEnvStrings(L"%SystemDrive%\\");
        }

        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::ThisPC;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default]() {
            open_path_default(kVirtualPathThisPc, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default]() {
                open_path_default(kVirtualPathThisPc, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default]() {
            open_path_default(kVirtualPathThisPc, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem manage_it{};
        manage_it.label = is_en ? L"Manage" : ZhUiC(L"管理");
        manage_it.icon = core::FluentIconGlyph::ComputerManage;
        manage_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"compmgmt.msc";
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        menu_items.push_back(std::move(manage_it));

        ui::PopupMenuItem disk_it{};
        disk_it.label = is_en ? L"Disk Management" : ZhUiC(L"磁盘管理");
        disk_it.icon = core::FluentIconGlyph::HardDrive;
        disk_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"diskmgmt.msc";
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        menu_items.push_back(std::move(disk_it));

        ui::PopupMenuItem devmgr_it{};
        devmgr_it.label = is_en ? L"Device Manager" : ZhUiC(L"设备管理器");
        devmgr_it.icon = core::FluentIconGlyph::Devices;
        devmgr_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"devmgmt.msc";
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        menu_items.push_back(std::move(devmgr_it));

        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [term_dir]() {
            LaunchTerminalInDirectory(term_dir);
        };
        menu_items.push_back(std::move(term_it));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem map_net{};
        map_net.label = is_en ? L"Map network drive..." : ZhUiC(L"映射网络驱动器...");
        map_net.icon = core::FluentIconGlyph::NetworkDrive;
        map_net.on_invoke = [thread_pool, owner_hwnd]() {
            InvokeNetworkDriveDialogAsync(thread_pool, owner_hwnd, false);
        };
        menu_items.push_back(std::move(map_net));

        ui::PopupMenuItem disc_net{};
        disc_net.label = is_en ? L"Disconnect network drive..." : ZhUiC(L"断开网络驱动器...");
        disc_net.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
        disc_net.on_invoke = [thread_pool, owner_hwnd]() {
            InvokeNetworkDriveDialogAsync(thread_pool, owner_hwnd, true);
        };
        menu_items.push_back(std::move(disc_net));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, kVirtualPathThisPc)) {
            menu_items.push_back(std::move(*pin_qa));
        }
        if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, kVirtualPathThisPc)) {
            menu_items.push_back(std::move(*pin_start));
        }

        ui::PopupMenuItem sc_it{};
        sc_it.label = is_en ? L"Create shortcut" : ZhUiC(L"创建快捷方式");
        sc_it.icon = core::FluentIconGlyph::ShortcutArrow;
        sc_it.on_invoke = [thread_pool, desktop_model, file_op, owner_hwnd, is_en]() {
            CreateKnownFolderDesktopShortcutFallbackAsync(
                thread_pool,
                desktop_model,
                file_op,
                FOLDERID_ComputerFolder,
                is_en ? L"This PC" : ZhUiC(L"此电脑"),
                owner_hwnd);
        };
        menu_items.push_back(std::move(sc_it));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem prop_it{};
        prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
        prop_it.shortcut_hint = L"Alt+Enter";
        prop_it.icon = core::FluentIconGlyph::Properties;
        prop_it.on_invoke = []() { os::ProcessLauncher::OpenUriAsync(L"ms-settings:about"); };
        menu_items.push_back(std::move(prop_it));

        return menu_items;
    }

    // Object Type 9: "回收站" (Recycle Bin external icon)
    if (clean_primary == kVirtualPathRecycleBin || clean_primary == kClsidRecycleBin) {
        const bool bin_empty = (desktop_model != nullptr) ? desktop_model->IsRecycleBinEmpty() : false;

        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::FolderOpen;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default]() {
            open_path_default(kVirtualPathRecycleBin, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default]() {
                open_path_default(kVirtualPathRecycleBin, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default]() {
            open_path_default(kVirtualPathRecycleBin, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem empty_it{};
        empty_it.label = std::wstring(Tr(StringId::FileMgrEmptyRecycleBin));
        empty_it.icon = core::FluentIconGlyph::Delete;
        empty_it.is_enabled = !bin_empty;
        empty_it.is_danger = false;
        empty_it.on_invoke = [file_op, owner_hwnd]() {
            if (file_op != nullptr) {
                file_op->EmptyRecycleBinAsync(SanitizeOwnerHwnd(owner_hwnd), true);
            }
        };
        menu_items.push_back(std::move(empty_it));

        ui::PopupMenuItem restore_all_it{};
        restore_all_it.label = is_en ? L"Restore all items" : ZhUiC(L"还原所有项目");
        restore_all_it.icon = core::FluentIconGlyph::Revert;
        restore_all_it.is_enabled = !bin_empty && (file_op != nullptr);
        restore_all_it.on_invoke = [file_op, owner_hwnd]() {
            if (file_op != nullptr) {
                file_op->RestoreAllRecycleBinItemsAsync(SanitizeOwnerHwnd(owner_hwnd));
            }
        };
        menu_items.push_back(std::move(restore_all_it));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, kVirtualPathRecycleBin)) {
            menu_items.push_back(std::move(*pin_qa));
        }
        if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, kVirtualPathRecycleBin)) {
            menu_items.push_back(std::move(*pin_start));
        }

        ui::PopupMenuItem sc_it{};
        sc_it.label = is_en ? L"Create shortcut" : ZhUiC(L"创建快捷方式");
        sc_it.icon = core::FluentIconGlyph::ShortcutArrow;
        sc_it.on_invoke = [thread_pool, desktop_model, file_op, owner_hwnd, is_en]() {
            CreateKnownFolderDesktopShortcutFallbackAsync(
                thread_pool,
                desktop_model,
                file_op,
                FOLDERID_RecycleBinFolder,
                is_en ? L"Recycle Bin" : ZhUiC(L"回收站"),
                owner_hwnd);
        };
        menu_items.push_back(std::move(sc_it));

        if (file_op != nullptr) {
            append_properties_item({std::wstring(kClsidRecycleBin)});
        } else {
            menu_items.push_back(ui::PopupMenuItem::Separator());
            ui::PopupMenuItem prop_fallback{};
            prop_fallback.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_fallback.shortcut_hint = L"Alt+Enter";
            prop_fallback.icon = core::FluentIconGlyph::Properties;
            prop_fallback.on_invoke = [thread_pool, owner_hwnd]() {
                auto sta_prop = [owner_hwnd]() noexcept {
                    PIDLIST_ABSOLUTE pidl = nullptr;
                    if (SUCCEEDED(::SHGetKnownFolderIDList(
                            FOLDERID_RecycleBinFolder, 0, nullptr, &pidl)) &&
                        pidl != nullptr) {
                        SHELLEXECUTEINFOW sei{};
                        sei.cbSize = sizeof(sei);
                        sei.fMask = SEE_MASK_IDLIST | SEE_MASK_INVOKEIDLIST | SEE_MASK_FLAG_NO_UI;
                        sei.hwnd = SanitizeOwnerHwnd(owner_hwnd);
                        sei.lpVerb = L"properties";
                        sei.lpIDList = pidl;
                        sei.nShow = SW_SHOWNORMAL;
                        (void)::ShellExecuteExW(&sei);
                        ::CoTaskMemFree(pidl);
                    }
                };
                if (thread_pool != nullptr && thread_pool->IsRunning()) {
                    thread_pool->SubmitSta(std::move(sta_prop));
                } else {
                    std::thread([fn = std::move(sta_prop)]() mutable {
                        const HRESULT hr = ::CoInitializeEx(
                            nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                        fn();
                        if (SUCCEEDED(hr)) {
                            ::CoUninitialize();
                        }
                    }).detach();
                }
            };
            menu_items.push_back(std::move(prop_fallback));
        }
        return menu_items;
    }

    // Object Type 10a: "用户的文件" (User Folder)
    if (clean_primary == kVirtualPathUserFiles || clean_primary == kClsidUserFiles) {
        std::wstring user_dir =
            (desktop_model != nullptr && !desktop_model->GetUserProfilePath().empty())
                ? desktop_model->GetUserProfilePath().wstring()
                : os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");

        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::UserFolder;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default, user_dir]() {
            open_path_default(user_dir, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default, user_dir]() {
                open_path_default(user_dir, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default, user_dir]() {
            open_path_default(user_dir, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [user_dir]() { LaunchTerminalInDirectory(user_dir); };
        menu_items.push_back(std::move(term_it));

        if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, kVirtualPathUserFiles)) {
            menu_items.push_back(std::move(*pin_start));
        }

        append_properties_item({std::move(user_dir)});
        return menu_items;
    }

    // Object Type 10b: "网络" (Network)
    if (clean_primary == kVirtualPathNetwork || clean_primary == kClsidNetwork) {
        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::NetworkGlobe;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default]() {
            open_path_default(kVirtualPathNetwork, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem map_net{};
        map_net.label = is_en ? L"Map network drive..." : ZhUiC(L"映射网络驱动器...");
        map_net.icon = core::FluentIconGlyph::NetworkDrive;
        map_net.on_invoke = [thread_pool, owner_hwnd]() {
            InvokeNetworkDriveDialogAsync(thread_pool, owner_hwnd, false);
        };
        menu_items.push_back(std::move(map_net));

        ui::PopupMenuItem disc_net{};
        disc_net.label = is_en ? L"Disconnect network drive..." : ZhUiC(L"断开网络驱动器...");
        disc_net.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
        disc_net.on_invoke = [thread_pool, owner_hwnd]() {
            InvokeNetworkDriveDialogAsync(thread_pool, owner_hwnd, true);
        };
        menu_items.push_back(std::move(disc_net));

        ui::PopupMenuItem net_set{};
        net_set.label = is_en ? L"Network & Internet settings" : ZhUiC(L"网络和 Internet 设置");
        net_set.icon = core::FluentIconGlyph::Settings;
        net_set.on_invoke = []() { os::ProcessLauncher::OpenUriAsync(L"ms-settings:network"); };
        menu_items.push_back(std::move(net_set));

        append_properties_item({std::wstring(kClsidNetwork)});
        return menu_items;
    }

    // Object Type 10c: "控制面板" (Control Panel)
    if (IsControlPanelVirtualPath(clean_primary)) {
        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::ControlPanel;
        open_it.is_default = false;
        open_it.on_invoke = []() {
            os::LaunchRequest req{};
            req.kind = os::LaunchTargetKind::Win32App;
            req.target = L"control.exe";
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        menu_items.push_back(std::move(open_it));

        menu_items.push_back(ui::PopupMenuItem::Separator());

        if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, kVirtualPathControlPanel)) {
            menu_items.push_back(std::move(*pin_start));
        }

        return menu_items;
    }

    // Unknown virtual shell node guard (prevents falling through into physical file APIs)
    if (IsVirtualShellNodePath(clean_primary)) {
        ui::PopupMenuItem open_virt{};
        open_virt.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_virt.shortcut_hint = L"Enter";
        open_virt.icon = core::FluentIconGlyph::FolderOpen;
        open_virt.is_default = false;
        open_virt.on_invoke = [open_path_default, path_copy = clean_primary]() {
            open_path_default(path_copy, true, 0);
        };
        menu_items.push_back(std::move(open_virt));
        return menu_items;
    }

    // Object Type 11b: WSL / Linux Distribution Root (e.g. "\\wsl.localhost\Ubuntu")
    if (IsLinuxWslDistroRootPath(clean_primary)) {
        const std::wstring distro_root = CanonicalizeLinuxWslPath(clean_primary);

        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::FolderOpen;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default, distro_root]() {
            open_path_default(distro_root, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default, distro_root]() {
                open_path_default(distro_root, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default, distro_root]() {
            open_path_default(distro_root, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        append_separator_if_needed(menu_items);

        if (pinned_mgr != nullptr) {
            if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, distro_root)) {
                menu_items.push_back(std::move(*pin_qa));
            }
        }
        {
            ui::PopupMenuItem term_it{};
            term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
            term_it.icon = core::FluentIconGlyph::Terminal;
            term_it.on_invoke = [distro_root]() { LaunchTerminalInDirectory(distro_root); };
            menu_items.push_back(std::move(term_it));
        }
        {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [distro_root, owner_hwnd]() {
                const std::array<std::wstring, 1> single{distro_root};
                (void)FileOperationEngine::CopyQuotedPathsToClipboard(single, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(copy_path));
        }

        if (file_op != nullptr && FileOperationEngine::CanPasteFilesFromClipboard()) {
            append_separator_if_needed(menu_items);
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, distro_root, owner_hwnd]() {
                (void)file_op->PasteFilesFromClipboardAsync(
                    distro_root,
                    SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(paste_it));
        }

        append_properties_item({distro_root});
        return menu_items;
    }

    // Object Type 11c: UNC Share Root (e.g. "\\server\Public")
    if (std::wstring share_root;
        TryParseUncShareRootPath(clean_primary, nullptr, nullptr, &share_root)) {
        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::FolderOpen;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default, share_root]() {
            open_path_default(share_root, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default, share_root]() {
                open_path_default(share_root, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default, share_root]() {
            open_path_default(share_root, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        append_separator_if_needed(menu_items);

        if (pinned_mgr != nullptr) {
            if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, share_root)) {
                menu_items.push_back(std::move(*pin_qa));
            }
        }
        {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [share_root, owner_hwnd]() {
                const std::array<std::wstring, 1> single{share_root};
                (void)FileOperationEngine::CopyQuotedPathsToClipboard(single, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(copy_path));
        }

        if (file_op != nullptr && FileOperationEngine::CanPasteFilesFromClipboard()) {
            append_separator_if_needed(menu_items);
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, share_root, owner_hwnd]() {
                (void)file_op->PasteFilesFromClipboardAsync(
                    share_root,
                    SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(paste_it));
        }

        append_properties_item({share_root});
        return menu_items;
    }

    // Object Type 11: Disk Drive Root (e.g. "C:\")
    wchar_t drive_letter = L'\0';
    if (IsDriveRootPath(clean_primary, &drive_letter)) {
        const std::wstring drive_root{drive_letter, L':', L'\\'};
        const UINT drive_type = ::GetDriveTypeW(drive_root.c_str());

        ui::PopupMenuItem open_it{};
        open_it.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_it.shortcut_hint = L"Enter";
        open_it.icon = core::FluentIconGlyph::HardDrive;
        open_it.is_default = false;
        open_it.on_invoke = [open_path_default, drive_root]() {
            open_path_default(drive_root, true, 0);
        };
        menu_items.push_back(std::move(open_it));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default, drive_root]() {
                open_path_default(drive_root, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default, drive_root]() {
            open_path_default(drive_root, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        // Device & quick actions group: Eject / Disconnect / Pin to Quick access (fixed & network only) / Terminal / Copy path
        append_separator_if_needed(menu_items);

        const bool drive_ejectable =
            is_ejectable || os::DriveStorageUtils::IsDriveEjectableCached(drive_letter);
        const bool drive_read_only =
            (drive_type == DRIVE_CDROM) || os::DriveStorageUtils::IsDriveReadOnlyCached(drive_letter);

        if (drive_ejectable) {
            ui::PopupMenuItem eject_it{};
            eject_it.label = is_en ? L"Eject" : ZhUiC(L"弹出");
            eject_it.icon = core::FluentIconGlyph::Eject;
            eject_it.on_invoke = [eject_cb, thread_pool, owner_hwnd, drive_letter]() {
                if (eject_cb) {
                    eject_cb(drive_letter);
                } else {
                    EjectDriveFallbackAsync(thread_pool, owner_hwnd, drive_letter);
                }
            };
            menu_items.push_back(std::move(eject_it));
        }

        if (drive_type == DRIVE_REMOTE) {
            ui::PopupMenuItem disc_it{};
            disc_it.label = is_en ? L"Disconnect" : ZhUiC(L"断开");
            disc_it.icon = core::FluentIconGlyph::NetworkDriveDisconnect;
            disc_it.on_invoke = [thread_pool, drive_letter]() {
                DisconnectNetworkDriveByLetterAsync(thread_pool, drive_letter);
            };
            menu_items.push_back(std::move(disc_it));
        }

        if (pinned_mgr != nullptr) {
            const bool already_pinned = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, drive_root);
            const bool allow_pin_qa = (drive_type == DRIVE_FIXED || drive_type == DRIVE_REMOTE);
            if (allow_pin_qa || already_pinned) {
                if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, drive_root)) {
                    menu_items.push_back(std::move(*pin_qa));
                }
            }
        }

        {
            ui::PopupMenuItem term_it{};
            term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
            term_it.icon = core::FluentIconGlyph::Terminal;
            term_it.on_invoke = [drive_root]() { LaunchTerminalInDirectory(drive_root); };
            menu_items.push_back(std::move(term_it));
        }
        {
            ui::PopupMenuItem copy_path{};
            copy_path.label = is_en ? L"Copy as path" : ZhUiC(L"复制路径");
            copy_path.shortcut_hint = L"Ctrl+Shift+C";
            copy_path.icon = core::FluentIconGlyph::ClipboardList;
            copy_path.on_invoke = [drive_root, owner_hwnd]() {
                const std::array<std::wstring, 1> single{drive_root};
                (void)FileOperationEngine::CopyQuotedPathsToClipboard(single, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(copy_path));
        }

        append_third_party_extensions(menu_items, {drive_root}, true, false, false);

        // Edit group: Paste
        const bool has_paste = (!drive_read_only && file_op != nullptr &&
                                FileOperationEngine::CanPasteFilesFromClipboard());
        if (has_paste) {
            append_separator_if_needed(menu_items);
            ui::PopupMenuItem paste_it{};
            paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
            paste_it.shortcut_hint = L"Ctrl+V";
            paste_it.icon = core::FluentIconGlyph::Paste;
            paste_it.on_invoke = [file_op, drive_root, owner_hwnd]() {
                (void)file_op->PasteFilesFromClipboardAsync(
                    drive_root,
                    SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(paste_it));
        }

        // Maintenance group: Format...
        const bool has_format = os::DriveStorageUtils::IsDriveFormattableCached(drive_letter);
        if (has_format) {
            append_separator_if_needed(menu_items);
            ui::PopupMenuItem fmt_it{};
            fmt_it.label = is_en ? L"Format..." : ZhUiC(L"格式化...");
            fmt_it.icon = core::FluentIconGlyph::HardDrive;
            fmt_it.is_danger = false;
            fmt_it.on_invoke = [thread_pool, owner_hwnd, drive_letter]() {
                InvokeNativeFormatDriveDialog(thread_pool, owner_hwnd, drive_letter);
            };
            menu_items.push_back(std::move(fmt_it));
        }

        append_properties_item({drive_root});
        return menu_items;
    }

    const std::wstring ext = ToLowerExt(clean_primary);

    // Object Type 5: Shortcut (.lnk / .url)
    if (ext == L".lnk" || ext == L".url") {
        ParsedBinaryLnk parsed_lnk{};
        const bool is_lnk = (ext == L".lnk") &&
                            IconExtractionPipeline::ParseLnkBinaryInMemory(clean_primary, parsed_lnk);

        std::wstring expanded_target =
            is_lnk ? os::ProcessLauncher::ExpandEnvStrings(parsed_lnk.target_path) : std::wstring{};
        const std::wstring target_ext = ToLowerExt(expanded_target);
        const bool target_is_control_panel = is_lnk && IsControlPanelVirtualPath(expanded_target);
        const bool target_is_uwp =
            is_lnk && (!parsed_lnk.aumid.empty() ||
                       (expanded_target.starts_with(L"shell:") &&
                        expanded_target.find(L"AppsFolder") != std::wstring::npos));
        const bool has_local_target =
            is_lnk && !expanded_target.empty() && !IsVirtualShellNodePath(expanded_target) &&
            ((expanded_target.size() >= 2 && expanded_target[1] == L':') ||
             expanded_target.starts_with(L"\\\\"));

        bool target_is_folder = false;
        if (is_lnk && !target_is_uwp && !target_is_control_panel && parsed_lnk.arguments.empty()) {
            if (IsVirtualShellNodePath(expanded_target)) {
                target_is_folder = true;
            } else if ((parsed_lnk.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
                       IsDriveRootPath(expanded_target)) {
                target_is_folder = true;
            } else if (has_local_target &&
                       !IconExtractionPipeline::AnalyzePathRemoteCharacteristics(expanded_target).is_remote) {
                const DWORD attrs = ::GetFileAttributesW(
                    os::FileSystemUtils::ToExtendedLengthPath(expanded_target).c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    target_is_folder = true;
                }
            }
        }
        const bool target_is_exe =
            is_lnk && !target_is_uwp && !target_is_folder && IsExecutableOrScriptExt(target_ext);

        ui::PopupMenuItem open_sc{};
        open_sc.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_sc.shortcut_hint = L"Enter";
        open_sc.icon = core::FluentIconGlyph::FolderOpen;
        open_sc.is_default = false;
        if (is_lnk && !target_is_folder && !target_is_control_panel &&
            !IconExtractionPipeline::AnalyzePathRemoteCharacteristics(clean_primary).is_remote) {
            if (target_is_exe || target_is_uwp) {
                open_sc.owned_bitmap_icon = ExtractSendToShortcutBitmapIcon(
                    render_engine, clean_primary, parsed_lnk, expanded_target);
            } else if (has_local_target && !target_ext.empty()) {
                open_sc.owned_bitmap_icon = OpenWithManager::ResolveDefaultAppBitmapIcon(
                    expanded_target, render_engine, 32);
            }
        }
        open_sc.on_invoke = [open_path_default,
                             sc_path = clean_primary,
                             expanded_target,
                             target_is_folder,
                             in_file_manager]() {
            if (target_is_folder && in_file_manager && !expanded_target.empty()) {
                open_path_default(expanded_target, true, 0);
            } else {
                open_path_default(sc_path, false, 0);
            }
        };
        menu_items.push_back(std::move(open_sc));

        if (target_is_exe) {
            ui::PopupMenuItem admin_sc{};
            admin_sc.label = is_en ? L"Run as administrator" : ZhUiC(L"以管理员身份运行");
            admin_sc.icon = core::FluentIconGlyph::ShieldAdmin;
            admin_sc.on_invoke = [sc_path = clean_primary,
                                  expanded_target,
                                  args = parsed_lnk.arguments,
                                  work_dir = parsed_lnk.working_dir]() {
                if (!expanded_target.empty() && ToLowerExt(expanded_target) == L".ps1") {
                    RunPathElevated(expanded_target);
                    return;
                }
                os::LaunchRequest req{};
                req.kind = os::LaunchTargetKind::Win32App;
                req.target = !expanded_target.empty() ? expanded_target : sc_path;
                req.arguments = args;
                req.working_dir = os::ProcessLauncher::ExpandEnvStrings(work_dir);
                req.run_as_admin = true;
                os::ProcessLauncher::LaunchAsync(std::move(req));
            };
            menu_items.push_back(std::move(admin_sc));
        }

        if (target_is_folder && !expanded_target.empty()) {
            if (in_file_manager) {
                ui::PopupMenuItem open_tab{};
                open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
                open_tab.icon = core::FluentIconGlyph::Add;
                open_tab.on_invoke = [open_path_default, expanded_target]() {
                    open_path_default(expanded_target, true, 1);
                };
                menu_items.push_back(std::move(open_tab));
            }

            ui::PopupMenuItem open_win{};
            open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
            open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
            open_win.on_invoke = [open_path_default, expanded_target]() {
                open_path_default(expanded_target, true, 2);
            };
            menu_items.push_back(std::move(open_win));
        }

        if (has_local_target) {
            ui::PopupMenuItem open_loc{};
            open_loc.label = target_is_folder
                                 ? (is_en ? L"Open folder location" : ZhUiC(L"打开文件夹所在的位置"))
                                 : (is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置"));
            open_loc.icon = core::FluentIconGlyph::Folder;
            open_loc.on_invoke = [event_bus, expanded_target]() {
                PublishOpenTargetLocation(event_bus, expanded_target);
            };
            menu_items.push_back(std::move(open_loc));
        } else if (in_search_results && !IsVirtualShellNodePath(clean_primary)) {
            ui::PopupMenuItem open_loc{};
            open_loc.label = is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置");
            open_loc.icon = core::FluentIconGlyph::Folder;
            open_loc.on_invoke = [event_bus, path_copy = clean_primary]() {
                PublishOpenTargetLocation(event_bus, path_copy);
            };
            menu_items.push_back(std::move(open_loc));
        }

        append_cloud_pin_items(menu_items, {clean_primary});
        append_third_party_extensions(menu_items, {clean_primary}, false, false, true);

        // Organize & Send to group: Quick access -> Start -> Taskbar -> Send to
        {
            std::vector<ui::PopupMenuItem> org_items;
            if (target_is_folder && has_local_target) {
                if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, expanded_target)) {
                    org_items.push_back(std::move(*pin_qa));
                }
            }
            if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, clean_primary)) {
                org_items.push_back(std::move(*pin_start));
            }
            if ((target_is_exe && target_ext == L".exe") || target_is_uwp) {
                if (auto pin_tb = make_pin_item(events::PinTargetArea::Taskbar, clean_primary)) {
                    org_items.push_back(std::move(*pin_tb));
                }
            }
            if (auto send_to = BuildSendToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1),
                    owner_hwnd,
                    thread_pool,
                    file_op,
                    desktop_model,
                    render_engine)) {
                org_items.push_back(std::move(*send_to));
            }
            if (!org_items.empty()) {
                append_separator_if_needed(menu_items);
                for (auto& it : org_items) {
                    menu_items.push_back(std::move(it));
                }
            }
        }

        append_physical_edit_items(clean_primary, false);
        append_properties_item({clean_primary});

        return menu_items;
    }

    // Check if physical directory vs file (avoiding synchronous SMB probe on remote UNC paths)
    const bool is_remote = IconExtractionPipeline::AnalyzePathRemoteCharacteristics(clean_primary).is_remote;
    bool is_directory = false;
    if (!is_remote) {
        const DWORD attrs = ::GetFileAttributesW(
            os::FileSystemUtils::ToExtendedLengthPath(clean_primary).c_str());
        is_directory = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    } else if (ext.empty()) {
        const DWORD attrs = ::GetFileAttributesW(clean_primary.c_str());
        is_directory = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    }

    // Object Type 3: Single Physical Folder
    if (is_directory) {
        ui::PopupMenuItem open_dir{};
        open_dir.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_dir.shortcut_hint = L"Enter";
        open_dir.icon = core::FluentIconGlyph::FolderOpen;
        open_dir.is_default = false;
        open_dir.on_invoke = [open_path_default, dir_copy = clean_primary]() {
            open_path_default(dir_copy, true, 0);
        };
        menu_items.push_back(std::move(open_dir));

        if (in_file_manager) {
            ui::PopupMenuItem open_tab{};
            open_tab.label = is_en ? L"Open in new tab" : ZhUiC(L"在新标签页中打开");
            open_tab.icon = core::FluentIconGlyph::Add;
            open_tab.on_invoke = [open_path_default, dir_copy = clean_primary]() {
                open_path_default(dir_copy, true, 1);
            };
            menu_items.push_back(std::move(open_tab));
        }

        ui::PopupMenuItem open_win{};
        open_win.label = is_en ? L"Open in new window" : ZhUiC(L"在新窗口中打开");
        open_win.icon = core::FluentIconGlyph::OpenInNewWindow;
        open_win.on_invoke = [open_path_default, dir_copy = clean_primary]() {
            open_path_default(dir_copy, true, 2);
        };
        menu_items.push_back(std::move(open_win));

        if (in_search_results && !IsVirtualShellNodePath(clean_primary)) {
            ui::PopupMenuItem open_loc{};
            open_loc.label = is_en ? L"Open folder location" : ZhUiC(L"打开文件夹所在的位置");
            open_loc.icon = core::FluentIconGlyph::Folder;
            open_loc.on_invoke = [event_bus, dir_copy = clean_primary]() {
                PublishOpenTargetLocation(event_bus, dir_copy);
            };
            menu_items.push_back(std::move(open_loc));
        }

        ui::PopupMenuItem term_dir{};
        term_dir.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_dir.icon = core::FluentIconGlyph::Terminal;
        term_dir.on_invoke = [dir_copy = clean_primary]() {
            LaunchTerminalInDirectory(dir_copy);
        };
        menu_items.push_back(std::move(term_dir));

        append_cloud_pin_items(menu_items, {clean_primary});
        append_third_party_extensions(menu_items, {clean_primary}, false, true, false);

        // Organize & Send to group: Compress to -> Quick access -> Start -> Send to
        {
            std::vector<ui::PopupMenuItem> org_items;
            if (auto compress_sub = BuildCompressToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1), thread_pool)) {
                org_items.push_back(std::move(*compress_sub));
            }
            if (auto pin_qa = make_pin_item(events::PinTargetArea::QuickAccess, clean_primary)) {
                org_items.push_back(std::move(*pin_qa));
            }
            if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, clean_primary)) {
                org_items.push_back(std::move(*pin_start));
            }
            if (auto send_to = BuildSendToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1),
                    owner_hwnd,
                    thread_pool,
                    file_op,
                    desktop_model,
                    render_engine)) {
                org_items.push_back(std::move(*send_to));
            }
            if (!org_items.empty()) {
                append_separator_if_needed(menu_items);
                for (auto& it : org_items) {
                    menu_items.push_back(std::move(it));
                }
            }
        }

        append_physical_edit_items(clean_primary, true);
        append_properties_item({clean_primary});

        return menu_items;
    }

    // Object Type 4: Single Executable / Script (.exe, .msi, .bat, .cmd, .ps1, .msc, .com)
    if (IsExecutableOrScriptExt(ext)) {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> default_app_icon;
        if (ext == L".ps1") {
            default_app_icon = OpenWithManager::ResolveDefaultAppBitmapIcon(
                clean_primary, render_engine, 32);
        } else if (ext == L".exe" && !is_remote) {
            default_app_icon = ExtractShellMenuExecutableIconBitmap(render_engine, clean_primary, 0);
        }

        ui::PopupMenuItem open_exe{};
        open_exe.label = is_en ? L"Open" : ZhUiC(L"打开");
        open_exe.shortcut_hint = L"Enter";
        open_exe.icon = core::FluentIconGlyph::ArrowRight;
        open_exe.owned_bitmap_icon = std::move(default_app_icon);
        open_exe.is_default = false;
        open_exe.on_invoke = [open_path_default, path_copy = clean_primary]() {
            open_path_default(path_copy, false, 0);
        };
        menu_items.push_back(std::move(open_exe));

        ui::PopupMenuItem admin_exe{};
        admin_exe.label = is_en ? L"Run as administrator" : ZhUiC(L"以管理员身份运行");
        admin_exe.icon = core::FluentIconGlyph::ShieldAdmin;
        admin_exe.on_invoke = [path_copy = clean_primary]() {
            RunPathElevated(path_copy);
        };
        menu_items.push_back(std::move(admin_exe));

        if (ext == L".ps1") {
            ui::PopupMenuItem open_with{};
            open_with.label = is_en ? L"Open with" : ZhUiC(L"打开方式");
            open_with.icon = core::FluentIconGlyph::AppWindow;
            open_with.submenu_builder = [clean_primary, thread_pool, event_bus, render_engine, is_en]() {
                return BuildOpenWithSubmenuItems(
                    clean_primary, thread_pool, event_bus, render_engine, is_en, nullptr);
            };
            menu_items.push_back(std::move(open_with));
        }

        if (in_search_results && !IsVirtualShellNodePath(clean_primary)) {
            ui::PopupMenuItem open_loc{};
            open_loc.label = is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置");
            open_loc.icon = core::FluentIconGlyph::Folder;
            open_loc.on_invoke = [event_bus, path_copy = clean_primary]() {
                PublishOpenTargetLocation(event_bus, path_copy);
            };
            menu_items.push_back(std::move(open_loc));
        }

        append_cloud_pin_items(menu_items, {clean_primary});
        append_third_party_extensions(menu_items, {clean_primary}, false, false, true);

        // Organize & Send to group: Compress to -> Start -> Taskbar -> Send to
        {
            std::vector<ui::PopupMenuItem> org_items;
            if (auto compress_sub = BuildCompressToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1), thread_pool)) {
                org_items.push_back(std::move(*compress_sub));
            }
            if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, clean_primary)) {
                org_items.push_back(std::move(*pin_start));
            }
            if (ext == L".exe") {
                if (auto pin_tb = make_pin_item(events::PinTargetArea::Taskbar, clean_primary)) {
                    org_items.push_back(std::move(*pin_tb));
                }
            }
            if (auto send_to = BuildSendToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1),
                    owner_hwnd,
                    thread_pool,
                    file_op,
                    desktop_model,
                    render_engine)) {
                org_items.push_back(std::move(*send_to));
            }
            if (!org_items.empty()) {
                append_separator_if_needed(menu_items);
                for (auto& it : org_items) {
                    menu_items.push_back(std::move(it));
                }
            }
        }

        append_physical_edit_items(clean_primary, true);
        append_properties_item({clean_primary});

        return menu_items;
    }

    // Object Type 6: Single Regular Data File
    if (os::DriveStorageUtils::IsDiskImageExtension(ext)) {
        ui::PopupMenuItem mount_item{};
        mount_item.label = is_en ? L"Mount" : ZhUiC(L"装载");
        mount_item.icon = os::DriveStorageUtils::IsVhdImageExtension(ext)
            ? core::FluentIconGlyph::HardDrive
            : core::FluentIconGlyph::OpticalDisc;
        mount_item.on_invoke = [thread_pool,
                                event_bus,
                                open_folder_cb,
                                owner_hwnd,
                                path_copy = clean_primary]() {
            const HWND safe_owner = SanitizeOwnerHwnd(owner_hwnd);
            auto mount_fn = [path_copy, safe_owner, event_bus, open_folder_cb]() {
                const os::DiskImageMountResult res =
                    os::DriveStorageUtils::MountDiskImageSync(path_copy, safe_owner);
                if (res.user_cancelled || event_bus == nullptr) {
                    return;
                }
                const bool is_en_now = (I18n::GetLanguage() == Language::EnUS);
                if (res.succeeded) {
                    if (!res.drive_letters.empty()) {
                        const wchar_t drv = res.drive_letters.front();
                        const std::wstring drive_root{drv, L':', L'\\'};
                        if (open_folder_cb) {
                            event_bus->PostCallbackToMainThread(
                                [open_folder_cb, drive_root]() {
                                    open_folder_cb(drive_root, 0);
                                });
                        } else {
                            events::RequestNavigateAndSelectEvent nav_ev{};
                            nav_ev.folderOrVirtualPath = drive_root;
                            event_bus->PostToMainThread(std::move(nav_ev));
                        }
                        if (res.mounted_read_only && !res.already_mounted &&
                            os::DriveStorageUtils::IsVhdImagePath(path_copy)) {
                            events::ShowMiniOsdEvent osd{};
                            osd.kind = events::MiniOsdKind::ToastWarning;
                            osd.durationMs = 2600;
                            osd.messageText = is_en_now
                                ? (std::wstring(L"Mounted virtual disk as read-only (") + drv + L":)")
                                : (std::wstring(ZhUi(L"已以只读方式装载虚拟硬盘 (")) + drv + L":)");
                            event_bus->PostToMainThread(std::move(osd));
                        }
                    } else if (res.has_no_drive_letter) {
                        events::ShowMiniOsdEvent osd{};
                        osd.kind = events::MiniOsdKind::ToastWarning;
                        osd.durationMs = 3500;
                        osd.messageText = is_en_now
                            ? L"Disc image mounted, but no drive letter was assigned"
                            : std::wstring(ZhUi(L"镜像已装载，但未分配盘符（可能未分区、未初始化或为非 Windows 文件系统）"));
                        event_bus->PostToMainThread(std::move(osd));
                    }
                } else {
                    events::ShowMiniOsdEvent osd{};
                    osd.kind = events::MiniOsdKind::ToastError;
                    osd.durationMs = 3500;
                    osd.messageText = os::DriveStorageUtils::FormatDiskImageMountErrorMessage(
                        res.last_error, is_en_now);
                    event_bus->PostToMainThread(std::move(osd));
                }
            };
            // Run on a dedicated worker thread instead of the single shared STA ThreadPool thread so
            // an open VHD/VHDX UAC prompt or helper wait never stalls file ops, previews, or shutdown.
            if (thread_pool != nullptr && !thread_pool->IsRunning()) {
                return;
            }
            try {
                std::thread(std::move(mount_fn)).detach();
            } catch (...) {
            }
        };
        menu_items.push_back(std::move(mount_item));
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> default_app_icon =
        OpenWithManager::ResolveDefaultAppBitmapIcon(clean_primary, render_engine, 32);

    ui::PopupMenuItem open_file{};
    open_file.label = is_en ? L"Open" : ZhUiC(L"打开");
    open_file.shortcut_hint = L"Enter";
    open_file.icon = core::FluentIconGlyph::Document;
    open_file.owned_bitmap_icon = std::move(default_app_icon);
    open_file.is_default = false;
    open_file.on_invoke = [open_path_default, path_copy = clean_primary]() {
        open_path_default(path_copy, false, 0);
    };
    menu_items.push_back(std::move(open_file));

    ui::PopupMenuItem open_with{};
    open_with.label = is_en ? L"Open with" : ZhUiC(L"打开方式");
    open_with.icon = core::FluentIconGlyph::FolderOpen;
    open_with.submenu_builder = [clean_primary, thread_pool, event_bus, render_engine, is_en]() {
        return BuildOpenWithSubmenuItems(
            clean_primary, thread_pool, event_bus, render_engine, is_en, nullptr);
    };
    menu_items.push_back(std::move(open_with));

    if (auto extract_it = BuildExtractAllMenuItem(clean_primary, thread_pool)) {
        menu_items.push_back(std::move(*extract_it));
    }

    if (in_search_results && !IsVirtualShellNodePath(clean_primary)) {
        ui::PopupMenuItem open_loc{};
        open_loc.label = is_en ? L"Open file location" : ZhUiC(L"打开文件所在的位置");
        open_loc.icon = core::FluentIconGlyph::Folder;
        open_loc.on_invoke = [event_bus, path_copy = clean_primary]() {
            PublishOpenTargetLocation(event_bus, path_copy);
        };
        menu_items.push_back(std::move(open_loc));
    }

    append_cloud_pin_items(menu_items, {clean_primary});
    append_third_party_extensions(menu_items, {clean_primary}, false, false, true);

    // Organize & Send to group: Compress to -> Start -> Send to
    {
        std::vector<ui::PopupMenuItem> org_items;
        if (!os::DriveStorageUtils::IsPathOnReadOnlyVolume(clean_primary)) {
            if (auto compress_sub = BuildCompressToSubmenuItem(
                    std::span<const std::wstring>(&clean_primary, 1), thread_pool)) {
                org_items.push_back(std::move(*compress_sub));
            }
        }
        if (auto pin_start = make_pin_item(events::PinTargetArea::StartMenu, clean_primary)) {
            org_items.push_back(std::move(*pin_start));
        }
        if (auto send_to = BuildSendToSubmenuItem(
                std::span<const std::wstring>(&clean_primary, 1),
                owner_hwnd,
                thread_pool,
                file_op,
                desktop_model,
                render_engine)) {
            org_items.push_back(std::move(*send_to));
        }
        if (!org_items.empty()) {
            append_separator_if_needed(menu_items);
            for (auto& it : org_items) {
                menu_items.push_back(std::move(it));
            }
        }
    }

    append_physical_edit_items(clean_primary, true);
    append_properties_item({clean_primary});

    return menu_items;
}

// ============================================================================
// Blank Area Context Menus (Object Type 1: Desktop & Object Type 2: Folder)
// ============================================================================

bool NativeContextMenuHost::ShowBackgroundContextMenu(
    HWND owner_hwnd,
    PointI screen_pt,
    const std::wstring& folder_path,
    const BackgroundViewMenuState& view_state,
    const ContextMenuCallbacks& callbacks) {
    std::vector<ui::PopupMenuItem> menu_items = BuildBackgroundContextMenuItems(
        owner_hwnd,
        screen_pt,
        folder_path,
        view_state,
        callbacks);
    if (menu_items.empty()) {
        return false;
    }
    return ui::PopupMenuWindow::Shared().ShowAtScreenPoint(
        SanitizeOwnerHwnd(owner_hwnd),
        screen_pt,
        std::move(menu_items));
}

std::vector<ui::PopupMenuItem> NativeContextMenuHost::BuildBackgroundContextMenuItems(
    HWND owner_hwnd,
    PointI screen_pt,
    const std::wstring& folder_path,
    const BackgroundViewMenuState& view_state,
    const ContextMenuCallbacks& callbacks) {
    std::wstring effective_folder = folder_path;
    if (desktop_model_ != nullptr &&
        (effective_folder.empty() || effective_folder == kVirtualPathDesktop ||
         effective_folder == L"Desktop" || effective_folder == L"桌面")) {
        effective_folder = desktop_model_->GetPersonalDesktopPath().wstring();
    } else if (!IsVirtualShellNodePath(effective_folder)) {
        effective_folder = os::FileSystemUtils::StripExtendedLengthPrefix(effective_folder);
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool is_desktop = view_state.is_desktop_background;
    const bool is_physical_folder =
        !effective_folder.empty() && !IsVirtualShellNodePath(effective_folder);
    const bool is_writable_folder =
        is_physical_folder && !os::DriveStorageUtils::IsPathOnReadOnlyVolume(effective_folder);
    const bool can_paste =
        is_writable_folder && FileOperationEngine::CanPasteFilesFromClipboard();

    core::ConfigCenter* config_center = config_center_;
    core::EventBus* event_bus = event_bus_;
    core::ThreadPool* thread_pool = thread_pool_;
    DesktopNamespaceModel* desktop_model = desktop_model_;
    PinnedItemsManager* pinned_mgr = pinned_manager_;
    FileOperationEngine* file_op = file_op_engine_;

    auto details_cb = callbacks.on_select_details_view;
    auto tier_cb = callbacks.on_change_icon_size_tier;
    auto auto_arrange_cb = callbacks.on_toggle_auto_arrange;
    auto align_grid_cb = callbacks.on_toggle_align_to_grid;
    auto show_icons_cb = callbacks.on_toggle_show_desktop_icons;
    auto sort_cb = callbacks.on_change_sort;
    auto refresh_cb = callbacks.on_refresh;
    auto new_item_cb = callbacks.on_new_item_created;
    auto pasted_cb = callbacks.on_items_pasted;

    const auto fm_cfg = (config_center != nullptr)
                            ? config_center->GetConfig().file_manager
                            : core::FileManagerConfig{};

    std::vector<ui::PopupMenuItem> menu_items;

    // 1. View Submenu
    {
        ui::PopupMenuItem view_menu{};
        view_menu.label = is_en ? L"View" : ZhUiC(L"查看");
        view_menu.icon = core::FluentIconGlyph::ViewGrid;

        auto add_tier_radio = [&](std::wstring label, IconSizeTier tier, bool checked_override) {
            ui::PopupMenuItem it{};
            it.label = std::move(label);
            it.is_checked = checked_override;
            it.is_radio_check = true;
            it.on_invoke = [tier_cb, tier]() {
                if (tier_cb) {
                    tier_cb(tier);
                }
            };
            view_menu.submenu_items.push_back(std::move(it));
        };

        if (is_desktop) {
            add_tier_radio(
                is_en ? L"Extra large icons" : ZhUiC(L"超大图标"),
                IconSizeTier::ExtraLarge,
                view_state.icon_size_tier == IconSizeTier::ExtraLarge);
            add_tier_radio(
                is_en ? L"Large icons" : ZhUiC(L"大图标"),
                IconSizeTier::Large,
                view_state.icon_size_tier == IconSizeTier::Large);
            add_tier_radio(
                is_en ? L"Medium icons" : ZhUiC(L"中图标"),
                IconSizeTier::Medium,
                view_state.icon_size_tier == IconSizeTier::Medium);
            add_tier_radio(
                is_en ? L"Small icons" : ZhUiC(L"小图标"),
                IconSizeTier::Small,
                view_state.icon_size_tier == IconSizeTier::Small);

            view_menu.submenu_items.push_back(ui::PopupMenuItem::Separator());

            ui::PopupMenuItem auto_arr{};
            auto_arr.label = is_en ? L"Auto arrange icons" : ZhUiC(L"自动排列图标");
            auto_arr.is_checked = view_state.auto_arrange_icons;
            auto_arr.on_invoke = [auto_arrange_cb, next = !view_state.auto_arrange_icons]() {
                if (auto_arrange_cb) {
                    auto_arrange_cb(next);
                }
            };
            view_menu.submenu_items.push_back(std::move(auto_arr));

            ui::PopupMenuItem align_grid{};
            align_grid.label = is_en ? L"Align icons to grid" : ZhUiC(L"将图标与网格对齐");
            align_grid.is_checked = view_state.align_icons_to_grid;
            align_grid.on_invoke = [align_grid_cb, next = !view_state.align_icons_to_grid]() {
                if (align_grid_cb) {
                    align_grid_cb(next);
                }
            };
            view_menu.submenu_items.push_back(std::move(align_grid));

            ui::PopupMenuItem show_icons{};
            show_icons.label = is_en ? L"Show desktop icons" : ZhUiC(L"显示桌面图标");
            show_icons.is_checked = view_state.show_desktop_icons;
            show_icons.on_invoke = [show_icons_cb, next = !view_state.show_desktop_icons]() {
                if (show_icons_cb) {
                    show_icons_cb(next);
                }
            };
            view_menu.submenu_items.push_back(std::move(show_icons));
        } else {
            if (details_cb) {
                ui::PopupMenuItem details_it{};
                details_it.label = is_en ? L"Details" : ZhUiC(L"详细信息");
                details_it.is_checked = view_state.is_details_view;
                details_it.is_radio_check = true;
                details_it.on_invoke = [details_cb]() { details_cb(); };
                view_menu.submenu_items.push_back(std::move(details_it));

                add_tier_radio(
                    is_en ? L"Small icons" : ZhUiC(L"小图标"),
                    IconSizeTier::Small,
                    !view_state.is_details_view && view_state.icon_size_tier == IconSizeTier::Small);
                add_tier_radio(
                    is_en ? L"Medium icons" : ZhUiC(L"中图标"),
                    IconSizeTier::Medium,
                    !view_state.is_details_view && view_state.icon_size_tier == IconSizeTier::Medium);
                add_tier_radio(
                    is_en ? L"Large icons" : ZhUiC(L"大图标"),
                    IconSizeTier::Large,
                    !view_state.is_details_view && view_state.icon_size_tier == IconSizeTier::Large);
                add_tier_radio(
                    is_en ? L"Extra large icons" : ZhUiC(L"超大图标"),
                    IconSizeTier::ExtraLarge,
                    !view_state.is_details_view && view_state.icon_size_tier == IconSizeTier::ExtraLarge);
            } else {
                add_tier_radio(
                    is_en ? L"Details" : ZhUiC(L"详细信息"),
                    IconSizeTier::Small,
                    view_state.icon_size_tier == IconSizeTier::Small);
                add_tier_radio(
                    is_en ? L"Medium icons" : ZhUiC(L"中图标"),
                    IconSizeTier::Medium,
                    view_state.icon_size_tier == IconSizeTier::Medium);
                add_tier_radio(
                    is_en ? L"Large icons" : ZhUiC(L"大图标"),
                    IconSizeTier::Large,
                    view_state.icon_size_tier == IconSizeTier::Large);
                add_tier_radio(
                    is_en ? L"Extra large icons" : ZhUiC(L"超大图标"),
                    IconSizeTier::ExtraLarge,
                    view_state.icon_size_tier == IconSizeTier::ExtraLarge);
            }
        }

        if (!view_state.is_desktop_background &&
            (callbacks.on_toggle_nav_pane || callbacks.on_toggle_command_bar)) {
            view_menu.submenu_items.push_back(ui::PopupMenuItem::Separator());
            if (callbacks.on_toggle_nav_pane) {
                ui::PopupMenuItem nav_it{};
                nav_it.label = is_en ? L"Navigation pane" : ZhUiC(L"导航窗格");
                nav_it.is_checked = view_state.show_nav_pane;
                const bool next_show = !view_state.show_nav_pane;
                auto cb = callbacks.on_toggle_nav_pane;
                nav_it.on_invoke = [cb, next_show]() { cb(next_show); };
                view_menu.submenu_items.push_back(std::move(nav_it));
            }
            if (callbacks.on_toggle_command_bar) {
                ui::PopupMenuItem cmd_it{};
                cmd_it.label = is_en ? L"Command bar" : ZhUiC(L"命令栏");
                cmd_it.is_checked = view_state.show_command_bar;
                const bool next_show = !view_state.show_command_bar;
                auto cb = callbacks.on_toggle_command_bar;
                cmd_it.on_invoke = [cb, next_show]() { cb(next_show); };
                view_menu.submenu_items.push_back(std::move(cmd_it));
            }
        }

        view_menu.submenu_items.push_back(ui::PopupMenuItem::Separator());

        {
            ui::PopupMenuItem item_cb{};
            item_cb.label = is_en ? L"Item check boxes" : ZhUiC(L"项目复选框");
            item_cb.is_checked = fm_cfg.show_item_checkboxes;
            item_cb.on_invoke = [config_center]() {
                if (config_center != nullptr) {
                    const auto cur = config_center->GetConfig().file_manager;
                    (void)config_center->UpdateShowItemCheckboxes(!cur.show_item_checkboxes);
                }
            };
            view_menu.submenu_items.push_back(std::move(item_cb));
        }

        ui::PopupMenuItem show_ext{};
        show_ext.label = is_en ? L"File name extensions" : ZhUiC(L"文件扩展名");
        show_ext.is_checked = fm_cfg.show_file_extensions;
        show_ext.on_invoke = [config_center]() {
            if (config_center != nullptr) {
                const auto cur = config_center->GetConfig().file_manager;
                (void)config_center->UpdateShellViewOptions(
                    !cur.show_file_extensions,
                    cur.show_hidden_files,
                    cur.show_super_hidden_files);
            }
        };
        view_menu.submenu_items.push_back(std::move(show_ext));

        ui::PopupMenuItem show_hid{};
        show_hid.label = is_en ? L"Hidden items" : ZhUiC(L"隐藏的项目");
        show_hid.is_checked = fm_cfg.show_hidden_files;
        show_hid.on_invoke = [config_center]() {
            if (config_center != nullptr) {
                const auto cur = config_center->GetConfig().file_manager;
                (void)config_center->UpdateShellViewOptions(
                    cur.show_file_extensions,
                    !cur.show_hidden_files,
                    cur.show_super_hidden_files);
            }
        };
        view_menu.submenu_items.push_back(std::move(show_hid));

        menu_items.push_back(std::move(view_menu));
    }

    // 2. Sort By Submenu
    {
        ui::PopupMenuItem sort_menu{};
        sort_menu.label = is_en ? L"Sort by" : ZhUiC(L"排序方式");
        sort_menu.icon = core::FluentIconGlyph::Sort;

        const ShellSortField cur_field = view_state.sort_field;
        const bool cur_asc = view_state.sort_ascending;

        auto add_sort_field = [&](std::wstring label, ShellSortField field) {
            ui::PopupMenuItem it{};
            it.label = std::move(label);
            it.is_checked = (cur_field == field);
            it.is_radio_check = true;
            it.on_invoke = [sort_cb, field, cur_field, cur_asc]() {
                if (sort_cb) {
                    const bool next_asc =
                        (cur_field == field) ? !cur_asc : DefaultSortAscendingForField(field);
                    sort_cb(field, next_asc);
                }
            };
            sort_menu.submenu_items.push_back(std::move(it));
        };

        if (is_desktop) {
            add_sort_field(is_en ? L"Name" : ZhUiC(L"名称"), ShellSortField::Name);
            add_sort_field(is_en ? L"Size" : ZhUiC(L"大小"), ShellSortField::Size);
            add_sort_field(is_en ? L"Item type" : ZhUiC(L"项目类型"), ShellSortField::ItemType);
            add_sort_field(is_en ? L"Date modified" : ZhUiC(L"修改日期"), ShellSortField::DateModified);
        } else {
            add_sort_field(is_en ? L"Name" : ZhUiC(L"名称"), ShellSortField::Name);
            if (view_state.is_cloud_sync_scope || cur_field == ShellSortField::CloudStatus) {
                add_sort_field(is_en ? L"Status" : ZhUiC(L"状态"), ShellSortField::CloudStatus);
            }
            add_sort_field(is_en ? L"Date added" : ZhUiC(L"添加日期"), ShellSortField::DateAdded);
            add_sort_field(is_en ? L"Date modified" : ZhUiC(L"修改日期"), ShellSortField::DateModified);
            add_sort_field(is_en ? L"Type" : ZhUiC(L"类型"), ShellSortField::ItemType);
            add_sort_field(is_en ? L"Size" : ZhUiC(L"大小"), ShellSortField::Size);
        }

        sort_menu.submenu_items.push_back(ui::PopupMenuItem::Separator());

        ui::PopupMenuItem asc_it{};
        asc_it.label = is_en ? L"Ascending" : ZhUiC(L"递增");
        asc_it.is_checked = cur_asc;
        asc_it.is_radio_check = true;
        asc_it.on_invoke = [sort_cb, cur_field]() {
            if (sort_cb) {
                sort_cb(cur_field, true);
            }
        };
        sort_menu.submenu_items.push_back(std::move(asc_it));

        ui::PopupMenuItem desc_it{};
        desc_it.label = is_en ? L"Descending" : ZhUiC(L"递减");
        desc_it.is_checked = !cur_asc;
        desc_it.is_radio_check = true;
        desc_it.on_invoke = [sort_cb, cur_field]() {
            if (sort_cb) {
                sort_cb(cur_field, false);
            }
        };
        sort_menu.submenu_items.push_back(std::move(desc_it));

        menu_items.push_back(std::move(sort_menu));
    }

    // 3. Refresh
    {
        ui::PopupMenuItem ref_it{};
        ref_it.label = is_en ? L"Refresh" : ZhUiC(L"刷新");
        ref_it.shortcut_hint = L"F5";
        ref_it.icon = core::FluentIconGlyph::Refresh;
        ref_it.on_invoke = [refresh_cb, desktop_model, is_desktop]() {
            if (refresh_cb) {
                refresh_cb();
            } else if (is_desktop && desktop_model != nullptr) {
                desktop_model->RefreshNow(true);
            }
        };
        menu_items.push_back(std::move(ref_it));
    }

    menu_items.push_back(ui::PopupMenuItem::Separator());

    // 4. Paste & Paste Shortcut
    {
        ui::PopupMenuItem paste_it{};
        paste_it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
        paste_it.shortcut_hint = L"Ctrl+V";
        paste_it.icon = core::FluentIconGlyph::Paste;
        paste_it.is_enabled = can_paste && (file_op != nullptr);
        paste_it.on_invoke = [file_op, pasted_cb, dest = effective_folder, owner_hwnd]() {
            if (file_op == nullptr) {
                return;
            }
            (void)file_op->PasteFilesFromClipboardAsync(
                dest,
                SanitizeOwnerHwnd(owner_hwnd),
                [pasted_cb](Result<FileOperationOutcome> res) {
                    if (res.IsOk() && !res.Value().created_or_affected_paths.empty() && pasted_cb) {
                        pasted_cb(res.Value().created_or_affected_paths);
                    }
                });
        };
        menu_items.push_back(std::move(paste_it));

        ui::PopupMenuItem paste_sc{};
        paste_sc.label = is_en ? L"Paste shortcut" : ZhUiC(L"粘贴快捷方式");
        paste_sc.icon = core::FluentIconGlyph::ShortcutArrow;
        paste_sc.is_enabled = can_paste && (file_op != nullptr);
        paste_sc.on_invoke = [file_op, pasted_cb, dest = effective_folder, owner_hwnd]() {
            if (file_op == nullptr) {
                return;
            }
            (void)file_op->PasteShortcutsFromClipboardAsync(
                dest,
                SanitizeOwnerHwnd(owner_hwnd),
                [pasted_cb](Result<FileOperationOutcome> res) {
                    if (res.IsOk() && !res.Value().created_or_affected_paths.empty() && pasted_cb) {
                        pasted_cb(res.Value().created_or_affected_paths);
                    }
                });
        };
        menu_items.push_back(std::move(paste_sc));

        auto format_undo_redo_label = [is_en](UndoTransactionKind kind, bool is_undo) -> std::wstring {
            switch (kind) {
                case UndoTransactionKind::Copy:
                    return is_undo ? (is_en ? L"Undo Copy" : ZhUiC(L"撤销复制"))
                                   : (is_en ? L"Redo Copy" : ZhUiC(L"重做复制"));
                case UndoTransactionKind::Move:
                    return is_undo ? (is_en ? L"Undo Move" : ZhUiC(L"撤销移动"))
                                   : (is_en ? L"Redo Move" : ZhUiC(L"重做移动"));
                case UndoTransactionKind::Rename:
                    return is_undo ? (is_en ? L"Undo Rename" : ZhUiC(L"撤销重命名"))
                                   : (is_en ? L"Redo Rename" : ZhUiC(L"重做重命名"));
                case UndoTransactionKind::DeleteToRecycleBin:
                case UndoTransactionKind::UnlinkReparsePoint:
                    return is_undo ? (is_en ? L"Undo Delete" : ZhUiC(L"撤销删除"))
                                   : (is_en ? L"Redo Delete" : ZhUiC(L"重做删除"));
                case UndoTransactionKind::NewItem:
                case UndoTransactionKind::CreateShortcut:
                    return is_undo ? (is_en ? L"Undo New" : ZhUiC(L"撤销新建"))
                                   : (is_en ? L"Redo New" : ZhUiC(L"重做新建"));
                case UndoTransactionKind::DesktopLayoutMove:
                    return is_undo ? (is_en ? L"Undo Icon Move" : ZhUiC(L"撤销图标移动"))
                                   : (is_en ? L"Redo Icon Move" : ZhUiC(L"重做图标移动"));
            }
            return is_undo ? (is_en ? L"Undo" : ZhUiC(L"撤销")) : (is_en ? L"Redo" : ZhUiC(L"重做"));
        };

        if (file_op != nullptr) {
            if (const auto undo_kind = file_op->PeekUndoKind(); undo_kind.has_value()) {
                ui::PopupMenuItem undo_it{};
                undo_it.label = format_undo_redo_label(*undo_kind, true);
                undo_it.shortcut_hint = L"Ctrl+Z";
                undo_it.icon = core::FluentIconGlyph::Undo;
                undo_it.on_invoke = [file_op, owner_hwnd]() {
                    if (file_op != nullptr) {
                        file_op->UndoLastAsync(SanitizeOwnerHwnd(owner_hwnd));
                    }
                };
                menu_items.push_back(std::move(undo_it));
            }

            if (const auto redo_kind = file_op->PeekRedoKind(); redo_kind.has_value()) {
                ui::PopupMenuItem redo_it{};
                redo_it.label = format_undo_redo_label(*redo_kind, false);
                redo_it.shortcut_hint = L"Ctrl+Y";
                redo_it.icon = core::FluentIconGlyph::Redo;
                redo_it.on_invoke = [file_op, owner_hwnd]() {
                    if (file_op != nullptr) {
                        file_op->RedoLastAsync(SanitizeOwnerHwnd(owner_hwnd));
                    }
                };
                menu_items.push_back(std::move(redo_it));
            }
        }
    }

    // 5. New Submenu (Folder, Shortcut, Text Document, + Discovered HKCR ShellNew types)
    if (is_writable_folder) {
        if (!menu_items.empty() && !menu_items.back().is_separator) {
            menu_items.push_back(ui::PopupMenuItem::Separator());
        }
        core::RenderEngine* render_engine = popup_services_.render_engine;
        ui::PopupMenuItem new_menu{};
        new_menu.label = is_en ? L"New" : ZhUiC(L"新建");
        new_menu.icon = core::FluentIconGlyph::Add;
        new_menu.submenu_builder = [render_engine,
                                    thread_pool,
                                    event_bus,
                                    desktop_model,
                                    file_op,
                                    new_item_cb,
                                    effective_folder,
                                    owner_hwnd]() {
            return BuildNewSubmenuItemsInternal(
                render_engine,
                thread_pool,
                event_bus,
                desktop_model,
                file_op,
                owner_hwnd,
                effective_folder,
                new_item_cb);
        };

        menu_items.push_back(std::move(new_menu));
    }

    // 6. Open in Terminal & Third-Party Background Extensions
    if (is_physical_folder) {
        if (!menu_items.empty() && !menu_items.back().is_separator) {
            menu_items.push_back(ui::PopupMenuItem::Separator());
        }
        ui::PopupMenuItem term_it{};
        term_it.label = is_en ? L"Open in Terminal" : ZhUiC(L"在终端中打开");
        term_it.icon = core::FluentIconGlyph::Terminal;
        term_it.on_invoke = [dest = effective_folder]() {
            LaunchTerminalInDirectory(dest);
        };
        menu_items.push_back(std::move(term_it));

        {
            ShellExtensionQueryContext bg_qctx{};
            bg_qctx.paths = {effective_folder};
            bg_qctx.is_background = true;
            bg_qctx.is_desktop_background = is_desktop;
            bg_qctx.shift_held = (::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            bg_qctx.owner_hwnd = SanitizeOwnerHwnd(owner_hwnd);
            bg_qctx.render_engine = popup_services_.render_engine;
            bg_qctx.event_bus = event_bus;
            bg_qctx.desktop_model = desktop_model;
            bg_qctx.on_refresh_cb = refresh_cb;
            if (config_center != nullptr) {
                bg_qctx.config = config_center->GetConfig().file_manager;
            }
            auto bg_ext_items = ShellContextExtensionManager::Instance().QueryMenuItems(bg_qctx);
            for (auto& ext_it : bg_ext_items) {
                menu_items.push_back(std::move(ext_it));
            }
        }
    }

    // 7. Folder Pinning + Properties (or LiteShell Display & Personalization settings on Desktop)
    if (is_desktop) {
        if (event_bus != nullptr) {
            const HMONITOR target_monitor = ::MonitorFromPoint(
                POINT{screen_pt.x, screen_pt.y}, MONITOR_DEFAULTTONEAREST);

            if (!menu_items.empty() && !menu_items.back().is_separator) {
                menu_items.push_back(ui::PopupMenuItem::Separator());
            }

            auto make_settings_item = [&](std::wstring label,
                                          core::FluentIconGlyph icon,
                                          events::SettingsTargetTab target_tab) {
                ui::PopupMenuItem it{};
                it.label = std::move(label);
                it.icon = icon;
                it.on_invoke = [event_bus, target_monitor, target_tab]() {
                    events::RequestToggleFlyoutEvent ev{};
                    ev.target = events::FlyoutKind::SettingsDialog;
                    ev.mode = events::FlyoutToggleMode::OpenOnly;
                    ev.anchorMonitor = target_monitor;
                    ev.settingsTab = target_tab;
                    event_bus->Publish(ev);
                };
                return it;
            };

            menu_items.push_back(make_settings_item(
                is_en ? L"Display settings" : ZhUiC(L"显示设置"),
                core::FluentIconGlyph::SecondScreen,
                events::SettingsTargetTab::Display));

            menu_items.push_back(make_settings_item(
                is_en ? L"Personalize" : ZhUiC(L"个性化"),
                core::FluentIconGlyph::Personalize,
                events::SettingsTargetTab::Personalization));
        }
    } else if (is_physical_folder) {
        if (pinned_mgr != nullptr) {
            if (!menu_items.empty() && !menu_items.back().is_separator) {
                menu_items.push_back(ui::PopupMenuItem::Separator());
            }
            const bool in_qa = pinned_mgr->IsPinned(events::PinTargetArea::QuickAccess, effective_folder);
            ui::PopupMenuItem qa_it{};
            qa_it.label = in_qa
                              ? (is_en ? L"Unpin current folder from Quick access"
                                       : ZhUiC(L"从快速访问取消固定当前文件夹"))
                              : (is_en ? L"Pin current folder to Quick access"
                                       : ZhUiC(L"固定当前文件夹到快速访问"));
            qa_it.icon = in_qa ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
            qa_it.on_invoke = [pinned_mgr, dest = effective_folder]() {
                (void)pinned_mgr->TogglePinItem(events::PinTargetArea::QuickAccess, dest);
            };
            menu_items.push_back(std::move(qa_it));

            const bool in_start = pinned_mgr->IsPinned(events::PinTargetArea::StartMenu, effective_folder);
            ui::PopupMenuItem start_it{};
            start_it.label = in_start
                                 ? (is_en ? L"Unpin from Start" : ZhUiC(L"从开始菜单取消固定"))
                                 : (is_en ? L"Pin to Start" : ZhUiC(L"固定到开始菜单"));
            start_it.icon = in_start ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin;
            start_it.on_invoke = [pinned_mgr, dest = effective_folder]() {
                (void)pinned_mgr->TogglePinItem(events::PinTargetArea::StartMenu, dest);
            };
            menu_items.push_back(std::move(start_it));
        }

        if (file_op != nullptr) {
            if (!menu_items.empty() && !menu_items.back().is_separator) {
                menu_items.push_back(ui::PopupMenuItem::Separator());
            }
            ui::PopupMenuItem prop_it{};
            prop_it.label = is_en ? L"Properties" : ZhUiC(L"属性");
            prop_it.shortcut_hint = L"Alt+Enter";
            prop_it.icon = core::FluentIconGlyph::Properties;
            prop_it.on_invoke = [file_op, dest = effective_folder, owner_hwnd]() {
                file_op->ShowNativePropertiesDialogAsync({dest}, SanitizeOwnerHwnd(owner_hwnd));
            };
            menu_items.push_back(std::move(prop_it));
        }
    }

    return menu_items;
}

} // namespace liteshell::shell_view
