#include "os/pch.h"
#include "os/services/SystemExtrasService.h"
#include "common/Logger.h"
#include "os/system/ProcessLauncher.h"

#include <dxgi.h>
#include <knownfolders.h>
#include <powrprof.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wininet.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.UserProfile.h>

#include <algorithm>
#include <array>
#include <ctime>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>

namespace liteshell::os {

namespace {

struct ScopedHKey {
    HKEY key{nullptr};
    explicit ScopedHKey(HKEY k = nullptr) noexcept : key(k) {}
    ~ScopedHKey() noexcept {
        if (key != nullptr) {
            ::RegCloseKey(key);
        }
    }
    ScopedHKey(const ScopedHKey&) = delete;
    ScopedHKey& operator=(const ScopedHKey&) = delete;
};

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::iswspace(sv[start]) != 0) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::iswspace(sv[end - 1]) != 0) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ReadRegString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    REGSAM extra_flags = KEY_WOW64_64KEY) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | extra_flags, &hkey) != ERROR_SUCCESS) {
        return {};
    }
    ScopedHKey guard(hkey);
    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        cb == 0 || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return {};
    }
    std::wstring buf(cb / sizeof(wchar_t), L'\0');
    if (::RegQueryValueExW(
            hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb) !=
        ERROR_SUCCESS) {
        return {};
    }
    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return buf;
}

[[nodiscard]] std::optional<DWORD> ReadRegDword(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    REGSAM extra_flags = KEY_WOW64_64KEY) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE | extra_flags, &hkey) != ERROR_SUCCESS) {
        return std::nullopt;
    }
    ScopedHKey guard(hkey);
    DWORD type = 0;
    DWORD val = 0;
    DWORD cb = sizeof(val);
    if (::RegQueryValueExW(
            hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) !=
            ERROR_SUCCESS ||
        type != REG_DWORD) {
        return std::nullopt;
    }
    return val;
}

[[nodiscard]] bool RunElevatedAndWait(
    const wchar_t* file,
    const std::wstring& params,
    DWORD* out_exit_code = nullptr) {
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = file;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (::ShellExecuteExW(&sei) == FALSE || sei.hProcess == nullptr) {
        return false;
    }
    (void)::WaitForSingleObject(sei.hProcess, 30000);
    DWORD exit_code = 1;
    (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    ::CloseHandle(sei.hProcess);
    if (out_exit_code != nullptr) {
        *out_exit_code = exit_code;
    }
    return exit_code == 0;
}

[[nodiscard]] bool RunHiddenAndWait(
    const std::wstring& command_line,
    DWORD timeout_ms,
    DWORD* out_exit_code = nullptr) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = command_line;
    if (::CreateProcessW(
            nullptr,
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi) == FALSE) {
        return false;
    }
    const DWORD wait_rc = ::WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        (void)::TerminateProcess(pi.hProcess, 1);
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    if (out_exit_code != nullptr) {
        *out_exit_code = exit_code;
    }
    return wait_rc == WAIT_OBJECT_0 && exit_code == 0;
}

} // namespace

// ============================================================================
// 1. Lock Screen Wallpaper & Sign-In Screen Preferences
// ============================================================================

namespace {

[[nodiscard]] int HexDigitValue(wchar_t ch) noexcept {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
    if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
    return -1;
}

[[nodiscard]] std::wstring DecodeFileUriToPath(std::wstring_view raw_uri) {
    std::wstring_view body = raw_uri;
    if (body.starts_with(L"file:///")) {
        body.remove_prefix(8);
    } else if (body.starts_with(L"file://")) {
        body.remove_prefix(7);
    } else {
        return std::wstring(raw_uri);
    }

    std::wstring decoded;
    decoded.reserve(body.size());
    std::string utf8_run;

    auto flush_utf8 = [&]() {
        if (utf8_run.empty()) {
            return;
        }
        const int needed = ::MultiByteToWideChar(
            CP_UTF8, 0, utf8_run.data(), static_cast<int>(utf8_run.size()), nullptr, 0);
        if (needed > 0) {
            const size_t old_len = decoded.size();
            decoded.resize(old_len + static_cast<size_t>(needed));
            ::MultiByteToWideChar(
                CP_UTF8,
                0,
                utf8_run.data(),
                static_cast<int>(utf8_run.size()),
                decoded.data() + old_len,
                needed);
        }
        utf8_run.clear();
    };

    for (size_t i = 0; i < body.size();) {
        if (body[i] == L'%' && i + 2 < body.size()) {
            const int hi = HexDigitValue(body[i + 1]);
            const int lo = HexDigitValue(body[i + 2]);
            if (hi >= 0 && lo >= 0) {
                utf8_run.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        flush_utf8();
        decoded.push_back(body[i] == L'/' ? L'\\' : body[i]);
        ++i;
    }
    flush_utf8();
    return decoded;
}

[[nodiscard]] std::wstring QueryCurrentUserSidString() {
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
        return {};
    }
    DWORD needed = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return {};
    }
    std::vector<BYTE> buf(needed);
    std::wstring sid_result;
    if (::GetTokenInformation(token, TokenUser, buf.data(), needed, &needed) != FALSE) {
        const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
        LPWSTR sid_str = nullptr;
        if (::ConvertSidToStringSidW(user->User.Sid, &sid_str) != FALSE && sid_str != nullptr) {
            sid_result.assign(sid_str);
            ::LocalFree(sid_str);
        }
    }
    ::CloseHandle(token);
    return sid_result;
}

[[nodiscard]] std::wstring DecodeLockScreenSlotOriginalPath(wchar_t slot_letter) {
    const std::wstring value_name = std::wstring(L"OriginalFile_") + slot_letter;
    HKEY raw_key = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Lock Screen",
            0,
            KEY_QUERY_VALUE,
            &raw_key) != ERROR_SUCCESS) {
        return {};
    }
    ScopedHKey guard(raw_key);

    DWORD type = 0;
    DWORD cb = 0;
    if (::RegQueryValueExW(raw_key, value_name.c_str(), nullptr, &type, nullptr, &cb) !=
            ERROR_SUCCESS ||
        type != REG_BINARY || cb < sizeof(USHORT) || cb > 65536) {
        return {};
    }

    std::vector<BYTE> pidl_buf(cb);
    if (::RegQueryValueExW(
            raw_key, value_name.c_str(), nullptr, &type, pidl_buf.data(), &cb) !=
        ERROR_SUCCESS) {
        return {};
    }

    // Validate PIDL item chain terminates cleanly within buffer before SHGetPathFromIDListW.
    size_t offset = 0;
    bool terminated = false;
    while (offset + sizeof(USHORT) <= pidl_buf.size()) {
        USHORT item_cb = 0;
        std::memcpy(&item_cb, pidl_buf.data() + offset, sizeof(USHORT));
        if (item_cb == 0) {
            terminated = true;
            break;
        }
        if (item_cb < sizeof(USHORT) || offset + item_cb > pidl_buf.size()) {
            break;
        }
        offset += item_cb;
    }
    if (!terminated) {
        return {};
    }

    wchar_t path_buf[MAX_PATH * 4]{};
    if (::SHGetPathFromIDListW(
            reinterpret_cast<PCIDLIST_ABSOLUTE>(pidl_buf.data()), path_buf) != FALSE &&
        path_buf[0] != L'\0') {
        return std::wstring(path_buf);
    }
    return {};
}

[[nodiscard]] bool SetPolicyDwordValue(
    const wchar_t* subkey_no_hive,
    const wchar_t* value_name,
    DWORD value,
    bool* out_cancelled) {
    if (out_cancelled != nullptr) {
        *out_cancelled = false;
    }

    // Fast path: if already running elevated, write directly without UAC.
    HKEY raw_key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_LOCAL_MACHINE,
            subkey_no_hive,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &raw_key,
            nullptr) == ERROR_SUCCESS) {
        ScopedHKey guard(raw_key);
        const LSTATUS rc = ::RegSetValueExW(
            raw_key,
            value_name,
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&value),
            sizeof(value));
        if (rc == ERROR_SUCCESS) {
            return true;
        }
    }

    const std::wstring params = std::format(
        L"add \"HKLM\\{}\" /v \"{}\" /t REG_DWORD /d {} /f",
        subkey_no_hive,
        value_name,
        value);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = L"reg.exe";
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (::ShellExecuteExW(&sei) == FALSE || sei.hProcess == nullptr) {
        if (out_cancelled != nullptr && ::GetLastError() == ERROR_CANCELLED) {
            *out_cancelled = true;
        }
        return false;
    }
    (void)::WaitForSingleObject(sei.hProcess, 15000);
    DWORD exit_code = 1;
    (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    ::CloseHandle(sei.hProcess);
    return exit_code == 0;
}

} // namespace

LockScreenWallpaperInfo QueryLockScreenWallpaperInfo() {
    LockScreenWallpaperInfo info{};
    std::error_code ec;

    const std::wstring user_sid = QueryCurrentUserSidString();
    const std::wstring protected_ls_key = user_sid.empty()
        ? std::wstring{}
        : std::format(
              L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\SystemProtectedUserData\\{}\\AnyoneRead\\LockScreen",
              user_sid);

    // 1. Query sign-in / lock screen policy & per-user preferences (read-only, zero privilege)
    const DWORD disable_logon_bg = ReadRegDword(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Policies\\Microsoft\\Windows\\System",
        L"DisableLogonBackgroundImage")
        .value_or(0);
    const DWORD hide_logon_bg = protected_ls_key.empty()
        ? 0
        : ReadRegDword(HKEY_LOCAL_MACHINE, protected_ls_key.c_str(), L"HideLogonBackgroundImage")
              .value_or(0);
    info.show_background_on_signin = (disable_logon_bg == 0 && hide_logon_bg == 0);

    const DWORD disable_acrylic = ReadRegDword(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Policies\\Microsoft\\Windows\\System",
        L"DisableAcrylicBackgroundOnLogon")
        .value_or(0);
    info.signin_background_blur = (disable_acrylic == 0);

    // 2. Try WinRT OriginalImageFile first (with proper UTF-8 URI decoding for CJK/spaces)
    try {
        const auto uri = winrt::Windows::System::UserProfile::LockScreen::OriginalImageFile();
        if (uri != nullptr) {
            const std::wstring raw(uri.RawUri().c_str());
            if (!raw.empty()) {
                std::wstring decoded = DecodeFileUriToPath(raw);
                if (!decoded.empty() && std::filesystem::is_regular_file(decoded, ec)) {
                    info.current_image_path = std::move(decoded);
                }
            }
        }
    } catch (...) {
    }

    // 3. Build native Windows lock screen recent-5 gallery from SystemProtectedUserData MRU
    constexpr size_t kMaxRecent = 5;
    auto push_unique = [&](const std::wstring& candidate) {
        if (candidate.empty() || info.recent_paths.size() >= kMaxRecent) {
            return;
        }
        std::error_code file_ec;
        if (!std::filesystem::is_regular_file(candidate, file_ec)) {
            return;
        }
        for (const auto& existing : info.recent_paths) {
            if (EqualsIgnoreCase(existing, candidate)) {
                return;
            }
        }
        info.recent_paths.push_back(candidate);
    };

    wchar_t win_dir_buf[MAX_PATH]{};
    const UINT win_dir_len = ::GetWindowsDirectoryW(win_dir_buf, MAX_PATH);
    const std::wstring web_screen_dir = (win_dir_len > 0 && win_dir_len < MAX_PATH)
        ? (std::wstring(win_dir_buf, win_dir_len) + L"\\Web\\Screen")
        : std::wstring(L"C:\\Windows\\Web\\Screen");

    wchar_t progdata_buf[MAX_PATH]{};
    const DWORD progdata_len = ::GetEnvironmentVariableW(L"ProgramData", progdata_buf, MAX_PATH);
    const std::wstring system_data_dir = (!user_sid.empty() && progdata_len > 0 && progdata_len < MAX_PATH)
        ? std::format(
              L"{}\\Microsoft\\Windows\\SystemData\\{}\\ReadOnly",
              std::wstring_view(progdata_buf, progdata_len),
              user_sid)
        : std::wstring{};

    if (!info.current_image_path.empty()) {
        push_unique(info.current_image_path);
    }

    if (!protected_ls_key.empty()) {
        const std::wstring mru = ReadRegString(HKEY_LOCAL_MACHINE, protected_ls_key.c_str(), L"");
        for (wchar_t raw_ch : mru) {
            const wchar_t ch = static_cast<wchar_t>(std::towupper(raw_ch));
            if (ch < L'A' || ch > L'Z') {
                continue;
            }
            std::wstring resolved;
            if (ch >= L'U' && ch <= L'Z') {
                // Built-in Windows Screen slots: Z -> img100.jpg, Y -> img101.jpg, ...
                const int img_num = 100 + static_cast<int>(L'Z' - ch);
                resolved = std::format(L"{}\\img{}.jpg", web_screen_dir, img_num);
            } else {
                // User-picked custom slots (A..T): prefer OriginalFile_<slot> PIDL, fallback to cached LockScreen.jpg
                resolved = DecodeLockScreenSlotOriginalPath(ch);
                std::error_code slot_ec;
                if (resolved.empty() || !std::filesystem::is_regular_file(resolved, slot_ec)) {
                    if (!system_data_dir.empty()) {
                        resolved = std::format(
                            L"{}\\LockScreen_{}\\LockScreen.jpg", system_data_dir, ch);
                    }
                }
            }
            if (!resolved.empty()) {
                std::error_code check_ec;
                if (std::filesystem::is_regular_file(resolved, check_ec)) {
                    if (info.current_image_path.empty()) {
                        info.current_image_path = resolved;
                    }
                    push_unique(resolved);
                }
            }
            if (info.recent_paths.size() >= kMaxRecent) {
                break;
            }
        }
    }

    // Fallback: inspect Lock Screen Creative asset path in HKCU (orientation-aware)
    if (info.current_image_path.empty()) {
        const bool is_portrait = ::GetSystemMetrics(SM_CYSCREEN) > ::GetSystemMetrics(SM_CXSCREEN);
        const wchar_t* const primary_val = is_portrait ? L"PortraitAssetPath" : L"LandscapeAssetPath";
        const wchar_t* const fallback_val = is_portrait ? L"LandscapeAssetPath" : L"PortraitAssetPath";
        std::wstring creative = ReadRegString(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Lock Screen\\Creative",
            primary_val);
        if (creative.empty() || !std::filesystem::is_regular_file(creative, ec)) {
            creative = ReadRegString(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Lock Screen\\Creative",
                fallback_val);
        }
        if (!creative.empty() && std::filesystem::is_regular_file(creative, ec)) {
            info.current_image_path = creative;
            push_unique(creative);
        }
    }

    // Pad remaining recent slots with built-in C:\Windows\Web\Screen\img100..img105.jpg
    for (int img_num = 100; img_num <= 105 && info.recent_paths.size() < kMaxRecent; ++img_num) {
        const std::wstring builtin = std::format(L"{}\\img{}.jpg", web_screen_dir, img_num);
        push_unique(builtin);
        if (info.current_image_path.empty() && !info.recent_paths.empty()) {
            info.current_image_path = info.recent_paths.front();
        }
    }

    return info;
}

