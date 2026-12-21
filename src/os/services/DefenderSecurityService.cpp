#include "os/pch.h"
#include "os/services/DefenderSecurityService.h"

#include "common/Logger.h"

#include <wbemidl.h>
#include <wscapi.h>
#include <iwscapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace liteshell::os {

namespace {

using Microsoft::WRL::ComPtr;

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitTamperBlocked = 2;

class ScopedComInit final {
public:
    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED) noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, coinit);
        uninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() noexcept {
        if (uninit_) {
            ::CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

private:
    bool uninit_ = false;
};

class ScopedBstr final {
public:
    explicit ScopedBstr(const wchar_t* s) noexcept : bstr_(s ? ::SysAllocString(s) : nullptr) {}
    explicit ScopedBstr(std::wstring_view sv) noexcept
        : bstr_(sv.empty() ? ::SysAllocString(L"")
                           : ::SysAllocStringLen(sv.data(), static_cast<UINT>(sv.size()))) {}
    ~ScopedBstr() noexcept {
        if (bstr_) {
            ::SysFreeString(bstr_);
        }
    }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;
    [[nodiscard]] BSTR Get() const noexcept { return bstr_; }

private:
    BSTR bstr_ = nullptr;
};

class ScopedVariant final {
public:
    ScopedVariant() noexcept { ::VariantInit(&var_); }
    ~ScopedVariant() noexcept { ::VariantClear(&var_); }
    ScopedVariant(const ScopedVariant&) = delete;
    ScopedVariant& operator=(const ScopedVariant&) = delete;
    [[nodiscard]] VARIANT* Put() noexcept {
        ::VariantClear(&var_);
        return &var_;
    }
    [[nodiscard]] const VARIANT& Get() const noexcept { return var_; }
    [[nodiscard]] VARIANT& Mut() noexcept { return var_; }

private:
    VARIANT var_{};
};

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

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view s, std::wstring_view prefix) noexcept {
    if (s.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCaseW(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool EndsWithIgnoreCaseW(std::wstring_view s, std::wstring_view suffix) noexcept {
    if (s.size() < suffix.size()) {
        return false;
    }
    return EqualsIgnoreCaseW(s.substr(s.size() - suffix.size()), suffix);
}

[[nodiscard]] bool ContainsIgnoreCaseW(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (EqualsIgnoreCaseW(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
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

[[nodiscard]] std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    (void)::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    // Strip UTF-8 BOM if present
    if (utf8.size() >= 3 &&
        static_cast<uint8_t>(utf8[0]) == 0xEF &&
        static_cast<uint8_t>(utf8[1]) == 0xBB &&
        static_cast<uint8_t>(utf8[2]) == 0xBF) {
        utf8.remove_prefix(3);
    }
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    (void)::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::wstring ConsoleBytesToWide(std::string_view bytes) {
    if (bytes.empty()) {
        return {};
    }
    // Try strict UTF-8 first, fall back to OEM/ACP codepage for localized Win32 console tools.
    int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        cp = ::GetOEMCP();
        flags = 0;
        needed = ::MultiByteToWideChar(
            cp, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    }
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    (void)::MultiByteToWideChar(
        cp, flags, bytes.data(), static_cast<int>(bytes.size()), out.data(), needed);
    return out;
}

// Proper Win32 CommandLineToArgvW-compatible argument quoting (handles trailing backslashes safely).
[[nodiscard]] std::wstring QuoteWin32Arg(std::wstring_view arg) {
    if (arg.empty()) {
        return L"\"\"";
    }
    const bool needs_quotes = arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        return std::wstring(arg);
    }
    std::wstring out;
    out.reserve(arg.size() + 8);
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
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret_len);
    ::CloseHandle(token);
    return ok != FALSE && elev.TokenIsElevated != 0;
}

[[nodiscard]] std::wstring GetSelfExePath() noexcept {
    try {
        std::wstring path(MAX_PATH, L'\0');
        for (int attempt = 0; attempt < 4; ++attempt) {
            const DWORD len = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (len == 0) {
                return {};
            }
            if (len < path.size()) {
                path.resize(len);
                return path;
            }
            path.resize(path.size() * 2u);
        }
    } catch (...) {
    }
    return {};
}

[[nodiscard]] std::wstring ExpandEnvW(const wchar_t* raw) noexcept {
    if (!raw || !*raw) {
        return {};
    }
    const DWORD needed = ::ExpandEnvironmentStringsW(raw, nullptr, 0);
    if (needed == 0 || needed > 4096) {
        return {};
    }
    std::wstring out(needed, L'\0');
    const DWORD written = ::ExpandEnvironmentStringsW(raw, out.data(), needed);
    if (written == 0) {
        return {};
    }
    while (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] bool FileExistsW(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

[[nodiscard]] bool QueryWinDefendServiceState(bool& out_exists, bool& out_running) noexcept {
    out_exists = false;
    out_running = false;
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) {
        return false;
    }
    SC_HANDLE svc = ::OpenServiceW(scm, L"WinDefend", SERVICE_QUERY_STATUS);
    if (svc != nullptr) {
        out_exists = true;
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        if (::QueryServiceStatusEx(
                svc,
                SC_STATUS_PROCESS_INFO,
                reinterpret_cast<LPBYTE>(&ssp),
                sizeof(ssp),
                &needed)) {
            out_running = (ssp.dwCurrentState == SERVICE_RUNNING);
        }
        ::CloseServiceHandle(svc);
    } else {
        const DWORD err = ::GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            out_exists = true;
        }
    }
    ::CloseServiceHandle(scm);
    return true;
}

// Parses CIM_DATETIME "YYYYMMDDHHMMSS.mmmmmm+OOO" to local "YYYY-MM-DD HH:MM".
[[nodiscard]] std::wstring FormatCimDateTimeToLocal(std::wstring_view cim) {
    if (cim.size() < 14) {
        return {};
    }
    auto parse_int = [&](size_t pos, size_t len, int& out) -> bool {
        if (pos + len > cim.size()) return false;
        int val = 0;
        for (size_t i = 0; i < len; ++i) {
            const wchar_t c = cim[pos + i];
            if (c < L'0' || c > L'9') return false;
            val = val * 10 + (c - L'0');
        }
        out = val;
        return true;
    };

    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!parse_int(0, 4, year) || !parse_int(4, 2, month) || !parse_int(6, 2, day) ||
        !parse_int(8, 2, hour) || !parse_int(10, 2, minute) || !parse_int(12, 2, second)) {
        return {};
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
        return {};
    }

    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(year);
    st.wMonth = static_cast<WORD>(month);
    st.wDay = static_cast<WORD>(day);
    st.wHour = static_cast<WORD>(hour);
    st.wMinute = static_cast<WORD>(minute);
    st.wSecond = static_cast<WORD>(second);

    FILETIME ft{};
    if (!::SystemTimeToFileTime(&st, &ft)) {
        return std::format(L"{:04}-{:02}-{:02} {:02}:{:02}", year, month, day, hour, minute);
    }

    // If CIM string includes timezone offset (+OOO or -OOO minutes from UTC), convert to UTC then local.
    if (cim.size() >= 25 && (cim[21] == L'+' || cim[21] == L'-')) {
        int offset_min = 0;
        if (parse_int(22, 3, offset_min)) {
            ULARGE_INTEGER uli{};
            uli.LowPart = ft.dwLowDateTime;
            uli.HighPart = ft.dwHighDateTime;
            const int64_t delta_100ns =
                static_cast<int64_t>(offset_min) * 60LL * 10000000LL;
            if (cim[21] == L'+') {
                uli.QuadPart -= static_cast<uint64_t>(delta_100ns);
            } else {
                uli.QuadPart += static_cast<uint64_t>(delta_100ns);
            }
            FILETIME utc_ft{uli.LowPart, uli.HighPart};
            FILETIME local_ft{};
            SYSTEMTIME local_st{};
            if (::FileTimeToLocalFileTime(&utc_ft, &local_ft) &&
                ::FileTimeToSystemTime(&local_ft, &local_st)) {
                return std::format(
                    L"{:04}-{:02}-{:02} {:02}:{:02}",
                    local_st.wYear,
                    local_st.wMonth,
                    local_st.wDay,
                    local_st.wHour,
                    local_st.wMinute);
            }
        }
    }

    return std::format(L"{:04}-{:02}-{:02} {:02}:{:02}", year, month, day, hour, minute);
}

[[nodiscard]] ComPtr<IWbemServices> ConnectDefenderWmi() noexcept {
    ComPtr<IWbemLocator> locator;
    if (FAILED(::CoCreateInstance(
            CLSID_WbemLocator,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&locator))) ||
        !locator) {
        return nullptr;
    }

    ComPtr<IWbemServices> svc;
    ScopedBstr ns(L"ROOT\\Microsoft\\Windows\\Defender");
    if (FAILED(locator->ConnectServer(
            ns.Get(), nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc)) ||
        !svc) {
        return nullptr;
    }

    (void)::CoSetProxyBlanket(
        svc.Get(),
        RPC_C_AUTHN_WINNT,
        RPC_C_AUTHZ_NONE,
        nullptr,
        RPC_C_AUTHN_LEVEL_CALL,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr,
        EOAC_NONE);
    return svc;
}

[[nodiscard]] bool ReadWmiBool(IWbemClassObject* obj, const wchar_t* prop, bool fallback = false) noexcept {
    if (!obj) return fallback;
    ScopedVariant v;
    if (FAILED(obj->Get(prop, 0, v.Put(), nullptr, nullptr))) {
        return fallback;
    }
    if (v.Get().vt == VT_BOOL) {
        return v.Get().boolVal != VARIANT_FALSE;
    }
    if (v.Get().vt == VT_I4) return v.Get().lVal != 0;
    if (v.Get().vt == VT_UI1) return v.Get().bVal != 0;
    return fallback;
}

[[nodiscard]] uint8_t ReadWmiUInt8(IWbemClassObject* obj, const wchar_t* prop, uint8_t fallback = 0) noexcept {
    if (!obj) return fallback;
    ScopedVariant v;
    if (FAILED(obj->Get(prop, 0, v.Put(), nullptr, nullptr))) {
        return fallback;
    }
    switch (v.Get().vt) {
        case VT_UI1: return v.Get().bVal;
        case VT_I2:  return static_cast<uint8_t>(v.Get().iVal);
        case VT_I4:  return static_cast<uint8_t>(v.Get().lVal);
        case VT_UI4: return static_cast<uint8_t>(v.Get().ulVal);
        default:     return fallback;
    }
}

[[nodiscard]] int64_t ReadWmiInt64(IWbemClassObject* obj, const wchar_t* prop, int64_t fallback = 0) noexcept {
    if (!obj) return fallback;
    ScopedVariant v;
    if (FAILED(obj->Get(prop, 0, v.Put(), nullptr, nullptr))) {
        return fallback;
    }
    switch (v.Get().vt) {
        case VT_I8:   return v.Get().llVal;
        case VT_UI8:  return static_cast<int64_t>(v.Get().ullVal);
        case VT_I4:   return v.Get().lVal;
        case VT_BSTR:
            if (v.Get().bstrVal) {
                try { return std::stoll(v.Get().bstrVal); } catch (...) {}
            }
            return fallback;
        default: return fallback;
    }
}

[[nodiscard]] std::wstring ReadWmiString(IWbemClassObject* obj, const wchar_t* prop) {
    if (!obj) return {};
    ScopedVariant v;
    if (FAILED(obj->Get(prop, 0, v.Put(), nullptr, nullptr))) {
        return {};
    }
    if (v.Get().vt == VT_BSTR && v.Get().bstrVal != nullptr) {
        return std::wstring(v.Get().bstrVal, ::SysStringLen(v.Get().bstrVal));
    }
    return {};
}

[[nodiscard]] std::vector<std::wstring> ReadWmiStringArray(IWbemClassObject* obj, const wchar_t* prop) {
    std::vector<std::wstring> out;
    if (!obj) return out;
    ScopedVariant v;
    if (FAILED(obj->Get(prop, 0, v.Put(), nullptr, nullptr))) {
        return out;
    }
    if (v.Get().vt != (VT_ARRAY | VT_BSTR) || v.Get().parray == nullptr) {
        return out;
    }
    SAFEARRAY* sa = v.Get().parray;
    LONG lbound = 0, ubound = -1;
    if (FAILED(::SafeArrayGetLBound(sa, 1, &lbound)) ||
        FAILED(::SafeArrayGetUBound(sa, 1, &ubound)) ||
        ubound < lbound) {
        return out;
    }
    for (LONG i = lbound; i <= ubound; ++i) {
        BSTR elem = nullptr;
        if (SUCCEEDED(::SafeArrayGetElement(sa, &i, &elem)) && elem != nullptr) {
            std::wstring s(elem, ::SysStringLen(elem));
            ::SysFreeString(elem);
            if (!s.empty() && !StartsWithIgnoreCaseW(s, L"N/A: Must be an administrator")) {
                out.push_back(std::move(s));
            }
        }
    }
    return out;
}

[[nodiscard]] bool QueryFirstWmiInstance(
    IWbemServices* svc,
    const wchar_t* class_name,
    ComPtr<IWbemClassObject>& out_obj) noexcept {
    out_obj.Reset();
    if (!svc || !class_name) return false;
    ScopedBstr cls(class_name);
    ComPtr<IEnumWbemClassObject> enumerator;
    if (FAILED(svc->CreateInstanceEnum(
            cls.Get(),
            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
            nullptr,
            &enumerator)) ||
        !enumerator) {
        return false;
    }
    ULONG returned = 0;
    const HRESULT hr = enumerator->Next(5000, 1, &out_obj, &returned);
    return SUCCEEDED(hr) && returned == 1 && out_obj != nullptr;
}

// Runs a process hidden with captured stdout/stderr (bounded to 64 KB).
[[nodiscard]] bool RunHiddenProcessCaptureOutput(
    const std::wstring& exe_path,
    const std::wstring& arguments,
    DWORD timeout_ms,
    DWORD& out_exit_code,
    std::wstring& out_text) noexcept {
    out_exit_code = 1;
    out_text.clear();

    try {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE read_pipe = nullptr;
        HANDLE write_pipe = nullptr;
        if (!::CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
            return false;
        }
        (void)::SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = write_pipe;
        si.hStdError = write_pipe;
        si.hStdInput = INVALID_HANDLE_VALUE;

        std::wstring cmdline = QuoteWin32Arg(exe_path);
        if (!arguments.empty()) {
            cmdline.push_back(L' ');
            cmdline.append(arguments);
        }

        PROCESS_INFORMATION pi{};
        const BOOL created = ::CreateProcessW(
            exe_path.c_str(),
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi);

        ::CloseHandle(write_pipe);
        if (!created) {
            ::CloseHandle(read_pipe);
            return false;
        }

        std::string raw_bytes;
        raw_bytes.reserve(4096);
        constexpr size_t kMaxCaptureBytes = 65536;
        std::array<char, 2048> buf{};
        const ULONGLONG start_tick = ::GetTickCount64();

        for (;;) {
            DWORD avail = 0;
            if (::PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD read_n = 0;
                if (::ReadFile(read_pipe, buf.data(), static_cast<DWORD>(buf.size()), &read_n, nullptr) &&
                    read_n > 0) {
                    if (raw_bytes.size() < kMaxCaptureBytes) {
                        const size_t take = (std::min)(static_cast<size_t>(read_n), kMaxCaptureBytes - raw_bytes.size());
                        raw_bytes.append(buf.data(), take);
                    }
                    continue;
                }
            }

            const DWORD wait_r = ::WaitForSingleObject(pi.hProcess, 50);
            if (wait_r == WAIT_OBJECT_0) {
                // Drain remaining bytes
                for (;;) {
                    DWORD rem_avail = 0;
                    if (!::PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &rem_avail, nullptr) || rem_avail == 0) {
                        break;
                    }
                    DWORD read_n = 0;
                    if (!::ReadFile(read_pipe, buf.data(), static_cast<DWORD>(buf.size()), &read_n, nullptr) ||
                        read_n == 0) {
                        break;
                    }
                    if (raw_bytes.size() < kMaxCaptureBytes) {
                        const size_t take = (std::min)(static_cast<size_t>(read_n), kMaxCaptureBytes - raw_bytes.size());
                        raw_bytes.append(buf.data(), take);
                    }
                }
                break;
            }

            if (timeout_ms != INFINITE && (::GetTickCount64() - start_tick) >= timeout_ms) {
                ::TerminateProcess(pi.hProcess, 124);
                ::CloseHandle(read_pipe);
                ::CloseHandle(pi.hThread);
                ::CloseHandle(pi.hProcess);
                out_exit_code = 124;
                return false;
            }
        }

        (void)::GetExitCodeProcess(pi.hProcess, &out_exit_code);
        ::CloseHandle(read_pipe);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);

        out_text = ConsoleBytesToWide(raw_bytes);
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool ReadUtf8FileToWide(const std::wstring& path, std::wstring& out) noexcept {
    out.clear();
    try {
        std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
        if (!ifs.is_open()) {
            return false;
        }
        std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        out = Utf8ToWide(bytes);
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool WriteWideAsUtf8File(const std::wstring& path, std::wstring_view content) noexcept {
    try {
        const std::string utf8 = WideToUtf8(content);
        std::ofstream ofs(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
        return ofs.good();
    } catch (...) {
        return false;
    }
}

[[nodiscard]] std::wstring MakeTempFilePath(const wchar_t* prefix) {
    wchar_t temp_dir[MAX_PATH + 1]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, temp_dir);
    if (len == 0 || len > MAX_PATH) {
        return {};
    }
    static std::atomic<uint64_t> s_seq{0};
    const uint64_t seq = ++s_seq;
    return std::format(
        L"{}{}_{}_{}_{}.tmp",
        temp_dir,
        prefix,
        ::GetCurrentProcessId(),
        ::GetTickCount64(),
        seq);
}

// Parses MpCmdRun.exe -Restore -ListAll -Output <file> UTF-8 format:
//   ThreatName = <name>
//         <schema>:<path> quarantined at <timestamp> (UTC)
void ParseQuarantineListText(
    std::wstring_view text,
    std::vector<DefenderQuarantineItem>& out_items) {
    out_items.clear();
    std::wstring current_threat;

    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find_first_of(L"\r\n", pos);
        if (eol == std::wstring_view::npos) {
            eol = text.size();
        }
        const std::wstring line = TrimWide(text.substr(pos, eol - pos));
        pos = eol;
        while (pos < text.size() && (text[pos] == L'\r' || text[pos] == L'\n')) {
            ++pos;
        }

        if (line.empty()) {
            continue;
        }

        if (StartsWithIgnoreCaseW(line, L"ThreatName")) {
            const size_t eq = line.find(L'=');
            if (eq != std::wstring::npos) {
                current_threat = TrimWide(std::wstring_view(line).substr(eq + 1));
            }
            continue;
        }

        // Look for "<schema>:<path> quarantined at <timestamp>"
        const size_t q_pos = line.find(L" quarantined at ");
        if (q_pos != std::wstring::npos) {
            const std::wstring raw_res = TrimWide(std::wstring_view(line).substr(0, q_pos));
            std::wstring q_time = TrimWide(std::wstring_view(line).substr(q_pos + 16));
            if (EndsWithIgnoreCaseW(q_time, L"(UTC)")) {
                q_time = TrimWide(std::wstring_view(q_time).substr(0, q_time.size() - 5));
            }

            DefenderQuarantineItem item{};
            item.threat_name = current_threat;
            item.raw_resource = raw_res;
            item.quarantine_time_utc = std::move(q_time);

            // Split schema:path only if prefix before ':' is purely ASCII letters (e.g. "file", "regkey", "containerfile"),
            // never split a drive letter like "C:\..." (length 1).
            const size_t colon = raw_res.find(L':');
            bool is_schema = false;
            if (colon != std::wstring::npos && colon >= 2 && colon <= 24) {
                is_schema = true;
                for (size_t i = 0; i < colon; ++i) {
                    const wchar_t c = raw_res[i];
                    if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'_')) {
                        is_schema = false;
                        break;
                    }
                }
            }

            if (is_schema) {
                item.schema = raw_res.substr(0, colon);
                item.file_path = raw_res.substr(colon + 1);
                // Handle containerfile "C:\archive.zip->inner.exe" cleanly: keep full path for display,
                // strip "->" inner member only when adding exclusion if needed at restore time.
            } else {
                item.schema = L"file";
                item.file_path = raw_res;
            }

            out_items.push_back(std::move(item));
        }
    }
}

[[nodiscard]] bool InvokeMpPreferenceStringArrayMethod(
    IWbemServices* svc,
    const wchar_t* method_name,
    const wchar_t* param_name,
    const std::wstring& value) noexcept {
    if (!svc || !method_name || !param_name || value.empty()) {
        return false;
    }

    ScopedBstr cls_name(L"MSFT_MpPreference");
    ComPtr<IWbemClassObject> cls_obj;
    if (FAILED(svc->GetObject(cls_name.Get(), 0, nullptr, &cls_obj, nullptr)) || !cls_obj) {
        return false;
    }

    ComPtr<IWbemClassObject> in_sig;
    if (FAILED(cls_obj->GetMethod(method_name, 0, &in_sig, nullptr)) || !in_sig) {
        return false;
    }

    ComPtr<IWbemClassObject> in_params;
    if (FAILED(in_sig->SpawnInstance(0, &in_params)) || !in_params) {
        return false;
    }

    SAFEARRAYBOUND bound{};
    bound.cElements = 1;
    bound.lLbound = 0;
    SAFEARRAY* sa = ::SafeArrayCreate(VT_BSTR, 1, &bound);
    if (!sa) {
        return false;
    }
    BSTR bval = ::SysAllocStringLen(value.data(), static_cast<UINT>(value.size()));
    LONG idx = 0;
    const HRESULT put_el = ::SafeArrayPutElement(sa, &idx, bval);
    ::SysFreeString(bval);
    if (FAILED(put_el)) {
        ::SafeArrayDestroy(sa);
        return false;
    }

    ScopedVariant arr_var;
    arr_var.Mut().vt = VT_ARRAY | VT_BSTR;
    arr_var.Mut().parray = sa;

    if (FAILED(in_params->Put(param_name, 0, &arr_var.Mut(), 0))) {
        return false;
    }

    ScopedVariant force_var;
    force_var.Mut().vt = VT_BOOL;
    force_var.Mut().boolVal = VARIANT_TRUE;
    (void)in_params->Put(L"Force", 0, &force_var.Mut(), 0);

    ScopedBstr method_bstr(method_name);
    ComPtr<IWbemClassObject> out_params;
    const HRESULT hr = svc->ExecMethod(
        cls_name.Get(), method_bstr.Get(), 0, nullptr, in_params.Get(), &out_params, nullptr);
    if (FAILED(hr)) {
        return false;
    }
    if (out_params) {
        ScopedVariant rv;
        if (SUCCEEDED(out_params->Get(L"ReturnValue", 0, rv.Put(), nullptr, nullptr)) &&
            (rv.Get().vt == VT_I4 || rv.Get().vt == VT_UI4) &&
            rv.Get().ulVal != 0) {
            return false;
        }
    }
    return true;
}

enum class PrefValueType : uint8_t {
    Bool,
    UInt8,
};

struct PrefKeySpec {
    const wchar_t* name;
    PrefValueType type;
    int32_t min_val;
    int32_t max_val;
};

constexpr std::array<PrefKeySpec, 12> kAllowedPrefSpecs = {{
    {L"DisableRealtimeMonitoring",     PrefValueType::Bool,  0, 1},
    {L"DisableBehaviorMonitoring",     PrefValueType::Bool,  0, 1},
    {L"DisableIOAVProtection",         PrefValueType::Bool,  0, 1},
    {L"DisableScriptScanning",         PrefValueType::Bool,  0, 1},
    {L"DisableArchiveScanning",        PrefValueType::Bool,  0, 1},
    {L"DisableRemovableDriveScanning", PrefValueType::Bool,  0, 1},
    {L"MAPSReporting",                 PrefValueType::UInt8, 0, 2},
    {L"SubmitSamplesConsent",          PrefValueType::UInt8, 0, 3},
    {L"PUAProtection",                 PrefValueType::UInt8, 0, 2},
    {L"EnableControlledFolderAccess",  PrefValueType::UInt8, 0, 2},
    {L"EnableNetworkProtection",       PrefValueType::UInt8, 0, 2},
    {L"ScanAvgCPULoadFactor",          PrefValueType::UInt8, 5, 100},
}};

[[nodiscard]] const PrefKeySpec* FindPrefKeySpec(std::wstring_view key) noexcept {
    for (const auto& spec : kAllowedPrefSpecs) {
        if (EqualsIgnoreCaseW(key, spec.name)) {
            return &spec;
        }
    }
    return nullptr;
}

[[nodiscard]] const wchar_t* ResolveExclusionParamName(std::wstring_view kind_str) noexcept {
    if (EqualsIgnoreCaseW(kind_str, L"path")) return L"ExclusionPath";
    if (EqualsIgnoreCaseW(kind_str, L"process")) return L"ExclusionProcess";
    if (EqualsIgnoreCaseW(kind_str, L"extension")) return L"ExclusionExtension";
    return nullptr;
}

[[nodiscard]] int ExecuteQueryAdminInProcess(const std::wstring& out_file) noexcept {
    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        std::vector<DefenderQuarantineItem> q_items;

        const std::wstring mp_cmd = ResolveMpCmdRunPath();
        if (!mp_cmd.empty()) {
            const std::wstring list_tmp = MakeTempFilePath(L"liteshell_qlist");
            if (!list_tmp.empty()) {
                DWORD exit_code = 0;
                std::wstring stdout_txt;
                const std::wstring args = std::format(L"-Restore -ListAll -Output {}", QuoteWin32Arg(list_tmp));
                (void)RunHiddenProcessCaptureOutput(mp_cmd, args, 20000, exit_code, stdout_txt);

                std::wstring file_txt;
                if (ReadUtf8FileToWide(list_tmp, file_txt) && !file_txt.empty()) {
                    ParseQuarantineListText(file_txt, q_items);
                } else if (!stdout_txt.empty()) {
                    ParseQuarantineListText(stdout_txt, q_items);
                }
                ::DeleteFileW(list_tmp.c_str());
            }
        }

        std::vector<std::wstring> ex_paths;
        std::vector<std::wstring> ex_procs;
        std::vector<std::wstring> ex_exts;
        if (auto svc = ConnectDefenderWmi()) {
            ComPtr<IWbemClassObject> pref_obj;
            if (QueryFirstWmiInstance(svc.Get(), L"MSFT_MpPreference", pref_obj)) {
                ex_paths = ReadWmiStringArray(pref_obj.Get(), L"ExclusionPath");
                ex_procs = ReadWmiStringArray(pref_obj.Get(), L"ExclusionProcess");
                ex_exts = ReadWmiStringArray(pref_obj.Get(), L"ExclusionExtension");
            }
        }

        auto sanitize_field = [](std::wstring_view s) {
            std::wstring out;
            out.reserve(s.size());
            for (wchar_t c : s) {
                if (c == L'\t' || c == L'\r' || c == L'\n') {
                    out.push_back(L' ');
                } else {
                    out.push_back(c);
                }
            }
            return out;
        };

        std::wstring payload;
        payload.append(L"OK\n");
        for (const auto& it : q_items) {
            payload.append(std::format(
                L"Q\t{}\t{}\t{}\t{}\t{}\n",
                sanitize_field(it.threat_name),
                sanitize_field(it.schema),
                sanitize_field(it.file_path),
                sanitize_field(it.raw_resource),
                sanitize_field(it.quarantine_time_utc)));
        }
        for (const auto& p : ex_paths) {
            payload.append(L"EP\t");
            payload.append(sanitize_field(p));
            payload.push_back(L'\n');
        }
        for (const auto& p : ex_procs) {
            payload.append(L"EPR\t");
            payload.append(sanitize_field(p));
            payload.push_back(L'\n');
        }
        for (const auto& e : ex_exts) {
            payload.append(L"EE\t");
            payload.append(sanitize_field(e));
            payload.push_back(L'\n');
        }

        return WriteWideAsUtf8File(out_file, payload) ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteSetPrefsBatchInProcess(
    const std::vector<DefenderPreferenceChange>& changes) noexcept {
    if (changes.empty()) {
        return kExitOk;
    }

    struct ValidatedPref {
        const PrefKeySpec* spec = nullptr;
        int32_t value = 0;
    };
    std::vector<ValidatedPref> validated;
    validated.reserve(changes.size());
    for (const auto& ch : changes) {
        const PrefKeySpec* spec = FindPrefKeySpec(ch.key);
        if (!spec || ch.value < spec->min_val || ch.value > spec->max_val) {
            return kExitError;
        }
        bool updated_existing = false;
        for (auto& existing : validated) {
            if (existing.spec == spec) {
                existing.value = ch.value;
                updated_existing = true;
                break;
            }
        }
        if (!updated_existing) {
            validated.push_back(ValidatedPref{spec, ch.value});
        }
    }
    if (validated.empty()) {
        return kExitOk;
    }

    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        auto svc = ConnectDefenderWmi();
        if (!svc) {
            return kExitError;
        }

        ScopedBstr cls_name(L"MSFT_MpPreference");
        ComPtr<IWbemClassObject> cls_obj;
        if (FAILED(svc->GetObject(cls_name.Get(), 0, nullptr, &cls_obj, nullptr)) || !cls_obj) {
            return kExitError;
        }
        ComPtr<IWbemClassObject> in_sig;
        if (FAILED(cls_obj->GetMethod(L"Set", 0, &in_sig, nullptr)) || !in_sig) {
            return kExitError;
        }
        ComPtr<IWbemClassObject> in_params;
        if (FAILED(in_sig->SpawnInstance(0, &in_params)) || !in_params) {
            return kExitError;
        }

        for (const auto& item : validated) {
            ScopedVariant val_var;
            if (item.spec->type == PrefValueType::Bool) {
                val_var.Mut().vt = VT_BOOL;
                val_var.Mut().boolVal = (item.value != 0) ? VARIANT_TRUE : VARIANT_FALSE;
            } else {
                val_var.Mut().vt = VT_UI1;
                val_var.Mut().bVal = static_cast<BYTE>(item.value);
            }
            if (FAILED(in_params->Put(item.spec->name, 0, &val_var.Mut(), 0))) {
                return kExitError;
            }
        }

        ScopedVariant force_var;
        force_var.Mut().vt = VT_BOOL;
        force_var.Mut().boolVal = VARIANT_TRUE;
        (void)in_params->Put(L"Force", 0, &force_var.Mut(), 0);

        ScopedBstr set_method(L"Set");
        ComPtr<IWbemClassObject> out_params;
        const HRESULT hr = svc->ExecMethod(
            cls_name.Get(), set_method.Get(), 0, nullptr, in_params.Get(), &out_params, nullptr);
        if (FAILED(hr)) {
            return (hr == WBEM_E_ACCESS_DENIED || hr == E_ACCESSDENIED) ? kExitTamperBlocked : kExitError;
        }

        // Verify readback to detect silent Tamper Protection reversion on any updated key!
        ComPtr<IWbemClassObject> pref_obj;
        if (QueryFirstWmiInstance(svc.Get(), L"MSFT_MpPreference", pref_obj)) {
            for (const auto& item : validated) {
                const int32_t actual = (item.spec->type == PrefValueType::Bool)
                    ? (ReadWmiBool(pref_obj.Get(), item.spec->name, false) ? 1 : 0)
                    : static_cast<int32_t>(ReadWmiUInt8(pref_obj.Get(), item.spec->name, 0));
                if (actual != item.value) {
                    return kExitTamperBlocked;
                }
            }
        }
        return kExitOk;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteSetPrefInProcess(std::wstring_view key, int32_t value) noexcept {
    try {
        std::vector<DefenderPreferenceChange> single;
        single.push_back(DefenderPreferenceChange{std::wstring(key), value});
        return ExecuteSetPrefsBatchInProcess(single);
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteModifyExclusionInProcess(
    std::wstring_view kind_str,
    bool add,
    const std::wstring& value) noexcept {
    const wchar_t* param_name = ResolveExclusionParamName(kind_str);
    if (!param_name || value.empty()) {
        return kExitError;
    }
    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        auto svc = ConnectDefenderWmi();
        if (!svc) {
            return kExitError;
        }
        const bool ok = InvokeMpPreferenceStringArrayMethod(
            svc.Get(), add ? L"Add" : L"Remove", param_name, value);
        return ok ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] std::wstring ExtractExcludableFilePath(std::wstring_view raw_path) {
    // Container files may look like "C:\dir\archive.zip->inner.exe"; exclude the outer archive path.
    const size_t arrow = raw_path.find(L"->");
    if (arrow != std::wstring_view::npos && arrow > 0) {
        return TrimWide(raw_path.substr(0, arrow));
    }
    return TrimWide(raw_path);
}

[[nodiscard]] int ExecuteRestoreFileInProcess(
    const std::wstring& file_path,
    bool also_exclude) noexcept {
    if (file_path.empty()) {
        return kExitError;
    }
    try {
        const std::wstring mp_cmd = ResolveMpCmdRunPath();
        if (mp_cmd.empty()) {
            return kExitError;
        }

        // CRITICAL ORDER: Add exclusion BEFORE restoring so Real-Time Protection does not
        // immediately re-quarantine the restored file within milliseconds!
        if (also_exclude) {
            const std::wstring excl_path = ExtractExcludableFilePath(file_path);
            if (!excl_path.empty()) {
                ScopedComInit com(COINIT_MULTITHREADED);
                if (auto svc = ConnectDefenderWmi()) {
                    (void)InvokeMpPreferenceStringArrayMethod(
                        svc.Get(), L"Add", L"ExclusionPath", excl_path);
                }
            }
        }

        DWORD exit_code = 1;
        std::wstring out_txt;
        const std::wstring args = std::format(L"-Restore -FilePath {}", QuoteWin32Arg(file_path));
        if (!RunHiddenProcessCaptureOutput(mp_cmd, args, 30000, exit_code, out_txt)) {
            return kExitError;
        }
        return (exit_code == 0) ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteRestoreNameInProcess(
    const std::wstring& threat_name,
    const std::wstring& also_exclude_path) noexcept {
    if (threat_name.empty()) {
        return kExitError;
    }
    try {
        const std::wstring mp_cmd = ResolveMpCmdRunPath();
        if (mp_cmd.empty()) {
            return kExitError;
        }
        if (!also_exclude_path.empty()) {
            const std::wstring excl_path = ExtractExcludableFilePath(also_exclude_path);
            if (!excl_path.empty()) {
                ScopedComInit com(COINIT_MULTITHREADED);
                if (auto svc = ConnectDefenderWmi()) {
                    (void)InvokeMpPreferenceStringArrayMethod(
                        svc.Get(), L"Add", L"ExclusionPath", excl_path);
                }
            }
        }
        DWORD exit_code = 1;
        std::wstring out_txt;
        const std::wstring args = std::format(L"-Restore -Name {}", QuoteWin32Arg(threat_name));
        if (!RunHiddenProcessCaptureOutput(mp_cmd, args, 30000, exit_code, out_txt)) {
            return kExitError;
        }
        return (exit_code == 0) ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteRestoreAllInProcess() noexcept {
    try {
        const std::wstring mp_cmd = ResolveMpCmdRunPath();
        if (mp_cmd.empty()) {
            return kExitError;
        }
        DWORD exit_code = 1;
        std::wstring out_txt;
        if (!RunHiddenProcessCaptureOutput(mp_cmd, L"-Restore -All", 60000, exit_code, out_txt)) {
            return kExitError;
        }
        return (exit_code == 0) ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] int ExecuteCancelScanInProcess() noexcept {
    try {
        const std::wstring mp_cmd = ResolveMpCmdRunPath();
        if (mp_cmd.empty()) {
            return kExitError;
        }
        DWORD exit_code = 1;
        std::wstring out_txt;
        if (!RunHiddenProcessCaptureOutput(mp_cmd, L"-Scan -Cancel", 15000, exit_code, out_txt)) {
            return kExitError;
        }
        return (exit_code == 0) ? kExitOk : kExitError;
    } catch (...) {
        return kExitError;
    }
}

[[nodiscard]] DefenderOpResult RunElevatedSelfDefenderOp(
    const std::wstring& params,
    DWORD timeout_ms = 30000) noexcept {
    DefenderOpResult res{};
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
        res.ok = (wait_r == WAIT_OBJECT_0 && exit_code == kExitOk);
        res.tamper_blocked = (wait_r == WAIT_OBJECT_0 && exit_code == kExitTamperBlocked);
        return res;
    } catch (...) {
        return res;
    }
}

[[nodiscard]] DefenderOpResult RunMpCmdRunScanInternal(
    const std::wstring& args,
    DWORD timeout_ms) noexcept {
    DefenderOpResult res{};
    const std::wstring mp_cmd = ResolveMpCmdRunPath();
    if (mp_cmd.empty()) {
        return res;
    }
    DWORD exit_code = 1;
    std::wstring out_txt;
    if (!RunHiddenProcessCaptureOutput(mp_cmd, args, timeout_ms, exit_code, out_txt)) {
        res.exit_code = static_cast<int32_t>(exit_code);
        return res;
    }
    res.exit_code = static_cast<int32_t>(exit_code);
    // MpCmdRun -Scan returns 0 (clean) or 2 (threats found / remediation needed).
    res.ok = (exit_code == 0 || exit_code == 2);
    res.message = TrimWide(out_txt);
    return res;
}

// ============================================================================
// Windows SecurityHealthService COM Broker helpers (Medium-IL, no UAC)
// Uses the same IDashboard / Shield Broker interfaces consumed by
// SecurityHealthSystray.exe (SecurityHealthSSO.dll) and SecHealthUI.
// ============================================================================

struct SecurityHealthPillarStatusWire {
    uint32_t status_code = 0;
    uint32_t health = 0;  // 0=None, 1=Unknown, 2=Good, 3=Info/Snoozed, 4=Warning, 5=Error
};

static constexpr GUID kClsidDashboardBroker = {
    0x3cd3ca1e, 0x2232, 0x4bbf, {0xa7, 0x33, 0x18, 0xb7, 0x00, 0x40, 0x9d, 0xa0}};
static constexpr GUID kIidDashboard = {
    0xd71bece8, 0x17b8, 0x4636, {0x83, 0x2c, 0xd0, 0x10, 0xd4, 0xf8, 0x47, 0xf7}};

static constexpr GUID kClsidHardwareShieldBroker = {
    0x88866959, 0x07b0, 0x4ed8, {0x8e, 0xf5, 0x54, 0xbc, 0x74, 0x43, 0xd2, 0x8c}};
static constexpr GUID kIidHardwareShield = {
    0x691a559c, 0xb632, 0x48ab, {0x83, 0x92, 0x21, 0xd7, 0xab, 0x15, 0x00, 0x50}};
static constexpr GUID kIidHardwareShield3 = {
    0x136fecc8, 0x05c4, 0x4dea, {0xac, 0x27, 0x4c, 0x06, 0x66, 0xc2, 0x03, 0x20}};

static constexpr GUID kClsidAccountProtectionBroker = {
    0x5ffab5c8, 0x9a36, 0x4b65, {0x9f, 0xc6, 0xfb, 0x69, 0xf4, 0x51, 0xf9, 0x9c}};
static constexpr GUID kIidAccountProtectionShield = {
    0x9a7cfd38, 0xcfe9, 0x403b, {0xa3, 0xc0, 0x95, 0x05, 0x82, 0xf0, 0x35, 0xc3}};

static constexpr GUID kClsidAppAndBrowserBroker = {
    0x8e67b5c5, 0xbad3, 0x4263, {0x9f, 0x80, 0xf7, 0x69, 0xd5, 0x08, 0x84, 0xf7}};
static constexpr GUID kIidAppAndBrowserShield = {
    0xc21f4dcd, 0x8aa1, 0x4fa9, {0xb1, 0x15, 0xd3, 0x1a, 0xe2, 0xf2, 0x24, 0x4b}};

static constexpr GUID kClsidDefenderPuaBroker = {
    0x45f2c32f, 0xed16, 0x4c94, {0x84, 0x93, 0xd7, 0x2e, 0xf9, 0x3a, 0x05, 0x1b}};
static constexpr GUID kIidDefenderPuaShield = {
    0x449b0374, 0xc726, 0x4ca0, {0xbd, 0xa4, 0x7b, 0xc1, 0xac, 0x20, 0x17, 0x54}};

static constexpr GUID kClsidDefenderBroker = {
    0x6ced0daa, 0x4cde, 0x49c9, {0xba, 0x3a, 0xae, 0x16, 0x3d, 0xc3, 0xd7, 0xaf}};
static constexpr GUID kIidDefenderShield = {
    0xff986ead, 0xf547, 0x477f, {0x8f, 0x40, 0x2d, 0xcc, 0xad, 0x2d, 0x76, 0xc0}};

static constexpr GUID kClsidDataProtectionBroker = {
    0xc8dff91d, 0xb243, 0x4797, {0xba, 0xe6, 0xc4, 0x61, 0xb6, 0x5e, 0xde, 0xd3}};
static constexpr GUID kIidDataProtectionShield = {
    0x6ee9fd33, 0x75be, 0x4cf0, {0xbf, 0x70, 0x3b, 0xb7, 0xb7, 0x0c, 0xec, 0x6b}};

// Exact wire layout of SecurityHealthCore!Shield_CloudBackupProviderInfo (0x50 bytes).
struct ShieldCloudBackupProviderInfoWire {
    uint32_t flags_or_type;
    GUID provider_id;
    LPWSTR str1;
    LPWSTR str2;
    LPWSTR str3;
    LPWSTR str4;
    LPWSTR str5;
    uint32_t u1;
    uint32_t u2;
    uint32_t u3;
    uint32_t pad;
};
static_assert(offsetof(ShieldCloudBackupProviderInfoWire, provider_id) == 0x04);
static_assert(offsetof(ShieldCloudBackupProviderInfoWire, str1) == 0x18);
static_assert(sizeof(ShieldCloudBackupProviderInfoWire) == 0x50);

void FreeCloudBackupProviderInfo(ShieldCloudBackupProviderInfoWire* info) noexcept {
    if (!info) {
        return;
    }
    ::CoTaskMemFree(info->str1);
    ::CoTaskMemFree(info->str2);
    ::CoTaskMemFree(info->str3);
    ::CoTaskMemFree(info->str4);
    ::CoTaskMemFree(info->str5);
    ::CoTaskMemFree(info);
}

constexpr uint32_t kComNumMethodsUnqueried = 0u;
constexpr uint32_t kComNumMethodsAbsent = 0xFFFFFFFEu;
constexpr uint32_t kComNumMethodsTransientError = 0xFFFFFFFFu;
std::atomic<bool> g_security_health_com_faulted{false};

[[nodiscard]] uint32_t QueryComInterfaceNumMethodsFromRegistry(const GUID& iid) noexcept {
    wchar_t guid_buf[64]{};
    const int guid_len = ::StringFromGUID2(iid, guid_buf, static_cast<int>(std::size(guid_buf)));
    if (guid_len <= 1) {
        return kComNumMethodsTransientError;
    }

    wchar_t subkey[128]{};
    const int written = ::swprintf_s(subkey, L"Interface\\%s\\NumMethods", guid_buf);
    if (written <= 0) {
        return kComNumMethodsTransientError;
    }

    DWORD type = 0;
    wchar_t val_buf[32]{};
    DWORD cb = sizeof(val_buf);
    const LSTATUS st = ::RegGetValueW(
        HKEY_CLASSES_ROOT,
        subkey,
        nullptr,
        RRF_RT_REG_SZ | RRF_RT_REG_DWORD,
        &type,
        val_buf,
        &cb);
    if (st == ERROR_FILE_NOT_FOUND || st == ERROR_PATH_NOT_FOUND) {
        return kComNumMethodsAbsent;
    }
    if (st != ERROR_SUCCESS) {
        return kComNumMethodsTransientError;
    }

    unsigned long parsed = 0;
    if (type == REG_DWORD && cb >= sizeof(DWORD)) {
        DWORD dw = 0;
        std::memcpy(&dw, val_buf, sizeof(dw));
        parsed = dw;
    } else if (type == REG_SZ) {
        val_buf[std::size(val_buf) - 1] = L'\0';
        if (val_buf[0] < L'0' || val_buf[0] > L'9') {
            return kComNumMethodsAbsent;
        }
        wchar_t* end = nullptr;
        parsed = ::wcstoul(val_buf, &end, 10);
        if (end == val_buf || *end != L'\0') {
            return kComNumMethodsAbsent;
        }
    } else {
        return kComNumMethodsAbsent;
    }

    if (parsed < 3ul || parsed > 4096ul) {
        return kComNumMethodsAbsent;
    }
    return static_cast<uint32_t>(parsed);
}

[[nodiscard]] bool ValidateSecurityHealthComSlot(const GUID& iid, size_t slot) noexcept {
    if (slot < 3u) {
        return false;
    }

    static constexpr std::array<const GUID*, 8> kKnownIids = {{
        &kIidDashboard,
        &kIidHardwareShield,
        &kIidHardwareShield3,
        &kIidAccountProtectionShield,
        &kIidAppAndBrowserShield,
        &kIidDefenderPuaShield,
        &kIidDefenderShield,
        &kIidDataProtectionShield,
    }};
    static std::array<std::atomic<uint32_t>, 8> s_cached_num_methods{};
    static std::array<std::atomic<bool>, 8> s_logged_mismatch{};

    size_t idx = kKnownIids.size();
    for (size_t i = 0; i < kKnownIids.size(); ++i) {
        if (::IsEqualGUID(*kKnownIids[i], iid)) {
            idx = i;
            break;
        }
    }

    uint32_t num_methods = kComNumMethodsTransientError;
    if (idx < kKnownIids.size()) {
        num_methods = s_cached_num_methods[idx].load(std::memory_order_acquire);
        if (num_methods == kComNumMethodsUnqueried) {
            num_methods = QueryComInterfaceNumMethodsFromRegistry(iid);
            if (num_methods != kComNumMethodsTransientError) {
                s_cached_num_methods[idx].store(num_methods, std::memory_order_release);
            }
        }
    } else {
        num_methods = QueryComInterfaceNumMethodsFromRegistry(iid);
    }

    // Only fail closed when NumMethods is explicitly registered and proves slot is out-of-bounds.
    // If the optional NumMethods key is absent or transiently unreadable (e.g. servicing/PackagedCom),
    // fall through to the SEH guard rather than breaking working COM interfaces.
    if (num_methods == kComNumMethodsAbsent || num_methods == kComNumMethodsTransientError) {
        return true;
    }

    if (slot >= num_methods) {
        if (idx < kKnownIids.size() &&
            !s_logged_mismatch[idx].exchange(true, std::memory_order_acq_rel)) {
            try {
                wchar_t guid_buf[64]{};
                (void)::StringFromGUID2(iid, guid_buf, static_cast<int>(std::size(guid_buf)));
                LS_LOG_WARN(
                    "Defender",
                    "SecurityHealth COM slot out of bounds (iid={} slot={} num_methods={})",
                    WideToUtf8(guid_buf),
                    slot,
                    num_methods);
            } catch (...) {
            }
        }
        return false;
    }
    return true;
}

[[nodiscard]] LONG FilterSecurityHealthComException(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_DATATYPE_MISALIGNMENT:
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            return EXCEPTION_EXECUTE_HANDLER;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
    }
}

template <typename FnPtr, typename... Args>
[[nodiscard]] __declspec(noinline) HRESULT InvokeSecurityHealthComSlotSeh(
    IUnknown* obj,
    size_t slot,
    DWORD& out_exception_code,
    Args... args) noexcept {
    static_assert((std::is_trivially_destructible_v<Args> && ...));
    __try {
        void* const volatile* vtbl =
            *reinterpret_cast<void* const volatile* const volatile*>(obj);
        if (!vtbl) {
            return E_POINTER;
        }
        void* fn_raw = vtbl[slot];
        if (!fn_raw) {
            return E_NOTIMPL;
        }
        return reinterpret_cast<FnPtr>(fn_raw)(obj, args...);
    } __except (FilterSecurityHealthComException(::GetExceptionCode())) {
        out_exception_code = ::GetExceptionCode();
        return E_UNEXPECTED;
    }
}

template <typename FnPtr, typename... Args>
[[nodiscard]] HRESULT InvokeSecurityHealthComSlot(
    IUnknown* obj,
    const GUID& iid,
    size_t slot,
    Args... args) noexcept {
    if (!obj || g_security_health_com_faulted.load(std::memory_order_acquire)) {
        return E_ABORT;
    }
    if (!ValidateSecurityHealthComSlot(iid, slot)) {
        return E_NOINTERFACE;
    }
    DWORD exc_code = 0;
    const HRESULT hr = InvokeSecurityHealthComSlotSeh<FnPtr>(obj, slot, exc_code, args...);
    if (exc_code != 0u && !g_security_health_com_faulted.exchange(true, std::memory_order_acq_rel)) {
        try {
            wchar_t guid_buf[64]{};
            (void)::StringFromGUID2(iid, guid_buf, static_cast<int>(std::size(guid_buf)));
            LS_LOG_WARN(
                "Defender",
                "SecurityHealth COM call tripped SEH guard (iid={} slot={} exc=0x{:08X}); "
                "disabling SecurityHealth COM for this session",
                WideToUtf8(guid_buf),
                slot,
                static_cast<uint32_t>(exc_code));
        } catch (...) {
        }
    }
    return hr;
}

enum class WarningDismissState : uint8_t {
    NotDismissible = 0,
    Dismissible = 1,
    AlreadyDismissed = 2,
};

using FnShieldGetIsWarningStateDismissed = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, BOOL*);

[[nodiscard]] WarningDismissState QueryWarningDismissState(
    IUnknown* broker,
    const GUID& iid,
    size_t is_dismissed_slot,
    uint32_t status_code) noexcept {
    if (!broker) {
        return WarningDismissState::NotDismissible;
    }
    BOOL dismissed = FALSE;
    const HRESULT hr = InvokeSecurityHealthComSlot<FnShieldGetIsWarningStateDismissed>(
        broker, iid, is_dismissed_slot, status_code, &dismissed);
    if (FAILED(hr)) {
        return WarningDismissState::NotDismissible;
    }
    return (dismissed != FALSE)
        ? WarningDismissState::AlreadyDismissed
        : WarningDismissState::Dismissible;
}

[[nodiscard]] SecurityHealthSeverity MapNativeHealthSeverity(uint32_t raw_health) noexcept {
    switch (raw_health) {
        case 2:  return SecurityHealthSeverity::Healthy;
        case 3:  return SecurityHealthSeverity::Info;
        case 4:  return SecurityHealthSeverity::Warning;
        case 5:  return SecurityHealthSeverity::Error;
        default: return SecurityHealthSeverity::Unknown;
    }
}

[[nodiscard]] bool IsAlertHealth(uint32_t raw_health) noexcept {
    return raw_health == 4u || raw_health == 5u;
}

// Exact set from SecurityHealthCore!ShieldProvider::IsDeviceWideWarningState:
// these dismissals are persisted machine-wide under HKLM and require admin (UAC).
[[nodiscard]] constexpr bool IsDeviceWideWarningStateCode(uint32_t code) noexcept {
    switch (code) {
        case 11u: case 12u: case 13u: case 14u: case 15u: case 16u: case 17u:
        case 21u: case 22u:
        case 36u: case 37u: case 38u: case 39u: case 40u: case 41u: case 42u: case 43u: case 44u:
        case 49u:
        case 2000u: case 2004u: case 2009u: case 2014u: case 2016u: case 2018u: case 2020u:
        case 2024u: case 2026u: case 2030u: case 2032u: case 2037u: case 2038u: case 2042u:
        case 3001u:
            return true;
        default:
            return false;
    }
}

void AppendUniqueSecurityAlert(
    std::vector<SecurityHealthAlert>& alerts,
    const SecurityHealthAlert& candidate) {
    for (auto& existing : alerts) {
        if (existing.pillar == candidate.pillar &&
            existing.status_code == candidate.status_code &&
            EqualsIgnoreCaseW(existing.provider_name, candidate.provider_name)) {
            if (static_cast<uint8_t>(candidate.severity) >
                static_cast<uint8_t>(existing.severity)) {
                existing.severity = candidate.severity;
            }
            existing.dismissible = existing.dismissible || candidate.dismissible;
            existing.dismiss_requires_elevation =
                existing.dismiss_requires_elevation || candidate.dismiss_requires_elevation;
            return;
        }
    }
    alerts.push_back(candidate);
}

[[nodiscard]] constexpr bool IsThirdPartyAvStatusCode(uint32_t code) noexcept {
    // Verified against SecurityHealthCore!ThreatProtectionShield::DetermineProductStatus
    // and GetPillarStatusEx:
    //   54 (0x36)..84 (0x54): per-product status & substatus combinations
    //   86 (0x56)..89 (0x59): single/multi product warning & error aggregates
    //   143 (0x8F): third-party AV status unknown
    return (code >= 54u && code <= 84u) || (code >= 86u && code <= 89u) || code == 143u;
}

[[nodiscard]] constexpr bool IsDefenderThreatOrRebootStatusCode(uint32_t code) noexcept {
    return code == 6u || code == 22u || code == 9u || code == 137u;
}

[[nodiscard]] AntivirusProductState MapWscProductState(WSC_SECURITY_PRODUCT_STATE raw) noexcept {
    switch (raw) {
        case WSC_SECURITY_PRODUCT_STATE_ON:      return AntivirusProductState::On;
        case WSC_SECURITY_PRODUCT_STATE_OFF:     return AntivirusProductState::Off;
        case WSC_SECURITY_PRODUCT_STATE_SNOOZED: return AntivirusProductState::Snoozed;
        case WSC_SECURITY_PRODUCT_STATE_EXPIRED: return AntivirusProductState::Expired;
        default:                                 return AntivirusProductState::Unknown;
    }
}

[[nodiscard]] AntivirusSignatureState MapWscSignatureState(WSC_SECURITY_SIGNATURE_STATUS raw) noexcept {
    switch (raw) {
        case WSC_SECURITY_PRODUCT_UP_TO_DATE:  return AntivirusSignatureState::UpToDate;
        case WSC_SECURITY_PRODUCT_OUT_OF_DATE: return AntivirusSignatureState::OutOfDate;
        default:                               return AntivirusSignatureState::Unknown;
    }
}

[[nodiscard]] AntivirusSubstatus MapWscSubstatus(WSC_SECURITY_PRODUCT_SUBSTATUS raw) noexcept {
    switch (raw) {
        case WSC_SECURITY_PRODUCT_SUBSTATUS_NO_ACTION:          return AntivirusSubstatus::NoAction;
        case WSC_SECURITY_PRODUCT_SUBSTATUS_ACTION_RECOMMENDED: return AntivirusSubstatus::ActionRecommended;
        case WSC_SECURITY_PRODUCT_SUBSTATUS_ACTION_NEEDED:      return AntivirusSubstatus::ActionNeeded;
        case WSC_SECURITY_PRODUCT_SUBSTATUS_NOT_SET:
        default:                                                return AntivirusSubstatus::NotSet;
    }
}

[[nodiscard]] bool IsBuiltInDefenderWscProduct(
    std::wstring_view remediation_path,
    std::wstring_view product_guid) noexcept {
    if (StartsWithIgnoreCaseW(remediation_path, L"windowsdefender://")) {
        return true;
    }
    return EqualsIgnoreCaseW(product_guid, L"{D68DDC3A-831F-4fae-9E44-DA132C1ACF46}");
}

[[nodiscard]] uint8_t ThirdPartyStateSortRank(AntivirusProductState state) noexcept {
    switch (state) {
        case AntivirusProductState::On:      return 0;
        case AntivirusProductState::Snoozed: return 1;
        case AntivirusProductState::Expired: return 2;
        case AntivirusProductState::Off:     return 3;
        default:                             return 4;
    }
}

void QueryWscThirdPartyAntivirus(DefenderStatusSnapshot& snap) noexcept {
    try {
        ComPtr<IWSCProductList> list;
        if (FAILED(::CoCreateInstance(
                __uuidof(WSCProductList),
                nullptr,
                CLSCTX_INPROC_SERVER,
                __uuidof(IWSCProductList),
                reinterpret_cast<void**>(list.ReleaseAndGetAddressOf()))) ||
            !list) {
            return;
        }
        if (FAILED(list->Initialize(WSC_SECURITY_PROVIDER_ANTIVIRUS))) {
            return;
        }
        snap.wsc_queried = true;

        LONG count = 0;
        if (FAILED(list->get_Count(&count)) || count <= 0) {
            return;
        }

        auto take_bstr = [](BSTR b) -> std::wstring {
            if (!b) return {};
            std::wstring out(b, ::SysStringLen(b));
            ::SysFreeString(b);
            return TrimWide(out);
        };

        const ULONG limit = static_cast<ULONG>((std::min<LONG>)(count, 32));
        for (ULONG i = 0; i < limit; ++i) {
            ComPtr<IWscProduct> prod;
            if (FAILED(list->get_Item(i, prod.ReleaseAndGetAddressOf())) || !prod) {
                continue;
            }

            BSTR b_name = nullptr;
            BSTR b_path = nullptr;
            BSTR b_guid = nullptr;
            (void)prod->get_ProductName(&b_name);
            (void)prod->get_RemediationPath(&b_path);
            (void)prod->get_ProductGuid(&b_guid);

            std::wstring name = take_bstr(b_name);
            std::wstring rem_path = take_bstr(b_path);
            std::wstring guid = take_bstr(b_guid);

            if (IsBuiltInDefenderWscProduct(rem_path, guid)) {
                continue;
            }

            ThirdPartyAntivirusProduct item{};
            item.display_name = std::move(name);
            item.product_guid = std::move(guid);
            item.remediation_path = std::move(rem_path);

            WSC_SECURITY_PRODUCT_STATE raw_state = WSC_SECURITY_PRODUCT_STATE_OFF;
            if (SUCCEEDED(prod->get_ProductState(&raw_state))) {
                item.state = MapWscProductState(raw_state);
            }
            WSC_SECURITY_SIGNATURE_STATUS raw_sig = WSC_SECURITY_PRODUCT_UP_TO_DATE;
            if (SUCCEEDED(prod->get_SignatureStatus(&raw_sig))) {
                item.signature_state = MapWscSignatureState(raw_sig);
            }
            BOOL is_def = FALSE;
            if (SUCCEEDED(prod->get_ProductIsDefault(&is_def))) {
                item.is_default = (is_def != FALSE);
            }

            ComPtr<IWscProduct2> prod2;
            if (SUCCEEDED(prod.As(&prod2)) && prod2) {
                WSC_SECURITY_PRODUCT_SUBSTATUS sub = WSC_SECURITY_PRODUCT_SUBSTATUS_NOT_SET;
                if (SUCCEEDED(prod2->get_AntivirusScanSubstatus(&sub))) {
                    item.scan_substatus = MapWscSubstatus(sub);
                }
                sub = WSC_SECURITY_PRODUCT_SUBSTATUS_NOT_SET;
                if (SUCCEEDED(prod2->get_AntivirusSettingsSubstatus(&sub))) {
                    item.settings_substatus = MapWscSubstatus(sub);
                }
                sub = WSC_SECURITY_PRODUCT_SUBSTATUS_NOT_SET;
                if (SUCCEEDED(prod2->get_AntivirusProtectionUpdateSubstatus(&sub))) {
                    item.updates_substatus = MapWscSubstatus(sub);
                }
            }

            ComPtr<IWscProduct3> prod3;
            if (SUCCEEDED(prod.As(&prod3)) && prod3) {
                DWORD days = 0;
                if (SUCCEEDED(prod3->get_AntivirusDaysUntilExpired(&days)) &&
                    days > 0u && days < 36500u) {
                    item.days_until_expired = days;
                }
            }

            snap.third_party_antivirus_products.push_back(std::move(item));
        }

        std::stable_sort(
            snap.third_party_antivirus_products.begin(),
            snap.third_party_antivirus_products.end(),
            [](const ThirdPartyAntivirusProduct& a, const ThirdPartyAntivirusProduct& b) {
                const uint8_t ra = ThirdPartyStateSortRank(a.state);
                const uint8_t rb = ThirdPartyStateSortRank(b.state);
                if (ra != rb) return ra < rb;
                if (a.is_default != b.is_default) return a.is_default;
                return a.display_name < b.display_name;
            });
    } catch (...) {
    }
}

[[nodiscard]] DWORD QueryDefenderPassiveModeRegistry() noexcept {
    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(
            HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows Defender",
            0,
            KEY_QUERY_VALUE | KEY_WOW64_64KEY,
            &hkey) != ERROR_SUCCESS) {
        return 0u;
    }
    DWORD val = 0u;
    DWORD type = 0u;
    DWORD cb = sizeof(val);
    const LONG rc = ::RegQueryValueExW(
        hkey, L"PassiveMode", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb);
    ::RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS && type == REG_DWORD) ? val : 0u;
}

void ResolveDefenderOperatingMode(DefenderStatusSnapshot& snap) noexcept {
    if (snap.third_party_antivirus_products.empty()) {
        snap.third_party_av_detected = false;
        snap.operating_mode = DefenderOperatingMode::Active;
        return;
    }

    const bool has_active_third_party = std::any_of(
        snap.third_party_antivirus_products.begin(),
        snap.third_party_antivirus_products.end(),
        [](const ThirdPartyAntivirusProduct& p) {
            return p.state == AntivirusProductState::On ||
                   p.state == AntivirusProductState::Snoozed;
        });

    const bool is_am_normal = EqualsIgnoreCaseW(snap.am_running_mode, L"Normal");
    const bool is_am_passive =
        ContainsIgnoreCaseW(snap.am_running_mode, L"Passive") ||
        EqualsIgnoreCaseW(snap.am_running_mode, L"EDR Block Mode");
    const bool is_am_disabled =
        EqualsIgnoreCaseW(snap.am_running_mode, L"Disabled") ||
        EqualsIgnoreCaseW(snap.am_running_mode, L"Not running");

    const DWORD reg_passive = QueryDefenderPassiveModeRegistry();
    const bool defender_is_primary_active =
        snap.service_running &&
        snap.query_succeeded &&
        (is_am_normal ||
         (snap.am_running_mode.empty() &&
          reg_passive == 0u &&
          (snap.antivirus_enabled || snap.antispyware_enabled || snap.realtime_protection_enabled)));

    snap.third_party_av_detected = has_active_third_party || !defender_is_primary_active;
    if (!snap.third_party_av_detected) {
        snap.operating_mode = DefenderOperatingMode::Active;
        return;
    }

    if (!snap.service_running || !snap.query_succeeded || is_am_disabled) {
        snap.operating_mode = DefenderOperatingMode::Disabled;
        return;
    }

    if (is_am_passive || reg_passive != 0u ||
        snap.antivirus_enabled || snap.antispyware_enabled) {
        snap.operating_mode = DefenderOperatingMode::Passive;
    } else {
        snap.operating_mode = DefenderOperatingMode::Disabled;
    }
}

[[nodiscard]] bool DeriveThirdPartyProductAlert(
    const ThirdPartyAntivirusProduct& p,
    uint32_t& out_code,
    SecurityHealthSeverity& out_sev) noexcept {
    // Follows SecurityHealthCore!ThreatProtectionShield::DetermineProductStatus precedence.
    if (p.state == AntivirusProductState::Off) {
        out_code = 54u;  // 0x36
        out_sev = SecurityHealthSeverity::Error;
        return true;
    }
    if (p.state == AntivirusProductState::Expired) {
        out_code = 55u;  // 0x37
        out_sev = SecurityHealthSeverity::Error;
        return true;
    }
    if (p.signature_state == AntivirusSignatureState::OutOfDate) {
        out_code = 56u;  // 0x38
        out_sev = SecurityHealthSeverity::Error;
        return true;
    }
    if (p.state == AntivirusProductState::Snoozed) {
        out_code = 57u;  // 0x39
        out_sev = SecurityHealthSeverity::Warning;
        return true;
    }
    if (p.days_until_expired > 0u) {
        out_code = 58u;  // 0x3A
        out_sev = SecurityHealthSeverity::Warning;
        return true;
    }

    const bool scan_err = (p.scan_substatus == AntivirusSubstatus::ActionNeeded);
    const bool set_err = (p.settings_substatus == AntivirusSubstatus::ActionNeeded);
    const bool upd_err = (p.updates_substatus == AntivirusSubstatus::ActionNeeded);
    const bool scan_rec = (p.scan_substatus == AntivirusSubstatus::ActionRecommended);
    const bool set_rec = (p.settings_substatus == AntivirusSubstatus::ActionRecommended);
    const bool upd_rec = (p.updates_substatus == AntivirusSubstatus::ActionRecommended);

    const int issue_count =
        (scan_err || scan_rec ? 1 : 0) +
        (set_err || set_rec ? 1 : 0) +
        (upd_err || upd_rec ? 1 : 0);
    if (issue_count == 0) {
        return false;
    }
    if (scan_err || set_err || upd_err) {
        out_sev = SecurityHealthSeverity::Error;
        if (issue_count > 1) {
            out_code = 69u;  // 0x45: multiple sub-pillars with action needed
        } else if (scan_err) {
            out_code = 60u;  // 0x3C
        } else if (set_err) {
            out_code = 62u;  // 0x3E
        } else {
            out_code = 64u;  // 0x40
        }
        return true;
    }
    out_sev = SecurityHealthSeverity::Warning;
    if (issue_count > 1) {
        out_code = 65u;  // 0x41: multiple sub-pillars with action recommended
    } else if (scan_rec) {
        out_code = 59u;  // 0x3B
    } else if (set_rec) {
        out_code = 61u;  // 0x3D
    } else {
        out_code = 63u;  // 0x3F
    }
    return true;
}

[[nodiscard]] bool EmitThirdPartyAlertsFromWsc(
    const DefenderStatusSnapshot& snap,
    std::vector<SecurityHealthAlert>& out_alerts) {
    if (snap.third_party_antivirus_products.empty()) {
        return false;
    }
    const bool has_any_on = std::any_of(
        snap.third_party_antivirus_products.begin(),
        snap.third_party_antivirus_products.end(),
        [](const ThirdPartyAntivirusProduct& p) {
            return p.state == AntivirusProductState::On;
        });

    bool emitted = false;
    for (const auto& prod : snap.third_party_antivirus_products) {
        // Matches SecurityHealthCore!ThreatProtectionShield::GetPillarStatusEx:
        // ignore turned-off secondary products when another third-party AV is actively On.
        if (has_any_on && prod.state == AntivirusProductState::Off) {
            continue;
        }
        uint32_t code = 0u;
        SecurityHealthSeverity sev = SecurityHealthSeverity::Warning;
        if (DeriveThirdPartyProductAlert(prod, code, sev)) {
            SecurityHealthAlert alert{};
            alert.pillar = SecurityHealthPillar::VirusAndThreat;
            alert.severity = sev;
            alert.status_code = code;
            alert.dismissible = false;
            alert.provider_name = prod.display_name;
            AppendUniqueSecurityAlert(out_alerts, alert);
            emitted = true;
        }
    }
    return emitted;
}

void FinalizeWscFallbackAlerts(DefenderStatusSnapshot& snap) noexcept {
    if (!snap.third_party_av_detected) {
        return;
    }
    snap.overall_security_health = SecurityHealthSeverity::Healthy;
    if (EmitThirdPartyAlertsFromWsc(snap, snap.security_health_alerts)) {
        for (const auto& alert : snap.security_health_alerts) {
            if (static_cast<uint8_t>(alert.severity) >
                static_cast<uint8_t>(snap.overall_security_health)) {
                snap.overall_security_health = alert.severity;
            }
        }
        std::stable_sort(
            snap.security_health_alerts.begin(),
            snap.security_health_alerts.end(),
            [](const SecurityHealthAlert& a, const SecurityHealthAlert& b) {
                return static_cast<uint8_t>(a.severity) > static_cast<uint8_t>(b.severity);
            });
    }
}

void QueryHardwareSubAlerts(
    const SecurityHealthPillarStatusWire& pillar_st,
    std::vector<SecurityHealthAlert>& out_alerts,
    bool& out_filtered_dismissed) noexcept {
    ComPtr<IUnknown> hw;
    if (FAILED(::CoCreateInstance(
            kClsidHardwareShieldBroker,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            kIidHardwareShield,
            reinterpret_cast<void**>(hw.ReleaseAndGetAddressOf()))) ||
        !hw) {
        SecurityHealthAlert fallback{};
        fallback.pillar = SecurityHealthPillar::DeviceSecurity;
        fallback.severity = MapNativeHealthSeverity(pillar_st.health);
        fallback.status_code = pillar_st.status_code;
        fallback.dismissible = false;
        AppendUniqueSecurityAlert(out_alerts, fallback);
        return;
    }

    auto emit_if_active = [&](const SecurityHealthPillarStatusWire& st) noexcept {
        const WarningDismissState ds =
            QueryWarningDismissState(hw.Get(), kIidHardwareShield, 6, st.status_code);
        if (ds == WarningDismissState::AlreadyDismissed) {
            out_filtered_dismissed = true;
            return;
        }
        SecurityHealthAlert alert{};
        alert.pillar = SecurityHealthPillar::DeviceSecurity;
        alert.severity = MapNativeHealthSeverity(st.health);
        alert.status_code = st.status_code;
        alert.dismissible = (ds == WarningDismissState::Dismissible);
        alert.dismiss_requires_elevation =
            alert.dismissible && IsDeviceWideWarningStateCode(st.status_code);
        AppendUniqueSecurityAlert(out_alerts, alert);
    };

    bool found_sub = false;
    ComPtr<IUnknown> hw3;
    if (SUCCEEDED(hw->QueryInterface(
            kIidHardwareShield3,
            reinterpret_cast<void**>(hw3.ReleaseAndGetAddressOf()))) &&
        hw3) {
        using FnGetSubPillar =
            HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, SecurityHealthPillarStatusWire*);
        static constexpr std::array<uint32_t, 7> kHardwareSubMasks = {
            0x01u,  // SecureBoot
            0x02u,  // SecurityProcessor (TPM)
            0x04u,  // CoreIsolation (HVCI / KCET)
            0x08u,  // DataEncryption
            0x10u,  // PlatformResiliency
            0x20u,  // SystemGuard
            0x40u,  // LsaPpl
        };
        for (const uint32_t mask : kHardwareSubMasks) {
            SecurityHealthPillarStatusWire sub{};
            if (SUCCEEDED(InvokeSecurityHealthComSlot<FnGetSubPillar>(
                    hw3.Get(), kIidHardwareShield3, 44, mask, &sub)) &&
                IsAlertHealth(sub.health)) {
                emit_if_active(sub);
                found_sub = true;
            }
        }
    }

    if (!found_sub) {
        emit_if_active(pillar_st);
    }
}

void QueryAccountProtectionSubAlerts(
    const SecurityHealthPillarStatusWire& pillar_st,
    std::vector<SecurityHealthAlert>& out_alerts,
    bool& out_filtered_dismissed) noexcept {
    ComPtr<IUnknown> acct;
    if (FAILED(::CoCreateInstance(
            kClsidAccountProtectionBroker,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            kIidAccountProtectionShield,
            reinterpret_cast<void**>(acct.ReleaseAndGetAddressOf()))) ||
        !acct) {
        SecurityHealthAlert fallback{};
        fallback.pillar = SecurityHealthPillar::AccountProtection;
        fallback.severity = MapNativeHealthSeverity(pillar_st.health);
        fallback.status_code = pillar_st.status_code;
        fallback.dismissible = false;
        AppendUniqueSecurityAlert(out_alerts, fallback);
        return;
    }

    using FnGetSubPillar =
        HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, SecurityHealthPillarStatusWire*);

    auto emit_if_active = [&](const SecurityHealthPillarStatusWire& st) noexcept {
        const WarningDismissState ds =
            QueryWarningDismissState(acct.Get(), kIidAccountProtectionShield, 20, st.status_code);
        if (ds == WarningDismissState::AlreadyDismissed) {
            out_filtered_dismissed = true;
            return;
        }
        SecurityHealthAlert alert{};
        alert.pillar = SecurityHealthPillar::AccountProtection;
        alert.severity = MapNativeHealthSeverity(st.health);
        alert.status_code = st.status_code;
        alert.dismissible = (ds == WarningDismissState::Dismissible);
        alert.dismiss_requires_elevation =
            alert.dismissible && IsDeviceWideWarningStateCode(st.status_code);
        AppendUniqueSecurityAlert(out_alerts, alert);
    };

    bool found_sub = false;
    static constexpr std::array<uint32_t, 3> kAccountSubMasks = {
        0x01u,  // MicrosoftAccount
        0x02u,  // WindowsHello
        0x04u,  // DynamicLock
    };
    for (const uint32_t mask : kAccountSubMasks) {
        SecurityHealthPillarStatusWire sub{};
        if (SUCCEEDED(InvokeSecurityHealthComSlot<FnGetSubPillar>(
                acct.Get(), kIidAccountProtectionShield, 5, mask, &sub)) &&
            IsAlertHealth(sub.health)) {
            emit_if_active(sub);
            found_sub = true;
        }
    }

    if (!found_sub) {
        emit_if_active(pillar_st);
    }
}

void QueryDefenderSubAlerts(
    const SecurityHealthPillarStatusWire& pillar_st,
    std::vector<SecurityHealthAlert>& out_alerts,
    bool& out_filtered_dismissed) noexcept {
    ComPtr<IUnknown> def;
    if (FAILED(::CoCreateInstance(
            kClsidDefenderBroker,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            kIidDefenderShield,
            reinterpret_cast<void**>(def.ReleaseAndGetAddressOf()))) ||
        !def) {
        SecurityHealthAlert fallback{};
        fallback.pillar = SecurityHealthPillar::VirusAndThreat;
        fallback.severity = MapNativeHealthSeverity(pillar_st.health);
        fallback.status_code = pillar_st.status_code;
        fallback.dismissible = false;
        AppendUniqueSecurityAlert(out_alerts, fallback);
        return;
    }

    using FnGetSubPillar =
        HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, SecurityHealthPillarStatusWire*);

    auto emit_if_active = [&](const SecurityHealthPillarStatusWire& st) noexcept {
        const WarningDismissState ds =
            QueryWarningDismissState(def.Get(), kIidDefenderShield, 25, st.status_code);
        if (ds == WarningDismissState::AlreadyDismissed) {
            out_filtered_dismissed = true;
            return;
        }
        SecurityHealthAlert alert{};
        alert.pillar = SecurityHealthPillar::VirusAndThreat;
        alert.severity = MapNativeHealthSeverity(st.health);
        alert.status_code = st.status_code;
        alert.dismissible = (ds == WarningDismissState::Dismissible);
        alert.dismiss_requires_elevation =
            alert.dismissible && IsDeviceWideWarningStateCode(st.status_code);
        AppendUniqueSecurityAlert(out_alerts, alert);
    };

    bool found_sub = false;
    static constexpr std::array<uint32_t, 3> kDefenderSubMasks = {
        0x01u,
        0x02u,
        0x04u,
    };
    for (const uint32_t mask : kDefenderSubMasks) {
        SecurityHealthPillarStatusWire sub{};
        if (SUCCEEDED(InvokeSecurityHealthComSlot<FnGetSubPillar>(
                def.Get(), kIidDefenderShield, 20, mask, &sub)) &&
            IsAlertHealth(sub.health)) {
            emit_if_active(sub);
            found_sub = true;
        }
    }

    if (!found_sub) {
        emit_if_active(pillar_st);
    }
}

void QuerySimpleDismissiblePillarAlert(
    SecurityHealthPillar pillar,
    const GUID& clsid,
    const GUID& iid,
    size_t is_dismissed_slot,
    const SecurityHealthPillarStatusWire& pillar_st,
    std::vector<SecurityHealthAlert>& out_alerts,
    bool& out_filtered_dismissed) noexcept {
    ComPtr<IUnknown> broker;
    WarningDismissState ds = WarningDismissState::NotDismissible;
    if (SUCCEEDED(::CoCreateInstance(
            clsid,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            iid,
            reinterpret_cast<void**>(broker.ReleaseAndGetAddressOf()))) &&
        broker) {
        ds = QueryWarningDismissState(broker.Get(), iid, is_dismissed_slot, pillar_st.status_code);
    }

    if (ds == WarningDismissState::AlreadyDismissed) {
        out_filtered_dismissed = true;
        return;
    }

    SecurityHealthAlert alert{};
    alert.pillar = pillar;
    alert.severity = MapNativeHealthSeverity(pillar_st.health);
    alert.status_code = pillar_st.status_code;
    alert.dismissible = (ds == WarningDismissState::Dismissible);
    alert.dismiss_requires_elevation =
        alert.dismissible && IsDeviceWideWarningStateCode(pillar_st.status_code);
    AppendUniqueSecurityAlert(out_alerts, alert);
}

[[nodiscard]] bool QueryDataProtectionAlert(
    std::vector<SecurityHealthAlert>& out_alerts,
    bool& out_filtered_dismissed) noexcept {
    ComPtr<IUnknown> dp;
    if (FAILED(::CoCreateInstance(
            kClsidDataProtectionBroker,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            kIidDataProtectionShield,
            reinterpret_cast<void**>(dp.ReleaseAndGetAddressOf()))) ||
        !dp) {
        return false;
    }

    using FnRefreshPillarStatus = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, BOOL*);
    using FnGetPillarStatusEx = HRESULT(STDMETHODCALLTYPE*)(
        IUnknown*, SecurityHealthPillarStatusWire*, ShieldCloudBackupProviderInfoWire**);
    using FnGetIsWarningStateDismissed =
        HRESULT(STDMETHODCALLTYPE*)(IUnknown*, GUID, uint32_t, BOOL*);

    BOOL changed = FALSE;
    if (FAILED(InvokeSecurityHealthComSlot<FnRefreshPillarStatus>(
            dp.Get(), kIidDataProtectionShield, 7, &changed))) {
        return false;
    }

    SecurityHealthPillarStatusWire st{};
    ShieldCloudBackupProviderInfoWire* info = nullptr;
    const HRESULT hr_ex = InvokeSecurityHealthComSlot<FnGetPillarStatusEx>(
        dp.Get(), kIidDataProtectionShield, 6, &st, &info);
    if (FAILED(hr_ex)) {
        if (hr_ex != E_UNEXPECTED && !g_security_health_com_faulted.load(std::memory_order_acquire)) {
            FreeCloudBackupProviderInfo(info);
        }
        return false;
    }

    // DataProtection_CloudBackupProviderSetupRequired (132) requires GUID_NULL per
    // DataProtectionShield::ChangeWarningStateDismissalForUser.
    GUID provider_id = GUID_NULL;
    if (info != nullptr && st.status_code != 132u) {
        provider_id = info->provider_id;
    }
    FreeCloudBackupProviderInfo(info);

    if (!IsAlertHealth(st.health)) {
        return true;
    }

    BOOL dismissed = FALSE;
    const HRESULT hr_dis = InvokeSecurityHealthComSlot<FnGetIsWarningStateDismissed>(
        dp.Get(), kIidDataProtectionShield, 10, provider_id, st.status_code, &dismissed);
    if (SUCCEEDED(hr_dis) && dismissed != FALSE) {
        out_filtered_dismissed = true;
        return true;
    }

    SecurityHealthAlert alert{};
    alert.pillar = SecurityHealthPillar::DataProtection;
    alert.severity = MapNativeHealthSeverity(st.health);
    alert.status_code = st.status_code;
    alert.dismissible = SUCCEEDED(hr_dis);
    alert.dismiss_requires_elevation = false;  // Per-user ChangeWarningStateDismissalForUser
    AppendUniqueSecurityAlert(out_alerts, alert);
    return true;
}

void QuerySecurityHealthAlerts(DefenderStatusSnapshot& snap) noexcept {
    if (g_security_health_com_faulted.load(std::memory_order_acquire)) {
        FinalizeWscFallbackAlerts(snap);
        return;
    }
    try {
        ComPtr<IUnknown> dashboard;
        if (FAILED(::CoCreateInstance(
                kClsidDashboardBroker,
                nullptr,
                CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
                kIidDashboard,
                reinterpret_cast<void**>(dashboard.ReleaseAndGetAddressOf()))) ||
            !dashboard) {
            FinalizeWscFallbackAlerts(snap);
            return;
        }

        using FnGetPillarStatus =
            HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t, SecurityHealthPillarStatusWire*);
        using FnGetOverallHealth = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t*);

        uint32_t overall_raw = 0;
        if (SUCCEEDED(InvokeSecurityHealthComSlot<FnGetOverallHealth>(
                dashboard.Get(), kIidDashboard, 7, &overall_raw))) {
            snap.security_health_queried = true;
            snap.overall_security_health = MapNativeHealthSeverity(overall_raw);
        }

        struct PillarSpec {
            uint32_t bitmask;
            SecurityHealthPillar pillar;
        };
        static constexpr std::array<PillarSpec, 11> kPrimaryPillars = {{
            {0x0001u, SecurityHealthPillar::VirusAndThreat},
            {0x0002u, SecurityHealthPillar::VirusAndThreat},
            {0x0004u, SecurityHealthPillar::FirewallAndNetwork},
            {0x0008u, SecurityHealthPillar::DevicePerformance},
            {0x0010u, SecurityHealthPillar::AppAndBrowser},
            {0x0020u, SecurityHealthPillar::AccountProtection},
            {0x0040u, SecurityHealthPillar::DeviceSecurity},
            {0x0080u, SecurityHealthPillar::DataProtection},
            {0x0100u, SecurityHealthPillar::OsProtection},
            {0x0200u, SecurityHealthPillar::WebProtection},
            {0x0400u, SecurityHealthPillar::PuaProtection},
        }};

        const bool third_party_takeover = snap.third_party_av_detected;
        const bool defender_disabled =
            third_party_takeover && (snap.operating_mode == DefenderOperatingMode::Disabled);
        bool any_dismissed_filtered = false;
        bool emitted_third_party_alert = false;
        for (const auto& spec : kPrimaryPillars) {
            if (g_security_health_com_faulted.load(std::memory_order_acquire)) {
                break;
            }
            if (third_party_takeover && spec.bitmask == 0x0002u) {
                // Matches SecurityHealthCore!DashboardEx::GetOverallHealthStatus (mask 0x7FD):
                // do not query raw Defender pillar alerts when a third-party AV is primary.
                continue;
            }
            if (defender_disabled && spec.pillar == SecurityHealthPillar::PuaProtection) {
                // Defender PUA shield is inactive when Defender itself is disabled under 3rd-party AV.
                // Mark suppressed so overall_security_health recomputes from remaining pillars.
                any_dismissed_filtered = true;
                continue;
            }
            if (spec.pillar == SecurityHealthPillar::DataProtection) {
                // IDashboard::GetPillarStatus(0x0080) returns Unknown(128)/health=1 on a fresh
                // instance until DataProtectionShield's background worker runs. Refresh
                // synchronously via DataProtectionShieldBroker so active alerts (e.g. 132
                // OneDrive backup setup) are surfaced consistently with SecurityHealthSystray.exe.
                if (QueryDataProtectionAlert(
                        snap.security_health_alerts, any_dismissed_filtered)) {
                    snap.security_health_queried = true;
                }
                continue;
            }
            SecurityHealthPillarStatusWire st{};
            if (FAILED(InvokeSecurityHealthComSlot<FnGetPillarStatus>(
                    dashboard.Get(), kIidDashboard, 6, spec.bitmask, &st))) {
                continue;
            }
            snap.security_health_queried = true;
            if (!IsAlertHealth(st.health)) {
                continue;
            }

            if (spec.pillar == SecurityHealthPillar::DeviceSecurity) {
                QueryHardwareSubAlerts(st, snap.security_health_alerts, any_dismissed_filtered);
            } else if (spec.pillar == SecurityHealthPillar::AccountProtection) {
                QueryAccountProtectionSubAlerts(
                    st, snap.security_health_alerts, any_dismissed_filtered);
            } else if (spec.bitmask == 0x0002u) {
                // 0x0002 = GetDefenderPillarStatus (IDefenderShield sub-pillars 0x01/0x02/0x04)
                QueryDefenderSubAlerts(st, snap.security_health_alerts, any_dismissed_filtered);
            } else if (spec.bitmask == 0x0001u) {
                // 0x0001 = GetThreatPillarStatus (may reflect 3rd-party AV or top-level threat status)
                if (third_party_takeover) {
                    if (IsThirdPartyAvStatusCode(st.status_code)) {
                        bool expanded = false;
                        if (snap.wsc_queried) {
                            expanded = EmitThirdPartyAlertsFromWsc(snap, snap.security_health_alerts);
                        }
                        if (!expanded) {
                            SecurityHealthAlert alert{};
                            alert.pillar = SecurityHealthPillar::VirusAndThreat;
                            alert.severity = MapNativeHealthSeverity(st.health);
                            alert.status_code = st.status_code;
                            alert.dismissible = false;
                            if (st.status_code != 88u && st.status_code != 89u &&
                                snap.third_party_antivirus_products.size() == 1u) {
                                alert.provider_name = snap.third_party_antivirus_products.front().display_name;
                            }
                            AppendUniqueSecurityAlert(snap.security_health_alerts, alert);
                        }
                        emitted_third_party_alert = true;
                    } else if (!defender_disabled &&
                               IsDefenderThreatOrRebootStatusCode(st.status_code)) {
                        QuerySimpleDismissiblePillarAlert(
                            SecurityHealthPillar::VirusAndThreat,
                            kClsidDefenderBroker,
                            kIidDefenderShield,
                            25,
                            st,
                            snap.security_health_alerts,
                            any_dismissed_filtered);
                    } else {
                        // Suppress Defender service/realtime-off fallback codes under 3rd-party AV;
                        // actual 3rd-party AV issues (e.g. Off/Expired) are emitted via WSC below.
                        any_dismissed_filtered = true;
                    }
                } else {
                    QuerySimpleDismissiblePillarAlert(
                        SecurityHealthPillar::VirusAndThreat,
                        kClsidDefenderBroker,
                        kIidDefenderShield,
                        25,
                        st,
                        snap.security_health_alerts,
                        any_dismissed_filtered);
                }
            } else if (spec.pillar == SecurityHealthPillar::AppAndBrowser) {
                QuerySimpleDismissiblePillarAlert(
                    SecurityHealthPillar::AppAndBrowser,
                    kClsidAppAndBrowserBroker,
                    kIidAppAndBrowserShield,
                    19,
                    st,
                    snap.security_health_alerts,
                    any_dismissed_filtered);
            } else if (spec.pillar == SecurityHealthPillar::PuaProtection) {
                QuerySimpleDismissiblePillarAlert(
                    SecurityHealthPillar::PuaProtection,
                    kClsidDefenderPuaBroker,
                    kIidDefenderPuaShield,
                    13,
                    st,
                    snap.security_health_alerts,
                    any_dismissed_filtered);
            } else {
                SecurityHealthAlert alert{};
                alert.pillar = spec.pillar;
                alert.severity = MapNativeHealthSeverity(st.health);
                alert.status_code = st.status_code;
                alert.dismissible = false;
                AppendUniqueSecurityAlert(snap.security_health_alerts, alert);
            }
        }

        // If a third-party AV has taken over and is itself turned off/expired/out-of-date
        // (where SecurityHealthService's ThreatPillar may have fallen back to Defender),
        // synthesize the precise third-party AV alert from WSC so the banner stays accurate.
        if (third_party_takeover && !emitted_third_party_alert) {
            if (EmitThirdPartyAlertsFromWsc(snap, snap.security_health_alerts)) {
                emitted_third_party_alert = true;
            }
        }

        // Fallback sweep if overall health indicates warning/error on an unmapped leaf bitmask.
        // Always exclude known leaf pillars (0x0001..0x0400) and aggregate roll-up bits
        // (0x0800|0x1000|0x2000) so stale cached dismissals are never re-emitted.
        if (snap.security_health_alerts.empty() && !any_dismissed_filtered && IsAlertHealth(overall_raw)) {
            static constexpr uint32_t kKnownOrAggregateMasks = 0x3FFFu;
            for (uint32_t bit = 0; bit < 16; ++bit) {
                const uint32_t mask = 1u << bit;
                if ((mask & kKnownOrAggregateMasks) != 0u) {
                    continue;
                }
                SecurityHealthPillarStatusWire st{};
                if (SUCCEEDED(InvokeSecurityHealthComSlot<FnGetPillarStatus>(
                        dashboard.Get(), kIidDashboard, 6, mask, &st)) &&
                    IsAlertHealth(st.health)) {
                    SecurityHealthAlert alert{};
                    alert.pillar = SecurityHealthPillar::Unknown;
                    alert.severity = MapNativeHealthSeverity(st.health);
                    alert.status_code = st.status_code;
                    alert.dismissible = false;
                    AppendUniqueSecurityAlert(snap.security_health_alerts, alert);
                }
            }
        }

        if (!snap.security_health_alerts.empty()) {
            if (any_dismissed_filtered) {
                snap.overall_security_health = SecurityHealthSeverity::Healthy;
            }
            for (const auto& alert : snap.security_health_alerts) {
                if (static_cast<uint8_t>(alert.severity) >
                    static_cast<uint8_t>(snap.overall_security_health)) {
                    snap.overall_security_health = alert.severity;
                }
            }
        } else if (any_dismissed_filtered && IsAlertHealth(overall_raw)) {
            snap.overall_security_health = SecurityHealthSeverity::Healthy;
        }

        // Sort Error before Warning
        std::stable_sort(
            snap.security_health_alerts.begin(),
            snap.security_health_alerts.end(),
            [](const SecurityHealthAlert& a, const SecurityHealthAlert& b) {
                return static_cast<uint8_t>(a.severity) > static_cast<uint8_t>(b.severity);
            });
        if (!snap.security_health_queried) {
            FinalizeWscFallbackAlerts(snap);
        }
    } catch (...) {
    }
}

} // namespace

