#include "pch.h"
#include "os/services/AccessibilityAndInputService.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace liteshell::os {
namespace {

constexpr wchar_t kColorFilteringSubKey[] = L"Software\\Microsoft\\ColorFiltering";
constexpr wchar_t kAccessibilitySubKey[] = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Accessibility";
constexpr wchar_t kDesktopSubKey[] = L"Control Panel\\Desktop";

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

[[nodiscard]] bool ConfigContainsColorFiltering(const std::wstring& config_csv) {
    size_t pos = 0;
    while (pos <= config_csv.size()) {
        const size_t comma = config_csv.find(L',', pos);
        const std::wstring_view token = (comma == std::wstring::npos)
            ? std::wstring_view(config_csv).substr(pos)
            : std::wstring_view(config_csv).substr(pos, comma - pos);
        if (ToLowerAscii(token) == L"colorfiltering") {
            return true;
        }
        if (comma == std::wstring::npos) {
            break;
        }
        pos = comma + 1;
    }
    return false;
}

[[nodiscard]] std::wstring StripColorFilteringFromConfig(const std::wstring& config_csv) {
    std::wstring rebuilt;
    size_t pos = 0;
    while (pos <= config_csv.size()) {
        const size_t comma = config_csv.find(L',', pos);
        const std::wstring_view token = (comma == std::wstring::npos)
            ? std::wstring_view(config_csv).substr(pos)
            : std::wstring_view(config_csv).substr(pos, comma - pos);
        if (!token.empty() && ToLowerAscii(token) != L"colorfiltering") {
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

void TriggerAtBrokerSilent() noexcept {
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

    std::wstring cmdline = L"\"" + exe_path + L"\"";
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
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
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
    TriggerAtBrokerSilent();
    return ok;
}

bool ToggleColorFilterIfHotkeyEnabled(bool* out_new_active) noexcept {
    const auto snap = QueryAccessibilitySettings();
    if (!snap.color_filter_hotkey) {
        return false;
    }
    if (snap.color_filter_active) {
        const bool ok = DisableColorFilterNow();
        if (out_new_active != nullptr) {
            *out_new_active = false;
        }
        return ok;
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
    TriggerAtBrokerSilent();
    if (out_new_active != nullptr) {
        *out_new_active = true;
    }
    return true;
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