bool SetLockScreenWallpaper(const std::wstring& image_path, std::wstring& out_error) {
    out_error.clear();
    if (image_path.empty()) {
        out_error = L"Empty image path";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(image_path, ec)) {
        out_error = L"Image file not found";
        return false;
    }

    bool init_here = false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        init_here = true;
    } catch (const winrt::hresult_error& e) {
        if (e.code() != RPC_E_CHANGED_MODE) {
            out_error = e.message().c_str();
            return false;
        }
    }

    bool ok = false;
    try {
        const auto file =
            winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(image_path).get();
        winrt::Windows::System::UserProfile::LockScreen::SetImageFileAsync(file).get();
        ok = true;
    } catch (const winrt::hresult_error& e) {
        out_error = e.message().c_str();
        LS_LOG_WARN(
            "OS.SystemExtras",
            "SetLockScreenWallpaper failed: hr=0x{:08X}",
            static_cast<uint32_t>(e.code()));
    } catch (...) {
        out_error = L"Unexpected error setting lock screen image";
    }

    if (init_here) {
        winrt::uninit_apartment();
    }
    return ok;
}

bool SetShowLockScreenBackgroundOnSignIn(bool enable, bool* out_cancelled) {
    return SetPolicyDwordValue(
        L"SOFTWARE\\Policies\\Microsoft\\Windows\\System",
        L"DisableLogonBackgroundImage",
        enable ? 0u : 1u,
        out_cancelled);
}

bool SetSignInBackgroundBlur(bool enable, bool* out_cancelled) {
    return SetPolicyDwordValue(
        L"SOFTWARE\\Policies\\Microsoft\\Windows\\System",
        L"DisableAcrylicBackgroundOnLogon",
        enable ? 0u : 1u,
        out_cancelled);
}

// ============================================================================
// 2. Mouse Essentials
// ============================================================================

MouseSettingsSnapshot QueryMouseSettings() {
    MouseSettingsSnapshot snap{};
    snap.swap_buttons = (::GetSystemMetrics(SM_SWAPBUTTON) != 0);

    int speed = 10;
    if (::SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0) != FALSE) {
        snap.pointer_speed = static_cast<uint32_t>(std::clamp(speed, 1, 20));
    }

    int mouse_params[3] = {0, 0, 0};
    if (::SystemParametersInfoW(SPI_GETMOUSE, 0, mouse_params, 0) != FALSE) {
        snap.enhance_pointer_precision = (mouse_params[2] != 0);
    }

    UINT wheel_lines = 3;
    if (::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheel_lines, 0) != FALSE) {
        snap.wheel_scroll_lines = wheel_lines;
    }
    return snap;
}

