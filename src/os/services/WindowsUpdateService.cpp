#include "os/pch.h"
#include "os/services/WindowsUpdateService.h"

#include <oleauto.h>
#include <shellapi.h>
#include <winevt.h>
#include <wuapi.h>
#include <wuerror.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

// Standard Windows Update Agent COM CLSIDs (avoids extra linker dependency on wuguid.lib)
constexpr CLSID kClsidUpdateSession = {
    0x4CB43D7F, 0x7EEE, 0x4906, {0x86, 0x98, 0x60, 0xDA, 0x1C, 0x38, 0xF2, 0xFE}};
constexpr CLSID kClsidUpdateCollection = {
    0x13639463, 0x00DB, 0x4646, {0x80, 0x3D, 0x52, 0x80, 0x26, 0x14, 0x0D, 0x88}};
constexpr CLSID kClsidSystemInformation = {
    0xC01B9BA0, 0xBEA7, 0x41BA, {0xB6, 0x04, 0xD0, 0xA3, 0x6F, 0x46, 0x91, 0x33}};
constexpr CLSID kClsidAutomaticUpdates = {
    0xBFE18E9C, 0x6D87, 0x4450, {0xB3, 0x7C, 0xE0, 0x2F, 0x0B, 0x37, 0x38, 0x03}};

