#include "os/system/DriveStorageUtils.h"
#include "shell_view/IconExtractionPipeline.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/OpenWithManager.h"
#include "shell_view/ThisPcNamespaceManager.h"
#include "shell_view/PortableDeviceManager.h"
#include "ui/controls/MessageDialogWindow.h"

#include <commoncontrols.h>
#include <cwctype>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <thumbcache.h>

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000
#endif

#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#endif

#ifndef FILE_ATTRIBUTE_PINNED
#define FILE_ATTRIBUTE_PINNED 0x00080000
#endif

namespace liteshell::shell_view {

namespace {

constexpr size_t kMaxUrlFileBytes = 64u * 1024u;        // 64 KB cap for .url INI files
constexpr size_t kMaxUrlLineChars = 4096u;              // 4096 wchar cap per line
constexpr size_t kMaxLnkFileBytes = 256u * 1024u;       // 256 KB cap for binary .lnk files
constexpr size_t kMaxZoneIdBytes = 4096u;               // 4 KB cap for Zone.Identifier ADS
constexpr size_t kMaxSlowIoWorkers = 1u;                // Single on-demand STA worker for slow SMB icons
constexpr size_t kMaxSlowIoQueueDepth = 32u;            // Bounded queue for slow SMB icon tasks
constexpr uint64_t kSlowIoQueueTimeoutMs = 1500u;       // Drop stale queued SMB icon tasks > 1500ms
constexpr size_t kMaxFailedIconKeys = 4096u;            // Bounded negative cache for failed icon keys
constexpr size_t kMaxTrackedExtensions = 512u;          // Bounded extension -> cached key map
constexpr size_t kMaxKeysPerExtension = 256u;           // Max tracked texture keys per extension
constexpr size_t kMaxTrackedPaths = 4096u;              // Bounded path -> cached key map
constexpr size_t kMaxKeysPerPath = 16u;                 // Max tracked texture keys per path
constexpr size_t kMaxDesktopIniBytes = 64u * 1024u;     // 64 KB cap for folder desktop.ini files

[[nodiscard]] std::wstring NormalizeLowerExtWithDot(std::wstring_view raw_ext) {
    std::wstring_view sv = raw_ext;
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t')) {
        sv.remove_suffix(1);
    }
    if (sv.empty()) {
        return {};
    }
    std::wstring out;
    out.reserve(sv.size() + 1);
    if (sv.front() != L'.') {
        out.push_back(L'.');
    }
    for (wchar_t ch : sv) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        } else if (ch >= 128) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
        out.push_back(ch);
    }
    return (out.size() >= 2) ? out : std::wstring{};
}

std::atomic<bool> g_prefer_light_uwp_logos{false};

struct ScopedComInit {
    HRESULT hr = E_FAIL;
    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE) noexcept {
        hr = ::CoInitializeEx(nullptr, coinit);
    }
    ~ScopedComInit() noexcept {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
};

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view input) {
    std::wstring out(input);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

[[nodiscard]] std::wstring_view TrimWideView(std::wstring_view sv) noexcept {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t a = str[i];
        wchar_t b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = static_cast<wchar_t>(b - L'A' + L'a');
        if (a != b) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EndsWithIgnoreCaseW(std::wstring_view str, std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return StartsWithIgnoreCaseW(str.substr(str.size() - suffix.size()), suffix);
}

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    return a.size() == b.size() && StartsWithIgnoreCaseW(a, b);
}

[[nodiscard]] std::wstring_view ExtractPathExtensionView(std::wstring_view raw_path) noexcept {
    while (!raw_path.empty() && (raw_path.back() == L'\\' || raw_path.back() == L'/')) {
        raw_path.remove_suffix(1);
    }
    const size_t sep = raw_path.find_last_of(L"\\/:");
    const std::wstring_view filename = (sep == std::wstring_view::npos)
        ? raw_path
        : raw_path.substr(sep + 1);
    const size_t dot = filename.rfind(L'.');
    if (dot == std::wstring_view::npos || dot + 1 >= filename.size()) {
        return {};
    }
    return filename.substr(dot);
}

[[nodiscard]] bool IsDriveOrShareRootPath(std::wstring_view raw_path) noexcept {
    std::wstring_view p = TrimWideView(raw_path);
    if (StartsWithIgnoreCaseW(p, L"\\\\?\\UNC\\")) {
        p.remove_prefix(7); // Leaves leading '\', treat alongside '\\' below
        while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) {
            p.remove_suffix(1);
        }
        if (!p.empty() && (p.front() == L'\\' || p.front() == L'/')) {
            p.remove_prefix(1);
        }
        size_t slashes = 0;
        for (wchar_t ch : p) {
            if (ch == L'\\' || ch == L'/') {
                ++slashes;
            }
        }
        return slashes <= 1;
    }
    if (StartsWithIgnoreCaseW(p, L"\\\\?\\") || StartsWithIgnoreCaseW(p, L"\\\\.\\")) {
        p.remove_prefix(4);
    }
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) {
        p.remove_suffix(1);
    }
    if (p.size() == 2 && p[1] == L':') {
        return true;
    }
    if (p.size() >= 2 && (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/')) {
        p.remove_prefix(2);
        size_t slashes = 0;
        for (wchar_t ch : p) {
            if (ch == L'\\' || ch == L'/') {
                ++slashes;
            }
        }
        return slashes <= 1;
    }
    return false;
}

[[nodiscard]] bool IsPerInstanceIconExtension(std::wstring_view ext) noexcept {
    if (ext.empty()) {
        return false;
    }
    static constexpr std::array<std::wstring_view, 10> kPerInstanceExts = {
        L".exe", L".lnk", L".ico", L".cur", L".ani",
        L".url", L".scr", L".cpl", L".appref-ms", L".msc",
    };
    for (std::wstring_view candidate : kPerInstanceExts) {
        if (EqualsIgnoreCaseW(ext, candidate)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsThumbnailCapableExtension(std::wstring_view ext) noexcept {
    if (ext.empty()) {
        return false;
    }
    static constexpr std::array<std::wstring_view, 61> kThumbnailExts = {
        L".bmp", L".dib", L".png", L".jpg", L".jpeg", L".jpe", L".jfif", L".gif",
        L".tif", L".tiff", L".webp", L".heic", L".heif", L".avif", L".jxl", L".jp2",
        L".wdp", L".jxr", L".raw", L".cr2", L".nef", L".arw", L".dng", L".orf",
        L".rw2", L".svg", L".psd", L".mp4", L".m4v", L".mov", L".avi", L".mkv",
        L".wmv", L".webm", L".mpg", L".mpeg", L".3gp", L".3g2", L".flv", L".f4v",
        L".ts", L".m2ts", L".mts", L".asf", L".ogv", L".vob", L".rmvb", L".mxf",
        L".pdf", L".docx", L".pptx", L".xlsx", L".stl", L".3mf", L".glb", L".gltf",
        L".blend", L".dds", L".tga", L".exr", L".hdr",
    };
    for (std::wstring_view candidate : kThumbnailExts) {
        if (EqualsIgnoreCaseW(ext, candidate)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsEligibleForTypeIconFallback(
    const IconExtractionRequest& req,
    bool& out_is_dir,
    std::wstring_view& out_ext_view) noexcept {
    out_is_dir = false;
    out_ext_view = {};

    if (req.item_kind == ShellItemKind::VirtualThisPc ||
        req.item_kind == ShellItemKind::VirtualRecycleBin ||
        req.item_kind == ShellItemKind::VirtualControlPanel ||
        req.item_kind == ShellItemKind::VirtualUserFolder ||
        req.item_kind == ShellItemKind::VirtualNetwork ||
        req.item_kind == ShellItemKind::VirtualLinux ||
        req.item_kind == ShellItemKind::ShortcutLnk) {
        return false;
    }
    if (req.is_uwp_aumid || req.path_or_aumid.empty() ||
        req.path_or_aumid.starts_with(L"::{") ||
        StartsWithIgnoreCaseW(req.path_or_aumid, L"shell:") ||
        IsControlPanelVirtualPath(req.path_or_aumid) ||
        IsLinuxWslRootPath(req.path_or_aumid) ||
        IsUncHostRootPath(req.path_or_aumid) ||
        IsUncShareRootPath(req.path_or_aumid) ||
        PortableDeviceManager::IsPortableDevicePath(req.path_or_aumid)) {
        return false;
    }
    if (req.path_or_aumid.find(L'!') != std::wstring::npos &&
        req.path_or_aumid.find(L":\\") == std::wstring::npos &&
        !req.path_or_aumid.starts_with(L"\\\\")) {
        return false;
    }
    if (IsDriveOrShareRootPath(req.path_or_aumid)) {
        return false;
    }

    out_is_dir = (req.item_kind == ShellItemKind::Directory) ||
                 (req.file_attributes != INVALID_FILE_ATTRIBUTES &&
                  (req.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    if (!out_is_dir) {
        out_ext_view = ExtractPathExtensionView(req.path_or_aumid);
        if (EqualsIgnoreCaseW(out_ext_view, L".lnk")) {
            out_ext_view = {};
            return false;
        }
    }
    return true;
}

enum class DriveFastFallbackKind : uint8_t {
    None = 0,
    OsFixed,
    OsBitLockerUnlocked,
    OsBitLockerSuspended,
    Fixed,
    FixedBitLockerLocked,
    FixedBitLockerUnlocked,
    FixedBitLockerSuspended,
    Removable,
    RemovableBitLockerLocked,
    RemovableBitLockerUnlocked,
    RemovableBitLockerSuspended,
    Optical,
    Network,
    RamDisk,
};

[[nodiscard]] DriveFastFallbackKind ResolveDriveFastFallbackKind(
    const IconExtractionRequest& req) noexcept {
    if (req.is_uwp_aumid || req.path_or_aumid.empty() ||
        req.item_kind == ShellItemKind::VirtualLinux ||
        IsLinuxWslRootPath(req.path_or_aumid) ||
        IsLinuxWslDistroRootPath(req.path_or_aumid) ||
        IsUncHostRootPath(req.path_or_aumid) ||
        IsUncShareRootPath(req.path_or_aumid) ||
        PortableDeviceManager::IsPortableDevicePath(req.path_or_aumid) ||
        !IsDriveOrShareRootPath(req.path_or_aumid)) {
        return DriveFastFallbackKind::None;
    }

    const wchar_t letter = os::DriveStorageUtils::TryExtractDriveLetter(req.path_or_aumid);
    if (letter == 0) {
        return DriveFastFallbackKind::Network;
    }

    const wchar_t root[4] = {letter, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    switch (dtype) {
    case DRIVE_REMOTE:
        return DriveFastFallbackKind::Network;
    case DRIVE_CDROM:
        return DriveFastFallbackKind::Optical;
    case DRIVE_RAMDISK:
        return DriveFastFallbackKind::RamDisk;
    case DRIVE_REMOVABLE: {
        const auto bl = os::DriveStorageUtils::GetDriveBitLockerStatusCached(letter);
        if (bl == os::DriveBitLockerStatus::Locked) {
            return DriveFastFallbackKind::RemovableBitLockerLocked;
        }
        if (bl == os::DriveBitLockerStatus::Unlocked) {
            return DriveFastFallbackKind::RemovableBitLockerUnlocked;
        }
        if (bl == os::DriveBitLockerStatus::Suspended) {
            return DriveFastFallbackKind::RemovableBitLockerSuspended;
        }
        return DriveFastFallbackKind::Removable;
    }
    case DRIVE_FIXED: {
        const auto bl = os::DriveStorageUtils::GetDriveBitLockerStatusCached(letter);
        if (bl == os::DriveBitLockerStatus::Locked) {
            return DriveFastFallbackKind::FixedBitLockerLocked;
        }
        if (os::DriveStorageUtils::IsSystemDriveLetter(letter)) {
            if (bl == os::DriveBitLockerStatus::Unlocked) {
                return DriveFastFallbackKind::OsBitLockerUnlocked;
            }
            if (bl == os::DriveBitLockerStatus::Suspended) {
                return DriveFastFallbackKind::OsBitLockerSuspended;
            }
            return DriveFastFallbackKind::OsFixed;
        }
        if (bl == os::DriveBitLockerStatus::Unlocked) {
            return DriveFastFallbackKind::FixedBitLockerUnlocked;
        }
        if (bl == os::DriveBitLockerStatus::Suspended) {
            return DriveFastFallbackKind::FixedBitLockerSuspended;
        }
        return DriveFastFallbackKind::Fixed;
    }
    default:
        return DriveFastFallbackKind::Fixed;
    }
}

[[nodiscard]] uint16_t ReadLeU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(p[0]) |
        (static_cast<uint16_t>(p[1]) << 8));
}

[[nodiscard]] uint32_t ReadLeU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

[[nodiscard]] std::wstring ReadBoundedAnsiZ(const uint8_t* base, size_t max_bytes) {
    if (!base || max_bytes == 0) {
        return {};
    }
    size_t len = 0;
    while (len < max_bytes && base[len] != 0) {
        ++len;
    }
    if (len == 0) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_ACP, 0, reinterpret_cast<const char*>(base), static_cast<int>(len), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_ACP, 0, reinterpret_cast<const char*>(base), static_cast<int>(len), out.data(), needed);
    return out;
}

[[nodiscard]] std::wstring ReadBoundedUtf16Z(const uint8_t* base, size_t max_bytes) {
    if (!base || max_bytes < sizeof(wchar_t)) {
        return {};
    }
    const size_t max_chars = max_bytes / sizeof(wchar_t);
    std::wstring out;
    for (size_t i = 0; i < max_chars; ++i) {
        const auto ch = static_cast<wchar_t>(ReadLeU16(base + i * sizeof(wchar_t)));
        if (ch == L'\0') {
            break;
        }
        out.push_back(ch);
    }
    return out;
}

[[nodiscard]] bool IsSafeIdListPathComponent(std::wstring_view name) noexcept {
    if (name.empty() || name == L"." || name == L"..") {
        return false;
    }
    for (wchar_t ch : name) {
        if (ch == L'\\' || ch == L'/' || ch == L'\0') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ExtractFileEntryItemName(const uint8_t* item, size_t item_cb) {
    if (!item || item_cb < 15u || (item[2] & 0x70u) != 0x30u) {
        return {};
    }

    const uint16_t ext_off = ReadLeU16(item + item_cb - 2u);
    if (ext_off >= 14u && static_cast<size_t>(ext_off) + 20u <= item_cb) {
        const uint8_t* ext = item + ext_off;
        const uint16_t ext_size = ReadLeU16(ext);
        const uint16_t ext_ver = ReadLeU16(ext + 2u);
        const uint32_t ext_sig = ReadLeU32(ext + 4u);
        if (ext_sig == 0xBEEF0004u &&
            ext_size >= 20u &&
            static_cast<size_t>(ext_off) + ext_size <= item_cb &&
            ext_size > 2u) {
            size_t name_off = 0;
            if (ext_ver == 3u) {
                name_off = 0x14u;
            } else if (ext_ver == 7u) {
                name_off = 0x26u;
            } else if (ext_ver == 8u) {
                name_off = 0x2Au;
            } else if (ext_ver == 9u) {
                name_off = 0x2Eu;
            } else if (ext_ver > 9u) {
                const uint16_t hinted = ReadLeU16(ext + 0x10u);
                name_off = (hinted >= 0x2Eu && static_cast<size_t>(hinted) + sizeof(wchar_t) <= ext_size - 2u)
                    ? static_cast<size_t>(hinted)
                    : 0x2Eu;
            }
            if (name_off != 0 && name_off + sizeof(wchar_t) <= static_cast<size_t>(ext_size) - 2u) {
                std::wstring long_name =
                    ReadBoundedUtf16Z(ext + name_off, static_cast<size_t>(ext_size) - 2u - name_off);
                if (IsSafeIdListPathComponent(long_name)) {
                    return long_name;
                }
            }
        }
    }

    const size_t primary_end = (ext_off >= 14u && ext_off < item_cb) ? static_cast<size_t>(ext_off) : item_cb;
    const size_t primary_max = primary_end - 14u;
    const bool is_unicode_entry = (item[2] & 0x04u) != 0;
    std::wstring primary = is_unicode_entry
        ? ReadBoundedUtf16Z(item + 14u, primary_max)
        : ReadBoundedAnsiZ(item + 14u, primary_max);
    return IsSafeIdListPathComponent(primary) ? primary : std::wstring{};
}

[[nodiscard]] bool AppendFileEntryItemsFromOffset(
    const uint8_t* idlist_base,
    size_t idlist_size,
    size_t start_off,
    std::wstring& path) {
    if (!idlist_base || start_off >= idlist_size) {
        return false;
    }

    constexpr size_t kMaxIdListDepth = 64u;
    size_t off = start_off;
    size_t count = 0;
    while (off + 2u <= idlist_size && count < kMaxIdListDepth) {
        const uint16_t item_cb = ReadLeU16(idlist_base + off);
        if (item_cb == 0) {
            return count > 0;
        }
        if (item_cb < 15u || off + item_cb > idlist_size) {
            return false;
        }
        if ((idlist_base[off + 2u] & 0x70u) != 0x30u) {
            return false;
        }
        const std::wstring seg = ExtractFileEntryItemName(idlist_base + off, item_cb);
        if (seg.empty()) {
            return false;
        }
        if (!path.empty() && path.back() != L'\\') {
            path.push_back(L'\\');
        }
        path += seg;
        off += item_cb;
        ++count;
    }
    return false;
}

[[nodiscard]] std::wstring TryExtractPathFromLinkTargetIdList(
    const uint8_t* idlist_base,
    size_t idlist_size) {
    if (!idlist_base || idlist_size < 0x16u) {
        return {};
    }

    const uint16_t item0_cb = ReadLeU16(idlist_base);
    if (item0_cb < 0x14u || static_cast<size_t>(item0_cb) + 2u > idlist_size) {
        return {};
    }
    if ((idlist_base[2] & 0x70u) != 0x10u) {
        return {};
    }
    const size_t next_off = item0_cb;
    if (ReadLeU16(idlist_base + next_off) == 0) {
        return {};
    }

    GUID root_guid{};
    std::memcpy(&root_guid, idlist_base + 4u, sizeof(GUID));
    wchar_t guid_str[64]{};
    if (::StringFromGUID2(root_guid, guid_str, static_cast<int>(std::size(guid_str))) <= 0) {
        return {};
    }
    const std::wstring root_clsid = std::wstring(L"::") + guid_str;

    // 1. This PC -> Drive Volume (0x2x) -> FileEntry (0x3x)*
    if (EqualsIgnoreCaseW(root_clsid, kClsidThisPc)) {
        const uint16_t item1_cb = ReadLeU16(idlist_base + next_off);
        if (item1_cb < 6u || next_off + item1_cb > idlist_size) {
            return {};
        }
        if ((idlist_base[next_off + 2u] & 0x70u) != 0x20u) {
            return {};
        }
        const std::wstring drive = ReadBoundedAnsiZ(idlist_base + next_off + 3u, item1_cb - 3u);
        if (drive.size() < 2u ||
            !((drive[0] >= L'A' && drive[0] <= L'Z') || (drive[0] >= L'a' && drive[0] <= L'z')) ||
            drive[1] != L':' ||
            (drive.size() > 2u && (drive.size() != 3u || drive[2] != L'\\'))) {
            return {};
        }
        std::wstring full_path;
        full_path.push_back(drive[0]);
        full_path.append(L":\\");
        const size_t after_drive = next_off + item1_cb;
        if (after_drive + 2u <= idlist_size && ReadLeU16(idlist_base + after_drive) == 0) {
            return full_path;
        }
        return AppendFileEntryItemsFromOffset(idlist_base, idlist_size, after_drive, full_path)
            ? full_path
            : std::wstring{};
    }

    // 2. User Files (%USERPROFILE%) -> FileEntry (0x3x)*
    if (EqualsIgnoreCaseW(root_clsid, kClsidUserFiles)) {
        PWSTR kf_ptr = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Profile, KF_FLAG_DONT_VERIFY, nullptr, &kf_ptr)) &&
            kf_ptr != nullptr) {
            std::wstring full_path(kf_ptr);
            ::CoTaskMemFree(kf_ptr);
            if (!full_path.empty() &&
                AppendFileEntryItemsFromOffset(idlist_base, idlist_size, next_off, full_path)) {
                return full_path;
            }
        }
        return {};
    }

    // 3. Network Root -> Network Server/Share (0x4x / 0xC3) -> FileEntry (0x3x)*
    // Preserves remote UNC detection for IDList-only network shortcuts without probing the network.
    constexpr std::wstring_view kClsidLegacyNetwork = L"::{208D2C60-3AEA-1069-A2D7-08002B30309D}";
    if (EqualsIgnoreCaseW(root_clsid, kClsidNetwork) ||
        EqualsIgnoreCaseW(root_clsid, kClsidLegacyNetwork)) {
        std::wstring unc_path;
        size_t off = next_off;
        size_t steps = 0;
        while (off + 2u <= idlist_size && steps < 16u) {
            const uint16_t cb = ReadLeU16(idlist_base + off);
            if (cb == 0) {
                return unc_path;
            }
            if (cb < 4u || off + cb > idlist_size) {
                return {};
            }
            const uint8_t type = idlist_base[off + 2u];
            if ((type & 0x70u) == 0x40u || type == 0xC3u) {
                if (cb > 5u) {
                    const std::wstring loc = ReadBoundedAnsiZ(idlist_base + off + 5u, cb - 5u);
                    if (loc.starts_with(L"\\\\")) {
                        unc_path = loc;
                    }
                }
                off += cb;
                ++steps;
                continue;
            }
            if ((type & 0x70u) == 0x30u && !unc_path.empty()) {
                (void)AppendFileEntryItemsFromOffset(idlist_base, idlist_size, off, unc_path);
                return unc_path;
            }
            break;
        }
        return unc_path;
    }

    return {};
}

[[nodiscard]] std::wstring DecodeTextBytesAuto(std::span<const uint8_t> raw) {
    if (raw.empty()) {
        return {};
    }
    // UTF-16LE BOM
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        const size_t char_count = (raw.size() - 2) / sizeof(wchar_t);
        std::wstring out;
        out.reserve(char_count);
        for (size_t i = 0; i < char_count; ++i) {
            const auto ch = static_cast<wchar_t>(ReadLeU16(raw.data() + 2 + i * 2));
            if (ch == L'\0') {
                break;
            }
            out.push_back(ch);
        }
        return out;
    }

    size_t offset = 0;
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        offset = 3;
    }
    size_t byte_len = 0;
    while (offset + byte_len < raw.size() && raw[offset + byte_len] != 0) {
        ++byte_len;
    }
    if (byte_len == 0) {
        return {};
    }

    const char* src = reinterpret_cast<const char*>(raw.data() + offset);
    int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, src, static_cast<int>(byte_len), nullptr, 0);
    UINT code_page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        code_page = CP_ACP;
        flags = 0;
        needed = ::MultiByteToWideChar(CP_ACP, 0, src, static_cast<int>(byte_len), nullptr, 0);
    }
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(code_page, flags, src, static_cast<int>(byte_len), out.data(), needed);
    return out;
}

[[nodiscard]] bool ReadLocalFileBounded(
    std::wstring_view file_path,
    size_t max_bytes,
    std::vector<uint8_t>& out_bytes,
    bool allow_remote_source = false) {
    out_bytes.clear();
    if (file_path.empty() || max_bytes == 0) {
        return false;
    }

    if (!allow_remote_source &&
        IconExtractionPipeline::AnalyzePathRemoteCharacteristics(file_path).is_remote) {
        return false;
    }

    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(file_path);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    // Never read file streams of unhydrated OneDrive/iCloud placeholders
    if (IconExtractionPipeline::IsCloudPlaceholderAttributes(fad.dwFileAttributes)) {
        return false;
    }

    HANDLE h_file = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    const uint64_t total_size =
        (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    const size_t to_read = static_cast<size_t>((std::min)(total_size, static_cast<uint64_t>(max_bytes)));
    out_bytes.resize(to_read);

    DWORD bytes_read = 0;
    const BOOL ok = (to_read == 0) ? TRUE
                                   : ::ReadFile(
                                         h_file,
                                         out_bytes.data(),
                                         static_cast<DWORD>(to_read),
                                         &bytes_read,
                                         nullptr);
    ::CloseHandle(h_file);
    if (!ok) {
        out_bytes.clear();
        return false;
    }
    out_bytes.resize(bytes_read);
    return true;
}

[[nodiscard]] bool IsIpLiteralHost(std::wstring_view host) noexcept {
    if (host.empty()) {
        return false;
    }
    if (host.find(L':') != std::wstring_view::npos ||
        EndsWithIgnoreCaseW(host, L".ipv6-literal.net")) {
        return true;
    }
    if (StartsWithIgnoreCaseW(host, L"0x")) {
        for (size_t i = 2; i < host.size(); ++i) {
            const wchar_t c = host[i];
            const bool hex = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') ||
                             (c >= L'A' && c <= L'F') || c == L'.';
            if (!hex) {
                return false;
            }
        }
        return host.size() > 2;
    }
    bool has_digit = false;
    for (wchar_t c : host) {
        if (c >= L'0' && c <= L'9') {
            has_digit = true;
        } else if (c != L'.') {
            return false;
        }
    }
    return has_digit;
}

[[nodiscard]] std::wstring CleanNormalizedHostToken(std::wstring_view raw_host) {
    std::wstring host = ToLowerWide(TrimWideView(raw_host));
    if (host.empty()) {
        return {};
    }
    // Unwrap IPv6 bracket "[fe80::1]:445"
    if (host.front() == L'[') {
        const size_t close = host.find(L']');
        if (close != std::wstring::npos && close > 1) {
            host = host.substr(1, close - 1);
            return host;
        }
    }
    // Strip WebDAV "@ssl@443" or "@8080" suffix
    if (const size_t at_pos = host.find(L'@'); at_pos != std::wstring::npos) {
        host.erase(at_pos);
    }
    // Strip ":port" when single colon (not IPv6)
    const size_t first_colon = host.find(L':');
    if (first_colon != std::wstring::npos && host.find(L':', first_colon + 1) == std::wstring::npos) {
        host.erase(first_colon);
    }
    while (!host.empty() && host.back() == L'.') {
        host.pop_back();
    }
    return host;
}

// Queries NT Object Manager symlink for a mapped network drive (e.g. "Z:") with zero network I/O.
[[nodiscard]] std::wstring QueryMappedDriveRemoteHostLocal(wchar_t drive_letter) {
    wchar_t dos_dev[3] = {drive_letter, L':', L'\0'};
    wchar_t target_buf[1024]{};
    const DWORD len = ::QueryDosDeviceW(dos_dev, target_buf, static_cast<DWORD>(std::size(target_buf)));
    if (len == 0) {
        return {};
    }
    // Format examples:
    // "\Device\LanmanRedirector\;Z:0000000000012345\ServerA\Share"
    // "\Device\Mup\ServerA\Share"
    const std::wstring_view sv(target_buf);
    constexpr std::wstring_view kLanman = L"\\Device\\LanmanRedirector\\";
    if (StartsWithIgnoreCaseW(sv, kLanman)) {
        std::wstring_view rest = sv.substr(kLanman.size());
        if (!rest.empty() && rest.front() == L';') {
            const size_t next_slash = rest.find(L'\\');
            if (next_slash == std::wstring_view::npos) {
                return {};
            }
            rest.remove_prefix(next_slash + 1);
        }
        const size_t host_end = rest.find(L'\\');
        return CleanNormalizedHostToken(rest.substr(0, host_end));
    }
    constexpr std::wstring_view kMup = L"\\Device\\Mup\\";
    if (StartsWithIgnoreCaseW(sv, kMup)) {
        std::wstring_view rest = sv.substr(kMup.size());
        const size_t host_end = rest.find(L'\\');
        return CleanNormalizedHostToken(rest.substr(0, host_end));
    }
    return {};
}

} // namespace

IconExtractionPipeline::IconExtractionPipeline() = default;

IconExtractionPipeline::~IconExtractionPipeline() {
    Shutdown();
}

bool IconExtractionPipeline::Initialize(
    core::TextureResourcePool* texture_pool,
    core::ThreadPool* thread_pool,
    core::ThemeManager* theme_manager,
    core::EventBus* event_bus) {
    if (texture_pool == nullptr) {
        return false;
    }

    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
    }
    async_lifetime_ = std::make_shared<AsyncLifetime>();

    texture_pool_ = texture_pool;
    thread_pool_ = thread_pool;
    theme_manager_ = theme_manager;
    event_bus_ = event_bus;

    {
        std::lock_guard lock(in_flight_mutex_);
        in_flight_callbacks_.clear();
        failed_keys_.clear();
    }
    {
        std::lock_guard lock(completed_uploads_mutex_);
        completed_uploads_.clear();
        upload_drain_scheduled_.store(false, std::memory_order_release);
    }
    {
        std::lock_guard lock(ext_keys_mutex_);
        ext_cached_keys_.clear();
    }
    {
        std::lock_guard lock(path_keys_mutex_);
        path_cached_keys_.clear();
        path_last_folder_stamp_.clear();
        path_fresh_folder_stamp_.clear();
        path_force_fresh_.clear();
    }

    device_recovered_sub_.Reset();
    assoc_changed_sub_.Reset();
    theme_changed_sub_.Reset();
    StopShellNotifyWatcher();
    if (theme_manager_ != nullptr) {
        g_prefer_light_uwp_logos.store(
            !theme_manager_->GetResolvedTheme().is_dark_mode,
            std::memory_order_release);
    }
    if (event_bus_ != nullptr) {
        device_recovered_sub_ = event_bus_->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent&) {
                this->ClearCache();
            });
        assoc_changed_sub_ = event_bus_->SubscribeScoped<events::FileAssociationChangedEvent>(
            [this](const events::FileAssociationChangedEvent& ev) {
                this->InvalidateExtensionIcons(ev.extensionLower);
            });
        theme_changed_sub_ = event_bus_->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [](const events::ThemeAndMaterialChangedEvent& ev) {
                g_prefer_light_uwp_logos.store(!ev.isDarkMode, std::memory_order_release);
            });
        namespace_changed_sub_ = event_bus_->SubscribeScoped<events::ShellThisPcNamespaceChangedEvent>(
            [this](const events::ShellThisPcNamespaceChangedEvent& ev) {
                if (ev.changed_clsids.empty()) {
                    return;
                }
                std::vector<std::wstring> icon_paths;
                icon_paths.reserve(ev.changed_clsids.size());
                for (const auto& clsid : ev.changed_clsids) {
                    std::wstring req_path = ThisPcNamespaceManager::BuildIconRequestPath(clsid);
                    if (!req_path.empty()) {
                        icon_paths.push_back(std::move(req_path));
                    }
                }
                if (!icon_paths.empty()) {
                    this->InvalidatePaths(icon_paths);
                    if (event_bus_ != nullptr) {
                        event_bus_->Publish(events::ShellItemIconChangedEvent{std::move(icon_paths)});
                    }
                }
            });
        StartShellNotifyWatcherIfNeeded();
    }

    generation_token_.fetch_add(1, std::memory_order_acq_rel);
    initialized_.store(true, std::memory_order_release);
    return true;
}

void IconExtractionPipeline::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);
    device_recovered_sub_.Reset();
    assoc_changed_sub_.Reset();
    theme_changed_sub_.Reset();
    namespace_changed_sub_.Reset();
    StopShellNotifyWatcher();
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
    }
    generation_token_.fetch_add(1, std::memory_order_acq_rel);
    StopSlowIoWorkers();
    {
        std::lock_guard lock(in_flight_mutex_);
        in_flight_callbacks_.clear();
        failed_keys_.clear();
    }
    {
        std::lock_guard lock(completed_uploads_mutex_);
        completed_uploads_.clear();
        upload_drain_scheduled_.store(false, std::memory_order_release);
    }
    {
        std::lock_guard lock(ext_keys_mutex_);
        ext_cached_keys_.clear();
    }
    {
        std::lock_guard lock(path_keys_mutex_);
        path_cached_keys_.clear();
        path_last_folder_stamp_.clear();
        path_fresh_folder_stamp_.clear();
        path_force_fresh_.clear();
    }
}

void IconExtractionPipeline::ClearCache() noexcept {
    {
        std::lock_guard lock(in_flight_mutex_);
        failed_keys_.clear();
    }
    {
        std::lock_guard lock(completed_uploads_mutex_);
        completed_uploads_.clear();
    }
    {
        std::lock_guard lock(ext_keys_mutex_);
        ext_cached_keys_.clear();
    }
    {
        std::lock_guard lock(path_keys_mutex_);
        path_cached_keys_.clear();
        path_last_folder_stamp_.clear();
        path_fresh_folder_stamp_.clear();
        path_force_fresh_.clear();
    }
}

void IconExtractionPipeline::PruneEvictedMetadata() noexcept {
    {
        std::lock_guard lock(in_flight_mutex_);
        failed_keys_.clear();
    }

    core::TextureResourcePool* pool = texture_pool_;
    if (pool == nullptr) {
        return;
    }

    {
        std::lock_guard lock(ext_keys_mutex_);
        for (auto it = ext_cached_keys_.begin(); it != ext_cached_keys_.end();) {
            auto& keys = it->second;
            std::erase_if(keys, [pool](uint64_t k) {
                return pool->FindTexture(k) == nullptr;
            });
            if (keys.empty()) {
                it = ext_cached_keys_.erase(it);
            } else {
                ++it;
            }
        }
    }

    {
        std::lock_guard lock(path_keys_mutex_);
        for (auto it = path_cached_keys_.begin(); it != path_cached_keys_.end();) {
            auto& keys = it->second;
            std::erase_if(keys, [pool](uint64_t k) {
                return pool->FindTexture(k) == nullptr;
            });
            if (keys.empty()) {
                it = path_cached_keys_.erase(it);
            } else {
                ++it;
            }
        }
        std::erase_if(path_last_folder_stamp_, [this](const auto& kv) {
            return path_cached_keys_.find(kv.first) == path_cached_keys_.end();
        });
        std::erase_if(path_fresh_folder_stamp_, [this](const auto& kv) {
            return path_cached_keys_.find(kv.first) == path_cached_keys_.end();
        });
    }
}

void IconExtractionPipeline::RecordExtensionCachedKey(
    std::wstring_view ext_view,
    uint64_t key_hash) noexcept {
    if (ext_view.empty() || key_hash == 0) {
        return;
    }
    try {
        const std::wstring ext_lower = NormalizeLowerExtWithDot(ext_view);
        if (ext_lower.empty()) {
            return;
        }
        std::lock_guard lock(ext_keys_mutex_);
        auto it = ext_cached_keys_.find(ext_lower);
        if (it == ext_cached_keys_.end()) {
            if (ext_cached_keys_.size() >= kMaxTrackedExtensions) {
                ext_cached_keys_.erase(ext_cached_keys_.begin());
            }
            it = ext_cached_keys_.emplace(ext_lower, std::vector<uint64_t>{}).first;
        }
        auto& keys = it->second;
        if (std::find(keys.begin(), keys.end(), key_hash) != keys.end()) {
            return;
        }
        if (keys.size() >= kMaxKeysPerExtension) {
            keys.erase(keys.begin());
        }
        keys.push_back(key_hash);
    } catch (...) {
    }
}