bool SetMouseSwapButtons(bool swap_buttons) {
    return ::SystemParametersInfoW(
               SPI_SETMOUSEBUTTONSWAP,
               swap_buttons ? TRUE : FALSE,
               nullptr,
               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetMousePointerSpeed(uint32_t speed) {
    const uint32_t clamped = std::clamp(speed, 1u, 20u);
    return ::SystemParametersInfoW(
               SPI_SETMOUSESPEED,
               0,
               reinterpret_cast<void*>(static_cast<uintptr_t>(clamped)),
               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetMouseEnhancePrecision(bool enable) {
    int params[3] = {enable ? 6 : 0, enable ? 10 : 0, enable ? 1 : 0};
    return ::SystemParametersInfoW(
               SPI_SETMOUSE,
               0,
               params,
               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

bool SetMouseWheelScrollLines(uint32_t lines) {
    return ::SystemParametersInfoW(
               SPI_SETWHEELSCROLLLINES,
               lines,
               nullptr,
               SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) != FALSE;
}

// ============================================================================
// 3. Date & Time
// ============================================================================

DateTimeSnapshot QueryDateTimeSnapshot() {
    DateTimeSnapshot snap{};

    DYNAMIC_TIME_ZONE_INFORMATION cur{};
    const DWORD tz_id = ::GetDynamicTimeZoneInformation(&cur);
    if (tz_id != TIME_ZONE_ID_INVALID) {
        snap.current_tz_key = cur.TimeZoneKeyName;
        snap.auto_dst_enabled = (cur.DynamicDaylightTimeDisabled == FALSE);
        snap.current_tz_supports_dst =
            (cur.StandardDate.wMonth != 0 && cur.DaylightDate.wMonth != 0);
    }

    constexpr wchar_t kTzRegRoot[] =
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Time Zones\\";

    for (DWORD idx = 0;; ++idx) {
        DYNAMIC_TIME_ZONE_INFORMATION dtzi{};
        const DWORD rc = ::EnumDynamicTimeZoneInformation(idx, &dtzi);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc != ERROR_SUCCESS) {
            continue;
        }

        TimeZoneEntry entry{};
        entry.key_name = dtzi.TimeZoneKeyName;
        entry.bias_minutes = static_cast<int32_t>(dtzi.Bias);
        entry.supports_dst = (dtzi.StandardDate.wMonth != 0 && dtzi.DaylightDate.wMonth != 0);

        const std::wstring reg_path = std::wstring(kTzRegRoot) + entry.key_name;
        entry.display_name = ReadRegString(HKEY_LOCAL_MACHINE, reg_path.c_str(), L"Display");
        if (entry.display_name.empty()) {
            entry.display_name = dtzi.StandardName[0] != L'\0' ? dtzi.StandardName : entry.key_name;
        }

        if (EqualsIgnoreCase(entry.key_name, snap.current_tz_key)) {
            snap.current_tz_display = entry.display_name;
            snap.current_tz_supports_dst = entry.supports_dst;
        }
        snap.time_zones.push_back(std::move(entry));
    }

    std::sort(
        snap.time_zones.begin(),
        snap.time_zones.end(),
        [](const TimeZoneEntry& a, const TimeZoneEntry& b) {
            if (a.bias_minutes != b.bias_minutes) {
                return a.bias_minutes > b.bias_minutes; // UTC-12 (+720) -> UTC+14 (-840)
            }
            return a.display_name < b.display_name;
        });

    if (snap.current_tz_display.empty()) {
        snap.current_tz_display =
            snap.current_tz_key.empty() ? std::wstring(cur.StandardName) : snap.current_tz_key;
    }

    std::wstring ntp = ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Services\\W32Time\\Parameters",
        L"NtpServer");
    if (const size_t comma = ntp.find(L','); comma != std::wstring::npos) {
        ntp.resize(comma);
    }
    snap.ntp_server = TrimWhitespace(ntp);
    if (snap.ntp_server.empty()) {
        snap.ntp_server = L"time.windows.com";
    }

    return snap;
}

bool SetTimeZoneByKey(std::wstring_view tz_key, bool auto_dst, std::wstring& out_error) {
    out_error.clear();
    if (tz_key.empty()) {
        out_error = L"Invalid time zone";
        return false;
    }

    DYNAMIC_TIME_ZONE_INFORMATION target{};
    bool found = false;
    for (DWORD idx = 0;; ++idx) {
        DYNAMIC_TIME_ZONE_INFORMATION dtzi{};
        const DWORD rc = ::EnumDynamicTimeZoneInformation(idx, &dtzi);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc == ERROR_SUCCESS && EqualsIgnoreCase(dtzi.TimeZoneKeyName, tz_key)) {
            target = dtzi;
            found = true;
            break;
        }
    }
    if (!found) {
        out_error = L"Time zone not found";
        return false;
    }

    target.DynamicDaylightTimeDisabled = auto_dst ? FALSE : TRUE;

    // Enable SE_TIME_ZONE_NAME privilege on current token (held by standard users on Win11)
    HANDLE token = nullptr;
    bool priv_adjusted = false;
    TOKEN_PRIVILEGES prev_tp{};
    DWORD prev_len = sizeof(prev_tp);
    if (::OpenProcessToken(
            ::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) != FALSE) {
        LUID luid{};
        if (::LookupPrivilegeValueW(nullptr, SE_TIME_ZONE_NAME, &luid) != FALSE) {
            TOKEN_PRIVILEGES tp{};
            tp.PrivilegeCount = 1;
            tp.Privileges[0].Luid = luid;
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            if (::AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), &prev_tp, &prev_len) !=
                    FALSE &&
                ::GetLastError() == ERROR_SUCCESS) {
                priv_adjusted = true;
            }
        }
    }

    const BOOL ok = ::SetDynamicTimeZoneInformation(&target);
    const DWORD err = ::GetLastError();

    if (token != nullptr) {
        if (priv_adjusted) {
            (void)::AdjustTokenPrivileges(token, FALSE, &prev_tp, 0, nullptr, nullptr);
        }
        ::CloseHandle(token);
    }

    if (ok == FALSE) {
        out_error = std::format(L"SetDynamicTimeZoneInformation failed ({})", err);
        return false;
    }

    (void)::SendNotifyMessageW(HWND_BROADCAST, WM_TIMECHANGE, 0, 0);
    return true;
}

bool SyncSystemTimeNow(std::wstring& out_error) {
    out_error.clear();
    DWORD exit_code = 1;
    if (RunHiddenAndWait(L"w32tm.exe /resync /nowait", 10000, &exit_code)) {
        return true;
    }
    // W32Time service may be stopped or require elevation: start & resync elevated
    if (RunElevatedAndWait(
            L"cmd.exe", L"/c \"net start w32time >nul 2>&1 & w32tm /resync /force\"", &exit_code)) {
        return true;
    }
    out_error = L"Time sync failed";
    return false;
}

void LaunchLegacyDateTimeDialog() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"shell32.dll,Control_RunDLL timedate.cpl";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

// ============================================================================
// 5. System Proxy
// ============================================================================

SystemProxySnapshot QuerySystemProxy() {
    SystemProxySnapshot snap{};
    constexpr wchar_t kSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";

    if (const auto en = ReadRegDword(HKEY_CURRENT_USER, kSubKey, L"ProxyEnable"); en.has_value()) {
        snap.enabled = (*en != 0u);
    }
    snap.server = TrimWhitespace(ReadRegString(HKEY_CURRENT_USER, kSubKey, L"ProxyServer"));

    const std::wstring raw_override =
        TrimWhitespace(ReadRegString(HKEY_CURRENT_USER, kSubKey, L"ProxyOverride"));
    if (!raw_override.empty()) {
        std::wstring cleaned;
        bool has_local = false;
        size_t pos = 0;
        while (pos <= raw_override.size()) {
            size_t next = raw_override.find(L';', pos);
            if (next == std::wstring::npos) {
                next = raw_override.size();
            }
            const std::wstring part = TrimWhitespace(std::wstring_view(raw_override).substr(pos, next - pos));
            if (!part.empty()) {
                if (EqualsIgnoreCase(part, L"<local>")) {
                    has_local = true;
                } else {
                    if (!cleaned.empty()) {
                        cleaned.push_back(L';');
                    }
                    cleaned.append(part);
                }
            }
            if (next >= raw_override.size()) {
                break;
            }
            pos = next + 1;
        }
        snap.bypass_local = has_local;
        snap.bypass_list = std::move(cleaned);
    } else {
        snap.bypass_local = false;
    }

    snap.pac_url = TrimWhitespace(ReadRegString(HKEY_CURRENT_USER, kSubKey, L"AutoConfigURL"));
    snap.pac_enabled = !snap.pac_url.empty();
    return snap;
}

bool ValidatePacUrl(
    std::wstring_view url,
    std::wstring& out_reason,
    bool is_english) {
    out_reason.clear();
    const std::wstring trimmed = TrimWhitespace(url);
    if (trimmed.empty()) {
        return true; // Empty clears PAC URL
    }
    if (trimmed.size() > 512) {
        out_reason = is_english ? L"PAC URL is too long." : L"脚本地址过长。";
        return false;
    }
    for (wchar_t ch : trimmed) {
        if (std::iswspace(ch) != 0 || ch < 0x20 || ch == L'"') {
            out_reason = is_english
                ? L"URL cannot contain spaces or quotes."
                : L"地址不能包含空格或引号。";
            return false;
        }
    }
    const auto starts_ci = [&](std::wstring_view prefix) {
        if (trimmed.size() < prefix.size()) return false;
        for (size_t i = 0; i < prefix.size(); ++i) {
            if (std::towlower(trimmed[i]) != std::towlower(prefix[i])) return false;
        }
        return true;
    };
    if (!starts_ci(L"http://") && !starts_ci(L"https://") && !starts_ci(L"file://")) {
        out_reason = is_english
            ? L"URL must start with http://, https://, or file://."
            : L"地址需以 http://、https:// 或 file:// 开头。";
        return false;
    }
    return true;
}

bool ApplySystemProxy(const SystemProxySnapshot& next) {
    constexpr wchar_t kSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kSubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE | KEY_WOW64_64KEY,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS) {
        return false;
    }
    ScopedHKey guard(hkey);

    const DWORD enable_val = next.enabled ? 1u : 0u;
    if (::RegSetValueExW(
            hkey,
            L"ProxyEnable",
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&enable_val),
            sizeof(enable_val)) != ERROR_SUCCESS) {
        return false;
    }

    const std::wstring server = TrimWhitespace(next.server);
    if (!server.empty()) {
        (void)::RegSetValueExW(
            hkey,
            L"ProxyServer",
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(server.c_str()),
            static_cast<DWORD>((server.size() + 1u) * sizeof(wchar_t)));
    } else {
        (void)::RegDeleteValueW(hkey, L"ProxyServer");
    }

    std::wstring override_str;
    const std::wstring raw_bypass = TrimWhitespace(next.bypass_list);
    if (!raw_bypass.empty()) {
        size_t pos = 0;
        while (pos <= raw_bypass.size()) {
            size_t next_pos = raw_bypass.find(L';', pos);
            if (next_pos == std::wstring::npos) {
                next_pos = raw_bypass.size();
            }
            const std::wstring part = TrimWhitespace(
                std::wstring_view(raw_bypass).substr(pos, next_pos - pos));
            if (!part.empty() && !EqualsIgnoreCase(part, L"<local>")) {
                if (!override_str.empty()) {
                    override_str.push_back(L';');
                }
                override_str.append(part);
            }
            if (next_pos >= raw_bypass.size()) {
                break;
            }
            pos = next_pos + 1;
        }
    }
    if (next.bypass_local) {
        if (!override_str.empty()) {
            override_str.push_back(L';');
        }
        override_str.append(L"<local>");
    }
    if (!override_str.empty()) {
        (void)::RegSetValueExW(
            hkey,
            L"ProxyOverride",
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(override_str.c_str()),
            static_cast<DWORD>((override_str.size() + 1u) * sizeof(wchar_t)));
    } else {
        (void)::RegDeleteValueW(hkey, L"ProxyOverride");
    }

    const std::wstring pac_url = next.pac_enabled ? TrimWhitespace(next.pac_url) : std::wstring{};
    if (!pac_url.empty()) {
        (void)::RegSetValueExW(
            hkey,
            L"AutoConfigURL",
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(pac_url.c_str()),
            static_cast<DWORD>((pac_url.size() + 1u) * sizeof(wchar_t)));
    } else {
        (void)::RegDeleteValueW(hkey, L"AutoConfigURL");
    }

    // Apply via WinINet INTERNET_OPTION_PER_CONNECTION_OPTION so DefaultConnectionSettings
    // binary blob and Chromium/Edge/WebView2 pick up manual proxy, bypass, and PAC atomically,
    // without any static wininet.dll import.
    using PfnInternetSetOptionW = BOOL(WINAPI*)(void*, DWORD, void*, DWORD);
    using PfnInternetQueryOptionW = BOOL(WINAPI*)(void*, DWORD, void*, LPDWORD);
    if (HMODULE hwininet = ::LoadLibraryExW(L"wininet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hwininet != nullptr) {
        if (auto pfn = reinterpret_cast<PfnInternetSetOptionW>(
                ::GetProcAddress(hwininet, "InternetSetOptionW"));
            pfn != nullptr) {
            DWORD flags = PROXY_TYPE_DIRECT;
            if (auto pfn_query = reinterpret_cast<PfnInternetQueryOptionW>(
                    ::GetProcAddress(hwininet, "InternetQueryOptionW"));
                pfn_query != nullptr) {
                INTERNET_PER_CONN_OPTIONW qopt{};
                qopt.dwOption = INTERNET_PER_CONN_FLAGS;
                INTERNET_PER_CONN_OPTION_LISTW qlist{};
                qlist.dwSize = sizeof(qlist);
                qlist.pszConnection = nullptr;
                qlist.dwOptionCount = 1;
                qlist.pOptions = &qopt;
                DWORD qsize = sizeof(qlist);
                if (pfn_query(nullptr, INTERNET_OPTION_PER_CONNECTION_OPTION, &qlist, &qsize) != FALSE) {
                    flags |= (qopt.Value.dwValue & PROXY_TYPE_AUTO_DETECT);
                }
            }
            if (next.enabled && !server.empty()) {
                flags |= PROXY_TYPE_PROXY;
            }
            if (!pac_url.empty()) {
                flags |= PROXY_TYPE_AUTO_PROXY_URL;
            }
            std::wstring server_mut = server;
            std::wstring bypass_mut = override_str;
            std::wstring pac_mut = pac_url;

            INTERNET_PER_CONN_OPTIONW opts[4]{};
            opts[0].dwOption = INTERNET_PER_CONN_FLAGS;
            opts[0].Value.dwValue = flags;
            opts[1].dwOption = INTERNET_PER_CONN_PROXY_SERVER;
            opts[1].Value.pszValue = server_mut.data();
            opts[2].dwOption = INTERNET_PER_CONN_PROXY_BYPASS;
            opts[2].Value.pszValue = bypass_mut.data();
            opts[3].dwOption = INTERNET_PER_CONN_AUTOCONFIG_URL;
            opts[3].Value.pszValue = pac_mut.data();

            INTERNET_PER_CONN_OPTION_LISTW opt_list{};
            opt_list.dwSize = sizeof(opt_list);
            opt_list.pszConnection = nullptr; // LAN / default connection
            opt_list.dwOptionCount = 4;
            opt_list.dwOptionError = 0;
            opt_list.pOptions = opts;

            (void)pfn(nullptr, INTERNET_OPTION_PER_CONNECTION_OPTION, &opt_list, sizeof(opt_list));
            (void)pfn(nullptr, INTERNET_OPTION_SETTINGS_CHANGED, nullptr, 0);
            (void)pfn(nullptr, INTERNET_OPTION_REFRESH, nullptr, 0);
        }
        ::FreeLibrary(hwininet);
    }

    return true;
}

void LaunchNetworkConnectionsDialog() {
    LaunchRequest req{};
    req.target = L"rundll32.exe";
    req.arguments = L"shell32.dll,Control_RunDLL ncpa.cpl";
    req.kind = LaunchTargetKind::Win32App;
    ProcessLauncher::LaunchAsync(std::move(req));
}

// ============================================================================
// 6. Device About, Rename This PC & Windows Activation
// ============================================================================

