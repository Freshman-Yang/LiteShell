#pragma once

#include <windows.h>
#include <objbase.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#ifdef _MSC_VER
#pragma comment(lib, "setupapi.lib")
#endif

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "common/Constants.h"

namespace liteshell::ime_compat {

namespace detail {

struct BuiltinTsf3ImeSpec {
    const wchar_t* id;
    const wchar_t* tip_clsid;
    const wchar_t* profile_guid;
    const wchar_t* override_subkey;
    const wchar_t* override_value;
    const wchar_t* policy_subkey;
    const wchar_t* policy_value;
};

inline constexpr GUID kGuidDevInterfaceKeyboard = {
    0x884b96c3u,
    0x56efu,
    0x11d1u,
    {0xbc, 0x8c, 0x00, 0xa0, 0xc9, 0x14, 0x05, 0xdd},
};

inline constexpr CLSID kClsidUiHostNoLaunch = {
    0x4ce576fau,
    0x83dcu,
    0x4f88u,
    {0x95, 0x1c, 0x9d, 0x07, 0x82, 0xb4, 0xe3, 0x76},
};

inline constexpr IID kIidTipInvocation = {
    0x37c994e7u,
    0x432bu,
    0x4834u,
    {0xa2, 0xf7, 0xdc, 0xe1, 0xf1, 0x3b, 0x83, 0x4b},
};

struct ITipInvocationCompat : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Toggle(HWND hwnd) = 0;
};

inline constexpr wchar_t kTsf3OverrideRootSubKey[] =
    L"Software\\Microsoft\\Input\\TSF\\Tsf3Override";
inline constexpr wchar_t kTsf3OverridePrefixWithSlash[] =
    L"Software\\Microsoft\\Input\\TSF\\Tsf3Override\\";
inline constexpr wchar_t kCtfTipRootPrefix[] =
    L"Software\\Microsoft\\CTF\\TIP\\";
inline constexpr wchar_t kUserProfileIntlSubKey[] =
    L"Control Panel\\International\\User Profile";
inline constexpr wchar_t kWinlogonSubKey[] =
    L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";
inline constexpr wchar_t kChsSettingsSubKey[] =
    L"Software\\Microsoft\\InputMethod\\Settings\\CHS";
inline constexpr wchar_t kMicrosoftInputSubKey[] =
    L"Software\\Microsoft\\Input";
inline constexpr wchar_t kTouchKeyboardSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\TouchKeyboard";
inline constexpr wchar_t kTabletTipSubKey[] =
    L"Software\\Microsoft\\TabletTip\\1.7";
inline constexpr wchar_t kPriorityControlSubKey[] =
    L"SYSTEM\\CurrentControlSet\\Control\\PriorityControl";
inline constexpr wchar_t kTabTipIfeoSubKey[] =
    L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Image File Execution Options\\TabTip.exe";
inline constexpr wchar_t kTabTipExePath[] =
    L"C:\\Program Files\\Common Files\\microsoft shared\\ink\\TabTip.exe";
inline constexpr wchar_t kGenericPolicyValueName[] = L"ConfigureImeVersion";
inline constexpr wchar_t kDummyNotifyValueName[] = L"DummyValue";

// Backup metadata value names under HKCU\Software\LiteShell\ImeCompat\<id>
inline constexpr wchar_t kBackupSubKeyValue[] = L"SubKey";
inline constexpr wchar_t kBackupValueNameValue[] = L"ValueName";
inline constexpr wchar_t kBackupTipClsidValue[] = L"TipClsid";
inline constexpr wchar_t kBackupHadSubKeyValue[] = L"HadSubKey";
inline constexpr wchar_t kBackupHadValueValue[] = L"HadValue";
inline constexpr wchar_t kBackupValueTypeValue[] = L"ValueType";
inline constexpr wchar_t kBackupOriginalDataValue[] = L"OriginalData";
inline constexpr wchar_t kBackupOriginalStrDataValue[] = L"OriginalStrData";

// Scoped strictly to Simplified Chinese built-in Microsoft IMEs (matching LiteShell zh-CN / en-US support;
// both run out-of-process via ChsIME.exe LocalServer32 without injecting legacy in-proc TIP DLLs).
inline constexpr BuiltinTsf3ImeSpec kBuiltinTsf3Imes[] = {
    // Simplified Chinese - Microsoft Pinyin
    {
        L"CHS_Pinyin",
        L"{81D4E9C9-1D3B-41BC-9E6C-4B40BF79E35E}",
        L"{FA550B04-5AD7-411F-A5AC-CA038EC515D7}",
        L"Software\\Microsoft\\Input\\TSF\\Tsf3Override\\{81d4e9c9-1d3b-41bc-9e6c-4b40bf79e35e}",
        L"NoTsf3Override2",
        L"Software\\Policies\\Microsoft\\InputMethod\\Settings\\CHS",
        L"ConfigureSimplifiedChineseIMEVersion",
    },
    // Simplified Chinese - Microsoft Wubi
    {
        L"CHS_Wubi",
        L"{6A498709-E00B-4C45-A018-8F9E4081AE40}",
        L"{82590C13-F4DD-44F4-BA1D-8667246FDF8E}",
        L"Software\\Microsoft\\Input\\TSF\\Tsf3Override\\{6a498709-e00b-4c45-a018-8f9e4081ae40}",
        L"NoTsf3Override2",
        L"Software\\Policies\\Microsoft\\InputMethod\\Settings\\CHS",
        L"ConfigureSimplifiedChineseIMEVersion",
    },
};

[[nodiscard]] inline constexpr wchar_t AsciiLowerW(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

[[nodiscard]] inline constexpr bool StartsWithAsciiIgnoreCaseW(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (AsciiLowerW(str[i]) != AsciiLowerW(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline constexpr bool ContainsAsciiIgnoreCaseW(
    std::wstring_view haystack,
    std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t pos = 0; pos <= limit; ++pos) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (AsciiLowerW(haystack[pos + j]) != AsciiLowerW(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool ReadRegStringSafe(
    HKEY key,
    const wchar_t* value_name,
    std::wstring& out_str) noexcept {
    out_str.clear();
    if (key == nullptr) {
        return false;
    }
    wchar_t buf[512]{};
    DWORD cb = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    const LSTATUS st = ::RegQueryValueExW(
        key,
        value_name,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(buf),
        &cb);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return false;
    }
    buf[std::size(buf) - 1] = L'\0';
    out_str.assign(buf);
    return !out_str.empty();
}

[[nodiscard]] inline bool ReadRegDwordSafe(
    HKEY key,
    const wchar_t* value_name,
    DWORD& out_val) noexcept {
    out_val = 0;
    if (key == nullptr) {
        return false;
    }
    DWORD val = 0;
    DWORD cb = sizeof(val);
    DWORD type = 0;
    if (::RegQueryValueExW(
            key,
            value_name,
            nullptr,
            &type,
            reinterpret_cast<LPBYTE>(&val),
            &cb) != ERROR_SUCCESS ||
        type != REG_DWORD ||
        cb != sizeof(DWORD)) {
        return false;
    }
    out_val = val;
    return true;
}

inline void EnumSubKeyNames(HKEY parent, std::vector<std::wstring>& out_names) noexcept {
    out_names.clear();
    if (parent == nullptr) {
        return;
    }
    for (DWORD idx = 0;; ++idx) {
        wchar_t name_buf[256]{};
        DWORD name_cch = static_cast<DWORD>(std::size(name_buf));
        if (::RegEnumKeyExW(
                parent,
                idx,
                name_buf,
                &name_cch,
                nullptr,
                nullptr,
                nullptr,
                nullptr) != ERROR_SUCCESS) {
            break;
        }
        out_names.emplace_back(name_buf, name_cch);
    }
}

[[nodiscard]] inline bool IsPolicyConfiguredInRoot(
    HKEY root_key,
    const wchar_t* policy_subkey,
    const wchar_t* policy_value) noexcept {
    if (root_key == nullptr || policy_subkey == nullptr || policy_subkey[0] == L'\0') {
        return false;
    }
    HKEY hpol = nullptr;
    const REGSAM access = (root_key == HKEY_LOCAL_MACHINE)
                              ? (KEY_QUERY_VALUE | KEY_WOW64_64KEY)
                              : KEY_QUERY_VALUE;
    if (::RegOpenKeyExW(
            root_key,
            policy_subkey,
            0,
            access,
            &hpol) != ERROR_SUCCESS) {
        return false;
    }

    DWORD val = 0;
    bool configured = false;
    // Policy values 1 (force Legacy) or 2 (force TSF3) both supersede HKCU Tsf3Override.
    if (policy_value != nullptr && policy_value[0] != L'\0' &&
        ReadRegDwordSafe(hpol, policy_value, val) && (val == 1u || val == 2u)) {
        configured = true;
    } else if (ReadRegDwordSafe(hpol, kGenericPolicyValueName, val) && (val == 1u || val == 2u)) {
        configured = true;
    }

    ::RegCloseKey(hpol);
    return configured;
}

[[nodiscard]] inline bool IsPolicyConfiguredForUser(
    HKEY user_root,
    const wchar_t* policy_subkey,
    const wchar_t* policy_value) noexcept {
    return IsPolicyConfiguredInRoot(HKEY_LOCAL_MACHINE, policy_subkey, policy_value) ||
           IsPolicyConfiguredInRoot(user_root, policy_subkey, policy_value);
}

// Inspects active user input methods from HKCU\Control Panel\International\User Profile
// (authoritative source for Get-WinUserLanguageList), falling back to CTF\TIP LanguageProfile
// only if User Profile has no TIP entries populated at all.
struct UserEnabledTipEntry {
    std::wstring value_name;
};

[[nodiscard]] inline std::vector<UserEnabledTipEntry> CollectUserProfileEnabledTips(
    HKEY user_root,
    bool& out_has_user_profile_tips) noexcept {
    out_has_user_profile_tips = false;
    std::vector<UserEnabledTipEntry> result;
    if (user_root == nullptr) {
        return result;
    }

    HKEY hup = nullptr;
    if (::RegOpenKeyExW(
            user_root,
            kUserProfileIntlSubKey,
            0,
            KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS,
            &hup) != ERROR_SUCCESS) {
        return result;
    }

    // Prefer active language tags listed in REG_MULTI_SZ "Languages" so removed languages
    // whose stale subkeys were left behind are ignored.
    std::vector<std::wstring> lang_subkeys;
    DWORD multi_cb = 0;
    DWORD multi_type = 0;
    if (::RegQueryValueExW(hup, L"Languages", nullptr, &multi_type, nullptr, &multi_cb) ==
            ERROR_SUCCESS &&
        multi_type == REG_MULTI_SZ && multi_cb >= sizeof(wchar_t) && multi_cb <= 16384u) {
        std::vector<wchar_t> buf((multi_cb / sizeof(wchar_t)) + 2u, L'\0');
        DWORD read_cb = multi_cb;
        if (::RegQueryValueExW(
                hup,
                L"Languages",
                nullptr,
                &multi_type,
                reinterpret_cast<LPBYTE>(buf.data()),
                &read_cb) == ERROR_SUCCESS &&
            multi_type == REG_MULTI_SZ) {
            const wchar_t* p = buf.data();
            const wchar_t* end = buf.data() + (read_cb / sizeof(wchar_t));
            while (p < end && *p != L'\0') {
                std::wstring_view sv(p);
                lang_subkeys.emplace_back(sv);
                p += sv.size() + 1u;
            }
        }
    }

    if (lang_subkeys.empty()) {
        EnumSubKeyNames(hup, lang_subkeys);
    }

    for (const auto& lang : lang_subkeys) {
        HKEY hlang = nullptr;
        if (::RegOpenKeyExW(hup, lang.c_str(), 0, KEY_QUERY_VALUE, &hlang) != ERROR_SUCCESS) {
            continue;
        }
        for (DWORD idx = 0;; ++idx) {
            wchar_t val_name[256]{};
            DWORD val_name_cch = static_cast<DWORD>(std::size(val_name));
            DWORD val_type = 0;
            BYTE data_buf[16]{};
            DWORD data_cb = sizeof(data_buf);
            const LSTATUS st = ::RegEnumValueW(
                hlang,
                idx,
                val_name,
                &val_name_cch,
                nullptr,
                &val_type,
                data_buf,
                &data_cb);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st != ERROR_SUCCESS) {
                continue;
            }
            const std::wstring_view name_sv(val_name, val_name_cch);
            // InputMethodTips entries have format "<LANGID>:{<TIP_CLSID>}{<PROFILE_GUID>}" or "<LANGID>:<KLID>"
            if (name_sv.find(L':') != std::wstring_view::npos && val_type == REG_DWORD &&
                data_cb == sizeof(DWORD)) {
                DWORD seq = 0;
                std::memcpy(&seq, data_buf, sizeof(DWORD));
                if (seq != 0) {
                    out_has_user_profile_tips = true;
                    if (name_sv.find(L'{') != std::wstring_view::npos) {
                        result.push_back(UserEnabledTipEntry{std::wstring(name_sv)});
                    }
                }
            }
        }
        ::RegCloseKey(hlang);
    }

    ::RegCloseKey(hup);
    return result;
}

[[nodiscard]] inline bool IsTipEnabledInCtfRegistry(
    HKEY user_root,
    const wchar_t* tip_clsid,
    const wchar_t* profile_guid) noexcept {
    if (user_root == nullptr || tip_clsid == nullptr || tip_clsid[0] == L'\0' ||
        profile_guid == nullptr || profile_guid[0] == L'\0') {
        return false;
    }

    std::wstring lp_path(kCtfTipRootPrefix);
    lp_path += tip_clsid;
    lp_path += L"\\LanguageProfile";

    HKEY hlp = nullptr;
    if (::RegOpenKeyExW(
            user_root,
            lp_path.c_str(),
            0,
            KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE,
            &hlp) != ERROR_SUCCESS) {
        return false;
    }

    std::vector<std::wstring> lang_keys;
    EnumSubKeyNames(hlp, lang_keys);

    bool enabled = false;
    for (const auto& lk : lang_keys) {
        const std::wstring prof_sub = lk + L"\\" + profile_guid;
        HKEY hprof = nullptr;
        if (::RegOpenKeyExW(hlp, prof_sub.c_str(), 0, KEY_QUERY_VALUE, &hprof) == ERROR_SUCCESS) {
            DWORD en = 0;
            if (ReadRegDwordSafe(hprof, L"Enable", en) && en == 1u) {
                enabled = true;
            }
            ::RegCloseKey(hprof);
        }
        if (enabled) {
            break;
        }
    }

    ::RegCloseKey(hlp);
    return enabled;
}

[[nodiscard]] inline bool IsImeEnabledForUser(
    HKEY user_root,
    const BuiltinTsf3ImeSpec& spec,
    const std::vector<UserEnabledTipEntry>& up_tips,
    bool has_user_profile_tips) noexcept {
    if (has_user_profile_tips) {
        for (const auto& entry : up_tips) {
            if (ContainsAsciiIgnoreCaseW(entry.value_name, spec.tip_clsid) &&
                ContainsAsciiIgnoreCaseW(entry.value_name, spec.profile_guid)) {
                return true;
            }
        }
        return false;
    }
    return IsTipEnabledInCtfRegistry(user_root, spec.tip_clsid, spec.profile_guid);
}

inline void ToggleDummyNotifyValueAtKey(HKEY user_root, const wchar_t* sub_key, bool create_if_missing) noexcept {
    if (user_root == nullptr || sub_key == nullptr || sub_key[0] == L'\0') {
        return;
    }
    HKEY hkey = nullptr;
    LSTATUS st = ERROR_FILE_NOT_FOUND;
    if (create_if_missing) {
        DWORD disp = 0;
        st = ::RegCreateKeyExW(
            user_root,
            sub_key,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hkey,
            &disp);
    } else {
        st = ::RegOpenKeyExW(user_root, sub_key, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hkey);
    }
    if (st != ERROR_SUCCESS || hkey == nullptr) {
        return;
    }

    DWORD cur = 0;
    (void)ReadRegDwordSafe(hkey, kDummyNotifyValueName, cur);
    const DWORD next = (cur == 0u) ? 1u : 0u;
    (void)::RegSetValueExW(
        hkey,
        kDummyNotifyValueName,
        0,
        REG_DWORD,
        reinterpret_cast<const BYTE*>(&next),
        sizeof(next));
    ::RegCloseKey(hkey);
}

inline void DeleteKeyIfCompletelyEmpty(HKEY root, const wchar_t* sub_key) noexcept {
    if (root == nullptr || sub_key == nullptr || sub_key[0] == L'\0') {
        return;
    }
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, sub_key, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return;
    }
    DWORD subkey_count = 0;
    DWORD value_count = 0;
    const bool is_empty =
        (::RegQueryInfoKeyW(
             hkey,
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
         subkey_count == 0u &&
         value_count == 0u);
    ::RegCloseKey(hkey);

    if (is_empty) {
        (void)::RegDeleteKeyW(root, sub_key);
    }
}

inline void BroadcastTsf3OverrideLiveChange() noexcept {
    HMODULE hmsctf = ::LoadLibraryExW(L"msctf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hmsctf == nullptr) {
        return;
    }
    using FnTfPostAllThreadMsg = HRESULT(WINAPI*)(DWORD, DWORD);
    const auto fn_post = reinterpret_cast<FnTfPostAllThreadMsg>(
        ::GetProcAddress(hmsctf, "TF_PostAllThreadMsg"));
    if (fn_post != nullptr) {
        // 0x17 = TSF3 override changed (re-evaluates IsTsf3EnabledForTip in-place across threads)
        // 0x02 = TIP configuration refreshed
        (void)fn_post(0x17u, 0u);
        (void)fn_post(0x02u, 0u);
    }
    ::FreeLibrary(hmsctf);
}

inline void EnsureCtfmonRunningInCurrentSession() noexcept {
    DWORD self_session = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &self_session) == FALSE) {
        return;
    }

    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        bool alive = false;
        if (::Process32FirstW(snap, &pe) != FALSE) {
            do {
                if (::_wcsicmp(pe.szExeFile, L"ctfmon.exe") == 0) {
                    DWORD sess = 0;
                    if (::ProcessIdToSessionId(pe.th32ProcessID, &sess) == FALSE ||
                        sess == self_session) {
                        alive = true;
                        break;
                    }
                }
            } while (::Process32NextW(snap, &pe) != FALSE);
        }
        ::CloseHandle(snap);
        if (alive) {
            return;
        }
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (len == 0 || len >= std::size(sys_dir)) {
        return;
    }
    const std::filesystem::path ctfmon_exe = std::filesystem::path(sys_dir) / L"ctfmon.exe";
    std::wstring cmd = L"\"" + ctfmon_exe.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            ctfmon_exe.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            sys_dir,
            &si,
            &pi) != FALSE) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

[[nodiscard]] inline constexpr bool EqualsAsciiIgnoreCaseW(
    std::wstring_view a,
    std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLowerW(a[i]) != AsciiLowerW(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool IsProcessRunningInCurrentSession(const wchar_t* proc_name) noexcept {
    if (proc_name == nullptr || proc_name[0] == L'\0') {
        return false;
    }
    DWORD self_session = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &self_session) == FALSE) {
        return false;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (::_wcsicmp(pe.szExeFile, proc_name) == 0) {
                DWORD sess = 0;
                if (::ProcessIdToSessionId(pe.th32ProcessID, &sess) == FALSE ||
                    sess == self_session) {
                    found = true;
                    break;
                }
            }
        } while (::Process32NextW(snap, &pe) != FALSE);
    }
    ::CloseHandle(snap);
    return found;
}

inline std::mutex& TouchKeyboardOpMutex() noexcept {
    static std::mutex s_mutex;
    return s_mutex;
}

[[nodiscard]] inline std::wstring ResolveTabTipExePath() noexcept {
    try {
        PWSTR common_files = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_ProgramFilesCommon, 0, nullptr, &common_files)) &&
            common_files != nullptr) {
            std::wstring path(common_files);
            ::CoTaskMemFree(common_files);
            if (!path.empty() && path.back() != L'\\') {
                path.push_back(L'\\');
            }
            path += L"microsoft shared\\ink\\TabTip.exe";
            return path;
        }
        if (common_files != nullptr) {
            ::CoTaskMemFree(common_files);
        }
    } catch (...) {
    }
    return std::wstring(kTabTipExePath);
}

