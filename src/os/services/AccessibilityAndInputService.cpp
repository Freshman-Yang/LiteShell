#include "pch.h"
#include "os/services/AccessibilityAndInputService.h"
#include "os/system/ProcessLauncher.h"
#include "os/system/UiAccessClient.h"

#include <tlhelp32.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <string>
#include <vector>

namespace liteshell::os {
namespace {

constexpr wchar_t kColorFilteringSubKey[] = L"Software\\Microsoft\\ColorFiltering";
constexpr wchar_t kAccessibilitySubKey[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Accessibility";
constexpr wchar_t kAccessibilityTempSubKey[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\AccessibilityTemp";
constexpr wchar_t kScreenMagnifierSubKey[] = L"Software\\Microsoft\\ScreenMagnifier";
constexpr wchar_t kAtColorFilteringHklmSubKey[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Accessibility\\ATs\\colorfiltering";
constexpr wchar_t kPolicyConfigClsidHklmSubKey[] =
    L"SOFTWARE\\Classes\\CLSID\\{870af99c-171d-4f9e-af0d-e63df40c2bc9}";
constexpr wchar_t kAudiosrvHklmSubKey[] =
    L"SYSTEM\\CurrentControlSet\\Services\\Audiosrv";
constexpr wchar_t kMultimediaAudioSubKey[] = L"Software\\Microsoft\\Multimedia\\Audio";
constexpr wchar_t kMonoAudioValueName[] = L"AccessibilityMonoMixState";
constexpr wchar_t kDesktopSubKey[] = L"Control Panel\\Desktop";

constexpr wchar_t kAtBrokerExe[] = L"AtBroker.exe";
constexpr wchar_t kMagnifyExe[] = L"Magnify.exe";
constexpr wchar_t kNarratorExe[] = L"Narrator.exe";
constexpr wchar_t kLiveCaptionsExe[] = L"LiveCaptions.exe";
constexpr wchar_t kVoiceAccessExe[] = L"VoiceAccess.exe";

constexpr CLSID kClsidPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
constexpr IID kIidPolicyConfigAccessibility = {
    0xe8478600, 0xa74b, 0x4b3a, {0xa9, 0x6b, 0x1f, 0xc3, 0xe7, 0x96, 0xfc, 0x46}};

[[nodiscard]] bool HklmSubKeyExists(const wchar_t* subkey) noexcept {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    ::RegCloseKey(hkey);
    return true;
}

[[nodiscard]] bool ReadHkcuDword(const wchar_t* subkey, const wchar_t* value_name, DWORD& out_val) noexcept {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD data = 0;
    DWORD size = sizeof(data);
    const LONG rc = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&data), &size);
    ::RegCloseKey(hkey);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(data)) {
        return false;
    }
    out_val = data;
    return true;
}

[[nodiscard]] bool WriteHkcuDword(const wchar_t* subkey, const wchar_t* value_name, DWORD val) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr) !=
        ERROR_SUCCESS) {
        return false;
    }
    const LONG rc = ::RegSetValueExW(
        hkey, value_name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    ::RegCloseKey(hkey);
    return rc == ERROR_SUCCESS;
}

[[nodiscard]] bool ReadHkcuString(const wchar_t* subkey, const wchar_t* value_name, std::wstring& out_str) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    LONG rc = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        ::RegCloseKey(hkey);
        return false;
    }
    std::wstring buf((bytes + sizeof(wchar_t) - 1u) / sizeof(wchar_t), L'\0');
    DWORD buf_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    rc = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &buf_bytes);
    ::RegCloseKey(hkey);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return false;
    }
    buf.resize(buf_bytes / sizeof(wchar_t));
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    out_str = std::move(buf);
    return true;
}

[[nodiscard]] bool WriteHkcuString(const wchar_t* subkey, const wchar_t* value_name, const std::wstring& val) noexcept {
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER, subkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr) !=
        ERROR_SUCCESS) {
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((val.size() + 1u) * sizeof(wchar_t));
    const LONG rc = ::RegSetValueExW(
        hkey, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()), bytes);
    ::RegCloseKey(hkey);
    return rc == ERROR_SUCCESS;
}

