#include "os/pch.h"
#include "plugins/screen_capture/common/RecordPathUtils.h"

#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include <shlobj.h>

namespace liteshell::plugins::screen_capture {

namespace {

constexpr size_t kMaxSanitizedComponentChars = 48u;

[[nodiscard]] bool IsDosReservedDeviceStem(std::wstring_view name) noexcept {
    if (name.size() < 3 || name.size() > 4) {
        return false;
    }
    if (EqualsCaseInsensitiveAsciiW(name, L"CON") ||
        EqualsCaseInsensitiveAsciiW(name, L"PRN") ||
        EqualsCaseInsensitiveAsciiW(name, L"AUX") ||
        EqualsCaseInsensitiveAsciiW(name, L"NUL")) {
        return true;
    }
    if (name.size() == 4 && name[3] >= L'1' && name[3] <= L'9') {
        const std::wstring_view prefix = name.substr(0, 3);
        if (EqualsCaseInsensitiveAsciiW(prefix, L"COM") ||
            EqualsCaseInsensitiveAsciiW(prefix, L"LPT")) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::filesystem::path TryResolveCustomSaveDir(
    std::wstring_view custom_dir,
    bool ensure_exists) {
    while (!custom_dir.empty() &&
           (custom_dir.front() == L' ' || custom_dir.front() == L'\t' || custom_dir.front() == L'"')) {
        custom_dir.remove_prefix(1);
    }
    while (!custom_dir.empty() &&
           (custom_dir.back() == L' ' || custom_dir.back() == L'\t' || custom_dir.back() == L'"')) {
        custom_dir.remove_suffix(1);
    }
    if (custom_dir.empty()) {
        return {};
    }
    std::filesystem::path p(custom_dir);
    if (!ensure_exists) {
        return p;
    }
    if (os::FileSystemUtils::EnsureDirectoryExists(p)) {
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec) && !ec) {
            return p;
        }
    }
    return {};
}

} // namespace

std::filesystem::path ResolveScreenRecordingsSaveDir(
    std::wstring_view custom_dir,
    bool ensure_exists) {
    if (std::filesystem::path custom = TryResolveCustomSaveDir(custom_dir, ensure_exists);
        !custom.empty()) {
        return custom;
    }

    const DWORD kf_flags = ensure_exists ? KF_FLAG_CREATE : 0u;
    const std::wstring_view sub_dir = TrZhEn(L"屏幕录制", L"Screen Recordings");
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Videos, kf_flags, nullptr, &raw_path)) &&
        raw_path != nullptr && raw_path[0] != L'\0') {
        dir = std::filesystem::path(raw_path) / sub_dir;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
        raw_path = nullptr;
    }

    if (dir.empty()) {
        dir = os::FileSystemUtils::ResolveDataRootDirectory() / L"Videos" / sub_dir;
    }

    if (ensure_exists) {
        (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
    }
    return dir;
}

std::filesystem::path BuildUniqueTimestampedFilePath(
    const std::filesystem::path& dir,
    std::wstring_view prefix,
    std::wstring_view extension_with_dot) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    const std::wstring safe_prefix =
        prefix.empty() ? std::wstring(L"Capture") : std::wstring(prefix);
    std::wstring ext(extension_with_dot);
    if (!ext.empty() && ext.front() != L'.') {
        ext.insert(ext.begin(), L'.');
    }

    const std::wstring base_stem = std::format(
        L"{}_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}",
        safe_prefix,
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond);

    std::error_code ec;
    std::filesystem::path candidate = dir / (base_stem + ext);
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }

    for (uint32_t suffix = 2u; suffix < 10000u; ++suffix) {
        ec.clear();
        candidate = dir / std::format(L"{}_{}{}", base_stem, suffix, ext);
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }

    return dir / std::format(L"{}_{}{}", base_stem, ::GetTickCount64(), ext);
}

std::wstring SanitizeFileComponent(std::wstring_view raw_name) {
    std::wstring out;
    out.reserve((std::min)(raw_name.size(), kMaxSanitizedComponentChars));

    for (wchar_t ch : raw_name) {
        if (ch < 32 || ch == 127 || ch == L'<' || ch == L'>' || ch == L':' ||
            ch == L'"' || ch == L'/' || ch == L'\\' || ch == L'|' ||
            ch == L'?' || ch == L'*') {
            continue;
        }
        if (out.empty() && ch == L' ') {
            continue;
        }
        out.push_back(ch);
    }

    auto trim_trailing = [&out]() noexcept {
        while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) {
            out.pop_back();
        }
    };

    trim_trailing();
    if (out.size() > kMaxSanitizedComponentChars) {
        out.resize(kMaxSanitizedComponentChars);
        if (!out.empty() && os::IsHighSurrogateChar(out.back())) {
            out.pop_back();
        }
        trim_trailing();
    }

    if (out.empty() || out == L"." || out == L".." || IsDosReservedDeviceStem(out)) {
        return L"Track";
    }
    return out;
}

} // namespace liteshell::plugins::screen_capture
