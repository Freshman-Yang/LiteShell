#include <windows.h>
#include <sddl.h>
#include <shellapi.h>

#include "common/UpdateSignatureVerifier.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#ifndef LITESHELL_VERSION_STR
#define LITESHELL_VERSION_STR "1.0.0"
#endif

namespace {

enum class UiLang : uint8_t {
    En = 0,
    ZhCN = 1,
    ZhTW = 2,
};

// Structured exit codes for --hot-update / --hot-update-elevated (consumed by UpdateService)
constexpr int kExitOk = 0;
constexpr int kExitUacCancelled = 2;
constexpr int kExitVerifyFailed = 3;
constexpr int kExitPackageMissing = 4;
constexpr int kExitExtractFailed = 5;
constexpr int kExitDeployFailed = 6;

UiLang DetectUiLang() noexcept {
    const LANGID lang_id = ::GetUserDefaultUILanguage();
    if (PRIMARYLANGID(lang_id) == LANG_CHINESE) {
        const WORD sub = SUBLANGID(lang_id);
        if (sub == SUBLANG_CHINESE_TRADITIONAL ||
            sub == SUBLANG_CHINESE_HONGKONG ||
            sub == SUBLANG_CHINESE_MACAU) {
            return UiLang::ZhTW;
        }
        return UiLang::ZhCN;
    }
    return UiLang::En;
}

void WriteConsoleLine(HANDLE hOut, std::wstring_view text) noexcept {
    if (hOut == nullptr || hOut == INVALID_HANDLE_VALUE) {
        return;
    }
    std::wstring line(text);
    line += L"\r\n";

    DWORD mode = 0;
    if (::GetConsoleMode(hOut, &mode) != FALSE) {
        DWORD written = 0;
        ::WriteConsoleW(hOut, line.c_str(), static_cast<DWORD>(line.size()), &written, nullptr);
        return;
    }

    const int utf8_len = ::WideCharToMultiByte(
        CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len > 0) {
        std::string utf8(static_cast<size_t>(utf8_len), '\0');
        ::WideCharToMultiByte(
            CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), utf8.data(), utf8_len, nullptr, nullptr);
        DWORD written = 0;
        ::WriteFile(hOut, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

std::wstring GetCurrentExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2, L'\0');
    }
}

std::wstring GetParentDirectory(std::wstring_view path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring_view::npos) {
        return {};
    }
    return std::wstring(path.substr(0, pos));
}

bool FileExistsNoReparse(const std::wstring& path) noexcept {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
}

bool DirExistsNoReparse(const std::wstring& path) noexcept {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
           (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

std::wstring QuoteWindowsArg(std::wstring_view arg) {
    const bool needs_quotes =
        arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        return std::wstring(arg);
    }

    std::wstring out;
    out.reserve(arg.size() + 4);
    out.push_back(L'"');

    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }

    out.push_back(L'"');
    return out;
}

std::wstring ResolveSystem32Dir() {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    return (len > 0 && len < std::size(sys_dir))
        ? std::wstring(sys_dir, len)
        : std::wstring(L"C:\\Windows\\System32");
}

std::wstring ResolveNativePowerShellPath() {
    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::wstring root = (len > 0 && len < std::size(win_dir)) ? std::wstring(win_dir, len) : L"C:\\Windows";

    const std::wstring sysnative = root + L"\\Sysnative\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (FileExistsNoReparse(sysnative)) {
        return sysnative;
    }
    const std::wstring system32 = root + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (FileExistsNoReparse(system32)) {
        return system32;
    }
    return {};
}

bool IsUncOrDevicePath(std::wstring_view path) noexcept {
    if (path.size() >= 2 &&
        (path[0] == L'\\' || path[0] == L'/') &&
        (path[1] == L'\\' || path[1] == L'/')) {
        return true;
    }
    return false;
}

