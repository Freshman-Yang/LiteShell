#include "plugins/clipboard/clipboard/HtmlFormatProcessor.h"

#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <unordered_map>

namespace liteshell::plugins::clipboard {

namespace {

struct HtmlUriScanCache {
    bool initialized = false;
    bool src_done = false;
    bool href_done = false;
    size_t src_pos = std::string_view::npos;
    size_t href_pos = std::string_view::npos;
};

int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool StartsWithIgnoreCase(std::string_view str, std::string_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        unsigned char c1 = static_cast<unsigned char>(str[i]);
        unsigned char c2 = static_cast<unsigned char>(prefix[i]);
        if (c1 >= 'A' && c1 <= 'Z') c1 += ('a' - 'A');
        if (c2 >= 'A' && c2 <= 'Z') c2 += ('a' - 'A');
        if (c1 != c2) {
            return false;
        }
    }
    return true;
}

std::string UrlUnescape(std::string_view uri) {
    std::string unescaped;
    unescaped.reserve(uri.size());
    for (size_t i = 0; i < uri.size(); ++i) {
        const char ch = uri[i];
        if (ch == '\r' || ch == '\n') {
            continue;
        }
        if (ch == '%' && i + 2 < uri.size()) {
            size_t i1 = i + 1;
            while (i1 < uri.size() && (uri[i1] == '\r' || uri[i1] == '\n')) ++i1;
            size_t i2 = i1 + 1;
            while (i2 < uri.size() && (uri[i2] == '\r' || uri[i2] == '\n')) ++i2;
            if (i2 < uri.size()) {
                const int hi = HexVal(uri[i1]);
                const int lo = HexVal(uri[i2]);
                if (hi >= 0 && lo >= 0) {
                    unescaped.push_back(static_cast<char>((hi << 4) | lo));
                    i = i2;
                    continue;
                }
            }
        }
        unescaped.push_back(ch == '/' ? '\\' : ch);
    }
    return unescaped;
}

bool IsSupportedHtmlAssetExtension(std::wstring_view lower_file_name) noexcept {
    return lower_file_name.ends_with(L".png") ||
           lower_file_name.ends_with(L".jpg") ||
           lower_file_name.ends_with(L".jpeg") ||
           lower_file_name.ends_with(L".gif") ||
           lower_file_name.ends_with(L".bmp") ||
           lower_file_name.ends_with(L".webp") ||
           lower_file_name.ends_with(L".ico") ||
           lower_file_name.ends_with(L".tif") ||
           lower_file_name.ends_with(L".tiff") ||
           lower_file_name.ends_with(L".dib") ||
           lower_file_name.ends_with(L".emf") ||
           lower_file_name.ends_with(L".wmf") ||
           lower_file_name.ends_with(L".emz") ||
           lower_file_name.ends_with(L".wmz") ||
           lower_file_name.ends_with(L".svg") ||
           lower_file_name.ends_with(L".css");
}

bool IsOfficeTempClipPath(std::wstring_view lower_norm_path) noexcept {
    return lower_norm_path.find(L"\\msohtmlclip") != std::wstring_view::npos ||
           lower_norm_path.find(L"\\msoclip") != std::wstring_view::npos;
}

std::wstring ResolveHtmlLocalFilePath(std::string_view raw_uri, const std::filesystem::path& base_dir) {
    while (!raw_uri.empty() &&
           (raw_uri.front() == ' ' || raw_uri.front() == '\t' || raw_uri.front() == '\r' || raw_uri.front() == '\n')) {
        raw_uri.remove_prefix(1);
    }
    while (!raw_uri.empty() &&
           (raw_uri.back() == ' ' || raw_uri.back() == '\t' || raw_uri.back() == '\r' || raw_uri.back() == '\n')) {
        raw_uri.remove_suffix(1);
    }
    if (raw_uri.empty()) {
        return {};
    }

    if (StartsWithIgnoreCase(raw_uri, "data:") ||
        StartsWithIgnoreCase(raw_uri, "http:") ||
        StartsWithIgnoreCase(raw_uri, "https:") ||
        StartsWithIgnoreCase(raw_uri, "blob:") ||
        StartsWithIgnoreCase(raw_uri, "cid:") ||
        StartsWithIgnoreCase(raw_uri, "mailto:") ||
        StartsWithIgnoreCase(raw_uri, "javascript:") ||
        StartsWithIgnoreCase(raw_uri, "about:") ||
        raw_uri.starts_with("#") ||
        raw_uri.starts_with("//") ||
        raw_uri.starts_with("\\\\")) {
        return {};
    }

    if (StartsWithIgnoreCase(raw_uri, "file://")) {
        raw_uri.remove_prefix(7);
        if (StartsWithIgnoreCase(raw_uri, "localhost/")) {
            raw_uri.remove_prefix(10);
        }
        std::string unescaped = UrlUnescape(raw_uri);
        if (unescaped.find('\0') != std::string::npos) {
            return {};
        }
        std::string_view u_view(unescaped);
        while (u_view.size() >= 3 && (u_view[0] == '\\' || u_view[0] == '/') &&
               ((u_view[1] >= 'A' && u_view[1] <= 'Z') || (u_view[1] >= 'a' && u_view[1] <= 'z')) &&
               (u_view[2] == ':' || u_view[2] == '|')) {
            u_view.remove_prefix(1);
        }
        std::string cleaned(u_view);
        if (cleaned.size() >= 2 && cleaned[1] == '|') {
            cleaned[1] = ':';
        }
        const std::wstring wide_path = Utf8OrAcpToWide(cleaned);
        if (!wide_path.empty()) {
            const std::wstring norm = std::filesystem::path(wide_path).lexically_normal().wstring();
            if (IsSafeLocalFixedDriveFile(norm)) {
                return norm;
            }
        }
        return {};
    }

    std::string unescaped = UrlUnescape(raw_uri);
    if (unescaped.find('\0') != std::string::npos ||
        unescaped.starts_with("\\\\") || unescaped.starts_with("//")) {
        return {};
    }
    while (!unescaped.empty() && (unescaped.front() == '\\' || unescaped.front() == '/')) {
        unescaped.erase(unescaped.begin());
    }

    if (unescaped.size() >= 3 &&
        ((unescaped[0] >= 'A' && unescaped[0] <= 'Z') || (unescaped[0] >= 'a' && unescaped[0] <= 'z')) &&
        (unescaped[1] == ':' || unescaped[1] == '|') &&
        (unescaped[2] == '\\' || unescaped[2] == '/')) {
        if (unescaped[1] == '|') {
            unescaped[1] = ':';
        }
        const std::wstring wide_path = Utf8OrAcpToWide(unescaped);
        if (!wide_path.empty()) {
            const std::wstring norm = std::filesystem::path(wide_path).lexically_normal().wstring();
            if (IsSafeLocalFixedDriveFile(norm)) {
                return norm;
            }
        }
        return {};
    }

    const std::wstring rel_wide = Utf8OrAcpToWide(unescaped);
    if (rel_wide.empty()) {
        return {};
    }

    if (StartsWithIgnoreCase(unescaped, "msohtmlclip") || StartsWithIgnoreCase(unescaped, "msoclip")) {
        wchar_t temp_path[MAX_PATH + 1]{};
        const DWORD len = ::GetTempPathW(MAX_PATH, temp_path);
        if (len > 0 && len <= MAX_PATH) {
            const std::wstring norm = (std::filesystem::path(temp_path) / rel_wide).lexically_normal().wstring();
            if (IsSafeLocalFixedDriveFile(norm)) {
                return norm;
            }
        }
    }

    if (!base_dir.empty()) {
        const std::wstring base_str = base_dir.lexically_normal().wstring();
        if (!IsSafeLocalFixedDriveFile(base_str)) {
            return {};
        }

        const std::filesystem::path candidate = (base_dir / rel_wide).lexically_normal();
        if (IsSafeLocalFixedDriveFile(candidate.wstring()) &&
            ::GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return candidate.wstring();
        }

        const std::filesystem::path file_only = std::filesystem::path(rel_wide).filename();
        if (!file_only.empty()) {
            const std::filesystem::path direct_candidate = (base_dir / file_only).lexically_normal();
            if (IsSafeLocalFixedDriveFile(direct_candidate.wstring()) &&
                ::GetFileAttributesW(direct_candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return direct_candidate.wstring();
            }
            const std::filesystem::path word_candidate = (base_dir / L"01" / file_only).lexically_normal();
            if (IsSafeLocalFixedDriveFile(word_candidate.wstring()) &&
                ::GetFileAttributesW(word_candidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                return word_candidate.wstring();
            }
        }
        if (IsSafeLocalFixedDriveFile(candidate.wstring())) {
            return candidate.wstring();
        }
    }

    return {};
}

bool IsHtmlResourceUri(std::string_view html, size_t uri_start) noexcept {
    const size_t tag_start = html.rfind('<', uri_start);
    if (tag_start == std::string_view::npos) {
        return false;
    }
    const size_t tag_end = html.find('>', tag_start);
    if (tag_end == std::string_view::npos || tag_end < uri_start) {
        return false;
    }
    size_t name_end = tag_start + 1;
    while (name_end < html.size() &&
           html[name_end] != ' ' && html[name_end] != '\t' &&
           html[name_end] != '\r' && html[name_end] != '\n' && html[name_end] != '>') {
        ++name_end;
    }
    const std::string_view name = html.substr(tag_start + 1, name_end - tag_start - 1);
    const auto equals_name = [&name](std::string_view expected) noexcept {
        return name.size() == expected.size() && StartsWithIgnoreCase(name, expected);
    };
    if (equals_name("img") || equals_name("v:imagedata") || equals_name("v:fill") ||
        equals_name("source") || equals_name("input")) {
        return true;
    }
    if (equals_name("link")) {
        return FindIgnoreCase(html.substr(tag_start, tag_end - tag_start), "stylesheet") != std::string_view::npos;
    }
    return false;
}

bool FindNextHtmlUriAttribute(
    std::string_view html,
    size_t search_pos,
    size_t& out_uri_start,
    size_t& out_uri_end,
    char& out_quote_char,
    size_t& out_next_search_pos,
    HtmlUriScanCache* cache = nullptr) noexcept {
    HtmlUriScanCache local_cache;
    HtmlUriScanCache& c = cache ? *cache : local_cache;
    while (search_pos < html.size()) {
        if (!c.src_done && (!c.initialized || (c.src_pos != std::string_view::npos && c.src_pos < search_pos))) {
            c.src_pos = FindIgnoreCase(html, "src", search_pos);
            if (c.src_pos == std::string_view::npos) c.src_done = true;
        }
        if (!c.href_done && (!c.initialized || (c.href_pos != std::string_view::npos && c.href_pos < search_pos))) {
            c.href_pos = FindIgnoreCase(html, "href", search_pos);
            if (c.href_pos == std::string_view::npos) c.href_done = true;
        }
        c.initialized = true;

        const size_t src_pos = c.src_done ? std::string_view::npos : c.src_pos;
        const size_t href_pos = c.href_done ? std::string_view::npos : c.href_pos;
        size_t attr_pos = std::string_view::npos;
        size_t attr_name_len = 0;

        if (src_pos != std::string_view::npos && (href_pos == std::string_view::npos || src_pos <= href_pos)) {
            attr_pos = src_pos;
            attr_name_len = 3;
        } else if (href_pos != std::string_view::npos) {
            attr_pos = href_pos;
            attr_name_len = 4;
        } else {
            return false;
        }

        if (attr_pos > 0) {
            const char prev = html[attr_pos - 1];
            if (prev != ' ' && prev != '\t' && prev != '\r' && prev != '\n' &&
                prev != '"' && prev != '\'' && prev != ':' && prev != '<') {
                search_pos = attr_pos + attr_name_len;
                continue;
            }
        }

        size_t eq_pos = attr_pos + attr_name_len;
        while (eq_pos < html.size() &&
               (html[eq_pos] == ' ' || html[eq_pos] == '\t' || html[eq_pos] == '\r' || html[eq_pos] == '\n')) {
            ++eq_pos;
        }
        if (eq_pos >= html.size() || html[eq_pos] != '=') {
            search_pos = attr_pos + attr_name_len;
            continue;
        }

        size_t val_start = eq_pos + 1;
        while (val_start < html.size() &&
               (html[val_start] == ' ' || html[val_start] == '\t' || html[val_start] == '\r' || html[val_start] == '\n')) {
            ++val_start;
        }
        if (val_start >= html.size()) {
            return false;
        }

        const char quote_char = html[val_start];
        size_t uri_start = val_start;
        size_t uri_end = std::string_view::npos;

        if (quote_char == '"' || quote_char == '\'') {
            uri_start = val_start + 1;
            uri_end = html.find(quote_char, uri_start);
        } else {
            uri_end = html.find_first_of(" \t\r\n>", uri_start);
        }

        // Allow longer data:image/...;base64 URIs up to 32 MB while bounding file URIs reasonably
        const size_t max_uri_len = StartsWithIgnoreCase(html.substr(uri_start, (std::min<size_t>)(16, html.size() - uri_start)), "data:image/")
            ? (32ULL * 1024ULL * 1024ULL)
            : 4096ULL;
        if (uri_end == std::string_view::npos || uri_end <= uri_start || (uri_end - uri_start) > max_uri_len) {
            search_pos = val_start + 1;
            continue;
        }

        out_uri_start = uri_start;
        out_uri_end = uri_end;
        out_quote_char = (quote_char == '"' || quote_char == '\'') ? quote_char : '\0';
        out_next_search_pos = (out_quote_char != '\0') ? (uri_end + 1) : uri_end;
        return true;
    }
    return false;
}

std::string PathToFileUri(const std::wstring& wide_path) {
    const std::string u8 = os::FileSystemUtils::WideToUtf8(wide_path);
    if (u8.empty()) {
        return {};
    }

    std::string uri = "file:///";
    uri.reserve(8 + u8.size() * 3);
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : u8) {
        if (c == '\\') {
            uri.push_back('/');
        } else if (c == ' ' || c == '%' || c == '#' || c == '?' || c == '"' || c == '\'' || c < 0x20 || c >= 0x7F) {
            uri.push_back('%');
            uri.push_back(kHex[(c >> 4) & 0x0F]);
            uri.push_back(kHex[c & 0x0F]);
        } else {
            uri.push_back(static_cast<char>(c));
        }
    }
    return uri;
}

void PatchCfHtmlOffsets(std::string& html) {
    const std::string_view view(html);
    const size_t html_tag_pos = FindIgnoreCase(view, "<html");
    const size_t start_frag_marker = FindIgnoreCase(view, "<!--StartFragment-->");
    const size_t end_frag_marker = FindIgnoreCase(view, "<!--EndFragment-->");
    if (html_tag_pos == std::string_view::npos ||
        start_frag_marker == std::string_view::npos ||
        end_frag_marker == std::string_view::npos) {
        return;
    }
    if (start_frag_marker < html_tag_pos || end_frag_marker < start_frag_marker + 20) {
        return;
    }

    std::string header = "Version:1.0\r\n";
    static constexpr const char* kKeys[] = {
        "StartHTML:", "EndHTML:", "StartFragment:",
        "EndFragment:", "StartSelection:", "EndSelection:"
    };
    for (const char* key : kKeys) {
        header.append(key);
        header.append("0000000000\r\n");
    }

    const std::string_view old_header = view.substr(0, html_tag_pos);
    const size_t source_pos = FindIgnoreCase(old_header, "SourceURL:");
    if (source_pos != std::string_view::npos) {
        const size_t source_end = old_header.find_first_of("\r\n", source_pos);
        header.append(old_header.substr(
            source_pos,
            source_end == std::string_view::npos ? (old_header.size() - source_pos) : (source_end - source_pos)));
        header.append("\r\n");
    }

    const size_t start_html = header.size();
    const size_t end_html = start_html + html.size() - html_tag_pos;
    const size_t start_fragment = start_html + start_frag_marker + 20 - html_tag_pos;
    const size_t end_fragment = start_html + end_frag_marker - html_tag_pos;
    if (end_html > 9999999999ULL) {
        return;
    }
    const size_t offsets[6] = {
        start_html, end_html, start_fragment, end_fragment, start_fragment, end_fragment
    };

    for (size_t i = 0; i < 6; ++i) {
        const size_t pos = header.find(kKeys[i]) + std::strlen(kKeys[i]);
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "%010zu", offsets[i]);
        std::memcpy(header.data() + pos, buf, 10);
    }
    header.append(view.substr(html_tag_pos));
    html.swap(header);
}

void StripOfficeGfxDataInPlace(std::vector<uint8_t>& html_bytes) {
    if (html_bytes.size() < 64) {
        return;
    }
    const std::string_view view(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size());
    if (FindIgnoreCase(view, "o:gfxdata") == std::string_view::npos &&
        FindIgnoreCase(view, "o:hrdata") == std::string_view::npos) {
        return;
    }

    std::string cleaned;
    cleaned.reserve(html_bytes.size() / 2);
    size_t last_pos = 0;
    size_t pos = 0;

    while (pos < view.size()) {
        const void* p_colon = std::memchr(view.data() + pos, ':', view.size() - pos);
        if (!p_colon) {
            break;
        }
        const size_t colon_idx = static_cast<size_t>(static_cast<const char*>(p_colon) - view.data());
        if (colon_idx == 0) {
            pos = 1;
            continue;
        }

        const char prefix_char = view[colon_idx - 1];
        if (prefix_char != 'o' && prefix_char != 'O') {
            pos = colon_idx + 1;
            continue;
        }

        const size_t attr_start = colon_idx - 1;
        const std::string_view rem = view.substr(attr_start);
        size_t name_len = 0;
        if (StartsWithIgnoreCase(rem, "o:gfxdata")) {
            name_len = 9;
        } else if (StartsWithIgnoreCase(rem, "o:hrdata")) {
            name_len = 8;
        } else {
            pos = colon_idx + 1;
            continue;
        }

        size_t eq_pos = attr_start + name_len;
        while (eq_pos < view.size() &&
               (view[eq_pos] == ' ' || view[eq_pos] == '\t' || view[eq_pos] == '\r' || view[eq_pos] == '\n')) {
            ++eq_pos;
        }
        if (eq_pos >= view.size() || view[eq_pos] != '=') {
            pos = colon_idx + 1;
            continue;
        }

        size_t val_start = eq_pos + 1;
        while (val_start < view.size() &&
               (view[val_start] == ' ' || view[val_start] == '\t' || view[val_start] == '\r' || view[val_start] == '\n')) {
            ++val_start;
        }
        if (val_start < view.size() && (view[val_start] == '"' || view[val_start] == '\'')) {
            const char q = view[val_start];
            const size_t val_end = view.find(q, val_start + 1);
            if (val_end != std::string_view::npos) {
                size_t cut_start = attr_start;
                if (cut_start > last_pos && (view[cut_start - 1] == ' ' || view[cut_start - 1] == '\t')) {
                    --cut_start;
                }
                cleaned.append(view.data() + last_pos, cut_start - last_pos);
                last_pos = val_end + 1;
                pos = last_pos;
                continue;
            }
        }
        pos = colon_idx + 1;
    }

    if (last_pos > 0) {
        cleaned.append(view.data() + last_pos, view.size() - last_pos);
        PatchCfHtmlOffsets(cleaned);
        html_bytes.assign(cleaned.begin(), cleaned.end());
    }
}

bool TryDecodeDataImageUri(std::string_view uri_view, std::vector<uint8_t>& out_bytes, size_t max_bytes) {
    out_bytes.clear();
    if (!StartsWithIgnoreCase(uri_view, "data:image/")) {
        return false;
    }
    const size_t comma_pos = uri_view.find(',');
    if (comma_pos == std::string_view::npos || comma_pos > 128) {
        return false;
    }
    const std::string_view header = uri_view.substr(0, comma_pos);
    if (FindIgnoreCase(header, ";base64") == std::string_view::npos) {
        return false;
    }

    const std::string_view b64 = uri_view.substr(comma_pos + 1);
    const size_t max_b64_len = (max_bytes <= (SIZE_MAX / 4))
        ? ((max_bytes * 4) / 3 + 1024)
        : (24ULL * 1024ULL * 1024ULL);
    if (b64.empty() || b64.size() > max_b64_len) {
        return false;
    }

    auto b64_val = [](unsigned char c) noexcept -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };

    try {
        out_bytes.reserve((b64.size() / 4) * 3);
        uint32_t buf = 0;
        int bits = 0;
        for (char ch : b64) {
            if (ch == '=') break;
            const int v = b64_val(static_cast<unsigned char>(ch));
            if (v < 0) continue;
            buf = (buf << 6) | static_cast<uint32_t>(v);
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out_bytes.push_back(static_cast<uint8_t>((buf >> bits) & 0xFFU));
                if (out_bytes.size() > max_bytes) {
                    out_bytes.clear();
                    return false;
                }
            }
        }
    } catch (...) {
        out_bytes.clear();
        return false;
    }
    return !out_bytes.empty();
}

} // namespace

bool IsSafeLocalFixedDriveFile(std::wstring_view path) noexcept {
    // Strictly allow only standard drive-letter paths (e.g. "C:\...") on fixed/RAM disks.
    // Blocks UNC ("\\server\share"), device paths ("\\.\"), WebDAV, and network/removable drives.
    if (path.size() < 3) {
        return false;
    }
    const wchar_t drive = path[0];
    const bool is_alpha = (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
    if (!is_alpha || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
        return false;
    }
    if (path.size() >= 4 && (path[3] == L'\\' || path[3] == L'/')) {
        return false;
    }
    const wchar_t root_dir[4] = {drive, L':', L'\\', L'\0'};
    const UINT drive_type = ::GetDriveTypeW(root_dir);
    return (drive_type == DRIVE_FIXED || drive_type == DRIVE_RAMDISK);
}

namespace {

[[nodiscard]] constexpr bool IsInvisibleOrSpaceCodepoint(uint32_t cp) noexcept {
    return cp <= 0x20U || cp == 0x7FU || cp == 0x85U || cp == 0xA0U || cp == 0x1680U ||
           (cp >= 0x2000U && cp <= 0x200FU) ||
           cp == 0x2028U || cp == 0x2029U || cp == 0x202FU ||
           cp == 0x205FU || cp == 0x3000U || cp == 0xFEFFU;
}

} // namespace

bool IsAllWhitespace(std::wstring_view str) noexcept {
    if (str.empty()) {
        return true;
    }
    for (wchar_t ch : str) {
        if (!IsInvisibleOrSpaceCodepoint(static_cast<uint32_t>(ch)) &&
            !std::iswspace(static_cast<wint_t>(ch))) {
            return false;
        }
    }
    return true;
}

namespace {

[[nodiscard]] bool HasVisibleHtmlTextBefore(std::string_view html, size_t limit_pos) noexcept {
    size_t begin = FindIgnoreCase(html, "<!--StartFragment-->");
    if (begin != std::string_view::npos) {
        begin += 20;
    } else {
        const size_t body_pos = FindIgnoreCase(html, "<body");
        if (body_pos != std::string_view::npos) {
            const size_t body_close = html.find('>', body_pos + 5);
            begin = (body_close == std::string_view::npos) ? html.size() : (body_close + 1);
        } else {
            const size_t first_tag = html.find('<');
            begin = (first_tag == std::string_view::npos) ? html.size() : first_tag;
        }
    }

    const size_t frag_end = FindIgnoreCase(html, "<!--EndFragment-->", begin);
    const size_t end = (std::min)(limit_pos, (frag_end == std::string_view::npos) ? html.size() : frag_end);
    if (begin >= end) {
        return false;
    }

    for (size_t pos = begin; pos < end;) {
        if (html[pos] == '<') {
            if (pos + 4 <= html.size() && html.substr(pos, 4) == "<!--") {
                const size_t close = html.find("-->", pos + 4);
                if (close == std::string_view::npos || close + 3 >= end) {
                    break;
                }
                pos = close + 3;
                continue;
            }
            const size_t close = html.find('>', pos + 1);
            if (close == std::string_view::npos || close >= html.size()) {
                break;
            }
            const std::string_view tag = html.substr(pos + 1, close - pos - 1);
            size_t tname_len = 0;
            while (tname_len < tag.size() &&
                   tag[tname_len] != ' ' && tag[tname_len] != '\t' &&
                   tag[tname_len] != '\r' && tag[tname_len] != '\n' && tag[tname_len] != '/') {
                ++tname_len;
            }
            const std::string_view tname = tag.substr(0, tname_len);
            const auto is_skipped_block = [&](std::string_view blk, const char* close_tok) -> bool {
                if (tname.size() != blk.size() || !StartsWithIgnoreCase(tname, blk)) {
                    return false;
                }
                if (!tag.empty() && tag.back() == '/') {
                    pos = close + 1;
                    return true;
                }
                const size_t closing_tag = FindIgnoreCase(html, close_tok, close + 1);
                const size_t closing_end = (closing_tag == std::string_view::npos)
                    ? std::string_view::npos
                    : html.find('>', closing_tag);
                pos = (closing_end == std::string_view::npos) ? end : (closing_end + 1);
                return true;
            };
            if (is_skipped_block("style", "</style") ||
                is_skipped_block("script", "</script") ||
                is_skipped_block("head", "</head") ||
                is_skipped_block("title", "</title") ||
                is_skipped_block("xml", "</xml")) {
                continue;
            }
            pos = close + 1;
            continue;
        }

        if (html[pos] == '&') {
            const size_t entity_len = (std::min<size_t>)(16, end - pos);
            const size_t rel_semi = html.substr(pos, entity_len).find(';');
            if (rel_semi != std::string_view::npos && rel_semi <= 16) {
                const size_t semi = pos + rel_semi;
                const std::string_view entity = html.substr(pos + 1, semi - pos - 1);
                uint32_t cp = 0;
                bool decoded = true;
                if (StartsWithIgnoreCase(entity, "nbsp") && entity.size() == 4) cp = 0xA0U;
                else if (entity == "amp") cp = '&';
                else if (entity == "lt") cp = '<';
                else if (entity == "gt") cp = '>';
                else if (entity == "quot") cp = '"';
                else if (entity == "apos") cp = '\'';
                else if (entity.starts_with("#")) {
                    size_t i = 1;
                    uint32_t radix = 10;
                    if (i < entity.size() && (entity[i] == 'x' || entity[i] == 'X')) {
                        radix = 16;
                        ++i;
                    }
                    if (i >= entity.size()) decoded = false;
                    for (; i < entity.size(); ++i) {
                        const int digit = HexVal(entity[i]);
                        if (digit < 0 || static_cast<uint32_t>(digit) >= radix ||
                            cp > (0x10FFFFU - static_cast<uint32_t>(digit)) / radix) {
                            decoded = false;
                            break;
                        }
                        cp = cp * radix + static_cast<uint32_t>(digit);
                    }
                } else {
                    decoded = false;
                }

                if (decoded) {
                    if (!IsInvisibleOrSpaceCodepoint(cp)) {
                        return true;
                    }
                    pos = semi + 1;
                    continue;
                }
            }
            return true;
        }

        const auto b0 = static_cast<unsigned char>(html[pos]);
        if (b0 <= 0x20U || b0 == 0x7FU) {
            ++pos;
            continue;
        }
        if (b0 == 0xC2U && pos + 1 < end && static_cast<unsigned char>(html[pos + 1]) == 0xA0U) {
            pos += 2; // U+00A0 NBSP
            continue;
        }
        if (b0 == 0xE2U && pos + 2 < end && static_cast<unsigned char>(html[pos + 1]) == 0x80U) {
            const auto b2 = static_cast<unsigned char>(html[pos + 2]);
            if ((b2 >= 0x80U && b2 <= 0x8FU) || b2 == 0xA8U || b2 == 0xA9U || b2 == 0xAFU) {
                pos += 3; // U+2000..U+200F, U+2028, U+2029, U+202F
                continue;
            }
        }
        if (b0 == 0xE3U && pos + 2 < end &&
            static_cast<unsigned char>(html[pos + 1]) == 0x80U &&
            static_cast<unsigned char>(html[pos + 2]) == 0x80U) {
            pos += 3; // U+3000 Ideographic Space
            continue;
        }
        if (b0 == 0xEFU && pos + 2 < end &&
            static_cast<unsigned char>(html[pos + 1]) == 0xBBU &&
            static_cast<unsigned char>(html[pos + 2]) == 0xBFU) {
            pos += 3; // U+FEFF BOM / ZWNBSP
            continue;
        }
        return true;
    }

    return false;
}

[[nodiscard]] bool HasVisibleRtfTextBefore(std::string_view rtf, size_t limit_pos) noexcept {
    const size_t end = (std::min)(limit_pos, rtf.size());
    int depth = 0;
    int skip_depth = -1;
    int uc_skip = 1;

    auto equals_word = [](std::string_view a, std::string_view b) noexcept {
        return a.size() == b.size() && StartsWithIgnoreCase(a, b);
    };

    for (size_t i = 0; i < end;) {
        const char ch = rtf[i];
        if (ch == '{') {
            ++depth;
            ++i;
            if (skip_depth < 0) {
                size_t p = i;
                while (p < end && (rtf[p] == ' ' || rtf[p] == '\r' || rtf[p] == '\n' || rtf[p] == '\t')) {
                    ++p;
                }
                if (p < end && rtf[p] == '\\') {
                    if (p + 1 < end && rtf[p + 1] == '*') {
                        p += 2;
                        while (p < end && (rtf[p] == ' ' || rtf[p] == '\r' || rtf[p] == '\n' || rtf[p] == '\t')) {
                            ++p;
                        }
                        std::string_view dest;
                        if (p < end && rtf[p] == '\\') {
                            ++p;
                            const size_t wstart = p;
                            while (p < end && ((rtf[p] >= 'a' && rtf[p] <= 'z') || (rtf[p] >= 'A' && rtf[p] <= 'Z'))) {
                                ++p;
                            }
                            dest = rtf.substr(wstart, p - wstart);
                        }
                        if (!equals_word(dest, "shppict")) {
                            skip_depth = depth;
                        }
                    } else {
                        ++p;
                        const size_t wstart = p;
                        while (p < end && ((rtf[p] >= 'a' && rtf[p] <= 'z') || (rtf[p] >= 'A' && rtf[p] <= 'Z'))) {
                            ++p;
                        }
                        const std::string_view word = rtf.substr(wstart, p - wstart);
                        if (equals_word(word, "fonttbl") || equals_word(word, "colortbl") ||
                            equals_word(word, "stylesheet") || equals_word(word, "info") ||
                            equals_word(word, "header") || equals_word(word, "footer") ||
                            equals_word(word, "headerl") || equals_word(word, "headerr") ||
                            equals_word(word, "headerf") || equals_word(word, "footerl") ||
                            equals_word(word, "footerr") || equals_word(word, "footerf") ||
                            equals_word(word, "nonshppict") || equals_word(word, "object") ||
                            equals_word(word, "listtable") || equals_word(word, "listoverridetable") ||
                            equals_word(word, "rsidtbl") || equals_word(word, "mmathPr") ||
                            equals_word(word, "latentstyles") || equals_word(word, "datastore") ||
                            equals_word(word, "themedata") || equals_word(word, "colorschememapping")) {
                            skip_depth = depth;
                        }
                    }
                }
            }
            continue;
        }
        if (ch == '}') {
            if (skip_depth == depth) {
                skip_depth = -1;
            }
            if (depth > 0) {
                --depth;
            }
            ++i;
            continue;
        }
        if (skip_depth >= 0) {
            ++i;
            continue;
        }
        if (ch == '\\') {
            ++i;
            if (i >= end) {
                break;
            }
            const char esc = rtf[i];
            if (esc == '\\' || esc == '{' || esc == '}' || esc == '_') {
                return true;
            }
            if (esc == '~' || esc == '-' || esc == '\r' || esc == '\n') {
                ++i;
                continue;
            }
            if (esc == '\'') {
                if (i + 2 < end) {
                    const int h1 = HexVal(rtf[i + 1]);
                    const int h2 = HexVal(rtf[i + 2]);
                    i += 3;
                    if (h1 >= 0 && h2 >= 0) {
                        const uint32_t byte_val = static_cast<uint32_t>((h1 << 4) | h2);
                        if (byte_val > 0x20U && byte_val != 0xA0U) {
                            return true;
                        }
                    }
                } else {
                    i = end;
                }
                continue;
            }
            if (!((esc >= 'a' && esc <= 'z') || (esc >= 'A' && esc <= 'Z'))) {
                ++i;
                continue;
            }
            const size_t wstart = i;
            while (i < end && ((rtf[i] >= 'a' && rtf[i] <= 'z') || (rtf[i] >= 'A' && rtf[i] <= 'Z'))) {
                ++i;
            }
            const std::string_view word = rtf.substr(wstart, i - wstart);
            bool neg = false;
            bool has_param = false;
            int32_t param = 0;
            if (i < end && rtf[i] == '-') {
                neg = true;
                ++i;
            }
            while (i < end && rtf[i] >= '0' && rtf[i] <= '9') {
                has_param = true;
                if (param <= 1000000) {
                    param = param * 10 + (rtf[i] - '0');
                }
                ++i;
            }
            if (neg) {
                param = -param;
            }
            if (i < end && rtf[i] == ' ') {
                ++i;
            }

            if (equals_word(word, "uc") && has_param) {
                uc_skip = std::clamp<int>(param, 0, 16);
            } else if (equals_word(word, "u") && has_param) {
                const uint32_t cp = static_cast<uint16_t>(static_cast<int16_t>(param));
                if (!IsInvisibleOrSpaceCodepoint(cp)) {
                    return true;
                }
                for (int s = 0; s < uc_skip && i < end; ++s) {
                    if (rtf[i] == '\\' && i + 3 < end && rtf[i + 1] == '\'') {
                        i += 4;
                    } else if (rtf[i] == '{' || rtf[i] == '}') {
                        break;
                    } else {
                        ++i;
                    }
                }
            }
            continue;
        }

        const auto raw = static_cast<unsigned char>(ch);
        if (raw <= 0x20U || raw == 0x7FU) {
            ++i;
            continue;
        }
        return true;
    }

    return false;
}

} // namespace

size_t FindIgnoreCase(std::string_view haystack, std::string_view needle, size_t start_pos) noexcept {
    if (needle.empty() || start_pos >= haystack.size() || haystack.size() - start_pos < needle.size()) {
        return std::string_view::npos;
    }

    const char first_char = needle[0];
    const char first_lower = (first_char >= 'A' && first_char <= 'Z')
        ? static_cast<char>(first_char + ('a' - 'A'))
        : first_char;
    const char first_upper = (first_char >= 'a' && first_char <= 'z')
        ? static_cast<char>(first_char - ('a' - 'A'))
        : first_char;

    const char* const base = haystack.data();
    const size_t limit = haystack.size() - needle.size();
    size_t pos = start_pos;

    if (first_lower == first_upper) {
        while (pos <= limit) {
            const void* p = std::memchr(base + pos, static_cast<unsigned char>(first_lower), limit - pos + 1);
            if (!p) {
                return std::string_view::npos;
            }
            const size_t idx = static_cast<size_t>(static_cast<const char*>(p) - base);
            if (StartsWithIgnoreCase(haystack.substr(idx, needle.size()), needle)) {
                return idx;
            }
            pos = idx + 1;
        }
    } else {
        const char* next_low = nullptr;
        const char* next_up = nullptr;
        bool low_exhausted = false;
        bool up_exhausted = false;
        while (pos <= limit) {
            const size_t rem = limit - pos + 1;
            if (!low_exhausted && (next_low == nullptr || next_low < base + pos)) {
                next_low = static_cast<const char*>(std::memchr(base + pos, static_cast<unsigned char>(first_lower), rem));
                if (!next_low) low_exhausted = true;
            }
            if (!up_exhausted && (next_up == nullptr || next_up < base + pos)) {
                next_up = static_cast<const char*>(std::memchr(base + pos, static_cast<unsigned char>(first_upper), rem));
                if (!next_up) up_exhausted = true;
            }

            const char* p_low = low_exhausted ? nullptr : next_low;
            const char* p_up = up_exhausted ? nullptr : next_up;
            if (!p_low && !p_up) {
                return std::string_view::npos;
            }

            const char* p_best = (p_low && p_up) ? ((p_low < p_up) ? p_low : p_up) : (p_low ? p_low : p_up);
            const size_t idx = static_cast<size_t>(p_best - base);
            if (StartsWithIgnoreCase(haystack.substr(idx, needle.size()), needle)) {
                return idx;
            }
            pos = idx + 1;
        }
    }
    return std::string_view::npos;
}

std::wstring Utf8OrAcpToWide(std::string_view str) {
    if (str.empty()) {
        return {};
    }
    int wlen = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, str.data(), static_cast<int>(str.size()), nullptr, 0);
    UINT code_page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (wlen <= 0) {
        code_page = CP_ACP;
        flags = 0;
        wlen = ::MultiByteToWideChar(
            code_page, flags, str.data(), static_cast<int>(str.size()), nullptr, 0);
    }
    if (wlen <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(wlen), L'\0');
    ::MultiByteToWideChar(code_page, flags, str.data(), static_cast<int>(str.size()), result.data(), wlen);
    return result;
}