inline bool TerminateProcessesInCurrentSession(const wchar_t* proc_name) noexcept {
    if (proc_name == nullptr || proc_name[0] == L'\0') {
        return true;
    }
    DWORD self_session = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &self_session) == FALSE) {
        return false;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool all_terminated = true;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe) != FALSE) {
        do {
            if (::_wcsicmp(pe.szExeFile, proc_name) == 0) {
                DWORD sess = 0;
                if (::ProcessIdToSessionId(pe.th32ProcessID, &sess) != FALSE &&
                    sess != self_session) {
                    continue;
                }
                HANDLE hproc = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (hproc != nullptr) {
                    const BOOL ok = ::TerminateProcess(hproc, 0);
                    if (ok != FALSE) {
                        (void)::WaitForSingleObject(hproc, 500);
                    } else {
                        DWORD exit_code = 0;
                        if (::GetExitCodeProcess(hproc, &exit_code) == FALSE || exit_code == STILL_ACTIVE) {
                            all_terminated = false;
                        }
                    }
                    ::CloseHandle(hproc);
                } else {
                    all_terminated = false;
                }
            }
        } while (::Process32NextW(snap, &pe) != FALSE);
    }
    ::CloseHandle(snap);
    return all_terminated;
}

inline bool LaunchTabTipHidden() noexcept {
    const std::wstring tabtip_path = ResolveTabTipExePath();
    if (tabtip_path.empty() || ::GetFileAttributesW(tabtip_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = tabtip_path.c_str();
    // Do not pass "/SeekDesktop:Default": on Windows 11 24H2/26H2 TabTip.exe rejects that
    // internal service switch when launched outside TextInputManagementService (exit code 23).
    sei.lpParameters = nullptr;
    sei.nShow = SW_HIDE;
    return ::ShellExecuteExW(&sei) != FALSE;
}

[[nodiscard]] inline bool IsTouchKeyboardWindowVisible() noexcept {
    HWND hwnd = ::FindWindowW(L"IPTip_Main_Window", nullptr);
    if (hwnd == nullptr || ::IsWindowVisible(hwnd) == FALSE) {
        return false;
    }
    using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
    static DwmGetWindowAttributeFn pfn_dwm_get_attr = []() noexcept -> DwmGetWindowAttributeFn {
        HMODULE hmod = nullptr;
        if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"dwmapi.dll", &hmod) == FALSE ||
            hmod == nullptr) {
            hmod = ::LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        return (hmod != nullptr)
            ? reinterpret_cast<DwmGetWindowAttributeFn>(::GetProcAddress(hmod, "DwmGetWindowAttribute"))
            : nullptr;
    }();
    if (pfn_dwm_get_attr != nullptr) {
        constexpr DWORD kDwmwaCloaked = 14u;
        DWORD cloaked = 0u;
        if (SUCCEEDED(pfn_dwm_get_attr(hwnd, kDwmwaCloaked, &cloaked, sizeof(cloaked))) &&
            cloaked != 0u) {
            return false;
        }
    }
    RECT rc{};
    if (::GetWindowRect(hwnd, &rc) == FALSE) {
        return false;
    }
    return (rc.right - rc.left) > 0 && (rc.bottom - rc.top) > 0;
}

[[nodiscard]] inline ITipInvocationCompat* TryCreateTipInvocation() noexcept {
    ITipInvocationCompat* tip = nullptr;
    const HRESULT hr = ::CoCreateInstance(
        kClsidUiHostNoLaunch,
        nullptr,
        CLSCTX_INPROC_HANDLER | CLSCTX_LOCAL_SERVER,
        kIidTipInvocation,
        reinterpret_cast<void**>(&tip));
    return SUCCEEDED(hr) ? tip : nullptr;
}

inline void DismissIfAutoOpenedAfterColdLaunch() noexcept {
    const HRESULT init_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool need_uninit = (init_hr == S_OK || init_hr == S_FALSE);

    ITipInvocationCompat* tip = nullptr;
    int polls_after_ready = 0;
    for (int i = 0; i < 20; ++i) {
        ::Sleep(100);
        if (tip == nullptr) {
            tip = TryCreateTipInvocation();
        }
        if (tip != nullptr) {
            if (IsTouchKeyboardWindowVisible()) {
                (void)tip->Toggle(::GetDesktopWindow());
                break;
            }
            if (++polls_after_ready >= 6) {
                // Stayed hidden for ~600ms after COM server became ready: nothing to dismiss.
                break;
            }
        }
    }
    if (tip != nullptr) {
        tip->Release();
    }

    if (need_uninit) {
        ::CoUninitialize();
    }
}

[[nodiscard]] inline bool IsSafeValidOverrideTarget(
    std::wstring_view sub_key,
    std::wstring_view value_name) noexcept {
    if (sub_key.empty() || value_name.empty() ||
        sub_key.find(L"..") != std::wstring_view::npos) {
        return false;
    }
    if ((EqualsAsciiIgnoreCaseW(sub_key, kTsf3OverrideRootSubKey) ||
         (StartsWithAsciiIgnoreCaseW(sub_key, kTsf3OverridePrefixWithSlash) &&
          sub_key.size() > (std::size(kTsf3OverridePrefixWithSlash) - 1u))) &&
        StartsWithAsciiIgnoreCaseW(value_name, L"NoTsf3Override")) {
        return true;
    }
    if (EqualsAsciiIgnoreCaseW(sub_key, kChsSettingsSubKey) &&
        EqualsAsciiIgnoreCaseW(value_name, L"UseLegacyPinyin")) {
        return true;
    }
    if (EqualsAsciiIgnoreCaseW(sub_key, kMicrosoftInputSubKey) &&
        (EqualsAsciiIgnoreCaseW(value_name, L"IsInputAppPreloadEnabled") ||
         EqualsAsciiIgnoreCaseW(value_name, L"InputAppId"))) {
        return true;
    }
    if (EqualsAsciiIgnoreCaseW(sub_key, kTouchKeyboardSubKey) &&
        (EqualsAsciiIgnoreCaseW(value_name, L"DisableXamlIslandExperience") ||
         EqualsAsciiIgnoreCaseW(value_name, L"DisableNewKeyboardExperience"))) {
        return true;
    }
    if (EqualsAsciiIgnoreCaseW(sub_key, kTabletTipSubKey) &&
        (EqualsAsciiIgnoreCaseW(value_name, L"DisableXamlIslandExperience") ||
         EqualsAsciiIgnoreCaseW(value_name, L"DisableNewKeyboardExperience") ||
         EqualsAsciiIgnoreCaseW(value_name, L"EnableDesktopModeAutoInvoke") ||
         EqualsAsciiIgnoreCaseW(value_name, L"TouchKeyboardTapInvoke") ||
         EqualsAsciiIgnoreCaseW(value_name, L"TipbandDesiredVisibility"))) {
        return true;
    }
    return false;
}

inline bool SnapshotAndSetRegDword(
    HKEY user_root,
    const wchar_t* backup_id,
    const wchar_t* sub_key,
    const wchar_t* value_name,
    const wchar_t* tip_clsid,
    DWORD desired_val) noexcept {
    if (user_root == nullptr || backup_id == nullptr || sub_key == nullptr || value_name == nullptr) {
        return false;
    }

    bool had_subkey = false;
    bool had_value = false;
    DWORD orig_data = 0;

    HKEY hcur = nullptr;
    if (::RegOpenKeyExW(user_root, sub_key, 0, KEY_QUERY_VALUE, &hcur) == ERROR_SUCCESS) {
        had_subkey = true;
        if (ReadRegDwordSafe(hcur, value_name, orig_data)) {
            had_value = true;
        }
        ::RegCloseKey(hcur);
    }

    if (had_value && orig_data == desired_val) {
        return false;
    }

    const std::wstring backup_subkey =
        std::wstring(kLiteShellImeCompatSubKey) + L"\\" + backup_id;
    HKEY hbackup = nullptr;
    DWORD backup_disp = 0;
    if (::RegCreateKeyExW(
            user_root,
            backup_subkey.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hbackup,
            &backup_disp) != ERROR_SUCCESS) {
        return false;
    }

    DWORD existing_had_val = 0;
    const bool already_backed_up =
        (backup_disp == REG_OPENED_EXISTING_KEY) &&
        ReadRegDwordSafe(hbackup, kBackupHadValueValue, existing_had_val);

    if (!already_backed_up) {
        const wchar_t* safe_clsid = (tip_clsid != nullptr) ? tip_clsid : L"";
        const DWORD sub_cb = static_cast<DWORD>((std::wcslen(sub_key) + 1u) * sizeof(wchar_t));
        const DWORD val_cb = static_cast<DWORD>((std::wcslen(value_name) + 1u) * sizeof(wchar_t));
        const DWORD clsid_cb = static_cast<DWORD>((std::wcslen(safe_clsid) + 1u) * sizeof(wchar_t));
        const DWORD d_had_sub = had_subkey ? 1u : 0u;
        const DWORD d_had_val = had_value ? 1u : 0u;
        const DWORD d_val_type = REG_DWORD;

        const bool wrote_meta =
            (::RegSetValueExW(hbackup, kBackupSubKeyValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(sub_key), sub_cb) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupValueNameValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(value_name), val_cb) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupTipClsidValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(safe_clsid), clsid_cb) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupHadSubKeyValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_had_sub), sizeof(d_had_sub)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupHadValueValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_had_val), sizeof(d_had_val)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupValueTypeValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_val_type), sizeof(d_val_type)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupOriginalDataValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&orig_data), sizeof(orig_data)) == ERROR_SUCCESS);

        if (!wrote_meta) {
            ::RegCloseKey(hbackup);
            (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
            return false;
        }
    }
    ::RegCloseKey(hbackup);

    HKEY htarget = nullptr;
    DWORD disp = 0;
    bool changed = false;
    if (::RegCreateKeyExW(
            user_root,
            sub_key,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &htarget,
            &disp) == ERROR_SUCCESS) {
        if (::RegSetValueExW(
                htarget,
                value_name,
                0,
                REG_DWORD,
                reinterpret_cast<const BYTE*>(&desired_val),
                sizeof(desired_val)) == ERROR_SUCCESS) {
            changed = true;
        } else if (!already_backed_up) {
            (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
        }
        ::RegCloseKey(htarget);
    } else if (!already_backed_up) {
        (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
    }
    return changed;
}

inline bool SnapshotAndSetRegString(
    HKEY user_root,
    const wchar_t* backup_id,
    const wchar_t* sub_key,
    const wchar_t* value_name,
    const wchar_t* desired_str) noexcept {
    if (user_root == nullptr || backup_id == nullptr || sub_key == nullptr ||
        value_name == nullptr || desired_str == nullptr) {
        return false;
    }

    bool had_subkey = false;
    bool had_value = false;
    std::wstring orig_str;

    HKEY hcur = nullptr;
    if (::RegOpenKeyExW(user_root, sub_key, 0, KEY_QUERY_VALUE, &hcur) == ERROR_SUCCESS) {
        had_subkey = true;
        if (ReadRegStringSafe(hcur, value_name, orig_str)) {
            had_value = true;
        }
        ::RegCloseKey(hcur);
    }

    if (had_value && EqualsAsciiIgnoreCaseW(orig_str, desired_str)) {
        return false;
    }

    const std::wstring backup_subkey =
        std::wstring(kLiteShellImeCompatSubKey) + L"\\" + backup_id;
    HKEY hbackup = nullptr;
    DWORD backup_disp = 0;
    if (::RegCreateKeyExW(
            user_root,
            backup_subkey.c_str(),
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hbackup,
            &backup_disp) != ERROR_SUCCESS) {
        return false;
    }

    DWORD existing_had_val = 0;
    const bool already_backed_up =
        (backup_disp == REG_OPENED_EXISTING_KEY) &&
        ReadRegDwordSafe(hbackup, kBackupHadValueValue, existing_had_val);

    if (!already_backed_up) {
        const DWORD sub_cb = static_cast<DWORD>((std::wcslen(sub_key) + 1u) * sizeof(wchar_t));
        const DWORD val_cb = static_cast<DWORD>((std::wcslen(value_name) + 1u) * sizeof(wchar_t));
        const DWORD orig_cb = static_cast<DWORD>((orig_str.size() + 1u) * sizeof(wchar_t));
        const DWORD d_had_sub = had_subkey ? 1u : 0u;
        const DWORD d_had_val = had_value ? 1u : 0u;
        const DWORD d_val_type = REG_SZ;

        const bool wrote_meta =
            (::RegSetValueExW(hbackup, kBackupSubKeyValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(sub_key), sub_cb) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupValueNameValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(value_name), val_cb) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupHadSubKeyValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_had_sub), sizeof(d_had_sub)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupHadValueValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_had_val), sizeof(d_had_val)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupValueTypeValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&d_val_type), sizeof(d_val_type)) == ERROR_SUCCESS) &&
            (::RegSetValueExW(hbackup, kBackupOriginalStrDataValue, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(orig_str.c_str()), orig_cb) == ERROR_SUCCESS);

        if (!wrote_meta) {
            ::RegCloseKey(hbackup);
            (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
            return false;
        }
    }
    ::RegCloseKey(hbackup);

    HKEY htarget = nullptr;
    DWORD disp = 0;
    bool changed = false;
    if (::RegCreateKeyExW(
            user_root,
            sub_key,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &htarget,
            &disp) == ERROR_SUCCESS) {
        const DWORD str_cb = static_cast<DWORD>((std::wcslen(desired_str) + 1u) * sizeof(wchar_t));
        if (::RegSetValueExW(
                htarget,
                value_name,
                0,
                REG_SZ,
                reinterpret_cast<const BYTE*>(desired_str),
                str_cb) == ERROR_SUCCESS) {
            changed = true;
        } else if (!already_backed_up) {
            (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
        }
        ::RegCloseKey(htarget);
    } else if (!already_backed_up) {
        (void)::RegDeleteKeyW(user_root, backup_subkey.c_str());
    }
    return changed;
}

} // namespace detail