void EnsureInteractiveShellRunning(const std::wstring& deploy_dir, const std::wstring& sys_dir) noexcept {
    if (::FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr) {
        return;
    }

    auto launch_detached = [](const std::wstring& exe_path, const std::wstring& work_dir, PROCESS_INFORMATION& pi) noexcept -> bool {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_SHOWNORMAL;

        std::wstring cmd = QuoteWindowsArg(exe_path);
        std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
        mutable_cmd.push_back(L'\0');

        BOOL ok = ::CreateProcessW(
            exe_path.c_str(),
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_DEFAULT_ERROR_MODE | CREATE_BREAKAWAY_FROM_JOB,
            nullptr,
            work_dir.empty() ? nullptr : work_dir.c_str(),
            &si,
            &pi);
        if (ok == FALSE && ::GetLastError() == ERROR_ACCESS_DENIED) {
            ok = ::CreateProcessW(
                exe_path.c_str(),
                mutable_cmd.data(),
                nullptr,
                nullptr,
                FALSE,
                CREATE_DEFAULT_ERROR_MODE,
                nullptr,
                work_dir.empty() ? nullptr : work_dir.c_str(),
                &si,
                &pi);
        }
        return ok != FALSE;
    };

    const std::wstring watchdog_exe = deploy_dir + L"\\LiteShell.Watchdog.exe";
    if (FileExistsNoReparse(watchdog_exe)) {
        PROCESS_INFORMATION pi{};
        if (launch_detached(watchdog_exe, sys_dir, pi)) {
            ::CloseHandle(pi.hThread);
            const DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, 1500);
            ::CloseHandle(pi.hProcess);
            if (wait_rc == WAIT_TIMEOUT || ::FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr) {
                return;
            }
        }
    }

    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::wstring root = (len > 0 && len < std::size(win_dir)) ? std::wstring(win_dir, len) : L"C:\\Windows";
    const std::wstring explorer_exe = root + L"\\explorer.exe";
    if (FileExistsNoReparse(explorer_exe)) {
        PROCESS_INFORMATION pi{};
        if (launch_detached(explorer_exe, root, pi)) {
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
    }
}

bool IsCurrentProcessAdministrator() noexcept {
    SID_IDENTIFIER_AUTHORITY nt_authority = SECURITY_NT_AUTHORITY;
    PSID admin_group = nullptr;
    if (::AllocateAndInitializeSid(
            &nt_authority,
            2,
            SECURITY_BUILTIN_DOMAIN_RID,
            DOMAIN_ALIAS_RID_ADMINS,
            0, 0, 0, 0, 0, 0,
            &admin_group) == FALSE ||
        admin_group == nullptr) {
        return false;
    }

    BOOL is_member = FALSE;
    const BOOL ok = ::CheckTokenMembership(nullptr, admin_group, &is_member);
    ::FreeSid(admin_group);
    return ok != FALSE && is_member != FALSE;
}

bool CreateAdminOnlyDirectory(const std::wstring& dir_path) noexcept {
    // Explicit protected DACL: SYSTEM + BUILTIN\Administrators Full Control only (no Users access).
    constexpr wchar_t kAdminOnlySddl[] = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kAdminOnlySddl, SDDL_REVISION_1, &sd, nullptr) == FALSE ||
        sd == nullptr) {
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;

    const BOOL created = ::CreateDirectoryW(dir_path.c_str(), &sa);
    ::LocalFree(sd);
    return created != FALSE && DirExistsNoReparse(dir_path);
}

bool SafeCopyFileFromUntrustedDir(
    const std::wstring& src_path,
    const std::wstring& dst_path,
    uint64_t max_bytes) {
    HANDLE hSrc = INVALID_HANDLE_VALUE;
    uint64_t src_size = 0;
    if (!liteshell::update_security::SafeOpenRegularFileNoReparse(
            src_path.c_str(), max_bytes, hSrc, src_size)) {
        return false;
    }

    HANDLE hDst = ::CreateFileW(
        dst_path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hDst == INVALID_HANDLE_VALUE) {
        ::CloseHandle(hSrc);
        return false;
    }

    std::vector<uint8_t> buf(64 * 1024);
    uint64_t total_copied = 0;
    bool ok = true;
    for (;;) {
        DWORD bytes_read = 0;
        if (::ReadFile(hSrc, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) == FALSE) {
            ok = false;
            break;
        }
        if (bytes_read == 0) {
            break;
        }
        total_copied += bytes_read;
        if (total_copied > max_bytes) {
            ok = false;
            break;
        }
        DWORD bytes_written = 0;
        if (::WriteFile(hDst, buf.data(), bytes_read, &bytes_written, nullptr) == FALSE ||
            bytes_written != bytes_read) {
            ok = false;
            break;
        }
    }

    if (ok && total_copied != src_size) {
        ok = false;
    }

    ::CloseHandle(hDst);
    ::CloseHandle(hSrc);

    if (!ok) {
        ::DeleteFileW(dst_path.c_str());
    }
    return ok;
}