std::wstring ResolveMpCmdRunPath() noexcept {
    try {
        const std::wstring prog_data = ExpandEnvW(L"%ProgramData%");
        if (!prog_data.empty()) {
            const std::wstring cur =
                prog_data + L"\\Microsoft\\Windows Defender\\Platform\\CurrentVersion\\MpCmdRun.exe";
            if (FileExistsW(cur)) {
                return cur;
            }
            const std::filesystem::path plat_root =
                std::filesystem::path(prog_data) / L"Microsoft" / L"Windows Defender" / L"Platform";
            std::error_code ec;
            if (std::filesystem::exists(plat_root, ec)) {
                std::wstring best_dir_name;
                std::wstring best_exe;
                for (const auto& entry : std::filesystem::directory_iterator(plat_root, ec)) {
                    if (!entry.is_directory(ec)) continue;
                    const auto candidate = entry.path() / L"MpCmdRun.exe";
                    if (FileExistsW(candidate.wstring())) {
                        const std::wstring dir_name = entry.path().filename().wstring();
                        if (dir_name > best_dir_name) {
                            best_dir_name = dir_name;
                            best_exe = candidate.wstring();
                        }
                    }
                }
                if (!best_exe.empty()) {
                    return best_exe;
                }
            }
        }

        const std::wstring prog_files = ExpandEnvW(L"%ProgramFiles%");
        if (!prog_files.empty()) {
            const std::wstring fallback = prog_files + L"\\Windows Defender\\MpCmdRun.exe";
            if (FileExistsW(fallback)) {
                return fallback;
            }
        }
    } catch (...) {
    }
    return {};
}