[[nodiscard]] inline bool IsLiteShellRegisteredAsWinlogonShell(HKEY user_root = HKEY_CURRENT_USER) noexcept {
    if (user_root == nullptr) {
        return false;
    }
    HKEY hwl = nullptr;
    if (::RegOpenKeyExW(user_root, detail::kWinlogonSubKey, 0, KEY_QUERY_VALUE, &hwl) !=
        ERROR_SUCCESS) {
        return false;
    }
    std::wstring shell_val;
    const bool has_str = detail::ReadRegStringSafe(hwl, L"Shell", shell_val);
    ::RegCloseKey(hwl);
    return has_str && detail::ContainsAsciiIgnoreCaseW(shell_val, L"liteshell");
}

// Restrained defense: if an HKLM IFEO TabTip.exe Debugger override is active,
// defer TouchKeyboard lifecycle control to it rather than fighting external tools.
[[nodiscard]] inline bool IsExternalTouchImeManagerActive() noexcept {
    HKEY hifeo = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            detail::kTabTipIfeoSubKey,
            0,
            KEY_QUERY_VALUE | KEY_WOW64_64KEY,
            &hifeo) == ERROR_SUCCESS) {
        std::wstring debugger_val;
        const bool has_debugger = detail::ReadRegStringSafe(hifeo, L"Debugger", debugger_val);
        ::RegCloseKey(hifeo);
        if (has_debugger) {
            return true;
        }
    }
    return false;
}