void IconExtractionPipeline::InvalidateExtensionIcons(std::wstring_view ext_with_dot) noexcept {
    try {
        const std::wstring ext_lower = NormalizeLowerExtWithDot(ext_with_dot);
        if (ext_lower.empty()) {
            return;
        }

        std::vector<uint64_t> recorded_keys;
        {
            std::lock_guard lock(ext_keys_mutex_);
            if (auto it = ext_cached_keys_.find(ext_lower); it != ext_cached_keys_.end()) {
                recorded_keys = std::move(it->second);
                ext_cached_keys_.erase(it);
            }
        }

        if (texture_pool_ != nullptr) {
            for (uint64_t k : recorded_keys) {
                texture_pool_->InvalidateKey(k);
            }

            IconExtractionRequest probe{};
            probe.path_or_aumid = L"item" + ext_lower;
            probe.item_kind = ShellItemKind::File;
            probe.file_attributes = FILE_ATTRIBUTE_NORMAL;

            static constexpr uint32_t kCommonSizes[] = {
                16u, 18u, 20u, 23u, 24u, 27u, 30u, 32u, 34u, 36u, 40u, 43u, 45u, 48u,
                51u, 54u, 56u, 60u, 64u, 68u, 72u, 80u, 84u, 96u, 108u, 120u, 128u, 144u, 168u, 192u, 256u};
            for (uint32_t sz : kCommonSizes) {
                probe.target_size_px = sz;
                for (uint8_t ov = 0; ov < 16u; ++ov) {
                    probe.overlay_flags = static_cast<IconOverlayFlags>(ov);
                    const uint64_t type_key = ComputeSharedTypeIconKey(probe);
                    if (type_key != 0) {
                        texture_pool_->InvalidateKey(type_key);
                    }
                }
            }
        }

        {
            std::lock_guard lock(in_flight_mutex_);
            failed_keys_.clear();
        }
    } catch (...) {
    }
}

void IconExtractionPipeline::RecordPathCachedKey(
    uint64_t path_hash,
    uint64_t key_hash) noexcept {
    if (path_hash == 0 || key_hash == 0) {
        return;
    }
    try {
        std::lock_guard lock(path_keys_mutex_);
        auto it = path_cached_keys_.find(path_hash);
        if (it == path_cached_keys_.end()) {
            if (path_cached_keys_.size() >= kMaxTrackedPaths) {
                path_cached_keys_.erase(path_cached_keys_.begin());
            }
            it = path_cached_keys_.emplace(path_hash, std::vector<uint64_t>{}).first;
        }
        auto& keys = it->second;
        if (std::find(keys.begin(), keys.end(), key_hash) != keys.end()) {
            return;
        }
        if (keys.size() >= kMaxKeysPerPath) {
            keys.erase(keys.begin());
        }
        keys.push_back(key_hash);
    } catch (...) {
    }
}

void IconExtractionPipeline::InvalidatePath(std::wstring_view path) noexcept {
    if (path.empty()) {
        return;
    }
    try {
        const std::wstring clean = FileSystemUtils::StripExtendedLengthPrefix(path);
        if (clean.empty()) {
            return;
        }
        const uint64_t path_hash = HashNormalizedPathFnv1a64(clean);
        if (path_hash == 0) {
            return;
        }

        std::vector<uint64_t> keys_to_evict;
        const uint64_t inval_seq = path_invalidation_seq_.fetch_add(1, std::memory_order_acq_rel) + 1;
        {
            std::lock_guard lock(path_keys_mutex_);
            if (auto it = path_cached_keys_.find(path_hash); it != path_cached_keys_.end()) {
                keys_to_evict = std::move(it->second);
                path_cached_keys_.erase(it);
            }
            path_fresh_folder_stamp_.erase(path_hash);
            if (path_invalidated_seq_.size() >= kMaxTrackedPaths) {
                path_invalidated_seq_.clear();
            }
            path_invalidated_seq_[path_hash] = inval_seq;
            if (path_force_fresh_.size() >= kMaxTrackedPaths) {
                path_force_fresh_.clear();
            }
            path_force_fresh_.insert(path_hash);
        }

        if (texture_pool_ != nullptr) {
            for (uint64_t k : keys_to_evict) {
                texture_pool_->InvalidateKey(k);
            }
        }
        if (!keys_to_evict.empty()) {
            std::lock_guard lock(in_flight_mutex_);
            for (uint64_t k : keys_to_evict) {
                failed_keys_.erase(k);
            }
        }
    } catch (...) {
    }
}

void IconExtractionPipeline::InvalidatePaths(std::span<const std::wstring> paths) noexcept {
    for (const auto& p : paths) {
        InvalidatePath(p);
    }
}

void IconExtractionPipeline::StartShellNotifyWatcherIfNeeded() {
    if (shell_notify_thread_.joinable()) {
        return;
    }
    shell_notify_stop_.store(false, std::memory_order_release);
    if (shell_notify_stop_event_ == nullptr) {
        shell_notify_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    } else {
        ::ResetEvent(shell_notify_stop_event_);
    }
    if (shell_notify_stop_event_ == nullptr) {
        return;
    }
    shell_notify_thread_ = std::thread([this]() {
        ShellNotifyWatcherLoop();
    });
}

void IconExtractionPipeline::StopShellNotifyWatcher() noexcept {
    shell_notify_stop_.store(true, std::memory_order_release);
    if (shell_notify_stop_event_ != nullptr) {
        ::SetEvent(shell_notify_stop_event_);
    }
    if (shell_notify_thread_.joinable()) {
        try {
            shell_notify_thread_.join();
        } catch (...) {
        }
    }
    if (shell_notify_stop_event_ != nullptr) {
        ::CloseHandle(shell_notify_stop_event_);
        shell_notify_stop_event_ = nullptr;
    }
}

