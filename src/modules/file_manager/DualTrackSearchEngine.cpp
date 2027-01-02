#include "os/pch.h"
#include "modules/file_manager/DualTrackSearchEngine.h"
#include "shell_view/PortableDeviceManager.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "os/system/DriveStorageUtils.h"
#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include <bit>
#include <cwctype>
#include <intrin.h>
#include <shlobj.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#elif defined(_M_ARM64) || defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] constexpr wchar_t FoldAsciiLower(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
}

[[nodiscard]] inline wchar_t FoldUnicodeLower(wchar_t ch) noexcept {
    if (ch <= 0x007Fu) {
        return FoldAsciiLower(ch);
    }
    return static_cast<wchar_t>(
        reinterpret_cast<uintptr_t>(
            ::CharLowerW(reinterpret_cast<LPWSTR>(static_cast<uintptr_t>(ch)))));
}

[[nodiscard]] constexpr bool IsQueryWhitespace(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
}

[[nodiscard]] constexpr bool IsExecutableExtensionLower(std::wstring_view ext) noexcept {
    return ext == L".exe" ||
           ext == L".bat" ||
           ext == L".cmd" ||
           ext == L".msi" ||
           ext == L".msix" ||
           ext == L".com" ||
           ext == L".ps1";
}

[[nodiscard]] constexpr bool IsNeverShowExtLower(std::wstring_view lower_ext) noexcept {
    return lower_ext == L".lnk" ||
           lower_ext == L".url" ||
           lower_ext == L".pif" ||
           lower_ext == L".scf" ||
           lower_ext == L".library-ms" ||
           lower_ext == L".search-ms" ||
           lower_ext == L".searchconnector-ms" ||
           lower_ext == L".desklink" ||
           lower_ext == L".mapimail" ||
           lower_ext == L".mydocs" ||
           lower_ext == L".zfsendtotarget";
}

[[nodiscard]] constexpr bool EqualsAsciiCaseInsensitive(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (FoldAsciiLower(a[i]) != FoldAsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool IsNeverShowExtCaseInsensitive(std::wstring_view ext) noexcept {
    return EqualsAsciiCaseInsensitive(ext, L".lnk") ||
           EqualsAsciiCaseInsensitive(ext, L".url") ||
           EqualsAsciiCaseInsensitive(ext, L".pif") ||
           EqualsAsciiCaseInsensitive(ext, L".scf") ||
           EqualsAsciiCaseInsensitive(ext, L".library-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".search-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".searchconnector-ms") ||
           EqualsAsciiCaseInsensitive(ext, L".desklink") ||
           EqualsAsciiCaseInsensitive(ext, L".mapimail") ||
           EqualsAsciiCaseInsensitive(ext, L".mydocs") ||
           EqualsAsciiCaseInsensitive(ext, L".zfsendtotarget");
}

[[nodiscard]] constexpr bool StartsWithAsciiCaseInsensitive(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (FoldAsciiLower(str[i]) != FoldAsciiLower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsThisPcSearchPath(std::wstring_view path) noexcept {
    return EqualsAsciiCaseInsensitive(path, shell_view::kVirtualPathThisPc) ||
           EqualsAsciiCaseInsensitive(path, shell_view::kClsidThisPc) ||
           EqualsAsciiCaseInsensitive(path, L"shell:ThisPCDesktopFolder");
}

[[nodiscard]] wchar_t GetSystemDriveLetterUpper() noexcept {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetSystemWindowsDirectoryW(win_dir, MAX_PATH);
    if (len >= 2 && win_dir[1] == L':') {
        const wchar_t ch = win_dir[0];
        if (ch >= L'a' && ch <= L'z') {
            return static_cast<wchar_t>(ch - (L'a' - L'A'));
        }
        if (ch >= L'A' && ch <= L'Z') {
            return ch;
        }
    }
    return L'C';
}

[[nodiscard]] bool IsDeferredSystemRootDirName(std::wstring_view name) noexcept {
    return EqualsAsciiCaseInsensitive(name, L"Windows") ||
           EqualsAsciiCaseInsensitive(name, L"Program Files") ||
           EqualsAsciiCaseInsensitive(name, L"Program Files (x86)") ||
           EqualsAsciiCaseInsensitive(name, L"ProgramData") ||
           EqualsAsciiCaseInsensitive(name, L"MSOCache") ||
           EqualsAsciiCaseInsensitive(name, L"PerfLogs") ||
           EqualsAsciiCaseInsensitive(name, L"Recovery") ||
           EqualsAsciiCaseInsensitive(name, L"$WinREAgent") ||
           EqualsAsciiCaseInsensitive(name, L"Windows.old");
}

[[nodiscard]] bool IsDeferredRootJunkDirName(std::wstring_view name) noexcept {
    return EqualsAsciiCaseInsensitive(name, L"$Recycle.Bin") ||
           EqualsAsciiCaseInsensitive(name, L"System Volume Information") ||
           EqualsAsciiCaseInsensitive(name, L"Config.Msi") ||
           EqualsAsciiCaseInsensitive(name, L"found.000");
}

[[nodiscard]] bool IsDeferredNoiseSubtreeDirName(std::wstring_view name) noexcept {
    return EqualsAsciiCaseInsensitive(name, L"AppData") ||
           EqualsAsciiCaseInsensitive(name, L"node_modules") ||
           EqualsAsciiCaseInsensitive(name, L".git") ||
           EqualsAsciiCaseInsensitive(name, L".hg") ||
           EqualsAsciiCaseInsensitive(name, L".svn") ||
           EqualsAsciiCaseInsensitive(name, L"__pycache__") ||
           EqualsAsciiCaseInsensitive(name, L".cache") ||
           EqualsAsciiCaseInsensitive(name, L"$Recycle.Bin") ||
           EqualsAsciiCaseInsensitive(name, L"System Volume Information");
}

[[nodiscard]] std::wstring NormalizePathForDedupKey(std::wstring_view path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    std::wstring out;
    out.reserve(path.size());
    for (wchar_t ch : path) {
        if (ch == L'/') {
            ch = L'\\';
        }
        out.push_back(FoldUnicodeLower(ch));
    }
    return out;
}

[[nodiscard]] uint16_t CountPathBackslashes(std::wstring_view path) noexcept {
    uint16_t count = 0;
    for (wchar_t ch : path) {
        if (ch == L'\\' || ch == L'/') {
            ++count;
        }
    }
    return count;
}

struct ScopedComMta {
    bool initialized = false;
    ScopedComMta() noexcept {
        const HRESULT hr = ::CoInitializeEx(
            nullptr,
            COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        initialized = SUCCEEDED(hr);
    }
    ~ScopedComMta() noexcept {
        if (initialized) {
            ::CoUninitialize();
        }
    }
    ScopedComMta(const ScopedComMta&) = delete;
    ScopedComMta& operator=(const ScopedComMta&) = delete;
};

constexpr uint32_t kMaxGlobalLiveBfsWorkers = 16u;
std::atomic<uint32_t> g_live_bfs_workers{0};

[[nodiscard]] bool TryAcquireLiveBfsWorkerSlot(bool allow_over_cap) noexcept {
    if (allow_over_cap) {
        g_live_bfs_workers.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    }
    uint32_t cur = g_live_bfs_workers.load(std::memory_order_acquire);
    while (cur < kMaxGlobalLiveBfsWorkers) {
        if (g_live_bfs_workers.compare_exchange_weak(
                cur,
                cur + 1u,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

struct ScopedLiveBfsWorkerSlot {
    bool active = true;
    ScopedLiveBfsWorkerSlot() = default;
    ~ScopedLiveBfsWorkerSlot() noexcept {
        if (active) {
            g_live_bfs_workers.fetch_sub(1u, std::memory_order_acq_rel);
        }
    }
    ScopedLiveBfsWorkerSlot(const ScopedLiveBfsWorkerSlot&) = delete;
    ScopedLiveBfsWorkerSlot& operator=(const ScopedLiveBfsWorkerSlot&) = delete;
};

struct ThisPcDriveSeed {
    std::wstring root_path;
    wchar_t drive_letter = 0;
    bool is_system_drive = false;
    bool is_removable = false;
};

[[nodiscard]] std::vector<ThisPcDriveSeed> CollectThisPcSearchDriveSeeds() {
    std::vector<ThisPcDriveSeed> fixed_data_drives;
    std::vector<ThisPcDriveSeed> system_drives;
    std::vector<ThisPcDriveSeed> removable_drives;
    const wchar_t sys_drive = GetSystemDriveLetterUpper();
    const DWORD mask = ::GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((mask & (1u << i)) == 0) {
            continue;
        }
        const wchar_t letter = static_cast<wchar_t>(L'A' + i);
        wchar_t root_buf[4]{letter, L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root_buf);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_REMOVABLE && dtype != DRIVE_RAMDISK) {
            continue;
        }
        const os::DriveMediaKind media =
            os::DriveStorageUtils::GetDriveMediaKindCached(letter);
        const bool is_removable =
            (dtype == DRIVE_REMOVABLE) ||
            (media == os::DriveMediaKind::RemovableUsb) ||
            (media == os::DriveMediaKind::OpticalPhysical) ||
            (media == os::DriveMediaKind::OpticalVirtual);
        ThisPcDriveSeed seed{};
        seed.root_path.assign(root_buf, 3);
        seed.drive_letter = letter;
        seed.is_system_drive = (letter == sys_drive);
        seed.is_removable = is_removable;
        if (seed.is_system_drive) {
            system_drives.push_back(std::move(seed));
        } else if (seed.is_removable) {
            removable_drives.push_back(std::move(seed));
        } else {
            fixed_data_drives.push_back(std::move(seed));
        }
    }
    fixed_data_drives.insert(
        fixed_data_drives.end(),
        std::make_move_iterator(system_drives.begin()),
        std::make_move_iterator(system_drives.end()));
    fixed_data_drives.insert(
        fixed_data_drives.end(),
        std::make_move_iterator(removable_drives.begin()),
        std::make_move_iterator(removable_drives.end()));
    return fixed_data_drives;
}

[[nodiscard]] std::vector<std::wstring> CollectThisPcHotUserFolders(
    bool show_hidden,
    bool show_super_hidden) {
    const std::array<const KNOWNFOLDERID*, 6> hot_known_folders = {
        &FOLDERID_Desktop,
        &FOLDERID_Downloads,
        &FOLDERID_Documents,
        &FOLDERID_Pictures,
        &FOLDERID_Videos,
        &FOLDERID_Music,
    };
    std::vector<std::wstring> result;
    std::unordered_set<std::wstring> seen_keys;
    result.reserve(hot_known_folders.size());
    for (const KNOWNFOLDERID* fid : hot_known_folders) {
        PWSTR raw = nullptr;
        if (FAILED(::SHGetKnownFolderPath(*fid, KF_FLAG_DONT_VERIFY, nullptr, &raw)) || raw == nullptr) {
            continue;
        }
        std::wstring folder(raw);
        ::CoTaskMemFree(raw);
        while (folder.size() > 3 && (folder.back() == L'\\' || folder.back() == L'/')) {
            folder.pop_back();
        }
        const wchar_t drv = os::DriveStorageUtils::TryExtractDriveLetter(folder);
        if (drv == 0 || folder.size() <= 3) {
            continue;
        }
        const wchar_t root[4]{drv, L':', L'\\', L'\0'};
        const UINT dtype = ::GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_RAMDISK) {
            continue;
        }
        WIN32_FIND_DATAW ffd{};
        HANDLE hfind = ::FindFirstFileExW(
            folder.c_str(),
            FindExInfoBasic,
            &ffd,
            FindExSearchNameMatch,
            nullptr,
            0);
        if (hfind == INVALID_HANDLE_VALUE) {
            continue;
        }
        ::FindClose(hfind);
        const uint32_t attrs = ffd.dwFileAttributes;
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            continue;
        }
        if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(ffd.cFileName, attrs)) {
            if (!show_super_hidden) {
                continue;
            }
        } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0 && !show_hidden) {
            continue;
        }
        if (DirectoryEnumerator::IsNameSurrogateReparsePoint(attrs, ffd.dwReserved0) ||
            shell_view::CloudSyncRootManager::IsUnhydratedCloudDirectoryAttributes(attrs)) {
            continue;
        }
        std::wstring key = NormalizePathForDedupKey(folder);
        if (seen_keys.insert(std::move(key)).second) {
            result.push_back(std::move(folder));
        }
    }
    return result;
}

[[nodiscard]] uint32_t ComputeDriveSearchWorkerBudget(
    wchar_t drive_letter,
    uint32_t global_cap) noexcept {
    if (global_cap <= 1u) {
        return 1u;
    }
    if (drive_letter == 0) {
        return 1u;
    }
    const os::DriveMediaKind media =
        os::DriveStorageUtils::GetDriveMediaKindCached(drive_letter);
    switch (media) {
        case os::DriveMediaKind::OpticalPhysical:
        case os::DriveMediaKind::OpticalVirtual:
        case os::DriveMediaKind::NetworkRemote:
        case os::DriveMediaKind::VirtualFileSystem:
            return 1u;
        case os::DriveMediaKind::RemovableUsb: {
            const os::DriveSeekPenalty seek =
                os::DriveStorageUtils::GetDriveSeekPenaltyCached(drive_letter);
            return (seek == os::DriveSeekPenalty::NoSeekPenalty)
                ? (std::min)(global_cap, 2u)
                : 1u;
        }
        case os::DriveMediaKind::RamDisk:
            return (std::min)(global_cap, 6u);
        case os::DriveMediaKind::FixedLocal:
        case os::DriveMediaKind::VirtualDisk:
        default: {
            const os::DriveSeekPenalty seek =
                os::DriveStorageUtils::GetDriveSeekPenaltyCached(drive_letter);
            if (seek == os::DriveSeekPenalty::NoSeekPenalty) {
                return (std::min)(global_cap, 6u);
            }
            if (seek == os::DriveSeekPenalty::IncursSeekPenalty) {
                return (std::min)(global_cap, 2u);
            }
            return (std::min)(global_cap, 4u);
        }
    }
}

class ScopedThreadErrorMode {
public:
    ScopedThreadErrorMode() noexcept {
        applied_ = (::SetThreadErrorMode(
                        SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX,
                        &prev_mode_) != FALSE);
    }
    ~ScopedThreadErrorMode() noexcept {
        if (applied_) {
            (void)::SetThreadErrorMode(prev_mode_, nullptr);
        }
    }
    ScopedThreadErrorMode(const ScopedThreadErrorMode&) = delete;
    ScopedThreadErrorMode& operator=(const ScopedThreadErrorMode&) = delete;

private:
    DWORD prev_mode_ = 0;
    bool applied_ = false;
};

[[nodiscard]] bool CanRecurseFolderPath(
    const std::wstring& folder_path,
    bool is_zip_archive_view = false) noexcept {
    if (IsThisPcSearchPath(folder_path)) {
        return true;
    }
    if (is_zip_archive_view ||
        folder_path.empty() ||
        folder_path.starts_with(L"::{") ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(folder_path) ||
        shell_view::IsLinuxWslRootPath(folder_path) ||
        shell_view::IsUncHostRootPath(folder_path)) {
        return false;
    }
    if (StartsWithAsciiCaseInsensitive(folder_path, L"shell:")) {
        return ::_wcsicmp(folder_path.c_str(), L"shell:Desktop") == 0;
    }
    return true;
}

[[nodiscard]] constexpr bool HasAsciiAlpha(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool HasNonAscii(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if (static_cast<uint16_t>(ch) > 0x007Fu) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool HasHanzi(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if (ch >= 0x4E00 && ch <= 0x9FA5) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool HasWildcardChars(std::wstring_view text) noexcept {
    for (wchar_t ch : text) {
        if (ch == L'*' || ch == L'?') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr std::pair<uint16_t, uint16_t> ClampHighlightSpan(
    uint16_t start,
    uint16_t length,
    size_t display_len) noexcept {
    if (length == 0 || static_cast<size_t>(start) >= display_len) {
        return {uint16_t{0}, uint16_t{0}};
    }
    const size_t max_len = display_len - static_cast<size_t>(start);
    const size_t clamped = (std::min)(
        static_cast<size_t>(length),
        (std::min)(max_len, static_cast<size_t>(0xFFFFu)));
    return {start, static_cast<uint16_t>(clamped)};
}

void ClampAllHighlightSpans(SearchHitResult& hit, size_t display_len) noexcept {
    auto [s1, l1] = ClampHighlightSpan(hit.highlight_start, hit.highlight_length, display_len);
    auto [s2, l2] = ClampHighlightSpan(hit.highlight_start_2, hit.highlight_length_2, display_len);
    auto [s3, l3] = ClampHighlightSpan(hit.highlight_start_3, hit.highlight_length_3, display_len);
    hit.highlight_start = s1;
    hit.highlight_length = l1;
    hit.highlight_start_2 = s2;
    hit.highlight_length_2 = l2;
    hit.highlight_start_3 = s3;
    hit.highlight_length_3 = l3;
}

void AddHighlightSpan(SearchHitResult& hit, size_t pos, size_t len) noexcept {
    if (len == 0 || pos >= 0xFFFFu) {
        return;
    }
    const uint16_t s = static_cast<uint16_t>(pos);
    const uint16_t l = static_cast<uint16_t>((std::min)(len, static_cast<size_t>(0xFFFFu - pos)));
    if (l == 0) {
        return;
    }
    auto try_merge_or_set = [&](uint16_t& slot_s, uint16_t& slot_l) noexcept -> bool {
        if (slot_l == 0) {
            slot_s = s;
            slot_l = l;
            return true;
        }
        const uint32_t a0 = slot_s;
        const uint32_t a1 = static_cast<uint32_t>(slot_s) + slot_l;
        const uint32_t b0 = s;
        const uint32_t b1 = static_cast<uint32_t>(s) + l;
        if (b0 <= a1 && a0 <= b1) {
            const uint32_t m0 = (std::min)(a0, b0);
            const uint32_t m1 = (std::max)(a1, b1);
            slot_s = static_cast<uint16_t>(m0);
            slot_l = static_cast<uint16_t>((std::min)(m1 - m0, static_cast<uint32_t>(0xFFFFu)));
            return true;
        }
        return false;
    };
    if (try_merge_or_set(hit.highlight_start, hit.highlight_length)) {
        return;
    }
    if (try_merge_or_set(hit.highlight_start_2, hit.highlight_length_2)) {
        return;
    }
    (void)try_merge_or_set(hit.highlight_start_3, hit.highlight_length_3);
}

#if defined(_M_X64) || defined(__x86_64__)
[[nodiscard]] bool DetectAvx2HardwareSupport() noexcept {
    int cpu_info[4]{};
    __cpuid(cpu_info, 0);
    if (cpu_info[0] < 7) {
        return false;
    }
    int cpu_info1[4]{};
    __cpuid(cpu_info1, 1);
    constexpr int kOsxsaveAndAvx = (1 << 27) | (1 << 28);
    if ((cpu_info1[2] & kOsxsaveAndAvx) != kOsxsaveAndAvx) {
        return false;
    }
    const unsigned __int64 xcr0 = _xgetbv(0);
    if ((xcr0 & 0x6ULL) != 0x6ULL) {
        return false;
    }
    int cpu_info7[4]{};
    __cpuidex(cpu_info7, 7, 0);
    return (cpu_info7[1] & (1 << 5)) != 0;
}

[[nodiscard]] bool HasAvx2RuntimeSupport() noexcept {
    static const bool s_avx2 = DetectAvx2HardwareSupport();
    return s_avx2;
}
#endif

[[nodiscard]] std::wstring NormalizeSearchQuery(std::wstring_view raw_query) {
    while (!raw_query.empty() && IsQueryWhitespace(raw_query.front())) {
        raw_query.remove_prefix(1);
    }
    while (!raw_query.empty() && IsQueryWhitespace(raw_query.back())) {
        raw_query.remove_suffix(1);
    }

    std::wstring out;
    out.reserve(raw_query.size());
    bool in_quotes = false;
    bool prev_space = false;
    for (wchar_t ch : raw_query) {
        if (ch == L'"') {
            in_quotes = !in_quotes;
            out.push_back(L'"');
            prev_space = false;
        } else if (!in_quotes && IsQueryWhitespace(ch)) {
            if (!prev_space) {
                out.push_back(L' ');
                prev_space = true;
            }
        } else {
            out.push_back(FoldUnicodeLower(ch));
            prev_space = false;
        }
    }
    return out;
}

[[nodiscard]] bool EqualsSubstringCaseFolded(
    const wchar_t* text,
    const wchar_t* lower_needle,
    size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        if (FoldAsciiLower(text[i]) != lower_needle[i]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] size_t FindSubstringUnicodeCaseFolded(
    std::wstring_view haystack,
    std::wstring_view lower_needle) noexcept {
    if (lower_needle.empty()) {
        return 0;
    }
    if (haystack.size() < lower_needle.size()) {
        return std::wstring_view::npos;
    }
    const size_t max_start = haystack.size() - lower_needle.size();
    const wchar_t first = lower_needle[0];
    for (size_t i = 0; i <= max_start; ++i) {
        if (FoldUnicodeLower(haystack[i]) == first) {
            bool ok = true;
            for (size_t j = 1; j < lower_needle.size(); ++j) {
                if (FoldUnicodeLower(haystack[i + j]) != lower_needle[j]) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                return i;
            }
        }
    }
    return std::wstring_view::npos;
}

#if defined(_M_X64) || defined(__x86_64__)
[[nodiscard]]
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
size_t FindSubstringCaseFoldedAvx2(
    const wchar_t* h_ptr,
    const wchar_t* n_ptr,
    size_t n_len,
    size_t max_start,
    size_t& io_index) noexcept {
    const wchar_t first_lower = n_ptr[0];
    const __m256i v256_first = _mm256_set1_epi16(static_cast<short>(first_lower));
    const __m256i v256_upper_a_m1 = _mm256_set1_epi16(static_cast<short>(L'A' - 1));
    const __m256i v256_upper_z_p1 = _mm256_set1_epi16(static_cast<short>(L'Z' + 1));
    const __m256i v256_case_bit = _mm256_set1_epi16(0x0020);

    size_t i = io_index;
    for (; i + 16 <= max_start + 1; i += 16) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h_ptr + i));
        const __m256i ge_a = _mm256_cmpgt_epi16(chunk, v256_upper_a_m1);
        const __m256i le_z = _mm256_cmpgt_epi16(v256_upper_z_p1, chunk);
        const __m256i is_upper_ascii = _mm256_and_si256(ge_a, le_z);
        const __m256i folded = _mm256_or_si256(chunk, _mm256_and_si256(is_upper_ascii, v256_case_bit));

        const __m256i eq_first = _mm256_cmpeq_epi16(folded, v256_first);
        uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(eq_first));

        while (mask != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask) >> 1);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    io_index = i;
                    _mm256_zeroupper();
                    return pos;
                }
            }
            mask &= ~(0x3u << (lane * 2));
        }
    }
    io_index = i;
    _mm256_zeroupper();
    return std::wstring_view::npos;
}
#endif

[[nodiscard]] std::wstring ExtractLowerExtension(std::wstring_view name, bool is_dir) {
    if (is_dir) {
        return L"";
    }
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= name.size()) {
        return L"";
    }
    std::wstring ext(name.substr(dot));
    for (wchar_t& ch : ext) {
        ch = FoldAsciiLower(ch);
    }
    return ext;
}