[[nodiscard]] std::wstring ToLowerAscii(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (const wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

[[nodiscard]] std::wstring_view TrimAsciiWhitespace(std::wstring_view s) noexcept {
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] bool ConfigContainsToken(const std::wstring& config_csv, std::wstring_view target_token) {
    const std::wstring target_lower = ToLowerAscii(TrimAsciiWhitespace(target_token));
    if (target_lower.empty()) {
        return false;
    }
    size_t pos = 0;
    while (pos <= config_csv.size()) {
        const size_t comma = config_csv.find(L',', pos);
        const std::wstring_view token = TrimAsciiWhitespace(
            (comma == std::wstring::npos)
                ? std::wstring_view(config_csv).substr(pos)
                : std::wstring_view(config_csv).substr(pos, comma - pos));
        if (ToLowerAscii(token) == target_lower) {
            return true;
        }
        if (comma == std::wstring::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

[[nodiscard]] std::wstring StripTokenFromConfig(const std::wstring& config_csv, std::wstring_view target_token) {
    const std::wstring target_lower = ToLowerAscii(TrimAsciiWhitespace(target_token));
    std::wstring rebuilt;
    size_t pos = 0;
    while (pos <= config_csv.size()) {
        const size_t comma = config_csv.find(L',', pos);
        const std::wstring_view token = TrimAsciiWhitespace(
            (comma == std::wstring::npos)
                ? std::wstring_view(config_csv).substr(pos)
                : std::wstring_view(config_csv).substr(pos, comma - pos));
        if (!token.empty() && ToLowerAscii(token) != target_lower) {
            if (!rebuilt.empty()) {
                rebuilt.push_back(L',');
            }
            rebuilt.append(token);
        }
        if (comma == std::wstring::npos) {
            break;
        }
        pos = comma + 1;
    }
    return rebuilt;
}

[[nodiscard]] bool ConfigContainsColorFiltering(const std::wstring& config_csv) {
    return ConfigContainsToken(config_csv, L"colorfiltering");
}

[[nodiscard]] std::wstring StripColorFilteringFromConfig(const std::wstring& config_csv) {
    return StripTokenFromConfig(config_csv, L"colorfiltering");
}

void TriggerAtBrokerColorFilter(bool disable_reset_transfer) noexcept {
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 16) {
        return;
    }
    std::wstring exe_path(sys_dir, len);
    if (!exe_path.empty() && exe_path.back() != L'\\') {
        exe_path.push_back(L'\\');
    }
    exe_path.append(L"AtBroker.exe");

    // IMPORTANT: Never launch bare AtBroker.exe with no arguments — that invokes
    // StartList::StartAll() and can unexpectedly start Narrator or other ATs.
    // /colorfiltershortcut applies ONLY the ColorFiltering DWM color matrix.
    std::wstring cmdline = L"\"" + exe_path + L"\" /colorfiltershortcut";
    if (disable_reset_transfer) {
        cmdline.append(L" /resettransferkeys");
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            exe_path.c_str(),
            cmdline.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi) != FALSE) {
        (void)::WaitForSingleObject(pi.hProcess, 1500);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

[[nodiscard]] std::wstring BuildSystem32Path(const wchar_t* exe_name) {
    if (exe_name == nullptr || *exe_name == L'\0') {
        return {};
    }
    wchar_t sys_dir[MAX_PATH] = {};
    const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH - 32) {
        return {};
    }
    std::wstring path(sys_dir, len);
    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path.append(exe_name);
    return path;
}

[[nodiscard]] bool System32ExeExists(const wchar_t* exe_name) noexcept {
    const std::wstring path = BuildSystem32Path(exe_name);
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] DWORD GetCurrentSessionIdSafe() noexcept {
    DWORD session_id = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &session_id) != FALSE) {
        return session_id;
    }
    return 0;
}

struct AccessibilityProcessFlags {
    bool magnifier = false;
    bool narrator = false;
    bool live_captions = false;
    bool voice_access = false;
};

[[nodiscard]] AccessibilityProcessFlags QueryRunningAccessibilityApps() noexcept {
    AccessibilityProcessFlags flags{};
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return flags;
    }

    const DWORD cur_session = GetCurrentSessionIdSafe();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            const wchar_t* name = pe.szExeFile;
            const bool is_mag = (_wcsicmp(name, kMagnifyExe) == 0);
            const bool is_nar = !is_mag && (_wcsicmp(name, kNarratorExe) == 0);
            const bool is_cap = !is_mag && !is_nar && (_wcsicmp(name, kLiveCaptionsExe) == 0);
            const bool is_va = !is_mag && !is_nar && !is_cap && (_wcsicmp(name, kVoiceAccessExe) == 0);
            if (!is_mag && !is_nar && !is_cap && !is_va) {
                continue;
            }
            DWORD proc_session = 0;
            if (::ProcessIdToSessionId(pe.th32ProcessID, &proc_session) == FALSE ||
                proc_session != cur_session) {
                continue;
            }
            if (is_mag) flags.magnifier = true;
            if (is_nar) flags.narrator = true;
            if (is_cap) flags.live_captions = true;
            if (is_va) flags.voice_access = true;
        } while (::Process32NextW(snap, &pe) != FALSE);
    }

    ::CloseHandle(snap);
    return flags;
}

[[nodiscard]] std::vector<DWORD> FindProcessIdsInCurrentSession(const wchar_t* exe_name) {
    std::vector<DWORD> pids;
    if (exe_name == nullptr || *exe_name == L'\0') {
        return pids;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return pids;
    }
    const DWORD cur_session = GetCurrentSessionIdSafe();
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) != 0) {
                continue;
            }
            DWORD proc_session = 0;
            if (::ProcessIdToSessionId(pe.th32ProcessID, &proc_session) == FALSE ||
                proc_session != cur_session) {
                continue;
            }
            pids.push_back(pe.th32ProcessID);
        } while (::Process32NextW(snap, &pe) != FALSE);
    }
    ::CloseHandle(snap);
    return pids;
}

[[nodiscard]] bool LaunchSystem32App(const wchar_t* exe_name) noexcept {
    const std::wstring path = BuildSystem32Path(exe_name);
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    LaunchRequest req{};
    req.target = path;
    req.kind = LaunchTargetKind::Win32App;
    req.show_cmd = SW_SHOWNORMAL;
    const auto res = ProcessLauncher::LaunchSync(req);
    return res.IsOk();
}