void IconExtractionPipeline::ShellNotifyWatcherLoop() {
    const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool com_inited = SUCCEEDED(com_hr);

    constexpr UINT kMsgShellChange = WM_APP + 0x53;
    constexpr UINT_PTR kTimerDebounce = 1;
    constexpr UINT_PTR kTimerNamespaceDebounce = 2;
    constexpr wchar_t kWatcherClassName[] = L"LiteShellIconNotifyWnd";

    struct WatcherCtx {
        IconExtractionPipeline* pipeline = nullptr;
        std::shared_ptr<AsyncLifetime> lifetime;
        bool timer_armed = false;
        bool namespace_timer_armed = false;
        bool namespace_debounce_fired = false;
        bool global_update = false;
        DWORD drive_arrival_mask = 0;
        DWORD drive_removal_mask = 0;
        bool drive_media_change = false;
        std::vector<std::wstring> pending_paths;
        std::unordered_set<uint64_t> pending_hashes;
    } wctx{this, async_lifetime_, false, false, false, false, 0, 0, false, {}, {}};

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
                auto add_path = [ctx](std::wstring p) {
                    if (p.empty() || ctx->pending_paths.size() >= 64u) {
                        return;
                    }
                    const uint64_t h = HashNormalizedPathFnv1a64(p);
                    if (h != 0 && ctx->pending_hashes.insert(h).second) {
                        ctx->pending_paths.push_back(std::move(p));
                    }
                };

                if ((event_id & SHCNE_UPDATEIMAGE) != 0) {
                    ctx->global_update = true;
                } else if ((event_id & (SHCNE_RENAMEFOLDER | SHCNE_RENAMEITEM)) != 0 &&
                           ppidl != nullptr && ppidl[0] != nullptr && ppidl[1] != nullptr) {
                    wchar_t old_buf[1024]{};
                    wchar_t new_buf[1024]{};
                    if (::SHGetPathFromIDListEx(ppidl[0], old_buf, 1024, GPFIDL_DEFAULT) != FALSE &&
                        ::SHGetPathFromIDListEx(ppidl[1], new_buf, 1024, GPFIDL_DEFAULT) != FALSE &&
                        old_buf[0] != L'\0' && new_buf[0] != L'\0') {
                        std::wstring old_path(old_buf);
                        std::wstring new_path(new_buf);
                        const bool is_folder_event = (event_id & SHCNE_RENAMEFOLDER) != 0;
                        bool resolved_is_dir = is_folder_event;
                        bool should_emit = true;
                        auto is_local_non_remote = [](const std::wstring& p) noexcept -> bool {
                            if (p.starts_with(L"\\\\") || p.size() < 3 ||
                                std::iswalpha(p[0]) == 0 || p[1] != L':') {
                                return false;
                            }
                            const wchar_t root[4] = {
                                static_cast<wchar_t>(::towupper(p[0])), L':', L'\\', L'\0'};
                            return ::GetDriveTypeW(root) != DRIVE_REMOTE;
                        };
                        // Discard stale delayed SHCNE_RENAME* notifications (e.g., arriving after a rapid Ctrl+Z undo)
                        // for local non-remote drives without touching remote/UNC shares.
                        if (is_local_non_remote(new_path)) {
                            const DWORD new_attrs = ::GetFileAttributesW(
                                FileSystemUtils::ToExtendedLengthPath(new_path).c_str());
                            if (new_attrs == INVALID_FILE_ATTRIBUTES ||
                                (is_folder_event && (new_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)) {
                                should_emit = false;
                            } else {
                                resolved_is_dir = (new_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                                const bool case_only_rename =
                                    (::CompareStringOrdinal(
                                         old_path.c_str(), static_cast<int>(old_path.size()),
                                         new_path.c_str(), static_cast<int>(new_path.size()),
                                         TRUE) == CSTR_EQUAL);
                                if (!case_only_rename && is_local_non_remote(old_path)) {
                                    const DWORD old_attrs = ::GetFileAttributesW(
                                        FileSystemUtils::ToExtendedLengthPath(old_path).c_str());
                                    if (old_attrs != INVALID_FILE_ATTRIBUTES) {
                                        should_emit = false;
                                    }
                                }
                            }
                        }
                        if (should_emit &&
                            ctx->pipeline != nullptr &&
                            !ctx->pipeline->shell_notify_stop_.load(std::memory_order_acquire) &&
                            ctx->pipeline->event_bus_ != nullptr) {
                            events::ShellPathsRenamedOrMovedEvent ev{};
                            ev.pairs.push_back(events::ShellPathMovedPair{
                                old_path,
                                new_path,
                                resolved_is_dir});
                            ctx->pipeline->event_bus_->PostToMainThread(std::move(ev));
                        }
                        add_path(std::move(old_path));
                        add_path(std::move(new_path));
                    }
                } else if (ppidl != nullptr && ppidl[0] != nullptr) {
                    wchar_t path_buf[MAX_PATH]{};
                    if (::SHGetPathFromIDListEx(ppidl[0], path_buf, MAX_PATH, GPFIDL_DEFAULT) != FALSE &&
                        path_buf[0] != L'\0') {
                        std::wstring changed_path(path_buf);
                        if ((event_id & (SHCNE_DRIVEADD | SHCNE_DRIVEREMOVED |
                                         SHCNE_MEDIAINSERTED | SHCNE_MEDIAREMOVED)) != 0) {
                            const wchar_t letter = os::DriveStorageUtils::TryExtractDriveLetter(changed_path);
                            if (letter >= L'A' && letter <= L'Z') {
                                const DWORD bit = (1u << (letter - L'A'));
                                if ((event_id & (SHCNE_DRIVEADD | SHCNE_MEDIAINSERTED)) != 0) {
                                    ctx->drive_arrival_mask |= bit;
                                }
                                if ((event_id & (SHCNE_DRIVEREMOVED | SHCNE_MEDIAREMOVED)) != 0) {
                                    ctx->drive_removal_mask |= bit;
                                }
                                if ((event_id & (SHCNE_MEDIAINSERTED | SHCNE_MEDIAREMOVED)) != 0) {
                                    ctx->drive_media_change = true;
                                }
                                add_path(std::wstring{letter, L':', L'\\'});
                            }
                        } else if (EndsWithIgnoreCaseW(changed_path, L"\\desktop.ini")) {
                            const size_t sep = changed_path.find_last_of(L"\\/");
                            if (sep != std::wstring::npos && sep > 0) {
                                add_path(changed_path.substr(0, sep));
                            }
                        } else {
                            add_path(std::move(changed_path));
                        }
                    }
                }
                ::SHChangeNotification_Unlock(lock);
            }

            if ((ctx->global_update || !ctx->pending_paths.empty() ||
                 ctx->drive_arrival_mask != 0 || ctx->drive_removal_mask != 0) &&
                !ctx->timer_armed) {
                ctx->timer_armed = true;
                ::SetTimer(hwnd, kTimerDebounce, 80, nullptr);
            }
            return 0;
        }
        if (msg == WM_TIMER && wp == kTimerNamespaceDebounce && ctx != nullptr) {
            ::KillTimer(hwnd, kTimerNamespaceDebounce);
            ctx->namespace_timer_armed = false;
            ctx->namespace_debounce_fired = true;
            return 0;
        }
        if (msg == WM_TIMER && wp == kTimerDebounce && ctx != nullptr) {
            ::KillTimer(hwnd, kTimerDebounce);
            ctx->timer_armed = false;
            const bool is_global = ctx->global_update;
            const DWORD arrival_mask = ctx->drive_arrival_mask;
            const DWORD removal_mask = ctx->drive_removal_mask;
            const bool is_media = ctx->drive_media_change;
            std::vector<std::wstring> batch = std::move(ctx->pending_paths);
            ctx->global_update = false;
            ctx->drive_arrival_mask = 0;
            ctx->drive_removal_mask = 0;
            ctx->drive_media_change = false;
            ctx->pending_paths.clear();
            ctx->pending_hashes.clear();

            if (ctx->pipeline != nullptr &&
                !ctx->pipeline->shell_notify_stop_.load(std::memory_order_acquire) &&
                ctx->pipeline->event_bus_ != nullptr &&
                (is_global || !batch.empty() || arrival_mask != 0 || removal_mask != 0)) {
                IconExtractionPipeline* pipe = ctx->pipeline;
                auto lifetime = ctx->lifetime;
                pipe->event_bus_->PostCallbackToMainThread(
                    [pipe, lifetime, is_global, arrival_mask, removal_mask, is_media,
                     paths = std::move(batch)]() mutable {
                        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                            !pipe->initialized_.load(std::memory_order_acquire)) {
                            return;
                        }
                        const DWORD touched_drives = arrival_mask | removal_mask;
                        if (touched_drives != 0) {
                            for (int i = 0; i < 26; ++i) {
                                if ((touched_drives & (1u << i)) != 0) {
                                    os::DriveStorageUtils::InvalidateCachedDriveInfo(
                                        static_cast<wchar_t>(L'A' + i));
                                }
                            }
                        }
                        if (is_global) {
                            pipe->global_invalidation_seq_.store(
                                pipe->path_invalidation_seq_.fetch_add(1, std::memory_order_acq_rel) + 1,
                                std::memory_order_release);
                            std::vector<uint64_t> all_keys;
                            {
                                std::lock_guard lock(pipe->path_keys_mutex_);
                                for (auto& [ph, ks] : pipe->path_cached_keys_) {
                                    (void)ph;
                                    all_keys.insert(all_keys.end(), ks.begin(), ks.end());
                                }
                                pipe->path_cached_keys_.clear();
                                pipe->path_fresh_folder_stamp_.clear();
                            }
                            if (pipe->texture_pool_ != nullptr) {
                                for (uint64_t k : all_keys) {
                                    pipe->texture_pool_->InvalidateKey(k);
                                }
                            }
                            {
                                std::lock_guard lock(pipe->in_flight_mutex_);
                                pipe->failed_keys_.clear();
                            }
                            if (pipe->event_bus_ != nullptr) {
                                pipe->event_bus_->Publish(events::ShellItemIconChangedEvent{});
                            }
                        } else if (!paths.empty()) {
                            pipe->InvalidatePaths(paths);
                            if (pipe->event_bus_ != nullptr) {
                                pipe->event_bus_->Publish(events::ShellItemIconChangedEvent{std::move(paths)});
                            }
                        }
                        if (touched_drives != 0 && pipe->event_bus_ != nullptr) {
                            pipe->event_bus_->Publish(events::ShellDriveTopologyChangedEvent{
                                arrival_mask, removal_mask, is_media});
                        }
                    });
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

    PIDLIST_ABSOLUTE root_pidl = nullptr;
    ULONG notify_id = 0;
    if (msg_hwnd != nullptr) {
        (void)::SHGetSpecialFolderLocation(nullptr, CSIDL_DESKTOP, &root_pidl);
        SHChangeNotifyEntry entry{};
        entry.pidl = root_pidl;
        entry.fRecursive = TRUE;
        notify_id = ::SHChangeNotifyRegister(
            msg_hwnd,
            SHCNRF_ShellLevel | SHCNRF_NewDelivery,
            SHCNE_UPDATEITEM | SHCNE_UPDATEDIR | SHCNE_ATTRIBUTES | SHCNE_UPDATEIMAGE |
                SHCNE_RENAMEFOLDER | SHCNE_RENAMEITEM |
                SHCNE_DRIVEADD | SHCNE_DRIVEREMOVED | SHCNE_MEDIAINSERTED | SHCNE_MEDIAREMOVED,
            kMsgShellChange,
            1,
            &entry);
    }

    // Zero-polling event-driven watch for standard Windows drive custom icon/label registry keys
    // (e.g. virtual drives like Google Drive / Dokan / WinFsp writing DefaultIcon shortly after mount)
    // and MyComputer\NameSpace virtual entries (e.g. Baidu Netdisk / folder-backed virtual drives).
    enum class RegWatchKind : uint8_t {
        DriveIcon = 0,
        ThisPcNamespace = 1,
    };

    struct RegKeyWatch {
        RegWatchKind kind = RegWatchKind::DriveIcon;
        HKEY root = nullptr;
        std::vector<std::wstring> chain; // Most specific (index 0) -> coarsest safe ancestor
        HKEY key = nullptr;
        size_t active_depth = 0;
        HANDLE event = nullptr;
        bool armed = false;
        std::wstring tag; // Canonical CLSID for dynamic per-CLSID watches
    };

    std::vector<RegKeyWatch> drive_reg_watches;
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::DriveIcon,
        HKEY_CURRENT_USER,
        {
            L"Software\\Classes\\Applications\\Explorer.exe\\Drives",
            L"Software\\Classes\\Applications\\Explorer.exe",
            L"Software\\Classes\\Applications",
            L"Software\\Classes",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::DriveIcon,
        HKEY_LOCAL_MACHINE,
        {
            L"SOFTWARE\\Classes\\Applications\\Explorer.exe\\Drives",
            L"SOFTWARE\\Classes\\Applications\\Explorer.exe",
            L"SOFTWARE\\Classes\\Applications",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::DriveIcon,
        HKEY_CURRENT_USER,
        {
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::DriveIcon,
        HKEY_LOCAL_MACHINE,
        {
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons",
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});

    // Static watches for MyComputer\NameSpace and HideMyComputerIcons (HKCU/HKLM).
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::ThisPcNamespace,
        HKEY_CURRENT_USER,
        {
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::ThisPcNamespace,
        HKEY_LOCAL_MACHINE,
        {
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer\\NameSpace",
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\MyComputer",
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});
    drive_reg_watches.push_back(RegKeyWatch{
        RegWatchKind::ThisPcNamespace,
        HKEY_CURRENT_USER,
        {
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideMyComputerIcons",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer",
        },
        nullptr, 0, ::CreateEventW(nullptr, FALSE, FALSE, nullptr), false, {}});

    auto arm_drive_reg_watch = [](RegKeyWatch& w) noexcept {
        if (w.event == nullptr) {
            return;
        }
        // Always try upgrading to the most specific existing key in the chain.
        if (w.key != nullptr && w.active_depth > 0) {
            for (size_t i = 0; i < w.active_depth; ++i) {
                HKEY tighter = nullptr;
                if (::RegOpenKeyExW(w.root, w.chain[i].c_str(), 0, KEY_NOTIFY | KEY_READ, &tighter) == ERROR_SUCCESS) {
                    ::RegCloseKey(w.key);
                    w.key = tighter;
                    w.active_depth = i;
                    w.armed = false;
                    break;
                }
            }
        }
        if (w.key == nullptr) {
            for (size_t i = 0; i < w.chain.size(); ++i) {
                HKEY opened = nullptr;
                if (::RegOpenKeyExW(w.root, w.chain[i].c_str(), 0, KEY_NOTIFY | KEY_READ, &opened) == ERROR_SUCCESS) {
                    w.key = opened;
                    w.active_depth = i;
                    w.armed = false;
                    break;
                }
            }
        }
        if (w.key == nullptr) {
            w.armed = false;
            return;
        }
        const bool is_target_key = (w.active_depth == 0);
        const DWORD filter = is_target_key
            ? (REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET)
            : REG_NOTIFY_CHANGE_NAME;
        const BOOL watch_subtree = is_target_key ? TRUE : FALSE;
        LONG rc = ::RegNotifyChangeKeyValue(w.key, watch_subtree, filter, w.event, TRUE);
        if (rc == ERROR_KEY_DELETED) {
            ::RegCloseKey(w.key);
            w.key = nullptr;
            w.armed = false;
            for (size_t i = 0; i < w.chain.size(); ++i) {
                HKEY opened = nullptr;
                if (::RegOpenKeyExW(w.root, w.chain[i].c_str(), 0, KEY_NOTIFY | KEY_READ, &opened) == ERROR_SUCCESS) {
                    w.key = opened;
                    w.active_depth = i;
                    const bool is_tgt = (w.active_depth == 0);
                    rc = ::RegNotifyChangeKeyValue(
                        w.key,
                        is_tgt ? TRUE : FALSE,
                        is_tgt ? (REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET) : REG_NOTIFY_CHANGE_NAME,
                        w.event,
                        TRUE);
                    break;
                }
            }
        }
        w.armed = (w.key != nullptr && rc == ERROR_SUCCESS);
    };

    // Dynamic per-CLSID watches (up to 8 active MyComputer\NameSpace entries) to detect
    // live DefaultIcon / LocalizedString / InfoTip / TargetFolderPath edits with zero noise.
    constexpr size_t kMaxDynamicNamespaceClsidWatches = 8u;
    std::vector<RegKeyWatch> ns_clsid_watches;

    auto close_reg_watch = [](RegKeyWatch& w) noexcept {
        if (w.key != nullptr) {
            ::RegCloseKey(w.key);
            w.key = nullptr;
        }
        if (w.event != nullptr) {
            ::CloseHandle(w.event);
            w.event = nullptr;
        }
        w.armed = false;
    };

    auto sync_ns_clsid_watches = [&]() {
        const auto entries = ThisPcNamespaceManager::GetCachedEntries();
        std::vector<std::wstring> desired_clsids;
        desired_clsids.reserve((std::min)(entries.size(), kMaxDynamicNamespaceClsidWatches));
        for (const auto& entry : entries) {
            if (desired_clsids.size() >= kMaxDynamicNamespaceClsidWatches) {
                break;
            }
            desired_clsids.push_back(entry.clsid);
        }

        // Remove watches for CLSIDs no longer active, disarmed zombies (e.g. key deleted
        // & recreated during app update), or HKLM watches now superseded by an HKCU override.
        for (auto it = ns_clsid_watches.begin(); it != ns_clsid_watches.end();) {
            const bool still_active = std::find(
                desired_clsids.begin(), desired_clsids.end(), it->tag) != desired_clsids.end();
            bool superseded_by_hkcu = false;
            if (still_active && it->armed && it->root == HKEY_LOCAL_MACHINE) {
                std::wstring hkcu_sub = L"Software\\Classes\\CLSID\\" + it->tag;
                HKEY probe = nullptr;
                if (::RegOpenKeyExW(
                        HKEY_CURRENT_USER, hkcu_sub.c_str(), 0, KEY_NOTIFY | KEY_READ, &probe) ==
                    ERROR_SUCCESS) {
                    ::RegCloseKey(probe);
                    superseded_by_hkcu = true;
                }
            }
            if (!still_active || !it->armed || superseded_by_hkcu) {
                close_reg_watch(*it);
                it = ns_clsid_watches.erase(it);
            } else {
                ++it;
            }
        }

        // Add watches for newly active CLSIDs (HKCU first, fallback HKLM; never watch broad CLSID root).
        for (const auto& clsid : desired_clsids) {
            const bool already_watched = std::any_of(
                ns_clsid_watches.begin(),
                ns_clsid_watches.end(),
                [&](const RegKeyWatch& w) { return w.tag == clsid; });
            if (already_watched) {
                continue;
            }
            std::wstring hkcu_sub = L"Software\\Classes\\CLSID\\" + clsid;
            HKEY probe = nullptr;
            HKEY chosen_root = HKEY_CURRENT_USER;
            std::wstring chosen_sub = hkcu_sub;
            if (::RegOpenKeyExW(HKEY_CURRENT_USER, hkcu_sub.c_str(), 0, KEY_NOTIFY | KEY_READ, &probe) ==
                ERROR_SUCCESS) {
                ::RegCloseKey(probe);
            } else {
                std::wstring hklm_sub = L"SOFTWARE\\Classes\\CLSID\\" + clsid;
                if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, hklm_sub.c_str(), 0, KEY_NOTIFY | KEY_READ, &probe) ==
                    ERROR_SUCCESS) {
                    ::RegCloseKey(probe);
                    chosen_root = HKEY_LOCAL_MACHINE;
                    chosen_sub = std::move(hklm_sub);
                } else {
                    continue;
                }
            }
            RegKeyWatch w{};
            w.kind = RegWatchKind::ThisPcNamespace;
            w.root = chosen_root;
            w.chain = {std::move(chosen_sub)};
            w.event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            w.tag = clsid;
            arm_drive_reg_watch(w);
            if (w.armed) {
                ns_clsid_watches.push_back(std::move(w));
            } else {
                close_reg_watch(w);
            }
        }
    };

    auto notify_namespace_changes_to_main = [&](std::vector<std::wstring> changed_clsids) {
        if (shell_notify_stop_.load(std::memory_order_acquire) || event_bus_ == nullptr) {
            return;
        }
        IconExtractionPipeline* pipe = this;
        auto lifetime = async_lifetime_;
        event_bus_->PostCallbackToMainThread(
            [pipe, lifetime, changed_clsids = std::move(changed_clsids)]() mutable {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                    !pipe->initialized_.load(std::memory_order_acquire)) {
                    return;
                }
                if (pipe->event_bus_ != nullptr) {
                    // Icon invalidation & ShellItemIconChangedEvent fan-out are handled
                    // centrally by IconExtractionPipeline::namespace_changed_sub_ (subscribed
                    // before UI views), ensuring both watcher and F5 RefreshAsync stay in sync.
                    pipe->event_bus_->Publish(
                        events::ShellThisPcNamespaceChangedEvent{std::move(changed_clsids)});
                }
            });
    };

    auto read_reg_default_str = [](HKEY parent, const wchar_t* subkey) -> std::wstring {
        HKEY hk = nullptr;
        if (::RegOpenKeyExW(parent, subkey, 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS) {
            return {};
        }
        DWORD type = 0;
        DWORD cb = 0;
        std::wstring out;
        if (::RegQueryValueExW(hk, nullptr, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && cb > 0 && cb <= 2048) {
            out.resize((cb + sizeof(wchar_t) - 1) / sizeof(wchar_t));
            DWORD buf_bytes = static_cast<DWORD>(out.size() * sizeof(wchar_t));
            if (::RegQueryValueExW(
                    hk, nullptr, nullptr, &type,
                    reinterpret_cast<LPBYTE>(out.data()), &buf_bytes) == ERROR_SUCCESS) {
                out.resize(buf_bytes / sizeof(wchar_t));
                while (!out.empty() && out.back() == L'\0') {
                    out.pop_back();
                }
            } else {
                out.clear();
            }
        }
        ::RegCloseKey(hk);
        return out;
    };

    auto snapshot_drive_icon_regs = [&read_reg_default_str]() -> std::vector<std::wstring> {
        std::vector<std::wstring> sigs(26);
        struct SourceKey {
            HKEY root;
            const wchar_t* path;
            wchar_t tag;
        };
        const SourceKey kSources[] = {
            {HKEY_CURRENT_USER,  L"Software\\Classes\\Applications\\Explorer.exe\\Drives", L'1'},
            {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\Applications\\Explorer.exe\\Drives", L'2'},
            {HKEY_CURRENT_USER,  L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons", L'3'},
            {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\DriveIcons", L'4'},
        };
        for (const auto& src : kSources) {
            HKEY parent = nullptr;
            if (::RegOpenKeyExW(src.root, src.path, 0, KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE, &parent) != ERROR_SUCCESS) {
                continue;
            }
            for (DWORD idx = 0;; ++idx) {
                wchar_t name_buf[260]{};
                DWORD name_len = static_cast<DWORD>(std::size(name_buf));
                const LONG enum_rc = ::RegEnumKeyExW(
                    parent, idx, name_buf, &name_len, nullptr, nullptr, nullptr, nullptr);
                if (enum_rc == ERROR_MORE_DATA) {
                    continue;
                }
                if (enum_rc != ERROR_SUCCESS) {
                    break;
                }
                if (name_len != 1) {
                    continue;
                }
                const wchar_t upper = static_cast<wchar_t>(::towupper(name_buf[0]));
                if (upper < L'A' || upper > L'Z') {
                    continue;
                }
                HKEY drv_key = nullptr;
                if (::RegOpenKeyExW(parent, name_buf, 0, KEY_QUERY_VALUE, &drv_key) != ERROR_SUCCESS) {
                    continue;
                }
                const std::wstring icon_val = read_reg_default_str(drv_key, L"DefaultIcon");
                const std::wstring label_val = read_reg_default_str(drv_key, L"DefaultLabel");
                ::RegCloseKey(drv_key);
                if (!icon_val.empty() || !label_val.empty()) {
                    auto& dst = sigs[static_cast<size_t>(upper - L'A')];
                    dst.push_back(src.tag);
                    dst.push_back(L'=');
                    dst.append(icon_val);
                    dst.push_back(L'|');
                    dst.append(label_val);
                    dst.push_back(L';');
                }
            }
            ::RegCloseKey(parent);
        }
        return sigs;
    };

    for (auto& w : drive_reg_watches) {
        arm_drive_reg_watch(w);
    }
    std::vector<std::wstring> last_drive_icon_sigs = snapshot_drive_icon_regs();
    {
        std::vector<std::wstring> initial_changed_clsids;
        if (ThisPcNamespaceManager::RefreshSyncAndDetectChanges(&initial_changed_clsids) &&
            !initial_changed_clsids.empty()) {
            notify_namespace_changes_to_main(std::move(initial_changed_clsids));
        }
        sync_ns_clsid_watches();
    }

    if (notify_id != 0 || msg_hwnd != nullptr) {
        while (!shell_notify_stop_.load(std::memory_order_acquire)) {
            constexpr size_t kMaxWatcherHandles = 24u;
            HANDLE wait_handles[kMaxWatcherHandles]{};
            RegKeyWatch* watch_ptrs[kMaxWatcherHandles]{};
            DWORD handle_count = 0;
            wait_handles[handle_count++] = shell_notify_stop_event_;
            for (auto& w : drive_reg_watches) {
                if (w.armed && w.event != nullptr && handle_count < kMaxWatcherHandles) {
                    watch_ptrs[handle_count] = &w;
                    wait_handles[handle_count++] = w.event;
                }
            }
            for (auto& w : ns_clsid_watches) {
                if (w.armed && w.event != nullptr && handle_count < kMaxWatcherHandles) {
                    watch_ptrs[handle_count] = &w;
                    wait_handles[handle_count++] = w.event;
                }
            }

            const DWORD wait_res = ::MsgWaitForMultipleObjects(
                handle_count, wait_handles, FALSE, INFINITE, QS_ALLINPUT);
            if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
                break;
            }
            if (wait_res > WAIT_OBJECT_0 && wait_res < WAIT_OBJECT_0 + handle_count) {
                RegKeyWatch* fired = watch_ptrs[wait_res - WAIT_OBJECT_0];
                if (fired != nullptr) {
                    // Re-arm BEFORE reading the snapshot so consecutive key/value writes are never missed.
                    arm_drive_reg_watch(*fired);
                    if (fired->kind == RegWatchKind::DriveIcon) {
                        std::vector<std::wstring> new_sigs = snapshot_drive_icon_regs();
                        bool any_changed = false;
                        for (size_t i = 0; i < 26; ++i) {
                            if (new_sigs[i] != last_drive_icon_sigs[i]) {
                                last_drive_icon_sigs[i] = std::move(new_sigs[i]);
                                std::wstring root_path{static_cast<wchar_t>(L'A' + i), L':', L'\\'};
                                const uint64_t h = HashNormalizedPathFnv1a64(root_path);
                                if (h != 0 && wctx.pending_hashes.insert(h).second &&
                                    wctx.pending_paths.size() < 64u) {
                                    wctx.pending_paths.push_back(std::move(root_path));
                                    any_changed = true;
                                }
                            }
                        }
                        if (any_changed && msg_hwnd != nullptr && !wctx.timer_armed) {
                            wctx.timer_armed = true;
                            ::SetTimer(msg_hwnd, kTimerDebounce, 80, nullptr);
                        }
                    } else if (fired->kind == RegWatchKind::ThisPcNamespace) {
                        if (msg_hwnd != nullptr) {
                            wctx.namespace_timer_armed = true;
                            ::SetTimer(msg_hwnd, kTimerNamespaceDebounce, 100, nullptr);
                        } else {
                            wctx.namespace_debounce_fired = true;
                        }
                    }
                }
            }
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    break;
                }
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
            if (wctx.namespace_debounce_fired) {
                wctx.namespace_debounce_fired = false;
                std::vector<std::wstring> changed_clsids;
                const bool changed =
                    ThisPcNamespaceManager::RefreshSyncAndDetectChanges(&changed_clsids);
                // Unconditionally resync dynamic per-CLSID watches so zombie watches after
                // key delete+recreate or races with F5 RefreshAsync are always repaired.
                sync_ns_clsid_watches();
                if (changed) {
                    notify_namespace_changes_to_main(std::move(changed_clsids));
                }
            }
        }
        if (notify_id != 0) {
            ::SHChangeNotifyDeregister(notify_id);
        }
    }

    for (auto& w : ns_clsid_watches) {
        close_reg_watch(w);
    }
    for (auto& w : drive_reg_watches) {
        close_reg_watch(w);
    }

    if (root_pidl != nullptr) {
        ::CoTaskMemFree(root_pidl);
    }
    if (msg_hwnd != nullptr) {
        ::DestroyWindow(msg_hwnd);
    }
    if (com_inited) {
        ::CoUninitialize();
    }
}

uint64_t IconExtractionPipeline::ComputeRequestKey(const IconExtractionRequest& req) const noexcept {
    uint64_t h = HashNormalizedPathFnv1a64(req.path_or_aumid);
    h ^= static_cast<uint64_t>(req.target_size_px) * 0x9E3779B97F4A7C15ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(req.overlay_flags) << 16;
    h *= kFnv1aPrime64;
    h ^= (req.allow_content_thumbnail ? 0xA5A5ULL : 0x5A5AULL);
    h *= kFnv1aPrime64;
    if (req.suppress_auto_overlays) {
        h ^= 0x9999ULL;
        h *= kFnv1aPrime64;
    }
    if (req.is_uwp_aumid) {
        h ^= 0x7777ULL;
        h *= kFnv1aPrime64;
    }
    if (req.is_uwp_aumid ||
        StartsWithIgnoreCaseW(req.path_or_aumid, L"shell:AppsFolder\\") ||
        StartsWithIgnoreCaseW(req.path_or_aumid, L"ms-settings:") ||
        req.path_or_aumid.find(L'!') != std::wstring::npos ||
        EndsWithIgnoreCaseW(req.path_or_aumid, L".lnk")) {
        h ^= (PreferLightUwpLogos() ? 0x3333ULL : 0x4444ULL);
        h *= kFnv1aPrime64;
    }
    if (req.item_kind == ShellItemKind::VirtualRecycleBin) {
        h ^= req.is_recycle_bin_empty ? 0x1111ULL : 0x2222ULL;
        h *= kFnv1aPrime64;
    }
    if (req.item_kind == ShellItemKind::Directory) {
        const uint32_t reparse_mask = req.is_cloud_reparse_only ? 0u : FILE_ATTRIBUTE_REPARSE_POINT;
        const uint32_t dir_attr_sig = (req.file_attributes == INVALID_FILE_ATTRIBUTES)
            ? 0u
            : (req.file_attributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | reparse_mask));
        h ^= static_cast<uint64_t>(dir_attr_sig) * 0xBF58476D1CE4E5B9ULL;
        h *= kFnv1aPrime64;
        if (req.folder_content_stamp != 0) {
            h ^= req.folder_content_stamp;
            h *= kFnv1aPrime64;
        }
    }
    return h;
}

ID2D1Bitmap1* IconExtractionPipeline::RequestNamespaceItemIcon(
    const ShellNamespaceItem& item,
    uint32_t target_size_px,
    core::TextureCacheTier cache_tier,
    IconReadyCallback on_ready,
    std::shared_ptr<const std::atomic<uint64_t>> cancel_token,
    uint64_t cancel_generation,
    uint64_t callback_owner_id) {
    IconExtractionRequest req{};
    req.path_or_aumid = item.full_path;
    req.item_kind = item.kind;
    req.target_size_px = (target_size_px > 0) ? target_size_px : 48;
    req.file_attributes = item.is_virtual_node ? INVALID_FILE_ATTRIBUTES : item.file_attributes;
    req.is_cloud_reparse_only =
        !item.is_virtual_node &&
        item.file_attributes != INVALID_FILE_ATTRIBUTES &&
        ((item.file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) &&
        !item.is_reparse_link;
    if (!item.is_virtual_node && item.kind == ShellItemKind::Directory) {
        req.folder_content_stamp = item.last_write_time_100ns;
    }
    req.is_recycle_bin_empty = item.is_recycle_bin_empty;
    req.cancel_token = std::move(cancel_token);
    req.cancel_generation = cancel_generation;
    req.callback_owner_id = callback_owner_id;

    const bool show_arrow = (theme_manager_ == nullptr) ||
                            theme_manager_->GetResolvedTheme().show_shortcut_arrow;
    if ((item.is_shortcut || item.is_reparse_link) && show_arrow) {
        req.overlay_flags = req.overlay_flags | IconOverlayFlags::ShortcutArrow;
    }

    if (!item.is_virtual_node && item.file_attributes != INVALID_FILE_ATTRIBUTES) {
        const bool in_sync_root =
            CloudSyncRootManager::MatchSyncRoot(item.full_path).has_value();
        const CloudSyncState cloud_state = CloudSyncRootManager::ClassifyCloudSyncState(
            item.file_attributes, item.reparse_tag, in_sync_root);
        if (cloud_state != CloudSyncState::None) {
            req.overlay_flags = req.overlay_flags | CloudSyncStateToOverlayFlag(cloud_state);
        }
    }

    return RequestIconAsync(req, cache_tier, std::move(on_ready));
}

bool IconExtractionPipeline::CanUsePureSharedTypeIcon(const IconExtractionRequest& req) noexcept {
    if (req.file_attributes == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    bool is_dir = false;
    std::wstring_view ext_view;
    if (!IsEligibleForTypeIconFallback(req, is_dir, ext_view)) {
        return false;
    }
    if (is_dir) {
        // Exact cloud sync roots (e.g. OneDrive, iCloud Drive) use their provider's registered IconResource.
        if (CloudSyncRootManager::IsExactSyncRootPath(req.path_or_aumid)) {
            return false;
        }
        // Allow Win11 live folder content thumbnails on local non-cloud folders when
        // content thumbnails are enabled and requested size is large enough (>= 32px).
        if (req.allow_content_thumbnail && req.target_size_px >= 32 &&
            !IsCloudPlaceholderAttributes(req.file_attributes) &&
            !AnalyzePathRemoteCharacteristics(req.path_or_aumid).is_remote) {
            return false;
        }
        // Folders only customize icons via desktop.ini when READONLY or SYSTEM is set,
        // or via junction/symlink targets when REPARSE_POINT is a name-surrogate reparse tag
        // (ordinary CFAPI cloud placeholder folders retain the shared folder icon fast path).
        const uint32_t reparse_mask = req.is_cloud_reparse_only ? 0u : FILE_ATTRIBUTE_REPARSE_POINT;
        return (req.file_attributes &
                (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | reparse_mask)) == 0;
    }
    if (req.item_kind != ShellItemKind::File) {
        return false;
    }
    if (IsPerInstanceIconExtension(ext_view)) {
        return false;
    }
    if (req.allow_content_thumbnail && IsThumbnailCapableExtension(ext_view)) {
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<core::CpuBitmapData> ExtractSystemDllIconPixels(
    const wchar_t* dll_filename,
    int positive_resource_id,
    uint32_t size_px);

[[nodiscard]] uint64_t HashDriveSharedTypeIconKey(
    DriveFastFallbackKind drive_kind,
    uint32_t size_px,
    IconOverlayFlags overlay_flags) noexcept {
    uint64_t h = 0x5D2B8A91C4E7301FULL;
    h ^= static_cast<uint64_t>(drive_kind) * 0xBF58476D1CE4E5B9ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(size_px) * 0x9E3779B97F4A7C15ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(overlay_flags) << 24;
    h *= kFnv1aPrime64;
    return (h != 0) ? h : 1ULL;
}

uint64_t IconExtractionPipeline::ComputeSharedTypeIconKey(const IconExtractionRequest& req) noexcept {
    const uint32_t size_px = (std::clamp)(req.target_size_px, 16u, 256u);

    const DriveFastFallbackKind drive_kind = ResolveDriveFastFallbackKind(req);
    if (drive_kind != DriveFastFallbackKind::None) {
        return HashDriveSharedTypeIconKey(drive_kind, size_px, req.overlay_flags);
    }

    bool is_dir = false;
    std::wstring_view ext_view;
    if (!IsEligibleForTypeIconFallback(req, is_dir, ext_view)) {
        return 0;
    }

    uint64_t h = 0x79FE1C0D55AA33CCULL;
    h ^= is_dir ? 0xD1DF01DE55AA1122ULL : 0xF11EF11EAA553344ULL;
    h *= kFnv1aPrime64;

    if (!is_dir) {
        for (wchar_t ch : ext_view) {
            if (ch >= L'A' && ch <= L'Z') {
                ch = static_cast<wchar_t>(ch - L'A' + L'a');
            } else if (ch >= 128) {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            h ^= static_cast<uint64_t>(static_cast<uint16_t>(ch));
            h *= kFnv1aPrime64;
        }
    }

    h ^= static_cast<uint64_t>(size_px) * 0x9E3779B97F4A7C15ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(req.overlay_flags) << 24;
    h *= kFnv1aPrime64;
    return (h != 0) ? h : 1ULL;
}

ID2D1Bitmap1* IconExtractionPipeline::GetOrCreateFastTypeFallbackBitmap(
    const IconExtractionRequest& req,
    core::TextureCacheTier cache_tier) {
    if (!initialized_.load(std::memory_order_acquire) || texture_pool_ == nullptr) {
        return nullptr;
    }

    const uint32_t size_px = (std::clamp)(req.target_size_px, 16u, 256u);
    const DriveFastFallbackKind drive_kind = ResolveDriveFastFallbackKind(req);
    if (drive_kind != DriveFastFallbackKind::None) {
        const uint64_t type_key = HashDriveSharedTypeIconKey(drive_kind, size_px, req.overlay_flags);
        if (type_key == 0) {
            return nullptr;
        }
        if (ID2D1Bitmap1* cached = texture_pool_->FindTexture(type_key); cached != nullptr) {
            return cached;
        }

        core::CpuBitmapData cpu_bmp{};
        int imageres_id = 0;
        SHSTOCKICONID stock_id = SIID_DRIVEFIXED;
        switch (drive_kind) {
        case DriveFastFallbackKind::OsFixed:                     imageres_id = 36; break;
        case DriveFastFallbackKind::OsBitLockerUnlocked:         imageres_id = 1033; break;
        case DriveFastFallbackKind::OsBitLockerSuspended:        imageres_id = 1034; break;
        case DriveFastFallbackKind::FixedBitLockerLocked:        imageres_id = 1031; break;
        case DriveFastFallbackKind::FixedBitLockerUnlocked:      imageres_id = 1030; break;
        case DriveFastFallbackKind::FixedBitLockerSuspended:     imageres_id = 1032; break;
        case DriveFastFallbackKind::RemovableBitLockerLocked:    imageres_id = 1036; break;
        case DriveFastFallbackKind::RemovableBitLockerUnlocked:  imageres_id = 1035; break;
        case DriveFastFallbackKind::RemovableBitLockerSuspended: imageres_id = 1037; break;
        case DriveFastFallbackKind::Removable:                   stock_id = SIID_DRIVEREMOVE; break;
        case DriveFastFallbackKind::Optical:                     stock_id = SIID_DRIVECD; break;
        case DriveFastFallbackKind::Network:                     stock_id = SIID_DRIVENET; break;
        case DriveFastFallbackKind::RamDisk:                     stock_id = SIID_DRIVERAM; break;
        case DriveFastFallbackKind::Fixed:
        default:                                                 stock_id = SIID_DRIVEFIXED; break;
        }

        if (imageres_id > 0) {
            if (auto dll_bmp = ExtractSystemDllIconPixels(L"imageres.dll", imageres_id, size_px);
                dll_bmp.has_value() && dll_bmp->IsValid()) {
                cpu_bmp = std::move(*dll_bmp);
            }
        }
        if (!cpu_bmp.IsValid()) {
            auto stock_res = ExtractStockIconPixels(stock_id, size_px);
            if (stock_res.IsOk() && stock_res.Value().IsValid()) {
                cpu_bmp = std::move(stock_res.Value());
            }
        }
        if (!cpu_bmp.IsValid()) {
            return nullptr;
        }

        CompositeOverlaysInPlace(cpu_bmp, req.overlay_flags);
        (void)cache_tier;
        return texture_pool_->PutTextureFromPixels(
            type_key,
            cpu_bmp,
            core::TextureCacheTier::SharedTypeIcon,
            false);
    }

    bool is_dir = false;
    std::wstring_view ext_view;
    if (!IsEligibleForTypeIconFallback(req, is_dir, ext_view)) {
        return nullptr;
    }

    const uint64_t type_key = ComputeSharedTypeIconKey(req);
    if (type_key == 0) {
        return nullptr;
    }

    if (ID2D1Bitmap1* cached = texture_pool_->FindTexture(type_key); cached != nullptr) {
        return cached;
    }

    const uint32_t type_attrs = is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    auto cpu_res = ExtractCachedTypeIconByAttributes(
        is_dir ? std::wstring_view{} : ext_view,
        type_attrs,
        size_px);
    if (cpu_res.IsError() || !cpu_res.Value().IsValid()) {
        return nullptr;
    }

    CompositeOverlaysInPlace(cpu_res.Value(), req.overlay_flags);
    // Always store shared type icons in the dedicated SharedTypeIcon tier so heavy thumbnail scrolling
    // or multi-monitor page unpinning never evicts generic extension/folder icons back into OnPaint SHGetFileInfoW.
    (void)cache_tier;
    ID2D1Bitmap1* uploaded = texture_pool_->PutTextureFromPixels(
        type_key,
        cpu_res.Value(),
        core::TextureCacheTier::SharedTypeIcon,
        false);
    if (uploaded != nullptr && !is_dir && !ext_view.empty()) {
        RecordExtensionCachedKey(ext_view, type_key);
    }
    return uploaded;
}

ID2D1Bitmap1* IconExtractionPipeline::FindCachedTexture(uint64_t key_hash) const noexcept {
    if (key_hash == 0 || !initialized_.load(std::memory_order_acquire) || texture_pool_ == nullptr) {
        return nullptr;
    }
    return texture_pool_->FindTexture(key_hash);
}

bool IconExtractionPipeline::IsPlaceholderBitmap(const ID2D1Bitmap1* bmp) const noexcept {
    if (bmp == nullptr || texture_pool_ == nullptr) {
        return false;
    }
    return bmp == texture_pool_->GetPlaceholderBitmap();
}

ID2D1Bitmap1* IconExtractionPipeline::TryGetCachedOrFastTypeIcon(
    const IconExtractionRequest& req,
    core::TextureCacheTier cache_tier,
    bool* out_needs_async_decode) {
    if (out_needs_async_decode != nullptr) {
        *out_needs_async_decode = false;
    }
    if (!initialized_.load(std::memory_order_acquire) || texture_pool_ == nullptr) {
        return nullptr;
    }
    if (CanUsePureSharedTypeIcon(req)) {
        if (ID2D1Bitmap1* shared_type_bmp = GetOrCreateFastTypeFallbackBitmap(req, cache_tier);
            shared_type_bmp != nullptr) {
            return shared_type_bmp;
        }
    }
    const uint64_t key_hash = ComputeRequestKey(req);
    if (ID2D1Bitmap1* cached = texture_pool_->FindTexture(key_hash); cached != nullptr) {
        return cached;
    }
    if (out_needs_async_decode != nullptr) {
        *out_needs_async_decode = true;
    }
    if (ID2D1Bitmap1* fast_type_bmp = GetOrCreateFastTypeFallbackBitmap(req, cache_tier);
        fast_type_bmp != nullptr) {
        return fast_type_bmp;
    }
    return texture_pool_->GetPlaceholderBitmap();
}

ID2D1Bitmap1* IconExtractionPipeline::RequestIconAsync(
    const IconExtractionRequest& req,
    core::TextureCacheTier cache_tier,
    IconReadyCallback on_ready) {
    if (!initialized_.load(std::memory_order_acquire) || texture_pool_ == nullptr) {
        return nullptr;
    }

    // Fast path FIRST: standard folders (no READONLY | SYSTEM | REPARSE_POINT) and generic non-thumbnail
    // document extensions share a deterministic type icon in SharedTypeIcon pool (single shared_lock lookup!).
    if (CanUsePureSharedTypeIcon(req)) {
        if (ID2D1Bitmap1* shared_type_bmp = GetOrCreateFastTypeFallbackBitmap(req, cache_tier);
            shared_type_bmp != nullptr) {
            return shared_type_bmp;
        }
    }

    const uint64_t key_hash = ComputeRequestKey(req);
    if (ID2D1Bitmap1* cached = texture_pool_->FindTexture(key_hash); cached != nullptr) {
        // Never invoke on_ready synchronously on cache hit: callers invoke RequestIconAsync
        // inside OnPaint with [this]{ Invalidate(); }, which would re-dirty the HWND mid-paint!
        return cached;
    }

    auto resolve_inflight_fallback = [&]() -> ID2D1Bitmap1* {
        if (ID2D1Bitmap1* fast_type_bmp = GetOrCreateFastTypeFallbackBitmap(req, cache_tier);
            fast_type_bmp != nullptr) {
            return fast_type_bmp;
        }
        return texture_pool_->GetPlaceholderBitmap();
    };

    // Deduplicate concurrent requests and check bounded negative cache for failed keys
    {
        std::lock_guard lock(in_flight_mutex_);
        if (failed_keys_.contains(key_hash)) {
            return texture_pool_->GetPlaceholderBitmap();
        }
        auto [it, inserted] = in_flight_callbacks_.try_emplace(key_hash);
        if (on_ready || req.cancel_token != nullptr) {
            constexpr size_t kMaxCallbacksPerInFlightKey = 8;
            bool replaced = false;
            if (req.callback_owner_id != 0) {
                for (auto& existing : it->second) {
                    if (existing.owner_id == req.callback_owner_id) {
                        if (on_ready) {
                            existing.callback = std::move(on_ready);
                        }
                        existing.cancel_token = req.cancel_token;
                        existing.cancel_generation = req.cancel_generation;
                        replaced = true;
                        break;
                    }
                }
            }
            if (!replaced && it->second.size() >= kMaxCallbacksPerInFlightKey) {
                std::erase_if(it->second, IsPendingCallbackCancelled);
            }
            if (!replaced && it->second.size() < kMaxCallbacksPerInFlightKey) {
                it->second.push_back(PendingCallback{
                    .owner_id = req.callback_owner_id,
                    .callback = std::move(on_ready),
                    .cancel_token = req.cancel_token,
                    .cancel_generation = req.cancel_generation,
                });
            }
        }
        if (!inserted) {
            return resolve_inflight_fallback();
        }
    }

    const uint64_t gen = generation_token_.load(std::memory_order_acquire);
    const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;

    std::wstring tracked_ext_lower;
    {
        bool req_is_dir = false;
        std::wstring_view req_ext_view;
        if (IsEligibleForTypeIconFallback(req, req_is_dir, req_ext_view) &&
            !req_is_dir && !req_ext_view.empty()) {
            tracked_ext_lower = NormalizeLowerExtWithDot(req_ext_view);
        }
    }

    IconExtractionRequest worker_req = req;
    uint64_t tracked_path_hash = 0;
    std::wstring tracked_ns_clsid;
    const bool is_this_pc_ns_icon =
        !req.is_uwp_aumid &&
        ThisPcNamespaceManager::TryParseIconRequestPath(req.path_or_aumid, tracked_ns_clsid);
    if (is_this_pc_ns_icon ||
        (!req.is_uwp_aumid &&
         !req.path_or_aumid.empty() &&
         !req.path_or_aumid.starts_with(L"shell:") &&
         !req.path_or_aumid.starts_with(L"::{"))) {
        const std::wstring clean_track = FileSystemUtils::StripExtendedLengthPrefix(req.path_or_aumid);
        tracked_path_hash = HashNormalizedPathFnv1a64(clean_track);
    }

    if (tracked_path_hash != 0 && req.item_kind == ShellItemKind::Directory) {
        std::vector<uint64_t> stale_path_keys;
        {
            std::lock_guard lock(path_keys_mutex_);
            if (req.folder_content_stamp != 0) {
                auto stamp_it = path_last_folder_stamp_.find(tracked_path_hash);
                if (stamp_it != path_last_folder_stamp_.end()) {
                    if (stamp_it->second != 0 && stamp_it->second != req.folder_content_stamp) {
                        if (auto pk_it = path_cached_keys_.find(tracked_path_hash);
                            pk_it != path_cached_keys_.end()) {
                            stale_path_keys = std::move(pk_it->second);
                            path_cached_keys_.erase(pk_it);
                        }
                        if (path_fresh_folder_stamp_.size() >= kMaxTrackedPaths) {
                            path_fresh_folder_stamp_.clear();
                        }
                        path_fresh_folder_stamp_[tracked_path_hash] = req.folder_content_stamp;
                    }
                    stamp_it->second = req.folder_content_stamp;
                } else {
                    if (path_last_folder_stamp_.size() >= kMaxTrackedPaths) {
                        path_last_folder_stamp_.clear();
                    }
                    path_last_folder_stamp_.emplace(tracked_path_hash, req.folder_content_stamp);
                }
            }

            if (path_force_fresh_.erase(tracked_path_hash) > 0) {
                worker_req.force_fresh_folder_thumbnail = true;
                if (req.folder_content_stamp != 0) {
                    if (path_fresh_folder_stamp_.size() >= kMaxTrackedPaths) {
                        path_fresh_folder_stamp_.clear();
                    }
                    path_fresh_folder_stamp_[tracked_path_hash] = req.folder_content_stamp;
                }
            } else if (req.folder_content_stamp != 0) {
                if (auto fresh_it = path_fresh_folder_stamp_.find(tracked_path_hash);
                    fresh_it != path_fresh_folder_stamp_.end() &&
                    fresh_it->second == req.folder_content_stamp) {
                    worker_req.force_fresh_folder_thumbnail = true;
                }
            }
        }
        if (!stale_path_keys.empty() && texture_pool_ != nullptr) {
            for (uint64_t old_k : stale_path_keys) {
                if (old_k != key_hash) {
                    texture_pool_->InvalidateKey(old_k);
                }
            }
        }
    }

    const auto cancel_token = req.cancel_token;
    const uint64_t cancel_generation = req.cancel_generation;
    const uint64_t start_inval_seq = path_invalidation_seq_.load(std::memory_order_acquire);

    auto deliver_result = [this,
                           lifetime,
                           gen,
                           key_hash,
                           cache_tier,
                           tracked_ext_lower,
                           tracked_path_hash,
                           start_inval_seq,
                           cancel_token,
                           cancel_generation](Result<core::CpuBitmapData>&& extracted) {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        EnqueueCompletedUpload(
            gen,
            key_hash,
            cache_tier,
            tracked_ext_lower,
            tracked_path_hash,
            start_inval_seq,
            std::move(extracted),
            cancel_token,
            cancel_generation);
    };

    auto worker_fn = [this, lifetime, gen, key_hash, worker_req, cancel_token, cancel_generation, deliver_result]() mutable {
        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
            generation_token_.load(std::memory_order_acquire) != gen) {
            return;
        }
        // Viewport/page scrolled or navigated away before worker began: drop cleanly only if
        // every registered waiter for this key has cancelled (re-requesting with a newer
        // cancel_generation seamlessly revives the in-flight task).
        {
            std::lock_guard lock(in_flight_mutex_);
            auto it = in_flight_callbacks_.find(key_hash);
            if (it == in_flight_callbacks_.end() ||
                AreAllPendingCallbacksCancelled(it->second, cancel_token, cancel_generation)) {
                if (it != in_flight_callbacks_.end()) {
                    in_flight_callbacks_.erase(it);
                }
                return;
            }
        }
        deliver_result(ExtractIconCpuBitmapSync(worker_req));
    };

    // Route remote SMB / network share paths to the bounded slow-I/O pool so slow/hung NAS drives
    // can never starve the main MTA thread pool!
    if (ShouldRouteToSlowRemotePool(req)) {
        auto expired_fn = [req, deliver_result]() mutable {
            const uint32_t size_px = (std::clamp)(req.target_size_px, 16u, 256u);
            const uint32_t attrs = (req.item_kind == ShellItemKind::Directory)
                                       ? FILE_ATTRIBUTE_DIRECTORY
                                       : FILE_ATTRIBUTE_NORMAL;
            auto fallback = ExtractCachedTypeIconByAttributes(req.path_or_aumid, attrs, size_px);
            if (fallback.IsOk()) {
                CompositeOverlaysInPlace(fallback.Value(), req.overlay_flags);
            }
            deliver_result(std::move(fallback));
        };
        SubmitSlowRemoteIconTask(std::move(worker_fn), std::move(expired_fn));
        return resolve_inflight_fallback();
    }

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        const bool is_content_thumbnail =
            req.allow_content_thumbnail &&
            !req.is_uwp_aumid &&
            ((req.item_kind == ShellItemKind::File &&
              !tracked_ext_lower.empty() &&
              IsThumbnailCapableExtension(tracked_ext_lower)) ||
             (req.item_kind == ShellItemKind::Directory &&
              req.target_size_px >= 32u));
        const bool use_ui_lane =
            !is_content_thumbnail &&
            (cache_tier == core::TextureCacheTier::Pinned ||
             cache_tier == core::TextureCacheTier::AppIconLru);
        if (use_ui_lane) {
            thread_pool_->SubmitUiMta(std::move(worker_fn));
        } else {
            thread_pool_->SubmitMta(std::move(worker_fn));
        }
    } else {
        worker_fn();
    }

    return resolve_inflight_fallback();
}

void IconExtractionPipeline::EnqueueCompletedUpload(
    uint64_t gen,
    uint64_t key_hash,
    core::TextureCacheTier cache_tier,
    std::wstring tracked_ext_lower,
    uint64_t tracked_path_hash,
    uint64_t start_inval_seq,
    Result<core::CpuBitmapData>&& extracted,
    std::shared_ptr<const std::atomic<uint64_t>> cancel_token,
    uint64_t cancel_generation) {
    CompletedIconUpload item{
        .gen = gen,
        .key_hash = key_hash,
        .cache_tier = cache_tier,
        .tracked_ext_lower = std::move(tracked_ext_lower),
        .tracked_path_hash = tracked_path_hash,
        .start_inval_seq = start_inval_seq,
        .extracted = std::move(extracted),
        .cancel_token = std::move(cancel_token),
        .cancel_generation = cancel_generation,
    };

    bool should_schedule = false;
    {
        std::lock_guard lock(completed_uploads_mutex_);
        completed_uploads_.push_back(std::move(item));
        if (!upload_drain_scheduled_.exchange(true, std::memory_order_acq_rel)) {
            should_schedule = true;
        }
    }

    if (!should_schedule) {
        return;
    }

    const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    if (event_bus_ != nullptr && !event_bus_->IsMainThread()) {
        event_bus_->PostCallbackToMainThread([this, lifetime]() {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }
            DrainCompletedUploadsOnMainThread();
        });
    } else {
        DrainCompletedUploadsOnMainThread();
    }
}

void IconExtractionPipeline::DrainCompletedUploadsOnMainThread() {
    constexpr size_t kMaxUploadsPerSlice = 32;

    std::vector<CompletedIconUpload> batch;
    batch.reserve(kMaxUploadsPerSlice);
    bool has_more = false;
    {
        std::lock_guard lock(completed_uploads_mutex_);
        const size_t count = (std::min)(kMaxUploadsPerSlice, completed_uploads_.size());
        for (size_t i = 0; i < count; ++i) {
            batch.push_back(std::move(completed_uploads_.front()));
            completed_uploads_.pop_front();
        }
        has_more = !completed_uploads_.empty();
        if (!has_more) {
            upload_drain_scheduled_.store(false, std::memory_order_release);
        }
    }

    const bool active = initialized_.load(std::memory_order_acquire) && texture_pool_ != nullptr;
    const uint64_t current_gen = generation_token_.load(std::memory_order_acquire);

    if (active) {
        for (auto& item : batch) {
            if (item.gen != current_gen) {
                continue;
            }

            std::vector<PendingCallback> callbacks;
            bool skip_cancelled_upload = false;
            {
                std::lock_guard lock(in_flight_mutex_);
                if (auto it = in_flight_callbacks_.find(item.key_hash); it != in_flight_callbacks_.end()) {
                    if (AreAllPendingCallbacksCancelled(
                            it->second,
                            item.cancel_token,
                            item.cancel_generation)) {
                        in_flight_callbacks_.erase(it);
                        skip_cancelled_upload = true;
                    }
                } else {
                    skip_cancelled_upload = true;
                }
            }
            if (skip_cancelled_upload) {
                continue;
            }

            bool stale_after_invalidation =
                (global_invalidation_seq_.load(std::memory_order_acquire) > item.start_inval_seq);
            if (!stale_after_invalidation && item.tracked_path_hash != 0) {
                std::lock_guard lock(path_keys_mutex_);
                if (auto seq_it = path_invalidated_seq_.find(item.tracked_path_hash);
                    seq_it != path_invalidated_seq_.end() &&
                    seq_it->second > item.start_inval_seq) {
                    stale_after_invalidation = true;
                }
            }

            if (stale_after_invalidation) {
                {
                    std::lock_guard lock(in_flight_mutex_);
                    if (auto it = in_flight_callbacks_.find(item.key_hash); it != in_flight_callbacks_.end()) {
                        callbacks = std::move(it->second);
                        in_flight_callbacks_.erase(it);
                    }
                }
                for (auto& pending : callbacks) {
                    if (pending.callback && !IsPendingCallbackCancelled(pending)) {
                        pending.callback(item.key_hash, nullptr);
                    }
                }
                continue;
            }

            ID2D1Bitmap1* uploaded = nullptr;
            const bool valid_cpu_bitmap = item.extracted.IsOk() && item.extracted.Value().IsValid();
            if (valid_cpu_bitmap) {
                uploaded = texture_pool_->PutTextureFromPixels(
                    item.key_hash,
                    item.extracted.Value(),
                    item.cache_tier,
                    false);
                if (uploaded != nullptr) {
                    if (!item.tracked_ext_lower.empty()) {
                        RecordExtensionCachedKey(item.tracked_ext_lower, item.key_hash);
                    }
                    if (item.tracked_path_hash != 0) {
                        RecordPathCachedKey(item.tracked_path_hash, item.key_hash);
                    }
                }
            }

            const bool extraction_failed = (uploaded == nullptr);
            if (uploaded == nullptr) {
                uploaded = texture_pool_->GetPlaceholderBitmap();
            }

            {
                std::lock_guard lock(in_flight_mutex_);
                if (extraction_failed) {
                    if (failed_keys_.size() >= kMaxFailedIconKeys) {
                        failed_keys_.clear();
                    }
                    failed_keys_.insert(item.key_hash);
                } else {
                    failed_keys_.erase(item.key_hash);
                }
                if (auto it = in_flight_callbacks_.find(item.key_hash); it != in_flight_callbacks_.end()) {
                    callbacks = std::move(it->second);
                    in_flight_callbacks_.erase(it);
                }
            }

            for (auto& pending : callbacks) {
                if (pending.callback && !IsPendingCallbackCancelled(pending)) {
                    pending.callback(item.key_hash, uploaded);
                }
            }
        }
    }

    if (has_more && active) {
        const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
        if (event_bus_ != nullptr) {
            event_bus_->PostCallbackToMainThread([this, lifetime]() {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                    return;
                }
                DrainCompletedUploadsOnMainThread();
            });
        } else {
            upload_drain_scheduled_.store(false, std::memory_order_release);
        }
    }
}

bool IconExtractionPipeline::ShouldRouteToSlowRemotePool(const IconExtractionRequest& req) {
    if (req.is_uwp_aumid ||
        req.path_or_aumid.starts_with(L"shell:") ||
        req.path_or_aumid.starts_with(L"::{")) {
        return false;
    }
    if (req.allow_content_thumbnail &&
        req.item_kind != ShellItemKind::Directory &&
        PortableDeviceManager::IsPortableDevicePath(req.path_or_aumid)) {
        PortableDeviceParsedPath parsed{};
        if (PortableDeviceManager::TryParsePath(req.path_or_aumid, parsed) &&
            parsed.segments.size() >= 2) {
            return true;
        }
    }
    return AnalyzePathRemoteCharacteristics(req.path_or_aumid).is_remote;
}

void IconExtractionPipeline::StartSlowIoWorkersIfNeeded() {
    if (!slow_io_threads_.empty() || slow_io_stop_) {
        return;
    }
    slow_io_threads_.reserve(kMaxSlowIoWorkers);
    for (size_t i = 0; i < kMaxSlowIoWorkers; ++i) {
        slow_io_threads_.emplace_back(&IconExtractionPipeline::SlowIoWorkerLoop, this);
    }
}

void IconExtractionPipeline::StopSlowIoWorkers() noexcept {
    std::vector<std::thread> threads_to_join;
    {
        std::lock_guard lock(slow_io_mutex_);
        slow_io_stop_ = true;
        slow_io_queue_.clear();
        threads_to_join = std::move(slow_io_threads_);
    }
    slow_io_cv_.notify_all();
    for (auto& t : threads_to_join) {
        if (t.joinable()) {
            t.join();
        }
    }
    {
        std::lock_guard lock(slow_io_mutex_);
        slow_io_stop_ = false;
    }
}

void IconExtractionPipeline::SubmitSlowRemoteIconTask(
    std::function<void()> task,
    std::function<void()> on_dropped) {
    std::function<void()> evicted_expired;
    {
        std::lock_guard lock(slow_io_mutex_);
        if (slow_io_stop_ || !initialized_.load(std::memory_order_acquire)) {
            evicted_expired = std::move(on_dropped);
        } else {
            StartSlowIoWorkersIfNeeded();
            if (slow_io_queue_.size() >= kMaxSlowIoQueueDepth) {
                evicted_expired = std::move(slow_io_queue_.front().on_expired);
                slow_io_queue_.pop_front();
            }
            SlowIoQueuedItem item{};
            item.enqueue_tick_ms = ::GetTickCount64();
            item.work = std::move(task);
            item.on_expired = std::move(on_dropped);
            slow_io_queue_.push_back(std::move(item));
        }
    }
    slow_io_cv_.notify_one();
    if (evicted_expired) {
        evicted_expired();
    }
}

void IconExtractionPipeline::SlowIoWorkerLoop() {
    for (;;) {
        SlowIoQueuedItem item{};
        {
            std::unique_lock lock(slow_io_mutex_);
            slow_io_cv_.wait(lock, [this]() {
                return slow_io_stop_ || !slow_io_queue_.empty();
            });
            if (slow_io_stop_ && slow_io_queue_.empty()) {
                return;
            }
            item = std::move(slow_io_queue_.front());
            slow_io_queue_.pop_front();
        }

        const uint64_t waited_ms = ::GetTickCount64() - item.enqueue_tick_ms;
        if (waited_ms > kSlowIoQueueTimeoutMs) {
            if (item.on_expired) {
                item.on_expired();
            }
        } else if (item.work) {
            item.work();
        }
    }
}

RemotePathAnalysis IconExtractionPipeline::AnalyzePathRemoteCharacteristics(
    std::wstring_view raw_path) {
    RemotePathAnalysis out{};
    if (raw_path.empty()) {
        return out;
    }

    const std::wstring expanded = ProcessLauncher::ExpandEnvStrings(raw_path);
    std::wstring_view trimmed = TrimWideView(expanded);
    if (trimmed.empty()) {
        return out;
    }

    // 1. Network URI schemes (http, https, ftp, dav, davs)
    for (std::wstring_view scheme :
         {std::wstring_view{L"http://"},
          std::wstring_view{L"https://"},
          std::wstring_view{L"ftp://"},
          std::wstring_view{L"dav://"},
          std::wstring_view{L"davs://"}}) {
        if (StartsWithIgnoreCaseW(trimmed, scheme)) {
            out.is_remote = true;
            std::wstring_view rest = trimmed.substr(scheme.size());
            const size_t slash = rest.find_first_of(L"/\\?#");
            out.normalized_host = CleanNormalizedHostToken(rest.substr(0, slash));
            out.is_ip_literal = IsIpLiteralHost(out.normalized_host);
            return out;
        }
    }

    // 2. file: URI scheme ("file://server/share/..." or "file:///Z:/...")
    if (StartsWithIgnoreCaseW(trimmed, L"file:")) {
        std::wstring_view rest = trimmed.substr(5);
        size_t slashes = 0;
        while (slashes < rest.size() && (rest[slashes] == L'/' || rest[slashes] == L'\\')) {
            ++slashes;
        }
        std::wstring_view body = rest.substr(slashes);
        // Check local drive form "file:///C:/..." or "file://localhost/C:/..."
        if (StartsWithIgnoreCaseW(body, L"localhost/") || StartsWithIgnoreCaseW(body, L"localhost\\")) {
            body.remove_prefix(10);
        }
        if (body.size() >= 2 && std::iswalpha(body[0]) != 0 && (body[1] == L':' || body[1] == L'|')) {
            std::wstring local_candidate(body);
            local_candidate[1] = L':';
            for (wchar_t& ch : local_candidate) {
                if (ch == L'/') ch = L'\\';
            }
            return AnalyzePathRemoteCharacteristics(local_candidate);
        }
        out.is_remote = true;
        const size_t sep = body.find_first_of(L"/\\");
        out.normalized_host = CleanNormalizedHostToken(body.substr(0, sep));
        out.is_ip_literal = IsIpLiteralHost(out.normalized_host);
        return out;
    }

    // Normalize forward slashes to backslashes for unified UNC & WebDAV inspection
    std::wstring norm(trimmed);
    for (wchar_t& ch : norm) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    const std::wstring norm_lower = ToLowerWide(norm);

    // 3. WebDAV markers (@SSL or \DavWWWRoot)
    const bool has_webdav_marker =
        (norm_lower.find(L"@ssl") != std::wstring::npos) ||
        (norm_lower.find(L"\\davwwwroot") != std::wstring::npos);

    // 4. Extended-length UNC ("\\?\UNC\Server\Share" or "\\.\UNC\Server\Share")
    if (StartsWithIgnoreCaseW(norm, L"\\\\?\\UNC\\") ||
        StartsWithIgnoreCaseW(norm, L"\\\\.\\UNC\\")) {
        out.is_remote = true;
        const std::wstring_view rest = std::wstring_view(norm).substr(8);
        const size_t sep = rest.find(L'\\');
        out.normalized_host = CleanNormalizedHostToken(rest.substr(0, sep));
        out.is_ip_literal = IsIpLiteralHost(out.normalized_host);
        return out;
    }

    // 5. Unwrap "\\?\X:\..." so mapped network drives with extended-length prefix are still caught
    std::wstring_view effective_view(norm);
    if (StartsWithIgnoreCaseW(effective_view, L"\\\\?\\") ||
        StartsWithIgnoreCaseW(effective_view, L"\\\\.\\")) {
        const std::wstring_view after_prefix = effective_view.substr(4);
        if (after_prefix.size() >= 2 && std::iswalpha(after_prefix[0]) != 0 && after_prefix[1] == L':') {
            effective_view = after_prefix;
        } else {
            // Local volume/device path such as "\\?\Volume{GUID}\"
            out.is_remote = has_webdav_marker;
            return out;
        }
    }

    // 6. Standard UNC ("\\Server\Share" or originally "//Server/Share")
    if (effective_view.starts_with(L"\\\\")) {
        out.is_remote = true;
        std::wstring_view rest = effective_view.substr(2);
        while (!rest.empty() && rest.front() == L'\\') {
            rest.remove_prefix(1);
        }
        const size_t sep = rest.find(L'\\');
        out.normalized_host = CleanNormalizedHostToken(rest.substr(0, sep));
        out.is_ip_literal = IsIpLiteralHost(out.normalized_host);
        return out;
    }

    if (has_webdav_marker) {
        out.is_remote = true;
        return out;
    }

    // 7. Mapped network drive letter ("Z:\..." where GetDriveTypeW == DRIVE_REMOTE)
    if (effective_view.size() >= 2 && std::iswalpha(effective_view[0]) != 0 && effective_view[1] == L':') {
        const wchar_t drv = static_cast<wchar_t>(std::towupper(effective_view[0]));
        const wchar_t root_path[4] = {drv, L':', L'\\', L'\0'};
        if (::GetDriveTypeW(root_path) == DRIVE_REMOTE) {
            out.is_remote = true;
            out.normalized_host = QueryMappedDriveRemoteHostLocal(drv);
            out.is_ip_literal = IsIpLiteralHost(out.normalized_host);
            return out;
        }
    }

    return out;
}

bool IconExtractionPipeline::IsCloudPlaceholderAttributes(uint32_t file_attributes) noexcept {
    if (file_attributes == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    constexpr uint32_t kCloudMask =
        FILE_ATTRIBUTE_OFFLINE |
        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
        FILE_ATTRIBUTE_RECALL_ON_OPEN;
    return (file_attributes & kCloudMask) != 0;
}

bool IconExtractionPipeline::ParseUrlFileBounded(
    const std::wstring& url_file_path,
    ParsedUrlShortcut& out_parsed) {
    out_parsed = {};
    std::vector<uint8_t> raw_bytes;
    if (!ReadLocalFileBounded(url_file_path, kMaxUrlFileBytes, raw_bytes, true)) {
        return false;
    }

    const std::wstring content = DecodeTextBytesAuto(raw_bytes);
    if (content.empty()) {
        return false;
    }

    bool in_internet_shortcut = false;
    size_t i = 0;
    const size_t n = content.size();

    while (i < n) {
        const size_t line_start = i;
        size_t line_end = i;
        while (line_end < n && content[line_end] != L'\r' && content[line_end] != L'\n') {
            ++line_end;
        }
        i = line_end;
        while (i < n && (content[i] == L'\r' || content[i] == L'\n')) {
            ++i;
        }

        // Guard against malicious ultra-long lines (> 4096 chars)
        const size_t line_len = line_end - line_start;
        if (line_len == 0 || line_len > kMaxUrlLineChars) {
            continue;
        }

        std::wstring_view line = TrimWideView(std::wstring_view(content).substr(line_start, line_len));
        if (line.empty() || line.front() == L';' || line.front() == L'#') {
            continue;
        }

        if (line.front() == L'[' && line.back() == L']') {
            const std::wstring_view sec = TrimWideView(line.substr(1, line.size() - 2));
            in_internet_shortcut = EqualsIgnoreCaseW(sec, L"InternetShortcut");
            continue;
        }

        if (!in_internet_shortcut) {
            continue;
        }

        const size_t eq_pos = line.find(L'=');
        if (eq_pos == std::wstring_view::npos || eq_pos == 0) {
            continue;
        }

        const std::wstring_view key = TrimWideView(line.substr(0, eq_pos));
        const std::wstring_view val = TrimWideView(line.substr(eq_pos + 1));

        if (EqualsIgnoreCaseW(key, L"URL")) {
            out_parsed.url = std::wstring(val);
        } else if (EqualsIgnoreCaseW(key, L"IconFile")) {
            out_parsed.icon_file = std::wstring(TrimWideView(ProcessLauncher::ExpandEnvStrings(val)));
            out_parsed.icon_is_remote = AnalyzePathRemoteCharacteristics(out_parsed.icon_file).is_remote;
        } else if (EqualsIgnoreCaseW(key, L"IconIndex")) {
            wchar_t* end_ptr = nullptr;
            const std::wstring val_str(val);
            const long parsed_idx = std::wcstol(val_str.c_str(), &end_ptr, 10);
            if (end_ptr != val_str.c_str()) {
                out_parsed.icon_index = static_cast<int>((std::clamp)(parsed_idx, -65535L, 65535L));
            }
        }
    }

    return !out_parsed.url.empty() || !out_parsed.icon_file.empty();
}

bool IconExtractionPipeline::ParseLnkBinaryInMemory(
    const std::wstring& lnk_file_path,
    ParsedBinaryLnk& out_parsed) {
    out_parsed = {};
    std::vector<uint8_t> buf;
    if (!ReadLocalFileBounded(lnk_file_path, kMaxLnkFileBytes, buf, true)) {
        return false;
    }

    // [MS-SHLLINK] 2.1 ShellLinkHeader (76 bytes = 0x4C)
    if (buf.size() < 0x4Cu || ReadLeU32(buf.data()) != 0x0000004Cu) {
        return false;
    }

    // Verify LinkCLSID == {00021401-0000-0000-C000-000000000046}
    static constexpr uint8_t kExpectedClsid[16] = {
        0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
    if (std::memcmp(buf.data() + 4, kExpectedClsid, 16) != 0) {
        return false;
    }

    const uint32_t link_flags = ReadLeU32(buf.data() + 0x14);
    out_parsed.link_flags = link_flags;
    out_parsed.file_attributes = ReadLeU32(buf.data() + 0x18);
    out_parsed.icon_index = static_cast<int>(static_cast<int32_t>(ReadLeU32(buf.data() + 0x38)));
    out_parsed.show_cmd = static_cast<int>(ReadLeU32(buf.data() + 0x3C));
    out_parsed.run_as_admin = (link_flags & 0x00002000u) != 0; // RunAsUser (SLDF_RUNAS_USER)

    constexpr uint32_t kHasLinkTargetIDList = 0x00000001u;
    constexpr uint32_t kHasLinkInfo         = 0x00000002u;
    constexpr uint32_t kHasName             = 0x00000004u;
    constexpr uint32_t kHasRelativePath     = 0x00000008u;
    constexpr uint32_t kHasWorkingDir       = 0x00000010u;
    constexpr uint32_t kHasArguments        = 0x00000020u;
    constexpr uint32_t kHasIconLocation     = 0x00000040u;
    constexpr uint32_t kIsUnicode           = 0x00000080u;

    size_t pos = 0x4Cu;
    size_t idlist_data_pos = 0;
    size_t idlist_data_size = 0;
    std::wstring idlist_target;
    std::wstring virtual_clsid_fallback;

    // 1. LinkTargetIDList
    if ((link_flags & kHasLinkTargetIDList) != 0) {
        if (pos + 2 > buf.size()) {
            return false;
        }
        const uint16_t idlist_size = ReadLeU16(buf.data() + pos);
        pos += 2;
        if (pos + idlist_size > buf.size()) {
            return false;
        }
        idlist_data_pos = pos;
        idlist_data_size = idlist_size;
        // Check if first SHITEMID is a root virtual folder CLSID (cb >= 0x14, SortIndex/Type == 0x1F)
        if (idlist_size >= 0x14u) {
            const uint16_t item_cb = ReadLeU16(buf.data() + pos);
            if (item_cb >= 0x14u && item_cb <= idlist_size && (buf[pos + 2] & 0x70) == 0x10) {
                GUID root_guid{};
                std::memcpy(&root_guid, buf.data() + pos + 4, sizeof(GUID));
                wchar_t guid_str[64]{};
                if (::StringFromGUID2(root_guid, guid_str, static_cast<int>(std::size(guid_str))) > 0) {
                    const std::wstring candidate = std::wstring(L"::") + guid_str;
                    constexpr std::wstring_view kClsidFileExplorer =
                        L"::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}";
                    constexpr std::wstring_view kClsidExplorerHome =
                        L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
                    constexpr std::wstring_view kClsidQuickAccess =
                        L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}";
                    if (EqualsIgnoreCaseW(candidate, kClsidThisPc) ||
                        EqualsIgnoreCaseW(candidate, kClsidFileExplorer) ||
                        EqualsIgnoreCaseW(candidate, kClsidExplorerHome) ||
                        EqualsIgnoreCaseW(candidate, kClsidQuickAccess) ||
                        EqualsIgnoreCaseW(candidate, kClsidRecycleBin) ||
                        EqualsIgnoreCaseW(candidate, kClsidUserFiles) ||
                        EqualsIgnoreCaseW(candidate, kClsidNetwork) ||
                        IsControlPanelVirtualPath(candidate)) {
                        // Only treat as pure root virtual node if next item is terminal 0x0000
                        if (pos + item_cb + 2 <= pos + idlist_size &&
                            ReadLeU16(buf.data() + pos + item_cb) == 0) {
                            virtual_clsid_fallback = candidate;
                        }
                    }
                }
            }
        }
        if (virtual_clsid_fallback.empty()) {
            idlist_target = TryExtractPathFromLinkTargetIdList(buf.data() + pos, idlist_size);
        }
        pos += idlist_size;
    }

    // 2. LinkInfo ([MS-SHLLINK] 2.3)
    std::wstring link_info_target;
    if ((link_flags & kHasLinkInfo) != 0) {
        if (pos + 0x1Cu > buf.size()) {
            return false;
        }
        const uint32_t li_size = ReadLeU32(buf.data() + pos);
        const uint32_t li_hdr_size = ReadLeU32(buf.data() + pos + 4);
        const uint32_t li_flags = ReadLeU32(buf.data() + pos + 8);
        if (li_size < 0x1Cu || pos + li_size > buf.size()) {
            return false;
        }

        const uint8_t* li_base = buf.data() + pos;
        std::wstring base_path;
        std::wstring common_suffix;

        // CommonPathSuffix
        if (li_hdr_size >= 0x24u && 0x24u <= li_size) {
            const uint32_t suf_uni_off = ReadLeU32(li_base + 0x20);
            if (suf_uni_off > 0 && suf_uni_off < li_size) {
                common_suffix = ReadBoundedUtf16Z(li_base + suf_uni_off, li_size - suf_uni_off);
            }
        }
        if (common_suffix.empty()) {
            const uint32_t suf_ansi_off = ReadLeU32(li_base + 0x18);
            if (suf_ansi_off > 0 && suf_ansi_off < li_size) {
                common_suffix = ReadBoundedAnsiZ(li_base + suf_ansi_off, li_size - suf_ansi_off);
            }
        }

        // VolumeIDAndLocalBasePath (0x01)
        if ((li_flags & 0x01u) != 0) {
            if (li_hdr_size >= 0x24u && 0x24u <= li_size) {
                const uint32_t loc_uni_off = ReadLeU32(li_base + 0x1C);
                if (loc_uni_off > 0 && loc_uni_off < li_size) {
                    base_path = ReadBoundedUtf16Z(li_base + loc_uni_off, li_size - loc_uni_off);
                }
            }
            if (base_path.empty()) {
                const uint32_t loc_ansi_off = ReadLeU32(li_base + 0x10);
                if (loc_ansi_off > 0 && loc_ansi_off < li_size) {
                    base_path = ReadBoundedAnsiZ(li_base + loc_ansi_off, li_size - loc_ansi_off);
                }
            }
        }
        // CommonNetworkRelativeLinkAndPathSuffix (0x02)
        else if ((li_flags & 0x02u) != 0) {
            const uint32_t cnrl_off = ReadLeU32(li_base + 0x14);
            if (cnrl_off > 0 && cnrl_off + 0x14u <= li_size) {
                const uint8_t* cnrl = li_base + cnrl_off;
                const uint32_t cnrl_max = li_size - cnrl_off;
                const uint32_t cnrl_size = ReadLeU32(cnrl);
                if (cnrl_size >= 0x14u && cnrl_size <= cnrl_max) {
                    const uint32_t net_ansi_off = ReadLeU32(cnrl + 0x08);
                    if (net_ansi_off > 0x14u && 0x18u <= cnrl_size) {
                        const uint32_t net_uni_off = ReadLeU32(cnrl + 0x14);
                        if (net_uni_off > 0 && net_uni_off < cnrl_size) {
                            base_path = ReadBoundedUtf16Z(cnrl + net_uni_off, cnrl_size - net_uni_off);
                        }
                    }
                    if (base_path.empty() && net_ansi_off > 0 && net_ansi_off < cnrl_size) {
                        base_path = ReadBoundedAnsiZ(cnrl + net_ansi_off, cnrl_size - net_ansi_off);
                    }
                }
            }
        }

        if (!base_path.empty()) {
            link_info_target = std::move(base_path);
            if (!common_suffix.empty()) {
                if (link_info_target.back() != L'\\' && common_suffix.front() != L'\\') {
                    link_info_target.push_back(L'\\');
                }
                link_info_target += common_suffix;
            }
        }
        pos += li_size;
    }

    // 3. StringData ([MS-SHLLINK] 2.4)
    const bool is_unicode = (link_flags & kIsUnicode) != 0;
    auto read_string_data = [&](std::wstring& out_str) -> bool {
        out_str.clear();
        if (pos + 2 > buf.size()) {
            return false;
        }
        const uint16_t count_chars = ReadLeU16(buf.data() + pos);
        pos += 2;
        if (count_chars == 0) {
            return true;
        }
        if (is_unicode) {
            const size_t byte_len = static_cast<size_t>(count_chars) * sizeof(wchar_t);
            if (pos + byte_len > buf.size()) {
                return false;
            }
            out_str.reserve(count_chars);
            for (uint16_t k = 0; k < count_chars; ++k) {
                const auto ch = static_cast<wchar_t>(ReadLeU16(buf.data() + pos + static_cast<size_t>(k) * 2));
                if (ch == L'\0') {
                    break;
                }
                out_str.push_back(ch);
            }
            pos += byte_len;
        } else {
            if (pos + count_chars > buf.size()) {
                return false;
            }
            out_str = ReadBoundedAnsiZ(buf.data() + pos, count_chars);
            pos += count_chars;
        }
        return true;
    };

    std::wstring name_str;
    std::wstring relative_path;
    std::wstring working_dir;
    std::wstring arguments;
    std::wstring icon_location;

    if ((link_flags & kHasName) != 0 && !read_string_data(name_str)) return false;
    if ((link_flags & kHasRelativePath) != 0 && !read_string_data(relative_path)) return false;
    if ((link_flags & kHasWorkingDir) != 0 && !read_string_data(working_dir)) return false;
    if ((link_flags & kHasArguments) != 0 && !read_string_data(arguments)) return false;
    if ((link_flags & kHasIconLocation) != 0 && !read_string_data(icon_location)) return false;

    // 4. ExtraData Blocks ([MS-SHLLINK] 2.5)
    std::wstring exp_target;
    std::wstring exp_icon;
    std::wstring known_folder_path;

    static constexpr GUID kFmtIdAppUserModel = {
        0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}};
    static constexpr GUID kFmtIdStringNamedProps = {
        0xD5CDD505, 0x2E9C, 0x101B, {0x93, 0x97, 0x08, 0x00, 0x2B, 0x2C, 0xF9, 0xAE}};

    while (pos + 4 <= buf.size()) {
        const uint32_t block_size = ReadLeU32(buf.data() + pos);
        if (block_size < 8u || pos + block_size > buf.size()) {
            break;
        }
        const uint32_t block_sig = ReadLeU32(buf.data() + pos + 4);
        const uint8_t* block = buf.data() + pos;

        if (block_sig == 0xA0000001u && block_size >= 0x00000314u) {
            // EnvironmentVariableDataBlock
            exp_target = ReadBoundedUtf16Z(block + 268, 520);
            if (exp_target.empty()) {
                exp_target = ReadBoundedAnsiZ(block + 8, 260);
            }
        } else if (block_sig == 0xA0000007u && block_size >= 0x00000314u) {
            // IconEnvironmentDataBlock
            exp_icon = ReadBoundedUtf16Z(block + 268, 520);
            if (exp_icon.empty()) {
                exp_icon = ReadBoundedAnsiZ(block + 8, 260);
            }
        } else if (block_sig == 0xA0000009u && block_size >= 12u) {
            // PropertyStoreDataBlock ([MS-PROPSTORE]) -> extract PKEY_AppUserModel_ID (pid 5)
            size_t ps_off = 8;
            while (ps_off + 24u <= block_size) {
                const uint32_t storage_size = ReadLeU32(block + ps_off);
                if (storage_size < 24u || ps_off + storage_size > block_size) {
                    break;
                }
                const uint32_t version = ReadLeU32(block + ps_off + 4);
                if (version == 0x53505331u) {
                    GUID fmt_id{};
                    std::memcpy(&fmt_id, block + ps_off + 8, sizeof(GUID));
                    if (::IsEqualGUID(fmt_id, kFmtIdAppUserModel) &&
                        !::IsEqualGUID(fmt_id, kFmtIdStringNamedProps)) {
                        size_t val_off = ps_off + 24u;
                        const size_t storage_end = ps_off + storage_size;
                        while (val_off + 4u <= storage_end) {
                            const uint32_t val_size = ReadLeU32(block + val_off);
                            if (val_size < 13u || val_off + val_size > storage_end) {
                                break;
                            }
                            const uint32_t prop_id = ReadLeU32(block + val_off + 4);
                            const uint16_t vt = ReadLeU16(block + val_off + 9);
                            if (prop_id == 5u && vt == VT_LPWSTR && val_size >= 17u) {
                                const uint32_t cch = ReadLeU32(block + val_off + 13);
                                const size_t max_b = val_size - 17u;
                                const size_t str_b = (std::min)(
                                    max_b, static_cast<size_t>(cch) * sizeof(wchar_t));
                                out_parsed.aumid = ReadBoundedUtf16Z(block + val_off + 17, str_b);
                            }
                            val_off += val_size;
                        }
                    }
                }
                ps_off += storage_size;
            }
        } else if (block_sig == 0xA000000Bu && block_size >= 28u) {
            // KnownFolderDataBlock: resolve locally with KF_FLAG_DONT_VERIFY (zero disk/network I/O)
            const uint32_t kf_offset = ReadLeU32(block + 24);
            KNOWNFOLDERID kfid{};
            std::memcpy(&kfid, block + 8, sizeof(KNOWNFOLDERID));
            PWSTR kf_ptr = nullptr;
            if (SUCCEEDED(::SHGetKnownFolderPath(kfid, KF_FLAG_DONT_VERIFY, nullptr, &kf_ptr)) &&
                kf_ptr != nullptr) {
                std::wstring kf_resolved(kf_ptr);
                ::CoTaskMemFree(kf_ptr);
                if (kf_offset == 0) {
                    known_folder_path = std::move(kf_resolved);
                } else if (idlist_target.empty() &&
                           idlist_data_size > 0 &&
                           kf_offset < idlist_data_size) {
                    if (kf_offset + 2u <= idlist_data_size &&
                        ReadLeU16(buf.data() + idlist_data_pos + kf_offset) == 0) {
                        known_folder_path = std::move(kf_resolved);
                    } else if (AppendFileEntryItemsFromOffset(
                                   buf.data() + idlist_data_pos,
                                   idlist_data_size,
                                   kf_offset,
                                   kf_resolved)) {
                        idlist_target = std::move(kf_resolved);
                    }
                }
            }
        }

        pos += block_size;
    }

    // Resolve final target_path (prefer EnvironmentVariableDataBlock -> LinkInfo -> RelativePath -> LinkTargetIDList -> KnownFolder/Virtual)
    std::wstring raw_target = !exp_target.empty() ? exp_target : link_info_target;
    if (raw_target.empty() && !relative_path.empty()) {
        std::error_code ec;
        const std::filesystem::path lnk_parent =
            std::filesystem::path(FileSystemUtils::StripExtendedLengthPrefix(lnk_file_path)).parent_path();
        if (!lnk_parent.empty()) {
            raw_target = (lnk_parent / relative_path).lexically_normal().wstring();
        } else {
            raw_target = relative_path;
        }
        (void)ec;
    }
    if (raw_target.empty() && !idlist_target.empty()) {
        raw_target = idlist_target;
    }
    if (raw_target.empty()) {
        raw_target = !known_folder_path.empty() ? known_folder_path : virtual_clsid_fallback;
    }

    const std::wstring raw_icon = !exp_icon.empty() ? exp_icon : icon_location;

    out_parsed.target_path = std::wstring(TrimWideView(ProcessLauncher::ExpandEnvStrings(raw_target)));
    out_parsed.working_dir = std::wstring(TrimWideView(ProcessLauncher::ExpandEnvStrings(working_dir)));
    out_parsed.arguments = std::move(arguments);
    out_parsed.icon_location = std::wstring(TrimWideView(ProcessLauncher::ExpandEnvStrings(raw_icon)));

    out_parsed.target_is_remote = AnalyzePathRemoteCharacteristics(out_parsed.target_path).is_remote;
    out_parsed.icon_is_remote = AnalyzePathRemoteCharacteristics(out_parsed.icon_location).is_remote;
    return true;
}

uint32_t IconExtractionPipeline::QueryZoneIdentifierId(const std::wstring& file_path) noexcept {
    if (file_path.empty() || AnalyzePathRemoteCharacteristics(file_path).is_remote) {
        return 0;
    }

    const std::wstring ext_base = FileSystemUtils::ToExtendedLengthPath(file_path);
    const DWORD attrs = ::GetFileAttributesW(ext_base.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || IsCloudPlaceholderAttributes(attrs)) {
        return 0;
    }

    const std::wstring ads_path = ext_base + L":Zone.Identifier";
    HANDLE h_ads = ::CreateFileW(
        ads_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h_ads == INVALID_HANDLE_VALUE) {
        return 0;
    }

    std::array<uint8_t, kMaxZoneIdBytes> buf{};
    DWORD read_bytes = 0;
    const BOOL ok = ::ReadFile(h_ads, buf.data(), static_cast<DWORD>(buf.size()), &read_bytes, nullptr);
    ::CloseHandle(h_ads);
    if (!ok || read_bytes == 0) {
        return 0;
    }

    const std::wstring text = DecodeTextBytesAuto(std::span<const uint8_t>(buf.data(), read_bytes));
    size_t i = 0;
    while (i < text.size()) {
        size_t end = i;
        while (end < text.size() && text[end] != L'\r' && text[end] != L'\n') {
            ++end;
        }
        const std::wstring_view line = TrimWideView(std::wstring_view(text).substr(i, end - i));
        if (StartsWithIgnoreCaseW(line, L"ZoneId")) {
            const size_t eq = line.find(L'=');
            if (eq != std::wstring_view::npos) {
                const std::wstring val_str(TrimWideView(line.substr(eq + 1)));
                wchar_t* end_ptr = nullptr;
                const unsigned long zid = std::wcstoul(val_str.c_str(), &end_ptr, 10);
                if (end_ptr != val_str.c_str()) {
                    return static_cast<uint32_t>(zid);
                }
            }
        }
        i = end + 1;
    }
    return 0;
}

bool IconExtractionPipeline::ConfirmOpenInternetRemoteShortcut(
    const std::wstring& lnk_file_path,
    const ParsedBinaryLnk& parsed,
    HWND owner_hwnd) {
    // Only applies to shortcuts stored on local drives
    if (AnalyzePathRemoteCharacteristics(lnk_file_path).is_remote) {
        return true;
    }

    const RemotePathAnalysis target_rem = AnalyzePathRemoteCharacteristics(parsed.target_path);
    const RemotePathAnalysis icon_rem = AnalyzePathRemoteCharacteristics(parsed.icon_location);
    const RemotePathAnalysis args_rem = AnalyzePathRemoteCharacteristics(parsed.arguments);
    if (!target_rem.is_remote && !icon_rem.is_remote && !args_rem.is_remote) {
        return true;
    }

    // URLZONE_INTERNET == 3, URLZONE_UNTRUSTED == 4
    const uint32_t zone_id = QueryZoneIdentifierId(lnk_file_path);
    if (zone_id < 3u) {
        return true;
    }

    const bool has_ip = target_rem.is_ip_literal || icon_rem.is_ip_literal || args_rem.is_ip_literal;
    const std::wstring& shown_remote = !parsed.target_path.empty()
                                           ? parsed.target_path
                                           : (!parsed.arguments.empty() ? parsed.arguments : parsed.icon_location);

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = owner_hwnd;
    dlg.tone = ui::MessageDialogTone::Danger;
    dlg.custom_icon = core::FluentIconGlyph::ShieldAdmin;
    dlg.title = is_en ? L"LiteShell Security Guard" : std::wstring(ZhUiC(L"LiteShell 安全防护"));
    dlg.subtitle = is_en
        ? (has_ip ? L"Remote IP shortcut downloaded from the Internet" : L"Remote network shortcut downloaded from the Internet")
        : std::wstring(ZhUiC(has_ip ? L"高危拦截：互联网下载的快捷方式指向远程 IP 共享" : L"安全拦截：互联网下载的快捷方式指向远程网络共享"));
    dlg.message = is_en
        ? (has_ip
            ? L"Opening this shortcut points directly to an IP share and may expose your Windows NTLM credentials or execute remote malware."
            : L"Opening this shortcut connects to a remote network share and may expose your Windows NTLM credentials or execute remote code.")
        : std::wstring(ZhUiC(has_ip
            ? L"该快捷方式直接指向纯 IP 网络路径，存在极高的 NTLM 凭据窃取或远控木马风险，继续打开可能导致本机登录哈希外泄或执行远程程序。"
            : L"该快捷方式试图连接远程网络共享路径，继续打开可能导致本机登录哈希外泄或执行远程程序。"));
    dlg.detail_box = shown_remote;
    dlg.detail_monospace = true;
    dlg.buttons = {
        {IDYES, is_en ? L"Open Anyway" : std::wstring(ZhUiC(L"仍要打开")), ui::MessageDialogButtonStyle::Danger},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
    };
    dlg.default_button_id = IDCANCEL;
    dlg.cancel_button_id = IDCANCEL;

    return ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES;
}

[[nodiscard]] bool IsDirectEmbeddedIconExtension(std::wstring_view ext_view) noexcept {
    return EqualsIgnoreCaseW(ext_view, L".exe") ||
           EqualsIgnoreCaseW(ext_view, L".ico") ||
           EqualsIgnoreCaseW(ext_view, L".scr") ||
           EqualsIgnoreCaseW(ext_view, L".cpl");
}

#pragma pack(push, 2)
struct PeGrpIconDir {
    uint16_t reserved;
    uint16_t type;
    uint16_t count;
};

struct PeGrpIconDirEntry {
    uint8_t width;
    uint8_t height;
    uint8_t color_count;
    uint8_t reserved;
    uint16_t planes;
    uint16_t bit_count;
    uint32_t bytes_in_res;
    uint16_t id;
};

struct IcoFileDirEntry {
    uint8_t width;
    uint8_t height;
    uint8_t color_count;
    uint8_t reserved;
    uint16_t planes;
    uint16_t bit_count;
    uint32_t bytes_in_res;
    uint32_t image_offset;
};
#pragma pack(pop)

static constexpr uint8_t kIconPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};

[[nodiscard]] bool HasPngIconSignature(const uint8_t* bytes, size_t size) noexcept {
    return bytes != nullptr && size >= sizeof(kIconPngMagic) &&
           std::memcmp(bytes, kIconPngMagic, sizeof(kIconPngMagic)) == 0;
}

[[nodiscard]] uint16_t ResolveEffectiveIconFrameBpp(
    const uint8_t* frame_bytes,
    size_t frame_size,
    uint16_t dir_bit_count,
    uint8_t dir_color_count,
    bool& out_is_png) noexcept {
    out_is_png = HasPngIconSignature(frame_bytes, frame_size);
    if (out_is_png) {
        return 32u;
    }
    if (frame_bytes != nullptr && frame_size >= 40u) {
        uint32_t bi_size = 0;
        uint16_t bi_bit_count = 0;
        std::memcpy(&bi_size, frame_bytes, sizeof(bi_size));
        std::memcpy(&bi_bit_count, frame_bytes + 14, sizeof(bi_bit_count));
        if (bi_size >= 40u && bi_bit_count > 0 && bi_bit_count <= 32u) {
            return bi_bit_count;
        }
    }
    if (dir_bit_count > 0) {
        return dir_bit_count;
    }
    if (dir_color_count == 0) {
        return 8u;
    }
    if (dir_color_count <= 2u) {
        return 1u;
    }
    if (dir_color_count <= 16u) {
        return 4u;
    }
    return 8u;
}

struct IconFrameCandidateScore {
    bool valid = false;
    bool is_ge = false;
    uint32_t diff = (std::numeric_limits<uint32_t>::max)();
    uint32_t dim = 0;
    uint16_t bpp = 0;
    bool is_png = false;
    uint32_t bytes = 0;
};

[[nodiscard]] bool IsBetterIconFrameCandidate(
    const IconFrameCandidateScore& cand,
    const IconFrameCandidateScore& best) noexcept {
    if (!best.valid) {
        return true;
    }
    if (cand.is_ge != best.is_ge) {
        return cand.is_ge;
    }
    if (cand.is_ge) {
        if (cand.diff != best.diff) {
            return cand.diff < best.diff;
        }
    } else {
        if (cand.dim != best.dim) {
            return cand.dim > best.dim;
        }
    }
    if (cand.bpp != best.bpp) {
        return cand.bpp > best.bpp;
    }
    if (cand.is_png != best.is_png) {
        return cand.is_png;
    }
    return cand.bytes > best.bytes;
}

// Decodes a PNG-compressed icon frame (from RT_ICON or .ico) by converting to premultiplied
// 32bppPBGRA BEFORE WIC HighQualityCubic scaling, matching ConvertHIconToCpuPixels and avoiding
// straight-alpha dark halos on anti-aliased edges.
[[nodiscard]] std::optional<core::CpuBitmapData> DecodePremultipliedIconPngBytes(
    const uint8_t* png_bytes,
    size_t png_size,
    uint32_t target_px) {
    constexpr size_t kMaxIconPngBytes = 16u * 1024u * 1024u;
    constexpr uint32_t kMaxIconDimPx = 1024u;
    if (png_bytes == nullptr || png_size < sizeof(kIconPngMagic) ||
        png_size > kMaxIconPngBytes || target_px == 0) {
        return std::nullopt;
    }

    auto fac_res = core::RenderEngine::CreateWorkerWicFactory();
    if (fac_res.IsError() || !fac_res.Value()) {
        return std::nullopt;
    }
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic = fac_res.Value();

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) || !stream ||
        FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(png_bytes), static_cast<DWORD>(png_size)))) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) ||
        !decoder) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return std::nullopt;
    }

    UINT src_w = 0;
    UINT src_h = 0;
    if (FAILED(frame->GetSize(&src_w, &src_h)) ||
        src_w == 0 || src_h == 0 || src_w > 4096u || src_h > 4096u) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) || !converter ||
        FAILED(converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0f,
            WICBitmapPaletteTypeMedianCut))) {
        return std::nullopt;
    }

    const uint32_t clamped_target = (std::min)(kMaxIconDimPx, target_px);
    uint32_t out_w = clamped_target;
    uint32_t out_h = clamped_target;
    if (src_w != src_h) {
        const double scale =
            static_cast<double>(clamped_target) / static_cast<double>((std::max)(src_w, src_h));
        out_w = (std::max)(1u, static_cast<uint32_t>(std::lround(src_w * scale)));
        out_h = (std::max)(1u, static_cast<uint32_t>(std::lround(src_h * scale)));
    }

    Microsoft::WRL::ComPtr<IWICBitmapSource> source = converter;
    if (out_w != src_w || out_h != src_h) {
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) || !scaler ||
            FAILED(scaler->Initialize(
                converter.Get(),
                out_w,
                out_h,
                WICBitmapInterpolationModeHighQualityCubic))) {
            return std::nullopt;
        }
        source = scaler;
    }

    const uint64_t stride64 = static_cast<uint64_t>(out_w) * 4ULL;
    const uint64_t total_bytes64 = stride64 * static_cast<uint64_t>(out_h);
    if (stride64 > (std::numeric_limits<uint32_t>::max)() ||
        total_bytes64 > (std::numeric_limits<uint32_t>::max)()) {
        return std::nullopt;
    }

    core::CpuBitmapData out{};
    out.width = out_w;
    out.height = out_h;
    out.stride = static_cast<uint32_t>(stride64);
    out.pixels_pbgra.resize(static_cast<size_t>(total_bytes64));
    if (FAILED(source->CopyPixels(
            nullptr,
            out.stride,
            static_cast<UINT>(out.pixels_pbgra.size()),
            out.pixels_pbgra.data()))) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::optional<core::CpuBitmapData> DecodeIconFrameResourceBytes(
    const uint8_t* frame_bytes,
    size_t frame_size,
    uint32_t target_px) {
    if (frame_bytes == nullptr || frame_size < 16u ||
        frame_size > (std::numeric_limits<DWORD>::max)() || target_px == 0) {
        return std::nullopt;
    }

    if (HasPngIconSignature(frame_bytes, frame_size)) {
        return DecodePremultipliedIconPngBytes(frame_bytes, frame_size, target_px);
    }

    // Uncompressed DIB icon resource: passing 0,0 without LR_DEFAULTSIZE instantiates at the
    // DIB header's native dimensions (zero GDI scaling), then ConvertHIconToCpuPixels converts
    // to 32bppPBGRA and scales cleanly to target_px via WIC HighQualityCubic.
    HICON hicon = ::CreateIconFromResourceEx(
        const_cast<PBYTE>(frame_bytes),
        static_cast<DWORD>(frame_size),
        TRUE,
        0x00030000,
        0,
        0,
        LR_DEFAULTCOLOR);
    if (hicon == nullptr) {
        return std::nullopt;
    }
    auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, target_px);
    ::DestroyIcon(hicon);
    if (conv.IsOk() && conv.Value().IsValid()) {
        return std::move(conv.Value());
    }
    return std::nullopt;
}