// ============================================================================
// Structured Query Parsing Helpers (Kind / Size / Date / Path / Tokenizing)
// ============================================================================

[[nodiscard]] bool MatchesKindExtension(
    SearchKindFilter kind,
    std::wstring_view lower_ext,
    bool is_directory) noexcept {
    switch (kind) {
        case SearchKindFilter::Any:
            return true;
        case SearchKindFilter::Folder:
            return is_directory;
        case SearchKindFilter::File:
            return !is_directory;
        case SearchKindFilter::Image:
            if (is_directory || lower_ext.empty()) return false;
            return lower_ext == L".png" || lower_ext == L".jpg" || lower_ext == L".jpeg" ||
                   lower_ext == L".webp" || lower_ext == L".gif" || lower_ext == L".bmp" ||
                   lower_ext == L".ico" || lower_ext == L".svg" || lower_ext == L".heic" ||
                   lower_ext == L".heif" || lower_ext == L".avif" || lower_ext == L".tif" ||
                   lower_ext == L".tiff" || lower_ext == L".raw" || lower_ext == L".psd" ||
                   lower_ext == L".dds" || lower_ext == L".tga" || lower_ext == L".jfif";
        case SearchKindFilter::Video:
            if (is_directory || lower_ext.empty()) return false;
            return lower_ext == L".mp4" || lower_ext == L".mkv" || lower_ext == L".avi" ||
                   lower_ext == L".mov" || lower_ext == L".wmv" || lower_ext == L".webm" ||
                   lower_ext == L".flv" || lower_ext == L".m4v" || lower_ext == L".ts" ||
                   lower_ext == L".mpg" || lower_ext == L".mpeg" || lower_ext == L".3gp";
        case SearchKindFilter::Audio:
            if (is_directory || lower_ext.empty()) return false;
            return lower_ext == L".mp3" || lower_ext == L".wav" || lower_ext == L".flac" ||
                   lower_ext == L".aac" || lower_ext == L".ogg" || lower_ext == L".opus" ||
                   lower_ext == L".m4a" || lower_ext == L".wma" || lower_ext == L".aiff" ||
                   lower_ext == L".mid" || lower_ext == L".midi";
        case SearchKindFilter::Document:
            if (is_directory || lower_ext.empty()) return false;
            return lower_ext == L".pdf" || lower_ext == L".doc" || lower_ext == L".docx" ||
                   lower_ext == L".xls" || lower_ext == L".xlsx" || lower_ext == L".ppt" ||
                   lower_ext == L".pptx" || lower_ext == L".txt" || lower_ext == L".md" ||
                   lower_ext == L".rtf" || lower_ext == L".csv" || lower_ext == L".odt" ||
                   lower_ext == L".ods" || lower_ext == L".odp" || lower_ext == L".epub" ||
                   lower_ext == L".log";
        case SearchKindFilter::Code:
            if (is_directory || lower_ext.empty()) return false;
            return lower_ext == L".c" || lower_ext == L".cc" || lower_ext == L".cpp" ||
                   lower_ext == L".cxx" || lower_ext == L".h" || lower_ext == L".hh" ||
                   lower_ext == L".hpp" || lower_ext == L".hxx" || lower_ext == L".inl" ||
                   lower_ext == L".cs" || lower_ext == L".py" || lower_ext == L".js" ||
                   lower_ext == L".mjs" || lower_ext == L".cjs" || lower_ext == L".ts" ||
                   lower_ext == L".tsx" || lower_ext == L".jsx" || lower_ext == L".rs" ||
                   lower_ext == L".go" || lower_ext == L".java" || lower_ext == L".kt" ||
                   lower_ext == L".swift" || lower_ext == L".json" || lower_ext == L".toml" ||
                   lower_ext == L".yaml" || lower_ext == L".yml" || lower_ext == L".xml" ||
                   lower_ext == L".html" || lower_ext == L".htm" || lower_ext == L".css" ||
                   lower_ext == L".scss" || lower_ext == L".sql" || lower_ext == L".ps1" ||
                   lower_ext == L".sh" || lower_ext == L".bat" || lower_ext == L".cmd" ||
                   lower_ext == L".cmake" || lower_ext == L".hlsl" || lower_ext == L".glsl" ||
                   lower_ext == L".lua" || lower_ext == L".rb" || lower_ext == L".php";
        case SearchKindFilter::Archive:
            if (is_directory || lower_ext.empty()) return false;
            return DirectoryEnumerator::IsArchiveExtension(lower_ext) ||
                   lower_ext == L".tar" || lower_ext == L".gz" || lower_ext == L".tgz" ||
                   lower_ext == L".xz" || lower_ext == L".bz2" || lower_ext == L".zst" ||
                   lower_ext == L".iso" || lower_ext == L".cab";
        case SearchKindFilter::Executable:
            if (is_directory || lower_ext.empty()) return false;
            return IsExecutableExtensionLower(lower_ext) || lower_ext == L".lnk";
        default:
            return true;
    }
}

[[nodiscard]] std::optional<SearchKindFilter> ParseKindValue(std::wstring_view val) noexcept {
    if (val == L"folder" || val == L"dir" || val == L"directory" || val == L"文件夹") {
        return SearchKindFilter::Folder;
    }
    if (val == L"file" || val == L"文件") {
        return SearchKindFilter::File;
    }
    if (val == L"image" || val == L"img" || val == L"pic" || val == L"picture" || val == L"photo" || val == L"图片") {
        return SearchKindFilter::Image;
    }
    if (val == L"video" || val == L"vid" || val == L"movie" || val == L"视频") {
        return SearchKindFilter::Video;
    }
    if (val == L"audio" || val == L"music" || val == L"sound" || val == L"音频") {
        return SearchKindFilter::Audio;
    }
    if (val == L"doc" || val == L"docs" || val == L"document" || val == L"文档") {
        return SearchKindFilter::Document;
    }
    if (val == L"code" || val == L"src" || val == L"source" || val == L"代码") {
        return SearchKindFilter::Code;
    }
    if (val == L"archive" || val == L"zip" || val == L"compressed" || val == L"压缩包") {
        return SearchKindFilter::Archive;
    }
    if (val == L"exe" || val == L"app" || val == L"program" || val == L"可执行文件") {
        return SearchKindFilter::Executable;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<uint64_t> ParseByteSizeLiteral(std::wstring_view s) noexcept {
    if (s.empty()) {
        return std::nullopt;
    }
    size_t num_end = 0;
    bool seen_dot = false;
    bool seen_digit = false;
    while (num_end < s.size()) {
        const wchar_t ch = s[num_end];
        if (ch >= L'0' && ch <= L'9') {
            seen_digit = true;
            ++num_end;
        } else if (ch == L'.' && !seen_dot) {
            seen_dot = true;
            ++num_end;
        } else {
            break;
        }
    }
    if (!seen_digit) {
        return std::nullopt;
    }

    double value = 0.0;
    double frac = 0.1;
    bool in_frac = false;
    for (size_t i = 0; i < num_end; ++i) {
        const wchar_t ch = s[i];
        if (ch == L'.') {
            in_frac = true;
            continue;
        }
        const double d = static_cast<double>(ch - L'0');
        if (!in_frac) {
            value = value * 10.0 + d;
        } else {
            value += d * frac;
            frac *= 0.1;
        }
    }

    const std::wstring_view unit = s.substr(num_end);
    double mult = 1.0;
    if (unit.empty() || unit == L"b") {
        mult = 1.0;
    } else if (unit == L"k" || unit == L"kb" || unit == L"kib") {
        mult = 1024.0;
    } else if (unit == L"m" || unit == L"mb" || unit == L"mib") {
        mult = 1024.0 * 1024.0;
    } else if (unit == L"g" || unit == L"gb" || unit == L"gib") {
        mult = 1024.0 * 1024.0 * 1024.0;
    } else if (unit == L"t" || unit == L"tb" || unit == L"tib") {
        mult = 1024.0 * 1024.0 * 1024.0 * 1024.0;
    } else {
        return std::nullopt;
    }

    const double total = value * mult;
    if (total < 0.0 || total >= static_cast<double>((std::numeric_limits<uint64_t>::max)())) {
        return (std::numeric_limits<uint64_t>::max)();
    }
    return static_cast<uint64_t>(total + 0.5);
}

[[nodiscard]] std::optional<SearchSizePredicate> ParseSizeValue(
    std::wstring_view val,
    bool is_negated) noexcept {
    constexpr uint64_t kKB = 1024ULL;
    constexpr uint64_t kMB = 1024ULL * 1024ULL;
    constexpr uint64_t kGB = 1024ULL * 1024ULL * 1024ULL;
    constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();

    SearchSizePredicate pred{};
    pred.is_negated = is_negated;

    if (val == L"empty") {
        pred.min_bytes = 0;
        pred.max_bytes = 0;
        pred.preset = SearchSizePreset::Empty;
        return pred;
    }
    if (val == L"tiny") {
        pred.min_bytes = 1;
        pred.max_bytes = 16 * kKB;
        pred.preset = SearchSizePreset::Tiny;
        return pred;
    }
    if (val == L"small") {
        pred.min_bytes = 16 * kKB + 1;
        pred.max_bytes = 1 * kMB;
        pred.preset = SearchSizePreset::Small;
        return pred;
    }
    if (val == L"medium") {
        pred.min_bytes = 1 * kMB + 1;
        pred.max_bytes = 128 * kMB;
        pred.preset = SearchSizePreset::Medium;
        return pred;
    }
    if (val == L"large") {
        pred.min_bytes = 128 * kMB + 1;
        pred.max_bytes = 1 * kGB;
        pred.preset = SearchSizePreset::Large;
        return pred;
    }
    if (val == L"huge" || val == L"gigantic") {
        pred.min_bytes = 1 * kGB + 1;
        pred.max_bytes = kMaxU64;
        pred.preset = SearchSizePreset::Huge;
        return pred;
    }

    pred.preset = SearchSizePreset::CustomRange;
    const size_t dots = val.find(L"..");
    if (dots != std::wstring_view::npos) {
        const std::wstring_view lhs = val.substr(0, dots);
        const std::wstring_view rhs = val.substr(dots + 2);
        if (lhs.empty() && rhs.empty()) {
            return std::nullopt;
        }
        if (!lhs.empty()) {
            const auto lo = ParseByteSizeLiteral(lhs);
            if (!lo) return std::nullopt;
            pred.min_bytes = *lo;
        }
        if (!rhs.empty()) {
            const auto hi = ParseByteSizeLiteral(rhs);
            if (!hi) return std::nullopt;
            pred.max_bytes = *hi;
        }
        if (pred.min_bytes > pred.max_bytes) {
            std::swap(pred.min_bytes, pred.max_bytes);
        }
        return pred;
    }

    if (val.starts_with(L">=")) {
        const auto v = ParseByteSizeLiteral(val.substr(2));
        if (!v) return std::nullopt;
        pred.min_bytes = *v;
        pred.max_bytes = kMaxU64;
        return pred;
    }
    if (val.starts_with(L"<=")) {
        const auto v = ParseByteSizeLiteral(val.substr(2));
        if (!v) return std::nullopt;
        pred.min_bytes = 0;
        pred.max_bytes = *v;
        return pred;
    }
    if (val.starts_with(L'>')) {
        const auto v = ParseByteSizeLiteral(val.substr(1));
        if (!v) return std::nullopt;
        pred.min_bytes = (*v < kMaxU64) ? (*v + 1) : kMaxU64;
        pred.max_bytes = kMaxU64;
        return pred;
    }
    if (val.starts_with(L'<')) {
        const auto v = ParseByteSizeLiteral(val.substr(1));
        if (!v) return std::nullopt;
        if (*v == 0) {
            // Impossible positive range <0
            pred.min_bytes = 1;
            pred.max_bytes = 0;
        } else {
            pred.min_bytes = 0;
            pred.max_bytes = *v - 1;
        }
        return pred;
    }
    if (val.starts_with(L'=')) {
        const auto v = ParseByteSizeLiteral(val.substr(1));
        if (!v) return std::nullopt;
        pred.min_bytes = *v;
        pred.max_bytes = *v;
        return pred;
    }

    const auto exact = ParseByteSizeLiteral(val);
    if (!exact) {
        return std::nullopt;
    }
    pred.min_bytes = *exact;
    pred.max_bytes = *exact;
    return pred;
}

[[nodiscard]] uint64_t LocalSystemTimeToUtcFileTime100ns(const SYSTEMTIME& local_st) noexcept {
    FILETIME local_ft{};
    FILETIME utc_ft{};
    if (!::SystemTimeToFileTime(&local_st, &local_ft)) {
        return 0;
    }
    if (!::LocalFileTimeToFileTime(&local_ft, &utc_ft)) {
        return 0;
    }
    return (static_cast<uint64_t>(utc_ft.dwHighDateTime) << 32) |
           static_cast<uint64_t>(utc_ft.dwLowDateTime);
}

[[nodiscard]] uint64_t OffsetLocalDayMidnightUtc100ns(
    const SYSTEMTIME& today_local,
    int delta_days) noexcept {
    constexpr int64_t kTicksPerDay = 86400LL * 10000000LL;
    SYSTEMTIME st = today_local;
    st.wHour = 0;
    st.wMinute = 0;
    st.wSecond = 0;
    st.wMilliseconds = 0;

    FILETIME local_ft{};
    if (!::SystemTimeToFileTime(&st, &local_ft)) {
        return 0;
    }
    int64_t ticks = static_cast<int64_t>(
        (static_cast<uint64_t>(local_ft.dwHighDateTime) << 32) |
        static_cast<uint64_t>(local_ft.dwLowDateTime));
    ticks += static_cast<int64_t>(delta_days) * kTicksPerDay;
    if (ticks < 0) {
        ticks = 0;
    }
    local_ft.dwLowDateTime = static_cast<DWORD>(static_cast<uint64_t>(ticks) & 0xFFFFFFFFULL);
    local_ft.dwHighDateTime = static_cast<DWORD>(static_cast<uint64_t>(ticks) >> 32);

    FILETIME utc_ft{};
    if (!::LocalFileTimeToFileTime(&local_ft, &utc_ft)) {
        return 0;
    }
    return (static_cast<uint64_t>(utc_ft.dwHighDateTime) << 32) |
           static_cast<uint64_t>(utc_ft.dwLowDateTime);
}

[[nodiscard]] bool ParseUIntDigits(std::wstring_view s, int& out_val) noexcept {
    if (s.empty() || s.size() > 4) {
        return false;
    }
    int v = 0;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') {
            return false;
        }
        v = v * 10 + static_cast<int>(ch - L'0');
    }
    out_val = v;
    return true;
}

// Parses YYYY, YYYY-MM, or YYYY-MM-DD (also accepting '/') into inclusive [start, end_exclusive - 1] UTC 100ns ticks.
[[nodiscard]] std::optional<std::pair<uint64_t, uint64_t>> ParseCalendarDateBounds(
    std::wstring_view s) noexcept {
    if (s.size() < 4) {
        return std::nullopt;
    }
    size_t sep1 = s.find_first_of(L"-/");
    int year = 0;
    int month = 0;
    int day = 0;
    int precision = 0; // 1 = year, 2 = month, 3 = day

    if (sep1 == std::wstring_view::npos) {
        if (s.size() != 4 || !ParseUIntDigits(s, year)) {
            return std::nullopt;
        }
        precision = 1;
    } else {
        if (!ParseUIntDigits(s.substr(0, sep1), year)) {
            return std::nullopt;
        }
        std::wstring_view rest = s.substr(sep1 + 1);
        size_t sep2 = rest.find_first_of(L"-/");
        if (sep2 == std::wstring_view::npos) {
            if (!ParseUIntDigits(rest, month)) {
                return std::nullopt;
            }
            precision = 2;
        } else {
            if (!ParseUIntDigits(rest.substr(0, sep2), month) ||
                !ParseUIntDigits(rest.substr(sep2 + 1), day)) {
                return std::nullopt;
            }
            precision = 3;
        }
    }

    if (year < 1601 || year > 9999) {
        return std::nullopt;
    }
    if (precision >= 2 && (month < 1 || month > 12)) {
        return std::nullopt;
    }
    if (precision == 3 && (day < 1 || day > 31)) {
        return std::nullopt;
    }

    SYSTEMTIME start_st{};
    start_st.wYear = static_cast<WORD>(year);
    start_st.wMonth = static_cast<WORD>(precision >= 2 ? month : 1);
    start_st.wDay = static_cast<WORD>(precision == 3 ? day : 1);

    const uint64_t start_utc = LocalSystemTimeToUtcFileTime100ns(start_st);
    if (start_utc == 0) {
        return std::nullopt;
    }

    uint64_t end_excl_utc = 0;
    if (precision == 1) {
        SYSTEMTIME next_st{};
        next_st.wYear = static_cast<WORD>(year + 1);
        next_st.wMonth = 1;
        next_st.wDay = 1;
        end_excl_utc = LocalSystemTimeToUtcFileTime100ns(next_st);
    } else if (precision == 2) {
        SYSTEMTIME next_st{};
        next_st.wYear = static_cast<WORD>(month == 12 ? year + 1 : year);
        next_st.wMonth = static_cast<WORD>(month == 12 ? 1 : month + 1);
        next_st.wDay = 1;
        end_excl_utc = LocalSystemTimeToUtcFileTime100ns(next_st);
    } else {
        end_excl_utc = OffsetLocalDayMidnightUtc100ns(start_st, 1);
    }

    if (end_excl_utc <= start_utc) {
        return std::nullopt;
    }
    return std::pair<uint64_t, uint64_t>{start_utc, end_excl_utc - 1};
}

