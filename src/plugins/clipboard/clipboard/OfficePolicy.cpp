#include "plugins/clipboard/clipboard/OfficePolicy.h"

#include "os/system/GlobalMemoryGuard.h"
#include "plugins/clipboard/clipboard/HtmlFormatProcessor.h"
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <oleidl.h>

namespace liteshell::plugins::clipboard {

namespace {

UINT GetExcludeFormat() noexcept {
    static const UINT fmt = ::RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
    return fmt;
}

UINT GetCanIncludeFormat() noexcept {
    static const UINT fmt = ::RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
    return fmt;
}

UINT GetViewerIgnoreFormat() noexcept {
    static const UINT fmt = ::RegisterClipboardFormatW(L"ClipboardViewerIgnore");
    return fmt;
}

} // namespace

bool OfficePolicy::IsPrivacyExcludedInOpenClipboard() noexcept {
    const UINT fmt_exclude = GetExcludeFormat();
    if (fmt_exclude != 0 && ::IsClipboardFormatAvailable(fmt_exclude)) {
        return true;
    }

    const UINT fmt_ignore = GetViewerIgnoreFormat();
    if (fmt_ignore != 0 && ::IsClipboardFormatAvailable(fmt_ignore)) {
        return true;
    }

    const UINT fmt_can_include = GetCanIncludeFormat();
    if (fmt_can_include != 0 && ::IsClipboardFormatAvailable(fmt_can_include)) {
        // Fail-closed: if CanIncludeInClipboardHistory is advertised, only allow capture
        // when we can unambiguously read a non-zero value inside the open clipboard lock.
        HGLOBAL hmem = ::GetClipboardData(fmt_can_include);
        if (!hmem) {
            return true;
        }
        os::ScopedGlobalLock lock(hmem);
        if (!lock || lock.Size() == 0) {
            return true;
        }
        if (lock.Size() >= sizeof(DWORD)) {
            DWORD val = 0;
            std::memcpy(&val, lock.Get(), sizeof(DWORD));
            if (val == 0) {
                return true;
            }
        } else {
            bool any_nonzero = false;
            const uint8_t* bytes = lock.Bytes();
            for (size_t i = 0; i < lock.Size(); ++i) {
                if (bytes[i] != 0) {
                    any_nonzero = true;
                    break;
                }
            }
            if (!any_nonzero) {
                return true;
            }
        }
    }

    return false;
}

bool OfficePolicy::IsSpreadsheetClipboardOwner() noexcept {
    HWND owner = ::GetClipboardOwner();
    if (!owner) {
        return false;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(owner, &pid);
    if (pid == 0) {
        return false;
    }

    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hproc) {
        return false;
    }

    wchar_t exe_path[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(exe_path));
    const BOOL ok = ::QueryFullProcessImageNameW(hproc, 0, exe_path, &len);
    ::CloseHandle(hproc);
    if (!ok || len == 0) {
        return false;
    }

    std::wstring filename = std::filesystem::path(exe_path).filename().wstring();
    for (wchar_t& ch : filename) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }

    return filename == L"excel.exe" || filename == L"et.exe" || filename == L"wps.exe";
}

bool OfficePolicy::ShouldSkipOversizedOfficeImage(
    std::wstring_view unicode_text,
    size_t html_bytes_len,
    size_t max_office_bytes) noexcept {
    if (html_bytes_len > (max_office_bytes / 4)) {
        return true;
    }
    if ((unicode_text.size() * sizeof(wchar_t)) > (max_office_bytes / 8)) {
        return true;
    }

    if (!unicode_text.empty()) {
        uint64_t rows = 1;
        uint64_t cur_cols = 1;
        uint64_t max_cols = 1;
        for (wchar_t ch : unicode_text) {
            if (ch == L'\t') {
                ++cur_cols;
                max_cols = (std::max)(max_cols, cur_cols);
            } else if (ch == L'\n') {
                ++rows;
                cur_cols = 1;
            }
        }
        if (unicode_text.back() == L'\n' && rows > 1) {
            --rows;
        }
        constexpr uint64_t kEstimatedBytesPerCell = 72ULL * 22ULL * 4ULL;
        const uint64_t max_cells = (max_office_bytes / kEstimatedBytesPerCell) + 1ULL;
        if (rows > max_cells || max_cols > max_cells || (rows * max_cols) > max_cells) {
            return true;
        }
    }

    return false;
}