namespace {

[[nodiscard]] std::wstring CollapseWhitespace(std::wstring_view sv) {
    std::wstring out;
    out.reserve(sv.size());
    bool in_space = true;
    for (wchar_t ch : sv) {
        if (std::iswspace(ch) != 0) {
            if (!in_space) {
                out.push_back(L' ');
                in_space = true;
            }
        } else {
            out.push_back(ch);
            in_space = false;
        }
    }
    while (!out.empty() && out.back() == L' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::wstring FormatByteSizeCompact(uint64_t bytes) {
    if (bytes == 0) {
        return {};
    }
    constexpr double kKb = 1024.0;
    constexpr double kMb = kKb * 1024.0;
    constexpr double kGb = kMb * 1024.0;
    constexpr double kTb = kGb * 1024.0;
    const double b = static_cast<double>(bytes);
    if (b >= kTb) {
        const double tb = b / kTb;
        if (std::abs(tb - std::round(tb)) < 0.05) {
            return std::format(L"{:.0f} TB", std::round(tb));
        }
        return (tb >= 10.0) ? std::format(L"{:.1f} TB", tb) : std::format(L"{:.2f} TB", tb);
    }
    if (b >= kGb) {
        const double gb = b / kGb;
        if (std::abs(gb - std::round(gb)) < 0.05 || gb >= 100.0) {
            return std::format(L"{:.0f} GB", std::round(gb));
        }
        return std::format(L"{:.1f} GB", gb);
    }
    return std::format(L"{:.0f} MB", std::round(b / kMb));
}

[[nodiscard]] std::wstring FormatVramGb(uint64_t bytes) {
    // 960 MiB threshold: filters out typical 128 MB / 512 MB iGPU UMA segments
    // while keeping 1 GB+ discrete cards and explicitly allocated >=1 GB UMA.
    constexpr uint64_t kMinDedicatedVram = 960ull * 1024ull * 1024ull;
    if (bytes < kMinDedicatedVram) {
        return {};
    }
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    const double rounded = std::round(gb);
    // Dedicated GPU VRAM often reports slightly below nominal GiB (e.g. 15.87 GB for 16 GB)
    if (rounded >= 1.0 && std::abs(gb - rounded) / rounded <= 0.04) {
        return std::format(L"{:.0f} GB", rounded);
    }
    return std::format(L"{:.1f} GB", gb);
}

[[nodiscard]] bool ContainsIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (EqualsIgnoreCase(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool StartsWithIgnoreCase(std::wstring_view s, std::wstring_view prefix) noexcept {
    return s.size() >= prefix.size() && EqualsIgnoreCase(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool EndsWithIgnoreCase(std::wstring_view s, std::wstring_view suffix) noexcept {
    return s.size() >= suffix.size() &&
        EqualsIgnoreCase(s.substr(s.size() - suffix.size()), suffix);
}

[[nodiscard]] std::wstring StripTrademarkSymbols(std::wstring_view raw) {
    std::wstring s(raw);
    static constexpr std::wstring_view kTokens[] = {
        L"(R)", L"(TM)", L"(C)", L"\u00AE", L"\u2122", L"\u00A9",
    };
    for (const auto tok : kTokens) {
        size_t pos = 0;
        while (pos + tok.size() <= s.size()) {
            if (EqualsIgnoreCase(std::wstring_view(s).substr(pos, tok.size()), tok)) {
                s.erase(pos, tok.size());
            } else {
                ++pos;
            }
        }
    }
    return CollapseWhitespace(s);
}

[[nodiscard]] std::wstring CleanCpuShortName(std::wstring_view raw) {
    std::wstring s = StripTrademarkSymbols(raw);
    if (s.empty()) {
        return {};
    }

    // Strip leading Intel generation prefix like "12th Gen " / "13th Gen "
    if (s.size() > 8u && std::iswdigit(s[0]) != 0) {
        size_t d = 0;
        while (d < s.size() && std::iswdigit(s[d]) != 0) {
            ++d;
        }
        if (d > 0u && d <= 2u && d + 7u <= s.size()) {
            const std::wstring_view suf = std::wstring_view(s).substr(d, 7u);
            if (EqualsIgnoreCase(suf, L"th Gen ") ||
                EqualsIgnoreCase(suf, L"st Gen ") ||
                EqualsIgnoreCase(suf, L"nd Gen ") ||
                EqualsIgnoreCase(suf, L"rd Gen ")) {
                s.erase(0, d + 7u);
            }
        }
    }

    // Strip "@ 3.70GHz" frequency suffix (shown cleanly in sub-value)
    if (const size_t at_pos = s.find(L" @"); at_pos != std::wstring::npos) {
        s.erase(at_pos);
    }

    // Qualcomm Snapdragon strings like "Snapdragon X Elite - X1E80100 - Qualcomm Oryon CPU"
    if (StartsWithIgnoreCase(s, L"Snapdragon ")) {
        if (const size_t dash = s.find(L" - "); dash != std::wstring::npos && dash >= 12u) {
            s.erase(dash);
        }
    }

    // Strip AMD integrated graphics suffix "with Radeon Graphics" / "w/ Radeon ..."
    for (const std::wstring_view marker : {L" with Radeon", L" w/ Radeon"}) {
        for (size_t i = 0; i + marker.size() <= s.size(); ++i) {
            if (EqualsIgnoreCase(std::wstring_view(s).substr(i, marker.size()), marker)) {
                s.erase(i);
                break;
            }
        }
    }

    // Strip trailing " N-Core Processor" (common on AMD Ryzen strings)
    if (EndsWithIgnoreCase(s, L"-Core Processor")) {
        const size_t end_marker = s.size() - 15u;
        size_t k = end_marker;
        while (k > 0u && std::iswdigit(s[k - 1u]) != 0) {
            --k;
        }
        if (k < end_marker && k > 0u && s[k - 1u] == L' ') {
            s.erase(k - 1u);
        }
    }

    for (const std::wstring_view tail : {L" Processor", L" CPU"}) {
        if (EndsWithIgnoreCase(s, tail)) {
            s.erase(s.size() - tail.size());
        }
    }
    return CollapseWhitespace(s);
}

[[nodiscard]] std::wstring CleanGpuShortName(std::wstring_view raw) {
    std::wstring s = StripTrademarkSymbols(raw);
    if (s.empty()) {
        return {};
    }

    if (StartsWithIgnoreCase(s, L"NVIDIA GeForce ")) {
        s.erase(7u, 8u); // "NVIDIA GeForce RTX 4070" -> "NVIDIA RTX 4070"
    }
    if (EndsWithIgnoreCase(s, L" GPU")) {
        s.erase(s.size() - 4u);
    }
    if (EndsWithIgnoreCase(s, L" Graphics")) {
        const std::wstring_view base = std::wstring_view(s).substr(0, s.size() - 9u);
        // Keep "Graphics" for generic names like "Intel UHD Graphics" / "AMD Radeon Graphics",
        // but strip it when a specific model token already precedes it (e.g. "Intel Arc A770", "Intel Iris Xe").
        const bool keep_graphics =
            EndsWithIgnoreCase(base, L" UHD") ||
            EndsWithIgnoreCase(base, L" HD") ||
            EndsWithIgnoreCase(base, L" Radeon") ||
            EndsWithIgnoreCase(base, L" Arc") ||
            EndsWithIgnoreCase(base, L" Iris");
        if (!keep_graphics && !base.empty()) {
            s.resize(base.size());
        }
    }
    return CollapseWhitespace(s);
}

[[nodiscard]] std::wstring FormatCpuFrequencyGhz(uint32_t mhz) {
    if (mhz == 0u) {
        return {};
    }
    if (mhz >= 1000u) {
        return std::format(L"{:.2f} GHz", static_cast<double>(mhz) / 1000.0);
    }
    return std::format(L"{} MHz", mhz);
}

[[nodiscard]] uint32_t QueryCpuBaseFrequencyMhz(uint32_t logical_cores) {
    struct LocalProcessorPowerInformation {
        ULONG Number;
        ULONG MaxMhz;
        ULONG CurrentMhz;
        ULONG MhzLimit;
        ULONG MaxIdleState;
        ULONG CurrentIdleState;
    };

    const uint32_t count = (logical_cores > 0u && logical_cores <= 1024u) ? logical_cores : 1u;
    std::vector<LocalProcessorPowerInformation> infos(count);
    const NTSTATUS status = ::CallNtPowerInformation(
        ProcessorInformation,
        nullptr,
        0,
        infos.data(),
        static_cast<ULONG>(infos.size() * sizeof(LocalProcessorPowerInformation)));
    if (status == 0) {
        uint32_t best_mhz = 0u;
        for (const auto& info : infos) {
            if (info.MaxMhz > best_mhz && info.MaxMhz < 20000u) {
                best_mhz = static_cast<uint32_t>(info.MaxMhz);
            }
        }
        if (best_mhz > 0u) {
            return best_mhz;
        }
    }

    if (const auto reg_mhz = ReadRegDword(
            HKEY_LOCAL_MACHINE,
            L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
            L"~MHz");
        reg_mhz.has_value() && *reg_mhz > 0u && *reg_mhz < 20000u) {
        return *reg_mhz;
    }
    return 0u;
}

// Query WDDM kernel D3DKMT_ADAPTERTYPE bitmask for a DXGI LUID via gdi32.dll
// (instant kernel query, zero GPU power-up, accurately detects IndirectDisplayDevice / software / hybrid GPUs).
[[nodiscard]] bool QueryWddmAdapterTypeFlags(LUID luid, uint32_t& out_flags) noexcept {
    out_flags = 0u;
    HMODULE hgdi = ::GetModuleHandleW(L"gdi32.dll");
    if (hgdi == nullptr) {
        return false;
    }

    struct LocalOpenAdapterFromLuid {
        LUID AdapterLuid;
        UINT hAdapter;
    };
    struct LocalCloseAdapter {
        UINT hAdapter;
    };
    struct LocalQueryAdapterInfo {
        UINT hAdapter;
        UINT Type;
        void* pPrivateDriverData;
        UINT PrivateDriverDataSize;
    };

    using FnOpen = LONG(WINAPI*)(LocalOpenAdapterFromLuid*);
    using FnClose = LONG(WINAPI*)(const LocalCloseAdapter*);
    using FnQuery = LONG(WINAPI*)(const LocalQueryAdapterInfo*);

    const auto p_open = reinterpret_cast<FnOpen>(::GetProcAddress(hgdi, "D3DKMTOpenAdapterFromLuid"));
    const auto p_close = reinterpret_cast<FnClose>(::GetProcAddress(hgdi, "D3DKMTCloseAdapter"));
    const auto p_query = reinterpret_cast<FnQuery>(::GetProcAddress(hgdi, "D3DKMTQueryAdapterInfo"));
    if (p_open == nullptr || p_close == nullptr || p_query == nullptr) {
        return false;
    }

    LocalOpenAdapterFromLuid open_req{};
    open_req.AdapterLuid = luid;
    if (p_open(&open_req) != 0 || open_req.hAdapter == 0u) {
        return false;
    }

    constexpr UINT kKmtQaiTypeAdapterType = 15u;
    uint32_t flags = 0u;
    LocalQueryAdapterInfo q{};
    q.hAdapter = open_req.hAdapter;
    q.Type = kKmtQaiTypeAdapterType;
    q.pPrivateDriverData = &flags;
    q.PrivateDriverDataSize = sizeof(flags);
    const LONG q_status = p_query(&q);

    LocalCloseAdapter close_req{open_req.hAdapter};
    (void)p_close(&close_req);

    if (q_status != 0) {
        return false;
    }
    out_flags = flags;
    return true;
}

[[nodiscard]] bool IsIntegratedGpu(const DXGI_ADAPTER_DESC1& desc, std::wstring_view name) noexcept {
    constexpr uint64_t kDiscreteMinVram = 960ull * 1024ull * 1024ull;
    const uint64_t vram = static_cast<uint64_t>(desc.DedicatedVideoMemory);

    // Qualcomm Adreno on ARM64 SoCs (e.g. Surface Pro 11) is always integrated UMA
    if (desc.VendorId == 0x5143u || desc.VendorId == 0x4D4Fu || ContainsIgnoreCase(name, L"Adreno")) {
        return true;
    }
    // NVIDIA Windows GPUs are always discrete
    if (desc.VendorId == 0x10DEu) {
        return false;
    }
    // Intel: Arc A/B discrete cards have >= 1 GB dedicated VRAM and no UHD/Iris/HD marker
    if (desc.VendorId == 0x8086u) {
        if (vram < kDiscreteMinVram) {
            return true;
        }
        return ContainsIgnoreCase(name, L"UHD") ||
               ContainsIgnoreCase(name, L"Iris") ||
               ContainsIgnoreCase(name, L"HD Graphics");
    }
    // AMD: integrated Radeon APU graphics vs discrete Radeon RX / PRO
    if (desc.VendorId == 0x1002u) {
        if (vram < kDiscreteMinVram) {
            return true;
        }
        if (ContainsIgnoreCase(name, L"RX ") || ContainsIgnoreCase(name, L"PRO W")) {
            return false;
        }
        static constexpr std::wstring_view kAmdIgpuTokens[] = {
            L"780M", L"760M", L"740M", L"680M", L"660M", L"880M", L"890M",
            L"8060S", L"8050S", L"Vega",
        };
        for (const auto tok : kAmdIgpuTokens) {
            if (ContainsIgnoreCase(name, tok)) {
                return true;
            }
        }
        const std::wstring clean = StripTrademarkSymbols(name);
        if (EqualsIgnoreCase(clean, L"AMD Radeon Graphics")) {
            return true;
        }
        return false;
    }
    return vram < kDiscreteMinVram;
}

[[nodiscard]] std::wstring CleanVendorDisplayName(std::wstring_view raw_mfr) {
    std::wstring m = CollapseWhitespace(raw_mfr);
    if (m.empty()) {
        return {};
    }
    if (StartsWithIgnoreCase(m, L"Gigabyte")) {
        return L"Gigabyte";
    }
    if (StartsWithIgnoreCase(m, L"ASUSTeK")) {
        return L"ASUS";
    }
    if (StartsWithIgnoreCase(m, L"Micro-Star International") || EqualsIgnoreCase(m, L"MSI")) {
        return L"MSI";
    }
    if (StartsWithIgnoreCase(m, L"Microsoft Corporation")) {
        return L"Microsoft";
    }
    static constexpr std::wstring_view kCorpSuffixes[] = {
        L" Technology Co., Ltd.",
        L" Technology Co.,Ltd.",
        L" Co., Ltd.",
        L" Co.,Ltd.",
        L" COMPUTER INC.",
        L" Computer Inc.",
        L" Corporation",
        L" Corp.",
        L" Inc.",
    };
    for (const auto suf : kCorpSuffixes) {
        if (EndsWithIgnoreCase(m, suf) && m.size() > suf.size()) {
            m.resize(m.size() - suf.size());
            break;
        }
    }
    return CollapseWhitespace(m);
}

[[nodiscard]] bool IsPortableChassisType(uint8_t chassis) noexcept {
    // SMBIOS Type 3 Chassis Types: Portable(8), Laptop(9), Notebook(10), Hand Held(11),
    // Sub Notebook(14), Tablet(30), Convertible(31), Detachable(32)
    switch (chassis) {
        case 8u:
        case 9u:
        case 10u:
        case 11u:
        case 14u:
        case 30u:
        case 31u:
        case 32u:
            return true;
        default:
            return false;
    }
}

void QuerySmbiosHardwareInfo(
    uint32_t& out_speed_mts,
    std::wstring& out_type,
    bool& out_is_portable_chassis) {
    out_speed_mts = 0;
    out_type.clear();
    out_is_portable_chassis = false;

    constexpr DWORD kRsmbSig = 0x52534D42u; // 'RSMB'
    const UINT needed = ::GetSystemFirmwareTable(kRsmbSig, 0, nullptr, 0);
    if (needed <= 8u || needed > 4u * 1024u * 1024u) {
        return;
    }

    std::vector<uint8_t> buf(needed);
    if (::GetSystemFirmwareTable(kRsmbSig, 0, buf.data(), needed) != needed) {
        return;
    }

    auto read_u16 = [&](size_t off) -> uint16_t {
        uint16_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };
    auto read_u32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, buf.data() + off, sizeof(v));
        return v;
    };

    size_t pos = 8u; // Skip RawSMBIOSData header (8 bytes)
    while (pos + 4u <= buf.size()) {
        const uint8_t type = buf[pos];
        const uint8_t len = buf[pos + 1u];
        if (len < 4u || pos + len > buf.size()) {
            break;
        }
        if (type == 3u && len >= 0x06u) {
            const uint8_t chassis = buf[pos + 0x05u] & 0x7Fu;
            if (IsPortableChassisType(chassis)) {
                out_is_portable_chassis = true;
            }
        }
        if (type == 17u && len >= 0x15u) {
            const uint16_t size_field = read_u16(pos + 0x0Cu);
            if (size_field != 0u && size_field != 0xFFFFu) {
                if (out_type.empty() && len > 0x12u) {
                    switch (buf[pos + 0x12u]) {
                        case 0x18u: out_type = L"DDR3"; break;
                        case 0x1Au: out_type = L"DDR4"; break;
                        case 0x1Du: out_type = L"LPDDR3"; break;
                        case 0x1Eu: out_type = L"LPDDR4"; break;
                        case 0x22u: out_type = L"DDR5"; break;
                        case 0x23u: out_type = L"LPDDR5"; break;
                        default: break;
                    }
                }
                uint32_t rated = (len >= 0x17u) ? static_cast<uint32_t>(read_u16(pos + 0x15u)) : 0u;
                uint32_t cfg = (len >= 0x22u) ? static_cast<uint32_t>(read_u16(pos + 0x20u)) : 0u;
                if (len >= 0x5Cu) {
                    if (rated == 0xFFFFu) {
                        rated = read_u32(pos + 0x54u);
                    }
                    if (cfg == 0xFFFFu) {
                        cfg = read_u32(pos + 0x58u);
                    }
                }
                const bool valid_cfg = (cfg > 0u && cfg != 0xFFFFu && cfg < 100000u);
                const bool valid_rated = (rated > 0u && rated != 0xFFFFu && rated < 100000u);
                const uint32_t chosen = valid_cfg ? cfg : (valid_rated ? rated : 0u);
                if (chosen > out_speed_mts) {
                    out_speed_mts = chosen;
                }
            }
        }
        pos += len;
        while (pos + 1u < buf.size() && !(buf[pos] == 0u && buf[pos + 1u] == 0u)) {
            ++pos;
        }
        pos += 2u;
    }
}

[[nodiscard]] std::wstring QueryWindowsBrandingLong() {
    std::wstring result;
    if (HMODULE hbrand = ::LoadLibraryExW(L"winbrand.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hbrand != nullptr) {
        using FnBrandingFormatString = LPWSTR(WINAPI*)(LPCWSTR);
        const auto p_fmt = reinterpret_cast<FnBrandingFormatString>(
            ::GetProcAddress(hbrand, "BrandingFormatString"));
        if (p_fmt != nullptr) {
            if (LPWSTR raw = p_fmt(L"%WINDOWS_LONG%"); raw != nullptr) {
                result = CollapseWhitespace(raw);
                ::GlobalFree(raw);
            }
        }
        ::FreeLibrary(hbrand);
    }
    return result;
}

[[nodiscard]] bool ContainsNonAscii(std::wstring_view sv) noexcept {
    for (wchar_t ch : sv) {
        if (ch >= 0x80) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring LocalizeWindowsEditionZh(
    std::wstring_view en_edition,
    std::wstring_view branding_long) {
    if (!branding_long.empty() && ContainsNonAscii(branding_long)) {
        return std::wstring(branding_long);
    }
    std::wstring out(en_edition);
    struct EditionReplacement {
        std::wstring_view en;
        std::wstring_view zh;
    };
    static constexpr EditionReplacement kMap[] = {
        {L"Pro for Workstations", L"专业工作站版"},
        {L"Pro Education", L"专业教育版"},
        {L"Pro N", L"专业版 N"},
        {L"Pro", L"专业版"},
        {L"Home Single Language", L"家庭单语言版"},
        {L"Home China", L"家庭中文版"},
        {L"Home N", L"家庭版 N"},
        {L"Home", L"家庭版"},
        {L"Enterprise LTSC", L"企业版 LTSC"},
        {L"Enterprise N", L"企业版 N"},
        {L"Enterprise", L"企业版"},
        {L"IoT Enterprise", L"IoT 企业版"},
        {L"Education N", L"教育版 N"},
        {L"Education", L"教育版"},
    };
    for (const auto& entry : kMap) {
        const size_t pos = out.rfind(entry.en);
        if (pos != std::wstring::npos && pos + entry.en.size() == out.size()) {
            out.replace(pos, entry.en.size(), entry.zh);
            break;
        }
    }
    return out;
}

void QueryTotalFixedStorage(uint64_t& out_total, uint64_t& out_free) {
    out_total = 0;
    out_free = 0;
    const DWORD mask = ::GetLogicalDrives();
    if (mask == 0) {
        return;
    }
    std::vector<std::wstring> seen_volumes;
    for (uint32_t bit = 0; bit < 26u; ++bit) {
        if ((mask & (1u << bit)) == 0u) {
            continue;
        }
        wchar_t root[4] = {static_cast<wchar_t>(L'A' + bit), L':', L'\\', L'\0'};
        if (::GetDriveTypeW(root) != DRIVE_FIXED) {
            continue;
        }
        wchar_t vol_name[64]{};
        if (::GetVolumeNameForVolumeMountPointW(root, vol_name, static_cast<DWORD>(std::size(vol_name))) != FALSE) {
            const std::wstring vol_str(vol_name);
            bool dup = false;
            for (const auto& existing : seen_volumes) {
                if (EqualsIgnoreCase(existing, vol_str)) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            seen_volumes.push_back(vol_str);
        }
        ULARGE_INTEGER total_bytes{};
        ULARGE_INTEGER free_bytes{};
        if (::GetDiskFreeSpaceExW(root, nullptr, &total_bytes, &free_bytes) != FALSE) {
            out_total += total_bytes.QuadPart;
            out_free += free_bytes.QuadPart;
        }
    }
}

[[nodiscard]] bool ContainsVirtualAdapterKeyword(std::wstring_view name) noexcept {
    static constexpr std::wstring_view kVirtualTokens[] = {
        L"Virtual",
        L"Basic Render",
        L"Indirect Display",
        L"IddSample",
        L"Parsec",
        L"MuMu",
        L"Spacedesk",
        L"Deskreen",
        L"LuminonCore",
        L"Oculus",
        L"Meta ",
        L"Amyuni",
        L"ToDesk",
        L"Sunlogin",
    };
    for (const auto tok : kVirtualTokens) {
        if (ContainsIgnoreCase(name, tok)) {
            return true;
        }
    }
    return false;
}

} // namespace

DeviceAboutSnapshot QueryDeviceAboutSnapshot() {
    DeviceAboutSnapshot snap{};

    auto query_comp_name = [](COMPUTER_NAME_FORMAT fmt) -> std::wstring {
        DWORD len = 0;
        (void)::GetComputerNameExW(fmt, nullptr, &len);
        if (len == 0) {
            return {};
        }
        std::wstring buf(len, L'\0');
        if (::GetComputerNameExW(fmt, buf.data(), &len) == FALSE) {
            return {};
        }
        buf.resize(len);
        return buf;
    };

    snap.computer_name = query_comp_name(ComputerNameDnsHostname);
    if (snap.computer_name.empty()) {
        snap.computer_name = TrimWhitespace(ReadRegString(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
            L"Hostname"));
    }
    if (snap.computer_name.empty()) {
        snap.computer_name = query_comp_name(ComputerNamePhysicalDnsHostname);
    }

    // GetComputerNameExW always returns the active boot-time hostname; pending renames live in registry:
    // - Tcpip\Parameters\NV Hostname (case-preserving DNS hostname)
    // - Control\ComputerName\ComputerName\ComputerName (NetBIOS name)
    const std::wstring nv_hostname = TrimWhitespace(ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
        L"NV Hostname"));
    const std::wstring active_nb = TrimWhitespace(ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ActiveComputerName",
        L"ComputerName"));
    const std::wstring pending_nb = TrimWhitespace(ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ComputerName",
        L"ComputerName"));

    if (snap.computer_name.empty()) {
        snap.computer_name = !nv_hostname.empty() ? nv_hostname : active_nb;
    } else if (!nv_hostname.empty() && nv_hostname != snap.computer_name) {
        snap.has_pending_rename = true;
        snap.pending_computer_name = nv_hostname;
    } else if (!pending_nb.empty() && !active_nb.empty() && !EqualsIgnoreCase(pending_nb, active_nb)) {
        snap.has_pending_rename = true;
        snap.pending_computer_name = pending_nb;
    }

    snap.cpu_name = CollapseWhitespace(ReadRegString(
        HKEY_LOCAL_MACHINE,
        L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
        L"ProcessorNameString"));
    snap.cpu_short_name = CleanCpuShortName(snap.cpu_name);
    snap.logical_cores = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    snap.cpu_base_mhz = QueryCpuBaseFrequencyMhz(snap.logical_cores);
    snap.cpu_freq_display = FormatCpuFrequencyGhz(snap.cpu_base_mhz);

    // Count physical cores via GetLogicalProcessorInformationEx
    DWORD buf_len = 0;
    (void)::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &buf_len);
    if (buf_len > 0 && buf_len <= 1024u * 1024u) {
        std::vector<uint8_t> raw(buf_len);
        if (::GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data()),
                &buf_len) != FALSE) {
            uint32_t cores = 0;
            DWORD offset = 0;
            while (offset < buf_len) {
                const auto* info =
                    reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                        raw.data() + offset);
                if (info->Size == 0) {
                    break;
                }
                if (info->Relationship == RelationProcessorCore) {
                    ++cores;
                }
                offset += info->Size;
            }
            snap.physical_cores = cores;
        }
    }