bool IsDefenderAvailable() noexcept {
    static const bool s_available = []() noexcept {
        bool svc_exists = false;
        bool svc_running = false;
        (void)QueryWinDefendServiceState(svc_exists, svc_running);
        if (!svc_exists) {
            return false;
        }
        return !ResolveMpCmdRunPath().empty();
    }();
    return s_available;
}

bool IsWindowsFirewallCplAvailable() noexcept {
    static const bool s_available = []() noexcept {
        wchar_t sys_dir[MAX_PATH]{};
        const UINT len = ::GetSystemDirectoryW(sys_dir, static_cast<UINT>(std::size(sys_dir)));
        if (len == 0 || len >= std::size(sys_dir)) {
            return false;
        }
        std::wstring path(sys_dir, len);
        if (!path.empty() && path.back() != L'\\') {
            path.push_back(L'\\');
        }
        path.append(L"firewall.cpl");
        const DWORD attrs = ::GetFileAttributesW(path.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }();
    return s_available;
}

bool IsImmersiveShellRunning() noexcept {
    ScopedComInit com(COINIT_MULTITHREADED);
    static constexpr GUID kClsidImmersiveShell = {
        0xc2f03a33, 0x21f5, 0x47fa, {0xb4, 0xbb, 0x15, 0x63, 0x62, 0xa2, 0xf2, 0x39}};
    ComPtr<IUnknown> shell;
    const HRESULT hr = ::CoCreateInstance(
        kClsidImmersiveShell,
        nullptr,
        CLSCTX_LOCAL_SERVER | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
        IID_PPV_ARGS(&shell));
    return SUCCEEDED(hr);
}

bool IsDefenderSystrayWindow(HWND owner_hwnd) noexcept {
    if (owner_hwnd == nullptr || !::IsWindow(owner_hwnd)) {
        return false;
    }

    wchar_t cls[128]{};
    const int cls_len = ::GetClassNameW(owner_hwnd, cls, static_cast<int>(std::size(cls)));
    if (cls_len > 0 && EqualsIgnoreCaseW(std::wstring_view(cls, cls_len), L"SecHealth Window Class")) {
        return true;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(owner_hwnd, &pid);
    if (pid == 0) {
        return false;
    }
    HANDLE h_proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h_proc == nullptr) {
        return false;
    }
    wchar_t img[MAX_PATH * 2]{};
    DWORD img_len = static_cast<DWORD>(std::size(img));
    const BOOL ok = ::QueryFullProcessImageNameW(h_proc, 0, img, &img_len);
    ::CloseHandle(h_proc);
    if (!ok || img_len == 0) {
        return false;
    }
    return EndsWithIgnoreCaseW(std::wstring_view(img, img_len), L"\\SecurityHealthSystray.exe");
}

DefenderStatusSnapshot QueryDefenderStatusSnapshot() noexcept {
    DefenderStatusSnapshot snap{};
    snap.available = IsDefenderAvailable();
    if (!snap.available) {
        // Microsoft Defender is absent, but Windows Security Center (wscsvc) does not depend on
        // WinDefend and may still report an installed third-party antivirus product.
        snap.operating_mode = DefenderOperatingMode::Disabled;
        try {
            ScopedComInit com(COINIT_MULTITHREADED);
            QueryWscThirdPartyAntivirus(snap);
            snap.third_party_av_detected = !snap.third_party_antivirus_products.empty();
            FinalizeWscFallbackAlerts(snap);
        } catch (...) {
        }
        return snap;
    }

    bool svc_exists = false;
    (void)QueryWinDefendServiceState(svc_exists, snap.service_running);

    try {
        ScopedComInit com(COINIT_MULTITHREADED);
        QueryWscThirdPartyAntivirus(snap);

        // Query Defender WMI when WinDefend is running, or when no third-party AV is registered
        // (preserving exact native Defender behavior when WinDefend is unexpectedly stopped).
        if (snap.service_running || snap.third_party_antivirus_products.empty()) {
            auto svc = ConnectDefenderWmi();
            if (svc) {
                ComPtr<IWbemClassObject> status_obj;
                if (QueryFirstWmiInstance(svc.Get(), L"MSFT_MpComputerStatus", status_obj)) {
                    snap.query_succeeded = true;
                    snap.antivirus_enabled = ReadWmiBool(status_obj.Get(), L"AntivirusEnabled", false);
                    snap.realtime_protection_enabled =
                        ReadWmiBool(status_obj.Get(), L"RealTimeProtectionEnabled", false);
                    snap.behavior_monitor_enabled =
                        ReadWmiBool(status_obj.Get(), L"BehaviorMonitorEnabled", false);
                    snap.ioav_protection_enabled =
                        ReadWmiBool(status_obj.Get(), L"IoavProtectionEnabled", false);
                    snap.antispyware_enabled = ReadWmiBool(status_obj.Get(), L"AntispywareEnabled", false);
                    snap.tamper_protected = ReadWmiBool(status_obj.Get(), L"IsTamperProtected", false);
                    snap.am_running_mode = ReadWmiString(status_obj.Get(), L"AMRunningMode");
                    snap.signature_version = ReadWmiString(status_obj.Get(), L"AntivirusSignatureVersion");
                    snap.signature_last_updated =
                        FormatCimDateTimeToLocal(ReadWmiString(status_obj.Get(), L"AntivirusSignatureLastUpdated"));
                    snap.quick_scan_end_time =
                        FormatCimDateTimeToLocal(ReadWmiString(status_obj.Get(), L"QuickScanEndTime"));
                    snap.full_scan_end_time =
                        FormatCimDateTimeToLocal(ReadWmiString(status_obj.Get(), L"FullScanEndTime"));
                }

                ResolveDefenderOperatingMode(snap);
                const bool defender_disabled_under_third_party =
                    snap.third_party_av_detected &&
                    snap.operating_mode == DefenderOperatingMode::Disabled;

                if (!defender_disabled_under_third_party) {
                ComPtr<IWbemClassObject> pref_obj;
                if (QueryFirstWmiInstance(svc.Get(), L"MSFT_MpPreference", pref_obj)) {
                    snap.has_preferences = true;
                    snap.disable_realtime_monitoring =
                        ReadWmiBool(pref_obj.Get(), L"DisableRealtimeMonitoring", false);
                    snap.disable_behavior_monitoring =
                        ReadWmiBool(pref_obj.Get(), L"DisableBehaviorMonitoring", false);
                    snap.disable_ioav_protection =
                        ReadWmiBool(pref_obj.Get(), L"DisableIOAVProtection", false);
                    snap.disable_script_scanning =
                        ReadWmiBool(pref_obj.Get(), L"DisableScriptScanning", false);
                    snap.disable_archive_scanning =
                        ReadWmiBool(pref_obj.Get(), L"DisableArchiveScanning", false);
                    snap.disable_removable_drive_scanning =
                        ReadWmiBool(pref_obj.Get(), L"DisableRemovableDriveScanning", true);
                    snap.maps_reporting = ReadWmiUInt8(pref_obj.Get(), L"MAPSReporting", 0);
                    snap.submit_samples_consent = ReadWmiUInt8(pref_obj.Get(), L"SubmitSamplesConsent", 1);
                    snap.pua_protection = ReadWmiUInt8(pref_obj.Get(), L"PUAProtection", 0);
                    snap.controlled_folder_access =
                        ReadWmiUInt8(pref_obj.Get(), L"EnableControlledFolderAccess", 0);
                    snap.network_protection = ReadWmiUInt8(pref_obj.Get(), L"EnableNetworkProtection", 0);
                    snap.scan_avg_cpu_load_factor = ReadWmiUInt8(pref_obj.Get(), L"ScanAvgCPULoadFactor", 50);
                }

                // Map ThreatID -> ThreatName / Severity / IsActive from MSFT_MpThreat
                struct ThreatMeta {
                    std::wstring name;
                    uint8_t severity_id = 0;
                    bool is_active = false;
                    std::vector<std::wstring> resources;
                };
                std::unordered_map<int64_t, ThreatMeta> threat_map;
                {
                    ScopedBstr cls(L"MSFT_MpThreat");
                    ComPtr<IEnumWbemClassObject> en;
                    if (SUCCEEDED(svc->CreateInstanceEnum(
                            cls.Get(), WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) &&
                        en) {
                        for (int guard = 0; guard < 128; ++guard) {
                            ComPtr<IWbemClassObject> item;
                            ULONG got = 0;
                            if (FAILED(en->Next(3000, 1, &item, &got)) || got == 0 || !item) {
                                break;
                            }
                            const int64_t tid = ReadWmiInt64(item.Get(), L"ThreatID", 0);
                            ThreatMeta meta{};
                            meta.name = ReadWmiString(item.Get(), L"ThreatName");
                            meta.severity_id = ReadWmiUInt8(item.Get(), L"SeverityID", 0);
                            meta.is_active = ReadWmiBool(item.Get(), L"IsActive", false);
                            meta.resources = ReadWmiStringArray(item.Get(), L"Resources");
                            if (tid != 0) {
                                threat_map[tid] = std::move(meta);
                            }
                        }
                    }
                }

                // Enumerate MSFT_MpThreatDetection for recent protection history
                {
                    ScopedBstr cls(L"MSFT_MpThreatDetection");
                    ComPtr<IEnumWbemClassObject> en;
                    if (SUCCEEDED(svc->CreateInstanceEnum(
                            cls.Get(), WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) &&
                        en) {
                        for (int guard = 0; guard < 64; ++guard) {
                            ComPtr<IWbemClassObject> item;
                            ULONG got = 0;
                            if (FAILED(en->Next(3000, 1, &item, &got)) || got == 0 || !item) {
                                break;
                            }
                            DefenderThreatRecord rec{};
                            rec.threat_id = ReadWmiInt64(item.Get(), L"ThreatID", 0);
                            rec.action_success = ReadWmiBool(item.Get(), L"ActionSuccess", true);
                            rec.cleaning_action_id = ReadWmiUInt8(item.Get(), L"CleaningActionID", 0);
                            rec.threat_status_id = ReadWmiUInt8(item.Get(), L"ThreatStatusID", 0);
                            rec.detection_time = FormatCimDateTimeToLocal(
                                ReadWmiString(item.Get(), L"InitialDetectionTime"));
                            rec.resources = ReadWmiStringArray(item.Get(), L"Resources");
                            if (auto it = threat_map.find(rec.threat_id); it != threat_map.end()) {
                                rec.threat_name = it->second.name;
                                rec.severity_id = it->second.severity_id;
                                rec.is_active = it->second.is_active;
                                if (rec.resources.empty()) {
                                    rec.resources = it->second.resources;
                                }
                            }
                            if (rec.threat_name.empty()) {
                                rec.threat_name = std::format(L"Threat #{}", rec.threat_id);
                            }
                            snap.recent_threats.push_back(std::move(rec));
                        }
                    }
                }

                // Sort newest detection first and cap display list to 12 items
                std::sort(
                    snap.recent_threats.begin(),
                    snap.recent_threats.end(),
                    [](const DefenderThreatRecord& a, const DefenderThreatRecord& b) {
                        return a.detection_time > b.detection_time;
                    });
                if (snap.recent_threats.size() > 12) {
                    snap.recent_threats.resize(12);
                }
                }  // if (!defender_disabled_under_third_party)
            } else {
                ResolveDefenderOperatingMode(snap);
            }
        } else {
            ResolveDefenderOperatingMode(snap);
        }

        QuerySecurityHealthAlerts(snap);
    } catch (...) {
    }
    return snap;
}

DefenderOpResult RunDefenderQuickScan() noexcept {
    return RunMpCmdRunScanInternal(L"-Scan -ScanType 1", 600000); // up to 10 min
}

DefenderOpResult RunDefenderFullScan() noexcept {
    return RunMpCmdRunScanInternal(L"-Scan -ScanType 2", 3600000); // up to 60 min
}

DefenderOpResult RunDefenderCustomScan(const std::wstring& target_path) noexcept {
    if (target_path.empty()) {
        return {};
    }
    return RunMpCmdRunScanInternal(
        std::format(L"-Scan -ScanType 3 -File {}", QuoteWin32Arg(target_path)),
        600000);
}

DefenderOpResult RunDefenderSignatureUpdate() noexcept {
    DefenderOpResult res{};
    const std::wstring mp_cmd = ResolveMpCmdRunPath();
    if (mp_cmd.empty()) {
        return res;
    }
    DWORD exit_code = 1;
    std::wstring out_txt;
    if (!RunHiddenProcessCaptureOutput(mp_cmd, L"-SignatureUpdate", 120000, exit_code, out_txt)) {
        res.exit_code = static_cast<int32_t>(exit_code);
        return res;
    }
    res.exit_code = static_cast<int32_t>(exit_code);
    res.ok = (exit_code == 0);
    res.message = TrimWide(out_txt);
    return res;
}

[[nodiscard]] bool DismissSecurityHealthAlertInProcess(
    SecurityHealthPillar pillar,
    uint32_t status_code,
    HRESULT& out_hr) noexcept {
    out_hr = E_INVALIDARG;
    if (g_security_health_com_faulted.load(std::memory_order_acquire)) {
        out_hr = E_ABORT;
        return false;
    }
    try {
        if (pillar == SecurityHealthPillar::DataProtection) {
            ScopedComInit com(COINIT_MULTITHREADED);
            ComPtr<IUnknown> dp;
            const HRESULT hr_create = ::CoCreateInstance(
                kClsidDataProtectionBroker,
                nullptr,
                CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
                kIidDataProtectionShield,
                reinterpret_cast<void**>(dp.ReleaseAndGetAddressOf()));
            if (FAILED(hr_create) || !dp) {
                out_hr = hr_create;
                return false;
            }

            // DataProtectionShield::RefreshPillarStatus lazily initializes this->m_userSid
            // from ComClientImpersonator; without calling it first, DismissWarningState
            // formats the persistence key with an empty SID prefix and returns S_OK without
            // dismissing the real user's warning state.
            using FnRefreshPillarStatus = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, BOOL*);
            BOOL changed = FALSE;
            const HRESULT hr_refresh = InvokeSecurityHealthComSlot<FnRefreshPillarStatus>(
                dp.Get(), kIidDataProtectionShield, 7, &changed);
            if (FAILED(hr_refresh)) {
                out_hr = hr_refresh;
                return false;
            }

            GUID provider_id = GUID_NULL;
            if (status_code != 132u) {
                using FnGetPillarStatusEx = HRESULT(STDMETHODCALLTYPE*)(
                    IUnknown*,
                    SecurityHealthPillarStatusWire*,
                    ShieldCloudBackupProviderInfoWire**);
                SecurityHealthPillarStatusWire st{};
                ShieldCloudBackupProviderInfoWire* info = nullptr;
                const HRESULT hr_ex = InvokeSecurityHealthComSlot<FnGetPillarStatusEx>(
                    dp.Get(), kIidDataProtectionShield, 6, &st, &info);
                if (SUCCEEDED(hr_ex) && info != nullptr) {
                    provider_id = info->provider_id;
                }
                if (hr_ex != E_UNEXPECTED &&
                    !g_security_health_com_faulted.load(std::memory_order_acquire)) {
                    FreeCloudBackupProviderInfo(info);
                }
            }

            using FnDataProtectionDismiss =
                HRESULT(STDMETHODCALLTYPE*)(IUnknown*, GUID, uint32_t);
            out_hr = InvokeSecurityHealthComSlot<FnDataProtectionDismiss>(
                dp.Get(), kIidDataProtectionShield, 9, provider_id, status_code);
            return SUCCEEDED(out_hr);
        }

        const GUID* clsid = nullptr;
        const GUID* iid = nullptr;
        size_t dismiss_slot = 0;

        switch (pillar) {
            case SecurityHealthPillar::DeviceSecurity:
                clsid = &kClsidHardwareShieldBroker;
                iid = &kIidHardwareShield;
                dismiss_slot = 5;
                break;
            case SecurityHealthPillar::AccountProtection:
                clsid = &kClsidAccountProtectionBroker;
                iid = &kIidAccountProtectionShield;
                dismiss_slot = 18;
                break;
            case SecurityHealthPillar::AppAndBrowser:
                clsid = &kClsidAppAndBrowserBroker;
                iid = &kIidAppAndBrowserShield;
                dismiss_slot = 17;
                break;
            case SecurityHealthPillar::PuaProtection:
                clsid = &kClsidDefenderPuaBroker;
                iid = &kIidDefenderPuaShield;
                dismiss_slot = 11;
                break;
            case SecurityHealthPillar::VirusAndThreat:
                clsid = &kClsidDefenderBroker;
                iid = &kIidDefenderShield;
                dismiss_slot = 23;
                break;
            default:
                return false;
        }

        ScopedComInit com(COINIT_MULTITHREADED);
        using FnDismiss = HRESULT(STDMETHODCALLTYPE*)(IUnknown*, uint32_t);

        ComPtr<IUnknown> broker;
        const HRESULT hr_create = ::CoCreateInstance(
            *clsid,
            nullptr,
            CLSCTX_ALL | CLSCTX_NO_CODE_DOWNLOAD | CLSCTX_NO_FAILURE_LOG,
            *iid,
            reinterpret_cast<void**>(broker.ReleaseAndGetAddressOf()));
        if (FAILED(hr_create) || !broker) {
            out_hr = hr_create;
            return false;
        }
        out_hr = InvokeSecurityHealthComSlot<FnDismiss>(
            broker.Get(), *iid, dismiss_slot, status_code);
        return SUCCEEDED(out_hr);
    } catch (...) {
        out_hr = E_FAIL;
    }
    return false;
}

DefenderOpResult DismissSecurityHealthAlert(
    SecurityHealthPillar pillar,
    uint32_t status_code) noexcept {
    DefenderOpResult res{};
    HRESULT hr = E_FAIL;
    if (DismissSecurityHealthAlertInProcess(pillar, status_code, hr)) {
        res.ok = true;
        res.exit_code = 0;
        return res;
    }

    // Machine-wide warnings (e.g. Hardware_HVCI_Off = 2004, PUA = 21, SmartScreen AppRep = 49,
    // Defender prefs = 15/16/17 stored under HKLM) require BUILTIN\Administrators membership
    // inside SecurityHealthService and return E_ACCESSDENIED from a Medium/UIAccess token.
    // Elevate via the unified --defender-op helper.
    if (hr == E_ACCESSDENIED && !IsCurrentProcessElevated()) {
        try {
            const std::wstring params = std::format(
                L"--defender-op dismiss-alert {} {}",
                static_cast<uint32_t>(pillar),
                status_code);
            res = RunElevatedSelfDefenderOp(params, 20000);
            if (!res.ok && !res.user_cancelled) {
                LS_LOG_WARN(
                    "Defender",
                    "DismissSecurityHealthAlert elevated failed: pillar={} code={} rc={}",
                    static_cast<uint32_t>(pillar),
                    status_code,
                    res.exit_code);
            }
            return res;
        } catch (...) {
        }
    }

    LS_LOG_WARN(
        "Defender",
        "DismissSecurityHealthAlert failed: pillar={} code={} hr=0x{:08X}",
        static_cast<uint32_t>(pillar),
        status_code,
        static_cast<uint32_t>(hr));
    res.exit_code = static_cast<int32_t>(hr);
    res.ok = false;
    return res;
}

DefenderAdminSnapshot QueryDefenderAdminSnapshotElevated() noexcept {
    DefenderAdminSnapshot snap{};
    if (!IsDefenderAvailable()) {
        return snap;
    }

    try {
        const std::wstring out_file = MakeTempFilePath(L"liteshell_def_admin");
        if (out_file.empty()) {
            return snap;
        }

        bool exec_ok = false;
        if (IsCurrentProcessElevated()) {
            exec_ok = (ExecuteQueryAdminInProcess(out_file) == kExitOk);
        } else {
            const std::wstring params =
                std::format(L"--defender-op query-admin {}", QuoteWin32Arg(out_file));
            const DefenderOpResult r = RunElevatedSelfDefenderOp(params, 30000);
            snap.user_cancelled = r.user_cancelled;
            exec_ok = r.ok;
        }

        std::wstring content;
        const bool read_ok = exec_ok && ReadUtf8FileToWide(out_file, content);
        ::DeleteFileW(out_file.c_str());

        if (!read_ok) {
            return snap;
        }

        auto split_tabs = [](std::wstring_view line) {
            std::vector<std::wstring> cols;
            size_t start = 0;
            while (start <= line.size()) {
                const size_t tab = line.find(L'\t', start);
                if (tab == std::wstring_view::npos) {
                    cols.emplace_back(line.substr(start));
                    break;
                }
                cols.emplace_back(line.substr(start, tab - start));
                start = tab + 1;
            }
            return cols;
        };

        size_t pos = 0;
        bool saw_ok = false;
        while (pos < content.size()) {
            size_t eol = content.find_first_of(L"\r\n", pos);
            if (eol == std::wstring::npos) {
                eol = content.size();
            }
            std::wstring_view line(content.data() + pos, eol - pos);
            pos = eol;
            while (pos < content.size() && (content[pos] == L'\r' || content[pos] == L'\n')) {
                ++pos;
            }
            if (line.empty()) continue;

            if (line == L"OK") {
                saw_ok = true;
                continue;
            }
            const auto cols = split_tabs(line);
            if (cols.empty()) continue;

            if (cols[0] == L"Q" && cols.size() >= 6) {
                DefenderQuarantineItem item{};
                item.threat_name = cols[1];
                item.schema = cols[2];
                item.file_path = cols[3];
                item.raw_resource = cols[4];
                item.quarantine_time_utc = cols[5];
                snap.quarantine_items.push_back(std::move(item));
            } else if (cols[0] == L"EP" && cols.size() >= 2 && !cols[1].empty()) {
                snap.exclusion_paths.push_back(cols[1]);
            } else if (cols[0] == L"EPR" && cols.size() >= 2 && !cols[1].empty()) {
                snap.exclusion_processes.push_back(cols[1]);
            } else if (cols[0] == L"EE" && cols.size() >= 2 && !cols[1].empty()) {
                snap.exclusion_extensions.push_back(cols[1]);
            }
        }

        snap.ok = saw_ok;
        snap.loaded = saw_ok;
        return snap;
    } catch (...) {
        return snap;
    }
}

DefenderOpResult RestoreQuarantinedItemElevated(
    const DefenderQuarantineItem& item,
    bool also_add_exclusion) noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable()) {
        return res;
    }
    const bool use_file_path =
        !item.file_path.empty() &&
        (item.schema.empty() ||
         EqualsIgnoreCaseW(item.schema, L"file") ||
         EqualsIgnoreCaseW(item.schema, L"containerfile") ||
         EqualsIgnoreCaseW(item.schema, L"filemapped"));

    if (IsCurrentProcessElevated()) {
        const int rc = use_file_path
            ? ExecuteRestoreFileInProcess(item.file_path, also_add_exclusion)
            : ExecuteRestoreNameInProcess(item.threat_name, also_add_exclusion ? item.file_path : L"");
        res.exit_code = rc;
        res.ok = (rc == kExitOk);
        return res;
    }

    try {
        std::wstring params;
        if (use_file_path) {
            params = std::format(
                L"--defender-op restore-file {} {}",
                QuoteWin32Arg(item.file_path),
                also_add_exclusion ? L"1" : L"0");
        } else {
            params = std::format(
                L"--defender-op restore-name {}",
                QuoteWin32Arg(item.threat_name));
            if (also_add_exclusion && !item.file_path.empty()) {
                params.push_back(L' ');
                params.append(QuoteWin32Arg(item.file_path));
            }
        }
        return RunElevatedSelfDefenderOp(params, 40000);
    } catch (...) {
        return res;
    }
}