[[nodiscard]] std::optional<SearchDatePredicate> ParseDateValue(
    std::wstring_view val,
    bool is_negated,
    const SYSTEMTIME& today_local) noexcept {
    constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();
    SearchDatePredicate pred{};
    pred.is_negated = is_negated;

    if (val == L"today" || val == L"今天") {
        pred.min_filetime_100ns = OffsetLocalDayMidnightUtc100ns(today_local, 0);
        pred.max_filetime_100ns = kMaxU64;
        pred.preset = SearchDatePreset::Today;
        return pred;
    }
    if (val == L"yesterday" || val == L"昨天") {
        const uint64_t y0 = OffsetLocalDayMidnightUtc100ns(today_local, -1);
        const uint64_t t0 = OffsetLocalDayMidnightUtc100ns(today_local, 0);
        pred.min_filetime_100ns = y0;
        pred.max_filetime_100ns = (t0 > 0) ? (t0 - 1) : 0;
        pred.preset = SearchDatePreset::Yesterday;
        return pred;
    }
    if (val == L"week" || val == L"7d" || val == L"本周" || val == L"最近7天") {
        pred.min_filetime_100ns = OffsetLocalDayMidnightUtc100ns(today_local, -6);
        pred.max_filetime_100ns = kMaxU64;
        pred.preset = SearchDatePreset::Week;
        return pred;
    }
    if (val == L"month" || val == L"30d" || val == L"本月" || val == L"最近30天") {
        pred.min_filetime_100ns = OffsetLocalDayMidnightUtc100ns(today_local, -29);
        pred.max_filetime_100ns = kMaxU64;
        pred.preset = SearchDatePreset::Month;
        return pred;
    }
    if (val == L"year" || val == L"365d" || val == L"最近一年") {
        pred.min_filetime_100ns = OffsetLocalDayMidnightUtc100ns(today_local, -364);
        pred.max_filetime_100ns = kMaxU64;
        pred.preset = SearchDatePreset::Year;
        return pred;
    }
    if (val == L"thisyear" || val == L"今年") {
        SYSTEMTIME jan1{};
        jan1.wYear = today_local.wYear;
        jan1.wMonth = 1;
        jan1.wDay = 1;
        pred.min_filetime_100ns = LocalSystemTimeToUtcFileTime100ns(jan1);
        pred.max_filetime_100ns = kMaxU64;
        pred.preset = SearchDatePreset::Year;
        return pred;
    }

    pred.preset = SearchDatePreset::CustomRange;
    const size_t dots = val.find(L"..");
    if (dots != std::wstring_view::npos) {
        const std::wstring_view lhs = val.substr(0, dots);
        const std::wstring_view rhs = val.substr(dots + 2);
        if (lhs.empty() && rhs.empty()) {
            return std::nullopt;
        }
        if (!lhs.empty()) {
            const auto lo = ParseCalendarDateBounds(lhs);
            if (!lo) return std::nullopt;
            pred.min_filetime_100ns = lo->first;
        }
        if (!rhs.empty()) {
            const auto hi = ParseCalendarDateBounds(rhs);
            if (!hi) return std::nullopt;
            pred.max_filetime_100ns = hi->second;
        }
        if (pred.min_filetime_100ns > pred.max_filetime_100ns) {
            std::swap(pred.min_filetime_100ns, pred.max_filetime_100ns);
        }
        return pred;
    }

    if (val.starts_with(L">=")) {
        const auto b = ParseCalendarDateBounds(val.substr(2));
        if (!b) return std::nullopt;
        pred.min_filetime_100ns = b->first;
        pred.max_filetime_100ns = kMaxU64;
        return pred;
    }
    if (val.starts_with(L"<=")) {
        const auto b = ParseCalendarDateBounds(val.substr(2));
        if (!b) return std::nullopt;
        pred.min_filetime_100ns = 0;
        pred.max_filetime_100ns = b->second;
        return pred;
    }
    if (val.starts_with(L'>')) {
        const auto b = ParseCalendarDateBounds(val.substr(1));
        if (!b) return std::nullopt;
        pred.min_filetime_100ns = (b->second < kMaxU64) ? (b->second + 1) : kMaxU64;
        pred.max_filetime_100ns = kMaxU64;
        return pred;
    }
    if (val.starts_with(L'<')) {
        const auto b = ParseCalendarDateBounds(val.substr(1));
        if (!b) return std::nullopt;
        pred.min_filetime_100ns = 0;
        pred.max_filetime_100ns = (b->first > 0) ? (b->first - 1) : 0;
        return pred;
    }
    if (val.starts_with(L'=')) {
        const auto b = ParseCalendarDateBounds(val.substr(1));
        if (!b) return std::nullopt;
        pred.min_filetime_100ns = b->first;
        pred.max_filetime_100ns = b->second;
        return pred;
    }

    const auto exact = ParseCalendarDateBounds(val);
    if (!exact) {
        return std::nullopt;
    }
    pred.min_filetime_100ns = exact->first;
    pred.max_filetime_100ns = exact->second;
    return pred;
}

[[nodiscard]] std::wstring_view CanonicalizeFilterKey(std::wstring_view lower_key) noexcept {
    if (lower_key == L"ext") return L"ext";
    if (lower_key == L"kind" || lower_key == L"type") return L"kind";
    if (lower_key == L"size") return L"size";
    if (lower_key == L"date" || lower_key == L"dm" || lower_key == L"modified" ||
        lower_key == L"deleted" || lower_key == L"dd") return L"date";
    if (lower_key == L"path" || lower_key == L"in" || lower_key == L"folder") return L"path";
    if (lower_key == L"scope") return L"scope";
    return {};
}

struct RawQueryToken {
    size_t raw_start = 0;
    size_t raw_end = 0;
    std::wstring text;       // Unquoted token content (original case)
    std::wstring lower_text; // Unquoted lowercase content
    bool is_quoted = false;
    bool is_negated = false;
    std::wstring_view filter_key_canonical; // Non-empty iff token is a recognized `key:value` filter
    std::wstring filter_value_lower;
    bool has_colon = false;
};

[[nodiscard]] std::vector<RawQueryToken> TokenizeRawQuery(std::wstring_view raw_query) {
    std::vector<RawQueryToken> tokens;
    size_t i = 0;
    const size_t n = raw_query.size();

    while (i < n) {
        while (i < n && IsQueryWhitespace(raw_query[i])) {
            ++i;
        }
        if (i >= n) {
            break;
        }

        RawQueryToken tok{};
        tok.raw_start = i;

        // Check leading '-' negation (only when followed by non-whitespace)
        if (raw_query[i] == L'-') {
            tok.is_negated = true;
            ++i;
            if (i >= n || IsQueryWhitespace(raw_query[i])) {
                tok.raw_end = i;
                tokens.push_back(std::move(tok));
                continue;
            }
        }

        // Case 1: Quoted phrase (e.g. "my file" or -"my file")
        if (raw_query[i] == L'"') {
            tok.is_quoted = true;
            ++i;
            const size_t content_start = i;
            while (i < n && raw_query[i] != L'"') {
                ++i;
            }
            const std::wstring_view inner = raw_query.substr(content_start, i - content_start);
            if (i < n && raw_query[i] == L'"') {
                ++i;
            }
            tok.raw_end = i;
            tok.text.assign(inner);
            tok.lower_text.reserve(inner.size());
            for (wchar_t ch : inner) {
                tok.lower_text.push_back(FoldUnicodeLower(ch));
            }
            tokens.push_back(std::move(tok));
            continue;
        }

        // Case 2: Unquoted word or `key:value` / `key:"quoted value"`
        const size_t word_start = i;
        size_t colon_pos = std::wstring_view::npos;
        while (i < n && !IsQueryWhitespace(raw_query[i])) {
            if (raw_query[i] == L':' && colon_pos == std::wstring_view::npos) {
                colon_pos = i;
                ++i;
                // Support key:"value with spaces"
                if (i < n && raw_query[i] == L'"') {
                    ++i;
                    while (i < n && raw_query[i] != L'"') {
                        ++i;
                    }
                    if (i < n && raw_query[i] == L'"') {
                        ++i;
                    }
                    break;
                }
                continue;
            }
            ++i;
        }
        tok.raw_end = i;

        const std::wstring_view raw_word = raw_query.substr(word_start, i - word_start);
        if (colon_pos != std::wstring_view::npos && colon_pos > word_start) {
            std::wstring key_lower;
            const std::wstring_view key_sv = raw_query.substr(word_start, colon_pos - word_start);
            key_lower.reserve(key_sv.size());
            for (wchar_t ch : key_sv) {
                key_lower.push_back(FoldAsciiLower(ch));
            }
            const std::wstring_view canon_key = CanonicalizeFilterKey(key_lower);
            if (!canon_key.empty()) {
                tok.has_colon = true;
                tok.filter_key_canonical = canon_key;
                std::wstring_view val_sv = raw_query.substr(colon_pos + 1, i - (colon_pos + 1));
                if (val_sv.size() >= 2 && val_sv.front() == L'"' && val_sv.back() == L'"') {
                    val_sv = val_sv.substr(1, val_sv.size() - 2);
                } else if (!val_sv.empty() && val_sv.front() == L'"') {
                    val_sv.remove_prefix(1);
                }
                tok.text.assign(raw_word);
                tok.filter_value_lower.reserve(val_sv.size());
                for (wchar_t ch : val_sv) {
                    tok.filter_value_lower.push_back(FoldUnicodeLower(ch));
                }
                tokens.push_back(std::move(tok));
                continue;
            }
        }

        tok.text.assign(raw_word);
        tok.lower_text.reserve(raw_word.size());
        for (wchar_t ch : raw_word) {
            tok.lower_text.push_back(FoldUnicodeLower(ch));
        }
        tokens.push_back(std::move(tok));
    }

    return tokens;
}

[[nodiscard]] bool EvaluateMetadataFilters(
    const SearchQuerySpec& spec,
    bool is_directory,
    std::wstring_view lower_ext,
    uint64_t file_size,
    uint64_t last_write_time_100ns,
    std::wstring_view parent_dir_for_path_filter,
    std::wstring_view relative_parent_for_path_filter) noexcept {
    // 1. Kind / Type predicates
    for (const auto& kp : spec.kind_predicates) {
        const bool matched = MatchesKindExtension(kp.kind, lower_ext, is_directory);
        if (kp.is_negated ? matched : !matched) {
            return false;
        }
    }

    // 2. Extension predicates (OR across values inside a single ext: predicate)
    for (const auto& ep : spec.ext_predicates) {
        bool matched = false;
        if (!is_directory && !lower_ext.empty()) {
            for (const auto& want_ext : ep.extensions_lower) {
                if (lower_ext == want_ext) {
                    matched = true;
                    break;
                }
            }
        }
        if (ep.is_negated ? matched : !matched) {
            return false;
        }
    }

    // 3. Size predicates (positive size filter always excludes directories)
    if (spec.has_positive_size_filter && is_directory) {
        return false;
    }
    for (const auto& sp : spec.size_predicates) {
        const bool in_range = !is_directory &&
                              (file_size >= sp.min_bytes && file_size <= sp.max_bytes);
        if (sp.is_negated ? in_range : !in_range) {
            return false;
        }
    }

    // 4. Date modified predicates
    for (const auto& dp : spec.date_predicates) {
        const bool in_range =
            (last_write_time_100ns >= dp.min_filetime_100ns &&
             last_write_time_100ns <= dp.max_filetime_100ns);
        if (dp.is_negated ? in_range : !in_range) {
            return false;
        }
    }

    // 5. Path / Parent folder predicates
    for (const auto& pp : spec.path_predicates) {
        bool matched = false;
        auto test_path = [&](std::wstring_view p) noexcept -> bool {
            if (p.empty()) {
                return false;
            }
            if (pp.is_wildcard) {
                return DualTrackSearchEngine::MatchWildcardCaseFolded(
                    p, pp.pattern_lower, nullptr, nullptr, false, !pp.is_negated);
            }
            if (HasNonAscii(pp.pattern_lower)) {
                return FindSubstringUnicodeCaseFolded(p, pp.pattern_lower) != std::wstring_view::npos;
            }
            return DualTrackSearchEngine::FindSubstringCaseFoldedSimd(p, pp.pattern_lower) !=
                   std::wstring_view::npos;
        };
        matched = test_path(relative_parent_for_path_filter) ||
                  test_path(parent_dir_for_path_filter);
        if (pp.is_negated ? matched : !matched) {
            return false;
        }
    }

    return true;
}

[[nodiscard]] SearchHitResult EvaluateNameTermsOnCandidate(
    std::wstring_view candidate_name,
    const SearchQuerySpec& spec,
    uint16_t directory_depth,
    bool is_directory) noexcept {
    SearchHitResult res{};
    res.depth = directory_depth;

    if (candidate_name.empty()) {
        return res;
    }

    // Filter-only query (e.g. "size:>10mb", "kind:image", "date:today")
    if (spec.name_terms.empty()) {
        res.rank = SearchMatchRank::SubstringMatch;
        return res;
    }

    const auto compute_stem_len = [&]() noexcept -> size_t {
        if (is_directory) {
            return candidate_name.size();
        }
        const size_t dot_pos = candidate_name.find_last_of(L'.');
        return (dot_pos != std::wstring_view::npos && dot_pos > 0)
                   ? dot_pos
                   : candidate_name.size();
    };

    // Fast path for strictly monotonic plain literal query (contiguous full-query match bonus)
    if (spec.is_strictly_monotonic_literal && spec.name_terms.size() > 1 &&
        !HasNonAscii(spec.normalized_query)) {
        const size_t full_pos =
            DualTrackSearchEngine::FindSubstringCaseFoldedSimd(candidate_name, spec.normalized_query);
        if (full_pos != std::wstring_view::npos) {
            AddHighlightSpan(res, full_pos, spec.normalized_query.size());
            if (full_pos == 0) {
                const size_t stem_len = compute_stem_len();
                if (spec.normalized_query.size() == candidate_name.size() ||
                    spec.normalized_query.size() == stem_len) {
                    res.rank = SearchMatchRank::ExactMatch;
                } else {
                    res.rank = SearchMatchRank::PrefixMatch;
                }
            } else {
                res.rank = SearchMatchRank::SubstringMatch;
            }
            return res;
        }
    }

    int candidate_has_hanzi_state = -1;
    bool has_positive_term = false;
    bool used_pinyin = false;
    bool all_prefix_or_exact = true;
    bool any_exact = false;
    bool any_prefix = false;

    for (const auto& term : spec.name_terms) {
        bool matched = false;
        size_t match_pos = std::wstring_view::npos;
        size_t match_len = 0;
        bool term_used_pinyin = false;
        bool term_is_exact = false;
        bool term_is_prefix = false;

        if (term.is_wildcard) {
            uint16_t hl_s = 0;
            uint16_t hl_l = 0;
            const bool pat_starts_wild =
                !term.pattern_lower.empty() &&
                (term.pattern_lower.front() == L'*' || term.pattern_lower.front() == L'?');
            const bool pat_ends_star =
                !term.pattern_lower.empty() && term.pattern_lower.back() == L'*';

            if (term.is_negated || (!pat_starts_wild && pat_ends_star)) {
                // Negated wildcards (e.g. -*.c) and explicit prefix globs (e.g. rep*) stay anchored.
                matched = DualTrackSearchEngine::MatchWildcardCaseFolded(
                    candidate_name, term.pattern_lower, &hl_s, &hl_l, false, false);
                if (matched) {
                    term_is_prefix = !pat_starts_wild;
                }
            } else {
                // Prefer exact full-string glob rank (e.g. "*.pdf" -> "a.pdf" above "a.pdf.bak"),
                // then allow implicit trailing wildcard (e.g. "*.pd" -> "a.pdf") and unanchored match.
                if (DualTrackSearchEngine::MatchWildcardCaseFolded(
                        candidate_name, term.pattern_lower, &hl_s, &hl_l, false, false)) {
                    matched = true;
                    term_is_prefix = true;
                } else if (!pat_starts_wild &&
                           DualTrackSearchEngine::MatchWildcardCaseFolded(
                               candidate_name, term.pattern_lower, &hl_s, &hl_l, false, true)) {
                    matched = true;
                    term_is_prefix = true;
                } else if (DualTrackSearchEngine::MatchWildcardCaseFolded(
                               candidate_name, term.pattern_lower, &hl_s, &hl_l, !pat_starts_wild, true)) {
                    matched = true;
                    term_is_prefix = false;
                }
            }

            if (matched) {
                match_pos = hl_s;
                match_len = hl_l;
            }
        } else {
            const size_t pos = term.has_non_ascii
                ? FindSubstringUnicodeCaseFolded(candidate_name, term.pattern_lower)
                : DualTrackSearchEngine::FindSubstringCaseFoldedSimd(candidate_name, term.pattern_lower);
            if (pos != std::wstring_view::npos) {
                matched = true;
                match_pos = pos;
                match_len = term.pattern_lower.size();
                if (pos == 0) {
                    term_is_prefix = true;
                    const size_t stem_len = compute_stem_len();
                    if (term.pattern_lower.size() == candidate_name.size() ||
                        term.pattern_lower.size() == stem_len) {
                        term_is_exact = true;
                    }
                }
            } else if (!term.is_quoted && !term.is_negated && term.has_ascii_alpha) {
                if (candidate_has_hanzi_state < 0) {
                    candidate_has_hanzi_state = HasHanzi(candidate_name) ? 1 : 0;
                }
                if (candidate_has_hanzi_state == 1) {
                    size_t py_pos = 0;
                    size_t py_len = 0;
                    if (core::PinyinMatcher::MatchPinyin(candidate_name, term.pattern_lower, &py_pos, &py_len)) {
                        matched = true;
                        term_used_pinyin = true;
                        match_pos = py_pos;
                        match_len = py_len;
                    }
                }
            }
        }

        if (term.is_negated) {
            if (matched) {
                return SearchHitResult{};
            }
            continue;
        }

        has_positive_term = true;
        if (!matched) {
            return SearchHitResult{};
        }

        if (term_used_pinyin) {
            used_pinyin = true;
            all_prefix_or_exact = false;
        } else if (term_is_exact) {
            any_exact = true;
            any_prefix = true;
        } else if (term_is_prefix) {
            any_prefix = true;
        } else {
            all_prefix_or_exact = false;
        }

        if (match_len > 0 && match_pos != std::wstring_view::npos) {
            AddHighlightSpan(res, match_pos, match_len);
        }
    }

    if (!has_positive_term) {
        // Pure negative name terms (e.g., "-tmp" or "-*.pdb")
        res.rank = SearchMatchRank::SubstringMatch;
        return res;
    }

    if (used_pinyin) {
        res.rank = SearchMatchRank::PinyinInitialsMatch;
    } else if (spec.name_terms.size() == 1 && any_exact) {
        res.rank = SearchMatchRank::ExactMatch;
    } else if (any_prefix && (spec.name_terms.size() == 1 || all_prefix_or_exact || res.highlight_start == 0)) {
        res.rank = SearchMatchRank::PrefixMatch;
    } else {
        res.rank = SearchMatchRank::SubstringMatch;
    }
    return res;
}

