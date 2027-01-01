#include "watchdog/ShellInstaller.h"
#include "common/Constants.h"
#include "common/ImeCompat.h"
#include "common/Types.h"
#include <algorithm>
#include <cwctype>
#include <objbase.h>
#include <sddl.h>
#include <shobjidl_core.h>
#include <tlhelp32.h>
#include <vector>

namespace liteshell::watchdog {

namespace {

constexpr wchar_t kWinlogonRegSubKey[] =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
constexpr wchar_t kWinlogonShellProgramsSubKey[] =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon\\ShellPrograms";
constexpr wchar_t kPoliciesSystemRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
constexpr wchar_t kClassesRegSubKey[] = L"Software\\Classes";
constexpr wchar_t kWinlogonShellValueName[] = L"Shell";
constexpr wchar_t kAutoRestartShellValueName[] = L"AutoRestartShell";
constexpr wchar_t kHandlesShellDesktopSwitchEventValueName[] = L"HandlesShellDesktopSwitchEvent";

constexpr wchar_t kDirectoryOpenCmdSubKey[] =
    L"Software\\Classes\\Directory\\shell\\open\\command";
constexpr wchar_t kDirectoryExploreCmdSubKey[] =
    L"Software\\Classes\\Directory\\shell\\explore\\command";
constexpr wchar_t kDirectoryShellSubKey[] =
    L"Software\\Classes\\Directory\\shell";
constexpr wchar_t kDriveOpenCmdSubKey[] =
    L"Software\\Classes\\Drive\\shell\\open\\command";
constexpr wchar_t kDriveExploreCmdSubKey[] =
    L"Software\\Classes\\Drive\\shell\\explore\\command";
constexpr wchar_t kDriveShellSubKey[] =
    L"Software\\Classes\\Drive\\shell";
constexpr wchar_t kCompressedFolderOpenCmdSubKey[] =
    L"Software\\Classes\\CompressedFolder\\shell\\open\\command";
constexpr wchar_t kCompressedFolderExploreCmdSubKey[] =
    L"Software\\Classes\\CompressedFolder\\shell\\explore\\command";
constexpr wchar_t kCompressedFolderShellSubKey[] =
    L"Software\\Classes\\CompressedFolder\\shell";
constexpr wchar_t kIsoFileMountCmdSubKey[] =
    L"Software\\Classes\\Windows.IsoFile\\shell\\mount\\command";
constexpr wchar_t kIsoFileOpenCmdSubKey[] =
    L"Software\\Classes\\Windows.IsoFile\\shell\\open\\command";
constexpr wchar_t kIsoFileShellSubKey[] =
    L"Software\\Classes\\Windows.IsoFile\\shell";
constexpr wchar_t kVhdFileMountCmdSubKey[] =
    L"Software\\Classes\\Windows.VhdFile\\shell\\mount\\command";
constexpr wchar_t kVhdFileOpenCmdSubKey[] =
    L"Software\\Classes\\Windows.VhdFile\\shell\\open\\command";
constexpr wchar_t kVhdFileShellSubKey[] =
    L"Software\\Classes\\Windows.VhdFile\\shell";
constexpr wchar_t kExplorerAppPathSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\explorer.exe";
constexpr wchar_t kManagedMarkerValueName[] = L"LiteShellManaged";

[[nodiscard]] std::wstring StripOuterQuotesAndWhitespace(std::wstring_view sv) {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    while (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        sv.remove_prefix(1);
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

void WriteManagedShellDefaultVerbAtRoot(
    HKEY user_root,
    const std::wstring& shell_sub_key,
    const wchar_t* default_verb = L"open") noexcept {
    if (user_root == nullptr || shell_sub_key.empty() ||
        default_verb == nullptr || default_verb[0] == L'\0') {
        return;
    }

    HKEY hshell = nullptr;
    DWORD disposition = 0;
    if (::RegCreateKeyExW(
            user_root,
            shell_sub_key.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hshell,
            &disposition) != ERROR_SUCCESS) {
        return;
    }

    DWORD shell_marker = 0;
    DWORD shell_marker_cb = sizeof(shell_marker);
    DWORD shell_marker_type = 0;
    const bool is_shell_managed =
        (::RegQueryValueExW(
             hshell,
             kManagedMarkerValueName,
             nullptr,
             &shell_marker_type,
             reinterpret_cast<LPBYTE>(&shell_marker),
             &shell_marker_cb) == ERROR_SUCCESS &&
         shell_marker_type == REG_DWORD &&
         shell_marker == 1u);

    wchar_t existing_def[MAX_PATH]{};
    DWORD def_cb = sizeof(existing_def) - sizeof(wchar_t);
    DWORD def_type = 0;
    const LSTATUS def_st = ::RegQueryValueExW(
        hshell,
        nullptr,
        nullptr,
        &def_type,
        reinterpret_cast<LPBYTE>(existing_def),
        &def_cb);

    bool can_set_default = is_shell_managed;
    if (!can_set_default) {
        if (def_st == ERROR_FILE_NOT_FOUND || (def_st == ERROR_SUCCESS && def_cb == 0)) {
            can_set_default = true;
        } else if (def_st == ERROR_SUCCESS && (def_type == REG_SZ || def_type == REG_EXPAND_SZ)) {
            existing_def[std::size(existing_def) - 1] = L'\0';
            if (existing_def[0] == L'\0' ||
                ::_wcsicmp(existing_def, L"none") == 0 ||
                ::_wcsicmp(existing_def, default_verb) == 0) {
                can_set_default = true;
            }
        }
    }

    if (can_set_default) {
        const DWORD verb_bytes = static_cast<DWORD>((::wcslen(default_verb) + 1) * sizeof(wchar_t));
        ::RegSetValueExW(
            hshell,
            nullptr,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(default_verb),
            verb_bytes);

        const DWORD marker = 1u;
        ::RegSetValueExW(
            hshell,
            kManagedMarkerValueName,
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&marker),
            sizeof(marker));
    }

    ::RegCloseKey(hshell);
}

bool WriteRegistryCommandKeyAtRoot(
    HKEY user_root,
    const std::wstring& sub_key,
    const std::wstring& shell_sub_key,
    const std::wstring& command_str,
    const wchar_t* verb_name = L"open",
    bool set_default_open_verb = true,
    bool programmatic_access_only = false,
    bool shadow_explorer_command_handler = false) noexcept {
    if (user_root == nullptr || sub_key.empty()) {
        return false;
    }

    HKEY hkey = nullptr;
    DWORD disposition = 0;
    if (::RegCreateKeyExW(
            user_root,
            sub_key.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE | KEY_QUERY_VALUE,
            nullptr,
            &hkey,
            &disposition) != ERROR_SUCCESS) {
        return false;
    }

    if (disposition == REG_OPENED_EXISTING_KEY) {
        DWORD existing_marker = 0;
        DWORD marker_cb = sizeof(existing_marker);
        const LSTATUS marker_st = ::RegQueryValueExW(
            hkey,
            kManagedMarkerValueName,
            nullptr,
            nullptr,
            reinterpret_cast<LPBYTE>(&existing_marker),
            &marker_cb);
        if (marker_st != ERROR_SUCCESS || existing_marker != 1) {
            wchar_t existing_cmd[MAX_PATH * 2]{};
            DWORD cmd_cb = sizeof(existing_cmd);
            DWORD cmd_type = 0;
            if (::RegQueryValueExW(
                    hkey,
                    nullptr,
                    nullptr,
                    &cmd_type,
                    reinterpret_cast<LPBYTE>(existing_cmd),
                    &cmd_cb) == ERROR_SUCCESS &&
                existing_cmd[0] != L'\0') {
                existing_cmd[std::size(existing_cmd) - 1] = L'\0';
                if (!ShellInstaller::IsLiteShellManagedShellValue(existing_cmd)) {
                    ::RegCloseKey(hkey);
                    return false;
                }
            }
            wchar_t existing_delegate[128]{};
            DWORD del_cb = sizeof(existing_delegate);
            DWORD del_type = 0;
            if (::RegQueryValueExW(
                    hkey,
                    L"DelegateExecute",
                    nullptr,
                    &del_type,
                    reinterpret_cast<LPBYTE>(existing_delegate),
                    &del_cb) == ERROR_SUCCESS &&
                (del_type == REG_SZ || del_type == REG_EXPAND_SZ) &&
                existing_delegate[0] != L'\0') {
                ::RegCloseKey(hkey);
                return false;
            }
        }
    }

    const DWORD bytes = static_cast<DWORD>((command_str.size() + 1) * sizeof(wchar_t));
    const LSTATUS status = ::RegSetValueExW(
        hkey,
        nullptr,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(command_str.c_str()),
        bytes);

    const DWORD marker = 1;
    ::RegSetValueExW(
        hkey,
        kManagedMarkerValueName,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&marker),
        sizeof(marker));

    // Shadow HKLM's DelegateExecute ({11dbb47c-a525-400b-9e80-a54615a090c0}) with an empty
    // REG_SZ in HKCU so HKCR merged view never falls through to Explorer's COM verb handler.
    constexpr wchar_t kEmptyDelegate[] = L"";
    ::RegSetValueExW(
        hkey,
        L"DelegateExecute",
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(kEmptyDelegate),
        sizeof(kEmptyDelegate));

    ::RegCloseKey(hkey);

    if (status == ERROR_SUCCESS && !shell_sub_key.empty()) {
        if ((programmatic_access_only || shadow_explorer_command_handler) &&
            verb_name != nullptr && verb_name[0] != L'\0') {
            const std::wstring verb_sub_key = shell_sub_key + L"\\" + verb_name;
            HKEY hverb = nullptr;
            if (::RegCreateKeyExW(
                    user_root,
                    verb_sub_key.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_SET_VALUE,
                    nullptr,
                    &hverb,
                    nullptr) == ERROR_SUCCESS) {
                constexpr wchar_t kEmptyVal[] = L"";
                if (programmatic_access_only) {
                    ::RegSetValueExW(
                        hverb,
                        L"ProgrammaticAccessOnly",
                        0,
                        REG_SZ,
                        reinterpret_cast<const BYTE*>(kEmptyVal),
                        sizeof(kEmptyVal));
                }
                if (shadow_explorer_command_handler) {
                    // Shadow HKLM's ExplorerCommandHandler ({9ab3b1c9-3225-4bb4-93b6-bfb3c0d93743})
                    // with an empty REG_SZ so HKCR merged view invokes LiteShell's command instead
                    // of Explorer's built-in mount COM handler.
                    ::RegSetValueExW(
                        hverb,
                        L"ExplorerCommandHandler",
                        0,
                        REG_SZ,
                        reinterpret_cast<const BYTE*>(kEmptyVal),
                        sizeof(kEmptyVal));
                }
                ::RegSetValueExW(
                    hverb,
                    kManagedMarkerValueName,
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&marker),
                    sizeof(marker));
                ::RegCloseKey(hverb);
            }
        }
        if (set_default_open_verb) {
            WriteManagedShellDefaultVerbAtRoot(
                user_root,
                shell_sub_key,
                (verb_name != nullptr && verb_name[0] != L'\0') ? verb_name : L"open");
        }
    }
    return status == ERROR_SUCCESS;
}

void RemoveManagedCommandTreeAtRoot(
    HKEY user_root,
    const std::wstring& cmd_sub_key,
    const std::wstring& shell_sub_key,
    const wchar_t* verb_name = L"open") noexcept {
    if (user_root == nullptr || cmd_sub_key.empty() || shell_sub_key.empty()) {
        return;
    }

    bool cmd_was_managed = false;
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(user_root, cmd_sub_key.c_str(), 0, KEY_QUERY_VALUE, &hkey) == ERROR_SUCCESS) {
        DWORD marker = 0;
        DWORD size = sizeof(marker);
        DWORD type = 0;
        const LSTATUS marker_status = ::RegQueryValueExW(
            hkey,
            kManagedMarkerValueName,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&marker),
            &size);
        ::RegCloseKey(hkey);