constexpr wchar_t kRegCurrentVersion[] = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
constexpr wchar_t kRegUxSettings[] = L"SOFTWARE\\Microsoft\\WindowsUpdate\\UX\\Settings";
constexpr wchar_t kRegUpdatePolicySettings[] = L"SOFTWARE\\Microsoft\\WindowsUpdate\\UpdatePolicy\\Settings";
constexpr wchar_t kRegWuPolicies[] = L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate";
constexpr wchar_t kRegWuPoliciesAu[] = L"SOFTWARE\\Policies\\Microsoft\\Windows\\WindowsUpdate\\AU";
constexpr wchar_t kRegDoPolicies[] = L"SOFTWARE\\Policies\\Microsoft\\Windows\\DeliveryOptimization";
constexpr wchar_t kRegDoSettings[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\DeliveryOptimization\\Settings";
constexpr wchar_t kRegAuRebootRequired[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update\\RebootRequired";
constexpr wchar_t kRegCbsRebootPending[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\RebootPending";
constexpr wchar_t kRegCbsPackagesPending[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\PackagesPending";
constexpr wchar_t kRegCbsPackages[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\Packages";
constexpr wchar_t kRegInstallAtShutdown[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Orchestrator\\InstallAtShutdown";

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitCancelled = 2;
constexpr int kExitRebootRequired = 3010;

class ScopedComInit {
public:
    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED) noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, coinit);
        if (SUCCEEDED(hr)) {
            should_uninit_ = true;
        }
    }
    ~ScopedComInit() noexcept {
        if (should_uninit_) {
            ::CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

private:
    bool should_uninit_ = false;
};

class ScopedBstr {
public:
    ScopedBstr() = default;
    explicit ScopedBstr(const wchar_t* s) noexcept {
        if (s != nullptr) {
            bstr_ = ::SysAllocString(s);
        }
    }
    explicit ScopedBstr(std::wstring_view sv) noexcept {
        bstr_ = ::SysAllocStringLen(sv.data(), static_cast<UINT>(sv.size()));
    }
    ~ScopedBstr() noexcept { Reset(); }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;

    void Reset() noexcept {
        if (bstr_ != nullptr) {
            ::SysFreeString(bstr_);
            bstr_ = nullptr;
        }
    }
    [[nodiscard]] BSTR Get() const noexcept { return bstr_; }
    [[nodiscard]] BSTR* Put() noexcept {
        Reset();
        return &bstr_;
    }
    [[nodiscard]] std::wstring ToWString() const {
        if (bstr_ == nullptr) {
            return {};
        }
        return std::wstring(bstr_, ::SysStringLen(bstr_));
    }

private:
    BSTR bstr_ = nullptr;
};

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(s[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ContainsIgnoreCaseW(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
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

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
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

[[nodiscard]] std::wstring TrimWide(std::wstring_view sv) {
    while (!sv.empty() && std::iswspace(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::iswspace(sv.back())) {
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] std::string WideToUtf8(std::wstring_view ws) {
    if (ws.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    (void)::WideCharToMultiByte(
        CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    (void)::MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::wstring QuoteWin32Arg(std::wstring_view arg) {
    std::wstring out;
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

[[nodiscard]] bool IsCurrentProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &sz);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

[[nodiscard]] std::wstring GetSelfExePath() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::wstring(buf, len);
}

[[nodiscard]] std::wstring GetSystem32ExePath(const wchar_t* exe_name) {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
    if (n == 0 || n >= std::size(sys_dir)) {
        return exe_name;
    }
    std::wstring path(sys_dir, n);
    if (!path.empty() && path.back() != L'\\') {
        path.push_back(L'\\');
    }
    path += exe_name;
    return path;
}

[[nodiscard]] bool RegKeyExists(HKEY root, const wchar_t* subkey) noexcept {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &hkey) == ERROR_SUCCESS) {
        ::RegCloseKey(hkey);
        return true;
    }
    return false;
}

[[nodiscard]] bool RegReadDword(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD& out_val) noexcept {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD val = 0;
    DWORD cb = sizeof(val);
    const LSTATUS st = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb);
    ::RegCloseKey(hkey);
    if (st == ERROR_SUCCESS && type == REG_DWORD) {
        out_val = val;
        return true;
    }
    return false;
}

[[nodiscard]] bool RegReadString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    std::wstring& out_val) {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(root, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LSTATUS st = ::RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb);
    if (st != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
        ::RegCloseKey(hkey);
        return false;
    }
    std::wstring buf(cb / sizeof(wchar_t) + 1, L'\0');
    st = ::RegQueryValueExW(
        hkey, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb);
    ::RegCloseKey(hkey);
    if (st != ERROR_SUCCESS) {
        return false;
    }
    const size_t nul = buf.find(L'\0');
    if (nul != std::wstring::npos) {
        buf.resize(nul);
    }
    out_val = std::move(buf);
    return true;
}

[[nodiscard]] LSTATUS RegWriteDword(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    DWORD value) noexcept {
    HKEY hkey = nullptr;
    LSTATUS st = ::RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &hkey, nullptr);
    if (st != ERROR_SUCCESS) {
        return st;
    }
    st = ::RegSetValueExW(
        hkey, value_name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    ::RegCloseKey(hkey);
    return st;
}

[[nodiscard]] LSTATUS RegWriteString(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name,
    std::wstring_view value) noexcept {
    HKEY hkey = nullptr;
    LSTATUS st = ::RegCreateKeyExW(
        root, subkey, 0, nullptr, REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &hkey, nullptr);
    if (st != ERROR_SUCCESS) {
        return st;
    }
    std::wstring z(value);
    const DWORD cb = static_cast<DWORD>((z.size() + 1) * sizeof(wchar_t));
    st = ::RegSetValueExW(
        hkey, value_name, 0, REG_SZ, reinterpret_cast<const BYTE*>(z.c_str()), cb);
    ::RegCloseKey(hkey);
    return st;
}

[[nodiscard]] LSTATUS RegDeleteVal(
    HKEY root,
    const wchar_t* subkey,
    const wchar_t* value_name) noexcept {
    HKEY hkey = nullptr;
    LSTATUS st = ::RegOpenKeyExW(
        root, subkey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &hkey);
    if (st == ERROR_FILE_NOT_FOUND) {
        return ERROR_SUCCESS;
    }
    if (st != ERROR_SUCCESS) {
        return st;
    }
    st = ::RegDeleteValueW(hkey, value_name);
    ::RegCloseKey(hkey);
    return (st == ERROR_FILE_NOT_FOUND) ? ERROR_SUCCESS : st;
}

[[nodiscard]] uint64_t FileTimeToU64(const FILETIME& ft) noexcept {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | static_cast<uint64_t>(ft.dwLowDateTime);
}

[[nodiscard]] FILETIME U64ToFileTime(uint64_t v) noexcept {
    FILETIME ft{};
    ft.dwHighDateTime = static_cast<DWORD>(v >> 32);
    ft.dwLowDateTime = static_cast<DWORD>(v & 0xFFFFFFFFULL);
    return ft;
}

[[nodiscard]] std::wstring FormatSystemTimeYmdHm(const SYSTEMTIME& st) {
    if (st.wYear < 1980 || st.wYear > 2200) {
        return {};
    }
    return std::format(
        L"{:04d}-{:02d}-{:02d} {:02d}:{:02d}",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

[[nodiscard]] std::wstring FormatFileTimeUtcToLocalYmdHm(const FILETIME& ft_utc) {
    if (ft_utc.dwHighDateTime == 0 && ft_utc.dwLowDateTime == 0) {
        return {};
    }
    FILETIME ft_local{};
    SYSTEMTIME st_local{};
    if (!::FileTimeToLocalFileTime(&ft_utc, &ft_local) ||
        !::FileTimeToSystemTime(&ft_local, &st_local)) {
        return {};
    }
    return FormatSystemTimeYmdHm(st_local);
}

[[nodiscard]] uint64_t OleDateUtcToFileTimeU64(DATE ole_date) noexcept {
    if (ole_date <= 1.0) {
        return 0;
    }
    SYSTEMTIME st_utc{};
    if (!::VariantTimeToSystemTime(ole_date, &st_utc)) {
        return 0;
    }
    FILETIME ft_utc{};
    if (!::SystemTimeToFileTime(&st_utc, &ft_utc)) {
        return 0;
    }
    return FileTimeToU64(ft_utc);
}

[[nodiscard]] std::wstring FormatOleDateUtcToLocalYmdHm(DATE ole_date) {
    const uint64_t ft_u64 = OleDateUtcToFileTimeU64(ole_date);
    if (ft_u64 == 0) {
        return {};
    }
    return FormatFileTimeUtcToLocalYmdHm(U64ToFileTime(ft_u64));
}

// Reads the latest Windows Update online scan completion timestamp (Event ID 26)
// from Microsoft-Windows-WindowsUpdateClient/Operational. Unlike
// IAutomaticUpdatesResults::LastSearchSuccessDate (which only updates on scheduled
// background AU scans), Event ID 26 captures manual online scans from LiteShell,
// Windows Settings, and background AU alike.
[[nodiscard]] uint64_t QueryLatestWuOnlineScanUtcFileTime() noexcept {
    static constexpr LPCWSTR kChannel = L"Microsoft-Windows-WindowsUpdateClient/Operational";
    static constexpr LPCWSTR kQuery = L"*[System[EventID=26]]";
    LPCWSTR prop_path = L"Event/System/TimeCreated/@SystemTime";

    EVT_HANDLE hQuery = ::EvtQuery(
        nullptr, kChannel, kQuery, EvtQueryChannelPath | EvtQueryReverseDirection);
    if (hQuery == nullptr) {
        return 0;
    }

    uint64_t result_ft = 0;
    EVT_HANDLE hEvent = nullptr;
    DWORD returned = 0;
    if (::EvtNext(hQuery, 1, &hEvent, 500, 0, &returned) && returned == 1 && hEvent != nullptr) {
        EVT_HANDLE hContext = ::EvtCreateRenderContext(1, &prop_path, EvtRenderContextValues);
        if (hContext != nullptr) {
            alignas(EVT_VARIANT) uint8_t buf[256]{};
            DWORD buf_used = 0;
            DWORD prop_count = 0;
            if (::EvtRender(
                    hContext,
                    hEvent,
                    EvtRenderEventValues,
                    static_cast<DWORD>(sizeof(buf)),
                    buf,
                    &buf_used,
                    &prop_count) &&
                prop_count >= 1) {
                const auto* vals = reinterpret_cast<const EVT_VARIANT*>(buf);
                if (vals[0].Type == EvtVarTypeFileTime) {
                    result_ft = vals[0].FileTimeVal;
                }
            }
            ::EvtClose(hContext);
        }
        ::EvtClose(hEvent);
    }
    ::EvtClose(hQuery);
    return result_ft;
}

[[nodiscard]] bool ParseIso8601UtcToFileTime(std::wstring_view iso, uint64_t& out_ft_utc) noexcept {
    // Supports "YYYY-MM-DDTHH:MM:SSZ" or "YYYY-MM-DD"
    if (iso.size() < 10) {
        return false;
    }
    auto parse_part = [&](size_t pos, size_t len, WORD& out) noexcept -> bool {
        if (pos + len > iso.size()) {
            return false;
        }
        int val = 0;
        for (size_t i = 0; i < len; ++i) {
            const wchar_t c = iso[pos + i];
            if (c < L'0' || c > L'9') {
                return false;
            }
            val = val * 10 + (c - L'0');
        }
        out = static_cast<WORD>(val);
        return true;
    };

    SYSTEMTIME st{};
    if (!parse_part(0, 4, st.wYear) || iso[4] != L'-' ||
        !parse_part(5, 2, st.wMonth) || iso[7] != L'-' ||
        !parse_part(8, 2, st.wDay)) {
        return false;
    }
    if (iso.size() >= 19 && (iso[10] == L'T' || iso[10] == L' ')) {
        if (!parse_part(11, 2, st.wHour) || iso[13] != L':' ||
            !parse_part(14, 2, st.wMinute) || iso[16] != L':' ||
            !parse_part(17, 2, st.wSecond)) {
            return false;
        }
    }
    FILETIME ft{};
    if (!::SystemTimeToFileTime(&st, &ft)) {
        return false;
    }
    out_ft_utc = FileTimeToU64(ft);
    return true;
}

[[nodiscard]] std::wstring FormatFileTimeUtcIso8601(uint64_t ft_u64) {
    const FILETIME ft = U64ToFileTime(ft_u64);
    SYSTEMTIME st{};
    if (!::FileTimeToSystemTime(&ft, &st)) {
        return {};
    }
    return std::format(
        L"{:04d}-{:02d}-{:02d}T{:02d}:{:02d}:{:02d}Z",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}

[[nodiscard]] std::wstring FormatFileTimeUtcDateOnly(uint64_t ft_u64) {
    const FILETIME ft = U64ToFileTime(ft_u64);
    SYSTEMTIME st{};
    if (!::FileTimeToSystemTime(&ft, &st)) {
        return {};
    }
    return std::format(L"{:04d}-{:02d}-{:02d}", st.wYear, st.wMonth, st.wDay);
}

[[nodiscard]] std::wstring FormatFileTimeUtcToLocalYmd(uint64_t ft_u64) {
    const FILETIME ft_utc = U64ToFileTime(ft_u64);
    FILETIME ft_local{};
    SYSTEMTIME st_local{};
    if (!::FileTimeToLocalFileTime(&ft_utc, &ft_local) ||
        !::FileTimeToSystemTime(&ft_local, &st_local)) {
        return {};
    }
    return std::format(L"{:04d}-{:02d}-{:02d}", st_local.wYear, st_local.wMonth, st_local.wDay);
}

[[nodiscard]] uint64_t GetNowUtcFileTime() noexcept {
    FILETIME ft{};
    ::GetSystemTimeAsFileTime(&ft);
    return FileTimeToU64(ft);
}

constexpr uint64_t kTicksPerSecond = 10'000'000ULL;
constexpr uint64_t kTicksPerDay = 86'400ULL * kTicksPerSecond;

// Extract first "KB\d{6,8}" (digits only) from an arbitrary string
[[nodiscard]] std::wstring ExtractKbDigits(std::wstring_view text) {
    for (size_t i = 0; i + 8 <= text.size(); ++i) {
        if ((text[i] == L'K' || text[i] == L'k') &&
            (text[i + 1] == L'B' || text[i + 1] == L'b')) {
            size_t j = i + 2;
            while (j < text.size() && text[j] >= L'0' && text[j] <= L'9') {
                ++j;
            }
            const size_t digits = j - (i + 2);
            if (digits >= 6 && digits <= 8) {
                return std::wstring(text.substr(i + 2, digits));
            }
        }
    }
    return {};
}

// Extract digits after "help/" or "kbid=" in ASCII/UTF-8 .mum supportInformation
[[nodiscard]] std::wstring ExtractSupportUrlKbDigits(std::string_view text) {
    auto find_after = [&](std::string_view marker) -> std::wstring {
        const size_t pos = text.find(marker);
        if (pos == std::string_view::npos) {
            return {};
        }
        size_t i = pos + marker.size();
        size_t j = i;
        while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
            ++j;
        }
        if (j - i >= 6 && j - i <= 8) {
            return Utf8ToWide(text.substr(i, j - i));
        }
        return {};
    };
    if (auto d = find_after("help/"); !d.empty()) {
        return d;
    }
    if (auto d = find_after("kbid="); !d.empty()) {
        return d;
    }
    return {};
}

[[nodiscard]] std::string ExtractXmlAttr(std::string_view xml, std::string_view attr_name) {
    std::string needle(attr_name);
    needle += "=\"";
    const size_t pos = xml.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    const size_t start = pos + needle.size();
    const size_t end = xml.find('"', start);
    if (end == std::string_view::npos || end <= start) {
        return {};
    }
    return std::string(xml.substr(start, end - start));
}

void TriggerUsoRefreshSettings() noexcept {
    try {
        const std::wstring uso = GetSystem32ExePath(L"UsoClient.exe");
        std::wstring cmd = QuoteWin32Arg(uso) + L" RefreshSettings";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        // Fire-and-forget: registry writes are already persisted; waiting on UsoClient.exe
        // stalls UI callbacks for ~1.3-2.5s while UsoSvc wakes up.
        if (::CreateProcessW(
                uso.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
    } catch (...) {
    }
}

[[nodiscard]] bool IsEditionProOrHigher(std::wstring_view edition_id) noexcept {
    if (edition_id.empty()) {
        return false;
    }
    // Home editions in Windows 10/11 always start with "Core" (Core, CoreSingleLanguage, CoreCountrySpecific, CoreN)
    if (StartsWithIgnoreCaseW(edition_id, L"Core")) {
        return false;
    }
    return true;
}

[[nodiscard]] WindowsUpdateCategory ClassifyUpdate(IUpdate* upd, const std::wstring& title) {
    if (ContainsIgnoreCaseW(title, L"Microsoft Defender") ||
        ContainsIgnoreCaseW(title, L"Security Intelligence")) {
        return WindowsUpdateCategory::Defender;
    }

    UpdateType ut = utSoftware;
    if (SUCCEEDED(upd->get_Type(&ut)) && ut == utDriver) {
        return WindowsUpdateCategory::Driver;
    }

    ComPtr<ICategoryCollection> cats;
    if (SUCCEEDED(upd->get_Categories(&cats)) && cats) {
        LONG count = 0;
        if (SUCCEEDED(cats->get_Count(&count))) {
            for (LONG i = 0; i < count; ++i) {
                ComPtr<ICategory> cat;
                if (SUCCEEDED(cats->get_Item(i, &cat)) && cat) {
                    ScopedBstr name;
                    if (SUCCEEDED(cat->get_Name(name.Put()))) {
                        const std::wstring n = name.ToWString();
                        if (ContainsIgnoreCaseW(n, L"Driver")) {
                            return WindowsUpdateCategory::Driver;
                        }
                        if (ContainsIgnoreCaseW(n, L"Upgrade") ||
                            ContainsIgnoreCaseW(n, L"Feature Pack")) {
                            return WindowsUpdateCategory::Feature;
                        }
                        if (ContainsIgnoreCaseW(n, L"Definition")) {
                            return WindowsUpdateCategory::Defender;
                        }
                        if (ContainsIgnoreCaseW(n, L"Security") ||
                            ContainsIgnoreCaseW(n, L"Critical") ||
                            ContainsIgnoreCaseW(n, L"Updates")) {
                            return WindowsUpdateCategory::SecurityQuality;
                        }
                    }
                }
            }
        }
    }

    if (ContainsIgnoreCaseW(title, L"Windows 11, version") ||
        ContainsIgnoreCaseW(title, L"Windows 11，版本") ||
        ContainsIgnoreCaseW(title, L"Feature update")) {
        return WindowsUpdateCategory::Feature;
    }
    if (ContainsIgnoreCaseW(title, L"Cumulative") ||
        ContainsIgnoreCaseW(title, L"累积更新") ||
        ContainsIgnoreCaseW(title, L"Security") ||
        ContainsIgnoreCaseW(title, L"安全更新") ||
        ContainsIgnoreCaseW(title, L".NET")) {
        return WindowsUpdateCategory::SecurityQuality;
    }
    return WindowsUpdateCategory::Other;
}

[[nodiscard]] WindowsUpdateItem ExtractUpdateItem(IUpdate* upd) {
    WindowsUpdateItem item{};
    if (upd == nullptr) {
        return item;
    }

    ComPtr<IUpdateIdentity> ident;
    if (SUCCEEDED(upd->get_Identity(&ident)) && ident) {
        ScopedBstr id_bstr;
        if (SUCCEEDED(ident->get_UpdateID(id_bstr.Put()))) {
            item.update_id = id_bstr.ToWString();
        }
        LONG rev = 0;
        if (SUCCEEDED(ident->get_RevisionNumber(&rev))) {
            item.revision_number = static_cast<int32_t>(rev);
        }
    }

    ScopedBstr title_bstr;
    if (SUCCEEDED(upd->get_Title(title_bstr.Put()))) {
        item.title = title_bstr.ToWString();
    }

    ComPtr<IStringCollection> kbs;
    if (SUCCEEDED(upd->get_KBArticleIDs(&kbs)) && kbs) {
        LONG kb_cnt = 0;
        if (SUCCEEDED(kbs->get_Count(&kb_cnt)) && kb_cnt > 0) {
            ScopedBstr kb0;
            if (SUCCEEDED(kbs->get_Item(0, kb0.Put()))) {
                std::wstring kb = kb0.ToWString();
                if (!kb.empty()) {
                    if (!StartsWithIgnoreCaseW(kb, L"KB")) {
                        item.kb_article = L"KB" + kb;
                    } else {
                        item.kb_article = std::move(kb);
                    }
                }
            }
        }
    }
    if (item.kb_article.empty()) {
        const std::wstring d = ExtractKbDigits(item.title);
        if (!d.empty()) {
            item.kb_article = L"KB" + d;
        }
    }

    item.category = ClassifyUpdate(upd, item.title);

    bool is_uup_os_installer = false;
    {
        ScopedBstr handler_bstr;
        if (SUCCEEDED(upd->get_HandlerID(handler_bstr.Put()))) {
            is_uup_os_installer = ContainsIgnoreCaseW(
                handler_bstr.ToWString(), L"UpdateHandlers/OSInstaller");
        }
    }

    ULONGLONG max_bytes = 0;
    DECIMAL max_dec{};
    if (SUCCEEDED(upd->get_MaxDownloadSize(&max_dec))) {
        (void)::VarUI8FromDec(&max_dec, &max_bytes);
    }
    ULONGLONG min_bytes = 0;
    DECIMAL min_dec{};
    if (SUCCEEDED(upd->get_MinDownloadSize(&min_dec))) {
        (void)::VarUI8FromDec(&min_dec, &min_bytes);
    }
    // Windows 11 UUP (OSInstaller) updates report MaxDownloadSize as the sum of all
    // candidate SKU/language/FOD/delta files in the catalog (often tens of GB) while
    // MinDownloadSize is 0 until per-machine differential resolution runs during download.
    // Omit dynamic catalog aggregates for UUP updates and keep MaxDownloadSize for
    // traditional non-UUP packages (drivers, Defender, standalone installers).
    if (is_uup_os_installer && min_bytes != max_bytes) {
        item.max_download_bytes = 0;
    } else {
        item.max_download_bytes = max_bytes;
    }

    VARIANT_BOOL vb = VARIANT_FALSE;
    if (SUCCEEDED(upd->get_IsDownloaded(&vb))) {
        item.is_downloaded = (vb != VARIANT_FALSE);
    }
    if (SUCCEEDED(upd->get_IsMandatory(&vb))) {
        item.is_mandatory = (vb != VARIANT_FALSE);
    }
    ComPtr<IUpdate2> upd2;
    if (SUCCEEDED(upd->QueryInterface(IID_PPV_ARGS(&upd2))) && upd2 &&
        SUCCEEDED(upd2->get_RebootRequired(&vb)) && vb != VARIANT_FALSE) {
        item.reboot_required = true;
    } else {
        ComPtr<IInstallationBehavior> beh;
        if (SUCCEEDED(upd->get_InstallationBehavior(&beh)) && beh) {
            InstallationRebootBehavior rb = irbNeverReboots;
            if (SUCCEEDED(beh->get_RebootBehavior(&rb))) {
                item.reboot_required = (rb == irbAlwaysRequiresReboot);
            }
        }
    }
    if (SUCCEEDED(upd->get_IsHidden(&vb))) {
        item.is_hidden = (vb != VARIANT_FALSE);
    }

    return item;
}

// ============================================================================
// WUA Async Callbacks (Search / Download / Install) with clean Abort support
// ============================================================================

class WuaSearchCompletedCallback final : public ISearchCompletedCallback {
public:
    explicit WuaSearchCompletedCallback(HANDLE done_event) noexcept : done_event_(done_event) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == __uuidof(ISearchCompletedCallback)) {
            *ppv = static_cast<ISearchCompletedCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) {
            delete this;
        }
        return c;
    }

    HRESULT STDMETHODCALLTYPE Invoke(ISearchJob*, ISearchCompletedCallbackArgs*) override {
        if (done_event_ != nullptr) {
            ::SetEvent(done_event_);
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    HANDLE done_event_ = nullptr;
};

class WuaDownloadProgressCallback final : public IDownloadProgressChangedCallback {
public:
    using Fn = std::function<void(int32_t pct, int32_t cur_idx)>;
    explicit WuaDownloadProgressCallback(Fn fn) : fn_(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IDownloadProgressChangedCallback)) {
            *ppv = static_cast<IDownloadProgressChangedCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE Invoke(
        IDownloadJob*,
        IDownloadProgressChangedCallbackArgs* args) override {
        if (args != nullptr && fn_) {
            ComPtr<IDownloadProgress> prog;
            if (SUCCEEDED(args->get_Progress(&prog)) && prog) {
                LONG pct = 0;
                LONG idx = 0;
                (void)prog->get_PercentComplete(&pct);
                (void)prog->get_CurrentUpdateIndex(&idx);
                fn_(std::clamp<int32_t>(pct, 0, 100), static_cast<int32_t>(idx));
            }
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

class WuaDownloadCompletedCallback final : public IDownloadCompletedCallback {
public:
    explicit WuaDownloadCompletedCallback(HANDLE ev) noexcept : ev_(ev) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IDownloadCompletedCallback)) {
            *ppv = static_cast<IDownloadCompletedCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IDownloadJob*, IDownloadCompletedCallbackArgs*) override {
        if (ev_ != nullptr) ::SetEvent(ev_);
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    HANDLE ev_ = nullptr;
};

class WuaInstallProgressCallback final : public IInstallationProgressChangedCallback {
public:
    using Fn = std::function<void(int32_t pct, int32_t cur_idx)>;
    explicit WuaInstallProgressCallback(Fn fn) : fn_(std::move(fn)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IInstallationProgressChangedCallback)) {
            *ppv = static_cast<IInstallationProgressChangedCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE Invoke(
        IInstallationJob*,
        IInstallationProgressChangedCallbackArgs* args) override {
        if (args != nullptr && fn_) {
            ComPtr<IInstallationProgress> prog;
            if (SUCCEEDED(args->get_Progress(&prog)) && prog) {
                LONG pct = 0;
                LONG idx = 0;
                (void)prog->get_PercentComplete(&pct);
                (void)prog->get_CurrentUpdateIndex(&idx);
                fn_(std::clamp<int32_t>(pct, 0, 100), static_cast<int32_t>(idx));
            }
        }
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    Fn fn_;
};

class WuaInstallCompletedCallback final : public IInstallationCompletedCallback {
public:
    explicit WuaInstallCompletedCallback(HANDLE ev) noexcept : ev_(ev) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IInstallationCompletedCallback)) {
            *ppv = static_cast<IInstallationCompletedCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG c = --ref_;
        if (c == 0) delete this;
        return c;
    }

    HRESULT STDMETHODCALLTYPE Invoke(IInstallationJob*, IInstallationCompletedCallbackArgs*) override {
        if (ev_ != nullptr) ::SetEvent(ev_);
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    HANDLE ev_ = nullptr;
};

// ============================================================================
// Direct Registry Writers (Shared by Medium-IL fast path & Elevated CLI worker)
// ============================================================================

[[nodiscard]] LSTATUS ApplyPauseUpdatesDirect(int32_t days, bool extend_from_current) noexcept {
    if (days <= 0) {
        // Resume updates
        LSTATUS st = ERROR_SUCCESS;
        static constexpr std::array<const wchar_t*, 6> kUxPauseKeys = {
            L"PauseUpdatesStartTime",
            L"PauseUpdatesExpiryTime",
            L"PauseFeatureUpdatesStartTime",
            L"PauseFeatureUpdatesEndTime",
            L"PauseQualityUpdatesStartTime",
            L"PauseQualityUpdatesEndTime",
        };
        for (const wchar_t* k : kUxPauseKeys) {
            const LSTATUS r = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegUxSettings, k);
            if (r != ERROR_SUCCESS && st == ERROR_SUCCESS) {
                st = r;
            }
        }
        const LSTATUS r1 = RegWriteDword(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedFeatureStatus", 0);
        const LSTATUS r2 = RegWriteDword(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedQualityStatus", 0);
        (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedFeatureDate");
        (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedQualityDate");
        if (st == ERROR_SUCCESS && r1 != ERROR_SUCCESS) st = r1;
        if (st == ERROR_SUCCESS && r2 != ERROR_SUCCESS) st = r2;
        if (st == ERROR_SUCCESS) {
            TriggerUsoRefreshSettings();
        }
        return st;
    }

    days = std::clamp(days, 1, 3650);
    const uint64_t now_ft = GetNowUtcFileTime();
    uint64_t base_ft = now_ft;

    if (extend_from_current) {
        static constexpr std::array<const wchar_t*, 3> kExpiryKeys = {
            L"PauseUpdatesExpiryTime",
            L"PauseQualityUpdatesEndTime",
            L"PauseFeatureUpdatesEndTime",
        };
        for (const wchar_t* k : kExpiryKeys) {
            std::wstring cur_exp;
            uint64_t cur_ft = 0;
            if (RegReadString(HKEY_LOCAL_MACHINE, kRegUxSettings, k, cur_exp) &&
                ParseIso8601UtcToFileTime(cur_exp, cur_ft) &&
                cur_ft > base_ft) {
                base_ft = cur_ft;
            }
        }
    }

    const uint64_t target_ft = base_ft + static_cast<uint64_t>(days) * kTicksPerDay;
    const uint64_t total_days_from_now =
        (target_ft > now_ft) ? ((target_ft - now_ft + kTicksPerDay - 1) / kTicksPerDay) : static_cast<uint64_t>(days);
    const DWORD max_pause_days = static_cast<DWORD>(std::clamp<uint64_t>(
        (std::max<uint64_t>)(365ULL, total_days_from_now + 35ULL), 35ULL, 3650ULL));

    const std::wstring start_iso = FormatFileTimeUtcIso8601(now_ft);
    const std::wstring end_iso = FormatFileTimeUtcIso8601(target_ft);
    const std::wstring start_date = FormatFileTimeUtcDateOnly(now_ft);

    LSTATUS st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"FlightSettingsMaxPauseDays", max_pause_days);
    if (st != ERROR_SUCCESS) {
        return st;
    }
    auto record_status = [&st](LSTATUS r) noexcept {
        if (r != ERROR_SUCCESS && st == ERROR_SUCCESS) {
            st = r;
        }
    };
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseUpdatesStartTime", start_iso));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseUpdatesExpiryTime", end_iso));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseFeatureUpdatesStartTime", start_iso));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseFeatureUpdatesEndTime", end_iso));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseQualityUpdatesStartTime", start_iso));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUxSettings, L"PauseQualityUpdatesEndTime", end_iso));

    record_status(RegWriteDword(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedFeatureStatus", 1));
    record_status(RegWriteDword(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedQualityStatus", 1));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedFeatureDate", start_date));
    record_status(RegWriteString(HKEY_LOCAL_MACHINE, kRegUpdatePolicySettings, L"PausedQualityDate", start_date));

    if (st == ERROR_SUCCESS) {
        TriggerUsoRefreshSettings();
    }
    return st;
}

[[nodiscard]] LSTATUS ApplyUxPrefDirect(std::wstring_view pref_key, int32_t v1, int32_t v2) noexcept {
    LSTATUS st = ERROR_INVALID_PARAMETER;
    if (EqualsIgnoreCaseW(pref_key, L"continuous_innovation")) {
        st = RegWriteDword(
            HKEY_LOCAL_MACHINE, kRegUxSettings, L"IsContinuousInnovationOptedIn", v1 != 0 ? 1u : 0u);
    } else if (EqualsIgnoreCaseW(pref_key, L"restart_notify")) {
        st = RegWriteDword(
            HKEY_LOCAL_MACHINE, kRegUxSettings, L"RestartNotificationsAllowed2", v1 != 0 ? 1u : 0u);
    } else if (EqualsIgnoreCaseW(pref_key, L"smart_active_hours")) {
        st = RegWriteDword(
            HKEY_LOCAL_MACHINE, kRegUxSettings, L"SmartActiveHoursState", v1 != 0 ? 1u : 0u);
    } else if (EqualsIgnoreCaseW(pref_key, L"active_hours")) {
        const DWORD start_h = static_cast<DWORD>(std::clamp(v1, 0, 23));
        const DWORD end_h = static_cast<DWORD>(std::clamp(v2, 0, 23));
        st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"ActiveHoursStart", start_h);
        if (st == ERROR_SUCCESS) {
            st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"ActiveHoursEnd", end_h);
        }
        if (st == ERROR_SUCCESS) {
            (void)RegWriteDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"SmartActiveHoursState", 0u);
            (void)RegWriteDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"UserChoiceActiveHours", 1u);
        }
    }
    if (st == ERROR_SUCCESS) {
        TriggerUsoRefreshSettings();
    }
    return st;
}

[[nodiscard]] LSTATUS ApplyPolicySingleNoRefresh(
    std::wstring_view policy_key,
    int32_t value,
    std::wstring_view str_value) noexcept {
    LSTATUS st = ERROR_INVALID_PARAMETER;
    if (EqualsIgnoreCaseW(policy_key, L"au_mode")) {
        if (value == 2 || value == 3) {
            st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegWuPoliciesAu, L"NoAutoUpdate", 0u);
            if (st == ERROR_SUCCESS) {
                st = RegWriteDword(
                    HKEY_LOCAL_MACHINE, kRegWuPoliciesAu, L"AUOptions", static_cast<DWORD>(value));
            }
        } else {
            st = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPoliciesAu, L"AUOptions");
            (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPoliciesAu, L"NoAutoUpdate");
        }
    } else if (EqualsIgnoreCaseW(policy_key, L"defer_quality")) {
        const int32_t clamped = std::clamp(value, 0, 30);
        if (clamped > 0) {
            st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"DeferQualityUpdates", 1u);
            if (st == ERROR_SUCCESS) {
                st = RegWriteDword(
                    HKEY_LOCAL_MACHINE,
                    kRegWuPolicies,
                    L"DeferQualityUpdatesPeriodInDays",
                    static_cast<DWORD>(clamped));
            }
        } else {
            st = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"DeferQualityUpdates");
            (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"DeferQualityUpdatesPeriodInDays");
        }
    } else if (EqualsIgnoreCaseW(policy_key, L"target_release")) {
        if (value != 0 && !str_value.empty()) {
            st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersion", 1u);
            if (st == ERROR_SUCCESS) {
                st = RegWriteString(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"ProductVersion", L"Windows 11");
            }
            if (st == ERROR_SUCCESS) {
                st = RegWriteString(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersionInfo", str_value);
            }
        } else {
            st = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersion");
            (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"ProductVersion");
            (void)RegDeleteVal(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersionInfo");
        }
    } else if (EqualsIgnoreCaseW(policy_key, L"exclude_drivers")) {
        if (value != 0) {
            st = RegWriteDword(
                HKEY_LOCAL_MACHINE, kRegWuPolicies, L"ExcludeWUDriversInQualityUpdate", 1u);
        } else {
            st = RegDeleteVal(
                HKEY_LOCAL_MACHINE, kRegWuPolicies, L"ExcludeWUDriversInQualityUpdate");
        }
    } else if (EqualsIgnoreCaseW(policy_key, L"disable_p2p")) {
        if (value != 0) {
            st = RegWriteDword(HKEY_LOCAL_MACHINE, kRegDoPolicies, L"DODownloadMode", 0u);
        } else {
            st = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegDoPolicies, L"DODownloadMode");
            DWORD settings_mode = 0;
            if (st == ERROR_SUCCESS &&
                RegReadDword(HKEY_LOCAL_MACHINE, kRegDoSettings, L"DODownloadMode", settings_mode) &&
                settings_mode == 0u) {
                st = RegDeleteVal(HKEY_LOCAL_MACHINE, kRegDoSettings, L"DODownloadMode");
            }
        }
    }
    return st;
}

[[nodiscard]] LSTATUS ApplyPolicyDirect(
    std::wstring_view policy_key,
    int32_t value,
    std::wstring_view str_value) noexcept {
    const LSTATUS st = ApplyPolicySingleNoRefresh(policy_key, value, str_value);
    if (st == ERROR_SUCCESS) {
        TriggerUsoRefreshSettings();
    }
    return st;
}

[[nodiscard]] LSTATUS ApplyPolicyBatchDirect(const WindowsUpdatePolicyBatch& batch) noexcept {
    LSTATUS st = ERROR_SUCCESS;
    auto record = [&st](LSTATUS r) noexcept {
        if (r != ERROR_SUCCESS && st == ERROR_SUCCESS) {
            st = r;
        }
    };
    record(ApplyPolicySingleNoRefresh(L"au_mode", batch.au_options, {}));
    record(ApplyPolicySingleNoRefresh(L"defer_quality", batch.defer_quality_days, {}));
    record(ApplyPolicySingleNoRefresh(
        L"target_release",
        batch.target_release_locked ? 1 : 0,
        batch.target_release_locked ? std::wstring_view(batch.target_release_version) : std::wstring_view{}));
    record(ApplyPolicySingleNoRefresh(L"exclude_drivers", batch.exclude_drivers ? 1 : 0, {}));
    record(ApplyPolicySingleNoRefresh(L"disable_p2p", batch.p2p_delivery_disabled ? 1 : 0, {}));

    if (st == ERROR_SUCCESS) {
        TriggerUsoRefreshSettings();
    }
    return st;
}

// ============================================================================
// Elevated Helper Process Launcher (mirrors DefenderSecurityService pattern)
// ============================================================================

[[nodiscard]] WindowsUpdateOpResult RunElevatedSelfWuOp(
    const std::wstring& params,
    DWORD timeout_ms = 60000) noexcept {
    WindowsUpdateOpResult res{};
    try {
        const std::wstring exe_path = GetSelfExePath();
        if (exe_path.empty()) {
            res.message = L"Failed to resolve LiteShell.Host.exe path";
            return res;
        }

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = exe_path.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;

        if (!::ShellExecuteExW(&sei)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_CANCELLED) {
                res.user_cancelled = true;
            }
            res.exit_code = static_cast<int32_t>(err);
            return res;
        }

        if (sei.hProcess == nullptr) {
            return res;
        }

        const DWORD wait_r = ::WaitForSingleObject(sei.hProcess, timeout_ms);
        DWORD exit_code = kExitError;
        if (wait_r == WAIT_OBJECT_0) {
            (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
        }
        ::CloseHandle(sei.hProcess);

        res.exit_code = static_cast<int32_t>(exit_code);
        res.user_cancelled = (wait_r == WAIT_OBJECT_0 && exit_code == kExitCancelled);
        res.reboot_required = (wait_r == WAIT_OBJECT_0 && exit_code == kExitRebootRequired);
        res.ok = (wait_r == WAIT_OBJECT_0 &&
                  (exit_code == kExitOk || exit_code == kExitRebootRequired));
        return res;
    } catch (...) {
        return res;
    }
}

[[nodiscard]] std::filesystem::path MakeTempWuFilePath(std::wstring_view tag) {
    wchar_t tmp_dir[MAX_PATH]{};
    const DWORD n = ::GetTempPathW(static_cast<DWORD>(std::size(tmp_dir)), tmp_dir);
    std::filesystem::path base = (n > 0 && n < std::size(tmp_dir))
        ? std::filesystem::path(std::wstring_view(tmp_dir, n))
        : std::filesystem::temp_directory_path();
    const uint64_t ticks = ::GetTickCount64();
    const DWORD pid = ::GetCurrentProcessId();
    return base / std::format(L"liteshell_wu_{}_{}_{}.tmp", tag, pid, ticks);
}

void AtomicWriteUtf8File(const std::filesystem::path& path, const std::string& content) noexcept {
    if (path.empty()) {
        return;
    }
    try {
        const std::filesystem::path tmp = path.wstring() + L".w";
        {
            std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                return;
            }
            ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
            if (!ofs) {
                return;
            }
        }
        bool moved = false;
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (::MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                moved = true;
                break;
            }
            ::Sleep(15);
        }
        if (!moved) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
    } catch (...) {
    }
}

[[nodiscard]] bool ReadUtf8FileShared(const std::filesystem::path& path, std::string& out) noexcept {
    out.clear();
    if (path.empty()) {
        return false;
    }
    HANDLE h = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER sz{};
    bool ok = false;
    if (::GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && sz.QuadPart <= 1024 * 1024) {
        try {
            out.resize(static_cast<size_t>(sz.QuadPart));
            DWORD total_read = 0;
            while (total_read < out.size()) {
                DWORD chunk = 0;
                if (!::ReadFile(
                        h,
                        out.data() + total_read,
                        static_cast<DWORD>(out.size() - total_read),
                        &chunk,
                        nullptr) ||
                    chunk == 0) {
                    break;
                }
                total_read += chunk;
            }
            out.resize(total_read);
            ok = true;
        } catch (...) {
            out.clear();
            ok = false;
        }
    }
    ::CloseHandle(h);
    return ok;
}

void WriteInstallProgressFile(
    const std::filesystem::path& path,
    uint8_t phase,
    int32_t percent,
    int32_t cur_idx,
    int32_t total,
    bool reboot_req,
    int32_t installed_cnt,
    int32_t failed_cnt,
    const std::wstring& title,
    const std::wstring& message) noexcept {
    if (path.empty()) {
        return;
    }
    try {
        std::ostringstream oss;
        oss << "phase=" << static_cast<int>(phase) << "\n"
            << "percent=" << percent << "\n"
            << "current_index=" << cur_idx << "\n"
            << "total_count=" << total << "\n"
            << "reboot_required=" << (reboot_req ? 1 : 0) << "\n"
            << "installed_count=" << installed_cnt << "\n"
            << "failed_count=" << failed_cnt << "\n"
            << "title=" << WideToUtf8(title) << "\n"
            << "message=" << WideToUtf8(message) << "\n";
        AtomicWriteUtf8File(path, oss.str());
    } catch (...) {
    }
}

struct ParsedInstallProgressFile {
    bool valid = false;
    WindowsUpdateInstallProgress progress{};
    bool reboot_required = false;
    int32_t installed_count = 0;
    int32_t failed_count = 0;
    std::wstring message;
};

[[nodiscard]] ParsedInstallProgressFile ReadInstallProgressFile(const std::filesystem::path& path) {
    ParsedInstallProgressFile out{};
    std::string raw;
    if (!ReadUtf8FileShared(path, raw)) {
        return out;
    }
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string_view k(line.data(), eq);
        const std::string_view v(line.data() + eq + 1, line.size() - eq - 1);
        int32_t iv = 0;
        if (k == "phase" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.progress.phase = static_cast<uint8_t>(std::clamp(iv, 0, 4));
            out.valid = true;
        } else if (k == "percent" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.progress.percent = std::clamp(iv, 0, 100);
        } else if (k == "current_index" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.progress.current_index = iv;
        } else if (k == "total_count" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.progress.total_count = iv;
        } else if (k == "reboot_required" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.reboot_required = (iv != 0);
        } else if (k == "installed_count" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.installed_count = iv;
        } else if (k == "failed_count" && std::from_chars(v.data(), v.data() + v.size(), iv).ec == std::errc{}) {
            out.failed_count = iv;
        } else if (k == "title") {
            out.progress.current_title = Utf8ToWide(v);
        } else if (k == "message") {
            out.message = Utf8ToWide(v);
        }
    }
    return out;
}

// ============================================================================
// Elevated Workers (Executed inside elevated `--wu-op` or directly if admin)
// ============================================================================

[[nodiscard]] int ExecuteSetHiddenDirect(const std::wstring& update_id, bool hide) noexcept {
    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        ComPtr<IUpdateSession> session;
        if (FAILED(::CoCreateInstance(
                kClsidUpdateSession, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&session))) ||
            !session) {
            return kExitError;
        }
        ComPtr<IUpdateSearcher> searcher;
        if (FAILED(session->CreateUpdateSearcher(&searcher)) || !searcher) {
            return kExitError;
        }
        (void)searcher->put_Online(VARIANT_FALSE);

        ScopedBstr criteria(L"IsInstalled=0");
        ComPtr<ISearchResult> sr;
        if (FAILED(searcher->Search(criteria.Get(), &sr)) || !sr) {
            return kExitError;
        }
        ComPtr<IUpdateCollection> col;
        if (FAILED(sr->get_Updates(&col)) || !col) {
            return kExitError;
        }
        LONG cnt = 0;
        (void)col->get_Count(&cnt);
        for (LONG i = 0; i < cnt; ++i) {
            ComPtr<IUpdate> upd;
            if (FAILED(col->get_Item(i, &upd)) || !upd) {
                continue;
            }
            ComPtr<IUpdateIdentity> ident;
            if (SUCCEEDED(upd->get_Identity(&ident)) && ident) {
                ScopedBstr id_b;
                if (SUCCEEDED(ident->get_UpdateID(id_b.Put())) &&
                    EqualsIgnoreCaseW(id_b.ToWString(), update_id)) {
                    const HRESULT hr = upd->put_IsHidden(hide ? VARIANT_TRUE : VARIANT_FALSE);
                    return SUCCEEDED(hr) ? kExitOk : kExitError;
                }
            }
        }
        return kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteInstallSelectedDirect(
    const std::vector<std::wstring>& target_ids,
    const std::filesystem::path& progress_file,
    const std::filesystem::path& cancel_file,
    const WindowsUpdateProgressCallback& live_cb,
    const std::atomic<bool>* live_cancel,
    WindowsUpdateOpResult* out_res) noexcept {
    auto is_cancelled = [&]() noexcept -> bool {
        if (live_cancel != nullptr && live_cancel->load(std::memory_order_acquire)) {
            return true;
        }
        if (!cancel_file.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(cancel_file, ec)) {
                return true;
            }
        }
        return false;
    };

    auto report = [&](uint8_t phase,
                      int32_t pct,
                      int32_t cur_idx,
                      int32_t total,
                      bool reboot_req,
                      int32_t installed_cnt,
                      int32_t failed_cnt,
                      const std::wstring& title,
                      const std::wstring& msg) {
        WriteInstallProgressFile(
            progress_file, phase, pct, cur_idx, total,
            reboot_req, installed_cnt, failed_cnt, title, msg);
        if (live_cb) {
            WindowsUpdateInstallProgress p{};
            p.phase = phase;
            p.percent = pct;
            p.current_index = cur_idx;
            p.total_count = total;
            p.current_title = title;
            live_cb(p);
        }
    };

    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        report(0, 0, 0, static_cast<int32_t>(target_ids.size()), false, 0, 0, L"", L"");

        ComPtr<IUpdateSession> session;
        HRESULT hr = ::CoCreateInstance(
            kClsidUpdateSession, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&session));
        if (FAILED(hr) || !session) {
            const std::wstring msg = std::format(L"CoCreateInstance(UpdateSession) failed: 0x{:08X}", static_cast<uint32_t>(hr));
            report(4, 0, 0, 0, false, 0, 0, L"", msg);
            if (out_res) out_res->message = msg;
            return kExitError;
        }

        ComPtr<IUpdateSearcher> searcher;
        hr = session->CreateUpdateSearcher(&searcher);
        if (FAILED(hr) || !searcher) {
            return kExitError;
        }

        auto collect_matching = [&](bool online, ComPtr<IUpdateCollection>& out_col, std::vector<std::wstring>& out_titles) -> HRESULT {
            (void)searcher->put_Online(online ? VARIANT_TRUE : VARIANT_FALSE);
            ScopedBstr criteria(L"IsInstalled=0 and IsHidden=0");
            ComPtr<ISearchResult> sr;
            const HRESULT shr = searcher->Search(criteria.Get(), &sr);
            if (FAILED(shr) || !sr) {
                return shr;
            }
            ComPtr<IUpdateCollection> all;
            if (FAILED(sr->get_Updates(&all)) || !all) {
                return E_FAIL;
            }
            ComPtr<IUpdateCollection> matched;
            if (FAILED(::CoCreateInstance(
                    kClsidUpdateCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&matched))) ||
                !matched) {
                return E_FAIL;
            }
            out_titles.clear();
            LONG cnt = 0;
            (void)all->get_Count(&cnt);
            for (LONG i = 0; i < cnt; ++i) {
                ComPtr<IUpdate> upd;
                if (FAILED(all->get_Item(i, &upd)) || !upd) {
                    continue;
                }
                ComPtr<IUpdateIdentity> ident;
                if (FAILED(upd->get_Identity(&ident)) || !ident) {
                    continue;
                }
                ScopedBstr id_b;
                if (FAILED(ident->get_UpdateID(id_b.Put()))) {
                    continue;
                }
                const std::wstring uid = id_b.ToWString();
                const bool wanted = std::any_of(
                    target_ids.begin(), target_ids.end(),
                    [&](const std::wstring& t) { return EqualsIgnoreCaseW(t, uid); });
                if (!wanted) {
                    continue;
                }
                VARIANT_BOOL eula = VARIANT_TRUE;
                if (SUCCEEDED(upd->get_EulaAccepted(&eula)) && eula == VARIANT_FALSE) {
                    (void)upd->AcceptEula();
                }
                LONG added_idx = 0;
                if (SUCCEEDED(matched->Add(upd.Get(), &added_idx))) {
                    ScopedBstr tb;
                    (void)upd->get_Title(tb.Put());
                    out_titles.push_back(tb.ToWString());
                }
            }
            out_col = matched;
            return S_OK;
        };

        ComPtr<IUpdateCollection> matched;
        std::vector<std::wstring> titles;
        hr = collect_matching(false, matched, titles);
        LONG matched_cnt = 0;
        if (SUCCEEDED(hr) && matched) {
            (void)matched->get_Count(&matched_cnt);
        }
        if (matched_cnt < static_cast<LONG>(target_ids.size()) && !is_cancelled()) {
            ComPtr<IUpdateCollection> online_matched;
            std::vector<std::wstring> online_titles;
            if (SUCCEEDED(collect_matching(true, online_matched, online_titles)) && online_matched) {
                LONG ocnt = 0;
                (void)online_matched->get_Count(&ocnt);
                if (ocnt > matched_cnt) {
                    matched = online_matched;
                    titles = std::move(online_titles);
                    matched_cnt = ocnt;
                }
            }
        }

        if (is_cancelled()) {
            report(4, 0, 0, static_cast<int32_t>(matched_cnt), false, 0, 0, L"", L"Cancelled");
            if (out_res) out_res->user_cancelled = true;
            return kExitCancelled;
        }
        if (!matched || matched_cnt == 0) {
            const std::wstring msg = L"No matching pending updates found";
            report(4, 0, 0, 0, false, 0, 0, L"", msg);
            if (out_res) out_res->message = msg;
            return kExitError;
        }

        const int32_t total = static_cast<int32_t>(matched_cnt);

        // 1. Download updates that are not yet downloaded
        ComPtr<IUpdateCollection> to_download;
        std::vector<std::wstring> dl_titles;
        if (SUCCEEDED(::CoCreateInstance(
                kClsidUpdateCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&to_download))) &&
            to_download) {
            for (LONG i = 0; i < matched_cnt; ++i) {
                ComPtr<IUpdate> u;
                if (SUCCEEDED(matched->get_Item(i, &u)) && u) {
                    VARIANT_BOOL dl = VARIANT_FALSE;
                    (void)u->get_IsDownloaded(&dl);
                    if (dl == VARIANT_FALSE) {
                        LONG idx = 0;
                        if (SUCCEEDED(to_download->Add(u.Get(), &idx))) {
                            dl_titles.push_back(
                                (static_cast<size_t>(i) < titles.size()) ? titles[i] : L"");
                        }
                    }
                }
            }
        }

        LONG dl_cnt = 0;
        if (to_download) {
            (void)to_download->get_Count(&dl_cnt);
        }

        if (dl_cnt > 0) {
            ComPtr<IUpdateDownloader> downloader;
            hr = session->CreateUpdateDownloader(&downloader);
            if (FAILED(hr) || !downloader) {
                const std::wstring msg = std::format(L"CreateUpdateDownloader failed: 0x{:08X}", static_cast<uint32_t>(hr));
                report(4, 0, 0, total, false, 0, 0, L"", msg);
                if (out_res) out_res->message = msg;
                return kExitError;
            }
            (void)downloader->put_Updates(to_download.Get());
            report(1, 0, 1, total, false, 0, 0, dl_titles.empty() ? L"" : dl_titles[0], L"");

            HANDLE done_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ComPtr<WuaDownloadProgressCallback> prog_cb;
            prog_cb.Attach(new WuaDownloadProgressCallback([&](int32_t pct, int32_t idx) {
                const std::wstring t =
                    (idx >= 0 && static_cast<size_t>(idx) < dl_titles.size()) ? dl_titles[idx] : L"";
                report(1, pct, idx + 1, static_cast<int32_t>(dl_cnt), false, 0, 0, t, L"");
            }));
            ComPtr<WuaDownloadCompletedCallback> comp_cb;
            comp_cb.Attach(new WuaDownloadCompletedCallback(done_ev));

            VARIANT empty_state{};
            ::VariantInit(&empty_state);
            ComPtr<IDownloadJob> dl_job;
            hr = downloader->BeginDownload(prog_cb.Get(), comp_cb.Get(), empty_state, &dl_job);
            if (FAILED(hr) || !dl_job) {
                if (done_ev) ::CloseHandle(done_ev);
                const std::wstring msg = std::format(L"BeginDownload failed: 0x{:08X}", static_cast<uint32_t>(hr));
                report(4, 0, 0, total, false, 0, 0, L"", msg);
                if (out_res) out_res->message = msg;
                return kExitError;
            }

            bool aborted = false;
            while (::WaitForSingleObject(done_ev, 150) == WAIT_TIMEOUT) {
                if (!aborted && is_cancelled()) {
                    aborted = true;
                    (void)dl_job->RequestAbort();
                }
            }
            ::CloseHandle(done_ev);

            ComPtr<IDownloadResult> dl_res;
            hr = downloader->EndDownload(dl_job.Get(), &dl_res);
            if (aborted) {
                report(4, 0, 0, total, false, 0, 0, L"", L"Cancelled");
                if (out_res) out_res->user_cancelled = true;
                return kExitCancelled;
            }
            OperationResultCode orc = orcFailed;
            if (SUCCEEDED(hr) && dl_res) {
                (void)dl_res->get_ResultCode(&orc);
            }
            if (FAILED(hr) || (orc != orcSucceeded && orc != orcSucceededWithErrors)) {
                LONG dl_hres = hr;
                if (dl_res) (void)dl_res->get_HResult(&dl_hres);
                const std::wstring msg = std::format(L"Download failed (0x{:08X})", static_cast<uint32_t>(dl_hres));
                report(4, 0, 0, total, false, 0, total, L"", msg);
                if (out_res) out_res->message = msg;
                return kExitError;
            }
        }

        // 2. Collect downloaded updates and install (NEVER auto-reboots)
        ComPtr<IUpdateCollection> to_install;
        std::vector<std::wstring> inst_titles;
        if (SUCCEEDED(::CoCreateInstance(
                kClsidUpdateCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&to_install))) &&
            to_install) {
            for (LONG i = 0; i < matched_cnt; ++i) {
                ComPtr<IUpdate> u;
                if (SUCCEEDED(matched->get_Item(i, &u)) && u) {
                    VARIANT_BOOL dl = VARIANT_FALSE;
                    (void)u->get_IsDownloaded(&dl);
                    if (dl != VARIANT_FALSE) {
                        LONG idx = 0;
                        if (SUCCEEDED(to_install->Add(u.Get(), &idx))) {
                            inst_titles.push_back(
                                (static_cast<size_t>(i) < titles.size()) ? titles[i] : L"");
                        }
                    }
                }
            }
        }

        LONG inst_cnt = 0;
        if (to_install) {
            (void)to_install->get_Count(&inst_cnt);
        }
        if (inst_cnt == 0) {
            const std::wstring msg = L"Updates failed to download";
            report(4, 0, 0, total, false, 0, total, L"", msg);
            if (out_res) out_res->message = msg;
            return kExitError;
        }

        ComPtr<IUpdateInstaller> installer;
        hr = session->CreateUpdateInstaller(&installer);
        if (FAILED(hr) || !installer) {
            const std::wstring msg = std::format(L"CreateUpdateInstaller failed: 0x{:08X}", static_cast<uint32_t>(hr));
            report(4, 0, 0, total, false, 0, total, L"", msg);
            if (out_res) out_res->message = msg;
            return kExitError;
        }
        (void)installer->put_Updates(to_install.Get());
        (void)installer->put_AllowSourcePrompts(VARIANT_FALSE);

        report(2, 0, 1, static_cast<int32_t>(inst_cnt), false, 0, 0, inst_titles.empty() ? L"" : inst_titles[0], L"");

        HANDLE inst_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ComPtr<WuaInstallProgressCallback> inst_prog;
        inst_prog.Attach(new WuaInstallProgressCallback([&](int32_t pct, int32_t idx) {
            const std::wstring t =
                (idx >= 0 && static_cast<size_t>(idx) < inst_titles.size()) ? inst_titles[idx] : L"";
            report(2, pct, idx + 1, static_cast<int32_t>(inst_cnt), false, 0, 0, t, L"");
        }));
        ComPtr<WuaInstallCompletedCallback> inst_comp;
        inst_comp.Attach(new WuaInstallCompletedCallback(inst_ev));

        VARIANT empty_state{};
        ::VariantInit(&empty_state);
        ComPtr<IInstallationJob> inst_job;
        hr = installer->BeginInstall(inst_prog.Get(), inst_comp.Get(), empty_state, &inst_job);
        if (FAILED(hr) || !inst_job) {
            if (inst_ev) ::CloseHandle(inst_ev);
            const std::wstring msg = std::format(L"BeginInstall failed: 0x{:08X}", static_cast<uint32_t>(hr));
            report(4, 0, 0, total, false, 0, total, L"", msg);
            if (out_res) out_res->message = msg;
            return kExitError;
        }

        bool aborted = false;
        while (::WaitForSingleObject(inst_ev, 150) == WAIT_TIMEOUT) {
            if (!aborted && is_cancelled()) {
                aborted = true;
                (void)inst_job->RequestAbort();
            }
        }
        ::CloseHandle(inst_ev);

        ComPtr<IInstallationResult> inst_res;
        hr = installer->EndInstall(inst_job.Get(), &inst_res);
        if (aborted) {
            report(4, 0, 0, total, false, 0, 0, L"", L"Cancelled");
            if (out_res) out_res->user_cancelled = true;
            return kExitCancelled;
        }

        const int32_t dl_fail_cnt = static_cast<int32_t>((std::max<LONG>)(0, matched_cnt - inst_cnt));
        int32_t ok_cnt = 0;
        int32_t fail_cnt = dl_fail_cnt;
        bool reboot_req = false;
        LONG overall_hres = hr;
        if (SUCCEEDED(hr) && inst_res) {
            (void)inst_res->get_HResult(&overall_hres);
            VARIANT_BOOL rr = VARIANT_FALSE;
            if (SUCCEEDED(inst_res->get_RebootRequired(&rr)) && rr != VARIANT_FALSE) {
                reboot_req = true;
            }
            for (LONG i = 0; i < inst_cnt; ++i) {
                ComPtr<IUpdateInstallationResult> ur;
                if (SUCCEEDED(inst_res->GetUpdateResult(i, &ur)) && ur) {
                    OperationResultCode urc = orcFailed;
                    (void)ur->get_ResultCode(&urc);
                    LONG uhr = 0;
                    (void)ur->get_HResult(&uhr);
                    VARIANT_BOOL urr = VARIANT_FALSE;
                    if (SUCCEEDED(ur->get_RebootRequired(&urr)) && urr != VARIANT_FALSE) {
                        reboot_req = true;
                    }
                    const bool staged_pending_reboot =
                        (urc == orcInProgress) &&
                        (IsPendingRebootWuHResult(static_cast<int32_t>(uhr)) || urr != VARIANT_FALSE);
                    if (staged_pending_reboot) {
                        reboot_req = true;
                        ++ok_cnt;
                    } else if (urc == orcSucceeded || urc == orcSucceededWithErrors) {
                        ++ok_cnt;
                    } else {
                        ++fail_cnt;
                    }
                } else {
                    ++fail_cnt;
                }
            }
        } else {
            fail_cnt = dl_fail_cnt + static_cast<int32_t>(inst_cnt);
        }
        if (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None) {
            reboot_req = true;
        }

        const bool any_ok = (ok_cnt > 0);
        const std::wstring msg = any_ok
            ? L""
            : std::format(L"Install failed (0x{:08X})", static_cast<uint32_t>(overall_hres));
        report(any_ok ? 3 : 4, 100, static_cast<int32_t>(inst_cnt), static_cast<int32_t>(inst_cnt),
               reboot_req, ok_cnt, fail_cnt, L"", msg);

        if (out_res) {
            out_res->ok = any_ok;
            out_res->reboot_required = reboot_req;
            out_res->installed_count = ok_cnt;
            out_res->failed_count = fail_cnt;
            out_res->message = msg;
        }
        if (!any_ok) {
            return kExitError;
        }
        return reboot_req ? kExitRebootRequired : kExitOk;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] bool RunHiddenProcessWaitExit(
    const std::wstring& exe_path,
    const std::wstring& args,
    DWORD timeout_ms,
    DWORD& out_exit_code) noexcept {
    out_exit_code = 1;
    std::wstring cmd = QuoteWin32Arg(exe_path) + L" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(
            exe_path.c_str(), cmd.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wait_r = ::WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_r == WAIT_OBJECT_0) {
        (void)::GetExitCodeProcess(pi.hProcess, &out_exit_code);
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return (wait_r == WAIT_OBJECT_0);
}

