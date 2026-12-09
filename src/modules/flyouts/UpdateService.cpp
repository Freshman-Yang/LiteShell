#include "UpdateService.h"

#include "os/system/ProcessLauncher.h"
#include "os/system/FileSystemUtils.h"

#include <bcrypt.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifndef LITESHELL_VERSION_STR
#define LITESHELL_VERSION_STR "1.0.0"
#endif

namespace liteshell::modules {

namespace {

inline constexpr std::wstring_view kGithubApiLatestUrl =
    L"https://api.github.com/repos/Freshman-Yang/LiteShell/releases/latest";

inline constexpr uint64_t kMaxApiResponseBytes = 1024ULL * 1024ULL;       // 1 MB
inline constexpr uint64_t kMaxChecksumResponseBytes = 64ULL * 1024ULL;    // 64 KB
inline constexpr uint64_t kMaxPackageDownloadBytes = 256ULL * 1024ULL * 1024ULL; // 256 MB

struct SemVer {
    uint32_t major{0};
    uint32_t minor{0};
    uint32_t patch{0};

    [[nodiscard]] bool operator>(const SemVer& rhs) const noexcept {
        return std::tie(major, minor, patch) > std::tie(rhs.major, rhs.minor, rhs.patch);
    }
};

[[nodiscard]] std::optional<SemVer> ParseSemVer(std::string_view raw) noexcept {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
        raw.remove_suffix(1);
    }
    if (!raw.empty() && (raw.front() == 'v' || raw.front() == 'V')) {
        raw.remove_prefix(1);
    }
    if (raw.empty()) {
        return std::nullopt;
    }

    std::array<uint32_t, 3> parts{0, 0, 0};
    size_t part_idx = 0;
    size_t pos = 0;
    while (pos < raw.size() && part_idx < 3) {
        if (!std::isdigit(static_cast<unsigned char>(raw[pos]))) {
            return std::nullopt;
        }
        uint64_t val = 0;
        while (pos < raw.size() && std::isdigit(static_cast<unsigned char>(raw[pos]))) {
            val = val * 10 + static_cast<uint64_t>(raw[pos] - '0');
            if (val > 999999ULL) {
                return std::nullopt;
            }
            ++pos;
        }
        parts[part_idx++] = static_cast<uint32_t>(val);
        if (pos == raw.size()) {
            break;
        }
        if (raw[pos] == '.') {
            ++pos;
            if (pos == raw.size()) {
                return std::nullopt;
            }
        } else {
            return std::nullopt;
        }
    }
    if (pos != raw.size() || part_idx < 2) {
        return std::nullopt;
    }
    return SemVer{parts[0], parts[1], parts[2]};
}

[[nodiscard]] std::string NormalizeVersionString(std::string_view raw) {
    const auto parsed = ParseSemVer(raw);
    if (!parsed.has_value()) {
        return {};
    }
    return std::format("{}.{}.{}", parsed->major, parsed->minor, parsed->patch);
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
// SHA-256 Verification & File / Archive Helpers
// ============================================================================

[[nodiscard]] std::string ParseExpectedSha256ForAsset(
    std::string_view sums_text,
    std::string_view asset_name) {
    const std::string target_lower = WideToLowerAscii(asset_name);
    size_t pos = 0;
    while (pos < sums_text.size()) {
        size_t eol = sums_text.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = sums_text.size();
        }
        std::string_view line = sums_text.substr(pos, eol - pos);
        pos = (eol < sums_text.size()) ? (eol + 1) : sums_text.size();

        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        if (line.size() < 66) {
            continue;
        }
        const std::string_view hex = line.substr(0, 64);
        bool valid_hex = true;
        for (char c : hex) {
            if (!std::isxdigit(static_cast<unsigned char>(c))) {
                valid_hex = false;
                break;
            }
        }
        if (!valid_hex) {
            continue;
        }
        std::string_view rest = line.substr(64);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '*')) {
            rest.remove_prefix(1);
        }
        // Handle optional path prefix like "./LiteShell-win-arm64.zip"
        if (const size_t slash = rest.find_last_of("/\\"); slash != std::string_view::npos) {
            rest = rest.substr(slash + 1);
        }
        if (WideToLowerAscii(rest) == target_lower) {
            return WideToLowerAscii(hex);
        }
    }
    return {};
}