namespace detail {

[[nodiscard]] inline bool IsDesktopPlatformRole() noexcept {
    using PowerDeterminePlatformRoleExFn = ULONG(WINAPI*)(ULONG);
    HMODULE powrprof = ::GetModuleHandleW(L"powrprof.dll");
    bool loaded_here = false;
    if (powrprof == nullptr) {
        powrprof = ::LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        loaded_here = (powrprof != nullptr);
    }
    if (powrprof == nullptr) {
        return false;
    }
    const auto fn = reinterpret_cast<PowerDeterminePlatformRoleExFn>(
        ::GetProcAddress(powrprof, "PowerDeterminePlatformRoleEx"));
    ULONG role = 0u;
    if (fn != nullptr) {
        constexpr ULONG kPowerPlatformRoleV2 = 2u;
        role = fn(kPowerPlatformRoleV2);
    }
    if (loaded_here) {
        ::FreeLibrary(powrprof);
    }
    // PlatformRoleDesktop (1), Workstation (3), EnterpriseServer (4),
    // SOHOServer (5), AppliancePC (6), PerformanceServer (7).
    return role == 1u || (role >= 3u && role <= 7u);
}

} // namespace detail

[[nodiscard]] inline bool IsPhysicalKeyboardPresent() noexcept {
    HDEVINFO hdev = ::SetupDiGetClassDevsW(
        &detail::kGuidDevInterfaceKeyboard,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev == INVALID_HANDLE_VALUE) {
        return true;
    }
    SP_DEVINFO_DATA dev_data{};
    dev_data.cbSize = sizeof(dev_data);
    bool found_physical = false;
    for (DWORD i = 0; ::SetupDiEnumDeviceInfo(hdev, i, &dev_data) != FALSE; ++i) {
        wchar_t instance_id[512]{};
        if (::SetupDiGetDeviceInstanceIdW(
                hdev,
                &dev_data,
                instance_id,
                static_cast<DWORD>(std::size(instance_id)),
                nullptr) != FALSE) {
            const std::wstring_view id_sv(instance_id);
            if (detail::ContainsAsciiIgnoreCaseW(id_sv, L"HID_DEVICE_SYSTEM_VHF") ||
                detail::ContainsAsciiIgnoreCaseW(id_sv, L"CONVERTEDDEVICE") ||
                detail::ContainsAsciiIgnoreCaseW(id_sv, L"INTC816")) {
                continue;
            }
            found_physical = true;
            break;
        }
    }
    ::SetupDiDestroyDeviceInfoList(hdev);
    return found_physical;
}