PlainTextMetrics OfficePolicy::AnalyzePlainTextMetrics(std::wstring_view text) noexcept {
    PlainTextMetrics m{};
    if (text.empty()) {
        return m;
    }

    bool line_has_non_space = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L'\r' || ch == L'\n') {
            if (ch == L'\r' && (i + 1) < text.size() && text[i + 1] == L'\n') {
                ++i;
            }
            ++m.total_lines;
            if (!line_has_non_space) {
                ++m.empty_lines;
            }
            line_has_non_space = false;
        } else if (!std::iswspace(static_cast<wint_t>(ch))) {
            line_has_non_space = true;
        }
    }

    if (line_has_non_space) {
        ++m.total_lines;
    }
    return m;
}

namespace {

std::wstring ToLowerWide(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

bool IsExecutableOrBinaryExt(std::wstring_view lower_fname) noexcept {
    return lower_fname.ends_with(L".exe") || lower_fname.ends_with(L".dll") ||
           lower_fname.ends_with(L".com") || lower_fname.ends_with(L".sys");
}

bool IsWordTitleDelimiter(wchar_t ch) noexcept {
    return ch == L' ' || ch == L'\t' || ch == L'-' || ch == L'[' ||
           ch == L'(' || ch == L'*' || ch == L'\x2013' || ch == L'\x2014';
}

bool DoesPathMatchWordTitle(const std::filesystem::path& path, std::wstring_view lower_title) {
    const std::wstring fname = ToLowerWide(path.filename().wstring());
    if (fname.empty() || IsExecutableOrBinaryExt(fname)) {
        return false;
    }
    if (lower_title.empty()) {
        return true;
    }
    if (lower_title.starts_with(fname) &&
        (lower_title.size() == fname.size() || IsWordTitleDelimiter(lower_title[fname.size()]))) {
        return true;
    }
    const std::wstring stem = ToLowerWide(path.stem().wstring());
    if (!stem.empty() && lower_title.starts_with(stem) &&
        (lower_title.size() == stem.size() || IsWordTitleDelimiter(lower_title[stem.size()]))) {
        return true;
    }
    return false;
}

std::wstring GetActiveWordWindowLowerTitle(DWORD owner_pid) noexcept {
    if (owner_pid == 0) {
        return {};
    }

    auto read_opus_title = [owner_pid](HWND hwnd, std::wstring& out_lower_title) noexcept -> bool {
        if (!hwnd || !::IsWindowVisible(hwnd)) {
            return false;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(hwnd, &pid);
        if (pid != owner_pid) {
            return false;
        }
        wchar_t cls[32]{};
        if (::GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0 ||
            ::_wcsicmp(cls, L"OpusApp") != 0) {
            return false;
        }
        wchar_t title_buf[512]{};
        const int len = ::InternalGetWindowText(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
        if (len <= 0) {
            return false;
        }
        std::wstring_view view(title_buf, static_cast<size_t>(len));
        while (!view.empty() && (view.front() == L' ' || view.front() == L'\t')) {
            view.remove_prefix(1);
        }
        if (view.empty()) {
            return false;
        }
        out_lower_title = ToLowerWide(view);
        return true;
    };

    std::wstring result;
    if (read_opus_title(::GetForegroundWindow(), result)) {
        return result;
    }

    struct EnumCtx {
        decltype(read_opus_title)* reader;
        std::wstring* out;
    } ctx{&read_opus_title, &result};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lparam);
            if ((*c->reader)(hwnd, *c->out)) {
                return FALSE; // First visible OpusApp in Z-order is the active document window
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return result;
}

uint64_t QuerySafeLocalDocFileSize(const std::wstring& candidate, std::wstring_view lower_title) {
    if (candidate.size() <= 4 || !IsSafeLocalFixedDriveFile(candidate)) {
        return 0;
    }
    const std::filesystem::path p(candidate);
    if (!DoesPathMatchWordTitle(p, lower_title)) {
        return 0;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(candidate.c_str(), GetFileExInfoStandard, &fad) &&
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    }
    return 0;
}

uint64_t ScanDocSizeFromTextPaths(std::wstring_view raw_text, std::wstring_view lower_title) {
    uint64_t best_size = 0;
    size_t pos = 0;
    while (pos < raw_text.size()) {
        if (pos + 2 < raw_text.size() &&
            ((raw_text[pos] >= L'A' && raw_text[pos] <= L'Z') ||
             (raw_text[pos] >= L'a' && raw_text[pos] <= L'z')) &&
            raw_text[pos + 1] == L':' &&
            (raw_text[pos + 2] == L'\\' || raw_text[pos + 2] == L'/')) {
            const bool was_quoted = (pos > 0 && raw_text[pos - 1] == L'"');
            size_t end = pos + 3;
            while (end < raw_text.size() && raw_text[end] >= 0x20 &&
                   raw_text[end] != L'"' && raw_text[end] != L'<' &&
                   raw_text[end] != L'>' && raw_text[end] != L'|' &&
                   raw_text[end] != L'!' && raw_text[end] != L'#') {
                ++end;
            }
            auto trim_candidate = [](std::wstring_view sv) {
                while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'.')) {
                    sv.remove_suffix(1);
                }
                return std::wstring(sv);
            };

            std::wstring candidate = trim_candidate(raw_text.substr(pos, end - pos));
            uint64_t fsize = QuerySafeLocalDocFileSize(candidate, lower_title);
            if (fsize == 0 && !was_quoted) {
                const size_t space_pos = candidate.find(L' ');
                if (space_pos != std::wstring::npos && space_pos > 4) {
                    fsize = QuerySafeLocalDocFileSize(trim_candidate(std::wstring_view(candidate).substr(0, space_pos)), lower_title);
                }
            }
            if (fsize > best_size) {
                best_size = fsize;
            }
            pos = end;
        } else {
            ++pos;
        }
    }
    return best_size;
}

uint64_t SniffWordDocSizeViaRot(std::wstring_view lower_title) noexcept {
    try {
        Microsoft::WRL::ComPtr<IRunningObjectTable> rot;
        if (FAILED(::GetRunningObjectTable(0, &rot)) || !rot) {
            return 0;
        }
        Microsoft::WRL::ComPtr<IEnumMoniker> enum_moniker;
        if (FAILED(rot->EnumRunning(&enum_moniker)) || !enum_moniker) {
            return 0;
        }
        Microsoft::WRL::ComPtr<IBindCtx> bind_ctx;
        if (FAILED(::CreateBindCtx(0, &bind_ctx)) || !bind_ctx) {
            return 0;
        }

        uint64_t max_matched_size = 0;
        Microsoft::WRL::ComPtr<IMoniker> moniker;
        while (enum_moniker->Next(1, &moniker, nullptr) == S_OK) {
            DWORD mksys = 0;
            // MKSYS_FILEMONIKER unmarshals by value in-proc without calling into WINWORD.EXE.
            if (moniker && moniker->IsSystemMoniker(&mksys) == S_OK && mksys == MKSYS_FILEMONIKER) {
                LPOLESTR display_name = nullptr;
                if (SUCCEEDED(moniker->GetDisplayName(bind_ctx.Get(), nullptr, &display_name)) && display_name) {
                    const uint64_t fsize = ScanDocSizeFromTextPaths(display_name, lower_title);
                    ::CoTaskMemFree(display_name);
                    if (fsize > max_matched_size) {
                        max_matched_size = fsize;
                    }
                }
            }
            moniker.Reset();
        }
        return max_matched_size;
    } catch (...) {
        return 0;
    }
}

uint64_t SniffWordDocSizeViaProcessCmdLine(DWORD owner_pid, std::wstring_view lower_title) noexcept {
    if (owner_pid == 0) {
        return 0;
    }
    struct UnicodeStringView {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };
    using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto pfn_query_proc = reinterpret_cast<NtQueryInformationProcessFn>(
        ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    if (!pfn_query_proc) {
        return 0;
    }

    HANDLE hproc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner_pid);
    if (!hproc) {
        return 0;
    }

    uint64_t result = 0;
    try {
        alignas(void*) uint8_t buf[8192]{};
        ULONG ret_len = 0;
        constexpr ULONG kProcessCommandLineInformation = 60;
        if (pfn_query_proc(hproc, kProcessCommandLineInformation, buf, sizeof(buf), &ret_len) >= 0 &&
            ret_len >= sizeof(UnicodeStringView)) {
            const auto* ustr = reinterpret_cast<const UnicodeStringView*>(buf);
            if (ustr->Buffer && ustr->Length >= sizeof(wchar_t)) {
                const auto* buf_end = reinterpret_cast<const uint8_t*>(buf) + sizeof(buf);
                const auto* str_bytes = reinterpret_cast<const uint8_t*>(ustr->Buffer);
                if (str_bytes >= buf && str_bytes + ustr->Length <= buf_end) {
                    result = ScanDocSizeFromTextPaths(
                        std::wstring_view(ustr->Buffer, ustr->Length / sizeof(wchar_t)),
                        lower_title);
                }
            }
        }
    } catch (...) {
        result = 0;
    }
    ::CloseHandle(hproc);
    return result;
}

uint64_t SniffWordDocSizeViaRegistryMru(std::wstring_view lower_title) noexcept {
    if (lower_title.empty()) {
        return 0;
    }
    try {
        // 1. Check Reading Locations (sorted by highest ISO-8601 Datetime among title matches)
        HKEY h_rl_root = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Office\\16.0\\Word\\Reading Locations",
                0,
                KEY_READ,
                &h_rl_root) == ERROR_SUCCESS) {
            uint64_t best_size = 0;
            std::wstring best_dt;
            wchar_t subkey_name[128]{};
            for (DWORD idx = 0; idx < 256; ++idx) {
                DWORD subkey_len = static_cast<DWORD>(std::size(subkey_name));
                if (::RegEnumKeyExW(h_rl_root, idx, subkey_name, &subkey_len, nullptr, nullptr, nullptr, nullptr) !=
                    ERROR_SUCCESS) {
                    break;
                }
                HKEY h_sub = nullptr;
                if (::RegOpenKeyExW(h_rl_root, subkey_name, 0, KEY_READ, &h_sub) == ERROR_SUCCESS) {
                    wchar_t path_buf[1024]{};
                    DWORD path_bytes = sizeof(path_buf) - sizeof(wchar_t);
                    DWORD type = 0;
                    if (::RegQueryValueExW(
                            h_sub,
                            L"File Path",
                            nullptr,
                            &type,
                            reinterpret_cast<LPBYTE>(path_buf),
                            &path_bytes) == ERROR_SUCCESS &&
                        type == REG_SZ) {
                        const uint64_t fsize = ScanDocSizeFromTextPaths(path_buf, lower_title);
                        if (fsize > 0) {
                            wchar_t dt_buf[64]{};
                            DWORD dt_bytes = sizeof(dt_buf) - sizeof(wchar_t);
                            std::wstring dt;
                            if (::RegQueryValueExW(
                                    h_sub,
                                    L"Datetime",
                                    nullptr,
                                    &type,
                                    reinterpret_cast<LPBYTE>(dt_buf),
                                    &dt_bytes) == ERROR_SUCCESS &&
                                type == REG_SZ) {
                                dt.assign(dt_buf);
                            }
                            if (best_size == 0 || dt > best_dt || (dt == best_dt && fsize > best_size)) {
                                best_size = fsize;
                                best_dt = std::move(dt);
                            }
                        }
                    }
                    ::RegCloseKey(h_sub);
                }
            }
            ::RegCloseKey(h_rl_root);
            if (best_size > 0) {
                return best_size;
            }
        }

        // 2. Check File MRU keys (Item 1 .. Item 16 in MRU order)
        auto check_file_mru_key = [&](HKEY h_mru) -> uint64_t {
            for (DWORD item_idx = 1; item_idx <= 16; ++item_idx) {
                const std::wstring val_name = L"Item " + std::to_wstring(item_idx);
                wchar_t val_buf[1280]{};
                DWORD val_bytes = sizeof(val_buf) - sizeof(wchar_t);
                DWORD type = 0;
                if (::RegQueryValueExW(
                        h_mru,
                        val_name.c_str(),
                        nullptr,
                        &type,
                        reinterpret_cast<LPBYTE>(val_buf),
                        &val_bytes) != ERROR_SUCCESS) {
                    if (item_idx == 1) break;
                    continue;
                }
                if (type == REG_SZ) {
                    if (const uint64_t fsize = ScanDocSizeFromTextPaths(val_buf, lower_title); fsize > 0) {
                        return fsize;
                    }
                }
            }
            return 0;
        };

        HKEY h_direct_mru = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Office\\16.0\\Word\\File MRU",
                0,
                KEY_READ,
                &h_direct_mru) == ERROR_SUCCESS) {
            const uint64_t fsize = check_file_mru_key(h_direct_mru);
            ::RegCloseKey(h_direct_mru);
            if (fsize > 0) {
                return fsize;
            }
        }

        HKEY h_user_mru = nullptr;
        if (::RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Office\\16.0\\Word\\User MRU",
                0,
                KEY_READ,
                &h_user_mru) == ERROR_SUCCESS) {
            wchar_t id_name[128]{};
            uint64_t found_size = 0;
            for (DWORD idx = 0; idx < 16 && found_size == 0; ++idx) {
                DWORD id_len = static_cast<DWORD>(std::size(id_name));
                if (::RegEnumKeyExW(h_user_mru, idx, id_name, &id_len, nullptr, nullptr, nullptr, nullptr) !=
                    ERROR_SUCCESS) {
                    break;
                }
                const std::wstring mru_subpath = std::wstring(id_name) + L"\\File MRU";
                HKEY h_sub_mru = nullptr;
                if (::RegOpenKeyExW(h_user_mru, mru_subpath.c_str(), 0, KEY_READ, &h_sub_mru) == ERROR_SUCCESS) {
                    found_size = check_file_mru_key(h_sub_mru);
                    ::RegCloseKey(h_sub_mru);
                }
            }
            ::RegCloseKey(h_user_mru);
            if (found_size > 0) {
                return found_size;
            }
        }
    } catch (...) {
    }
    return 0;
}

} // namespace