bool RunHiddenProcessAndWait(
    const std::wstring& app_path,
    const std::wstring& cmd_line,
    const std::wstring& working_dir,
    DWORD timeout_ms,
    DWORD& out_exit_code) {
    out_exit_code = 1;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back(L'\0');

    const BOOL created = ::CreateProcessW(
        app_path.c_str(),
        mutable_cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        working_dir.c_str(),
        &si,
        &pi);
    if (created == FALSE) {
        return false;
    }

    const DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, timeout_ms);
    bool ok = false;
    if (wait_rc == WAIT_OBJECT_0) {
        ok = (::GetExitCodeProcess(pi.hProcess, &out_exit_code) != FALSE);
    } else {
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 3000);
    }

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return ok;
}

bool FindExtractedDeployAndPayload(
    const std::filesystem::path& extract_root,
    std::filesystem::path& out_deploy_ps1,
    std::filesystem::path& out_payload_dir) {
    auto check_candidate = [&](const std::filesystem::path& root) -> bool {
        if (!DirExistsNoReparse(root.wstring())) {
            return false;
        }
        const auto deploy_ps1 = root / L"Deploy.ps1";
        const auto payload_dir = root / L"payload";
        const auto host_exe = payload_dir / L"LiteShell.Host.exe";
        const auto watchdog_exe = payload_dir / L"LiteShell.Watchdog.exe";
        const auto worker_exe = payload_dir / L"LiteShell.Worker.exe";
        const auto uiaccess_exe = payload_dir / L"LiteShell.UIAccess.exe";
        if (FileExistsNoReparse(deploy_ps1.wstring()) &&
            DirExistsNoReparse(payload_dir.wstring()) &&
            FileExistsNoReparse(host_exe.wstring()) &&
            FileExistsNoReparse(watchdog_exe.wstring()) &&
            FileExistsNoReparse(worker_exe.wstring()) &&
            FileExistsNoReparse(uiaccess_exe.wstring())) {
            out_deploy_ps1 = deploy_ps1;
            out_payload_dir = payload_dir;
            return true;
        }
        return false;
    };

    if (check_candidate(extract_root)) {
        return true;
    }

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(extract_root, ec)) {
        if (!ec && entry.is_directory(ec) && check_candidate(entry.path())) {
            return true;
        }
    }
    return false;
}