[[nodiscard]] inline bool IsTabletPosture() noexcept {
    const int digitizer = ::GetSystemMetrics(SM_DIGITIZER);
    const bool has_integrated_touch = (digitizer & NID_INTEGRATED_TOUCH) != 0;
    const bool has_any_touch =
        ((digitizer & (NID_INTEGRATED_TOUCH | NID_EXTERNAL_TOUCH)) != 0) ||
        (::GetSystemMetrics(SM_MAXIMUMTOUCHES) > 0);
    if (!has_any_touch) {
        return false;
    }

    if (!IsPhysicalKeyboardPresent()) {
        return true;
    }

    // SM_CONVERTIBLESLATEMODE does not apply to desktop PCs (Intel desktop boards with
    // INTC816/BUTTONCONVERTER report 0). Only trust slate-mode flags on integrated-touch
    // non-desktop devices (e.g., Surface Pro / 2-in-1 convertibles).
    if (has_integrated_touch && !detail::IsDesktopPlatformRole()) {
        if (::GetSystemMetrics(SM_CONVERTIBLESLATEMODE) == 0) {
            return true;
        }
        HKEY hprio = nullptr;
        if (::RegOpenKeyExW(
                HKEY_LOCAL_MACHINE,
                detail::kPriorityControlSubKey,
                0,
                KEY_QUERY_VALUE | KEY_WOW64_64KEY,
                &hprio) == ERROR_SUCCESS) {
            DWORD slate_mode = 1u;
            const bool ok = detail::ReadRegDwordSafe(hprio, L"ConvertibleSlateMode", slate_mode);
            ::RegCloseKey(hprio);
            if (ok && slate_mode == 0u) {
                return true;
            }
        }
    }
    return false;
}