[[nodiscard]] std::wstring_view ExtractParentView(std::wstring_view full_path) noexcept {
    if (full_path.empty()) {
        return {};
    }
    // Strip extended-length prefix view
    if (full_path.starts_with(L"\\\\?\\UNC\\")) {
        // Caller-level normalization handles UNC if needed; fall back to normal slash search
    } else if (full_path.starts_with(L"\\\\?\\")) {
        full_path.remove_prefix(4);
    }
    while (full_path.size() > 3 && (full_path.back() == L'\\' || full_path.back() == L'/')) {
        full_path.remove_suffix(1);
    }
    const size_t sep = full_path.find_last_of(L"\\/");
    if (sep == std::wstring_view::npos) {
        return {};
    }
    if (sep == 2 && full_path[1] == L':') {
        return full_path.substr(0, 3);
    }
    return full_path.substr(0, sep);
}

[[nodiscard]] bool ViolatesAnyNegatedNameTerm(
    std::wstring_view candidate_name,
    const SearchQuerySpec& spec) noexcept {
    for (const auto& term : spec.name_terms) {
        if (!term.is_negated) {
            continue;
        }
        bool matched = false;
        if (term.is_wildcard) {
            matched = DualTrackSearchEngine::MatchWildcardCaseFolded(
                candidate_name, term.pattern_lower, nullptr, nullptr, false, false);
        } else {
            const size_t pos = term.has_non_ascii
                ? FindSubstringUnicodeCaseFolded(candidate_name, term.pattern_lower)
                : DualTrackSearchEngine::FindSubstringCaseFoldedSimd(
                      candidate_name, term.pattern_lower);
            matched = (pos != std::wstring_view::npos);
        }
        if (matched) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] SearchHitResult EvaluateTrack1Entry(
    const DirectoryEntry& entry,
    const SearchQuerySpec& spec,
    std::wstring_view root_folder_path) noexcept {
    if (!spec.has_effective_criteria) {
        // Incomplete trailing filter predicate only (e.g. user just typed "ext:" or "-"):
        // keep Track 1 entries visible without flicker until a value is typed.
        SearchHitResult passthrough{};
        passthrough.rank = SearchMatchRank::SubstringMatch;
        passthrough.depth = 0;
        return passthrough;
    }

    std::wstring_view parent_view;
    std::wstring rel_parent;
    if (!spec.path_predicates.empty()) {
        parent_view = ExtractParentView(entry.full_path);
        rel_parent = DualTrackSearchEngine::ComputeRelativeParentLocation(
            entry.full_path, root_folder_path);
    }

    if (!EvaluateMetadataFilters(
            spec,
            entry.is_directory,
            entry.extension,
            entry.file_size,
            entry.last_write_time_100ns,
            parent_view,
            rel_parent)) {
        return SearchHitResult{};
    }

    SearchHitResult hit = EvaluateNameTermsOnCandidate(
        entry.display_name,
        spec,
        0,
        entry.is_directory);
    if (hit.IsMatched()) {
        if (!entry.is_directory &&
            entry.raw_name.size() != entry.display_name.size() &&
            !IsNeverShowExtLower(entry.extension) &&
            ViolatesAnyNegatedNameTerm(entry.raw_name, spec)) {
            return SearchHitResult{};
        }
        ClampAllHighlightSpans(hit, entry.display_name.size());
        return hit;
    }

    // When show_file_extensions is disabled, allow matching visible file extensions on regular files
    // (including wildcards like "*.cpp"), while excluding NeverShowExt types (.lnk, .url, etc.).
    if (!entry.is_directory &&
        entry.raw_name.size() != entry.display_name.size() &&
        !IsNeverShowExtLower(entry.extension)) {
        hit = EvaluateNameTermsOnCandidate(
            entry.raw_name,
            spec,
            0,
            false);
        if (hit.IsMatched()) {
            if (entry.raw_name.starts_with(entry.display_name)) {
                ClampAllHighlightSpans(hit, entry.display_name.size());
            } else {
                hit.highlight_start = 0;
                hit.highlight_length = 0;
                hit.highlight_start_2 = 0;
                hit.highlight_length_2 = 0;
                hit.highlight_start_3 = 0;
                hit.highlight_length_3 = 0;
            }
        }
    }

    return hit;
}

} // namespace

// ============================================================================
// DualTrackSearchEngine Lifecycle & Accessors
// ============================================================================

DualTrackSearchEngine::DualTrackSearchEngine()
    : async_lifetime_(std::make_shared<AsyncSearchLifetime>()) {}

DualTrackSearchEngine::~DualTrackSearchEngine() {
    Shutdown();
}

void DualTrackSearchEngine::Initialize(
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    core::ConfigCenter* config_center) {
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    config_center_ = config_center;
    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        async_lifetime_ = std::make_shared<AsyncSearchLifetime>();
    }
    async_lifetime_->AttachEventBus(event_bus_);
}

void DualTrackSearchEngine::Shutdown() noexcept {
    if (async_lifetime_) {
        async_lifetime_->DetachAndInvalidate();
    }
    CancelSearch();
}

void DualTrackSearchEngine::SetBaseDirectorySnapshot(
    std::shared_ptr<const DirectorySnapshot> base_snapshot) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    const uint64_t new_gen = base_snapshot ? base_snapshot->generation_id : 0;
    const std::wstring new_folder = base_snapshot ? base_snapshot->folder_path : L"";

    if (new_gen != bound_base_generation_ || new_folder != bound_base_folder_) {
        narrowing_stack_.clear();
        completed_track2_cache_.reset();
        if (new_folder != bound_base_folder_) {
            sort_override_.reset();
            if (async_lifetime_) {
                async_lifetime_->SetSortOverride(std::nullopt);
            }
        }
        bound_base_generation_ = new_gen;
        bound_base_folder_ = new_folder;
        track2_launched_for_current_query_ = false;
    }
    base_snapshot_ = std::move(base_snapshot);
}

std::shared_ptr<const DirectorySnapshot> DualTrackSearchEngine::GetBaseDirectorySnapshot() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return base_snapshot_;
}

void DualTrackSearchEngine::SetSortOverride(
    std::optional<std::pair<shell_view::ShellSortField, bool>> sort_override) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    sort_override_ = sort_override;
    if (async_lifetime_) {
        async_lifetime_->SetSortOverride(sort_override);
    }
}

std::optional<std::pair<shell_view::ShellSortField, bool>> DualTrackSearchEngine::GetSortOverride() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return sort_override_;
}

std::wstring DualTrackSearchEngine::GetActiveQuery() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return active_query_;
}

void DualTrackSearchEngine::CancelSearch() noexcept {
    if (async_lifetime_) {
        async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    search_active_.store(false, std::memory_order_release);

    std::lock_guard<std::mutex> lock(state_mutex_);
    (void)active_stop_source_.request_stop();
    active_stop_source_ = std::stop_source{};
    active_query_.clear();
    active_query_spec_.reset();
    completed_track2_cache_.reset();
    sort_override_.reset();
    if (async_lifetime_) {
        async_lifetime_->SetSortOverride(std::nullopt);
    }
    active_query_base_generation_ = 0;
    track2_launched_for_current_query_ = false;
}

void DualTrackSearchEngine::InvalidateCompletedTrack2Cache() noexcept {
    std::lock_guard<std::mutex> lock(state_mutex_);
    completed_track2_cache_.reset();
}

// ============================================================================
// Static Query Parser, Filter UI Helpers & Relative Path Computation
// ============================================================================

SearchQuerySpec DualTrackSearchEngine::ParseQuery(std::wstring_view raw_query) {
    SearchQuerySpec spec{};
    spec.normalized_query = NormalizeSearchQuery(raw_query);
    if (spec.normalized_query.empty()) {
        return spec;
    }

    SYSTEMTIME today_local{};
    ::GetLocalTime(&today_local);

    const auto tokens = TokenizeRawQuery(raw_query);
    bool monotonic = true;

    for (const auto& tok : tokens) {
        if (tok.is_negated && tok.text.empty() && tok.filter_key_canonical.empty()) {
            // Standalone '-' while typing
            spec.has_incomplete_predicate = true;
            monotonic = false;
            continue;
        }

        if (!tok.filter_key_canonical.empty()) {
            monotonic = false;
            const std::wstring_view key = tok.filter_key_canonical;
            const std::wstring_view val = tok.filter_value_lower;
            if (val.empty()) {
                spec.has_incomplete_predicate = true;
                continue;
            }

            if (key == L"scope") {
                if (val == L"current" || val == L"local" || val == L"here" || val == L"当前") {
                    spec.scope_current_only = !tok.is_negated;
                    spec.has_effective_criteria = true;
                } else if (val == L"subfolders" || val == L"all" || val == L"recursive" || val == L"子文件夹") {
                    spec.scope_current_only = tok.is_negated;
                    spec.has_effective_criteria = true;
                } else {
                    spec.has_incomplete_predicate = true;
                }
                continue;
            }

            if (key == L"ext") {
                SearchExtPredicate ep{};
                ep.is_negated = tok.is_negated;
                size_t p = 0;
                while (p < val.size()) {
                    size_t next = val.find_first_of(L";,", p);
                    std::wstring_view part = (next == std::wstring_view::npos)
                        ? val.substr(p)
                        : val.substr(p, next - p);
                    while (!part.empty() && (part.front() == L'*' || part.front() == L'.')) {
                        part.remove_prefix(1);
                    }
                    if (!part.empty()) {
                        std::wstring norm_ext;
                        norm_ext.reserve(part.size() + 1);
                        norm_ext.push_back(L'.');
                        for (wchar_t ch : part) {
                            norm_ext.push_back(FoldAsciiLower(ch));
                        }
                        ep.extensions_lower.push_back(std::move(norm_ext));
                    }
                    if (next == std::wstring_view::npos) {
                        break;
                    }
                    p = next + 1;
                }
                if (!ep.extensions_lower.empty()) {
                    spec.ext_predicates.push_back(std::move(ep));
                    spec.has_effective_criteria = true;
                } else {
                    spec.has_incomplete_predicate = true;
                }
                continue;
            }

            if (key == L"kind") {
                if (const auto kind_opt = ParseKindValue(val)) {
                    spec.kind_predicates.push_back(SearchKindPredicate{*kind_opt, tok.is_negated});
                    spec.has_effective_criteria = true;
                } else {
                    spec.has_incomplete_predicate = true;
                }
                continue;
            }

            if (key == L"size") {
                if (const auto size_opt = ParseSizeValue(val, tok.is_negated)) {
                    if (!size_opt->is_negated) {
                        spec.has_positive_size_filter = true;
                    }
                    spec.size_predicates.push_back(*size_opt);
                    spec.has_effective_criteria = true;
                } else {
                    spec.has_incomplete_predicate = true;
                }
                continue;
            }

            if (key == L"date") {
                if (const auto date_opt = ParseDateValue(val, tok.is_negated, today_local)) {
                    spec.date_predicates.push_back(*date_opt);
                    spec.has_effective_criteria = true;
                } else {
                    spec.has_incomplete_predicate = true;
                }
                continue;
            }

            if (key == L"path") {
                SearchPathPredicate pp{};
                pp.is_negated = tok.is_negated;
                pp.pattern_lower.reserve(val.size());
                for (wchar_t ch : val) {
                    pp.pattern_lower.push_back(ch == L'/' ? L'\\' : ch);
                }
                pp.is_wildcard = HasWildcardChars(pp.pattern_lower);
                spec.path_predicates.push_back(std::move(pp));
                spec.has_effective_criteria = true;
                continue;
            }
        }

        if (tok.lower_text.empty()) {
            continue;
        }

        SearchNameTerm term{};
        term.pattern_lower = tok.lower_text;
        term.is_quoted = tok.is_quoted;
        term.is_negated = tok.is_negated;
        term.is_wildcard = !tok.is_quoted && HasWildcardChars(term.pattern_lower);
        term.has_non_ascii = HasNonAscii(term.pattern_lower);
        term.has_ascii_alpha = HasAsciiAlpha(term.pattern_lower);

        if (term.is_quoted || term.is_negated || term.is_wildcard || term.has_non_ascii) {
            monotonic = false;
        }

        spec.name_terms.push_back(std::move(term));
        spec.has_effective_criteria = true;
    }

    spec.is_strictly_monotonic_literal =
        monotonic &&
        !spec.name_terms.empty() &&
        !spec.scope_current_only &&
        spec.ext_predicates.empty() &&
        spec.kind_predicates.empty() &&
        spec.size_predicates.empty() &&
        spec.date_predicates.empty() &&
        spec.path_predicates.empty();

    return spec;
}

SearchFilterUiSummary DualTrackSearchEngine::SummarizeFiltersForUi(
    std::wstring_view raw_query,
    bool ignore_scope) {
    SearchFilterUiSummary summary{};
    const SearchQuerySpec spec = ParseQuery(raw_query);

    summary.scope_current_only = !ignore_scope && spec.scope_current_only;
    if (summary.scope_current_only) {
        ++summary.active_filter_count;
    }

    for (const auto& kp : spec.kind_predicates) {
        if (!kp.is_negated && kp.kind != SearchKindFilter::Any) {
            summary.active_kind = kp.kind;
        }
    }
    if (!spec.kind_predicates.empty()) {
        ++summary.active_filter_count;
    }

    for (const auto& dp : spec.date_predicates) {
        if (!dp.is_negated) {
            summary.active_date_preset = dp.preset;
        }
    }
    if (!spec.date_predicates.empty()) {
        ++summary.active_filter_count;
    }

    for (const auto& sp : spec.size_predicates) {
        if (!sp.is_negated) {
            summary.active_size_preset = sp.preset;
        }
    }
    if (!spec.size_predicates.empty()) {
        ++summary.active_filter_count;
    }

    summary.has_ext_filter = !spec.ext_predicates.empty();
    if (summary.has_ext_filter) {
        ++summary.active_filter_count;
    }

    summary.has_path_filter = !spec.path_predicates.empty();
    for (const auto& pp : spec.path_predicates) {
        if (!pp.is_negated && !pp.pattern_lower.empty()) {
            summary.active_path_filter_lower = pp.pattern_lower;
            break;
        }
    }
    if (summary.has_path_filter) {
        ++summary.active_filter_count;
    }

    for (const auto& nt : spec.name_terms) {
        if (nt.is_wildcard) {
            summary.has_wildcard = true;
            break;
        }
    }

    return summary;
}

std::wstring DualTrackSearchEngine::ApplyFilterTokenToQuery(
    std::wstring_view raw_query,
    std::wstring_view canonical_key,
    std::wstring_view value) {
    const std::wstring_view target_key = CanonicalizeFilterKey(canonical_key);
    if (target_key.empty()) {
        return std::wstring(raw_query);
    }

    const auto tokens = TokenizeRawQuery(raw_query);
    std::vector<std::wstring> rebuilt;
    rebuilt.reserve(tokens.size() + 1);

    bool replaced = false;
    auto format_new_token = [&]() -> std::wstring {
        std::wstring out;
        out.append(target_key);
        out.push_back(L':');
        const bool needs_quotes =
            value.find_first_of(L" \t") != std::wstring_view::npos;
        if (needs_quotes) {
            out.push_back(L'"');
            out.append(value);
            out.push_back(L'"');
        } else {
            out.append(value);
        }
        return out;
    };

    for (const auto& tok : tokens) {
        if (!tok.is_negated && tok.filter_key_canonical == target_key) {
            if (!value.empty() && !replaced) {
                rebuilt.push_back(format_new_token());
                replaced = true;
            }
            continue;
        }
        rebuilt.emplace_back(raw_query.substr(tok.raw_start, tok.raw_end - tok.raw_start));
    }

    if (!value.empty() && !replaced) {
        rebuilt.push_back(format_new_token());
    }

    std::wstring joined;
    for (size_t i = 0; i < rebuilt.size(); ++i) {
        if (i > 0) {
            joined.push_back(L' ');
        }
        joined.append(rebuilt[i]);
    }
    return joined;
}

std::wstring DualTrackSearchEngine::ClearAllFiltersFromQuery(std::wstring_view raw_query) {
    const auto tokens = TokenizeRawQuery(raw_query);
    std::wstring joined;
    for (const auto& tok : tokens) {
        if (!tok.filter_key_canonical.empty()) {
            continue;
        }
        if (!joined.empty()) {
            joined.push_back(L' ');
        }
        joined.append(raw_query.substr(tok.raw_start, tok.raw_end - tok.raw_start));
    }
    return joined;
}

std::wstring DualTrackSearchEngine::ComputeRelativeParentLocation(
    std::wstring_view full_path,
    std::wstring_view root_folder_path) {
    if (full_path.empty()) {
        return {};
    }
    std::wstring clean_full = os::FileSystemUtils::StripExtendedLengthPrefix(full_path);
    while (clean_full.size() > 3 && (clean_full.back() == L'\\' || clean_full.back() == L'/')) {
        clean_full.pop_back();
    }
    const size_t sep = clean_full.find_last_of(L"\\/");
    if (sep == std::wstring::npos) {
        return {};
    }

    std::wstring parent = (sep == 2 && clean_full[1] == L':')
        ? clean_full.substr(0, 3)
        : clean_full.substr(0, sep);

    if (root_folder_path.empty() ||
        StartsWithAsciiCaseInsensitive(root_folder_path, L"shell:") ||
        root_folder_path.starts_with(L"::{")) {
        return parent;
    }

    std::wstring clean_root = os::FileSystemUtils::StripExtendedLengthPrefix(root_folder_path);
    while (clean_root.size() > 3 && (clean_root.back() == L'\\' || clean_root.back() == L'/')) {
        clean_root.pop_back();
    }
    if (clean_root.empty()) {
        return parent;
    }

    // Exact match with root -> direct child in current folder (empty relative location)
    if (EqualsAsciiCaseInsensitive(parent, clean_root)) {
        return {};
    }

    // Check if parent is nested inside root_folder_path
    const bool root_ends_slash = (clean_root.back() == L'\\' || clean_root.back() == L'/');
    if (root_ends_slash) {
        if (parent.size() > clean_root.size() &&
            StartsWithAsciiCaseInsensitive(parent, clean_root)) {
            return parent.substr(clean_root.size());
        }
    } else {
        if (parent.size() > clean_root.size() + 1 &&
            StartsWithAsciiCaseInsensitive(parent, clean_root) &&
            (parent[clean_root.size()] == L'\\' || parent[clean_root.size()] == L'/')) {
            return parent.substr(clean_root.size() + 1);
        }
    }

    return parent;
}

SearchHitResult DualTrackSearchEngine::EvaluateQuerySpec(
    const SearchQuerySpec& spec,
    std::wstring_view display_name,
    std::wstring_view extension_lower,
    std::wstring_view parent_location,
    bool is_directory,
    uint64_t file_size_bytes,
    uint64_t timestamp_100ns) noexcept {
    if (!spec.has_effective_criteria) {
        SearchHitResult passthrough{};
        passthrough.rank = SearchMatchRank::SubstringMatch;
        return passthrough;
    }

    if (!EvaluateMetadataFilters(
            spec,
            is_directory,
            extension_lower,
            file_size_bytes,
            timestamp_100ns,
            parent_location,
            parent_location)) {
        return SearchHitResult{};
    }

    SearchHitResult hit = EvaluateNameTermsOnCandidate(display_name, spec, 0, is_directory);
    if (hit.IsMatched()) {
        ClampAllHighlightSpans(hit, display_name.size());
    }
    return hit;
}

// ============================================================================
// Hardware-Accelerated Substring Search & Iterative O(N) Wildcard Matcher
// ============================================================================

size_t DualTrackSearchEngine::FindSubstringCaseFoldedSimd(
    std::wstring_view haystack,
    std::wstring_view lowercase_needle) noexcept {
    if (lowercase_needle.empty()) {
        return 0;
    }
    if (haystack.size() < lowercase_needle.size()) {
        return std::wstring_view::npos;
    }

    const size_t n_len = lowercase_needle.size();
    const size_t max_start = haystack.size() - n_len;
    const wchar_t first_lower = lowercase_needle[0];
    const wchar_t* h_ptr = haystack.data();
    const wchar_t* n_ptr = lowercase_needle.data();

    size_t i = 0;

#if defined(_M_X64) || defined(__x86_64__)
    if (HasAvx2RuntimeSupport() && max_start + 1 >= 16) {
        const size_t avx2_pos = FindSubstringCaseFoldedAvx2(h_ptr, n_ptr, n_len, max_start, i);
        if (avx2_pos != std::wstring_view::npos) {
            return avx2_pos;
        }
    }

    const __m128i v_first = _mm_set1_epi16(static_cast<short>(first_lower));
    const __m128i v_upper_a_minus_1 = _mm_set1_epi16(static_cast<short>(L'A' - 1));
    const __m128i v_upper_z_plus_1 = _mm_set1_epi16(static_cast<short>(L'Z' + 1));
    const __m128i v_case_bit = _mm_set1_epi16(0x0020);

    for (; i + 8 <= max_start + 1; i += 8) {
        const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h_ptr + i));
        const __m128i ge_a = _mm_cmpgt_epi16(chunk, v_upper_a_minus_1);
        const __m128i le_z = _mm_cmplt_epi16(chunk, v_upper_z_plus_1);
        const __m128i is_upper_ascii = _mm_and_si128(ge_a, le_z);
        const __m128i folded = _mm_or_si128(chunk, _mm_and_si128(is_upper_ascii, v_case_bit));

        const __m128i eq_first = _mm_cmpeq_epi16(folded, v_first);
        uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(eq_first));

        while (mask != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask) >> 1);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask &= ~(0x3u << (lane * 2));
        }
    }