        if (marker_status == ERROR_SUCCESS && type == REG_DWORD && marker == 1u) {
            cmd_was_managed = true;
        }
    }

    if (cmd_was_managed) {
        ::RegDeleteTreeW(user_root, cmd_sub_key.c_str());
    }

    HKEY hshell = nullptr;
    if (::RegOpenKeyExW(
            user_root,
            shell_sub_key.c_str(),
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            &hshell) == ERROR_SUCCESS) {
        if (cmd_was_managed && verb_name != nullptr && verb_name[0] != L'\0') {
            const std::wstring verb_sub_key = shell_sub_key + L"\\" + verb_name;
            HKEY hverb = nullptr;
            bool verb_was_managed = false;
            if (::RegOpenKeyExW(user_root, verb_sub_key.c_str(), 0, KEY_QUERY_VALUE, &hverb) == ERROR_SUCCESS) {
                DWORD verb_marker = 0;
                DWORD verb_marker_cb = sizeof(verb_marker);
                DWORD verb_marker_type = 0;
                verb_was_managed =
                    (::RegQueryValueExW(
                         hverb,
                         kManagedMarkerValueName,
                         nullptr,
                         &verb_marker_type,
                         reinterpret_cast<LPBYTE>(&verb_marker),
                         &verb_marker_cb) == ERROR_SUCCESS &&
                     verb_marker_type == REG_DWORD &&
                     verb_marker == 1u);
                ::RegCloseKey(hverb);
            }
            if (verb_was_managed) {
                ::RegDeleteTreeW(user_root, verb_sub_key.c_str());
            } else {
                ::RegDeleteKeyW(hshell, verb_name);
            }
        }

        DWORD shell_marker = 0;
        DWORD shell_marker_cb = sizeof(shell_marker);
        DWORD shell_marker_type = 0;
        const bool shell_was_managed =
            (::RegQueryValueExW(
                 hshell,
                 kManagedMarkerValueName,
                 nullptr,
                 &shell_marker_type,
                 reinterpret_cast<LPBYTE>(&shell_marker),
                 &shell_marker_cb) == ERROR_SUCCESS &&
             shell_marker_type == REG_DWORD &&
             shell_marker == 1u);

        if (shell_was_managed) {
            ::RegDeleteValueW(hshell, nullptr);
            ::RegDeleteValueW(hshell, kManagedMarkerValueName);
        }

        bool delete_empty_shell_key = false;
        if (cmd_was_managed || shell_was_managed) {
            DWORD subkey_count = 0;
            DWORD value_count = 0;
            if (::RegQueryInfoKeyW(
                    hshell,
                    nullptr,
                    nullptr,
                    nullptr,
                    &subkey_count,
                    nullptr,
                    nullptr,
                    &value_count,
                    nullptr,
                    nullptr,
                    nullptr,
                    nullptr) == ERROR_SUCCESS &&
                subkey_count == 0 &&
                value_count == 0) {
                delete_empty_shell_key = true;
            }
        }

        ::RegCloseKey(hshell);

        if (delete_empty_shell_key) {
            ::RegDeleteKeyW(user_root, shell_sub_key.c_str());
        }
    }
}

bool WriteRegistryCommandKey(
    const wchar_t* sub_key,
    const wchar_t* shell_sub_key,
    const std::wstring& command_str,
    const wchar_t* verb_name = L"open",
    bool set_default_open_verb = true,
    bool programmatic_access_only = false,
    bool shadow_explorer_command_handler = false) noexcept {
    return sub_key != nullptr &&
           shell_sub_key != nullptr &&
           WriteRegistryCommandKeyAtRoot(
               HKEY_CURRENT_USER,
               sub_key,
               shell_sub_key,
               command_str,
               verb_name,
               set_default_open_verb,
               programmatic_access_only,
               shadow_explorer_command_handler);
}

void RemoveManagedCommandTree(
    const wchar_t* cmd_sub_key,
    const wchar_t* shell_sub_key,
    const wchar_t* verb_name = L"open") noexcept {
    if (cmd_sub_key != nullptr && shell_sub_key != nullptr) {
        RemoveManagedCommandTreeAtRoot(HKEY_CURRENT_USER, cmd_sub_key, shell_sub_key, verb_name);
    }
}

void WriteExplorerAppPathAtRoot(
    HKEY user_root,
    const std::filesystem::path& host_exe) noexcept {
    if (user_root == nullptr || host_exe.empty()) {
        return;
    }
    HKEY hkey = nullptr;
    DWORD disposition = 0;
    if (::RegCreateKeyExW(
            user_root,
            kExplorerAppPathSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE | KEY_QUERY_VALUE,
            nullptr,
            &hkey,
            &disposition) != ERROR_SUCCESS) {
        return;
    }

    if (disposition == REG_OPENED_EXISTING_KEY) {
        DWORD marker = 0;
        DWORD marker_cb = sizeof(marker);
        const LSTATUS marker_st = ::RegQueryValueExW(
            hkey,
            kManagedMarkerValueName,
            nullptr,
            nullptr,
            reinterpret_cast<LPBYTE>(&marker),
            &marker_cb);
        if (marker_st != ERROR_SUCCESS || marker != 1u) {
            wchar_t existing_exe[MAX_PATH * 2]{};
            DWORD exe_cb = sizeof(existing_exe);
            DWORD exe_type = 0;
            if (::RegQueryValueExW(
                    hkey,
                    nullptr,
                    nullptr,
                    &exe_type,
                    reinterpret_cast<LPBYTE>(existing_exe),
                    &exe_cb) == ERROR_SUCCESS &&
                existing_exe[0] != L'\0') {
                existing_exe[std::size(existing_exe) - 1] = L'\0';
                if (!ShellInstaller::IsLiteShellManagedShellValue(existing_exe)) {
                    ::RegCloseKey(hkey);
                    return;
                }
            }
        }
    }

    const std::wstring exe_str = host_exe.wstring();
    const std::wstring dir_str = host_exe.parent_path().wstring();
    (void)::RegSetValueExW(
        hkey,
        nullptr,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(exe_str.c_str()),
        static_cast<DWORD>((exe_str.size() + 1) * sizeof(wchar_t)));
    if (!dir_str.empty()) {
        (void)::RegSetValueExW(
            hkey,
            L"Path",
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(dir_str.c_str()),
            static_cast<DWORD>((dir_str.size() + 1) * sizeof(wchar_t)));
    }
    const DWORD marker = 1u;
    (void)::RegSetValueExW(
        hkey,
        kManagedMarkerValueName,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&marker),
        sizeof(marker));
    ::RegCloseKey(hkey);
}

void RemoveManagedExplorerAppPathAtRoot(HKEY user_root) noexcept {
    if (user_root == nullptr) {
        return;
    }
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(
            user_root,
            kExplorerAppPathSubKey,
            0,
            KEY_QUERY_VALUE,
            &hkey) != ERROR_SUCCESS) {
        return;
    }
    bool is_managed = false;
    DWORD marker = 0;
    DWORD marker_cb = sizeof(marker);
    DWORD marker_type = 0;
    if (::RegQueryValueExW(
            hkey,
            kManagedMarkerValueName,
            nullptr,
            &marker_type,
            reinterpret_cast<LPBYTE>(&marker),
            &marker_cb) == ERROR_SUCCESS &&
        marker_type == REG_DWORD &&
        marker == 1u) {
        is_managed = true;
    } else {
        wchar_t existing_exe[MAX_PATH * 2]{};
        DWORD exe_cb = sizeof(existing_exe);
        DWORD exe_type = 0;
        if (::RegQueryValueExW(
                hkey,
                nullptr,
                nullptr,
                &exe_type,
                reinterpret_cast<LPBYTE>(existing_exe),
                &exe_cb) == ERROR_SUCCESS &&
            (exe_type == REG_SZ || exe_type == REG_EXPAND_SZ) &&
            existing_exe[0] != L'\0') {
            existing_exe[std::size(existing_exe) - 1] = L'\0';
            if (ShellInstaller::IsLiteShellManagedShellValue(existing_exe)) {
                is_managed = true;
            }
        }
    }
    ::RegCloseKey(hkey);

    if (is_managed) {
        (void)::RegDeleteTreeW(user_root, kExplorerAppPathSubKey);
    }
}

} // namespace

std::vector<std::wstring> ShellInstaller::SplitCommandLineArgs(const wchar_t* cmd_line) {
    std::vector<std::wstring> args;
    if (!cmd_line) {
        return args;
    }

    const wchar_t* p = cmd_line;
    while (*p != L'\0') {
        while (*p == L' ' || *p == L'\t') {
            ++p;
        }
        if (*p == L'\0') {
            break;
        }

        std::wstring current;
        bool in_quotes = false;
        while (*p != L'\0') {
            if (!in_quotes && (*p == L' ' || *p == L'\t')) {
                break;
            }
            size_t backslashes = 0;
            while (*p == L'\\') {
                ++backslashes;
                ++p;
            }
            if (*p == L'"') {
                current.append(backslashes / 2, L'\\');
                if ((backslashes % 2) == 0) {
                    in_quotes = !in_quotes;
                } else {
                    current.push_back(L'"');
                }
                ++p;
            } else {
                current.append(backslashes, L'\\');
                if (*p != L'\0') {
                    current.push_back(*p++);
                }
            }
        }
        args.push_back(std::move(current));
    }
    return args;
}

std::wstring ShellInstaller::FormatWinlogonShellCommand(
    const std::filesystem::path& watchdog_exe_path) {
    const std::wstring clean = StripOuterQuotesAndWhitespace(watchdog_exe_path.wstring());
    if (clean.empty()) {
        return {};
    }
    return L"\"" + clean + L"\"";
}

std::wstring ShellInstaller::FormatDirectoryOpenVerbCommand(
    const std::filesystem::path& host_exe_path) {
    const std::wstring clean = StripOuterQuotesAndWhitespace(host_exe_path.wstring());
    if (clean.empty()) {
        return {};
    }
    return L"\"" + clean + L"\" \"%1\"";
}