[[nodiscard]] bool CloseAppWindowsGracefully(
    const wchar_t* exe_name,
    const wchar_t* extra_match_class = nullptr) noexcept {
    const std::vector<DWORD> pids = FindProcessIdsInCurrentSession(exe_name);
    if (pids.empty()) {
        return true;
    }

    struct CollectCtx {
        const std::vector<DWORD>* pids = nullptr;
        const wchar_t* extra_class = nullptr;
        std::vector<HWND> primary_hwnds;
        std::vector<HWND> fallback_hwnds;
    };
    CollectCtx ctx{&pids, extra_match_class, {}, {}};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<CollectCtx*>(lparam);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (std::find(c->pids->begin(), c->pids->end(), pid) == c->pids->end()) {
                return TRUE;
            }
            bool class_match = false;
            if (c->extra_class != nullptr && *c->extra_class != L'\0') {
                wchar_t cls[96] = {};
                if (::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0 &&
                    _wcsicmp(cls, c->extra_class) == 0) {
                    class_match = true;
                }
            }
            if (::IsWindowVisible(hwnd) != FALSE || class_match) {
                c->primary_hwnds.push_back(hwnd);
            } else if (::GetWindow(hwnd, GW_OWNER) == nullptr) {
                c->fallback_hwnds.push_back(hwnd);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    const auto& targets = !ctx.primary_hwnds.empty() ? ctx.primary_hwnds : ctx.fallback_hwnds;
    bool sent_any = false;
    for (HWND hwnd : targets) {
        if (uiaccess::PostMessageWithFallback(hwnd, WM_CLOSE, 0, 0)) {
            sent_any = true;
        }
    }
    return sent_any;
}

[[nodiscard]] bool ReadStringFromOpenKey(HKEY hkey, const wchar_t* value_name, std::wstring& out_str) {
    DWORD type = 0;
    DWORD bytes = 0;
    LONG rc = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes < sizeof(wchar_t)) {
        return false;
    }
    std::wstring buf((bytes + sizeof(wchar_t) - 1u) / sizeof(wchar_t), L'\0');
    DWORD buf_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    rc = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &buf_bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return false;
    }
    buf.resize(buf_bytes / sizeof(wchar_t));
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    out_str = std::move(buf);
    return true;
}

[[nodiscard]] bool WriteStringToOpenKey(HKEY hkey, const wchar_t* value_name, const std::wstring& val) noexcept {
    const DWORD bytes = static_cast<DWORD>((val.size() + 1u) * sizeof(wchar_t));
    return ::RegSetValueExW(
               hkey, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()), bytes) == ERROR_SUCCESS;
}