uint64_t OfficePolicy::SniffWordDocumentSizeFromClipboard(
    UINT cf_object_descriptor,
    UINT cf_object_link) noexcept {
    // 1. Inspect Object Descriptor (eagerly rendered embed metadata; never creates OLE_LINK bookmarks)
    if (cf_object_descriptor != 0 && ::IsClipboardFormatAvailable(cf_object_descriptor)) {
        if (HGLOBAL h_obj = ::GetClipboardData(cf_object_descriptor)) {
            const size_t raw_size = static_cast<size_t>(::GlobalSize(h_obj));
            if (raw_size >= sizeof(OBJECTDESCRIPTOR) && raw_size <= 65536) {
                os::ScopedGlobalLock lock(h_obj);
                if (lock) {
                    const auto* od = static_cast<const OBJECTDESCRIPTOR*>(lock.Get());
                    if (od->dwSrcOfCopy >= sizeof(OBJECTDESCRIPTOR) &&
                        static_cast<size_t>(od->dwSrcOfCopy) + sizeof(wchar_t) <= raw_size) {
                        const auto* src_str = reinterpret_cast<const wchar_t*>(lock.Bytes() + od->dwSrcOfCopy);
                        const size_t max_wchars = (raw_size - od->dwSrcOfCopy) / sizeof(wchar_t);
                        size_t wlen = 0;
                        while (wlen < max_wchars && src_str[wlen] != L'\0') {
                            ++wlen;
                        }
                        if (const uint64_t fsize = ScanDocSizeFromTextPaths(std::wstring_view(src_str, wlen), {});
                            fsize > 0) {
                            return fsize;
                        }
                    }
                }
            }
        }
    }

    // 2. NEVER call GetClipboardData(cf_object_link): Word delay-renders ObjectLink and mutates
    //    the live document by inserting hidden OLE_LINKn bookmarks, causing a 2nd copy of the same
    //    selection to change HTML/RTF markup and dirtying saved documents.
    //    Instead, only query format availability (unsaved Word documents cannot offer ObjectLink).
    if (cf_object_link == 0 || !::IsClipboardFormatAvailable(cf_object_link)) {
        return 0;
    }

    HWND clip_owner = ::GetClipboardOwner();
    if (!clip_owner) {
        return 0;
    }
    DWORD owner_pid = 0;
    ::GetWindowThreadProcessId(clip_owner, &owner_pid);
    if (owner_pid == 0) {
        return 0;
    }

    const std::wstring lower_title = GetActiveWordWindowLowerTitle(owner_pid);

    if (const uint64_t rot_size = SniffWordDocSizeViaRot(lower_title); rot_size > 0) {
        return rot_size;
    }
    if (const uint64_t cmd_size = SniffWordDocSizeViaProcessCmdLine(owner_pid, lower_title); cmd_size > 0) {
        return cmd_size;
    }
    if (const uint64_t mru_size = SniffWordDocSizeViaRegistryMru(lower_title); mru_size > 0) {
        return mru_size;
    }

    return 0;
}