struct ScopedDirectoryCleanup {
    std::filesystem::path path;
    ~ScopedDirectoryCleanup() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

// High-IL isolated hot-update stage:
// 1. Creates Admins/SYSTEM-only .update_stage_<pid> under installed deploy_dir;
// 2. Copies .zip, SHA256SUMS.txt, SHA256SUMS.txt.sig read-only (no reparse points, size-capped)
//    out of untrusted update_dir (NEVER writes or deletes inside update_dir);
// 3. Verifies pinned RSA-3072 PSS signature, anti-rollback SemVer (> current), native arch, and ZIP SHA-256
//    strictly on the isolated copies;
// 4. Extracts ZIP inside the admin-only staging directory and hands off machine staging/signing to the
//    newly extracted Deploy.ps1 -ElevatedStageOnly.
int RunHotUpdateElevatedCore(
    const std::wstring& deploy_dir,
    const std::wstring& update_dir,
    DWORD target_session_id) {
    using namespace liteshell::update_security;

    if (!IsCurrentProcessAdministrator()) {
        return kExitDeployFailed;
    }
    if (deploy_dir.empty() || !DirExistsNoReparse(deploy_dir) ||
        !FileExistsNoReparse(deploy_dir + L"\\LiteShell.Host.exe")) {
        return kExitDeployFailed;
    }
    if (update_dir.empty() || IsUncOrDevicePath(update_dir) || !DirExistsNoReparse(update_dir)) {
        return kExitPackageMissing;
    }

    std::wstring clean_update_dir = update_dir;
    while (!clean_update_dir.empty() &&
           (clean_update_dir.back() == L'\\' || clean_update_dir.back() == L'/')) {
        clean_update_dir.pop_back();
    }
    if (clean_update_dir.empty()) {
        return kExitPackageMissing;
    }

    const std::wstring stage_dir =
        deploy_dir + L"\\.update_stage_" + std::to_wstring(::GetCurrentProcessId()) +
        L"_" + std::to_wstring(::GetTickCount64());
    if (!CreateAdminOnlyDirectory(stage_dir)) {
        return kExitDeployFailed;
    }
    ScopedDirectoryCleanup stage_cleanup{std::filesystem::path(stage_dir)};

    const std::wstring asset_name_w(GetNativeTargetAssetFileNameW());
    const std::wstring src_manifest = clean_update_dir + L"\\" + kManifestFileNameW;
    const std::wstring src_sig = clean_update_dir + L"\\" + kSignatureFileNameW;
    const std::wstring src_zip = clean_update_dir + L"\\" + asset_name_w;

    if (!FileExistsNoReparse(src_manifest) ||
        !FileExistsNoReparse(src_sig) ||
        !FileExistsNoReparse(src_zip)) {
        return kExitPackageMissing;
    }

    const std::wstring dst_manifest = stage_dir + L"\\" + kManifestFileNameW;
    const std::wstring dst_sig = stage_dir + L"\\" + kSignatureFileNameW;
    const std::wstring dst_zip = stage_dir + L"\\" + asset_name_w;

    if (!SafeCopyFileFromUntrustedDir(src_manifest, dst_manifest, kMaxManifestBytes) ||
        !SafeCopyFileFromUntrustedDir(src_sig, dst_sig, kMaxSignatureBytes) ||
        !SafeCopyFileFromUntrustedDir(src_zip, dst_zip, kMaxUpdateZipBytes)) {
        return kExitPackageMissing;
    }

    // Authoritative offline verification strictly on isolated Admin-only copies
    std::string verified_version;
    std::string verified_sha256;
    if (!VerifyUpdatePackageDirectory(
            stage_dir,
            LITESHELL_VERSION_STR,
            {},
            verified_version,
            verified_sha256)) {
        return kExitVerifyFailed;
    }

    // Extract verified ZIP inside Admin-only staging folder
    const std::wstring extracted_dir = stage_dir + L"\\extracted";
    if (!CreateAdminOnlyDirectory(extracted_dir)) {
        return kExitExtractFailed;
    }

    const std::wstring sys_dir = ResolveSystem32Dir();
    const std::wstring tar_exe = sys_dir + L"\\tar.exe";
    if (!FileExistsNoReparse(tar_exe)) {
        return kExitExtractFailed;
    }

    std::wstring tar_cmd = QuoteWindowsArg(tar_exe);
    tar_cmd += L" -xf ";
    tar_cmd += QuoteWindowsArg(asset_name_w);
    tar_cmd += L" -C \"extracted\"";

    DWORD tar_exit = 1;
    if (!RunHiddenProcessAndWait(tar_exe, tar_cmd, stage_dir, 60000, tar_exit) || tar_exit != 0) {
        return kExitExtractFailed;
    }

    std::filesystem::path new_deploy_ps1;
    std::filesystem::path new_payload_dir;
    if (!FindExtractedDeployAndPayload(
            std::filesystem::path(extracted_dir), new_deploy_ps1, new_payload_dir)) {
        return kExitExtractFailed;
    }

    // Hand off machine-level staging/signing to the verified new Deploy.ps1
    const std::wstring ps_exe = ResolveNativePowerShellPath();
    if (ps_exe.empty()) {
        return kExitDeployFailed;
    }
    std::wstring ps_cmd = QuoteWindowsArg(ps_exe);
    ps_cmd += L" -NoProfile -ExecutionPolicy Bypass -File ";
    ps_cmd += QuoteWindowsArg(new_deploy_ps1.wstring());
    ps_cmd += L" -ElevatedStageOnly -PayloadDir ";
    ps_cmd += QuoteWindowsArg(new_payload_dir.wstring());
    ps_cmd += L" -DeployDir ";
    ps_cmd += QuoteWindowsArg(deploy_dir);
    ps_cmd += L" -TargetSessionId ";
    ps_cmd += std::to_wstring(target_session_id);
    ps_cmd += L" -Yes";

    DWORD ps_exit = 1;
    if (!RunHiddenProcessAndWait(ps_exe, ps_cmd, sys_dir, 300000, ps_exit) || ps_exit != 0) {
        return kExitDeployFailed;
    }

    return kExitOk;
}

int RunHotUpdateElevated(const std::wstring& exe_path, int argc, wchar_t* argv[]) {
    if (argc < 3 || argv[2] == nullptr) {
        return kExitPackageMissing;
    }

    const std::wstring update_dir = argv[2];
    DWORD target_session_id = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &target_session_id);