bool ShellInstaller::IsLiteShellManagedShellValue(std::wstring_view reg_value) noexcept {
    if (reg_value.empty()) {
        return false;
    }
    std::wstring lower(reg_value);
    for (wchar_t& ch : lower) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    return lower.find(L"liteshell") != std::wstring::npos;
}

uint32_t ShellInstaller::ComputeLaunchRetryBackoffMs(uint32_t attempt_index) noexcept {
    static constexpr uint32_t kBackoffScheduleMs[] = {150u, 250u, 400u, 500u, 600u, 700u, 700u};
    constexpr size_t kCount = std::size(kBackoffScheduleMs);
    if (attempt_index >= kCount) {
        return kBackoffScheduleMs[kCount - 1];
    }
    return kBackoffScheduleMs[attempt_index];
}

uint32_t ShellInstaller::ComputeCrashRestartBackoffMs(size_t crash_count_in_window) noexcept {
    if (crash_count_in_window <= 1) {
        return 350u;
    }
    if (crash_count_in_window == 2) {
        return 650u;
    }
    return 800u;
}

uint32_t ShellInstaller::GetCurrentSessionId() noexcept {
    DWORD session_id = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) == FALSE) {
        return 0;
    }
    return static_cast<uint32_t>(session_id);
}

bool ShellInstaller::BuildSameUserSecurityDescriptor(
    PSECURITY_DESCRIPTOR* out_sd,
    bool include_medium_il_label) noexcept {
    if (out_sd == nullptr) {
        return false;
    }
    *out_sd = nullptr;

    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE ||
        token == nullptr) {
        return false;
    }

    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }

    std::vector<BYTE> user_buf(needed);
    auto* token_user = reinterpret_cast<TOKEN_USER*>(user_buf.data());
    if (::GetTokenInformation(token, TokenUser, token_user, needed, &needed) == FALSE) {
        ::CloseHandle(token);
        return false;
    }

    LPWSTR sid_str = nullptr;
    const BOOL sid_ok = ::ConvertSidToStringSidW(token_user->User.Sid, &sid_str);
    ::CloseHandle(token);
    if (sid_ok == FALSE || sid_str == nullptr) {
        return false;
    }

    // Protected DACL restricted strictly to SYSTEM, Built-in Admins, and Current User SID;
    // optional Mandatory Label SACL set to Medium IL (ME) with NO_WRITE_UP so same-user
    // Medium-IL processes can synchronize/connect when Host runs at Medium+UIAccess,
    // while Low/AppContainer sandboxes and other user accounts are rejected.
    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
    sddl += sid_str;
    sddl += L")";
    if (include_medium_il_label) {
        sddl += L"S:(ML;;NW;;;ME)";
    }
    ::LocalFree(sid_str);

    return ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
               sddl.c_str(),
               SDDL_REVISION_1,
               out_sd,
               nullptr) != FALSE;
}

std::filesystem::path ShellInstaller::GetCurrentExecutablePath() noexcept {
    std::wstring buffer(MAX_PATH, L'\0');
    while (true) {
        const DWORD len = ::GetModuleFileNameW(
            nullptr,
            buffer.data(),
            static_cast<DWORD>(buffer.size()));
        if (len == 0) {
            return {};
        }
        if (len < buffer.size() - 1) {
            buffer.resize(len);
            return std::filesystem::path(buffer);
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::filesystem::path ShellInstaller::GetCurrentExecutableDirectory() noexcept {
    return GetCurrentExecutablePath().parent_path();
}

std::filesystem::path ShellInstaller::GetCoLocatedHostExecutablePath() noexcept {
    const std::filesystem::path dir = GetCurrentExecutableDirectory();
    if (dir.empty()) {
        return {};
    }
    return dir / kHostExecutableName;
}

namespace {

[[nodiscard]] std::filesystem::path ResolveWatchdogAppDataDir(
    const wchar_t* env_var,
    const wchar_t* shell_folder_reg_name) noexcept {
    const std::filesystem::path exe_dir = ShellInstaller::GetCurrentExecutableDirectory();
    if (!exe_dir.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(exe_dir / kPortableFlagFileName, ec)) {
            return exe_dir;
        }
    }

    // Pure kernel32/advapi32 resolution without SHGetKnownFolderPath/CoTaskMemFree (zero ole32 dependency)
    DWORD env_len = ::GetEnvironmentVariableW(env_var, nullptr, 0);
    if (env_len > 1) {
        std::wstring appdata(env_len, L'\0');
        const DWORD copied = ::GetEnvironmentVariableW(env_var, appdata.data(), env_len);
        if (copied > 0 && copied < env_len) {
            appdata.resize(copied);
            return std::filesystem::path(appdata) / kAppDataDirName;
        }
    }

    HKEY hfolders = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders",
            0,
            KEY_QUERY_VALUE,
            &hfolders) == ERROR_SUCCESS) {
        wchar_t raw_path[MAX_PATH]{};
        DWORD raw_bytes = sizeof(raw_path);
        DWORD type = 0;
        const LSTATUS st = ::RegQueryValueExW(
            hfolders,
            shell_folder_reg_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(raw_path),
            &raw_bytes);
        ::RegCloseKey(hfolders);
        raw_path[std::size(raw_path) - 1] = L'\0';
        if (st == ERROR_SUCCESS && raw_path[0] != L'\0') {
            wchar_t expanded[MAX_PATH]{};
            const DWORD exp_len = ::ExpandEnvironmentStringsW(
                raw_path,
                expanded,
                static_cast<DWORD>(std::size(expanded)));
            if (exp_len > 0 && exp_len <= std::size(expanded)) {
                return std::filesystem::path(expanded) / kAppDataDirName;
            }
            return std::filesystem::path(raw_path) / kAppDataDirName;
        }
    }

    return exe_dir;
}

} // namespace

std::filesystem::path ShellInstaller::ResolveConfigRootDirectory() noexcept {
    return ResolveWatchdogAppDataDir(L"APPDATA", L"AppData");
}

std::filesystem::path ShellInstaller::ResolveLocalStateRootDirectory() noexcept {
    return ResolveWatchdogAppDataDir(L"LOCALAPPDATA", L"Local AppData");
}

std::filesystem::path ShellInstaller::ResolveDataRootDirectory() noexcept {
    return ResolveLocalStateRootDirectory();
}

bool ShellInstaller::SetWinlogonAutoRestartShell(bool enabled) noexcept {
    HKEY hklm_winlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            kWinlogonRegSubKey,
            0,
            KEY_SET_VALUE | KEY_WOW64_64KEY,
            &hklm_winlogon) != ERROR_SUCCESS) {
        return false;
    }

    const DWORD val = enabled ? 1u : 0u;
    const LSTATUS st = ::RegSetValueExW(
        hklm_winlogon,
        kAutoRestartShellValueName,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&val),
        sizeof(val));
    ::RegCloseKey(hklm_winlogon);
    return st == ERROR_SUCCESS;
}

bool ShellInstaller::IsWinlogonAutoRestartShellSuppressed() noexcept {
    HKEY hklm_winlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            kWinlogonRegSubKey,
            0,
            KEY_QUERY_VALUE | KEY_WOW64_64KEY,
            &hklm_winlogon) != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = 0;
    DWORD val = 1u;
    DWORD cb = sizeof(val);
    const LSTATUS st = ::RegQueryValueExW(
        hklm_winlogon,
        kAutoRestartShellValueName,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(&val),
        &cb);
    ::RegCloseKey(hklm_winlogon);
    return st == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(val) && val == 0u;
}

namespace {

bool PruneManagedShellProgramsSubtree(HKEY parent_key, const std::wstring& subkey_name, int depth = 0) noexcept {
    if (parent_key == nullptr || subkey_name.empty() || depth > 16) {
        return false;
    }

    // Never touch built-in Windows ShellPrograms entries
    if (depth == 0 &&
        (::_wcsicmp(subkey_name.c_str(), L"RdpInit.exe") == 0 ||
         ::_wcsicmp(subkey_name.c_str(), L"RdpShell.exe") == 0 ||
         ::_wcsicmp(subkey_name.c_str(), L"ShellAppRuntime.exe") == 0)) {
        return false;
    }

    HKEY child_key = nullptr;
    if (::RegOpenKeyExW(
            parent_key,
            subkey_name.c_str(),
            0,
            KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | DELETE | KEY_WOW64_64KEY,
            &child_key) != ERROR_SUCCESS) {
        return false;
    }

    std::vector<std::wstring> grandchildren;
    for (DWORD idx = 0;; ++idx) {
        wchar_t name_buf[MAX_PATH * 2]{};
        DWORD name_cch = static_cast<DWORD>(std::size(name_buf));
        const LSTATUS enum_st = ::RegEnumKeyExW(
            child_key,
            idx,
            name_buf,
            &name_cch,
            nullptr,
            nullptr,
            nullptr,
            nullptr);
        if (enum_st != ERROR_SUCCESS) {
            break;
        }
        grandchildren.emplace_back(name_buf, name_cch);
    }

    bool pruned_any = false;
    size_t remaining_children = grandchildren.size();
    for (const auto& gc : grandchildren) {
        if (PruneManagedShellProgramsSubtree(child_key, gc, depth + 1)) {
            pruned_any = true;
            --remaining_children;
        }
    }

    DWORD marker_val = 0;
    DWORD marker_cb = sizeof(marker_val);
    const bool has_managed_marker =
        (::RegQueryValueExW(
             child_key,
             kManagedMarkerValueName,
             nullptr,
             nullptr,
             reinterpret_cast<LPBYTE>(&marker_val),
             &marker_cb) == ERROR_SUCCESS &&
         marker_val == 1u);

    const bool name_is_liteshell = ShellInstaller::IsLiteShellManagedShellValue(subkey_name);

    DWORD value_count = 0;
    (void)::RegQueryInfoKeyW(
        child_key,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        &value_count,
        nullptr,
        nullptr,
        nullptr,
        nullptr);

    ::RegCloseKey(child_key);

    if (remaining_children == 0 &&
        (has_managed_marker || name_is_liteshell || (pruned_any && value_count == 0))) {
        return ::RegDeleteKeyExW(parent_key, subkey_name.c_str(), KEY_WOW64_64KEY, 0) == ERROR_SUCCESS;
    }
    return false;
}

[[nodiscard]] std::vector<std::wstring> BuildShellProgramsCandidateRelPaths(
    const std::filesystem::path& watchdog_exe) {
    const std::filesystem::path eff_watchdog =
        watchdog_exe.empty() ? ShellInstaller::GetCurrentExecutablePath() : watchdog_exe;
    const std::wstring clean_full_path = StripOuterQuotesAndWhitespace(eff_watchdog.wstring());
    if (clean_full_path.empty()) {
        return {};
    }

    const std::filesystem::path clean_path(clean_full_path);
    const std::wstring quoted_shell_cmd = ShellInstaller::FormatWinlogonShellCommand(clean_path);
    const std::wstring basename =
        clean_path.has_filename() ? clean_path.filename().wstring() : std::wstring(kWatchdogExecutableName);

    std::vector<std::wstring> candidate_rel_paths;
    if (!basename.empty()) {
        candidate_rel_paths.push_back(basename);
    }
    if (!quoted_shell_cmd.empty() && quoted_shell_cmd != basename) {
        // userinit.exe (0x140010A3C) interpolates the verbatim Winlogon\Shell string (including quotes
        // and backslashes) into "Software\Microsoft\Windows NT\CurrentVersion\Winlogon\ShellPrograms\%s"!
        candidate_rel_paths.push_back(quoted_shell_cmd);
    }
    if (clean_full_path != basename) {
        candidate_rel_paths.push_back(clean_full_path);
    }
    return candidate_rel_paths;
}

} // namespace