bool OfficePolicy::EvaluateHtmlForSmallTier(
    const std::vector<uint8_t>& html_bytes,
    uint64_t max_total_img_bytes) {
    if (html_bytes.empty()) {
        return true;
    }
    if (html_bytes.size() > TierLimits::kSmallMaxHtmlBytes) {
        return false;
    }

    const std::string_view html(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size());
    if (FindIgnoreCase(html, "<o:ole") != std::string_view::npos) {
        return false;
    }

    const std::filesystem::path base_dir = DetectHtmlBaseDir(html);
    if (!base_dir.empty() && IsSafeLocalFixedDriveFile(base_dir.wstring())) {
        std::wstring search_pattern = base_dir.lexically_normal().wstring();
        if (!search_pattern.empty() && search_pattern.back() != L'\\') {
            search_pattern.push_back(L'\\');
        }
        search_pattern.push_back(L'*');

        WIN32_FIND_DATAW fd{};
        HANDLE h_find = ::FindFirstFileExW(
            search_pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (h_find != INVALID_HANDLE_VALUE) {
            size_t image_count = 0;
            uint64_t total_image_bytes = 0;
            bool within_small_limit = true;
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    std::wstring lower_name = fd.cFileName;
                    for (wchar_t& ch : lower_name) ch = static_cast<wchar_t>(std::towlower(ch));
                    if (!IsWordAuxiliaryHtmlFile(lower_name)) {
                        const uint64_t fsize =
                            (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | static_cast<uint64_t>(fd.nFileSizeLow);
                        ++image_count;
                        total_image_bytes += fsize;
                        if (image_count > TierLimits::kSmallMaxImageCount ||
                            total_image_bytes > max_total_img_bytes) {
                            within_small_limit = false;
                            break;
                        }
                    }
                }
            } while (::FindNextFileW(h_find, &fd));
            ::FindClose(h_find);
            if (!within_small_limit) {
                return false;
            }
        }
    }

    return true;
}

} // namespace liteshell::plugins::clipboard