DefenderOpResult RestoreAllQuarantinedItemsElevated() noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable()) {
        return res;
    }
    if (IsCurrentProcessElevated()) {
        const int rc = ExecuteRestoreAllInProcess();
        res.exit_code = rc;
        res.ok = (rc == kExitOk);
        return res;
    }
    return RunElevatedSelfDefenderOp(L"--defender-op restore-all", 60000);
}

DefenderOpResult ModifyDefenderExclusionElevated(
    DefenderExclusionKind kind,
    bool add,
    const std::wstring& value) noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable() || value.empty()) {
        return res;
    }
    const wchar_t* kind_str =
        (kind == DefenderExclusionKind::Process)   ? L"process" :
        (kind == DefenderExclusionKind::Extension) ? L"extension" :
                                                     L"path";
    if (IsCurrentProcessElevated()) {
        const int rc = ExecuteModifyExclusionInProcess(kind_str, add, value);
        res.exit_code = rc;
        res.ok = (rc == kExitOk);
        return res;
    }
    try {
        const std::wstring params = std::format(
            L"--defender-op {} {} {}",
            add ? L"exclusion-add" : L"exclusion-remove",
            kind_str,
            QuoteWin32Arg(value));
        return RunElevatedSelfDefenderOp(params, 25000);
    } catch (...) {
        return res;
    }
}