bool ShellInstaller::SetWinlogonShellDesktopSwitchHandling(
    bool enabled,
    const std::filesystem::path& watchdog_exe) noexcept {
    try {
        if (!enabled) {
            HKEY hprograms = nullptr;
            if (::RegOpenKeyExW(
                    HKEY_LOCAL_MACHINE,
                    kWinlogonShellProgramsSubKey,
                    0,
                    KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | DELETE | KEY_WOW64_64KEY,
                    &hprograms) != ERROR_SUCCESS) {
                return false;
            }

            std::vector<std::wstring> subkeys;
            for (DWORD idx = 0;; ++idx) {
                wchar_t name_buf[MAX_PATH * 2]{};
                DWORD name_cch = static_cast<DWORD>(std::size(name_buf));
                if (::RegEnumKeyExW(
                        hprograms,
                        idx,
                        name_buf,
                        &name_cch,
                        nullptr,
                        nullptr,
                        nullptr,
                        nullptr) != ERROR_SUCCESS) {
                    break;
                }
                subkeys.emplace_back(name_buf, name_cch);
            }

            for (const auto& sk : subkeys) {
                (void)PruneManagedShellProgramsSubtree(hprograms, sk, 0);
            }
            ::RegCloseKey(hprograms);
            return true;
        }

        const std::vector<std::wstring> candidate_rel_paths =
            BuildShellProgramsCandidateRelPaths(watchdog_exe);
        if (candidate_rel_paths.empty()) {
            return false;
        }

        bool all_written = true;
        for (const auto& rel : candidate_rel_paths) {
            const std::wstring full_subkey =
                std::wstring(kWinlogonShellProgramsSubKey) + L"\\" + rel;
            HKEY hkey = nullptr;
            DWORD disp = 0;
            if (::RegCreateKeyExW(
                    HKEY_LOCAL_MACHINE,
                    full_subkey.c_str(),
                    0,
                    nullptr,
                    REG_OPTION_NON_VOLATILE,
                    KEY_SET_VALUE | KEY_WOW64_64KEY,
                    nullptr,
                    &hkey,
                    &disp) == ERROR_SUCCESS) {
                const DWORD one = 1u;
                const LSTATUS st1 = ::RegSetValueExW(
                    hkey,
                    kHandlesShellDesktopSwitchEventValueName,
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&one),
                    sizeof(one));
                (void)::RegSetValueExW(
                    hkey,
                    kManagedMarkerValueName,
                    0,
                    REG_DWORD,
                    reinterpret_cast<const BYTE*>(&one),
                    sizeof(one));
                ::RegCloseKey(hkey);
                if (st1 != ERROR_SUCCESS) {
                    all_written = false;
                }
            } else {
                all_written = false;
            }
        }
        return all_written;
    } catch (...) {
        return false;
    }
}

bool ShellInstaller::IsWinlogonShellDesktopSwitchRegistered(
    const std::filesystem::path& watchdog_exe) noexcept {
    try {
        const std::vector<std::wstring> candidate_rel_paths =
            BuildShellProgramsCandidateRelPaths(watchdog_exe);
        if (candidate_rel_paths.empty()) {
            return false;
        }

        for (const auto& rel : candidate_rel_paths) {
            const std::wstring full_subkey =
                std::wstring(kWinlogonShellProgramsSubKey) + L"\\" + rel;
            HKEY hkey = nullptr;
            if (::RegOpenKeyExW(
                    HKEY_LOCAL_MACHINE,
                    full_subkey.c_str(),
                    0,
                    KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                    &hkey) != ERROR_SUCCESS) {
                return false;
            }

            DWORD type = 0;
            DWORD val = 0;
            DWORD cb = sizeof(val);
            const LSTATUS st = ::RegQueryValueExW(
                hkey,
                kHandlesShellDesktopSwitchEventValueName,
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(&val),
                &cb);
            ::RegCloseKey(hkey);
            if (st != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(val) || val != 1u) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool ShellInstaller::InstallShellToRegistryRoot(
    HKEY user_root,
    const wchar_t* winlogon_subkey,
    const wchar_t* classes_root_subkey,
    const std::filesystem::path& watchdog_exe,
    const std::filesystem::path& host_exe,
    std::wstring* out_error_message) noexcept {
    if (user_root == nullptr || winlogon_subkey == nullptr || winlogon_subkey[0] == L'\0') {
        if (out_error_message != nullptr) {
            *out_error_message = L"无效的注册表根键参数。";
        }
        return false;
    }

    const std::wstring shell_value = FormatWinlogonShellCommand(watchdog_exe);
    const std::wstring open_cmd = FormatDirectoryOpenVerbCommand(host_exe);
    if (shell_value.empty() || open_cmd.empty()) {
        if (out_error_message != nullptr) {
            *out_error_message = L"无效的 LiteShell 可执行文件路径。";
        }
        return false;
    }

    HKEY hwinlogon = nullptr;
    DWORD disposition = 0;
    if (::RegCreateKeyExW(
            user_root,
            winlogon_subkey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE | KEY_QUERY_VALUE,
            nullptr,
            &hwinlogon,
            &disposition) != ERROR_SUCCESS) {
        if (out_error_message != nullptr) {
            *out_error_message = L"无法打开 HKCU Winlogon 注册表项。";
        }
        return false;
    }

    const DWORD shell_bytes = static_cast<DWORD>((shell_value.size() + 1) * sizeof(wchar_t));
    const LSTATUS shell_status = ::RegSetValueExW(
        hwinlogon,
        kWinlogonShellValueName,
        0,
        REG_SZ,
        reinterpret_cast<const BYTE*>(shell_value.c_str()),
        shell_bytes);

    // Read back immediately to verify persistence
    wchar_t readback_buf[MAX_PATH * 2]{};
    DWORD readback_cb = sizeof(readback_buf);
    DWORD readback_type = 0;
    const LSTATUS readback_status = (shell_status == ERROR_SUCCESS)
        ? ::RegQueryValueExW(
              hwinlogon,
              kWinlogonShellValueName,
              nullptr,
              &readback_type,
              reinterpret_cast<LPBYTE>(readback_buf),
              &readback_cb)
        : shell_status;
    ::RegCloseKey(hwinlogon);

    if (shell_status != ERROR_SUCCESS || readback_status != ERROR_SUCCESS ||
        readback_type != REG_SZ || std::wstring_view(readback_buf) != shell_value) {
        if (out_error_message != nullptr) {
            *out_error_message = L"写入或校验 HKCU Winlogon\\Shell 失败。";
        }
        return false;
    }

    if (classes_root_subkey != nullptr && classes_root_subkey[0] != L'\0') {
        std::wstring base(classes_root_subkey);
        if (!base.empty() && base.back() != L'\\') {
            base.push_back(L'\\');
        }
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Directory\\shell\\open\\command",
            base + L"Directory\\shell",
            open_cmd,
            L"open",
            true,
            false);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Directory\\shell\\explore\\command",
            base + L"Directory\\shell",
            open_cmd,
            L"explore",
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Drive\\shell\\open\\command",
            base + L"Drive\\shell",
            open_cmd,
            L"open",
            true,
            false);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Drive\\shell\\explore\\command",
            base + L"Drive\\shell",
            open_cmd,
            L"explore",
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"CompressedFolder\\shell\\open\\command",
            base + L"CompressedFolder\\shell",
            open_cmd,
            L"open",
            true,
            false);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"CompressedFolder\\shell\\explore\\command",
            base + L"CompressedFolder\\shell",
            open_cmd,
            L"explore",
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Windows.IsoFile\\shell\\mount\\command",
            base + L"Windows.IsoFile\\shell",
            open_cmd,
            L"mount",
            true,
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Windows.IsoFile\\shell\\open\\command",
            base + L"Windows.IsoFile\\shell",
            open_cmd,
            L"open",
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Windows.VhdFile\\shell\\mount\\command",
            base + L"Windows.VhdFile\\shell",
            open_cmd,
            L"mount",
            true,
            false,
            true);
        (void)WriteRegistryCommandKeyAtRoot(
            user_root,
            base + L"Windows.VhdFile\\shell\\open\\command",
            base + L"Windows.VhdFile\\shell",
            open_cmd,
            L"open",
            false,
            true);
        if (::_wcsicmp(classes_root_subkey, kClassesRegSubKey) == 0) {
            WriteExplorerAppPathAtRoot(user_root, host_exe);
        }
    }

    return true;
}

void ShellInstaller::ClearManagedShellFromRegistryRoot(
    HKEY user_root,
    const wchar_t* winlogon_subkey,
    const wchar_t* classes_root_subkey) noexcept {
    if (user_root == nullptr) {
        return;
    }

    if (winlogon_subkey != nullptr && winlogon_subkey[0] != L'\0') {
        HKEY hwinlogon = nullptr;
        if (::RegOpenKeyExW(
                user_root,
                winlogon_subkey,
                0,
                KEY_QUERY_VALUE | KEY_SET_VALUE,
                &hwinlogon) == ERROR_SUCCESS) {
            wchar_t shell_buf[MAX_PATH * 2]{};
            DWORD bytes = sizeof(shell_buf);
            DWORD type = 0;
            const LSTATUS st = ::RegQueryValueExW(
                hwinlogon,
                kWinlogonShellValueName,
                nullptr,
                &type,
                reinterpret_cast<LPBYTE>(shell_buf),
                &bytes);
            if (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
                shell_buf[std::size(shell_buf) - 1] = L'\0';
                if (IsLiteShellManagedShellValue(shell_buf)) {
                    ::RegDeleteValueW(hwinlogon, kWinlogonShellValueName);
                }
            }
            ::RegCloseKey(hwinlogon);
        }
    }

    if (classes_root_subkey != nullptr && classes_root_subkey[0] != L'\0') {
        std::wstring base(classes_root_subkey);
        if (!base.empty() && base.back() != L'\\') {
            base.push_back(L'\\');
        }
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Directory\\shell\\explore\\command",
            base + L"Directory\\shell",
            L"explore");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Directory\\shell\\open\\command",
            base + L"Directory\\shell",
            L"open");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Drive\\shell\\explore\\command",
            base + L"Drive\\shell",
            L"explore");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Drive\\shell\\open\\command",
            base + L"Drive\\shell",
            L"open");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"CompressedFolder\\shell\\explore\\command",
            base + L"CompressedFolder\\shell",
            L"explore");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"CompressedFolder\\shell\\open\\command",
            base + L"CompressedFolder\\shell",
            L"open");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Windows.IsoFile\\shell\\open\\command",
            base + L"Windows.IsoFile\\shell",
            L"open");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Windows.IsoFile\\shell\\mount\\command",
            base + L"Windows.IsoFile\\shell",
            L"mount");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Windows.VhdFile\\shell\\open\\command",
            base + L"Windows.VhdFile\\shell",
            L"open");
        RemoveManagedCommandTreeAtRoot(
            user_root,
            base + L"Windows.VhdFile\\shell\\mount\\command",
            base + L"Windows.VhdFile\\shell",
            L"mount");
        if (::_wcsicmp(classes_root_subkey, kClassesRegSubKey) == 0) {
            RemoveManagedExplorerAppPathAtRoot(user_root);
        }
    }
}