[[nodiscard]] std::filesystem::path GetCbsLogPath() {
    wchar_t win_dir[MAX_PATH]{};
    const UINT wlen = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
    const std::filesystem::path base =
        (wlen > 0 && wlen < std::size(win_dir))
            ? std::filesystem::path(std::wstring_view(win_dir, wlen))
            : std::filesystem::path(L"C:\\Windows");
    return base / L"Logs" / L"CBS" / L"CBS.log";
}

[[nodiscard]] uint64_t GetFileSizeOrZero(const std::filesystem::path& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return 0;
    }
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
}

// Inspects newly appended CBS.log tail after a 0x800F0825 (CBS_E_CANNOT_REMOVE) failure
// to extract blocking optional capability names (e.g. "App.WirelessDisplay.Connect").
[[nodiscard]] std::wstring ExtractBlockingCapabilitiesFromCbsLog(uint64_t start_offset) noexcept {
    try {
        const std::filesystem::path cbs_path = GetCbsLogPath();
        HANDLE h = ::CreateFileW(
            cbs_path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return {};
        }

        LARGE_INTEGER sz{};
        std::string chunk;
        if (::GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
            constexpr uint64_t kMaxScanBytes = 256ULL * 1024ULL;
            constexpr uint64_t kRotatedTailBytes = 128ULL * 1024ULL;
            const uint64_t file_size = static_cast<uint64_t>(sz.QuadPart);
            uint64_t read_from = 0;
            if (start_offset <= file_size) {
                const uint64_t delta = file_size - start_offset;
                read_from = (delta > kMaxScanBytes) ? (file_size - kMaxScanBytes) : start_offset;
            } else {
                read_from = (file_size > kRotatedTailBytes) ? (file_size - kRotatedTailBytes) : 0;
            }
            const uint64_t to_read = file_size - read_from;
            LARGE_INTEGER pos{};
            pos.QuadPart = static_cast<LONGLONG>(read_from);
            if (to_read > 0 && ::SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
                chunk.resize(static_cast<size_t>(to_read));
                DWORD total = 0;
                while (total < chunk.size()) {
                    DWORD n = 0;
                    if (!::ReadFile(
                            h,
                            chunk.data() + total,
                            static_cast<DWORD>(chunk.size() - total),
                            &n,
                            nullptr) ||
                        n == 0) {
                        break;
                    }
                    total += n;
                }
                chunk.resize(total);
            }
        }
        ::CloseHandle(h);

        if (chunk.empty()) {
            return {};
        }

        std::vector<std::string> caps;
        std::istringstream iss(chunk);
        std::string line;
        constexpr std::string_view kCapPrefix = "Capability:";
        constexpr std::string_view kMustSuffix = "must be uninstalled first";
        while (std::getline(iss, line)) {
            const size_t p1 = line.find(kCapPrefix);
            if (p1 == std::string::npos) {
                continue;
            }
            const size_t p2 = line.find(kMustSuffix, p1 + kCapPrefix.size());
            if (p2 == std::string::npos) {
                continue;
            }
            std::string_view sv(line.data() + p1 + kCapPrefix.size(), p2 - (p1 + kCapPrefix.size()));
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
            while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
            const size_t tilde = sv.find("~~~");
            if (tilde != std::string_view::npos) {
                sv = sv.substr(0, tilde);
            }
            if (sv.empty()) {
                continue;
            }
            const std::string cap_str(sv);
            if (std::find(caps.begin(), caps.end(), cap_str) == caps.end()) {
                caps.push_back(cap_str);
                if (caps.size() >= 6) {
                    break;
                }
            }
        }

        if (caps.empty()) {
            return {};
        }
        std::string joined;
        for (size_t i = 0; i < caps.size(); ++i) {
            if (i > 0) joined += ", ";
            joined += caps[i];
        }
        return Utf8ToWide(joined);
    } catch (...) {
        return {};
    }
}