#elif defined(_M_ARM64) || defined(__aarch64__)
    const uint16x8_t v_first = vdupq_n_u16(static_cast<uint16_t>(first_lower));
    const uint16x8_t v_upper_a = vdupq_n_u16(static_cast<uint16_t>(L'A'));
    const uint16x8_t v_upper_z = vdupq_n_u16(static_cast<uint16_t>(L'Z'));
    const uint16x8_t v_case_bit = vdupq_n_u16(0x0020u);

    auto fold_and_eq_neon8 = [&](const wchar_t* src) noexcept -> uint16x8_t {
        const uint16x8_t chunk = vld1q_u16(reinterpret_cast<const uint16_t*>(src));
        const uint16x8_t is_upper = vandq_u16(vcgeq_u16(chunk, v_upper_a), vcleq_u16(chunk, v_upper_z));
        const uint16x8_t folded = vorrq_u16(chunk, vandq_u16(is_upper, v_case_bit));
        return vceqq_u16(folded, v_first);
    };

    for (; i + 16 <= max_start + 1; i += 16) {
        const uint16x8_t eq0 = fold_and_eq_neon8(h_ptr + i);
        const uint16x8_t eq1 = fold_and_eq_neon8(h_ptr + i + 8);
        const uint64_t any_mask = vget_lane_u64(
            vreinterpret_u64_u8(vshrn_n_u16(vorrq_u16(eq0, eq1), 8)),
            0);
        if (any_mask == 0) {
            continue;
        }

        uint64_t mask0 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq0, 8)), 0);
        while (mask0 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask0) >> 3);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask0 &= ~(0xFFULL << (lane * 8));
        }

        uint64_t mask1 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq1, 8)), 0);
        while (mask1 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask1) >> 3);
            const size_t pos = i + 8 + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask1 &= ~(0xFFULL << (lane * 8));
        }
    }

    for (; i + 8 <= max_start + 1; i += 8) {
        const uint16x8_t eq_first = fold_and_eq_neon8(h_ptr + i);
        uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(eq_first, 8)), 0);
        while (mask64 != 0) {
            const size_t lane = static_cast<size_t>(std::countr_zero(mask64) >> 3);
            const size_t pos = i + lane;
            if (pos <= max_start) {
                if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + pos + 1, n_ptr + 1, n_len - 1)) {
                    return pos;
                }
            }
            mask64 &= ~(0xFFULL << (lane * 8));
        }
    }
#endif

    for (; i <= max_start; ++i) {
        if (FoldAsciiLower(h_ptr[i]) == first_lower) {
            if (n_len == 1 || EqualsSubstringCaseFolded(h_ptr + i + 1, n_ptr + 1, n_len - 1)) {
                return i;
            }
        }
    }

    return std::wstring_view::npos;
}

bool DualTrackSearchEngine::MatchWildcardCaseFolded(
    std::wstring_view text,
    std::wstring_view lowercase_pattern,
    uint16_t* out_highlight_start,
    uint16_t* out_highlight_length,
    bool allow_leading_wildcard,
    bool allow_trailing_wildcard) noexcept {
    if (out_highlight_start != nullptr) *out_highlight_start = 0;
    if (out_highlight_length != nullptr) *out_highlight_length = 0;

    const size_t tlen = text.size();
    const size_t plen = lowercase_pattern.size();
    if (plen == 0) {
        return (tlen == 0) || allow_leading_wildcard || allow_trailing_wildcard;
    }

    const bool unicode_pat = HasNonAscii(lowercase_pattern);
    size_t ti = 0;
    size_t pi = 0;
    size_t star_pi = allow_leading_wildcard ? 0 : std::wstring_view::npos;
    size_t star_ti = 0;
    bool matched_via_trailing = false;

    while (ti < tlen) {
        if (pi < plen && lowercase_pattern[pi] == L'*') {
            while (pi < plen && lowercase_pattern[pi] == L'*') {
                ++pi;
            }
            star_pi = pi;
            star_ti = ti;
        } else if (pi < plen &&
                   (lowercase_pattern[pi] == L'?' ||
                    (unicode_pat ? FoldUnicodeLower(text[ti]) : FoldAsciiLower(text[ti])) ==
                        lowercase_pattern[pi])) {
            ++ti;
            ++pi;
        } else if (allow_trailing_wildcard && pi == plen) {
            matched_via_trailing = true;
            break;
        } else if (star_pi != std::wstring_view::npos) {
            ++star_ti;
            ti = star_ti;
            pi = star_pi;
        } else {
            return false;
        }
    }

    if (!matched_via_trailing) {
        while (pi < plen && lowercase_pattern[pi] == L'*') {
            ++pi;
        }
        if (pi != plen) {
            return false;
        }
    }

    // Extract longest literal segment from pattern for accent highlight
    if (out_highlight_start != nullptr && out_highlight_length != nullptr) {
        std::wstring_view best_lit;
        size_t seg_start = 0;
        while (seg_start < plen) {
            while (seg_start < plen &&
                   (lowercase_pattern[seg_start] == L'*' || lowercase_pattern[seg_start] == L'?')) {
                ++seg_start;
            }
            size_t seg_end = seg_start;
            while (seg_end < plen &&
                   lowercase_pattern[seg_end] != L'*' && lowercase_pattern[seg_end] != L'?') {
                ++seg_end;
            }
            if (seg_end > seg_start) {
                const std::wstring_view lit = lowercase_pattern.substr(seg_start, seg_end - seg_start);
                if (lit.size() > best_lit.size()) {
                    best_lit = lit;
                }
            }
            seg_start = seg_end;
        }
        if (!best_lit.empty()) {
            const size_t pos = HasNonAscii(best_lit)
                ? FindSubstringUnicodeCaseFolded(text, best_lit)
                : FindSubstringCaseFoldedSimd(text, best_lit);
            if (pos != std::wstring_view::npos) {
                *out_highlight_start = static_cast<uint16_t>((std::min)(pos, static_cast<size_t>(0xFFFFu)));
                *out_highlight_length =
                    static_cast<uint16_t>((std::min)(best_lit.size(), static_cast<size_t>(0xFFFFu)));
            }
        }
    }
    return true;
}

SearchHitResult DualTrackSearchEngine::EvaluateCandidateMatch(
    std::wstring_view candidate_name,
    std::wstring_view lowercase_query,
    uint16_t directory_depth,
    bool is_directory) noexcept {
    const SearchQuerySpec spec = ParseQuery(lowercase_query);
    return EvaluateNameTermsOnCandidate(candidate_name, spec, directory_depth, is_directory);
}

// ============================================================================
// Dual-Track Execution, Safe Incremental Narrowing & Track 2 Recursive BFS
// ============================================================================

SearchHitResult DualTrackSearchEngine::EvaluateRecursiveMatchedItem(
    const RecursiveMatchedItem& item,
    const SearchQuerySpec& spec,
    std::wstring_view root_folder_path) noexcept {
    if (!spec.has_effective_criteria) {
        SearchHitResult passthrough{};
        passthrough.rank = SearchMatchRank::SubstringMatch;
        passthrough.depth = item.hit.depth;
        return passthrough;
    }

    std::wstring_view parent_view;
    std::wstring rel_parent;
    if (!spec.path_predicates.empty()) {
        parent_view = ExtractParentView(item.full_path);
        rel_parent = ComputeRelativeParentLocation(item.full_path, root_folder_path);
    }

    if (!EvaluateMetadataFilters(
            spec,
            item.is_directory,
            item.extension,
            item.file_size,
            item.last_write_time_100ns,
            parent_view,
            rel_parent)) {
        return SearchHitResult{};
    }

    SearchHitResult hit = EvaluateNameTermsOnCandidate(
        item.display_name,
        spec,
        item.hit.depth,
        item.is_directory);
    if (hit.IsMatched()) {
        if (!item.is_directory &&
            item.raw_name.size() != item.display_name.size() &&
            !IsNeverShowExtLower(item.extension) &&
            ViolatesAnyNegatedNameTerm(item.raw_name, spec)) {
            return SearchHitResult{};
        }
        ClampAllHighlightSpans(hit, item.display_name.size());
        return hit;
    }

    if (!item.is_directory &&
        item.raw_name.size() != item.display_name.size() &&
        !IsNeverShowExtLower(item.extension)) {
        hit = EvaluateNameTermsOnCandidate(
            item.raw_name,
            spec,
            item.hit.depth,
            false);
        if (hit.IsMatched()) {
            if (item.raw_name.starts_with(item.display_name)) {
                ClampAllHighlightSpans(hit, item.display_name.size());
            } else {
                hit.highlight_start = 0;
                hit.highlight_length = 0;
                hit.highlight_start_2 = 0;
                hit.highlight_length_2 = 0;
                hit.highlight_start_3 = 0;
                hit.highlight_length_3 = 0;
            }
        }
    }

    return hit;
}

std::vector<DualTrackSearchEngine::RecursiveMatchedItem>
DualTrackSearchEngine::FilterCompletedRecursiveItems(
    const std::vector<RecursiveMatchedItem>& cached_items,
    const SearchQuerySpec& spec,
    std::wstring_view root_folder_path) {
    std::vector<RecursiveMatchedItem> filtered;
    filtered.reserve((std::min)(cached_items.size(), static_cast<size_t>(256u)));
    for (const auto& item : cached_items) {
        const SearchHitResult hit = EvaluateRecursiveMatchedItem(item, spec, root_folder_path);
        if (!hit.IsMatched()) {
            continue;
        }
        RecursiveMatchedItem copy = item;
        copy.hit = hit;
        copy.highlight_start = hit.highlight_start;
        copy.highlight_length = hit.highlight_length;
        copy.highlight_start_2 = hit.highlight_start_2;
        copy.highlight_length_2 = hit.highlight_length_2;
        copy.highlight_start_3 = hit.highlight_start_3;
        copy.highlight_length_3 = hit.highlight_length_3;
        filtered.push_back(std::move(copy));
    }
    return filtered;
}

std::shared_ptr<const std::vector<DualTrackSearchEngine::RecursiveMatchedItem>>
DualTrackSearchEngine::TryMatchCompletedTrack2CacheLocked(
    const std::shared_ptr<const DirectorySnapshot>& base_snap,
    const SearchQuerySpec& new_spec,
    bool show_hidden,
    bool show_super_hidden,
    bool show_extensions) const noexcept {
    if (!completed_track2_cache_.has_value() || !base_snap) {
        return nullptr;
    }
    const auto& cache = *completed_track2_cache_;
    if (!cache.items || !cache.query_spec) {
        return nullptr;
    }
    if (cache.base_generation_id != base_snap->generation_id ||
        cache.base_folder_path != base_snap->folder_path) {
        return nullptr;
    }
    if (cache.show_hidden != show_hidden ||
        cache.show_super_hidden != show_super_hidden ||
        cache.show_extensions != show_extensions) {
        return nullptr;
    }
    if (!new_spec.has_effective_criteria || new_spec.scope_current_only) {
        return nullptr;
    }
    // Relative date predicates (e.g. `date:today`) resolve to concrete local-day bounds at parse time.
    // Ensure cached date bounds still match the newly parsed query (e.g. across midnight).
    if (!cache.query_spec->date_predicates.empty()) {
        if (new_spec.date_predicates.size() < cache.query_spec->date_predicates.size()) {
            return nullptr;
        }
        for (size_t i = 0; i < cache.query_spec->date_predicates.size(); ++i) {
            const auto& cached_dp = cache.query_spec->date_predicates[i];
            const auto& new_dp = new_spec.date_predicates[i];
            if (cached_dp.min_filetime_100ns != new_dp.min_filetime_100ns ||
                cached_dp.max_filetime_100ns != new_dp.max_filetime_100ns ||
                cached_dp.preset != new_dp.preset ||
                cached_dp.is_negated != new_dp.is_negated) {
                return nullptr;
            }
        }
    }

    const std::wstring& new_q = new_spec.normalized_query;
    const std::wstring& cached_q = cache.lowercase_query;
    if (new_q == cached_q) {
        return cache.items;
    }
    if (cache.query_spec->is_strictly_monotonic_literal &&
        new_q.size() > cached_q.size() &&
        new_q.compare(0, cached_q.size(), cached_q) == 0) {
        if (new_spec.is_strictly_monotonic_literal || new_q[cached_q.size()] == L' ') {
            return cache.items;
        }
    }
    return nullptr;
}