[[nodiscard]] std::string ComputeFileSha256Hex(const std::filesystem::path& file_path) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    auto cleanup = [&]() noexcept {
        if (hash != nullptr) ::BCryptDestroyHash(hash);
        if (alg != nullptr) ::BCryptCloseAlgorithmProvider(alg, 0);
    };

    if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return {};
    }
    DWORD hash_len = 0;
    DWORD cb_res = 0;
    if (!BCRYPT_SUCCESS(::BCryptGetProperty(
            alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &cb_res, 0)) ||
        hash_len != 32) {
        cleanup();
        return {};
    }
    if (!BCRYPT_SUCCESS(::BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        cleanup();
        return {};
    }

    std::ifstream in(file_path, std::ios::binary);
    if (!in.is_open()) {
        cleanup();
        return {};
    }
    std::array<char, 65536> buf{};
    while (in.good()) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            if (!BCRYPT_SUCCESS(::BCryptHashData(
                    hash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(got), 0))) {
                cleanup();
                return {};
            }
        }
    }
    if (in.bad()) {
        cleanup();
        return {};
    }

    std::array<uint8_t, 32> digest{};
    if (!BCRYPT_SUCCESS(::BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0))) {
        cleanup();
        return {};
    }
    cleanup();

    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (uint8_t b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0F]);
    }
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