    ULONGLONG ram_kb = 0;
    if (::GetPhysicallyInstalledSystemMemory(&ram_kb) != FALSE && ram_kb > 0) {
        snap.ram_bytes = ram_kb * 1024ull;
    } else {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (::GlobalMemoryStatusEx(&ms) != FALSE) {
            snap.ram_bytes = ms.ullTotalPhys;
        }
    }
    bool is_portable_chassis = false;
    QuerySmbiosHardwareInfo(snap.ram_speed_mts, snap.ram_type, is_portable_chassis);
    if (snap.ram_bytes > 0) {
        const double gb = static_cast<double>(snap.ram_bytes) / (1024.0 * 1024.0 * 1024.0);
        if (std::abs(gb - std::round(gb)) < 0.05) {
            snap.ram_display = std::format(L"{:.0f} GB", std::round(gb));
        } else {
            snap.ram_display = std::format(L"{:.1f} GB", gb);
        }
        if (snap.ram_speed_mts > 0 && !snap.ram_type.empty()) {
            snap.ram_detail_display = std::format(
                L"{} ({} · {} MT/s)", snap.ram_display, snap.ram_type, snap.ram_speed_mts);
        } else if (snap.ram_speed_mts > 0) {
            snap.ram_detail_display = std::format(
                L"{} ({} MT/s)", snap.ram_display, snap.ram_speed_mts);
        } else if (!snap.ram_type.empty()) {
            snap.ram_detail_display = std::format(L"{} ({})", snap.ram_display, snap.ram_type);
        } else {
            snap.ram_detail_display = snap.ram_display;
        }
    }

    QueryTotalFixedStorage(snap.storage_total_bytes, snap.storage_free_bytes);
    snap.storage_used_bytes = (snap.storage_total_bytes > snap.storage_free_bytes)
        ? (snap.storage_total_bytes - snap.storage_free_bytes)
        : 0ull;
    snap.storage_total_display = FormatByteSizeCompact(snap.storage_total_bytes);
    snap.storage_free_display = FormatByteSizeCompact(snap.storage_free_bytes);
    snap.storage_used_display = FormatByteSizeCompact(snap.storage_used_bytes);

#if defined(_M_ARM64)
    snap.arch_name = L"ARM64";
#else
    snap.arch_name = L"x64";
#endif