struct ParsedUninstallResultFile {
    bool valid = false;
    uint32_t error_code = 0;
    std::wstring blocking_caps;
};

void WriteUninstallResultFile(
    const std::filesystem::path& path,
    uint32_t error_code,
    const std::wstring& blocking_caps) noexcept {
    if (path.empty()) {
        return;
    }
    try {
        std::ostringstream oss;
        oss << "error_code=" << error_code << "\n"
            << "blocking_caps=" << WideToUtf8(blocking_caps) << "\n";
        AtomicWriteUtf8File(path, oss.str());
    } catch (...) {
    }
}

[[nodiscard]] ParsedUninstallResultFile ReadUninstallResultFile(const std::filesystem::path& path) noexcept {
    ParsedUninstallResultFile out{};
    std::string raw;
    if (!ReadUtf8FileShared(path, raw)) {
        return out;
    }
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string_view k(line.data(), eq);
        const std::string_view v(line.data() + eq + 1, line.size() - eq - 1);
        if (k == "error_code") {
            uint32_t code = 0;
            if (std::from_chars(v.data(), v.data() + v.size(), code).ec == std::errc{}) {
                out.error_code = code;
                out.valid = true;
            }
        } else if (k == "blocking_caps") {
            out.blocking_caps = Utf8ToWide(v);
        }
    }
    return out;
}