bool IsWordAuxiliaryHtmlFile(std::wstring_view lower_file_name) noexcept {
    return lower_file_name == L"clip.htm" ||
           lower_file_name == L"clip.html" ||
           lower_file_name == L"clip_filelist.xml" ||
           lower_file_name == L"filelist.xml" ||
           lower_file_name == L"clip_themedata.thmx" ||
           lower_file_name == L"themedata.thmx" ||
           lower_file_name == L"clip_colorschememapping.xml" ||
           lower_file_name == L"colorschememapping.xml" ||
           lower_file_name == L"clip_editdata.mso" ||
           lower_file_name == L"editdata.mso" ||
           lower_file_name == L"clip_header.htm";
}

std::filesystem::path DetectHtmlBaseDir(
    std::string_view html,
    size_t* out_base_tag_start,
    size_t* out_base_tag_end) {
    if (out_base_tag_start) *out_base_tag_start = std::string_view::npos;
    if (out_base_tag_end)   *out_base_tag_end   = std::string_view::npos;

    const std::string_view head_scan_view = html.substr(0, (std::min<size_t>)(html.size(), 65536ULL));
    const size_t base_tag_pos = FindIgnoreCase(head_scan_view, "<base");
    if (base_tag_pos != std::string_view::npos) {
        const size_t base_tag_end = head_scan_view.find('>', base_tag_pos);
        if (base_tag_end != std::string_view::npos && base_tag_end - base_tag_pos < 1024) {
            if (out_base_tag_start) *out_base_tag_start = base_tag_pos;
            if (out_base_tag_end)   *out_base_tag_end   = base_tag_end + 1;

            const std::string_view base_tag_view = head_scan_view.substr(base_tag_pos, base_tag_end - base_tag_pos + 1);
            size_t u_start = 0, u_end = 0, next_pos = 0;
            char q = '\0';
            if (FindNextHtmlUriAttribute(base_tag_view, 0, u_start, u_end, q, next_pos)) {
                const std::wstring resolved_base = ResolveHtmlLocalFilePath(base_tag_view.substr(u_start, u_end - u_start), {});
                if (!resolved_base.empty() && IsSafeLocalFixedDriveFile(resolved_base)) {
                    const DWORD attr = ::GetFileAttributesW(resolved_base.c_str());
                    const std::filesystem::path bp(resolved_base);
                    const std::filesystem::path candidate =
                        (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                            ? bp.lexically_normal()
                            : bp.parent_path().lexically_normal();
                    const DWORD dir_attr = ::GetFileAttributesW(candidate.c_str());
                    if (dir_attr != INVALID_FILE_ATTRIBUTES && (dir_attr & FILE_ATTRIBUTE_DIRECTORY)) {
                        return candidate;
                    }
                }
            }
        }
    }

    const size_t file_list_pos = FindIgnoreCase(head_scan_view, "File-List");
    if (file_list_pos != std::string_view::npos) {
        const size_t link_start = head_scan_view.rfind('<', file_list_pos);
        const size_t link_end = head_scan_view.find('>', file_list_pos);
        if (link_start != std::string_view::npos && link_end != std::string_view::npos && link_end > link_start) {
            const std::string_view link_tag = head_scan_view.substr(link_start, link_end - link_start + 1);
            size_t u_start = 0, u_end = 0, next_pos = 0;
            char q = '\0';
            if (FindNextHtmlUriAttribute(link_tag, 0, u_start, u_end, q, next_pos)) {
                const std::wstring resolved_list = ResolveHtmlLocalFilePath(link_tag.substr(u_start, u_end - u_start), {});
                if (!resolved_list.empty() && IsSafeLocalFixedDriveFile(resolved_list)) {
                    const std::filesystem::path dir = std::filesystem::path(resolved_list).parent_path().lexically_normal();
                    const DWORD dir_attr = ::GetFileAttributesW(dir.c_str());
                    if (dir_attr != INVALID_FILE_ATTRIBUTES && (dir_attr & FILE_ATTRIBUTE_DIRECTORY)) {
                        return dir;
                    }
                }
            }
        }
    }

    const std::string_view header_view = html.substr(0, (std::min<size_t>)(html.size(), 4096ULL));
    const size_t src_url_pos = FindIgnoreCase(header_view, "SourceURL:");
    std::string_view raw_source_url;
    bool is_web_source_url = false;
    if (src_url_pos != std::string_view::npos) {
        size_t val_start = src_url_pos + 10;
        while (val_start < header_view.size() && (header_view[val_start] == ' ' || header_view[val_start] == '\t')) {
            ++val_start;
        }
        const size_t line_end = header_view.find_first_of("\r\n", val_start);
        raw_source_url = header_view.substr(
            val_start,
            (line_end == std::string_view::npos) ? (header_view.size() - val_start) : (line_end - val_start));
        is_web_source_url = StartsWithIgnoreCase(raw_source_url, "http://") ||
                            StartsWithIgnoreCase(raw_source_url, "https://");
    }

    if (!is_web_source_url ||
        FindIgnoreCase(head_scan_view, "msohtmlclip") != std::string_view::npos ||
        FindIgnoreCase(head_scan_view, "Word.Document") != std::string_view::npos) {
        wchar_t temp_path[MAX_PATH + 1]{};
        const DWORD temp_len = ::GetTempPathW(MAX_PATH, temp_path);
        if (temp_len > 0 && temp_len <= MAX_PATH) {
            const std::filesystem::path temp_root(temp_path);
            static constexpr const wchar_t* kCandidates[] = {
                L"msohtmlclip1\\01",
                L"msohtmlclip\\01",
                L"msohtmlclip1",
                L"msohtmlclip"
            };
            for (const wchar_t* sub : kCandidates) {
                const std::filesystem::path candidate = (temp_root / sub).lexically_normal();
                if (IsSafeLocalFixedDriveFile(candidate.wstring())) {
                    const DWORD attr = ::GetFileAttributesW(candidate.c_str());
                    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                        return candidate;
                    }
                }
            }
        }
    }

    if (!raw_source_url.empty() && !is_web_source_url) {
        const std::wstring resolved = ResolveHtmlLocalFilePath(raw_source_url, {});
        if (!resolved.empty() && IsSafeLocalFixedDriveFile(resolved)) {
            const DWORD attr = ::GetFileAttributesW(resolved.c_str());
            const std::filesystem::path p(resolved);
            const std::filesystem::path dir =
                (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? p : p.parent_path();
            if (!dir.empty() && IsSafeLocalFixedDriveFile(dir.wstring())) {
                const DWORD dir_attr = ::GetFileAttributesW(dir.c_str());
                if (dir_attr != INVALID_FILE_ATTRIBUTES && (dir_attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    return dir.lexically_normal();
                }
            }
        }
    }

    return {};
}

void NormalizeWordHtmlForClipboardRestore(std::vector<uint8_t>& html_bytes) {
    StripOfficeGfxDataInPlace(html_bytes);
    if (html_bytes.size() < 64) {
        return;
    }

    std::string html(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size());

    {
        const size_t prog_id_pos = FindIgnoreCase(
            std::string_view(html).substr(0, (std::min<size_t>)(html.size(), 8192)),
            "Word.Document");
        if (prog_id_pos != std::string_view::npos) {
            html.replace(prog_id_pos, 13, "HTML.Document");
        }
    }

    const std::string_view view(html);
    if (FindIgnoreCase(view, "v:imagedata") == std::string_view::npos &&
        FindIgnoreCase(view, "!vml]") == std::string_view::npos) {
        PatchCfHtmlOffsets(html);
        html_bytes.assign(html.begin(), html.end());
        return;
    }

    std::string out;
    out.reserve(html.size());

    size_t last_pos = 0;
    size_t pos = 0;
    while (pos < view.size()) {
        const void* p_lt = std::memchr(view.data() + pos, '<', view.size() - pos);
        if (!p_lt) {
            break;
        }
        pos = static_cast<size_t>(static_cast<const char*>(p_lt) - view.data());
        const std::string_view rem = view.substr(pos);

        if (StartsWithIgnoreCase(rem, "<!--[if gte vml 1]>")) {
            const size_t end_vml = FindIgnoreCase(view, "<![endif]-->", pos + 19);
            if (end_vml != std::string_view::npos) {
                const size_t block_end = end_vml + 12;
                const std::string_view vml_block = view.substr(pos, block_end - pos);

                std::vector<std::string_view> vml_uris;
                {
                    size_t img_data_pos = 0;
                    while ((img_data_pos = FindIgnoreCase(vml_block, "<v:imagedata", img_data_pos)) != std::string_view::npos) {
                        const size_t tag_end = vml_block.find('>', img_data_pos);
                        if (tag_end == std::string_view::npos) break;
                        const std::string_view tag_view = vml_block.substr(img_data_pos, tag_end - img_data_pos + 1);
                        size_t u_start = 0, u_end = 0, next_p = 0;
                        char q = '\0';
                        if (FindNextHtmlUriAttribute(tag_view, 0, u_start, u_end, q, next_p)) {
                            const std::string_view candidate = tag_view.substr(u_start, u_end - u_start);
                            if (!candidate.empty() && !StartsWithIgnoreCase(candidate, "data:")) {
                                vml_uris.push_back(candidate);
                            }
                        }
                        img_data_pos = tag_end + 1;
                    }
                }

                size_t after_vml = block_end;
                while (after_vml < view.size() &&
                       (view[after_vml] == ' ' || view[after_vml] == '\t' ||
                        view[after_vml] == '\r' || view[after_vml] == '\n')) {
                    ++after_vml;
                }
                const std::string_view next_rem = view.substr(after_vml);
                size_t non_vml_open_len = 0;
                if (StartsWithIgnoreCase(next_rem, "<![if !vml]>")) {
                    non_vml_open_len = 12;
                } else if (StartsWithIgnoreCase(next_rem, "<!--[if !vml]-->")) {
                    non_vml_open_len = 16;
                }

                out.append(view.data() + last_pos, pos - last_pos);

                if (non_vml_open_len == 0) {
                    for (const std::string_view uri : vml_uris) {
                        out.append("<img src=\"");
                        out.append(uri);
                        out.append("\">");
                    }
                    pos = block_end;
                    last_pos = pos;
                    continue;
                }

                if (!vml_uris.empty()) {
                    const size_t body_start = after_vml + non_vml_open_len;
                    size_t close_pos = std::string_view::npos;
                    size_t close_len = 0;

                    auto pick_earliest_close = [&](std::string_view marker) {
                        const size_t found = FindIgnoreCase(view, marker, body_start);
                        if (found != std::string_view::npos &&
                            (close_pos == std::string_view::npos || found < close_pos)) {
                            close_pos = found;
                            close_len = marker.size();
                        }
                    };
                    pick_earliest_close("<![endif]>");
                    pick_earliest_close("<![endif]-->");
                    pick_earliest_close("<!--[endif]-->");

                    if (close_pos != std::string_view::npos) {
                        const std::string_view non_vml_body = view.substr(body_start, close_pos - body_start);
                        size_t b_last = 0;
                        size_t b_pos = 0;
                        size_t uri_idx = 0;
                        while (uri_idx < vml_uris.size() &&
                               (b_pos = FindIgnoreCase(non_vml_body, "<img", b_pos)) != std::string_view::npos) {
                            const size_t after_name = b_pos + 4;
                            if (after_name < non_vml_body.size()) {
                                const char nc = non_vml_body[after_name];
                                if (nc != ' ' && nc != '\t' && nc != '\r' && nc != '\n' && nc != '/' && nc != '>') {
                                    b_pos = after_name;
                                    continue;
                                }
                            }
                            const size_t img_end = non_vml_body.find('>', after_name);
                            if (img_end == std::string_view::npos) {
                                break;
                            }
                            const std::string_view img_tag = non_vml_body.substr(b_pos, img_end - b_pos + 1);
                            size_t u_start = 0, u_end = 0, next_p = 0;
                            char q = '\0';
                            if (FindNextHtmlUriAttribute(img_tag, 0, u_start, u_end, q, next_p)) {
                                out.append(non_vml_body.data() + b_last, (b_pos + u_start) - b_last);
                                if (q == '\0') {
                                    out.push_back('"');
                                    out.append(vml_uris[uri_idx]);
                                    out.push_back('"');
                                } else {
                                    out.append(vml_uris[uri_idx]);
                                }
                                ++uri_idx;
                                b_last = b_pos + u_end;
                            }
                            b_pos = img_end + 1;
                        }
                        out.append(non_vml_body.data() + b_last, non_vml_body.size() - b_last);
                        pos = close_pos + close_len;
                        last_pos = pos;
                        continue;
                    }
                }

                pos = block_end;
                last_pos = pos;
                continue;
            }
        }

        if (StartsWithIgnoreCase(rem, "<![if !vml]>")) {
            out.append(view.data() + last_pos, pos - last_pos);
            pos += 12;
            last_pos = pos;
            continue;
        }
        if (StartsWithIgnoreCase(rem, "<!--[if !vml]-->")) {
            out.append(view.data() + last_pos, pos - last_pos);
            pos += 16;
            last_pos = pos;
            continue;
        }
        if (StartsWithIgnoreCase(rem, "<![endif]>")) {
            out.append(view.data() + last_pos, pos - last_pos);
            pos += 10;
            last_pos = pos;
            continue;
        }

        if (StartsWithIgnoreCase(rem, "<v:imagedata")) {
            const size_t tag_end = view.find('>', pos);
            if (tag_end != std::string_view::npos) {
                const std::string_view tag_view = view.substr(pos, tag_end - pos + 1);
                size_t u_start = 0, u_end = 0, next_p = 0;
                char q = '\0';
                if (FindNextHtmlUriAttribute(tag_view, 0, u_start, u_end, q, next_p)) {
                    out.append(view.data() + last_pos, pos - last_pos);
                    out.append("<img src=\"");
                    out.append(tag_view.substr(u_start, u_end - u_start));
                    out.append("\">");
                    pos = tag_end + 1;
                    last_pos = pos;
                    continue;
                }
            }
        }

        ++pos;
    }

    out.append(view.data() + last_pos, view.size() - last_pos);
    PatchCfHtmlOffsets(out);
    html_bytes.assign(out.begin(), out.end());
}

namespace {

bool IsOleLinkBookmarkIdent(std::string_view val) noexcept {
    if (!StartsWithIgnoreCase(val, "OLE_LINK") || val.size() <= 8) {
        return false;
    }
    for (size_t i = 8; i < val.size(); ++i) {
        if (val[i] < '0' || val[i] > '9') {
            return false;
        }
    }
    return true;
}

bool IsWordOleLinkAnchorOpenTag(std::string_view tag_inner) noexcept {
    // Matches <a name="OLE_LINK123"> / <a name='OLE_LINK123'> / <a name=OLE_LINK123>
    if (tag_inner.size() < 12 || (tag_inner[0] != 'a' && tag_inner[0] != 'A')) {
        return false;
    }
    size_t p = 1;
    if (tag_inner[p] != ' ' && tag_inner[p] != '\t' && tag_inner[p] != '\r' && tag_inner[p] != '\n') {
        return false;
    }
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (!StartsWithIgnoreCase(tag_inner.substr(p), "name")) {
        return false;
    }
    p += 4;
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (p >= tag_inner.size() || tag_inner[p] != '=') {
        return false;
    }
    ++p;
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (p >= tag_inner.size()) {
        return false;
    }
    char q = '\0';
    if (tag_inner[p] == '"' || tag_inner[p] == '\'') {
        q = tag_inner[p++];
    }
    const size_t val_start = p;
    while (p < tag_inner.size() && tag_inner[p] != q &&
           (q != '\0' || (tag_inner[p] != ' ' && tag_inner[p] != '\t' &&
                          tag_inner[p] != '\r' && tag_inner[p] != '\n' && tag_inner[p] != '/'))) {
        ++p;
    }
    const std::string_view val = tag_inner.substr(val_start, p - val_start);
    if (!IsOleLinkBookmarkIdent(val)) {
        return false;
    }
    if (q != '\0') {
        if (p >= tag_inner.size() || tag_inner[p] != q) {
            return false;
        }
        ++p;
    }
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    return p == tag_inner.size();
}

bool IsWordOleLinkBookmarkSpanOpenTag(std::string_view tag_inner) noexcept {
    // Matches <span style='mso-bookmark:OLE_LINK123'>
    if (!StartsWithIgnoreCase(tag_inner, "span") || tag_inner.size() < 28) {
        return false;
    }
    size_t p = 4;
    if (tag_inner[p] != ' ' && tag_inner[p] != '\t' && tag_inner[p] != '\r' && tag_inner[p] != '\n') {
        return false;
    }
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (!StartsWithIgnoreCase(tag_inner.substr(p), "style")) {
        return false;
    }
    p += 5;
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (p >= tag_inner.size() || tag_inner[p] != '=') {
        return false;
    }
    ++p;
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    if (p >= tag_inner.size() || (tag_inner[p] != '"' && tag_inner[p] != '\'')) {
        return false;
    }
    const char q = tag_inner[p++];
    const size_t close_q = tag_inner.find(q, p);
    if (close_q == std::string_view::npos) {
        return false;
    }
    size_t s = p;
    while (s < close_q && (tag_inner[s] == ' ' || tag_inner[s] == '\t' || tag_inner[s] == '\r' || tag_inner[s] == '\n')) {
        ++s;
    }
    if (!StartsWithIgnoreCase(tag_inner.substr(s, close_q - s), "mso-bookmark")) {
        return false;
    }
    s += 12;
    while (s < close_q && (tag_inner[s] == ' ' || tag_inner[s] == '\t' || tag_inner[s] == '\r' || tag_inner[s] == '\n')) {
        ++s;
    }
    if (s >= close_q || tag_inner[s] != ':') {
        return false;
    }
    ++s;
    while (s < close_q && (tag_inner[s] == ' ' || tag_inner[s] == '\t' || tag_inner[s] == '\r' || tag_inner[s] == '\n')) {
        ++s;
    }
    const size_t ident_start = s;
    while (s < close_q && tag_inner[s] != ';' &&
           tag_inner[s] != ' ' && tag_inner[s] != '\t' && tag_inner[s] != '\r' && tag_inner[s] != '\n') {
        ++s;
    }
    if (!IsOleLinkBookmarkIdent(tag_inner.substr(ident_start, s - ident_start))) {
        return false;
    }
    while (s < close_q && (tag_inner[s] == ' ' || tag_inner[s] == '\t' || tag_inner[s] == '\r' || tag_inner[s] == '\n' || tag_inner[s] == ';')) {
        ++s;
    }
    if (s != close_q) {
        return false;
    }
    p = close_q + 1;
    while (p < tag_inner.size() &&
           (tag_inner[p] == ' ' || tag_inner[p] == '\t' || tag_inner[p] == '\r' || tag_inner[p] == '\n')) {
        ++p;
    }
    return p == tag_inner.size();
}

bool IsMatchingCloseTag(std::string_view tag_inner, std::string_view elem_name) noexcept {
    if (tag_inner.size() < 1 + elem_name.size() || tag_inner[0] != '/') {
        return false;
    }
    if (!StartsWithIgnoreCase(tag_inner.substr(1), elem_name)) {
        return false;
    }
    for (size_t i = 1 + elem_name.size(); i < tag_inner.size(); ++i) {
        const char c = tag_inner[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return false;
        }
    }
    return true;
}

bool IsOpenElementName(std::string_view tag_inner, std::string_view elem_name) noexcept {
    if (!StartsWithIgnoreCase(tag_inner, elem_name)) {
        return false;
    }
    if (tag_inner.size() == elem_name.size()) {
        return true;
    }
    const char next = tag_inner[elem_name.size()];
    return (next == ' ' || next == '\t' || next == '\r' || next == '\n' || next == '/') &&
           tag_inner.back() != '/';
}

} // namespace

uint64_t ComputeCanonicalHtmlFragmentHash(std::string_view html, uint64_t seed) noexcept {
    const size_t start_frag = FindIgnoreCase(html, "<!--StartFragment-->");
    const size_t end_frag = FindIgnoreCase(html, "<!--EndFragment-->");
    std::string_view body = html;
    if (start_frag != std::string_view::npos && end_frag != std::string_view::npos && end_frag > start_frag + 20) {
        body = html.substr(start_frag + 20, end_frag - (start_frag + 20));
    }

    uint64_t h = seed;
    auto mix_byte = [&h](unsigned char b) noexcept {
        h ^= static_cast<uint64_t>(b);
        h *= kFnv1aPrime64;
    };

    bool in_tag = false;
    char tag_quote = '\0';
    bool pending_tag_space = false;
    uint64_t a_skip_mask = 0;
    uint32_t a_depth = 0;
    uint64_t span_skip_mask = 0;
    uint32_t span_depth = 0;

    auto feed_slice = [&](size_t slice_begin, size_t slice_end) noexcept {
        for (size_t i = slice_begin; i < slice_end; ++i) {
            const char c = body[i];
            if (!in_tag) {
                if (c == '<' && (i + 3 >= body.size() || body.substr(i, 4) != "<!--")) {
                    const size_t close_gt = body.find('>', i + 1);
                    if (close_gt != std::string_view::npos && close_gt < slice_end && close_gt - i <= 512) {
                        const std::string_view inner = body.substr(i + 1, close_gt - i - 1);
                        if (IsOpenElementName(inner, "a")) {
                            const bool skip = IsWordOleLinkAnchorOpenTag(inner);
                            if (a_depth < 64) {
                                if (skip) a_skip_mask |= (1ULL << a_depth);
                                else      a_skip_mask &= ~(1ULL << a_depth);
                            }
                            ++a_depth;
                            if (skip) {
                                i = close_gt;
                                continue;
                            }
                        } else if (IsMatchingCloseTag(inner, "a")) {
                            bool skip = false;
                            if (a_depth > 0) {
                                --a_depth;
                                if (a_depth < 64 && ((a_skip_mask >> a_depth) & 1ULL) != 0) {
                                    skip = true;
                                    a_skip_mask &= ~(1ULL << a_depth);
                                }
                            }
                            if (skip) {
                                i = close_gt;
                                continue;
                            }
                        } else if (IsOpenElementName(inner, "span")) {
                            const bool skip = IsWordOleLinkBookmarkSpanOpenTag(inner);
                            if (span_depth < 64) {
                                if (skip) span_skip_mask |= (1ULL << span_depth);
                                else      span_skip_mask &= ~(1ULL << span_depth);
                            }
                            ++span_depth;
                            if (skip) {
                                i = close_gt;
                                continue;
                            }
                        } else if (IsMatchingCloseTag(inner, "span")) {
                            bool skip = false;
                            if (span_depth > 0) {
                                --span_depth;
                                if (span_depth < 64 && ((span_skip_mask >> span_depth) & 1ULL) != 0) {
                                    skip = true;
                                    span_skip_mask &= ~(1ULL << span_depth);
                                }
                            }
                            if (skip) {
                                i = close_gt;
                                continue;
                            }
                        }
                    }
                    in_tag = true;
                    tag_quote = '\0';
                    pending_tag_space = false;
                    mix_byte('<');
                } else if (c != '\r' && c != '\n') {
                    mix_byte(static_cast<unsigned char>(c));
                }
            } else if (tag_quote != '\0') {
                if (c == tag_quote) {
                    tag_quote = '\0';
                    mix_byte(static_cast<unsigned char>(c));
                } else if (c != '\r' && c != '\n') {
                    mix_byte(static_cast<unsigned char>(c));
                }
            } else {
                if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                    pending_tag_space = true;
                } else if (c == '>') {
                    pending_tag_space = false;
                    in_tag = false;
                    mix_byte('>');
                } else {
                    if (pending_tag_space) {
                        mix_byte(' ');
                        pending_tag_space = false;
                    }
                    if (c == '"' || c == '\'') {
                        tag_quote = c;
                    }
                    mix_byte(static_cast<unsigned char>(c));
                }
            }
        }
    };

    size_t pos = 0;
    size_t uri_start = 0, uri_end = 0, next_search_pos = 0;
    char quote_char = '\0';
    HtmlUriScanCache cache;
    size_t resource_idx = 0;

    while (FindNextHtmlUriAttribute(body, pos, uri_start, uri_end, quote_char, next_search_pos, &cache)) {
        if (IsHtmlResourceUri(body, uri_start)) {
            feed_slice(pos, uri_start);
            if (in_tag && tag_quote == '\0' && pending_tag_space) {
                mix_byte(' ');
                pending_tag_space = false;
            }
            mix_byte('#');
            mix_byte(static_cast<unsigned char>(resource_idx & 0xFF));
            ++resource_idx;
            pos = uri_end;
        } else {
            feed_slice(pos, next_search_pos);
            pos = next_search_pos;
        }
    }

    feed_slice(pos, body.size());
    return h;
}

uint64_t ComputeCanonicalRtfHash(const std::vector<uint8_t>& rtf_bytes, uint64_t seed) noexcept {
    uint64_t h = seed;
    const char* data = reinterpret_cast<const char*>(rtf_bytes.data());
    const size_t size = rtf_bytes.size();
    const std::string_view rtf_view(data, size);

    for (size_t i = 0; i < size;) {
        if (data[i] == '{') {
            // Ignore Word auto-generated {\*\bkmkstart OLE_LINKn} and {\*\bkmkend OLE_LINKn} groups
            size_t p = i + 1;
            while (p < size && (data[p] == ' ' || data[p] == '\r' || data[p] == '\n')) ++p;
            const std::string_view rem = rtf_view.substr(p);
            size_t kw_len = 0;
            if (StartsWithIgnoreCase(rem, "\\*\\bkmkstart")) {
                kw_len = 12;
            } else if (StartsWithIgnoreCase(rem, "\\*\\bkmkend")) {
                kw_len = 10;
            }
            if (kw_len > 0) {
                const size_t close_brace = rtf_view.find('}', p + kw_len);
                if (close_brace != std::string_view::npos && close_brace - i <= 96) {
                    size_t name_pos = p + kw_len;
                    while (name_pos < close_brace &&
                           (data[name_pos] == ' ' || data[name_pos] == '\r' || data[name_pos] == '\n')) {
                        ++name_pos;
                    }
                    size_t name_end = close_brace;
                    while (name_end > name_pos &&
                           (data[name_end - 1] == ' ' || data[name_end - 1] == '\r' || data[name_end - 1] == '\n')) {
                        --name_end;
                    }
                    if (IsOleLinkBookmarkIdent(rtf_view.substr(name_pos, name_end - name_pos))) {
                        i = close_brace + 1;
                        continue;
                    }
                }
            }
        }
        if (data[i] == '\\') {
            const size_t cmd_start = i + 1;
            size_t cmd_end = cmd_start;
            while (cmd_end < size && ((data[cmd_end] >= 'a' && data[cmd_end] <= 'z') ||
                                      (data[cmd_end] >= 'A' && data[cmd_end] <= 'Z'))) {
                ++cmd_end;
            }
            const std::string_view cmd(data + cmd_start, cmd_end - cmd_start);
            size_t num_end = cmd_end;
            if (num_end < size && data[num_end] == '-') ++num_end;
            while (num_end < size && data[num_end] >= '0' && data[num_end] <= '9') {
                ++num_end;
            }
            if (FindIgnoreCase(cmd, "rsid") != std::string_view::npos ||
                StartsWithIgnoreCase(cmd, "shplid") ||
                StartsWithIgnoreCase(cmd, "blipuid")) {
                if (num_end < size && data[num_end] == ' ') ++num_end;
                i = num_end;
                continue;
            }
        }
        h ^= static_cast<uint64_t>(static_cast<unsigned char>(data[i]));
        h *= kFnv1aPrime64;
        ++i;
    }
    return h;
}

namespace {

[[nodiscard]] std::string_view ExtractHtmlTagName(std::string_view tag) noexcept {
    size_t i = 0;
    while (i < tag.size() &&
           (tag[i] == ' ' || tag[i] == '\t' || tag[i] == '\r' || tag[i] == '\n')) {
        ++i;
    }
    const size_t start = i;
    if (i < tag.size() && tag[i] == '/') {
        ++i;
    }
    while (i < tag.size()) {
        const unsigned char ch = static_cast<unsigned char>(tag[i]);
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == ':' || ch == '-' || ch == '_') {
            ++i;
        } else {
            break;
        }
    }
    return tag.substr(start, i - start);
}

[[nodiscard]] bool EqualsTagIgnoreCase(std::string_view name, std::string_view expected) noexcept {
    return name.size() == expected.size() && StartsWithIgnoreCase(name, expected);
}

[[nodiscard]] bool TryDecodeHtmlEntityUtf8(
    std::string_view html,
    size_t pos,
    size_t end,
    std::string& out,
    size_t& out_next_pos) {
    const size_t entity_len = (std::min<size_t>)(16, end - pos);
    const size_t rel_semi = html.substr(pos, entity_len).find(';');
    const size_t semi = (rel_semi == std::string_view::npos) ? std::string_view::npos : (pos + rel_semi);
    if (semi == std::string_view::npos || semi - pos > 16) {
        return false;
    }

    const std::string_view entity = html.substr(pos + 1, semi - pos - 1);
    uint32_t cp = 0;
    if (entity == "amp") cp = '&';
    else if (entity == "lt") cp = '<';
    else if (entity == "gt") cp = '>';
    else if (entity == "quot") cp = '"';
    else if (entity == "apos") cp = '\'';
    else if (entity == "nbsp" || entity == "ensp" || entity == "emsp" || entity == "thinsp") cp = 0xA0;
    else if (entity == "ndash") cp = 0x2013;
    else if (entity == "mdash") cp = 0x2014;
    else if (entity == "hellip") cp = 0x2026;
    else if (entity.starts_with("#")) {
        size_t i = 1;
        uint32_t radix = 10;
        if (i < entity.size() && (entity[i] == 'x' || entity[i] == 'X')) {
            radix = 16;
            ++i;
        }
        for (; i < entity.size(); ++i) {
            const int digit = HexVal(entity[i]);
            if (digit < 0 || static_cast<uint32_t>(digit) >= radix ||
                cp > (0x10FFFFU - static_cast<uint32_t>(digit)) / radix) {
                cp = 0;
                break;
            }
            cp = cp * radix + static_cast<uint32_t>(digit);
        }
    }

    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return false;
    }

    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else {
        if (cp >= 0x10000) out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        if (cp >= 0x800) {
            out.push_back(static_cast<char>((cp >= 0x10000 ? 0x80 : 0xE0) | ((cp >> 12) & 0x3F)));
        }
        out.push_back(static_cast<char>((cp >= 0x800 ? 0x80 : 0xC0) | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    out_next_pos = semi + 1;
    return true;
}

[[nodiscard]] bool IsIgnorablePreviewChar(wchar_t c) noexcept {
    return c == 0x007FU || c == 0x200BU || c == 0x200CU ||
           c == 0x200EU || c == 0x200FU || c == 0xFEFFU;
}

[[nodiscard]] bool IsCollapsiblePreviewWhitespace(wchar_t c) noexcept {
    return c <= 0x0020U || c == 0x0085U || c == 0x00A0U || c == 0x1680U ||
           (c >= 0x2000U && c <= 0x200AU) ||
           c == 0x2028U || c == 0x2029U || c == 0x202FU ||
           c == 0x205FU || c == 0x3000U;
}

[[nodiscard]] bool IsLowSurrogateWchar(wchar_t c) noexcept {
    return c >= 0xDC00U && c <= 0xDFFFU;
}

[[nodiscard]] std::wstring NormalizeTableCellUtf8(std::string_view utf8_raw, size_t max_chars) {
    if (utf8_raw.empty() || max_chars == 0) {
        return {};
    }
    const std::wstring wide = Utf8OrAcpToWide(utf8_raw);
    std::wstring out;
    out.reserve((std::min<size_t>)(wide.size(), max_chars + 2));

    bool pending_space = false;
    for (size_t i = 0; i < wide.size(); ++i) {
        const wchar_t ch = wide[i];
        if (IsIgnorablePreviewChar(ch)) {
            continue;
        }
        if (IsCollapsiblePreviewWhitespace(ch)) {
            if (!out.empty()) {
                pending_space = true;
            }
            continue;
        }
        if (os::IsHighSurrogateChar(ch)) {
            if (i + 1 >= wide.size() || !IsLowSurrogateWchar(wide[i + 1])) {
                continue;
            }
            const size_t needed = (pending_space ? 1U : 0U) + 2U;
            if (out.size() + needed > max_chars) {
                break;
            }
            if (pending_space) {
                out.push_back(L' ');
                pending_space = false;
            }
            out.push_back(ch);
            out.push_back(wide[++i]);
            continue;
        }
        if (IsLowSurrogateWchar(ch)) {
            continue;
        }
        const size_t needed = (pending_space ? 1U : 0U) + 1U;
        if (out.size() + needed > max_chars) {
            break;
        }
        if (pending_space) {
            out.push_back(L' ');
            pending_space = false;
        }
        out.push_back(ch);
    }
    return out;
}

void AppendCappedRowPiece(
    std::wstring& row,
    std::wstring_view piece,
    size_t max_chars,
    bool& was_truncated) {
    for (size_t i = 0; i < piece.size(); ++i) {
        const wchar_t ch = piece[i];
        if (os::IsHighSurrogateChar(ch)) {
            if (i + 1 >= piece.size() || !IsLowSurrogateWchar(piece[i + 1])) {
                continue;
            }
            if (row.size() + 2 > max_chars) {
                was_truncated = true;
                return;
            }
            row.push_back(ch);
            row.push_back(piece[++i]);
            continue;
        }
        if (IsLowSurrogateWchar(ch)) {
            continue;
        }
        if (row.size() + 1 > max_chars) {
            was_truncated = true;
            return;
        }
        row.push_back(ch);
    }
}

void FinalizeTruncatedRowEllipsis(std::wstring& row, size_t max_chars) {
    if (row.empty() || max_chars == 0) {
        return;
    }
    while (!row.empty() && row.back() == L' ') {
        row.pop_back();
    }
    if (row.size() >= max_chars) {
        if (row.size() >= 2 && IsLowSurrogateWchar(row.back()) &&
            os::IsHighSurrogateChar(row[row.size() - 2])) {
            row.resize(row.size() - 2);
        } else {
            row.pop_back();
        }
    }
    if (!row.empty() && row.back() != L'\x2026') {
        row.push_back(L'\x2026');
    }
}

} // namespace

std::wstring ExtractPlainTextFromCfHtml(const std::vector<uint8_t>& bytes) {
    const std::string_view html(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t begin = FindIgnoreCase(html, "<!--StartFragment-->");
    begin = (begin == std::string_view::npos) ? 0 : (begin + 20);
    size_t end = FindIgnoreCase(html, "<!--EndFragment-->", begin);
    if (end == std::string_view::npos) {
        end = html.size();
    }

    std::string text;
    for (size_t pos = begin; pos < end;) {
        if (html[pos] == '<') {
            if (html.substr(pos, 4) == "<!--") {
                const size_t close = html.find("-->", pos + 4);
                pos = (close == std::string_view::npos) ? end : (close + 3);
                continue;
            }
            const size_t close = html.find('>', pos + 1);
            if (close == std::string_view::npos || close >= end) {
                break;
            }
            const std::string_view tag = html.substr(pos + 1, close - pos - 1);
            const std::string_view tag_name = ExtractHtmlTagName(tag);
            if (EqualsTagIgnoreCase(tag_name, "style") || EqualsTagIgnoreCase(tag_name, "script")) {
                const char* key = EqualsTagIgnoreCase(tag_name, "style") ? "</style" : "</script";
                const size_t closing_tag = FindIgnoreCase(html, key, close + 1);
                const size_t closing_end = (closing_tag == std::string_view::npos)
                    ? std::string_view::npos
                    : html.find('>', closing_tag);
                pos = (closing_end == std::string_view::npos) ? end : (closing_end + 1);
                continue;
            }
            if (EqualsTagIgnoreCase(tag_name, "br") || EqualsTagIgnoreCase(tag_name, "/p") ||
                EqualsTagIgnoreCase(tag_name, "/div") || EqualsTagIgnoreCase(tag_name, "/tr")) {
                text.push_back('\n');
            } else if (EqualsTagIgnoreCase(tag_name, "/td") || EqualsTagIgnoreCase(tag_name, "/th")) {
                text.push_back('\t');
            }
            pos = close + 1;
            continue;
        }
        if (html[pos] == '&') {
            size_t next_pos = pos;
            if (TryDecodeHtmlEntityUtf8(html, pos, end, text, next_pos)) {
                pos = next_pos;
                continue;
            }
        }
        text.push_back(html[pos++]);
    }

    std::wstring wide = Utf8OrAcpToWide(text);
    if (!wide.empty() && os::IsHighSurrogateChar(wide.back())) {
        wide.pop_back();
    }
    return wide;
}

bool TryBuildTabularPreviewFromCfHtml(
    const std::vector<uint8_t>& bytes,
    std::wstring& out_preview,
    size_t max_rows,
    size_t max_chars_per_row) {
    out_preview.clear();
    if (bytes.empty() || max_rows < 2 || max_chars_per_row < 8) {
        return false;
    }

    const std::string_view html(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    size_t begin = FindIgnoreCase(html, "<!--StartFragment-->");
    begin = (begin == std::string_view::npos) ? 0 : (begin + 20);
    size_t end = FindIgnoreCase(html, "<!--EndFragment-->", begin);
    if (end == std::string_view::npos) {
        end = html.size();
    }
    if (begin >= end) {
        return false;
    }

    const std::string_view fragment = html.substr(begin, end - begin);
    if (FindIgnoreCase(fragment, "<table") == std::string_view::npos) {
        return false;
    }

    constexpr size_t kMaxLeadingProseChars = 42;
    constexpr size_t kMaxRawCellBytes = 512;
    constexpr size_t kMaxRawLeadingBytes = 384;

    std::vector<std::wstring> output_lines;
    output_lines.reserve(max_rows);
    size_t table_row_count = 0;

    int table_depth = 0;
    bool seen_any_table = false;
    bool in_row = false;
    bool in_cell = false;

    std::string leading_raw;
    size_t leading_prose_chars = 0;
    std::string current_cell_raw;
    std::wstring current_row_text;
    bool current_row_truncated = false;
    size_t current_row_cell_count = 0;

    auto flush_leading_block = [&]() -> bool {
        if (leading_raw.empty()) {
            return true;
        }
        std::wstring block = NormalizeTableCellUtf8(leading_raw, kMaxLeadingProseChars + 4);
        leading_raw.clear();
        if (block.empty()) {
            return true;
        }
        leading_prose_chars += block.size();
        if (leading_prose_chars > kMaxLeadingProseChars || !output_lines.empty()) {
            return false;
        }
        if (block.size() > max_chars_per_row) {
            std::wstring capped;
            bool truncated = false;
            AppendCappedRowPiece(capped, block, max_chars_per_row, truncated);
            if (truncated) {
                FinalizeTruncatedRowEllipsis(capped, max_chars_per_row);
            }
            output_lines.push_back(std::move(capped));
        } else {
            output_lines.push_back(std::move(block));
        }
        return true;
    };

    auto flush_cell = [&]() {
        if (!in_cell) {
            return;
        }
        in_cell = false;
        if (current_cell_raw.empty()) {
            return;
        }
        std::wstring cell = NormalizeTableCellUtf8(current_cell_raw, max_chars_per_row + 2);
        current_cell_raw.clear();
        if (cell.empty()) {
            return;
        }

        if (!current_row_truncated) {
            if (current_row_cell_count > 0) {
                if (current_row_text.size() + 3 < max_chars_per_row) {
                    current_row_text.append(L" | ");
                } else {
                    current_row_truncated = true;
                }
            }
            if (!current_row_truncated) {
                AppendCappedRowPiece(current_row_text, cell, max_chars_per_row, current_row_truncated);
            }
        }
        ++current_row_cell_count;
    };

    auto flush_row = [&]() {
        flush_cell();
        in_row = false;
        if (!current_row_text.empty()) {
            if (current_row_truncated) {
                FinalizeTruncatedRowEllipsis(current_row_text, max_chars_per_row);
            }
            if (output_lines.size() < max_rows) {
                output_lines.push_back(std::move(current_row_text));
                ++table_row_count;
            }
        }
        current_row_text.clear();
        current_row_truncated = false;
        current_row_cell_count = 0;
    };

    auto skip_until_close_tag = [&](size_t search_from, std::string_view close_key) -> size_t {
        const size_t closing_tag = FindIgnoreCase(html, close_key, search_from);
        if (closing_tag == std::string_view::npos || closing_tag >= end) {
            return end;
        }
        const size_t closing_end = html.find('>', closing_tag);
        return (closing_end == std::string_view::npos || closing_end >= end) ? end : (closing_end + 1);
    };

    for (size_t pos = begin; pos < end && output_lines.size() < max_rows;) {
        if (html[pos] == '<') {
            if (html.substr(pos, 4) == "<!--") {
                const size_t close = html.find("-->", pos + 4);
                pos = (close == std::string_view::npos || close >= end) ? end : (close + 3);
                continue;
            }
            const size_t close = html.find('>', pos + 1);
            if (close == std::string_view::npos || close >= end) {
                break;
            }
            const std::string_view tag = html.substr(pos + 1, close - pos - 1);
            const std::string_view name = ExtractHtmlTagName(tag);
            pos = close + 1;

            if (EqualsTagIgnoreCase(name, "style")) {
                pos = skip_until_close_tag(pos, "</style");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "script")) {
                pos = skip_until_close_tag(pos, "</script");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "head")) {
                pos = skip_until_close_tag(pos, "</head");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "title")) {
                pos = skip_until_close_tag(pos, "</title");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "colgroup")) {
                pos = skip_until_close_tag(pos, "</colgroup");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "noscript")) {
                pos = skip_until_close_tag(pos, "</noscript");
                continue;
            }
            if (EqualsTagIgnoreCase(name, "template")) {
                pos = skip_until_close_tag(pos, "</template");
                continue;
            }

            if (EqualsTagIgnoreCase(name, "table")) {
                if (!seen_any_table) {
                    if (!flush_leading_block()) {
                        return false;
                    }
                    seen_any_table = true;
                } else if (in_row || in_cell) {
                    // Nested table inside an outer cell: flush any outer text before entering inner rows
                    flush_row();
                }
                ++table_depth;
                continue;
            }
            if (EqualsTagIgnoreCase(name, "/table")) {
                if (in_row || in_cell) {
                    flush_row();
                }
                if (table_depth > 0) {
                    --table_depth;
                }
                continue;
            }

            if (table_depth > 0) {
                if (EqualsTagIgnoreCase(name, "tr")) {
                    if (in_row || in_cell) {
                        flush_row();
                    }
                    in_row = true;
                } else if (EqualsTagIgnoreCase(name, "/tr")) {
                    flush_row();
                } else if (EqualsTagIgnoreCase(name, "td") || EqualsTagIgnoreCase(name, "th")) {
                    if (!in_row) {
                        in_row = true;
                    }
                    if (in_cell) {
                        flush_cell();
                    }
                    in_cell = true;
                    current_cell_raw.clear();
                } else if (EqualsTagIgnoreCase(name, "/td") || EqualsTagIgnoreCase(name, "/th")) {
                    flush_cell();
                } else if (in_cell &&
                           (EqualsTagIgnoreCase(name, "br") ||
                            EqualsTagIgnoreCase(name, "p") || EqualsTagIgnoreCase(name, "/p") ||
                            EqualsTagIgnoreCase(name, "div") || EqualsTagIgnoreCase(name, "/div") ||
                            EqualsTagIgnoreCase(name, "li") || EqualsTagIgnoreCase(name, "/li"))) {
                    if (!current_cell_raw.empty() && current_cell_raw.size() < kMaxRawCellBytes) {
                        current_cell_raw.push_back(' ');
                    }
                }
            } else if (!seen_any_table) {
                if (EqualsTagIgnoreCase(name, "br") ||
                    EqualsTagIgnoreCase(name, "/p") || EqualsTagIgnoreCase(name, "/div") ||
                    EqualsTagIgnoreCase(name, "/li") ||
                    EqualsTagIgnoreCase(name, "/h1") || EqualsTagIgnoreCase(name, "/h2") ||
                    EqualsTagIgnoreCase(name, "/h3") || EqualsTagIgnoreCase(name, "/h4") ||
                    EqualsTagIgnoreCase(name, "/h5") || EqualsTagIgnoreCase(name, "/h6")) {
                    if (!flush_leading_block()) {
                        return false;
                    }
                }
            }
            continue;
        }

        if (table_depth > 0 && in_cell) {
            if (html[pos] == '&') {
                size_t next_pos = pos;
                if (current_cell_raw.size() < kMaxRawCellBytes) {
                    if (TryDecodeHtmlEntityUtf8(html, pos, end, current_cell_raw, next_pos)) {
                        pos = next_pos;
                        continue;
                    }
                } else {
                    const size_t entity_len = (std::min<size_t>)(16, end - pos);
                    const size_t rel_semi = html.substr(pos, entity_len).find(';');
                    if (rel_semi != std::string_view::npos) {
                        pos += rel_semi + 1;
                        continue;
                    }
                }
            }
            if (current_cell_raw.size() < kMaxRawCellBytes) {
                current_cell_raw.push_back(html[pos]);
            }
            ++pos;
        } else if (!seen_any_table) {
            if (html[pos] == '&') {
                size_t next_pos = pos;
                if (leading_raw.size() < kMaxRawLeadingBytes &&
                    TryDecodeHtmlEntityUtf8(html, pos, end, leading_raw, next_pos)) {
                    pos = next_pos;
                    continue;
                }
            }
            if (leading_raw.size() < kMaxRawLeadingBytes) {
                leading_raw.push_back(html[pos]);
            } else {
                // Overflowed raw leading text buffer before any <table>: check prose length immediately
                if (!flush_leading_block()) {
                    return false;
                }
                if (leading_prose_chars > kMaxLeadingProseChars) {
                    return false;
                }
            }
            ++pos;
        } else {
            ++pos;
        }
    }

    if (in_row || in_cell) {
        flush_row();
    }

    if (table_row_count < 2 || output_lines.size() < 2) {
        return false;
    }

    for (size_t i = 0; i < output_lines.size(); ++i) {
        if (i > 0) {
            out_preview.push_back(L'\n');
        }
        out_preview.append(output_lines[i]);
    }
    return !out_preview.empty();
}

