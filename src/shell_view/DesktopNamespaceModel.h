#pragma once

#include "os/pch.h"
#include "common/Hash.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"

namespace liteshell::shell_view {

class FileOperationEngine;

// ============================================================================
// 3.1.2 Shared Desktop Root Namespace Model & Virtual Nodes
// Aggregates User\Desktop + Public\Desktop + System Virtual Nodes (This PC,
// Recycle Bin, User's Files, Network) for both Desktop and File Manager.
// ============================================================================

enum class ShellItemKind : uint8_t {
    File = 0,
    Directory,
    ShortcutLnk,
    ShortcutUrl,
    VirtualThisPc,
    VirtualRecycleBin,
    VirtualControlPanel,
    VirtualUserFolder,
    VirtualNetwork,
    VirtualLinux,
};

enum class ShellSortField : uint8_t {
    Name = 0,
    Size,
    ItemType,
    DateModified,
    DateAdded,
    CloudStatus,
    Location,
};

[[nodiscard]] constexpr ShellSortField ParseShellSortField(std::string_view str) noexcept {
    if (str == "size") {
        return ShellSortField::Size;
    }
    if (str == "type") {
        return ShellSortField::ItemType;
    }
    if (str == "date_modified") {
        return ShellSortField::DateModified;
    }
    if (str == "date_added") {
        return ShellSortField::DateAdded;
    }
    if (str == "cloud_status") {
        return ShellSortField::CloudStatus;
    }
    if (str == "location") {
        return ShellSortField::Location;
    }
    return ShellSortField::Name;
}

[[nodiscard]] constexpr std::string_view ToShellSortFieldString(ShellSortField field) noexcept {
    switch (field) {
        case ShellSortField::Size:
            return "size";
        case ShellSortField::ItemType:
            return "type";
        case ShellSortField::DateModified:
            return "date_modified";
        case ShellSortField::DateAdded:
            return "date_added";
        case ShellSortField::CloudStatus:
            return "cloud_status";
        case ShellSortField::Location:
            return "location";
        case ShellSortField::Name:
        default:
            return "name";
    }
}

[[nodiscard]] constexpr bool DefaultSortAscendingForField(ShellSortField field) noexcept {
    switch (field) {
        case ShellSortField::DateModified:
        case ShellSortField::DateAdded:
        case ShellSortField::Size:
            return false;
        case ShellSortField::Name:
        case ShellSortField::ItemType:
        default:
            return true;
    }
}

// Well-known virtual shell paths & CLSIDs
inline constexpr wchar_t kVirtualPathDesktop[] = L"shell:Desktop";
inline constexpr wchar_t kVirtualPathThisPc[] = L"shell:MyComputerFolder";
inline constexpr wchar_t kVirtualPathRecycleBin[] = L"shell:RecycleBinFolder";
inline constexpr wchar_t kVirtualPathUserFiles[] = L"shell:UsersFilesFolder";
inline constexpr wchar_t kVirtualPathNetwork[] = L"shell:NetworkPlacesFolder";
inline constexpr wchar_t kVirtualPathControlPanel[] = L"shell:ControlPanelFolder";
inline constexpr wchar_t kVirtualPathLinux[] = L"\\\\wsl.localhost";

inline constexpr wchar_t kClsidThisPc[] = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
inline constexpr wchar_t kClsidRecycleBin[] = L"::{645FF040-5081-101B-9F08-00AA002F954E}";
inline constexpr wchar_t kClsidUserFiles[] = L"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}";
inline constexpr wchar_t kClsidNetwork[] = L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}";
inline constexpr wchar_t kClsidControlPanel[] = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}";
inline constexpr wchar_t kClsidControlPanelIcons[] = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
inline constexpr wchar_t kClsidControlPanelCategory[] = L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}";
inline constexpr wchar_t kClsidLinux[] = L"::{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}";