bool ShellInstaller::InstallShell(
    std::wstring* out_error_message,
    bool dismiss_running_explorer,
    bool defer_directory_verbs) noexcept {
    const std::filesystem::path watchdog_exe = GetCurrentExecutablePath();
    const std::filesystem::path host_exe = GetCoLocatedHostExecutablePath();

    std::error_code ec;
    if (watchdog_exe.empty() || !std::filesystem::exists(watchdog_exe, ec)) {
        if (out_error_message != nullptr) {
            *out_error_message = L"无法解析当前 LiteShell.Watchdog.exe 路径。";
        }
        return false;
    }

    if (host_exe.empty() || !std::filesystem::exists(host_exe, ec) ||
        std::filesystem::file_size(host_exe, ec) == 0) {
        if (out_error_message != nullptr) {
            *out_error_message =
                L"未在同目录下找到完整的 LiteShell.Host.exe，已拒绝修改注册表。";
        }
        return false;
    }

    if (!InstallShellToRegistryRoot(
            HKEY_CURRENT_USER,
            kWinlogonRegSubKey,
            defer_directory_verbs ? nullptr : kClassesRegSubKey,
            watchdog_exe,
            host_exe,
            out_error_message)) {
        return false;
    }

    if (defer_directory_verbs) {
        // Keep Explorer folder/drive/archive handling intact while the current session is still
        // running explorer.exe; Watchdog re-applies these verbs automatically at next logon.
        RestoreDirectoryVerbsOnly();
    }

    // Best-effort: if running elevated, suppress HKLM AutoRestartShell so winlogon never
    // auto-respawns explorer.exe behind LiteShell, and register
    // HandlesShellDesktopSwitchEvent = 1 so LogonUI waits until LiteShell paints the desktop.
    (void)SetWinlogonAutoRestartShell(false);
    (void)SetWinlogonShellDesktopSwitchHandling(true, watchdog_exe);

    if (dismiss_running_explorer) {
        (void)GracefullyDismissExplorerShell(2500, 0);
    }

    return true;
}

void ShellInstaller::ClearWinlogonShellIfManaged() noexcept {
    // 1. Clear HKCU Winlogon\Shell override so Windows falls back to HKLM explorer.exe
    ClearManagedShellFromRegistryRoot(HKEY_CURRENT_USER, kWinlogonRegSubKey, nullptr);

    // Also clear HKCU Policies\System\Shell if it was ever pointed at LiteShell
    ClearManagedShellFromRegistryRoot(HKEY_CURRENT_USER, kPoliciesSystemRegSubKey, nullptr);

    // 2. If elevated, restore AutoRestartShell = 1, clean up
    //    ShellPrograms\HandlesShellDesktopSwitchEvent, and reset HKLM Winlogon\Shell if managed
    (void)SetWinlogonAutoRestartShell(true);
    (void)SetWinlogonShellDesktopSwitchHandling(false);

    HKEY hklm_winlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            kWinlogonRegSubKey,
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY,
            &hklm_winlogon) == ERROR_SUCCESS) {
        wchar_t shell_buf[MAX_PATH * 2]{};
        DWORD bytes = sizeof(shell_buf);
        DWORD type = 0;
        const LSTATUS st = ::RegQueryValueExW(
            hklm_winlogon,
            kWinlogonShellValueName,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(shell_buf),
            &bytes);
        if (st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            shell_buf[std::size(shell_buf) - 1] = L'\0';
            if (IsLiteShellManagedShellValue(shell_buf)) {
                constexpr wchar_t kExplorerShell[] = L"explorer.exe";
                ::RegSetValueExW(
                    hklm_winlogon,
                    kWinlogonShellValueName,
                    0,
                    REG_SZ,
                    reinterpret_cast<const BYTE*>(kExplorerShell),
                    sizeof(kExplorerShell));
            }
        }
        ::RegCloseKey(hklm_winlogon);
    }
}

void ShellInstaller::EnsureDirectoryVerbsIfActiveWinlogonShell() noexcept {
    HKEY hwinlogon = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            kWinlogonRegSubKey,
            0,
            KEY_QUERY_VALUE,
            &hwinlogon) != ERROR_SUCCESS) {
        return;
    }

    wchar_t shell_buf[MAX_PATH * 2]{};
    DWORD bytes = sizeof(shell_buf);
    DWORD type = 0;
    const LSTATUS st = ::RegQueryValueExW(
        hwinlogon,
        kWinlogonShellValueName,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(shell_buf),
        &bytes);
    ::RegCloseKey(hwinlogon);

    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return;
    }

    std::wstring lower_val(shell_buf);
    for (wchar_t& ch : lower_val) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    if (lower_val.find(L"liteshell") == std::wstring::npos) {
        return;
    }

    const std::filesystem::path host_exe = GetCoLocatedHostExecutablePath();
    std::error_code ec;
    if (host_exe.empty() || !std::filesystem::exists(host_exe, ec)) {
        return;
    }

    const std::wstring open_cmd = L"\"" + host_exe.wstring() + L"\" \"%1\"";
    (void)WriteRegistryCommandKey(kDirectoryOpenCmdSubKey, kDirectoryShellSubKey, open_cmd, L"open", true, false);
    (void)WriteRegistryCommandKey(kDirectoryExploreCmdSubKey, kDirectoryShellSubKey, open_cmd, L"explore", false, true);
    (void)WriteRegistryCommandKey(kDriveOpenCmdSubKey, kDriveShellSubKey, open_cmd, L"open", true, false);
    (void)WriteRegistryCommandKey(kDriveExploreCmdSubKey, kDriveShellSubKey, open_cmd, L"explore", false, true);
    (void)WriteRegistryCommandKey(kCompressedFolderOpenCmdSubKey, kCompressedFolderShellSubKey, open_cmd, L"open", true, false);
    (void)WriteRegistryCommandKey(kCompressedFolderExploreCmdSubKey, kCompressedFolderShellSubKey, open_cmd, L"explore", false, true);
    (void)WriteRegistryCommandKey(kIsoFileMountCmdSubKey, kIsoFileShellSubKey, open_cmd, L"mount", true, false, true);
    (void)WriteRegistryCommandKey(kIsoFileOpenCmdSubKey, kIsoFileShellSubKey, open_cmd, L"open", false, true);
    (void)WriteRegistryCommandKey(kVhdFileMountCmdSubKey, kVhdFileShellSubKey, open_cmd, L"mount", true, false, true);
    (void)WriteRegistryCommandKey(kVhdFileOpenCmdSubKey, kVhdFileShellSubKey, open_cmd, L"open", false, true);
    WriteExplorerAppPathAtRoot(HKEY_CURRENT_USER, host_exe);
}

void ShellInstaller::RestoreDirectoryVerbsOnly() noexcept {
    RemoveManagedCommandTree(kDirectoryExploreCmdSubKey, kDirectoryShellSubKey, L"explore");
    RemoveManagedCommandTree(kDirectoryOpenCmdSubKey, kDirectoryShellSubKey, L"open");
    RemoveManagedCommandTree(kDriveExploreCmdSubKey, kDriveShellSubKey, L"explore");
    RemoveManagedCommandTree(kDriveOpenCmdSubKey, kDriveShellSubKey, L"open");
    RemoveManagedCommandTree(kCompressedFolderExploreCmdSubKey, kCompressedFolderShellSubKey, L"explore");
    RemoveManagedCommandTree(kCompressedFolderOpenCmdSubKey, kCompressedFolderShellSubKey, L"open");
    RemoveManagedCommandTree(kIsoFileOpenCmdSubKey, kIsoFileShellSubKey, L"open");
    RemoveManagedCommandTree(kIsoFileMountCmdSubKey, kIsoFileShellSubKey, L"mount");
    RemoveManagedCommandTree(kVhdFileOpenCmdSubKey, kVhdFileShellSubKey, L"open");
    RemoveManagedCommandTree(kVhdFileMountCmdSubKey, kVhdFileShellSubKey, L"mount");
    RemoveManagedExplorerAppPathAtRoot(HKEY_CURRENT_USER);
}

void ShellInstaller::ApplyWin11ImeCompatibilityFallback() noexcept {
    (void)ime_compat::ApplyLegacyImeFallbackAtRoot(HKEY_CURRENT_USER, true);
}

void ShellInstaller::RestoreManagedWin11ImeSettings() noexcept {
    (void)ime_compat::RestoreManagedImeAtRoot(HKEY_CURRENT_USER, true);
}

void ShellInstaller::RestoreDefaultMonitorWorkAreas() noexcept {
    std::vector<RECT> monitor_rects;
    ::EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hmon, HDC, LPRECT, LPARAM lparam) -> BOOL {
            auto* list = reinterpret_cast<std::vector<RECT>*>(lparam);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hmon, &mi) != FALSE) {
                list->push_back(mi.rcMonitor);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&monitor_rects));

    for (RECT rc : monitor_rects) {
        ::SystemParametersInfoW(SPI_SETWORKAREA, 0, &rc, 0);
    }
    ::SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
}

namespace {

[[nodiscard]] bool IsProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE || token == nullptr) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD cb = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &cb);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

[[nodiscard]] bool IsExplorerPidInSession(DWORD pid, uint32_t session_id) noexcept {
    if (pid == 0) {
        return false;
    }
    DWORD proc_sess = 0;
    if (::ProcessIdToSessionId(pid, &proc_sess) != FALSE && proc_sess != session_id) {
        return false;
    }
    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hproc == nullptr) {
        return false;
    }
    wchar_t img_path[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(img_path));
    bool is_explorer = false;
    if (::QueryFullProcessImageNameW(hproc, 0, img_path, &len) != FALSE && len > 0) {
        const std::wstring base =
            std::filesystem::path(std::wstring_view(img_path, len)).filename().wstring();
        is_explorer = (::_wcsicmp(base.c_str(), L"explorer.exe") == 0);
    }
    ::CloseHandle(hproc);
    return is_explorer;
}

