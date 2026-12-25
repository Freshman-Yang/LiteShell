#include "watchdog/MediumShellBridgeServer.h"
#include "common/Logger.h"

#include <objbase.h>
#include <ole2.h>
#include <dbt.h>
#include <shellapi.h>
#include <exdisp.h>
#include <objidl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/Constants.h"
#include "common/ShellDropBridgeProtocol.h"

namespace liteshell::watchdog {

namespace {

// Inline GUIDs so LiteShell.Watchdog never links uuid.lib / ole32.lib / shell32.lib.
constexpr GUID kClsidShellWindows = {
    0x9BA05972, 0xF6A8, 0x11CF, {0xA4, 0x42, 0x00, 0xA0, 0xC9, 0x0A, 0x8F, 0x39}};
constexpr GUID kIidIShellWindows = {
    0x85CB6900, 0x4D95, 0x11CF, {0x96, 0x0C, 0x00, 0x80, 0xC7, 0xF4, 0xEE, 0x85}};
constexpr GUID kIidIWebBrowser = {
    0xEAB22AC1, 0x30C1, 0x11CF, {0xA7, 0xEB, 0x00, 0x00, 0xC0, 0x5B, 0xAE, 0x0B}};
constexpr GUID kIidIWebBrowserApp = {
    0x0002DF05, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIOleWindow = {
    0x00000114, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIServiceProvider = {
    0x6D5140C1, 0x7436, 0x11CE, {0x80, 0x34, 0x00, 0xAA, 0x00, 0x60, 0x09, 0xFA}};
constexpr GUID kIidIShellBrowser = {
    0x000214E2, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kSidSTopLevelBrowser = {
    0x4C96BE40, 0x915C, 0x11CF, {0x99, 0xD3, 0x00, 0xAA, 0x00, 0x4A, 0xE8, 0x37}};
constexpr GUID kIidIShellView = {
    0x000214E3, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIFolderView = {
    0xCDE725B0, 0xCCC9, 0x4519, {0x91, 0x7E, 0x32, 0x5D, 0x72, 0xFA, 0xB4, 0xCE}};
constexpr GUID kIidIDispatch = {
    0x00020400, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIClassFactory = {
    0x00000001, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIUnknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIEnumVariant = {
    0x00020404, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kIidIDropTarget = {
    0x00000122, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
constexpr GUID kClsidDragDropHelper = {
    0x4657278A, 0x411B, 0x11D2, {0x83, 0x9A, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0xD0}};
constexpr GUID kIidIDropTargetHelper = {
    0x4657278B, 0x411B, 0x11D2, {0x83, 0x9A, 0x00, 0xC0, 0x4F, 0xD9, 0x18, 0xD0}};
constexpr GUID kIidIDataObjectAsyncCapability = {
    0x3D8B0590, 0xF691, 0x11D2, {0x8E, 0xA9, 0x00, 0x60, 0x97, 0xDF, 0x5B, 0xD4}};
constexpr GUID kClsidTrayNotify = {
    0x25DEAD04, 0x1EAC, 0x4911, {0x9E, 0x3A, 0xAD, 0x0A, 0x4A, 0xB5, 0x60, 0xFD}};
constexpr GUID kIidITrayNotify = {
    0xD133CE13, 0x3537, 0x48BA, {0x93, 0xA7, 0xAF, 0xCD, 0x5D, 0x20, 0x53, 0xB4}};
constexpr GUID kFolderIdDesktop = {
    0xB4BFCC3A, 0xDB2C, 0x424C, {0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41}};

constexpr wchar_t kDropProxyClassName[] = L"LiteShell_MediumDropProxyWnd";
constexpr wchar_t kDropTargetPropName[] = L"LiteShell.DropTarget";
constexpr UINT_PTR kTrackTimerId = 0x534201u;
constexpr UINT kTrackTimerMs = 12u;
constexpr int kProxyBoxSizePx = 64;

[[nodiscard]] bool IsEqualGuidInline(REFGUID a, REFGUID b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

[[nodiscard]] bool EqualsIcase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) return false;
    }
    return true;
}

[[nodiscard]] bool StartsWithIcase(std::wstring_view s, std::wstring_view prefix) noexcept {
    return s.size() >= prefix.size() && EqualsIcase(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool EndsWithIcase(std::wstring_view s, std::wstring_view suffix) noexcept {
    return s.size() >= suffix.size() && EqualsIcase(s.substr(s.size() - suffix.size()), suffix);
}

[[nodiscard]] std::wstring TrimQuotesAndSpaces(std::wstring_view sv) {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'"')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'"')) {
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] uint32_t GetCurrentSessionId() noexcept {
    DWORD sid = 0;
    if (::ProcessIdToSessionId(::GetCurrentProcessId(), &sid)) {
        return static_cast<uint32_t>(sid);
    }
    return 0;
}

struct UnicodeStringNt {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct DynamicBridgeApis {
    using FnOleInitialize = HRESULT(WINAPI*)(LPVOID);
    using FnOleUninitialize = void(WINAPI*)();
    using FnCoRegisterClassObject = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, DWORD, LPDWORD);
    using FnCoRevokeClassObject = HRESULT(WINAPI*)(DWORD);
    using FnCoCreateInstance = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
    using FnCoTaskMemAlloc = LPVOID(WINAPI*)(SIZE_T);
    using FnCoTaskMemFree = void(WINAPI*)(LPVOID);
    using FnRegisterDragDrop = HRESULT(WINAPI*)(HWND, LPDROPTARGET);
    using FnRevokeDragDrop = HRESULT(WINAPI*)(HWND);
    using FnReleaseStgMedium = void(WINAPI*)(LPSTGMEDIUM);
    using FnSafeArrayAccessData = HRESULT(WINAPI*)(SAFEARRAY*, void**);
    using FnSafeArrayUnaccessData = HRESULT(WINAPI*)(SAFEARRAY*);
    using FnVariantInit = void(WINAPI*)(VARIANTARG*);
    using FnDragQueryFileW = UINT(WINAPI*)(HDROP, UINT, LPWSTR, UINT);
    using FnSHGetNameFromIDList = HRESULT(WINAPI*)(PCIDLIST_ABSOLUTE, SIGDN, PWSTR*);
    using FnSHGetPathFromIDListEx = BOOL(WINAPI*)(PCIDLIST_ABSOLUTE, PWSTR, DWORD, GPFIDL_FLAGS);
    using FnSHGetKnownFolderIDList = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PIDLIST_ABSOLUTE*);
    using FnDwmGetWindowAttribute = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
    using FnNtQueryInformationProcess = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

    HMODULE hole32{nullptr};
    HMODULE holeaut32{nullptr};
    HMODULE hshell32{nullptr};
    HMODULE hdwmapi{nullptr};
    HMODULE hntdll{nullptr};
    bool ole_initialized{false};

    FnOleInitialize ole_init{nullptr};
    FnOleUninitialize ole_uninit{nullptr};
    FnCoRegisterClassObject co_reg_class{nullptr};
    FnCoRevokeClassObject co_rev_class{nullptr};
    FnCoCreateInstance co_create{nullptr};
    FnCoTaskMemAlloc co_alloc{nullptr};
    FnCoTaskMemFree co_free{nullptr};
    FnRegisterDragDrop reg_drag_drop{nullptr};
    FnRevokeDragDrop rev_drag_drop{nullptr};
    FnReleaseStgMedium release_stg{nullptr};
    FnSafeArrayAccessData sa_access{nullptr};
    FnSafeArrayUnaccessData sa_unaccess{nullptr};
    FnVariantInit variant_init{nullptr};
    FnDragQueryFileW drag_query_file{nullptr};
    FnSHGetNameFromIDList sh_get_name{nullptr};
    FnSHGetPathFromIDListEx sh_get_path{nullptr};
    FnSHGetKnownFolderIDList sh_known_folder_idlist{nullptr};
    FnDwmGetWindowAttribute dwm_get_attr{nullptr};
    FnNtQueryInformationProcess nt_query_proc{nullptr};

    [[nodiscard]] bool LoadAndInit() noexcept {
        hole32 = ::LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        holeaut32 = ::LoadLibraryExW(L"oleaut32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hshell32 = ::LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hdwmapi = ::LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        hntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (!hole32 || !holeaut32 || !hshell32) {
            return false;
        }
        ole_init = reinterpret_cast<FnOleInitialize>(::GetProcAddress(hole32, "OleInitialize"));
        ole_uninit = reinterpret_cast<FnOleUninitialize>(::GetProcAddress(hole32, "OleUninitialize"));
        co_reg_class = reinterpret_cast<FnCoRegisterClassObject>(::GetProcAddress(hole32, "CoRegisterClassObject"));
        co_rev_class = reinterpret_cast<FnCoRevokeClassObject>(::GetProcAddress(hole32, "CoRevokeClassObject"));
        co_create = reinterpret_cast<FnCoCreateInstance>(::GetProcAddress(hole32, "CoCreateInstance"));
        co_alloc = reinterpret_cast<FnCoTaskMemAlloc>(::GetProcAddress(hole32, "CoTaskMemAlloc"));
        co_free = reinterpret_cast<FnCoTaskMemFree>(::GetProcAddress(hole32, "CoTaskMemFree"));
        reg_drag_drop = reinterpret_cast<FnRegisterDragDrop>(::GetProcAddress(hole32, "RegisterDragDrop"));
        rev_drag_drop = reinterpret_cast<FnRevokeDragDrop>(::GetProcAddress(hole32, "RevokeDragDrop"));
        release_stg = reinterpret_cast<FnReleaseStgMedium>(::GetProcAddress(hole32, "ReleaseStgMedium"));
        sa_access = reinterpret_cast<FnSafeArrayAccessData>(::GetProcAddress(holeaut32, "SafeArrayAccessData"));
        sa_unaccess = reinterpret_cast<FnSafeArrayUnaccessData>(::GetProcAddress(holeaut32, "SafeArrayUnaccessData"));
        variant_init = reinterpret_cast<FnVariantInit>(::GetProcAddress(holeaut32, "VariantInit"));
        drag_query_file = reinterpret_cast<FnDragQueryFileW>(::GetProcAddress(hshell32, "DragQueryFileW"));
        sh_get_name = reinterpret_cast<FnSHGetNameFromIDList>(::GetProcAddress(hshell32, "SHGetNameFromIDList"));
        sh_get_path = reinterpret_cast<FnSHGetPathFromIDListEx>(::GetProcAddress(hshell32, "SHGetPathFromIDListEx"));
        sh_known_folder_idlist = reinterpret_cast<FnSHGetKnownFolderIDList>(
            ::GetProcAddress(hshell32, "SHGetKnownFolderIDList"));
        if (hdwmapi) {
            dwm_get_attr = reinterpret_cast<FnDwmGetWindowAttribute>(
                ::GetProcAddress(hdwmapi, "DwmGetWindowAttribute"));
        }
        if (hntdll) {
            nt_query_proc = reinterpret_cast<FnNtQueryInformationProcess>(
                ::GetProcAddress(hntdll, "NtQueryInformationProcess"));
        }

        if (!ole_init || !ole_uninit || !co_reg_class || !co_rev_class || !co_create ||
            !co_alloc || !co_free || !reg_drag_drop || !rev_drag_drop || !release_stg ||
            !sa_access || !sa_unaccess || !variant_init || !drag_query_file ||
            !sh_get_name || !sh_get_path || !sh_known_folder_idlist) {
            return false;
        }
        const HRESULT hr = ole_init(nullptr);
        if (SUCCEEDED(hr)) {
            ole_initialized = true;
            return true;
        }
        return false;
    }

    void Shutdown() noexcept {
        if (ole_initialized && ole_uninit) {
            ole_uninit();
            ole_initialized = false;
        }
        if (hdwmapi) { ::FreeLibrary(hdwmapi); hdwmapi = nullptr; }
        if (hshell32) { ::FreeLibrary(hshell32); hshell32 = nullptr; }
        if (holeaut32) { ::FreeLibrary(holeaut32); holeaut32 = nullptr; }
        if (hole32) { ::FreeLibrary(hole32); hole32 = nullptr; }
    }
};

// Bounded PIDL helpers (zero shell32 IL* import dependency)
[[nodiscard]] size_t MeasureBoundedPidlBytes(const uint8_t* bytes, size_t max_bytes) noexcept {
    if (!bytes || max_bytes < 2) return 0;
    size_t offset = 0;
    while (offset + 2 <= max_bytes) {
        const uint16_t cb = static_cast<uint16_t>(bytes[offset]) |
                            (static_cast<uint16_t>(bytes[offset + 1]) << 8U);
        if (cb == 0) {
            return offset + 2;
        }
        if (cb < 2 || offset + cb > max_bytes) {
            return 0;
        }
        offset += cb;
    }
    return 0;
}

[[nodiscard]] PIDLIST_ABSOLUTE CombinePidlsDynamic(
    const DynamicBridgeApis& api,
    PCIDLIST_ABSOLUTE parent,
    PCITEMID_CHILD child,
    size_t parent_max_bytes = 32768,
    size_t child_max_bytes = 32768) noexcept {
    if (!parent || !child || !api.co_alloc) return nullptr;
    const size_t p_total = MeasureBoundedPidlBytes(
        reinterpret_cast<const uint8_t*>(parent), (std::min<size_t>)(parent_max_bytes, 32768));
    const size_t c_total = MeasureBoundedPidlBytes(
        reinterpret_cast<const uint8_t*>(child), (std::min<size_t>)(child_max_bytes, 32768));
    if (p_total < 2 || c_total < 2) return nullptr;
    const size_t combined_len = (p_total - 2) + c_total;
    auto* out = static_cast<uint8_t*>(api.co_alloc(combined_len));
    if (!out) return nullptr;
    std::memcpy(out, parent, p_total - 2);
    std::memcpy(out + (p_total - 2), child, c_total);
    return reinterpret_cast<PIDLIST_ABSOLUTE>(out);
}

[[nodiscard]] PIDLIST_ABSOLUTE ExtractPidlFromVariantDynamic(
    const DynamicBridgeApis& api,
    const VARIANT* var) noexcept {
    if (!var || !api.sa_access || !api.sa_unaccess || !api.co_alloc) {
        return nullptr;
    }
    const VARIANT* cur = var;
    if ((cur->vt & VT_BYREF) != 0 && (cur->vt & VT_TYPEMASK) == VT_VARIANT && cur->pvarVal) {
        cur = cur->pvarVal;
    }
    SAFEARRAY* psa = nullptr;
    if (cur->vt == (VT_ARRAY | VT_UI1)) {
        psa = cur->parray;
    } else if (cur->vt == (VT_ARRAY | VT_UI1 | VT_BYREF) && cur->pparray) {
        psa = *cur->pparray;
    }
    if (!psa || psa->cDims != 1 || psa->cbElements != 1) {
        return nullptr;
    }
    const size_t elem_count = psa->rgsabound[0].cElements;
    if (elem_count < 2 || elem_count > 65536) {
        return nullptr;
    }
    void* raw = nullptr;
    if (FAILED(api.sa_access(psa, &raw)) || !raw) {
        return nullptr;
    }
    const size_t valid_len = MeasureBoundedPidlBytes(static_cast<const uint8_t*>(raw), elem_count);
    PIDLIST_ABSOLUTE out = nullptr;
    if (valid_len >= 2) {
        out = static_cast<PIDLIST_ABSOLUTE>(api.co_alloc(valid_len));
        if (out) {
            std::memcpy(out, raw, valid_len);
        }
    }
    api.sa_unaccess(psa);
    return out;
}

[[nodiscard]] std::wstring ConvertPidlToPathDynamic(
    const DynamicBridgeApis& api,
    PCIDLIST_ABSOLUTE pidl) {
    if (!pidl) return {};
    PWSTR fs_path = nullptr;
    if (SUCCEEDED(api.sh_get_name(pidl, SIGDN_FILESYSPATH, &fs_path)) && fs_path) {
        std::wstring s(fs_path);
        api.co_free(fs_path);
        if (!s.empty()) return s;
    }
    PWSTR parse_path = nullptr;
    if (SUCCEEDED(api.sh_get_name(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parse_path)) && parse_path) {
        std::wstring s(parse_path);
        api.co_free(parse_path);
        return s;
    }
    return {};
}

[[nodiscard]] bool IsControlPanelOrUnsupportedClsid(std::wstring_view path) noexcept {
    if (path.empty()) return true;
    if (StartsWithIcase(path, L"shell:ControlPanelFolder")) return true;
    if (path.find(L"{26EE0668-A00A-44D7-9371-BEB064C98683}") != std::wstring_view::npos ||
        path.find(L"{21EC2020-3AEA-1069-A2DD-08002B30309D}") != std::wstring_view::npos ||
        path.find(L"{ED7BA470-8E54-465E-825C-99712043E01C}") != std::wstring_view::npos) {
        return true;
    }
    if (path.starts_with(L"::{")) {
        // Allow only LiteShell-supported virtual folders
        return !(EqualsIcase(path, L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") || // This PC
                 EqualsIcase(path, L"::{645FF040-5081-101B-9F08-00AA002F954E}") || // Recycle Bin
                 EqualsIcase(path, L"::{59031A47-3F72-44A7-89C5-5595FE6B30EE}") || // User's Files
                 EqualsIcase(path, L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}"));  // Network
    }
    return false;
}

void ForwardCommandToHostPipe(const std::wstring& cmd_line) noexcept {
    if (cmd_line.empty() || cmd_line.size() > liteshell::kMaxIpcCommandChars) {
        return;
    }
    const std::wstring pipe_name = liteshell::BuildSessionHostIpcPipeName(GetCurrentSessionId());
    for (int attempt = 0; attempt < 3; ++attempt) {
        HANDLE h = ::CreateFileW(
            pipe_name.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD mode = PIPE_READMODE_MESSAGE;
            (void)::SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
            DWORD written = 0;
            const DWORD bytes = static_cast<DWORD>(cmd_line.size() * sizeof(wchar_t));
            (void)::WriteFile(h, cmd_line.data(), bytes, &written, nullptr);
            ::FlushFileBuffers(h);
            ::CloseHandle(h);
            return;
        }
        if (::GetLastError() == ERROR_PIPE_BUSY) {
            (void)::WaitNamedPipeW(pipe_name.c_str(), 150);
        } else {
            break;
        }
    }
}

[[nodiscard]] std::wstring QuoteArg(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size() + 4);
    out.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t ch : s) {
        if (ch == L'\\') {
            ++backslashes;
            out.push_back(L'\\');
        } else if (ch == L'"') {
            out.append(backslashes + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            backslashes = 0;
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes, L'\\');
    }
    out.push_back(L'"');
    return out;
}

[[nodiscard]] bool IsExplorerProcessId(DWORD pid) noexcept {
    if (pid == 0) return false;
    HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;
    wchar_t img[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(img));
    const BOOL ok = ::QueryFullProcessImageNameW(hp, 0, img, &len);
    ::CloseHandle(hp);
    if (!ok || len == 0) return false;
    return EndsWithIcase(std::wstring_view(img, len), L"\\explorer.exe");
}

[[nodiscard]] std::wstring QueryProcessCommandLineDynamic(
    const DynamicBridgeApis& api,
    DWORD pid) {
    if (pid == 0 || !api.nt_query_proc) return {};
    HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return {};
    constexpr ULONG kProcessCommandLineInformation = 60;
    std::vector<uint8_t> buf(4096);
    ULONG ret_len = 0;
    LONG st = api.nt_query_proc(
        hp, kProcessCommandLineInformation, buf.data(), static_cast<ULONG>(buf.size()), &ret_len);
    if (st < 0 && ret_len > buf.size() && ret_len <= 65536) {
        buf.resize(ret_len);
        st = api.nt_query_proc(
            hp, kProcessCommandLineInformation, buf.data(), static_cast<ULONG>(buf.size()), &ret_len);
    }
    ::CloseHandle(hp);
    if (st < 0) return {};
    const auto* us = reinterpret_cast<const UnicodeStringNt*>(buf.data());
    if (!us->Buffer || us->Length == 0) return {};
    return std::wstring(us->Buffer, us->Length / sizeof(wchar_t));
}

[[nodiscard]] std::wstring TryExtractSelectPathFromCommandLine(std::wstring_view cmd) {
    // Search for /select, or /select followed by path (quoted or unquoted).
    std::wstring lower(cmd);
    for (wchar_t& ch : lower) ch = static_cast<wchar_t>(::towlower(ch));
    const size_t pos = lower.find(L"/select");
    if (pos == std::wstring::npos) return {};
    size_t cur = pos + 7;
    while (cur < cmd.size() && (cmd[cur] == L',' || cmd[cur] == L' ' || cmd[cur] == L'=')) {
        ++cur;
    }
    if (cur >= cmd.size()) return {};
    if (cmd[cur] == L'"') {
        const size_t end = cmd.find(L'"', cur + 1);
        if (end != std::wstring_view::npos && end > cur + 1) {
            return std::wstring(cmd.substr(cur + 1, end - cur - 1));
        }
        return TrimQuotesAndSpaces(cmd.substr(cur));
    }
    // Unquoted: take until next switch " /" or end
    size_t end = cmd.find(L" /", cur);
    if (end == std::wstring_view::npos) end = cmd.size();
    return TrimQuotesAndSpaces(cmd.substr(cur, end - cur));
}

[[nodiscard]] std::wstring NormalizePathForCompare(std::wstring_view path) {
    std::wstring s(path);
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

void EvictStaleShellWindowsServer(const DynamicBridgeApis& api, uint32_t self_session_id) noexcept {
    if (!api.nt_query_proc) {
        return;
    }
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return;
    }
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe)) {
        do {
            if (!EqualsIcase(pe.szExeFile, L"rundll32.exe")) {
                continue;
            }
            DWORD sid = 0;
            if (!::ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != self_session_id) {
                continue;
            }
            try {
                std::wstring cmd = QueryProcessCommandLineDynamic(api, pe.th32ProcessID);
                if (cmd.empty()) {
                    continue;
                }
                for (wchar_t& ch : cmd) {
                    ch = static_cast<wchar_t>(::towlower(ch));
                }
                if (cmd.find(L"{9ba05972-f6a8-11cf-a442-00a0c90a8f39}") == std::wstring::npos) {
                    continue;
                }
                HANDLE hp = ::OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (hp) {
                    (void)::TerminateProcess(hp, 0);
                    (void)::WaitForSingleObject(hp, 500);
                    ::CloseHandle(hp);
                }
            } catch (...) {
            }
        } while (::Process32NextW(snap, &pe));
    }
    ::CloseHandle(snap);
}

[[nodiscard]] std::wstring TryFindLiveExplorerSelectForFolder(
    const DynamicBridgeApis& api,
    uint32_t self_session_id,
    std::wstring_view nav_folder_path) {
    if (!api.nt_query_proc || nav_folder_path.empty()) {
        return {};
    }
    const std::wstring norm_nav = NormalizePathForCompare(nav_folder_path);
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return {};
    }
    std::wstring matched;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (::Process32FirstW(snap, &pe)) {
        do {
            if (!EqualsIcase(pe.szExeFile, L"explorer.exe")) {
                continue;
            }
            DWORD sid = 0;
            if (!::ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != self_session_id) {
                continue;
            }
            const std::wstring cmd = QueryProcessCommandLineDynamic(api, pe.th32ProcessID);
            if (cmd.empty()) {
                continue;
            }
            std::wstring sel = TryExtractSelectPathFromCommandLine(cmd);
            if (sel.empty()) {
                continue;
            }
            std::wstring trimmed_sel = sel;
            while (trimmed_sel.size() > 3 &&
                   (trimmed_sel.back() == L'\\' || trimmed_sel.back() == L'/')) {
                trimmed_sel.pop_back();
            }
            const std::wstring parent = std::filesystem::path(trimmed_sel).parent_path().wstring();
            if (!parent.empty() && NormalizePathForCompare(parent) == norm_nav) {
                matched = std::move(sel);
                break;
            }
        } while (::Process32NextW(snap, &pe));
    }
    ::CloseHandle(snap);
    return matched;
}

[[nodiscard]] bool CheckProcessNeedsDropProxy(DWORD host_pid) noexcept {
    if (host_pid == 0) return false;
    auto query_il_and_ui = [](HANDLE hp, DWORD& out_il, DWORD& out_ui) noexcept -> bool {
        HANDLE ht = nullptr;
        if (!::OpenProcessToken(hp, TOKEN_QUERY, &ht) || !ht) return false;
        uint8_t buf[256]{};
        DWORD rlen = 0;
        bool ok = false;
        if (::GetTokenInformation(ht, TokenIntegrityLevel, buf, sizeof(buf), &rlen)) {
            const auto* tml = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf);
            const PUCHAR cnt = ::GetSidSubAuthorityCount(tml->Label.Sid);
            if (cnt && *cnt > 0) {
                out_il = *::GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*cnt - 1));
                ok = true;
            }
        }
        DWORD ui = 0;
        if (::GetTokenInformation(ht, TokenUIAccess, &ui, sizeof(ui), &rlen)) {
            out_ui = ui;
        }
        ::CloseHandle(ht);
        return ok;
    };

    DWORD self_il = 0x2000, self_ui = 0;
    (void)query_il_and_ui(::GetCurrentProcess(), self_il, self_ui);

    HANDLE hp = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host_pid);
    if (!hp) {
        // If Medium-IL Watchdog cannot open Host, Host is definitely higher IL -> proxy needed!
        return true;
    }
    DWORD host_il = 0x2000, host_ui = 0;
    const bool ok = query_il_and_ui(hp, host_il, host_ui);
    ::CloseHandle(hp);
    if (!ok) return true;
    return (host_il > self_il) || (host_ui != 0 && self_ui == 0);
}

// ============================================================================
// Subsystem A: Medium-IL CLSID_ShellWindows (SHOpenFolderAndSelectItems + Explorer Redirect)
// ============================================================================

struct MediumSelectSession {
    const DynamicBridgeApis* api{nullptr};
    PIDLIST_ABSOLUTE folder_pidl{nullptr};
    std::wstring folder_path;
    std::vector<std::wstring> selected_paths;
    bool allow_dispatch{false};
    bool dispatched{false};