    for (int i = 3; i < argc; ++i) {
        if (argv[i] != nullptr && std::wstring_view(argv[i]) == L"--session" && i + 1 < argc && argv[i + 1] != nullptr) {
            try {
                target_session_id = static_cast<DWORD>(std::stoul(argv[i + 1]));
            } catch (...) {
                return kExitDeployFailed;
            }
            ++i;
        } else {
            return kExitDeployFailed;
        }
    }

    const std::wstring deploy_dir = GetParentDirectory(exe_path);
    return RunHotUpdateElevatedCore(deploy_dir, update_dir, target_session_id);
}

// Medium-IL hot-update orchestrator:
// 1. Pre-verifies signature/version/hash before prompting UAC (UX fast-fail; authoritative check runs after UAC);
// 2. Requests single UAC elevation via ShellExecuteExW("runas") to run --hot-update-elevated;
// 3. Back in Medium IL, invokes installed Deploy.ps1 -PostStageOnly for HKCU registration,
//    Medium-IL Watchdog relaunch, sustained liveness verification, and automatic Explorer rollback.
int RunHotUpdateParent(const std::wstring& exe_path, int argc, wchar_t* argv[]) {
    using namespace liteshell::update_security;

    if (argc != 3 || argv[2] == nullptr) {
        return kExitPackageMissing;
    }

    const std::wstring deploy_dir = GetParentDirectory(exe_path);
    const std::wstring update_dir = argv[2];

    if (deploy_dir.empty() || !DirExistsNoReparse(deploy_dir) ||
        !FileExistsNoReparse(deploy_dir + L"\\LiteShell.Host.exe") ||
        !FileExistsNoReparse(deploy_dir + L"\\LiteShell.Watchdog.exe")) {
        return kExitDeployFailed;
    }

    if (update_dir.empty() || IsUncOrDevicePath(update_dir) || !DirExistsNoReparse(update_dir)) {
        return kExitPackageMissing;
    }

    std::wstring clean_update_dir = update_dir;
    while (!clean_update_dir.empty() &&
           (clean_update_dir.back() == L'\\' || clean_update_dir.back() == L'/')) {
        clean_update_dir.pop_back();
    }
    const std::wstring asset_name_w(GetNativeTargetAssetFileNameW());
    if (!FileExistsNoReparse(clean_update_dir + L"\\" + kManifestFileNameW) ||
        !FileExistsNoReparse(clean_update_dir + L"\\" + kSignatureFileNameW) ||
        !FileExistsNoReparse(clean_update_dir + L"\\" + asset_name_w)) {
        return kExitPackageMissing;
    }

    // Fast pre-check before showing a UAC prompt (authoritative check runs inside Admin-only staging)
    std::string pre_ver;
    std::string pre_sha;
    if (!VerifyUpdatePackageDirectory(
            clean_update_dir,
            LITESHELL_VERSION_STR,
            {},
            pre_ver,
            pre_sha)) {
        return kExitVerifyFailed;
    }

    DWORD session_id = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id);
    const std::wstring sys_dir = ResolveSystem32Dir();

    if (IsCurrentProcessAdministrator()) {
        const int rc = RunHotUpdateElevatedCore(deploy_dir, clean_update_dir, session_id);
        if (rc != kExitOk) {
            EnsureInteractiveShellRunning(deploy_dir, sys_dir);
            return rc;
        }
    } else {
        std::wstring elev_params = L"--hot-update-elevated ";
        elev_params += QuoteWindowsArg(clean_update_dir);
        elev_params += L" --session ";
        elev_params += std::to_wstring(session_id);

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        sei.lpVerb = L"runas";
        sei.lpFile = exe_path.c_str();
        sei.lpParameters = elev_params.c_str();
        sei.lpDirectory = sys_dir.c_str();
        sei.nShow = SW_HIDE;

        if (::ShellExecuteExW(&sei) == FALSE) {
            const DWORD err = ::GetLastError();
            return (err == ERROR_CANCELLED) ? kExitUacCancelled : kExitDeployFailed;
        }
        if (sei.hProcess == nullptr) {
            return kExitDeployFailed;
        }

        ::WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD elev_exit = static_cast<DWORD>(kExitDeployFailed);
        (void)::GetExitCodeProcess(sei.hProcess, &elev_exit);
        ::CloseHandle(sei.hProcess);

        if (elev_exit != kExitOk) {
            if (elev_exit != static_cast<DWORD>(kExitUacCancelled)) {
                EnsureInteractiveShellRunning(deploy_dir, sys_dir);
            }
            return static_cast<int>(elev_exit);
        }
    }

    // Post-stage activation in Medium IL interactive user context
    const std::wstring installed_deploy_ps1 = deploy_dir + L"\\Deploy.ps1";
    const std::wstring ps_exe = ResolveNativePowerShellPath();
    if (!FileExistsNoReparse(installed_deploy_ps1) || ps_exe.empty()) {
        EnsureInteractiveShellRunning(deploy_dir, sys_dir);
        return kExitDeployFailed;
    }

    std::wstring post_cmd = QuoteWindowsArg(ps_exe);
    post_cmd += L" -NoProfile -ExecutionPolicy Bypass -File ";
    post_cmd += QuoteWindowsArg(installed_deploy_ps1);
    post_cmd += L" -PostStageOnly -DeployDir ";
    post_cmd += QuoteWindowsArg(deploy_dir);
    post_cmd += L" -TargetSessionId ";
    post_cmd += std::to_wstring(session_id);
    post_cmd += L" -Yes";

    DWORD post_exit = 1;
    if (!RunHiddenProcessAndWait(ps_exe, post_cmd, sys_dir, 120000, post_exit) || post_exit != 0) {
        EnsureInteractiveShellRunning(deploy_dir, sys_dir);
        return kExitDeployFailed;
    }

    return kExitOk;
}