[[nodiscard]] bool HasHealthyExplorerTaskbarInSession(uint32_t session_id) noexcept {
    const HWND tray = ::FindWindowW(kSystemTrayWindowClass, nullptr);
    if (tray == nullptr) {
        return false;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(tray, &pid);
    return IsExplorerPidInSession(pid, session_id);
}

[[nodiscard]] std::vector<DWORD> CollectSessionPidsByExeName(
    const wchar_t* exe_name,
    uint32_t session_id,
    DWORD exclude_pid = 0) noexcept {
    std::vector<DWORD> pids;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return pids;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (pe.th32ProcessID == 0 || pe.th32ProcessID == exclude_pid) {
                continue;
            }
            DWORD proc_sess = 0;
            if (::ProcessIdToSessionId(pe.th32ProcessID, &proc_sess) != FALSE &&
                proc_sess != session_id) {
                continue;
            }
            if (::_wcsicmp(pe.szExeFile, exe_name) == 0) {
                pids.push_back(pe.th32ProcessID);
            }
        } while (::Process32NextW(snap, &pe) != FALSE);
    }

    ::CloseHandle(snap);
    return pids;
}

[[nodiscard]] bool RunTaskkillForcePid(DWORD pid) noexcept {
    if (pid == 0) {
        return false;
    }
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    const std::filesystem::path taskkill_exe =
        (len > 0 && len < std::size(sys_dir))
            ? (std::filesystem::path(sys_dir) / L"taskkill.exe")
            : std::filesystem::path(L"C:\\Windows\\System32\\taskkill.exe");

    std::wstring cmd =
        L"\"" + taskkill_exe.wstring() + L"\" /F /PID " + std::to_wstring(pid);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            taskkill_exe.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            len > 0 ? sys_dir : nullptr,
            &si,
            &pi) == FALSE) {
        return false;
    }
    ::WaitForSingleObject(pi.hProcess, 1500);
    DWORD exit_code = 1;
    ::GetExitCodeProcess(pi.hProcess, &exit_code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return exit_code == 0;
}

