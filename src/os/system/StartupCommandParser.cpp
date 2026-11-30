#include "os/pch.h"
#include "os/system/StartupInternal.h"
#include "os/system/ProcessLauncher.h"

namespace liteshell::os {

namespace startup_detail {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::array<std::wstring_view, 4> kExecutableExtensions{{
    L".exe",
    L".com",
    L".cmd",
    L".bat",
}};

struct ScopedCoTaskMemWide {
    PWSTR ptr{nullptr};
    ~ScopedCoTaskMemWide() noexcept {
        if (ptr != nullptr) {
            ::CoTaskMemFree(ptr);
        }
    }
};

// Validates that a path candidate does not contain colons in illegal positions
// (e.g. "cmd.exe /c C:\foo" has ':' at index 12 rather than drive prefix).
[[nodiscard]] bool IsPlausibleWindowsFilePathCandidate(std::wstring_view cand) noexcept {
    if (cand.empty()) {
        return false;
    }
    const bool has_sep =
        (cand.find(L'\\') != std::wstring_view::npos) ||
        (cand.find(L'/') != std::wstring_view::npos);
    if (!has_sep) {
        return false;
    }

    size_t allowed_colon_idx = std::wstring_view::npos;
    if (cand.size() >= 2 &&
        ((cand[0] >= L'A' && cand[0] <= L'Z') || (cand[0] >= L'a' && cand[0] <= L'z')) &&
        cand[1] == L':') {
        allowed_colon_idx = 1u;
    } else if (cand.size() >= 6 &&
               (cand.starts_with(L"\\\\?\\") || cand.starts_with(L"//?/")) &&
               ((cand[4] >= L'A' && cand[4] <= L'Z') || (cand[4] >= L'a' && cand[4] <= L'z')) &&
               cand[5] == L':') {
        allowed_colon_idx = 5u;
    }

    for (size_t i = 0; i < cand.size(); ++i) {
        if (cand[i] == L':' && i != allowed_colon_idx) {
            return false;
        }
    }
    return true;
}

// Returns true when `prefix` (ending at whitespace index `split_idx` inside `full_cmd`)
// is strictly the left side of an unquoted existing directory containing spaces
// (for example, `C:\Program` inside `C:\Program Files (x86)\...`, or `D:\My` inside `D:\My Apps\...`).
[[nodiscard]] bool IsTruncatedInsideExistingDirectory(
    std::wstring_view full_cmd,
    size_t split_idx) {
    if (split_idx >= full_cmd.size()) {
        return false;
    }
    const size_t next_sep = full_cmd.find_first_of(L"\\/", split_idx);
    if (next_sep == std::wstring_view::npos || next_sep <= split_idx) {
        return false;
    }
    const std::wstring dir_candidate(TrimWideWhitespace(full_cmd.substr(0u, next_sep)));
    return !dir_candidate.empty() && IsExistingDirectory(dir_candidate);
}

[[nodiscard]] std::wstring TryResolveBareExecutable(std::wstring_view bare_cmd) {
    if (bare_cmd.empty() ||
        bare_cmd.find(L':') != std::wstring_view::npos ||
        bare_cmd.find(L'\\') != std::wstring_view::npos ||
        bare_cmd.find(L'/') != std::wstring_view::npos) {
        return {};
    }

    const size_t dot_pos = bare_cmd.find_last_of(L'.');
    const bool has_ext =
        (dot_pos != std::wstring_view::npos && dot_pos > 0u && dot_pos + 1u < bare_cmd.size());

    auto try_dir = [&](const std::wstring& dir) -> std::wstring {
        if (dir.empty()) {
            return {};
        }
        std::wstring base = dir;
        if (base.back() != L'\\' && base.back() != L'/') {
            base.push_back(L'\\');
        }
        base.append(bare_cmd);
        if (has_ext) {
            if (IsExistingNonDirectoryFile(base)) {
                return base;
            }
        } else {
            for (std::wstring_view ext : kExecutableExtensions) {
                std::wstring with_ext = base;
                with_ext.append(ext);
                if (IsExistingNonDirectoryFile(with_ext)) {
                    return with_ext;
                }
            }
        }
        return {};
    };

    if (std::wstring hit = try_dir(GetSystem32Dir()); !hit.empty()) {
        return hit;
    }
    if (std::wstring hit = try_dir(GetWindowsDir()); !hit.empty()) {
        return hit;
    }

    const std::wstring bare_str(bare_cmd);
    if (has_ext) {
        wchar_t search_buf[MAX_PATH * 2]{};
        const DWORD len = ::SearchPathW(
            nullptr,
            bare_str.c_str(),
            nullptr,
            static_cast<DWORD>(std::size(search_buf)),
            search_buf,
            nullptr);
        if (len > 0 && len < std::size(search_buf)) {
            std::wstring resolved(search_buf, len);
            if (IsExistingNonDirectoryFile(resolved)) {
                return resolved;
            }
        }
    } else {
        for (std::wstring_view ext : kExecutableExtensions) {
            const std::wstring ext_str(ext);
            wchar_t search_buf[MAX_PATH * 2]{};
            const DWORD len = ::SearchPathW(
                nullptr,
                bare_str.c_str(),
                ext_str.c_str(),
                static_cast<DWORD>(std::size(search_buf)),
                search_buf,
                nullptr);
            if (len > 0 && len < std::size(search_buf)) {
                std::wstring resolved(search_buf, len);
                if (IsExistingNonDirectoryFile(resolved)) {
                    return resolved;
                }
            }
        }
    }
    return {};
}

} // namespace

bool IsExistingDirectory(const std::wstring& path) noexcept {
    if (path.empty() || IsRemoteUncPath(path)) {
        return false;
    }
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsExistingNonDirectoryFile(const std::wstring& path) noexcept {
    if (path.empty() || IsRemoteUncPath(path)) {
        return false;
    }
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::wstring GetSystem32Dir() {
    wchar_t buf[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(buf, static_cast<UINT>(std::size(buf)));
    return (len > 0 && len < std::size(buf))
               ? std::wstring(buf, len)
               : std::wstring(L"C:\\Windows\\System32");
}

std::wstring GetWindowsDir() {
    wchar_t buf[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(buf, static_cast<UINT>(std::size(buf)));
    return (len > 0 && len < std::size(buf))
               ? std::wstring(buf, len)
               : std::wstring(L"C:\\Windows");
}

std::filesystem::path QueryKnownFolderOptional(REFKNOWNFOLDERID folder_id) noexcept {
    try {
        ScopedCoTaskMemWide raw_path;
        if (SUCCEEDED(::SHGetKnownFolderPath(
                folder_id, KF_FLAG_DONT_VERIFY, nullptr, &raw_path.ptr)) &&
            raw_path.ptr != nullptr && raw_path.ptr[0] != L'\0') {
            return std::filesystem::path(raw_path.ptr);
        }
    } catch (...) {
    }
    return {};
}

std::wstring GetUserProfileDir() {
    std::wstring expanded = ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
    if (IsExistingDirectory(expanded)) {
        return expanded;
    }
    const std::filesystem::path known = QueryKnownFolderOptional(FOLDERID_Profile);
    if (!known.empty()) {
        std::wstring known_str = known.wstring();
        if (IsExistingDirectory(known_str)) {
            return known_str;
        }
    }
    return GetSystem32Dir();
}

std::filesystem::path GetDefaultWindowsAppsDir() {
    std::wstring expanded =
        ProcessLauncher::ExpandEnvStrings(L"%LOCALAPPDATA%\\Microsoft\\WindowsApps");
    if (!expanded.empty() && expanded.find(L'%') == std::wstring::npos) {
        return std::filesystem::path(expanded);
    }
    const std::filesystem::path local_app = QueryKnownFolderOptional(FOLDERID_LocalAppData);
    if (!local_app.empty()) {
        return local_app / L"Microsoft" / L"WindowsApps";
    }
    return {};
}

std::wstring NormalizePathWithoutTrailingSlash(std::wstring_view raw) {
    std::wstring s(TrimWideWhitespace(raw));
    for (wchar_t& ch : s) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

std::wstring ExtractFilenameSegment(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring_view::npos) {
        return std::wstring(path);
    }
    return std::wstring(path.substr(slash + 1u));
}

} // namespace startup_detail

// ============================================================================
// StartupPipeline Public Command-Line & Working Directory Parser APIs
// ============================================================================

std::wstring StartupPipeline::ResolveShortcutWorkingDirectory(
    const std::filesystem::path& lnk_path) {
    using namespace startup_detail;
    using Microsoft::WRL::ComPtr;

    std::wstring fallback_wd = GetUserProfileDir();
    if (lnk_path.empty() || IsRemoteUncPath(lnk_path.wstring())) {
        return fallback_wd;
    }

    ScopedFallbackComApartment com_guard;

    ComPtr<IShellLinkW> shell_link;
    if (FAILED(::CoCreateInstance(
            CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link))) ||
        !shell_link) {
        return fallback_wd;
    }

    ComPtr<IPersistFile> persist_file;
    if (FAILED(shell_link.As(&persist_file)) || !persist_file ||
        FAILED(persist_file->Load(lnk_path.c_str(), STGM_READ))) {
        return fallback_wd;
    }

    // 1. Prefer explicit shortcut WorkingDirectory when local and existing
    wchar_t wd_buf[MAX_PATH * 2]{};
    if (SUCCEEDED(shell_link->GetWorkingDirectory(
            wd_buf, static_cast<int>(std::size(wd_buf)))) &&
        wd_buf[0] != L'\0') {
        std::wstring expanded_wd =
            std::wstring(TrimWideWhitespace(ProcessLauncher::ExpandEnvStrings(wd_buf)));
        if (!expanded_wd.empty() && !IsRemoteUncPath(expanded_wd) &&
            IsExistingDirectory(expanded_wd)) {
            return expanded_wd;
        }
    }

    // 2. Fall back to shortcut target's parent directory (unless remote UNC or WindowsApps)
    std::wstring target_path;
    wchar_t raw_target[MAX_PATH * 2]{};
    if (SUCCEEDED(shell_link->GetPath(
            raw_target,
            static_cast<int>(std::size(raw_target)),
            nullptr,
            SLGP_RAWPATH)) &&
        raw_target[0] != L'\0') {
        target_path = std::wstring(
            TrimWideWhitespace(ProcessLauncher::ExpandEnvStrings(raw_target)));
    }
    if (target_path.empty()) {
        std::memset(raw_target, 0, sizeof(raw_target));
        if (SUCCEEDED(shell_link->GetPath(
                raw_target,
                static_cast<int>(std::size(raw_target)),
                nullptr,
                0)) &&
            raw_target[0] != L'\0') {
            target_path = std::wstring(
                TrimWideWhitespace(ProcessLauncher::ExpandEnvStrings(raw_target)));
        }
    }

    if (!target_path.empty() &&
        !IsRemoteUncPath(target_path) &&
        !ContainsIgnoreCaseWide(target_path, L"\\WindowsApps\\") &&
        !ContainsIgnoreCaseWide(target_path, L"/WindowsApps/")) {
        const std::filesystem::path target_parent =
            std::filesystem::path(target_path).parent_path();
        if (!target_parent.empty()) {
            std::wstring parent_str = target_parent.wstring();
            if (IsExistingDirectory(parent_str)) {
                return parent_str;
            }
        }
    }

    return fallback_wd;
}

std::wstring StartupPipeline::ResolveExecutableWorkingDirectory(std::wstring_view executable) {
    using namespace startup_detail;

    const std::wstring_view trimmed = TrimWideWhitespace(executable);
    if (trimmed.empty() || IsRemoteUncPath(trimmed)) {
        return GetUserProfileDir();
    }

    if (ContainsIgnoreCaseWide(trimmed, L"\\WindowsApps\\") ||
        ContainsIgnoreCaseWide(trimmed, L"/WindowsApps/")) {
        return GetUserProfileDir();
    }

    const std::wstring sys32_dir = GetSystem32Dir();
    const std::wstring norm_sys32 = NormalizePathWithoutTrailingSlash(sys32_dir);
    const std::wstring norm_win = NormalizePathWithoutTrailingSlash(GetWindowsDir());

    const std::filesystem::path exe_path(trimmed);
    const std::filesystem::path parent_path = exe_path.parent_path();
    if (!parent_path.empty()) {
        const std::wstring parent_str = parent_path.wstring();
        const std::wstring norm_parent = NormalizePathWithoutTrailingSlash(parent_str);
        if ((!norm_sys32.empty() && EqualsIgnoreCaseWide(norm_parent, norm_sys32)) ||
            (!norm_win.empty() && EqualsIgnoreCaseWide(norm_parent, norm_win))) {
            return sys32_dir;
        }
        if (IsExistingDirectory(parent_str)) {
            return parent_str;
        }
    } else if (const std::wstring resolved = TryResolveBareExecutable(trimmed);
               !resolved.empty()) {
        const std::wstring norm_res_parent = NormalizePathWithoutTrailingSlash(
            std::filesystem::path(resolved).parent_path().wstring());
        if ((!norm_sys32.empty() && EqualsIgnoreCaseWide(norm_res_parent, norm_sys32)) ||
            (!norm_win.empty() && EqualsIgnoreCaseWide(norm_res_parent, norm_win))) {
            return sys32_dir;
        }
        if (IsExistingDirectory(norm_res_parent)) {
            return norm_res_parent;
        }
    }

    return GetUserProfileDir();
}

ParsedCommandLine StartupPipeline::ParseRegistryCommandLine(std::wstring_view raw_command) {
    using namespace startup_detail;

    ParsedCommandLine result{};
    std::wstring_view trimmed = TrimWideWhitespace(raw_command);
    if (trimmed.empty()) {
        return result;
    }

    std::wstring expanded_storage;
    if (trimmed.find(L'%') != std::wstring_view::npos) {
        expanded_storage = ProcessLauncher::ExpandEnvStrings(trimmed);
        trimmed = TrimWideWhitespace(expanded_storage);
        if (trimmed.empty()) {
            return result;
        }
    }

    // Strip any malformed unclosed leading double-quotes iteratively without recursion risk
    if (trimmed.front() == L'"' && trimmed.find(L'"', 1u) == std::wstring_view::npos) {
        while (!trimmed.empty() && trimmed.front() == L'"') {
            trimmed = TrimWideWhitespace(trimmed.substr(1u));
        }
        if (trimmed.empty()) {
            return result;
        }
    }

    const std::wstring expanded(trimmed);
    bool parsed = false;

    // Tier 1: Explicit leading double-quote ("C:\Path With Spaces\App.exe" --arg1)
    if (expanded.front() == L'"') {
        const size_t close_quote = expanded.find(L'"', 1u);
        if (close_quote != std::wstring::npos) {
            result.executable = std::wstring(
                TrimWideWhitespace(std::wstring_view(expanded).substr(1u, close_quote - 1u)));
            if (result.executable.empty()) {
                return result;
            }
            result.arguments = std::wstring(
                TrimWideWhitespace(std::wstring_view(expanded).substr(close_quote + 1u)));
            parsed = true;
        }
    }

    // Tier 2: Right-to-left (longest valid executable file path first) filesystem probe.
    // Defends against CWE-428 unquoted path hijacks (e.g., C:\Program.exe, D:\My.exe, C:\Users\Alice.exe)
    // and strictly forbids matching extensionless ordinary files (e.g., C:\Program).
    if (!parsed && !IsRemoteUncPath(expanded)) {
        for (size_t i = expanded.size(); i >= 1u; --i) {
            const bool at_end = (i == expanded.size());
            const bool is_ws = !at_end && (expanded[i] == L' ' || expanded[i] == L'\t');
            if (!at_end && !is_ws) {
                continue;
            }
            const bool prev_ws = (expanded[i - 1u] == L' ' || expanded[i - 1u] == L'\t');
            if (!at_end && prev_ws) {
                continue;
            }

            const std::wstring_view candidate_sv =
                TrimWideWhitespace(std::wstring_view(expanded).substr(0u, i));
            if (!IsPlausibleWindowsFilePathCandidate(candidate_sv) ||
                IsRemoteUncPath(candidate_sv)) {
                continue;
            }

            const std::wstring leaf = ExtractFilenameSegment(candidate_sv);
            if (leaf.empty()) {
                continue;
            }

            const size_t dot_pos = leaf.find_last_of(L'.');
            const bool leaf_has_ext =
                (dot_pos != std::wstring::npos && dot_pos > 0u && dot_pos + 1u < leaf.size());

            // Never synthesize ".exe" onto a prefix like "C:\Program" or "D:\My" when
            // "C:\Program Files..." or "D:\My Apps..." is an actual directory on disk.
            if (!at_end && !leaf_has_ext && IsTruncatedInsideExistingDirectory(expanded, i)) {
                continue;
            }

            const std::wstring candidate(candidate_sv);
            std::wstring matched_file;
            if (leaf_has_ext) {
                if (IsExistingNonDirectoryFile(candidate)) {
                    matched_file = candidate;
                } else {
                    for (std::wstring_view ext : kExecutableExtensions) {
                        std::wstring with_ext = candidate;
                        with_ext.append(ext);
                        if (IsExistingNonDirectoryFile(with_ext)) {
                            matched_file = std::move(with_ext);
                            break;
                        }
                    }
                }
            } else {
                // Strictly forbid matching extensionless ordinary files directly!
                // Only match if appending an executable extension (.exe/.com/.cmd/.bat) exists.
                for (std::wstring_view ext : kExecutableExtensions) {
                    std::wstring with_ext = candidate;
                    with_ext.append(ext);
                    if (IsExistingNonDirectoryFile(with_ext)) {
                        matched_file = std::move(with_ext);
                        break;
                    }
                }
            }

            if (!matched_file.empty()) {
                result.executable = std::move(matched_file);
                result.arguments = at_end
                                       ? std::wstring{}
                                       : std::wstring(TrimWideWhitespace(
                                             std::wstring_view(expanded).substr(i)));
                parsed = true;
                break;
            }
        }
    }

    // Tier 3: Windows Shell command template evaluator (handles bare system commands and
    // unquoted %ProgramFiles% paths whose target binary may not currently exist on disk).
    if (!parsed && !IsRemoteUncPath(expanded)) {
        ScopedFallbackComApartment com_guard;

        PWSTR app = nullptr;
        PWSTR cmdline = nullptr;
        PWSTR params = nullptr;
        struct CoTaskMemGuard {
            PWSTR& a;
            PWSTR& c;
            PWSTR& p;
            ~CoTaskMemGuard() noexcept {
                if (a != nullptr) ::CoTaskMemFree(a);
                if (c != nullptr) ::CoTaskMemFree(c);
                if (p != nullptr) ::CoTaskMemFree(p);
            }
        } mem_guard{app, cmdline, params};

        const HRESULT hr =
            ::SHEvaluateSystemCommandTemplate(expanded.c_str(), &app, &cmdline, &params);
        if (SUCCEEDED(hr) && app != nullptr && app[0] != L'\0') {
            const std::wstring_view app_sv = TrimWideWhitespace(app);
            const std::wstring app_leaf = ExtractFilenameSegment(app_sv);
            const size_t dot_pos = app_leaf.find_last_of(L'.');
            const bool app_has_ext =
                (dot_pos != std::wstring::npos && dot_pos > 0u && dot_pos + 1u < app_leaf.size());

            // Guard against SHEvaluateSystemCommandTemplate returning an extensionless file or
            // a truncated hijack binary inside an existing unquoted directory with spaces.
            bool accept_sheval = !app_sv.empty();
            if (accept_sheval && !app_has_ext &&
                (app_sv.find(L'\\') != std::wstring_view::npos ||
                 app_sv.find(L'/') != std::wstring_view::npos)) {
                accept_sheval = false;
            }
            if (accept_sheval && StartsWithIgnoreCaseWide(expanded, app_sv) &&
                app_sv.size() < expanded.size() &&
                IsTruncatedInsideExistingDirectory(expanded, app_sv.size())) {
                accept_sheval = false;
            }
            // Also guard against e.g. app="D:\My.exe" when expanded="D:\My Apps\Missing.exe"
            if (accept_sheval && app_has_ext && EndsWithIgnoreCaseWide(app_sv, L".exe")) {
                const std::wstring_view stem_prefix = app_sv.substr(0u, app_sv.size() - 4u);
                if (!stem_prefix.empty() &&
                    StartsWithIgnoreCaseWide(expanded, stem_prefix) &&
                    stem_prefix.size() < expanded.size() &&
                    (expanded[stem_prefix.size()] == L' ' || expanded[stem_prefix.size()] == L'\t') &&
                    IsTruncatedInsideExistingDirectory(expanded, stem_prefix.size())) {
                    accept_sheval = false;
                }
            }

            if (accept_sheval) {
                result.executable = std::wstring(app_sv);
                if (params != nullptr && params[0] != L'\0') {
                    result.arguments = std::wstring(TrimWideWhitespace(params));
                }
                parsed = !result.executable.empty();
            }
        }
    }

    // Tier 3.5: Unquoted path structure fallback for missing/uninstalled local binaries or remote UNC paths.
    // Scans right-to-left for the longest plausible file path ending in a known executable extension
    // (so e.g. uninstalled `D:\Program Files (x86)\Vendor\Missing.exe --bg` resolves to `...\Missing.exe`
    // and never splits at `D:\Program`).
    if (!parsed) {
        constexpr std::array<std::wstring_view, 6> kKnownExecSuffixes{{
            L".exe",
            L".com",
            L".cmd",
            L".bat",
            L".scr",
            L".msc",
        }};
        for (size_t i = expanded.size(); i >= 1u; --i) {
            const bool at_end = (i == expanded.size());
            const bool is_ws = !at_end && (expanded[i] == L' ' || expanded[i] == L'\t');
            if (!at_end && !is_ws) {
                continue;
            }
            const bool prev_ws = (expanded[i - 1u] == L' ' || expanded[i - 1u] == L'\t');
            if (!at_end && prev_ws) {
                continue;
            }

            const std::wstring_view candidate_sv =
                TrimWideWhitespace(std::wstring_view(expanded).substr(0u, i));
            const bool valid_path_shape =
                IsRemoteUncPath(candidate_sv)
                    ? (candidate_sv.find(L':') == std::wstring_view::npos)
                    : IsPlausibleWindowsFilePathCandidate(candidate_sv);
            if (!valid_path_shape) {
                continue;
            }

            bool has_exec_suffix = false;
            for (std::wstring_view ext : kKnownExecSuffixes) {
                if (EndsWithIgnoreCaseWide(candidate_sv, ext)) {
                    has_exec_suffix = true;
                    break;
                }
            }
            if (!has_exec_suffix) {
                continue;
            }

            if (!at_end && !IsRemoteUncPath(candidate_sv) &&
                IsTruncatedInsideExistingDirectory(expanded, i)) {
                continue;
            }

            result.executable = std::wstring(candidate_sv);
            result.arguments = at_end
                                   ? std::wstring{}
                                   : std::wstring(TrimWideWhitespace(
                                         std::wstring_view(expanded).substr(i)));
            parsed = true;
            break;
        }
    }

    // Tier 4: Bare command / fallback split on first whitespace
    if (!parsed) {
        size_t split_pos = 0;
        while (split_pos < expanded.size() &&
               expanded[split_pos] != L' ' && expanded[split_pos] != L'\t') {
            ++split_pos;
        }

        const std::wstring_view first_tok =
            TrimWideWhitespace(std::wstring_view(expanded).substr(0u, split_pos));
        const bool has_path_sep =
            (first_tok.find(L'\\') != std::wstring_view::npos) ||
            (first_tok.find(L'/') != std::wstring_view::npos);

        if (has_path_sep && !IsRemoteUncPath(first_tok)) {
            const std::wstring leaf = ExtractFilenameSegment(first_tok);
            const size_t dot_pos = leaf.find_last_of(L'.');
            const bool leaf_has_ext =
                (dot_pos != std::wstring::npos && dot_pos > 0u && dot_pos + 1u < leaf.size());

            // Never return a truncated prefix inside an existing directory with spaces, and never
            // treat an existing extensionless ordinary file (e.g. C:\Program or C:\Users\Alice) as executable.
            if (IsTruncatedInsideExistingDirectory(expanded, split_pos) ||
                (!leaf_has_ext && IsExistingNonDirectoryFile(std::wstring(first_tok)))) {
                return ParsedCommandLine{};
            }
        }

        result.executable = std::wstring(first_tok);
        if (split_pos < expanded.size()) {
            result.arguments = std::wstring(
                TrimWideWhitespace(std::wstring_view(expanded).substr(split_pos)));
        }
    }

    if (result.executable.empty()) {
        result.arguments.clear();
        return result;
    }

    // Resolve bare executable names (e.g. "rundll32.exe", "cmd", "notepad.exe") to full paths
    if (result.executable.find(L':') == std::wstring::npos &&
        result.executable.find(L'\\') == std::wstring::npos &&
        result.executable.find(L'/') == std::wstring::npos) {
        if (std::wstring resolved = TryResolveBareExecutable(result.executable);
            !resolved.empty()) {
            result.executable = std::move(resolved);
        }
    }

    result.working_dir = ResolveExecutableWorkingDirectory(result.executable);
    return result;
}

} // namespace liteshell::os