// Extracts an .ico file at exact target_px by reading its ICONDIR/ICONDIRENTRY table directly,
// selecting the smallest frame >= target_px with the highest true bit depth (preventing WIC's
// multi-frame ICO decoder from picking an earlier 4bpp/8bpp frame of the same dimensions).
[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractCrispIcoFilePixels(
    const std::wstring& ico_path,
    uint32_t target_px) {
    constexpr size_t kMaxIcoFileBytes = 8u * 1024u * 1024u;
    if (ico_path.empty() || target_px == 0) {
        return std::nullopt;
    }

    const std::wstring ext_path = FileSystemUtils::ToExtendedLengthPath(ico_path);
    HANDLE hfile = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    struct FileGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~FileGuard() noexcept {
            if (h != INVALID_HANDLE_VALUE) {
                ::CloseHandle(h);
            }
        }
    } guard{hfile};

    LARGE_INTEGER file_size_li{};
    if (!::GetFileSizeEx(hfile, &file_size_li) ||
        file_size_li.QuadPart < static_cast<LONGLONG>(sizeof(PeGrpIconDir) + sizeof(IcoFileDirEntry)) ||
        static_cast<uint64_t>(file_size_li.QuadPart) > kMaxIcoFileBytes) {
        return std::nullopt;
    }

    const size_t total_size = static_cast<size_t>(file_size_li.QuadPart);
    std::vector<uint8_t> raw(total_size);
    size_t offset = 0;
    while (offset < total_size) {
        DWORD chunk_read = 0;
        const DWORD want = static_cast<DWORD>(total_size - offset);
        if (!::ReadFile(hfile, raw.data() + offset, want, &chunk_read, nullptr) || chunk_read == 0) {
            return std::nullopt;
        }
        offset += chunk_read;
    }

    PeGrpIconDir dir{};
    std::memcpy(&dir, raw.data(), sizeof(dir));
    if (dir.reserved != 0 || dir.type != 1 || dir.count == 0) {
        return std::nullopt;
    }
    const size_t max_entries = (raw.size() - sizeof(PeGrpIconDir)) / sizeof(IcoFileDirEntry);
    const size_t count = (std::min)(static_cast<size_t>(dir.count), max_entries);
    if (count == 0) {
        return std::nullopt;
    }

    IconFrameCandidateScore best{};
    size_t best_offset = 0;
    size_t best_size = 0;

    for (size_t i = 0; i < count; ++i) {
        IcoFileDirEntry e{};
        std::memcpy(
            &e,
            raw.data() + sizeof(PeGrpIconDir) + i * sizeof(IcoFileDirEntry),
            sizeof(e));
        if (e.bytes_in_res < 16u ||
            e.image_offset > raw.size() ||
            e.bytes_in_res > raw.size() - e.image_offset) {
            continue;
        }

        const uint8_t* frame_ptr = raw.data() + e.image_offset;
        const uint32_t w = (e.width == 0) ? 256u : static_cast<uint32_t>(e.width);
        const uint32_t h = (e.height == 0) ? 256u : static_cast<uint32_t>(e.height);
        const uint32_t dim = (std::max)(w, h);
        const bool is_ge = (dim >= target_px);
        bool is_png = false;
        const uint16_t eff_bpp = ResolveEffectiveIconFrameBpp(
            frame_ptr, e.bytes_in_res, e.bit_count, e.color_count, is_png);

        IconFrameCandidateScore cand{};
        cand.valid = true;
        cand.is_ge = is_ge;
        cand.diff = is_ge ? (dim - target_px) : (target_px - dim);
        cand.dim = dim;
        cand.bpp = eff_bpp;
        cand.is_png = is_png;
        cand.bytes = e.bytes_in_res;

        if (IsBetterIconFrameCandidate(cand, best)) {
            best = cand;
            best_offset = e.image_offset;
            best_size = e.bytes_in_res;
        }
    }

    if (!best.valid) {
        return std::nullopt;
    }

    return DecodeIconFrameResourceBytes(raw.data() + best_offset, best_size, target_px);
}