bool ExtractFirstRtfPictBytes(
    const std::vector<uint8_t>& rtf_bytes,
    std::vector<uint8_t>& out_image_bytes,
    size_t max_image_bytes,
    bool* out_image_before_text) {
    out_image_bytes.clear();
    if (out_image_before_text) {
        *out_image_before_text = false;
    }
    if (rtf_bytes.empty()) {
        return false;
    }

    const std::string_view rtf(reinterpret_cast<const char*>(rtf_bytes.data()), rtf_bytes.size());
    const size_t png_pos = FindIgnoreCase(rtf, "\\pngblip");
    const size_t jpg_pos = FindIgnoreCase(rtf, "\\jpegblip");

    size_t blip_pos = std::string_view::npos;
    size_t token_len = 0;
    if (png_pos != std::string_view::npos && (jpg_pos == std::string_view::npos || png_pos <= jpg_pos)) {
        blip_pos = png_pos;
        token_len = 8;
    } else if (jpg_pos != std::string_view::npos) {
        blip_pos = jpg_pos;
        token_len = 9;
    } else {
        return false;
    }

    if (out_image_before_text) {
        *out_image_before_text = !HasVisibleRtfTextBefore(rtf, blip_pos);
    }

    size_t pos = blip_pos + token_len;
    int brace_depth = 0;
    while (pos < rtf.size()) {
        const char c = rtf[pos];
        if (c == '{') {
            ++brace_depth;
            ++pos;
        } else if (c == '}') {
            if (brace_depth > 0) {
                --brace_depth;
                ++pos;
            } else {
                return false;
            }
        } else if (brace_depth > 0) {
            ++pos;
        } else if (c == '\\') {
            ++pos;
            while (pos < rtf.size() &&
                   ((rtf[pos] >= 'a' && rtf[pos] <= 'z') ||
                    (rtf[pos] >= 'A' && rtf[pos] <= 'Z') ||
                    (rtf[pos] >= '0' && rtf[pos] <= '9') ||
                    rtf[pos] == '-')) {
                ++pos;
            }
            if (pos < rtf.size() && rtf[pos] == ' ') {
                ++pos;
            }
        } else if (c == ' ' || c == '\r' || c == '\n' || c == '\t') {
            ++pos;
        } else if (HexVal(c) >= 0) {
            break;
        } else {
            ++pos;
        }
    }

    const size_t close_brace = rtf.find('}', pos);
    const size_t hex_end = (close_brace != std::string_view::npos) ? close_brace : rtf.size();
    if (hex_end <= pos) {
        return false;
    }

    const size_t max_hex_span = (std::min<size_t>)(hex_end - pos, (std::min<size_t>)(max_image_bytes * 2 + 1024, 64ULL * 1024ULL * 1024ULL));
    try {
        out_image_bytes.reserve(max_hex_span / 2);
        int high_nibble = -1;
        for (size_t i = pos; i < pos + max_hex_span; ++i) {
            const int v = HexVal(rtf[i]);
            if (v < 0) continue;
            if (high_nibble < 0) {
                high_nibble = v;
            } else {
                out_image_bytes.push_back(static_cast<uint8_t>((high_nibble << 4) | v));
                high_nibble = -1;
                if (out_image_bytes.size() > max_image_bytes) {
                    out_image_bytes.clear();
                    return false;
                }
            }
        }
    } catch (...) {
        out_image_bytes.clear();
        return false;
    }

    return !out_image_bytes.empty();
}