bool IsDedicatedConsoleWindow() noexcept {
    HWND console_wnd = ::GetConsoleWindow();
    if (console_wnd == nullptr || ::IsWindowVisible(console_wnd) == FALSE) {
        return false;
    }
    DWORD pids[4]{};
    const DWORD count = ::GetConsoleProcessList(pids, static_cast<DWORD>(std::size(pids)));
    return count > 0 && count <= 1;
}

void WaitForAnyKeyIfDedicatedConsole(UiLang lang, HANDLE hOut) noexcept {
    if (!IsDedicatedConsoleWindow()) {
        return;
    }

    HANDLE hIn = ::GetStdHandle(STD_INPUT_HANDLE);
    DWORD in_mode = 0;
    if (hIn == nullptr || hIn == INVALID_HANDLE_VALUE || ::GetConsoleMode(hIn, &in_mode) == FALSE) {
        return;
    }

    WriteConsoleLine(hOut, L"");
    const wchar_t* prompt =
        (lang == UiLang::ZhCN)
            ? L"按任意键关闭此窗口..."
        : (lang == UiLang::ZhTW)
            ? L"按任意鍵關閉此視窗..."
            : L"Press any key to close this window...";
    WriteConsoleLine(hOut, prompt);

    ::FlushConsoleInputBuffer(hIn);
    INPUT_RECORD rec{};
    DWORD read = 0;
    while (::ReadConsoleInputW(hIn, &rec, 1, &read) != FALSE) {
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown != FALSE) {
            const WORD vk = rec.Event.KeyEvent.wVirtualKeyCode;
            if (vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU &&
                vk != VK_LWIN && vk != VK_RWIN && vk != VK_CAPITAL) {
                break;
            }
        }
    }
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    const std::wstring exe_path = GetCurrentExecutablePath();
    const std::wstring exe_dir = GetParentDirectory(exe_path);

    // Dedicated hardened hot-update modes (never fall through to interactive script passthrough
    // and never block on WaitForAnyKeyIfDedicatedConsole).
    if (argc >= 2 && argv[1] != nullptr) {
        const std::wstring_view mode(argv[1]);
        if (mode == L"--hot-update-elevated") {
            return RunHotUpdateElevated(exe_path, argc, argv);
        }
        if (mode == L"--hot-update") {
            return RunHotUpdateParent(exe_path, argc, argv);
        }
    }

    ::SetConsoleTitleW(L"LiteShell Setup");

    const UiLang ui_lang = DetectUiLang();
    HANDLE hOut = ::GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE hErr = ::GetStdHandle(STD_ERROR_HANDLE);

    if (exe_dir.empty()) {
        WriteConsoleLine(hErr, L"[LiteShell Setup] Failed to resolve launcher directory.");
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    // Security guard: when located in an installed directory (co-located LiteShell.Host.exe without
    // a release package payload\ folder), refuse arbitrary script/argument passthrough.
    const bool is_installed_dir =
        FileExistsNoReparse(exe_dir + L"\\LiteShell.Host.exe") &&
        !DirExistsNoReparse(exe_dir + L"\\payload");
    if (is_installed_dir) {
        const wchar_t* msg =
            (ui_lang == UiLang::ZhCN)
                ? L"[提示] LiteShell 已安装在此目录。请在「设置 -> LiteShell -> 检查更新」中进行在线更新，或解压新版发布包后运行安装程序。"
            : (ui_lang == UiLang::ZhTW)
                ? L"[提示] LiteShell 已安裝在此目錄。請在「設定 -> LiteShell -> 檢查更新」中進行線上更新，或解壓縮新版發佈包後執行安裝程式。"
                : L"[Info] LiteShell is already installed here. Use Settings -> LiteShell -> Check for updates, or extract a release archive to reinstall.";
        WriteConsoleLine(hOut, msg);
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    const std::wstring deploy_ps1 = exe_dir + L"\\Deploy.ps1";
    if (!FileExistsNoReparse(deploy_ps1) || !DirExistsNoReparse(exe_dir + L"\\payload")) {
        const wchar_t* missing_msg =
            (ui_lang == UiLang::ZhCN)
                ? L"[错误] 未在当前目录找到完整的发布文件（Deploy.ps1 与 payload 目录），请先完整解压发布压缩包后再运行 LiteShell.Setup.exe。"
            : (ui_lang == UiLang::ZhTW)
                ? L"[錯誤] 未在目前目錄找到完整的發佈檔案（Deploy.ps1 與 payload 目錄），請先完整解壓縮發佈壓縮檔後再執行 LiteShell.Setup.exe。"
                : L"[Error] Complete release files (Deploy.ps1 and payload folder) were not found next to LiteShell.Setup.exe. Please extract the full package archive first.";
        WriteConsoleLine(hErr, missing_msg);
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    const std::wstring ps_exe = ResolveNativePowerShellPath();
    if (ps_exe.empty()) {
        WriteConsoleLine(hErr, L"[LiteShell Setup] Windows PowerShell was not found in System32.");
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    std::wstring cmd_line;
    cmd_line += QuoteWindowsArg(ps_exe);
    cmd_line += L" -NoProfile -ExecutionPolicy Bypass -File ";
    cmd_line += QuoteWindowsArg(deploy_ps1);
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr) {
            cmd_line.push_back(L' ');
            cmd_line += QuoteWindowsArg(argv[i]);
        }
    }

    // Let child PowerShell handle Ctrl+C while the launcher waits for it to finish.
    ::SetConsoleCtrlHandler(nullptr, TRUE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
    mutable_cmd.push_back(L'\0');

    const BOOL created = ::CreateProcessW(
        ps_exe.c_str(),
        mutable_cmd.data(),
        nullptr,
        nullptr,
        TRUE,
        0,
        nullptr,
        exe_dir.c_str(),
        &si,
        &pi);

    if (created == FALSE) {
        const DWORD err = ::GetLastError();
        std::wstring msg =
            (ui_lang == UiLang::ZhCN)
                ? L"[错误] 启动 PowerShell 失败，错误码: "
            : (ui_lang == UiLang::ZhTW)
                ? L"[錯誤] 啟動 PowerShell 失敗，錯誤碼: "
                : L"[Error] Failed to start Windows PowerShell. Win32 error: ";
        msg += std::to_wstring(err);
        WriteConsoleLine(hErr, msg);
        WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
        return 1;
    }

    ::WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD exit_code = 0;
    if (::GetExitCodeProcess(pi.hProcess, &exit_code) == FALSE) {
        exit_code = 1;
    }

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    WaitForAnyKeyIfDedicatedConsole(ui_lang, hOut);
    return static_cast<int>(exit_code);
}