[[nodiscard]] int ExecuteUninstallDirect(
    const std::wstring& /*kb_digits*/,
    const std::wstring& package_identity,
    const std::filesystem::path& result_file = {},
    WindowsUpdateOpResult* out_res = nullptr) noexcept {
    try {
        if (package_identity.empty()) {
            WriteUninstallResultFile(result_file, ERROR_INVALID_PARAMETER, L"");
            if (out_res) {
                out_res->exit_code = static_cast<int32_t>(ERROR_INVALID_PARAMETER);
            }
            return kExitError;
        }

        // Windows 10/11 deprecated `/quiet` for `wusa.exe /uninstall` (returns ERROR_INVALID_PARAMETER=87).
        // Invoke DISM directly with the exact CBS package identity (silent, never auto-restarts).
        const uint64_t cbs_offset_before = GetFileSizeOrZero(GetCbsLogPath());
        const std::wstring dism = GetSystem32ExePath(L"dism.exe");
        const std::wstring args =
            L"/Online /Remove-Package /PackageName:" + QuoteWin32Arg(package_identity) +
            L" /Quiet /NoRestart";
        DWORD ec = ERROR_GEN_FAILURE;
        if (!RunHiddenProcessWaitExit(dism, args, 15 * 60 * 1000, ec)) {
            WriteUninstallResultFile(result_file, ERROR_TIMEOUT, L"");
            if (out_res) {
                out_res->exit_code = static_cast<int32_t>(ERROR_TIMEOUT);
            }
            return kExitError;
        }

        if (ec == 0) {
            const bool reboot = (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None);
            if (out_res) {
                out_res->ok = true;
                out_res->reboot_required = reboot;
                out_res->exit_code = 0;
            }
            return reboot ? kExitRebootRequired : kExitOk;
        }
        if (ec == ERROR_SUCCESS_REBOOT_REQUIRED) {
            if (out_res) {
                out_res->ok = true;
                out_res->reboot_required = true;
                out_res->exit_code = static_cast<int32_t>(ERROR_SUCCESS_REBOOT_REQUIRED);
            }
            return kExitRebootRequired;
        }

        constexpr DWORD kCbsECannotRemove = 0x800F0825u;
        std::wstring blocking_caps;
        if (ec == kCbsECannotRemove) {
            blocking_caps = ExtractBlockingCapabilitiesFromCbsLog(cbs_offset_before);
        }
        WriteUninstallResultFile(result_file, ec, blocking_caps);
        if (out_res) {
            out_res->ok = false;
            out_res->exit_code = static_cast<int32_t>(ec);
            out_res->message = blocking_caps;
        }
        return kExitError;
    } catch (...) {
        return kExitError;
    }
}

} // namespace

