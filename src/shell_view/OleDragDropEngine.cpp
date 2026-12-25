#include "shell_view/OleDragDropEngine.h"
#include "shell_view/PortableDeviceManager.h"
#include "os/system/DriveStorageUtils.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "core/render/TextureResourcePool.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/GlobalMemoryGuard.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/IconExtractionPipeline.h"

#include <cmath>
#include <cwctype>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace liteshell::shell_view {

namespace {

[[nodiscard]] bool IsVirtualNodePath(std::wstring_view path) noexcept {
    while (!path.empty() && std::iswspace(static_cast<wint_t>(path.front())) != 0) {
        path.remove_prefix(1);
    }
    if (path.empty()) {
        return false;
    }
    if (path.starts_with(L"::{")) {
        return true;
    }
    if (path.size() >= 6) {
        const std::wstring_view head = path.substr(0, 6);
        if (EqualsCaseInsensitiveAsciiW(head, L"shell:")) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsVirtualDesktopDestination(std::wstring_view folder_path) noexcept {
    return folder_path == kVirtualPathDesktop ||
           folder_path == L"Desktop" ||
           folder_path == L"桌面";
}

[[nodiscard]] const std::wstring& GetCachedPublicDesktopPath() {
    static const std::wstring s_public_desktop = []() {
        PWSTR p = nullptr;
        std::wstring res;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_PublicDesktop, KF_FLAG_DEFAULT, nullptr, &p)) && p) {
            res = p;
            ::CoTaskMemFree(p);
        }
        return res;
    }();
    return s_public_desktop;
}

[[nodiscard]] std::wstring ResolveVirtualDestinationFolderIfNeeded(std::wstring_view folder_path) {
    if (IsVirtualDesktopDestination(folder_path)) {
        static const std::wstring s_personal_desktop = []() {
            PWSTR p = nullptr;
            std::wstring res;
            if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &p)) && p) {
                res = p;
                ::CoTaskMemFree(p);
            }
            return res;
        }();
        if (!s_personal_desktop.empty()) {
            return s_personal_desktop;
        }
    }
    if (folder_path == kVirtualPathUserFiles || folder_path == kClsidUserFiles) {
        static const std::wstring s_user_profile = []() {
            PWSTR p = nullptr;
            std::wstring res;
            if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DEFAULT, nullptr, &p)) && p) {
                res = p;
                ::CoTaskMemFree(p);
            }
            return res;
        }();
        if (!s_user_profile.empty()) {
            return s_user_profile;
        }
    }
    return FileSystemUtils::StripExtendedLengthPrefix(folder_path);
}

[[nodiscard]] std::wstring NormalizeDirectoryForComparison(std::wstring_view raw_dir) {
    if (IsLinuxWslPath(raw_dir)) {
        return CanonicalizeLinuxWslPath(raw_dir);
    }
    std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(raw_dir);
    for (wchar_t& ch : clean) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (clean.size() > 3 && clean.back() == L'\\') {
        clean.pop_back();
    }
    if (clean.size() == 2 && clean[1] == L':') {
        clean.push_back(L'\\');
    }
    return clean;
}

struct DirectoryIdentity {
    std::wstring volume_id;     // e.g. "vol:\\?\volume{guid}" or "unc:\\server\share"
    std::wstring canonical_dir; // e.g. "\\?\volume{guid}\work" (follows subst/junctions/symlinks)
};

using DirectoryIdentityCache = std::unordered_map<std::wstring, DirectoryIdentity>;
using PathBoolCache = std::unordered_map<std::wstring, bool>;