namespace detail {

[[nodiscard]] inline std::wstring_view TrimQuotedPathView(std::wstring_view path) noexcept {
    while (!path.empty() &&
           (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() &&
           (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    return path;
}

[[nodiscard]] inline bool IsLinuxClsidPath(std::wstring_view trimmed) noexcept {
    return EqualsCaseInsensitiveAsciiW(trimmed, kClsidLinux) ||
           EqualsCaseInsensitiveAsciiW(trimmed, L"shell:::{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}") ||
           EqualsCaseInsensitiveAsciiW(trimmed, L"{B2B4A4D1-2754-4140-A2EB-9A76D9D7CDC6}");
}

// Strips "\\?\UNC\", "\\", or "//" plus "wsl.localhost" / "wsl$" host prefix.
// On success, out_tail contains whatever follows the host (empty or starting with a separator).
[[nodiscard]] inline bool TryStripLinuxWslHostPrefix(
    std::wstring_view trimmed,
    std::wstring_view& out_tail) noexcept {
    out_tail = {};
    if (trimmed.size() >= 8 &&
        (trimmed[0] == L'\\' || trimmed[0] == L'/') &&
        (trimmed[1] == L'\\' || trimmed[1] == L'/') &&
        trimmed[2] == L'?' &&
        (trimmed[3] == L'\\' || trimmed[3] == L'/') &&
        EqualsCaseInsensitiveAsciiW(trimmed.substr(4, 3), L"UNC") &&
        (trimmed[7] == L'\\' || trimmed[7] == L'/')) {
        trimmed.remove_prefix(8);
    } else if (trimmed.size() >= 2 &&
               (trimmed[0] == L'\\' || trimmed[0] == L'/') &&
               (trimmed[1] == L'\\' || trimmed[1] == L'/')) {
        trimmed.remove_prefix(2);
    } else {
        return false;
    }

    const size_t sep = trimmed.find_first_of(L"\\/");
    const std::wstring_view host = (sep == std::wstring_view::npos) ? trimmed : trimmed.substr(0, sep);
    if (!EqualsCaseInsensitiveAsciiW(host, L"wsl.localhost") &&
        !EqualsCaseInsensitiveAsciiW(host, L"wsl$")) {
        return false;
    }
    out_tail = (sep == std::wstring_view::npos) ? std::wstring_view{} : trimmed.substr(sep);
    return true;
}

} // namespace detail

[[nodiscard]] inline bool IsLinuxWslRootPath(std::wstring_view path) noexcept {
    const std::wstring_view trimmed = detail::TrimQuotedPathView(path);
    if (trimmed.empty()) {
        return false;
    }
    if (detail::IsLinuxClsidPath(trimmed)) {
        return true;
    }
    std::wstring_view tail;
    if (!detail::TryStripLinuxWslHostPrefix(trimmed, tail)) {
        return false;
    }
    while (!tail.empty() && (tail.front() == L'\\' || tail.front() == L'/')) {
        tail.remove_prefix(1);
    }
    return tail.empty();
}

[[nodiscard]] inline bool IsLinuxWslPath(std::wstring_view path) noexcept {
    const std::wstring_view trimmed = detail::TrimQuotedPathView(path);
    if (trimmed.empty()) {
        return false;
    }
    if (detail::IsLinuxClsidPath(trimmed)) {
        return true;
    }
    std::wstring_view tail;
    return detail::TryStripLinuxWslHostPrefix(trimmed, tail);
}

[[nodiscard]] inline bool IsLinuxWslDistroRootPath(
    std::wstring_view path,
    std::wstring* out_distro_name = nullptr) noexcept {
    const std::wstring_view trimmed = detail::TrimQuotedPathView(path);
    std::wstring_view tail;
    if (!detail::TryStripLinuxWslHostPrefix(trimmed, tail)) {
        return false;
    }
    while (!tail.empty() && (tail.front() == L'\\' || tail.front() == L'/')) {
        tail.remove_prefix(1);
    }
    while (!tail.empty() && (tail.back() == L'\\' || tail.back() == L'/')) {
        tail.remove_suffix(1);
    }
    if (tail.empty() || tail.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    if (out_distro_name != nullptr) {
        out_distro_name->assign(tail);
    }
    return true;
}

// Parses a WSL distribution path (e.g. "\\wsl.localhost\Ubuntu\etc\apt" or "\\wsl$\Ubuntu")
// into its distribution name, POSIX path ("/etc/apt" or "/"), and canonical distro root
// ("\\wsl.localhost\Ubuntu"). Returns false for the Linux root itself or non-WSL paths.
[[nodiscard]] inline bool TryParseLinuxWslPath(
    std::wstring_view path,
    std::wstring* out_distro_name,
    std::wstring* out_posix_path = nullptr,
    std::wstring* out_canonical_distro_root = nullptr) {
    const std::wstring_view trimmed = detail::TrimQuotedPathView(path);
    std::wstring_view rest;
    if (!detail::TryStripLinuxWslHostPrefix(trimmed, rest)) {
        return false;
    }
    while (!rest.empty() && (rest.front() == L'\\' || rest.front() == L'/')) {
        rest.remove_prefix(1);
    }
    if (rest.empty()) {
        return false;
    }
    const size_t distro_sep = rest.find_first_of(L"\\/");
    const std::wstring_view distro =
        (distro_sep == std::wstring_view::npos) ? rest : rest.substr(0, distro_sep);
    if (distro.empty()) {
        return false;
    }
    if (out_distro_name != nullptr) {
        out_distro_name->assign(distro);
    }
    if (out_canonical_distro_root != nullptr) {
        out_canonical_distro_root->assign(kVirtualPathLinux);
        out_canonical_distro_root->push_back(L'\\');
        out_canonical_distro_root->append(distro);
    }
    if (out_posix_path != nullptr) {
        std::wstring posix(L"/");
        if (distro_sep != std::wstring_view::npos) {
            std::wstring_view tail = rest.substr(distro_sep + 1);
            while (!tail.empty() && (tail.front() == L'\\' || tail.front() == L'/')) {
                tail.remove_prefix(1);
            }
            while (!tail.empty() && (tail.back() == L'\\' || tail.back() == L'/')) {
                tail.remove_suffix(1);
            }
            bool prev_slash = false;
            for (const wchar_t ch : tail) {
                if (ch == L'\\' || ch == L'/') {
                    if (!prev_slash) {
                        posix.push_back(L'/');
                        prev_slash = true;
                    }
                } else {
                    posix.push_back(ch);
                    prev_slash = false;
                }
            }
        }
        *out_posix_path = std::move(posix);
    }
    return true;
}

// Canonicalizes any WSL path ("\\wsl$\Ubuntu\etc/", "//wsl.localhost/Ubuntu") into the
// canonical "\\wsl.localhost" form while preserving Linux case-sensitivity for distro & subpaths.
[[nodiscard]] inline std::wstring CanonicalizeLinuxWslPath(std::wstring_view path) {
    if (IsLinuxWslRootPath(path)) {
        return std::wstring(kVirtualPathLinux);
    }
    std::wstring distro;
    std::wstring posix;
    std::wstring distro_root;
    if (!TryParseLinuxWslPath(path, &distro, &posix, &distro_root)) {
        return std::wstring(path);
    }
    if (posix.size() <= 1) {
        return distro_root;
    }
    std::wstring result = std::move(distro_root);
    result.reserve(result.size() + posix.size());
    for (const wchar_t ch : posix) {
        result.push_back((ch == L'/') ? L'\\' : ch);
    }
    return result;
}

namespace detail {

[[nodiscard]] inline bool IsValidUncComponent(std::wstring_view comp) noexcept {
    if (comp.empty() || comp == L"." || comp == L"..") {
        return false;
    }
    for (const wchar_t ch : comp) {
        if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L':' ||
            ch == L'"' || ch == L'|' || ch == L'?' || ch == L'*') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool TryStripUncPrefix(
    std::wstring_view path,
    std::wstring_view& out_rest) noexcept {
    const std::wstring_view trimmed = TrimQuotedPathView(path);
    if (trimmed.size() < 3) {
        return false;
    }
    const auto is_sep = [](wchar_t ch) noexcept { return ch == L'\\' || ch == L'/'; };
    if (!is_sep(trimmed[0]) || !is_sep(trimmed[1]) || is_sep(trimmed[2])) {
        return false;
    }
    // Exclude device paths ("\\.\...") and handle extended-length UNC ("\\?\UNC\...").
    if (trimmed[2] == L'.' && (trimmed.size() == 3 || is_sep(trimmed[3]))) {
        return false;
    }
    if (trimmed[2] == L'?' && (trimmed.size() == 3 || is_sep(trimmed[3]))) {
        if (trimmed.size() >= 8 &&
            is_sep(trimmed[3]) &&
            (trimmed[4] == L'U' || trimmed[4] == L'u') &&
            (trimmed[5] == L'N' || trimmed[5] == L'n') &&
            (trimmed[6] == L'C' || trimmed[6] == L'c') &&
            is_sep(trimmed[7])) {
            out_rest = trimmed.substr(8);
            return !out_rest.empty() && !is_sep(out_rest[0]);
        }
        return false;
    }
    out_rest = trimmed.substr(2);
    return !out_rest.empty();
}

} // namespace detail

// Parses a generic UNC host root ("\\server", "\\192.168.1.10\", "//nas/", "\\?\UNC\server").
// Strictly excludes WSL Plan 9 paths ("\\wsl.localhost", "\\wsl$") and device paths.
[[nodiscard]] inline bool TryParseUncHostRootPath(
    std::wstring_view path,
    std::wstring* out_host = nullptr,
    std::wstring* out_canonical = nullptr) {
    if (IsLinuxWslPath(path)) {
        return false;
    }
    std::wstring_view rest;
    if (!detail::TryStripUncPrefix(path, rest)) {
        return false;
    }
    while (!rest.empty() && (rest.back() == L'\\' || rest.back() == L'/')) {
        rest.remove_suffix(1);
    }
    if (rest.empty() || rest.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    if (!detail::IsValidUncComponent(rest)) {
        return false;
    }
    if (out_host != nullptr) {
        out_host->assign(rest);
    }
    if (out_canonical != nullptr) {
        out_canonical->assign(L"\\\\");
        out_canonical->append(rest);
    }
    return true;
}

[[nodiscard]] inline bool IsUncHostRootPath(std::wstring_view path) noexcept {
    if (IsLinuxWslPath(path)) {
        return false;
    }
    std::wstring_view rest;
    if (!detail::TryStripUncPrefix(path, rest)) {
        return false;
    }
    while (!rest.empty() && (rest.back() == L'\\' || rest.back() == L'/')) {
        rest.remove_suffix(1);
    }
    if (rest.empty() || rest.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    return detail::IsValidUncComponent(rest);
}

[[nodiscard]] inline std::wstring CanonicalizeUncHostRootPath(std::wstring_view path) {
    std::wstring canonical;
    if (TryParseUncHostRootPath(path, nullptr, &canonical)) {
        return canonical;
    }
    return std::wstring(path);
}

// Parses a generic UNC share root ("\\server\share", "\\192.168.1.10\Public\", "\\?\UNC\server\share").
// Strictly excludes WSL Plan 9 paths ("\\wsl.localhost\Ubuntu") and deeper subpaths ("\\server\share\sub").
[[nodiscard]] inline bool TryParseUncShareRootPath(
    std::wstring_view path,
    std::wstring* out_host = nullptr,
    std::wstring* out_share = nullptr,
    std::wstring* out_canonical = nullptr) {
    if (IsLinuxWslPath(path)) {
        return false;
    }
    std::wstring_view rest;
    if (!detail::TryStripUncPrefix(path, rest)) {
        return false;
    }
    while (!rest.empty() && (rest.back() == L'\\' || rest.back() == L'/')) {
        rest.remove_suffix(1);
    }
    const size_t sep = rest.find_first_of(L"\\/");
    if (sep == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view host = rest.substr(0, sep);
    std::wstring_view tail = rest.substr(sep + 1);
    while (!tail.empty() && (tail.front() == L'\\' || tail.front() == L'/')) {
        tail.remove_prefix(1);
    }
    if (tail.empty() || tail.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    if (!detail::IsValidUncComponent(host) || !detail::IsValidUncComponent(tail)) {
        return false;
    }
    if (out_host != nullptr) {
        out_host->assign(host);
    }
    if (out_share != nullptr) {
        out_share->assign(tail);
    }
    if (out_canonical != nullptr) {
        out_canonical->assign(L"\\\\");
        out_canonical->append(host);
        out_canonical->push_back(L'\\');
        out_canonical->append(tail);
    }
    return true;
}

[[nodiscard]] inline bool IsUncShareRootPath(std::wstring_view path) noexcept {
    if (IsLinuxWslPath(path)) {
        return false;
    }
    std::wstring_view rest;
    if (!detail::TryStripUncPrefix(path, rest)) {
        return false;
    }
    while (!rest.empty() && (rest.back() == L'\\' || rest.back() == L'/')) {
        rest.remove_suffix(1);
    }
    const size_t sep = rest.find_first_of(L"\\/");
    if (sep == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view host = rest.substr(0, sep);
    std::wstring_view tail = rest.substr(sep + 1);
    while (!tail.empty() && (tail.front() == L'\\' || tail.front() == L'/')) {
        tail.remove_prefix(1);
    }
    if (tail.empty() || tail.find_first_of(L"\\/") != std::wstring_view::npos) {
        return false;
    }
    return detail::IsValidUncComponent(host) && detail::IsValidUncComponent(tail);
}

// Case-awareness-preserving path equality across Windows (ordinal case-insensitive) and
// WSL Plan 9 Linux paths (case-insensitive host/distro, strictly case-sensitive Linux subpath).
[[nodiscard]] inline bool ArePathsEqualCaseAware(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (IsLinuxWslPath(a) || IsLinuxWslPath(b)) {
        if (IsLinuxWslRootPath(a) && IsLinuxWslRootPath(b)) {
            return true;
        }
        return AreWslNormalizedPathsEqual(
            detail::TrimQuotedPathView(a),
            detail::TrimQuotedPathView(b));
    }
    if (IsWpdPathView(detail::TrimQuotedPathView(a)) || IsWpdPathView(detail::TrimQuotedPathView(b))) {
        return AreWpdNormalizedPathsEqual(
            detail::TrimQuotedPathView(a),
            detail::TrimQuotedPathView(b));
    }
    if (a.size() != b.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

// Case-awareness-preserving equal-or-descendant path check across Windows and WSL paths.
// When matched and out_matched_prefix_len != nullptr, writes the exact offset in `candidate`
// right after the matched ancestor component (before any trailing separator, or at drive-root end).
[[nodiscard]] inline bool IsPathEqualOrDescendantCaseAware(
    std::wstring_view candidate,
    std::wstring_view ancestor,
    size_t* out_matched_prefix_len = nullptr) noexcept {
    if (candidate.empty() || ancestor.empty()) {
        return false;
    }
    if (IsLinuxWslPath(candidate) || IsLinuxWslPath(ancestor)) {
        if (IsLinuxWslRootPath(ancestor)) {
            if (!IsLinuxWslPath(candidate)) {
                return false;
            }
            if (out_matched_prefix_len != nullptr) {
                liteshell::detail::WslPathSplitView sc{};
                if (liteshell::detail::TrySplitWslPathView(candidate, sc)) {
                    *out_matched_prefix_len = sc.host_end_offset;
                } else {
                    *out_matched_prefix_len = candidate.size();
                }
            }
            return true;
        }
        return IsWslPathEqualOrDescendant(candidate, ancestor, out_matched_prefix_len);
    }
    if (IsWpdPathView(candidate) || IsWpdPathView(ancestor)) {
        return IsWpdPathEqualOrDescendant(candidate, ancestor, out_matched_prefix_len);
    }

    // Strip redundant trailing separators from non-root Windows ancestor ("C:\Foo\" -> "C:\Foo")
    // while keeping drive root "C:\".
    while (ancestor.size() > 3 && (ancestor.back() == L'\\' || ancestor.back() == L'/')) {
        ancestor.remove_suffix(1);
    }
    if (candidate.size() < ancestor.size()) {
        return false;
    }
    const bool anc_ends_sep = (ancestor.back() == L'\\' || ancestor.back() == L'/');
    if (::CompareStringOrdinal(
            candidate.data(),
            static_cast<int>(ancestor.size()),
            ancestor.data(),
            static_cast<int>(ancestor.size()),
            TRUE) != CSTR_EQUAL) {
        return false;
    }
    if (candidate.size() == ancestor.size()) {
        if (out_matched_prefix_len != nullptr) {
            *out_matched_prefix_len = ancestor.size();
        }
        return true;
    }
    if (!anc_ends_sep && candidate[ancestor.size()] != L'\\' && candidate[ancestor.size()] != L'/') {
        return false;
    }
    if (out_matched_prefix_len != nullptr) {
        *out_matched_prefix_len = ancestor.size();
    }
    return true;
}

[[nodiscard]] inline bool IsRecycleBinVirtualPath(std::wstring_view path) noexcept {
    while (!path.empty() &&
           (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() &&
           (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(path, kVirtualPathRecycleBin) ||
           EqualsCaseInsensitiveAsciiW(path, kClsidRecycleBin) ||
           EqualsCaseInsensitiveAsciiW(path, L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}") ||
           EqualsCaseInsensitiveAsciiW(path, L"{645FF040-5081-101B-9F08-00AA002F954E}");
}

[[nodiscard]] inline bool IsControlPanelVirtualPath(std::wstring_view path) noexcept {
    while (!path.empty() &&
           (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() &&
           (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(path, kVirtualPathControlPanel) ||
           EqualsCaseInsensitiveAsciiW(path, kControlPanelAumid) ||
           EqualsCaseInsensitiveAsciiW(path, kClsidControlPanel) ||
           EqualsCaseInsensitiveAsciiW(path, kClsidControlPanelIcons) ||
           EqualsCaseInsensitiveAsciiW(path, kClsidControlPanelCategory) ||
           EqualsCaseInsensitiveAsciiW(path, L"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}") ||
           EqualsCaseInsensitiveAsciiW(path, L"shell:::{21EC2020-3AEA-1069-A2DD-08002B30309D}") ||
           EqualsCaseInsensitiveAsciiW(path, L"shell:::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}") ||
           EqualsCaseInsensitiveAsciiW(path, L"{26EE0668-A00A-44D7-9371-BEB064C98683}") ||
           EqualsCaseInsensitiveAsciiW(path, L"{21EC2020-3AEA-1069-A2DD-08002B30309D}") ||
           EqualsCaseInsensitiveAsciiW(path, L"{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}");
}

[[nodiscard]] inline bool IsControlPanelExecutablePath(std::wstring_view path) noexcept {
    while (!path.empty() &&
           (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() &&
           (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (EqualsCaseInsensitiveAsciiW(path, L"control.exe")) {
        return true;
    }
    constexpr std::wstring_view kBackslashSuffix = L"\\control.exe";
    constexpr std::wstring_view kSlashSuffix = L"/control.exe";
    if (path.size() >= kBackslashSuffix.size()) {
        const std::wstring_view tail = path.substr(path.size() - kBackslashSuffix.size());
        return EqualsCaseInsensitiveAsciiW(tail, kBackslashSuffix) ||
               EqualsCaseInsensitiveAsciiW(tail, kSlashSuffix);
    }
    return false;
}

struct ShellNamespaceItem {
    uint64_t id_hash = 0;                 // Deterministic normalized path/virtual hash
    ShellItemKind kind = ShellItemKind::File;
    std::wstring full_path;               // Physical path or canonical virtual path (shell:...)
    std::wstring raw_name;                // On-disk filename including extension (e.g. "Note.txt")
    std::wstring display_name;            // UI display name (respecting show_file_extensions & NeverShowExt)
    std::wstring extension;               // Lowercase extension including dot (e.g. ".txt", ".lnk")
    std::wstring type_description;        // Localized type description for sorting/columns
    uint64_t file_size = 0;
    uint64_t last_write_time_100ns = 0;   // FILETIME packed as uint64_t
    uint32_t file_attributes = 0;
    uint32_t reparse_tag = 0;             // Valid when (file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0
    bool is_public_desktop = false;       // True if sourced from Public\Desktop
    bool is_virtual_node = false;         // True for This PC / Recycle Bin / User's Files / Network
    bool is_hidden = false;               // True if FILE_ATTRIBUTE_HIDDEN (renders at 50% ghost opacity)
    bool is_shortcut = false;             // True for .lnk / .url (NeverShowExt)
    bool is_reparse_link = false;         // True for IO_REPARSE_TAG_SYMLINK / IO_REPARSE_TAG_MOUNT_POINT
    bool is_executable = false;           // True for .exe / .bat / .cmd / .msi
    bool is_recycle_bin_empty = true;     // Relevant when kind == VirtualRecycleBin
};

class DesktopNamespaceModel {
public:
    using ItemsChangedCallback = std::function<void(const std::vector<ShellNamespaceItem>&)>;

    DesktopNamespaceModel();
    ~DesktopNamespaceModel();

    DesktopNamespaceModel(const DesktopNamespaceModel&) = delete;
    DesktopNamespaceModel& operator=(const DesktopNamespaceModel&) = delete;

    // Initializes personal/public desktop folder paths, binds ConfigCenter & EventBus,
    // performs initial synchronous or async scan, and starts ReadDirectoryChangesW watchers.
    bool Initialize(
        core::ConfigCenter* config_center,
        core::EventBus* event_bus,
        core::ThreadPool* thread_pool = nullptr,
        bool start_directory_watchers = true);

    void Shutdown() noexcept;

    void SetFileOperationEngine(FileOperationEngine* engine) noexcept {
        file_op_engine_ = engine;
    }

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Directory Paths & Identification Helpers
    // ------------------------------------------------------------------------

    // Default write destination for new/pasted items inside the Desktop view.
    [[nodiscard]] std::filesystem::path GetPersonalDesktopPath() const;
    [[nodiscard]] std::filesystem::path GetPublicDesktopPath() const;
    [[nodiscard]] std::filesystem::path GetUserProfilePath() const;

    // Overrides desktop scan directories (used for isolated testing without touching OS Desktop).
    void SetDesktopDirectoryOverrides(
        std::filesystem::path personal_desktop,
        std::filesystem::path public_desktop = {},
        std::filesystem::path user_profile = {});

    // Checks whether a path refers to the Desktop namespace (shell:Desktop, User\Desktop, or Public\Desktop).
    [[nodiscard]] bool IsDesktopFolderPath(std::wstring_view folder_path) const;
    [[nodiscard]] bool IsPathUnderPublicDesktop(std::wstring_view item_path) const;

    // ------------------------------------------------------------------------
    // Snapshot Access, Sorting & Refresh
    // ------------------------------------------------------------------------

    [[nodiscard]] std::vector<ShellNamespaceItem> GetItemsSnapshot() const;

    // Lightweight snapshot of only the <=5 virtual desktop nodes (This PC, Recycle Bin, etc.),
    // avoiding a deep copy of 10,000+ physical desktop items.
    [[nodiscard]] std::vector<ShellNamespaceItem> GetVirtualItemsSnapshot() const;

    // Returns items sorted by the specified field and direction (virtual nodes always grouped first).
    [[nodiscard]] std::vector<ShellNamespaceItem> GetSortedItems(
        ShellSortField sort_field,
        bool ascending = true) const;

    [[nodiscard]] std::optional<ShellNamespaceItem> FindItemByPath(std::wstring_view path) const;
    [[nodiscard]] std::optional<ShellNamespaceItem> FindItemByHash(uint64_t id_hash) const;

    // Synchronously rescans User\Desktop + Public\Desktop + virtual nodes and updates snapshot.
    void RefreshNow(bool broadcast_event = true);

    // Asynchronously rescans on the MTA thread pool and posts DesktopNamespaceChangedEvent on completion.
    void RequestRefreshAsync();

    // Queries OS Recycle Bin item count/size and broadcasts RecycleBinStateChangedEvent if changed.
    void RefreshRecycleBinState(bool force_broadcast = false);
    [[nodiscard]] bool IsRecycleBinEmpty() const noexcept {
        return recycle_bin_empty_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t GetRecycleBinItemCount() const noexcept {
        return recycle_bin_count_.load(std::memory_order_acquire);
    }

    // Synchronizes virtual desktop icon visibility (This PC, Recycle Bin, User's Files, Network)
    // between config.toml and Windows NewStartPanel registry key; returns true if visibility changed.
    bool RefreshVirtualIconConfig();
    [[nodiscard]] bool ShowThisPc() const noexcept {
        return show_this_pc_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ShowRecycleBin() const noexcept {
        return show_recycle_bin_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ShowControlPanel() const noexcept {
        return show_control_panel_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ShowUserFolder() const noexcept {
        return show_user_folder_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool ShowNetwork() const noexcept {
        return show_network_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Open / Navigation Interception (Never launch explorer.exe)
    // ------------------------------------------------------------------------

    // Opens a desktop item:
    // - Folders, folder .lnk targets, and virtual nodes (This PC / Recycle Bin / UserFolder / Network)
    //   are routed via RequestNavigateAndSelectEvent to the custom File Manager.
    // - Executables, documents, .lnk to apps, and .url shortcuts are launched via ProcessLauncher.
    bool OpenItem(const ShellNamespaceItem& item, bool force_new_window = false);
    bool OpenPathOrVirtualNode(std::wstring_view path_or_virtual, bool force_new_window = false);

    // ------------------------------------------------------------------------
    // Static Naming & Filtering Rules (Global Extension & Hidden Contract)
    // ------------------------------------------------------------------------

    // Returns true for .lnk, .url, .pif, etc. that permanently hide extensions (NeverShowExt).
    [[nodiscard]] static bool IsNeverShowExtension(std::wstring_view extension_with_dot) noexcept;

    // Returns true if the file has both FILE_ATTRIBUTE_HIDDEN and FILE_ATTRIBUTE_SYSTEM
    // (or is desktop.ini / thumbs.db / $RECYCLE.BIN) and should be hidden unless show_super_hidden is on.
    [[nodiscard]] static bool IsSuperHiddenFile(
        std::wstring_view file_name,
        uint32_t file_attributes) noexcept;

    // Formats the UI display name according to show_file_extensions and NeverShowExt rules.
    [[nodiscard]] static std::wstring ComputeDisplayName(
        std::wstring_view raw_file_name,
        bool is_directory,
        bool show_file_extensions);

    // Sorts an arbitrary list of ShellNamespaceItems in-place.
    static void SortItemsInPlace(
        std::vector<ShellNamespaceItem>& items,
        ShellSortField sort_field,
        bool ascending);

private:
    void ShowBrokenShortcutDialog(const std::wstring& lnk_path, const std::wstring& target_path);
    void ResolveDesktopDirectories();
    std::vector<ShellNamespaceItem> ScanAllItemsSnapshot() const;
    void ScanPhysicalDesktopDirectory(
        const std::filesystem::path& dir_path,
        bool is_public_desktop,
        bool show_extensions,
        bool show_hidden,
        bool show_super_hidden,
        std::vector<ShellNamespaceItem>& out_items) const;

    void StartWatchers();
    void StopWatchers() noexcept;
    void WatcherLoop(std::filesystem::path dir_path, bool is_public_desktop);
    void RegistryWatcherLoop();
    void RecycleBinWatcherLoop();

    core::ConfigCenter* config_center_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    FileOperationEngine* file_op_engine_{nullptr};
    bool broken_shortcut_dialog_open_{false};

    EventBus::ScopedSubscription view_options_sub_;
    EventBus::ScopedSubscription config_reload_sub_;
    EventBus::ScopedSubscription recycle_bin_sub_;

    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<AsyncLifetime> async_lifetime_;

    std::atomic<bool> initialized_{false};
    bool has_directory_overrides_{false};
    std::filesystem::path personal_desktop_path_;
    std::filesystem::path public_desktop_path_;
    std::filesystem::path user_profile_path_;

    mutable std::shared_mutex items_mutex_;
    std::vector<ShellNamespaceItem> items_;
    std::unordered_map<uint64_t, size_t> item_index_by_hash_;
    ShellSortField items_sort_field_{ShellSortField::Name};
    bool items_sort_ascending_{true};

    std::atomic<bool> recycle_bin_empty_{true};
    std::atomic<uint64_t> recycle_bin_count_{0};

    mutable std::mutex virtual_icon_sync_mutex_;
    bool virtual_icon_sync_initialized_{false};
    bool last_cfg_show_this_pc_{false};
    bool last_cfg_show_recycle_bin_{false};
    bool last_cfg_show_control_panel_{false};
    bool last_cfg_show_user_folder_{false};
    bool last_cfg_show_network_{false};
    std::optional<DWORD> last_reg_this_pc_;
    std::optional<DWORD> last_reg_recycle_bin_;
    std::optional<DWORD> last_reg_control_panel_;
    std::optional<DWORD> last_reg_user_folder_;
    std::optional<DWORD> last_reg_network_;

    std::atomic<bool> show_this_pc_{false};
    std::atomic<bool> show_recycle_bin_{false};
    std::atomic<bool> show_control_panel_{false};
    std::atomic<bool> show_user_folder_{false};
    std::atomic<bool> show_network_{false};

    std::atomic<bool> watcher_stop_requested_{false};
    HANDLE watcher_stop_event_{nullptr};
    std::vector<std::thread> watcher_threads_;
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::DesktopNamespaceModel;
using shell_view::kClsidLinux;
using shell_view::kClsidNetwork;
using shell_view::kClsidRecycleBin;
using shell_view::kClsidThisPc;
using shell_view::kClsidUserFiles;
using shell_view::kVirtualPathDesktop;
using shell_view::kVirtualPathLinux;
using shell_view::kVirtualPathNetwork;
using shell_view::kVirtualPathRecycleBin;
using shell_view::kVirtualPathThisPc;
using shell_view::kVirtualPathUserFiles;
using shell_view::ParseShellSortField;
using shell_view::ShellItemKind;
using shell_view::ShellNamespaceItem;
using shell_view::ShellSortField;
using shell_view::ToShellSortFieldString;
} // namespace liteshell