    ~MediumSelectSession() noexcept {
        Flush();
        if (folder_pidl && api && api->co_free) {
            api->co_free(folder_pidl);
            folder_pidl = nullptr;
        }
    }

    void RecordSelectedChild(PCUITEMID_CHILD child, SVSIF flags) {
        if (dispatched) return;
        if ((flags & SVSI_DESELECTOTHERS) != 0) {
            selected_paths.clear();
        }
        if ((flags & SVSI_SELECT) == 0 || !api || !child || !folder_pidl) {
            return;
        }
        PIDLIST_ABSOLUTE full = CombinePidlsDynamic(*api, folder_pidl, child);
        if (!full) return;
        std::wstring p = ConvertPidlToPathDynamic(*api, full);
        api->co_free(full);
        if (!p.empty()) {
            selected_paths.push_back(std::move(p));
            allow_dispatch = true;
        }
    }

    void Flush() noexcept {
        if (!allow_dispatch || dispatched) return;
        dispatched = true;
        try {
            if (!selected_paths.empty()) {
                std::wstring cmd = L"LiteShell.Host.exe";
                for (const auto& p : selected_paths) {
                    if (p.empty()) continue;
                    std::wstring token = L" /select," + QuoteArg(p);
                    if (cmd.size() + token.size() > liteshell::kMaxIpcCommandChars) {
                        break;
                    }
                    cmd += token;
                }
                if (cmd.size() > 18) {
                    ForwardCommandToHostPipe(cmd);
                    return;
                }
            }
            if (!folder_path.empty()) {
                ForwardCommandToHostPipe(L"LiteShell.Host.exe " + QuoteArg(folder_path));
            }
        } catch (...) {
        }
    }
};

class MediumShellViewStub final : public IShellView {
public:
    explicit MediumShellViewStub(std::shared_ptr<MediumSelectSession> s) : session_(std::move(s)) {}