namespace detail {

inline bool RestoreManagedEntriesAtRoot(
    HKEY user_root,
    bool notify_live_session,
    bool tk_entries_only) noexcept {
    if (user_root == nullptr) {
        return false;
    }

    HKEY hcompat = nullptr;
    if (::RegOpenKeyExW(
            user_root,
            kLiteShellImeCompatSubKey,
            0,
            KEY_ENUMERATE_SUB_KEYS | KEY_QUERY_VALUE | DELETE,
            &hcompat) != ERROR_SUCCESS) {
        return false;
    }

    std::vector<std::wstring> entry_ids;
    EnumSubKeyNames(hcompat, entry_ids);

    bool any_restored = false;
    bool any_tsf_restored = false;
    bool any_tk_restored = false;
    bool tsf_root_had_no_subkey = false;
    std::vector<std::wstring> touched_tip_clsids;
    std::vector<std::wstring> subkeys_to_prune;

    for (const auto& id : entry_ids) {
        const bool is_tk_entry = StartsWithAsciiIgnoreCaseW(id, L"TK_");
        if (tk_entries_only && !is_tk_entry) {
            continue;
        }

        HKEY hentry = nullptr;
        if (::RegOpenKeyExW(hcompat, id.c_str(), 0, KEY_QUERY_VALUE, &hentry) == ERROR_SUCCESS) {
            std::wstring sub_key;
            std::wstring val_name;
            std::wstring tip_clsid;
            std::wstring orig_str;
            DWORD had_subkey = 1u;
            DWORD had_value = 0u;
            DWORD val_type = REG_DWORD;
            DWORD orig_data = 0u;

            const bool ok_sub = ReadRegStringSafe(hentry, kBackupSubKeyValue, sub_key);
            const bool ok_val = ReadRegStringSafe(hentry, kBackupValueNameValue, val_name);
            (void)ReadRegStringSafe(hentry, kBackupTipClsidValue, tip_clsid);
            (void)ReadRegDwordSafe(hentry, kBackupHadSubKeyValue, had_subkey);
            (void)ReadRegDwordSafe(hentry, kBackupHadValueValue, had_value);
            (void)ReadRegDwordSafe(hentry, kBackupValueTypeValue, val_type);
            (void)ReadRegDwordSafe(hentry, kBackupOriginalDataValue, orig_data);
            (void)ReadRegStringSafe(hentry, kBackupOriginalStrDataValue, orig_str);
            ::RegCloseKey(hentry);

            if (ok_sub && ok_val && IsSafeValidOverrideTarget(sub_key, val_name)) {
                HKEY hovr = nullptr;
                if (::RegOpenKeyExW(
                        user_root,
                        sub_key.c_str(),
                        0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE,
                        &hovr) == ERROR_SUCCESS) {
                    bool entry_restored = false;
                    if (had_value != 0u) {
                        if (val_type == REG_SZ) {
                            const DWORD str_cb =
                                static_cast<DWORD>((orig_str.size() + 1u) * sizeof(wchar_t));
                            if (::RegSetValueExW(
                                    hovr,
                                    val_name.c_str(),
                                    0,
                                    REG_SZ,
                                    reinterpret_cast<const BYTE*>(orig_str.c_str()),
                                    str_cb) == ERROR_SUCCESS) {
                                entry_restored = true;
                            }
                        } else {
                            if (::RegSetValueExW(
                                    hovr,
                                    val_name.c_str(),
                                    0,
                                    REG_DWORD,
                                    reinterpret_cast<const BYTE*>(&orig_data),
                                    sizeof(orig_data)) == ERROR_SUCCESS) {
                                entry_restored = true;
                            }
                        }
                    } else {
                        if (::RegDeleteValueW(hovr, val_name.c_str()) == ERROR_SUCCESS) {
                            entry_restored = true;
                        }
                    }
                    ::RegCloseKey(hovr);

                    if (entry_restored) {
                        any_restored = true;
                        if (is_tk_entry) {
                            any_tk_restored = true;
                        }
                        if (StartsWithAsciiIgnoreCaseW(val_name, L"NoTsf3Override")) {
                            any_tsf_restored = true;
                        }
                    }

                    if (had_subkey == 0u) {
                        if (EqualsAsciiIgnoreCaseW(sub_key, kTsf3OverrideRootSubKey)) {
                            tsf_root_had_no_subkey = true;
                        }
                        bool already_queued = false;
                        for (const auto& existing : subkeys_to_prune) {
                            if (EqualsAsciiIgnoreCaseW(existing, sub_key)) {
                                already_queued = true;
                                break;
                            }
                        }
                        if (!already_queued) {
                            subkeys_to_prune.push_back(sub_key);
                        }
                    }
                }
                if (!tip_clsid.empty()) {
                    touched_tip_clsids.push_back(std::move(tip_clsid));
                }
            }
        }

        (void)::RegDeleteTreeW(hcompat, id.c_str());
    }

    ::RegCloseKey(hcompat);

    // Prune created subkeys AFTER all values are deleted, deepest paths first (child before parent).
    for (size_t i = 0; i < subkeys_to_prune.size(); ++i) {
        for (size_t j = i + 1; j < subkeys_to_prune.size(); ++j) {
            if (subkeys_to_prune[j].size() > subkeys_to_prune[i].size()) {
                std::swap(subkeys_to_prune[i], subkeys_to_prune[j]);
            }
        }
    }
    for (const auto& sub_key : subkeys_to_prune) {
        DeleteKeyIfCompletelyEmpty(user_root, sub_key.c_str());
    }

    DeleteKeyIfCompletelyEmpty(user_root, kLiteShellImeCompatSubKey);
    DeleteKeyIfCompletelyEmpty(user_root, kLiteShellParentSubKey);

    if (any_tsf_restored) {
        ToggleDummyNotifyValueAtKey(user_root, kTsf3OverrideRootSubKey, false);
        for (const auto& clsid : touched_tip_clsids) {
            const std::wstring tip_key = std::wstring(kCtfTipRootPrefix) + clsid;
            ToggleDummyNotifyValueAtKey(user_root, tip_key.c_str(), false);
        }
        if (notify_live_session && user_root == HKEY_CURRENT_USER) {
            BroadcastTsf3OverrideLiveChange();
        }
        if (tsf_root_had_no_subkey) {
            HKEY htsf = nullptr;
            if (::RegOpenKeyExW(user_root, kTsf3OverrideRootSubKey, 0, KEY_SET_VALUE, &htsf) ==
                ERROR_SUCCESS) {
                (void)::RegDeleteValueW(htsf, kDummyNotifyValueName);
                ::RegCloseKey(htsf);
            }
            DeleteKeyIfCompletelyEmpty(user_root, kTsf3OverrideRootSubKey);
        }
    }

    if (any_tk_restored && notify_live_session && user_root == HKEY_CURRENT_USER) {
        TerminateProcessesInCurrentSession(L"TabTip.exe");
        TerminateProcessesInCurrentSession(L"TabTip32.exe");
    }

    return any_restored;
}

} // namespace detail

