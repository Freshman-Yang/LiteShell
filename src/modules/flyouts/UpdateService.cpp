#include "UpdateService.h"

#include "common/MediumLaunchBridgeProtocol.h"
#include "common/UpdateSignatureVerifier.h"
#include "os/system/FileSystemUtils.h"

#pragma warning(push, 0)
#define TOML_EXCEPTIONS 1
#include <toml++/toml.hpp>
#pragma warning(pop)

#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#ifndef LITESHELL_VERSION_STR
#define LITESHELL_VERSION_STR "1.0.0"
#endif

namespace liteshell::modules {

namespace {

inline constexpr std::wstring_view kGithubApiLatestUrl =
    L"https://api.github.com/repos/Freshman-Yang/LiteShell/releases/latest";

inline constexpr uint64_t kMaxApiResponseBytes = 1024ULL * 1024ULL; // 1 MB
inline constexpr uintmax_t kMaxUpdateStateFileBytes = 256ULL * 1024ULL; // 256 KB

struct CachedReleaseNotes {
    std::string release_notes_zh;
    std::string release_notes_en;
    std::string release_url;

    bool operator==(const CachedReleaseNotes&) const noexcept = default;
};

struct UpdateStateCache {
    std::string last_seen_version;
    std::map<std::string, CachedReleaseNotes> releases;
};

enum class UpdateStateLoadStatus {
    Ok,
    Missing,
    ReadError,
    ParseError,
};

std::mutex& GetUpdateStateFileMutex() noexcept {
    static std::mutex m;
    return m;
}

[[nodiscard]] std::filesystem::path GetUpdateStateFilePath() {
    const auto local_root = os::FileSystemUtils::ResolveLocalStateRootDirectory(nullptr);
    if (local_root.empty()) {
        return {};
    }
    return local_root / L"state" / L"update_state.toml";
}

[[nodiscard]] UpdateStateLoadStatus LoadUpdateStateCacheUnlocked(UpdateStateCache& out) {
    out = UpdateStateCache{};
    const auto path = GetUpdateStateFilePath();
    if (path.empty()) {
        return UpdateStateLoadStatus::ReadError;
    }
    std::error_code ec;
    const auto file_status = std::filesystem::status(path, ec);
    if (ec) {
        return UpdateStateLoadStatus::ReadError;
    }
    if (file_status.type() == std::filesystem::file_type::not_found) {
        return UpdateStateLoadStatus::Missing;
    }
    if (file_status.type() != std::filesystem::file_type::regular) {
        return UpdateStateLoadStatus::ReadError;
    }
    const uintmax_t file_size = std::filesystem::file_size(path, ec);
    if (ec) {
        return UpdateStateLoadStatus::ReadError;
    }
    if (file_size > kMaxUpdateStateFileBytes) {
        return UpdateStateLoadStatus::ParseError;
    }
    std::string content;
    if (!os::FileSystemUtils::ReadTextFileUtf8(path, content)) {
        return UpdateStateLoadStatus::ReadError;
    }
    try {
        const toml::table tbl = toml::parse(content);
        out.last_seen_version = update_security::NormalizeSemVerString(
            tbl["last_seen_version"].value_or(std::string{}));
        if (const auto* releases_tbl = tbl["releases"].as_table()) {
            for (const auto& [k, v] : *releases_tbl) {
                const auto* rel_tbl = v.as_table();
                if (!rel_tbl) {
                    continue;
                }
                const std::string ver = update_security::NormalizeSemVerString(k.str());
                if (ver.empty()) {
                    continue;
                }
                CachedReleaseNotes entry{};
                entry.release_notes_zh = (*rel_tbl)["release_notes_zh"].value_or(std::string{});
                entry.release_notes_en = (*rel_tbl)["release_notes_en"].value_or(std::string{});
                const std::string url = (*rel_tbl)["release_url"].value_or(std::string{});
                if (url.starts_with("https://github.com/")) {
                    entry.release_url = url;
                }
                if (!entry.release_notes_zh.empty() || !entry.release_notes_en.empty() ||
                    !entry.release_url.empty()) {
                    out.releases[ver] = std::move(entry);
                }
            }
        }
    } catch (...) {
        out = UpdateStateCache{};
        return UpdateStateLoadStatus::ParseError;
    }
    return UpdateStateLoadStatus::Ok;
}

void SaveUpdateStateCacheUnlocked(const UpdateStateCache& st) {
    const auto path = GetUpdateStateFilePath();
    if (path.empty()) {
        return;
    }
    toml::table tbl;
    if (!st.last_seen_version.empty()) {
        tbl.insert_or_assign("last_seen_version", st.last_seen_version);
    }
    if (!st.releases.empty()) {
        toml::table releases_tbl;
        for (const auto& [ver, entry] : st.releases) {
            if (ver.empty() || (entry.release_notes_zh.empty() &&
                                entry.release_notes_en.empty() &&
                                entry.release_url.empty())) {
                continue;
            }
            toml::table rel_tbl;
            rel_tbl.insert_or_assign("release_notes_zh", entry.release_notes_zh);
            rel_tbl.insert_or_assign("release_notes_en", entry.release_notes_en);
            rel_tbl.insert_or_assign("release_url", entry.release_url);
            releases_tbl.insert_or_assign(ver, std::move(rel_tbl));
        }
        if (!releases_tbl.empty()) {
            tbl.insert_or_assign("releases", std::move(releases_tbl));
        }
    }
    std::ostringstream oss;
    oss << tbl << "\n";
    const std::string serialized = oss.str();
    (void)os::FileSystemUtils::WriteTextFileAtomic(path, serialized);
}

void SaveReleaseNotesCache(
    const std::string& version,
    const std::string& notes_zh,
    const std::string& notes_en,
    const std::string& release_url) {
    const std::string ver = update_security::NormalizeSemVerString(version);
    const std::string safe_url =
        release_url.starts_with("https://github.com/") ? release_url : std::string{};
    if (ver.empty() || (notes_zh.empty() && notes_en.empty() && safe_url.empty())) {
        return;
    }
    const std::string cur_ver = UpdateService::GetCurrentVersionString();
    std::scoped_lock lock(GetUpdateStateFileMutex());
    UpdateStateCache st{};
    const UpdateStateLoadStatus load_status = LoadUpdateStateCacheUnlocked(st);
    if (load_status == UpdateStateLoadStatus::ReadError) {
        return;
    }
    bool dirty = (load_status != UpdateStateLoadStatus::Ok);
    if (UpdateService::IsNewerVersion(ver, cur_ver)) {
        for (auto it = st.releases.begin(); it != st.releases.end();) {
            if (UpdateService::IsNewerVersion(it->first, cur_ver) && it->first != ver) {
                it = st.releases.erase(it);
                dirty = true;
            } else {
                ++it;
            }
        }
    }
    CachedReleaseNotes next_entry{notes_zh, notes_en, safe_url};
    if (const auto it = st.releases.find(ver); it == st.releases.end() || it->second != next_entry) {
        st.releases[ver] = std::move(next_entry);
        dirty = true;
    }
    if (dirty) {
        SaveUpdateStateCacheUnlocked(st);
    }
}

[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int len = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

[[nodiscard]] std::string WideToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

// ============================================================================
// Minimal Spec-Compliant JSON Scanner for GitHub Release Latest API
// ============================================================================

struct JsonScanner {
    std::string_view src;
    size_t pos{0};

    void SkipWs() noexcept {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool Consume(char ch) noexcept {
        SkipWs();
        if (pos < src.size() && src[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseString(std::string& out) {
        SkipWs();
        if (pos >= src.size() || src[pos] != '"') {
            return false;
        }
        ++pos;
        out.clear();
        while (pos < src.size()) {
            const char c = src[pos++];
            if (c == '"') {
                return true;
            }
            if (c == '\\') {
                if (pos >= src.size()) {
                    return false;
                }
                const char esc = src[pos++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos + 4 > src.size()) {
                            return false;
                        }
                        uint32_t cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            const char h = src[pos++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                            else return false;
                        }
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    [[nodiscard]] bool ParseBool(bool& out) noexcept {
        SkipWs();
        if (src.substr(pos, 4) == "true") {
            pos += 4;
            out = true;
            return true;
        }
        if (src.substr(pos, 5) == "false") {
            pos += 5;
            out = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ConsumeNull() noexcept {
        SkipWs();
        if (src.substr(pos, 4) == "null") {
            pos += 4;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseUint64(uint64_t& out) noexcept {
        SkipWs();
        if (pos >= src.size() || !std::isdigit(static_cast<unsigned char>(src[pos]))) {
            return false;
        }
        uint64_t v = 0;
        while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
            v = v * 10 + static_cast<uint64_t>(src[pos++] - '0');
        }
        out = v;
        return true;
    }

    [[nodiscard]] bool SkipValue(int depth = 0) {
        if (depth > 32) {
            return false;
        }
        SkipWs();
        if (pos >= src.size()) {
            return false;
        }
        const char c = src[pos];
        if (c == '"') {
            std::string dummy;
            return ParseString(dummy);
        }
        if (c == '{') {
            ++pos;
            if (Consume('}')) {
                return true;
            }
            while (pos < src.size()) {
                std::string key;
                if (!ParseString(key) || !Consume(':') || !SkipValue(depth + 1)) {
                    return false;
                }
                if (Consume(',')) {
                    continue;
                }
                return Consume('}');
            }
            return false;
        }
        if (c == '[') {
            ++pos;
            if (Consume(']')) {
                return true;
            }
            while (pos < src.size()) {
                if (!SkipValue(depth + 1)) {
                    return false;
                }
                if (Consume(',')) {
                    continue;
                }
                return Consume(']');
            }
            return false;
        }
        if (src.substr(pos, 4) == "true") { pos += 4; return true; }
        if (src.substr(pos, 5) == "false") { pos += 5; return true; }
        if (src.substr(pos, 4) == "null") { pos += 4; return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            ++pos;
            while (pos < src.size()) {
                const char nc = src[pos];
                if (std::isdigit(static_cast<unsigned char>(nc)) ||
                    nc == '.' || nc == 'e' || nc == 'E' || nc == '+' || nc == '-') {
                    ++pos;
                } else {
                    break;
                }
            }
            return true;
        }
        return false;
    }
};

struct ReleaseAssetInfo {
    std::string name;
    std::string download_url;
    uint64_t size{0};
};

struct GithubReleaseInfo {
    std::string tag_name;
    std::string html_url;
    std::string body;
    bool draft{false};
    bool prerelease{false};
    std::vector<ReleaseAssetInfo> assets;
};

[[nodiscard]] std::string StripInlineMarkdown(std::string_view line) {
    std::string out;
    out.reserve(line.size());
    size_t i = 0;
    while (i < line.size()) {
        // Skip image marker '!' before '[alt](url)'
        if (line[i] == '!' && i + 1 < line.size() && line[i + 1] == '[') {
            ++i;
        }
        // Convert markdown link [label](url) -> label
        if (line[i] == '[') {
            const size_t close_br = line.find(']', i + 1);
            if (close_br != std::string_view::npos &&
                close_br + 1 < line.size() && line[close_br + 1] == '(') {
                const size_t close_par = line.find(')', close_br + 2);
                if (close_par != std::string_view::npos) {
                    const std::string_view label = line.substr(i + 1, close_br - (i + 1));
                    const std::string_view target = line.substr(close_br + 2, close_par - (close_br + 2));
                    if (target.find(' ') == std::string_view::npos &&
                        (target.starts_with("http://") || target.starts_with("https://") || target.starts_with("#"))) {
                        out.append(StripInlineMarkdown(label));
                        i = close_par + 1;
                        continue;
                    }
                }
            }
        }
        // Strip ** and __ bold markers (preserve single '_' for identifiers)
        if ((line[i] == '*' || line[i] == '_') && i + 1 < line.size() && line[i + 1] == line[i]) {
            i += 2;
            continue;
        }
        // Strip inline code backticks
        if (line[i] == '`') {
            ++i;
            continue;
        }
        out.push_back(line[i++]);
    }
    return out;
}

[[nodiscard]] bool ContainsCjkUtf8(std::string_view s) noexcept {
    size_t i = 0;
    while (i + 2 < s.size()) {
        const auto b0 = static_cast<unsigned char>(s[i]);
        if (b0 < 0x80) {
            ++i;
            continue;
        }
        if ((b0 & 0xE0) == 0xC0) {
            i += 2;
            continue;
        }
        if ((b0 & 0xF0) == 0xE0) {
            const auto b1 = static_cast<unsigned char>(s[i + 1]);
            const auto b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
                const uint32_t cp =
                    ((static_cast<uint32_t>(b0 & 0x0F)) << 12) |
                    ((static_cast<uint32_t>(b1 & 0x3F)) << 6) |
                    static_cast<uint32_t>(b2 & 0x3F);
                if ((cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0x3400u && cp <= 0x4DBFu)) {
                    return true;
                }
            }
            i += 3;
            continue;
        }
        if ((b0 & 0xF8) == 0xF0) {
            i += 4;
            continue;
        }
        ++i;
    }
    return false;
}

[[nodiscard]] bool StartsWithAsciiIgnoreCase(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(text[i]);
        const unsigned char b = static_cast<unsigned char>(prefix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsVersionTitleHeading(std::string_view heading, std::string_view latest_norm) noexcept {
    if (heading.empty()) {
        return true;
    }
    if (!latest_norm.empty() && heading.find(latest_norm) != std::string_view::npos) {
        return true;
    }
    if (StartsWithAsciiIgnoreCase(heading, "liteshell")) {
        // e.g. "LiteShell v1.3.0" / "LiteShell 1.3.0"
        for (char c : heading) {
            if (std::isdigit(static_cast<unsigned char>(c))) {
                return true;
            }
        }
    }
    if ((heading[0] == 'v' || heading[0] == 'V') && heading.size() >= 2 &&
        std::isdigit(static_cast<unsigned char>(heading[1]))) {
        return true;
    }
    return false;
}

void ParseBilingualReleaseNotes(
    std::string_view raw,
    std::string_view latest_norm,
    std::string& out_zh,
    std::string& out_en) {
    out_zh.clear();
    out_en.clear();

    struct NoteSection {
        std::vector<std::string> lines;
        bool has_cjk{false};
    };

    std::vector<NoteSection> sections;
    NoteSection current{};
    auto flush_section = [&]() {
        if (!current.lines.empty()) {
            sections.push_back(std::move(current));
            current = NoteSection{};
        }
    };

    bool in_code_fence = false;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t end = raw.find('\n', pos);
        if (end == std::string_view::npos) {
            end = raw.size();
        }
        std::string_view line = raw.substr(pos, end - pos);
        pos = (end < raw.size()) ? (end + 1) : raw.size();

        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }

        size_t leading_spaces = 0;
        while (leading_spaces < line.size() &&
               (line[leading_spaces] == ' ' || line[leading_spaces] == '\t')) {
            ++leading_spaces;
        }
        std::string_view trimmed = line.substr(leading_spaces);
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
            trimmed.remove_suffix(1);
        }

        if (trimmed.starts_with("```")) {
            in_code_fence = !in_code_fence;
            continue;
        }
        if (in_code_fence || trimmed.empty() || trimmed.starts_with("<!--")) {
            continue;
        }
        // Horizontal rule separates language blocks (e.g. EN --- ZH)
        if (trimmed.size() >= 3 &&
            trimmed.find_first_not_of("-*_ ") == std::string_view::npos) {
            flush_section();
            continue;
        }

        // Strip leading blockquote '>'
        while (!trimmed.empty() && trimmed.front() == '>') {
            trimmed.remove_prefix(1);
            while (!trimmed.empty() && trimmed.front() == ' ') {
                trimmed.remove_prefix(1);
            }
        }
        if (trimmed.empty()) {
            continue;
        }

        // ATX heading: ### Title
        if (trimmed.front() == '#') {
            size_t h = 0;
            while (h < trimmed.size() && trimmed[h] == '#') {
                ++h;
            }
            if (h < trimmed.size() && trimmed[h] == ' ') {
                trimmed.remove_prefix(h + 1);
                while (!trimmed.empty() && trimmed.front() == ' ') {
                    trimmed.remove_prefix(1);
                }
            }
            std::string heading = StripInlineMarkdown(trimmed);
            flush_section();
            if (!IsVersionTitleHeading(heading, latest_norm)) {
                current.has_cjk = ContainsCjkUtf8(heading);
                current.lines.push_back(std::move(heading));
            }
            continue;
        }

        std::string formatted;
        if (trimmed.size() >= 2 &&
            (trimmed[0] == '-' || trimmed[0] == '*' || trimmed[0] == '+') &&
            trimmed[1] == ' ') {
            trimmed.remove_prefix(2);
            while (!trimmed.empty() && trimmed.front() == ' ') {
                trimmed.remove_prefix(1);
            }
            formatted = (leading_spaces >= 2) ? "  \xE2\x80\xA2 " : "\xE2\x80\xA2 ";
            formatted.append(StripInlineMarkdown(trimmed));
        } else {
            formatted = StripInlineMarkdown(trimmed);
            // Skip redundant GitHub "Full Changelog: https://..." footer line
            if (StartsWithAsciiIgnoreCase(formatted, "full changelog:") ||
                StartsWithAsciiIgnoreCase(formatted, "full changelog ")) {
                continue;
            }
        }

        if (formatted.empty()) {
            continue;
        }
        current.has_cjk = current.has_cjk || ContainsCjkUtf8(formatted);
        current.lines.push_back(std::move(formatted));
    }
    flush_section();

    bool has_zh_section = false;
    bool has_en_section = false;
    for (const auto& sec : sections) {
        if (sec.has_cjk) {
            has_zh_section = true;
        } else {
            has_en_section = true;
        }
    }

    auto assemble = [&](bool want_cjk, bool filter_by_lang) -> std::string {
        constexpr size_t kMaxLines = 32;
        constexpr size_t kMaxBytes = 3200;
        std::string res;
        size_t line_count = 0;
        bool truncated = false;
        for (const auto& sec : sections) {
            if (filter_by_lang && sec.has_cjk != want_cjk) {
                continue;
            }
            bool first_in_sec = true;
            for (const auto& ln : sec.lines) {
                const size_t sep_bytes = res.empty() ? 0 : (first_in_sec ? 2 : 1);
                if (line_count >= kMaxLines || (!res.empty() && res.size() + sep_bytes + ln.size() > kMaxBytes)) {
                    truncated = true;
                    break;
                }
                if (!res.empty()) {
                    res.push_back('\n');
                    if (first_in_sec) {
                        res.push_back('\n');
                    }
                }
                res.append(ln);
                first_in_sec = false;
                ++line_count;
            }
            if (truncated) {
                break;
            }
        }
        if (truncated && !res.empty()) {
            res.append("\n\xE2\x80\xA6");
        }
        return res;
    };

    const bool bilingual = has_zh_section && has_en_section;
    out_zh = assemble(true, bilingual);
    out_en = assemble(false, bilingual);
}

[[nodiscard]] bool ParseGithubLatestReleaseJson(std::string_view json, GithubReleaseInfo& out) {
    JsonScanner sc{json, 0};
    if (!sc.Consume('{')) {
        return false;
    }
    if (sc.Consume('}')) {
        return true;
    }
    while (sc.pos < sc.src.size()) {
        std::string key;
        if (!sc.ParseString(key) || !sc.Consume(':')) {
            return false;
        }
        if (key == "tag_name") {
            if (!sc.ParseString(out.tag_name)) return false;
        } else if (key == "html_url") {
            if (sc.ConsumeNull()) {
                out.html_url.clear();
            } else if (!sc.ParseString(out.html_url)) {
                return false;
            }
        } else if (key == "body") {
            if (sc.ConsumeNull()) {
                out.body.clear();
            } else if (!sc.ParseString(out.body)) {
                return false;
            }
        } else if (key == "draft") {
            if (!sc.ParseBool(out.draft)) return false;
        } else if (key == "prerelease") {
            if (!sc.ParseBool(out.prerelease)) return false;
        } else if (key == "assets") {
            if (!sc.Consume('[')) return false;
            if (!sc.Consume(']')) {
                while (sc.pos < sc.src.size()) {
                    if (!sc.Consume('{')) return false;
                    ReleaseAssetInfo asset{};
                    if (!sc.Consume('}')) {
                        while (sc.pos < sc.src.size()) {
                            std::string akey;
                            if (!sc.ParseString(akey) || !sc.Consume(':')) return false;
                            if (akey == "name") {
                                if (!sc.ParseString(asset.name)) return false;
                            } else if (akey == "browser_download_url") {
                                if (!sc.ParseString(asset.download_url)) return false;
                            } else if (akey == "size") {
                                if (!sc.ParseUint64(asset.size)) return false;
                            } else {
                                if (!sc.SkipValue()) return false;
                            }
                            if (sc.Consume(',')) continue;
                            if (!sc.Consume('}')) return false;
                            break;
                        }
                    }
                    if (!asset.name.empty() && !asset.download_url.empty()) {
                        out.assets.push_back(std::move(asset));
                    }
                    if (sc.Consume(',')) continue;
                    if (!sc.Consume(']')) return false;
                    break;
                }
            }
        } else {
            if (!sc.SkipValue()) return false;
        }
        if (sc.Consume(',')) {
            continue;
        }
        return sc.Consume('}');
    }
    return false;
}

// ============================================================================
// WinHTTP RAII Wrapper & Helpers
// ============================================================================

struct WinHttpHandle {
    HINTERNET handle{nullptr};

    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET h) noexcept : handle(h) {}
    ~WinHttpHandle() {
        if (handle != nullptr) {
            ::WinHttpCloseHandle(handle);
        }
    }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    [[nodiscard]] explicit operator bool() const noexcept { return handle != nullptr; }
};

[[nodiscard]] bool IsAutoProxyError(DWORD err) noexcept {
    return err == ERROR_WINHTTP_AUTODETECTION_FAILED ||
           err == ERROR_WINHTTP_AUTO_PROXY_SERVICE_ERROR ||
           err == ERROR_WINHTTP_UNABLE_TO_DOWNLOAD_SCRIPT ||
           err == ERROR_WINHTTP_BAD_AUTO_PROXY_SCRIPT;
}

[[nodiscard]] bool OpenWinHttpSession(WinHttpHandle& out_session, bool use_auto_proxy = true) {
    const std::wstring ua = L"LiteShell/" + Utf8ToWide(LITESHELL_VERSION_STR);
    HINTERNET h = nullptr;
    if (use_auto_proxy) {
        h = ::WinHttpOpen(
            ua.c_str(),
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
        if (h == nullptr) {
            h = ::WinHttpOpen(
                ua.c_str(),
                WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                WINHTTP_NO_PROXY_NAME,
                WINHTTP_NO_PROXY_BYPASS,
                0);
        }
    } else {
        h = ::WinHttpOpen(
            ua.c_str(),
            WINHTTP_ACCESS_TYPE_NO_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (h == nullptr) {
        return false;
    }
    ::WinHttpSetTimeouts(h, 8000, 10000, 15000, 30000);
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    ::WinHttpSetOption(h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));
    out_session.handle = h;
    return true;
}

struct ActiveHttpAbortState {
    std::mutex mutex;
    HINTERNET active_request{nullptr};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> cancel_download{false};

    void AbortActive() noexcept {
        HINTERNET req = nullptr;
        {
            std::scoped_lock lock(mutex);
            req = std::exchange(active_request, nullptr);
        }
        if (req != nullptr) {
            ::WinHttpCloseHandle(req);
        }
    }
};

class ActiveHttpRequestGuard final {
public:
    ActiveHttpRequestGuard(
        ActiveHttpAbortState* abort_state,
        WinHttpHandle& request,
        bool abort_on_cancel) noexcept
        : abort_state_(abort_state),
          request_(request),
          abort_on_cancel_(abort_on_cancel) {}

    ~ActiveHttpRequestGuard() noexcept { Release(); }

    ActiveHttpRequestGuard(const ActiveHttpRequestGuard&) = delete;
    ActiveHttpRequestGuard& operator=(const ActiveHttpRequestGuard&) = delete;

    [[nodiscard]] bool Bind() noexcept {
        if (!abort_state_ || !request_) {
            return static_cast<bool>(request_);
        }
        bool abort_now = false;
        {
            std::scoped_lock lock(abort_state_->mutex);
            if (abort_state_->shutting_down.load(std::memory_order_acquire) ||
                (abort_on_cancel_ && abort_state_->cancel_download.load(std::memory_order_acquire))) {
                abort_now = true;
            } else {
                abort_state_->active_request = request_.handle;
                bound_ = true;
            }
        }
        if (abort_now) {
            ::WinHttpCloseHandle(request_.handle);
            request_.handle = nullptr;
            return false;
        }
        return true;
    }

    void Release() noexcept {
        if (!bound_ || !abort_state_) {
            return;
        }
        std::scoped_lock lock(abort_state_->mutex);
        if (abort_state_->active_request == request_.handle) {
            abort_state_->active_request = nullptr;
        } else {
            // Closed concurrently by AbortActive(); prevent double-close in ~WinHttpHandle
            request_.handle = nullptr;
        }
        bound_ = false;
    }

private:
    ActiveHttpAbortState* abort_state_{nullptr};
    WinHttpHandle& request_;
    bool abort_on_cancel_{false};
    bool bound_{false};
};

[[nodiscard]] bool SendHttpsGetOnce(
    HINTERNET session,
    std::wstring_view url,
    std::wstring_view extra_headers,
    WinHttpHandle& out_connect,
    WinHttpHandle& out_request,
    DWORD& out_status_code,
    uint64_t& out_content_length,
    ActiveHttpAbortState* abort_state,
    bool abort_on_cancel,
    DWORD& out_last_error) {
    out_status_code = 0;
    out_content_length = 0;
    out_last_error = ERROR_SUCCESS;

    if (!url.starts_with(L"https://")) {
        return false;
    }

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!::WinHttpCrackUrl(url.data(), static_cast<DWORD>(url.size()), 0, &uc)) {
        out_last_error = ::GetLastError();
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTPS || uc.dwHostNameLength == 0) {
        return false;
    }

    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path;
    if (uc.dwUrlPathLength > 0) {
        path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        path = L"/";
    }
    if (uc.dwExtraInfoLength > 0) {
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    out_connect.handle = ::WinHttpConnect(session, host.c_str(), uc.nPort, 0);
    if (!out_connect) {
        out_last_error = ::GetLastError();
        return false;
    }

    out_request.handle = ::WinHttpOpenRequest(
        out_connect.handle,
        L"GET",
        path.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE);
    if (!out_request) {
        out_last_error = ::GetLastError();
        return false;
    }

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    ::WinHttpSetOption(
        out_request.handle,
        WINHTTP_OPTION_REDIRECT_POLICY,
        &redirect_policy,
        sizeof(redirect_policy));

    ActiveHttpRequestGuard req_guard(abort_state, out_request, abort_on_cancel);
    if (!req_guard.Bind()) {
        out_last_error = ERROR_OPERATION_ABORTED;
        return false;
    }

    LPCWSTR hdr_ptr = extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.data();
    const DWORD hdr_len = extra_headers.empty() ? 0 : static_cast<DWORD>(extra_headers.size());

    if (!::WinHttpSendRequest(
            out_request.handle, hdr_ptr, hdr_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        out_last_error = ::GetLastError();
        return false;
    }
    if (!::WinHttpReceiveResponse(out_request.handle, nullptr)) {
        out_last_error = ::GetLastError();
        return false;
    }

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (!::WinHttpQueryHeaders(
            out_request.handle,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &status_sz,
            WINHTTP_NO_HEADER_INDEX)) {
        out_last_error = ::GetLastError();
        return false;
    }
    out_status_code = status;

    wchar_t len_buf[64]{};
    DWORD len_sz = sizeof(len_buf);
    if (::WinHttpQueryHeaders(
            out_request.handle,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            len_buf,
            &len_sz,
            WINHTTP_NO_HEADER_INDEX)) {
        out_content_length = ::_wcstoui64(len_buf, nullptr, 10);
    }
    return true;
}

[[nodiscard]] bool OpenAndSendHttpsGet(
    std::wstring_view url,
    std::wstring_view extra_headers,
    WinHttpHandle& out_session,
    WinHttpHandle& out_connect,
    WinHttpHandle& out_request,
    DWORD& out_status_code,
    uint64_t& out_content_length,
    ActiveHttpAbortState* abort_state,
    bool abort_on_cancel) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool use_auto_proxy = (attempt == 0);
        WinHttpHandle session;
        WinHttpHandle connect;
        WinHttpHandle request;
        if (!OpenWinHttpSession(session, use_auto_proxy)) {
            if (use_auto_proxy) {
                continue;
            }
            return false;
        }
        DWORD last_err = ERROR_SUCCESS;
        if (SendHttpsGetOnce(
                session.handle,
                url,
                extra_headers,
                connect,
                request,
                out_status_code,
                out_content_length,
                abort_state,
                abort_on_cancel,
                last_err)) {
            out_session.handle = std::exchange(session.handle, nullptr);
            out_connect.handle = std::exchange(connect.handle, nullptr);
            out_request.handle = std::exchange(request.handle, nullptr);
            return true;
        }
        if (use_auto_proxy && IsAutoProxyError(last_err)) {
            continue;
        }
        return false;
    }
    return false;
}

[[nodiscard]] bool FetchHttpsText(
    std::wstring_view url,
    std::wstring_view extra_headers,
    uint64_t max_bytes,
    DWORD& out_status_code,
    std::string& out_body,
    ActiveHttpAbortState* abort_state,
    bool abort_on_cancel) {
    out_body.clear();
    out_status_code = 0;

    WinHttpHandle session;
    WinHttpHandle connect;
    WinHttpHandle request;
    uint64_t content_len = 0;
    if (!OpenAndSendHttpsGet(
            url, extra_headers, session, connect, request, out_status_code, content_len, abort_state, abort_on_cancel)) {
        return false;
    }
    if (out_status_code != HTTP_STATUS_OK) {
        return false;
    }
    if (content_len > max_bytes) {
        return false;
    }
    if (content_len > 0) {
        out_body.reserve(static_cast<size_t>(content_len));
    }

    ActiveHttpRequestGuard read_guard(abort_state, request, abort_on_cancel);
    if (!read_guard.Bind()) {
        return false;
    }

    std::array<char, 16384> buf{};
    while (true) {
        DWORD bytes_read = 0;
        if (!::WinHttpReadData(
                request.handle, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read)) {
            return false;
        }
        if (bytes_read == 0) {
            break;
        }
        if (out_body.size() + bytes_read > max_bytes) {
            return false;
        }
        out_body.append(buf.data(), bytes_read);
    }
    if (content_len > 0 && out_body.size() != content_len) {
        out_body.clear();
        return false;
    }
    return true;
}

// ============================================================================
// SHA-256 Verification & File Helpers
// ============================================================================

[[nodiscard]] std::string ComputeFileSha256Hex(const std::filesystem::path& file_path) {
    HANDLE hFile = INVALID_HANDLE_VALUE;
    uint64_t file_size = 0;
    if (!update_security::SafeOpenRegularFileNoReparse(
            file_path.c_str(), update_security::kMaxUpdateZipBytes, hFile, file_size)) {
        return {};
    }
    std::string hex = update_security::ComputeFileHandleSha256Hex(hFile, update_security::kMaxUpdateZipBytes);
    ::CloseHandle(hFile);
    return hex;
}

[[nodiscard]] std::filesystem::path GetUpdatesRootDir() {
    PWSTR local_app_data = nullptr;
    std::filesystem::path base;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &local_app_data)) &&
        local_app_data != nullptr) {
        base = std::filesystem::path(local_app_data);
        ::CoTaskMemFree(local_app_data);
    } else {
        wchar_t env_buf[MAX_PATH]{};
        const DWORD n = ::GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            base = std::filesystem::path(std::wstring_view(env_buf, n));
        }
    }
    if (base.empty()) {
        return {};
    }
    return base / L"LiteShell" / L"updates";
}

[[nodiscard]] bool WriteBytesAtomically(
    const std::filesystem::path& target_path,
    std::string_view data) {
    std::error_code ec;
    const std::filesystem::path part_path = target_path.wstring() + L".part";
    std::filesystem::remove(part_path, ec);
    {
        std::ofstream out(part_path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            return false;
        }
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::filesystem::remove(part_path, ec);
            return false;
        }
    }
    ec.clear();
    std::filesystem::remove(target_path, ec);
    ec.clear();
    std::filesystem::rename(part_path, target_path, ec);
    if (ec) {
        std::filesystem::remove(part_path, ec);
        return false;
    }
    return true;
}

[[nodiscard]] std::filesystem::path ResolveInstalledSetupExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            break;
        }
        if (buf.size() >= 32768) {
            return {};
        }
        buf.resize(buf.size() * 2, L'\0');
    }
    const std::filesystem::path host_dir = std::filesystem::path(buf).parent_path();
    if (host_dir.empty()) {
        return {};
    }
    const std::filesystem::path setup_exe = host_dir / L"LiteShell.Setup.exe";
    const DWORD attrs = ::GetFileAttributesW(setup_exe.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        return {};
    }
    return setup_exe;
}

[[nodiscard]] std::wstring QuoteCommandLineArg(std::wstring_view arg) {
    const bool needs_quotes =
        arg.empty() || arg.find_first_of(L" \t\n\v\"") != std::wstring_view::npos;
    if (!needs_quotes) {
        return std::wstring(arg);
    }
    std::wstring out;
    out.reserve(arg.size() + 4);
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

[[nodiscard]] std::string TryWideToAscii(std::wstring_view ws) {
    std::string out;
    out.reserve(ws.size());
    for (wchar_t ch : ws) {
        if (ch < 0x20 || ch > 0x7E) {
            return {};
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

} // namespace

struct UpdateService::SharedState {
    mutable std::mutex mutex;
    UpdateSnapshot snapshot{};
    StateChangedCallback state_changed_cb;
    ActiveHttpAbortState http_abort{};
    bool check_succeeded_this_session = false;

    void NotifyStateChanged(const UpdateSnapshot& snap) {
        StateChangedCallback cb;
        {
            std::scoped_lock lock(mutex);
            if (http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            cb = state_changed_cb;
        }
        if (cb && !http_abort.shutting_down.load(std::memory_order_acquire)) {
            cb(snap);
        }
    }

    static void RunCheckWorker(const std::shared_ptr<SharedState>& state, bool is_auto);
    static void StartCheck(const std::shared_ptr<SharedState>& state, bool is_auto);
    static void RunDownloadWorker(
        const std::shared_ptr<SharedState>& state,
        std::string target_version,
        std::string download_url,
        std::string sha256_url,
        std::string sig_url,
        uint64_t expected_size);
};

void UpdateService::SharedState::RunCheckWorker(
    const std::shared_ptr<UpdateService::SharedState>& state,
    bool is_auto) {
    try {
        DWORD status_code = 0;
        std::string body;
        const std::wstring_view headers =
            L"Accept: application/vnd.github+json\r\n"
            L"X-GitHub-Api-Version: 2022-11-28\r\n";

        const bool fetched = FetchHttpsText(
            kGithubApiLatestUrl,
            headers,
            kMaxApiResponseBytes,
            status_code,
            body,
            &state->http_abort,
            false);

        if (state->http_abort.shutting_down.load(std::memory_order_acquire)) {
            return;
        }

        auto commit_error = [&](UpdateErrorKind err) {
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.last_check_was_auto = is_auto;
                if (is_auto) {
                    state->snapshot.state = UpdateState::Idle;
                    state->snapshot.error = UpdateErrorKind::None;
                } else {
                    state->snapshot.state = UpdateState::Error;
                    state->snapshot.error = err;
                    state->snapshot.download_url.clear();
                    state->snapshot.sha256_url.clear();
                    state->snapshot.sig_url.clear();
                    if (state->snapshot.latest_version != state->snapshot.current_version) {
                        state->snapshot.release_notes_zh.clear();
                        state->snapshot.release_notes_en.clear();
                        state->snapshot.release_url.clear();
                    }
                    state->snapshot.expected_size = 0;
                    state->snapshot.update_package_dir.clear();
                }
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        };

        if (!fetched) {
            if (status_code == 403 || status_code == 429) {
                commit_error(UpdateErrorKind::RateLimited);
            } else {
                commit_error(UpdateErrorKind::NetworkFailed);
            }
            return;
        }

        GithubReleaseInfo rel{};
        if (!ParseGithubLatestReleaseJson(body, rel) || rel.draft || rel.prerelease) {
            commit_error(UpdateErrorKind::NetworkFailed);
            return;
        }

        const std::string latest_norm = update_security::NormalizeSemVerString(rel.tag_name);
        if (latest_norm.empty()) {
            commit_error(UpdateErrorKind::NetworkFailed);
            return;
        }

        const std::string current_ver = UpdateService::GetCurrentVersionString();
        if (!UpdateService::IsNewerVersion(latest_norm, current_ver)) {
            std::string cur_notes_zh;
            std::string cur_notes_en;
            std::string cur_release_url;
            const bool matched_current = (latest_norm == current_ver);
            if (matched_current) {
                ParseBilingualReleaseNotes(rel.body, latest_norm, cur_notes_zh, cur_notes_en);
                if (rel.html_url.starts_with("https://github.com/")) {
                    cur_release_url = rel.html_url;
                }
                SaveReleaseNotesCache(current_ver, cur_notes_zh, cur_notes_en, cur_release_url);
            }

            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->check_succeeded_this_session = true;
                state->snapshot.last_check_was_auto = is_auto;
                state->snapshot.download_url.clear();
                state->snapshot.sha256_url.clear();
                state->snapshot.sig_url.clear();
                if (matched_current) {
                    state->snapshot.latest_version = latest_norm;
                    state->snapshot.release_notes_zh = std::move(cur_notes_zh);
                    state->snapshot.release_notes_en = std::move(cur_notes_en);
                    state->snapshot.release_url = std::move(cur_release_url);
                } else if (state->snapshot.latest_version != current_ver) {
                    state->snapshot.latest_version = latest_norm;
                    state->snapshot.release_notes_zh.clear();
                    state->snapshot.release_notes_en.clear();
                    state->snapshot.release_url.clear();
                }
                state->snapshot.expected_size = 0;
                state->snapshot.update_package_dir.clear();
                state->snapshot.deploy_launched = false;
                state->snapshot.error = UpdateErrorKind::None;
                state->snapshot.state = UpdateState::UpToDate;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
            return;
        }

        const std::string target_asset_lower = WideToLowerAscii(UpdateService::GetTargetAssetFileName());
        std::string matched_url;
        uint64_t matched_size = 0;
        std::string sha256_url;
        std::string sig_url;

        for (const auto& asset : rel.assets) {
            const std::string name_lower = WideToLowerAscii(asset.name);
            if (name_lower == target_asset_lower) {
                matched_url = asset.download_url;
                matched_size = asset.size;
            } else if (name_lower == "sha256sums.txt") {
                sha256_url = asset.download_url;
            } else if (name_lower == "sha256sums.txt.sig") {
                sig_url = asset.download_url;
            }
        }

        if (matched_url.empty() || !matched_url.starts_with("https://") ||
            sha256_url.empty() || !sha256_url.starts_with("https://") ||
            sig_url.empty() || !sig_url.starts_with("https://")) {
            commit_error(UpdateErrorKind::NoMatchingAsset);
            return;
        }

        std::string release_notes_zh;
        std::string release_notes_en;
        ParseBilingualReleaseNotes(rel.body, latest_norm, release_notes_zh, release_notes_en);
        std::string release_url =
            rel.html_url.starts_with("https://github.com/") ? rel.html_url : std::string{};
        SaveReleaseNotesCache(latest_norm, release_notes_zh, release_notes_en, release_url);

        // Reuse cached ZIP package only after full cryptographic signature, version, and SHA-256 verification.
        // Never trust or reuse pre-extracted scripts under %LOCALAPPDATA%.
        const auto updates_root = GetUpdatesRootDir();
        if (!updates_root.empty()) {
            const auto version_dir = updates_root / ("v" + latest_norm);
            std::error_code ec;
            const auto legacy_extract = version_dir / L"extracted";
            if (std::filesystem::exists(legacy_extract, ec)) {
                std::filesystem::remove_all(legacy_extract, ec);
            }
            std::string verified_ver;
            std::string verified_sha;
            if (std::filesystem::is_directory(version_dir, ec) &&
                update_security::VerifyUpdatePackageDirectory(
                    version_dir.wstring(), current_ver, latest_norm, verified_ver, verified_sha)) {
                UpdateSnapshot snap;
                {
                    std::scoped_lock lock(state->mutex);
                    state->check_succeeded_this_session = true;
                    state->snapshot.last_check_was_auto = is_auto;
                    state->snapshot.latest_version = latest_norm;
                    state->snapshot.download_url = matched_url;
                    state->snapshot.sha256_url = sha256_url;
                    state->snapshot.sig_url = sig_url;
                    state->snapshot.release_notes_zh = std::move(release_notes_zh);
                    state->snapshot.release_notes_en = std::move(release_notes_en);
                    state->snapshot.release_url = std::move(release_url);
                    state->snapshot.expected_size = matched_size;
                    state->snapshot.downloaded_bytes = matched_size;
                    state->snapshot.total_bytes = matched_size;
                    state->snapshot.update_package_dir = version_dir;
                    state->snapshot.deploy_launched = false;
                    state->snapshot.error = UpdateErrorKind::None;
                    state->snapshot.state = UpdateState::ReadyToDeploy;
                    snap = state->snapshot;
                }
                state->NotifyStateChanged(snap);
                return;
            }
        }

        UpdateSnapshot snap;
        {
            std::scoped_lock lock(state->mutex);
            state->check_succeeded_this_session = true;
            state->snapshot.last_check_was_auto = is_auto;
            state->snapshot.latest_version = latest_norm;
            state->snapshot.download_url = std::move(matched_url);
            state->snapshot.sha256_url = std::move(sha256_url);
            state->snapshot.sig_url = std::move(sig_url);
            state->snapshot.release_notes_zh = std::move(release_notes_zh);
            state->snapshot.release_notes_en = std::move(release_notes_en);
            state->snapshot.release_url = std::move(release_url);
            state->snapshot.expected_size = matched_size;
            state->snapshot.downloaded_bytes = 0;
            state->snapshot.total_bytes = matched_size;
            state->snapshot.update_package_dir.clear();
            state->snapshot.deploy_launched = false;
            state->snapshot.error = UpdateErrorKind::None;
            state->snapshot.state = UpdateState::Available;
            snap = state->snapshot;
        }
        state->NotifyStateChanged(snap);
    } catch (...) {
    }
}

void UpdateService::SharedState::StartCheck(
    const std::shared_ptr<UpdateService::SharedState>& state,
    bool is_auto) {
    if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
        return;
    }
    UpdateSnapshot snap;
    {
        std::scoped_lock lock(state->mutex);
        if (state->snapshot.state == UpdateState::Checking ||
            state->snapshot.state == UpdateState::Downloading ||
            state->snapshot.state == UpdateState::Extracting) {
            return;
        }
        // Silent startup auto-check should not repeat a successful check or overwrite an available/ready update
        if (is_auto &&
            (state->check_succeeded_this_session ||
             state->snapshot.state == UpdateState::Available ||
             state->snapshot.state == UpdateState::ReadyToDeploy)) {
            return;
        }
        state->snapshot.state = UpdateState::Checking;
        state->snapshot.error = UpdateErrorKind::None;
        state->snapshot.last_check_was_auto = is_auto;
        snap = state->snapshot;
    }
    state->NotifyStateChanged(snap);

    std::thread([state, is_auto]() {
        RunCheckWorker(state, is_auto);
    }).detach();
}

void UpdateService::SharedState::RunDownloadWorker(
    const std::shared_ptr<UpdateService::SharedState>& state,
    std::string target_version,
    std::string download_url,
    std::string sha256_url,
    std::string sig_url,
    uint64_t expected_size) {
    try {
        auto is_stopped = [&]() noexcept {
            return state->http_abort.shutting_down.load(std::memory_order_acquire) ||
                   state->http_abort.cancel_download.load(std::memory_order_acquire);
        };

        auto finish_cancelled = [&]() {
            if (state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.state = UpdateState::Available;
                state->snapshot.error = UpdateErrorKind::None;
                state->snapshot.downloaded_bytes = 0;
                state->snapshot.total_bytes = state->snapshot.expected_size;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        };

        auto finish_error = [&](UpdateErrorKind err) {
            if (state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            if (state->http_abort.cancel_download.load(std::memory_order_acquire)) {
                finish_cancelled();
                return;
            }
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.state = UpdateState::Error;
                state->snapshot.error = err;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        };

        const auto updates_root = GetUpdatesRootDir();
        if (updates_root.empty()) {
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        const std::string asset_name(UpdateService::GetTargetAssetFileName());
        const auto version_dir = updates_root / ("v" + target_version);
        const auto zip_part_path = version_dir / (asset_name + ".part");
        const auto zip_path = version_dir / asset_name;
        const auto manifest_path = version_dir / update_security::kManifestFileNameW;
        const auto sig_path = version_dir / update_security::kSignatureFileNameW;
        const auto legacy_extract_dir = version_dir / L"extracted";
        const auto legacy_extract_tmp_dir = version_dir / L"extracted.tmp";

        std::error_code ec;
        std::filesystem::create_directories(version_dir, ec);
        if (ec) {
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }
        std::filesystem::remove(zip_part_path, ec);

        // 1. Stream download ZIP over HTTPS via WinHTTP
        WinHttpHandle session;
        WinHttpHandle connect;
        WinHttpHandle request;
        DWORD status_code = 0;
        uint64_t content_len = 0;
        if (!OpenAndSendHttpsGet(
                Utf8ToWide(download_url),
                L"",
                session,
                connect,
                request,
                status_code,
                content_len,
                &state->http_abort,
                true) ||
            status_code != HTTP_STATUS_OK) {
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        const uint64_t total_expected = (content_len > 0) ? content_len : expected_size;
        if (total_expected > update_security::kMaxUpdateZipBytes) {
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        {
            std::ofstream out(zip_part_path, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                finish_error(UpdateErrorKind::DownloadFailed);
                return;
            }

            ActiveHttpRequestGuard read_guard(&state->http_abort, request, true);
            if (!read_guard.Bind()) {
                out.close();
                std::filesystem::remove(zip_part_path, ec);
                finish_cancelled();
                return;
            }

            std::array<char, 65536> buf{};
            uint64_t downloaded = 0;
            uint64_t last_notify_ms = 0;

            while (true) {
                if (is_stopped()) {
                    out.close();
                    std::filesystem::remove(zip_part_path, ec);
                    finish_cancelled();
                    return;
                }

                DWORD bytes_read = 0;
                if (!::WinHttpReadData(
                        request.handle, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read)) {
                    out.close();
                    std::filesystem::remove(zip_part_path, ec);
                    finish_error(UpdateErrorKind::DownloadFailed);
                    return;
                }
                if (bytes_read == 0) {
                    break;
                }
                downloaded += bytes_read;
                if (downloaded > update_security::kMaxUpdateZipBytes) {
                    out.close();
                    std::filesystem::remove(zip_part_path, ec);
                    finish_error(UpdateErrorKind::DownloadFailed);
                    return;
                }
                out.write(buf.data(), static_cast<std::streamsize>(bytes_read));
                if (!out.good()) {
                    out.close();
                    std::filesystem::remove(zip_part_path, ec);
                    finish_error(UpdateErrorKind::DownloadFailed);
                    return;
                }

                const uint64_t now_ms = ::GetTickCount64();
                if (now_ms - last_notify_ms >= 100 || (total_expected > 0 && downloaded >= total_expected)) {
                    last_notify_ms = now_ms;
                    if (is_stopped()) {
                        out.close();
                        std::filesystem::remove(zip_part_path, ec);
                        finish_cancelled();
                        return;
                    }
                    UpdateSnapshot snap;
                    {
                        std::scoped_lock lock(state->mutex);
                        state->snapshot.downloaded_bytes = downloaded;
                        state->snapshot.total_bytes = total_expected;
                        snap = state->snapshot;
                    }
                    state->NotifyStateChanged(snap);
                }
            }

            out.flush();
            if (!out.good() || downloaded == 0 ||
                (expected_size > 0 && downloaded != expected_size) ||
                (content_len > 0 && downloaded != content_len)) {
                out.close();
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::DownloadFailed);
                return;
            }
        }

        if (is_stopped()) {
            std::filesystem::remove(zip_part_path, ec);
            finish_cancelled();
            return;
        }

        // Move into verification/extraction phase
        {
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.state = UpdateState::Extracting;
                state->snapshot.downloaded_bytes =
                    (total_expected > 0) ? total_expected : state->snapshot.downloaded_bytes;
                state->snapshot.total_bytes = total_expected;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        }

        // 2. Fail-closed pinned RSA-3072 PSS signature + version + SHA-256 verification
        if (sha256_url.empty() || !sha256_url.starts_with("https://") ||
            sig_url.empty() || !sig_url.starts_with("https://")) {
            std::filesystem::remove(zip_part_path, ec);
            finish_error(UpdateErrorKind::ChecksumMismatch);
            return;
        }
        std::string sums_body;
        std::string sig_body;
        {
            DWORD sums_status = 0;
            DWORD sig_status = 0;
            if (!FetchHttpsText(
                    Utf8ToWide(sha256_url),
                    L"",
                    update_security::kMaxManifestBytes,
                    sums_status,
                    sums_body,
                    &state->http_abort,
                    true) ||
                !FetchHttpsText(
                    Utf8ToWide(sig_url),
                    L"",
                    update_security::kMaxSignatureBytes,
                    sig_status,
                    sig_body,
                    &state->http_abort,
                    true)) {
                std::filesystem::remove(zip_part_path, ec);
                if (is_stopped()) {
                    finish_cancelled();
                } else {
                    finish_error(UpdateErrorKind::ChecksumMismatch);
                }
                return;
            }

            const std::span<const uint8_t> manifest_span(
                reinterpret_cast<const uint8_t*>(sums_body.data()), sums_body.size());
            const std::span<const uint8_t> sig_span(
                reinterpret_cast<const uint8_t*>(sig_body.data()), sig_body.size());
            if (!update_security::VerifyPinnedManifestSignature(manifest_span, sig_span)) {
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::ChecksumMismatch);
                return;
            }

            std::string signed_version;
            std::string expected_hex;
            if (!update_security::ParseSignedManifest(sums_body, asset_name, signed_version, expected_hex)) {
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::ChecksumMismatch);
                return;
            }

            const std::string target_norm = update_security::NormalizeSemVerString(target_version);
            const std::string cur_ver = UpdateService::GetCurrentVersionString();
            if (target_norm.empty() || signed_version != target_norm ||
                !UpdateService::IsNewerVersion(signed_version, cur_ver)) {
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::ChecksumMismatch);
                return;
            }

            const std::string actual_hex = ComputeFileSha256Hex(zip_part_path);
            if (actual_hex.empty() || actual_hex != expected_hex) {
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::ChecksumMismatch);
                return;
            }
        }

        if (is_stopped()) {
            std::filesystem::remove(zip_part_path, ec);
            finish_cancelled();
            return;
        }

        // Remove any legacy extracted folders; extraction now happens strictly inside
        // the elevated Admin-only staging folder under %ProgramFiles%\LiteShell.
        std::filesystem::remove_all(legacy_extract_dir, ec);
        std::filesystem::remove_all(legacy_extract_tmp_dir, ec);

        if (!WriteBytesAtomically(manifest_path, sums_body) ||
            !WriteBytesAtomically(sig_path, sig_body)) {
            std::filesystem::remove(zip_part_path, ec);
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        std::filesystem::remove(zip_path, ec);
        ec.clear();
        std::filesystem::rename(zip_part_path, zip_path, ec);
        if (ec) {
            std::filesystem::remove(zip_part_path, ec);
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        if (state->http_abort.shutting_down.load(std::memory_order_acquire)) {
            return;
        }

        UpdateSnapshot snap;
        {
            std::scoped_lock lock(state->mutex);
            state->snapshot.state = UpdateState::ReadyToDeploy;
            state->snapshot.error = UpdateErrorKind::None;
            state->snapshot.deploy_launched = false;
            state->snapshot.update_package_dir = version_dir;
            snap = state->snapshot;
        }
        state->NotifyStateChanged(snap);
    } catch (...) {
    }
}

UpdateService::UpdateService()
    : state_(std::make_shared<SharedState>()) {
    state_->snapshot.current_version = GetCurrentVersionString();
}

UpdateService::~UpdateService() {
    Shutdown();
}

void UpdateService::SetStateChangedCallback(StateChangedCallback cb) {
    std::scoped_lock lock(state_->mutex);
    state_->state_changed_cb = std::move(cb);
}

void UpdateService::Shutdown() noexcept {
    if (!state_) {
        return;
    }
    state_->http_abort.shutting_down.store(true, std::memory_order_release);
    state_->http_abort.cancel_download.store(true, std::memory_order_release);
    state_->http_abort.AbortActive();
    std::scoped_lock lock(state_->mutex);
    state_->state_changed_cb = nullptr;
}

std::string UpdateService::GetCurrentVersionString() {
    std::string norm = update_security::NormalizeSemVerString(LITESHELL_VERSION_STR);
    if (norm.empty()) {
        return "1.0.0";
    }
    return norm;
}

std::string_view UpdateService::GetTargetAssetFileName() noexcept {
    return update_security::GetNativeTargetAssetFileName();
}

bool UpdateService::IsNewerVersion(std::string_view candidate, std::string_view current) noexcept {
    return update_security::IsStrictlyNewerSemVer(candidate, current);
}

UpdateSnapshot UpdateService::GetSnapshot() const {
    std::scoped_lock lock(state_->mutex);
    return state_->snapshot;
}

void UpdateService::CleanupStaleUpdatesAsync() {
    auto state = state_;
    std::thread([state]() {
        try {
            if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            const auto updates_root = GetUpdatesRootDir();
            if (updates_root.empty()) {
                return;
            }
            std::error_code ec;
            if (!std::filesystem::exists(updates_root, ec)) {
                return;
            }
            const std::string cur_ver = GetCurrentVersionString();
            for (const auto& entry : std::filesystem::directory_iterator(updates_root, ec)) {
                if (state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                    return;
                }
                const std::string name = TryWideToAscii(entry.path().filename().wstring());
                if (name.empty() || !IsNewerVersion(name, cur_ver)) {
                    std::filesystem::remove_all(entry.path(), ec);
                }
            }
        } catch (...) {
        }
    }).detach();
}

void UpdateService::InitializeStartupState(
    uint32_t notify_delay_ms,
    bool allow_auto_check,
    std::function<void(const std::string&)> on_updated) {
    const std::string cur_ver = GetCurrentVersionString();
    bool just_updated = false;
    bool has_cached_notes = false;
    CachedReleaseNotes cur_notes{};
    {
        std::scoped_lock lock(GetUpdateStateFileMutex());
        UpdateStateCache st{};
        const UpdateStateLoadStatus load_status = LoadUpdateStateCacheUnlocked(st);
        if (load_status != UpdateStateLoadStatus::ReadError) {
            just_updated = !st.last_seen_version.empty() &&
                           IsNewerVersion(cur_ver, st.last_seen_version);
            if (const auto it = st.releases.find(cur_ver); it != st.releases.end()) {
                cur_notes = it->second;
                has_cached_notes = !cur_notes.release_notes_zh.empty() ||
                                   !cur_notes.release_notes_en.empty() ||
                                   !cur_notes.release_url.empty();
            }
            bool dirty = (load_status != UpdateStateLoadStatus::Ok) ||
                         (st.last_seen_version != cur_ver);
            st.last_seen_version = cur_ver;
            for (auto it = st.releases.begin(); it != st.releases.end();) {
                if (IsNewerVersion(cur_ver, it->first)) {
                    it = st.releases.erase(it);
                    dirty = true;
                } else {
                    ++it;
                }
            }
            if (dirty) {
                SaveUpdateStateCacheUnlocked(st);
            }
        }
    }

    if (has_cached_notes || just_updated) {
        UpdateSnapshot snap;
        {
            std::scoped_lock lock(state_->mutex);
            if (has_cached_notes) {
                state_->snapshot.latest_version = cur_ver;
                state_->snapshot.release_notes_zh = cur_notes.release_notes_zh;
                state_->snapshot.release_notes_en = cur_notes.release_notes_en;
                state_->snapshot.release_url = cur_notes.release_url;
            }
            if (just_updated && state_->snapshot.state == UpdateState::Idle) {
                state_->snapshot.state = UpdateState::UpToDate;
            }
            snap = state_->snapshot;
        }
        state_->NotifyStateChanged(snap);
    }

    if (!just_updated) {
        return;
    }

    if (!has_cached_notes && allow_auto_check) {
        CheckForUpdatesAsync(true);
    }

    if (!on_updated) {
        return;
    }

    auto state = state_;
    std::thread([state, notify_delay_ms, cur_ver, cb = std::move(on_updated)]() {
        try {
            constexpr uint32_t kStepMs = 200;
            uint32_t elapsed = 0;
            while (elapsed < notify_delay_ms) {
                if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                    return;
                }
                const uint32_t sleep_ms = (std::min)(kStepMs, notify_delay_ms - elapsed);
                ::Sleep(sleep_ms);
                elapsed += sleep_ms;
            }
            if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            cb(cur_ver);
        } catch (...) {
        }
    }).detach();
}

void UpdateService::ScheduleAutoCheck(uint32_t delay_ms, std::function<bool()> should_run_cb) {
    auto state = state_;
    std::thread([state, delay_ms, should_run = std::move(should_run_cb)]() {
        try {
            constexpr uint32_t kSliceMs = 250;
            uint32_t elapsed = 0;
            while (elapsed < delay_ms) {
                if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                    return;
                }
                const uint32_t step = (std::min)(kSliceMs, delay_ms - elapsed);
                ::Sleep(step);
                elapsed += step;
            }
            if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            if (should_run && !should_run()) {
                return;
            }
            SharedState::StartCheck(state, true);
        } catch (...) {
        }
    }).detach();
}

void UpdateService::CheckForUpdatesAsync(bool is_auto) {
    SharedState::StartCheck(state_, is_auto);
}

void UpdateService::StartDownloadAsync() {
    std::string target_version;
    std::string download_url;
    std::string sha256_url;
    std::string sig_url;
    uint64_t expected_size = 0;
    UpdateSnapshot snap;

    {
        std::scoped_lock lock(state_->mutex);
        if (state_->snapshot.state != UpdateState::Available &&
            !(state_->snapshot.state == UpdateState::Error && !state_->snapshot.download_url.empty())) {
            return;
        }
        state_->http_abort.cancel_download.store(false, std::memory_order_release);
        state_->snapshot.state = UpdateState::Downloading;
        state_->snapshot.error = UpdateErrorKind::None;
        state_->snapshot.last_check_was_auto = false;
        state_->snapshot.deploy_launched = false;
        state_->snapshot.downloaded_bytes = 0;
        state_->snapshot.total_bytes = state_->snapshot.expected_size;
        state_->snapshot.update_package_dir.clear();
        target_version = state_->snapshot.latest_version;
        download_url = state_->snapshot.download_url;
        sha256_url = state_->snapshot.sha256_url;
        sig_url = state_->snapshot.sig_url;
        expected_size = state_->snapshot.expected_size;
        snap = state_->snapshot;
    }
    state_->NotifyStateChanged(snap);

    auto state = state_;
    std::thread([state,
                 target_version = std::move(target_version),
                 download_url = std::move(download_url),
                 sha256_url = std::move(sha256_url),
                 sig_url = std::move(sig_url),
                 expected_size]() mutable {
        SharedState::RunDownloadWorker(
            state,
            std::move(target_version),
            std::move(download_url),
            std::move(sha256_url),
            std::move(sig_url),
            expected_size);
    }).detach();
}

void UpdateService::CancelDownload() noexcept {
    if (!state_) {
        return;
    }
    state_->http_abort.cancel_download.store(true, std::memory_order_release);
    state_->http_abort.AbortActive();
}

void UpdateService::DeleteDownloadedUpdateAsync() {
    if (!state_ || state_->http_abort.shutting_down.load(std::memory_order_acquire)) {
        return;
    }

    std::string target_version;
    UpdateSnapshot snap;
    {
        std::scoped_lock lock(state_->mutex);
        if (state_->snapshot.state != UpdateState::ReadyToDeploy ||
            state_->snapshot.deploy_launched) {
            return;
        }
        target_version = update_security::NormalizeSemVerString(state_->snapshot.latest_version);
        state_->snapshot.update_package_dir.clear();
        state_->snapshot.downloaded_bytes = 0;
        state_->snapshot.deploy_launched = false;
        state_->snapshot.error = UpdateErrorKind::None;
        state_->snapshot.state = state_->snapshot.download_url.empty()
            ? UpdateState::Idle
            : UpdateState::Available;
        snap = state_->snapshot;
    }

    // Atomically move aside on NTFS before detached deletion so an immediate re-download
    // cannot race with the background remove_all().
    std::filesystem::path dir_to_remove;
    if (!target_version.empty()) {
        const auto updates_root = GetUpdatesRootDir();
        if (!updates_root.empty()) {
            const auto version_dir = updates_root / ("v" + target_version);
            std::error_code ec;
            if (std::filesystem::exists(version_dir, ec)) {
                const auto staging_dir = updates_root /
                    std::format("v{}.deleting.{}", target_version, ::GetTickCount64());
                ec.clear();
                std::filesystem::rename(version_dir, staging_dir, ec);
                dir_to_remove = ec ? version_dir : staging_dir;
            }
        }
    }

    state_->NotifyStateChanged(snap);

    if (!dir_to_remove.empty()) {
        std::thread([dir = std::move(dir_to_remove)]() {
            try {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            } catch (...) {
            }
        }).detach();
    }
}

bool UpdateService::LaunchHotDeploy() {
    std::filesystem::path package_dir;
    {
        std::scoped_lock lock(state_->mutex);
        if (state_->snapshot.state != UpdateState::ReadyToDeploy ||
            state_->snapshot.update_package_dir.empty()) {
            return false;
        }
        if (state_->snapshot.deploy_launched) {
            return true;
        }
        package_dir = state_->snapshot.update_package_dir;
        state_->snapshot.deploy_launched = true;
    }

    const std::filesystem::path setup_exe = ResolveInstalledSetupExePath();
    std::error_code ec;
    if (setup_exe.empty() || !std::filesystem::is_directory(package_dir, ec)) {
        UpdateSnapshot snap;
        {
            std::scoped_lock lock(state_->mutex);
            state_->snapshot.deploy_launched = false;
            state_->snapshot.state = UpdateState::Error;
            state_->snapshot.error = setup_exe.empty()
                ? UpdateErrorKind::DeployLaunchFailed
                : UpdateErrorKind::DeployScriptMissing;
            snap = state_->snapshot;
        }
        state_->NotifyStateChanged(snap);
        return false;
    }

    wchar_t sys_dir_buf[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir_buf, MAX_PATH);
    const std::filesystem::path sys_dir =
        (sys_len > 0 && sys_len < MAX_PATH)
            ? std::filesystem::path(std::wstring_view(sys_dir_buf, sys_len))
            : std::filesystem::path(L"C:\\Windows\\System32");

    std::wstring cmd_line = QuoteCommandLineArg(setup_exe.wstring());
    cmd_line += L" --hot-update ";
    cmd_line += QuoteCommandLineArg(package_dir.wstring());

    auto state = state_;
    std::thread([state,
                 setup_exe = setup_exe.wstring(),
                 cmd_line = std::move(cmd_line),
                 sys_dir = sys_dir.wstring()]() mutable {
        auto report_result = [&](UpdateState new_state, UpdateErrorKind new_err) {
            if (!state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.deploy_launched = false;
                state->snapshot.state = new_state;
                state->snapshot.error = new_err;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        };

        HANDLE hChildProcess = nullptr;
        bool bridge_ok = false;
        DWORD bridge_err = ERROR_SUCCESS;
        uint32_t bridge_pid = 0;
        const auto bridge_status = launch_bridge::TryCreateProcessViaMediumBridge(
            cmd_line, sys_dir, SW_HIDE, bridge_ok, bridge_err, bridge_pid, false);

        if (bridge_status == launch_bridge::BridgeCallStatus::Executed) {
            if (!bridge_ok || bridge_pid == 0) {
                report_result(UpdateState::Error, UpdateErrorKind::DeployLaunchFailed);
                return;
            }
            hChildProcess = ::OpenProcess(
                SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, bridge_pid);
            if (hChildProcess == nullptr) {
                report_result(UpdateState::Error, UpdateErrorKind::DeployLaunchFailed);
                return;
            }
        } else {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;

            PROCESS_INFORMATION pi{};
            std::vector<wchar_t> mutable_cmd(cmd_line.begin(), cmd_line.end());
            mutable_cmd.push_back(L'\0');

            if (::CreateProcessW(
                    setup_exe.c_str(),
                    mutable_cmd.data(),
                    nullptr,
                    nullptr,
                    FALSE,
                    CREATE_NO_WINDOW,
                    nullptr,
                    sys_dir.c_str(),
                    &si,
                    &pi) == FALSE) {
                report_result(UpdateState::Error, UpdateErrorKind::DeployLaunchFailed);
                return;
            }
            ::CloseHandle(pi.hThread);
            hChildProcess = pi.hProcess;
        }

        ::WaitForSingleObject(hChildProcess, INFINITE);

        DWORD exit_code = 6;
        if (::GetExitCodeProcess(hChildProcess, &exit_code) == FALSE) {
            exit_code = 6;
        }
        ::CloseHandle(hChildProcess);

        if (exit_code == 0) {
            // Normal hot-upgrade terminates this Host process before reaching here; if still alive, reset flag.
            report_result(UpdateState::ReadyToDeploy, UpdateErrorKind::None);
        } else if (exit_code == 2) {
            // User canceled UAC prompt: restore ReadyToDeploy so the Update button remains usable.
            report_result(UpdateState::ReadyToDeploy, UpdateErrorKind::None);
        } else if (exit_code == 3) {
            report_result(UpdateState::Error, UpdateErrorKind::ChecksumMismatch);
        } else if (exit_code == 4) {
            report_result(UpdateState::Error, UpdateErrorKind::DeployScriptMissing);
        } else if (exit_code == 5) {
            report_result(UpdateState::Error, UpdateErrorKind::ExtractFailed);
        } else {
            report_result(UpdateState::Error, UpdateErrorKind::DeployLaunchFailed);
        }
    }).detach();
    return true;
}

} // namespace liteshell::modules