    ~MediumShellViewStub() noexcept {
        if (session_ && !session_->selected_paths.empty()) {
            session_->Flush();
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) ||
            IsEqualGuidInline(riid, kIidIOleWindow) ||
            IsEqualGuidInline(riid, kIidIShellView)) {
            *ppv = static_cast<IShellView*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP GetWindow(HWND* phwnd) noexcept override { if (phwnd) *phwnd = nullptr; return S_OK; }
    STDMETHODIMP ContextSensitiveHelp(BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP TranslateAccelerator(MSG*) noexcept override { return S_FALSE; }
    STDMETHODIMP EnableModeless(BOOL) noexcept override { return S_OK; }
    STDMETHODIMP UIActivate(UINT) noexcept override { return S_OK; }
    STDMETHODIMP Refresh() noexcept override { return S_OK; }
    STDMETHODIMP CreateViewWindow(IShellView*, LPCFOLDERSETTINGS, IShellBrowser*, RECT*, HWND*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP DestroyViewWindow() noexcept override { return S_OK; }
    STDMETHODIMP GetCurrentInfo(LPFOLDERSETTINGS) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP AddPropertySheetPages(DWORD, LPFNSVADDPROPSHEETPAGE, LPARAM) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SaveViewState() noexcept override { return S_OK; }
    STDMETHODIMP SelectItem(PCUITEMID_CHILD pidlItem, SVSIF uFlags) noexcept override {
        if (session_) {
            try {
                session_->RecordSelectedChild(pidlItem, uFlags);
            } catch (...) {
            }
        }
        return S_OK;
    }
    STDMETHODIMP GetItemObject(UINT, REFIID, void** ppv) noexcept override {
        if (ppv) *ppv = nullptr;
        return E_NOTIMPL;
    }

private:
    volatile LONG ref_{1};
    std::shared_ptr<MediumSelectSession> session_;
};

class MediumShellBrowserStub final : public IWebBrowserApp, public IServiceProvider, public IShellBrowser {
public:
    explicit MediumShellBrowserStub(std::shared_ptr<MediumSelectSession> s, HWND dummy)
        : session_(std::move(s)), dummy_hwnd_(dummy) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) ||
            IsEqualGuidInline(riid, kIidIDispatch) ||
            IsEqualGuidInline(riid, kIidIWebBrowser) ||
            IsEqualGuidInline(riid, kIidIWebBrowserApp)) {
            *ppv = static_cast<IWebBrowserApp*>(this);
        } else if (IsEqualGuidInline(riid, kIidIServiceProvider)) {
            *ppv = static_cast<IServiceProvider*>(this);
        } else if (IsEqualGuidInline(riid, kIidIOleWindow) ||
                   IsEqualGuidInline(riid, kIidIShellBrowser)) {
            *ppv = static_cast<IShellBrowser*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }

    // IDispatch
    STDMETHODIMP GetTypeInfoCount(UINT* pctinfo) noexcept override { if (pctinfo) *pctinfo = 0; return S_OK; }
    STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo**) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) noexcept override { return E_NOTIMPL; }