namespace detail {

// Applies reversible HKCU Win10 classic TabTip compat flags so TabTip.exe uses tabskb.dll
// instead of Explorer-dependent XAML Island TextInputHost.exe.
inline bool ApplyClassicTabTipCompatFlags(
    HKEY user_root,
    bool enable_auto_invoke) noexcept {
    bool compat_flags_changed = false;
    compat_flags_changed |= SnapshotAndSetRegDword(
        user_root, L"TK_InputPreload", kMicrosoftInputSubKey,
        L"IsInputAppPreloadEnabled", nullptr, 0u);
    compat_flags_changed |= SnapshotAndSetRegString(
        user_root, L"TK_InputAppId", kMicrosoftInputSubKey,
        L"InputAppId", L"Disabled");
    compat_flags_changed |= SnapshotAndSetRegDword(
        user_root, L"TK_TouchKbdNoXaml", kTouchKeyboardSubKey,
        L"DisableXamlIslandExperience", nullptr, 1u);
    compat_flags_changed |= SnapshotAndSetRegDword(
        user_root, L"TK_TouchKbdNoNew", kTouchKeyboardSubKey,
        L"DisableNewKeyboardExperience", nullptr, 1u);
    compat_flags_changed |= SnapshotAndSetRegDword(
        user_root, L"TK_TabTipNoXaml", kTabletTipSubKey,
        L"DisableXamlIslandExperience", nullptr, 1u);
    compat_flags_changed |= SnapshotAndSetRegDword(
        user_root, L"TK_TabTipNoNew", kTabletTipSubKey,
        L"DisableNewKeyboardExperience", nullptr, 1u);

    if (enable_auto_invoke) {
        (void)SnapshotAndSetRegDword(
            user_root, L"TK_AutoInvoke", kTabletTipSubKey,
            L"EnableDesktopModeAutoInvoke", nullptr, 1u);
        (void)SnapshotAndSetRegDword(
            user_root, L"TK_TapInvoke", kTabletTipSubKey,
            L"TouchKeyboardTapInvoke", nullptr, 2u);
    }
    (void)SnapshotAndSetRegDword(
        user_root, L"TK_TipbandVis", kTabletTipSubKey,
        L"TipbandDesiredVisibility", nullptr, 1u);
    return compat_flags_changed;
}

} // namespace detail

// Pure-HKCU reversible Win10 classic Touch Keyboard posture management:
// - Tablet posture (NO usable physical keyboard): snapshots and applies HKCU classic TabTip flags
//   and ensures TabTip.exe is running with tabskb.dll.
// - Desktop posture (usable physical keyboard present): NEVER touches TouchKeyboard/TabletTip/Input
//   keys if not previously modified by LiteShell; if returning from tablet posture, restores ONLY
//   LiteShell's TK_* snapshots back to pre-LiteShell state and closes TabTip/TabTip32.
inline void ApplyTouchKeyboardPosture(
    bool tablet_posture,
    HKEY user_root = HKEY_CURRENT_USER) noexcept {
    if (user_root == nullptr || IsExternalTouchImeManagerActive()) {
        return;
    }

    std::lock_guard<std::mutex> op_lock(detail::TouchKeyboardOpMutex());

    if (!tablet_posture) {
        (void)detail::RestoreManagedEntriesAtRoot(
            user_root,
            user_root == HKEY_CURRENT_USER,
            true);
        return;
    }

    const bool compat_flags_changed = detail::ApplyClassicTabTipCompatFlags(user_root, true);

    if (user_root == HKEY_CURRENT_USER) {
        const bool running = detail::IsProcessRunningInCurrentSession(L"TabTip.exe");
        bool launched = false;
        if (running && compat_flags_changed) {
            const bool terminated = detail::TerminateProcessesInCurrentSession(L"TabTip.exe");
            (void)detail::TerminateProcessesInCurrentSession(L"TabTip32.exe");
            if (terminated) {
                ::Sleep(250);
                launched = detail::LaunchTabTipHidden();
            }
        } else if (!running) {
            launched = detail::LaunchTabTipHidden();
        }
        if (launched) {
            detail::DismissIfAutoOpenedAfterColdLaunch();
        }
    }
}