    // Query all physical GPU adapters via dynamic dxgi.dll (instant, zero persistent COM/GPU objects,
    // does NOT wake sleeping dGPUs on hybrid laptops).
    {
        if (HMODULE hdxgi = ::LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            hdxgi != nullptr) {
            using FnCreateDxgiFactory1 = HRESULT(WINAPI*)(REFIID, void**);
            const auto p_create = reinterpret_cast<FnCreateDxgiFactory1>(
                ::GetProcAddress(hdxgi, "CreateDXGIFactory1"));
            if (p_create != nullptr) {
                IDXGIFactory1* factory = nullptr;
                if (SUCCEEDED(p_create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) &&
                    factory != nullptr) {
                    struct GpuCandidate {
                        DeviceGpuInfo info;
                        LUID luid{};
                        bool software = false;
                        bool virtual_like = false;
                    };
                    std::vector<GpuCandidate> hardware_gpus;
                    std::vector<GpuCandidate> fallback_gpus;
                    for (UINT idx = 0; idx < 16u; ++idx) {
                        IDXGIAdapter1* adapter = nullptr;
                        if (factory->EnumAdapters1(idx, &adapter) == DXGI_ERROR_NOT_FOUND ||
                            adapter == nullptr) {
                            break;
                        }
                        DXGI_ADAPTER_DESC1 desc{};
                        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                            std::wstring name = CollapseWhitespace(desc.Description);
                            if (!name.empty()) {
                                bool dup_luid = false;
                                auto check_dup = [&](const std::vector<GpuCandidate>& list) {
                                    for (const auto& existing : list) {
                                        if (existing.luid.LowPart == desc.AdapterLuid.LowPart &&
                                            existing.luid.HighPart == desc.AdapterLuid.HighPart) {
                                            return true;
                                        }
                                    }
                                    return false;
                                };
                                dup_luid = check_dup(hardware_gpus) || check_dup(fallback_gpus);
                                if (!dup_luid) {
                                    GpuCandidate cand{};
                                    cand.luid = desc.AdapterLuid;
                                    cand.software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u ||
                                        desc.VendorId == 0x1414u;
                                    cand.virtual_like = ContainsVirtualAdapterKeyword(name);
                                    cand.info.is_integrated = IsIntegratedGpu(desc, name);

                                    // Refine via kernel WDDM D3DKMT_ADAPTERTYPE so Indirect Display Drivers
                                    // (e.g. MuMu/Parsec/IddSample that clone the physical GPU's DXGI description
                                    // onto a synthetic LUID) are filtered accurately without hurting real multi-GPU.
                                    uint32_t kmt_flags = 0u;
                                    if (QueryWddmAdapterTypeFlags(desc.AdapterLuid, kmt_flags)) {
                                        constexpr uint32_t kRenderSupported       = 1u << 0;
                                        constexpr uint32_t kSoftwareDevice        = 1u << 2;
                                        constexpr uint32_t kHybridDiscrete        = 1u << 4;
                                        constexpr uint32_t kHybridIntegrated      = 1u << 5;
                                        constexpr uint32_t kIndirectDisplayDevice = 1u << 6;
                                        if ((kmt_flags & kSoftwareDevice) != 0u) {
                                            cand.software = true;
                                        }
                                        if ((kmt_flags & kIndirectDisplayDevice) != 0u ||
                                            (kmt_flags & kRenderSupported) == 0u) {
                                            cand.virtual_like = true;
                                        }
                                        if ((kmt_flags & kHybridIntegrated) != 0u) {
                                            cand.info.is_integrated = true;
                                        } else if ((kmt_flags & kHybridDiscrete) != 0u) {
                                            cand.info.is_integrated = false;
                                        }
                                    }

                                    cand.info.dedicated_vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
                                    cand.info.shared_mem_bytes = static_cast<uint64_t>(desc.SharedSystemMemory);
                                    cand.info.vram_display = FormatVramGb(cand.info.dedicated_vram_bytes);
                                    cand.info.short_name = CleanGpuShortName(name);
                                    cand.info.name = std::move(name);
                                    if (!cand.software && !cand.virtual_like) {
                                        hardware_gpus.push_back(std::move(cand));
                                    } else {
                                        fallback_gpus.push_back(std::move(cand));
                                    }
                                }
                            }
                        }
                        adapter->Release();
                    }

                    auto& chosen = !hardware_gpus.empty() ? hardware_gpus : fallback_gpus;
                    std::sort(chosen.begin(), chosen.end(),
                        [](const GpuCandidate& a, const GpuCandidate& b) {
                            if (a.software != b.software) return !a.software;
                            if (a.virtual_like != b.virtual_like) return !a.virtual_like;
                            if (a.info.is_integrated != b.info.is_integrated) return !a.info.is_integrated;
                            if (a.info.dedicated_vram_bytes != b.info.dedicated_vram_bytes) {
                                return a.info.dedicated_vram_bytes > b.info.dedicated_vram_bytes;
                            }
                            return a.info.shared_mem_bytes > b.info.shared_mem_bytes;
                        });

                    if (!hardware_gpus.empty()) {
                        snap.gpus.reserve(hardware_gpus.size());
                        for (auto& g : hardware_gpus) {
                            snap.gpus.push_back(std::move(g.info));
                        }
                    } else if (!fallback_gpus.empty()) {
                        snap.gpus.push_back(std::move(fallback_gpus.front().info));
                    }

                    if (!snap.gpus.empty()) {
                        snap.gpu_name = snap.gpus.front().name;
                        snap.gpu_vram_bytes = snap.gpus.front().dedicated_vram_bytes;
                        snap.gpu_vram_display = snap.gpus.front().vram_display;
                    }
                    factory->Release();
                }
            }
            ::FreeLibrary(hdxgi);
        }
    }

    // Query BIOS manufacturer & product model (instant registry read, filter OEM placeholders)
    {
        auto is_oem_placeholder = [](std::wstring_view sv) noexcept {
            if (sv.empty()) {
                return true;
            }
            static constexpr std::wstring_view kPlaceholders[] = {
                L"To be filled by O.E.M.",
                L"To Be Filled By O.E.M.",
                L"Default string",
                L"System manufacturer",
                L"System Product Name",
                L"System Version",
                L"Not Specified",
                L"None",
                L"SKU",
            };
            for (const auto p : kPlaceholders) {
                if (EqualsIgnoreCase(sv, p)) {
                    return true;
                }
            }
            return false;
        };
        constexpr wchar_t kBiosKey[] = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
        std::wstring sys_mfr = CollapseWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kBiosKey, L"SystemManufacturer"));
        std::wstring sys_model = CollapseWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kBiosKey, L"SystemProductName"));
        const std::wstring bb_mfr = CollapseWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kBiosKey, L"BaseBoardManufacturer"));
        const std::wstring bb_model = CollapseWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kBiosKey, L"BaseBoardProduct"));

        bool used_baseboard = false;
        std::wstring mfr = sys_mfr;
        std::wstring model = sys_model;
        if (is_oem_placeholder(mfr)) {
            mfr = bb_mfr;
            used_baseboard = true;
        }
        if (is_oem_placeholder(model)) {
            model = bb_model;
            used_baseboard = true;
        }
        if (!is_oem_placeholder(mfr)) {
            snap.manufacturer = std::move(mfr);
        }
        if (!is_oem_placeholder(model)) {
            snap.product_model = std::move(model);
        }

        const std::wstring clean_mfr = CleanVendorDisplayName(snap.manufacturer);
        if (!clean_mfr.empty() && !snap.product_model.empty()) {
            if (StartsWithIgnoreCase(snap.product_model, clean_mfr)) {
                snap.model_display = snap.product_model;
            } else {
                snap.model_display = clean_mfr + L" " + snap.product_model;
            }
        } else {
            snap.model_display = !snap.product_model.empty() ? snap.product_model : clean_mfr;
        }

        auto is_diy_mobo_vendor = [](std::wstring_view v) noexcept {
            static constexpr std::wstring_view kMoboVendors[] = {
                L"Gigabyte", L"ASUS", L"MSI", L"ASRock", L"BIOSTAR", L"Colorful", L"MAXSUN", L"EVGA", L"NZXT",
            };
            for (const auto mv : kMoboVendors) {
                if (EqualsIgnoreCase(v, mv)) {
                    return true;
                }
            }
            return false;
        };
        if (used_baseboard ||
            (!is_portable_chassis && is_diy_mobo_vendor(clean_mfr) &&
             !bb_model.empty() && EqualsIgnoreCase(snap.product_model, bb_model))) {
            snap.model_is_motherboard = true;
        }
    }

    constexpr wchar_t kNtCurVer[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring raw_machine_id = TrimWhitespace(ReadRegString(
        HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\SQMClient", L"MachineId"));
    if (raw_machine_id.size() >= 2u && raw_machine_id.front() == L'{' && raw_machine_id.back() == L'}') {
        raw_machine_id = raw_machine_id.substr(1u, raw_machine_id.size() - 2u);
    }
    for (wchar_t& ch : raw_machine_id) {
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    snap.device_id = std::move(raw_machine_id);
    snap.product_id = TrimWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kNtCurVer, L"ProductId"));

    std::wstring prod_name = CollapseWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kNtCurVer, L"ProductName"));
    const std::wstring disp_ver = TrimWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kNtCurVer, L"DisplayVersion"));
    const std::wstring build_str = TrimWhitespace(ReadRegString(HKEY_LOCAL_MACHINE, kNtCurVer, L"CurrentBuildNumber"));
    const auto ubr = ReadRegDword(HKEY_LOCAL_MACHINE, kNtCurVer, L"UBR");
    if (const auto install_ts = ReadRegDword(HKEY_LOCAL_MACHINE, kNtCurVer, L"InstallDate");
        install_ts.has_value() && *install_ts > 0u) {
        const std::time_t tt = static_cast<std::time_t>(*install_ts);
        std::tm local_tm{};
        if (::localtime_s(&local_tm, &tt) == 0 && local_tm.tm_year >= 100) {
            snap.install_date_display = std::format(
                L"{:04d}/{:02d}/{:02d}",
                local_tm.tm_year + 1900,
                local_tm.tm_mon + 1,
                local_tm.tm_mday);
        }
    }

    uint32_t build_num = 0;
    if (!build_str.empty()) {
        try {
            build_num = static_cast<uint32_t>(std::stoul(build_str));
        } catch (...) {
        }
    }
    // Windows 11 still reports "Windows 10 ..." in registry ProductName for app-compat reasons
    if (build_num >= 22000u && prod_name.starts_with(L"Windows 10")) {
        prod_name.replace(0, 10, L"Windows 11");
    }

    snap.windows_edition_en = prod_name.empty() ? L"Windows 11" : prod_name;
    const std::wstring branding_long = QueryWindowsBrandingLong();
    snap.windows_edition_zh = LocalizeWindowsEditionZh(snap.windows_edition_en, branding_long);
    snap.windows_edition = !snap.windows_edition_zh.empty()
        ? snap.windows_edition_zh
        : snap.windows_edition_en;
    snap.windows_display_version = disp_ver;
    if (!build_str.empty()) {
        snap.windows_build = ubr.has_value()
            ? std::format(L"{}.{}", build_str, *ubr)
            : build_str;
    }

    return snap;
}

std::wstring ResolveDeviceWindowsEdition(const DeviceAboutSnapshot& snap, bool is_english) {
    if (is_english) {
        if (!snap.windows_edition_en.empty()) {
            return snap.windows_edition_en;
        }
        return snap.windows_edition.empty() ? std::wstring(L"Windows 11") : snap.windows_edition;
    }
    if (!snap.windows_edition_zh.empty()) {
        return snap.windows_edition_zh;
    }
    return snap.windows_edition.empty() ? std::wstring(L"Windows 11") : snap.windows_edition;
}