    // IWebBrowser / IWebBrowserApp minimal stubs
    STDMETHODIMP GoBack() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoForward() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoHome() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GoSearch() noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Navigate(BSTR, VARIANT*, VARIANT*, VARIANT*, VARIANT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Refresh() noexcept override { return S_OK; }
    STDMETHODIMP Refresh2(VARIANT*) noexcept override { return S_OK; }
    STDMETHODIMP Stop() noexcept override { return S_OK; }
    STDMETHODIMP get_Application(IDispatch** pp) noexcept override { if (pp) *pp = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Parent(IDispatch** pp) noexcept override { if (pp) *pp = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Container(IDispatch** pp) noexcept override { if (pp) *pp = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Document(IDispatch** pp) noexcept override {
        if (!pp) return E_POINTER;
        // Win11 SHOpenFolderAndSelectItems calls IWebBrowserApp::get_Document()
        // then IServiceProvider::QueryService(IID_IFolderView, IID_IShellView) -> SelectItem.
        *pp = static_cast<IDispatch*>(static_cast<IWebBrowserApp*>(this));
        AddRef();
        return S_OK;
    }
    STDMETHODIMP get_TopLevelContainer(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_TRUE; return S_OK; }
    STDMETHODIMP get_Type(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Left(long* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP put_Left(long) noexcept override { return S_OK; }
    STDMETHODIMP get_Top(long* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP put_Top(long) noexcept override { return S_OK; }
    STDMETHODIMP get_Width(long* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP put_Width(long) noexcept override { return S_OK; }
    STDMETHODIMP get_Height(long* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP put_Height(long) noexcept override { return S_OK; }
    STDMETHODIMP get_LocationName(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_LocationURL(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Busy(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_FALSE; return S_OK; }
    STDMETHODIMP Quit() noexcept override { return S_OK; }
    STDMETHODIMP ClientToWindow(int*, int*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP PutProperty(BSTR, VARIANT) noexcept override { return S_OK; }
    STDMETHODIMP GetProperty(BSTR, VARIANT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP get_Name(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_HWND(SHANDLE_PTR* p) noexcept override {
        if (!p) return E_POINTER;
        *p = 0;
        // Returning E_FAIL skips ShowWindow/SetForegroundWindow on our hidden message-only stub
        // HWND; the real FileExplorerWindow activates itself when dispatched on the Host UI thread.
        return E_FAIL;
    }
    STDMETHODIMP get_FullName(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Path(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP get_Visible(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_TRUE; return S_OK; }
    STDMETHODIMP put_Visible(VARIANT_BOOL) noexcept override { return S_OK; }
    STDMETHODIMP get_StatusBar(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_FALSE; return S_OK; }
    STDMETHODIMP put_StatusBar(VARIANT_BOOL) noexcept override { return S_OK; }
    STDMETHODIMP get_StatusText(BSTR* p) noexcept override { if (p) *p = nullptr; return E_NOTIMPL; }
    STDMETHODIMP put_StatusText(BSTR) noexcept override { return S_OK; }
    STDMETHODIMP get_ToolBar(int* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP put_ToolBar(int) noexcept override { return S_OK; }
    STDMETHODIMP get_MenuBar(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_FALSE; return S_OK; }
    STDMETHODIMP put_MenuBar(VARIANT_BOOL) noexcept override { return S_OK; }
    STDMETHODIMP get_FullScreen(VARIANT_BOOL* p) noexcept override { if (p) *p = VARIANT_FALSE; return S_OK; }
    STDMETHODIMP put_FullScreen(VARIANT_BOOL) noexcept override { return S_OK; }

    // IServiceProvider
    STDMETHODIMP QueryService(REFGUID guidService, REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(guidService, kSidSTopLevelBrowser) ||
            IsEqualGuidInline(guidService, kIidIShellBrowser)) {
            return QueryInterface(riid, ppv);
        }
        if (IsEqualGuidInline(guidService, kIidIFolderView) ||
            IsEqualGuidInline(guidService, kIidIShellView)) {
            if (!IsEqualGuidInline(riid, kIidIUnknown) &&
                !IsEqualGuidInline(riid, kIidIOleWindow) &&
                !IsEqualGuidInline(riid, kIidIShellView)) {
                return E_NOINTERFACE;
            }
            auto* view = new (std::nothrow) MediumShellViewStub(session_);
            if (!view) return E_OUTOFMEMORY;
            const HRESULT hr = view->QueryInterface(riid, ppv);
            view->Release();
            return hr;
        }
        return E_NOINTERFACE;
    }

    // IShellBrowser
    STDMETHODIMP GetWindow(HWND* phwnd) noexcept override {
        if (phwnd) *phwnd = dummy_hwnd_;
        return S_OK;
    }
    STDMETHODIMP ContextSensitiveHelp(BOOL) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP InsertMenusSB(HMENU, LPOLEMENUGROUPWIDTHS) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetMenuSB(HMENU, HOLEMENU, HWND) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP RemoveMenusSB(HMENU) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SetStatusTextSB(LPCWSTR) noexcept override { return S_OK; }
    STDMETHODIMP EnableModelessSB(BOOL) noexcept override { return S_OK; }
    STDMETHODIMP TranslateAcceleratorSB(MSG*, WORD) noexcept override { return S_FALSE; }
    STDMETHODIMP BrowseObject(PCUIDLIST_RELATIVE, UINT) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetViewStateStream(DWORD, IStream**) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetControlWindow(UINT, HWND*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP SendControlMsg(UINT, UINT, WPARAM, LPARAM, LRESULT*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP QueryActiveShellView(IShellView** ppshv) noexcept override {
        if (!ppshv) return E_POINTER;
        *ppshv = new (std::nothrow) MediumShellViewStub(session_);
        return *ppshv ? S_OK : E_OUTOFMEMORY;
    }
    STDMETHODIMP OnViewWindowActive(IShellView*) noexcept override { return S_OK; }
    STDMETHODIMP SetToolbarItems(LPTBBUTTONSB, UINT, UINT) noexcept override { return E_NOTIMPL; }

private:
    volatile LONG ref_{1};
    std::shared_ptr<MediumSelectSession> session_;
    HWND dummy_hwnd_{nullptr};
};

class EmptyEnumVariant final : public IEnumVARIANT {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidIEnumVariant)) {
            *ppv = static_cast<IEnumVARIANT*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP Next(ULONG, VARIANT*, ULONG* fetched) noexcept override {
        if (fetched) *fetched = 0;
        return S_FALSE;
    }
    STDMETHODIMP Skip(ULONG) noexcept override { return S_FALSE; }
    STDMETHODIMP Reset() noexcept override { return S_OK; }
    STDMETHODIMP Clone(IEnumVARIANT** pp) noexcept override {
        if (!pp) return E_POINTER;
        *pp = new (std::nothrow) EmptyEnumVariant();
        return *pp ? S_OK : E_OUTOFMEMORY;
    }
private:
    volatile LONG ref_{1};
};

class MediumShellWindowsService final : public IShellWindows {
public:
    MediumShellWindowsService(const DynamicBridgeApis* api, HWND dummy_hwnd) noexcept
        : api_(api), dummy_hwnd_(dummy_hwnd) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidIDispatch) ||
            IsEqualGuidInline(riid, kIidIShellWindows)) {
            *ppv = static_cast<IShellWindows*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP GetTypeInfoCount(UINT* p) noexcept override { if (p) *p = 0; return S_OK; }
    STDMETHODIMP GetTypeInfo(UINT, LCID, ITypeInfo**) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) noexcept override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(
        DISPID dispIdMember, REFIID riid, LCID, WORD wFlags,
        DISPPARAMS*, VARIANT* pVarResult, EXCEPINFO*, UINT*) noexcept override {
        if (!IsEqualGuidInline(riid, GUID_NULL)) return DISP_E_UNKNOWNINTERFACE;
        if (dispIdMember == DISPID_NEWENUM && (wFlags & (DISPATCH_METHOD | DISPATCH_PROPERTYGET)) != 0) {
            if (!pVarResult) return S_OK;
            api_->variant_init(pVarResult);
            IUnknown* e = nullptr;
            const HRESULT hr = _NewEnum(&e);
            if (FAILED(hr)) return hr;
            pVarResult->vt = VT_UNKNOWN;
            pVarResult->punkVal = e;
            return S_OK;
        }
        return E_NOTIMPL;
    }

    STDMETHODIMP get_Count(long* Count) noexcept override {
        if (!Count) return E_POINTER;
        *Count = 0;
        return S_OK;
    }
    STDMETHODIMP Item(VARIANT, IDispatch** Folder) noexcept override {
        if (!Folder) return E_POINTER;
        *Folder = nullptr;
        return S_FALSE;
    }
    STDMETHODIMP _NewEnum(IUnknown** ppunk) noexcept override {
        if (!ppunk) return E_POINTER;
        *ppunk = new (std::nothrow) EmptyEnumVariant();
        return *ppunk ? S_OK : E_OUTOFMEMORY;
    }

    STDMETHODIMP Register(IDispatch*, long hwnd_val, int swClass, long* plCookie) noexcept override {
        const long cookie = ++next_cookie_;
        if (plCookie) *plCookie = cookie;
        if (swClass == SWC_EXPLORER || swClass == SWC_3RDPARTY) {
            HWND hwnd = reinterpret_cast<HWND>(static_cast<intptr_t>(hwnd_val));
            if (hwnd && ::IsWindow(hwnd)) {
                DWORD pid = 0;
                ::GetWindowThreadProcessId(hwnd, &pid);
                if (IsExplorerProcessId(pid)) {
                    RegisteredExplorerEntry entry{};
                    entry.hwnd = hwnd;
                    entry.pid = pid;
                    try {
                        const std::wstring cmd = QueryProcessCommandLineDynamic(*api_, pid);
                        entry.pending_select_path = TryExtractSelectPathFromCommandLine(cmd);
                        cookie_map_[cookie] = std::move(entry);
                    } catch (...) {
                    }
                }
            }
        }
        return S_OK;
    }

    STDMETHODIMP RegisterPending(long, VARIANT*, VARIANT*, int, long* plCookie) noexcept override {
        const long cookie = ++next_cookie_;
        if (plCookie) *plCookie = cookie;
        return S_OK;
    }

    STDMETHODIMP Revoke(long lCookie) noexcept override {
        if (auto it = cookie_map_.find(lCookie); it != cookie_map_.end()) {
            redirected_hwnds_.erase(it->second.hwnd);
            cookie_map_.erase(it);
        }
        return S_OK;
    }

    STDMETHODIMP OnNavigate(long lCookie, VARIANT* pvarloc) noexcept override {
        auto it = cookie_map_.find(lCookie);
        if (it == cookie_map_.end()) {
            return S_OK;
        }
        HWND hwnd = it->second.hwnd;
        if (!hwnd || !::IsWindow(hwnd) || redirected_hwnds_.contains(hwnd)) {
            return S_OK;
        }

        PIDLIST_ABSOLUTE pidl = ExtractPidlFromVariantDynamic(*api_, pvarloc);
        if (!pidl) {
            return S_OK;
        }
        std::wstring nav_path;
        try {
            nav_path = ConvertPidlToPathDynamic(*api_, pidl);
        } catch (...) {
        }
        api_->co_free(pidl);

        // Strictly spare Control Panel & unsupported virtual system folders.
        if (nav_path.empty() || IsControlPanelOrUnsupportedClsid(nav_path)) {
            return S_OK;
        }

        redirected_hwnds_.insert(hwnd);
        std::wstring select_path = it->second.pending_select_path;
        if (select_path.empty()) {
            try {
                select_path = TryFindLiveExplorerSelectForFolder(*api_, GetCurrentSessionId(), nav_path);
            } catch (...) {
            }
        }
        if (!select_path.empty()) {
            ForwardCommandToHostPipe(
                L"LiteShell.Host.exe /select," + QuoteArg(select_path));
        } else {
            ForwardCommandToHostPipe(L"LiteShell.Host.exe " + QuoteArg(nav_path));
        }
        ::ShowWindowAsync(hwnd, SW_HIDE);
        ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return S_OK;
    }

    STDMETHODIMP OnActivated(long, VARIANT_BOOL) noexcept override { return S_OK; }

    STDMETHODIMP FindWindowSW(
        VARIANT* pvarLoc,
        VARIANT*,
        int swClass,
        long* pHwnd,
        int swfwOptions,
        IDispatch** ppdispOut) noexcept override {
        if (pHwnd) *pHwnd = static_cast<long>(reinterpret_cast<intptr_t>(dummy_hwnd_));
        if (ppdispOut) *ppdispOut = nullptr;
        if ((swfwOptions & SWFO_NEEDDISPATCH) != 0 && !ppdispOut) return E_POINTER;

        PIDLIST_ABSOLUTE folder_pidl = ExtractPidlFromVariantDynamic(*api_, pvarLoc);
        std::wstring folder_path;
        try {
            folder_path = ConvertPidlToPathDynamic(*api_, folder_pidl);
            const bool had_explicit_pidl = !folder_path.empty();
            if (folder_path.empty() && swClass == SWC_DESKTOP) {
                if (folder_pidl) {
                    api_->co_free(folder_pidl);
                    folder_pidl = nullptr;
                }
                if (SUCCEEDED(api_->sh_known_folder_idlist(kFolderIdDesktop, 0, nullptr, &folder_pidl)) &&
                    folder_pidl) {
                    folder_path = L"shell:Desktop";
                }
            }

            if (folder_path.empty() || IsControlPanelOrUnsupportedClsid(folder_path)) {
                if (folder_pidl) api_->co_free(folder_pidl);
                if (pHwnd) *pHwnd = 0;
                return S_FALSE;
            }

            auto session = std::make_shared<MediumSelectSession>();
            session->api = api_;
            session->folder_pidl = folder_pidl;
            session->folder_path = std::move(folder_path);
            session->allow_dispatch = had_explicit_pidl;
            folder_pidl = nullptr;

            if ((swfwOptions & SWFO_NEEDDISPATCH) != 0 && ppdispOut) {
                auto* browser = new (std::nothrow) MediumShellBrowserStub(std::move(session), dummy_hwnd_);
                if (!browser) return E_OUTOFMEMORY;
                *ppdispOut = static_cast<IDispatch*>(static_cast<IWebBrowserApp*>(browser));
                return S_OK;
            }

            session->allow_dispatch = true;
            session->Flush();
            return S_OK;
        } catch (...) {
            if (folder_pidl) api_->co_free(folder_pidl);
            return E_OUTOFMEMORY;
        }
    }

    STDMETHODIMP OnCreated(long, IUnknown*) noexcept override { return S_OK; }
    STDMETHODIMP ProcessAttachDetach(VARIANT_BOOL) noexcept override { return S_OK; }

private:
    struct RegisteredExplorerEntry {
        HWND hwnd{nullptr};
        DWORD pid{0};
        std::wstring pending_select_path;
    };

    volatile LONG ref_{1};
    const DynamicBridgeApis* api_{nullptr};
    HWND dummy_hwnd_{nullptr};
    long next_cookie_{100};
    std::unordered_map<long, RegisteredExplorerEntry> cookie_map_;
    std::unordered_set<HWND> redirected_hwnds_;
};

class MediumShellWindowsClassFactory final : public IClassFactory {
public:
    MediumShellWindowsClassFactory(const DynamicBridgeApis* api, HWND dummy) noexcept
        : api_(api), dummy_hwnd_(dummy) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidIClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) noexcept override {
        if (outer) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        auto* svc = new (std::nothrow) MediumShellWindowsService(api_, dummy_hwnd_);
        if (!svc) return E_OUTOFMEMORY;
        const HRESULT hr = svc->QueryInterface(riid, ppv);
        svc->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL) noexcept override { return S_OK; }

private:
    volatile LONG ref_{1};
    const DynamicBridgeApis* api_{nullptr};
    HWND dummy_hwnd_{nullptr};
};

// ============================================================================
// Subsystem A2: Medium-IL CLSID_TrayNotify (Win8/10/11 ITrayNotify)
// Keeps Task Manager (WdcTrayIconMonitor) from rolling back its CPU tray icon
// when explorer.exe is not running.
// ============================================================================

struct ITrayNotifyWin8 : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RegisterCallback(IUnknown* pNotifyCallback, ULONG* pdwCookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterCallback(ULONG dwCookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPreference(const void* pNotifyItem) = 0;
    virtual HRESULT STDMETHODCALLTYPE EnableAutoTray(BOOL bEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE DoAction(BOOL bEnabled) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetWindowingEnvironmentConfig(IUnknown* pConfig) = 0;
};

class MediumTrayNotifyService final : public ITrayNotifyWin8 {
public:
    MediumTrayNotifyService() noexcept = default;
    ~MediumTrayNotifyService() noexcept {
        for (auto& [cookie, cb] : callbacks_) {
            if (cb) {
                cb->Release();
            }
        }
        callbacks_.clear();
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidITrayNotify)) {
            *ppv = static_cast<ITrayNotifyWin8*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP RegisterCallback(IUnknown* pNotifyCallback, ULONG* pdwCookie) noexcept override {
        if (!pdwCookie) return E_POINTER;
        *pdwCookie = 0;
        if (callbacks_.size() >= 64) {
            return E_OUTOFMEMORY;
        }
        ULONG cookie = next_cookie_++;
        if (cookie == 0) cookie = next_cookie_++;
        if (pNotifyCallback) {
            pNotifyCallback->AddRef();
        }
        callbacks_[cookie] = pNotifyCallback;
        *pdwCookie = cookie;
        return S_OK;
    }

    STDMETHODIMP UnregisterCallback(ULONG dwCookie) noexcept override {
        auto it = callbacks_.find(dwCookie);
        if (it == callbacks_.end()) {
            return S_FALSE;
        }
        if (it->second) {
            it->second->Release();
        }
        callbacks_.erase(it);
        return S_OK;
    }

    STDMETHODIMP SetPreference(const void* /*pNotifyItem*/) noexcept override { return S_OK; }
    STDMETHODIMP EnableAutoTray(BOOL /*bEnabled*/) noexcept override { return S_OK; }
    STDMETHODIMP DoAction(BOOL /*bEnabled*/) noexcept override { return S_OK; }
    STDMETHODIMP SetWindowingEnvironmentConfig(IUnknown* /*pConfig*/) noexcept override { return S_OK; }

private:
    volatile LONG ref_{1};
    ULONG next_cookie_{1};
    std::unordered_map<ULONG, IUnknown*> callbacks_;
};

class MediumTrayNotifyClassFactory final : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidIClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) noexcept override {
        if (outer) return CLASS_E_NOAGGREGATION;
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        auto* svc = new (std::nothrow) MediumTrayNotifyService();
        if (!svc) return E_OUTOFMEMORY;
        const HRESULT hr = svc->QueryInterface(riid, ppv);
        svc->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL) noexcept override { return S_OK; }

private:
    volatile LONG ref_{1};
};

// ============================================================================
// Subsystem B: Medium-IL OLE Drag & Drop Proxy
// ============================================================================

class DropBridgePipeClient {
public:
    ~DropBridgePipeClient() noexcept { Close(); }

    void Close() noexcept {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(pipe_);
            pipe_ = INVALID_HANDLE_VALUE;
        }
    }

    [[nodiscard]] DWORD SendRequest(
        liteshell::drop_bridge::DropBridgeOp op,
        HWND target_hwnd,
        POINT screen_pt,
        DWORD key_state,
        DWORD allowed_effects,
        uint32_t flags,
        const std::wstring& stage_root,
        const std::vector<std::wstring>& paths) noexcept {
        using namespace liteshell::drop_bridge;

        std::wstring blob;
        for (const auto& p : paths) {
            blob.append(p);
            blob.push_back(L'\0');
        }
        const size_t total_bytes =
            sizeof(DropBridgeRequestHeader) +
            stage_root.size() * sizeof(wchar_t) +
            blob.size() * sizeof(wchar_t);
        if (total_bytes > kMaxPayloadBytes) {
            return DROPEFFECT_NONE;
        }

        std::vector<uint8_t> buf(total_bytes);
        DropBridgeRequestHeader hdr{};
        hdr.magic = kProtocolMagic;
        hdr.op = static_cast<uint32_t>(op);
        hdr.target_hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(target_hwnd));
        hdr.screen_x = screen_pt.x;
        hdr.screen_y = screen_pt.y;
        hdr.key_state = key_state;
        hdr.allowed_effects = allowed_effects;
        hdr.flags = flags;
        hdr.stage_root_chars = static_cast<uint32_t>(stage_root.size());
        hdr.path_count = static_cast<uint32_t>(paths.size());
        hdr.paths_blob_chars = static_cast<uint32_t>(blob.size());
        std::memcpy(buf.data(), &hdr, sizeof(hdr));
        size_t off = sizeof(hdr);
        if (!stage_root.empty()) {
            std::memcpy(buf.data() + off, stage_root.data(), stage_root.size() * sizeof(wchar_t));
            off += stage_root.size() * sizeof(wchar_t);
        }
        if (!blob.empty()) {
            std::memcpy(buf.data() + off, blob.data(), blob.size() * sizeof(wchar_t));
        }

        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!EnsureConnected()) {
                return DROPEFFECT_NONE;
            }
            DWORD written = 0;
            if (!::WriteFile(pipe_, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr) ||
                written != buf.size()) {
                Close();
                continue;
            }
            DropBridgeResponse resp{};
            DWORD read_bytes = 0;
            if (!::ReadFile(pipe_, &resp, sizeof(resp), &read_bytes, nullptr) ||
                read_bytes != sizeof(resp) || resp.magic != kProtocolMagic) {
                Close();
                continue;
            }
            return resp.effect;
        }
        return DROPEFFECT_NONE;
    }

private:
    [[nodiscard]] bool EnsureConnected() noexcept {
        if (pipe_ != INVALID_HANDLE_VALUE) {
            return true;
        }
        const std::wstring name =
            liteshell::drop_bridge::BuildSessionDropBridgePipeName(GetCurrentSessionId());
        HANDLE h = ::CreateFileW(
            name.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (h == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_PIPE_BUSY) {
            if (::WaitNamedPipeW(name.c_str(), 150)) {
                h = ::CreateFileW(
                    name.c_str(),
                    GENERIC_READ | GENERIC_WRITE,
                    0,
                    nullptr,
                    OPEN_EXISTING,
                    0,
                    nullptr);
            }
        }
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        DWORD mode = PIPE_READMODE_MESSAGE;
        (void)::SetNamedPipeHandleState(h, &mode, nullptr, nullptr);
        pipe_ = h;
        return true;
    }

    HANDLE pipe_{INVALID_HANDLE_VALUE};
};

[[nodiscard]] std::vector<std::wstring> ExtractPathsFromDataObjectDynamic(
    const DynamicBridgeApis& api,
    IDataObject* data_obj) {
    std::vector<std::wstring> paths;
    if (!data_obj) return paths;

    FORMATETC fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM stg{};
    if (SUCCEEDED(data_obj->GetData(&fmt, &stg))) {
        if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal) {
            auto hdrop = static_cast<HDROP>(stg.hGlobal);
            const UINT count = api.drag_query_file(hdrop, 0xFFFFFFFFu, nullptr, 0);
            paths.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = api.drag_query_file(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1, L'\0');
                    api.drag_query_file(hdrop, i, buf.data(), len + 1);
                    buf.resize(len);
                    paths.push_back(std::move(buf));
                }
            }
        }
        api.release_stg(&stg);
        if (!paths.empty()) return paths;
    }

    static const CLIPFORMAT cf_cida =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    if (cf_cida != 0) {
        FORMATETC cfmt{cf_cida, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM cstg{};
        if (SUCCEEDED(data_obj->GetData(&cfmt, &cstg))) {
            if (cstg.tymed == TYMED_HGLOBAL && cstg.hGlobal) {
                const SIZE_T bytes = ::GlobalSize(cstg.hGlobal);
                const auto* cida = static_cast<const CIDA*>(::GlobalLock(cstg.hGlobal));
                if (cida && bytes >= sizeof(CIDA) && cida->cidl > 0 && cida->cidl <= 4096) {
                    const size_t min_hdr = sizeof(UINT) * (static_cast<size_t>(cida->cidl) + 2);
                    if (bytes >= min_hdr && cida->aoffset[0] < bytes) {
                        const auto* base = reinterpret_cast<const uint8_t*>(cida);
                        const auto* parent = reinterpret_cast<PCIDLIST_ABSOLUTE>(base + cida->aoffset[0]);
                        for (UINT i = 1; i <= cida->cidl; ++i) {
                            if (cida->aoffset[i] >= bytes) continue;
                            const auto* child = reinterpret_cast<PCITEMID_CHILD>(base + cida->aoffset[i]);
                            PIDLIST_ABSOLUTE full = CombinePidlsDynamic(
                                api,
                                parent,
                                child,
                                bytes - cida->aoffset[0],
                                bytes - cida->aoffset[i]);
                            if (full) {
                                wchar_t pbuf[MAX_PATH * 2]{};
                                if (api.sh_get_path(full, pbuf, static_cast<DWORD>(std::size(pbuf)), GPFIDL_DEFAULT) &&
                                    pbuf[0] != L'\0') {
                                    paths.emplace_back(pbuf);
                                }
                                api.co_free(full);
                            }
                        }
                    }
                }
                if (cida) ::GlobalUnlock(cstg.hGlobal);
            }
            api.release_stg(&cstg);
        }
    }

    return paths;
}

[[nodiscard]] bool HasSupportedDropFormatDynamic(IDataObject* data_obj) noexcept {
    if (!data_obj) return false;
    FORMATETC hdrop_fmt{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    if (SUCCEEDED(data_obj->QueryGetData(&hdrop_fmt))) return true;
    static const CLIPFORMAT cf_fgd_w =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    static const CLIPFORMAT cf_fgd_a =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    static const CLIPFORMAT cf_cida =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_SHELLIDLIST));
    if (cf_fgd_w) {
        FORMATETC fmt{cf_fgd_w, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_obj->QueryGetData(&fmt))) return true;
    }
    if (cf_fgd_a) {
        FORMATETC fmt{cf_fgd_a, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_obj->QueryGetData(&fmt))) return true;
    }
    if (cf_cida) {
        FORMATETC fmt{cf_cida, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (SUCCEEDED(data_obj->QueryGetData(&fmt))) return true;
    }
    return false;
}

[[nodiscard]] std::vector<std::wstring> MaterializeVirtualFilesDynamic(
    const DynamicBridgeApis& api,
    IDataObject* data_obj,
    std::wstring& out_stage_root) {
    std::vector<std::wstring> staged_top_items;
    out_stage_root.clear();
    if (!data_obj) return staged_top_items;

    static const CLIPFORMAT cf_fgd_w =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW));
    static const CLIPFORMAT cf_fgd_a =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORA));
    static const CLIPFORMAT cf_contents =
        static_cast<CLIPFORMAT>(::RegisterClipboardFormatW(CFSTR_FILECONTENTS));
    if (!cf_contents) return staged_top_items;

    struct DescItem {
        std::wstring rel_path;
        bool is_directory{false};
        FILETIME write_time{};
        bool has_write_time{false};
    };
    std::vector<DescItem> items;

    auto sanitize_rel = [](std::wstring raw) -> std::wstring {
        for (wchar_t& ch : raw) {
            if (ch == L'/') ch = L'\\';
        }
        while (!raw.empty() && raw.front() == L'\\') raw.erase(raw.begin());
        while (!raw.empty() && raw.back() == L'\\') raw.pop_back();
        if (raw.empty() || raw.find(L':') != std::wstring::npos) return {};
        std::wstring out;
        size_t pos = 0;
        while (pos <= raw.size()) {
            const size_t sep = raw.find(L'\\', pos);
            std::wstring seg = (sep == std::wstring::npos)
                ? raw.substr(pos)
                : raw.substr(pos, sep - pos);
            if (seg.empty() || seg == L"." || seg == L"..") return {};
            for (wchar_t& ch : seg) {
                if (ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' || ch == L'?' || ch == L'*' || ch < 32) {
                    ch = L'_';
                }
            }
            if (!out.empty()) out.push_back(L'\\');
            out.append(seg);
            if (sep == std::wstring::npos) break;
            pos = sep + 1;
        }
        return out;
    };

    bool parsed_fgd = false;
    if (cf_fgd_w) {
        FORMATETC fmt{cf_fgd_w, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (SUCCEEDED(data_obj->GetData(&fmt, &stg))) {
            if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal) {
                const SIZE_T bytes = ::GlobalSize(stg.hGlobal);
                const auto* fgd = static_cast<const FILEGROUPDESCRIPTORW*>(::GlobalLock(stg.hGlobal));
                if (fgd &&
                    bytes >= offsetof(FILEGROUPDESCRIPTORW, fgd) &&
                    fgd->cItems > 0 &&
                    fgd->cItems <= 4096 &&
                    (bytes - offsetof(FILEGROUPDESCRIPTORW, fgd)) >=
                        static_cast<size_t>(fgd->cItems) * sizeof(FILEDESCRIPTORW)) {
                    items.reserve(fgd->cItems);
                    for (UINT i = 0; i < fgd->cItems; ++i) {
                        const FILEDESCRIPTORW& fd = fgd->fgd[i];
                        const size_t name_len = ::wcsnlen(fd.cFileName, MAX_PATH);
                        DescItem d{};
                        d.rel_path = sanitize_rel(std::wstring(fd.cFileName, name_len));
                        d.is_directory = ((fd.dwFlags & FD_ATTRIBUTES) != 0) &&
                                         ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if ((fd.dwFlags & FD_WRITESTIME) != 0) {
                            d.write_time = fd.ftLastWriteTime;
                            d.has_write_time = true;
                        }
                        items.push_back(std::move(d));
                    }
                    parsed_fgd = true;
                }
                if (fgd) ::GlobalUnlock(stg.hGlobal);
            }
            api.release_stg(&stg);
        }
    }

    if (!parsed_fgd && cf_fgd_a) {
        FORMATETC fmt{cf_fgd_a, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM stg{};
        if (SUCCEEDED(data_obj->GetData(&fmt, &stg))) {
            if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal) {
                const SIZE_T bytes = ::GlobalSize(stg.hGlobal);
                const auto* fgd = static_cast<const FILEGROUPDESCRIPTORA*>(::GlobalLock(stg.hGlobal));
                if (fgd &&
                    bytes >= offsetof(FILEGROUPDESCRIPTORA, fgd) &&
                    fgd->cItems > 0 &&
                    fgd->cItems <= 4096 &&
                    (bytes - offsetof(FILEGROUPDESCRIPTORA, fgd)) >=
                        static_cast<size_t>(fgd->cItems) * sizeof(FILEDESCRIPTORA)) {
                    items.reserve(fgd->cItems);
                    for (UINT i = 0; i < fgd->cItems; ++i) {
                        const FILEDESCRIPTORA& fd = fgd->fgd[i];
                        const int name_len = static_cast<int>(::strnlen(fd.cFileName, MAX_PATH));
                        std::wstring wname;
                        if (name_len > 0) {
                            const int needed = ::MultiByteToWideChar(
                                CP_ACP, 0, fd.cFileName, name_len, nullptr, 0);
                            if (needed > 0) {
                                wname.resize(static_cast<size_t>(needed));
                                ::MultiByteToWideChar(
                                    CP_ACP, 0, fd.cFileName, name_len, wname.data(), needed);
                            }
                        }
                        DescItem d{};
                        d.rel_path = sanitize_rel(std::move(wname));
                        d.is_directory = ((fd.dwFlags & FD_ATTRIBUTES) != 0) &&
                                         ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                        if ((fd.dwFlags & FD_WRITESTIME) != 0) {
                            d.write_time = fd.ftLastWriteTime;
                            d.has_write_time = true;
                        }
                        items.push_back(std::move(d));
                    }
                    parsed_fgd = true;
                }
                if (fgd) ::GlobalUnlock(stg.hGlobal);
            }
            api.release_stg(&stg);
        }
    }

    if (!parsed_fgd || items.empty()) return staged_top_items;

    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_len = ::GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (temp_len == 0 || temp_len >= std::size(temp_dir)) return staged_top_items;

    static std::atomic<uint32_t> s_seq{0};
    const uint32_t seq = s_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    wchar_t stage_name[64]{};
    ::swprintf_s(stage_name, L"wd_%llu_%u", static_cast<unsigned long long>(::GetTickCount64()), seq);
    const std::filesystem::path stage_root =
        std::filesystem::path(temp_dir) / L"LiteShellDropStage" / stage_name;
    std::error_code ec;
    std::filesystem::create_directories(stage_root, ec);

    std::unordered_set<std::wstring> top_seen;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& desc = items[i];
        if (desc.rel_path.empty()) continue;
        const std::filesystem::path out_path = stage_root / desc.rel_path;
        if (desc.is_directory) {
            std::filesystem::create_directories(out_path, ec);
        } else {
            if (out_path.has_parent_path()) {
                std::filesystem::create_directories(out_path.parent_path(), ec);
            }
            FORMATETC cfmt{
                cf_contents,
                nullptr,
                DVASPECT_CONTENT,
                static_cast<LONG>(i),
                TYMED_ISTREAM | TYMED_HGLOBAL};
            STGMEDIUM cstg{};
            HRESULT hr = data_obj->GetData(&cfmt, &cstg);
            if (FAILED(hr) && items.size() == 1) {
                cfmt.lindex = -1;
                hr = data_obj->GetData(&cfmt, &cstg);
            }
            if (FAILED(hr)) continue;

            HANDLE h_out = ::CreateFileW(
                out_path.c_str(),
                GENERIC_WRITE,
                FILE_SHARE_READ,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL,
                nullptr);
            bool wrote_ok = false;
            if (h_out != INVALID_HANDLE_VALUE) {
                if (cstg.tymed == TYMED_ISTREAM && cstg.pstm) {
                    LARGE_INTEGER zero{};
                    (void)cstg.pstm->Seek(zero, STREAM_SEEK_SET, nullptr);
                    std::vector<uint8_t> buf(65536);
                    wrote_ok = true;
                    while (true) {
                        ULONG cb_read = 0;
                        const HRESULT rhr = cstg.pstm->Read(
                            buf.data(), static_cast<ULONG>(buf.size()), &cb_read);
                        if (FAILED(rhr)) {
                            wrote_ok = false;
                            break;
                        }
                        if (cb_read == 0) break;
                        DWORD written = 0;
                        if (!::WriteFile(h_out, buf.data(), cb_read, &written, nullptr) ||
                            written != cb_read) {
                            wrote_ok = false;
                            break;
                        }
                        if (rhr == S_FALSE) break;
                    }
                } else if (cstg.tymed == TYMED_HGLOBAL && cstg.hGlobal) {
                    const SIZE_T sz = ::GlobalSize(cstg.hGlobal);
                    const void* ptr = ::GlobalLock(cstg.hGlobal);
                    if (ptr != nullptr || sz == 0) {
                        wrote_ok = true;
                        const auto* p = static_cast<const uint8_t*>(ptr);
                        SIZE_T rem = sz;
                        while (rem > 0) {
                            const DWORD chunk = static_cast<DWORD>((std::min<SIZE_T>)(rem, 64ULL * 1024ULL * 1024ULL));
                            DWORD written = 0;
                            if (!::WriteFile(h_out, p, chunk, &written, nullptr) || written != chunk) {
                                wrote_ok = false;
                                break;
                            }
                            p += written;
                            rem -= written;
                        }
                        if (ptr) ::GlobalUnlock(cstg.hGlobal);
                    }
                }
                if (wrote_ok && desc.has_write_time) {
                    (void)::SetFileTime(h_out, nullptr, nullptr, &desc.write_time);
                }
                ::CloseHandle(h_out);
                if (!wrote_ok) std::filesystem::remove(out_path, ec);
            }
            api.release_stg(&cstg);
            if (!wrote_ok) continue;
        }

        const size_t slash = desc.rel_path.find(L'\\');
        const std::wstring top_name =
            (slash == std::wstring::npos) ? desc.rel_path : desc.rel_path.substr(0, slash);
        std::wstring top_key = top_name;
        for (wchar_t& ch : top_key) ch = static_cast<wchar_t>(::towlower(ch));
        if (top_seen.insert(top_key).second) {
            staged_top_items.push_back((stage_root / top_name).wstring());
        }
    }

    if (!staged_top_items.empty()) {
        out_stage_root = stage_root.wstring();
    } else {
        std::filesystem::remove_all(stage_root, ec);
    }
    return staged_top_items;
}

struct BridgeThreadContext {
    DynamicBridgeApis api;
    HWND proxy_hwnd{nullptr};
    std::atomic<DWORD>* host_pid{nullptr};
    std::atomic<bool>* host_needs_drop_proxy{nullptr};
    DWORD self_pid{0};
    bool tracking_active{false};
    uint64_t capture_end_grace_until_ms{0};
    bool in_ole_drag_over{false};
    bool in_ole_drop{false};

    [[nodiscard]] HWND FindRealHostDropTargetAt(POINT pt) const noexcept {
        const DWORD target_host_pid = host_pid ? host_pid->load(std::memory_order_acquire) : 0;
        if (target_host_pid == 0) return nullptr;

        for (HWND h = ::GetTopWindow(nullptr); h != nullptr; h = ::GetWindow(h, GW_HWNDNEXT)) {
            if (h == proxy_hwnd) continue;
            if (!::IsWindowVisible(h) || ::IsIconic(h)) continue;

            const LONG_PTR ex = ::GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_LAYERED) != 0 && (ex & WS_EX_TRANSPARENT) != 0) {
                continue;
            }
            if ((ex & WS_EX_LAYERED) != 0) {
                BYTE alpha = 255;
                DWORD flags = 0;
                if (::GetLayeredWindowAttributes(h, nullptr, &alpha, &flags) &&
                    (flags & LWA_ALPHA) != 0 && alpha == 0) {
                    continue;
                }
            }
            if (api.dwm_get_attr) {
                DWORD cloaked = 0;
                if (SUCCEEDED(api.dwm_get_attr(h, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked))) &&
                    cloaked != 0) {
                    continue;
                }
            }

            RECT rc{};
            if (!::GetWindowRect(h, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) {
                continue;
            }
            if (!::PtInRect(&rc, pt)) {
                continue;
            }

            // First visible non-cloaked window containing pt determines who owns this pixel!
            DWORD pid = 0;
            ::GetWindowThreadProcessId(h, &pid);
            if (pid == target_host_pid && ::GetPropW(h, kDropTargetPropName) != nullptr) {
                return h;
            }
            return nullptr;
        }
        return nullptr;
    }