// Extracts a PE module icon at exact target_px without GDI upscaling a smaller frame (e.g. 16->20px
// or 48->60px at 125% DPI). Selects the smallest embedded RT_GROUP_ICON frame >= target_px
// (SIIGBF_BIGGERSIZEOK semantics) with the highest true bit depth, decodes PNG frames via
// premultiplied WIC HighQualityCubic, or instantiates DIB frames at native size before WIC
// HighQualityCubic scaling to target_px.
[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractCrispModuleIconPixels(
    const std::wstring& module_path,
    int icon_index,
    uint32_t target_px) {
    if (module_path.empty() || target_px == 0) {
        return std::nullopt;
    }

    HMODULE hmod = ::LoadLibraryExW(
        module_path.c_str(),
        nullptr,
        LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (hmod == nullptr) {
        return std::nullopt;
    }
    struct ModuleGuard {
        HMODULE mod = nullptr;
        ~ModuleGuard() noexcept {
            if (mod != nullptr) {
                ::FreeLibrary(mod);
            }
        }
    } guard{hmod};

    HRSRC grp_res = nullptr;
    if (icon_index < 0) {
        const uint32_t res_id = static_cast<uint32_t>(-static_cast<int64_t>(icon_index));
        if (res_id > 0 && res_id <= 0xFFFFu) {
            grp_res = ::FindResourceW(
                hmod,
                MAKEINTRESOURCEW(static_cast<WORD>(res_id)),
                RT_GROUP_ICON);
        }
    } else {
        struct EnumCtx {
            int target_ordinal = 0;
            int current_ordinal = 0;
            bool found = false;
            bool is_int_res = false;
            WORD int_id = 0;
            std::wstring str_name;
        } ectx{icon_index, 0, false, false, 0, {}};

        auto enum_proc = [](HMODULE, LPCWSTR, LPWSTR lp_name, LONG_PTR lparam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lparam);
            if (c->current_ordinal == c->target_ordinal) {
                c->found = true;
                if (IS_INTRESOURCE(lp_name)) {
                    c->is_int_res = true;
                    c->int_id = static_cast<WORD>(reinterpret_cast<ULONG_PTR>(lp_name));
                } else {
                    c->is_int_res = false;
                    c->str_name.assign(lp_name);
                }
                return FALSE;
            }
            ++c->current_ordinal;
            return TRUE;
        };

        (void)::EnumResourceNamesW(
            hmod, RT_GROUP_ICON, enum_proc, reinterpret_cast<LONG_PTR>(&ectx));
        if (ectx.found) {
            grp_res = ::FindResourceW(
                hmod,
                ectx.is_int_res ? MAKEINTRESOURCEW(ectx.int_id) : ectx.str_name.c_str(),
                RT_GROUP_ICON);
        }
    }

    if (grp_res == nullptr) {
        return std::nullopt;
    }

    const DWORD grp_size = ::SizeofResource(hmod, grp_res);
    HGLOBAL grp_loaded = ::LoadResource(hmod, grp_res);
    const auto* grp_bytes =
        (grp_loaded != nullptr) ? static_cast<const uint8_t*>(::LockResource(grp_loaded)) : nullptr;
    if (grp_bytes == nullptr || grp_size < sizeof(PeGrpIconDir)) {
        return std::nullopt;
    }

    PeGrpIconDir dir{};
    std::memcpy(&dir, grp_bytes, sizeof(dir));
    if (dir.type != 1 || dir.count == 0) {
        return std::nullopt;
    }
    const size_t max_entries = (grp_size - sizeof(PeGrpIconDir)) / sizeof(PeGrpIconDirEntry);
    const size_t count = (std::min)(static_cast<size_t>(dir.count), max_entries);
    if (count == 0) {
        return std::nullopt;
    }

    IconFrameCandidateScore best{};
    const uint8_t* best_icon_bytes = nullptr;
    DWORD best_icon_size = 0;

    for (size_t i = 0; i < count; ++i) {
        PeGrpIconDirEntry e{};
        std::memcpy(
            &e,
            grp_bytes + sizeof(PeGrpIconDir) + i * sizeof(PeGrpIconDirEntry),
            sizeof(e));

        HRSRC icon_res = ::FindResourceW(hmod, MAKEINTRESOURCEW(e.id), RT_ICON);
        if (icon_res == nullptr) {
            continue;
        }
        const DWORD icon_size = ::SizeofResource(hmod, icon_res);
        HGLOBAL icon_loaded = ::LoadResource(hmod, icon_res);
        const auto* icon_bytes =
            (icon_loaded != nullptr)
                ? static_cast<const uint8_t*>(::LockResource(icon_loaded))
                : nullptr;
        if (icon_bytes == nullptr || icon_size < 16u) {
            continue;
        }

        const uint32_t w = (e.width == 0) ? 256u : static_cast<uint32_t>(e.width);
        const uint32_t h = (e.height == 0) ? 256u : static_cast<uint32_t>(e.height);
        const uint32_t dim = (std::max)(w, h);
        const bool is_ge = (dim >= target_px);
        bool is_png = false;
        const uint16_t eff_bpp = ResolveEffectiveIconFrameBpp(
            icon_bytes, icon_size, e.bit_count, e.color_count, is_png);

        IconFrameCandidateScore cand{};
        cand.valid = true;
        cand.is_ge = is_ge;
        cand.diff = is_ge ? (dim - target_px) : (target_px - dim);
        cand.dim = dim;
        cand.bpp = eff_bpp;
        cand.is_png = is_png;
        cand.bytes = icon_size;

        if (IsBetterIconFrameCandidate(cand, best)) {
            best = cand;
            best_icon_bytes = icon_bytes;
            best_icon_size = icon_size;
        }
    }

    if (!best.valid || best_icon_bytes == nullptr) {
        return std::nullopt;
    }

    return DecodeIconFrameResourceBytes(best_icon_bytes, best_icon_size, target_px);
}

// Extracts the primary embedded icon directly from PE/ICO binaries.
// Avoids Windows Shell's 256px/jumbo framed-card padding when an executable only ships 32-48px icons.
[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractDirectEmbeddedIconPixels(
    const std::wstring& clean_path,
    uint32_t size_px) {
    if (size_px <= 48 || clean_path.empty()) {
        return std::nullopt;
    }
    const std::wstring_view ext_view = ExtractPathExtensionView(clean_path);
    if (!IsDirectEmbeddedIconExtension(ext_view)) {
        return std::nullopt;
    }
    if (EqualsIgnoreCaseW(ext_view, L".ico")) {
        if (auto crisp = TryExtractCrispIcoFilePixels(clean_path, size_px);
            crisp.has_value() && crisp->IsValid()) {
            return crisp;
        }
    } else if (auto crisp = TryExtractCrispModuleIconPixels(clean_path, 0, size_px);
               crisp.has_value() && crisp->IsValid()) {
        return crisp;
    }
    HICON hicon = nullptr;
    UINT icon_id = 0;
    const UINT extracted = ::PrivateExtractIconsW(
        clean_path.c_str(),
        0,
        static_cast<int>(size_px),
        static_cast<int>(size_px),
        &hicon,
        &icon_id,
        1,
        LR_DEFAULTCOLOR);
    if (extracted == 0 || extracted == static_cast<UINT>(-1) || hicon == nullptr) {
        return std::nullopt;
    }
    auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
    ::DestroyIcon(hicon);
    if (conv.IsOk() && conv.Value().IsValid()) {
        return std::move(conv.Value());
    }
    return std::nullopt;
}

[[nodiscard]] std::wstring DecodeIniBytesToWide(const std::vector<uint8_t>& raw) {
    if (raw.empty()) {
        return {};
    }
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        const size_t wchar_count = (raw.size() - 2) / 2;
        std::wstring out(wchar_count, L'\0');
        if (wchar_count > 0) {
            std::memcpy(out.data(), raw.data() + 2, wchar_count * 2);
        }
        return out;
    }
    if (raw.size() >= 2 && raw[0] == 0xFE && raw[1] == 0xFF) {
        const size_t wchar_count = (raw.size() - 2) / 2;
        std::wstring out(wchar_count, L'\0');
        for (size_t i = 0; i < wchar_count; ++i) {
            out[i] = static_cast<wchar_t>(
                (static_cast<uint16_t>(raw[2 + i * 2]) << 8) |
                static_cast<uint16_t>(raw[2 + i * 2 + 1]));
        }
        return out;
    }

    size_t offset = 0;
    bool utf8_bom = false;
    if (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) {
        offset = 3;
        utf8_bom = true;
    }
    const char* src = reinterpret_cast<const char*>(raw.data() + offset);
    const int src_len = static_cast<int>(raw.size() - offset);
    if (src_len <= 0) {
        return {};
    }

    const UINT first_cp = CP_UTF8;
    const DWORD first_flags = utf8_bom ? 0u : MB_ERR_INVALID_CHARS;
    int needed = ::MultiByteToWideChar(first_cp, first_flags, src, src_len, nullptr, 0);
    UINT use_cp = first_cp;
    DWORD use_flags = first_flags;
    if (needed <= 0) {
        use_cp = CP_ACP;
        use_flags = 0;
        needed = ::MultiByteToWideChar(use_cp, use_flags, src, src_len, nullptr, 0);
    }
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(use_cp, use_flags, src, src_len, out.data(), needed);
    return out;
}

[[nodiscard]] std::wstring_view TrimWideSv(std::wstring_view sv) noexcept {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool ParseDesktopIniIconLocation(
    const std::wstring& folder_path,
    std::wstring& out_icon_file,
    int& out_icon_index) {
    out_icon_file.clear();
    out_icon_index = 0;
    if (folder_path.empty()) {
        return false;
    }

    std::wstring ini_path = folder_path;
    if (ini_path.back() != L'\\' && ini_path.back() != L'/') {
        ini_path.push_back(L'\\');
    }
    ini_path.append(L"desktop.ini");

    const std::wstring ext_ini = FileSystemUtils::ToExtendedLengthPath(ini_path);
    const DWORD ini_attrs = ::GetFileAttributesW(ext_ini.c_str());
    if (ini_attrs == INVALID_FILE_ATTRIBUTES ||
        (ini_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        IconExtractionPipeline::IsCloudPlaceholderAttributes(ini_attrs)) {
        return false;
    }

    HANDLE hFile = ::CreateFileW(
        ext_ini.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (::GetFileSizeEx(hFile, &file_size) == FALSE ||
        file_size.QuadPart <= 0 ||
        static_cast<uint64_t>(file_size.QuadPart) > kMaxDesktopIniBytes) {
        ::CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(file_size.QuadPart));
    DWORD bytes_read = 0;
    const BOOL ok = ::ReadFile(hFile, raw.data(), static_cast<DWORD>(raw.size()), &bytes_read, nullptr);
    ::CloseHandle(hFile);
    if (ok == FALSE || bytes_read == 0) {
        return false;
    }
    raw.resize(bytes_read);

    const std::wstring content = DecodeIniBytesToWide(raw);
    if (content.empty()) {
        return false;
    }

    bool in_shell_class_info = false;
    std::wstring icon_resource;
    std::wstring icon_file;
    std::wstring icon_index_str;

    size_t pos = 0;
    while (pos < content.size()) {
        size_t end = content.find(L'\n', pos);
        if (end == std::wstring::npos) {
            end = content.size();
        }
        std::wstring_view line = TrimWideSv(std::wstring_view(content).substr(pos, end - pos));
        pos = (end < content.size()) ? (end + 1) : content.size();

        if (line.empty() || line.front() == L';' || line.front() == L'#') {
            continue;
        }
        if (line.front() == L'[' && line.back() == L']') {
            const std::wstring_view sec = TrimWideSv(line.substr(1, line.size() - 2));
            in_shell_class_info = EqualsIgnoreCaseW(sec, L".ShellClassInfo");
            continue;
        }
        if (!in_shell_class_info) {
            continue;
        }
        const size_t eq = line.find(L'=');
        if (eq == std::wstring_view::npos) {
            continue;
        }
        const std::wstring_view key = TrimWideSv(line.substr(0, eq));
        const std::wstring_view val = TrimWideSv(line.substr(eq + 1));
        if (EqualsIgnoreCaseW(key, L"IconResource")) {
            icon_resource.assign(val);
        } else if (EqualsIgnoreCaseW(key, L"IconFile")) {
            icon_file.assign(val);
        } else if (EqualsIgnoreCaseW(key, L"IconIndex")) {
            icon_index_str.assign(val);
        }
    }

    std::wstring raw_path;
    int parsed_index = 0;
    if (!icon_resource.empty()) {
        std::wstring buf = icon_resource;
        buf.push_back(L'\0');
        parsed_index = ::PathParseIconLocationW(buf.data());
        raw_path = std::wstring(TrimWideSv(buf.c_str()));
    } else if (!icon_file.empty()) {
        raw_path = icon_file;
        if (raw_path.size() >= 2 && raw_path.front() == L'"' && raw_path.back() == L'"') {
            raw_path = raw_path.substr(1, raw_path.size() - 2);
        }
        if (!icon_index_str.empty()) {
            try {
                parsed_index = std::stoi(icon_index_str);
            } catch (...) {
                parsed_index = 0;
            }
        }
    } else {
        return false;
    }

    if (raw_path.empty()) {
        return false;
    }

    std::wstring expanded = raw_path;
    if (expanded.find(L'%') != std::wstring::npos) {
        const DWORD req_chars = ::ExpandEnvironmentStringsW(expanded.c_str(), nullptr, 0);
        if (req_chars > 1 && req_chars <= 32768) {
            std::wstring tmp(req_chars, L'\0');
            const DWORD written = ::ExpandEnvironmentStringsW(expanded.c_str(), tmp.data(), req_chars);
            if (written > 1 && written <= req_chars) {
                tmp.resize(written - 1);
                expanded = std::move(tmp);
            }
        }
    }

    // Resolve relative icon paths against the folder containing desktop.ini
    const bool is_abs_drive = (expanded.size() >= 2 && expanded[1] == L':');
    const bool is_unc = expanded.starts_with(L"\\\\");
    if (!is_abs_drive && !is_unc) {
        std::error_code ec;
        const std::filesystem::path resolved = std::filesystem::path(folder_path) / expanded;
        if (std::filesystem::exists(resolved, ec) && !ec) {
            expanded = resolved.wstring();
        }
    }

    if (IconExtractionPipeline::AnalyzePathRemoteCharacteristics(expanded).is_remote) {
        return false;
    }

    out_icon_file = std::move(expanded);
    out_icon_index = parsed_index;
    return true;
}

[[nodiscard]] std::optional<core::CpuBitmapData> ExtractIconPixelsFromFileAndIndex(
    const std::wstring& icon_file,
    int icon_index,
    uint32_t size_px) {
    if (icon_file.empty() || size_px == 0) {
        return std::nullopt;
    }

    std::wstring resolved_path = icon_file;
    if (resolved_path.find(L'\\') == std::wstring::npos &&
        resolved_path.find(L'/') == std::wstring::npos) {
        wchar_t found_buf[MAX_PATH * 2]{};
        const DWORD found_len = ::SearchPathW(
            nullptr,
            resolved_path.c_str(),
            nullptr,
            static_cast<DWORD>(std::size(found_buf)),
            found_buf,
            nullptr);
        if (found_len > 0 && found_len < static_cast<DWORD>(std::size(found_buf))) {
            resolved_path.assign(found_buf, found_len);
        }
    }

    const std::wstring_view ext_view = ExtractPathExtensionView(resolved_path);
    const bool is_raster_image =
        EqualsIgnoreCaseW(ext_view, L".png") ||
        EqualsIgnoreCaseW(ext_view, L".jpg") ||
        EqualsIgnoreCaseW(ext_view, L".jpeg") ||
        EqualsIgnoreCaseW(ext_view, L".bmp") ||
        EqualsIgnoreCaseW(ext_view, L".webp");
    const bool is_ico_file =
        EqualsIgnoreCaseW(ext_view, L".ico") && icon_index == 0;

    if (is_raster_image) {
        auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
            resolved_path, size_px, size_px);
        if (wic_res.IsOk() && wic_res.Value().IsValid()) {
            return std::move(wic_res.Value());
        }
        return std::nullopt;
    }

    if (is_ico_file) {
        if (auto crisp = TryExtractCrispIcoFilePixels(resolved_path, size_px);
            crisp.has_value() && crisp->IsValid()) {
            return crisp;
        }
    } else if (auto crisp = TryExtractCrispModuleIconPixels(resolved_path, icon_index, size_px);
               crisp.has_value() && crisp->IsValid()) {
        return crisp;
    }

    HICON hicon = nullptr;
    if (SUCCEEDED(::SHDefExtractIconW(
            resolved_path.c_str(),
            icon_index,
            0,
            &hicon,
            nullptr,
            size_px)) &&
        hicon != nullptr) {
        auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
        ::DestroyIcon(hicon);
        if (conv.IsOk() && conv.Value().IsValid()) {
            return std::move(conv.Value());
        }
    }

    if (icon_index != -1) {
        hicon = nullptr;
        UINT icon_id = 0;
        const UINT extracted = ::PrivateExtractIconsW(
            resolved_path.c_str(),
            icon_index,
            static_cast<int>(size_px),
            static_cast<int>(size_px),
            &hicon,
            &icon_id,
            1,
            LR_DEFAULTCOLOR);
        if (extracted > 0 && extracted != static_cast<UINT>(-1) && hicon != nullptr) {
            auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
            ::DestroyIcon(hicon);
            if (conv.IsOk() && conv.Value().IsValid()) {
                return std::move(conv.Value());
            }
        }
    }

    if (icon_index >= 0) {
        HICON large_icon = nullptr;
        HICON small_icon = nullptr;
        if (size_px > 24u) {
            (void)::ExtractIconExW(resolved_path.c_str(), icon_index, &large_icon, nullptr, 1);
            if (large_icon == nullptr) {
                (void)::ExtractIconExW(resolved_path.c_str(), icon_index, nullptr, &small_icon, 1);
            }
        } else {
            (void)::ExtractIconExW(resolved_path.c_str(), icon_index, nullptr, &small_icon, 1);
            if (small_icon == nullptr) {
                (void)::ExtractIconExW(resolved_path.c_str(), icon_index, &large_icon, nullptr, 1);
            }
        }
        HICON picked = (large_icon != nullptr) ? large_icon : small_icon;
        if (picked != nullptr) {
            auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(picked, size_px);
            ::DestroyIcon(picked);
            if (conv.IsOk() && conv.Value().IsValid()) {
                return std::move(conv.Value());
            }
        }
    }

    return std::nullopt;
}

[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractCustomFolderDesktopIniIconPixels(
    const std::wstring& folder_path,
    uint32_t size_px) {
    std::wstring icon_file;
    int icon_index = 0;
    if (!ParseDesktopIniIconLocation(folder_path, icon_file, icon_index) || icon_file.empty()) {
        return std::nullopt;
    }

    const std::wstring ext_icon = FileSystemUtils::ToExtendedLengthPath(icon_file);
    const DWORD icon_attrs = ::GetFileAttributesW(ext_icon.c_str());
    if (icon_attrs == INVALID_FILE_ATTRIBUTES ||
        IconExtractionPipeline::IsCloudPlaceholderAttributes(icon_attrs)) {
        return std::nullopt;
    }

    return ExtractIconPixelsFromFileAndIndex(icon_file, icon_index, size_px);
}

[[nodiscard]] std::optional<core::CpuBitmapData> ExtractSystemDllIconPixels(
    const wchar_t* dll_filename,
    int positive_resource_id,
    uint32_t size_px) {
    if (dll_filename == nullptr || positive_resource_id <= 0 || size_px == 0) {
        return std::nullopt;
    }
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (len == 0 || len >= std::size(sys_dir)) {
        return std::nullopt;
    }
    std::wstring dll_path(sys_dir, len);
    if (!dll_path.empty() && dll_path.back() != L'\\') {
        dll_path.push_back(L'\\');
    }
    dll_path.append(dll_filename);
    return ExtractIconPixelsFromFileAndIndex(dll_path, -positive_resource_id, size_px);
}

[[nodiscard]] bool ParseAutorunInfIconLocation(
    wchar_t drive_letter,
    std::wstring& out_icon_file,
    int& out_icon_index) {
    out_icon_file.clear();
    out_icon_index = 0;

    const std::wstring drive_root = {drive_letter, L':', L'\\'};
    const std::wstring ini_path = drive_root + L"autorun.inf";
    const std::wstring ext_ini = FileSystemUtils::ToExtendedLengthPath(ini_path);
    const DWORD attrs = ::GetFileAttributesW(ext_ini.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }

    HANDLE hFile = ::CreateFileW(
        ext_ini.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (::GetFileSizeEx(hFile, &file_size) == FALSE ||
        file_size.QuadPart <= 0 ||
        static_cast<uint64_t>(file_size.QuadPart) > kMaxDesktopIniBytes) {
        ::CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> raw(static_cast<size_t>(file_size.QuadPart));
    DWORD bytes_read = 0;
    const BOOL ok = ::ReadFile(hFile, raw.data(), static_cast<DWORD>(raw.size()), &bytes_read, nullptr);
    ::CloseHandle(hFile);
    if (ok == FALSE || bytes_read == 0) {
        return false;
    }
    raw.resize(bytes_read);

    const std::wstring content = DecodeIniBytesToWide(raw);
    if (content.empty()) {
        return false;
    }

    // Priority: native arch section -> Amd64 (covers x64 Win11 ESD-USB on ARM64 Surface) -> generic [AutoRun]
    std::wstring icon_arm64;
    std::wstring icon_amd64;
    std::wstring icon_generic;

    enum class AutorunSection : uint8_t { Other, Arm64, Amd64, Generic };
    AutorunSection cur_section = AutorunSection::Other;

    size_t pos = 0;
    while (pos < content.size()) {
        size_t end = content.find(L'\n', pos);
        if (end == std::wstring::npos) {
            end = content.size();
        }
        std::wstring_view line = TrimWideSv(std::wstring_view(content).substr(pos, end - pos));
        pos = (end < content.size()) ? (end + 1) : content.size();
        if (line.empty() || line.front() == L';' || line.front() == L'#') {
            continue;
        }
        if (line.front() == L'[' && line.back() == L']') {
            const std::wstring_view sec = TrimWideSv(line.substr(1, line.size() - 2));
            if (EqualsIgnoreCaseW(sec, L"AutoRun.Arm64")) {
                cur_section = AutorunSection::Arm64;
            } else if (EqualsIgnoreCaseW(sec, L"AutoRun.Amd64")) {
                cur_section = AutorunSection::Amd64;
            } else if (EqualsIgnoreCaseW(sec, L"AutoRun")) {
                cur_section = AutorunSection::Generic;
            } else {
                cur_section = AutorunSection::Other;
            }
            continue;
        }
        if (cur_section == AutorunSection::Other) {
            continue;
        }
        const size_t eq = line.find(L'=');
        if (eq == std::wstring_view::npos) {
            continue;
        }
        const std::wstring_view key = TrimWideSv(line.substr(0, eq));
        const std::wstring_view val = TrimWideSv(line.substr(eq + 1));
        if (!EqualsIgnoreCaseW(key, L"icon") || val.empty()) {
            continue;
        }
        if (cur_section == AutorunSection::Arm64 && icon_arm64.empty()) {
            icon_arm64.assign(val);
        } else if (cur_section == AutorunSection::Amd64 && icon_amd64.empty()) {
            icon_amd64.assign(val);
        } else if (cur_section == AutorunSection::Generic && icon_generic.empty()) {
            icon_generic.assign(val);
        }
    }

    auto try_resolve_spec = [&](const std::wstring& raw_spec) -> bool {
        if (raw_spec.empty()) {
            return false;
        }
        std::wstring_view spec = TrimWideSv(raw_spec);
        int parsed_idx = 0;
        const size_t comma = spec.rfind(L',');
        if (comma != std::wstring_view::npos) {
            const std::wstring_view idx_sv = TrimWideSv(spec.substr(comma + 1));
            if (!idx_sv.empty()) {
                wchar_t* end_ptr = nullptr;
                const std::wstring idx_str(idx_sv);
                const long v = std::wcstol(idx_str.c_str(), &end_ptr, 10);
                if (end_ptr != nullptr && *end_ptr == L'\0') {
                    parsed_idx = static_cast<int>(v);
                    spec = TrimWideSv(spec.substr(0, comma));
                }
            }
        }
        if (spec.size() >= 2 && spec.front() == L'"' && spec.back() == L'"') {
            spec = TrimWideSv(spec.substr(1, spec.size() - 2));
        }
        if (spec.empty()) {
            return false;
        }

        // Security guard: strictly disallow UNC, parent directory traversal, or escaping the volume.
        if (spec.starts_with(L"\\\\") || spec.starts_with(L"//") ||
            spec.find(L"..") != std::wstring_view::npos) {
            return false;
        }
        std::wstring resolved;
        if (spec.size() >= 2 && spec[1] == L':') {
            if (static_cast<wchar_t>(std::towupper(spec[0])) != drive_letter) {
                return false;
            }
            resolved.assign(spec);
        } else {
            while (!spec.empty() && (spec.front() == L'\\' || spec.front() == L'/')) {
                spec.remove_prefix(1);
            }
            if (spec.empty()) {
                return false;
            }
            resolved = drive_root;
            resolved.append(spec);
        }
        for (wchar_t& ch : resolved) {
            if (ch == L'/') {
                ch = L'\\';
            }
        }

        const DWORD target_attrs = ::GetFileAttributesW(
            FileSystemUtils::ToExtendedLengthPath(resolved).c_str());
        if (target_attrs == INVALID_FILE_ATTRIBUTES ||
            (target_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return false;
        }
        out_icon_file = std::move(resolved);
        out_icon_index = parsed_idx;
        return true;
    };

#if defined(_M_ARM64)
    if (try_resolve_spec(icon_arm64)) return true;
    if (try_resolve_spec(icon_amd64)) return true;
    if (try_resolve_spec(icon_generic)) return true;
#else
    if (try_resolve_spec(icon_amd64)) return true;
    if (try_resolve_spec(icon_generic)) return true;
    if (try_resolve_spec(icon_arm64)) return true;
#endif
    return false;
}

[[nodiscard]] bool PathExistsOnDriveFast(
    wchar_t drive_letter,
    std::wstring_view rel_path,
    bool expect_dir = false) noexcept {
    std::wstring full = {drive_letter, L':', L'\\'};
    full.append(rel_path);
    const DWORD attrs = ::GetFileAttributesW(full.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    return expect_dir ? ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
                      : ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

[[nodiscard]] bool IsBootableUsbVolumeFast(
    wchar_t drive_letter,
    bool& out_has_windows_setup) noexcept {
    out_has_windows_setup = false;

    const bool has_boot_wim = PathExistsOnDriveFast(drive_letter, L"sources\\boot.wim");
    const bool has_bootmgr =
        PathExistsOnDriveFast(drive_letter, L"bootmgr") ||
        PathExistsOnDriveFast(drive_letter, L"bootmgr.efi");
    const bool has_efi_boot =
        PathExistsOnDriveFast(drive_letter, L"efi\\boot\\bootx64.efi") ||
        PathExistsOnDriveFast(drive_letter, L"efi\\boot\\bootaa64.efi") ||
        PathExistsOnDriveFast(drive_letter, L"efi\\boot\\bootia32.efi");

    if (PathExistsOnDriveFast(drive_letter, L"setup.exe") &&
        (has_boot_wim || has_bootmgr || has_efi_boot)) {
        out_has_windows_setup = true;
        return true;
    }

    if (has_efi_boot || has_bootmgr ||
        PathExistsOnDriveFast(drive_letter, L"efi\\microsoft\\boot\\bcd") ||
        PathExistsOnDriveFast(drive_letter, L"ventoy", true) ||
        PathExistsOnDriveFast(drive_letter, L"boot\\grub\\grub.cfg") ||
        PathExistsOnDriveFast(drive_letter, L"isolinux\\isolinux.cfg") ||
        PathExistsOnDriveFast(drive_letter, L"syslinux.cfg")) {
        return true;
    }

    return false;
}

[[nodiscard]] bool HasFolderPreviewVisibleContent(const std::wstring& folder_path) noexcept {
    if (folder_path.empty()) {
        return false;
    }
    std::wstring pattern = FileSystemUtils::ToExtendedLengthPath(folder_path);
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern.push_back(L'\\');
    }
    pattern.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = ::FindFirstFileExW(
        pattern.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool has_visible = false;
    do {
        const std::wstring_view name(fd.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0) {
            continue;
        }
        if (EqualsIgnoreCaseW(name, L"desktop.ini") ||
            EqualsIgnoreCaseW(name, L"thumbs.db")) {
            continue;
        }
        has_visible = true;
        break;
    } while (::FindNextFileW(hFind, &fd) != FALSE);

    ::FindClose(hFind);
    return has_visible;
}

[[nodiscard]] bool IsCorruptedFolderThumbnailBitmap(const core::CpuBitmapData& bmp) noexcept {
    if (!bmp.IsValid() || bmp.width < 16u || bmp.height < 16u || bmp.stride < bmp.width * 4u) {
        return false;
    }

    const uint32_t w = bmp.width;
    const uint32_t h = bmp.height;
    const auto pixel_at = [&](uint32_t x, uint32_t y) noexcept -> const uint8_t* {
        return bmp.pixels_pbgra.data() + static_cast<size_t>(y) * bmp.stride + static_cast<size_t>(x) * 4u;
    };
    const auto is_opaque_near_black = [](const uint8_t* p) noexcept -> bool {
        return p[3] >= 250u && p[0] <= 8u && p[1] <= 8u && p[2] <= 8u;
    };

    // 1. Opaque solid-black background (poisoned Windows thumbcache WTSAT_RGB folder entry).
    // Legitimate Windows folder icons and folder thumbnails always have transparent corners.
    if (is_opaque_near_black(pixel_at(0u, 0u)) &&
        is_opaque_near_black(pixel_at(w - 1u, 0u)) &&
        is_opaque_near_black(pixel_at(0u, h - 1u)) &&
        is_opaque_near_black(pixel_at(w - 1u, h - 1u))) {
        uint32_t border_total = 0u;
        uint32_t border_black = 0u;
        for (uint32_t x = 0u; x < w; ++x) {
            border_total += 2u;
            if (is_opaque_near_black(pixel_at(x, 0u))) ++border_black;
            if (is_opaque_near_black(pixel_at(x, h - 1u))) ++border_black;
        }
        for (uint32_t y = 1u; y + 1u < h; ++y) {
            border_total += 2u;
            if (is_opaque_near_black(pixel_at(0u, y))) ++border_black;
            if (is_opaque_near_black(pixel_at(w - 1u, y))) ++border_black;
        }
        if (border_total > 0u && border_black * 100u >= border_total * 60u) {
            return true;
        }
    }

    // 2. Degenerate miniature folder icon centered inside an oversized transparent canvas
    // (e.g. 8x6 in 48x48 or 14x11 / 28x23 in 96x96 from poisoned Windows thumbcache entries).
    // Legitimate Windows folder thumbnails/icons span ~88% width x ~70% height of the canvas.
    uint32_t min_x = w;
    uint32_t min_y = h;
    uint32_t max_x = 0u;
    uint32_t max_y = 0u;
    bool any_visible = false;
    for (uint32_t y = 0u; y < h; ++y) {
        const uint8_t* row = bmp.pixels_pbgra.data() + static_cast<size_t>(y) * bmp.stride;
        for (uint32_t x = 0u; x < w; ++x) {
            if (row[x * 4u + 3u] >= 16u) {
                any_visible = true;
                if (x < min_x) min_x = x;
                if (y < min_y) min_y = y;
                if (x > max_x) max_x = x;
                if (y > max_y) max_y = y;
            }
        }
    }
    if (!any_visible) {
        return true;
    }

    const uint32_t span_w = max_x - min_x + 1u;
    const uint32_t span_h = max_y - min_y + 1u;
    return (span_w * 100u < w * 65u) && (span_h * 100u < h * 60u);
}

[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractFreshFolderThumbnailViaThumbnailCache(
    const std::wstring& folder_path,
    uint32_t size_px) {
    if (folder_path.empty()) {
        return std::nullopt;
    }
    Microsoft::WRL::ComPtr<IShellItem> shell_item;
    if (FAILED(::SHCreateItemFromParsingName(
            folder_path.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) ||
        !shell_item) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<IThumbnailCache> thumb_cache;
    if (FAILED(::CoCreateInstance(
            CLSID_LocalThumbnailCache,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&thumb_cache))) ||
        !thumb_cache) {
        return std::nullopt;
    }

    Microsoft::WRL::ComPtr<ISharedBitmap> shared_bmp;
    WTS_CACHEFLAGS cache_flags = WTS_DEFAULT;
    const HRESULT hr = thumb_cache->GetThumbnail(
        shell_item.Get(),
        size_px,
        WTS_FORCEEXTRACTION | WTS_SCALETOREQUESTEDSIZE,
        &shared_bmp,
        &cache_flags,
        nullptr);
    if (FAILED(hr) || !shared_bmp) {
        return std::nullopt;
    }

    WTS_ALPHATYPE alpha_type = WTSAT_UNKNOWN;
    if (SUCCEEDED(shared_bmp->GetFormat(&alpha_type)) && alpha_type == WTSAT_RGB) {
        return std::nullopt;
    }

    HBITMAP hbmp = nullptr;
    if (FAILED(shared_bmp->GetSharedBitmap(&hbmp)) || hbmp == nullptr) {
        return std::nullopt;
    }

    auto conv = IconExtractionPipeline::ConvertHBitmapToCpuPixels(hbmp, size_px, false);
    if (conv.IsOk() && conv.Value().IsValid() && !IsCorruptedFolderThumbnailBitmap(conv.Value())) {
        return std::move(conv.Value());
    }
    return std::nullopt;
}

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractModuleIconCpuBitmapSync(
    const std::wstring& module_or_image_path,
    int icon_index,
    uint32_t target_size_px) {
    if (module_or_image_path.empty() || target_size_px == 0) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::InvalidArgument, L"Empty module icon path or zero target size");
    }
    ScopedComInit com_init;
    os::ScopedThreadErrorMode err_guard{};
    const uint32_t size_px = (std::clamp)(target_size_px, 16u, 256u);
    if (auto pixels = ExtractIconPixelsFromFileAndIndex(module_or_image_path, icon_index, size_px);
        pixels.has_value() && pixels->IsValid()) {
        return Result<core::CpuBitmapData>::Ok(std::move(*pixels));
    }
    return Result<core::CpuBitmapData>::Err(ErrorCode::NotFound, L"Failed to extract module icon");
}

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractIconCpuBitmapSync(
    const IconExtractionRequest& req) {
    ScopedComInit com_init;
    os::ScopedThreadErrorMode err_guard{};
    const uint32_t size_px = (std::clamp)(req.target_size_px, 16u, 256u);

    // 1. Virtual Nodes (This PC, Recycle Bin Empty/Full, User's Files, Network)
    if (req.item_kind == ShellItemKind::VirtualRecycleBin ||
        req.path_or_aumid == kVirtualPathRecycleBin ||
        req.path_or_aumid == kClsidRecycleBin) {
        const SHSTOCKICONID stock_id =
            req.is_recycle_bin_empty ? SIID_RECYCLER : SIID_RECYCLERFULL;
        auto stock_res = ExtractStockIconPixels(stock_id, size_px);
        if (stock_res.IsOk()) {
            return stock_res;
        }
    } else if (req.item_kind == ShellItemKind::VirtualThisPc ||
               req.path_or_aumid == kVirtualPathThisPc ||
               req.path_or_aumid == kClsidThisPc) {
        if (auto res = ExtractViaShellItemImageFactory(kClsidThisPc, size_px, false, false); res.IsOk()) {
            return res;
        }
        if (auto res = ExtractStockIconPixels(SIID_DESKTOPPC, size_px); res.IsOk()) {
            return res;
        }
    } else if (req.item_kind == ShellItemKind::VirtualNetwork ||
               req.path_or_aumid == kVirtualPathNetwork ||
               req.path_or_aumid == kClsidNetwork) {
        if (auto res = ExtractViaShellItemImageFactory(kClsidNetwork, size_px, false, false); res.IsOk()) {
            return res;
        }
        if (auto res = ExtractStockIconPixels(SIID_MYNETWORK, size_px); res.IsOk()) {
            return res;
        }
    } else if (req.item_kind == ShellItemKind::VirtualUserFolder ||
               req.path_or_aumid == kVirtualPathUserFiles ||
               req.path_or_aumid == kClsidUserFiles) {
        if (auto res = ExtractViaShellItemImageFactory(kClsidUserFiles, size_px, false, false); res.IsOk()) {
            return res;
        }
        if (auto res = ExtractStockIconPixels(SIID_FOLDERFRONT, size_px); res.IsOk()) {
            return res;
        }
    } else if (req.item_kind == ShellItemKind::VirtualLinux ||
               IsLinuxWslRootPath(req.path_or_aumid)) {
        wchar_t sys_dir[MAX_PATH]{};
        const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
        const std::wstring wsl_exe =
            (sys_len > 0 && sys_len < MAX_PATH)
                ? (std::wstring(sys_dir, sys_len) + L"\\wsl.exe")
                : L"C:\\Windows\\System32\\wsl.exe";
        if (auto wsl_bmp = ExtractIconPixelsFromFileAndIndex(wsl_exe, 0, size_px);
            wsl_bmp.has_value() && wsl_bmp->IsValid()) {
            return Result<core::CpuBitmapData>::Ok(std::move(*wsl_bmp));
        }
        wchar_t pf_dir[MAX_PATH]{};
        const DWORD pf_len = ::GetEnvironmentVariableW(L"ProgramFiles", pf_dir, MAX_PATH);
        const std::wstring store_wsl_exe =
            (pf_len > 0 && pf_len < MAX_PATH)
                ? (std::wstring(pf_dir, pf_len) + L"\\WSL\\wsl.exe")
                : L"C:\\Program Files\\WSL\\wsl.exe";
        if (auto wsl_bmp = ExtractIconPixelsFromFileAndIndex(store_wsl_exe, 0, size_px);
            wsl_bmp.has_value() && wsl_bmp->IsValid()) {
            return Result<core::CpuBitmapData>::Ok(std::move(*wsl_bmp));
        }
        // Always terminate VirtualLinux here so it never falls through to UNC/Shell network probing.
        return ExtractStockIconPixels(SIID_WORLD, size_px);
    } else if (std::wstring ns_clsid;
               ThisPcNamespaceManager::TryParseIconRequestPath(req.path_or_aumid, ns_clsid)) {
        const auto ns_entry = ThisPcNamespaceManager::FindCachedByClsid(ns_clsid);
        if (ns_entry.has_value()) {
            if (!ns_entry->icon_resource.empty()) {
                std::wstring icon_file;
                int icon_idx = 0;
                if (CloudSyncRootManager::ParseIconResourceLocation(
                        ns_entry->icon_resource, icon_file, icon_idx)) {
                    if (auto ns_bmp = ExtractIconPixelsFromFileAndIndex(icon_file, icon_idx, size_px);
                        ns_bmp.has_value() && ns_bmp->IsValid()) {
                        CompositeOverlaysInPlace(*ns_bmp, req.overlay_flags);
                        return Result<core::CpuBitmapData>::Ok(std::move(*ns_bmp));
                    }
                }
            }
            if (ns_entry->kind == ThisPcNamespaceKind::FolderBacked) {
                if (!ns_entry->target_folder_path.empty()) {
                    if (auto folder_res = ExtractViaShellItemImageFactory(
                            ns_entry->target_folder_path, size_px, false, false);
                        folder_res.IsOk()) {
                        CompositeOverlaysInPlace(folder_res.Value(), req.overlay_flags);
                        return folder_res;
                    }
                }
                return ExtractStockIconPixels(SIID_FOLDER, size_px);
            }
            if (!ns_entry->open_exe_path.empty()) {
                if (auto exe_bmp = ExtractIconPixelsFromFileAndIndex(ns_entry->open_exe_path, 0, size_px);
                    exe_bmp.has_value() && exe_bmp->IsValid()) {
                    CompositeOverlaysInPlace(*exe_bmp, req.overlay_flags);
                    return Result<core::CpuBitmapData>::Ok(std::move(*exe_bmp));
                }
            }
        }
        return ExtractStockIconPixels(SIID_APPLICATION, size_px);
    } else if (std::wstring wpd_dev_token;
               PortableDeviceManager::TryParseDeviceIconRequestPath(req.path_or_aumid, wpd_dev_token)) {
        uint32_t dev_type = 0;
        if (const auto info = PortableDeviceManager::FindCachedByToken(wpd_dev_token); info.has_value()) {
            dev_type = info->device_type;
        }
        if (dev_type == 1) { // WPD_DEVICE_TYPE_CAMERA
            return ExtractStockIconPixels(SIID_DEVICECAMERA, size_px);
        }
        if (dev_type == 2) { // WPD_DEVICE_TYPE_MEDIA_PLAYER
            return ExtractStockIconPixels(SIID_DEVICEAUDIOPLAYER, size_px);
        }
        if (dev_type == 4) { // WPD_DEVICE_TYPE_VIDEO
            return ExtractStockIconPixels(SIID_DEVICEVIDEOCAMERA, size_px);
        }
        // Standard Win11 WPD class icon (%SystemRoot%\System32\wpd_ci.dll,-100) for phones & portable devices.
        std::wstring wpd_icon_file;
        int wpd_icon_idx = 0;
        if (CloudSyncRootManager::ParseIconResourceLocation(
                L"%SystemRoot%\\System32\\wpd_ci.dll,-100", wpd_icon_file, wpd_icon_idx)) {
            if (auto dev_bmp = ExtractIconPixelsFromFileAndIndex(wpd_icon_file, wpd_icon_idx, size_px);
                dev_bmp.has_value() && dev_bmp->IsValid()) {
                CompositeOverlaysInPlace(*dev_bmp, req.overlay_flags);
                return Result<core::CpuBitmapData>::Ok(std::move(*dev_bmp));
            }
        }
        return ExtractStockIconPixels(SIID_MOBILEPC, size_px);
    } else if (bool wpd_storage_removable = false;
               PortableDeviceManager::TryParseStorageIconRequestPath(req.path_or_aumid, wpd_storage_removable)) {
        return ExtractStockIconPixels(wpd_storage_removable ? SIID_DRIVEREMOVE : SIID_DRIVEFIXED, size_px);
    } else if (PortableDeviceParsedPath wpd_parsed{};
               PortableDeviceManager::TryParsePath(req.path_or_aumid, wpd_parsed)) {
        if (wpd_parsed.is_device_root) {
            uint32_t dev_type = 0;
            if (const auto info = PortableDeviceManager::FindCachedByToken(wpd_parsed.device_token);
                info.has_value()) {
                dev_type = info->device_type;
            }
            if (dev_type == 1) { // WPD_DEVICE_TYPE_CAMERA
                return ExtractStockIconPixels(SIID_DEVICECAMERA, size_px);
            }
            if (dev_type == 2) { // WPD_DEVICE_TYPE_MEDIA_PLAYER
                return ExtractStockIconPixels(SIID_DEVICEAUDIOPLAYER, size_px);
            }
            if (dev_type == 4) { // WPD_DEVICE_TYPE_VIDEO
                return ExtractStockIconPixels(SIID_DEVICEVIDEOCAMERA, size_px);
            }
            std::wstring wpd_icon_file;
            int wpd_icon_idx = 0;
            if (CloudSyncRootManager::ParseIconResourceLocation(
                    L"%SystemRoot%\\System32\\wpd_ci.dll,-100", wpd_icon_file, wpd_icon_idx)) {
                if (auto dev_bmp = ExtractIconPixelsFromFileAndIndex(wpd_icon_file, wpd_icon_idx, size_px);
                    dev_bmp.has_value() && dev_bmp->IsValid()) {
                    CompositeOverlaysInPlace(*dev_bmp, req.overlay_flags);
                    return Result<core::CpuBitmapData>::Ok(std::move(*dev_bmp));
                }
            }
            return ExtractStockIconPixels(SIID_MOBILEPC, size_px);
        }
        if (wpd_parsed.is_storage_root) {
            return ExtractStockIconPixels(SIID_DRIVEFIXED, size_px);
        }
        if (req.item_kind == ShellItemKind::Directory) {
            return ExtractStockIconPixels(SIID_FOLDER, size_px);
        }
        // Optional fast embedded MTP/PTP thumbnail for media files without downloading full payloads.
        if (req.allow_content_thumbnail && !wpd_parsed.segments.empty()) {
            const std::wstring_view ext = ExtractPathExtensionView(wpd_parsed.segments.back());
            const bool is_media_thumb =
                EqualsIgnoreCaseW(ext, L".jpg") || EqualsIgnoreCaseW(ext, L".jpeg") ||
                EqualsIgnoreCaseW(ext, L".png") || EqualsIgnoreCaseW(ext, L".bmp") ||
                EqualsIgnoreCaseW(ext, L".webp") || EqualsIgnoreCaseW(ext, L".heic") ||
                EqualsIgnoreCaseW(ext, L".mp4") || EqualsIgnoreCaseW(ext, L".mov") ||
                EqualsIgnoreCaseW(ext, L".mkv");
            if (is_media_thumb) {
                std::vector<uint8_t> thumb_bytes;
                if (PortableDeviceManager::ExtractObjectThumbnailBytes(req.path_or_aumid, thumb_bytes) &&
                    !thumb_bytes.empty()) {
                    auto wic_res = core::TextureResourcePool::DecodeWicMemoryToCpuPixels(
                        thumb_bytes.data(), thumb_bytes.size(), size_px, size_px);
                    if (wic_res.IsOk() && wic_res.Value().IsValid()) {
                        CompositeOverlaysInPlace(wic_res.Value(), req.overlay_flags);
                        return wic_res;
                    }
                }
            }
        }
        // Zero-I/O extension icon lookup via SHGFI_USEFILEATTRIBUTES.
        const std::wstring& leaf = wpd_parsed.segments.back();
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                leaf.c_str(),
                FILE_ATTRIBUTE_NORMAL,
                &sfi,
                sizeof(sfi),
                SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
            if (auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px); conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), req.overlay_flags);
                return conv;
            }
        }
        return ExtractStockIconPixels(SIID_DOCNOASSOC, size_px);
    } else if (CloudSyncRootInfo sync_root{};
               CloudSyncRootManager::IsExactSyncRootPath(req.path_or_aumid, &sync_root) &&
               !sync_root.icon_resource.empty()) {
        std::wstring icon_file;
        int icon_idx = 0;
        if (CloudSyncRootManager::ParseIconResourceLocation(
                sync_root.icon_resource, icon_file, icon_idx)) {
            if (auto root_bmp = ExtractIconPixelsFromFileAndIndex(icon_file, icon_idx, size_px);
                root_bmp.has_value() && root_bmp->IsValid()) {
                CompositeOverlaysInPlace(*root_bmp, req.overlay_flags);
                return Result<core::CpuBitmapData>::Ok(std::move(*root_bmp));
            }
        }
    } else if (IsLinuxWslDistroRootPath(req.path_or_aumid)) {
        // Resolve the native network-share folder icon (imageres.dll,-143 on Win11) via
        // SHGFI_USEFILEATTRIBUTES: zero WSL2 VM wakeup and skips failing IShellItemImageFactory.
        const std::wstring canonical = CanonicalizeLinuxWslPath(req.path_or_aumid);
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                canonical.c_str(),
                FILE_ATTRIBUTE_DIRECTORY,
                &sfi,
                sizeof(sfi),
                SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
            if (auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px); conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), req.overlay_flags);
                return conv;
            }
        }
    } else if (IsUncHostRootPath(req.path_or_aumid)) {
        // Resolve the native server icon via SHGFI_USEFILEATTRIBUTES (0ms, zero network I/O)
        // so unreachable hosts never stall IShellItemImageFactory or fall back to generic folders.
        const std::wstring canonical = CanonicalizeUncHostRootPath(req.path_or_aumid);
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                canonical.c_str(),
                FILE_ATTRIBUTE_DIRECTORY,
                &sfi,
                sizeof(sfi),
                SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
            if (auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px); conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), req.overlay_flags);
                return conv;
            }
        }
        return ExtractStockIconPixels(SIID_SERVER, size_px);
    } else if (IsUncShareRootPath(req.path_or_aumid)) {
        // Resolve the native shared-folder icon via SHGFI_USEFILEATTRIBUTES (0ms, zero SMB I/O).
        std::wstring canonical;
        if (!TryParseUncShareRootPath(req.path_or_aumid, nullptr, nullptr, &canonical)) {
            canonical = req.path_or_aumid;
        }
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(
                canonical.c_str(),
                FILE_ATTRIBUTE_DIRECTORY,
                &sfi,
                sizeof(sfi),
                SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
            if (auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px); conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), req.overlay_flags);
                return conv;
            }
        }
        return ExtractStockIconPixels(SIID_FOLDER, size_px);
    } else if (req.item_kind == ShellItemKind::VirtualControlPanel ||
               IsControlPanelVirtualPath(req.path_or_aumid) ||
               IsControlPanelExecutablePath(req.path_or_aumid)) {
        if (auto res = ExtractViaShellItemImageFactory(kClsidControlPanel, size_px, false, false); res.IsOk()) {
            return res;
        }
        if (auto res = ExtractViaShellItemImageFactory(kVirtualPathControlPanel, size_px, false, false);
            res.IsOk()) {
            return res;
        }
        wchar_t sys_dir[MAX_PATH]{};
        const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
        const std::wstring ctrl_exe =
            (sys_len > 0 && sys_len < MAX_PATH)
                ? (std::wstring(sys_dir, sys_len) + L"\\control.exe")
                : L"C:\\Windows\\System32\\control.exe";
        HICON hicon = nullptr;
        if (SUCCEEDED(::SHDefExtractIconW(ctrl_exe.c_str(), 0, 0, &hicon, nullptr, size_px)) &&
            hicon != nullptr) {
            auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
            ::DestroyIcon(hicon);
            if (conv.IsOk()) {
                return conv;
            }
        }
    } else if (EqualsIgnoreCaseW(req.path_or_aumid, kSettingsAumid) ||
               EqualsIgnoreCaseW(req.path_or_aumid, kSettingsTargetUri)) {
        const std::wstring unplated_png =
            ResolveUnplatedUwpLogoPath(kNativeSettingsAppsFolderPath, size_px);
        if (!unplated_png.empty()) {
            if (auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                    unplated_png, size_px, size_px);
                wic_res.IsOk()) {
                return wic_res;
            }
        }
        wchar_t win_dir[MAX_PATH]{};
        const UINT win_len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
        const std::wstring fallback_png =
            ((win_len > 0 && win_len < MAX_PATH) ? std::wstring(win_dir, win_len) : L"C:\\Windows") +
            L"\\ImmersiveControlPanel\\images\\logo.targetsize-256_altform-unplated.png";
        if (auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                fallback_png, size_px, size_px);
            wic_res.IsOk()) {
            return wic_res;
        }
        if (auto res = ExtractViaShellItemImageFactory(
                kNativeSettingsAppsFolderPath, size_px, true, false);
            res.IsOk()) {
            return res;
        }
    }

    IconOverlayFlags effective_overlays = req.overlay_flags;

    // Helper: detect URI scheme strings (e.g., "https://...", "ms-settings:...", "steam://..."),
    // excluding "shell:" namespace paths, drive paths ("C:\..."), and UNC paths.
    const auto is_non_shell_uri_scheme = [](std::wstring_view s) noexcept -> bool {
        if (s.empty() || s.starts_with(L"\\\\") || s.starts_with(L"//") ||
            StartsWithIgnoreCaseW(s, L"shell:")) {
            return false;
        }
        if (s.size() >= 2 && std::iswalpha(s[0]) != 0 && s[1] == L':') {
            return false;
        }
        const size_t colon = s.find(L':');
        if (colon == std::wstring_view::npos || colon < 2 || !std::iswalpha(s[0])) {
            return false;
        }
        for (size_t i = 1; i < colon; ++i) {
            const wchar_t c = s[i];
            if (!std::iswalnum(c) && c != L'+' && c != L'-' && c != L'.') {
                return false;
            }
        }
        return true;
    };

    // 2. UWP App / AppsFolder item by AUMID ("shell:AppsFolder\<AUMID>")
    if (req.is_uwp_aumid ||
        StartsWithIgnoreCaseW(req.path_or_aumid, L"shell:AppsFolder\\") ||
        (!is_non_shell_uri_scheme(req.path_or_aumid) &&
         req.path_or_aumid.find(L'!') != std::wstring::npos &&
         req.path_or_aumid.find(L":\\") == std::wstring::npos &&
         !req.path_or_aumid.starts_with(L"\\\\"))) {
        std::wstring aumid_parsing = req.path_or_aumid;
        if (!StartsWithIgnoreCaseW(aumid_parsing, L"shell:AppsFolder\\")) {
            aumid_parsing = L"shell:AppsFolder\\" + aumid_parsing;
        }
        const std::wstring unplated_png = ResolveUnplatedUwpLogoPath(aumid_parsing, size_px);
        if (!unplated_png.empty()) {
            auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                unplated_png, size_px, size_px);
            if (wic_res.IsOk()) {
                CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                return wic_res;
            }
        }
        // Fallback: allow_thumbnail=true omits SIIGBF_ICONONLY first (returning an unplated
        // transparent icon on Win11 24H2+) and retries SIIGBF_ICONONLY internally if needed.
        if (auto res = ExtractViaShellItemImageFactory(aumid_parsing, size_px, true, false);
            res.IsOk()) {
            CompositeOverlaysInPlace(res.Value(), effective_overlays);
            return res;
        }
    }

    // 2.5. Raw URI scheme (e.g., "https://...", "ms-settings:...", "steam://...")
    if (is_non_shell_uri_scheme(req.path_or_aumid)) {
        if (StartsWithIgnoreCaseW(req.path_or_aumid, L"ms-settings:")) {
            const std::wstring settings_png = ResolveUnplatedUwpLogoPath(
                kNativeSettingsAppsFolderPath, size_px);
            if (!settings_png.empty()) {
                auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                    settings_png, size_px, size_px);
                if (wic_res.IsOk()) {
                    CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                    return wic_res;
                }
            }
            wchar_t win_dir[MAX_PATH]{};
            const UINT win_len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
            const std::wstring fallback_png =
                ((win_len > 0 && win_len < MAX_PATH) ? std::wstring(win_dir, win_len) : L"C:\\Windows") +
                L"\\ImmersiveControlPanel\\images\\logo.targetsize-256_altform-unplated.png";
            if (auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                    fallback_png, size_px, size_px);
                wic_res.IsOk()) {
                CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                return wic_res;
            }
            if (auto settings_res = ExtractViaShellItemImageFactory(
                    kNativeSettingsAppsFolderPath,
                    size_px,
                    true,
                    false);
                settings_res.IsOk()) {
                CompositeOverlaysInPlace(settings_res.Value(), effective_overlays);
                return settings_res;
            }
        }
        auto url_fallback = ExtractCachedTypeIconByAttributes(L"shortcut.url", FILE_ATTRIBUTE_NORMAL, size_px);
        if (url_fallback.IsOk()) {
            CompositeOverlaysInPlace(url_fallback.Value(), effective_overlays);
            return url_fallback;
        }
        auto stock_url = ExtractStockIconPixels(SIID_WORLD, size_px);
        if (stock_url.IsOk()) {
            CompositeOverlaysInPlace(stock_url.Value(), effective_overlays);
        }
        return stock_url;
    }

    // 3. .url Internet / Steam Game Shortcut: bounded 64KB in-memory parse; NEVER hand off to url.dll!
    //    Any remote IconFile is 100% blocked and falls back directly to cached local .url icon.
    if (req.item_kind == ShellItemKind::ShortcutUrl ||
        EndsWithIgnoreCaseW(req.path_or_aumid, L".url")) {
        ParsedUrlShortcut parsed_url{};
        if (ParseUrlFileBounded(req.path_or_aumid, parsed_url) &&
            !parsed_url.icon_file.empty() &&
            !parsed_url.icon_is_remote) {
            const std::wstring icon_ext = FileSystemUtils::ToExtendedLengthPath(parsed_url.icon_file);
            const DWORD icon_attrs = ::GetFileAttributesW(icon_ext.c_str());
            if (icon_attrs != INVALID_FILE_ATTRIBUTES && !IsCloudPlaceholderAttributes(icon_attrs)) {
                if (EndsWithIgnoreCaseW(parsed_url.icon_file, L".ico") ||
                    EndsWithIgnoreCaseW(parsed_url.icon_file, L".png") ||
                    EndsWithIgnoreCaseW(parsed_url.icon_file, L".bmp")) {
                    auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                        parsed_url.icon_file, size_px, size_px);
                    if (wic_res.IsOk()) {
                        CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                        return wic_res;
                    }
                }
                HICON hicon_large = nullptr;
                if (SUCCEEDED(::SHDefExtractIconW(
                        parsed_url.icon_file.c_str(),
                        parsed_url.icon_index,
                        0,
                        &hicon_large,
                        nullptr,
                        size_px)) &&
                    hicon_large != nullptr) {
                    auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon_large, size_px);
                    ::DestroyIcon(hicon_large);
                    if (conv.IsOk()) {
                        CompositeOverlaysInPlace(conv.Value(), effective_overlays);
                        return conv;
                    }
                }
            }
        }

        // Safe zero-network fallback for .url (never calls SHCreateItemFromParsingName on the .url file)
        auto url_fallback = ExtractCachedTypeIconByAttributes(L"shortcut.url", FILE_ATTRIBUTE_NORMAL, size_px);
        if (url_fallback.IsOk()) {
            CompositeOverlaysInPlace(url_fallback.Value(), effective_overlays);
            return url_fallback;
        }
        auto stock_url = ExtractStockIconPixels(SIID_WORLD, size_px);
        if (stock_url.IsOk()) {
            CompositeOverlaysInPlace(stock_url.Value(), effective_overlays);
        }
        return stock_url;
    }

    // 4. .lnk Binary Shortcut: pure in-memory [MS-SHLLINK] parse (never calls IShellLink::Resolve or IExtractIcon)
    if (req.item_kind == ShellItemKind::ShortcutLnk ||
        EndsWithIgnoreCaseW(req.path_or_aumid, L".lnk")) {
        ParsedBinaryLnk parsed_lnk{};
        if (ParseLnkBinaryInMemory(req.path_or_aumid, parsed_lnk)) {
            if (parsed_lnk.run_as_admin && !req.suppress_auto_overlays) {
                effective_overlays = effective_overlays | IconOverlayFlags::UacShield;
            }

            const RemotePathAnalysis lnk_loc_rem = AnalyzePathRemoteCharacteristics(req.path_or_aumid);
            const RemotePathAnalysis icon_rem = AnalyzePathRemoteCharacteristics(parsed_lnk.icon_location);
            const RemotePathAnalysis target_rem = AnalyzePathRemoteCharacteristics(parsed_lnk.target_path);

            auto return_cached_lnk_fallback = [&]() -> Result<core::CpuBitmapData> {
                const bool target_is_dir = (parsed_lnk.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const uint32_t fallback_attrs = target_is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
                std::wstring dummy_name = L"item.exe";
                if (!parsed_lnk.target_path.empty()) {
                    const std::wstring fname = std::filesystem::path(parsed_lnk.target_path).filename().wstring();
                    if (!fname.empty()) {
                        dummy_name = fname;
                    }
                }
                auto cached_res = ExtractCachedTypeIconByAttributes(dummy_name, fallback_attrs, size_px);
                if (cached_res.IsOk()) {
                    CompositeOverlaysInPlace(cached_res.Value(), effective_overlays);
                    return cached_res;
                }
                auto stock_res = ExtractStockIconPixels(target_is_dir ? SIID_FOLDER : SIID_APPLICATION, size_px);
                if (stock_res.IsOk()) {
                    CompositeOverlaysInPlace(stock_res.Value(), effective_overlays);
                }
                return stock_res;
            };

            // Enforce local vs same-host vs cross-host remote UNC policy:
            if (!lnk_loc_rem.is_remote) {
                // Local .lnk referencing any remote icon or remote target -> 100% skip network extraction!
                if (icon_rem.is_remote || target_rem.is_remote) {
                    return return_cached_lnk_fallback();
                }
            } else {
                // Remote share .lnk (e.g. \\ServerA\Share\app.lnk): block any cross-host reference!
                if ((icon_rem.is_remote &&
                     (lnk_loc_rem.normalized_host.empty() || icon_rem.normalized_host != lnk_loc_rem.normalized_host)) ||
                    (target_rem.is_remote &&
                     (lnk_loc_rem.normalized_host.empty() || target_rem.normalized_host != lnk_loc_rem.normalized_host))) {
                    return return_cached_lnk_fallback();
                }
            }

            // Safe custom icon extraction from parsed_lnk.icon_location
            if (!parsed_lnk.icon_location.empty()) {
                bool icon_cloud_skip = false;
                if (!icon_rem.is_remote) {
                    const DWORD ia = ::GetFileAttributesW(
                        FileSystemUtils::ToExtendedLengthPath(parsed_lnk.icon_location).c_str());
                    icon_cloud_skip = (ia == INVALID_FILE_ATTRIBUTES) || IsCloudPlaceholderAttributes(ia);
                }
                if (!icon_cloud_skip) {
                    if (!icon_rem.is_remote &&
                        (EndsWithIgnoreCaseW(parsed_lnk.icon_location, L".ico") ||
                         EndsWithIgnoreCaseW(parsed_lnk.icon_location, L".png"))) {
                        auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                            parsed_lnk.icon_location, size_px, size_px);
                        if (wic_res.IsOk()) {
                            CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                            return wic_res;
                        }
                    }
                    HICON hicon = nullptr;
                    if (SUCCEEDED(::SHDefExtractIconW(
                            parsed_lnk.icon_location.c_str(),
                            parsed_lnk.icon_index,
                            0,
                            &hicon,
                            nullptr,
                            size_px)) &&
                        hicon != nullptr) {
                        auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, size_px);
                        ::DestroyIcon(hicon);
                        if (conv.IsOk()) {
                            CompositeOverlaysInPlace(conv.Value(), effective_overlays);
                            return conv;
                        }
                    }
                }
            }

            // Safe UWP AUMID stored inside .lnk PropertyStore
            if (!parsed_lnk.aumid.empty()) {
                std::wstring aumid_parsing = parsed_lnk.aumid;
                if (!StartsWithIgnoreCaseW(aumid_parsing, L"shell:AppsFolder\\")) {
                    aumid_parsing = L"shell:AppsFolder\\" + aumid_parsing;
                }
                const std::wstring unplated_png =
                    ResolveUnplatedUwpLogoPath(aumid_parsing, size_px);
                if (!unplated_png.empty()) {
                    auto wic_res = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                        unplated_png, size_px, size_px);
                    if (wic_res.IsOk()) {
                        CompositeOverlaysInPlace(wic_res.Value(), effective_overlays);
                        return wic_res;
                    }
                }
                if (auto uwp_res = ExtractViaShellItemImageFactory(aumid_parsing, size_px, true, false);
                    uwp_res.IsOk()) {
                    CompositeOverlaysInPlace(uwp_res.Value(), effective_overlays);
                    return uwp_res;
                }
            }

            // Safe target extraction (never invokes IShellLink::Resolve on the .lnk itself)
            if (!parsed_lnk.target_path.empty()) {
                bool target_cloud = false;
                if (!target_rem.is_remote && !parsed_lnk.target_path.starts_with(L"::{")) {
                    const DWORD ta = ::GetFileAttributesW(
                        FileSystemUtils::ToExtendedLengthPath(parsed_lnk.target_path).c_str());
                    if (ta == INVALID_FILE_ATTRIBUTES) {
                        return return_cached_lnk_fallback();
                    }
                    target_cloud = IsCloudPlaceholderAttributes(ta);
                }
                const std::wstring clean_lnk_target =
                    FileSystemUtils::StripExtendedLengthPrefix(parsed_lnk.target_path);
                if (!target_rem.is_remote && !target_cloud) {
                    if (auto direct_bmp = TryExtractDirectEmbeddedIconPixels(clean_lnk_target, size_px);
                        direct_bmp.has_value()) {
                        CompositeOverlaysInPlace(*direct_bmp, effective_overlays);
                        return Result<core::CpuBitmapData>::Ok(std::move(*direct_bmp));
                    }
                }
                const bool lnk_allow_thumb =
                    req.allow_content_thumbnail &&
                    !target_rem.is_remote &&
                    !target_cloud &&
                    IsThumbnailCapableExtension(ExtractPathExtensionView(clean_lnk_target));
                if (auto tgt_res = ExtractViaShellItemImageFactory(
                        clean_lnk_target,
                        size_px,
                        lnk_allow_thumb,
                        target_cloud,
                        lnk_allow_thumb);
                    tgt_res.IsOk()) {
                    CompositeOverlaysInPlace(tgt_res.Value(), effective_overlays);
                    return tgt_res;
                }
            }

            return return_cached_lnk_fallback();
        }

        // Unreadable or cloud-placeholder .lnk -> zero-I/O link icon fallback
        auto lnk_fallback = ExtractCachedTypeIconByAttributes(L"shortcut.lnk", FILE_ATTRIBUTE_NORMAL, size_px);
        if (lnk_fallback.IsOk()) {
            CompositeOverlaysInPlace(lnk_fallback.Value(), effective_overlays);
            return lnk_fallback;
        }
    }

    // 5. Primary high-DPI extraction via IShellItemImageFactory with Cloud Placeholder SIIGBF_INCACHEONLY Guard
    const std::wstring clean_path = FileSystemUtils::StripExtendedLengthPrefix(req.path_or_aumid);
    const bool is_remote_file = AnalyzePathRemoteCharacteristics(clean_path).is_remote;
    const bool is_drive_root = IsDriveOrShareRootPath(clean_path);

    // 5a. Specialized local drive icons (OS system drive Windows badge, BitLocker lock/unlock/warning,
    //     autorun.inf Windows Setup / PE USB icon, and UEFI/BIOS bootable USB exclusive icon).
    //     Runs before GetFileAttributesW/IShellItemImageFactory so locked BitLocker drives and sessions
    //     without explorer.exe MountPoints2 cache still render crisp native Windows 11 drive icons.
    if (!is_remote_file && is_drive_root) {
        const wchar_t drive_letter = os::DriveStorageUtils::TryExtractDriveLetter(clean_path);
        if (drive_letter >= L'A' && drive_letter <= L'Z') {
            if (auto drive_bmp = TryExtractSpecializedDriveIconPixels(drive_letter, size_px);
                drive_bmp.has_value() && drive_bmp->IsValid()) {
                CompositeOverlaysInPlace(*drive_bmp, effective_overlays);
                return Result<core::CpuBitmapData>::Ok(std::move(*drive_bmp));
            }
        }
    }

    uint32_t effective_attrs = req.file_attributes;
    const bool is_local_physical_path =
        !is_remote_file &&
        !clean_path.starts_with(L"shell:") &&
        !clean_path.starts_with(L"::{");
    if (is_local_physical_path &&
        !is_drive_root &&
        (effective_attrs == INVALID_FILE_ATTRIBUTES || req.item_kind == ShellItemKind::Directory)) {
        const DWORD live_attrs =
            ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(clean_path).c_str());
        if (live_attrs != INVALID_FILE_ATTRIBUTES) {
            effective_attrs = live_attrs;
        }
    }

    const bool is_cloud_placeholder = IsCloudPlaceholderAttributes(effective_attrs);
    const bool is_physical_dir =
        is_local_physical_path &&
        !is_cloud_placeholder &&
        !is_drive_root &&
        (req.item_kind == ShellItemKind::Directory ||
         (effective_attrs != INVALID_FILE_ATTRIBUTES && (effective_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0));

    // Direct desktop.ini custom folder icon extraction (bypasses stale SIIGBF_ICONONLY Shell cache in Details View)
    if (is_physical_dir &&
        effective_attrs != INVALID_FILE_ATTRIBUTES &&
        (effective_attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM)) != 0) {
        if (auto custom_dir_bmp = TryExtractCustomFolderDesktopIniIconPixels(clean_path, size_px);
            custom_dir_bmp.has_value()) {
            CompositeOverlaysInPlace(*custom_dir_bmp, effective_overlays);
            return Result<core::CpuBitmapData>::Ok(std::move(*custom_dir_bmp));
        }
    }

    const bool is_regular_file =
        req.item_kind != ShellItemKind::Directory &&
        (effective_attrs == INVALID_FILE_ATTRIBUTES || (effective_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) &&
        !clean_path.starts_with(L"::{") &&
        !StartsWithIgnoreCaseW(clean_path, L"shell:") &&
        !is_drive_root;
    const std::wstring_view ext_view = is_regular_file ? ExtractPathExtensionView(clean_path) : std::wstring_view{};
    const bool wants_content_thumbnail =
        is_regular_file &&
        req.allow_content_thumbnail &&
        !is_remote_file &&
        !is_cloud_placeholder &&
        IsThumbnailCapableExtension(ext_view);

    // Check LiteShell user-bound "Always" override icon for regular non-per-instance files first,
    // unless content thumbnail extraction (e.g. image/video cover) is requested.
    if (is_regular_file && !wants_content_thumbnail) {
        if (!ext_view.empty() &&
            !EqualsIgnoreCaseW(ext_view, L".lnk") &&
            !EqualsIgnoreCaseW(ext_view, L".url") &&
            !IsPerInstanceIconExtension(ext_view)) {
            if (auto override_bmp = OpenWithManager::TryExtractOverrideTypeIconPixels(ext_view, size_px);
                override_bmp.has_value() && override_bmp->IsValid()) {
                CompositeOverlaysInPlace(*override_bmp, effective_overlays);
                return Result<core::CpuBitmapData>::Ok(std::move(*override_bmp));
            }
        }
    }

    if (!is_remote_file &&
        !is_cloud_placeholder &&
        req.item_kind != ShellItemKind::Directory &&
        effective_attrs != INVALID_FILE_ATTRIBUTES &&
        (effective_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
        !clean_path.starts_with(L"::{") &&
        !StartsWithIgnoreCaseW(clean_path, L"shell:")) {
        if (auto direct_bmp = TryExtractDirectEmbeddedIconPixels(clean_path, size_px);
            direct_bmp.has_value()) {
            CompositeOverlaysInPlace(*direct_bmp, effective_overlays);
            return Result<core::CpuBitmapData>::Ok(std::move(*direct_bmp));
        }
    }

    bool factory_allow_thumbnail = req.allow_content_thumbnail && !is_remote_file;
    bool already_tried_fresh_folder_thumb = false;
    if (is_physical_dir && factory_allow_thumbnail) {
        if (!HasFolderPreviewVisibleContent(clean_path)) {
            // Empty folder: never request a content thumbnail from Windows thumbcache_*.db
            factory_allow_thumbnail = false;
        } else if (req.force_fresh_folder_thumbnail) {
            already_tried_fresh_folder_thumb = true;
            if (auto fresh_thumb = TryExtractFreshFolderThumbnailViaThumbnailCache(clean_path, size_px);
                fresh_thumb.has_value()) {
                CompositeOverlaysInPlace(*fresh_thumb, effective_overlays);
                return Result<core::CpuBitmapData>::Ok(std::move(*fresh_thumb));
            }
        }
    }

    if (effective_attrs != INVALID_FILE_ATTRIBUTES ||
        clean_path.starts_with(L"::{") ||
        StartsWithIgnoreCaseW(clean_path, L"shell:") ||
        is_remote_file ||
        is_drive_root) {
        if (auto factory_res = ExtractViaShellItemImageFactory(
                clean_path,
                size_px,
                is_drive_root ? false : factory_allow_thumbnail,
                is_cloud_placeholder,
                is_drive_root ? false : wants_content_thumbnail);
            factory_res.IsOk()) {
            if (is_physical_dir && factory_allow_thumbnail &&
                IsCorruptedFolderThumbnailBitmap(factory_res.Value())) {
                // Guard against poisoned Windows thumbcache_*.db folder entries (opaque black
                // WTSAT_RGB background or miniature centered folder icon). Force-extract once
                // to self-heal the cache entry, falling back to clean SIIGBF_ICONONLY if needed.
                if (!already_tried_fresh_folder_thumb && !is_cloud_placeholder) {
                    if (auto fresh_thumb = TryExtractFreshFolderThumbnailViaThumbnailCache(clean_path, size_px);
                        fresh_thumb.has_value()) {
                        CompositeOverlaysInPlace(*fresh_thumb, effective_overlays);
                        return Result<core::CpuBitmapData>::Ok(std::move(*fresh_thumb));
                    }
                }
                if (auto icon_only_res = ExtractViaShellItemImageFactory(
                        clean_path,
                        size_px,
                        false,
                        is_cloud_placeholder,
                        false);
                    icon_only_res.IsOk()) {
                    CompositeOverlaysInPlace(icon_only_res.Value(), effective_overlays);
                    return icon_only_res;
                }
            } else {
                CompositeOverlaysInPlace(factory_res.Value(), effective_overlays);
                return factory_res;
            }
        }
    }

    // 6. Fallback to System ImageList (always SHGFI_USEFILEATTRIBUTES for cloud placeholders or missing files,
    //    but never collapse local drive roots such as empty CD/DVD or card-reader slots into a generic folder icon)
    const uint32_t fallback_attrs =
        (req.item_kind == ShellItemKind::Directory ||
         (effective_attrs != INVALID_FILE_ATTRIBUTES && (effective_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0))
            ? FILE_ATTRIBUTE_DIRECTORY
            : FILE_ATTRIBUTE_NORMAL;

    if (!is_remote_file && is_drive_root) {
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(clean_path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0) {
            auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px);
            if (conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), effective_overlays);
                return conv;
            }
        }
        const wchar_t drive_letter = os::DriveStorageUtils::TryExtractDriveLetter(clean_path);
        SHSTOCKICONID drive_stock = SIID_DRIVEUNKNOWN;
        if (drive_letter >= L'A' && drive_letter <= L'Z') {
            const wchar_t root[4] = {drive_letter, L':', L'\\', L'\0'};
            switch (::GetDriveTypeW(root)) {
                case DRIVE_CDROM:     drive_stock = SIID_DRIVECD; break;
                case DRIVE_REMOVABLE: drive_stock = SIID_DRIVEREMOVE; break;
                case DRIVE_REMOTE:    drive_stock = SIID_DRIVENET; break;
                case DRIVE_RAMDISK:   drive_stock = SIID_DRIVERAM; break;
                case DRIVE_FIXED:     drive_stock = SIID_DRIVEFIXED; break;
                default:              drive_stock = SIID_DRIVEUNKNOWN; break;
            }
        }
        auto stock_res = ExtractStockIconPixels(drive_stock, size_px);
        if (stock_res.IsOk()) {
            CompositeOverlaysInPlace(stock_res.Value(), effective_overlays);
        }
        return stock_res;
    }

    if (is_cloud_placeholder || effective_attrs == INVALID_FILE_ATTRIBUTES || is_remote_file) {
        if (auto cached_res = ExtractCachedTypeIconByAttributes(clean_path, fallback_attrs, size_px);
            cached_res.IsOk()) {
            CompositeOverlaysInPlace(cached_res.Value(), effective_overlays);
            return cached_res;
        }
    } else {
        SHFILEINFOW sfi{};
        if (::SHGetFileInfoW(clean_path.c_str(), fallback_attrs, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0) {
            auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, size_px);
            if (conv.IsOk()) {
                CompositeOverlaysInPlace(conv.Value(), effective_overlays);
                return conv;
            }
        }
    }

    // 7. Final fallback to stock document/folder icon
    const SHSTOCKICONID fallback_stock =
        (fallback_attrs == FILE_ATTRIBUTE_DIRECTORY) ? SIID_FOLDER : SIID_DOCNOASSOC;
    auto stock_res = ExtractStockIconPixels(fallback_stock, size_px);
    if (stock_res.IsOk()) {
        CompositeOverlaysInPlace(stock_res.Value(), effective_overlays);
    }
    return stock_res;
}