// Windows Assistive Technology StartList (AtBroker.exe / Narrator.exe / Magnify.exe / VoiceAccess.exe)
// persists active session ATs in HKLM\...\Accessibility\Session<SessionId>\Configuration (and
// SecureConfiguration), which grants the logged-in user KEY_SET_VALUE. AccessibilityTemp\<ATName>
// uses a 2-bit protocol: bit 0 = ON/OFF, bit 1 = DIRTY (pending sync by StartList::ReadTempSettings).
// Writing plain 0 without removing the token from Session<SessionId> causes AtBroker.exe to ignore
// AccessibilityTemp (test al, 2 == 0) and relaunch the AT on the next UAC/Secure Desktop switch.
[[nodiscard]] bool RemoveAtFromCurrentSessionKey(const wchar_t* at_name, bool& out_stripped_any) noexcept {
    out_stripped_any = false;
    if (at_name == nullptr || *at_name == L'\0') {
        return true;
    }
    const DWORD session_id = GetCurrentSessionIdSafe();
    const std::wstring session_subkey =
        std::wstring(kAccessibilitySubKey) + L"\\Session" + std::to_wstring(session_id);
    HKEY hkey = nullptr;
    const LONG open_rc = ::RegOpenKeyExW(
        HKEY_LOCAL_MACHINE, session_subkey.c_str(), 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hkey);
    if (open_rc == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (open_rc != ERROR_SUCCESS) {
        return false;
    }

    bool all_ok = true;
    constexpr const wchar_t* kValueNames[] = {L"Configuration", L"SecureConfiguration"};
    for (const wchar_t* val_name : kValueNames) {
        std::wstring csv;
        if (ReadStringFromOpenKey(hkey, val_name, csv) && ConfigContainsToken(csv, at_name)) {
            const std::wstring stripped = StripTokenFromConfig(csv, at_name);
            if (WriteStringToOpenKey(hkey, val_name, stripped)) {
                out_stripped_any = true;
            } else {
                all_ok = false;
            }
        }
    }
    ::RegCloseKey(hkey);
    return all_ok;
}

[[nodiscard]] bool ClearAccessibilitySessionAndTempState(const wchar_t* at_name) noexcept {
    if (at_name == nullptr || *at_name == L'\0') {
        return false;
    }
    bool stripped_session = false;
    const bool session_ok = RemoveAtFromCurrentSessionKey(at_name, stripped_session);

    DWORD temp_val = 0;
    const bool has_temp = ReadHkcuDword(kAccessibilityTempSubKey, at_name, temp_val);
    if (session_ok) {
        // Session<N>\Configuration is already clean; sync AccessibilityTemp\<at_name> to 0 (synced OFF).
        if (has_temp && temp_val != 0) {
            (void)WriteHkcuDword(kAccessibilityTempSubKey, at_name, 0u);
            return true;
        }
        return stripped_session;
    }

    // Fallback if HKLM\...\Session<N> was not directly writable: write 2 (0b10 = OFF + DIRTY)
    // so AtBroker.exe's ReadTempSettings() removes <at_name> from Session<N> and resets it to 0.
    (void)WriteHkcuDword(kAccessibilityTempSubKey, at_name, 2u);
    return true;
}

void ClearRunningStateDwordIfSet(const wchar_t* subkey) noexcept {
    if (subkey == nullptr || *subkey == L'\0') {
        return;
    }
    DWORD val = 0;
    if (ReadHkcuDword(subkey, L"RunningState", val) && val != 0) {
        (void)WriteHkcuDword(subkey, L"RunningState", 0u);
    }
}

[[nodiscard]] bool CloseAccessibilityAppAndClearState(
    const wchar_t* exe_name,
    const wchar_t* accessibility_temp_value,
    const wchar_t* extra_match_class = nullptr,
    const wchar_t* running_state_subkey = nullptr) noexcept {
    auto clear_stale = [&]() noexcept {
        (void)ClearAccessibilitySessionAndTempState(accessibility_temp_value);
        ClearRunningStateDwordIfSet(running_state_subkey);
    };

    if (FindProcessIdsInCurrentSession(exe_name).empty()) {
        clear_stale();
        return true;
    }

    (void)CloseAppWindowsGracefully(exe_name, extra_match_class);

    for (int i = 0; i < 16; ++i) {
        if (FindProcessIdsInCurrentSession(exe_name).empty()) {
            clear_stale();
            return true;
        }
        ::Sleep(50);
    }

    const std::vector<DWORD> remaining = FindProcessIdsInCurrentSession(exe_name);
    for (DWORD pid : remaining) {
        (void)uiaccess::TerminateAccessibilityAppWithFallback(pid);
    }
    for (int i = 0; i < 10; ++i) {
        if (FindProcessIdsInCurrentSession(exe_name).empty()) {
            clear_stale();
            return true;
        }
        ::Sleep(50);
    }

    const bool gone = FindProcessIdsInCurrentSession(exe_name).empty();
    if (gone) {
        clear_stale();
    }
    return gone;
}

void ResetNarratorRunningStateIfStale(bool force_clear_screen_reader) noexcept {
    constexpr wchar_t kNarratorNoRoamSubKey[] = L"Software\\Microsoft\\Narrator\\NoRoam";
    DWORD running_state = 0;
    const bool had_stale_running_state =
        ReadHkcuDword(kNarratorNoRoamSubKey, L"RunningState", running_state) && running_state != 0;
    if (had_stale_running_state) {
        (void)WriteHkcuDword(kNarratorNoRoamSubKey, L"RunningState", 0u);
    }
    const bool had_stale_session_or_temp = ClearAccessibilitySessionAndTempState(L"narrator");
    if (force_clear_screen_reader || had_stale_running_state || had_stale_session_or_temp) {
        BOOL sr_active = FALSE;
        if (::SystemParametersInfoW(SPI_GETSCREENREADER, 0, &sr_active, 0) != FALSE && sr_active != FALSE) {
            (void)::SystemParametersInfoW(
                SPI_SETSCREENREADER, FALSE, nullptr, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE);
        }
    }
}

[[nodiscard]] bool CloseNarratorGracefully() noexcept {
    const std::vector<DWORD> pids = FindProcessIdsInCurrentSession(kNarratorExe);
    if (pids.empty()) {
        ResetNarratorRunningStateIfStale(false);
        return true;
    }

    auto belongs_to_narrator = [&](HWND hwnd) noexcept -> bool {
        if (hwnd == nullptr || !::IsWindow(hwnd)) {
            return false;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        return std::find(pids.begin(), pids.end(), pid) != pids.end();
    };

    std::vector<HWND> core_hwnds;
    auto add_unique = [&](HWND hwnd) {
        if (hwnd != nullptr &&
            belongs_to_narrator(hwnd) &&
            std::find(core_hwnds.begin(), core_hwnds.end(), hwnd) == core_hwnds.end()) {
            core_hwnds.push_back(hwnd);
        }
    };

    // 1. Direct lookup of Narrator's core HWND_MESSAGE engine window ("NarratorUIClass").
    //    CNarratorHomeWindow::WndProc handles WM_CLOSE via CleanUp() + PostQuitMessage(0),
    //    removing the tray icon and clearing AccSetRunningUtilityState.
    HWND msg_hwnd = nullptr;
    while ((msg_hwnd = ::FindWindowExW(HWND_MESSAGE, msg_hwnd, L"NarratorUIClass", nullptr)) != nullptr) {
        add_unique(msg_hwnd);
    }

    // 2. Mirror Narrator!SystemTray::ShowContextMenu's own "Exit Narrator" path:
    //    PostMessageW(GetParent(hwnd_NarratorSystemTrayWndClass), WM_CLOSE, 0, 0).
    struct TrayCtx {
        const std::vector<DWORD>* pids = nullptr;
        std::vector<HWND>* out_core = nullptr;
    };
    TrayCtx ctx{&pids, &core_hwnds};
    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<TrayCtx*>(lparam);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (std::find(c->pids->begin(), c->pids->end(), pid) == c->pids->end()) {
                return TRUE;
            }
            wchar_t cls[64] = {};
            if (::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0 &&
                _wcsicmp(cls, L"NarratorSystemTrayWndClass") == 0) {
                HWND parent = ::GetParent(hwnd);
                if (parent == nullptr) {
                    parent = ::GetWindow(hwnd, GW_OWNER);
                }
                if (parent != nullptr && ::IsWindow(parent)) {
                    DWORD parent_pid = 0;
                    ::GetWindowThreadProcessId(parent, &parent_pid);
                    if (std::find(c->pids->begin(), c->pids->end(), parent_pid) != c->pids->end() &&
                        std::find(c->out_core->begin(), c->out_core->end(), parent) == c->out_core->end()) {
                        c->out_core->push_back(parent);
                    }
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (!core_hwnds.empty()) {
        for (HWND hwnd : core_hwnds) {
            (void)uiaccess::PostMessageWithFallback(hwnd, WM_CLOSE, 0, 0);
        }
    } else {
        (void)CloseAppWindowsGracefully(kNarratorExe);
    }

    // Wait briefly for Narrator to exit gracefully after CleanUp().
    for (int i = 0; i < 16; ++i) {
        if (FindProcessIdsInCurrentSession(kNarratorExe).empty()) {
            ResetNarratorRunningStateIfStale(false);
            return true;
        }
        ::Sleep(50);
    }

    // On Win11 26H2, Narrator.exe can linger in combase!ModalLoop after CleanUp()
    // destroys NarratorUIClass. Terminate any remaining Narrator PID in this session
    // via the UIAccess helper and clear stale screen-reader state.
    const std::vector<DWORD> remaining = FindProcessIdsInCurrentSession(kNarratorExe);
    for (DWORD pid : remaining) {
        (void)uiaccess::TerminateAccessibilityAppWithFallback(pid);
    }
    for (int i = 0; i < 10; ++i) {
        if (FindProcessIdsInCurrentSession(kNarratorExe).empty()) {
            ResetNarratorRunningStateIfStale(true);
            return true;
        }
        ::Sleep(50);
    }

    const bool gone = FindProcessIdsInCurrentSession(kNarratorExe).empty();
    if (gone) {
        ResetNarratorRunningStateIfStale(true);
    }
    return gone;
}

[[nodiscard]] bool SetMonoMixViaPolicyConfig(bool enabled) noexcept {
    const HRESULT init_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool need_uninit = SUCCEEDED(init_hr);
    if (FAILED(init_hr) && init_hr != RPC_E_CHANGED_MODE) {
        return false;
    }

    void* raw_iface = nullptr;
    const HRESULT hr = ::CoCreateInstance(
        kClsidPolicyConfigClient,
        nullptr,
        CLSCTX_INPROC_SERVER | CLSCTX_INPROC_HANDLER,
        kIidPolicyConfigAccessibility,
        &raw_iface);

    bool ok = false;
    if (SUCCEEDED(hr) && raw_iface != nullptr) {
        // SettingsHandlers_Accessibility!AudioMonoMixStateSetting::SetValue invokes
        // slot 21 (vtable byte offset 0xA8 on 64-bit): HRESULT SetMonoMixState(BOOL).
        using SetMonoMixFn = HRESULT(STDMETHODCALLTYPE*)(void*, BOOL);
        auto** vtable = *reinterpret_cast<void***>(raw_iface);
        auto fn = reinterpret_cast<SetMonoMixFn>(vtable[21]);
        ok = SUCCEEDED(fn(raw_iface, enabled ? TRUE : FALSE));
        static_cast<IUnknown*>(raw_iface)->Release();
    }

    if (need_uninit) {
        ::CoUninitialize();
    }
    return ok;
}

[[nodiscard]] bool IsColorFiltersAvailable() noexcept {
    return System32ExeExists(kAtBrokerExe) && HklmSubKeyExists(kAtColorFilteringHklmSubKey);
}

[[nodiscard]] bool IsMonoAudioAvailable() noexcept {
    return HklmSubKeyExists(kPolicyConfigClsidHklmSubKey) && HklmSubKeyExists(kAudiosrvHklmSubKey);
}

[[nodiscard]] bool IsVoiceAccessAvailable(bool already_running = false) noexcept {
    if (!System32ExeExists(kVoiceAccessExe)) {
        return false;
    }
    if (already_running) {
        return true;
    }
    // VoiceAccess.exe redirects directly to Windows Settings (ms-settings:easeofaccess-speechrecognition)
    // when Voice Access has never been configured / speech model downloaded. Only expose the inline
    // toggle once Voice Access has user configuration state on this device.
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\VoiceAccess", 0, KEY_QUERY_VALUE, &hkey) !=
        ERROR_SUCCESS) {
        return false;
    }
    DWORD value_count = 0;
    const LONG res = ::RegQueryInfoKeyW(
        hkey, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &value_count, nullptr, nullptr, nullptr, nullptr);
    ::RegCloseKey(hkey);
    return res == ERROR_SUCCESS && value_count > 0;
}

[[nodiscard]] bool IsStickyKeysAvailable(bool* out_enabled = nullptr) noexcept {
    STICKYKEYS sk{};
    sk.cbSize = sizeof(sk);
    if (::SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof(sk), &sk, 0) == FALSE) {
        return false;
    }
    if ((sk.dwFlags & SKF_AVAILABLE) == 0) {
        return false;
    }
    if (out_enabled != nullptr) {
        *out_enabled = (sk.dwFlags & SKF_STICKYKEYSON) != 0;
    }
    return true;
}

} // namespace

AccessibilitySettingsSnapshot QueryAccessibilitySettings() noexcept {
    AccessibilitySettingsSnapshot snap{};

    STICKYKEYS sk{};
    sk.cbSize = sizeof(sk);
    if (::SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof(sk), &sk, 0) != FALSE) {
        snap.sticky_keys_on = (sk.dwFlags & SKF_STICKYKEYSON) != 0;
        snap.sticky_keys_hotkey = (sk.dwFlags & SKF_HOTKEYACTIVE) != 0;
        snap.sticky_keys_audible = (sk.dwFlags & SKF_AUDIBLEFEEDBACK) != 0;
    }

    FILTERKEYS fk{};
    fk.cbSize = sizeof(fk);
    if (::SystemParametersInfoW(SPI_GETFILTERKEYS, sizeof(fk), &fk, 0) != FALSE) {
        snap.filter_keys_on = (fk.dwFlags & FKF_FILTERKEYSON) != 0;
        snap.filter_keys_hotkey = (fk.dwFlags & FKF_HOTKEYACTIVE) != 0;
    }

    TOGGLEKEYS tk{};
    tk.cbSize = sizeof(tk);
    if (::SystemParametersInfoW(SPI_GETTOGGLEKEYS, sizeof(tk), &tk, 0) != FALSE) {
        snap.toggle_keys_on = (tk.dwFlags & TKF_TOGGLEKEYSON) != 0;
        snap.toggle_keys_hotkey = (tk.dwFlags & TKF_HOTKEYACTIVE) != 0;
    }

    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) != FALSE) {
        snap.high_contrast_on = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
        snap.high_contrast_hotkey = (hc.dwFlags & HCF_HOTKEYACTIVE) != 0;
    }

    DWORD cf_hotkey = 0;
    if (ReadHkcuDword(kColorFilteringSubKey, L"HotkeyEnabled", cf_hotkey)) {
        snap.color_filter_hotkey = (cf_hotkey != 0);
    }

    DWORD cf_active = 0;
    if (ReadHkcuDword(kColorFilteringSubKey, L"Active", cf_active) && cf_active != 0) {
        snap.color_filter_active = true;
    } else {
        std::wstring at_config;
        if (ReadHkcuString(kAccessibilitySubKey, L"Configuration", at_config) &&
            ConfigContainsColorFiltering(at_config)) {
            snap.color_filter_active = true;
        }
    }

    return snap;
}