// ============================================================================
// Public API Implementations
// ============================================================================

PendingUpdateRebootState QueryPendingUpdateRebootStateFast() noexcept {
    if (RegKeyExists(HKEY_LOCAL_MACHINE, kRegAuRebootRequired) ||
        RegKeyExists(HKEY_LOCAL_MACHINE, kRegCbsRebootPending) ||
        RegKeyExists(HKEY_LOCAL_MACHINE, kRegCbsPackagesPending)) {
        return PendingUpdateRebootState::RebootRequired;
    }

    // Check Orchestrator\InstallAtShutdown default value (REG_DWORD or REG_SZ != 0)
    DWORD dw = 0;
    if (RegReadDword(HKEY_LOCAL_MACHINE, kRegInstallAtShutdown, nullptr, dw) && dw != 0) {
        return PendingUpdateRebootState::InstallAtShutdownOnly;
    }
    std::wstring sz;
    if (RegReadString(HKEY_LOCAL_MACHINE, kRegInstallAtShutdown, nullptr, sz)) {
        const std::wstring trimmed = TrimWide(sz);
        if (!trimmed.empty() && trimmed != L"0") {
            return PendingUpdateRebootState::InstallAtShutdownOnly;
        }
    }
    return PendingUpdateRebootState::None;
}

WindowsUpdatePolicySnapshot QueryWindowsUpdatePolicySnapshot() noexcept {
    WindowsUpdatePolicySnapshot snap{};
    try {
        (void)RegReadString(HKEY_LOCAL_MACHINE, kRegCurrentVersion, L"DisplayVersion", snap.os_display_version);
        if (snap.os_display_version.empty()) {
            (void)RegReadString(HKEY_LOCAL_MACHINE, kRegCurrentVersion, L"ReleaseId", snap.os_display_version);
        }
        std::wstring build_num;
        (void)RegReadString(HKEY_LOCAL_MACHINE, kRegCurrentVersion, L"CurrentBuildNumber", build_num);
        DWORD ubr = 0;
        if (!build_num.empty()) {
            if (RegReadDword(HKEY_LOCAL_MACHINE, kRegCurrentVersion, L"UBR", ubr)) {
                snap.os_build = std::format(L"{}.{}", build_num, ubr);
            } else {
                snap.os_build = std::move(build_num);
            }
        }
        (void)RegReadString(HKEY_LOCAL_MACHINE, kRegCurrentVersion, L"EditionID", snap.edition_id);
        snap.is_pro_or_higher = IsEditionProOrHigher(snap.edition_id);

        snap.pending_reboot = QueryPendingUpdateRebootStateFast();

        // Pause state: inspect UX\Settings expiry timestamps against current UTC time
        const uint64_t now_ft = GetNowUtcFileTime();
        uint64_t max_exp_ft = 0;
        std::wstring best_iso;
        static constexpr std::array<const wchar_t*, 3> kExpiryKeys = {
            L"PauseUpdatesExpiryTime",
            L"PauseQualityUpdatesEndTime",
            L"PauseFeatureUpdatesEndTime",
        };
        for (const wchar_t* k : kExpiryKeys) {
            std::wstring val;
            uint64_t ft = 0;
            if (RegReadString(HKEY_LOCAL_MACHINE, kRegUxSettings, k, val) &&
                ParseIso8601UtcToFileTime(val, ft) &&
                ft > max_exp_ft) {
                max_exp_ft = ft;
                best_iso = std::move(val);
            }
        }
        if (max_exp_ft > now_ft) {
            snap.is_paused = true;
            snap.pause_expiry_iso = std::move(best_iso);
            snap.pause_expiry_local = FormatFileTimeUtcToLocalYmd(max_exp_ft);
            snap.pause_remaining_days = static_cast<int32_t>(
                (max_exp_ft - now_ft + kTicksPerDay - 1) / kTicksPerDay);
        }

        // UX Settings (all editions)
        DWORD dw = 0;
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"IsContinuousInnovationOptedIn", dw)) {
            snap.continuous_innovation_opted_in = (dw != 0);
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"ActiveHoursStart", dw) && dw <= 23) {
            snap.active_hours_start = static_cast<int32_t>(dw);
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"ActiveHoursEnd", dw) && dw <= 23) {
            snap.active_hours_end = static_cast<int32_t>(dw);
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"SmartActiveHoursState", dw)) {
            snap.smart_active_hours = (dw != 0);
        } else {
            snap.smart_active_hours = false;
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegUxSettings, L"RestartNotificationsAllowed2", dw)) {
            snap.restart_notifications_allowed = (dw != 0);
        }

        // Pro / Enterprise native policies
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegWuPoliciesAu, L"AUOptions", dw)) {
            if (dw == 2 || dw == 3) {
                snap.au_options = static_cast<int32_t>(dw);
            }
        }
        DWORD defer_on = 0;
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"DeferQualityUpdates", defer_on) &&
            defer_on != 0 &&
            RegReadDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"DeferQualityUpdatesPeriodInDays", dw)) {
            snap.defer_quality_days = static_cast<int32_t>(std::clamp<DWORD>(dw, 0u, 30u));
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersion", dw) && dw != 0) {
            snap.target_release_locked = true;
            (void)RegReadString(
                HKEY_LOCAL_MACHINE, kRegWuPolicies, L"TargetReleaseVersionInfo", snap.target_release_version);
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegWuPolicies, L"ExcludeWUDriversInQualityUpdate", dw)) {
            snap.exclude_drivers = (dw != 0);
        }
        if (RegReadDword(HKEY_LOCAL_MACHINE, kRegDoPolicies, L"DODownloadMode", dw)) {
            snap.p2p_delivery_disabled = (dw == 0);
        } else if (RegReadDword(HKEY_LOCAL_MACHINE, kRegDoSettings, L"DODownloadMode", dw)) {
            snap.p2p_delivery_disabled = (dw == 0);
        }
    } catch (...) {
    }
    return snap;
}