DefenderOpResult SetDefenderPreferenceElevated(
    std::wstring_view pref_key,
    int32_t value) noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable()) {
        return res;
    }
    const PrefKeySpec* spec = FindPrefKeySpec(pref_key);
    if (!spec || value < spec->min_val || value > spec->max_val) {
        return res;
    }
    if (IsCurrentProcessElevated()) {
        const int rc = ExecuteSetPrefInProcess(spec->name, value);
        res.exit_code = rc;
        res.ok = (rc == kExitOk);
        res.tamper_blocked = (rc == kExitTamperBlocked);
        return res;
    }
    try {
        const std::wstring params = std::format(
            L"--defender-op set-pref {} {}",
            spec->name,
            value);
        return RunElevatedSelfDefenderOp(params, 25000);
    } catch (...) {
        return res;
    }
}

DefenderOpResult SetDefenderPreferencesBatchElevated(
    const std::vector<DefenderPreferenceChange>& changes) noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable()) {
        return res;
    }
    if (changes.empty()) {
        res.ok = true;
        res.exit_code = kExitOk;
        return res;
    }
    try {
        std::vector<DefenderPreferenceChange> validated;
        validated.reserve(changes.size());
        for (const auto& ch : changes) {
            const PrefKeySpec* spec = FindPrefKeySpec(ch.key);
            if (!spec || ch.value < spec->min_val || ch.value > spec->max_val) {
                return res;
            }
            bool updated_existing = false;
            for (auto& existing : validated) {
                if (EqualsIgnoreCaseW(existing.key, spec->name)) {
                    existing.value = ch.value;
                    updated_existing = true;
                    break;
                }
            }
            if (!updated_existing) {
                validated.push_back(DefenderPreferenceChange{std::wstring(spec->name), ch.value});
            }
        }
        if (validated.empty()) {
            res.ok = true;
            res.exit_code = kExitOk;
            return res;
        }
        if (IsCurrentProcessElevated()) {
            const int rc = ExecuteSetPrefsBatchInProcess(validated);
            res.exit_code = rc;
            res.ok = (rc == kExitOk);
            res.tamper_blocked = (rc == kExitTamperBlocked);
            return res;
        }
        std::wstring params = L"--defender-op set-prefs";
        for (const auto& item : validated) {
            params.push_back(L' ');
            params.append(item.key);
            params.push_back(L' ');
            params.append(std::to_wstring(item.value));
        }
        return RunElevatedSelfDefenderOp(params, 25000);
    } catch (...) {
        return res;
    }
}