[[nodiscard]] bool SpawnExplorerProcessDeElevatedOrDirect(
    const std::filesystem::path& explorer_path,
    const wchar_t* win_dir,
    uint32_t session_id) noexcept {
    // When running under an elevated Admin token, duplicate the standard interactive Medium-IL
    // user token from sihost.exe / taskhostw.exe / ctfmon.exe via CreateProcessWithTokenW
    // (advapi32.dll, zero COM/shell32 dependencies!) so explorer.exe starts the desktop/taskbar
    // shell rather than opening a folder window or running the shell at High IL.
    if (IsProcessElevated()) {
        HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (::Process32FirstW(snap, &pe) != FALSE) {
                do {
                    DWORD sess = 0;
                    if (pe.th32ProcessID == 0 ||
                        (::ProcessIdToSessionId(pe.th32ProcessID, &sess) != FALSE &&
                         sess != session_id)) {
                        continue;
                    }
                    if (::_wcsicmp(pe.szExeFile, L"sihost.exe") != 0 &&
                        ::_wcsicmp(pe.szExeFile, L"taskhostw.exe") != 0 &&
                        ::_wcsicmp(pe.szExeFile, L"ctfmon.exe") != 0 &&
                        ::_wcsicmp(pe.szExeFile, L"RuntimeBroker.exe") != 0) {
                        continue;
                    }
                    HANDLE hp = ::OpenProcess(
                        PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (hp == nullptr) {
                        continue;
                    }
                    HANDLE htok = nullptr;
                    if (::OpenProcessToken(hp, TOKEN_DUPLICATE | TOKEN_QUERY, &htok) != FALSE) {
                        TOKEN_ELEVATION te{};
                        DWORD cb = 0;
                        if (::GetTokenInformation(htok, TokenElevation, &te, sizeof(te), &cb) != FALSE &&
                            te.TokenIsElevated == 0) {
                            HANDLE primary_tok = nullptr;
                            if (::DuplicateTokenEx(
                                    htok,
                                    TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY |
                                        TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                                    nullptr,
                                    SecurityImpersonation,
                                    TokenPrimary,
                                    &primary_tok) != FALSE) {
                                std::wstring cmd = L"\"" + explorer_path.wstring() + L"\"";
                                STARTUPINFOW si{};
                                si.cb = sizeof(si);
                                PROCESS_INFORMATION pi{};
                                const BOOL ok = ::CreateProcessWithTokenW(
                                    primary_tok,
                                    0,
                                    explorer_path.c_str(),
                                    cmd.data(),
                                    0,
                                    nullptr,
                                    (win_dir != nullptr && win_dir[0] != L'\0') ? win_dir : nullptr,
                                    &si,
                                    &pi);
                                ::CloseHandle(primary_tok);
                                if (ok != FALSE) {
                                    ::CloseHandle(pi.hThread);
                                    ::CloseHandle(pi.hProcess);
                                    ::CloseHandle(htok);
                                    ::CloseHandle(hp);
                                    ::CloseHandle(snap);
                                    return true;
                                }
                            }
                        }
                        ::CloseHandle(htok);
                    }
                    ::CloseHandle(hp);
                } while (::Process32NextW(snap, &pe) != FALSE);
            }
            ::CloseHandle(snap);
        }
    }

    std::wstring cmd_line = L"\"" + explorer_path.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    if (::CreateProcessW(
            explorer_path.c_str(),
            cmd_line.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NEW_PROCESS_GROUP,
            nullptr,
            (win_dir != nullptr && win_dir[0] != L'\0') ? win_dir : nullptr,
            &si,
            &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return true;
    }

    std::wstring retry_cmd = L"\"" + explorer_path.wstring() + L"\"";
    if (::CreateProcessW(
            explorer_path.c_str(),
            retry_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            (win_dir != nullptr && win_dir[0] != L'\0') ? win_dir : nullptr,
            &si,
            &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

} // namespace

bool ShellInstaller::SendHostIpcCommand(const wchar_t* command_str) noexcept {
    if (command_str == nullptr || command_str[0] == L'\0') {
        return false;
    }

    const uint32_t self_session_id = GetCurrentSessionId();
    const DWORD payload_bytes =
        static_cast<DWORD>((std::wcslen(command_str) + 1) * sizeof(wchar_t));

    auto write_to_pipe = [&](const wchar_t* pipe_name) noexcept -> bool {
        if (pipe_name == nullptr || ::WaitNamedPipeW(pipe_name, 150) == FALSE) {
            return false;
        }
        HANDLE pipe = ::CreateFileW(
            pipe_name,
            GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            return false;
        }

        HANDLE write_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (write_ev == nullptr) {
            ::CloseHandle(pipe);
            return false;
        }

        OVERLAPPED ov{};
        ov.hEvent = write_ev;
        DWORD written = 0;
        BOOL ok = ::WriteFile(pipe, command_str, payload_bytes, &written, &ov);
        if (!ok && ::GetLastError() == ERROR_IO_PENDING) {
            if (::WaitForSingleObject(write_ev, 250) == WAIT_OBJECT_0) {
                ok = ::GetOverlappedResult(pipe, &ov, &written, FALSE);
            } else {
                ::CancelIo(pipe);
                (void)::GetOverlappedResult(pipe, &ov, &written, TRUE);
            }
        }

        ::CloseHandle(write_ev);
        ::CloseHandle(pipe);
        return ok != FALSE && written == payload_bytes;
    };

    const std::wstring session_pipe = BuildSessionHostIpcPipeName(self_session_id);
    if (write_to_pipe(session_pipe.c_str())) {
        return true;
    }
    return write_to_pipe(kHostIpcPipeName);
}

void ShellInstaller::ForceTerminateProcessByPid(DWORD pid, UINT exit_code) noexcept {
    if (pid == 0 || pid == ::GetCurrentProcessId()) {
        return;
    }

    HANDLE hproc = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (hproc != nullptr) {
        const BOOL terminated = ::TerminateProcess(hproc, exit_code);
        if (terminated != FALSE) {
            ::WaitForSingleObject(hproc, 800);
            ::CloseHandle(hproc);
            return;
        }
        ::CloseHandle(hproc);
    }

    // Fallback to taskkill.exe /F /PID <pid> (handles cases where OpenProcess lacked PROCESS_TERMINATE)
    (void)RunTaskkillForcePid(pid);
}

std::vector<HWND> ShellInstaller::CollectSessionWindowsByClass(
    const wchar_t* class_name,
    uint32_t session_id,
    DWORD exclude_pid_a,
    DWORD exclude_pid_b) noexcept {
    std::vector<HWND> result;
    if (class_name == nullptr || class_name[0] == L'\0') {
        return result;
    }

    for (HWND hwnd = ::FindWindowExW(nullptr, nullptr, class_name, nullptr);
         hwnd != nullptr;
         hwnd = ::FindWindowExW(nullptr, hwnd, class_name, nullptr)) {
        if (!::IsWindow(hwnd)) {
            continue;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == exclude_pid_a || pid == exclude_pid_b) {
            continue;
        }
        DWORD proc_sess = 0;
        if (::ProcessIdToSessionId(pid, &proc_sess) != FALSE && proc_sess != session_id) {
            continue;
        }
        result.push_back(hwnd);
    }
    return result;
}

SessionShellWindowSnapshot ShellInstaller::InspectSessionShellWindows(
    DWORD exclude_pid_a,
    DWORD exclude_pid_b) noexcept {
    SessionShellWindowSnapshot snap{};

    // Fast-path for cold boot: if neither Shell_TrayWnd, Progman, nor GetShellWindow() exists yet,
    // skip CreateToolhelp32Snapshot process enumeration completely.
    if (::FindWindowExW(nullptr, nullptr, kSystemTrayWindowClass, nullptr) == nullptr &&
        ::FindWindowExW(nullptr, nullptr, L"Progman", nullptr) == nullptr &&
        ::GetShellWindow() == nullptr) {
        return snap;
    }

    const uint32_t self_session_id = GetCurrentSessionId();
    const DWORD self_pid = ::GetCurrentProcessId();
    const DWORD eff_excl_a = (exclude_pid_a != 0) ? exclude_pid_a : self_pid;

    const std::vector<DWORD> liteshell_host_pids =
        CollectSessionPidsByExeName(kHostExecutableName, self_session_id, 0);

    auto is_excluded_pid = [&](DWORD pid) noexcept -> bool {
        if (pid == 0 || pid == self_pid || pid == eff_excl_a || pid == exclude_pid_b) {
            return true;
        }
        return std::find(liteshell_host_pids.begin(), liteshell_host_pids.end(), pid) !=
               liteshell_host_pids.end();
    };

    auto add_explorer_pid = [&](DWORD pid) {
        if (!is_excluded_pid(pid) && IsExplorerPidInSession(pid, self_session_id) &&
            std::find(snap.foreign_explorer_pids.begin(), snap.foreign_explorer_pids.end(), pid) ==
                snap.foreign_explorer_pids.end()) {
            snap.foreign_explorer_pids.push_back(pid);
        }
    };

    for (HWND tray : CollectSessionWindowsByClass(
             kSystemTrayWindowClass, self_session_id, eff_excl_a, exclude_pid_b)) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(tray, &pid);
        if (!is_excluded_pid(pid)) {
            snap.foreign_tray_windows.push_back(tray);
            add_explorer_pid(pid);
        }
    }

    for (HWND pm : CollectSessionWindowsByClass(
             L"Progman", self_session_id, eff_excl_a, exclude_pid_b)) {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(pm, &pid);
        if (!is_excluded_pid(pid)) {
            snap.foreign_progman_windows.push_back(pm);
            add_explorer_pid(pid);
        }
    }

    snap.shell_window = ::GetShellWindow();
    if (snap.shell_window != nullptr && ::IsWindow(snap.shell_window)) {
        ::GetWindowThreadProcessId(snap.shell_window, &snap.shell_window_pid);
        DWORD shell_sess = 0;
        const bool same_session =
            (::ProcessIdToSessionId(snap.shell_window_pid, &shell_sess) == FALSE) ||
            (shell_sess == self_session_id);
        if (same_session && !is_excluded_pid(snap.shell_window_pid)) {
            snap.has_foreign_shell_window = true;
            add_explorer_pid(snap.shell_window_pid);
        }
    }

    return snap;
}

bool ShellInstaller::GracefullyDismissExplorerShell(
    uint32_t timeout_ms,
    DWORD exclude_host_pid) noexcept {
    constexpr UINT kWmExitExplorer = WM_USER + 436; // 0x05B4 official Explorer clean shell exit
    const DWORD self_pid = ::GetCurrentProcessId();

    SessionShellWindowSnapshot snap = InspectSessionShellWindows(self_pid, exclude_host_pid);
    if (!snap.HasAnyForeignExplorerShell()) {
        return true;
    }

    // 1. Request polite clean exit via WM_USER + 436 (0x05B4) to Explorer's Shell_TrayWnd
    for (HWND tray : snap.foreign_tray_windows) {
        (void)::PostMessageW(tray, kWmExitExplorer, 0, 0);
    }

    // If Explorer holds Progman without a Shell_TrayWnd, send WM_CLOSE to Progman immediately
    if (snap.foreign_tray_windows.empty()) {
        for (HWND pm : snap.foreign_progman_windows) {
            (void)::PostMessageW(pm, WM_CLOSE, 0, 0);
        }
    }

    const uint64_t start_tick = ::GetTickCount64();
    const uint64_t polite_deadline = start_tick + timeout_ms;
    bool sent_close_fallback = false;

    while (::GetTickCount64() < polite_deadline) {
        snap = InspectSessionShellWindows(self_pid, exclude_host_pid);
        if (!snap.HasAnyForeignExplorerShell()) {
            return true;
        }

        if (!sent_close_fallback && (::GetTickCount64() - start_tick) >= (timeout_ms / 2)) {
            for (HWND tray : snap.foreign_tray_windows) {
                (void)::PostMessageW(tray, WM_CLOSE, 0, 0);
            }
            for (HWND pm : snap.foreign_progman_windows) {
                (void)::PostMessageW(pm, WM_CLOSE, 0, 0);
            }
            sent_close_fallback = true;
        }
        ::Sleep(40);
    }

    // 2. Fallback: terminate specific explorer.exe PIDs still owning Progman / Shell_TrayWnd /
    //    GetShellWindow with exit code 0 so SetShellWindow can succeed cleanly.
    snap = InspectSessionShellWindows(self_pid, exclude_host_pid);
    for (DWORD epid : snap.foreign_explorer_pids) {
        ForceTerminateProcessByPid(epid, 0);
    }

    const uint64_t teardown_deadline = ::GetTickCount64() + 1000ULL;
    while (::GetTickCount64() < teardown_deadline) {
        snap = InspectSessionShellWindows(self_pid, exclude_host_pid);
        if (!snap.HasAnyForeignExplorerShell()) {
            return true;
        }
        ::Sleep(35);
    }

    return !InspectSessionShellWindows(self_pid, exclude_host_pid).has_foreign_shell_window;
}

void ShellInstaller::WaitForLiteShellWindowsTeardown(uint32_t timeout_ms) noexcept {
    const uint32_t self_session_id = GetCurrentSessionId();
    const uint64_t deadline = ::GetTickCount64() + timeout_ms;

    while (::GetTickCount64() < deadline) {
        const HWND tray = ::FindWindowW(kSystemTrayWindowClass, nullptr);
        bool tray_clear = (tray == nullptr);
        if (!tray_clear) {
            DWORD tray_pid = 0;
            ::GetWindowThreadProcessId(tray, &tray_pid);
            tray_clear = IsExplorerPidInSession(tray_pid, self_session_id);
        }

        const HWND shell_wnd = ::GetShellWindow();
        bool shell_clear = (shell_wnd == nullptr);
        if (!shell_clear) {
            DWORD shell_pid = 0;
            ::GetWindowThreadProcessId(shell_wnd, &shell_pid);
            shell_clear = IsExplorerPidInSession(shell_pid, self_session_id);
        }

        if (tray_clear && shell_clear) {
            break;
        }
        ::Sleep(50);
    }
}

void ShellInstaller::TerminateRunningLiteShellProcesses(bool include_other_watchdogs) noexcept {
    const uint32_t self_session_id = GetCurrentSessionId();
    const DWORD self_pid = ::GetCurrentProcessId();

    // 1. Terminate other Watchdog instances FIRST so they cannot respawn Host.exe during shutdown!
    if (include_other_watchdogs) {
        const auto watchdog_pids =
            CollectSessionPidsByExeName(kWatchdogExecutableName, self_session_id, self_pid);
        for (DWORD wpid : watchdog_pids) {
            ForceTerminateProcessByPid(wpid, static_cast<UINT>(HostExitCode::CleanExit));
        }
    }

    // 2. Send polite IPC --exit to Host.exe and wait up to 3000ms for graceful teardown
    //    (releases Shell_TrayWnd, SetTaskmanWindow, SetShellWindow, WorkAreaManager & state files,
    //     and lets LiteShell.UIAccess.exe unhook and exit cleanly).
    constexpr wchar_t kUiAccessExe[] = L"LiteShell.UIAccess.exe";
    constexpr wchar_t kWorkerExe[] = L"LiteShell.Worker.exe";
    auto host_pids = CollectSessionPidsByExeName(kHostExecutableName, self_session_id, self_pid);
    if (!host_pids.empty()) {
        (void)SendHostIpcCommand(L"LiteShell.Host.exe --exit");

        const uint64_t wait_deadline = ::GetTickCount64() + 3000ULL;
        while (::GetTickCount64() < wait_deadline) {
            host_pids =
                CollectSessionPidsByExeName(kHostExecutableName, self_session_id, self_pid);
            const auto uiaccess_rem =
                CollectSessionPidsByExeName(kUiAccessExe, self_session_id, self_pid);
            if (host_pids.empty() && uiaccess_rem.empty()) {
                break;
            }
            ::Sleep(80);
        }
    }

    // 3. Force-kill any hung Host.exe, lingering UIAccess/Worker helper, or Watchdog.exe in the current session
    host_pids = CollectSessionPidsByExeName(kHostExecutableName, self_session_id, self_pid);
    for (DWORD hpid : host_pids) {
        ForceTerminateProcessByPid(hpid, static_cast<UINT>(HostExitCode::CleanExit));
    }

    auto uiaccess_pids = CollectSessionPidsByExeName(kUiAccessExe, self_session_id, self_pid);
    for (DWORD upid : uiaccess_pids) {
        ForceTerminateProcessByPid(upid, static_cast<UINT>(HostExitCode::CleanExit));
    }

    const auto worker_pids = CollectSessionPidsByExeName(kWorkerExe, self_session_id, self_pid);
    for (DWORD wkpid : worker_pids) {
        ForceTerminateProcessByPid(wkpid, static_cast<UINT>(HostExitCode::CleanExit));
    }

    // A Medium-IL caller cannot TerminateProcess a MediumPlus UIAccess helper (ERROR_ACCESS_DENIED);
    // if any helper survived Step 3, wait briefly for its pipe-disconnect / 2s failsafe self-exit.
    if (!uiaccess_pids.empty()) {
        const uint64_t uiaccess_deadline = ::GetTickCount64() + 2200ULL;
        while (::GetTickCount64() < uiaccess_deadline) {
            if (CollectSessionPidsByExeName(kUiAccessExe, self_session_id, self_pid).empty()) {
                break;
            }
            ::Sleep(80);
        }
    }

    if (include_other_watchdogs) {
        const auto rem_watchdogs =
            CollectSessionPidsByExeName(kWatchdogExecutableName, self_session_id, self_pid);
        for (DWORD wpid : rem_watchdogs) {
            ForceTerminateProcessByPid(wpid, static_cast<UINT>(HostExitCode::CleanExit));
        }
    }

    // 4. Wait until Shell_TrayWnd & GetShellWindow() are completely torn down
    WaitForLiteShellWindowsTeardown(2000);
}

bool ShellInstaller::LaunchSystemExplorer(bool preserve_winlogon_after_start) noexcept {
    const uint32_t self_session_id = GetCurrentSessionId();

    // Ensure LiteShell's Shell_TrayWnd and SetShellWindow are gone first
    WaitForLiteShellWindowsTeardown(2000);

    // If a healthy native Explorer taskbar (Shell_TrayWnd owned by explorer.exe) already exists, we're done!
    if (HasHealthyExplorerTaskbarInSession(self_session_id)) {
        return true;
    }

    // Step A guard: explorer.exe checks HKCU/HKLM Winlogon\Shell on startup (ShouldStartDesktop).
    // If HKCU Winlogon\Shell still points to LiteShell, explorer.exe refuses to create Shell_TrayWnd
    // and opens a folder window instead! Temporarily clear (or permanently clear) before spawning.
    std::wstring saved_hkcu_shell;
    {
        HKEY hwl = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                kWinlogonRegSubKey,
                0,
                KEY_QUERY_VALUE | KEY_SET_VALUE,
                &hwl) == ERROR_SUCCESS) {
            wchar_t shell_buf[MAX_PATH * 2]{};
            DWORD cb = sizeof(shell_buf);
            DWORD type = 0;
            if (::RegQueryValueExW(
                    hwl,
                    kWinlogonShellValueName,
                    nullptr,
                    &type,
                    reinterpret_cast<LPBYTE>(shell_buf),
                    &cb) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ)) {
                shell_buf[std::size(shell_buf) - 1] = L'\0';
                std::wstring lower_val(shell_buf);
                for (wchar_t& ch : lower_val) ch = static_cast<wchar_t>(::towlower(ch));
                if (lower_val.find(L"liteshell") != std::wstring::npos) {
                    if (preserve_winlogon_after_start) {
                        saved_hkcu_shell = shell_buf;
                    }
                    ::RegDeleteValueW(hwl, kWinlogonShellValueName);
                }
            }
            ::RegCloseKey(hwl);
        }
    }

    // Step C: Terminate ALL headless COM-surrogate (`explorer.exe /factory,... -Embedding`) or
    // folder-only `explorer.exe` processes in the current session when Shell_TrayWnd is absent!
    for (int pass = 0; pass < 3; ++pass) {
        const auto headless_pids = CollectSessionPidsByExeName(L"explorer.exe", self_session_id, 0);
        if (headless_pids.empty()) {
            break;
        }
        for (DWORD epid : headless_pids) {
            ForceTerminateProcessByPid(epid, 1);
        }
        ::Sleep(150);
    }

    const uint64_t drain_deadline = ::GetTickCount64() + 2000ULL;
    while (::GetTickCount64() < drain_deadline) {
        if (CollectSessionPidsByExeName(L"explorer.exe", self_session_id, 0).empty()) {
            break;
        }
        ::Sleep(80);
    }

    wchar_t win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::filesystem::path explorer_path =
        (len > 0 && len < std::size(win_dir))
            ? (std::filesystem::path(win_dir) / L"explorer.exe")
            : std::filesystem::path(L"C:\\Windows\\explorer.exe");

    // Step D: Spawn explorer.exe under Medium-IL user token and poll Shell_TrayWnd (with 1 retry).
    // Allow extra time during Safe Mode cold logon so explorer.exe finishes creating Shell_TrayWnd
    // before we restore HKCU Winlogon\Shell or attempt a second spawn.
    const bool is_safe_mode = (::GetSystemMetrics(SM_CLEANBOOT) != 0);
    const uint64_t per_attempt_wait_ms = is_safe_mode ? 6000ULL : 2500ULL;
    bool launched_any = false;
    bool taskbar_ready = false;
    for (int attempt = 0; attempt < 2 && !taskbar_ready; ++attempt) {
        if (SpawnExplorerProcessDeElevatedOrDirect(explorer_path, win_dir, self_session_id)) {
            launched_any = true;
        }
        const uint64_t tray_deadline = ::GetTickCount64() + per_attempt_wait_ms;
        while (::GetTickCount64() < tray_deadline) {
            if (HasHealthyExplorerTaskbarInSession(self_session_id)) {
                taskbar_ready = true;
                break;
            }
            ::Sleep(100);
        }
    }

    if (preserve_winlogon_after_start && !saved_hkcu_shell.empty() && taskbar_ready) {
        HKEY hwl = nullptr;
        if (::RegCreateKeyExW(
                HKEY_CURRENT_USER,
                kWinlogonRegSubKey,
                0,
                nullptr,
                REG_OPTION_NON_VOLATILE,
                KEY_SET_VALUE,
                nullptr,
                &hwl,
                nullptr) == ERROR_SUCCESS) {
            const DWORD cb = static_cast<DWORD>((saved_hkcu_shell.size() + 1) * sizeof(wchar_t));
            ::RegSetValueExW(
                hwl,
                kWinlogonShellValueName,
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(saved_hkcu_shell.c_str()),
                cb);
            ::RegCloseKey(hwl);
        }
    }

    return taskbar_ready || launched_any;
}