void HtmlFormatProcessor::AnalyzeAndPrepareHtmlResources(
    std::vector<uint8_t>& html_bytes,
    std::vector<std::wstring>& out_asset_files,
    std::vector<uint8_t>* out_first_image_bytes,
    uint64_t* out_asset_feature_hash,
    size_t max_asset_file_bytes,
    bool* out_first_image_before_text) {
    out_asset_files.clear();
    if (out_first_image_bytes) {
        out_first_image_bytes->clear();
    }
    if (out_asset_feature_hash) {
        *out_asset_feature_hash = 0;
    }
    if (out_first_image_before_text) {
        *out_first_image_before_text = false;
    }
    if (html_bytes.empty()) {
        return;
    }

    StripOfficeGfxDataInPlace(html_bytes);

    const std::string_view html(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size());
    const std::filesystem::path base_dir = DetectHtmlBaseDir(html);

    std::unordered_map<std::wstring, uint64_t> seen_files;
    uint64_t feature_hash = kFnv1aOffsetBasis64;
    size_t first_image_tag_pos = std::string_view::npos;

    auto record_local_file = [&](const std::wstring& local_path, size_t ref_uri_start) {
        if (!IsSafeLocalFixedDriveFile(local_path)) {
            return;
        }
        std::wstring norm_key = local_path;
        for (wchar_t& ch : norm_key) {
            if (ch == L'/') ch = L'\\';
            ch = static_cast<wchar_t>(std::towlower(ch));
        }

        const size_t last_slash = norm_key.find_last_of(L'\\');
        const std::wstring_view fname = (last_slash == std::wstring::npos)
            ? std::wstring_view(norm_key)
            : std::wstring_view(norm_key).substr(last_slash + 1);

        if (IsWordAuxiliaryHtmlFile(fname) || !IsSupportedHtmlAssetExtension(fname)) {
            return;
        }
        if (seen_files.contains(norm_key)) {
            return;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!::GetFileAttributesExW(local_path.c_str(), GetFileExInfoStandard, &fad)) {
            if (IsOfficeTempClipPath(norm_key)) {
                seen_files.emplace(norm_key, 0);
                out_asset_files.push_back(local_path);
            }
            return;
        }
        if ((fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
            return;
        }
        const uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
        if (fsize == 0 || fsize > max_asset_file_bytes) {
            return;
        }

        seen_files.emplace(norm_key, fsize);
        out_asset_files.push_back(local_path);

        feature_hash ^= fsize;
        feature_hash *= kFnv1aPrime64;

        std::ifstream ifs(local_path, std::ios::binary);
        if (ifs.is_open()) {
            // Restrict preview candidate to WIC-decodable raster formats so Office VML metafiles (.emf/.wmf)
            // do not preempt adjacent .png/.jpg preview images.
            const bool need_full_first_img = out_first_image_bytes && out_first_image_bytes->empty() &&
                fsize <= max_asset_file_bytes &&
                (fname.ends_with(L".png") || fname.ends_with(L".jpg") ||
                 fname.ends_with(L".jpeg") || fname.ends_with(L".gif") ||
                 fname.ends_with(L".bmp") || fname.ends_with(L".webp") ||
                 fname.ends_with(L".ico") || fname.ends_with(L".tif") ||
                 fname.ends_with(L".tiff") || fname.ends_with(L".dib"));

            if (need_full_first_img) {
                try {
                    std::vector<uint8_t> img_data(static_cast<size_t>(fsize));
                    if (ifs.read(reinterpret_cast<char*>(img_data.data()), static_cast<std::streamsize>(fsize))) {
                        constexpr size_t kSampleBytes = 4096ULL;
                        const size_t head_len = (std::min<size_t>)(img_data.size(), kSampleBytes);
                        feature_hash = ComputeFnv1aHash(img_data.data(), head_len, feature_hash);
                        if (img_data.size() > kSampleBytes) {
                            feature_hash = ComputeFnv1aHash(
                                img_data.data() + (img_data.size() - kSampleBytes),
                                kSampleBytes,
                                feature_hash);
                        }
                        *out_first_image_bytes = std::move(img_data);
                        const size_t tag_pos = html.rfind('<', ref_uri_start);
                        first_image_tag_pos = (tag_pos == std::string_view::npos) ? ref_uri_start : tag_pos;
                    }
                } catch (...) {
                }
            } else {
                char sample_buf[4096];
                const auto head_read = static_cast<std::streamsize>((std::min<uint64_t>)(fsize, sizeof(sample_buf)));
                if (ifs.read(sample_buf, head_read)) {
                    feature_hash = ComputeFnv1aHash(sample_buf, static_cast<size_t>(head_read), feature_hash);
                }
                if (fsize > sizeof(sample_buf)) {
                    ifs.seekg(static_cast<std::streamoff>(fsize - sizeof(sample_buf)), std::ios::beg);
                    if (ifs.read(sample_buf, sizeof(sample_buf))) {
                        feature_hash = ComputeFnv1aHash(sample_buf, sizeof(sample_buf), feature_hash);
                    }
                }
            }
        }
    };

    size_t search_pos = 0;
    size_t uri_start = 0, uri_end = 0, next_search_pos = 0;
    char quote_char = '\0';
    HtmlUriScanCache uri_scan_cache;

    while (FindNextHtmlUriAttribute(html, search_pos, uri_start, uri_end, quote_char, next_search_pos, &uri_scan_cache)) {
        if (!IsHtmlResourceUri(html, uri_start)) {
            search_pos = next_search_pos;
            continue;
        }
        const std::string_view uri_view = html.substr(uri_start, uri_end - uri_start);
        if (StartsWithIgnoreCase(uri_view, "data:image/")) {
            std::vector<uint8_t> decoded_b64;
            if (TryDecodeDataImageUri(uri_view, decoded_b64, max_asset_file_bytes)) {
                feature_hash = ComputeFnv1aHash(decoded_b64.data(), decoded_b64.size(), feature_hash);
                if (out_first_image_bytes && out_first_image_bytes->empty() &&
                    !StartsWithIgnoreCase(uri_view, "data:image/svg")) {
                    *out_first_image_bytes = std::move(decoded_b64);
                    const size_t tag_pos = html.rfind('<', uri_start);
                    first_image_tag_pos = (tag_pos == std::string_view::npos) ? uri_start : tag_pos;
                }
            }
        } else {
            const std::wstring local_path = ResolveHtmlLocalFilePath(uri_view, base_dir);
            if (!local_path.empty()) {
                record_local_file(local_path, uri_start);
            }
        }
        search_pos = next_search_pos;
    }

    if (out_first_image_before_text && first_image_tag_pos != std::string_view::npos) {
        *out_first_image_before_text = !HasVisibleHtmlTextBefore(html, first_image_tag_pos);
    }

    if (out_asset_feature_hash && feature_hash != kFnv1aOffsetBasis64) {
        *out_asset_feature_hash = feature_hash;
    }
}

bool HtmlFormatProcessor::PersistHtmlAssetsAndRewriteUris(
    std::vector<uint8_t>& html_bytes,
    const std::vector<std::wstring>& source_asset_files,
    const std::filesystem::path& target_asset_dir,
    size_t max_asset_file_bytes) {
    if (html_bytes.empty() || source_asset_files.empty()) {
        return true;
    }

    if (!os::FileSystemUtils::EnsureDirectoryExists(target_asset_dir)) {
        return false;
    }

    auto cleanup_target_dir = [&target_asset_dir]() noexcept {
        std::error_code ec;
        std::filesystem::remove_all(target_asset_dir, ec);
    };

    std::unordered_map<std::wstring, std::string> old_path_to_new_uri;
    std::unordered_map<std::wstring, std::string> file_name_to_new_uri;

    for (const std::wstring& src_file_str : source_asset_files) {
        if (!IsSafeLocalFixedDriveFile(src_file_str)) {
            continue;
        }

        const std::filesystem::path src_path(src_file_str);
        const std::wstring file_name = src_path.filename().wstring();
        if (file_name.empty() || !os::FileSystemUtils::IsSafeFileName(file_name)) {
            continue;
        }

        std::wstring lower_name = file_name;
        for (wchar_t& ch : lower_name) ch = static_cast<wchar_t>(std::towlower(ch));
        if (IsWordAuxiliaryHtmlFile(lower_name) || !IsSupportedHtmlAssetExtension(lower_name)) {
            continue;
        }

        std::wstring norm_src_key = src_file_str;
        for (wchar_t& ch : norm_src_key) {
            if (ch == L'/') ch = L'\\';
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
        if (old_path_to_new_uri.contains(norm_src_key)) {
            continue;
        }

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!::GetFileAttributesExW(src_file_str.c_str(), GetFileExInfoStandard, &fad)) {
            if (IsOfficeTempClipPath(norm_src_key)) {
                cleanup_target_dir();
                return false;
            }
            continue;
        }
        if ((fad.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
            continue;
        }
        const uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
        if (fsize == 0 || fsize > max_asset_file_bytes) {
            continue;
        }

        std::filesystem::path dst_path = target_asset_dir / file_name;
        size_t suffix = 0;
        while (::GetFileAttributesW(dst_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            dst_path = target_asset_dir /
                       (src_path.stem().wstring() + L"_" + std::to_wstring(++suffix) + src_path.extension().wstring());
        }

        if (!::CopyFileW(src_file_str.c_str(), dst_path.c_str(), TRUE)) {
            cleanup_target_dir();
            return false;
        }
        std::string new_uri = PathToFileUri(dst_path.lexically_normal().wstring());
        old_path_to_new_uri.emplace(std::move(norm_src_key), new_uri);
        file_name_to_new_uri.try_emplace(std::move(lower_name), std::move(new_uri));
    }

    if (file_name_to_new_uri.empty()) {
        cleanup_target_dir();
        return true;
    }

    size_t base_tag_start = std::string_view::npos;
    size_t base_tag_end_pos = std::string_view::npos;
    const std::filesystem::path base_dir = DetectHtmlBaseDir(
        std::string_view(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size()),
        &base_tag_start,
        &base_tag_end_pos);

    NormalizeWordHtmlForClipboardRestore(html_bytes);

    const std::string_view html(reinterpret_cast<const char*>(html_bytes.data()), html_bytes.size());
    std::string out_html;
    out_html.reserve(html.size() + file_name_to_new_uri.size() * 64 + 512);

    auto append_range = [&](size_t from, size_t to) {
        if (from < to) {
            out_html.append(html.data() + from, to - from);
        }
    };

    size_t last_copied_pos = 0;
    size_t search_pos = 0;
    size_t uri_start = 0, uri_end = 0, next_search_pos = 0;
    char quote_char = '\0';
    bool modified = false;

    HtmlUriScanCache rewrite_scan_cache;
    while (FindNextHtmlUriAttribute(html, search_pos, uri_start, uri_end, quote_char, next_search_pos, &rewrite_scan_cache)) {
        const std::string_view uri_view = html.substr(uri_start, uri_end - uri_start);
        const std::wstring local_path = ResolveHtmlLocalFilePath(uri_view, base_dir);

        const std::string* replacement_uri = nullptr;
        std::wstring lower_fname;

        if (!local_path.empty()) {
            std::wstring norm_lookup = local_path;
            for (wchar_t& ch : norm_lookup) {
                if (ch == L'/') ch = L'\\';
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            const size_t slash_pos = norm_lookup.find_last_of(L'\\');
            lower_fname = (slash_pos == std::wstring::npos) ? norm_lookup : norm_lookup.substr(slash_pos + 1);

            const auto map_it = old_path_to_new_uri.find(norm_lookup);
            if (map_it != old_path_to_new_uri.end() && !map_it->second.empty()) {
                replacement_uri = &map_it->second;
            }
        }

        if (IsWordAuxiliaryHtmlFile(lower_fname)) {
            const size_t tag_start = html.rfind('<', uri_start);
            const size_t tag_end = html.find('>', uri_end);
            if (tag_start != std::string_view::npos && tag_start >= last_copied_pos &&
                tag_end != std::string_view::npos && StartsWithIgnoreCase(html.substr(tag_start), "<link")) {
                append_range(last_copied_pos, tag_start);
                last_copied_pos = tag_end + 1;
                modified = true;
                search_pos = (std::max)(next_search_pos, last_copied_pos);
                continue;
            }
        }

        if (replacement_uri && IsHtmlResourceUri(html, uri_start)) {
            append_range(last_copied_pos, uri_start);
            if (quote_char == '\0') {
                out_html.push_back('"');
                out_html.append(*replacement_uri);
                out_html.push_back('"');
            } else {
                out_html.append(*replacement_uri);
            }
            last_copied_pos = uri_end;
            modified = true;
        }
        search_pos = next_search_pos;
    }

    if (modified) {
        append_range(last_copied_pos, html.size());
        PatchCfHtmlOffsets(out_html);
        html_bytes.assign(out_html.begin(), out_html.end());
    }

    return true;
}

void HtmlFormatProcessor::RewriteStoredHtmlForClipboard(std::vector<uint8_t>& html_bytes) {
    NormalizeWordHtmlForClipboardRestore(html_bytes);
}

} // namespace liteshell::plugins::clipboard