Status IconExtractionPipeline::Bake256PngToCacheFile(
    std::wstring_view target_or_aumid,
    bool is_uwp_aumid,
    const std::filesystem::path& output_png_path) {
    if (target_or_aumid.empty() || output_png_path.empty()) {
        return Status::Err(ErrorCode::InvalidArgument, L"Empty target or output PNG path");
    }

    IconExtractionRequest req{};
    req.path_or_aumid = std::wstring(target_or_aumid);
    req.target_size_px = 256;
    req.is_uwp_aumid = is_uwp_aumid;
    req.overlay_flags = IconOverlayFlags::None;
    req.suppress_auto_overlays = true; // Never bake UAC shield or shortcut arrow into cached base PNG!

    if (target_or_aumid == kVirtualPathThisPc || target_or_aumid == kClsidThisPc) {
        req.item_kind = ShellItemKind::VirtualThisPc;
    } else if (target_or_aumid == kVirtualPathRecycleBin || target_or_aumid == kClsidRecycleBin) {
        req.item_kind = ShellItemKind::VirtualRecycleBin;
    } else if (target_or_aumid == kVirtualPathUserFiles || target_or_aumid == kClsidUserFiles) {
        req.item_kind = ShellItemKind::VirtualUserFolder;
    } else if (target_or_aumid == kVirtualPathNetwork || target_or_aumid == kClsidNetwork) {
        req.item_kind = ShellItemKind::VirtualNetwork;
    } else if (IsLinuxWslRootPath(target_or_aumid)) {
        req.item_kind = ShellItemKind::VirtualLinux;
        req.path_or_aumid = std::wstring(kVirtualPathLinux);
        req.is_uwp_aumid = false;
    } else if (IsUncHostRootPath(target_or_aumid)) {
        req.item_kind = ShellItemKind::Directory;
        req.path_or_aumid = CanonicalizeUncHostRootPath(target_or_aumid);
        req.file_attributes = FILE_ATTRIBUTE_DIRECTORY;
        req.is_uwp_aumid = false;
    } else if (std::wstring canonical_share;
               TryParseUncShareRootPath(target_or_aumid, nullptr, nullptr, &canonical_share)) {
        req.item_kind = ShellItemKind::Directory;
        req.path_or_aumid = std::move(canonical_share);
        req.file_attributes = FILE_ATTRIBUTE_DIRECTORY;
        req.is_uwp_aumid = false;
    } else if (IsControlPanelVirtualPath(target_or_aumid) ||
               IsControlPanelExecutablePath(target_or_aumid)) {
        req.item_kind = ShellItemKind::VirtualControlPanel;
        req.path_or_aumid = std::wstring(kVirtualPathControlPanel);
        req.is_uwp_aumid = false;
    } else if (EqualsIgnoreCaseW(target_or_aumid, kSettingsAumid) ||
               EqualsIgnoreCaseW(target_or_aumid, kSettingsTargetUri)) {
        req.path_or_aumid = std::wstring(kSettingsAumid);
        req.is_uwp_aumid = false;
    } else if (!is_uwp_aumid && !AnalyzePathRemoteCharacteristics(target_or_aumid).is_remote) {
        const DWORD attrs = ::GetFileAttributesW(
            FileSystemUtils::ToExtendedLengthPath(req.path_or_aumid).c_str());
        req.file_attributes = attrs;
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            req.item_kind = ShellItemKind::Directory;
        }
    }

    auto bitmap_res = ExtractIconCpuBitmapSync(req);
    if (bitmap_res.IsError()) {
        return Status::Err(bitmap_res.Error());
    }

    return core::TextureResourcePool::EncodeCpuPixelsToPngFile(bitmap_res.Value(), output_png_path);
}