bool SetStickyKeysOptions(bool enabled, bool hotkey_active, bool audible_feedback) noexcept {
    STICKYKEYS sk{};
    sk.cbSize = sizeof(sk);
    if (::SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof(sk), &sk, 0) == FALSE) {
        return false;
    }
    auto set_bit = [&](DWORD bit, bool on) noexcept {
        if (on) {
            sk.dwFlags |= bit;
        } else {
            sk.dwFlags &= ~bit;
        }
    };
    set_bit(SKF_STICKYKEYSON, enabled);
    set_bit(SKF_HOTKEYACTIVE, hotkey_active);
    set_bit(SKF_AUDIBLEFEEDBACK, audible_feedback);
    return ::SystemParametersInfoW(
               SPI_SETSTICKYKEYS, sizeof(sk), &sk, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetFilterKeysOptions(bool enabled, bool hotkey_active) noexcept {
    FILTERKEYS fk{};
    fk.cbSize = sizeof(fk);
    if (::SystemParametersInfoW(SPI_GETFILTERKEYS, sizeof(fk), &fk, 0) == FALSE) {
        return false;
    }
    auto set_bit = [&](DWORD bit, bool on) noexcept {
        if (on) {
            fk.dwFlags |= bit;
        } else {
            fk.dwFlags &= ~bit;
        }
    };
    set_bit(FKF_FILTERKEYSON, enabled);
    set_bit(FKF_HOTKEYACTIVE, hotkey_active);
    return ::SystemParametersInfoW(
               SPI_SETFILTERKEYS, sizeof(fk), &fk, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetToggleKeysOptions(bool enabled, bool hotkey_active) noexcept {
    TOGGLEKEYS tk{};
    tk.cbSize = sizeof(tk);
    if (::SystemParametersInfoW(SPI_GETTOGGLEKEYS, sizeof(tk), &tk, 0) == FALSE) {
        return false;
    }
    auto set_bit = [&](DWORD bit, bool on) noexcept {
        if (on) {
            tk.dwFlags |= bit;
        } else {
            tk.dwFlags &= ~bit;
        }
    };
    set_bit(TKF_TOGGLEKEYSON, enabled);
    set_bit(TKF_HOTKEYACTIVE, hotkey_active);
    return ::SystemParametersInfoW(
               SPI_SETTOGGLEKEYS, sizeof(tk), &tk, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetHighContrastHotkeyActive(bool hotkey_active) noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) == FALSE) {
        return false;
    }
    // Strictly touch ONLY HCF_HOTKEYACTIVE (0x04); never alter HCF_HIGHCONTRASTON (0x01).
    // Include HCF_OPTION_NOTHEMECHANGE so toggling the hotkey never triggers a desktop-wide
    // WM_THEMECHANGED broadcast.
    if (hotkey_active) {
        hc.dwFlags |= HCF_HOTKEYACTIVE;
    } else {
        hc.dwFlags &= ~HCF_HOTKEYACTIVE;
    }
    hc.dwFlags |= HCF_OPTION_NOTHEMECHANGE;
    return ::SystemParametersInfoW(
               SPI_SETHIGHCONTRAST, sizeof(hc), &hc, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetColorFilterHotkeyEnabled(bool hotkey_enabled) noexcept {
    return WriteHkcuDword(kColorFilteringSubKey, L"HotkeyEnabled", hotkey_enabled ? 1u : 0u);
}

bool DisableColorFilterNow() noexcept {
    const bool ok = WriteHkcuDword(kColorFilteringSubKey, L"Active", 0u);
    std::wstring at_config;
    if (ReadHkcuString(kAccessibilitySubKey, L"Configuration", at_config) &&
        ConfigContainsColorFiltering(at_config)) {
        (void)WriteHkcuString(
            kAccessibilitySubKey, L"Configuration", StripColorFilteringFromConfig(at_config));
    }
    (void)ClearAccessibilitySessionAndTempState(L"colorfiltering");
    TriggerAtBrokerColorFilter(true);
    return ok;
}

bool SetColorFilterActive(bool enabled) noexcept {
    if (!enabled) {
        return DisableColorFilterNow();
    }
    DWORD existing_type = 0;
    if (!ReadHkcuDword(kColorFilteringSubKey, L"FilterType", existing_type)) {
        // Default to Grayscale (0) when Color Filtering has never been configured yet.
        (void)WriteHkcuDword(kColorFilteringSubKey, L"FilterType", 0u);
    }
    if (!WriteHkcuDword(kColorFilteringSubKey, L"Active", 1u)) {
        return false;
    }
    std::wstring at_config;
    (void)ReadHkcuString(kAccessibilitySubKey, L"Configuration", at_config);
    if (!ConfigContainsColorFiltering(at_config)) {
        if (!at_config.empty()) {
            at_config.push_back(L',');
        }
        at_config.append(L"colorfiltering");
        (void)WriteHkcuString(kAccessibilitySubKey, L"Configuration", at_config);
    }
    TriggerAtBrokerColorFilter(false);
    return true;
}

bool ToggleColorFilterIfHotkeyEnabled(bool* out_new_active) noexcept {
    const auto snap = QueryAccessibilitySettings();
    if (!snap.color_filter_hotkey) {
        return false;
    }
    const bool next_active = !snap.color_filter_active;
    const bool ok = SetColorFilterActive(next_active);
    if (ok && out_new_active != nullptr) {
        *out_new_active = next_active;
    }
    return ok;
}

bool SetMonoAudioEnabled(bool enabled) noexcept {
    if (SetMonoMixViaPolicyConfig(enabled)) {
        return true;
    }
    if (!WriteHkcuDword(kMultimediaAudioSubKey, kMonoAudioValueName, enabled ? 1u : 0u)) {
        return false;
    }
    DWORD_PTR result = 0;
    (void)::SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(kMultimediaAudioSubKey),
        SMTO_ABORTIFHUNG,
        300,
        &result);
    return true;
}

bool HasAnyQuickAccessibilityFeature() noexcept {
    return System32ExeExists(kMagnifyExe) ||
           IsColorFiltersAvailable() ||
           System32ExeExists(kNarratorExe) ||
           IsMonoAudioAvailable() ||
           System32ExeExists(kLiveCaptionsExe) ||
           IsStickyKeysAvailable() ||
           IsVoiceAccessAvailable();
}

QuickAccessibilitySnapshot QueryQuickAccessibilitySnapshot() noexcept {
    QuickAccessibilitySnapshot snap{};
    const AccessibilityProcessFlags running = QueryRunningAccessibilityApps();

    snap.magnifier.available = System32ExeExists(kMagnifyExe);
    snap.magnifier.enabled = snap.magnifier.available && running.magnifier;

    snap.narrator.available = System32ExeExists(kNarratorExe);
    snap.narrator.enabled = snap.narrator.available && running.narrator;

    snap.live_captions.available = System32ExeExists(kLiveCaptionsExe);
    snap.live_captions.enabled = snap.live_captions.available && running.live_captions;

    snap.voice_access.available = IsVoiceAccessAvailable(running.voice_access);
    snap.voice_access.enabled = snap.voice_access.available && running.voice_access;

    snap.color_filters.available = IsColorFiltersAvailable();
    if (snap.color_filters.available) {
        DWORD cf_active = 0;
        bool cf_on = (ReadHkcuDword(kColorFilteringSubKey, L"Active", cf_active) && cf_active != 0);
        if (!cf_on) {
            std::wstring at_config;
            if (ReadHkcuString(kAccessibilitySubKey, L"Configuration", at_config) &&
                ConfigContainsColorFiltering(at_config)) {
                cf_on = true;
            }
        }
        snap.color_filters.enabled = cf_on;
    }

    snap.mono_audio.available = IsMonoAudioAvailable();
    if (snap.mono_audio.available) {
        DWORD mono_val = 0;
        snap.mono_audio.enabled =
            ReadHkcuDword(kMultimediaAudioSubKey, kMonoAudioValueName, mono_val) && mono_val != 0;
    }

    bool sticky_on = false;
    snap.sticky_keys.available = IsStickyKeysAvailable(&sticky_on);
    snap.sticky_keys.enabled = snap.sticky_keys.available && sticky_on;

    return snap;
}

bool SetQuickAccessibilityFeature(QuickAccessibilityFeature feature, bool enabled) noexcept {
    switch (feature) {
        case QuickAccessibilityFeature::Magnifier:
            if (enabled) {
                return LaunchSystem32App(kMagnifyExe);
            }
            return CloseAccessibilityAppAndClearState(
                kMagnifyExe, L"magnifierpane", L"MagUIClass", kScreenMagnifierSubKey);

        case QuickAccessibilityFeature::ColorFilters:
            return SetColorFilterActive(enabled);

        case QuickAccessibilityFeature::Narrator:
            if (enabled) {
                return LaunchSystem32App(kNarratorExe);
            }
            return CloseNarratorGracefully();

        case QuickAccessibilityFeature::MonoAudio:
            return SetMonoAudioEnabled(enabled);

        case QuickAccessibilityFeature::LiveCaptions:
            if (enabled) {
                return LaunchSystem32App(kLiveCaptionsExe);
            }
            return CloseAccessibilityAppAndClearState(kLiveCaptionsExe, L"LiveCaptions");

        case QuickAccessibilityFeature::StickyKeys: {
            STICKYKEYS sk{};
            sk.cbSize = sizeof(sk);
            if (::SystemParametersInfoW(SPI_GETSTICKYKEYS, sizeof(sk), &sk, 0) == FALSE) {
                return false;
            }
            if (enabled) {
                sk.dwFlags |= SKF_STICKYKEYSON;
            } else {
                sk.dwFlags &= ~SKF_STICKYKEYSON;
            }
            return ::SystemParametersInfoW(
                       SPI_SETSTICKYKEYS, sizeof(sk), &sk, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
        }

        case QuickAccessibilityFeature::VoiceAccess:
            if (enabled) {
                return LaunchSystem32App(kVoiceAccessExe);
            }
            return CloseAccessibilityAppAndClearState(kVoiceAccessExe, L"voiceaccess");
    }
    return false;
}

KeyboardAndMouseExtraSnapshot QueryKeyboardAndMouseExtras() noexcept {
    KeyboardAndMouseExtraSnapshot snap{};

    const UINT dbl = ::GetDoubleClickTime();
    if (dbl >= 100u && dbl <= 2000u) {
        snap.double_click_time_ms = dbl;
    }

    int kbd_delay = 1;
    if (::SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &kbd_delay, 0) != FALSE) {
        snap.keyboard_delay = static_cast<uint32_t>(std::clamp(kbd_delay, 0, 3));
    }

    DWORD kbd_speed = 31u;
    if (::SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &kbd_speed, 0) != FALSE) {
        snap.keyboard_speed = std::clamp<uint32_t>(kbd_speed, 0u, 31u);
    }

    std::wstring blink_str;
    bool parsed_reg = false;
    if (ReadHkcuString(kDesktopSubKey, L"CursorBlinkRate", blink_str) && !blink_str.empty()) {
        try {
            const int val = std::stoi(blink_str);
            if (val < 0) {
                snap.caret_blink_rate_ms = -1;
                parsed_reg = true;
            } else if (val >= 100 && val <= 2000) {
                snap.caret_blink_rate_ms = val;
                parsed_reg = true;
            }
        } catch (...) {
        }
    }
    if (!parsed_reg) {
        const UINT live = ::GetCaretBlinkTime();
        if (live == INFINITE || live == 0u) {
            snap.caret_blink_rate_ms = -1;
        } else {
            snap.caret_blink_rate_ms = static_cast<int32_t>(std::clamp<UINT>(live, 200u, 1200u));
        }
    }

    return snap;
}

bool SetMouseDoubleClickTimeMs(uint32_t ms) noexcept {
    const UINT clamped = std::clamp<UINT>(ms, 200u, 900u);
    return ::SystemParametersInfoW(
               SPI_SETDOUBLECLICKTIME, clamped, nullptr, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetKeyboardRepeatDelay(uint32_t delay_0_to_3) noexcept {
    const UINT clamped = std::clamp<UINT>(delay_0_to_3, 0u, 3u);
    return ::SystemParametersInfoW(
               SPI_SETKEYBOARDDELAY, clamped, nullptr, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetKeyboardRepeatSpeed(uint32_t speed_0_to_31) noexcept {
    const UINT clamped = std::clamp<UINT>(speed_0_to_31, 0u, 31u);
    return ::SystemParametersInfoW(
               SPI_SETKEYBOARDSPEED, clamped, nullptr, SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetCaretBlinkRateMs(int32_t ms_or_neg1) noexcept {
    bool live_ok = false;
    bool reg_ok = false;
    if (ms_or_neg1 < 0) {
        live_ok = (::SetCaretBlinkTime(INFINITE) != FALSE);
        reg_ok = WriteHkcuString(kDesktopSubKey, L"CursorBlinkRate", L"-1");
    } else {
        const int32_t clamped = std::clamp(ms_or_neg1, 200, 1200);
        live_ok = (::SetCaretBlinkTime(static_cast<UINT>(clamped)) != FALSE);
        reg_ok = WriteHkcuString(kDesktopSubKey, L"CursorBlinkRate", std::to_wstring(clamped));
    }
    DWORD_PTR result = 0;
    (void)::SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"Control Panel\\Desktop"),
        SMTO_ABORTIFHUNG,
        500,
        &result);
    return live_ok && reg_ok;
}

} // namespace liteshell::os