// Manually toggles the system touch keyboard via ITipInvocation::Toggle, applying classic TabTip
// compat flags and launching TabTip.exe on demand if needed (zero resident footprint on desktop).
inline void ToggleTouchKeyboard() noexcept {
    static std::atomic<bool> s_toggle_in_flight{false};
    if (s_toggle_in_flight.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    struct InFlightReset {
        std::atomic<bool>& flag;
        ~InFlightReset() noexcept { flag.store(false, std::memory_order_release); }
    } reset_guard{s_toggle_in_flight};

    std::lock_guard<std::mutex> op_lock(detail::TouchKeyboardOpMutex());

    bool just_launched = false;
    const bool was_running = detail::IsProcessRunningInCurrentSession(L"TabTip.exe");
    bool compat_flags_changed = false;
    if (!IsExternalTouchImeManagerActive()) {
        compat_flags_changed = detail::ApplyClassicTabTipCompatFlags(HKEY_CURRENT_USER, false);
    }
    bool restarted = false;
    if (was_running && compat_flags_changed) {
        const bool terminated = detail::TerminateProcessesInCurrentSession(L"TabTip.exe");
        (void)detail::TerminateProcessesInCurrentSession(L"TabTip32.exe");
        if (terminated) {
            ::Sleep(200);
            restarted = true;
        }
    }
    if (!was_running || restarted) {
        just_launched = detail::LaunchTabTipHidden();
    }

    const HRESULT init_hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool need_uninit = (init_hr == S_OK || init_hr == S_FALSE);

    auto wait_and_ensure_visible = []() noexcept {
        detail::ITipInvocationCompat* tip = nullptr;
        for (int i = 0; i < 25; ++i) {
            ::Sleep(100);
            tip = detail::TryCreateTipInvocation();
            if (tip != nullptr) {
                break;
            }
        }
        if (tip == nullptr) {
            return;
        }
        // Cold-launching TabTip.exe without arguments auto-opens IPTip_Main_Window on some
        // Windows builds (e.g. 24H2) while starting hidden on others (e.g. 26H2). Wait briefly
        // for initial presentation and only call Toggle() if not already visible.
        for (int i = 0; i < 4 && !detail::IsTouchKeyboardWindowVisible(); ++i) {
            ::Sleep(60);
        }
        if (!detail::IsTouchKeyboardWindowVisible()) {
            (void)tip->Toggle(::GetDesktopWindow());
        }
        tip->Release();
    };

    if (just_launched) {
        wait_and_ensure_visible();
    } else {
        detail::ITipInvocationCompat* tip = detail::TryCreateTipInvocation();
        bool toggled = false;
        if (tip != nullptr) {
            toggled = SUCCEEDED(tip->Toggle(::GetDesktopWindow()));
            tip->Release();
        }
        if (!toggled && detail::LaunchTabTipHidden()) {
            wait_and_ensure_visible();
        }
    }

    if (need_uninit) {
        ::CoUninitialize();
    }
}

// Switches enabled Win11 Microsoft IMEs (TSF3) to Win10 compatibility mode (NoTsf3Override* = 1)
// ONLY if the user has that Microsoft IME enabled and is NOT already using Win10 compatibility mode.
// Snapshots prior state under Software\LiteShell\ImeCompat\<id> so exiting/uninstalling LiteShell
// restores the exact prior configuration without touching users already on Win10 or 3rd-party IMEs.
inline bool ApplyLegacyImeFallbackAtRoot(
    HKEY user_root = HKEY_CURRENT_USER,
    bool notify_live_session = true) noexcept {
    if (user_root == nullptr) {
        return false;
    }

    if (notify_live_session && user_root == HKEY_CURRENT_USER) {
        detail::EnsureCtfmonRunningInCurrentSession();
    }

    bool has_up_tips = false;
    const auto up_tips = detail::CollectUserProfileEnabledTips(user_root, has_up_tips);

    bool any_changed = false;
    std::vector<std::wstring> touched_tip_clsids;

    for (const auto& spec : detail::kBuiltinTsf3Imes) {
        if (detail::IsPolicyConfiguredForUser(user_root, spec.policy_subkey, spec.policy_value)) {
            continue;
        }
        if (!detail::IsImeEnabledForUser(user_root, spec, up_tips, has_up_tips)) {
            continue;
        }

        // Check if user ALREADY had Win10 compatibility mode enabled before LiteShell.
        bool had_value = false;
        DWORD orig_data = 0;
        HKEY hcur = nullptr;
        if (::RegOpenKeyExW(user_root, spec.override_subkey, 0, KEY_QUERY_VALUE, &hcur) ==
            ERROR_SUCCESS) {
            if (detail::ReadRegDwordSafe(hcur, spec.override_value, orig_data)) {
                had_value = true;
            }
            ::RegCloseKey(hcur);
        }

        const std::wstring primary_backup =
            std::wstring(kLiteShellImeCompatSubKey) + L"\\" + spec.id;
        HKEY hchk = nullptr;
        const bool has_liteshell_backup =
            (::RegOpenKeyExW(user_root, primary_backup.c_str(), 0, KEY_QUERY_VALUE, &hchk) ==
             ERROR_SUCCESS);
        if (hchk != nullptr) {
            ::RegCloseKey(hchk);
        }

        // Already in Win10 compatibility mode by user's own preference: leave completely untouched.
        if (had_value && orig_data != 0u && !has_liteshell_backup) {
            continue;
        }

        bool spec_changed = false;
        spec_changed |= detail::SnapshotAndSetRegDword(
            user_root, spec.id, spec.override_subkey, spec.override_value, spec.tip_clsid, 1u);
        spec_changed |= detail::SnapshotAndSetRegDword(
            user_root, L"Tsf3Root_NoOvr2", detail::kTsf3OverrideRootSubKey,
            L"NoTsf3Override2", nullptr, 1u);

        // Simplified Chinese Pinyin also requires NoTsf3Override1/4/5 and UseLegacyPinyin
        // so Win10 Touch Keyboard (TabTip.exe / tabskb.dll) renders Chinese candidates cleanly.
        if (detail::EqualsAsciiIgnoreCaseW(spec.id, L"CHS_Pinyin")) {
            spec_changed |= detail::SnapshotAndSetRegDword(
                user_root, L"CHS_Pinyin_1", spec.override_subkey,
                L"NoTsf3Override1", spec.tip_clsid, 1u);
            spec_changed |= detail::SnapshotAndSetRegDword(
                user_root, L"CHS_Pinyin_4", spec.override_subkey,
                L"NoTsf3Override4", spec.tip_clsid, 1u);
            spec_changed |= detail::SnapshotAndSetRegDword(
                user_root, L"CHS_Pinyin_5", spec.override_subkey,
                L"NoTsf3Override5", spec.tip_clsid, 1u);
            spec_changed |= detail::SnapshotAndSetRegDword(
                user_root, L"CHS_UseLegacyPinyin", detail::kChsSettingsSubKey,
                L"UseLegacyPinyin", nullptr, 1u);
        }

        if (spec_changed) {
            any_changed = true;
            touched_tip_clsids.emplace_back(spec.tip_clsid);
        }
    }

    if (any_changed) {
        detail::ToggleDummyNotifyValueAtKey(user_root, detail::kTsf3OverrideRootSubKey, true);
        for (const auto& clsid : touched_tip_clsids) {
            const std::wstring tip_key = std::wstring(detail::kCtfTipRootPrefix) + clsid;
            detail::ToggleDummyNotifyValueAtKey(user_root, tip_key.c_str(), false);
        }
        if (notify_live_session && user_root == HKEY_CURRENT_USER) {
            detail::BroadcastTsf3OverrideLiveChange();
        }
    }

    return any_changed;
}

// Restores ONLY those IME & Touch Keyboard values modified by LiteShell (recorded under
// Software\LiteShell\ImeCompat), leaving user-configured Win10 or 3rd-party IMEs untouched.
inline bool RestoreManagedImeAtRoot(
    HKEY user_root = HKEY_CURRENT_USER,
    bool notify_live_session = true) noexcept {
    return detail::RestoreManagedEntriesAtRoot(user_root, notify_live_session, false);
}

} // namespace liteshell::ime_compat