std::wstring FormatDeviceSpecsText(const DeviceAboutSnapshot& snap, bool is_english) {
    std::wstring out;
    const std::wstring device_model = !snap.model_display.empty()
        ? snap.model_display
        : (!snap.manufacturer.empty() && !snap.product_model.empty()
            ? (snap.manufacturer + L" " + snap.product_model)
            : (!snap.product_model.empty() ? snap.product_model : snap.manufacturer));
    const std::wstring edition = ResolveDeviceWindowsEdition(snap, is_english);
    const std::wstring ram_str = !snap.ram_detail_display.empty()
        ? snap.ram_detail_display
        : snap.ram_display;

    std::wstring cpu_str = snap.cpu_name;
    if (!cpu_str.empty()) {
        if (!snap.cpu_freq_display.empty() &&
            !ContainsIgnoreCase(cpu_str, L"GHz") &&
            !ContainsIgnoreCase(cpu_str, L"MHz")) {
            cpu_str += L" · " + snap.cpu_freq_display;
        }
        if (snap.physical_cores > 0u && snap.logical_cores > 0u) {
            if (snap.logical_cores > snap.physical_cores) {
                cpu_str += is_english
                    ? std::format(L" ({}C / {}T)", snap.physical_cores, snap.logical_cores)
                    : std::format(L"（{} 核 {} 线程）", snap.physical_cores, snap.logical_cores);
            } else {
                cpu_str += is_english
                    ? std::format(L" ({} cores)", snap.physical_cores)
                    : std::format(L"（{} 核）", snap.physical_cores);
            }
        }
    }

    auto format_gpu_line = [is_english](const DeviceGpuInfo& g) -> std::wstring {
        if (g.name.empty()) {
            return {};
        }
        if (!g.vram_display.empty()) {
            return g.is_integrated
                ? (is_english
                    ? std::format(L"{} ({}, Integrated)", g.name, g.vram_display)
                    : std::format(L"{}（{}，集成显卡）", g.name, g.vram_display))
                : std::format(L"{} ({})", g.name, g.vram_display);
        }
        if (g.is_integrated) {
            return is_english
                ? std::format(L"{} (Integrated)", g.name)
                : std::format(L"{}（集成显卡）", g.name);
        }
        return g.name;
    };

    const std::wstring dev_name_str = (snap.has_pending_rename && !snap.pending_computer_name.empty())
        ? (is_english
            ? std::format(L"{} (Pending restart; current: {})", snap.pending_computer_name, snap.computer_name)
            : std::format(L"{}（重启后生效，当前：{}）", snap.pending_computer_name, snap.computer_name))
        : snap.computer_name;

    if (is_english) {
        out += std::format(L"Device name: {}\r\n", dev_name_str);
        if (!cpu_str.empty()) {
            out += std::format(L"Processor: {}\r\n", cpu_str);
        }
        if (!ram_str.empty()) {
            out += std::format(L"Installed RAM: {}\r\n", ram_str);
        }
        if (!snap.gpus.empty()) {
            for (size_t i = 0; i < snap.gpus.size(); ++i) {
                const std::wstring line = format_gpu_line(snap.gpus[i]);
                if (!line.empty()) {
                    if (snap.gpus.size() == 1u) {
                        out += std::format(L"Graphics card: {}\r\n", line);
                    } else {
                        out += std::format(L"Graphics card {}: {}\r\n", i + 1u, line);
                    }
                }
            }
        } else if (!snap.gpu_name.empty()) {
            out += std::format(L"Graphics card: {}\r\n", snap.gpu_name);
        }
        if (!snap.storage_total_display.empty()) {
            out += !snap.storage_used_display.empty()
                ? std::format(L"Storage: {} of {} used\r\n", snap.storage_used_display, snap.storage_total_display)
                : std::format(L"Storage: {}\r\n", snap.storage_total_display);
        }
        out += std::format(L"System type: 64-bit operating system, {}-based processor\r\n", snap.arch_name);
        if (!device_model.empty()) {
            out += std::format(
                L"{}: {}\r\n",
                snap.model_is_motherboard ? L"Motherboard" : L"Device model",
                device_model);
        }
        if (!snap.device_id.empty()) {
            out += std::format(L"Device ID: {}\r\n", snap.device_id);
        }
        if (!snap.product_id.empty()) {
            out += std::format(L"Product ID: {}\r\n", snap.product_id);
        }
        out += std::format(L"Edition: {}\r\n", edition);
        if (!snap.windows_display_version.empty()) {
            out += std::format(L"Version: {}\r\n", snap.windows_display_version);
        }
        if (!snap.windows_build.empty()) {
            out += std::format(L"OS build: {}\r\n", snap.windows_build);
        }
        if (!snap.install_date_display.empty()) {
            out += std::format(L"Installed on: {}", snap.install_date_display);
        }
    } else {
        out += std::format(L"设备名称: {}\r\n", dev_name_str);
        if (!cpu_str.empty()) {
            out += std::format(L"处理器: {}\r\n", cpu_str);
        }
        if (!ram_str.empty()) {
            out += std::format(L"已安装内存: {}\r\n", ram_str);
        }
        if (!snap.gpus.empty()) {
            for (size_t i = 0; i < snap.gpus.size(); ++i) {
                const std::wstring line = format_gpu_line(snap.gpus[i]);
                if (!line.empty()) {
                    if (snap.gpus.size() == 1u) {
                        out += std::format(L"图形卡: {}\r\n", line);
                    } else {
                        out += std::format(L"图形卡 {}: {}\r\n", i + 1u, line);
                    }
                }
            }
        } else if (!snap.gpu_name.empty()) {
            out += std::format(L"图形卡: {}\r\n", snap.gpu_name);
        }
        if (!snap.storage_total_display.empty()) {
            out += !snap.storage_used_display.empty()
                ? std::format(L"存储空间: 已使用 {} 中的 {}\r\n", snap.storage_total_display, snap.storage_used_display)
                : std::format(L"存储空间: {}\r\n", snap.storage_total_display);
        }
        out += std::format(L"系统类型: 64 位操作系统，基于 {} 的处理器\r\n", snap.arch_name);
        if (!device_model.empty()) {
            out += std::format(
                L"{}: {}\r\n",
                snap.model_is_motherboard ? L"主板" : L"设备型号",
                device_model);
        }
        if (!snap.device_id.empty()) {
            out += std::format(L"设备 ID: {}\r\n", snap.device_id);
        }
        if (!snap.product_id.empty()) {
            out += std::format(L"产品 ID: {}\r\n", snap.product_id);
        }
        out += std::format(L"版本: {}\r\n", edition);
        if (!snap.windows_display_version.empty()) {
            out += std::format(L"版本号: {}\r\n", snap.windows_display_version);
        }
        if (!snap.windows_build.empty()) {
            out += std::format(L"操作系统内部版本: {}\r\n", snap.windows_build);
        }
        if (!snap.install_date_display.empty()) {
            out += std::format(L"安装日期: {}", snap.install_date_display);
        }
    }
    while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n')) {
        out.pop_back();
    }
    return out;
}

bool ValidateProxyServerAddress(
    std::wstring_view server,
    std::wstring& out_reason,
    bool is_english) {
    out_reason.clear();
    const std::wstring trimmed = TrimWhitespace(server);
    if (trimmed.empty()) {
        return true; // Empty clears proxy server address
    }
    for (wchar_t ch : trimmed) {
        if (std::iswspace(ch) != 0 || ch < 0x20 || ch == L'"' || ch == L'\'') {
            out_reason = is_english
                ? L"Address cannot contain spaces or quotes."
                : L"代理地址不能包含空格或引号。";
            return false;
        }
    }
    // Accept single "host:port" or semicolon-separated "scheme=host:port" entries
    size_t pos = 0;
    while (pos < trimmed.size()) {
        size_t semi = trimmed.find(L';', pos);
        if (semi == std::wstring::npos) {
            semi = trimmed.size();
        }
        std::wstring_view part(trimmed.data() + pos, semi - pos);
        if (!part.empty()) {
            const size_t eq = part.find(L'=');
            if (eq != std::wstring_view::npos) {
                part = part.substr(eq + 1);
            }
            // Strip optional scheme prefix like http://
            const size_t scheme_sep = part.find(L"://");
            if (scheme_sep != std::wstring_view::npos) {
                part = part.substr(scheme_sep + 3);
            }
            const size_t colon = part.rfind(L':');
            if (colon == std::wstring_view::npos || colon == 0 || colon + 1 >= part.size()) {
                out_reason = is_english
                    ? L"Use host:port format (for example, 127.0.0.1:7890)."
                    : L"请使用 主机:端口 格式（例如 127.0.0.1:7890）。";
                return false;
            }
            const std::wstring_view port_sv = part.substr(colon + 1);
            uint32_t port_num = 0;
            for (wchar_t c : port_sv) {
                if (c < L'0' || c > L'9') {
                    out_reason = is_english
                        ? L"Port must be a number between 1 and 65535."
                        : L"端口号必须为 1–65535 之间的数字。";
                    return false;
                }
                port_num = port_num * 10u + static_cast<uint32_t>(c - L'0');
                if (port_num > 65535u) {
                    break;
                }
            }
            if (port_num < 1u || port_num > 65535u) {
                out_reason = is_english
                    ? L"Port must be a number between 1 and 65535."
                    : L"端口号必须为 1–65535 之间的数字。";
                return false;
            }
        }
        pos = semi + 1;
    }
    return true;
}