[[nodiscard]] bool VerifyExtractedPackageDir(
    const std::filesystem::path& extract_dir,
    std::filesystem::path& out_deploy_script) {
    std::error_code ec;
    const auto check_root = [&](const std::filesystem::path& root) -> bool {
        const auto deploy = root / L"Deploy.ps1";
        const auto host_exe = root / L"payload" / L"LiteShell.Host.exe";
        const auto watchdog_exe = root / L"payload" / L"LiteShell.Watchdog.exe";
        if (std::filesystem::is_regular_file(deploy, ec) &&
            std::filesystem::is_regular_file(host_exe, ec) &&
            std::filesystem::is_regular_file(watchdog_exe, ec)) {
            out_deploy_script = deploy;
            return true;
        }
        return false;
    };

    if (check_root(extract_dir)) {
        return true;
    }
    // Also support archives that contain a single top-level folder (e.g. LiteShell-win-arm64/)
    for (const auto& entry : std::filesystem::directory_iterator(extract_dir, ec)) {
        if (entry.is_directory(ec) && check_root(entry.path())) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool ExtractZipWithSystemTar(
    const std::filesystem::path& working_dir,
    std::wstring_view zip_rel_name,
    std::wstring_view dest_rel_name,
    const std::atomic<bool>& cancel_flag,
    const std::atomic<bool>& shutting_down) {
    wchar_t sys_dir_buf[MAX_PATH]{};
    const UINT sys_len = ::GetSystemDirectoryW(sys_dir_buf, MAX_PATH);
    const std::filesystem::path sys_dir =
        (sys_len > 0 && sys_len < MAX_PATH)
            ? std::filesystem::path(std::wstring_view(sys_dir_buf, sys_len))
            : std::filesystem::path(L"C:\\Windows\\System32");

    std::filesystem::path tar_exe = sys_dir / L"tar.exe";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(tar_exe, ec)) {
        return false;
    }

    // Use working_dir + ASCII relative names to avoid ANSI argv path issues in System32\tar.exe.
    std::wstring cmd = L"\"";
    cmd += tar_exe.wstring();
    cmd += L"\" -xf \"";
    cmd += zip_rel_name;
    cmd += L"\" -C \"";
    cmd += dest_rel_name;
    cmd += L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(
            tar_exe.c_str(),
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            working_dir.c_str(),
            &si,
            &pi)) {
        return false;
    }

    bool ok = false;
    const uint64_t deadline_ms = ::GetTickCount64() + 60000ULL;
    while (true) {
        if (cancel_flag.load(std::memory_order_acquire) ||
            shutting_down.load(std::memory_order_acquire)) {
            ::TerminateProcess(pi.hProcess, 1);
            ::WaitForSingleObject(pi.hProcess, 3000);
            break;
        }
        const DWORD wr = ::WaitForSingleObject(pi.hProcess, 150);
        if (wr == WAIT_OBJECT_0) {
            DWORD exit_code = 1;
            if (::GetExitCodeProcess(pi.hProcess, &exit_code) && exit_code == 0) {
                ok = true;
            }
            break;
        }
        if (::GetTickCount64() >= deadline_ms) {
            ::TerminateProcess(pi.hProcess, 1);
            ::WaitForSingleObject(pi.hProcess, 3000);
            break;
        }
    }

    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return ok;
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
                    state->snapshot.release_notes_zh.clear();
                    state->snapshot.release_notes_en.clear();
                    state->snapshot.release_url.clear();
                    state->snapshot.expected_size = 0;
                    state->snapshot.deploy_script_path.clear();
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

        const std::string latest_norm = NormalizeVersionString(rel.tag_name);
        if (latest_norm.empty()) {
            commit_error(UpdateErrorKind::NetworkFailed);
            return;
        }

        const std::string current_ver = UpdateService::GetCurrentVersionString();
        if (!UpdateService::IsNewerVersion(latest_norm, current_ver)) {
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.last_check_was_auto = is_auto;
                state->snapshot.latest_version = latest_norm;
                state->snapshot.download_url.clear();
                state->snapshot.sha256_url.clear();
                state->snapshot.release_notes_zh.clear();
                state->snapshot.release_notes_en.clear();
                state->snapshot.release_url.clear();
                state->snapshot.expected_size = 0;
                state->snapshot.deploy_script_path.clear();
                state->snapshot.deploy_launched = false;
                state->snapshot.error = UpdateErrorKind::None;
                state->snapshot.state = is_auto ? UpdateState::Idle : UpdateState::UpToDate;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
            return;
        }

        const std::string target_asset_lower = WideToLowerAscii(UpdateService::GetTargetAssetFileName());
        std::string matched_url;
        uint64_t matched_size = 0;
        std::string sha256_url;

        for (const auto& asset : rel.assets) {
            const std::string name_lower = WideToLowerAscii(asset.name);
            if (name_lower == target_asset_lower) {
                matched_url = asset.download_url;
                matched_size = asset.size;
            } else if (name_lower == "sha256sums.txt") {
                sha256_url = asset.download_url;
            }
        }

        if (matched_url.empty() || !matched_url.starts_with("https://")) {
            commit_error(UpdateErrorKind::NoMatchingAsset);
            return;
        }

        std::string release_notes_zh;
        std::string release_notes_en;
        ParseBilingualReleaseNotes(rel.body, latest_norm, release_notes_zh, release_notes_en);
        std::string release_url =
            rel.html_url.starts_with("https://github.com/") ? rel.html_url : std::string{};

        // Reuse atomically-renamed extracted folder if already verified for this version
        std::filesystem::path existing_deploy;
        const auto updates_root = GetUpdatesRootDir();
        if (!updates_root.empty()) {
            const auto extract_dir = updates_root / ("v" + latest_norm) / L"extracted";
            std::error_code ec;
            if (std::filesystem::is_directory(extract_dir, ec) &&
                VerifyExtractedPackageDir(extract_dir, existing_deploy)) {
                UpdateSnapshot snap;
                {
                    std::scoped_lock lock(state->mutex);
                    state->snapshot.last_check_was_auto = is_auto;
                    state->snapshot.latest_version = latest_norm;
                    state->snapshot.download_url = matched_url;
                    state->snapshot.sha256_url = sha256_url;
                    state->snapshot.release_notes_zh = std::move(release_notes_zh);
                    state->snapshot.release_notes_en = std::move(release_notes_en);
                    state->snapshot.release_url = std::move(release_url);
                    state->snapshot.expected_size = matched_size;
                    state->snapshot.downloaded_bytes = matched_size;
                    state->snapshot.total_bytes = matched_size;
                    state->snapshot.deploy_script_path = existing_deploy;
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
            state->snapshot.last_check_was_auto = is_auto;
            state->snapshot.latest_version = latest_norm;
            state->snapshot.download_url = std::move(matched_url);
            state->snapshot.sha256_url = std::move(sha256_url);
            state->snapshot.release_notes_zh = std::move(release_notes_zh);
            state->snapshot.release_notes_en = std::move(release_notes_en);
            state->snapshot.release_url = std::move(release_url);
            state->snapshot.expected_size = matched_size;
            state->snapshot.downloaded_bytes = 0;
            state->snapshot.total_bytes = matched_size;
            state->snapshot.deploy_script_path.clear();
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
        // Silent startup auto-check should not overwrite an already-discovered/ready update
        if (is_auto &&
            (state->snapshot.state == UpdateState::Available ||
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
        const auto extract_tmp_dir = version_dir / L"extracted.tmp";
        const auto extract_dir = version_dir / L"extracted";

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
        if (total_expected > kMaxPackageDownloadBytes) {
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
                if (downloaded > kMaxPackageDownloadBytes) {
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

        // 2. Fail-closed SHA-256 verification against Release SHA256SUMS.txt
        if (sha256_url.empty() || !sha256_url.starts_with("https://")) {
            std::filesystem::remove(zip_part_path, ec);
            finish_error(UpdateErrorKind::ChecksumMismatch);
            return;
        }
        {
            DWORD sums_status = 0;
            std::string sums_body;
            if (!FetchHttpsText(
                    Utf8ToWide(sha256_url),
                    L"",
                    kMaxChecksumResponseBytes,
                    sums_status,
                    sums_body,
                    &state->http_abort,
                    true)) {
                std::filesystem::remove(zip_part_path, ec);
                finish_error(UpdateErrorKind::ChecksumMismatch);
                return;
            }
            const std::string expected_hex = ParseExpectedSha256ForAsset(sums_body, asset_name);
            const std::string actual_hex =
                expected_hex.empty() ? std::string{} : ComputeFileSha256Hex(zip_part_path);
            if (expected_hex.empty() || actual_hex.empty() || actual_hex != expected_hex) {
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

        std::filesystem::remove(zip_path, ec);
        std::filesystem::rename(zip_part_path, zip_path, ec);
        if (ec) {
            std::filesystem::remove(zip_part_path, ec);
            finish_error(UpdateErrorKind::DownloadFailed);
            return;
        }

        // 3. Extract ZIP into extracted.tmp, verify, then atomically rename to extracted
        std::filesystem::remove_all(extract_tmp_dir, ec);
        ec.clear();
        std::filesystem::create_directories(extract_tmp_dir, ec);
        if (ec || !ExtractZipWithSystemTar(
                      version_dir,
                      Utf8ToWide(asset_name),
                      L"extracted.tmp",
                      state->http_abort.cancel_download,
                      state->http_abort.shutting_down)) {
            std::filesystem::remove_all(extract_tmp_dir, ec);
            finish_error(UpdateErrorKind::ExtractFailed);
            return;
        }

        if (is_stopped()) {
            std::filesystem::remove_all(extract_tmp_dir, ec);
            finish_cancelled();
            return;
        }

        std::filesystem::path tmp_deploy_script;
        if (!VerifyExtractedPackageDir(extract_tmp_dir, tmp_deploy_script)) {
            std::filesystem::remove_all(extract_tmp_dir, ec);
            finish_error(UpdateErrorKind::DeployScriptMissing);
            return;
        }

        std::filesystem::remove_all(extract_dir, ec);
        ec.clear();
        std::filesystem::rename(extract_tmp_dir, extract_dir, ec);
        if (ec) {
            std::filesystem::remove_all(extract_tmp_dir, ec);
            finish_error(UpdateErrorKind::ExtractFailed);
            return;
        }

        std::filesystem::path deploy_script;
        if (!VerifyExtractedPackageDir(extract_dir, deploy_script)) {
            std::filesystem::remove_all(extract_dir, ec);
            finish_error(UpdateErrorKind::DeployScriptMissing);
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
            state->snapshot.deploy_script_path = std::move(deploy_script);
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
    std::string norm = NormalizeVersionString(LITESHELL_VERSION_STR);
    if (norm.empty()) {
        return "1.0.0";
    }
    return norm;
}

std::string_view UpdateService::GetTargetAssetFileName() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "LiteShell-win-arm64.zip";
#else
    return "LiteShell-win-x64.zip";
#endif
}

bool UpdateService::IsNewerVersion(std::string_view candidate, std::string_view current) noexcept {
    const auto cand_ver = ParseSemVer(candidate);
    const auto cur_ver = ParseSemVer(current);
    if (!cand_ver.has_value() || !cur_ver.has_value()) {
        return false;
    }
    return *cand_ver > *cur_ver;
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
        state_->snapshot.deploy_script_path.clear();
        target_version = state_->snapshot.latest_version;
        download_url = state_->snapshot.download_url;
        sha256_url = state_->snapshot.sha256_url;
        expected_size = state_->snapshot.expected_size;
        snap = state_->snapshot;
    }
    state_->NotifyStateChanged(snap);

    auto state = state_;
    std::thread([state,
                 target_version = std::move(target_version),
                 download_url = std::move(download_url),
                 sha256_url = std::move(sha256_url),
                 expected_size]() mutable {
        SharedState::RunDownloadWorker(
            state,
            std::move(target_version),
            std::move(download_url),
            std::move(sha256_url),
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
        target_version = NormalizeVersionString(state_->snapshot.latest_version);
        state_->snapshot.deploy_script_path.clear();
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
    std::filesystem::path script_path;
    {
        std::scoped_lock lock(state_->mutex);
        if (state_->snapshot.state != UpdateState::ReadyToDeploy ||
            state_->snapshot.deploy_script_path.empty()) {
            return false;
        }
        if (state_->snapshot.deploy_launched) {
            return true;
        }
        script_path = state_->snapshot.deploy_script_path;
        state_->snapshot.deploy_launched = true;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(script_path, ec)) {
        UpdateSnapshot snap;
        {
            std::scoped_lock lock(state_->mutex);
            state_->snapshot.deploy_launched = false;
            state_->snapshot.state = UpdateState::Error;
            state_->snapshot.error = UpdateErrorKind::DeployScriptMissing;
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

    std::filesystem::path ps_exe = sys_dir / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    if (!std::filesystem::is_regular_file(ps_exe, ec)) {
        ps_exe = L"powershell.exe";
    }

    std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -File \"";
    args += script_path.wstring();
    args += L"\" -Yes";

    os::LaunchRequest req{};
    req.target = ps_exe.wstring();
    req.arguments = std::move(args);
    // Use System32 as working_dir so Deploy.ps1 doesn't lock extracted\ while the new host cleans up old versions.
    req.working_dir = sys_dir.wstring();
    req.kind = os::LaunchTargetKind::Win32App;
    req.show_cmd = SW_HIDE;

    auto state = state_;
    os::ProcessLauncher::LaunchAsync(
        std::move(req),
        [state](const Result<os::LaunchOutcome>& res) {
            if (res.IsOk() || !state || state->http_abort.shutting_down.load(std::memory_order_acquire)) {
                return;
            }
            UpdateSnapshot snap;
            {
                std::scoped_lock lock(state->mutex);
                state->snapshot.deploy_launched = false;
                state->snapshot.state = UpdateState::Error;
                state->snapshot.error = UpdateErrorKind::DeployLaunchFailed;
                snap = state->snapshot;
            }
            state->NotifyStateChanged(snap);
        });
    return true;
}

} // namespace liteshell::modules