bool ShellInstaller::UninstallOrRestoreExplorer(bool launch_explorer) noexcept {
    // 1. Remove HKCU/HKLM Winlogon\Shell override FIRST so Windows & Explorer see explorer.exe
    ClearWinlogonShellIfManaged();

    // 2. Clean up Directory & Drive open verb overrides
    RestoreDirectoryVerbsOnly();

    // 3. Stop Watchdog & Host gracefully (waiting up to 3000ms + window teardown)
    TerminateRunningLiteShellProcesses(true);

    // 4. Restore Win11 Microsoft IME settings if they were switched to Legacy mode by LiteShell
    RestoreManagedWin11ImeSettings();

    // 5. Restore default monitor work areas
    RestoreDefaultMonitorWorkAreas();

    // 6. Launch native Windows explorer.exe if requested
    if (launch_explorer) {
        return LaunchSystemExplorer(false);
    }
    return true;
}

namespace {

constexpr GUID kFolderIdDesktopGuid = {
    0xB4BFCC3A, 0xDB2C, 0x424C, {0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41}};
constexpr GUID kClsidShellLinkGuid = {
    0x00021401, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIShellLinkWGuid = {
    0x000214F9, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIPersistFileGuid = {
    0x0000010B, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

std::filesystem::path ResolveCurrentUserDesktopDirectory() noexcept {
    HMODULE hShell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE hOle32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    std::filesystem::path result;
    if (hShell32 != nullptr && hOle32 != nullptr) {
        using FnSHGetKnownFolderPath = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
        using FnCoTaskMemFree = void(WINAPI*)(LPVOID);
        const auto fn_get = reinterpret_cast<FnSHGetKnownFolderPath>(
            ::GetProcAddress(hShell32, "SHGetKnownFolderPath"));
        const auto fn_free = reinterpret_cast<FnCoTaskMemFree>(
            ::GetProcAddress(hOle32, "CoTaskMemFree"));
        if (fn_get != nullptr && fn_free != nullptr) {
            PWSTR raw_path = nullptr;
            if (SUCCEEDED(fn_get(kFolderIdDesktopGuid, 0, nullptr, &raw_path)) &&
                raw_path != nullptr) {
                try {
                    result = std::filesystem::path(raw_path);
                } catch (...) {
                    result.clear();
                }
                fn_free(raw_path);
            }
        }
    }
    if (hOle32 != nullptr) {
        ::FreeLibrary(hOle32);
    }
    if (hShell32 != nullptr) {
        ::FreeLibrary(hShell32);
    }
    return result;
}

bool IsManagedSwitchShortcutFile(const std::filesystem::path& lnk_path) noexcept {
    HANDLE hFile = ::CreateFileW(
        lnk_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    uint8_t buf[16384]{};
    DWORD bytes_read = 0;
    const BOOL ok = ::ReadFile(hFile, buf, static_cast<DWORD>(sizeof(buf)), &bytes_read, nullptr);
    ::CloseHandle(hFile);
    if (ok == FALSE || bytes_read == 0) {
        return false;
    }

    constexpr char kNeedle[] = "--switch-to-liteshell";
    constexpr size_t kNeedleLen = sizeof(kNeedle) - 1;
    auto to_lower_byte = [](uint8_t b) noexcept -> uint8_t {
        return (b >= 'A' && b <= 'Z') ? static_cast<uint8_t>(b - 'A' + 'a') : b;
    };

    if (bytes_read >= kNeedleLen * 2) {
        const size_t limit = static_cast<size_t>(bytes_read) - kNeedleLen * 2;
        for (size_t i = 0; i <= limit; ++i) {
            bool matched = true;
            for (size_t j = 0; j < kNeedleLen; ++j) {
                if (to_lower_byte(buf[i + j * 2]) != static_cast<uint8_t>(kNeedle[j]) ||
                    buf[i + j * 2 + 1] != 0) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                return true;
            }
        }
    }

    if (bytes_read >= kNeedleLen) {
        const size_t limit = static_cast<size_t>(bytes_read) - kNeedleLen;
        for (size_t i = 0; i <= limit; ++i) {
            bool matched = true;
            for (size_t j = 0; j < kNeedleLen; ++j) {
                if (to_lower_byte(buf[i + j]) != static_cast<uint8_t>(kNeedle[j])) {
                    matched = false;
                    break;
                }
            }
            if (matched) {
                return true;
            }
        }
    }

    return false;
}

} // namespace

void ShellInstaller::EnsureDesktopSwitchShortcut() noexcept {
    const std::filesystem::path watchdog_exe = GetCurrentExecutablePath();
    const std::filesystem::path desktop_dir = ResolveCurrentUserDesktopDirectory();
    std::error_code ec;
    if (watchdog_exe.empty() || desktop_dir.empty() ||
        !std::filesystem::exists(watchdog_exe, ec) ||
        !std::filesystem::exists(desktop_dir, ec)) {
        return;
    }

    HMODULE hOle32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hOle32 == nullptr) {
        return;
    }

    using FnCoInitializeEx = HRESULT(WINAPI*)(LPVOID, DWORD);
    using FnCoUninitialize = void(WINAPI*)();
    using FnCoCreateInstance = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

    const auto fn_co_init = reinterpret_cast<FnCoInitializeEx>(
        ::GetProcAddress(hOle32, "CoInitializeEx"));
    const auto fn_co_uninit = reinterpret_cast<FnCoUninitialize>(
        ::GetProcAddress(hOle32, "CoUninitialize"));
    const auto fn_co_create = reinterpret_cast<FnCoCreateInstance>(
        ::GetProcAddress(hOle32, "CoCreateInstance"));

    if (fn_co_init != nullptr && fn_co_create != nullptr) {
        const HRESULT init_hr = fn_co_init(
            nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const bool need_uninit = SUCCEEDED(init_hr);
        if (SUCCEEDED(init_hr) || init_hr == RPC_E_CHANGED_MODE) {
            IShellLinkW* shell_link = nullptr;
            const HRESULT create_hr = fn_co_create(
                kClsidShellLinkGuid,
                nullptr,
                CLSCTX_INPROC_SERVER,
                kIidIShellLinkWGuid,
                reinterpret_cast<void**>(&shell_link));
            if (SUCCEEDED(create_hr) && shell_link != nullptr) {
                const std::wstring exe_w = watchdog_exe.wstring();
                const std::wstring dir_w = watchdog_exe.parent_path().wstring();
                (void)shell_link->SetPath(exe_w.c_str());
                (void)shell_link->SetArguments(liteshell::kArgSwitchToLiteShell);
                (void)shell_link->SetWorkingDirectory(dir_w.c_str());
                (void)shell_link->SetIconLocation(exe_w.c_str(), 0);

                const LANGID lang_id = ::GetUserDefaultUILanguage();
                const wchar_t* desc = L"Switch to LiteShell";
                if (PRIMARYLANGID(lang_id) == LANG_CHINESE) {
                    const WORD sub = SUBLANGID(lang_id);
                    if (sub == SUBLANG_CHINESE_TRADITIONAL ||
                        sub == SUBLANG_CHINESE_HONGKONG ||
                        sub == SUBLANG_CHINESE_MACAU) {
                        desc = L"切換至 LiteShell 桌面";
                    } else {
                        desc = L"切换至 LiteShell 桌面";
                    }
                }
                (void)shell_link->SetDescription(desc);

                IPersistFile* persist_file = nullptr;
                if (SUCCEEDED(shell_link->QueryInterface(
                        kIidIPersistFileGuid, reinterpret_cast<void**>(&persist_file))) &&
                    persist_file != nullptr) {
                    const std::filesystem::path lnk_path = desktop_dir / L"LiteShell.lnk";
                    (void)persist_file->Save(lnk_path.c_str(), TRUE);
                    persist_file->Release();
                }
                shell_link->Release();
            }
            if (need_uninit && fn_co_uninit != nullptr) {
                fn_co_uninit();
            }
        }
    }

    ::FreeLibrary(hOle32);
}

void ShellInstaller::RemoveDesktopSwitchShortcutIfManaged() noexcept {
    const std::filesystem::path desktop_dir = ResolveCurrentUserDesktopDirectory();
    if (desktop_dir.empty()) {
        return;
    }

    const std::filesystem::path lnk_path = desktop_dir / L"LiteShell.lnk";
    std::error_code ec;
    if (!std::filesystem::exists(lnk_path, ec)) {
        return;
    }

    if (IsManagedSwitchShortcutFile(lnk_path)) {
        (void)::DeleteFileW(lnk_path.c_str());
    }
}

} // namespace liteshell::watchdog