bool IconExtractionPipeline::ParseUrlShortcutIconLocation(
    const std::wstring& url_file_path,
    std::wstring& out_icon_file,
    int& out_icon_index) {
    out_icon_file.clear();
    out_icon_index = 0;

    ParsedUrlShortcut parsed{};
    if (!ParseUrlFileBounded(url_file_path, parsed) ||
        parsed.icon_file.empty() ||
        parsed.icon_is_remote) {
        return false;
    }

    out_icon_file = std::move(parsed.icon_file);
    out_icon_index = parsed.icon_index;
    return true;
}

bool IconExtractionPipeline::QueryLnkRunAsAdminFlag(const std::wstring& lnk_file_path) noexcept {
    try {
        ParsedBinaryLnk parsed{};
        if (!ParseLnkBinaryInMemory(lnk_file_path, parsed)) {
            return false;
        }
        return parsed.run_as_admin;
    } catch (...) {
        return false;
    }
}

namespace {

[[nodiscard]] uint32_t SnapTopLeftLegacyIconCropDim(
    uint32_t src_dim,
    uint32_t min_x,
    uint32_t min_y,
    uint32_t max_x,
    uint32_t max_y,
    uint32_t reported_orig_dim) noexcept {
    if (src_dim < 48u || max_x < min_x || max_y < min_y) {
        return 0u;
    }
    const uint32_t max_coord = (std::max)(max_x, max_y);
    // Prefer IImageList2::GetOriginalSize when valid and verified to enclose all visible pixels
    // (bottom-left overlays such as SIID_LINK have max_y near src_dim - 1 and are naturally excluded).
    if (reported_orig_dim >= 16u &&
        reported_orig_dim < src_dim &&
        max_coord < reported_orig_dim) {
        return reported_orig_dim;
    }
    bool is_top_left_stamped = false;
    if (src_dim >= 96u) {
        is_top_left_stamped = (max_coord < src_dim / 2u);
    } else if (src_dim == 48u) {
        is_top_left_stamped = (max_coord < 32u) &&
                              ((min_x + max_x) < 34u) &&
                              ((min_y + max_y) < 34u);
    }
    if (!is_top_left_stamped) {
        return 0u;
    }
    static constexpr std::array<uint32_t, 6> kStandardIconSlots = {16u, 32u, 48u, 64u, 96u, 128u};
    for (uint32_t slot : kStandardIconSlots) {
        if (slot < src_dim && max_coord < slot) {
            return slot;
        }
    }
    return 0u;
}

} // namespace

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractSystemImageListIconPixels(
    int sys_icon_index,
    uint32_t target_size_px) {
    std::array<int, 3> tier_chain{};
    size_t tier_count = 0;
    if (target_size_px > 48u) {
        tier_chain = {SHIL_JUMBO, SHIL_EXTRALARGE, SHIL_LARGE};
        tier_count = 3;
    } else if (target_size_px > 32u) {
        tier_chain = {SHIL_EXTRALARGE, SHIL_LARGE, SHIL_LARGE};
        tier_count = 2;
    } else {
        tier_chain = {SHIL_LARGE, SHIL_LARGE, SHIL_LARGE};
        tier_count = 1;
    }

    auto fac_res = core::RenderEngine::CreateWorkerWicFactory();
    if (fac_res.IsError()) {
        return Result<core::CpuBitmapData>::Err(fac_res.Error());
    }
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory = fac_res.Value();

    constexpr uint32_t kMaxIconDimensionPx = 1024u;
    HRESULT last_hr = E_FAIL;

    for (size_t i = 0; i < tier_count; ++i) {
        const int il_type = tier_chain[i];
        Microsoft::WRL::ComPtr<IImageList> image_list;
        last_hr = ::SHGetImageList(il_type, IID_PPV_ARGS(&image_list));
        if (FAILED(last_hr) || !image_list) {
            continue;
        }

        uint32_t reported_orig_dim = 0u;
        if (il_type == SHIL_JUMBO || il_type == SHIL_EXTRALARGE) {
            Microsoft::WRL::ComPtr<IImageList2> image_list2;
            if (SUCCEEDED(image_list.As(&image_list2)) && image_list2) {
                int orig_cx = 0;
                int orig_cy = 0;
                if (SUCCEEDED(image_list2->GetOriginalSize(sys_icon_index, ILGOS_ALWAYS, &orig_cx, &orig_cy)) &&
                    orig_cx > 0 && orig_cy > 0) {
                    reported_orig_dim = static_cast<uint32_t>((std::max)(orig_cx, orig_cy));
                }
            }
        }

        HICON hicon = nullptr;
        last_hr = image_list->GetIcon(sys_icon_index, ILD_TRANSPARENT, &hicon);
        if (FAILED(last_hr) || hicon == nullptr) {
            continue;
        }

        Microsoft::WRL::ComPtr<IWICBitmap> wic_bitmap;
        last_hr = factory->CreateBitmapFromHICON(hicon, &wic_bitmap);
        ::DestroyIcon(hicon);
        if (FAILED(last_hr) || !wic_bitmap) {
            continue;
        }

        UINT src_w = 0;
        UINT src_h = 0;
        if (FAILED(wic_bitmap->GetSize(&src_w, &src_h)) ||
            src_w == 0 || src_h == 0 || src_w > 8192u || src_h > 8192u) {
            continue;
        }

        uint32_t crop_dim = 0u;
        bool has_visible_pixels = true;
        if ((il_type == SHIL_JUMBO || il_type == SHIL_EXTRALARGE) &&
            src_w == src_h && src_w >= 48u) {
            WICPixelFormatGUID src_fmt{};
            if (SUCCEEDED(wic_bitmap->GetPixelFormat(&src_fmt)) &&
                (src_fmt == GUID_WICPixelFormat32bppBGRA || src_fmt == GUID_WICPixelFormat32bppPBGRA)) {
                WICRect lock_rc{0, 0, static_cast<INT>(src_w), static_cast<INT>(src_h)};
                Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
                if (SUCCEEDED(wic_bitmap->Lock(&lock_rc, WICBitmapLockRead, &lock)) && lock) {
                    UINT stride = 0;
                    UINT buf_size = 0;
                    BYTE* data = nullptr;
                    if (SUCCEEDED(lock->GetStride(&stride)) &&
                        SUCCEEDED(lock->GetDataPointer(&buf_size, &data)) &&
                        data != nullptr && stride >= src_w * 4u) {
                        uint32_t min_x = src_w;
                        uint32_t min_y = src_h;
                        uint32_t max_x = 0u;
                        uint32_t max_y = 0u;
                        bool any_alpha = false;
                        for (UINT y = 0; y < src_h; ++y) {
                            const BYTE* row = data + static_cast<size_t>(y) * stride;
                            for (UINT x = 0; x < src_w; ++x) {
                                if (row[x * 4u + 3u] != 0u) {
                                    any_alpha = true;
                                    if (x < min_x) min_x = x;
                                    if (y < min_y) min_y = y;
                                    if (x > max_x) max_x = x;
                                    if (y > max_y) max_y = y;
                                }
                            }
                        }
                        has_visible_pixels = any_alpha;
                        if (any_alpha) {
                            crop_dim = SnapTopLeftLegacyIconCropDim(
                                src_w, min_x, min_y, max_x, max_y, reported_orig_dim);
                        }
                    }
                }
            }
        }

        if (!has_visible_pixels && (i + 1u) < tier_count) {
            continue;
        }

        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        last_hr = factory->CreateFormatConverter(&converter);
        if (FAILED(last_hr) || !converter) {
            continue;
        }
        last_hr = converter->Initialize(
            wic_bitmap.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeMedianCut);
        if (FAILED(last_hr)) {
            continue;
        }

        Microsoft::WRL::ComPtr<IWICBitmapSource> source = converter;
        uint32_t cur_w = src_w;
        uint32_t cur_h = src_h;
        if (crop_dim > 0u && crop_dim < src_w) {
            Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
            WICRect clip_rc{0, 0, static_cast<INT>(crop_dim), static_cast<INT>(crop_dim)};
            if (SUCCEEDED(factory->CreateBitmapClipper(&clipper)) && clipper &&
                SUCCEEDED(clipper->Initialize(source.Get(), &clip_rc))) {
                source = clipper;
                cur_w = crop_dim;
                cur_h = crop_dim;
            }
        }

        const uint32_t out_w = (std::min)(
            kMaxIconDimensionPx, (target_size_px > 0u) ? target_size_px : cur_w);
        const uint32_t out_h = (std::min)(
            kMaxIconDimensionPx, (target_size_px > 0u) ? target_size_px : cur_h);

        if (cur_w != out_w || cur_h != out_h) {
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(
                    source.Get(), out_w, out_h, WICBitmapInterpolationModeHighQualityCubic))) {
                source = scaler;
            } else {
                continue;
            }
        }

        core::CpuBitmapData out{};
        out.width = out_w;
        out.height = out_h;
        out.stride = out_w * 4u;
        out.pixels_pbgra.resize(static_cast<size_t>(out.stride) * out_h);

        last_hr = source->CopyPixels(
            nullptr,
            out.stride,
            static_cast<UINT>(out.pixels_pbgra.size()),
            out.pixels_pbgra.data());
        if (SUCCEEDED(last_hr)) {
            return Result<core::CpuBitmapData>::Ok(std::move(out));
        }
    }

    return Result<core::CpuBitmapData>::Err(
        ErrorCode::ComError, L"SHGetImageList icon extraction failed", static_cast<int32_t>(last_hr));
}

Result<core::CpuBitmapData> IconExtractionPipeline::ConvertHBitmapToCpuPixels(
    HBITMAP hbmp,
    uint32_t target_size_px,
    bool unstamp_top_left_legacy_icon) {
    if (hbmp == nullptr) {
        return Result<core::CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Null HBITMAP");
    }

    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    auto fac_res = core::RenderEngine::CreateWorkerWicFactory();
    if (fac_res.IsError()) {
        return Result<core::CpuBitmapData>::Err(fac_res.Error());
    }
    factory = fac_res.Value();

    Microsoft::WRL::ComPtr<IWICBitmap> wic_bitmap;
    HRESULT hr = factory->CreateBitmapFromHBITMAP(
        hbmp, nullptr, WICBitmapUseAlpha, &wic_bitmap);
    if (FAILED(hr) || !wic_bitmap) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::ComError, L"CreateBitmapFromHBITMAP failed", static_cast<int32_t>(hr));
    }

    UINT src_w = 0;
    UINT src_h = 0;
    wic_bitmap->GetSize(&src_w, &src_h);
    if (src_w == 0 || src_h == 0 || src_w > 8192u || src_h > 8192u) {
        return Result<core::CpuBitmapData>::Err(ErrorCode::ComError, L"Invalid HBITMAP dimensions");
    }

    // Detect HBITMAP alpha semantics:
    // - All-zero alpha with non-zero RGB (common in video/JPEG WTSAT_RGB 32bpp BGRX thumbnails):
    //   re-wrap with WICBitmapIgnoreAlpha so pixels do not vanish to transparent.
    // - Valid premultiplied alpha (all pixels satisfy R,G,B <= A, standard IShellItemImageFactory PARGB):
    //   re-wrap with WICBitmapUsePremultipliedAlpha to avoid double-premultiplication darkening.
    // - Straight alpha (some pixel has R/G/B > A): keep WICBitmapUseAlpha for proper premultiplication.
    WICPixelFormatGUID src_fmt{};
    uint32_t alpha_min_x = src_w;
    uint32_t alpha_min_y = src_h;
    uint32_t alpha_max_x = 0u;
    uint32_t alpha_max_y = 0u;
    bool scanned_alpha_bounds = false;
    if (SUCCEEDED(wic_bitmap->GetPixelFormat(&src_fmt)) &&
        src_fmt == GUID_WICPixelFormat32bppBGRA) {
        bool any_nonzero_alpha = false;
        bool any_nonzero_rgb = false;
        bool any_rgb_exceeds_alpha = false;

        WICRect lock_rc{0, 0, static_cast<INT>(src_w), static_cast<INT>(src_h)};
        Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
        if (SUCCEEDED(wic_bitmap->Lock(&lock_rc, WICBitmapLockRead, &lock)) && lock) {
            UINT stride = 0;
            UINT buf_size = 0;
            BYTE* data = nullptr;
            if (SUCCEEDED(lock->GetStride(&stride)) &&
                SUCCEEDED(lock->GetDataPointer(&buf_size, &data)) &&
                data != nullptr &&
                stride >= src_w * 4u) {
                for (UINT y = 0; y < src_h; ++y) {
                    const BYTE* row = data + static_cast<size_t>(y) * stride;
                    for (UINT x = 0; x < src_w; ++x) {
                        const BYTE b = row[x * 4u + 0u];
                        const BYTE g = row[x * 4u + 1u];
                        const BYTE r = row[x * 4u + 2u];
                        const BYTE a = row[x * 4u + 3u];
                        if (a != 0u) {
                            any_nonzero_alpha = true;
                            if (x < alpha_min_x) alpha_min_x = x;
                            if (y < alpha_min_y) alpha_min_y = y;
                            if (x > alpha_max_x) alpha_max_x = x;
                            if (y > alpha_max_y) alpha_max_y = y;
                        }
                        if ((b | g | r) != 0u) {
                            any_nonzero_rgb = true;
                        }
                        if (b > a || g > a || r > a) {
                            any_rgb_exceeds_alpha = true;
                        }
                    }
                }
                scanned_alpha_bounds = any_nonzero_alpha;
            }
        }

        if (!any_nonzero_alpha && any_nonzero_rgb) {
            Microsoft::WRL::ComPtr<IWICBitmap> opaque_bmp;
            if (SUCCEEDED(factory->CreateBitmapFromHBITMAP(
                    hbmp, nullptr, WICBitmapIgnoreAlpha, &opaque_bmp)) &&
                opaque_bmp) {
                wic_bitmap = std::move(opaque_bmp);
                src_fmt = GUID_WICPixelFormat32bppBGR;
            }
        } else if (any_nonzero_alpha && !any_rgb_exceeds_alpha) {
            Microsoft::WRL::ComPtr<IWICBitmap> pargb_bmp;
            if (SUCCEEDED(factory->CreateBitmapFromHBITMAP(
                    hbmp, nullptr, WICBitmapUsePremultipliedAlpha, &pargb_bmp)) &&
                pargb_bmp) {
                wic_bitmap = std::move(pargb_bmp);
                src_fmt = GUID_WICPixelFormat32bppPBGRA;
            }
        }
    }

    // Convert to 32bppPBGRA before scaling so cubic filtering operates on premultiplied channels.
    Microsoft::WRL::ComPtr<IWICBitmapSource> source = wic_bitmap;
    if (src_fmt != GUID_WICPixelFormat32bppPBGRA) {
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"CreateFormatConverter failed", static_cast<int32_t>(hr));
        }
        hr = converter->Initialize(
            source.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) {
            return Result<core::CpuBitmapData>::Err(
                ErrorCode::ComError, L"WICFormatConverter Initialize failed", static_cast<int32_t>(hr));
        }
        source = converter;
    }

    if (unstamp_top_left_legacy_icon && scanned_alpha_bounds && src_w == src_h) {
        const uint32_t crop_dim = SnapTopLeftLegacyIconCropDim(
            src_w, alpha_min_x, alpha_min_y, alpha_max_x, alpha_max_y, 0u);
        if (crop_dim > 0u && crop_dim < src_w) {
            Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
            WICRect clip_rc{0, 0, static_cast<INT>(crop_dim), static_cast<INT>(crop_dim)};
            if (SUCCEEDED(factory->CreateBitmapClipper(&clipper)) && clipper &&
                SUCCEEDED(clipper->Initialize(source.Get(), &clip_rc))) {
                source = clipper;
                src_w = crop_dim;
                src_h = crop_dim;
            }
        }
    }

    // Preserve original aspect ratio while fitting longer edge to target_size_px (if > 0).
    uint32_t out_w = src_w;
    uint32_t out_h = src_h;
    if (target_size_px > 0u) {
        const uint32_t max_dim = (std::max)(src_w, src_h);
        if (max_dim != target_size_px) {
            const double scale = static_cast<double>(target_size_px) / static_cast<double>(max_dim);
            out_w = (std::clamp)(
                static_cast<uint32_t>(std::lround(static_cast<double>(src_w) * scale)),
                1u,
                target_size_px);
            out_h = (std::clamp)(
                static_cast<uint32_t>(std::lround(static_cast<double>(src_h) * scale)),
                1u,
                target_size_px);
        }
    }

    if (out_w != src_w || out_h != src_h) {
        Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler) {
            if (SUCCEEDED(scaler->Initialize(
                    source.Get(), out_w, out_h, WICBitmapInterpolationModeHighQualityCubic))) {
                source = scaler;
            }
        }
    }

    UINT final_w = 0;
    UINT final_h = 0;
    hr = source->GetSize(&final_w, &final_h);
    if (FAILED(hr) || final_w == 0 || final_h == 0) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::ComError, L"Query final WIC bitmap size failed", static_cast<int32_t>(hr));
    }

    core::CpuBitmapData out{};
    out.width = final_w;
    out.height = final_h;
    out.stride = final_w * 4u;
    out.pixels_pbgra.resize(static_cast<size_t>(out.stride) * final_h);

    hr = source->CopyPixels(
        nullptr,
        out.stride,
        static_cast<UINT>(out.pixels_pbgra.size()),
        out.pixels_pbgra.data());
    if (FAILED(hr)) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::ComError, L"CopyPixels failed", static_cast<int32_t>(hr));
    }

    return Result<core::CpuBitmapData>::Ok(std::move(out));
}

bool IconExtractionPipeline::PreferLightUwpLogos() noexcept {
    return g_prefer_light_uwp_logos.load(std::memory_order_acquire);
}