void DualTrackSearchEngine::ExecuteQuery(
    std::wstring query,
    bool launch_recursive_bfs,
    bool preserve_view_anchor) {
    auto parsed_spec = std::make_shared<SearchQuerySpec>(ParseQuery(query));
    const std::wstring& lower_q = parsed_spec->normalized_query;
    if (lower_q.empty()) {
        CancelSearch();
        if (on_snapshot_ready_) {
            const auto base = GetBaseDirectorySnapshot();
            if (base) {
                on_snapshot_ready_(base, true);
            }
        }
        return;
    }

    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        return;
    }

    // Deduplicate unchanged normalized queries (e.g., trailing space or Enter/debounce escalation)
    bool escalate_track2_only = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (search_active_.load(std::memory_order_acquire) &&
            lower_q == active_query_ &&
            base_snapshot_ &&
            base_snapshot_->generation_id == bound_base_generation_ &&
            active_query_base_generation_ == bound_base_generation_ &&
            !narrowing_stack_.empty() &&
            narrowing_stack_.back().lowercase_query == lower_q &&
            !preserve_view_anchor) {
            if (launch_recursive_bfs && !track2_launched_for_current_query_) {
                escalate_track2_only = true;
            } else {
                return;
            }
        }
    }
    if (escalate_track2_only) {
        LaunchRecursiveSearchForActiveQuery();
        return;
    }

    const uint64_t gen =
        async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    search_active_.store(true, std::memory_order_release);

    std::shared_ptr<const DirectorySnapshot> base_snap;
    NarrowingStep current_step;
    std::optional<NarrowingStep> prev_narrowing_step;
    std::optional<std::pair<shell_view::ShellSortField, bool>> sort_override_snap;
    std::shared_ptr<const std::vector<RecursiveMatchedItem>> cached_track2_items;
    bool exact_rollback_hit = false;
    bool can_recurse = false;
    bool pending_this_pc_debounce = false;

    bool show_hidden = false;
    bool show_super_hidden = false;
    bool show_extensions = true;
    if (config_center_) {
        const auto fm_cfg = config_center_->GetConfig().file_manager;
        show_hidden = fm_cfg.show_hidden_files;
        show_super_hidden = fm_cfg.show_super_hidden_files;
        show_extensions = fm_cfg.show_file_extensions;
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        (void)active_stop_source_.request_stop();
        active_stop_source_ = std::stop_source{};
        active_query_ = lower_q;
        active_query_spec_ = parsed_spec;
        base_snap = base_snapshot_;
        sort_override_snap = sort_override_;

        if (!base_snap) {
            active_query_base_generation_ = 0;
            track2_launched_for_current_query_ = false;
            return;
        }

        active_query_base_generation_ = base_snap->generation_id;
        const bool is_this_pc_scope = IsThisPcSearchPath(base_snap->folder_path);
        const bool allow_recursive_for_spec =
            parsed_spec->has_effective_criteria &&
            (is_this_pc_scope || !parsed_spec->scope_current_only);
        const bool scope_can_recurse =
            allow_recursive_for_spec &&
            CanRecurseFolderPath(base_snap->folder_path, base_snap->is_zip_archive_view) &&
            thread_pool_ != nullptr &&
            event_bus_ != nullptr;

        if (scope_can_recurse) {
            cached_track2_items = TryMatchCompletedTrack2CacheLocked(
                base_snap,
                *parsed_spec,
                show_hidden,
                show_super_hidden,
                show_extensions);
        }

        if (cached_track2_items != nullptr) {
            track2_launched_for_current_query_ = true;
            can_recurse = false;
            pending_this_pc_debounce = false;
        } else {
            track2_launched_for_current_query_ = launch_recursive_bfs;
            can_recurse = launch_recursive_bfs && scope_can_recurse;
            pending_this_pc_debounce = is_this_pc_scope && !launch_recursive_bfs && scope_can_recurse;
        }

        // Check Backspace rollback or safe Incremental Narrowing:
        // Pop any stack frames whose query is NOT a prefix of the new lower_q.
        while (!narrowing_stack_.empty()) {
            const std::wstring& top_q = narrowing_stack_.back().lowercase_query;
            if (lower_q.size() >= top_q.size() &&
                lower_q.compare(0, top_q.size(), top_q) == 0) {
                break;
            }
            narrowing_stack_.pop_back();
        }

        if (!narrowing_stack_.empty() &&
            narrowing_stack_.back().lowercase_query == lower_q) {
            exact_rollback_hit = true;
            current_step = narrowing_stack_.back();
        } else if (!narrowing_stack_.empty() &&
                   parsed_spec->is_strictly_monotonic_literal &&
                   narrowing_stack_.back().query_spec &&
                   narrowing_stack_.back().query_spec->is_strictly_monotonic_literal) {
            // Only narrow from a prior prefix frame when BOTH prior and new queries are
            // strictly monotonic plain literals (guarantees Matches(Q2) <= Matches(Q1)).
            prev_narrowing_step = narrowing_stack_.back();
        }
    }

    const size_t candidate_count = exact_rollback_hit
        ? current_step.matched_base_indices.size()
        : (prev_narrowing_step.has_value()
               ? prev_narrowing_step->matched_base_indices.size()
               : base_snap->entries.size());

    // Offload large Track-1 scans/sorts (>512 candidates) or large cached Track-2 narrowing (>2048 items)
    // to MTA so typing in 10K+ folders never stalls UI.
    constexpr size_t kAsyncTrack1Threshold = 512u;
    constexpr size_t kAsyncTrack2NarrowThreshold = 2048u;
    const bool run_track1_async =
        (candidate_count > kAsyncTrack1Threshold ||
         (cached_track2_items && cached_track2_items->size() > kAsyncTrack2NarrowThreshold)) &&
        thread_pool_ != nullptr &&
        thread_pool_->IsRunning() &&
        event_bus_ != nullptr;

    auto compute_track1_step = [](const std::shared_ptr<const DirectorySnapshot>& snap,
                                  const std::shared_ptr<const SearchQuerySpec>& spec,
                                  const std::optional<NarrowingStep>& prev_step,
                                  bool already_exact,
                                  NarrowingStep& out_step) {
        if (already_exact) {
            return;
        }
        out_step.lowercase_query = spec->normalized_query;
        out_step.query_spec = spec;
        const std::wstring_view root_path = snap->folder_path;
        if (prev_step.has_value()) {
            out_step.matched_base_indices.reserve(prev_step->matched_base_indices.size());
            out_step.match_details.reserve(prev_step->matched_base_indices.size());
            for (uint32_t entry_idx : prev_step->matched_base_indices) {
                if (entry_idx >= snap->entries.size()) {
                    continue;
                }
                const SearchHitResult hit = EvaluateTrack1Entry(snap->entries[entry_idx], *spec, root_path);
                if (hit.IsMatched()) {
                    out_step.matched_base_indices.push_back(entry_idx);
                    out_step.match_details.push_back(hit);
                }
            }
        } else {
            out_step.matched_base_indices.reserve(snap->entries.size() / 4 + 16);
            out_step.match_details.reserve(snap->entries.size() / 4 + 16);
            for (uint32_t idx = 0; idx < static_cast<uint32_t>(snap->entries.size()); ++idx) {
                const SearchHitResult hit = EvaluateTrack1Entry(snap->entries[idx], *spec, root_path);
                if (hit.IsMatched()) {
                    out_step.matched_base_indices.push_back(idx);
                    out_step.match_details.push_back(hit);
                }
            }
        }
    };

    if (run_track1_async) {
        const auto lifetime = async_lifetime_;
        thread_pool_->SubmitMta([this,
                                 lifetime,
                                 gen,
                                 base_snap,
                                 parsed_spec,
                                 prev_narrowing_step = std::move(prev_narrowing_step),
                                 exact_rollback_hit,
                                 current_step = std::move(current_step),
                                 cached_track2_items = std::move(cached_track2_items),
                                 can_recurse,
                                 preserve_view_anchor,
                                 sort_override_snap,
                                 compute_track1_step]() mutable {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }
            compute_track1_step(base_snap, parsed_spec, prev_narrowing_step, exact_rollback_hit, current_step);
            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }

            std::vector<RecursiveMatchedItem> narrowed_recursive;
            if (cached_track2_items != nullptr) {
                narrowed_recursive = FilterCompletedRecursiveItems(
                    *cached_track2_items,
                    *parsed_spec,
                    base_snap->folder_path);
            }

            auto track1_result = BuildSnapshotFromTrack1AndRecursive(
                base_snap,
                current_step,
                narrowed_recursive,
                gen,
                sort_override_snap,
                can_recurse,
                false);
            track1_result->is_incremental_watcher_update = preserve_view_anchor;

            if (!lifetime->alive.load(std::memory_order_acquire) ||
                lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                return;
            }

            (void)lifetime->PostToMainThread([this,
                                              lifetime,
                                              gen,
                                              base_snap,
                                              parsed_spec,
                                              exact_rollback_hit,
                                              current_step = std::move(current_step),
                                              track1_result = std::move(track1_result),
                                              can_recurse]() mutable {
                if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                    lifetime->search_generation.load(std::memory_order_acquire) != gen) {
                    return;
                }
                if (!exact_rollback_hit) {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    if (base_snapshot_ && base_snapshot_->generation_id == base_snap->generation_id &&
                        active_query_ == parsed_spec->normalized_query) {
                        narrowing_stack_.push_back(current_step);
                    }
                }
                if (on_snapshot_ready_) {
                    on_snapshot_ready_(track1_result, !can_recurse);
                }
                if (can_recurse) {
                    StartTrack2RecursiveBfs(
                        gen,
                        base_snap->folder_path,
                        parsed_spec,
                        base_snap,
                        std::move(current_step));
                }
            });
        });
        return;
    }

    compute_track1_step(base_snap, parsed_spec, prev_narrowing_step, exact_rollback_hit, current_step);
    if (!exact_rollback_hit) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        narrowing_stack_.push_back(current_step);
    }

    std::vector<RecursiveMatchedItem> narrowed_recursive;
    if (cached_track2_items != nullptr) {
        narrowed_recursive = FilterCompletedRecursiveItems(
            *cached_track2_items,
            *parsed_spec,
            base_snap->folder_path);
    }

    auto track1_result = BuildSnapshotFromTrack1AndRecursive(
        base_snap,
        current_step,
        narrowed_recursive,
        gen,
        sort_override_snap,
        can_recurse || pending_this_pc_debounce,
        false);
    track1_result->is_incremental_watcher_update = preserve_view_anchor;

    if (on_snapshot_ready_) {
        on_snapshot_ready_(track1_result, !(can_recurse || pending_this_pc_debounce));
    }

    if (can_recurse) {
        StartTrack2RecursiveBfs(
            gen,
            base_snap->folder_path,
            parsed_spec,
            base_snap,
            std::move(current_step));
    }
}

void DualTrackSearchEngine::LaunchRecursiveSearchForActiveQuery() {
    if (!async_lifetime_ || !async_lifetime_->alive.load(std::memory_order_acquire)) {
        return;
    }

    uint64_t gen = 0;
    std::wstring root_folder;
    std::shared_ptr<const SearchQuerySpec> query_spec;
    std::shared_ptr<const DirectorySnapshot> base_snap;
    NarrowingStep track1_step;
    bool notify_non_recursable = false;

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (!search_active_.load(std::memory_order_acquire) ||
            active_query_.empty() ||
            !active_query_spec_ ||
            narrowing_stack_.empty() ||
            narrowing_stack_.back().lowercase_query != active_query_ ||
            !base_snapshot_ ||
            track2_launched_for_current_query_) {
            return;
        }

        track2_launched_for_current_query_ = true;
        const bool is_this_pc_scope = IsThisPcSearchPath(base_snapshot_->folder_path);
        const bool allow_recursive_for_spec =
            active_query_spec_->has_effective_criteria &&
            (is_this_pc_scope || !active_query_spec_->scope_current_only);
        if (!allow_recursive_for_spec ||
            !CanRecurseFolderPath(base_snapshot_->folder_path, base_snapshot_->is_zip_archive_view) ||
            thread_pool_ == nullptr ||
            event_bus_ == nullptr) {
            notify_non_recursable = true;
        } else {
            gen = async_lifetime_->search_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
            (void)active_stop_source_.request_stop();
            active_stop_source_ = std::stop_source{};
            root_folder = base_snapshot_->folder_path;
            query_spec = active_query_spec_;
            base_snap = base_snapshot_;
            track1_step = narrowing_stack_.back();
        }
    }

    if (notify_non_recursable) {
        if (on_snapshot_ready_) {
            on_snapshot_ready_(nullptr, true);
        }
        return;
    }

    auto in_progress_snap = BuildSnapshotFromTrack1AndRecursive(
        base_snap,
        track1_step,
        {},
        gen,
        async_lifetime_->GetSortOverride(),
        true,
        false);
    in_progress_snap->is_incremental_watcher_update = true;
    if (on_snapshot_ready_) {
        on_snapshot_ready_(std::move(in_progress_snap), false);
    }

    StartTrack2RecursiveBfs(
        gen,
        std::move(root_folder),
        std::move(query_spec),
        std::move(base_snap),
        std::move(track1_step));
}

std::shared_ptr<DirectorySnapshot> DualTrackSearchEngine::BuildSnapshotFromTrack1AndRecursive(
    const std::shared_ptr<const DirectorySnapshot>& base_snap,
    const NarrowingStep& track1_step,
    std::span<const RecursiveMatchedItem> recursive_items,
    uint64_t generation_id,
    const std::optional<std::pair<shell_view::ShellSortField, bool>>& sort_override,
    bool search_in_progress,
    bool search_results_truncated) {
    const size_t total_count = track1_step.matched_base_indices.size() + recursive_items.size();
    const size_t estimated_arena_chars = recursive_items.empty()
        ? ContiguousStringArena::kMinSlabChars
        : (std::clamp)(
              recursive_items.size() * static_cast<size_t>(180) + static_cast<size_t>(256),
              ContiguousStringArena::kMinSlabChars,
              ContiguousStringArena::kDefaultSlabChars);

    auto snap = std::make_shared<DirectorySnapshot>();
    snap->generation_id = generation_id;
    snap->folder_path = base_snap ? base_snap->folder_path : L"";
    snap->status = EnumerationStatus::Ok;
    snap->is_search_result = true;
    snap->search_in_progress = search_in_progress;
    snap->search_results_truncated = search_results_truncated;
    snap->search_using_relevance_order = !sort_override.has_value();
    snap->is_downloads_root = base_snap ? base_snap->is_downloads_root : false;
    snap->is_zip_archive_view = base_snap ? base_snap->is_zip_archive_view : false;
    snap->is_portable_device_view = base_snap ? base_snap->is_portable_device_view : false;
    snap->is_portable_device_root = base_snap ? base_snap->is_portable_device_root : false;
    snap->is_read_only_volume = base_snap ? base_snap->is_read_only_volume : false;
    snap->is_cloud_sync_scope = base_snap ? base_snap->is_cloud_sync_scope : false;
    snap->cloud_sync_provider_name = base_snap ? base_snap->cloud_sync_provider_name : L"";
    snap->sort_field = sort_override.has_value()
        ? sort_override->first
        : (base_snap ? base_snap->sort_field : shell_view::ShellSortField::Name);
    snap->sort_ascending = sort_override.has_value()
        ? sort_override->second
        : (base_snap ? base_snap->sort_ascending : true);

    if (base_snap && !track1_step.matched_base_indices.empty()) {
        snap->backing_arena_owner =
            (base_snap->string_arena.GetTotalAllocatedChars() > 0 || !base_snap->backing_arena_owner)
                ? base_snap
                : base_snap->backing_arena_owner;
    }
    if (!recursive_items.empty()) {
        snap->string_arena = ContiguousStringArena(estimated_arena_chars);
    }
    snap->entries.reserve(total_count);

    // Deduplicate relative parent_location strings in string_arena (many hits share one subfolder).
    std::unordered_map<std::wstring, std::wstring_view> interned_locations;
    interned_locations.reserve(64);
    const std::wstring_view root_folder = snap->folder_path;
    auto intern_location = [&](std::wstring_view full_path) -> std::wstring_view {
        std::wstring rel = ComputeRelativeParentLocation(full_path, root_folder);
        if (rel.empty()) {
            return {};
        }
        auto it = interned_locations.find(rel);
        if (it != interned_locations.end()) {
            return it->second;
        }
        const std::wstring_view allocated = snap->string_arena.Allocate(rel);
        interned_locations.emplace(std::move(rel), allocated);
        return allocated;
    };

    struct RankedIndex {
        uint32_t index = 0;
        SearchMatchRank rank = SearchMatchRank::NoMatch;
        uint16_t depth = 0;
        bool is_dir = false;
    };
    std::vector<RankedIndex> ranked;
    ranked.reserve(total_count);

    // 1. Copy Track-1 matched entries from base_snap (zero-copy string views backed by backing_arena_owner)
    if (base_snap) {
        const bool check_cross_root =
            StartsWithAsciiCaseInsensitive(root_folder, L"shell:") ||
            root_folder.starts_with(L"::{");
        for (size_t i = 0; i < track1_step.matched_base_indices.size(); ++i) {
            const uint32_t base_idx = track1_step.matched_base_indices[i];
            if (base_idx >= base_snap->entries.size()) {
                continue;
            }
            DirectoryEntry dst = base_snap->entries[base_idx];

            SearchHitResult detail = track1_step.match_details[i];
            ClampAllHighlightSpans(detail, dst.display_name.size());
            dst.highlight_start = detail.highlight_start;
            dst.highlight_length = detail.highlight_length;
            dst.highlight_start_2 = detail.highlight_start_2;
            dst.highlight_length_2 = detail.highlight_length_2;
            dst.highlight_start_3 = detail.highlight_start_3;
            dst.highlight_length_3 = detail.highlight_length_3;
            dst.parent_location = check_cross_root ? intern_location(dst.full_path) : std::wstring_view{};

            const uint32_t new_idx = static_cast<uint32_t>(snap->entries.size());
            snap->entries.push_back(dst);
            ranked.push_back(RankedIndex{
                new_idx,
                detail.rank,
                0,
                dst.is_directory});
        }
    }

    // 2. Append Track-2 recursive BFS matched entries using pre-formatted metadata
    for (const auto& rec : recursive_items) {
        DirectoryEntry dst{};
        dst.id_hash = rec.id_hash;
        dst.full_path = snap->string_arena.Allocate(rec.full_path);
        dst.raw_name = snap->string_arena.Allocate(rec.raw_name);
        dst.display_name = snap->string_arena.Allocate(rec.display_name);
        dst.extension = snap->string_arena.Allocate(rec.extension);
        dst.type_name = snap->string_arena.Allocate(rec.type_name);
        dst.formatted_date = snap->string_arena.Allocate(rec.formatted_date);
        dst.formatted_added_date =
            (rec.formatted_added_date.empty() || rec.formatted_added_date == rec.formatted_date)
                ? dst.formatted_date
                : snap->string_arena.Allocate(rec.formatted_added_date);
        dst.formatted_size = rec.is_directory
            ? std::wstring_view{}
            : snap->string_arena.Allocate(rec.formatted_size);
        dst.parent_location = intern_location(rec.full_path);

        dst.file_size = rec.file_size;
        dst.last_write_time_100ns = rec.last_write_time_100ns;
        dst.added_time_100ns = rec.added_time_100ns;
        dst.file_attributes = rec.file_attributes;
        dst.kind = rec.kind;
        dst.visual_name_weight = rec.visual_name_weight;

        SearchHitResult hl{};
        hl.highlight_start = rec.highlight_start;
        hl.highlight_length = rec.highlight_length;
        hl.highlight_start_2 = rec.highlight_start_2;
        hl.highlight_length_2 = rec.highlight_length_2;
        hl.highlight_start_3 = rec.highlight_start_3;
        hl.highlight_length_3 = rec.highlight_length_3;
        ClampAllHighlightSpans(hl, dst.display_name.size());
        dst.highlight_start = hl.highlight_start;
        dst.highlight_length = hl.highlight_length;
        dst.highlight_start_2 = hl.highlight_start_2;
        dst.highlight_length_2 = hl.highlight_length_2;
        dst.highlight_start_3 = hl.highlight_start_3;
        dst.highlight_length_3 = hl.highlight_length_3;

        dst.is_directory = rec.is_directory;
        dst.is_hidden = rec.is_hidden;
        dst.is_reparse_point = rec.is_reparse_point;
        dst.is_cloud_placeholder = rec.is_cloud_placeholder;
        dst.cloud_sync_state = rec.cloud_sync_state;
        dst.is_archive = rec.is_archive;
        dst.is_shortcut = rec.is_shortcut;
        dst.is_executable = rec.is_executable;

        const uint32_t new_idx = static_cast<uint32_t>(snap->entries.size());
        snap->entries.push_back(dst);
        ranked.push_back(RankedIndex{
            new_idx,
            rec.hit.rank,
            rec.hit.depth,
            dst.is_directory});
    }

    if (snap->entries.empty()) {
        snap->status = EnumerationStatus::Empty;
        return snap;
    }

    if (sort_override.has_value()) {
        const bool folders_first =
            (sort_override->first != shell_view::ShellSortField::DateAdded) &&
            !(snap->is_downloads_root && sort_override->first == shell_view::ShellSortField::DateModified);
        DirectoryEnumerator::SortEntryIndices(
            snap->entries,
            snap->sorted_indices,
            sort_override->first,
            sort_override->second,
            folders_first);
        return snap;
    }

    // Default Relevance ordering: ExactMatch > PrefixMatch > SubstringMatch > PinyinInitialsMatch > Shallower Depth > Natural Name
    std::sort(
        ranked.begin(),
        ranked.end(),
        [&snap](const RankedIndex& a, const RankedIndex& b) {
            if (a.rank != b.rank) {
                return static_cast<uint8_t>(a.rank) > static_cast<uint8_t>(b.rank);
            }
            if (a.depth != b.depth) {
                return a.depth < b.depth;
            }
            if (a.is_dir != b.is_dir) {
                return a.is_dir > b.is_dir;
            }
            return ::StrCmpLogicalW(
                       snap->entries[a.index].display_name.data(),
                       snap->entries[b.index].display_name.data()) < 0;
        });

    snap->sorted_indices.reserve(ranked.size());
    for (const auto& r : ranked) {
        snap->sorted_indices.push_back(r.index);
    }

    return snap;
}