bool ValidateProductKey(
    std::wstring_view raw_key,
    std::wstring& out_formatted,
    std::wstring& out_reason,
    bool is_english) {
    out_formatted.clear();
    out_reason.clear();
    std::wstring clean;
    clean.reserve(25);
    for (wchar_t ch : raw_key) {
        if (ch == L'-' || std::iswspace(ch) != 0) {
            continue;
        }
        if ((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z')) {
            clean.push_back(ch);
        } else if (ch >= L'a' && ch <= L'z') {
            clean.push_back(static_cast<wchar_t>(ch - L'a' + L'A'));
        } else {
            out_reason = is_english
                ? L"Product key can only contain letters, digits, and hyphens."
                : L"产品密钥仅支持字母、数字与连字符。";
            return false;
        }
    }
    if (clean.size() != 25u) {
        out_reason = is_english
            ? L"Enter a 25-character Windows product key (XXXXX-XXXXX-XXXXX-XXXXX-XXXXX)."
            : L"请输入 25 位 Windows 产品密钥（XXXXX-XXXXX-XXXXX-XXXXX-XXXXX）。";
        return false;
    }
    out_formatted.reserve(29);
    for (size_t i = 0; i < 25u; ++i) {
        if (i > 0u && (i % 5u) == 0u) {
            out_formatted.push_back(L'-');
        }
        out_formatted.push_back(clean[i]);
    }
    return true;
}

bool ValidateComputerName(
    std::wstring_view name,
    std::wstring& out_reason,
    bool is_english) {
    out_reason.clear();
    if (name.empty()) {
        out_reason = is_english ? L"Device name cannot be empty." : L"设备名称不能为空。";
        return false;
    }
    if (name.size() > 15u) {
        out_reason = is_english
            ? L"Device name must be 15 characters or fewer."
            : L"设备名称不能超过 15 个字符。";
        return false;
    }
    if (name.front() == L'-' || name.back() == L'-') {
        out_reason = is_english
            ? L"Device name cannot start or end with a hyphen."
            : L"设备名称不能以连字符（-）开头或结尾。";
        return false;
    }
    bool all_digits = true;
    for (wchar_t ch : name) {
        const bool is_alpha = (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z');
        const bool is_digit = (ch >= L'0' && ch <= L'9');
        const bool is_hyphen = (ch == L'-');
        if (!is_alpha && !is_digit && !is_hyphen) {
            out_reason = is_english
                ? L"Use only English letters, numbers, and hyphens (-)."
                : L"仅支持英文字母、数字和连字符（-）。";
            return false;
        }
        if (!is_digit) {
            all_digits = false;
        }
    }
    if (all_digits) {
        out_reason = is_english
            ? L"Device name cannot consist solely of numbers."
            : L"设备名称不能全部由数字组成。";
        return false;
    }
    return true;
}

bool RenameComputer(std::wstring_view new_name, std::wstring& out_error) {
    out_error.clear();
    std::wstring validation_err;
    if (!ValidateComputerName(new_name, validation_err, true)) {
        out_error = validation_err;
        return false;
    }

    const std::wstring target(new_name);
    auto verify_pending_written = [&target]() -> bool {
        const std::wstring nv = TrimWhitespace(ReadRegString(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters",
            L"NV Hostname"));
        if (!nv.empty() && nv == target) {
            return true;
        }
        const std::wstring nb = TrimWhitespace(ReadRegString(
            HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Control\\ComputerName\\ComputerName",
            L"ComputerName"));
        return !nb.empty() && EqualsIgnoreCase(nb, target);
    };

    if (::SetComputerNameExW(ComputerNamePhysicalDnsHostname, target.c_str()) != FALSE) {
        return true;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
        // Strictly validated [A-Za-z0-9-]{1,15}; call native SetComputerNameExW(ComputerNamePhysicalDnsHostname)
        // in an elevated hidden PowerShell process via -EncodedCommand (zero quoting/WMI fragility).
        const std::wstring script = std::format(
            L"$t = Add-Type -Name LiteShellCompRename -Namespace Win32 -PassThru -MemberDefinition "
            L"'[DllImport(\"kernel32.dll\", CharSet=CharSet.Unicode, SetLastError=true)] "
            L"public static extern bool SetComputerNameExW(int NameType, string lpBuffer);'; "
            L"if (-not $t::SetComputerNameExW(5, '{}')) {{ exit 1 }}",
            target);

        static constexpr wchar_t kB64[] =
            L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        const auto* bytes = reinterpret_cast<const uint8_t*>(script.data());
        const size_t byte_len = script.size() * sizeof(wchar_t);
        std::wstring b64;
        b64.reserve(((byte_len + 2u) / 3u) * 4u);
        for (size_t i = 0; i < byte_len; i += 3u) {
            const uint32_t b0 = bytes[i];
            const uint32_t b1 = (i + 1u < byte_len) ? bytes[i + 1u] : 0u;
            const uint32_t b2 = (i + 2u < byte_len) ? bytes[i + 2u] : 0u;
            const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
            b64.push_back(kB64[(triple >> 18) & 0x3Fu]);
            b64.push_back(kB64[(triple >> 12) & 0x3Fu]);
            b64.push_back((i + 1u < byte_len) ? kB64[(triple >> 6) & 0x3Fu] : L'=');
            b64.push_back((i + 2u < byte_len) ? kB64[triple & 0x3Fu] : L'=');
        }

        const std::wstring ps_args = std::format(
            L"-NoProfile -WindowStyle Hidden -EncodedCommand {}", b64);
        if (RunElevatedAndWait(L"powershell.exe", ps_args) && verify_pending_written()) {
            return true;
        }
        out_error = L"Administrator permission required";
        return false;
    }

    out_error = std::format(L"SetComputerNameExW failed ({})", err);
    return false;
}

WindowsActivationSnapshot QueryWindowsActivationSnapshot() {
    WindowsActivationSnapshot snap{};
    snap.queried = true;

    struct SlLicensingStatus {
        GUID sku_id;
        UINT32 status;
        UINT32 grace_time;
        UINT32 total_grace_days;
        HRESULT reason;
        UINT64 validity_expiration;
    };

    using PfnSLOpen = HRESULT(WINAPI*)(void** phSLC);
    using PfnSLClose = HRESULT(WINAPI*)(void* hSLC);
    using PfnSLGetLicensingStatusInformation = HRESULT(WINAPI*)(
        void* hSLC,
        const GUID* pAppID,
        const GUID* pProductSkuId,
        PCWSTR pwszRightName,
        UINT* pnStatusCount,
        SlLicensingStatus** ppLicensingStatus);
    using PfnSLGetProductSkuInformation = HRESULT(WINAPI*)(
        void* hSLC,
        const GUID* pProductSkuId,
        PCWSTR pwszValueName,
        UINT* peDataType,
        UINT* pcbValue,
        PBYTE* ppbValue);
    using PfnSLGetPKeyInformation = HRESULT(WINAPI*)(
        void* hSLC,
        const GUID* pPKeyId,
        PCWSTR pwszValueName,
        UINT* peDataType,
        UINT* pcbValue,
        PBYTE* ppbValue);

    HMODULE hmod = ::LoadLibraryExW(L"sppc.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (hmod == nullptr) {
        hmod = ::LoadLibraryExW(L"slc.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (hmod == nullptr) {
        return snap;
    }

    const auto p_open = reinterpret_cast<PfnSLOpen>(::GetProcAddress(hmod, "SLOpen"));
    const auto p_close = reinterpret_cast<PfnSLClose>(::GetProcAddress(hmod, "SLClose"));
    const auto p_status = reinterpret_cast<PfnSLGetLicensingStatusInformation>(
        ::GetProcAddress(hmod, "SLGetLicensingStatusInformation"));
    const auto p_sku_info = reinterpret_cast<PfnSLGetProductSkuInformation>(
        ::GetProcAddress(hmod, "SLGetProductSkuInformation"));
    const auto p_pkey_info = reinterpret_cast<PfnSLGetPKeyInformation>(
        ::GetProcAddress(hmod, "SLGetPKeyInformation"));

    if (!p_open || !p_close || !p_status || !p_sku_info) {
        ::FreeLibrary(hmod);
        return snap;
    }

    void* hslc = nullptr;
    if (FAILED(p_open(&hslc)) || hslc == nullptr) {
        ::FreeLibrary(hmod);
        return snap;
    }

    auto read_sku_str = [&](const GUID& sku, PCWSTR name) -> std::wstring {
        UINT dt = 0;
        UINT cb = 0;
        PBYTE pb = nullptr;
        if (SUCCEEDED(p_sku_info(hslc, &sku, name, &dt, &cb, &pb)) && pb != nullptr) {
            std::wstring out;
            if (cb >= sizeof(wchar_t)) {
                out.assign(reinterpret_cast<const wchar_t*>(pb), cb / sizeof(wchar_t));
                while (!out.empty() && out.back() == L'\0') {
                    out.pop_back();
                }
            }
            ::LocalFree(pb);
            return out;
        }
        return {};
    };

    auto read_partial_key = [&](const GUID& sku) -> std::wstring {
        if (!p_pkey_info) {
            return {};
        }
        UINT dt = 0;
        UINT cb = 0;
        PBYTE pb = nullptr;
        if (FAILED(p_sku_info(hslc, &sku, L"pkeyId", &dt, &cb, &pb)) || pb == nullptr) {
            return {};
        }
        std::wstring pkey_guid_str;
        if (cb >= sizeof(wchar_t)) {
            pkey_guid_str.assign(reinterpret_cast<const wchar_t*>(pb), cb / sizeof(wchar_t));
            while (!pkey_guid_str.empty() && pkey_guid_str.back() == L'\0') {
                pkey_guid_str.pop_back();
            }
        }
        ::LocalFree(pb);
        if (pkey_guid_str.empty()) {
            return {};
        }
        GUID pkey_guid{};
        std::wstring braced = pkey_guid_str;
        if (!braced.starts_with(L'{')) {
            braced = L"{" + braced + L"}";
        }
        if (FAILED(::CLSIDFromString(braced.c_str(), &pkey_guid))) {
            return {};
        }
        UINT pk_dt = 0;
        UINT pk_cb = 0;
        PBYTE pk_pb = nullptr;
        if (SUCCEEDED(p_pkey_info(hslc, &pkey_guid, L"PartialProductKey", &pk_dt, &pk_cb, &pk_pb)) &&
            pk_pb != nullptr) {
            std::wstring key;
            if (pk_cb >= sizeof(wchar_t)) {
                key.assign(reinterpret_cast<const wchar_t*>(pk_pb), pk_cb / sizeof(wchar_t));
                while (!key.empty() && key.back() == L'\0') {
                    key.pop_back();
                }
            }
            ::LocalFree(pk_pb);
            return key;
        }
        return {};
    };

    // Official Windows Application ID: {55c92734-d682-4d71-983e-d6ec3f16059f}
    static constexpr GUID kWindowsAppId = {
        0x55C92734u, 0xD682u, 0x4D71u, {0x98u, 0x3Eu, 0xD6u, 0xECu, 0x3Fu, 0x16u, 0x05u, 0x9Fu}
    };

    UINT count = 0;
    SlLicensingStatus* statuses = nullptr;
    const HRESULT hr_status = p_status(hslc, &kWindowsAppId, nullptr, nullptr, &count, &statuses);
    if (SUCCEEDED(hr_status) && statuses != nullptr && count > 0) {
        snap.query_succeeded = true;

        const SlLicensingStatus* best = nullptr;
        for (UINT i = 0; i < count; ++i) {
            const auto& st = statuses[i];
            if (st.status == 1u) { // SL_LICENSING_STATUS_LICENSED
                best = &st;
                break;
            }
            if (st.status != 0u && best == nullptr) {
                best = &st;
            }
        }
        if (best == nullptr) {
            // Fallback: pick first SKU that has a product key installed
            for (UINT i = 0; i < count; ++i) {
                if (!read_partial_key(statuses[i].sku_id).empty()) {
                    best = &statuses[i];
                    break;
                }
            }
        }

        if (best != nullptr) {
            switch (best->status) {
                case 0u: snap.status = WindowsLicenseStatus::Unlicensed; break;
                case 1u: snap.status = WindowsLicenseStatus::Licensed; break;
                case 2u: snap.status = WindowsLicenseStatus::OobGrace; break;
                case 3u: snap.status = WindowsLicenseStatus::OotGrace; break;
                case 4u: snap.status = WindowsLicenseStatus::NonGenuineGrace; break;
                case 5u: snap.status = WindowsLicenseStatus::Notification; break;
                case 6u: snap.status = WindowsLicenseStatus::ExtendedGrace; break;
                default: snap.status = WindowsLicenseStatus::Unknown; break;
            }
            snap.sku_name = read_sku_str(best->sku_id, L"Name");
            snap.channel_description = read_sku_str(best->sku_id, L"Description");
            snap.partial_product_key = read_partial_key(best->sku_id);
        } else {
            snap.status = WindowsLicenseStatus::Unlicensed;
        }
    }
    if (statuses != nullptr) {
        ::LocalFree(statuses);
    }

    (void)p_close(hslc);
    ::FreeLibrary(hmod);
    return snap;
}

bool InstallWindowsProductKey(
    std::wstring_view formatted_key,
    std::wstring& out_message,
    bool& out_cancelled,
    bool is_english) {
    out_message.clear();
    out_cancelled = false;

    std::wstring validated_key;
    std::wstring reason;
    if (!ValidateProductKey(formatted_key, validated_key, reason, is_english)) {
        out_message = std::move(reason);
        return false;
    }

    wchar_t temp_dir[MAX_PATH]{};
    wchar_t temp_file[MAX_PATH]{};
    std::wstring log_path;
    if (::GetTempPathW(MAX_PATH, temp_dir) > 0 &&
        ::GetTempFileNameW(temp_dir, L"lsp", 0, temp_file) != 0) {
        log_path = temp_file;
    }

    wchar_t sys_dir[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    const std::wstring slmgr_path = (sys_len > 0)
        ? (std::wstring(sys_dir, sys_len) + L"\\slmgr.vbs")
        : L"C:\\Windows\\System32\\slmgr.vbs";

    // Run elevated cscript.exe //nologo slmgr.vbs /ipk <key> (works reliably without Explorer/UWP Settings)
    std::wstring cmd_params;
    if (!log_path.empty()) {
        cmd_params = std::format(
            L"/c chcp 65001 >nul & cscript.exe //nologo \"{}\" /ipk {} > \"{}\" 2>&1",
            slmgr_path,
            validated_key,
            log_path);
    } else {
        cmd_params = std::format(
            L"/c cscript.exe //nologo \"{}\" /ipk {}",
            slmgr_path,
            validated_key);
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = L"cmd.exe";
    sei.lpParameters = cmd_params.c_str();
    sei.nShow = SW_HIDE;

    if (::ShellExecuteExW(&sei) == FALSE || sei.hProcess == nullptr) {
        const DWORD err = ::GetLastError();
        if (!log_path.empty()) {
            (void)::DeleteFileW(log_path.c_str());
        }
        if (err == ERROR_CANCELLED) {
            out_cancelled = true;
            return false;
        }
        out_message = is_english
            ? L"Unable to request administrator elevation to install the product key."
            : L"无法请求管理员权限以安装产品密钥。";
        return false;
    }

    const DWORD wait_rc = ::WaitForSingleObject(sei.hProcess, 45000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
    }
    ::CloseHandle(sei.hProcess);

    std::wstring captured_output;
    if (!log_path.empty()) {
        std::ifstream ifs(std::filesystem::path(log_path), std::ios::binary);
        if (ifs.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            ifs.close();
            if (!raw.empty()) {
                int wlen = ::MultiByteToWideChar(
                    CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
                UINT cp = CP_UTF8;
                if (wlen <= 0) {
                    cp = CP_ACP;
                    wlen = ::MultiByteToWideChar(
                        cp, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
                }
                if (wlen > 0) {
                    captured_output.resize(static_cast<size_t>(wlen));
                    (void)::MultiByteToWideChar(
                        cp, 0, raw.data(), static_cast<int>(raw.size()), captured_output.data(), wlen);
                }
            }
        }
        (void)::DeleteFileW(log_path.c_str());
    }

    // Extract the most meaningful non-empty line from slmgr output
    std::wstring summary;
    size_t line_start = 0;
    while (line_start < captured_output.size()) {
        size_t line_end = captured_output.find_first_of(L"\r\n", line_start);
        if (line_end == std::wstring::npos) {
            line_end = captured_output.size();
        }
        const std::wstring line = TrimWhitespace(
            std::wstring_view(captured_output.data() + line_start, line_end - line_start));
        if (!line.empty() && line.find(L"Active code page") == std::wstring::npos &&
            line.find(L"活动代码页") == std::wstring::npos) {
            if (!summary.empty()) {
                summary += L" ";
            }
            summary += line;
        }
        line_start = line_end + 1;
    }

    if (wait_rc == WAIT_OBJECT_0 && exit_code == 0) {
        out_message = !summary.empty()
            ? summary
            : (is_english ? L"Product key installed successfully." : L"产品密钥已成功安装。");
        return true;
    }

    out_message = !summary.empty()
        ? summary
        : (is_english
               ? L"Failed to install the product key. Verify the key matches your Windows edition."
               : L"产品密钥安装失败，请确认密钥与当前 Windows 版本匹配。");
    return false;
}

void LaunchChangeProductKey() {
    LaunchRequest req{};
    req.target = L"changepk.exe";
    req.kind = LaunchTargetKind::Win32App;
    req.show_cmd = SW_SHOWNORMAL;
    ProcessLauncher::LaunchAsync(std::move(req));
}

} // namespace liteshell::os