[[nodiscard]] std::wstring ExtractUncShareRootLower(std::wstring_view clean_path) {
    if (!clean_path.starts_with(L"\\\\") || clean_path.starts_with(L"\\\\?\\")) {
        return {};
    }
    const size_t host_end = clean_path.find_first_of(L"\\/", 2);
    if (host_end == std::wstring_view::npos || host_end + 1 >= clean_path.size()) {
        return {};
    }
    const size_t share_end = clean_path.find_first_of(L"\\/", host_end + 1);
    std::wstring root(
        share_end == std::wstring_view::npos
            ? clean_path
            : clean_path.substr(0, share_end));
    for (wchar_t& ch : root) {
        if (ch == L'/') ch = L'\\';
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return root;
}

[[nodiscard]] std::wstring QueryMappedDriveRemoteShareLower(wchar_t upper_letter) {
    wchar_t subkey[32]{};
    std::swprintf(subkey, std::size(subkey), L"Network\\%c", upper_letter);
    wchar_t remote_path[MAX_PATH + 1]{};
    DWORD cb_data = sizeof(remote_path) - sizeof(wchar_t);
    DWORD reg_type = 0;
    if (::RegGetValueW(
            HKEY_CURRENT_USER,
            subkey,
            L"RemotePath",
            RRF_RT_REG_SZ,
            &reg_type,
            remote_path,
            &cb_data) == ERROR_SUCCESS &&
        remote_path[0] != L'\0') {
        return ExtractUncShareRootLower(remote_path);
    }
    return {};
}

// Resolves canonical underlying volume & directory identity for a path:
// - Follows Volume Mount Points, NTFS Directory Junctions, Symbolic Links, and `subst` drives on local media
//   via 0-access directory handle + GetFinalPathNameByHandleW(VOLUME_NAME_GUID).
// - Never blocks the UI thread on SMB/UNC network shares (resolves UNC & mapped drives in-memory/registry).
[[nodiscard]] DirectoryIdentity ResolveDirectoryIdentity(
    std::wstring_view raw_dir_path,
    DirectoryIdentityCache* session_cache = nullptr) {
    const std::wstring clean_dir = NormalizeDirectoryForComparison(raw_dir_path);
    if (clean_dir.empty() || IsVirtualNodePath(clean_dir)) {
        return {};
    }

    // WSL Plan 9 UNC paths: lowercase host+distro for volume/share identity while preserving
    // Linux VFS subpath case-sensitivity so sibling dirs like "Foo" and "foo" never collide.
    if (IsLinuxWslPath(clean_dir)) {
        std::wstring distro;
        std::wstring posix;
        if (!TryParseLinuxWslPath(clean_dir, &distro, &posix)) {
            return {};
        }
        std::wstring distro_lower = distro;
        for (wchar_t& ch : distro_lower) {
            if (ch >= L'A' && ch <= L'Z') {
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
        }
        std::wstring canon = std::wstring(kVirtualPathLinux) + L"\\" + distro_lower;
        if (posix.size() > 1) {
            canon.reserve(canon.size() + posix.size());
            for (const wchar_t ch : posix) {
                canon.push_back((ch == L'/') ? L'\\' : ch);
            }
        }
        if (session_cache != nullptr) {
            if (const auto it = session_cache->find(canon); it != session_cache->end()) {
                return it->second;
            }
        }
        DirectoryIdentity id{L"unc:\\\\wsl.localhost\\" + distro_lower, canon};
        if (session_cache != nullptr) {
            (*session_cache)[canon] = id;
        }
        return id;
    }

    std::wstring cache_key = clean_dir;
    for (wchar_t& ch : cache_key) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    if (session_cache != nullptr) {
        if (const auto it = session_cache->find(cache_key); it != session_cache->end()) {
            return it->second;
        }
    }

    auto store_and_return = [&](std::wstring vol, std::wstring canon) -> DirectoryIdentity {
        for (wchar_t& ch : vol) {
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        for (wchar_t& ch : canon) {
            if (ch == L'/') ch = L'\\';
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        while (!canon.empty() && canon.back() == L'\\') {
            canon.pop_back();
        }
        DirectoryIdentity id{std::move(vol), std::move(canon)};
        if (session_cache != nullptr) {
            (*session_cache)[cache_key] = id;
        }
        return id;
    };

    // 1. Direct UNC path ("\\server\share\...") — pure string parse, zero SMB network stall
    if (clean_dir.starts_with(L"\\\\")) {
        const std::wstring share_root = ExtractUncShareRootLower(clean_dir);
        return store_and_return(share_root.empty() ? std::wstring{} : (L"unc:" + share_root), cache_key);
    }

    // 2. Drive-letter path ("C:\...")
    if (clean_dir.size() >= 2 && clean_dir[1] == L':') {
        wchar_t upper_drv = clean_dir[0];
        if (upper_drv >= L'a' && upper_drv <= L'z') {
            upper_drv = static_cast<wchar_t>(upper_drv - L'a' + L'A');
        }
        const wchar_t root_slash[4] = {upper_drv, L':', L'\\', L'\0'};
        const UINT drive_type = ::GetDriveTypeW(root_slash);
        if (drive_type == DRIVE_REMOTE) {
            const std::wstring mapped_share = QueryMappedDriveRemoteShareLower(upper_drv);
            if (!mapped_share.empty()) {
                std::wstring mapped_canon = mapped_share;
                if (clean_dir.size() > 3) {
                    mapped_canon += clean_dir.substr(2);
                }
                return store_and_return(L"unc:" + mapped_share, std::move(mapped_canon));
            }
            return store_and_return(std::wstring(L"remote:") + upper_drv, cache_key);
        }

        // Walk up to nearest existing directory if leaf doesn't exist yet
        std::wstring probe_dir = clean_dir;
        for (int depth = 0; depth < 16 && !probe_dir.empty(); ++depth) {
            const std::wstring ext_probe = FileSystemUtils::ToExtendedLengthPath(probe_dir);
            HANDLE h_dir = ::CreateFileW(
                ext_probe.c_str(),
                0,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS,
                nullptr);
            if (h_dir != INVALID_HANDLE_VALUE) {
                wchar_t guid_buf[MAX_PATH * 2]{};
                const DWORD len = ::GetFinalPathNameByHandleW(
                    h_dir,
                    guid_buf,
                    static_cast<DWORD>(std::size(guid_buf)),
                    VOLUME_NAME_GUID);
                ::CloseHandle(h_dir);

                if (len > 0 && len < std::size(guid_buf)) {
                    const std::wstring_view sv(guid_buf, len);
                    // Extract "\\?\Volume{GUID}" prefix and retain full canonical path
                    if (sv.starts_with(L"\\\\?\\Volume{")) {
                        const size_t brace_end = sv.find(L'}', 11);
                        if (brace_end != std::wstring_view::npos) {
                            std::wstring full_canon(sv);
                            if (probe_dir.size() < clean_dir.size()) {
                                std::wstring_view rel = std::wstring_view(clean_dir).substr(probe_dir.size());
                                while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) {
                                    rel.remove_prefix(1);
                                }
                                if (!rel.empty()) {
                                    if (!full_canon.empty() && full_canon.back() != L'\\') {
                                        full_canon.push_back(L'\\');
                                    }
                                    full_canon.append(rel);
                                }
                            }
                            return store_and_return(
                                L"vol:" + std::wstring(sv.substr(0, brace_end + 1)),
                                std::move(full_canon));
                        }
                    }
                }
                break;
            }

            const std::wstring parent =
                NormalizeDirectoryForComparison(std::filesystem::path(probe_dir).parent_path().wstring());
            if (parent.empty() || parent == probe_dir) {
                break;
            }
            probe_dir = parent;
        }

        // Fallback: GetVolumePathNameW + GetVolumeNameForVolumeMountPointW -> drive root
        wchar_t vol_mount_pt[MAX_PATH + 1]{};
        const std::wstring ext_clean = FileSystemUtils::ToExtendedLengthPath(clean_dir);
        if (::GetVolumePathNameW(ext_clean.c_str(), vol_mount_pt, MAX_PATH) != FALSE &&
            vol_mount_pt[0] != L'\0') {
            std::wstring mount_str = FileSystemUtils::StripExtendedLengthPrefix(vol_mount_pt);
            if (!mount_str.empty() && mount_str.back() != L'\\') {
                mount_str.push_back(L'\\');
            }
            wchar_t vol_guid[64]{};
            if (::GetVolumeNameForVolumeMountPointW(mount_str.c_str(), vol_guid, 64) != FALSE &&
                vol_guid[0] != L'\0') {
                std::wstring_view gv(vol_guid);
                while (!gv.empty() && gv.back() == L'\\') {
                    gv.remove_suffix(1);
                }
                return store_and_return(L"vol:" + std::wstring(gv), cache_key);
            }
            return store_and_return(L"mnt:" + mount_str, cache_key);
        }

        return store_and_return(std::wstring(L"drv:") + upper_drv, cache_key);
    }

    return {};
}

[[nodiscard]] bool IsCandidateDirectoryForSelfDropCheck(
    std::wstring_view clean_path,
    PathBoolCache* dir_cache) {
    if (clean_path.empty() || IsVirtualNodePath(clean_path)) {
        return false;
    }
    // Avoid blocking UI thread on SMB/UNC shares; prefix check already handles direct UNC paths
    if (clean_path.starts_with(L"\\\\")) {
        return false;
    }

    std::wstring key(clean_path);
    for (wchar_t& ch : key) {
        if (ch == L'/') ch = L'\\';
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    if (dir_cache != nullptr) {
        if (const auto it = dir_cache->find(key); it != dir_cache->end()) {
            return it->second;
        }
    }

    if (clean_path.size() >= 2 && clean_path[1] == L':') {
        const wchar_t upper_drv = static_cast<wchar_t>(std::towupper(clean_path[0]));
        const wchar_t root_slash[4] = {upper_drv, L':', L'\\', L'\0'};
        if (::GetDriveTypeW(root_slash) == DRIVE_REMOTE) {
            if (dir_cache != nullptr) {
                (*dir_cache)[key] = false;
            }
            return false;
        }
    }

    const DWORD attrs = ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(clean_path).c_str());
    const bool is_dir = (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (dir_cache != nullptr) {
        (*dir_cache)[key] = is_dir;
    }
    return is_dir;
}

// Returns true if dropping dragged_files into target_folder would drop a folder into itself or its own descendant
// (including across `subst` drives, NTFS Junctions, and Directory Symlinks).
[[nodiscard]] bool IsSelfOrDescendantFolderDrop(
    std::span<const std::wstring> dragged_files,
    std::wstring_view target_folder,
    DirectoryIdentityCache* session_cache = nullptr,
    PathBoolCache* dir_cache = nullptr) {
    const std::wstring clean_dest = ResolveVirtualDestinationFolderIfNeeded(target_folder);
    if (clean_dest.empty() || IsVirtualNodePath(clean_dest)) {
        return false;
    }
    DirectoryIdentity dst_id{};
    bool dst_resolved = false;
    for (const auto& raw_src : dragged_files) {
        if (IsVirtualNodePath(raw_src)) {
            continue;
        }
        const std::wstring clean_src = NormalizeDirectoryForComparison(raw_src);
        if (clean_src.empty()) {
            continue;
        }
        if (IsPathEqualOrDescendantCaseAware(clean_dest, clean_src)) {
            return true;
        }
        // Regular files can never contain target_folder; skip CreateFileW + GetFinalPathNameByHandleW on files!
        if (!IsCandidateDirectoryForSelfDropCheck(clean_src, dir_cache)) {
            continue;
        }
        if (!dst_resolved) {
            dst_id = ResolveDirectoryIdentity(clean_dest, session_cache);
            dst_resolved = true;
        }
        if (!dst_id.canonical_dir.empty()) {
            const DirectoryIdentity src_id = ResolveDirectoryIdentity(clean_src, session_cache);
            if (!src_id.canonical_dir.empty() &&
                IsPathEqualOrDescendantCaseAware(dst_id.canonical_dir, src_id.canonical_dir)) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool IsDirectChildOfDestination(
    std::wstring_view raw_src,
    uint64_t dest_norm_hash,
    const DirectoryIdentity& dst_id,
    DirectoryIdentityCache* session_cache = nullptr) {
    if (IsVirtualNodePath(raw_src)) {
        return false;
    }
    const std::wstring clean_src = FileSystemUtils::StripExtendedLengthPrefix(raw_src);
    const std::wstring parent =
        NormalizeDirectoryForComparison(std::filesystem::path(clean_src).parent_path().wstring());
    if (parent.empty()) {
        return false;
    }
    if (HashNormalizedPathFnv1a64(parent) == dest_norm_hash) {
        return true;
    }
    if (!dst_id.canonical_dir.empty()) {
        const DirectoryIdentity src_parent_id = ResolveDirectoryIdentity(parent, session_cache);
        if (!src_parent_id.canonical_dir.empty() && src_parent_id.canonical_dir == dst_id.canonical_dir) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool AreAllItemsAlreadyDirectChildrenOf(
    std::span<const std::wstring> dragged_files,
    std::wstring_view clean_dest_folder,
    DirectoryIdentityCache* session_cache = nullptr,
    bool include_public_desktop = false) {
    if (dragged_files.empty() || clean_dest_folder.empty() || IsVirtualNodePath(clean_dest_folder)) {
        return false;
    }
    const uint64_t dest_hash =
        HashNormalizedPathFnv1a64(NormalizeDirectoryForComparison(clean_dest_folder));
    const DirectoryIdentity dst_id = ResolveDirectoryIdentity(clean_dest_folder, session_cache);

    uint64_t pub_hash = 0;
    DirectoryIdentity pub_id{};
    if (include_public_desktop) {
        const std::wstring& pub_desk = GetCachedPublicDesktopPath();
        if (!pub_desk.empty()) {
            pub_hash = HashNormalizedPathFnv1a64(NormalizeDirectoryForComparison(pub_desk));
            pub_id = ResolveDirectoryIdentity(pub_desk, session_cache);
        }
    }

    for (const auto& raw_src : dragged_files) {
        if (IsDirectChildOfDestination(raw_src, dest_hash, dst_id, session_cache)) {
            continue;
        }
        if (pub_hash != 0 && IsDirectChildOfDestination(raw_src, pub_hash, pub_id, session_cache)) {
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] DWORD ComputeDropEffectInternal(
    std::span<const std::wstring> source_paths,
    std::wstring_view destination_folder,
    DWORD grf_key_state,
    DWORD allowed_effects,
    bool allow_same_folder_move,
    DirectoryIdentityCache* volume_cache) noexcept {
    if (source_paths.empty() || allowed_effects == DROPEFFECT_NONE) {
        return DROPEFFECT_NONE;
    }

    const bool ctrl = (grf_key_state & MK_CONTROL) != 0;
    const bool shift = (grf_key_state & MK_SHIFT) != 0;
    const bool alt = (grf_key_state & MK_ALT) != 0;

    bool any_virtual_source = false;
    for (const auto& src : source_paths) {
        if (IsVirtualNodePath(src)) {
            any_virtual_source = true;
            break;
        }
    }

    // Virtual shell nodes (This PC / Recycle Bin / Network / User's Files):
    // - Link-only outbound drag (e.g. Start Menu): always create shortcut (DROPEFFECT_LINK).
    // - On Desktop blank grid without copy/link modifier: rearrange icon cell (DROPEFFECT_MOVE).
    // - Dropped into any folder: only shortcut creation (DROPEFFECT_LINK) is valid.
    if (any_virtual_source) {
        if (allowed_effects == DROPEFFECT_LINK) {
            return DROPEFFECT_LINK;
        }
        if (allow_same_folder_move && !ctrl && !alt && (allowed_effects & DROPEFFECT_MOVE) != 0) {
            return DROPEFFECT_MOVE;
        }
        return (allowed_effects & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
    }

    try {
        const bool is_virtual_desktop_dest = IsVirtualDesktopDestination(destination_folder);
        const std::wstring dst_clean = ResolveVirtualDestinationFolderIfNeeded(destination_folder);
        if (dst_clean.empty() || IsVirtualNodePath(dst_clean) ||
            os::DriveStorageUtils::IsPathOnReadOnlyVolume(dst_clean)) {
            return DROPEFFECT_NONE;
        }

        // Link-only drag source (e.g., Start Menu dragging out to create a shortcut):
        // always permit creating a shortcut even if the target file already resides in dst_clean.
        if (allowed_effects == DROPEFFECT_LINK) {
            return DROPEFFECT_LINK;
        }

        // 1. Explicit modifier keys (Win11 standard: Alt / Ctrl+Shift = Link, Ctrl = Copy, Shift = Move)
        if (alt || (ctrl && shift)) {
            return (allowed_effects & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
        }
        if (ctrl && !shift) {
            return (allowed_effects & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        }

        const bool all_in_same_folder =
            !allow_same_folder_move &&
            AreAllItemsAlreadyDirectChildrenOf(
                source_paths, dst_clean, volume_cache, is_virtual_desktop_dest);
        if (all_in_same_folder) {
            return DROPEFFECT_NONE;
        }

        if (shift && !ctrl) {
            return (allowed_effects & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
        }

        // 2. Desktop internal rearrange of existing desktop items defaults to in-place Move
        if (allow_same_folder_move && (allowed_effects & DROPEFFECT_MOVE) != 0) {
            return DROPEFFECT_MOVE;
        }

        // 3. Default volume policy: Move iff EVERY dragged item shares the destination's underlying volume
        const DirectoryIdentity dst_id = ResolveDirectoryIdentity(dst_clean, volume_cache);
        bool all_same_volume = !dst_id.volume_id.empty();
        if (all_same_volume) {
            for (const auto& raw_src : source_paths) {
                const std::wstring clean_src = FileSystemUtils::StripExtendedLengthPrefix(raw_src);
                const std::wstring src_parent =
                    std::filesystem::path(clean_src).parent_path().wstring();
                const DirectoryIdentity src_id =
                    ResolveDirectoryIdentity(src_parent.empty() ? clean_src : src_parent, volume_cache);
                if (src_id.volume_id.empty() || src_id.volume_id != dst_id.volume_id) {
                    all_same_volume = false;
                    break;
                }
            }
        }

        if (all_same_volume && (allowed_effects & DROPEFFECT_MOVE) != 0) {
            return DROPEFFECT_MOVE;
        }
    } catch (...) {
    }

    if ((allowed_effects & DROPEFFECT_COPY) != 0) {
        return DROPEFFECT_COPY;
    }
    if ((allowed_effects & DROPEFFECT_MOVE) != 0) {
        return DROPEFFECT_MOVE;
    }
    return allowed_effects & DROPEFFECT_LINK;
}

[[nodiscard]] bool HasExecutableTargetExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view ext = path.substr(dot);
    return EqualsCaseInsensitiveAsciiW(ext, L".exe") ||
           EqualsCaseInsensitiveAsciiW(ext, L".bat") ||
           EqualsCaseInsensitiveAsciiW(ext, L".cmd") ||
           EqualsCaseInsensitiveAsciiW(ext, L".com") ||
           EqualsCaseInsensitiveAsciiW(ext, L".msi");
}

[[nodiscard]] std::wstring FormatFriendlyDropTargetName(
    const DropTargetHitResult& hit,
    bool is_en) {
    if (!hit.target_display_name.empty()) {
        return hit.target_display_name;
    }

    if (hit.kind == DropEntityKind::PinTargetArea) {
        switch (hit.pin_area) {
            case events::PinTargetArea::QuickAccess:
                return std::wstring(Tr(StringId::FileMgrQuickAccess));
            case events::PinTargetArea::StartMenu:
                return std::wstring(Tr(StringId::TaskbarStartTooltip));
            case events::PinTargetArea::Taskbar:
                return is_en ? L"Taskbar" : ZhUiC(L"任务栏");
            default:
                return {};
        }
    }

    if (hit.kind == DropEntityKind::RecycleBinItem) {
        return std::wstring(Tr(StringId::DesktopRecycleBin));
    }

    const std::wstring stripped = FileSystemUtils::StripExtendedLengthPrefix(hit.target_path);
    if (stripped.empty()) {
        return {};
    }
    if (stripped == kVirtualPathDesktop || stripped == L"Desktop" || stripped == L"桌面") {
        return is_en ? L"Desktop" : ZhUiC(L"桌面");
    }
    if (stripped == kVirtualPathUserFiles || stripped == kClsidUserFiles) {
        return std::wstring(Tr(StringId::DesktopUserFolder));
    }
    if (stripped == kVirtualPathRecycleBin || stripped == kClsidRecycleBin) {
        return std::wstring(Tr(StringId::DesktopRecycleBin));
    }

    // Drive root ("C:\" or "C:")
    if ((stripped.size() == 2 && stripped[1] == L':') ||
        (stripped.size() == 3 && stripped[1] == L':' &&
         (stripped[2] == L'\\' || stripped[2] == L'/'))) {
        const wchar_t upper = static_cast<wchar_t>(std::towupper(stripped[0]));
        return is_en
            ? (std::wstring(L"Drive (") + upper + L":)")
            : (std::wstring(ZhUi(L"磁盘 (")) + upper + L":)");
    }

    std::wstring trimmed = stripped;
    while (trimmed.size() > 1 && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.pop_back();
    }
    if (hit.kind == DropEntityKind::ExecutableOrShortcutItem) {
        const std::filesystem::path p(trimmed);
        const std::wstring ext = p.extension().wstring();
        if (DesktopNamespaceModel::IsNeverShowExtension(ext) && !p.stem().empty()) {
            return p.stem().wstring();
        }
        if (!p.filename().empty()) {
            return p.filename().wstring();
        }
    }
    const size_t slash = trimmed.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash + 1 < trimmed.size()) {
        return trimmed.substr(slash + 1);
    }
    return trimmed;
}

[[nodiscard]] CLIPFORMAT GetDropDescriptionClipFormat() noexcept {
    static const CLIPFORMAT s_cf =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_DROPDESCRIPTION));
    return s_cf;
}

[[nodiscard]] CLIPFORMAT GetInDragLoopClipFormat() noexcept {
    static const CLIPFORMAT s_cf =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_INDRAGLOOP));
    return s_cf;
}

[[nodiscard]] CLIPFORMAT GetIsShowingLayeredClipFormat() noexcept {
    static const CLIPFORMAT s_cf =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(L"IsShowingLayered"));
    return s_cf;
}

void WriteDwordToDataObject(IDataObject* data_obj, CLIPFORMAT cf, DWORD value) noexcept {
    if (data_obj == nullptr || cf == 0) {
        return;
    }
    HGLOBAL h_glob = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    if (h_glob == nullptr) {
        return;
    }
    if (auto* ptr = static_cast<DWORD*>(::GlobalLock(h_glob))) {
        *ptr = value;
        ::GlobalUnlock(h_glob);
    } else {
        ::GlobalFree(h_glob);
        return;
    }

    FORMATETC fmt{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM med{};
    med.tymed = TYMED_HGLOBAL;
    med.hGlobal = h_glob;
    if (FAILED(data_obj->SetData(&fmt, &med, TRUE))) {
        ::GlobalFree(h_glob);
    }
}

[[nodiscard]] bool ReadDwordFromDataObject(
    IDataObject* data_obj,
    CLIPFORMAT cf,
    DWORD& out_value) noexcept {
    out_value = 0;
    if (data_obj == nullptr || cf == 0) {
        return false;
    }
    FORMATETC fmt{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (FAILED(data_obj->GetData(&fmt, &stg))) {
        return false;
    }
    bool ok = false;
    if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr &&
        ::GlobalSize(stg.hGlobal) >= sizeof(DWORD)) {
        if (const auto* ptr = static_cast<const DWORD*>(::GlobalLock(stg.hGlobal))) {
            out_value = *ptr;
            ok = true;
            ::GlobalUnlock(stg.hGlobal);
        }
    }
    ::ReleaseStgMedium(&stg);
    return ok;
}

[[nodiscard]] bool ReadDropDescriptionTypeFromDataObject(
    IDataObject* data_obj,
    DROPIMAGETYPE& out_type) noexcept {
    out_type = DROPIMAGE_INVALID;
    const CLIPFORMAT cf = GetDropDescriptionClipFormat();
    if (data_obj == nullptr || cf == 0) {
        return false;
    }
    FORMATETC fmt{cf, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (FAILED(data_obj->GetData(&fmt, &stg))) {
        return false;
    }
    bool ok = false;
    if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr &&
        ::GlobalSize(stg.hGlobal) >= sizeof(DROPDESCRIPTION)) {
        if (const auto* dd = static_cast<const DROPDESCRIPTION*>(::GlobalLock(stg.hGlobal))) {
            out_type = dd->type;
            ok = true;
            ::GlobalUnlock(stg.hGlobal);
        }
    }
    ::ReleaseStgMedium(&stg);
    return ok;
}

[[nodiscard]] bool CanPinSinglePathToQuickAccess(
    std::wstring_view raw_path,
    PathBoolCache* dir_cache = nullptr) noexcept {
    const std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(raw_path);
    if (clean.empty()) {
        return false;
    }
    if (clean == kVirtualPathDesktop ||
        clean == kVirtualPathUserFiles ||
        clean == kClsidUserFiles ||
        IsUncHostRootPath(clean) ||
        IsUncShareRootPath(clean) ||
        IsLinuxWslDistroRootPath(clean)) {
        return true;
    }
    if (IsVirtualNodePath(clean) || IsControlPanelVirtualPath(clean) ||
        PortableDeviceManager::IsPortableDevicePath(clean)) {
        return false;
    }

    const size_t dot = clean.find_last_of(L'.');
    const size_t slash = clean.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        const std::wstring_view ext(clean.data() + dot, clean.size() - dot);
        if (EqualsCaseInsensitiveAsciiW(ext, L".url")) {
            return false;
        }
        if (EqualsCaseInsensitiveAsciiW(ext, L".lnk")) {
            DropEntityKind resolved_kind = DropEntityKind::None;
            std::wstring resolved_target;
            OleDragDropEngine::ClassifyShortcutDropTarget(clean, resolved_kind, resolved_target);
            return resolved_kind == DropEntityKind::SubFolderItem && !resolved_target.empty();
        }
    }

    try {
        std::wstring key = clean;
        for (wchar_t& ch : key) {
            if (ch == L'/') ch = L'\\';
            if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
        if (dir_cache != nullptr) {
            if (const auto it = dir_cache->find(key); it != dir_cache->end()) {
                return it->second;
            }
        }
        const DWORD attrs =
            ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(clean).c_str());
        const bool is_dir =
            (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
        if (dir_cache != nullptr) {
            (*dir_cache)[key] = is_dir;
        }
        return is_dir;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool AreAllItemsPinnableToQuickAccess(
    std::span<const std::wstring> paths,
    PathBoolCache* dir_cache = nullptr) noexcept {
    if (paths.empty()) {
        return false;
    }
    for (const auto& p : paths) {
        if (!CanPinSinglePathToQuickAccess(p, dir_cache)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] HWND QueryDragWindowFromDataObject(IDataObject* data_obj) noexcept {
    if (data_obj == nullptr) {
        return nullptr;
    }
    static const CLIPFORMAT s_cf_drag_wnd =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(L"DragWindow"));
    if (s_cf_drag_wnd == 0) {
        return nullptr;
    }

    FORMATETC fmt{s_cf_drag_wnd, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (FAILED(data_obj->GetData(&fmt, &stg))) {
        return nullptr;
    }

    HWND drag_hwnd = nullptr;
    if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr &&
        ::GlobalSize(stg.hGlobal) >= sizeof(DWORD)) {
        if (const auto* raw_handle = static_cast<const DWORD*>(::GlobalLock(stg.hGlobal))) {
            drag_hwnd = static_cast<HWND>(ULongToHandle(*raw_handle));
            ::GlobalUnlock(stg.hGlobal);
        }
    }
    ::ReleaseStgMedium(&stg);
    return (drag_hwnd != nullptr && ::IsWindow(drag_hwnd) != FALSE) ? drag_hwnd : nullptr;
}

void NotifyDragWindowUpdate(IDataObject* data_obj) noexcept {
    constexpr UINT kDdwmUpdateWindow = WM_USER + 3; // DDWM_UPDATEWINDOW
    if (const HWND drag_hwnd = QueryDragWindowFromDataObject(data_obj)) {
        (void)::SendNotifyMessageW(drag_hwnd, kDdwmUpdateWindow, 0, 0);
    }
}

void WriteDropDescriptionToDataObject(
    IDataObject* data_obj,
    DROPIMAGETYPE image_type,
    std::wstring_view message,
    std::wstring_view insert_text) noexcept {
    if (data_obj == nullptr) {
        return;
    }
    const CLIPFORMAT cf = GetDropDescriptionClipFormat();
    if (cf == 0) {
        return;
    }

    HGLOBAL h_glob = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPDESCRIPTION));
    if (h_glob == nullptr) {
        return;
    }
    auto* dd = static_cast<DROPDESCRIPTION*>(::GlobalLock(h_glob));
    if (dd == nullptr) {
        ::GlobalFree(h_glob);
        return;
    }

    dd->type = image_type;
    if (!message.empty()) {
        const size_t msg_len = (std::min)(message.size(), static_cast<size_t>(MAX_PATH - 1));
        std::wmemcpy(dd->szMessage, message.data(), msg_len);
        dd->szMessage[msg_len] = L'\0';
    }
    if (!insert_text.empty()) {
        const size_t ins_len = (std::min)(insert_text.size(), static_cast<size_t>(MAX_PATH - 1));
        std::wmemcpy(dd->szInsert, insert_text.data(), ins_len);
        dd->szInsert[ins_len] = L'\0';
    }
    ::GlobalUnlock(h_glob);

    FORMATETC fmt{};
    fmt.cfFormat = cf;
    fmt.ptd = nullptr;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;

    STGMEDIUM med{};
    med.tymed = TYMED_HGLOBAL;
    med.hGlobal = h_glob;
    med.pUnkForRelease = nullptr;

    if (FAILED(data_obj->SetData(&fmt, &med, TRUE))) {
        ::GlobalFree(h_glob);
    }
}

// ============================================================================
// Drag Visual Thumbnail Builder (32-bpp Premultiplied ARGB SHDRAGIMAGE)
// ============================================================================

[[nodiscard]] HICON QueryFastDragItemIcon(std::wstring_view raw_path) noexcept {
    if (raw_path.empty()) {
        return nullptr;
    }

    std::wstring lookup_path(raw_path);
    if (lookup_path == kVirtualPathThisPc) {
        lookup_path = kClsidThisPc;
    } else if (lookup_path == kVirtualPathRecycleBin) {
        lookup_path = kClsidRecycleBin;
    } else if (lookup_path == kVirtualPathUserFiles) {
        lookup_path = kClsidUserFiles;
    } else if (lookup_path == kVirtualPathNetwork) {
        lookup_path = kClsidNetwork;
    } else if (IsLinuxWslRootPath(lookup_path)) {
        wchar_t sys_dir[MAX_PATH]{};
        const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
        const std::wstring wsl_exe =
            (sys_len > 0 && sys_len < MAX_PATH)
                ? (std::wstring(sys_dir, sys_len) + L"\\wsl.exe")
                : L"C:\\Windows\\System32\\wsl.exe";
        HICON h_large = nullptr;
        if (::ExtractIconExW(wsl_exe.c_str(), 0, &h_large, nullptr, 1) > 0 && h_large != nullptr) {
            return h_large;
        }
        lookup_path = kClsidLinux;
    }

    if (IsVirtualNodePath(lookup_path)) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        HICON h_icon = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(lookup_path.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            SHFILEINFOW sfi{};
            if (::SHGetFileInfoW(
                    reinterpret_cast<LPCWSTR>(pidl),
                    0,
                    &sfi,
                    sizeof(sfi),
                    SHGFI_PIDL | SHGFI_ICON | SHGFI_LARGEICON) != 0) {
                h_icon = sfi.hIcon;
            }
            ::CoTaskMemFree(pidl);
        }
        return h_icon;
    }

    const std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(lookup_path);
    SHFILEINFOW sfi{};
    // Avoid blocking UI thread on UNC shares by querying shell icon via attributes on remote paths
    if (clean.starts_with(L"\\\\")) {
        // WSL distro names and UNC host/share names often contain dots (e.g. "Ubuntu-22.04",
        // "\\192.168.1.10", "\\nas\share.v1"); always treat these roots as directories.
        const bool is_root_dir =
            IsLinuxWslDistroRootPath(clean) ||
            IsUncHostRootPath(clean) ||
            IsUncShareRootPath(clean);
        const bool looks_file = !is_root_dir && (clean.find_last_of(L'.') > clean.find_last_of(L"\\/"));
        if (::SHGetFileInfoW(
                clean.c_str(),
                looks_file ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_DIRECTORY,
                &sfi,
                sizeof(sfi),
                SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_LARGEICON) != 0) {
            return sfi.hIcon;
        }
        return nullptr;
    }

    if (::SHGetFileInfoW(clean.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) != 0) {
        return sfi.hIcon;
    }
    if (::SHGetFileInfoW(
            clean.c_str(),
            FILE_ATTRIBUTE_NORMAL,
            &sfi,
            sizeof(sfi),
            SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_LARGEICON) != 0) {
        return sfi.hIcon;
    }
    return nullptr;
}

void BlendPremultipliedPixel(uint32_t& dst_px, uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
    if (a == 0) {
        return;
    }
    const uint32_t src_b = (static_cast<uint32_t>(b) * a + 127u) / 255u;
    const uint32_t src_g = (static_cast<uint32_t>(g) * a + 127u) / 255u;
    const uint32_t src_r = (static_cast<uint32_t>(r) * a + 127u) / 255u;
    if (a == 255) {
        dst_px = (255u << 24) | (src_r << 16) | (src_g << 8) | src_b;
        return;
    }
    const uint32_t inv_a = 255u - a;
    const uint32_t out_b = src_b + (((dst_px & 0xFFu) * inv_a + 127u) / 255u);
    const uint32_t out_g = src_g + ((((dst_px >> 8) & 0xFFu) * inv_a + 127u) / 255u);
    const uint32_t out_r = src_r + ((((dst_px >> 16) & 0xFFu) * inv_a + 127u) / 255u);
    const uint32_t out_a = a + ((((dst_px >> 24) & 0xFFu) * inv_a + 127u) / 255u);
    dst_px = ((std::min)(255u, out_a) << 24) |
             ((std::min)(255u, out_r) << 16) |
             ((std::min)(255u, out_g) << 8) |
             (std::min)(255u, out_b);
}

void DrawCountBadgeOnDib(
    uint32_t* bits,
    int bmp_w,
    int bmp_h,
    size_t item_count,
    uint32_t dpi) noexcept {
    if (bits == nullptr || item_count <= 1 || bmp_w <= 16 || bmp_h <= 16) {
        return;
    }

    const std::wstring count_text =
        (item_count > 999) ? L"999+" : std::to_wstring(item_count);
    const int pill_h = (std::max)(18, ::MulDiv(20, static_cast<int>(dpi), 96));
    const int char_w = (std::max)(6, ::MulDiv(7, static_cast<int>(dpi), 96));
    const int pad_x = (std::max)(8, ::MulDiv(10, static_cast<int>(dpi), 96));
    const int pill_w = (std::min)(
        bmp_w - 4,
        (std::max)(pill_h, pad_x + static_cast<int>(count_text.size()) * char_w));

    const int left = bmp_w - pill_w - 2;
    const int top = 2; // Top-down logical coordinate
    const float radius = static_cast<float>(pill_h) * 0.5f;
    const float cx_l = static_cast<float>(left) + radius;
    const float cx_r = static_cast<float>(left + pill_w) - radius;
    const float cy = static_cast<float>(top) + radius;

    // Anti-aliased rounded Win11 accent pill (#0067C0) with crisp 1px white border
    for (int y = (std::max)(0, top - 1); y <= (std::min)(bmp_h - 1, top + pill_h + 1); ++y) {
        const int dib_row = (bmp_h - 1) - y; // Bottom-up DIB row
        for (int x = (std::max)(0, left - 1); x <= (std::min)(bmp_w - 1, left + pill_w + 1); ++x) {
            const float px = static_cast<float>(x) + 0.5f;
            const float py = static_cast<float>(y) + 0.5f;
            const float clamped_cx = std::clamp(px, cx_l, cx_r);
            const float dist = std::hypot(px - clamped_cx, py - cy);
            const float edge = radius - dist;
            if (edge <= -0.75f) {
                continue;
            }
            const float cov = std::clamp(edge + 0.5f, 0.0f, 1.0f);
            const bool is_border = (edge < 1.15f);
            const uint8_t r = is_border ? 255 : 0;
            const uint8_t g = is_border ? 255 : 103;
            const uint8_t b = is_border ? 255 : 192;
            const uint8_t a = static_cast<uint8_t>(std::lround(cov * 245.0f));
            BlendPremultipliedPixel(bits[dib_row * bmp_w + x], r, g, b, a);
        }
    }

    // Render crisp grayscale text mask on temporary small DIB and composite white text
    BITMAPINFO mask_bmi{};
    mask_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    mask_bmi.bmiHeader.biWidth = pill_w;
    mask_bmi.bmiHeader.biHeight = pill_h;
    mask_bmi.bmiHeader.biPlanes = 1;
    mask_bmi.bmiHeader.biBitCount = 32;
    mask_bmi.bmiHeader.biCompression = BI_RGB;

    void* mask_void = nullptr;
    HDC hdc = ::CreateCompatibleDC(nullptr);
    if (hdc == nullptr) {
        return;
    }
    HBITMAP h_mask = ::CreateDIBSection(hdc, &mask_bmi, DIB_RGB_COLORS, &mask_void, nullptr, 0);
    if (h_mask != nullptr && mask_void != nullptr) {
        HGDIOBJ old_bmp = ::SelectObject(hdc, h_mask);
        const int font_h = -::MulDiv(11, static_cast<int>(dpi), 96);
        HFONT h_font = ::CreateFontW(
            font_h,
            0,
            0,
            0,
            FW_SEMIBOLD,
            FALSE,
            FALSE,
            FALSE,
            DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY,
            DEFAULT_PITCH | FF_SWISS,
            L"Segoe UI");
        HGDIOBJ old_font = h_font ? ::SelectObject(hdc, h_font) : nullptr;
        ::SetBkMode(hdc, OPAQUE);
        ::SetBkColor(hdc, RGB(0, 0, 0));
        ::SetTextColor(hdc, RGB(255, 255, 255));
        RECT rc{0, 0, pill_w, pill_h};
        ::DrawTextW(
            hdc,
            count_text.c_str(),
            static_cast<int>(count_text.size()),
            &rc,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        ::GdiFlush();

        const auto* mask_px = static_cast<const uint32_t*>(mask_void);
        for (int my = 0; my < pill_h; ++my) {
            const int dst_y = top + my;
            if (dst_y < 0 || dst_y >= bmp_h) {
                continue;
            }
            const int mask_row = (pill_h - 1) - my;
            const int dst_row = (bmp_h - 1) - dst_y;
            for (int mx = 0; mx < pill_w; ++mx) {
                const int dst_x = left + mx;
                if (dst_x < 0 || dst_x >= bmp_w) {
                    continue;
                }
                const uint32_t mp = mask_px[mask_row * pill_w + mx];
                const uint8_t lum = static_cast<uint8_t>((std::max)(
                    {mp & 0xFFu, (mp >> 8) & 0xFFu, (mp >> 16) & 0xFFu}));
                if (lum > 8) {
                    BlendPremultipliedPixel(bits[dst_row * bmp_w + dst_x], 255, 255, 255, lum);
                }
            }
        }

        if (old_font) ::SelectObject(hdc, old_font);
        if (h_font) ::DeleteObject(h_font);
        ::SelectObject(hdc, old_bmp);
        ::DeleteObject(h_mask);
    }
    ::DeleteDC(hdc);
}

[[nodiscard]] CLIPFORMAT GetPinnedShortcutClipboardFormat() noexcept {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(
        ::RegisterClipboardFormatW(L"LiteShell.PinnedShortcutSpec.v1"));
    return cf;
}

[[nodiscard]] CLIPFORMAT GetShellIdListClipboardFormat() noexcept {
    static const CLIPFORMAT cf = static_cast<CLIPFORMAT>(
        ::RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    return cf;
}

[[nodiscard]] HGLOBAL SerializePinnedShortcutSpecGlobal(const PinnedShortcutSpec& spec) noexcept {
    auto write_str = [](std::vector<uint8_t>& buf, const std::wstring& s) {
        const uint32_t len = static_cast<uint32_t>(s.size());
        const auto* len_p = reinterpret_cast<const uint8_t*>(&len);
        buf.insert(buf.end(), len_p, len_p + sizeof(len));
        if (len > 0) {
            const auto* ch_p = reinterpret_cast<const uint8_t*>(s.data());
            buf.insert(buf.end(), ch_p, ch_p + len * sizeof(wchar_t));
        }
    };
    try {
        std::vector<uint8_t> buf;
        buf.reserve(256);
        const uint32_t version = 1;
        const auto* v_p = reinterpret_cast<const uint8_t*>(&version);
        buf.insert(buf.end(), v_p, v_p + sizeof(version));
        const uint32_t flags = (spec.run_as_admin ? 1u : 0u) | (spec.is_uri ? 2u : 0u);
        const auto* f_p = reinterpret_cast<const uint8_t*>(&flags);
        buf.insert(buf.end(), f_p, f_p + sizeof(flags));
        write_str(buf, spec.display_name);
        write_str(buf, spec.target_path);
        write_str(buf, spec.arguments);
        write_str(buf, spec.working_dir);

        HGLOBAL hg = ::GlobalAlloc(GMEM_MOVEABLE, buf.size());
        if (!hg) {
            return nullptr;
        }
        void* dst = ::GlobalLock(hg);
        if (!dst) {
            ::GlobalFree(hg);
            return nullptr;
        }
        std::memcpy(dst, buf.data(), buf.size());
        ::GlobalUnlock(hg);
        return hg;
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] std::optional<PinnedShortcutSpec> TryExtractPinnedShortcutSpec(IDataObject* data_obj) {
    if (!data_obj) {
        return std::nullopt;
    }
    const CLIPFORMAT cf = GetPinnedShortcutClipboardFormat();
    if (cf == 0) {
        return std::nullopt;
    }
    FORMATETC fmt{};
    fmt.cfFormat = cf;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;

    STGMEDIUM stg{};
    if (FAILED(data_obj->GetData(&fmt, &stg))) {
        return std::nullopt;
    }

    std::optional<PinnedShortcutSpec> out;
    if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
        const SIZE_T total = ::GlobalSize(stg.hGlobal);
        const auto* raw = static_cast<const uint8_t*>(::GlobalLock(stg.hGlobal));
        if (raw != nullptr && total >= 8) {
            size_t pos = 0;
            auto read_u32 = [&](uint32_t& v) -> bool {
                if (pos + sizeof(uint32_t) > total) return false;
                std::memcpy(&v, raw + pos, sizeof(uint32_t));
                pos += sizeof(uint32_t);
                return true;
            };
            auto read_str = [&](std::wstring& s) -> bool {
                uint32_t len = 0;
                if (!read_u32(len) || len > 32768u) return false;
                const size_t bytes = static_cast<size_t>(len) * sizeof(wchar_t);
                if (pos + bytes > total) return false;
                s.resize(len);
                if (bytes > 0) {
                    std::memcpy(s.data(), raw + pos, bytes);
                    pos += bytes;
                }
                return true;
            };

            uint32_t version = 0;
            uint32_t flags = 0;
            PinnedShortcutSpec spec{};
            if (read_u32(version) && version == 1 &&
                read_u32(flags) &&
                read_str(spec.display_name) &&
                read_str(spec.target_path) &&
                read_str(spec.arguments) &&
                read_str(spec.working_dir) &&
                !spec.target_path.empty()) {
                spec.run_as_admin = (flags & 1u) != 0;
                spec.is_uri = (flags & 2u) != 0;
                out = std::move(spec);
            }
        }
        if (raw != nullptr) {
            ::GlobalUnlock(stg.hGlobal);
        }
    }
    ::ReleaseStgMedium(&stg);
    return out;
}

// Builds a standard CFSTR_SHELLIDLIST (CIDA) block for a single item so Windows Explorer
// natively supports DROPEFFECT_LINK shortcuts for virtual folders and shell:AppsFolder\<AUMID>.
[[nodiscard]] HGLOBAL CreateSingleItemIdListGlobal(const std::wstring& parsing_path) noexcept {
    if (parsing_path.empty()) {
        return nullptr;
    }
    PIDLIST_ABSOLUTE full_pidl = nullptr;
    if (FAILED(::SHParseDisplayName(parsing_path.c_str(), nullptr, &full_pidl, 0, nullptr)) ||
        full_pidl == nullptr) {
        return nullptr;
    }

    // Desktop root PIDL is a 2-byte zero terminator (empty ITEMIDLIST)
    const UINT root_size = sizeof(USHORT);
    const UINT item_size = ::ILGetSize(full_pidl);
    if (item_size == 0) {
        ::CoTaskMemFree(full_pidl);
        return nullptr;
    }

    // CIDA header has cidl = 1 and aoffset[2] (parent + 1 child)
    const UINT header_size = static_cast<UINT>(sizeof(CIDA) + sizeof(UINT));
    const UINT total_size = header_size + root_size + item_size;

    HGLOBAL hg = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total_size);
    if (!hg) {
        ::CoTaskMemFree(full_pidl);
        return nullptr;
    }
    auto* base = static_cast<uint8_t*>(::GlobalLock(hg));
    if (!base) {
        ::GlobalFree(hg);
        ::CoTaskMemFree(full_pidl);
        return nullptr;
    }

    auto* cida = reinterpret_cast<CIDA*>(base);
    cida->cidl = 1;
    cida->aoffset[0] = header_size;
    cida->aoffset[1] = header_size + root_size;
    // base + header_size is already zeroed (desktop root PIDL)
    std::memcpy(base + header_size + root_size, full_pidl, item_size);

    ::GlobalUnlock(hg);
    ::CoTaskMemFree(full_pidl);
    return hg;
}

[[nodiscard]] bool BuildShellDragImage(
    std::span<const std::wstring> file_paths,
    SHDRAGIMAGE& out_shdi,
    const std::filesystem::path* custom_icon_png = nullptr) noexcept {
    out_shdi = {};
    if (file_paths.empty()) {
        return false;
    }

    POINT cursor_pt{};
    ::GetCursorPos(&cursor_pt);
    HMONITOR h_mon = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
    UINT dpi_x = 96;
    UINT dpi_y = 96;
    if (h_mon != nullptr) {
        if (HMODULE shcore = ::GetModuleHandleW(L"shcore.dll")) {
            using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            if (auto pfn = reinterpret_cast<PfnGetDpiForMonitor>(
                    ::GetProcAddress(shcore, "GetDpiForMonitor"))) {
                if (FAILED(pfn(h_mon, 0 /*MDT_EFFECTIVE_DPI*/, &dpi_x, &dpi_y)) || dpi_x == 0) {
                    dpi_x = 96;
                }
            }
        }
    }
    const uint32_t dpi = std::clamp<uint32_t>(dpi_x, 96u, 384u);
    const int icon_px = ::MulDiv(48, static_cast<int>(dpi), 96);
    const int bmp_w = ::MulDiv(72, static_cast<int>(dpi), 96);
    const int bmp_h = ::MulDiv(68, static_cast<int>(dpi), 96);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = bmp_w;
    bmi.bmiHeader.biHeight = bmp_h; // Positive = standard bottom-up 32-bpp DIB required by CDragDropHelper
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC hdc = ::CreateCompatibleDC(nullptr);
    if (hdc == nullptr) {
        return false;
    }

    void* raw_bits = nullptr;
    HBITMAP h_bmp = ::CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
    if (h_bmp == nullptr || raw_bits == nullptr) {
        if (h_bmp != nullptr) {
            ::DeleteObject(h_bmp);
        }
        ::DeleteDC(hdc);
        return false;
    }

    auto* px_bits = static_cast<uint32_t*>(raw_bits);
    std::memset(px_bits, 0, static_cast<size_t>(bmp_w) * static_cast<size_t>(bmp_h) * sizeof(uint32_t));

    HGDIOBJ old_bmp = ::SelectObject(hdc, h_bmp);
    const int icon_x = (bmp_w - icon_px) / 2;
    const int icon_y = (bmp_h - icon_px) / 2 + ::MulDiv(2, static_cast<int>(dpi), 96);

    bool drew_custom_png = false;
    if (custom_icon_png != nullptr && !custom_icon_png->empty()) {
        try {
            auto decoded = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                *custom_icon_png,
                static_cast<uint32_t>(icon_px),
                static_cast<uint32_t>(icon_px));
            if (decoded.IsOk() && decoded.Value().IsValid() && decoded.Value().PixelData() != nullptr) {
                const auto& src = decoded.Value();
                const uint8_t* src_bytes = src.PixelData();
                const int src_w = static_cast<int>(src.width);
                const int src_h = static_cast<int>(src.height);
                const int dst_x0 = icon_x + (icon_px - src_w) / 2;
                const int dst_y0 = icon_y + (icon_px - src_h) / 2;
                for (int y = 0; y < src_h; ++y) {
                    const int dst_row = (bmp_h - 1) - (dst_y0 + y);
                    if (dst_row < 0 || dst_row >= bmp_h) {
                        continue;
                    }
                    const auto* src_row = reinterpret_cast<const uint32_t*>(
                        src_bytes + static_cast<size_t>(y) * src.stride);
                    for (int x = 0; x < src_w; ++x) {
                        const int dst_col = dst_x0 + x;
                        if (dst_col >= 0 && dst_col < bmp_w) {
                            px_bits[dst_row * bmp_w + dst_col] = src_row[x];
                        }
                    }
                }
                drew_custom_png = true;
            }
        } catch (...) {
        }
    }

    if (!drew_custom_png) {
        HICON h_icon = nullptr;
        if (IsRecycleBinVirtualPath(file_paths.front())) {
            SHQUERYRBINFO rb_info{};
            rb_info.cbSize = sizeof(rb_info);
            bool rb_empty = true;
            if (SUCCEEDED(::SHQueryRecycleBinW(nullptr, &rb_info))) {
                rb_empty = (rb_info.i64NumItems <= 0 && rb_info.i64Size <= 0);
            }
            SHSTOCKICONINFO sii{};
            sii.cbSize = sizeof(sii);
            if (SUCCEEDED(::SHGetStockIconInfo(
                    rb_empty ? SIID_RECYCLER : SIID_RECYCLERFULL,
                    SHGSI_ICON | SHGSI_LARGEICON,
                    &sii))) {
                h_icon = sii.hIcon;
            }
        }
        if (h_icon == nullptr) {
            h_icon = QueryFastDragItemIcon(file_paths.front());
        }
        if (h_icon != nullptr) {
            ::DrawIconEx(hdc, icon_x, icon_y, h_icon, icon_px, icon_px, 0, nullptr, DI_NORMAL);
            ::DestroyIcon(h_icon);
        }
    }
    ::GdiFlush();

    // Fixup legacy non-alpha GDI icons (where RGB != 0 but Alpha == 0) and apply subtle Win11 88% translucency
    bool any_alpha = false;
    bool any_rgb = false;
    const size_t total_px = static_cast<size_t>(bmp_w) * static_cast<size_t>(bmp_h);
    for (size_t i = 0; i < total_px; ++i) {
        const uint32_t p = px_bits[i];
        if ((p >> 24) != 0) {
            any_alpha = true;
        } else if ((p & 0x00FFFFFFu) != 0) {
            any_rgb = true;
        }
    }
    if (!any_alpha && !any_rgb) {
        // Fallback soft translucent document card if OS returned an empty icon
        for (int y = icon_y + 4; y < icon_y + icon_px - 4; ++y) {
            const int row = (bmp_h - 1) - y;
            for (int x = icon_x + 6; x < icon_x + icon_px - 6; ++x) {
                BlendPremultipliedPixel(px_bits[row * bmp_w + x], 235, 240, 248, 210);
            }
        }
    } else {
        for (size_t i = 0; i < total_px; ++i) {
            uint32_t p = px_bits[i];
            uint32_t a = (p >> 24) & 0xFFu;
            uint32_t r = (p >> 16) & 0xFFu;
            uint32_t g = (p >> 8) & 0xFFu;
            uint32_t b = p & 0xFFu;
            if (!any_alpha && (r | g | b) != 0) {
                a = 255u;
            }
            if (a > 0) {
                a = (a * 226u + 127u) / 255u;
                r = (r * 226u + 127u) / 255u;
                g = (g * 226u + 127u) / 255u;
                b = (b * 226u + 127u) / 255u;
                px_bits[i] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }

    if (file_paths.size() > 1) {
        DrawCountBadgeOnDib(px_bits, bmp_w, bmp_h, file_paths.size(), dpi);
    }

    ::SelectObject(hdc, old_bmp);
    ::DeleteDC(hdc);

    out_shdi.sizeDragImage.cx = bmp_w;
    out_shdi.sizeDragImage.cy = bmp_h;
    out_shdi.ptOffset.x = bmp_w / 2;
    out_shdi.ptOffset.y = bmp_h - ::MulDiv(10, static_cast<int>(dpi), 96);
    out_shdi.hbmpDragImage = h_bmp;
    out_shdi.crColorKey = CLR_NONE;
    return true;
}

// ============================================================================
// Fallback IDataObject Implementation (Supports TYMED_HGLOBAL & TYMED_ISTREAM)
// ============================================================================
class ShellFileDataObject final : public IDataObject {
public:
    ShellFileDataObject() noexcept = default;
    ShellFileDataObject(const ShellFileDataObject&) = delete;
    ShellFileDataObject& operator=(const ShellFileDataObject&) = delete;

    bool AddGlobalData(CLIPFORMAT cfFormat, HGLOBAL hGlobal) {
        if (!hGlobal || cfFormat == 0) {
            return false;
        }

        FORMATETC fmt{};
        fmt.cfFormat = cfFormat;
        fmt.ptd = nullptr;
        fmt.dwAspect = DVASPECT_CONTENT;
        fmt.lindex = -1;
        fmt.tymed = TYMED_HGLOBAL;

        STGMEDIUM med{};
        med.tymed = TYMED_HGLOBAL;
        med.hGlobal = hGlobal;
        med.pUnkForRelease = nullptr;

        try {
            formats_.push_back(fmt);
            mediums_.push_back(med);
        } catch (...) {
            if (formats_.size() > mediums_.size()) {
                formats_.pop_back();
            }
            return false;
        }
        return true;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDataObject)) {
            *ppvObject = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP GetData(FORMATETC* pFormatEtc, STGMEDIUM* pMedium) override {
        if (!pFormatEtc || !pMedium) {
            return E_INVALIDARG;
        }
        *pMedium = {};

        const int idx = FindFormatIndex(pFormatEtc);
        if (idx < 0) {
            return DV_E_FORMATETC;
        }

        const STGMEDIUM& src_med = mediums_[static_cast<size_t>(idx)];
        if (src_med.tymed == TYMED_HGLOBAL) {
            HGLOBAL h_dup = DupGlobalMem(src_med.hGlobal);
            if (!h_dup) {
                return E_OUTOFMEMORY;
            }
            pMedium->tymed = TYMED_HGLOBAL;
            pMedium->hGlobal = h_dup;
            pMedium->pUnkForRelease = nullptr;
            return S_OK;
        }
        if (src_med.tymed == TYMED_ISTREAM && src_med.pstm != nullptr) {
            const LARGE_INTEGER zero{};
            (void)src_med.pstm->Seek(zero, STREAM_SEEK_SET, nullptr);
            pMedium->tymed = TYMED_ISTREAM;
            pMedium->pstm = src_med.pstm;
            pMedium->pstm->AddRef();
            pMedium->pUnkForRelease = nullptr;
            return S_OK;
        }
        return DV_E_TYMED;
    }

    STDMETHODIMP GetDataHere(FORMATETC* /*pFormatEtc*/, STGMEDIUM* /*pMedium*/) override {
        return DATA_E_FORMATETC;
    }

    STDMETHODIMP QueryGetData(FORMATETC* pFormatEtc) override {
        if (!pFormatEtc) {
            return E_INVALIDARG;
        }
        return (FindFormatIndex(pFormatEtc) >= 0) ? S_OK : DV_E_FORMATETC;
    }

    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC* pFormatEtcIn, FORMATETC* pFormatEtcOut) override {
        if (!pFormatEtcIn || !pFormatEtcOut) {
            return E_INVALIDARG;
        }
        *pFormatEtcOut = *pFormatEtcIn;
        pFormatEtcOut->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }

    STDMETHODIMP SetData(FORMATETC* pFormatEtc, STGMEDIUM* pMedium, BOOL fRelease) override {
        if (!pFormatEtc || !pMedium) {
            return E_INVALIDARG;
        }
        if (pMedium->tymed != TYMED_HGLOBAL && pMedium->tymed != TYMED_ISTREAM) {
            return DV_E_TYMED;
        }

        STGMEDIUM stored{};
        if (fRelease) {
            stored = *pMedium;
        } else if (pMedium->tymed == TYMED_HGLOBAL) {
            if (!pMedium->hGlobal) {
                return DV_E_TYMED;
            }
            stored.tymed = TYMED_HGLOBAL;
            stored.hGlobal = DupGlobalMem(pMedium->hGlobal);
            if (!stored.hGlobal) {
                return E_OUTOFMEMORY;
            }
        } else if (pMedium->tymed == TYMED_ISTREAM) {
            if (!pMedium->pstm) {
                return DV_E_TYMED;
            }
            stored.tymed = TYMED_ISTREAM;
            stored.pstm = pMedium->pstm;
            stored.pstm->AddRef();
        }

        FORMATETC fmt{};
        fmt.cfFormat = pFormatEtc->cfFormat;
        fmt.ptd = nullptr;
        fmt.dwAspect = pFormatEtc->dwAspect ? pFormatEtc->dwAspect : DVASPECT_CONTENT;
        fmt.lindex = pFormatEtc->lindex;
        fmt.tymed = stored.tymed;

        const int idx = FindFormatByClipFormatOnly(fmt.cfFormat);
        if (idx >= 0) {
            ::ReleaseStgMedium(&mediums_[static_cast<size_t>(idx)]);
            formats_[static_cast<size_t>(idx)] = fmt;
            mediums_[static_cast<size_t>(idx)] = stored;
            return S_OK;
        }

        try {
            formats_.push_back(fmt);
            mediums_.push_back(stored);
        } catch (...) {
            if (formats_.size() > mediums_.size()) {
                formats_.pop_back();
            }
            ::ReleaseStgMedium(&stored);
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    STDMETHODIMP EnumFormatEtc(DWORD dwDirection, IEnumFORMATETC** ppEnumFormatEtc) override {
        if (!ppEnumFormatEtc) {
            return E_POINTER;
        }
        *ppEnumFormatEtc = nullptr;
        if (dwDirection == DATADIR_GET) {
            return ::SHCreateStdEnumFmtEtc(
                static_cast<UINT>(formats_.size()),
                formats_.data(),
                ppEnumFormatEtc);
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    STDMETHODIMP DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    ~ShellFileDataObject() {
        for (auto& med : mediums_) {
            ::ReleaseStgMedium(&med);
        }
    }

    [[nodiscard]] int FindFormatByClipFormatOnly(CLIPFORMAT cf) const noexcept {
        for (size_t i = 0; i < formats_.size(); ++i) {
            if (formats_[i].cfFormat == cf) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    [[nodiscard]] int FindFormatIndex(const FORMATETC* pFormatEtc) const noexcept {
        if (!pFormatEtc) {
            return -1;
        }
        for (size_t i = 0; i < formats_.size(); ++i) {
            const FORMATETC& candidate = formats_[i];
            if (pFormatEtc->cfFormat == candidate.cfFormat &&
                (pFormatEtc->tymed & candidate.tymed) != 0 &&
                (pFormatEtc->dwAspect == 0 || pFormatEtc->dwAspect == candidate.dwAspect) &&
                (pFormatEtc->lindex == candidate.lindex || pFormatEtc->lindex == -1)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    volatile LONG ref_count_ = 1;
    std::vector<FORMATETC> formats_;
    std::vector<STGMEDIUM> mediums_;
};

// ============================================================================
// Outbound IDropSource
// ============================================================================
[[nodiscard]] uint32_t QueryCursorMonitorDpi() noexcept {
    POINT cursor_pt{};
    ::GetCursorPos(&cursor_pt);
    HMONITOR h_mon = ::MonitorFromPoint(cursor_pt, MONITOR_DEFAULTTONEAREST);
    UINT dpi_x = 96;
    UINT dpi_y = 96;
    if (h_mon != nullptr) {
        if (HMODULE shcore = ::GetModuleHandleW(L"shcore.dll")) {
            using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
            if (auto pfn = reinterpret_cast<PfnGetDpiForMonitor>(
                    ::GetProcAddress(shcore, "GetDpiForMonitor"))) {
                if (FAILED(pfn(h_mon, 0 /*MDT_EFFECTIVE_DPI*/, &dpi_x, &dpi_y)) || dpi_x == 0) {
                    dpi_x = 96;
                }
            }
        }
    }
    return std::clamp<uint32_t>(dpi_x, 96u, 384u);
}

[[nodiscard]] HCURSOR CreateThinProhibitedCursorForDpi(uint32_t dpi) noexcept {
    const float scale = static_cast<float>(dpi) / 96.0f;
    const int size_px = std::clamp(::MulDiv(24, static_cast<int>(dpi), 96), 20, 96);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size_px;
    bmi.bmiHeader.biHeight = -size_px; // Top-down 32-bpp BGRA DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* raw_bits = nullptr;
    HBITMAP h_color = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
    if (h_color == nullptr || raw_bits == nullptr) {
        if (h_color != nullptr) {
            ::DeleteObject(h_color);
        }
        return nullptr;
    }

    auto* px = static_cast<uint32_t*>(raw_bits);
    const float center = (static_cast<float>(size_px) - 1.0f) * 0.5f;
    const float radius = 7.75f * scale;
    const float half_stroke = (std::max)(0.65f, 0.75f * scale); // Crisp ~1.5 DIP thin stroke
    const float halo_pad = (std::max)(0.55f, 0.60f * scale);
    const float diag_end = radius * 0.70710678f;

    // Vibrant Win11 alert red (#E53935) over subtle white halo for light/dark contrast
    constexpr float kRedR = 229.0f;
    constexpr float kRedG = 57.0f;
    constexpr float kRedB = 53.0f;
    constexpr float kHaloMaxAlpha = 0.42f;

    for (int y = 0; y < size_px; ++y) {
        const float py = static_cast<float>(y) - center;
        for (int x = 0; x < size_px; ++x) {
            const float px_f = static_cast<float>(x) - center;
            const float dist_center = std::sqrt(px_f * px_f + py * py);
            const float d_ring = std::abs(dist_center - radius) - half_stroke;

            // Diagonal slash segment from (-diag_end, -diag_end) to (+diag_end, +diag_end)
            const float proj = std::clamp((px_f + py) * 0.5f, -diag_end, diag_end);
            const float dx = px_f - proj;
            const float dy = py - proj;
            const float d_slash = std::sqrt(dx * dx + dy * dy) - half_stroke;

            const float d_shape = (std::min)(d_ring, d_slash);
            const float a_red = std::clamp(0.5f - d_shape, 0.0f, 1.0f);
            const float a_halo = std::clamp(0.5f - (d_shape - halo_pad), 0.0f, 1.0f) * kHaloMaxAlpha;

            const float inv_red = 1.0f - a_red;
            const float out_a = a_red + a_halo * inv_red;
            if (out_a <= 1e-4f) {
                px[y * size_px + x] = 0u;
                continue;
            }

            const float r = std::clamp((kRedR * a_red + 255.0f * a_halo * inv_red) / out_a, 0.0f, 255.0f);
            const float g = std::clamp((kRedG * a_red + 255.0f * a_halo * inv_red) / out_a, 0.0f, 255.0f);
            const float b = std::clamp((kRedB * a_red + 255.0f * a_halo * inv_red) / out_a, 0.0f, 255.0f);

            const uint32_t ua = static_cast<uint32_t>(std::lround(out_a * 255.0f)) & 0xFFu;
            const uint32_t ur = static_cast<uint32_t>(std::lround(r)) & 0xFFu;
            const uint32_t ug = static_cast<uint32_t>(std::lround(g)) & 0xFFu;
            const uint32_t ub = static_cast<uint32_t>(std::lround(b)) & 0xFFu;
            px[y * size_px + x] = (ua << 24) | (ur << 16) | (ug << 8) | ub;
        }
    }

    HBITMAP h_mask = ::CreateBitmap(size_px, size_px, 1, 1, nullptr);
    if (h_mask == nullptr) {
        ::DeleteObject(h_color);
        return nullptr;
    }

    ICONINFO ii{};
    ii.fIcon = FALSE; // Cursor
    ii.xHotspot = static_cast<DWORD>(size_px / 2);
    ii.yHotspot = static_cast<DWORD>(size_px / 2);
    ii.hbmMask = h_mask;
    ii.hbmColor = h_color;
    HCURSOR cursor = static_cast<HCURSOR>(::CreateIconIndirect(&ii));

    ::DeleteObject(h_mask);
    ::DeleteObject(h_color);
    return cursor;
}

[[nodiscard]] HCURSOR GetThinProhibitedCursorForCurrentDpi() noexcept {
    struct CachedDpiCursor {
        uint32_t dpi = 0;
        HCURSOR cursor = nullptr;
    };
    struct ThinCursorCache {
        std::vector<CachedDpiCursor> entries;
        ~ThinCursorCache() noexcept {
            for (const auto& e : entries) {
                if (e.cursor != nullptr) {
                    ::DestroyIcon(e.cursor);
                }
            }
        }
    };
    thread_local ThinCursorCache s_cache;

    const uint32_t dpi = QueryCursorMonitorDpi();
    for (const auto& e : s_cache.entries) {
        if (e.dpi == dpi && e.cursor != nullptr) {
            return e.cursor;
        }
    }
    HCURSOR created = CreateThinProhibitedCursorForDpi(dpi);
    if (created == nullptr) {
        return ::LoadCursorW(nullptr, IDC_NO);
    }
    if (s_cache.entries.size() >= 8) {
        if (s_cache.entries.front().cursor != nullptr) {
            ::DestroyIcon(s_cache.entries.front().cursor);
        }
        s_cache.entries.erase(s_cache.entries.begin());
    }
    s_cache.entries.push_back(CachedDpiCursor{dpi, created});
    return created;
}

struct ActiveThreadDragState {
    bool in_liteshell_drag = false;
    bool current_target_silent_noop = false;
    bool current_target_internal_reorder = false;
};

[[nodiscard]] ActiveThreadDragState& GetThreadActiveDragState() noexcept {
    thread_local ActiveThreadDragState s_state;
    return s_state;
}

// Custom IDropSource driving Win11 SysDragImage (DDWM_SETCURSOR) for valid Copy/Move/Link pills
// while suppressing Windows' white DD_IMAGEBG badge plate on DROPEFFECT_NONE:
// - Silent no-op targets (item's own current folder): translucent thumbnail + IDC_ARROW
// - Prohibited targets: translucent thumbnail + crisp system IDC_NO cursor (no white plate)
class ShellDropSource final : public IDropSource {
public:
    explicit ShellDropSource(IDataObject* data_obj) noexcept : data_obj_(data_obj) {
        if (data_obj_ != nullptr) {
            data_obj_->AddRef();
            WriteDwordToDataObject(data_obj_, GetInDragLoopClipFormat(), 1);
        }
    }

    ShellDropSource(const ShellDropSource&) = delete;
    ShellDropSource& operator=(const ShellDropSource&) = delete;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropSource)) {
            *ppvObject = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        const DWORD buttons = grfKeyState & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON);
        if (fEscapePressed != FALSE) {
            ClearInDragLoop();
            return DRAGDROP_S_CANCEL;
        }
        if (initial_buttons_ == 0) {
            if (buttons == 0) {
                ClearInDragLoop();
                return DRAGDROP_S_DROP;
            }
            initial_buttons_ = buttons;
        }
        if ((grfKeyState & initial_buttons_) == 0) {
            ClearInDragLoop();
            return DRAGDROP_S_DROP;
        }
        if (buttons != initial_buttons_) {
            ClearInDragLoop();
            return DRAGDROP_S_CANCEL;
        }
        return S_OK;
    }

    STDMETHODIMP GiveFeedback(DWORD dwEffect) override {
        const auto& drag_state = GetThreadActiveDragState();
        const bool silent_noop = drag_state.current_target_silent_noop;
        const bool internal_reorder = drag_state.current_target_internal_reorder;
        const DWORD masked = dwEffect & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

        DWORD showing_layered = 0;
        const bool is_layered =
            ReadDwordFromDataObject(data_obj_, GetIsShowingLayeredClipFormat(), showing_layered) &&
            (showing_layered != 0);

        if (!is_layered) {
            if (masked == 0) {
                ::SetCursor(silent_noop
                    ? ::LoadCursorW(nullptr, IDC_ARROW)
                    : GetThinProhibitedCursorForCurrentDpi());
                return S_OK;
            }
            if (internal_reorder) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                return S_OK;
            }
            return DRAGDROP_S_USEDEFAULTCURSORS;
        }

        const HWND drag_hwnd = QueryDragWindowFromDataObject(data_obj_);
        constexpr UINT kDdwmSetCursor = WM_USER + 2; // DDWM_SETCURSOR

        if (masked != 0) {
            if (drag_hwnd == nullptr) {
                if (internal_reorder) {
                    ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                    return S_OK;
                }
                return DRAGDROP_S_USEDEFAULTCURSORS;
            }
            WPARAM cursor_idx = 3; // Move (clean arrow without Link/Copy badge for internal reorder)
            if (!internal_reorder) {
                if (masked == DROPEFFECT_COPY) {
                    cursor_idx = 2;
                } else if (masked == DROPEFFECT_LINK) {
                    cursor_idx = 4;
                }
            }
            ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            (void)::SendNotifyMessageW(drag_hwnd, kDdwmSetCursor, cursor_idx, 0);
            return S_OK;
        }

        // DROPEFFECT_NONE while layered drag image is active:
        // Force DROPIMAGE_NOIMAGE so SysDragImage never paints the white DD_IMAGEBG square plate,
        // and apply either IDC_ARROW (silent no-op) or a thin anti-aliased red prohibition cursor.
        DROPIMAGETYPE cur_type = DROPIMAGE_INVALID;
        if (!ReadDropDescriptionTypeFromDataObject(data_obj_, cur_type) ||
            cur_type != DROPIMAGE_NOIMAGE) {
            WriteDropDescriptionToDataObject(data_obj_, DROPIMAGE_NOIMAGE, {}, {});
            NotifyDragWindowUpdate(data_obj_);
        }
        if (drag_hwnd != nullptr) {
            (void)::SendNotifyMessageW(drag_hwnd, kDdwmSetCursor, 1, 0);
        }
        ::SetCursor(silent_noop
            ? ::LoadCursorW(nullptr, IDC_ARROW)
            : GetThinProhibitedCursorForCurrentDpi());
        return S_OK;
    }

    void ClearInDragLoop() noexcept {
        if (!cleared_in_drag_loop_ && data_obj_ != nullptr) {
            cleared_in_drag_loop_ = true;
            WriteDwordToDataObject(data_obj_, GetInDragLoopClipFormat(), 0);
        }
    }

private:
    ~ShellDropSource() {
        ClearInDragLoop();
        if (data_obj_ != nullptr) {
            data_obj_->Release();
            data_obj_ = nullptr;
        }
    }

    volatile LONG ref_count_ = 1;
    IDataObject* data_obj_ = nullptr;
    DWORD initial_buttons_ = 0;
    bool cleared_in_drag_loop_ = false;
};

// ============================================================================
// Window IDropTarget Implementation: ShellWindowDropTarget
// ============================================================================
class ShellWindowDropTarget final : public IDropTarget {
public:
    ShellWindowDropTarget(
        HWND hwnd,
        OleDragDropEngine* engine,
        WindowDropTargetCallbacks callbacks)
        : hwnd_(hwnd), engine_(engine), callbacks_(std::move(callbacks)) {
        (void)::CoCreateInstance(
            CLSID_DragDropHelper,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&drop_helper_));
    }

    ShellWindowDropTarget(const ShellWindowDropTarget&) = delete;
    ShellWindowDropTarget& operator=(const ShellWindowDropTarget&) = delete;

    STDMETHODIMP QueryInterface(REFIID riid, void** ppvObject) override {
        if (!ppvObject) {
            return E_POINTER;
        }
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropTarget)) {
            *ppvObject = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() override {
        return ::InterlockedIncrement(&ref_count_);
    }

    STDMETHODIMP_(ULONG) Release() override {
        const ULONG count = ::InterlockedDecrement(&ref_count_);
        if (count == 0) {
            delete this;
        }
        return count;
    }

    STDMETHODIMP DragEnter(
        IDataObject* pDataObj,
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) override {
        active_data_obj_ = pDataObj;
        cached_files_ = OleDragDropEngine::ExtractDropFilePaths(pDataObj);
        has_deferred_or_virtual_payload_ =
            cached_files_.empty() && OleDragDropEngine::HasSupportedFileDropFormat(pDataObj);
        volume_cache_.clear();
        dir_attr_cache_.clear();
        lnk_cache_.clear();
        drop_helper_entered_ = false;
        ResetDropDescriptionCache();
        ResetHoverDwell();

        const DWORD allowed =
            pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

        const PointI screen_pt{pt.x, pt.y};
        DropTargetHitResult hit{};
        if (callbacks_.on_hit_test) {
            hit = callbacks_.on_hit_test(screen_pt, cached_files_);
        }
        NormalizeShortcutDropHitIfNeeded(hit);

        UpdateHoverDwell(hit.hover_dwell_id, screen_pt);

        if (callbacks_.on_drag_enter) {
            callbacks_.on_drag_enter(screen_pt, cached_files_, hit);
        }

        const DWORD effect = EvaluateEffectForHit(hit, grfKeyState, allowed);
        const bool silent_noop = IsHitEffectiveSilentNoOp(hit, effect, grfKeyState);
        {
            auto& drag_state = GetThreadActiveDragState();
            drag_state.current_target_silent_noop = silent_noop;
            drag_state.current_target_internal_reorder =
                (hit.kind == DropEntityKind::InternalReorderOnly && effect != DROPEFFECT_NONE);
        }

        const bool desc_changed =
            UpdateDropDescriptionIfNeeded(pDataObj, hit, effect, grfKeyState);

        SyncDropHelperOnHover(pDataObj, pt, effect, silent_noop, true);
        if (desc_changed && drop_helper_entered_) {
            NotifyDragWindowUpdate(pDataObj);
        }

        if (pdwEffect) {
            *pdwEffect = effect;
        }
        return S_OK;
    }

    STDMETHODIMP DragOver(
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) override {
        const DWORD allowed =
            pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

        const PointI screen_pt{pt.x, pt.y};
        DropTargetHitResult hit{};
        if (callbacks_.on_hit_test) {
            hit = callbacks_.on_hit_test(screen_pt, cached_files_);
        }
        NormalizeShortcutDropHitIfNeeded(hit);

        UpdateHoverDwell(hit.hover_dwell_id, screen_pt);

        if (callbacks_.on_drag_over) {
            callbacks_.on_drag_over(screen_pt, cached_files_, hit);
        }

        const DWORD effect = EvaluateEffectForHit(hit, grfKeyState, allowed);
        const bool silent_noop = IsHitEffectiveSilentNoOp(hit, effect, grfKeyState);
        {
            auto& drag_state = GetThreadActiveDragState();
            drag_state.current_target_silent_noop = silent_noop;
            drag_state.current_target_internal_reorder =
                (hit.kind == DropEntityKind::InternalReorderOnly && effect != DROPEFFECT_NONE);
        }

        const bool desc_changed =
            UpdateDropDescriptionIfNeeded(active_data_obj_.Get(), hit, effect, grfKeyState);

        SyncDropHelperOnHover(active_data_obj_.Get(), pt, effect, silent_noop, false);
        if (desc_changed && drop_helper_entered_) {
            NotifyDragWindowUpdate(active_data_obj_.Get());
        }

        if (pdwEffect) {
            *pdwEffect = effect;
        }
        return S_OK;
    }

    STDMETHODIMP DragLeave() override {
        {
            auto& drag_state = GetThreadActiveDragState();
            drag_state.current_target_silent_noop = false;
            drag_state.current_target_internal_reorder = false;
        }
        if (active_data_obj_ != nullptr) {
            WriteDropDescriptionToDataObject(active_data_obj_.Get(), DROPIMAGE_INVALID, {}, {});
            if (drop_helper_entered_) {
                NotifyDragWindowUpdate(active_data_obj_.Get());
            }
            active_data_obj_.Reset();
        }
        if (drop_helper_ != nullptr && drop_helper_entered_) {
            (void)drop_helper_->DragLeave();
        }
        drop_helper_entered_ = false;
        cached_files_.clear();
        has_deferred_or_virtual_payload_ = false;
        volume_cache_.clear();
        dir_attr_cache_.clear();
        lnk_cache_.clear();
        ResetDropDescriptionCache();
        ResetHoverDwell();
        if (callbacks_.on_drag_leave) {
            callbacks_.on_drag_leave();
        }
        return S_OK;
    }

    STDMETHODIMP Drop(
        IDataObject* pDataObj,
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) override {
        {
            auto& drag_state = GetThreadActiveDragState();
            drag_state.current_target_silent_noop = false;
            drag_state.current_target_internal_reorder = false;
        }
        IDataObject* eff_data_obj = pDataObj ? pDataObj : active_data_obj_.Get();
        std::wstring staged_root;
        bool from_staged_temp = false;
        if (cached_files_.empty() && eff_data_obj != nullptr) {
            Microsoft::WRL::ComPtr<IDataObjectAsyncCapability> async_cap;
            if (SUCCEEDED(eff_data_obj->QueryInterface(IID_PPV_ARGS(&async_cap))) && async_cap) {
                BOOL is_async = FALSE;
                if (SUCCEEDED(async_cap->GetAsyncMode(&is_async)) && is_async) {
                    (void)async_cap->SetAsyncMode(VARIANT_FALSE);
                }
            }
            cached_files_ = OleDragDropEngine::ExtractDropFilePaths(eff_data_obj);
            if (cached_files_.empty()) {
                cached_files_ = OleDragDropEngine::MaterializeVirtualFilesToTempStage(
                    eff_data_obj, &staged_root);
                from_staged_temp = !cached_files_.empty();
            }
        }
        ResetHoverDwell();

        const PointI screen_pt{pt.x, pt.y};
        DropTargetHitResult hit{};
        if (callbacks_.on_hit_test) {
            hit = callbacks_.on_hit_test(screen_pt, cached_files_);
        }
        NormalizeShortcutDropHitIfNeeded(hit);

        const DWORD allowed =
            pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
        DWORD effect = EvaluateEffectForHit(hit, grfKeyState, allowed);

        std::optional<PinnedShortcutSpec> pinned_spec = TryExtractPinnedShortcutSpec(eff_data_obj);
        if (eff_data_obj != nullptr) {
            WriteDropDescriptionToDataObject(eff_data_obj, DROPIMAGE_INVALID, {}, {});
            if (drop_helper_entered_) {
                NotifyDragWindowUpdate(eff_data_obj);
            }
        }
        if (drop_helper_ != nullptr && eff_data_obj != nullptr && drop_helper_entered_) {
            POINT win_pt{pt.x, pt.y};
            (void)drop_helper_->Drop(eff_data_obj, &win_pt, effect);
        }
        drop_helper_entered_ = false;
        active_data_obj_.Reset();

        bool handled = false;
        if (callbacks_.on_custom_drop) {
            handled = callbacks_.on_custom_drop(screen_pt, cached_files_, hit, grfKeyState, &effect);
        }

        if (!handled && engine_ != nullptr && pinned_spec.has_value() &&
            (effect & DROPEFFECT_LINK) != 0 &&
            (hit.kind == DropEntityKind::FolderOrBlankBackground ||
             hit.kind == DropEntityKind::SubFolderItem)) {
            handled = engine_->ExecutePinnedShortcutDropDelivery(
                hwnd_, std::move(*pinned_spec), hit, &effect);
        }

        if (!handled && engine_ != nullptr && !cached_files_.empty()) {
            const DWORD delivery_key = from_staged_temp ? MK_SHIFT : grfKeyState;
            const DWORD delivery_allowed = from_staged_temp ? DROPEFFECT_MOVE : allowed;
            DWORD delivery_effect = effect;
            handled = engine_->ExecuteEntityDropDelivery(
                hwnd_, cached_files_, hit, delivery_key, &delivery_effect, delivery_allowed);
            if (handled) {
                effect = from_staged_temp
                    ? ((allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : delivery_effect)
                    : delivery_effect;
            }
        }

        if (from_staged_temp && !staged_root.empty()) {
            std::thread([root = std::move(staged_root)]() {
                for (int i = 0; i < 20; ++i) {
                    ::Sleep(500);
                    if (::RemoveDirectoryW(root.c_str()) != FALSE ||
                        ::GetLastError() == ERROR_FILE_NOT_FOUND ||
                        ::GetLastError() == ERROR_PATH_NOT_FOUND) {
                        break;
                    }
                }
            }).detach();
        }

        cached_files_.clear();
        has_deferred_or_virtual_payload_ = false;
        volume_cache_.clear();
        dir_attr_cache_.clear();
        lnk_cache_.clear();
        ResetDropDescriptionCache();
        if (callbacks_.on_drag_leave) {
            callbacks_.on_drag_leave();
        }

        if (pdwEffect) {
            *pdwEffect = handled ? effect : DROPEFFECT_NONE;
        }
        return S_OK;
    }

    DWORD HandleBridgedHover(
        PointI screen_pt,
        DWORD key_state,
        DWORD allowed_effects,
        const std::vector<std::wstring>& paths,
        bool has_virtual_or_deferred,
        bool is_enter) {
        if (is_enter) {
            cached_files_ = paths;
            has_deferred_or_virtual_payload_ = cached_files_.empty() && has_virtual_or_deferred;
            volume_cache_.clear();
            dir_attr_cache_.clear();
            lnk_cache_.clear();
            ResetHoverDwell();
        } else if (cached_files_.empty() && !paths.empty()) {
            cached_files_ = paths;
            has_deferred_or_virtual_payload_ = false;
        } else if (has_virtual_or_deferred && cached_files_.empty()) {
            has_deferred_or_virtual_payload_ = true;
        }

        DropTargetHitResult hit{};
        if (callbacks_.on_hit_test) {
            hit = callbacks_.on_hit_test(screen_pt, cached_files_);
        }
        NormalizeShortcutDropHitIfNeeded(hit);
        UpdateHoverDwell(hit.hover_dwell_id, screen_pt);

        if (is_enter) {
            if (callbacks_.on_drag_enter) {
                callbacks_.on_drag_enter(screen_pt, cached_files_, hit);
            }
        } else {
            if (callbacks_.on_drag_over) {
                callbacks_.on_drag_over(screen_pt, cached_files_, hit);
            }
        }
        return EvaluateEffectForHit(hit, key_state, allowed_effects);
    }

    void HandleBridgedLeave() {
        cached_files_.clear();
        has_deferred_or_virtual_payload_ = false;
        volume_cache_.clear();
        dir_attr_cache_.clear();
        lnk_cache_.clear();
        ResetHoverDwell();
        if (callbacks_.on_drag_leave) {
            callbacks_.on_drag_leave();
        }
    }

    DWORD HandleBridgedDrop(
        PointI screen_pt,
        DWORD key_state,
        DWORD allowed_effects,
        const std::vector<std::wstring>& paths,
        bool is_staged_temp,
        const std::wstring& stage_root) {
        cached_files_ = paths;
        has_deferred_or_virtual_payload_ = false;
        ResetHoverDwell();

        DropTargetHitResult hit{};
        if (callbacks_.on_hit_test) {
            hit = callbacks_.on_hit_test(screen_pt, cached_files_);
        }
        NormalizeShortcutDropHitIfNeeded(hit);

        DWORD effect = EvaluateEffectForHit(hit, key_state, allowed_effects);
        bool handled = false;
        if (callbacks_.on_custom_drop) {
            handled = callbacks_.on_custom_drop(screen_pt, cached_files_, hit, key_state, &effect);
        }
        if (!handled && engine_ != nullptr && !cached_files_.empty()) {
            const DWORD delivery_key = is_staged_temp ? MK_SHIFT : key_state;
            const DWORD delivery_allowed = is_staged_temp ? DROPEFFECT_MOVE : allowed_effects;
            DWORD delivery_effect = effect;
            handled = engine_->ExecuteEntityDropDelivery(
                hwnd_, cached_files_, hit, delivery_key, &delivery_effect, delivery_allowed);
            if (handled) {
                effect = is_staged_temp
                    ? ((allowed_effects & DROPEFFECT_COPY) ? DROPEFFECT_COPY : delivery_effect)
                    : delivery_effect;
            }
        }
        if (is_staged_temp && !stage_root.empty()) {
            std::thread([root = stage_root]() {
                for (int i = 0; i < 20; ++i) {
                    ::Sleep(500);
                    if (::RemoveDirectoryW(root.c_str()) != FALSE ||
                        ::GetLastError() == ERROR_FILE_NOT_FOUND ||
                        ::GetLastError() == ERROR_PATH_NOT_FOUND) {
                        break;
                    }
                }
            }).detach();
        }

        cached_files_.clear();
        volume_cache_.clear();
        dir_attr_cache_.clear();
        lnk_cache_.clear();
        if (callbacks_.on_drag_leave) {
            callbacks_.on_drag_leave();
        }
        return handled ? effect : DROPEFFECT_NONE;
    }

private:
    struct CachedLnkResolution {
        DropEntityKind resolved_kind = DropEntityKind::None;
        std::wstring resolved_target;
    };

    ~ShellWindowDropTarget() = default;

    void SyncDropHelperOnHover(
        IDataObject* data_obj,
        POINTL pt,
        DWORD effect,
        bool silent_noop,
        bool force_reenter) noexcept {
        if (drop_helper_ == nullptr || data_obj == nullptr) {
            return;
        }
        POINT win_pt{pt.x, pt.y};
        const bool is_liteshell_src = GetThreadActiveDragState().in_liteshell_drag;
        // For inbound drags from external processes (whose CDropSource we don't control), pause
        // IDropTargetHelper on prohibited targets so external CDropSource shows clean IDC_NO
        // without Windows' white DD_IMAGEBG square plate. For LiteShell's own drags, keep
        // IDropTargetHelper continuously active so the translucent file thumbnail never hides.
        const bool should_show_helper = is_liteshell_src || effect != DROPEFFECT_NONE || silent_noop;
        if (!should_show_helper) {
            if (drop_helper_entered_) {
                (void)drop_helper_->DragLeave();
                drop_helper_entered_ = false;
            }
            return;
        }
        if (force_reenter || !drop_helper_entered_) {
            if (SUCCEEDED(drop_helper_->DragEnter(hwnd_, data_obj, &win_pt, effect))) {
                drop_helper_entered_ = true;
            }
        } else {
            (void)drop_helper_->DragOver(&win_pt, effect);
        }
    }

    void NormalizeShortcutDropHitIfNeeded(DropTargetHitResult& hit) {
        if (hit.kind != DropEntityKind::ExecutableOrShortcutItem || hit.target_path.empty()) {
            return;
        }
        const size_t dot = hit.target_path.find_last_of(L'.');
        if (dot == std::wstring::npos) {
            return;
        }
        const std::wstring_view ext(hit.target_path.data() + dot, hit.target_path.size() - dot);
        if (EqualsCaseInsensitiveAsciiW(ext, L".url")) {
            hit.kind = DropEntityKind::None;
            return;
        }
        if (!EqualsCaseInsensitiveAsciiW(ext, L".lnk")) {
            return;
        }

        if (hit.target_display_name.empty()) {
            const std::filesystem::path p(hit.target_path);
            hit.target_display_name = p.stem().wstring();
        }

        CachedLnkResolution resolved{};
        if (const auto it = lnk_cache_.find(hit.target_path); it != lnk_cache_.end()) {
            resolved = it->second;
        } else {
            OleDragDropEngine::ClassifyShortcutDropTarget(
                hit.target_path,
                resolved.resolved_kind,
                resolved.resolved_target);
            lnk_cache_.emplace(hit.target_path, resolved);
        }

        hit.kind = resolved.resolved_kind;
        if (!resolved.resolved_target.empty()) {
            hit.target_path = resolved.resolved_target;
        }
    }

    [[nodiscard]] bool IsHitEffectiveSilentNoOp(
        const DropTargetHitResult& hit,
        DWORD effect,
        DWORD grf_key_state) noexcept {
        if (effect != DROPEFFECT_NONE) {
            return false;
        }
        if ((hit.kind != DropEntityKind::FolderOrBlankBackground &&
             hit.kind != DropEntityKind::SubFolderItem) ||
            hit.is_desktop_in_place_rearrange ||
            cached_files_.empty()) {
            return false;
        }
        if ((grf_key_state & (MK_CONTROL | MK_ALT)) != 0) {
            return false;
        }
        for (const auto& src : cached_files_) {
            if (IsVirtualNodePath(src)) {
                return false;
            }
        }
        try {
            const bool is_virtual_desktop_dest = IsVirtualDesktopDestination(hit.target_path);
            const std::wstring dst_clean = ResolveVirtualDestinationFolderIfNeeded(hit.target_path);
            if (dst_clean.empty() || IsVirtualNodePath(dst_clean)) {
                return false;
            }
            if (IsSelfOrDescendantFolderDrop(
                    cached_files_, dst_clean, &volume_cache_, &dir_attr_cache_)) {
                return false;
            }
            return AreAllItemsAlreadyDirectChildrenOf(
                cached_files_, dst_clean, &volume_cache_, is_virtual_desktop_dest);
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] DWORD EvaluateEffectForHit(
        const DropTargetHitResult& hit,
        DWORD grf_key_state,
        DWORD allowed_effects) noexcept {
        if (cached_files_.empty()) {
            if (hit.kind == DropEntityKind::InternalReorderOnly) {
                return DROPEFFECT_MOVE;
            }
            if (has_deferred_or_virtual_payload_) {
                if (hit.kind == DropEntityKind::FolderOrBlankBackground ||
                    hit.kind == DropEntityKind::SubFolderItem ||
                    hit.kind == DropEntityKind::ExecutableOrShortcutItem) {
                    if (allowed_effects & DROPEFFECT_COPY) return DROPEFFECT_COPY;
                    if (allowed_effects & DROPEFFECT_MOVE) return DROPEFFECT_MOVE;
                    return allowed_effects & DROPEFFECT_LINK;
                }
            }
            return DROPEFFECT_NONE;
        }

        switch (hit.kind) {
            case DropEntityKind::None:
                return DROPEFFECT_NONE;
            case DropEntityKind::InternalReorderOnly:
                if (allowed_effects & DROPEFFECT_MOVE) return DROPEFFECT_MOVE;
                if (allowed_effects & DROPEFFECT_LINK) return DROPEFFECT_LINK;
                return DROPEFFECT_NONE;
            case DropEntityKind::RecycleBinItem: {
                for (const auto& f : cached_files_) {
                    if (IsVirtualNodePath(f)) {
                        return DROPEFFECT_NONE;
                    }
                }
                return (allowed_effects & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : DROPEFFECT_NONE;
            }
            case DropEntityKind::ExecutableOrShortcutItem:
                if (allowed_effects == DROPEFFECT_LINK) {
                    return DROPEFFECT_NONE;
                }
                for (const auto& f : cached_files_) {
                    if (IsVirtualNodePath(f)) {
                        return DROPEFFECT_NONE;
                    }
                }
                try {
                    if (IsSelfOrDescendantFolderDrop(
                            cached_files_, hit.target_path, &volume_cache_, &dir_attr_cache_)) {
                        return DROPEFFECT_NONE;
                    }
                } catch (...) {
                }
                if (allowed_effects & DROPEFFECT_COPY) return DROPEFFECT_COPY;
                if (allowed_effects & DROPEFFECT_LINK) return DROPEFFECT_LINK;
                return allowed_effects & DROPEFFECT_MOVE;
            case DropEntityKind::PinTargetArea:
                if (hit.pin_area == events::PinTargetArea::QuickAccess &&
                    !AreAllItemsPinnableToQuickAccess(cached_files_, &dir_attr_cache_)) {
                    return DROPEFFECT_NONE;
                }
                if (allowed_effects & DROPEFFECT_LINK) return DROPEFFECT_LINK;
                if (allowed_effects & DROPEFFECT_COPY) return DROPEFFECT_COPY;
                return allowed_effects & DROPEFFECT_MOVE;
            case DropEntityKind::FolderOrBlankBackground:
            case DropEntityKind::SubFolderItem:
            default:
                try {
                    if (!hit.is_desktop_in_place_rearrange &&
                        IsSelfOrDescendantFolderDrop(
                            cached_files_, hit.target_path, &volume_cache_, &dir_attr_cache_)) {
                        return DROPEFFECT_NONE;
                    }
                } catch (...) {
                }
                return ComputeDropEffectInternal(
                    cached_files_,
                    hit.target_path,
                    grf_key_state,
                    allowed_effects,
                    hit.is_desktop_in_place_rearrange,
                    &volume_cache_);
        }
    }

    void ResetDropDescriptionCache() noexcept {
        has_cached_desc_ = false;
        last_desc_type_ = DROPIMAGE_INVALID;
        last_desc_msg_.clear();
        last_desc_insert_.clear();
    }

    [[nodiscard]] bool UpdateDropDescriptionIfNeeded(
        IDataObject* data_obj,
        const DropTargetHitResult& hit,
        DWORD effect,
        DWORD grf_key_state) {
        if (data_obj == nullptr || cached_files_.empty()) {
            return false;
        }

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        DROPIMAGETYPE img_type = DROPIMAGE_INVALID;
        std::wstring msg;
        std::wstring ins;

        if (effect == DROPEFFECT_NONE) {
            // Suppress SysDragImage's white DD_IMAGEBG square plate; cursor is driven cleanly
            // as IDC_ARROW (silent no-op) or IDC_NO (prohibited) without a white background.
            img_type = DROPIMAGE_NOIMAGE;
        } else if (hit.kind == DropEntityKind::InternalReorderOnly ||
                   (hit.is_desktop_in_place_rearrange && effect == DROPEFFECT_MOVE)) {
            // Desktop internal grid rearrange: crisp dragged icon without redundant "Move to Desktop" text
            img_type = DROPIMAGE_NOIMAGE;
        } else if (hit.kind == DropEntityKind::RecycleBinItem) {
            if ((grf_key_state & MK_SHIFT) != 0) {
                img_type = DROPIMAGE_WARNING;
                msg = is_en ? L"Permanently delete" : ZhUiC(L"永久删除");
            } else {
                img_type = DROPIMAGE_MOVE;
                msg = is_en ? L"Move to %1" : ZhUiC(L"移动到 %1");
                ins = FormatFriendlyDropTargetName(hit, is_en);
            }
        } else if (hit.kind == DropEntityKind::ExecutableOrShortcutItem) {
            img_type = DROPIMAGE_COPY;
            ins = FormatFriendlyDropTargetName(hit, is_en);
            msg = ins.empty()
                ? (is_en ? L"Open" : ZhUiC(L"打开"))
                : (is_en ? L"Open with %1" : ZhUiC(L"使用 %1 打开"));
        } else if (hit.kind == DropEntityKind::PinTargetArea) {
            img_type = DROPIMAGE_LINK;
            ins = FormatFriendlyDropTargetName(hit, is_en);
            msg = ins.empty()
                ? (is_en ? L"Pin here" : ZhUiC(L"固定到此处"))
                : (is_en ? L"Pin to %1" : ZhUiC(L"固定到 %1"));
        } else {
            ins = FormatFriendlyDropTargetName(hit, is_en);
            if ((effect & DROPEFFECT_LINK) != 0) {
                img_type = DROPIMAGE_LINK;
                msg = ins.empty()
                    ? (is_en ? L"Create link here" : ZhUiC(L"在此处创建快捷方式"))
                    : (is_en ? L"Create link in %1" : ZhUiC(L"在 %1 中创建快捷方式"));
            } else if ((effect & DROPEFFECT_MOVE) != 0) {
                img_type = DROPIMAGE_MOVE;
                msg = ins.empty()
                    ? (is_en ? L"Move here" : ZhUiC(L"移动到此处"))
                    : (is_en ? L"Move to %1" : ZhUiC(L"移动到 %1"));
            } else {
                img_type = DROPIMAGE_COPY;
                msg = ins.empty()
                    ? (is_en ? L"Copy here" : ZhUiC(L"复制到此处"))
                    : (is_en ? L"Copy to %1" : ZhUiC(L"复制到 %1"));
            }
        }

        if (has_cached_desc_ &&
            last_desc_type_ == img_type &&
            last_desc_msg_ == msg &&
            last_desc_insert_ == ins) {
            return false;
        }

        has_cached_desc_ = true;
        last_desc_type_ = img_type;
        last_desc_msg_ = msg;
        last_desc_insert_ = ins;
        WriteDropDescriptionToDataObject(data_obj, img_type, msg, ins);
        return true;
    }

    void ResetHoverDwell() noexcept {
        current_dwell_id_ = 0;
        dwell_start_tick_ms_ = 0;
        dwell_fired_ = false;
    }

    void UpdateHoverDwell(uint64_t new_dwell_id, PointI screen_pt) {
        if (new_dwell_id == 0) {
            ResetHoverDwell();
            return;
        }
        dwell_last_pt_ = screen_pt;
        const uint64_t now = ::GetTickCount64();
        if (new_dwell_id != current_dwell_id_) {
            current_dwell_id_ = new_dwell_id;
            dwell_start_tick_ms_ = now;
            dwell_fired_ = false;
            return;
        }
        if (!dwell_fired_ && (now - dwell_start_tick_ms_) >= kDragHoverOpenDelayMs) {
            dwell_fired_ = true;
            if (callbacks_.on_hover_dwell) {
                callbacks_.on_hover_dwell(current_dwell_id_, dwell_last_pt_);
            }
        }
    }

    volatile LONG ref_count_ = 1;
    HWND hwnd_ = nullptr;
    OleDragDropEngine* engine_ = nullptr;
    WindowDropTargetCallbacks callbacks_;
    Microsoft::WRL::ComPtr<IDropTargetHelper> drop_helper_;
    Microsoft::WRL::ComPtr<IDataObject> active_data_obj_;
    std::vector<std::wstring> cached_files_;
    DirectoryIdentityCache volume_cache_;
    PathBoolCache dir_attr_cache_;
    std::unordered_map<std::wstring, CachedLnkResolution> lnk_cache_;

    bool drop_helper_entered_ = false;
    bool has_deferred_or_virtual_payload_ = false;
    bool has_cached_desc_ = false;
    DROPIMAGETYPE last_desc_type_ = DROPIMAGE_INVALID;
    std::wstring last_desc_msg_;
    std::wstring last_desc_insert_;

    uint64_t current_dwell_id_ = 0;
    uint64_t dwell_start_tick_ms_ = 0;
    PointI dwell_last_pt_{};
    bool dwell_fired_ = false;
};

std::mutex g_bridged_targets_mutex;
std::unordered_map<HWND, ShellWindowDropTarget*> g_bridged_targets;

} // namespace

OleDragDropEngine::OleDragDropEngine() = default;

OleDragDropEngine::~OleDragDropEngine() {
    Shutdown();
}

bool OleDragDropEngine::Initialize(
    FileOperationEngine* file_op_engine,
    PinnedItemsManager* pinned_manager,
    core::EventBus* event_bus) {
    file_op_engine_ = file_op_engine;
    pinned_manager_ = pinned_manager;
    event_bus_ = event_bus;
    return true;
}

void OleDragDropEngine::Shutdown() noexcept {
    std::vector<HWND> to_revoke;
    {
        std::lock_guard lock(registered_mutex_);
        to_revoke.assign(registered_hwnds_.begin(), registered_hwnds_.end());
        registered_hwnds_.clear();
    }
    std::vector<ShellWindowDropTarget*> to_release;
    {
        std::lock_guard lock(g_bridged_targets_mutex);
        for (HWND hwnd : to_revoke) {
            if (auto it = g_bridged_targets.find(hwnd); it != g_bridged_targets.end()) {
                if (it->second) {
                    to_release.push_back(it->second);
                }
                g_bridged_targets.erase(it);
            }
        }
    }
    for (HWND hwnd : to_revoke) {
        if (hwnd && ::IsWindow(hwnd)) {
            ::RemovePropW(hwnd, L"LiteShell.DropTarget");
            ::RevokeDragDrop(hwnd);
        }
    }
    for (ShellWindowDropTarget* tgt : to_release) {
        tgt->Release();
    }
}

DWORD OleDragDropEngine::PerformFileDragDrop(
    std::span<const std::wstring> file_paths,
    DWORD allowed_effects) {
    if (file_paths.empty() || allowed_effects == DROPEFFECT_NONE) {
        return DROPEFFECT_NONE;
    }

    HGLOBAL h_drop = CreateMultiFilesHDropGlobal(file_paths);
    if (!h_drop) {
        return DROPEFFECT_NONE;
    }

    auto* raw_data_obj = new (std::nothrow) ShellFileDataObject();
    if (!raw_data_obj) {
        ::GlobalFree(h_drop);
        return DROPEFFECT_NONE;
    }
    if (!raw_data_obj->AddGlobalData(CF_HDROP, h_drop)) {
        ::GlobalFree(h_drop);
        raw_data_obj->Release();
        return DROPEFFECT_NONE;
    }
    Microsoft::WRL::ComPtr<IDataObject> data_obj;
    data_obj.Attach(raw_data_obj);

    // Attach Win11 native drag visual & enable DROPDESCRIPTION ("Move to XXX" / "Copy to XXX")
    Microsoft::WRL::ComPtr<IDragSourceHelper> drag_helper;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_DragDropHelper,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&drag_helper))) &&
        drag_helper != nullptr) {
        Microsoft::WRL::ComPtr<IDragSourceHelper2> drag_helper2;
        if (SUCCEEDED(drag_helper.As(&drag_helper2)) && drag_helper2 != nullptr) {
            // Must be called BEFORE InitializeFromBitmap so DragSourceHelperFlags is stamped
            (void)drag_helper2->SetFlags(DSH_ALLOWDROPDESCRIPTIONTEXT);
        }
        SHDRAGIMAGE shdi{};
        if (BuildShellDragImage(file_paths, shdi)) {
            if (FAILED(drag_helper->InitializeFromBitmap(&shdi, data_obj.Get()))) {
                ::DeleteObject(shdi.hbmpDragImage);
            }
        }
    }

    auto* raw_drop_src = new (std::nothrow) ShellDropSource(data_obj.Get());
    Microsoft::WRL::ComPtr<IDropSource> drop_src;
    drop_src.Attach(raw_drop_src);

    struct ScopedThreadDragState {
        ActiveThreadDragState prev{};
        explicit ScopedThreadDragState(bool active) noexcept {
            auto& cur = GetThreadActiveDragState();
            prev = cur;
            cur.in_liteshell_drag = active;
            cur.current_target_silent_noop = false;
            cur.current_target_internal_reorder = false;
        }
        ~ScopedThreadDragState() noexcept {
            GetThreadActiveDragState() = prev;
        }
    } drag_scope(raw_drop_src != nullptr);

    DWORD performed_effect = DROPEFFECT_NONE;
    const HRESULT hr = ::SHDoDragDrop(
        nullptr,
        data_obj.Get(),
        drop_src.Get(),
        allowed_effects,
        &performed_effect);
    if (hr != DRAGDROP_S_DROP) {
        performed_effect = DROPEFFECT_NONE;
    }
    return performed_effect;
}

DWORD OleDragDropEngine::PerformPinnedItemDragDrop(
    const core::PinnedAppItem& item,
    const std::filesystem::path& cached_icon_path) {
    const bool is_uwp = (item.type == "uwp_app");
    const bool is_uri = (item.type == "uri");

    std::wstring drag_path;
    if (is_uwp) {
        const std::wstring& aumid = !item.aumid.empty() ? item.aumid : item.target;
        if (aumid.empty()) {
            return DROPEFFECT_NONE;
        }
        drag_path = aumid.starts_with(L"shell:") ? aumid : (L"shell:AppsFolder\\" + aumid);
    } else {
        drag_path = os::ProcessLauncher::ExpandEnvStrings(item.target);
        if (drag_path.empty()) {
            return DROPEFFECT_NONE;
        }
    }

    const std::vector<std::wstring> file_paths = {drag_path};
    HGLOBAL h_drop = CreateMultiFilesHDropGlobal(file_paths);
    if (!h_drop) {
        return DROPEFFECT_NONE;
    }

    auto* raw_data_obj = new (std::nothrow) ShellFileDataObject();
    if (!raw_data_obj) {
        ::GlobalFree(h_drop);
        return DROPEFFECT_NONE;
    }
    if (!raw_data_obj->AddGlobalData(CF_HDROP, h_drop)) {
        ::GlobalFree(h_drop);
        raw_data_obj->Release();
        return DROPEFFECT_NONE;
    }

    // Attach CFSTR_SHELLIDLIST so external Windows Explorer natively creates shortcuts
    // for virtual shell folders and UWP apps (shell:AppsFolder\<AUMID>).
    if (!is_uri) {
        if (HGLOBAL h_cida = CreateSingleItemIdListGlobal(drag_path)) {
            const CLIPFORMAT cf_cida = GetShellIdListClipboardFormat();
            if (cf_cida == 0 || !raw_data_obj->AddGlobalData(cf_cida, h_cida)) {
                ::GlobalFree(h_cida);
            }
        }
    }

    // Attach full pinned shortcut metadata so LiteShell Desktop / File Manager preserves
    // custom display name, arguments, working directory, run_as_admin, and URI .url handling.
    PinnedShortcutSpec spec{};
    spec.display_name = item.name;
    spec.target_path = drag_path;
    spec.arguments = item.args;
    spec.working_dir = os::ProcessLauncher::ExpandEnvStrings(item.working_dir);
    spec.run_as_admin = item.run_as_admin;
    spec.is_uri = is_uri;
    if (HGLOBAL h_spec = SerializePinnedShortcutSpecGlobal(spec)) {
        const CLIPFORMAT cf_spec = GetPinnedShortcutClipboardFormat();
        if (cf_spec == 0 || !raw_data_obj->AddGlobalData(cf_spec, h_spec)) {
            ::GlobalFree(h_spec);
        }
    }

    Microsoft::WRL::ComPtr<IDataObject> data_obj;
    data_obj.Attach(raw_data_obj);

    // Attach Win11 native drag image & DROPDESCRIPTION tooltip support
    Microsoft::WRL::ComPtr<IDragSourceHelper> drag_helper;
    if (SUCCEEDED(::CoCreateInstance(
            CLSID_DragDropHelper,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&drag_helper))) &&
        drag_helper != nullptr) {
        Microsoft::WRL::ComPtr<IDragSourceHelper2> drag_helper2;
        if (SUCCEEDED(drag_helper.As(&drag_helper2)) && drag_helper2 != nullptr) {
            (void)drag_helper2->SetFlags(DSH_ALLOWDROPDESCRIPTIONTEXT);
        }
        const std::filesystem::path* custom_png =
            (!cached_icon_path.empty() && !IsRecycleBinVirtualPath(drag_path))
                ? &cached_icon_path
                : nullptr;
        SHDRAGIMAGE shdi{};
        if (BuildShellDragImage(file_paths, shdi, custom_png)) {
            if (FAILED(drag_helper->InitializeFromBitmap(&shdi, data_obj.Get()))) {
                ::DeleteObject(shdi.hbmpDragImage);
            }
        }
    }

    auto* raw_drop_src = new (std::nothrow) ShellDropSource(data_obj.Get());
    Microsoft::WRL::ComPtr<IDropSource> drop_src;
    drop_src.Attach(raw_drop_src);

    struct ScopedThreadDragState {
        ActiveThreadDragState prev{};
        explicit ScopedThreadDragState(bool active) noexcept {
            auto& cur = GetThreadActiveDragState();
            prev = cur;
            cur.in_liteshell_drag = active;
            cur.current_target_silent_noop = false;
            cur.current_target_internal_reorder = false;
        }
        ~ScopedThreadDragState() noexcept {
            GetThreadActiveDragState() = prev;
        }
    } drag_scope(raw_drop_src != nullptr);

    DWORD performed_effect = DROPEFFECT_NONE;
    const HRESULT hr = ::SHDoDragDrop(
        nullptr,
        data_obj.Get(),
        drop_src.Get(),
        DROPEFFECT_LINK,
        &performed_effect);
    if (hr != DRAGDROP_S_DROP) {
        performed_effect = DROPEFFECT_NONE;
    }
    return performed_effect;
}

bool OleDragDropEngine::RegisterWindowDropTarget(
    HWND hwnd,
    WindowDropTargetCallbacks callbacks) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }

    auto* target = new (std::nothrow) ShellWindowDropTarget(hwnd, this, std::move(callbacks));
    if (!target) {
        return false;
    }

    const HRESULT hr = ::RegisterDragDrop(hwnd, target);
    if (SUCCEEDED(hr)) {
        ::SetPropW(hwnd, L"LiteShell.DropTarget", reinterpret_cast<HANDLE>(1));
        {
            std::lock_guard lock(registered_mutex_);
            registered_hwnds_.insert(hwnd);
        }
        ShellWindowDropTarget* old_target = nullptr;
        {
            std::lock_guard lock(g_bridged_targets_mutex);
            auto it = g_bridged_targets.find(hwnd);
            if (it != g_bridged_targets.end()) {
                old_target = it->second;
                it->second = target;
            } else {
                g_bridged_targets.emplace(hwnd, target);
            }
        }
        if (old_target) {
            old_target->Release();
        }
        return true;
    }
    target->Release();
    return false;
}

void OleDragDropEngine::RevokeWindowDropTarget(HWND hwnd) noexcept {
    {
        std::lock_guard lock(registered_mutex_);
        registered_hwnds_.erase(hwnd);
    }
    ShellWindowDropTarget* to_release = nullptr;
    {
        std::lock_guard lock(g_bridged_targets_mutex);
        if (auto it = g_bridged_targets.find(hwnd); it != g_bridged_targets.end()) {
            to_release = it->second;
            g_bridged_targets.erase(it);
        }
    }
    if (to_release) {
        to_release->Release();
    }
    if (hwnd && ::IsWindow(hwnd)) {
        ::RemovePropW(hwnd, L"LiteShell.DropTarget");
        ::RevokeDragDrop(hwnd);
    }
}

DWORD OleDragDropEngine::DispatchBridgedDragHover(
    HWND target_hwnd,
    PointI screen_pt,
    DWORD key_state,
    DWORD allowed_effects,
    const std::vector<std::wstring>& paths,
    bool has_virtual_or_deferred,
    bool is_enter) {
    ShellWindowDropTarget* target = nullptr;
    {
        std::lock_guard lock(g_bridged_targets_mutex);
        if (auto it = g_bridged_targets.find(target_hwnd); it != g_bridged_targets.end() && it->second) {
            target = it->second;
            target->AddRef();
        }
    }
    if (!target) {
        return DROPEFFECT_NONE;
    }
    const DWORD eff = target->HandleBridgedHover(
        screen_pt, key_state, allowed_effects, paths, has_virtual_or_deferred, is_enter);
    target->Release();
    return eff;
}

void OleDragDropEngine::DispatchBridgedDragLeave(HWND target_hwnd) {
    ShellWindowDropTarget* target = nullptr;
    {
        std::lock_guard lock(g_bridged_targets_mutex);
        if (auto it = g_bridged_targets.find(target_hwnd); it != g_bridged_targets.end() && it->second) {
            target = it->second;
            target->AddRef();
        }
    }
    if (!target) {
        return;
    }
    target->HandleBridgedLeave();
    target->Release();
}

DWORD OleDragDropEngine::DispatchBridgedDrop(
    HWND target_hwnd,
    PointI screen_pt,
    DWORD key_state,
    DWORD allowed_effects,
    const std::vector<std::wstring>& paths,
    bool is_staged_temp,
    const std::wstring& stage_root) {
    ShellWindowDropTarget* target = nullptr;
    {
        std::lock_guard lock(g_bridged_targets_mutex);
        if (auto it = g_bridged_targets.find(target_hwnd); it != g_bridged_targets.end() && it->second) {
            target = it->second;
            target->AddRef();
        }
    }
    if (!target) {
        return DROPEFFECT_NONE;
    }
    const DWORD eff = target->HandleBridgedDrop(
        screen_pt, key_state, allowed_effects, paths, is_staged_temp, stage_root);
    target->Release();
    return eff;
}

bool OleDragDropEngine::ExecutePinnedShortcutDropDelivery(
    HWND owner_hwnd,
    PinnedShortcutSpec spec,
    const DropTargetHitResult& hit,
    DWORD* out_effect) {
    if (file_op_engine_ == nullptr || spec.target_path.empty() || hit.target_path.empty()) {
        if (out_effect) {
            *out_effect = DROPEFFECT_NONE;
        }
        return false;
    }
    const std::wstring resolved_dest = ResolveVirtualDestinationFolderIfNeeded(hit.target_path);
    if (resolved_dest.empty() || IsVirtualNodePath(resolved_dest)) {
        if (out_effect) {
            *out_effect = DROPEFFECT_NONE;
        }
        return false;
    }
    if (out_effect) {
        *out_effect = DROPEFFECT_LINK;
    }
    file_op_engine_->CreatePinnedShortcutAsync(std::move(spec), resolved_dest, owner_hwnd);
    return true;
}

bool OleDragDropEngine::ExecuteEntityDropDelivery(
    HWND owner_hwnd,
    std::span<const std::wstring> dropped_files,
    const DropTargetHitResult& hit,
    DWORD key_state,
    DWORD* out_effect,
    DWORD allowed_effects) {
    if (dropped_files.empty() || allowed_effects == DROPEFFECT_NONE) {
        return false;
    }

    DirectoryIdentityCache delivery_cache;
    PathBoolCache delivery_dir_cache;
    auto deliver_to_folder = [&](const std::wstring& dest_folder_raw) -> bool {
        if (file_op_engine_ == nullptr || dest_folder_raw.empty()) {
            return false;
        }
        const bool is_virtual_desktop_dest = IsVirtualDesktopDestination(dest_folder_raw);
        const std::wstring resolved_dest = ResolveVirtualDestinationFolderIfNeeded(dest_folder_raw);
        if (resolved_dest.empty() || IsVirtualNodePath(resolved_dest) ||
            IsSelfOrDescendantFolderDrop(
                dropped_files, resolved_dest, &delivery_cache, &delivery_dir_cache)) {
            if (out_effect) {
                *out_effect = DROPEFFECT_NONE;
            }
            return false;
        }

        const DWORD eff = ComputeDropEffectInternal(
            dropped_files,
            dest_folder_raw,
            key_state,
            allowed_effects,
            false,
            &delivery_cache);
        if (out_effect) {
            *out_effect = eff;
        }
        if (eff == DROPEFFECT_NONE) {
            return false;
        }

        std::vector<std::wstring> vec(dropped_files.begin(), dropped_files.end());
        if ((eff & DROPEFFECT_LINK) != 0) {
            file_op_engine_->CreateShortcutsAsync(std::move(vec), resolved_dest, owner_hwnd);
            return true;
        }
        if ((eff & DROPEFFECT_MOVE) != 0) {
            const uint64_t dest_hash =
                HashNormalizedPathFnv1a64(NormalizeDirectoryForComparison(resolved_dest));
            const DirectoryIdentity dst_id = ResolveDirectoryIdentity(resolved_dest, &delivery_cache);
            uint64_t pub_hash = 0;
            DirectoryIdentity pub_id{};
            if (is_virtual_desktop_dest) {
                const std::wstring& pub_desk = GetCachedPublicDesktopPath();
                if (!pub_desk.empty()) {
                    pub_hash = HashNormalizedPathFnv1a64(NormalizeDirectoryForComparison(pub_desk));
                    pub_id = ResolveDirectoryIdentity(pub_desk, &delivery_cache);
                }
            }
            std::erase_if(vec, [&](const std::wstring& src) {
                if (IsVirtualNodePath(src)) {
                    return true;
                }
                if (IsDirectChildOfDestination(src, dest_hash, dst_id, &delivery_cache)) {
                    return true;
                }
                return pub_hash != 0 &&
                       IsDirectChildOfDestination(src, pub_hash, pub_id, &delivery_cache);
            });
            if (vec.empty()) {
                if (out_effect) {
                    *out_effect = DROPEFFECT_NONE;
                }
                return false;
            }
            file_op_engine_->MoveItemsAsync(std::move(vec), resolved_dest, owner_hwnd);
            return true;
        }
        if ((eff & DROPEFFECT_COPY) != 0) {
            std::erase_if(vec, [](const std::wstring& src) { return IsVirtualNodePath(src); });
            if (vec.empty()) {
                if (out_effect) {
                    *out_effect = DROPEFFECT_NONE;
                }
                return false;
            }
            file_op_engine_->CopyItemsAsync(std::move(vec), resolved_dest, owner_hwnd);
            return true;
        }
        return false;
    };

    switch (hit.kind) {
        case DropEntityKind::FolderOrBlankBackground:
        case DropEntityKind::SubFolderItem: {
            std::wstring dest_path = hit.target_path;
            if (hit.kind == DropEntityKind::SubFolderItem &&
                pinned_manager_ != nullptr && !dest_path.empty()) {
                dest_path = pinned_manager_->ResolveQuickAccessTargetForOpen(dest_path);
            }
            return deliver_to_folder(dest_path);
        }

        case DropEntityKind::ExecutableOrShortcutItem: {
            if (hit.target_path.empty() ||
                IsSelfOrDescendantFolderDrop(dropped_files, hit.target_path)) {
                return false;
            }

            std::wstring quoted_args;
            for (const auto& raw_path : dropped_files) {
                if (IsVirtualNodePath(raw_path)) {
                    continue;
                }
                if (!quoted_args.empty()) {
                    quoted_args += L' ';
                }
                quoted_args += L'"';
                quoted_args += FileSystemUtils::StripExtendedLengthPrefix(raw_path);
                quoted_args += L'"';
            }
            if (quoted_args.empty()) {
                return false;
            }

            std::wstring ext = std::filesystem::path(hit.target_path).extension().wstring();
            for (wchar_t& ch : ext) {
                if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
            }
            if (ext == L".lnk") {
                ParsedBinaryLnk parsed{};
                if (IconExtractionPipeline::ParseLnkBinaryInMemory(hit.target_path, parsed)) {
                    if (!IconExtractionPipeline::ConfirmOpenInternetRemoteShortcut(
                            hit.target_path, parsed)) {
                        return false;
                    }
                    if (!parsed.aumid.empty() && !parsed.run_as_admin) {
                        std::wstring full_args = parsed.arguments;
                        if (!full_args.empty()) {
                            full_args += L' ';
                        }
                        full_args += quoted_args;
                        ProcessLauncher::LaunchUwpByAumidAsync(parsed.aumid, std::move(full_args));
                        if (out_effect) *out_effect = DROPEFFECT_COPY;
                        return true;
                    }
                    if (!parsed.target_path.empty()) {
                        const std::wstring expanded_target =
                            ProcessLauncher::ExpandEnvStrings(parsed.target_path);
                        bool target_is_dir =
                            (parsed.file_attributes != INVALID_FILE_ATTRIBUTES) &&
                            ((parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if (!target_is_dir && !parsed.target_is_remote && parsed.file_attributes == 0) {
                            const DWORD attrs = ::GetFileAttributesW(
                                FileSystemUtils::ToExtendedLengthPath(expanded_target).c_str());
                            target_is_dir =
                                (attrs != INVALID_FILE_ATTRIBUTES &&
                                 (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        }
                        if (target_is_dir && parsed.arguments.empty()) {
                            return deliver_to_folder(expanded_target);
                        }

                        LaunchRequest req{};
                        req.target = expanded_target;
                        req.arguments = parsed.arguments.empty()
                                            ? std::move(quoted_args)
                                            : (parsed.arguments + L" " + quoted_args);
                        req.working_dir = ProcessLauncher::ExpandEnvStrings(parsed.working_dir);
                        req.run_as_admin = parsed.run_as_admin;
                        req.show_cmd = parsed.show_cmd;
                        req.kind = LaunchTargetKind::Win32App;
                        ProcessLauncher::LaunchAsync(std::move(req));
                        if (out_effect) {
                            *out_effect = DROPEFFECT_COPY;
                        }
                        return true;
                    }
                }
            }

            LaunchRequest req{};
            req.target = hit.target_path;
            req.arguments = std::move(quoted_args);
            req.kind = LaunchTargetKind::Win32App;
            ProcessLauncher::LaunchAsync(std::move(req));

            if (out_effect) {
                *out_effect = DROPEFFECT_COPY;
            }
            return true;
        }

        case DropEntityKind::RecycleBinItem: {
            if (file_op_engine_ == nullptr) {
                return false;
            }
            std::vector<std::wstring> vec;
            vec.reserve(dropped_files.size());
            for (const auto& f : dropped_files) {
                if (!IsVirtualNodePath(f)) {
                    vec.push_back(f);
                }
            }
            if (vec.empty()) {
                return false;
            }
            const bool shift_permanent = (key_state & MK_SHIFT) != 0;
            file_op_engine_->DeleteItemsAsync(std::move(vec), shift_permanent, owner_hwnd);
            if (out_effect) {
                *out_effect = DROPEFFECT_MOVE;
            }
            return true;
        }

        case DropEntityKind::PinTargetArea: {
            if (pinned_manager_ == nullptr || hit.pin_area == events::PinTargetArea::None) {
                return false;
            }
            if (hit.pin_area == events::PinTargetArea::QuickAccess &&
                !AreAllItemsPinnableToQuickAccess(dropped_files, &delivery_dir_cache)) {
                if (out_effect) {
                    *out_effect = DROPEFFECT_NONE;
                }
                return false;
            }
            if (hit.pin_area == events::PinTargetArea::QuickAccess &&
                hit.pin_insert_index.has_value()) {
                size_t insert_idx = *hit.pin_insert_index;
                for (const auto& f : dropped_files) {
                    if (pinned_manager_->InsertOrMoveQuickAccessItem(f, insert_idx)) {
                        ++insert_idx;
                    }
                }
            } else {
                for (const auto& f : dropped_files) {
                    (void)pinned_manager_->PinItem(hit.pin_area, f);
                }
            }
            if (out_effect) {
                *out_effect = DROPEFFECT_LINK;
            }
            return true;
        }

        default:
            return false;
    }
}

std::vector<std::wstring> OleDragDropEngine::ExtractDropFilePaths(IDataObject* data_object) {
    std::vector<std::wstring> paths;
    if (!data_object) {
        return paths;
    }

    FORMATETC fmt{};
    fmt.cfFormat = CF_HDROP;
    fmt.ptd = nullptr;
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;

    STGMEDIUM stg{};
    if (SUCCEEDED(data_object->GetData(&fmt, &stg))) {
        if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
            auto hdrop = static_cast<HDROP>(stg.hGlobal);
            const UINT count = ::DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = ::DragQueryFileW(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    ::DragQueryFileW(hdrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
            }
        }
        ::ReleaseStgMedium(&stg);
        if (!paths.empty()) {
            return paths;
        }
    }

    // Fallback: CFSTR_SHELLIDLIST (CIDA) -> filesystem paths
    const CLIPFORMAT cf_cida = GetShellIdListClipboardFormat();
    if (cf_cida != 0) {
        FORMATETC cida_fmt{cf_cida, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM cida_stg{};
        if (SUCCEEDED(data_object->GetData(&cida_fmt, &cida_stg))) {
            if (cida_stg.tymed == TYMED_HGLOBAL && cida_stg.hGlobal != nullptr) {
                const SIZE_T bytes = ::GlobalSize(cida_stg.hGlobal);
                const auto* cida = static_cast<const CIDA*>(::GlobalLock(cida_stg.hGlobal));
                if (cida && bytes >= sizeof(CIDA) && cida->cidl > 0 && cida->cidl <= 4096) {
                    const size_t min_header = sizeof(UINT) * (static_cast<size_t>(cida->cidl) + 2);
                    if (bytes >= min_header && cida->aoffset[0] < bytes) {
                        const auto* base = reinterpret_cast<const uint8_t*>(cida);
                        const auto* parent_pidl =
                            reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);
                        for (UINT i = 1; i <= cida->cidl; ++i) {
                            if (cida->aoffset[i] >= bytes) {
                                continue;
                            }
                            const auto* child_pidl =
                                reinterpret_cast<PCITEMID_CHILD>(base + cida->aoffset[i]);
                            PIDLIST_ABSOLUTE full_pidl = ::ILCombine(parent_pidl, child_pidl);
                            if (full_pidl) {
                                wchar_t path_buf[MAX_PATH * 2]{};
                                if (::SHGetPathFromIDListEx(
                                        full_pidl,
                                        path_buf,
                                        static_cast<DWORD>(std::size(path_buf)),
                                        GPFIDL_DEFAULT) &&
                                    path_buf[0] != L'\0') {
                                    paths.emplace_back(path_buf);
                                }
                                ::CoTaskMemFree(full_pidl);
                            }
                        }
                    }
                }
                if (cida) {
                    ::GlobalUnlock(cida_stg.hGlobal);
                }
            }
            ::ReleaseStgMedium(&cida_stg);
        }
    }

    return paths;
}

bool OleDragDropEngine::HasSupportedFileDropFormat(IDataObject* data_object) noexcept {
    if (!data_object) {
        return false;
    }
    FORMATETC hdrop_fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (SUCCEEDED(data_object->QueryGetData(&hdrop_fmt))) {
        return true;
    }

    static const CLIPFORMAT cf_fgd_w =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    static const CLIPFORMAT cf_fgd_a =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    if (cf_fgd_w != 0) {
        FORMATETC fmt{cf_fgd_w, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_object->QueryGetData(&fmt))) {
            return true;
        }
    }
    if (cf_fgd_a != 0) {
        FORMATETC fmt{cf_fgd_a, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_object->QueryGetData(&fmt))) {
            return true;
        }
    }

    const CLIPFORMAT cf_cida = GetShellIdListClipboardFormat();
    if (cf_cida != 0) {
        FORMATETC fmt{cf_cida, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_object->QueryGetData(&fmt))) {
            return true;
        }
    }
    return false;
}

std::vector<std::wstring> OleDragDropEngine::MaterializeVirtualFilesToTempStage(
    IDataObject* data_object,
    std::wstring* out_stage_root) {
    std::vector<std::wstring> staged_top_items;
    if (out_stage_root) {
        out_stage_root->clear();
    }
    if (!data_object) {
        return staged_top_items;
    }

    static const CLIPFORMAT cf_fgd_w =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    static const CLIPFORMAT cf_fgd_a =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    static const CLIPFORMAT cf_contents =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    if (cf_contents == 0) {
        return staged_top_items;
    }

    struct VirtualDescItem {
        std::wstring rel_path;
        bool is_directory{false};
        FILETIME last_write_time{};
        bool has_write_time{false};
    };
    std::vector<VirtualDescItem> items;

    auto sanitize_rel = [](std::wstring raw) -> std::wstring {
        for (wchar_t& ch : raw) {
            if (ch == L'/') ch = L'\\';
        }
        while (!raw.empty() && raw.front() == L'\\') {
            raw.erase(raw.begin());
        }
        while (!raw.empty() && raw.back() == L'\\') {
            raw.pop_back();
        }
        if (raw.empty() || raw.find(L':') != std::wstring::npos) {
            return {};
        }
        std::wstring out;
        size_t pos = 0;
        while (pos <= raw.size()) {
            const size_t sep = raw.find(L'\\', pos);
            std::wstring seg = (sep == std::wstring::npos)
                ? raw.substr(pos)
                : raw.substr(pos, sep - pos);
            if (seg.empty() || seg == L"." || seg == L"..") {
                return {};
            }
            for (wchar_t& ch : seg) {
                if (ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' || ch == L'?' || ch == L'*' || ch < 32) {
                    ch = L'_';
                }
            }
            if (!out.empty()) out.push_back(L'\\');
            out.append(seg);
            if (sep == std::wstring::npos) break;
            pos = sep + 1;
        }
        return out;
    };

    bool parsed_fgd = false;
    if (cf_fgd_w != 0) {
        FORMATETC fmt{cf_fgd_w, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (SUCCEEDED(data_object->GetData(&fmt, &stg))) {
            if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
                const auto* fgd = static_cast<const FILEGROUPDESCRIPTORW*>(::GlobalLock(stg.hGlobal));
                if (fgd && fgd->cItems > 0 && fgd->cItems <= 4096) {
                    items.reserve(fgd->cItems);
                    for (UINT i = 0; i < fgd->cItems; ++i) {
                        const FILEDESCRIPTORW& fd = fgd->fgd[i];
                        VirtualDescItem v{};
                        v.rel_path = sanitize_rel(fd.cFileName);
                        v.is_directory = ((fd.dwFlags & FD_ATTRIBUTES) != 0) &&
                                         ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if ((fd.dwFlags & FD_WRITESTIME) != 0) {
                            v.last_write_time = fd.ftLastWriteTime;
                            v.has_write_time = true;
                        }
                        items.push_back(std::move(v));
                    }
                    parsed_fgd = true;
                }
                if (fgd) ::GlobalUnlock(stg.hGlobal);
            }
            ::ReleaseStgMedium(&stg);
        }
    }

    if (!parsed_fgd && cf_fgd_a != 0) {
        FORMATETC fmt{cf_fgd_a, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (SUCCEEDED(data_object->GetData(&fmt, &stg))) {
            if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr) {
                const auto* fgd = static_cast<const FILEGROUPDESCRIPTORA*>(::GlobalLock(stg.hGlobal));
                if (fgd && fgd->cItems > 0 && fgd->cItems <= 4096) {
                    items.reserve(fgd->cItems);
                    for (UINT i = 0; i < fgd->cItems; ++i) {
                        const FILEDESCRIPTORA& fd = fgd->fgd[i];
                        const int needed = ::MultiByteToWideChar(CP_ACP, 0, fd.cFileName, -1, nullptr, 0);
                        std::wstring wname;
                        if (needed > 1) {
                            wname.resize(static_cast<size_t>(needed - 1));
                            ::MultiByteToWideChar(CP_ACP, 0, fd.cFileName, -1, wname.data(), needed);
                        }
                        VirtualDescItem v{};
                        v.rel_path = sanitize_rel(std::move(wname));
                        v.is_directory = ((fd.dwFlags & FD_ATTRIBUTES) != 0) &&
                                         ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if ((fd.dwFlags & FD_WRITESTIME) != 0) {
                            v.last_write_time = fd.ftLastWriteTime;
                            v.has_write_time = true;
                        }
                        items.push_back(std::move(v));
                    }
                    parsed_fgd = true;
                }
                if (fgd) ::GlobalUnlock(stg.hGlobal);
            }
            ::ReleaseStgMedium(&stg);
        }
    }

    if (!parsed_fgd || items.empty()) {
        return staged_top_items;
    }

    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_len = ::GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (temp_len == 0 || temp_len >= std::size(temp_dir)) {
        return staged_top_items;
    }

    static std::atomic<uint32_t> s_drop_stage_seq{0};
    const uint32_t seq = s_drop_stage_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    wchar_t stage_name[64]{};
    ::swprintf_s(
        stage_name,
        L"drop_%llu_%u",
        static_cast<unsigned long long>(::GetTickCount64()),
        seq);
    const std::filesystem::path stage_root =
        std::filesystem::path(temp_dir) / L"LiteShellDropStage" / stage_name;
    std::error_code ec;
    std::filesystem::create_directories(stage_root, ec);

    std::unordered_set<std::wstring> top_seen;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& desc = items[i];
        if (desc.rel_path.empty()) {
            continue;
        }
        const std::filesystem::path out_path = stage_root / desc.rel_path;
        if (desc.is_directory) {
            std::filesystem::create_directories(out_path, ec);
        } else {
            if (out_path.has_parent_path()) {
                std::filesystem::create_directories(out_path.parent_path(), ec);
            }
            FORMATETC cfmt{
                cf_contents,
                nullptr,
                DVASPECT_CONTENT,
                static_cast<LONG>(i),
                TYMED_ISTREAM | TYMED_HGLOBAL};
            STGMEDIUM cstg{};
            HRESULT hr = data_object->GetData(&cfmt, &cstg);
            if (FAILED(hr) && items.size() == 1) {
                cfmt.lindex = -1;
                hr = data_object->GetData(&cfmt, &cstg);
            }
            if (FAILED(hr)) {
                continue;
            }

            HANDLE h_out = ::CreateFileW(
                out_path.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            bool wrote_ok = false;
            if (h_out != INVALID_HANDLE_VALUE) {
                if (cstg.tymed == TYMED_ISTREAM && cstg.pstm != nullptr) {
                    LARGE_INTEGER zero{};
                    (void)cstg.pstm->Seek(zero, STREAM_SEEK_SET, nullptr);
                    std::vector<uint8_t> buf(65536);
                    wrote_ok = true;
                    while (true) {
                        ULONG cb_read = 0;
                        const HRESULT rhr = cstg.pstm->Read(
                            buf.data(), static_cast<ULONG>(buf.size()), &cb_read);
                        if (FAILED(rhr)) {
                            wrote_ok = false;
                            break;
                        }
                        if (cb_read == 0) {
                            break;
                        }
                        DWORD written = 0;
                        if (!::WriteFile(h_out, buf.data(), cb_read, &written, nullptr) ||
                            written != cb_read) {
                            wrote_ok = false;
                            break;
                        }
                        if (rhr == S_FALSE) {
                            break;
                        }
                    }
                } else if (cstg.tymed == TYMED_HGLOBAL && cstg.hGlobal != nullptr) {
                    const SIZE_T sz = ::GlobalSize(cstg.hGlobal);
                    const void* ptr = ::GlobalLock(cstg.hGlobal);
                    if (ptr != nullptr || sz == 0) {
                        wrote_ok = true;
                        const auto* p = static_cast<const uint8_t*>(ptr);
                        SIZE_T rem = sz;
                        while (rem > 0) {
                            const DWORD chunk = static_cast<DWORD>((std::min<SIZE_T>)(rem, 64ULL * 1024ULL * 1024ULL));
                            DWORD written = 0;
                            if (!::WriteFile(h_out, p, chunk, &written, nullptr) || written != chunk) {
                                wrote_ok = false;
                                break;
                            }
                            p += written;
                            rem -= written;
                        }
                        if (ptr) ::GlobalUnlock(cstg.hGlobal);
                    }
                }
                if (wrote_ok && desc.has_write_time) {
                    (void)::SetFileTime(h_out, nullptr, nullptr, &desc.last_write_time);
                }
                ::CloseHandle(h_out);
                if (!wrote_ok) {
                    std::filesystem::remove(out_path, ec);
                }
            }
            ::ReleaseStgMedium(&cstg);
            if (!wrote_ok) {
                continue;
            }
        }

        const size_t slash = desc.rel_path.find(L'\\');
        const std::wstring top_name =
            (slash == std::wstring::npos) ? desc.rel_path : desc.rel_path.substr(0, slash);
        std::wstring top_key = top_name;
        for (wchar_t& ch : top_key) ch = static_cast<wchar_t>(::towlower(ch));
        if (top_seen.insert(top_key).second) {
            staged_top_items.push_back((stage_root / top_name).wstring());
        }
    }

    if (!staged_top_items.empty() && out_stage_root) {
        *out_stage_root = stage_root.wstring();
    } else if (staged_top_items.empty()) {
        std::filesystem::remove_all(stage_root, ec);
    }
    return staged_top_items;
}

DWORD OleDragDropEngine::ComputeMultiFileDropEffect(
    std::span<const std::wstring> source_paths,
    std::wstring_view destination_folder,
    DWORD grf_key_state,
    DWORD allowed_effects,
    bool allow_same_folder_move) noexcept {
    return ComputeDropEffectInternal(
        source_paths,
        destination_folder,
        grf_key_state,
        allowed_effects,
        allow_same_folder_move,
        nullptr);
}

DWORD OleDragDropEngine::ComputeStandardFileDropEffect(
    std::wstring_view first_source_path,
    std::wstring_view destination_folder,
    DWORD grf_key_state,
    DWORD allowed_effects) noexcept {
    const std::wstring single(first_source_path);
    return ComputeDropEffectInternal(
        std::span<const std::wstring>(&single, 1),
        destination_folder,
        grf_key_state,
        allowed_effects,
        false,
        nullptr);
}

void OleDragDropEngine::ClassifyShortcutDropTarget(
    std::wstring_view shortcut_path,
    DropEntityKind& out_kind,
    std::wstring& out_resolved_target) noexcept {
    out_kind = DropEntityKind::None;
    out_resolved_target.clear();
    if (shortcut_path.empty()) {
        return;
    }

    const size_t dot = shortcut_path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return;
    }
    const std::wstring_view ext = shortcut_path.substr(dot);
    if (!EqualsCaseInsensitiveAsciiW(ext, L".lnk")) {
        return;
    }

    try {
        const std::wstring path_str(shortcut_path);
        ParsedBinaryLnk parsed{};
        if (!IconExtractionPipeline::ParseLnkBinaryInMemory(path_str, parsed)) {
            return;
        }
        if (!parsed.aumid.empty()) {
            out_kind = DropEntityKind::ExecutableOrShortcutItem;
            out_resolved_target = path_str;
            return;
        }
        if (!parsed.target_path.empty()) {
            const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(parsed.target_path);
            bool is_dir =
                parsed.arguments.empty() &&
                (parsed.file_attributes != INVALID_FILE_ATTRIBUTES) &&
                ((parsed.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
            if (!is_dir && parsed.arguments.empty() && !parsed.target_is_remote &&
                parsed.file_attributes == 0) {
                const DWORD attrs =
                    ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(expanded).c_str());
                is_dir =
                    (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0);
            }
            if (is_dir) {
                out_kind = DropEntityKind::SubFolderItem;
                out_resolved_target = expanded;
            } else if (HasExecutableTargetExtension(expanded)) {
                out_kind = DropEntityKind::ExecutableOrShortcutItem;
                out_resolved_target = path_str;
            }
        }
    } catch (...) {
        out_kind = DropEntityKind::None;
        out_resolved_target.clear();
    }
}

bool OleDragDropEngine::CanPinItemsToQuickAccess(
    std::span<const std::wstring> paths) noexcept {
    return AreAllItemsPinnableToQuickAccess(paths, nullptr);
}

} // namespace liteshell::shell_view