DefenderOpResult CancelDefenderScanElevated() noexcept {
    DefenderOpResult res{};
    if (!IsDefenderAvailable()) {
        return res;
    }
    if (IsCurrentProcessElevated()) {
        const int rc = ExecuteCancelScanInProcess();
        res.exit_code = rc;
        res.ok = (rc == kExitOk);
        return res;
    }
    return RunElevatedSelfDefenderOp(L"--defender-op cancel-scan", 20000);
}

int ExecuteElevatedDefenderOpCommand(int argc, wchar_t** argv) noexcept {
    if (argv == nullptr || argc < 3 || argv[1] == nullptr || argv[2] == nullptr) {
        return kExitError;
    }
    if (::_wcsicmp(argv[1], L"--defender-op") != 0) {
        return kExitError;
    }

    const std::wstring_view op(argv[2]);
    if (EqualsIgnoreCaseW(op, L"query-admin") && argc >= 4 && argv[3] != nullptr) {
        return ExecuteQueryAdminInProcess(argv[3]);
    }
    if (EqualsIgnoreCaseW(op, L"restore-file") && argc >= 4 && argv[3] != nullptr) {
        const bool also_excl = (argc >= 5 && argv[4] != nullptr && std::wcscmp(argv[4], L"1") == 0);
        return ExecuteRestoreFileInProcess(argv[3], also_excl);
    }
    if (EqualsIgnoreCaseW(op, L"restore-name") && argc >= 4 && argv[3] != nullptr) {
        const std::wstring excl_path = (argc >= 5 && argv[4] != nullptr) ? std::wstring(argv[4]) : L"";
        return ExecuteRestoreNameInProcess(argv[3], excl_path);
    }
    if (EqualsIgnoreCaseW(op, L"restore-all")) {
        return ExecuteRestoreAllInProcess();
    }
    if ((EqualsIgnoreCaseW(op, L"exclusion-add") || EqualsIgnoreCaseW(op, L"exclusion-remove")) &&
        argc >= 5 && argv[3] != nullptr && argv[4] != nullptr) {
        const bool is_add = EqualsIgnoreCaseW(op, L"exclusion-add");
        return ExecuteModifyExclusionInProcess(argv[3], is_add, argv[4]);
    }
    if (EqualsIgnoreCaseW(op, L"set-pref") && argc >= 5 && argv[3] != nullptr && argv[4] != nullptr) {
        try {
            const int32_t val = std::stoi(argv[4]);
            return ExecuteSetPrefInProcess(argv[3], val);
        } catch (...) {
            return kExitError;
        }
    }
    if (EqualsIgnoreCaseW(op, L"set-prefs") && argc >= 5 && ((argc - 3) % 2 == 0)) {
        try {
            std::vector<DefenderPreferenceChange> changes;
            changes.reserve(static_cast<size_t>((argc - 3) / 2));
            for (int i = 3; i + 1 < argc; i += 2) {
                if (argv[i] == nullptr || argv[i + 1] == nullptr) {
                    return kExitError;
                }
                const int32_t val = std::stoi(argv[i + 1]);
                changes.push_back(DefenderPreferenceChange{std::wstring(argv[i]), val});
            }
            return ExecuteSetPrefsBatchInProcess(changes);
        } catch (...) {
            return kExitError;
        }
    }
    if (EqualsIgnoreCaseW(op, L"cancel-scan")) {
        return ExecuteCancelScanInProcess();
    }
    if (EqualsIgnoreCaseW(op, L"dismiss-alert") && argc >= 5 &&
        argv[3] != nullptr && argv[4] != nullptr) {
        try {
            const uint32_t pillar_raw = static_cast<uint32_t>(std::stoul(argv[3]));
            const uint32_t status_code = static_cast<uint32_t>(std::stoul(argv[4]));
            HRESULT hr = E_FAIL;
            if (DismissSecurityHealthAlertInProcess(
                    static_cast<SecurityHealthPillar>(pillar_raw),
                    status_code,
                    hr)) {
                return kExitOk;
            }
        } catch (...) {
        }
        return kExitError;
    }
    return kExitError;
}

} // namespace liteshell::os