    void HideProxy() noexcept {
        if (proxy_hwnd && ::IsWindowVisible(proxy_hwnd)) {
            ::ShowWindow(proxy_hwnd, SW_HIDE);
        }
    }

    void ShowProxyCenteredAt(POINT pt) noexcept {
        if (!proxy_hwnd) return;
        const int x = pt.x - (kProxyBoxSizePx / 2);
        const int y = pt.y - (kProxyBoxSizePx / 2);
        ::SetWindowPos(
            proxy_hwnd,
            HWND_TOPMOST,
            x,
            y,
            kProxyBoxSizePx,
            kProxyBoxSizePx,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
};

thread_local BridgeThreadContext* g_tls_ctx = nullptr;

class MediumProxyDropTarget final : public IDropTarget {
public:
    explicit MediumProxyDropTarget(BridgeThreadContext* ctx) noexcept : ctx_(ctx) {
        if (ctx_ && ctx_->api.co_create) {
            void* helper = nullptr;
            if (SUCCEEDED(ctx_->api.co_create(
                    kClsidDragDropHelper, nullptr, CLSCTX_INPROC_SERVER, kIidIDropTargetHelper, &helper)) &&
                helper) {
                drop_helper_ = static_cast<IDropTargetHelper*>(helper);
            }
        }
    }

    ~MediumProxyDropTarget() noexcept {
        if (drop_helper_) {
            drop_helper_->Release();
            drop_helper_ = nullptr;
        }
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) noexcept override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualGuidInline(riid, kIidIUnknown) || IsEqualGuidInline(riid, kIidIDropTarget)) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() noexcept override { return ::InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() noexcept override {
        const ULONG c = ::InterlockedDecrement(&ref_);
        if (c == 0) delete this;
        return c;
    }

    STDMETHODIMP DragEnter(
        IDataObject* pDataObj,
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) noexcept override {
        if (!ctx_) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        ctx_->in_ole_drag_over = true;
        cached_paths_.clear();
        has_virtual_or_deferred_ = false;
        active_target_hwnd_ = nullptr;

        const POINT spt{pt.x, pt.y};
        HWND target_hwnd = ctx_->FindRealHostDropTargetAt(spt);
        if (!target_hwnd) {
            ctx_->HideProxy();
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }

        try {
            cached_paths_ = ExtractPathsFromDataObjectDynamic(ctx_->api, pDataObj);
            if (cached_paths_.empty()) {
                has_virtual_or_deferred_ = HasSupportedDropFormatDynamic(pDataObj);
            }
        } catch (...) {
        }

        const DWORD allowed = pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
        DWORD effect = DROPEFFECT_NONE;
        if (!cached_paths_.empty() || has_virtual_or_deferred_) {
            active_target_hwnd_ = target_hwnd;
            const uint32_t flags = has_virtual_or_deferred_
                ? liteshell::drop_bridge::kFlagHasVirtualOrDeferred
                : 0u;
            effect = pipe_.SendRequest(
                liteshell::drop_bridge::DropBridgeOp::DragEnter,
                target_hwnd,
                spt,
                grfKeyState,
                allowed,
                flags,
                {},
                cached_paths_);
        }

        if (drop_helper_ && pDataObj) {
            POINT win_pt = spt;
            (void)drop_helper_->DragEnter(ctx_->proxy_hwnd, pDataObj, &win_pt, effect);
            helper_entered_ = true;
        }
        if (pdwEffect) *pdwEffect = effect;
        return S_OK;
    }

    STDMETHODIMP DragOver(
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) noexcept override {
        if (!ctx_) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }

        const POINT spt{pt.x, pt.y};
        HWND target_hwnd = ctx_->FindRealHostDropTargetAt(spt);
        if (!target_hwnd) {
            if (active_target_hwnd_) {
                (void)pipe_.SendRequest(
                    liteshell::drop_bridge::DropBridgeOp::DragLeave,
                    active_target_hwnd_,
                    spt,
                    0,
                    0,
                    0,
                    {},
                    {});
                active_target_hwnd_ = nullptr;
            }
            ctx_->HideProxy();
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }

        // Slide proxy box if cursor approaches edge so fast moves never leave proxy prematurely.
        RECT prc{};
        if (::GetWindowRect(ctx_->proxy_hwnd, &prc)) {
            if (spt.x < prc.left + 16 || spt.x > prc.right - 16 ||
                spt.y < prc.top + 16 || spt.y > prc.bottom - 16) {
                ctx_->ShowProxyCenteredAt(spt);
            }
        }

        const DWORD allowed = pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);
        DWORD effect = DROPEFFECT_NONE;
        if (!cached_paths_.empty() || has_virtual_or_deferred_) {
            auto op = liteshell::drop_bridge::DropBridgeOp::DragOver;
            if (active_target_hwnd_ != target_hwnd) {
                if (active_target_hwnd_) {
                    (void)pipe_.SendRequest(
                        liteshell::drop_bridge::DropBridgeOp::DragLeave,
                        active_target_hwnd_,
                        spt,
                        0,
                        0,
                        0,
                        {},
                        {});
                }
                active_target_hwnd_ = target_hwnd;
                op = liteshell::drop_bridge::DropBridgeOp::DragEnter;
            }
            const uint32_t flags = has_virtual_or_deferred_
                ? liteshell::drop_bridge::kFlagHasVirtualOrDeferred
                : 0u;
            effect = pipe_.SendRequest(
                op,
                target_hwnd,
                spt,
                grfKeyState,
                allowed,
                flags,
                {},
                cached_paths_);
        }

        if (drop_helper_ && helper_entered_) {
            POINT win_pt = spt;
            (void)drop_helper_->DragOver(&win_pt, effect);
        }
        if (pdwEffect) *pdwEffect = effect;
        return S_OK;
    }