WindowsUpdateCatalogSnapshot QueryWindowsUpdateCatalogSnapshot(
    bool online,
    const std::atomic<bool>* cancel_flag) noexcept {
    WindowsUpdateCatalogSnapshot snap{};
    snap.was_online_scan = online;
    try {
        ScopedComInit com(COINIT_MULTITHREADED);

        // 1. WUA SystemInformation -> RebootRequired
        {
            ComPtr<ISystemInformation> sys_info;
            if (SUCCEEDED(::CoCreateInstance(
                    kClsidSystemInformation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sys_info))) &&
                sys_info) {
                VARIANT_BOOL rr = VARIANT_FALSE;
                if (SUCCEEDED(sys_info->get_RebootRequired(&rr))) {
                    snap.wua_reboot_required = (rr != VARIANT_FALSE);
                }
            }
        }

        // 2. WUA AutomaticUpdates2 + Event Log (Event ID 26) -> Last search & install timestamps
        uint64_t last_search_ft = QueryLatestWuOnlineScanUtcFileTime();
        {
            ComPtr<IAutomaticUpdates2> au;
            if (SUCCEEDED(::CoCreateInstance(
                    kClsidAutomaticUpdates, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&au))) &&
                au) {
                ComPtr<IAutomaticUpdatesResults> results;
                if (SUCCEEDED(au->get_Results(&results)) && results) {
                    VARIANT v{};
                    ::VariantInit(&v);
                    if (SUCCEEDED(results->get_LastSearchSuccessDate(&v))) {
                        if (v.vt == VT_DATE) {
                            const uint64_t au_ft = OleDateUtcToFileTimeU64(v.date);
                            if (au_ft > last_search_ft) {
                                last_search_ft = au_ft;
                            }
                        }
                        ::VariantClear(&v);
                    }
                    if (SUCCEEDED(results->get_LastInstallationSuccessDate(&v))) {
                        if (v.vt == VT_DATE) {
                            snap.last_install_local = FormatOleDateUtcToLocalYmdHm(v.date);
                        }
                        ::VariantClear(&v);
                    }
                }
            }
        }
        if (last_search_ft != 0) {
            snap.last_search_local = FormatFileTimeUtcToLocalYmdHm(U64ToFileTime(last_search_ft));
        }

        // 3. WUA Session & UpdateSearcher
        ComPtr<IUpdateSession> session;
        HRESULT hr = ::CoCreateInstance(
            kClsidUpdateSession, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&session));
        if (FAILED(hr) || !session) {
            snap.hresult = static_cast<int32_t>(hr);
            snap.error_message = std::format(L"UpdateSession unavailable (0x{:08X})", static_cast<uint32_t>(hr));
            return snap;
        }

        ComPtr<IUpdateSearcher> searcher;
        hr = session->CreateUpdateSearcher(&searcher);
        if (FAILED(hr) || !searcher) {
            snap.hresult = static_cast<int32_t>(hr);
            snap.error_message = std::format(L"CreateUpdateSearcher failed (0x{:08X})", static_cast<uint32_t>(hr));
            return snap;
        }

        // 3a. Recent update history (fast local read, deduplicate excessive Defender spam)
        // Also track latest per-(UpdateID, Revision) outcome so stale offline WUA driver caches
        // do not keep re-listing updates that have already succeeded installation, and updates
        // already staged for post-reboot commit (orcInProgress + 0x80242014) are separated from
        // installable pending_updates while the system is awaiting restart.
        const bool system_reboot_pending =
            snap.wua_reboot_required ||
            (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None);
        struct HistoryIdKey {
            std::wstring update_id;
            int32_t revision = 0;
        };
        std::vector<HistoryIdKey> seen_hist_ids;
        std::vector<HistoryIdKey> installed_hist_ids;
        std::vector<HistoryIdKey> pending_reboot_hist_ids;
        auto has_hist_key = [](const std::vector<HistoryIdKey>& vec,
                               const std::wstring& uid,
                               int32_t rev) -> bool {
            return std::any_of(vec.begin(), vec.end(), [&](const HistoryIdKey& k) {
                return k.revision == rev && EqualsIgnoreCaseW(k.update_id, uid);
            });
        };
        {
            LONG total_hist = 0;
            if (SUCCEEDED(searcher->GetTotalHistoryCount(&total_hist)) && total_hist > 0) {
                const LONG fetch_cnt = (std::min<LONG>)(total_hist, 40);
                ComPtr<IUpdateHistoryEntryCollection> hist;
                if (SUCCEEDED(searcher->QueryHistory(0, fetch_cnt, &hist)) && hist) {
                    LONG count = 0;
                    (void)hist->get_Count(&count);
                    int defender_kept = 0;
                    for (LONG i = 0; i < count; ++i) {
                        ComPtr<IUpdateHistoryEntry> entry;
                        if (FAILED(hist->get_Item(i, &entry)) || !entry) {
                            continue;
                        }
                        UpdateOperation op = uoInstallation;
                        (void)entry->get_Operation(&op);
                        OperationResultCode rc = orcNotStarted;
                        (void)entry->get_ResultCode(&rc);
                        LONG hres = 0;
                        (void)entry->get_HResult(&hres);

                        ComPtr<IUpdateIdentity> hident;
                        if (SUCCEEDED(entry->get_UpdateIdentity(&hident)) && hident) {
                            ScopedBstr hid_b;
                            LONG hrev = 0;
                            (void)hident->get_RevisionNumber(&hrev);
                            if (SUCCEEDED(hident->get_UpdateID(hid_b.Put()))) {
                                std::wstring huid = hid_b.ToWString();
                                if (!huid.empty() && !has_hist_key(seen_hist_ids, huid, static_cast<int32_t>(hrev))) {
                                    seen_hist_ids.push_back(HistoryIdKey{huid, static_cast<int32_t>(hrev)});
                                    if (op == uoInstallation &&
                                        (rc == orcSucceeded || rc == orcSucceededWithErrors)) {
                                        installed_hist_ids.push_back(
                                            HistoryIdKey{std::move(huid), static_cast<int32_t>(hrev)});
                                    } else if (op == uoInstallation &&
                                               rc == orcInProgress &&
                                               system_reboot_pending &&
                                               (IsPendingRebootWuHResult(static_cast<int32_t>(hres)) || hres == S_OK)) {
                                        pending_reboot_hist_ids.push_back(
                                            HistoryIdKey{std::move(huid), static_cast<int32_t>(hrev)});
                                    }
                                }
                            }
                        }

                        if (snap.recent_history.size() >= 12) {
                            continue;
                        }

                        ScopedBstr title_b;
                        (void)entry->get_Title(title_b.Put());
                        std::wstring title = title_b.ToWString();
                        if (title.empty()) {
                            continue;
                        }
                        const bool is_def = ContainsIgnoreCaseW(title, L"Microsoft Defender") ||
                                            ContainsIgnoreCaseW(title, L"Security Intelligence");
                        if (is_def) {
                            if (defender_kept >= 2) {
                                continue;
                            }
                            ++defender_kept;
                        }

                        WindowsUpdateHistoryEntry he{};
                        he.title = std::move(title);
                        DATE dt = 0.0;
                        if (SUCCEEDED(entry->get_Date(&dt))) {
                            he.date_local = FormatOleDateUtcToLocalYmdHm(dt);
                        }
                        he.operation = (op == uoUninstallation) ? 2u : 1u;
                        he.result_code = static_cast<uint8_t>(rc);
                        he.hresult = static_cast<int32_t>(hres);
                        snap.recent_history.push_back(std::move(he));
                    }
                }
            }
        }

        // 3b. Search pending (visible) updates with cancellable BeginSearch
        (void)searcher->put_Online(online ? VARIANT_TRUE : VARIANT_FALSE);
        HANDLE done_ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ComPtr<WuaSearchCompletedCallback> cb;
        cb.Attach(new WuaSearchCompletedCallback(done_ev));

        ScopedBstr criteria(L"IsInstalled=0 and IsHidden=0");
        VARIANT empty_state{};
        ::VariantInit(&empty_state);
        ComPtr<ISearchJob> job;
        hr = searcher->BeginSearch(criteria.Get(), cb.Get(), empty_state, &job);
        if (FAILED(hr) || !job) {
            if (done_ev) ::CloseHandle(done_ev);
            snap.hresult = static_cast<int32_t>(hr);
            snap.error_message = std::format(L"BeginSearch failed (0x{:08X})", static_cast<uint32_t>(hr));
            return snap;
        }

        bool aborted = false;
        while (::WaitForSingleObject(done_ev, 120) == WAIT_TIMEOUT) {
            if (!aborted && cancel_flag != nullptr && cancel_flag->load(std::memory_order_acquire)) {
                aborted = true;
                (void)job->RequestAbort();
            }
        }
        ::CloseHandle(done_ev);

        ComPtr<ISearchResult> sr;
        hr = searcher->EndSearch(job.Get(), &sr);
        if (aborted) {
            snap.cancelled = true;
            return snap;
        }
        if (FAILED(hr) || !sr) {
            snap.hresult = static_cast<int32_t>(hr);
            snap.error_message = std::format(L"Search failed (0x{:08X})", static_cast<uint32_t>(hr));
            return snap;
        }

        ComPtr<IUpdateCollection> updates;
        if (SUCCEEDED(sr->get_Updates(&updates)) && updates) {
            LONG cnt = 0;
            (void)updates->get_Count(&cnt);
            for (LONG i = 0; i < cnt; ++i) {
                ComPtr<IUpdate> upd;
                if (SUCCEEDED(updates->get_Item(i, &upd)) && upd) {
                    WindowsUpdateItem item = ExtractUpdateItem(upd.Get());
                    if (has_hist_key(pending_reboot_hist_ids, item.update_id, item.revision_number)) {
                        snap.pending_reboot_updates.push_back(std::move(item));
                        continue;
                    }
                    if (!online &&
                        has_hist_key(installed_hist_ids, item.update_id, item.revision_number)) {
                        continue;
                    }
                    snap.pending_updates.push_back(std::move(item));
                }
            }
        }

        // Sort pending updates: Feature/SecurityQuality first, then Drivers, Defender, Other
        std::stable_sort(
            snap.pending_updates.begin(),
            snap.pending_updates.end(),
            [](const WindowsUpdateItem& a, const WindowsUpdateItem& b) {
                return static_cast<uint8_t>(a.category) < static_cast<uint8_t>(b.category);
            });

        // 3c. Fast offline query for hidden updates so user can unhide them anytime
        if (cancel_flag == nullptr || !cancel_flag->load(std::memory_order_acquire)) {
            (void)searcher->put_Online(VARIANT_FALSE);
            ScopedBstr hidden_crit(L"IsInstalled=0 and IsHidden=1");
            ComPtr<ISearchResult> hsr;
            if (SUCCEEDED(searcher->Search(hidden_crit.Get(), &hsr)) && hsr) {
                ComPtr<IUpdateCollection> hcol;
                if (SUCCEEDED(hsr->get_Updates(&hcol)) && hcol) {
                    LONG hcnt = 0;
                    (void)hcol->get_Count(&hcnt);
                    for (LONG i = 0; i < hcnt; ++i) {
                        ComPtr<IUpdate> upd;
                        if (SUCCEEDED(hcol->get_Item(i, &upd)) && upd) {
                            WindowsUpdateItem item = ExtractUpdateItem(upd.Get());
                            item.is_hidden = true;
                            snap.hidden_updates.push_back(std::move(item));
                        }
                    }
                }
            }
        }

        // Refresh last-checked timestamp after an online scan completes
        // (IAutomaticUpdatesResults::LastSearchSuccessDate is not updated by manual BeginSearch).
        if (online) {
            const uint64_t ev_ft = QueryLatestWuOnlineScanUtcFileTime();
            const uint64_t now_ft = GetNowUtcFileTime();
            last_search_ft = (std::max)(last_search_ft, (std::max)(ev_ft, now_ft));
            if (last_search_ft != 0) {
                snap.last_search_local = FormatFileTimeUtcToLocalYmdHm(U64ToFileTime(last_search_ft));
            }
        }

        snap.query_succeeded = true;
        return snap;
    } catch (...) {
        return snap;
    }
}