void DualTrackSearchEngine::StartTrack2RecursiveBfs(
    uint64_t search_gen,
    std::wstring root_folder_path,
    std::shared_ptr<const SearchQuerySpec> query_spec,
    std::shared_ptr<const DirectorySnapshot> base_snap,
    NarrowingStep track1_snapshot) {
    const auto lifetime = async_lifetime_;
    if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) || !query_spec) {
        return;
    }

    std::stop_token cancel_tok;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        cancel_tok = active_stop_source_.get_token();
    }

    bool show_hidden = false;
    bool show_super_hidden = false;
    bool show_extensions = true;
    if (config_center_) {
        const auto fm_cfg = config_center_->GetConfig().file_manager;
        show_hidden = fm_cfg.show_hidden_files;
        show_super_hidden = fm_cfg.show_super_hidden_files;
        show_extensions = fm_cfg.show_file_extensions;
    }

    const bool is_this_pc_scope = IsThisPcSearchPath(root_folder_path);
    const wchar_t system_drive_upper = GetSystemDriveLetterUpper();
    const wchar_t root_drive_letter = os::DriveStorageUtils::TryExtractDriveLetter(root_folder_path);
    const bool is_any_drive_root =
        is_this_pc_scope || (root_drive_letter != 0 && root_folder_path.size() <= 3);
    const bool is_system_drive_root =
        is_this_pc_scope || (is_any_drive_root && root_drive_letter == system_drive_upper);

    const uint32_t hw_threads = (std::max)(std::thread::hardware_concurrency(), 2u);
    const uint32_t total_max_workers = (std::clamp)(hw_threads, 2u, 8u);

    struct VolumeSearchQueue {
        wchar_t drive_key = 0;
        uint32_t max_workers = 1;
        uint32_t active_workers = 0;
        bool is_removable = false;
        std::deque<BfsSubfolderTask> tier0;
        std::deque<BfsSubfolderTask> tier1;
        std::deque<BfsSubfolderTask> tier2;

        [[nodiscard]] size_t PendingCount() const noexcept {
            return tier0.size() + tier1.size() + tier2.size();
        }
        [[nodiscard]] bool Empty() const noexcept {
            return tier0.empty() && tier1.empty() && tier2.empty();
        }
    };

    struct SharedBfsContext {
        DualTrackSearchEngine* owner = nullptr;
        std::shared_ptr<AsyncSearchLifetime> lifetime;
        std::stop_token cancel_tok;
        std::stop_source cap_stop_source;
        uint64_t search_gen = 0;
        std::wstring root_folder_path;
        std::shared_ptr<const SearchQuerySpec> query_spec;
        std::shared_ptr<const DirectorySnapshot> base_snap;
        NarrowingStep track1_snapshot;
        bool show_hidden = false;
        bool show_super_hidden = false;
        bool show_extensions = true;
        bool is_this_pc_scope = false;
        bool is_any_drive_root = false;
        bool is_system_drive_root = false;
        wchar_t system_drive_upper = L'C';
        uint32_t total_max_workers = 1;

        // Immutable after bootstrap seeding: preseeded Tier-0 user hot folders for duplicate-free traversal.
        std::unordered_set<std::wstring> preseeded_tier0_paths;
        uint16_t max_preseeded_depth = 0;

        std::mutex frontier_mutex;
        std::vector<VolumeSearchQueue> volumes;
        size_t rr_cursor = 0;
        uint32_t running_workers = 0;

        std::mutex hits_mutex;
        std::vector<RecursiveMatchedItem> accumulated_hits;
        uint64_t last_flush_tick_ms = ::GetTickCount64();
        size_t last_flushed_count = 0;
        std::atomic<size_t> pending_unflushed_hits{0};
        bool hit_match_cap = false;

        [[nodiscard]] bool AllVolumesEmptyLocked() const noexcept {
            for (const auto& vol : volumes) {
                if (!vol.Empty()) {
                    return false;
                }
            }
            return true;
        }
    };

    auto ctx = std::make_shared<SharedBfsContext>();
    ctx->owner = this;
    ctx->lifetime = lifetime;
    ctx->cancel_tok = cancel_tok;
    ctx->search_gen = search_gen;
    ctx->root_folder_path = std::move(root_folder_path);
    ctx->query_spec = std::move(query_spec);
    ctx->base_snap = std::move(base_snap);
    ctx->track1_snapshot = std::move(track1_snapshot);
    ctx->show_hidden = show_hidden;
    ctx->show_super_hidden = show_super_hidden;
    ctx->show_extensions = show_extensions;
    ctx->is_this_pc_scope = is_this_pc_scope;
    ctx->is_any_drive_root = is_any_drive_root;
    ctx->is_system_drive_root = is_system_drive_root;
    ctx->system_drive_upper = system_drive_upper;
    ctx->total_max_workers = total_max_workers;

    struct BfsWorkerRunner {
        [[nodiscard]] static bool IsUserCancelled(const SharedBfsContext& c) noexcept {
            return c.cancel_tok.stop_requested() ||
                   !c.lifetime->alive.load(std::memory_order_acquire) ||
                   c.lifetime->search_generation.load(std::memory_order_acquire) != c.search_gen;
        }

        static void PostEmptyCompletion(
            const std::shared_ptr<SharedBfsContext>& c,
            bool cache_empty_result) {
            if (IsUserCancelled(*c)) {
                return;
            }
            std::shared_ptr<DirectorySnapshot> completed_empty;
            if (c->track1_snapshot.matched_base_indices.empty()) {
                completed_empty = BuildSnapshotFromTrack1AndRecursive(
                    c->base_snap,
                    c->track1_snapshot,
                    {},
                    c->search_gen,
                    c->lifetime->GetSortOverride(),
                    false,
                    false);
                completed_empty->is_incremental_watcher_update = true;
            }
            std::shared_ptr<const std::vector<RecursiveMatchedItem>> empty_cache;
            if (cache_empty_result) {
                empty_cache = std::make_shared<const std::vector<RecursiveMatchedItem>>();
            }
            auto* self_ptr = c->owner;
            auto life = c->lifetime;
            const uint64_t gen = c->search_gen;
            (void)life->PostToMainThread(
                [self_ptr,
                 life,
                 gen,
                 base_snap = c->base_snap,
                 query_spec = c->query_spec,
                 show_hidden = c->show_hidden,
                 show_super_hidden = c->show_super_hidden,
                 show_extensions = c->show_extensions,
                 empty_cache = std::move(empty_cache),
                 snap = std::move(completed_empty)]() {
                    if (!life->alive.load(std::memory_order_acquire) ||
                        life->search_generation.load(std::memory_order_acquire) != gen) {
                        return;
                    }
                    if (empty_cache && base_snap && query_spec) {
                        std::lock_guard<std::mutex> lock(self_ptr->state_mutex_);
                        if (self_ptr->base_snapshot_ &&
                            self_ptr->base_snapshot_->generation_id == base_snap->generation_id &&
                            self_ptr->base_snapshot_->folder_path == base_snap->folder_path &&
                            self_ptr->active_query_ == query_spec->normalized_query) {
                            self_ptr->completed_track2_cache_ = CompletedTrack2Cache{
                                base_snap->generation_id,
                                base_snap->folder_path,
                                query_spec->normalized_query,
                                query_spec,
                                show_hidden,
                                show_super_hidden,
                                show_extensions,
                                empty_cache};
                        }
                    }
                    if (self_ptr->on_snapshot_ready_) {
                        self_ptr->on_snapshot_ready_(snap, true);
                    }
                });
        }

        // Spawns an additional worker for an already-bootstrapped search (caller itself holds >=1 running_workers).
        static void SpawnExtraWorker(const std::shared_ptr<SharedBfsContext>& c) {
            if (!IsUserCancelled(*c) && TryAcquireLiveBfsWorkerSlot(false)) {
                try {
                    std::thread([c]() {
                        ScopedLiveBfsWorkerSlot slot_guard{};
                        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                        (void)::SetThreadDescription(::GetCurrentThread(), L"LiteShell.SearchBfs");
                        ScopedThreadErrorMode error_mode_guard;
                        ScopedComMta com_guard;
                        RunLoopBody(c);
                    }).detach();
                    return;
                } catch (...) {
                    g_live_bfs_workers.fetch_sub(1u, std::memory_order_acq_rel);
                }
            }
            std::lock_guard<std::mutex> lock(c->frontier_mutex);
            if (c->running_workers > 0) {
                --c->running_workers;
            }
        }

        // Background bootstrap worker: performs all drive/volume IOCTL & known-folder probing off the UI thread,
        // spawns peer workers up to the media-aware budget, then executes RunLoopBody itself.
        static void BootstrapAndRun(const std::shared_ptr<SharedBfsContext>& c) {
            ScopedLiveBfsWorkerSlot slot_guard{};
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            (void)::SetThreadDescription(::GetCurrentThread(), L"LiteShell.SearchBfs");
            ScopedThreadErrorMode error_mode_guard;
            ScopedComMta com_guard;

            if (IsUserCancelled(*c)) {
                std::lock_guard<std::mutex> lock(c->frontier_mutex);
                if (c->running_workers > 0) {
                    --c->running_workers;
                }
                return;
            }

            auto get_or_add_volume = [&](wchar_t drv, std::optional<bool> is_removable_override) -> uint8_t {
                for (size_t i = 0; i < c->volumes.size(); ++i) {
                    if (c->volumes[i].drive_key == drv) {
                        return static_cast<uint8_t>(i);
                    }
                }
                VolumeSearchQueue vol{};
                vol.drive_key = drv;
                vol.max_workers = ComputeDriveSearchWorkerBudget(drv, c->total_max_workers);
                if (is_removable_override.has_value()) {
                    vol.is_removable = *is_removable_override;
                } else {
                    vol.is_removable = (drv != 0 &&
                        os::DriveStorageUtils::GetDriveMediaKindCached(drv) ==
                            os::DriveMediaKind::RemovableUsb);
                }
                c->volumes.push_back(std::move(vol));
                return static_cast<uint8_t>(c->volumes.size() - 1);
            };

            size_t total_seeded = 0;
            if (c->is_this_pc_scope) {
                const auto drive_seeds = CollectThisPcSearchDriveSeeds();
                for (const auto& seed : drive_seeds) {
                    const uint8_t vol_idx = get_or_add_volume(seed.drive_letter, seed.is_removable);
                    BfsSubfolderTask task{seed.root_path, 0, vol_idx, false};
                    if (seed.is_removable) {
                        c->volumes[vol_idx].tier2.push_back(std::move(task));
                    } else if (seed.is_system_drive) {
                        c->volumes[vol_idx].tier1.push_back(std::move(task));
                    } else {
                        c->volumes[vol_idx].tier0.push_back(std::move(task));
                    }
                    ++total_seeded;
                }

                if (!c->query_spec->scope_current_only && !IsUserCancelled(*c)) {
                    auto hot_folders = CollectThisPcHotUserFolders(c->show_hidden, c->show_super_hidden);
                    // Push in reverse order via push_front so Desktop/Downloads stay at the head of Tier 0.
                    for (auto it = hot_folders.rbegin(); it != hot_folders.rend(); ++it) {
                        std::wstring& folder = *it;
                        const wchar_t drv = os::DriveStorageUtils::TryExtractDriveLetter(folder);
                        const uint8_t vol_idx = get_or_add_volume(drv, false);
                        c->max_preseeded_depth = (std::max)(
                            c->max_preseeded_depth,
                            CountPathBackslashes(folder));
                        c->preseeded_tier0_paths.insert(NormalizePathForDedupKey(folder));
                        c->volumes[vol_idx].tier0.push_front(
                            BfsSubfolderTask{std::move(folder), 1, vol_idx, true});
                        ++total_seeded;
                    }
                }
            } else if (c->base_snap) {
                for (const auto& entry : c->base_snap->entries) {
                    if (entry.is_directory &&
                        !entry.is_virtual_node &&
                        !entry.is_reparse_point &&
                        !entry.full_path.empty() &&
                        !StartsWithAsciiCaseInsensitive(entry.full_path, L"shell:") &&
                        !entry.full_path.starts_with(L"::{")) {
                        const wchar_t drv = os::DriveStorageUtils::TryExtractDriveLetter(entry.full_path);
                        const uint8_t vol_idx = get_or_add_volume(drv, std::nullopt);
                        const size_t sep = entry.full_path.find_last_of(L"\\/");
                        const std::wstring_view leaf =
                            (sep != std::wstring::npos)
                                ? std::wstring_view(entry.full_path).substr(sep + 1)
                                : std::wstring_view(entry.full_path);
                        const bool defer =
                            IsDeferredNoiseSubtreeDirName(leaf) ||
                            (c->is_any_drive_root && IsDeferredRootJunkDirName(leaf)) ||
                            (c->is_system_drive_root && IsDeferredSystemRootDirName(leaf));
                        BfsSubfolderTask task{std::wstring(entry.full_path), 1, vol_idx, false};
                        if (defer) {
                            c->volumes[vol_idx].tier2.push_back(std::move(task));
                        } else {
                            c->volumes[vol_idx].tier1.push_back(std::move(task));
                        }
                        ++total_seeded;
                    }
                }
            }

            if (IsUserCancelled(*c)) {
                std::lock_guard<std::mutex> lock(c->frontier_mutex);
                if (c->running_workers > 0) {
                    --c->running_workers;
                }
                return;
            }

            if (total_seeded == 0) {
                {
                    std::lock_guard<std::mutex> lock(c->frontier_mutex);
                    if (c->running_workers > 0) {
                        --c->running_workers;
                    }
                }
                PostEmptyCompletion(c, true);
                return;
            }

            uint32_t extra_to_spawn = 0;
            {
                std::lock_guard<std::mutex> lock(c->frontier_mutex);
                size_t eligible_demand = 0;
                for (const auto& vol : c->volumes) {
                    eligible_demand +=
                        (std::min)(vol.PendingCount(), static_cast<size_t>(vol.max_workers));
                }
                const uint32_t target_initial = static_cast<uint32_t>(
                    (std::min)(eligible_demand, static_cast<size_t>(c->total_max_workers)));
                extra_to_spawn = (target_initial > 1u) ? (target_initial - 1u) : 0u;
                c->running_workers += extra_to_spawn;
            }
            for (uint32_t w = 0; w < extra_to_spawn; ++w) {
                SpawnExtraWorker(c);
            }

            RunLoopBody(c);
        }

        static void RunLoopBody(const std::shared_ptr<SharedBfsContext>& c) {
            const SearchQuerySpec& spec = *c->query_spec;
            const bool need_path_filter = !spec.path_predicates.empty();
            const bool need_ext_or_kind_filter =
                !spec.ext_predicates.empty() || !spec.kind_predicates.empty();
            const bool need_size_filter =
                spec.has_positive_size_filter || !spec.size_predicates.empty();
            const bool need_date_filter = !spec.date_predicates.empty();
            const bool any_metadata_filter =
                need_path_filter || need_ext_or_kind_filter || need_size_filter || need_date_filter;

            std::vector<RecursiveMatchedItem> local_batch_hits;
            std::vector<BfsSubfolderTask> local_tier0_dirs;
            std::vector<BfsSubfolderTask> local_tier1_dirs;
            std::vector<BfsSubfolderTask> local_tier2_dirs;
            local_batch_hits.reserve(32);
            local_tier0_dirs.reserve(16);
            local_tier1_dirs.reserve(32);
            local_tier2_dirs.reserve(16);

            std::array<BfsSubfolderTask, 4> popped_tasks{};
            int held_volume_idx = -1;
            bool is_final_finishing_worker = false;

            for (;;) {
                const bool user_cancelled = IsUserCancelled(*c);
                const bool cap_reached = c->cap_stop_source.stop_requested();

                size_t popped_count = 0;
                uint32_t newly_spawned = 0;
                {
                    std::lock_guard<std::mutex> lock(c->frontier_mutex);

                    if (held_volume_idx >= 0) {
                        auto& prev_vol = c->volumes[static_cast<size_t>(held_volume_idx)];
                        if (!user_cancelled && !cap_reached) {
                            for (auto& d : local_tier0_dirs) {
                                prev_vol.tier0.push_back(std::move(d));
                            }
                            for (auto& d : local_tier1_dirs) {
                                prev_vol.tier1.push_back(std::move(d));
                            }
                            for (auto& d : local_tier2_dirs) {
                                prev_vol.tier2.push_back(std::move(d));
                            }
                        }
                        local_tier0_dirs.clear();
                        local_tier1_dirs.clear();
                        local_tier2_dirs.clear();
                        if (prev_vol.active_workers > 0) {
                            --prev_vol.active_workers;
                        }
                        held_volume_idx = -1;
                    }

                    if (user_cancelled || cap_reached) {
                        if (cap_reached) {
                            for (auto& vol : c->volumes) {
                                vol.tier0.clear();
                                vol.tier1.clear();
                                vol.tier2.clear();
                            }
                        }
                        if (c->running_workers > 0) {
                            --c->running_workers;
                        }
                        is_final_finishing_worker =
                            (!user_cancelled &&
                             c->running_workers == 0 &&
                             c->AllVolumesEmptyLocked());
                        break;
                    }

                    // Select highest-priority eligible volume (Tier 0 -> Tier 1 -> Tier 2) with
                    // round-robin fairness across drives so slow/HDD drives cannot starve NVMe SSDs.
                    int chosen_vol = -1;
                    int chosen_tier = -1;
                    const size_t vol_count = c->volumes.size();
                    for (int tier = 0; tier < 3 && chosen_vol < 0; ++tier) {
                        for (size_t offset = 0; offset < vol_count; ++offset) {
                            const size_t vi = (c->rr_cursor + offset) % vol_count;
                            auto& vol = c->volumes[vi];
                            if (vol.active_workers >= vol.max_workers) {
                                continue;
                            }
                            const bool has_work =
                                (tier == 0) ? !vol.tier0.empty()
                                            : (tier == 1 ? !vol.tier1.empty() : !vol.tier2.empty());
                            if (has_work) {
                                chosen_vol = static_cast<int>(vi);
                                chosen_tier = tier;
                                c->rr_cursor = (vi + 1) % vol_count;
                                break;
                            }
                        }
                    }

                    if (chosen_vol < 0) {
                        if (c->running_workers > 0) {
                            --c->running_workers;
                        }
                        is_final_finishing_worker =
                            (!user_cancelled &&
                             c->running_workers == 0 &&
                             c->AllVolumesEmptyLocked());
                        break;
                    }

                    auto& vol = c->volumes[static_cast<size_t>(chosen_vol)];
                    ++vol.active_workers;
                    held_volume_idx = chosen_vol;

                    auto& active_q =
                        (chosen_tier == 0) ? vol.tier0
                                           : (chosen_tier == 1 ? vol.tier1 : vol.tier2);
                    const size_t max_batch = (std::clamp)(
                        active_q.size() / static_cast<size_t>(vol.max_workers),
                        static_cast<size_t>(1),
                        static_cast<size_t>(4));
                    while (popped_count < max_batch && !active_q.empty()) {
                        popped_tasks[popped_count++] = std::move(active_q.front());
                        active_q.pop_front();
                    }

                    if (c->running_workers < c->total_max_workers) {
                        uint32_t total_active = 0;
                        size_t eligible_demand = 0;
                        for (const auto& v : c->volumes) {
                            total_active += v.active_workers;
                            if (v.active_workers < v.max_workers) {
                                const size_t cap_left =
                                    static_cast<size_t>(v.max_workers - v.active_workers);
                                eligible_demand += (std::min)(v.PendingCount(), cap_left);
                            }
                        }
                        const uint32_t unassigned = (c->running_workers > total_active)
                            ? (c->running_workers - total_active)
                            : 0u;
                        if (eligible_demand > unassigned) {
                            const size_t needed = eligible_demand - unassigned;
                            const uint32_t avail_global = c->total_max_workers - c->running_workers;
                            newly_spawned = static_cast<uint32_t>(
                                (std::min)(needed, static_cast<size_t>(avail_global)));
                            c->running_workers += newly_spawned;
                        }
                    }
                }

                for (uint32_t s = 0; s < newly_spawned; ++s) {
                    SpawnExtraWorker(c);
                }

                const wchar_t current_vol_drive =
                    c->volumes[static_cast<size_t>(held_volume_idx)].drive_key;
                const bool current_vol_removable =
                    c->volumes[static_cast<size_t>(held_volume_idx)].is_removable;

                for (size_t ti = 0; ti < popped_count; ++ti) {
                    if (IsUserCancelled(*c) || c->cap_stop_source.stop_requested()) {
                        break;
                    }

                    const BfsSubfolderTask& current_dir_task = popped_tasks[ti];

                    // Precompute folder-level relative path once per directory when path: filter is active
                    std::wstring dir_rel_path;
                    bool dir_passes_path_filter = true;
                    if (need_path_filter) {
                        std::wstring probe_child = current_dir_task.folder_path;
                        if (!probe_child.empty() && probe_child.back() != L'\\') {
                            probe_child.push_back(L'\\');
                        }
                        probe_child.push_back(L'a');
                        dir_rel_path = ComputeRelativeParentLocation(probe_child, c->root_folder_path);

                        // Check path predicates once per directory (all items in this dir share the same parent!)
                        for (const auto& pp : spec.path_predicates) {
                            auto test_p = [&](std::wstring_view p) noexcept -> bool {
                                if (p.empty()) return false;
                                if (pp.is_wildcard) {
                                    return MatchWildcardCaseFolded(
                                        p, pp.pattern_lower, nullptr, nullptr, false, !pp.is_negated);
                                }
                                if (HasNonAscii(pp.pattern_lower)) {
                                    return FindSubstringUnicodeCaseFolded(p, pp.pattern_lower) !=
                                           std::wstring_view::npos;
                                }
                                return FindSubstringCaseFoldedSimd(p, pp.pattern_lower) !=
                                       std::wstring_view::npos;
                            };
                            const bool m = test_p(dir_rel_path) || test_p(current_dir_task.folder_path);
                            if (pp.is_negated ? m : !m) {
                                dir_passes_path_filter = false;
                                break;
                            }
                        }
                    }

                    std::wstring search_pattern =
                        os::FileSystemUtils::ToExtendedLengthPath(current_dir_task.folder_path);
                    if (!search_pattern.empty() && search_pattern.back() != L'\\') {
                        search_pattern.push_back(L'\\');
                    }
                    search_pattern.push_back(L'*');

                    WIN32_FIND_DATAW ffd{};
                    HANDLE hfind = ::FindFirstFileExW(
                        search_pattern.c_str(),
                        FindExInfoBasic,
                        &ffd,
                        FindExSearchNameMatch,
                        nullptr,
                        FIND_FIRST_EX_LARGE_FETCH);
                    if (hfind == INVALID_HANDLE_VALUE) {
                        continue;
                    }

                    do {
                        if (IsUserCancelled(*c) || c->cap_stop_source.stop_requested()) {
                            break;
                        }

                        const std::wstring_view raw_name(ffd.cFileName);
                        if (raw_name == L"." || raw_name == L"..") {
                            continue;
                        }

                        const uint32_t attrs = ffd.dwFileAttributes;
                        if (shell_view::DesktopNamespaceModel::IsSuperHiddenFile(raw_name, attrs)) {
                            if (!c->show_super_hidden) {
                                continue;
                            }
                        } else if ((attrs & FILE_ATTRIBUTE_HIDDEN) != 0 && !c->show_hidden) {
                            continue;
                        }

                        const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        const bool is_surrogate_reparse =
                            DirectoryEnumerator::IsNameSurrogateReparsePoint(attrs, ffd.dwReserved0);

                        // Always traverse eligible child directories even if this dir fails path: filter
                        // (a deeper descendant directory may match path:!)
                        const bool allow_descend = !(c->is_this_pc_scope && spec.scope_current_only);
                        if (allow_descend && is_dir && !is_surrogate_reparse &&
                            !shell_view::CloudSyncRootManager::IsUnhydratedCloudDirectoryAttributes(attrs) &&
                            current_dir_task.depth < kMaxRecursiveBfsDepth) {
                            std::wstring child_full = current_dir_task.folder_path;
                            if (!child_full.empty() && child_full.back() != L'\\') {
                                child_full.push_back(L'\\');
                            }
                            child_full.append(raw_name);

                            const bool already_preseeded =
                                !c->preseeded_tier0_paths.empty() &&
                                current_dir_task.depth <= c->max_preseeded_depth &&
                                c->preseeded_tier0_paths.contains(NormalizePathForDedupKey(child_full));

                            if (!already_preseeded) {
                                const bool defer_dir =
                                    IsDeferredNoiseSubtreeDirName(raw_name) ||
                                    (current_dir_task.depth == 0 && IsDeferredRootJunkDirName(raw_name)) ||
                                    (c->is_this_pc_scope &&
                                     current_dir_task.depth == 0 &&
                                     current_vol_drive == c->system_drive_upper &&
                                     IsDeferredSystemRootDirName(raw_name)) ||
                                    (!c->is_this_pc_scope &&
                                     c->is_system_drive_root &&
                                     current_dir_task.depth == 0 &&
                                     IsDeferredSystemRootDirName(raw_name));

                                const uint16_t child_depth =
                                    static_cast<uint16_t>(current_dir_task.depth + 1);
                                const bool keep_hot_tier =
                                    !defer_dir &&
                                    current_dir_task.is_hot_seed &&
                                    current_dir_task.depth < 3;

                                BfsSubfolderTask child_task{
                                    std::move(child_full),
                                    child_depth,
                                    static_cast<uint8_t>(held_volume_idx),
                                    keep_hot_tier};

                                if (defer_dir || (c->is_this_pc_scope && current_vol_removable)) {
                                    local_tier2_dirs.push_back(std::move(child_task));
                                } else if (keep_hot_tier) {
                                    local_tier0_dirs.push_back(std::move(child_task));
                                } else {
                                    local_tier1_dirs.push_back(std::move(child_task));
                                }
                            }
                        }

                        if (!dir_passes_path_filter) {
                            continue;
                        }

                        // Fast-path metadata filter rejection before filename SIMD/glob/Pinyin
                        uint64_t fsize = 0;
                        uint64_t ftime = 0;
                        std::wstring lower_ext_cached;
                        bool ext_extracted = false;

                        if (any_metadata_filter) {
                            if (need_size_filter) {
                                if (spec.has_positive_size_filter && is_dir) {
                                    continue;
                                }
                                fsize = is_dir
                                    ? 0ULL
                                    : ((static_cast<uint64_t>(ffd.nFileSizeHigh) << 32) |
                                       static_cast<uint64_t>(ffd.nFileSizeLow));
                            }
                            if (need_date_filter) {
                                ftime = (static_cast<uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                                        static_cast<uint64_t>(ffd.ftLastWriteTime.dwLowDateTime);
                            }
                            if (need_ext_or_kind_filter) {
                                lower_ext_cached = ExtractLowerExtension(raw_name, is_dir);
                                ext_extracted = true;
                            }

                            // Path already checked once for the directory above; pass empty to skip re-check
                            bool meta_ok = true;
                            for (const auto& kp : spec.kind_predicates) {
                                const bool m = MatchesKindExtension(kp.kind, lower_ext_cached, is_dir);
                                if (kp.is_negated ? m : !m) { meta_ok = false; break; }
                            }
                            if (!meta_ok) continue;

                            for (const auto& ep : spec.ext_predicates) {
                                bool m = false;
                                if (!is_dir && !lower_ext_cached.empty()) {
                                    for (const auto& want : ep.extensions_lower) {
                                        if (lower_ext_cached == want) { m = true; break; }
                                    }
                                }
                                if (ep.is_negated ? m : !m) { meta_ok = false; break; }
                            }
                            if (!meta_ok) continue;

                            for (const auto& sp : spec.size_predicates) {
                                const bool in_r = !is_dir && (fsize >= sp.min_bytes && fsize <= sp.max_bytes);
                                if (sp.is_negated ? in_r : !in_r) { meta_ok = false; break; }
                            }
                            if (!meta_ok) continue;

                            for (const auto& dp : spec.date_predicates) {
                                const bool in_r = (ftime >= dp.min_filetime_100ns && ftime <= dp.max_filetime_100ns);
                                if (dp.is_negated ? in_r : !in_r) { meta_ok = false; break; }
                            }
                            if (!meta_ok) continue;
                        }

                        // Zero-allocation filename evaluation
                        SearchHitResult hit{};
                        if (is_dir) {
                            hit = EvaluateNameTermsOnCandidate(
                                raw_name,
                                spec,
                                current_dir_task.depth,
                                true);
                        } else {
                            const size_t dot_pos = raw_name.find_last_of(L'.');
                            const bool has_ext =
                                (dot_pos != std::wstring_view::npos &&
                                 dot_pos > 0 &&
                                 dot_pos + 1 < raw_name.size());
                            const bool never_show_ext =
                                has_ext && IsNeverShowExtCaseInsensitive(raw_name.substr(dot_pos));
                            const std::wstring_view display_view =
                                (has_ext && (never_show_ext || !c->show_extensions))
                                    ? raw_name.substr(0, dot_pos)
                                    : raw_name;
                            hit = EvaluateNameTermsOnCandidate(
                                display_view,
                                spec,
                                current_dir_task.depth,
                                false);
                            if (hit.IsMatched() &&
                                !never_show_ext &&
                                display_view.size() != raw_name.size() &&
                                ViolatesAnyNegatedNameTerm(raw_name, spec)) {
                                hit = SearchHitResult{};
                            } else if (!hit.IsMatched() &&
                                !never_show_ext &&
                                display_view.size() != raw_name.size()) {
                                hit = EvaluateNameTermsOnCandidate(
                                    raw_name,
                                    spec,
                                    current_dir_task.depth,
                                    false);
                            }
                        }

                        if (hit.IsMatched()) {
                            std::wstring disp_name =
                                shell_view::DesktopNamespaceModel::ComputeDisplayName(
                                    raw_name,
                                    is_dir,
                                    c->show_extensions);
                            if (!is_dir &&
                                c->show_extensions &&
                                disp_name.size() != raw_name.size()) {
                                hit = EvaluateNameTermsOnCandidate(
                                    disp_name,
                                    spec,
                                    current_dir_task.depth,
                                    false);
                                if (!hit.IsMatched()) {
                                    continue;
                                }
                            }

                            std::wstring full_path = current_dir_task.folder_path;
                            if (!full_path.empty() && full_path.back() != L'\\') {
                                full_path.push_back(L'\\');
                            }
                            full_path.append(raw_name);

                            if (!need_size_filter) {
                                fsize = is_dir
                                    ? 0ULL
                                    : ((static_cast<uint64_t>(ffd.nFileSizeHigh) << 32) |
                                       static_cast<uint64_t>(ffd.nFileSizeLow));
                            }
                            if (!need_date_filter) {
                                ftime = (static_cast<uint64_t>(ffd.ftLastWriteTime.dwHighDateTime) << 32) |
                                        static_cast<uint64_t>(ffd.ftLastWriteTime.dwLowDateTime);
                            }
                            const uint64_t ctime =
                                (static_cast<uint64_t>(ffd.ftCreationTime.dwHighDateTime) << 32) |
                                static_cast<uint64_t>(ffd.ftCreationTime.dwLowDateTime);
                            const uint64_t atime = (std::max)(ctime, ftime);
                            std::wstring ext = ext_extracted
                                ? std::move(lower_ext_cached)
                                : ExtractLowerExtension(raw_name, is_dir);

                            RecursiveMatchedItem item{};
                            item.id_hash = HashNormalizedPathFnv1a64(full_path);
                            item.full_path = std::move(full_path);
                            item.raw_name = std::wstring(raw_name);
                            item.display_name = std::move(disp_name);
                            item.type_name = DirectoryEnumerator::GetCachedExtensionTypeName(ext, is_dir);
                            item.formatted_date = DirectoryEnumerator::FormatFileTimeForDisplay(ftime);
                            item.formatted_added_date = (atime == ftime)
                                ? item.formatted_date
                                : DirectoryEnumerator::FormatFileTimeForDisplay(atime);
                            item.formatted_size = DirectoryEnumerator::FormatFileSizeForDisplay(fsize, is_dir);
                            item.file_size = fsize;
                            item.last_write_time_100ns = ftime;
                            item.added_time_100ns = atime;
                            item.file_attributes = attrs;
                            item.visual_name_weight =
                                DirectoryEnumerator::ComputeVisualLengthWeight(item.display_name);

                            SearchHitResult clamped_hl = hit;
                            if (!raw_name.starts_with(item.display_name)) {
                                clamped_hl = EvaluateNameTermsOnCandidate(
                                    item.display_name,
                                    spec,
                                    current_dir_task.depth,
                                    is_dir);
                            }
                            ClampAllHighlightSpans(clamped_hl, item.display_name.size());
                            item.highlight_start = clamped_hl.highlight_start;
                            item.highlight_length = clamped_hl.highlight_length;
                            item.highlight_start_2 = clamped_hl.highlight_start_2;
                            item.highlight_length_2 = clamped_hl.highlight_length_2;
                            item.highlight_start_3 = clamped_hl.highlight_start_3;
                            item.highlight_length_3 = clamped_hl.highlight_length_3;

                            item.is_directory = is_dir;
                            item.is_hidden = (attrs & FILE_ATTRIBUTE_HIDDEN) != 0;
                            item.is_reparse_point = is_surrogate_reparse;
                            item.is_cloud_placeholder =
                                DirectoryEnumerator::IsCloudPlaceholderAttributes(attrs);
                            item.cloud_sync_state =
                                shell_view::CloudSyncRootManager::ClassifyCloudSyncState(
                                    attrs,
                                    ffd.dwReserved0,
                                    c->base_snap && c->base_snap->is_cloud_sync_scope);
                            item.is_archive = !is_dir && DirectoryEnumerator::IsArchiveExtension(ext);
                            item.is_shortcut = !is_dir && (ext == L".lnk" || ext == L".url");
                            item.is_executable = !is_dir && IsExecutableExtensionLower(ext);

                            if (is_dir) {
                                item.kind = shell_view::ShellItemKind::Directory;
                            } else if (ext == L".lnk") {
                                item.kind = shell_view::ShellItemKind::ShortcutLnk;
                            } else if (ext == L".url") {
                                item.kind = shell_view::ShellItemKind::ShortcutUrl;
                            } else {
                                item.kind = shell_view::ShellItemKind::File;
                            }
                            item.extension = std::move(ext);
                            item.hit = hit;

                            local_batch_hits.push_back(std::move(item));
                            if (local_batch_hits.size() >= kMaxRecursiveMatches) {
                                break;
                            }
                        }
                    } while (::FindNextFileW(hfind, &ffd));

                    ::FindClose(hfind);
                }

                // Append batch hits (enforcing kMaxRecursiveMatches = 4096 cap) and
                // also honor time-based streaming flushes for small hit counts.
                if (!local_batch_hits.empty() ||
                    c->pending_unflushed_hits.load(std::memory_order_relaxed) > 0) {
                    std::vector<RecursiveMatchedItem> snapshot_copy;
                    bool should_stream_flush = false;
                    {
                        std::lock_guard<std::mutex> lock(c->hits_mutex);
                        for (auto& h : local_batch_hits) {
                            if (c->accumulated_hits.size() >= kMaxRecursiveMatches) {
                                c->hit_match_cap = true;
                                break;
                            }
                            c->accumulated_hits.push_back(std::move(h));
                        }
                        local_batch_hits.clear();

                        if (c->accumulated_hits.size() >= kMaxRecursiveMatches) {
                            c->hit_match_cap = true;
                            c->pending_unflushed_hits.store(0, std::memory_order_relaxed);
                            (void)c->cap_stop_source.request_stop();
                        } else {
                            const uint64_t now_ms = ::GetTickCount64();
                            const size_t new_since_flush =
                                c->accumulated_hits.size() - c->last_flushed_count;
                            const uint64_t elapsed_ms = now_ms - c->last_flush_tick_ms;

                            // Adaptive flush backoff: fast <80ms first screen, then progressively
                            // widen batch/interval as result count grows to cut copy+sort churn.
                            bool should_flush_now = false;
                            if (c->last_flushed_count == 0) {
                                should_flush_now =
                                    (new_since_flush >= 32u) ||
                                    (new_since_flush > 0 && elapsed_ms >= 80u);
                            } else if (c->last_flushed_count < 256u) {
                                should_flush_now =
                                    (new_since_flush >= kStreamBatchFlushThreshold && elapsed_ms >= 120u) ||
                                    (new_since_flush > 0 && elapsed_ms >= 300u);
                            } else if (c->last_flushed_count < 1024u) {
                                should_flush_now =
                                    (new_since_flush >= 192u && elapsed_ms >= 300u) ||
                                    (new_since_flush > 0 && elapsed_ms >= 550u);
                            } else {
                                should_flush_now =
                                    (new_since_flush >= 512u && elapsed_ms >= 600u) ||
                                    (new_since_flush > 0 && elapsed_ms >= 900u);
                            }

                            if (should_flush_now) {
                                snapshot_copy = c->accumulated_hits;
                                c->last_flushed_count = c->accumulated_hits.size();
                                c->last_flush_tick_ms = now_ms;
                                c->pending_unflushed_hits.store(0, std::memory_order_relaxed);
                                should_stream_flush = true;
                            } else {
                                c->pending_unflushed_hits.store(new_since_flush, std::memory_order_relaxed);
                            }
                        }
                    }

                    if (should_stream_flush &&
                        !IsUserCancelled(*c) &&
                        !c->cap_stop_source.stop_requested()) {
                        const auto live_sort = c->lifetime->GetSortOverride();
                        auto progressive_snap = BuildSnapshotFromTrack1AndRecursive(
                            c->base_snap,
                            c->track1_snapshot,
                            snapshot_copy,
                            c->search_gen,
                            live_sort,
                            true,
                            false);
                        progressive_snap->is_partial_progressive = true;
                        progressive_snap->is_incremental_watcher_update = true;

                        DualTrackSearchEngine* const self_ptr = c->owner;
                        const auto life = c->lifetime;
                        const uint64_t gen = c->search_gen;
                        (void)life->PostToMainThread(
                            [self_ptr, life, gen, snap = std::move(progressive_snap)]() {
                                if (!life->alive.load(std::memory_order_acquire) ||
                                    life->search_generation.load(std::memory_order_acquire) != gen) {
                                    return;
                                }
                                if (self_ptr->on_snapshot_ready_) {
                                    self_ptr->on_snapshot_ready_(snap, false);
                                }
                            });
                    }
                }
            }

            if (is_final_finishing_worker && !IsUserCancelled(*c)) {
                std::vector<RecursiveMatchedItem> final_hits;
                size_t flushed_count = 0;
                bool truncated = false;
                {
                    std::lock_guard<std::mutex> lock(c->hits_mutex);
                    flushed_count = c->last_flushed_count;
                    truncated = c->hit_match_cap;
                    final_hits = std::move(c->accumulated_hits);
                }

                DualTrackSearchEngine* const self_ptr = c->owner;
                const auto life = c->lifetime;
                const uint64_t gen = c->search_gen;

                std::shared_ptr<DirectorySnapshot> final_snap;
                if (flushed_count == 0 && final_hits.empty()) {
                    if (c->track1_snapshot.matched_base_indices.empty()) {
                        final_snap = BuildSnapshotFromTrack1AndRecursive(
                            c->base_snap,
                            c->track1_snapshot,
                            {},
                            c->search_gen,
                            c->lifetime->GetSortOverride(),
                            false,
                            false);
                        final_snap->is_incremental_watcher_update = true;
                    }
                } else {
                    const auto live_sort = c->lifetime->GetSortOverride();
                    final_snap = BuildSnapshotFromTrack1AndRecursive(
                        c->base_snap,
                        c->track1_snapshot,
                        final_hits,
                        c->search_gen,
                        live_sort,
                        false,
                        truncated);
                    final_snap->is_incremental_watcher_update = true;
                }

                std::shared_ptr<const std::vector<RecursiveMatchedItem>> cache_items;
                if (!truncated) {
                    cache_items = std::make_shared<const std::vector<RecursiveMatchedItem>>(
                        std::move(final_hits));
                }

                (void)life->PostToMainThread(
                    [self_ptr,
                     life,
                     gen,
                     base_snap = c->base_snap,
                     query_spec = c->query_spec,
                     show_hidden = c->show_hidden,
                     show_super_hidden = c->show_super_hidden,
                     show_extensions = c->show_extensions,
                     cache_items = std::move(cache_items),
                     snap = std::move(final_snap)]() {
                        if (!life->alive.load(std::memory_order_acquire) ||
                            life->search_generation.load(std::memory_order_acquire) != gen) {
                            return;
                        }
                        if (cache_items && base_snap && query_spec) {
                            std::lock_guard<std::mutex> lock(self_ptr->state_mutex_);
                            if (self_ptr->base_snapshot_ &&
                                self_ptr->base_snapshot_->generation_id == base_snap->generation_id &&
                                self_ptr->base_snapshot_->folder_path == base_snap->folder_path &&
                                self_ptr->active_query_ == query_spec->normalized_query) {
                                self_ptr->completed_track2_cache_ = CompletedTrack2Cache{
                                    base_snap->generation_id,
                                    base_snap->folder_path,
                                    query_spec->normalized_query,
                                    query_spec,
                                    show_hidden,
                                    show_super_hidden,
                                    show_extensions,
                                    cache_items};
                            }
                        }
                        if (self_ptr->on_snapshot_ready_) {
                            self_ptr->on_snapshot_ready_(snap, true);
                        }
                    });
            }
        }
    };

    // Launch a single bootstrap worker off the UI thread so volume IOCTLs and known-folder probes
    // never block the message pump. Always acquire a slot (allow_over_cap = true) so a new search
    // cannot be starved to 0 workers by a previous cancelled search stuck on a slow USB/network drive.
    ctx->running_workers = 1u;
    (void)TryAcquireLiveBfsWorkerSlot(true);
    try {
        std::thread([ctx]() { BfsWorkerRunner::BootstrapAndRun(ctx); }).detach();
    } catch (...) {
        g_live_bfs_workers.fetch_sub(1u, std::memory_order_acq_rel);
        ctx->running_workers = 0u;
        BfsWorkerRunner::PostEmptyCompletion(ctx, false);
    }
}

} // namespace liteshell::modules::file_manager