    STDMETHODIMP DragLeave() noexcept override {
        if (ctx_) {
            ctx_->in_ole_drag_over = false;
        }
        if (active_target_hwnd_) {
            (void)pipe_.SendRequest(
                liteshell::drop_bridge::DropBridgeOp::DragLeave,
                active_target_hwnd_,
                POINT{0, 0},
                0,
                0,
                0,
                {},
                {});
            active_target_hwnd_ = nullptr;
        }
        if (drop_helper_ && helper_entered_) {
            (void)drop_helper_->DragLeave();
            helper_entered_ = false;
        }
        cached_paths_.clear();
        has_virtual_or_deferred_ = false;
        return S_OK;
    }

    STDMETHODIMP Drop(
        IDataObject* pDataObj,
        DWORD grfKeyState,
        POINTL pt,
        DWORD* pdwEffect) noexcept override {
        if (!ctx_) {
            if (pdwEffect) *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }
        ctx_->in_ole_drop = true;
        ctx_->in_ole_drag_over = false;

        const POINT spt{pt.x, pt.y};
        HWND target_hwnd = active_target_hwnd_ ? active_target_hwnd_ : ctx_->FindRealHostDropTargetAt(spt);
        const DWORD allowed = pdwEffect ? *pdwEffect : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

        std::vector<std::wstring> drop_paths = cached_paths_;
        std::wstring stage_root;
        bool is_staged = false;

        if (drop_paths.empty() && pDataObj) {
            void* async_unk = nullptr;
            if (SUCCEEDED(pDataObj->QueryInterface(kIidIDataObjectAsyncCapability, &async_unk)) && async_unk) {
                auto* async_cap = static_cast<IDataObjectAsyncCapability*>(async_unk);
                BOOL is_async = FALSE;
                if (SUCCEEDED(async_cap->GetAsyncMode(&is_async)) && is_async) {
                    (void)async_cap->SetAsyncMode(VARIANT_FALSE);
                }
                async_cap->Release();
            }
            try {
                drop_paths = ExtractPathsFromDataObjectDynamic(ctx_->api, pDataObj);
                if (drop_paths.empty()) {
                    drop_paths = MaterializeVirtualFilesDynamic(ctx_->api, pDataObj, stage_root);
                    is_staged = !drop_paths.empty();
                }
            } catch (...) {
            }
        }

        DWORD effect = DROPEFFECT_NONE;
        if (target_hwnd && !drop_paths.empty()) {
            const uint32_t flags = is_staged ? liteshell::drop_bridge::kFlagIsStagedTemp : 0u;
            effect = pipe_.SendRequest(
                liteshell::drop_bridge::DropBridgeOp::Drop,
                target_hwnd,
                spt,
                grfKeyState,
                allowed,
                flags,
                stage_root,
                drop_paths);
        } else if (active_target_hwnd_) {
            (void)pipe_.SendRequest(
                liteshell::drop_bridge::DropBridgeOp::DragLeave,
                active_target_hwnd_,
                spt,
                0,
                0,
                0,
                {},
                {});
        }

        if (drop_helper_ && helper_entered_ && pDataObj) {
            POINT win_pt = spt;
            (void)drop_helper_->Drop(pDataObj, &win_pt, effect);
            helper_entered_ = false;
        }

        active_target_hwnd_ = nullptr;
        cached_paths_.clear();
        has_virtual_or_deferred_ = false;
        ctx_->HideProxy();
        ctx_->in_ole_drop = false;

        if (pdwEffect) *pdwEffect = effect;
        return S_OK;
    }

private:
    volatile LONG ref_{1};
    BridgeThreadContext* ctx_{nullptr};
    IDropTargetHelper* drop_helper_{nullptr};
    bool helper_entered_{false};
    DropBridgePipeClient pipe_;
    HWND active_target_hwnd_{nullptr};
    std::vector<std::wstring> cached_paths_;
    bool has_virtual_or_deferred_{false};
};