std::vector<UninstallableKbItem> QueryUninstallableUpdates() noexcept {
    std::vector<UninstallableKbItem> out;
    try {
        HKEY hroot = nullptr;
        if (::RegOpenKeyExW(
                HKEY_LOCAL_MACHINE, kRegCbsPackages, 0,
                KEY_ENUMERATE_SUB_KEYS | KEY_READ | KEY_WOW64_64KEY, &hroot) != ERROR_SUCCESS) {
            return out;
        }

        wchar_t win_dir[MAX_PATH]{};
        const UINT wlen = ::GetWindowsDirectoryW(win_dir, static_cast<UINT>(std::size(win_dir)));
        const std::filesystem::path servicing_dir =
            (wlen > 0 && wlen < std::size(win_dir))
                ? (std::filesystem::path(std::wstring_view(win_dir, wlen)) / L"servicing" / L"Packages")
                : std::filesystem::path(L"C:\\Windows\\servicing\\Packages");

        wchar_t subname[512]{};
        for (DWORD idx = 0;; ++idx) {
            DWORD sublen = static_cast<DWORD>(std::size(subname));
            const LSTATUS st = ::RegEnumKeyExW(
                hroot, idx, subname, &sublen, nullptr, nullptr, nullptr, nullptr);
            if (st == ERROR_NO_MORE_ITEMS) {
                break;
            }
            if (st != ERROR_SUCCESS) {
                continue;
            }

            const std::wstring_view pkg_sv(subname, sublen);
            if (!StartsWithIgnoreCaseW(pkg_sv, L"Package_for_")) {
                continue;
            }
            // Servicing Stack Updates (SSU) are always permanent and cannot be uninstalled
            if (StartsWithIgnoreCaseW(pkg_sv, L"Package_for_ServicingStack")) {
                continue;
            }

            HKEY hpkg = nullptr;
            if (::RegOpenKeyExW(hroot, subname, 0, KEY_READ | KEY_WOW64_64KEY, &hpkg) != ERROR_SUCCESS) {
                continue;
            }

            auto read_dw = [&](const wchar_t* name, DWORD& val) noexcept -> bool {
                DWORD type = 0, cb = sizeof(val);
                return ::RegQueryValueExW(
                           hpkg, name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb) == ERROR_SUCCESS &&
                       type == REG_DWORD;
            };
            auto read_sz = [&](const wchar_t* name, std::wstring& val) -> bool {
                DWORD type = 0, cb = 0;
                if (::RegQueryValueExW(hpkg, name, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
                    (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
                    return false;
                }
                std::wstring buf(cb / sizeof(wchar_t) + 1, L'\0');
                if (::RegQueryValueExW(
                        hpkg, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb) != ERROR_SUCCESS) {
                    return false;
                }
                const size_t nul = buf.find(L'\0');
                if (nul != std::wstring::npos) buf.resize(nul);
                val = std::move(buf);
                return true;
            };

            DWORD cur_state = 0;
            DWORD vis = 0;
            const bool installed = read_dw(L"CurrentState", cur_state) && (cur_state == 0x70u);
            const bool visible = read_dw(L"Visibility", vis) && (vis == 1u);
            if (!installed || !visible) {
                ::RegCloseKey(hpkg);
                continue;
            }

            DWORD th = 0, tl = 0;
            (void)read_dw(L"InstallTimeHigh", th);
            (void)read_dw(L"InstallTimeLow", tl);
            std::wstring install_loc;
            (void)read_sz(L"InstallLocation", install_loc);
            ::RegCloseKey(hpkg);

            std::wstring kb_digits = ExtractKbDigits(pkg_sv);
            if (kb_digits.empty() && !install_loc.empty()) {
                kb_digits = ExtractKbDigits(install_loc);
            }
            std::wstring mum_display_name;

            // Inspect .mum manifest if present on disk (checks permanence="permanent" & displayName/KB)
            const std::filesystem::path mum_path = servicing_dir / (std::wstring(pkg_sv) + L".mum");
            std::ifstream ifs(mum_path, std::ios::binary);
            if (ifs) {
                std::string head(4096, '\0');
                ifs.read(head.data(), static_cast<std::streamsize>(head.size()));
                head.resize(static_cast<size_t>(ifs.gcount()));
                if (head.find("permanence=\"permanent\"") != std::string::npos) {
                    continue;
                }
                const std::string disp = ExtractXmlAttr(head, "displayName");
                if (!disp.empty() && disp != "default") {
                    mum_display_name = Utf8ToWide(disp);
                }
                if (kb_digits.empty()) {
                    const std::string sup = ExtractXmlAttr(head, "supportInformation");
                    kb_digits = ExtractSupportUrlKbDigits(sup);
                }
                if (kb_digits.empty() && !mum_display_name.empty()) {
                    kb_digits = ExtractKbDigits(mum_display_name);
                }
            }

            UninstallableKbItem item{};
            item.package_identity = std::wstring(pkg_sv);
            item.kb_digits = std::move(kb_digits);
            FILETIME ft{};
            ft.dwHighDateTime = th;
            ft.dwLowDateTime = tl;
            item.install_time_ft = FileTimeToU64(ft);
            item.install_date_local = FormatFileTimeUtcToLocalYmdHm(ft);

            if (!mum_display_name.empty()) {
                item.title = std::move(mum_display_name);
            } else if (StartsWithIgnoreCaseW(pkg_sv, L"Package_for_RollupFix")) {
                item.title = item.kb_digits.empty()
                    ? L"Windows Cumulative Update"
                    : std::format(L"Windows Cumulative Update (KB{})", item.kb_digits);
            } else if (StartsWithIgnoreCaseW(pkg_sv, L"Package_for_DotNetRollup")) {
                item.title = item.kb_digits.empty()
                    ? L".NET Framework Cumulative Update"
                    : std::format(L".NET Framework Update (KB{})", item.kb_digits);
            } else if (!item.kb_digits.empty()) {
                item.title = std::format(L"Windows Update (KB{})", item.kb_digits);
            } else {
                item.title = item.package_identity;
            }

            out.push_back(std::move(item));
        }

        ::RegCloseKey(hroot);

        std::sort(
            out.begin(),
            out.end(),
            [](const UninstallableKbItem& a, const UninstallableKbItem& b) {
                return a.install_time_ft > b.install_time_ft;
            });
    } catch (...) {
    }
    return out;
}

WindowsUpdateOpResult SetWindowsUpdatePauseDays(int32_t days, bool extend_from_current) noexcept {
    WindowsUpdateOpResult res{};
    const LSTATUS st = ApplyPauseUpdatesDirect(days, extend_from_current);
    if (st == ERROR_SUCCESS) {
        res.ok = true;
        res.exit_code = 0;
        return res;
    }
    if (st == ERROR_ACCESS_DENIED && !IsCurrentProcessElevated()) {
        const std::wstring params = std::format(
            L"--wu-op pause {} {}", days, extend_from_current ? 1 : 0);
        return RunElevatedSelfWuOp(params, 30000);
    }
    res.exit_code = static_cast<int32_t>(st);
    return res;
}

WindowsUpdateOpResult SetWindowsUpdateUxPreference(
    std::wstring_view pref_key,
    int32_t v1,
    int32_t v2) noexcept {
    WindowsUpdateOpResult res{};
    const LSTATUS st = ApplyUxPrefDirect(pref_key, v1, v2);
    if (st == ERROR_SUCCESS) {
        res.ok = true;
        res.exit_code = 0;
        return res;
    }
    if (st == ERROR_ACCESS_DENIED && !IsCurrentProcessElevated()) {
        const std::wstring params = std::format(
            L"--wu-op ux-pref {} {} {}", QuoteWin32Arg(pref_key), v1, v2);
        return RunElevatedSelfWuOp(params, 30000);
    }
    res.exit_code = static_cast<int32_t>(st);
    return res;
}

WindowsUpdateOpResult SetWindowsUpdatePolicyElevated(
    std::wstring_view policy_key,
    int32_t value,
    std::wstring_view str_value) noexcept {
    if (IsCurrentProcessElevated()) {
        WindowsUpdateOpResult res{};
        const LSTATUS st = ApplyPolicyDirect(policy_key, value, str_value);
        res.ok = (st == ERROR_SUCCESS);
        res.exit_code = static_cast<int32_t>(st);
        return res;
    }
    const std::wstring params = std::format(
        L"--wu-op set-policy {} {} {}",
        QuoteWin32Arg(policy_key),
        value,
        QuoteWin32Arg(str_value));
    return RunElevatedSelfWuOp(params, 30000);
}

WindowsUpdateOpResult ApplyWindowsUpdatePoliciesBatchElevated(
    const WindowsUpdatePolicyBatch& batch) noexcept {
    if (IsCurrentProcessElevated()) {
        WindowsUpdateOpResult res{};
        const LSTATUS st = ApplyPolicyBatchDirect(batch);
        res.ok = (st == ERROR_SUCCESS);
        res.exit_code = static_cast<int32_t>(st);
        return res;
    }
    const std::wstring params = std::format(
        L"--wu-op set-policies-batch {} {} {} {} {} {}",
        batch.au_options,
        batch.defer_quality_days,
        batch.target_release_locked ? 1 : 0,
        QuoteWin32Arg(batch.target_release_locked ? batch.target_release_version : std::wstring{}),
        batch.exclude_drivers ? 1 : 0,
        batch.p2p_delivery_disabled ? 1 : 0);
    return RunElevatedSelfWuOp(params, 30000);
}

WindowsUpdateOpResult InstallSelectedWindowsUpdatesElevated(
    const std::vector<std::wstring>& update_ids,
    const WindowsUpdateProgressCallback& on_progress,
    const std::atomic<bool>* cancel_flag) noexcept {
    WindowsUpdateOpResult res{};
    if (update_ids.empty()) {
        res.message = L"No updates selected";
        return res;
    }

    if (IsCurrentProcessElevated()) {
        const int rc = ExecuteInstallSelectedDirect(
            update_ids, {}, {}, on_progress, cancel_flag, &res);
        res.exit_code = rc;
        if (rc == kExitOk || rc == kExitRebootRequired) {
            res.ok = true;
        }
        return res;
    }

    try {
        const std::filesystem::path req_file = MakeTempWuFilePath(L"req");
        const std::filesystem::path prog_file = MakeTempWuFilePath(L"prog");
        const std::filesystem::path cancel_file = MakeTempWuFilePath(L"cancel");

        {
            std::ofstream ofs(req_file, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                res.message = L"Failed to create request file";
                return res;
            }
            for (const auto& id : update_ids) {
                ofs << WideToUtf8(id) << "\n";
            }
        }

        const std::wstring exe_path = GetSelfExePath();
        const std::wstring params = std::format(
            L"--wu-op install {} {} {}",
            QuoteWin32Arg(req_file.wstring()),
            QuoteWin32Arg(prog_file.wstring()),
            QuoteWin32Arg(cancel_file.wstring()));

        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = exe_path.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;

        if (!::ShellExecuteExW(&sei)) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_CANCELLED) {
                res.user_cancelled = true;
            }
            res.exit_code = static_cast<int32_t>(err);
            std::error_code ec;
            std::filesystem::remove(req_file, ec);
            return res;
        }

        bool cancel_written = false;
        while (sei.hProcess != nullptr &&
               ::WaitForSingleObject(sei.hProcess, 250) == WAIT_TIMEOUT) {
            if (!cancel_written && cancel_flag != nullptr &&
                cancel_flag->load(std::memory_order_acquire)) {
                cancel_written = true;
                std::ofstream cf(cancel_file, std::ios::binary | std::ios::trunc);
                cf << "1";
            }
            if (on_progress) {
                const auto parsed = ReadInstallProgressFile(prog_file);
                if (parsed.valid) {
                    on_progress(parsed.progress);
                }
            }
        }

        DWORD exit_code = kExitError;
        if (sei.hProcess != nullptr) {
            (void)::GetExitCodeProcess(sei.hProcess, &exit_code);
            ::CloseHandle(sei.hProcess);
        }

        const auto final_prog = ReadInstallProgressFile(prog_file);
        if (final_prog.valid && on_progress) {
            on_progress(final_prog.progress);
        }

        std::error_code ec;
        std::filesystem::remove(req_file, ec);
        std::filesystem::remove(prog_file, ec);
        std::filesystem::remove(prog_file.wstring() + L".w", ec);
        std::filesystem::remove(cancel_file, ec);

        res.exit_code = static_cast<int32_t>(exit_code);
        res.user_cancelled = (exit_code == kExitCancelled);
        res.reboot_required = (exit_code == kExitRebootRequired) || final_prog.reboot_required ||
                              (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None);
        res.installed_count = final_prog.installed_count;
        res.failed_count = final_prog.failed_count;
        res.message = final_prog.message;
        res.ok = (exit_code == kExitOk || exit_code == kExitRebootRequired);
        return res;
    } catch (...) {
        return res;
    }
}

WindowsUpdateOpResult SetWindowsUpdateHiddenElevated(
    const std::wstring& update_id,
    bool hide) noexcept {
    if (IsCurrentProcessElevated()) {
        WindowsUpdateOpResult res{};
        const int rc = ExecuteSetHiddenDirect(update_id, hide);
        res.ok = (rc == kExitOk);
        res.exit_code = rc;
        return res;
    }
    const std::wstring params = std::format(
        L"--wu-op set-hidden {} {}", QuoteWin32Arg(update_id), hide ? 1 : 0);
    return RunElevatedSelfWuOp(params, 45000);
}

WindowsUpdateOpResult UninstallWindowsUpdateElevated(const UninstallableKbItem& item) noexcept {
    if (IsCurrentProcessElevated()) {
        WindowsUpdateOpResult res{};
        const int rc = ExecuteUninstallDirect(item.kb_digits, item.package_identity, {}, &res);
        if (rc == kExitOk || rc == kExitRebootRequired) {
            res.ok = true;
            res.reboot_required = (rc == kExitRebootRequired) ||
                                  (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None);
        } else {
            res.ok = false;
        }
        return res;
    }
    const std::filesystem::path result_file = MakeTempWuFilePath(L"uninst");
    const std::wstring params = std::format(
        L"--wu-op uninstall {} {} {}",
        QuoteWin32Arg(item.kb_digits),
        QuoteWin32Arg(item.package_identity),
        QuoteWin32Arg(result_file.wstring()));
    WindowsUpdateOpResult res = RunElevatedSelfWuOp(params, 16 * 60 * 1000);
    if (!res.ok && !res.user_cancelled) {
        const auto parsed = ReadUninstallResultFile(result_file);
        if (parsed.valid) {
            res.exit_code = static_cast<int32_t>(parsed.error_code);
            res.message = parsed.blocking_caps;
        }
    }
    std::error_code ec;
    std::filesystem::remove(result_file, ec);
    std::filesystem::remove(result_file.wstring() + L".w", ec);
    if (res.ok && !res.reboot_required) {
        res.reboot_required = (QueryPendingUpdateRebootStateFast() != PendingUpdateRebootState::None);
    }
    return res;
}

int ExecuteElevatedWindowsUpdateOpCommand(int argc, wchar_t** argv) noexcept {
    try {
        if (argc < 3 || argv == nullptr || argv[1] == nullptr || argv[2] == nullptr) {
            return kExitError;
        }
        if (::_wcsicmp(argv[1], L"--wu-op") != 0) {
            return kExitError;
        }

        const std::wstring_view verb(argv[2]);
        if (EqualsIgnoreCaseW(verb, L"pause") && argc >= 5) {
            const int32_t days = static_cast<int32_t>(std::wcstol(argv[3], nullptr, 10));
            const bool extend = (std::wcstol(argv[4], nullptr, 10) != 0);
            return (ApplyPauseUpdatesDirect(days, extend) == ERROR_SUCCESS) ? kExitOk : kExitError;
        }
        if (EqualsIgnoreCaseW(verb, L"ux-pref") && argc >= 6) {
            const int32_t v1 = static_cast<int32_t>(std::wcstol(argv[4], nullptr, 10));
            const int32_t v2 = static_cast<int32_t>(std::wcstol(argv[5], nullptr, 10));
            return (ApplyUxPrefDirect(argv[3], v1, v2) == ERROR_SUCCESS) ? kExitOk : kExitError;
        }
        if (EqualsIgnoreCaseW(verb, L"set-policy") && argc >= 6) {
            const int32_t val = static_cast<int32_t>(std::wcstol(argv[4], nullptr, 10));
            return (ApplyPolicyDirect(argv[3], val, argv[5]) == ERROR_SUCCESS) ? kExitOk : kExitError;
        }
        if (EqualsIgnoreCaseW(verb, L"set-policies-batch") && argc >= 9) {
            WindowsUpdatePolicyBatch batch{};
            batch.au_options = static_cast<int32_t>(std::wcstol(argv[3], nullptr, 10));
            batch.defer_quality_days = static_cast<int32_t>(std::wcstol(argv[4], nullptr, 10));
            batch.target_release_locked = (std::wcstol(argv[5], nullptr, 10) != 0);
            batch.target_release_version = (argv[6] != nullptr) ? std::wstring(argv[6]) : std::wstring{};
            batch.exclude_drivers = (std::wcstol(argv[7], nullptr, 10) != 0);
            batch.p2p_delivery_disabled = (std::wcstol(argv[8], nullptr, 10) != 0);
            return (ApplyPolicyBatchDirect(batch) == ERROR_SUCCESS) ? kExitOk : kExitError;
        }
        if (EqualsIgnoreCaseW(verb, L"set-hidden") && argc >= 5) {
            const bool hide = (std::wcstol(argv[4], nullptr, 10) != 0);
            return ExecuteSetHiddenDirect(argv[3], hide);
        }
        if (EqualsIgnoreCaseW(verb, L"uninstall") && argc >= 5) {
            const std::filesystem::path result_file =
                (argc >= 6 && argv[5] != nullptr) ? std::filesystem::path(argv[5]) : std::filesystem::path{};
            return ExecuteUninstallDirect(argv[3], argv[4], result_file);
        }
        if (EqualsIgnoreCaseW(verb, L"install") && argc >= 6) {
            std::vector<std::wstring> ids;
            std::ifstream ifs(std::filesystem::path(argv[3]), std::ios::binary);
            std::string line;
            while (std::getline(ifs, line)) {
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (!line.empty()) {
                    ids.push_back(Utf8ToWide(line));
                }
            }
            if (ids.empty()) {
                return kExitError;
            }
            return ExecuteInstallSelectedDirect(
                ids,
                std::filesystem::path(argv[4]),
                std::filesystem::path(argv[5]),
                nullptr,
                nullptr,
                nullptr);
        }
        return kExitError;
    } catch (...) {
        return kExitError;
    }
}

} // namespace liteshell::os
