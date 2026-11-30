#pragma once

#include "os/pch.h"
#include "os/system/StartupPipeline.h"

namespace liteshell::os::startup_detail {

// ============================================================================
// Shared Internal Helpers for StartupPipeline, CommandParser & AppxParser
// ============================================================================

[[nodiscard]] inline constexpr std::wstring_view TrimWideWhitespace(
    std::wstring_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' ||
            sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' ||
            sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] inline int CompareIgnoreCaseWide(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.empty() && b.empty()) {
        return 0;
    }
    if (a.size() > static_cast<size_t>((std::numeric_limits<int>::max)()) ||
        b.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    const int res = ::CompareStringOrdinal(
        a.data(),
        static_cast<int>(a.size()),
        b.data(),
        static_cast<int>(b.size()),
        TRUE);
    if (res == CSTR_LESS_THAN) {
        return -1;
    }
    if (res == CSTR_GREATER_THAN) {
        return 1;
    }
    if (res == CSTR_EQUAL) {
        return 0;
    }
    return (a < b) ? -1 : (a > b ? 1 : 0);
}

[[nodiscard]] inline bool EqualsIgnoreCaseWide(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    if (a.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return a == b;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] inline bool StartsWithIgnoreCaseWide(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCaseWide(str.substr(0, prefix.size()), prefix);
}

[[nodiscard]] inline bool EndsWithIgnoreCaseWide(
    std::wstring_view str,
    std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return EqualsIgnoreCaseWide(str.substr(str.size() - suffix.size()), suffix);
}

[[nodiscard]] inline bool ContainsIgnoreCaseWide(
    std::wstring_view haystack,
    std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (EqualsIgnoreCaseWide(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

// Returns true for remote SMB/UNC paths ("\\server\share..." or "\\?\UNC\server\share..."),
// while returning false for local extended-length drive/device paths ("\\?\C:\..." or "\\.\...").
[[nodiscard]] inline bool IsRemoteUncPath(std::wstring_view raw_path) noexcept {
    const std::wstring_view p = TrimWideWhitespace(raw_path);
    if (p.size() < 2) {
        return false;
    }
    const bool leading_double_sep =
        (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/');
    if (!leading_double_sep) {
        return false;
    }
    if (StartsWithIgnoreCaseWide(p, L"\\\\?\\UNC\\") ||
        StartsWithIgnoreCaseWide(p, L"//?/UNC/")) {
        return true;
    }
    if (p.size() >= 4 && (p[2] == L'?' || p[2] == L'.') &&
        (p[3] == L'\\' || p[3] == L'/')) {
        return false;
    }
    return true;
}

// Ensures STA COM is initialized on the calling thread for ShellExecuteExW / IShellLinkW.
// If the outer caller already initialized COM, proceeds compatibly without unbalanced CoUninitialize.
struct ScopedFallbackComApartment {
    HRESULT hr{E_FAIL};
    bool should_uninit{false};

    ScopedFallbackComApartment() noexcept {
        hr = ::CoInitializeEx(
            nullptr,
            COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(hr)) {
            should_uninit = true;
        }
    }

    ~ScopedFallbackComApartment() noexcept {
        if (should_uninit) {
            ::CoUninitialize();
        }
    }

    ScopedFallbackComApartment(const ScopedFallbackComApartment&) = delete;
    ScopedFallbackComApartment& operator=(const ScopedFallbackComApartment&) = delete;
};

[[nodiscard]] bool IsExistingDirectory(const std::wstring& path) noexcept;
[[nodiscard]] bool IsExistingNonDirectoryFile(const std::wstring& path) noexcept;

[[nodiscard]] std::wstring GetSystem32Dir();
[[nodiscard]] std::wstring GetWindowsDir();
[[nodiscard]] std::filesystem::path QueryKnownFolderOptional(REFKNOWNFOLDERID folder_id) noexcept;
[[nodiscard]] std::wstring GetUserProfileDir();
[[nodiscard]] std::filesystem::path GetDefaultWindowsAppsDir();

[[nodiscard]] std::wstring NormalizePathWithoutTrailingSlash(std::wstring_view raw);
[[nodiscard]] std::wstring ExtractFilenameSegment(std::wstring_view path);

// Queries package install directories for a PackageFamilyName via pure Win32 <appmodel.h>
// (kernel32.dll; zero WinRT Windows.Management.Deployment.dll load).
[[nodiscard]] std::vector<std::filesystem::path> QueryPackageInstallDirectories(
    std::wstring_view package_family_name);

// Streams <manifest_path> directly into IXmlReader (zero whole-file buffer copies).
[[nodiscard]] std::optional<AppxStartupTaskSpec> ParseAppxStartupTaskFromManifestFile(
    const std::filesystem::path& manifest_path,
    std::wstring_view package_family_name,
    std::wstring_view target_task_id);

} // namespace liteshell::os::startup_detail