void CALLBACK OnCaptureWinEvent(
    HWINEVENTHOOK,
    DWORD event,
    HWND hwnd,
    LONG,
    LONG,
    DWORD,
    DWORD) noexcept {
    BridgeThreadContext* ctx = g_tls_ctx;
    if (!ctx || !ctx->proxy_hwnd || !ctx->host_needs_drop_proxy ||
        !ctx->host_needs_drop_proxy->load(std::memory_order_acquire)) {
        return;
    }

    const bool btn_down =
        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);

    if (event == EVENT_SYSTEM_CAPTURESTART) {
        DWORD pid = 0;
        if (hwnd) ::GetWindowThreadProcessId(hwnd, &pid);
        const DWORD host_pid = ctx->host_pid ? ctx->host_pid->load(std::memory_order_acquire) : 0;
        if (pid != 0 && pid != ctx->self_pid && pid != host_pid && btn_down) {
            ctx->tracking_active = true;
            ctx->capture_end_grace_until_ms = 0;
            ::SetTimer(ctx->proxy_hwnd, kTrackTimerId, kTrackTimerMs, nullptr);
        }
    } else if (event == EVENT_SYSTEM_CAPTUREEND) {
        if (ctx->tracking_active) {
            if (btn_down) {
                // Keep tracking briefly across app ReleaseCapture -> ole32 DoDragDrop SetCapture handoff.
                ctx->capture_end_grace_until_ms = ::GetTickCount64() + 500ULL;
            } else if (!ctx->in_ole_drop) {
                ctx->tracking_active = false;
                ::KillTimer(ctx->proxy_hwnd, kTrackTimerId);
                ctx->HideProxy();
            }
        }
    }
}