std::wstring IconExtractionPipeline::ResolveUnplatedUwpLogoPath(
    std::wstring_view aumid_or_apps_folder_path,
    uint32_t target_size_px,
    std::optional<bool> prefer_light) {
    if (aumid_or_apps_folder_path.empty()) {
        return {};
    }
    const bool want_light = prefer_light.value_or(PreferLightUwpLogos());

    std::wstring parsing_name(aumid_or_apps_folder_path);
    if (!StartsWithIgnoreCaseW(parsing_name, L"shell:AppsFolder\\")) {
        parsing_name = L"shell:AppsFolder\\" + parsing_name;
    }

    Microsoft::WRL::ComPtr<IShellItem2> item2;
    if (FAILED(::SHCreateItemFromParsingName(
            parsing_name.c_str(), nullptr, IID_PPV_ARGS(&item2))) ||
        !item2) {
        return {};
    }

    // PKEY_AppUserModel_PackageInstallPath = {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 15
    constexpr PROPERTYKEY kPkeyPackageInstallPath = {
        {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
        15};
    // PKEY_Tile_SmallLogoPath (Square44x44Logo) = {86D40B4D-9069-443C-819A-2A54090DCCEC}, 2
    constexpr PROPERTYKEY kPkeyTileSmallLogoPath = {
        {0x86D40B4D, 0x9069, 0x443C, {0x81, 0x9A, 0x2A, 0x54, 0x09, 0x0D, 0xCC, 0xEC}},
        2};

    PWSTR raw_install = nullptr;
    PWSTR raw_logo = nullptr;
    const HRESULT hr_inst = item2->GetString(kPkeyPackageInstallPath, &raw_install);
    const HRESULT hr_logo = item2->GetString(kPkeyTileSmallLogoPath, &raw_logo);

    std::wstring install_path;
    std::wstring logo_rel;
    if (SUCCEEDED(hr_inst) && raw_install != nullptr) {
        install_path.assign(raw_install);
    }
    if (raw_install != nullptr) {
        ::CoTaskMemFree(raw_install);
    }
    if (SUCCEEDED(hr_logo) && raw_logo != nullptr) {
        logo_rel.assign(raw_logo);
    }
    if (raw_logo != nullptr) {
        ::CoTaskMemFree(raw_logo);
    }

    if (install_path.empty() || logo_rel.empty()) {
        return {};
    }

    for (wchar_t& ch : logo_rel) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (!logo_rel.empty() && logo_rel.front() == L'\\') {
        logo_rel.erase(logo_rel.begin());
    }
    while (!install_path.empty() &&
           (install_path.back() == L'\\' || install_path.back() == L'/')) {
        install_path.pop_back();
    }

    const bool logo_is_abs =
        (logo_rel.size() >= 2 && std::iswalpha(logo_rel[0]) != 0 && logo_rel[1] == L':');
    const std::wstring base_full = logo_is_abs ? logo_rel : (install_path + L"\\" + logo_rel);

    const size_t slash_pos = base_full.find_last_of(L'\\');
    if (slash_pos == std::wstring::npos || slash_pos + 1 >= base_full.size()) {
        return {};
    }
    const std::wstring dir_path = base_full.substr(0, slash_pos);
    const std::wstring leaf = base_full.substr(slash_pos + 1);

    const size_t dot_pos = leaf.find_last_of(L'.');
    const std::wstring stem = (dot_pos != std::wstring::npos) ? leaf.substr(0, dot_pos) : leaf;
    const std::wstring ext = (dot_pos != std::wstring::npos) ? leaf.substr(dot_pos) : L".png";
    if (stem.empty()) {
        return {};
    }

    auto to_lower_ascii = [](std::wstring_view s) {
        std::wstring out;
        out.reserve(s.size());
        for (wchar_t c : s) {
            out.push_back((c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c);
        }
        return out;
    };

    const std::wstring stem_lower = to_lower_ascii(stem);
    const std::wstring ext_lower = to_lower_ascii(ext);
    const std::wstring exact_lower = stem_lower + ext_lower;
    const std::wstring prefix_dot = stem_lower + L".";
    const uint32_t desired_px = (std::max)(16u, target_size_px);

    const std::wstring search_pattern =
        FileSystemUtils::ToExtendedLengthPath(dir_path + L"\\" + stem + L"*" + ext);

    WIN32_FIND_DATAW fd{};
    HANDLE hfind = ::FindFirstFileExW(
        search_pattern.c_str(),
        FindExInfoBasic,
        &fd,
        FindExSearchNameMatch,
        nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hfind == INVALID_HANDLE_VALUE) {
        return {};
    }

    int best_tier = -1;
    uint32_t best_px = 0;
    std::wstring best_name;

    auto is_better_size = [desired_px](uint32_t cand_px, uint32_t cur_px) noexcept -> bool {
        const bool cand_ge = cand_px >= desired_px;
        const bool cur_ge = cur_px >= desired_px;
        if (cand_ge != cur_ge) {
            return cand_ge;
        }
        if (cand_ge) {
            return cand_px < cur_px; // Smallest >= target_size_px (exact or minimal downscale)
        }
        return cand_px > cur_px;     // Largest < target_size_px (least upscaling)
    };

    auto parse_uint = [](std::wstring_view sv) noexcept -> uint32_t {
        if (sv.empty()) {
            return 0;
        }
        uint32_t val = 0;
        for (wchar_t c : sv) {
            if (c < L'0' || c > L'9') {
                return 0;
            }
            val = val * 10u + static_cast<uint32_t>(c - L'0');
            if (val > 4096u) {
                return 0;
            }
        }
        return val;
    };

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const std::wstring_view name_view(fd.cFileName);
        const std::wstring name_lower = to_lower_ascii(name_view);

        bool exact_match = (name_lower == exact_lower);
        std::wstring_view qual_view;
        if (!exact_match) {
            if (name_lower.size() <= prefix_dot.size() + ext_lower.size() ||
                !name_lower.starts_with(prefix_dot) ||
                !name_lower.ends_with(ext_lower)) {
                continue;
            }
            qual_view = std::wstring_view(name_lower).substr(
                prefix_dot.size(),
                name_lower.size() - prefix_dot.size() - ext_lower.size());
        }

        bool skip_contrast = false;
        bool has_unplated = false;
        bool has_lightunplated = false;
        bool has_theme_light = false;
        bool has_theme_dark = false;
        bool has_other_theme = false;
        uint32_t targetsize_px = 0;
        uint32_t scale_pct = 0;

        size_t pos = 0;
        while (pos < qual_view.size()) {
            size_t next = qual_view.find_first_of(L"_.", pos);
            if (next == std::wstring_view::npos) {
                next = qual_view.size();
            }
            const std::wstring_view tok = qual_view.substr(pos, next - pos);
            pos = next + 1;
            if (tok.empty()) {
                continue;
            }
            if (tok.starts_with(L"contrast-") && tok != L"contrast-standard") {
                skip_contrast = true;
                break;
            }
            if (tok == L"altform-unplated") {
                has_unplated = true;
            } else if (tok == L"altform-lightunplated") {
                has_lightunplated = true;
            } else if (tok == L"theme-light") {
                has_theme_light = true;
            } else if (tok == L"theme-dark") {
                has_theme_dark = true;
            } else if (tok.starts_with(L"theme-")) {
                has_other_theme = true;
            } else if (tok.starts_with(L"targetsize-")) {
                targetsize_px = parse_uint(tok.substr(11));
            } else if (tok.starts_with(L"scale-")) {
                scale_pct = parse_uint(tok.substr(6));
            }
        }

        if (skip_contrast) {
            continue;
        }

        int tier = 0;
        if (want_light) {
            if (has_lightunplated && !has_theme_dark && !has_other_theme) {
                tier = 5;
            } else if (has_unplated && !has_theme_dark && !has_other_theme) {
                tier = 4;
            } else if (targetsize_px > 0 && !has_theme_dark && !has_other_theme) {
                tier = 3;
            } else if (has_theme_light && !has_theme_dark && !has_other_theme) {
                tier = 2;
            } else if (!has_theme_dark && !has_other_theme) {
                tier = 1;
            } else {
                tier = 0;
            }
        } else {
            if (has_unplated && !has_lightunplated && !has_theme_light && !has_other_theme) {
                tier = 5;
            } else if (targetsize_px > 0 && !has_lightunplated && !has_theme_light && !has_other_theme) {
                tier = 4;
            } else if (has_theme_dark && !has_lightunplated && !has_other_theme) {
                tier = 3;
            } else if (!has_lightunplated && !has_theme_light && !has_other_theme) {
                tier = 2;
            } else if (has_lightunplated && !has_theme_light && !has_other_theme) {
                tier = 1;
            } else {
                tier = 0;
            }
        }

        uint32_t cand_px = 44u;
        if (targetsize_px > 0) {
            cand_px = targetsize_px;
        } else if (scale_pct > 0) {
            cand_px = (44u * scale_pct + 50u) / 100u;
        }

        if (tier > best_tier || (tier == best_tier && is_better_size(cand_px, best_px))) {
            best_tier = tier;
            best_px = cand_px;
            best_name.assign(name_view);
        }
    } while (::FindNextFileW(hfind, &fd) != FALSE);

    ::FindClose(hfind);

    if (best_name.empty()) {
        return {};
    }
    std::wstring resolved = dir_path + L"\\" + best_name;
    if (resolved.size() >= MAX_PATH) {
        return FileSystemUtils::ToExtendedLengthPath(resolved);
    }
    return resolved;
}

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractViaShellItemImageFactory(
    std::wstring_view parsing_name,
    uint32_t target_size_px,
    bool allow_thumbnail,
    bool force_cache_only,
    bool prefer_thumbnail_only) {
    if (parsing_name.empty()) {
        return Result<core::CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Empty parsing name");
    }

    // Double-check cloud placeholder attributes on local physical paths to guarantee SIIGBF_INCACHEONLY.
    // Also enforce SIIGBF_INCACHEONLY for directories inside any registered cloud sync root so
    // Windows folder cover thumbnail generation can never hydrate cloud-only children.
    if (!force_cache_only &&
        !parsing_name.starts_with(L"shell:") &&
        !parsing_name.starts_with(L"::{") &&
        !IsDriveOrShareRootPath(parsing_name) &&
        !AnalyzePathRemoteCharacteristics(parsing_name).is_remote) {
        const DWORD attrs = ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(parsing_name).c_str());
        if (IsCloudPlaceholderAttributes(attrs) ||
            (attrs != INVALID_FILE_ATTRIBUTES &&
             (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
             CloudSyncRootManager::MatchSyncRoot(parsing_name).has_value())) {
            force_cache_only = true;
        }
    }

    const std::wstring name_str(parsing_name);
    Microsoft::WRL::ComPtr<IShellItemImageFactory> image_factory;
    HRESULT hr = ::SHCreateItemFromParsingName(
        name_str.c_str(), nullptr, IID_PPV_ARGS(&image_factory));
    if (FAILED(hr) || !image_factory) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::NotFound, L"SHCreateItemFromParsingName failed", static_cast<int32_t>(hr));
    }

    const SIZE desired_size{
        static_cast<LONG>(target_size_px),
        static_cast<LONG>(target_size_px)};
    SIIGBF flags = SIIGBF_BIGGERSIZEOK;
    if (!allow_thumbnail) {
        flags |= SIIGBF_ICONONLY;
    } else if (prefer_thumbnail_only) {
        flags |= SIIGBF_THUMBNAILONLY;
    }
    if (force_cache_only) {
        flags |= SIIGBF_INCACHEONLY;
    }

    HBITMAP hbmp = nullptr;
    bool extracted_icon_only = !allow_thumbnail;
    hr = image_factory->GetImage(desired_size, flags, &hbmp);
    if ((FAILED(hr) || hbmp == nullptr) && allow_thumbnail) {
        if (hbmp != nullptr) {
            ::DeleteObject(hbmp);
            hbmp = nullptr;
        }
        SIIGBF fallback_flags = SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK;
        if (force_cache_only) {
            fallback_flags |= SIIGBF_INCACHEONLY;
        }
        extracted_icon_only = true;
        hr = image_factory->GetImage(desired_size, fallback_flags, &hbmp);
    }
    if (FAILED(hr) || hbmp == nullptr) {
        if (hbmp != nullptr) {
            ::DeleteObject(hbmp);
        }
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::ComError, L"IShellItemImageFactory::GetImage failed", static_cast<int32_t>(hr));
    }

    auto res = ConvertHBitmapToCpuPixels(hbmp, target_size_px, extracted_icon_only);
    ::DeleteObject(hbmp);
    return res;
}

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractCachedTypeIconByAttributes(
    std::wstring_view file_name_or_ext,
    uint32_t file_attributes,
    uint32_t target_size_px) {
    std::wstring dummy_name = L"item";
    if ((file_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 && !file_name_or_ext.empty()) {
        const std::wstring_view ext_view =
            (file_name_or_ext.front() == L'.')
                ? file_name_or_ext
                : ExtractPathExtensionView(file_name_or_ext);
        if (!ext_view.empty()) {
            if (!EqualsIgnoreCaseW(ext_view, L".lnk") &&
                !EqualsIgnoreCaseW(ext_view, L".url") &&
                !IsPerInstanceIconExtension(ext_view)) {
                if (auto override_bmp =
                        OpenWithManager::TryExtractOverrideTypeIconPixels(ext_view, target_size_px);
                    override_bmp.has_value() && override_bmp->IsValid()) {
                    return Result<core::CpuBitmapData>::Ok(std::move(*override_bmp));
                }
            }
            dummy_name.append(ext_view);
        }
    }

    SHFILEINFOW sfi{};
    if (::SHGetFileInfoW(
            dummy_name.c_str(),
            file_attributes,
            &sfi,
            sizeof(sfi),
            SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
        auto conv = ExtractSystemImageListIconPixels(sfi.iIcon, target_size_px);
        if (conv.IsOk()) {
            return conv;
        }
    }

    sfi = {};
    const UINT icon_size_flag = (target_size_px <= 20) ? SHGFI_SMALLICON : SHGFI_LARGEICON;
    if (::SHGetFileInfoW(
            dummy_name.c_str(),
            file_attributes,
            &sfi,
            sizeof(sfi),
            SHGFI_ICON | icon_size_flag | SHGFI_USEFILEATTRIBUTES) != 0 &&
        sfi.hIcon != nullptr) {
        auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(sfi.hIcon, target_size_px);
        ::DestroyIcon(sfi.hIcon);
        if (conv.IsOk()) {
            return conv;
        }
    }

    return ExtractStockIconPixels(
        (file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? SIID_FOLDER : SIID_DOCNOASSOC,
        target_size_px);
}

std::optional<core::CpuBitmapData> IconExtractionPipeline::TryExtractSpecializedDriveIconPixels(
    wchar_t drive_letter,
    uint32_t target_size_px) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(drive_letter));
    if (upper < L'A' || upper > L'Z' || target_size_px == 0) {
        return std::nullopt;
    }

    const wchar_t root[4] = {upper, L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    if (dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR ||
        dtype == DRIVE_REMOTE || dtype == DRIVE_RAMDISK) {
        return std::nullopt;
    }

    os::ScopedThreadErrorMode err_guard{};

    const auto media_kind = os::DriveStorageUtils::GetDriveMediaKindCached(upper);
    if (media_kind == os::DriveMediaKind::VirtualFileSystem) {
        return std::nullopt;
    }

    // 1. Resolve BitLocker state for fixed/removable volumes (uses cached state when populated,
    //    or queries Windows Shell System.Volume.BitLockerProtection on the worker thread).
    os::DriveBitLockerStatus bl_status = os::DriveBitLockerStatus::Unencrypted;
    if (dtype == DRIVE_FIXED || dtype == DRIVE_REMOVABLE) {
        bl_status = os::DriveStorageUtils::GetDriveBitLockerStatusCached(upper);
        if (bl_status == os::DriveBitLockerStatus::Unknown) {
            bl_status = os::DriveStorageUtils::QueryVolumeBitLockerStatus(upper, dtype);
            os::DriveStorageUtils::UpdateCachedBitLockerStatus(upper, bl_status);
        }
    }

    const bool is_removable_type = (dtype == DRIVE_REMOVABLE);

    // 2. Locked BitLocker volume: gold closed padlock (native Win11 imageres.dll -1031 / -1036).
    if (bl_status == os::DriveBitLockerStatus::Locked) {
        return ExtractSystemDllIconPixels(L"imageres.dll", is_removable_type ? 1036 : 1031, target_size_px);
    }

    // 3. Windows OS system drive (e.g., C:): top-left Windows logo (+ BitLocker status if encrypted).
    //    imageres.dll: -36 = OS drive, -1033 = OS drive + BitLocker Unlocked, -1034 = OS drive + BitLocker Warning.
    if (os::DriveStorageUtils::IsSystemDriveLetter(upper)) {
        int res_id = 36;
        if (bl_status == os::DriveBitLockerStatus::Unlocked) {
            res_id = 1033;
        } else if (bl_status == os::DriveBitLockerStatus::Suspended) {
            res_id = 1034;
        }
        return ExtractSystemDllIconPixels(L"imageres.dll", res_id, target_size_px);
    }

    // 4. Non-system BitLocker-protected volumes:
    //    Unlocked -> silver/blue open padlock (-1030 / -1035)
    //    Suspended / Waiting for activation -> open padlock + yellow warning triangle (-1032 / -1037)
    if (bl_status == os::DriveBitLockerStatus::Unlocked) {
        return ExtractSystemDllIconPixels(L"imageres.dll", is_removable_type ? 1035 : 1030, target_size_px);
    }
    if (bl_status == os::DriveBitLockerStatus::Suspended) {
        return ExtractSystemDllIconPixels(L"imageres.dll", is_removable_type ? 1037 : 1032, target_size_px);
    }

    // 5. Bootable USB & optical/ISO autorun.inf icons (e.g., Windows 11 ESD-USB / Rufus / WinPE / Ventoy).
    const bool is_usb_removable = is_removable_type || (media_kind == os::DriveMediaKind::RemovableUsb);

    if (is_usb_removable || dtype == DRIVE_CDROM) {
        std::wstring autorun_icon_file;
        int autorun_icon_index = 0;
        if (ParseAutorunInfIconLocation(upper, autorun_icon_file, autorun_icon_index)) {
            if (auto autorun_bmp = ExtractIconPixelsFromFileAndIndex(
                    autorun_icon_file, autorun_icon_index, target_size_px);
                autorun_bmp.has_value() && autorun_bmp->IsValid()) {
                return autorun_bmp;
            }
        }
    }

    if (is_usb_removable) {
        bool has_windows_setup = false;
        if (IsBootableUsbVolumeFast(upper, has_windows_setup)) {
            if (has_windows_setup) {
                const std::wstring setup_path = std::wstring{upper, L':', L'\\'} + L"setup.exe";
                if (auto setup_bmp = ExtractIconPixelsFromFileAndIndex(setup_path, 0, target_size_px);
                    setup_bmp.has_value() && setup_bmp->IsValid()) {
                    return setup_bmp;
                }
            }
            // Generic UEFI/BIOS/Linux/Ventoy/Recovery bootable USB exclusive icon:
            // Native Win11 USB flash drive (ddores.dll,-2389) + crisp blue boot play badge (imageres.dll,-5341).
            if (auto usb_bmp = ExtractSystemDllIconPixels(L"ddores.dll", 2389, target_size_px);
                usb_bmp.has_value() && usb_bmp->IsValid()) {
                const uint32_t min_dim = (std::min)(usb_bmp->width, usb_bmp->height);
                const uint32_t badge_px = (std::max)(12u, (min_dim * 40u + 50u) / 100u);
                if (auto boot_badge = ExtractSystemDllIconPixels(L"imageres.dll", 5341, badge_px);
                    boot_badge.has_value() && boot_badge->IsValid()) {
                    AlphaBlendOverlayBottomRight(*usb_bmp, *boot_badge, false);
                }
                return usb_bmp;
            }
        }
    }

    return std::nullopt;
}

Result<core::CpuBitmapData> IconExtractionPipeline::ExtractStockIconPixels(
    SHSTOCKICONID stock_id,
    uint32_t target_size_px) {
    SHSTOCKICONINFO sii{};
    sii.cbSize = sizeof(sii);
    HRESULT hr = ::SHGetStockIconInfo(stock_id, SHGSI_SYSICONINDEX, &sii);
    if (SUCCEEDED(hr)) {
        auto conv = ExtractSystemImageListIconPixels(sii.iSysImageIndex, target_size_px);
        if (conv.IsOk()) {
            return conv;
        }
    }

    sii = {};
    sii.cbSize = sizeof(sii);
    hr = ::SHGetStockIconInfo(stock_id, SHGSI_ICON | SHGSI_LARGEICON, &sii);
    if (SUCCEEDED(hr) && sii.hIcon != nullptr) {
        auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(sii.hIcon, target_size_px);
        ::DestroyIcon(sii.hIcon);
        return conv;
    }

    return Result<core::CpuBitmapData>::Err(
        ErrorCode::ComError, L"SHGetStockIconInfo failed", static_cast<int32_t>(hr));
}

void IconExtractionPipeline::CompositeOverlaysInPlace(
    core::CpuBitmapData& base_bitmap,
    IconOverlayFlags overlays) {
    if (!base_bitmap.IsValid() || overlays == IconOverlayFlags::None) {
        return;
    }

    const uint32_t min_dim = (std::min)(base_bitmap.width, base_bitmap.height);
    const uint32_t max_dim = (std::max)(base_bitmap.width, base_bitmap.height);
    if (min_dim < 8u) {
        return;
    }
    const uint32_t badge_size = (std::min)(min_dim, (std::max)(12u, max_dim / 3u));

    if (HasIconOverlay(overlays, IconOverlayFlags::ShortcutArrow)) {
        bool blended_stock_arrow = false;
        // Native Windows SIID_LINK is a full-canvas overlay icon whose arrow badge sits in the
        // bottom-left ~32% of the frame; size against min_dim so non-square thumbnails never
        // drop or clip the overlay.
        if (auto full_arrow = ExtractStockIconPixels(SIID_LINK, min_dim);
            full_arrow.IsOk() && full_arrow.Value().IsValid()) {
            const auto& abmp = full_arrow.Value();
            uint32_t min_x = abmp.width, min_y = abmp.height, max_x = 0, max_y = 0;
            bool any_opaque = false;
            for (uint32_t y = 0; y < abmp.height; ++y) {
                const uint8_t* row = abmp.pixels_pbgra.data() + static_cast<size_t>(y) * abmp.stride;
                for (uint32_t x = 0; x < abmp.width; ++x) {
                    if (row[x * 4 + 3] > 12u) {
                        any_opaque = true;
                        min_x = (std::min)(min_x, x);
                        min_y = (std::min)(min_y, y);
                        max_x = (std::max)(max_x, x);
                        max_y = (std::max)(max_y, y);
                    }
                }
            }
            if (any_opaque) {
                const uint32_t bbox_w = max_x - min_x + 1u;
                const uint32_t bbox_h = max_y - min_y + 1u;
                if (bbox_w <= (abmp.width * 3u) / 5u && bbox_h <= (abmp.height * 3u) / 5u) {
                    AlphaBlendOverlayBottomRight(base_bitmap, abmp, true);
                    blended_stock_arrow = true;
                } else if (auto scaled_arrow = ExtractStockIconPixels(SIID_LINK, badge_size);
                           scaled_arrow.IsOk() && scaled_arrow.Value().IsValid()) {
                    AlphaBlendOverlayBottomRight(base_bitmap, scaled_arrow.Value(), true);
                    blended_stock_arrow = true;
                }
            }
        }

        if (!blended_stock_arrow) {
            // Clean vector-SDF Win11 shortcut badge fallback when Shell Icons\29 was blanked
            const uint32_t d = (std::min)(min_dim, (std::clamp)(max_dim / 3u, 12u, 64u));
            core::CpuBitmapData badge{};
            badge.width = d;
            badge.height = d;
            badge.stride = d * 4u;
            badge.pixels_pbgra.assign(static_cast<size_t>(badge.stride) * d, 0);

            const float pad = static_cast<float>(d) * 0.08f;
            const float rad = (std::max)(2.0f, static_cast<float>(d) * 0.22f);
            const float stroke_w = (std::max)(1.05f, static_cast<float>(d) * 0.085f);

            auto seg_dist = [](float px, float py, float ax, float ay, float bx, float by) noexcept {
                const float vx = bx - ax, vy = by - ay;
                const float len2 = vx * vx + vy * vy;
                const float t = (len2 > 1e-5f)
                    ? std::clamp(((px - ax) * vx + (py - ay) * vy) / len2, 0.0f, 1.0f)
                    : 0.0f;
                const float dx = px - (ax + t * vx);
                const float dy = py - (ay + t * vy);
                return std::sqrt(dx * dx + dy * dy);
            };

            const float x0 = pad, y0 = pad;
            const float x1 = static_cast<float>(d) - 1.0f - pad;
            const float y1 = static_cast<float>(d) - 1.0f - pad;

            for (uint32_t y = 0; y < d; ++y) {
                uint8_t* row = badge.pixels_pbgra.data() + static_cast<size_t>(y) * badge.stride;
                for (uint32_t x = 0; x < d; ++x) {
                    const float px = static_cast<float>(x);
                    const float py = static_cast<float>(y);
                    const float qx = (std::max)({x0 + rad - px, 0.0f, px - (x1 - rad)});
                    const float qy = (std::max)({y0 + rad - py, 0.0f, py - (y1 - rad)});
                    const float sdf = std::sqrt(qx * qx + qy * qy) - rad;
                    const float box_cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
                    if (box_cov <= 0.0f) continue;

                    // Crisp dark subtle border + white plate + #0067C0 arrow pointing top-right
                    const float border_cov = std::clamp(sdf + 1.1f, 0.0f, 1.0f);
                    float r = 250.0f * (1.0f - border_cov * 0.22f);
                    float g = 250.0f * (1.0f - border_cov * 0.22f);
                    float b = 252.0f * (1.0f - border_cov * 0.20f);

                    const float sx = static_cast<float>(d) * 0.30f;
                    const float sy = static_cast<float>(d) * 0.70f;
                    const float tx = static_cast<float>(d) * 0.70f;
                    const float ty = static_cast<float>(d) * 0.30f;
                    const float d_diag = seg_dist(px, py, sx, sy, tx, ty);
                    const float d_top = seg_dist(px, py, static_cast<float>(d) * 0.42f, ty, tx, ty);
                    const float d_right = seg_dist(px, py, tx, ty, tx, static_cast<float>(d) * 0.58f);
                    const float arrow_cov = std::clamp(
                        stroke_w + 0.5f - (std::min)({d_diag, d_top, d_right}), 0.0f, 1.0f);

                    r = r * (1.0f - arrow_cov) + 0.0f * arrow_cov;
                    g = g * (1.0f - arrow_cov) + 103.0f * arrow_cov;
                    b = b * (1.0f - arrow_cov) + 192.0f * arrow_cov;

                    const uint8_t a = static_cast<uint8_t>(std::lround(box_cov * 255.0f));
                    row[x * 4 + 0] = static_cast<uint8_t>(std::lround(b * box_cov));
                    row[x * 4 + 1] = static_cast<uint8_t>(std::lround(g * box_cov));
                    row[x * 4 + 2] = static_cast<uint8_t>(std::lround(r * box_cov));
                    row[x * 4 + 3] = a;
                }
            }
            AlphaBlendOverlayBottomRight(base_bitmap, badge, true);
        }
    }

    if (HasIconOverlay(overlays, IconOverlayFlags::UacShield)) {
        auto shield_res = ExtractStockIconPixels(SIID_SHIELD, badge_size);
        if (shield_res.IsOk() && shield_res.Value().IsValid()) {
            AlphaBlendOverlayBottomRight(base_bitmap, shield_res.Value(), false);
        }
    } else if (HasIconOverlay(overlays, IconOverlayFlags::CloudSyncPending)) {
        RenderCloudStatusBadge(base_bitmap, CloudSyncState::SyncPending);
    } else if (HasIconOverlay(overlays, IconOverlayFlags::CloudOnlineOnly)) {
        RenderCloudStatusBadge(base_bitmap, CloudSyncState::OnlineOnly);
    } else if (HasIconOverlay(overlays, IconOverlayFlags::CloudAlwaysAvailable)) {
        RenderCloudStatusBadge(base_bitmap, CloudSyncState::AlwaysAvailable);
    } else if (HasIconOverlay(overlays, IconOverlayFlags::CloudLocallyAvailable)) {
        RenderCloudStatusBadge(base_bitmap, CloudSyncState::LocallyAvailable);
    }
}

void IconExtractionPipeline::RenderCloudStatusBadge(
    core::CpuBitmapData& dest,
    CloudSyncState state) {
    if (state == CloudSyncState::None) {
        return;
    }
    const uint32_t min_dim = (std::min)(dest.width, dest.height);
    const uint32_t max_dim = (std::max)(dest.width, dest.height);
    if (min_dim < 8u) {
        return;
    }
    const uint32_t d = (std::min)(min_dim, (std::clamp)(max_dim / 3u, 14u, 64u));
    core::CpuBitmapData badge{};
    badge.width = d;
    badge.height = d;
    badge.stride = d * 4;
    badge.pixels_pbgra.assign(static_cast<size_t>(badge.stride) * d, 0);

    const float cx = (static_cast<float>(d) - 1.0f) * 0.5f;
    const float cy = (static_cast<float>(d) - 1.0f) * 0.5f;
    const float outer_r = static_cast<float>(d) * 0.46f;
    const float inner_r = outer_r * 0.78f;
    const float glyph_thickness = (std::max)(1.05f, static_cast<float>(d) * 0.088f);

    auto dist_to_segment = [](float px, float py, float ax, float ay, float bx, float by) noexcept -> float {
        const float vx = bx - ax;
        const float vy = by - ay;
        const float wx = px - ax;
        const float wy = py - ay;
        const float len2 = vx * vx + vy * vy;
        const float t = (len2 > 1e-5f) ? (std::clamp)((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
        const float dx = px - (ax + t * vx);
        const float dy = py - (ay + t * vy);
        return std::sqrt(dx * dx + dy * dy);
    };

    auto box_sdf = [](float px, float py, float bx, float by, float hw, float hh) noexcept -> float {
        const float dx = std::abs(px - bx) - hw;
        const float dy = std::abs(py - by) - hh;
        const float out_d = std::sqrt((std::max)(dx, 0.0f) * (std::max)(dx, 0.0f) +
                                      (std::max)(dy, 0.0f) * (std::max)(dy, 0.0f));
        const float in_d = (std::min)((std::max)(dx, dy), 0.0f);
        return out_d + in_d;
    };

    auto circle_sdf = [](float px, float py, float bx, float by, float r) noexcept -> float {
        return std::sqrt((px - bx) * (px - bx) + (py - by) * (py - by)) - r;
    };

    for (uint32_t y = 0; y < d; ++y) {
        uint8_t* row = badge.pixels_pbgra.data() + static_cast<size_t>(y) * badge.stride;
        for (uint32_t x = 0; x < d; ++x) {
            const float px = static_cast<float>(x);
            const float py = static_cast<float>(y);
            const float dist = std::sqrt((px - cx) * (px - cx) + (py - cy) * (py - cy));
            const float outer_cov = (std::clamp)(outer_r + 0.5f - dist, 0.0f, 1.0f);
            if (outer_cov <= 0.0f) {
                continue;
            }

            float r = 255.0f;
            float g = 255.0f;
            float b = 255.0f;

            if (state == CloudSyncState::AlwaysAvailable) {
                // Solid green disc (#107C10) with crisp white halo + white checkmark
                const float inner_cov = (std::clamp)(inner_r + 0.5f - dist, 0.0f, 1.0f);
                r = 255.0f * (1.0f - inner_cov) + 16.0f * inner_cov;
                g = 255.0f * (1.0f - inner_cov) + 124.0f * inner_cov;
                b = 255.0f * (1.0f - inner_cov) + 16.0f * inner_cov;

                const float x1 = cx - outer_r * 0.34f, y1 = cy + outer_r * 0.02f;
                const float x2 = cx - outer_r * 0.08f, y2 = cy + outer_r * 0.28f;
                const float x3 = cx + outer_r * 0.38f, y3 = cy - outer_r * 0.25f;
                const float seg_d = (std::min)(
                    dist_to_segment(px, py, x1, y1, x2, y2),
                    dist_to_segment(px, py, x2, y2, x3, y3));
                const float glyph_cov = (std::clamp)(glyph_thickness + 0.5f - seg_d, 0.0f, 1.0f);
                r = r * (1.0f - glyph_cov) + 255.0f * glyph_cov;
                g = g * (1.0f - glyph_cov) + 255.0f * glyph_cov;
                b = b * (1.0f - glyph_cov) + 255.0f * glyph_cov;
            } else if (state == CloudSyncState::LocallyAvailable) {
                // White disc + crisp green ring (#107C10) + green checkmark
                const float ring_mid = outer_r * 0.80f;
                const float ring_half = (std::max)(0.95f, outer_r * 0.14f);
                const float ring_d = std::abs(dist - ring_mid);
                const float ring_cov = (std::clamp)(ring_half + 0.5f - ring_d, 0.0f, 1.0f);

                const float x1 = cx - outer_r * 0.32f, y1 = cy + outer_r * 0.02f;
                const float x2 = cx - outer_r * 0.07f, y2 = cy + outer_r * 0.26f;
                const float x3 = cx + outer_r * 0.35f, y3 = cy - outer_r * 0.24f;
                const float seg_d = (std::min)(
                    dist_to_segment(px, py, x1, y1, x2, y2),
                    dist_to_segment(px, py, x2, y2, x3, y3));
                const float check_cov = (std::clamp)(glyph_thickness * 0.92f + 0.5f - seg_d, 0.0f, 1.0f);
                const float green_cov = (std::max)(ring_cov, check_cov);
                r = 255.0f * (1.0f - green_cov) + 16.0f * green_cov;
                g = 255.0f * (1.0f - green_cov) + 124.0f * green_cov;
                b = 255.0f * (1.0f - green_cov) + 16.0f * green_cov;
            } else if (state == CloudSyncState::OnlineOnly) {
                // White backing disc + crisp hollow cloud blue outline (#0078D4)
                const float s = outer_r;
                const float c_left = circle_sdf(px, py, cx - s * 0.32f, cy + s * 0.12f, s * 0.23f);
                const float c_top = circle_sdf(px, py, cx - s * 0.04f, cy - s * 0.12f, s * 0.31f);
                const float c_right = circle_sdf(px, py, cx + s * 0.30f, cy + s * 0.10f, s * 0.25f);
                const float b_base = box_sdf(px, py, cx, cy + s * 0.18f, s * 0.31f, s * 0.17f);
                const float cloud_sdf = (std::min)({c_left, c_top, c_right, b_base});
                const float stroke_half = (std::max)(0.85f, s * 0.115f);
                const float blue_cov = (std::clamp)(stroke_half + 0.5f - std::abs(cloud_sdf), 0.0f, 1.0f);
                r = 255.0f * (1.0f - blue_cov) + 0.0f * blue_cov;
                g = 255.0f * (1.0f - blue_cov) + 120.0f * blue_cov;
                b = 255.0f * (1.0f - blue_cov) + 212.0f * blue_cov;
            } else {
                // SyncPending: white backing disc + blue circular sync arcs (#0078D4)
                const float ring_r = outer_r * 0.54f;
                const float stroke_half = (std::max)(0.85f, outer_r * 0.12f);
                const float angle = std::atan2(py - cy, px - cx);
                // Two open gaps near 0 and pi radians for sync arrows
                const bool in_gap =
                    (std::abs(angle) < 0.38f) || (std::abs(std::abs(angle) - 3.1415926f) < 0.38f);
                float arc_cov = 0.0f;
                if (!in_gap) {
                    arc_cov = (std::clamp)(stroke_half + 0.5f - std::abs(dist - ring_r), 0.0f, 1.0f);
                }
                // Small arrowheads at top-right and bottom-left arc tips
                const float a1x = cx + ring_r * 0.92f, a1y = cy - ring_r * 0.38f;
                const float a2x = cx - ring_r * 0.92f, a2y = cy + ring_r * 0.38f;
                const float arr1 = (std::min)(
                    dist_to_segment(px, py, a1x, a1y, a1x - outer_r * 0.24f, a1y - outer_r * 0.02f),
                    dist_to_segment(px, py, a1x, a1y, a1x + outer_r * 0.02f, a1y - outer_r * 0.24f));
                const float arr2 = (std::min)(
                    dist_to_segment(px, py, a2x, a2y, a2x + outer_r * 0.24f, a2y + outer_r * 0.02f),
                    dist_to_segment(px, py, a2x, a2y, a2x - outer_r * 0.02f, a2y + outer_r * 0.24f));
                const float arr_cov = (std::clamp)(stroke_half + 0.5f - (std::min)(arr1, arr2), 0.0f, 1.0f);
                const float blue_cov = (std::max)(arc_cov, arr_cov);
                r = 255.0f * (1.0f - blue_cov) + 0.0f * blue_cov;
                g = 255.0f * (1.0f - blue_cov) + 120.0f * blue_cov;
                b = 255.0f * (1.0f - blue_cov) + 212.0f * blue_cov;
            }

            const uint8_t alpha = static_cast<uint8_t>(std::lround(outer_cov * 255.0f));
            row[x * 4 + 0] = static_cast<uint8_t>(std::lround(b * outer_cov));
            row[x * 4 + 1] = static_cast<uint8_t>(std::lround(g * outer_cov));
            row[x * 4 + 2] = static_cast<uint8_t>(std::lround(r * outer_cov));
            row[x * 4 + 3] = alpha;
        }
    }

    AlphaBlendOverlayBottomRight(dest, badge, false);
}

void IconExtractionPipeline::AlphaBlendOverlayBottomRight(
    core::CpuBitmapData& dest,
    const core::CpuBitmapData& badge,
    bool bottom_left) {
    if (!dest.IsValid() || !badge.IsValid() ||
        badge.width > dest.width || badge.height > dest.height) {
        return;
    }

    const uint32_t offset_x = bottom_left ? 0u : (dest.width - badge.width);
    const uint32_t offset_y = dest.height - badge.height;

    for (uint32_t y = 0; y < badge.height; ++y) {
        uint8_t* dst_row = dest.pixels_pbgra.data() +
                           static_cast<size_t>(offset_y + y) * dest.stride +
                           static_cast<size_t>(offset_x) * 4;
        const uint8_t* src_row = badge.pixels_pbgra.data() +
                                 static_cast<size_t>(y) * badge.stride;

        for (uint32_t x = 0; x < badge.width; ++x) {
            const uint32_t sb = src_row[x * 4 + 0];
            const uint32_t sg = src_row[x * 4 + 1];
            const uint32_t sr = src_row[x * 4 + 2];
            const uint32_t sa = src_row[x * 4 + 3];
            if (sa == 0) {
                continue;
            }

            const uint32_t inv_sa = 255u - sa;
            dst_row[x * 4 + 0] = static_cast<uint8_t>((std::min)(255u, sb + (dst_row[x * 4 + 0] * inv_sa + 127u) / 255u));
            dst_row[x * 4 + 1] = static_cast<uint8_t>((std::min)(255u, sg + (dst_row[x * 4 + 1] * inv_sa + 127u) / 255u));
            dst_row[x * 4 + 2] = static_cast<uint8_t>((std::min)(255u, sr + (dst_row[x * 4 + 2] * inv_sa + 127u) / 255u));
            dst_row[x * 4 + 3] = static_cast<uint8_t>((std::min)(255u, sa + (dst_row[x * 4 + 3] * inv_sa + 127u) / 255u));
        }
    }
}

} // namespace liteshell::shell_view