void ForwardDriveTopologyToHost(
    const BridgeThreadContext* ctx,
    DWORD unit_mask,
    bool is_removal,
    bool is_media) noexcept {
    if (unit_mask == 0) {
        return;
    }
    static const UINT s_bridge_msg =
        ::RegisterWindowMessageW(drop_bridge::kDriveTopologyBridgeMsgName);
    if (s_bridge_msg == 0) {
        return;
    }
    const DWORD expected_host_pid =
        (ctx && ctx->host_pid) ? ctx->host_pid->load(std::memory_order_acquire) : 0;
    HWND host_hwnd = nullptr;
    HWND probe = nullptr;
    while ((probe = ::FindWindowExW(
                nullptr, probe, drop_bridge::kHostControlWindowClassName, nullptr)) != nullptr) {
        if (expected_host_pid == 0) {
            host_hwnd = probe;
            break;
        }
        DWORD wnd_pid = 0;
        ::GetWindowThreadProcessId(probe, &wnd_pid);
        if (wnd_pid == expected_host_pid) {
            host_hwnd = probe;
            break;
        }
    }
    if (host_hwnd != nullptr) {
        const LPARAM flags =
            (is_removal ? drop_bridge::kDriveTopologyFlagRemoval : drop_bridge::kDriveTopologyFlagArrival) |
            (is_media ? drop_bridge::kDriveTopologyFlagMedia : 0);
        (void)::PostMessageW(host_hwnd, s_bridge_msg, static_cast<WPARAM>(unit_mask), flags);
    }
}

LRESULT CALLBACK ProxyWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) noexcept {
    if (msg == WM_DEVICECHANGE) {
        if ((wparam == DBT_DEVICEARRIVAL || wparam == DBT_DEVICEREMOVECOMPLETE) && lparam != 0) {
            const auto* hdr = reinterpret_cast<const DEV_BROADCAST_HDR*>(lparam);
            if (hdr->dbch_devicetype == DBT_DEVTYP_VOLUME &&
                hdr->dbch_size >= sizeof(DEV_BROADCAST_VOLUME)) {
                const auto* vol = reinterpret_cast<const DEV_BROADCAST_VOLUME*>(lparam);
                if (vol->dbcv_unitmask != 0) {
                    ForwardDriveTopologyToHost(
                        g_tls_ctx,
                        vol->dbcv_unitmask,
                        wparam == DBT_DEVICEREMOVECOMPLETE,
                        (vol->dbcv_flags & DBTF_MEDIA) != 0);
                }
            }
        }
        return TRUE;
    }
    if (msg == WM_TIMER && wparam == kTrackTimerId) {
        BridgeThreadContext* ctx = g_tls_ctx;
        if (!ctx) return 0;

        if (ctx->in_ole_drop) {
            return 0;
        }
        const bool btn_down =
            ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
            ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0);
        if (!btn_down) {
            ctx->tracking_active = false;
            ::KillTimer(hwnd, kTrackTimerId);
            ctx->HideProxy();
            return 0;
        }
        if (ctx->capture_end_grace_until_ms != 0 &&
            ::GetTickCount64() > ctx->capture_end_grace_until_ms &&
            !ctx->in_ole_drag_over) {
            ctx->tracking_active = false;
            ::KillTimer(hwnd, kTrackTimerId);
            ctx->HideProxy();
            return 0;
        }

        POINT pt{};
        if (!::GetCursorPos(&pt)) return 0;

        HWND target = ctx->FindRealHostDropTargetAt(pt);
        if (target != nullptr) {
            if (!::IsWindowVisible(hwnd)) {
                ctx->ShowProxyCenteredAt(pt);
            } else if (!ctx->in_ole_drag_over) {
                RECT prc{};
                if (::GetWindowRect(hwnd, &prc) && !::PtInRect(&prc, pt)) {
                    ctx->ShowProxyCenteredAt(pt);
                }
            }
        } else {
            ctx->HideProxy();
        }
        return 0;
    }
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace

void MediumShellBridgeServer::Start() noexcept {
    if (thread_ != nullptr) return;
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) return;
    DWORD tid = 0;
    thread_ = ::CreateThread(nullptr, 0, &MediumShellBridgeServer::ThreadProc, this, 0, &tid);
    thread_id_ = tid;
    if (!thread_) {
        LS_LOG_ERROR("MediumBridge", "CreateThread failed (err={})", static_cast<unsigned long>(::GetLastError()));
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
        thread_id_ = 0;
    }
}

void MediumShellBridgeServer::Stop() noexcept {
    if (stop_event_) {
        ::SetEvent(stop_event_);
    }
    if (thread_id_ != 0) {
        ::PostThreadMessageW(thread_id_, WM_QUIT, 0, 0);
    }
    if (thread_) {
        (void)::WaitForSingleObject(thread_, 2000);
        ::CloseHandle(thread_);
        thread_ = nullptr;
    }
    if (stop_event_) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    thread_id_ = 0;
}

void MediumShellBridgeServer::SetHostProcessId(DWORD host_pid) noexcept {
    host_pid_.store(host_pid, std::memory_order_release);
    const bool needs_proxy = (host_pid != 0) && CheckProcessNeedsDropProxy(host_pid);
    host_needs_drop_proxy_.store(needs_proxy, std::memory_order_release);
}

DWORD WINAPI MediumShellBridgeServer::ThreadProc(LPVOID param) noexcept {
    if (auto* self = static_cast<MediumShellBridgeServer*>(param)) {
        self->RunLoop();
    }
    return 0;
}

void MediumShellBridgeServer::RunLoop() noexcept {
    BridgeThreadContext ctx{};
    ctx.host_pid = &host_pid_;
    ctx.host_needs_drop_proxy = &host_needs_drop_proxy_;
    ctx.self_pid = ::GetCurrentProcessId();

    if (!ctx.api.LoadAndInit()) {
        LS_LOG_ERROR("MediumBridge", "Dynamic COM/OLE LoadAndInit failed");
        ctx.api.Shutdown();
        return;
    }
    g_tls_ctx = &ctx;

    const HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &ProxyWndProc;
    wc.hInstance = hinst;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<uintptr_t>(COLOR_WINDOW + 1));
    wc.lpszClassName = kDropProxyClassName;
    (void)::RegisterClassExW(&wc);

    HWND dummy_sw_hwnd = ::CreateWindowExW(
        0, L"Static", L"LiteShell_MediumShellWindows", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, hinst, nullptr);

    ctx.proxy_hwnd = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kDropProxyClassName,
        L"",
        WS_POPUP,
        0, 0, kProxyBoxSizePx, kProxyBoxSizePx,
        nullptr, nullptr, hinst, nullptr);

    if (ctx.proxy_hwnd) {
        ::SetLayeredWindowAttributes(ctx.proxy_hwnd, 0, 1, LWA_ALPHA);
    }

    // 1. Evict any pre-existing rundll32 CLSID_ShellWindows server in this session so
    //    Watchdog claims the primary Medium-IL COM registration slot.
    EvictStaleShellWindowsServer(ctx.api, GetCurrentSessionId());

    DWORD sw_cookie = 0;
    auto* sw_factory = new (std::nothrow) MediumShellWindowsClassFactory(&ctx.api, dummy_sw_hwnd);
    if (sw_factory) {
        const HRESULT reg_hr = ctx.api.co_reg_class(
            kClsidShellWindows,
            sw_factory,
            CLSCTX_LOCAL_SERVER,
            REGCLS_MULTIPLEUSE,
            &sw_cookie);
        if (FAILED(reg_hr)) {
            LS_LOG_WARN("MediumBridge", "CoRegisterClassObject(CLSID_ShellWindows) failed (hr=0x{:08X})", static_cast<uint32_t>(reg_hr));
        }
        sw_factory->Release();
    }

    DWORD tn_cookie = 0;
    auto* tn_factory = new (std::nothrow) MediumTrayNotifyClassFactory();
    if (tn_factory) {
        const HRESULT tn_hr = ctx.api.co_reg_class(
            kClsidTrayNotify,
            tn_factory,
            CLSCTX_LOCAL_SERVER,
            REGCLS_MULTIPLEUSE,
            &tn_cookie);
        if (FAILED(tn_hr)) {
            LS_LOG_WARN("MediumBridge", "CoRegisterClassObject(CLSID_TrayNotify) failed (hr=0x{:08X})", static_cast<uint32_t>(tn_hr));
        }
        tn_factory->Release();
    }

    // 2. Register Medium-IL OLE IDropTarget on hidden proxy overlay
    bool drop_registered = false;
    MediumProxyDropTarget* drop_target = nullptr;
    if (ctx.proxy_hwnd) {
        drop_target = new (std::nothrow) MediumProxyDropTarget(&ctx);
        if (drop_target) {
            const HRESULT drop_hr = ctx.api.reg_drag_drop(ctx.proxy_hwnd, drop_target);
            if (SUCCEEDED(drop_hr)) {
                drop_registered = true;
            } else {
                LS_LOG_WARN("MediumBridge", "RegisterDragDrop failed (hr=0x{:08X})", static_cast<uint32_t>(drop_hr));
            }
            drop_target->Release();
        }
    }

    HWINEVENTHOOK capture_hook = ::SetWinEventHook(
        EVENT_SYSTEM_CAPTURESTART,
        EVENT_SYSTEM_CAPTUREEND,
        nullptr,
        &OnCaptureWinEvent,
        0,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (capture_hook == nullptr) {
        LS_LOG_WARN("MediumBridge", "SetWinEventHook(CAPTURE) failed (err={})", static_cast<unsigned long>(::GetLastError()));
    }

    MSG msg{};
    while (true) {
        const DWORD wr = ::MsgWaitForMultipleObjectsEx(
            1, &stop_event_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wr == WAIT_OBJECT_0) {
            break;
        }
        bool quit = false;
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit = true;
                break;
            }
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
        if (quit) break;
    }

    if (capture_hook) {
        ::UnhookWinEvent(capture_hook);
    }
    if (ctx.proxy_hwnd) {
        ::KillTimer(ctx.proxy_hwnd, kTrackTimerId);
        if (drop_registered) {
            (void)ctx.api.rev_drag_drop(ctx.proxy_hwnd);
        }
        ::DestroyWindow(ctx.proxy_hwnd);
        ctx.proxy_hwnd = nullptr;
    }
    if (tn_cookie != 0) {
        (void)ctx.api.co_rev_class(tn_cookie);
    }
    if (sw_cookie != 0) {
        (void)ctx.api.co_rev_class(sw_cookie);
    }
    if (dummy_sw_hwnd) {
        ::DestroyWindow(dummy_sw_hwnd);
    }
    ::UnregisterClassW(kDropProxyClassName, hinst);
    g_tls_ctx = nullptr;
    ctx.api.Shutdown();
}

} // namespace liteshell::watchdog
