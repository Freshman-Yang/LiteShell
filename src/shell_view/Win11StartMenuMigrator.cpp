#include "shell_view/Win11StartMenuMigrator.h"

#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/PinnedItemsManager.h"

#include <bcrypt.h>
#include <cwctype>
#include <random>

namespace liteshell::shell_view {

namespace {

constexpr size_t kMaxMigrationFileBytes = 4u * 1024u * 1024u;
constexpr int kMaxJsonDepth = 16;

constexpr uint32_t kStart2SeedXorSym = 0x3B21D91Eu;
constexpr uint32_t kStart2SeedXorPad = 0x00AF4D97u;
constexpr uint32_t kStart2HeaderSize = 44u;
constexpr uint32_t kStart2PadTotal = 512u;

// Standard Property Keys for IShellItem2 on shell:AppsFolder\<id>
// PKEY_Link_TargetParsingPath {B9B4B3FC-2B51-4A42-B5D8-324146AFCF25}, 2
constexpr PROPERTYKEY kPkeyLinkTargetParsingPath = {
    {0xB9B4B3FC, 0x2B51, 0x4A42, {0xB5, 0xD8, 0x32, 0x41, 0x46, 0xAF, 0xCF, 0x25}},
    2};
// PKEY_Link_Arguments {436F2667-14E2-4FEB-B30A-146C53B5B674}, 100
constexpr PROPERTYKEY kPkeyLinkArguments = {
    {0x436F2667, 0x14E2, 0x4FEB, {0xB3, 0x0A, 0x14, 0x6C, 0x53, 0xB5, 0xB6, 0x74}},
    100};
// PKEY_AppUserModel_HostEnvironment {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 14
constexpr PROPERTYKEY kPkeyAppUserModelHostEnvironment = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    14};
// PKEY_AppUserModel_PackageFullName {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 21
constexpr PROPERTYKEY kPkeyAppUserModelPackageFullName = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
    21};

[[nodiscard]] std::wstring TrimQuotesAndWhitespace(std::wstring_view text) {
    size_t start = 0;
    size_t end = text.size();
    while (start < end && (std::iswspace(text[start]) != 0 || text[start] == L'"')) {
        ++start;
    }
    while (end > start && (std::iswspace(text[end - 1]) != 0 || text[end - 1] == L'"')) {
        --end;
    }
    return std::wstring(text.substr(start, end - start));
}

[[nodiscard]] std::wstring ToLowerAsciiW(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

[[nodiscard]] bool StartsWithIgnoreCaseW(std::wstring_view text, std::wstring_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool EndsWithIgnoreCaseW(std::wstring_view text, std::wstring_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    const size_t offset = text.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::towlower(text[offset + i]) != std::towlower(suffix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsUriSchemePath(std::wstring_view s) noexcept {
    if (s.empty() || s.starts_with(L"\\\\") || s.starts_with(L"//")) {
        return false;
    }
    if (s.size() >= 2 && std::iswalpha(s[0]) != 0 && s[1] == L':') {
        return false;
    }
    const size_t colon = s.find(L':');
    if (colon == std::wstring_view::npos || colon < 2) {
        return false;
    }
    if (!std::iswalpha(s[0])) {
        return false;
    }
    for (size_t i = 1; i < colon; ++i) {
        const wchar_t c = s[i];
        if (!std::iswalnum(c) && c != L'+' && c != L'-' && c != L'.') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsStrictLocalDrivePath(std::wstring_view s) noexcept {
    return s.size() >= 3 && std::iswalpha(s[0]) != 0 && s[1] == L':' &&
           (s[2] == L'\\' || s[2] == L'/');
}

[[nodiscard]] std::wstring ExpandKnownFolderGuidPrefix(std::wstring_view input) {
    if (input.size() < 38 || input[0] != L'{' || input[37] != L'}') {
        return std::wstring(input);
    }
    const std::wstring guid_str(input.substr(0, 38));
    GUID kf_id{};
    if (FAILED(::CLSIDFromString(guid_str.c_str(), &kf_id))) {
        return std::wstring(input);
    }
    PWSTR kf_path = nullptr;
    if (FAILED(::SHGetKnownFolderPath(kf_id, KF_FLAG_DEFAULT, nullptr, &kf_path)) ||
        kf_path == nullptr) {
        return std::wstring(input);
    }
    std::wstring base(kf_path);
    ::CoTaskMemFree(kf_path);
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    std::wstring_view rest = input.substr(38);
    if (!rest.empty() && rest.front() != L'\\' && rest.front() != L'/') {
        base.push_back(L'\\');
    }
    base.append(rest);
    return base;
}

[[nodiscard]] std::wstring NormalizePathKey(std::wstring_view path) {
    std::wstring cleaned = TrimQuotesAndWhitespace(path);
    cleaned = FileSystemUtils::StripExtendedLengthPrefix(cleaned);
    for (wchar_t& ch : cleaned) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (cleaned.size() > 3 && cleaned.back() == L'\\') {
        cleaned.pop_back();
    }
    return ToLowerAsciiW(cleaned);
}

[[nodiscard]] bool ReadBoundedBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    out.clear();
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize == 0 || fsize > kMaxMigrationFileBytes) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    out.resize(static_cast<size_t>(fsize));
    ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return ifs.gcount() == static_cast<std::streamsize>(out.size());
}

// ============================================================================
// Minimal Bounded RFC 8259 UTF-8 JSON Parser
// ============================================================================

struct JsonValue {
    enum class Kind : uint8_t { Null, Bool, Number, String, Array, Object };

    Kind kind = Kind::Null;
    bool bool_val = false;
    int64_t int_val = 0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept {
        if (kind != Kind::Object) {
            return nullptr;
        }
        for (const auto& [k, v] : obj_val) {
            if (k == key) {
                return &v;
            }
        }
        return nullptr;
    }
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(std::string_view src) noexcept : src_(src) {
        if (src_.size() >= 3 &&
            static_cast<unsigned char>(src_[0]) == 0xEF &&
            static_cast<unsigned char>(src_[1]) == 0xBB &&
            static_cast<unsigned char>(src_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    [[nodiscard]] bool Parse(JsonValue& out) {
        SkipWs();
        if (!ParseValue(out, 0)) {
            return false;
        }
        SkipWs();
        return pos_ == src_.size();
    }

private:
    void SkipWs() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    [[nodiscard]] bool ParseHex4(uint32_t& out) noexcept {
        if (pos_ + 4 > src_.size()) {
            return false;
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = src_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') {
                val |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                val |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                val |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
        }
        out = val;
        return true;
    }

    [[nodiscard]] bool ParseString(std::string& out) {
        if (pos_ >= src_.size() || src_[pos_] != '"') {
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                return false;
            }
            if (c == '\\') {
                if (pos_ >= src_.size()) {
                    return false;
                }
                const char esc = src_[pos_++];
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
                        uint32_t code = 0;
                        if (!ParseHex4(code)) {
                            return false;
                        }
                        if (code >= 0xD800u && code <= 0xDBFFu) {
                            if (pos_ + 2 <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                uint32_t low = 0;
                                if (!ParseHex4(low) || low < 0xDC00u || low > 0xDFFFu) {
                                    return false;
                                }
                                code = 0x10000u + (((code - 0xD800u) << 10) | (low - 0xDC00u));
                            }
                        }
                        AppendUtf8(out, code);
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

    [[nodiscard]] bool ParseNumber(JsonValue& out) noexcept {
        out.kind = JsonValue::Kind::Number;
        out.int_val = 0;
        const size_t start = pos_;
        bool neg = false;
        if (pos_ < src_.size() && src_[pos_] == '-') {
            neg = true;
            ++pos_;
        }
        if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
            return false;
        }
        int64_t acc = 0;
        while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
            if (acc < (std::numeric_limits<int64_t>::max() / 10) - 10) {
                acc = acc * 10 + (src_[pos_] - '0');
            }
            ++pos_;
        }
        out.int_val = neg ? -acc : acc;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') {
                return false;
            }
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') {
                ++pos_;
            }
        }
        return pos_ > start;
    }

    [[nodiscard]] bool ParseValue(JsonValue& out, int depth) {
        if (depth > kMaxJsonDepth || pos_ >= src_.size()) {
            return false;
        }
        SkipWs();
        if (pos_ >= src_.size()) {
            return false;
        }
        const char c = src_[pos_];
        if (c == '"') {
            out.kind = JsonValue::Kind::String;
            return ParseString(out.str_val);
        }
        if (c == '{') {
            ++pos_;
            out.kind = JsonValue::Kind::Object;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return true;
            }
            while (true) {
                SkipWs();
                std::string key;
                if (!ParseString(key)) {
                    return false;
                }
                SkipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') {
                    return false;
                }
                ++pos_;
                SkipWs();
                JsonValue val;
                if (!ParseValue(val, depth + 1)) {
                    return false;
                }
                out.obj_val.emplace_back(std::move(key), std::move(val));
                SkipWs();
                if (pos_ >= src_.size()) {
                    return false;
                }
                if (src_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                if (src_[pos_] != ',') {
                    return false;
                }
                ++pos_;
            }
        }
        if (c == '[') {
            ++pos_;
            out.kind = JsonValue::Kind::Array;
            SkipWs();
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return true;
            }
            while (true) {
                SkipWs();
                JsonValue elem;
                if (!ParseValue(elem, depth + 1)) {
                    return false;
                }
                out.arr_val.push_back(std::move(elem));
                SkipWs();
                if (pos_ >= src_.size()) {
                    return false;
                }
                if (src_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                if (src_[pos_] != ',') {
                    return false;
                }
                ++pos_;
            }
        }
        if (src_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            out.kind = JsonValue::Kind::Bool;
            out.bool_val = true;
            return true;
        }
        if (src_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            out.kind = JsonValue::Kind::Bool;
            out.bool_val = false;
            return true;
        }
        if (src_.substr(pos_).starts_with("null")) {
            pos_ += 4;
            out.kind = JsonValue::Kind::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNumber(out);
        }
        return false;
    }

    std::string_view src_;
    size_t pos_ = 0;
};

// ============================================================================
// Windows 11 start2.bin Offline Decryption (CNG AES-256-CBC + MT19937)
// ============================================================================

[[nodiscard]] uint32_t ReadU32LE(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

[[nodiscard]] uint32_t UniformUint(std::mt19937& mt, uint32_t r) noexcept {
    if (r == 0u) {
        return 0u;
    }
    if (r == 0xFFFFFFFFu) {
        return mt();
    }
    const uint32_t b = r + 1u;
    const uint32_t q_max = 0xFFFFFFFFu / b;
    const uint32_t rem = 0xFFFFFFFFu % b;
    for (;;) {
        const uint32_t v = mt();
        if (!(q_max <= (v / b) && rem != r)) {
            return v % b;
        }
    }
}

[[nodiscard]] std::vector<uint8_t> DeriveAlphaNumericBytes(uint32_t seed, size_t len) {
    std::mt19937 mt(seed);
    uint32_t v = 0;
    do {
        v = mt();
    } while ((v / 0x3E9u) > 0x417873u);
    mt.discard(v % 0x3E9u);

    std::vector<uint8_t> out(len);
    for (size_t i = 0; i < len; ++i) {
        do {
            v = mt();
        } while ((v / 0x60u) > 0x2AAAAA9u);
        out[i] = static_cast<uint8_t>((v % 0x60u) + 0x20u);
    }
    return out;
}

[[nodiscard]] std::filesystem::path ResolveDefaultStart2BinPath() {
    PWSTR local_app_data = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local_app_data)) ||
        local_app_data == nullptr) {
        return {};
    }
    std::filesystem::path base(local_app_data);
    ::CoTaskMemFree(local_app_data);
    return base / L"Packages" /
           L"Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy" /
           L"LocalState" / L"start2.bin";
}

[[nodiscard]] bool DecryptStart2BinFile(const std::filesystem::path& path, std::string& out_utf8_json) {
    out_utf8_json.clear();
    std::vector<uint8_t> data;
    if (!ReadBoundedBytes(path, data)) {
        return false;
    }
    if (data.size() < kStart2HeaderSize + kStart2PadTotal + 16u) {
        return false;
    }

    const uint32_t ft_low = ReadU32LE(data.data() + 0x20);
    const uint32_t ft_high = ReadU32LE(data.data() + 0x24);
    const uint32_t total_len = ReadU32LE(data.data() + 0x28);
    if (total_len < kStart2PadTotal + 16u ||
        static_cast<size_t>(kStart2HeaderSize) + static_cast<size_t>(total_len) != data.size()) {
        return false;
    }

    const uint32_t ct_len = total_len - kStart2PadTotal;
    if ((ct_len % 16u) != 0u) {
        return false;
    }

    std::mt19937 pad_mt(kStart2SeedXorPad ^ ft_low);
    const uint32_t pre_pad = pad_mt() & 0x1FFu;
    const size_t ct_offset = static_cast<size_t>(kStart2HeaderSize) + static_cast<size_t>(pre_pad);
    if (ct_offset + ct_len > data.size()) {
        return false;
    }

    std::mt19937 sym_mt(ft_high ^ ft_low ^ kStart2SeedXorSym);
    const uint32_t key_seed = sym_mt();
    const size_t key_len = 64u + static_cast<size_t>(UniformUint(sym_mt, 64u));
    const uint32_t iv_seed = sym_mt();

    const std::vector<uint8_t> key_full = DeriveAlphaNumericBytes(key_seed, key_len);
    std::vector<uint8_t> iv = DeriveAlphaNumericBytes(iv_seed, 16u);
    if (key_full.size() < 32u || iv.size() != 16u) {
        return false;
    }

    BCRYPT_ALG_HANDLE h_alg = nullptr;
    BCRYPT_KEY_HANDLE h_key = nullptr;
    auto cleanup = [&]() noexcept {
        if (h_key != nullptr) {
            ::BCryptDestroyKey(h_key);
            h_key = nullptr;
        }
        if (h_alg != nullptr) {
            ::BCryptCloseAlgorithmProvider(h_alg, 0);
            h_alg = nullptr;
        }
    };

    if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&h_alg, BCRYPT_AES_ALGORITHM, nullptr, 0))) {
        cleanup();
        return false;
    }

    if (!BCRYPT_SUCCESS(::BCryptSetProperty(
            h_alg,
            BCRYPT_CHAINING_MODE,
            reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
            static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)),
            0))) {
        cleanup();
        return false;
    }

    if (!BCRYPT_SUCCESS(::BCryptGenerateSymmetricKey(
            h_alg,
            &h_key,
            nullptr,
            0,
            const_cast<PUCHAR>(key_full.data()),
            32u,
            0))) {
        cleanup();
        return false;
    }

    std::vector<uint8_t> plain(ct_len);
    ULONG out_len = 0;
    const NTSTATUS status = ::BCryptDecrypt(
        h_key,
        const_cast<PUCHAR>(data.data() + ct_offset),
        ct_len,
        nullptr,
        iv.data(),
        static_cast<ULONG>(iv.size()),
        plain.data(),
        static_cast<ULONG>(plain.size()),
        &out_len,
        BCRYPT_BLOCK_PADDING);
    cleanup();

    if (!BCRYPT_SUCCESS(status) || out_len == 0u || out_len > plain.size()) {
        return false;
    }

    out_utf8_json.assign(reinterpret_cast<const char*>(plain.data()), out_len);
    return true;
}

// ============================================================================
// Start Menu .lnk Index (Preserves WorkingDir / RunAsAdmin / Custom Icons)
// ============================================================================

struct StartMenuShortcutIndex {
    std::unordered_map<std::wstring, std::wstring> by_aumid;
    std::unordered_map<std::wstring, std::wstring> by_target_and_args;
    std::unordered_map<std::wstring, std::wstring> by_target_only;

    void Build() {
        auto scan_known_folder = [&](const KNOWNFOLDERID& rfid) {
            PWSTR raw = nullptr;
            if (FAILED(::SHGetKnownFolderPath(rfid, KF_FLAG_DEFAULT, nullptr, &raw)) || raw == nullptr) {
                return;
            }
            const std::filesystem::path root(raw);
            ::CoTaskMemFree(raw);

            std::error_code ec;
            auto it = std::filesystem::recursive_directory_iterator(
                root, std::filesystem::directory_options::skip_permission_denied, ec);
            auto end = std::filesystem::recursive_directory_iterator();
            for (; !ec && it != end; it.increment(ec)) {
                if (it.depth() > 6) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (!it->is_regular_file(ec)) {
                    continue;
                }
                const std::wstring full = it->path().wstring();
                if (!EndsWithIgnoreCaseW(full, L".lnk")) {
                    continue;
                }
                ParsedBinaryLnk parsed{};
                if (!IconExtractionPipeline::ParseLnkBinaryInMemory(full, parsed)) {
                    continue;
                }
                if (!parsed.aumid.empty()) {
                    by_aumid.try_emplace(ToLowerAsciiW(parsed.aumid), full);
                }
                if (!parsed.target_path.empty()) {
                    std::wstring expanded = parsed.target_path;
                    if (expanded.find(L'%') != std::wstring::npos) {
                        expanded = ProcessLauncher::ExpandEnvStrings(expanded);
                    }
                    const std::wstring norm_t = NormalizePathKey(expanded);
                    if (!norm_t.empty()) {
                        const std::wstring norm_args = ToLowerAsciiW(TrimQuotesAndWhitespace(parsed.arguments));
                        if (!norm_args.empty()) {
                            by_target_and_args.try_emplace(norm_t + L"|" + norm_args, full);
                        } else {
                            by_target_only.try_emplace(norm_t, full);
                        }
                    }
                }
            }
        };

        // User Start Menu takes precedence over Common Start Menu
        scan_known_folder(FOLDERID_Programs);
        scan_known_folder(FOLDERID_CommonPrograms);
    }

    [[nodiscard]] std::wstring FindBestLnk(
        std::wstring_view raw_aumid,
        std::wstring_view target_path,
        std::wstring_view args) const {
        if (!raw_aumid.empty()) {
            const auto it = by_aumid.find(ToLowerAsciiW(raw_aumid));
            if (it != by_aumid.end()) {
                return it->second;
            }
        }
        const std::wstring norm_t = NormalizePathKey(target_path);
        if (!norm_t.empty()) {
            const std::wstring norm_args = ToLowerAsciiW(TrimQuotesAndWhitespace(args));
            if (!norm_args.empty()) {
                const auto it = by_target_and_args.find(norm_t + L"|" + norm_args);
                if (it != by_target_and_args.end()) {
                    return it->second;
                }
            } else {
                const auto it = by_target_only.find(norm_t);
                if (it != by_target_only.end()) {
                    return it->second;
                }
            }
        }
        return {};
    }
};

// ============================================================================
// Raw Entry Collection (Handles both start2.bin & Export-StartLayout schemas)
// ============================================================================

enum class RawPinKind : uint8_t {
    AppsFolderWin32,
    AppsFolderPackaged,
    DesktopAppLink,
};

struct RawPinCandidate {
    RawPinKind kind = RawPinKind::AppsFolderWin32;
    std::wstring value;
    std::wstring fallback_name;
};

void ExtractPinnedCandidatesRecursive(
    const JsonValue& list_node,
    std::vector<RawPinCandidate>& out,
    int depth) {
    if (depth > 8 || list_node.kind != JsonValue::Kind::Array) {
        return;
    }
    for (const auto& elem : list_node.arr_val) {
        if (elem.kind != JsonValue::Kind::Object) {
            continue;
        }
        // Nested Start Menu folder group (pinType == 2 or nested "items" array)
        if (const auto* nested_items = elem.Find("items");
            nested_items != nullptr && nested_items->kind == JsonValue::Kind::Array) {
            ExtractPinnedCandidatesRecursive(*nested_items, out, depth + 1);
            continue;
        }

        std::wstring fallback_name;
        if (const auto* n = elem.Find("name"); n != nullptr && n->kind == JsonValue::Kind::String) {
            fallback_name = FileSystemUtils::Utf8ToWide(n->str_val);
        }

        // Format 1: Export-StartLayout JSON ("desktopAppLink" / "desktopAppId" / "packagedAppId")
        if (const auto* link = elem.Find("desktopAppLink");
            link != nullptr && link->kind == JsonValue::Kind::String && !link->str_val.empty()) {
            out.push_back(RawPinCandidate{
                RawPinKind::DesktopAppLink,
                FileSystemUtils::Utf8ToWide(link->str_val),
                fallback_name});
            continue;
        }
        if (const auto* app_id = elem.Find("desktopAppId");
            app_id != nullptr && app_id->kind == JsonValue::Kind::String && !app_id->str_val.empty()) {
            out.push_back(RawPinCandidate{
                RawPinKind::AppsFolderWin32,
                FileSystemUtils::Utf8ToWide(app_id->str_val),
                fallback_name});
            continue;
        }
        if (const auto* pkg_id = elem.Find("packagedAppId");
            pkg_id != nullptr && pkg_id->kind == JsonValue::Kind::String && !pkg_id->str_val.empty()) {
            out.push_back(RawPinCandidate{
                RawPinKind::AppsFolderPackaged,
                FileSystemUtils::Utf8ToWide(pkg_id->str_val),
                fallback_name});
            continue;
        }

        // Format 2: start2.bin JSON ("id": "W~..." / "P~...")
        if (const auto* id = elem.Find("id");
            id != nullptr && id->kind == JsonValue::Kind::String && !id->str_val.empty()) {
            const std::wstring wid = FileSystemUtils::Utf8ToWide(id->str_val);
            if (StartsWithIgnoreCaseW(wid, L"P~")) {
                out.push_back(RawPinCandidate{
                    RawPinKind::AppsFolderPackaged, wid.substr(2), fallback_name});
            } else if (StartsWithIgnoreCaseW(wid, L"W~")) {
                out.push_back(RawPinCandidate{
                    RawPinKind::AppsFolderWin32, wid.substr(2), fallback_name});
            }
        }
    }
}

// ============================================================================
// Candidate Resolution via shell:AppsFolder + Start Menu .lnk + Direct Fallback
// ============================================================================

[[nodiscard]] std::wstring QueryShellItemStringProp(IShellItem2* item, const PROPERTYKEY& key) {
    if (item == nullptr) {
        return {};
    }
    PWSTR val = nullptr;
    if (SUCCEEDED(item->GetString(key, &val)) && val != nullptr) {
        std::wstring res(val);
        ::CoTaskMemFree(val);
        return res;
    }
    return {};
}

[[nodiscard]] bool LocalTargetExistsOnDisk(std::wstring_view path) noexcept {
    if (!IsStrictLocalDrivePath(path)) {
        return true; // URIs, shell: paths, UWP, or UNC paths are not checked synchronously
    }
    const DWORD attrs = ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES;
}

[[nodiscard]] bool LocalDirectoryExistsOnDisk(std::wstring_view path) noexcept {
    if (!IsStrictLocalDrivePath(path)) {
        return false;
    }
    const DWORD attrs = ::GetFileAttributesW(FileSystemUtils::ToExtendedLengthPath(path).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

[[nodiscard]] bool ContainsIgnoreCaseAsciiW(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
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

[[nodiscard]] bool IsExplorerExePath(std::wstring_view path) noexcept {
    while (!path.empty() && (path.back() == L' ' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    return EqualsCaseInsensitiveAsciiW(path, L"explorer.exe") ||
           EndsWithIgnoreCaseW(path, L"\\explorer.exe") ||
           EndsWithIgnoreCaseW(path, L"/explorer.exe");
}

[[nodiscard]] bool IsNativeFileExplorerVirtualClsid(std::wstring_view raw) noexcept {
    constexpr std::wstring_view kClsidFileExplorer = L"::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}";
    constexpr std::wstring_view kShellClsidFileExplorer = L"shell:::{52205FD8-5DFB-447D-801A-D0B52F2E83E1}";
    constexpr std::wstring_view kClsidExplorerHome = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
    constexpr std::wstring_view kShellClsidExplorerHome = L"shell:::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
    constexpr std::wstring_view kClsidQuickAccess = L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}";
    constexpr std::wstring_view kShellClsidQuickAccess = L"shell:::{679F85CB-0220-4080-B29B-5540CC05AAB6}";
    return EqualsCaseInsensitiveAsciiW(raw, kClsidFileExplorer) ||
           EqualsCaseInsensitiveAsciiW(raw, kShellClsidFileExplorer) ||
           EqualsCaseInsensitiveAsciiW(raw, kClsidExplorerHome) ||
           EqualsCaseInsensitiveAsciiW(raw, kShellClsidExplorerHome) ||
           EqualsCaseInsensitiveAsciiW(raw, kClsidQuickAccess) ||
           EqualsCaseInsensitiveAsciiW(raw, kShellClsidQuickAccess);
}

[[nodiscard]] bool IsNativeSettingsAumid(std::wstring_view aumid) noexcept {
    return ContainsIgnoreCaseAsciiW(aumid, L"windows.immersivecontrolpanel");
}

[[nodiscard]] bool IsNativeSettingsRootUri(std::wstring_view uri) noexcept {
    return EqualsCaseInsensitiveAsciiW(uri, L"ms-settings:") ||
           EqualsCaseInsensitiveAsciiW(uri, L"ms-settings://");
}

[[nodiscard]] bool IsKnownNativeShellOnlyAumid(std::wstring_view aumid) noexcept {
    return IsNativeSettingsAumid(aumid) ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.windowsstore") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.windowscalculator") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.sechealthui") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoftwindows.client.cbs") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.windows.shellexperiencehost") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.windows.startmenuexperiencehost") ||
           ContainsIgnoreCaseAsciiW(aumid, L"microsoft.windows.search");
}

[[nodiscard]] bool IsNativeShellOnlyUri(std::wstring_view uri) noexcept {
    return StartsWithIgnoreCaseW(uri, L"ms-settings:") ||
           StartsWithIgnoreCaseW(uri, L"ms-windows-store:") ||
           StartsWithIgnoreCaseW(uri, L"windowsdefender:") ||
           StartsWithIgnoreCaseW(uri, L"ms-clock:") ||
           StartsWithIgnoreCaseW(uri, L"calculator:") ||
           StartsWithIgnoreCaseW(uri, L"microsoft.windows.camera:");
}

[[nodiscard]] bool IsWin11UwpStubExecutable(std::wstring_view target_path) noexcept {
    if (!EndsWithIgnoreCaseW(target_path, L"\\system32\\calc.exe") &&
        !EndsWithIgnoreCaseW(target_path, L"\\syswow64\\calc.exe") &&
        !EqualsCaseInsensitiveAsciiW(target_path, L"calc.exe")) {
        return false;
    }
    if (!IsStrictLocalDrivePath(target_path)) {
        return true;
    }
    // Windows 10/11 System32\calc.exe is a ~27-60 KB stub launching UWP Calculator
    // (classic Win7 calc.exe replacement is > 700 KB).
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(std::filesystem::path(target_path), ec);
    return !ec && fsize < 256u * 1024u;
}

// Returns true iff the packaged app exists in shell:AppsFolder and does NOT require
// native Explorer's ImmersiveShell/ApplicationFrameHost (PKEY_AppUserModel_HostEnvironment != 1).
[[nodiscard]] bool IsPackagedAumidUsableWithoutNativeShell(std::wstring_view raw_aumid) {
    std::wstring aumid = TrimQuotesAndWhitespace(raw_aumid);
    if (StartsWithIgnoreCaseW(aumid, L"shell:AppsFolder\\")) {
        aumid = aumid.substr(17);
    }
    if (aumid.empty() || IsKnownNativeShellOnlyAumid(aumid)) {
        return false;
    }

    const std::wstring apps_parsing = L"shell:AppsFolder\\" + aumid;
    Microsoft::WRL::ComPtr<IShellItem2> shell_item;
    if (FAILED(::SHCreateItemFromParsingName(apps_parsing.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) ||
        !shell_item) {
        return false; // Uninstalled or pre-provisioned ghost stub (e.g., OfficeHub/Copilot)
    }

    ULONG host_env = 0;
    if (SUCCEEDED(shell_item->GetUInt32(kPkeyAppUserModelHostEnvironment, &host_env))) {
        // 0 = Classic Win32, 1 = Pure UWP CoreWindow (fails without native Explorer shell),
        // 2 = Packaged Win32 / Desktop Bridge / WinUI3 FullTrust (works standalone).
        return host_env != 1u;
    }
    return true;
}

void RecomputeItemIdAndCache(core::PinnedAppItem& item) {
    const std::wstring& primary_basis = !item.target.empty() ? item.target : item.aumid;
    const std::wstring hash_basis =
        item.args.empty() ? primary_basis : (primary_basis + L"|" + item.args);
    item.id = ComputeShortHashId(hash_basis);
    item.icon_cache = L"cache/icons/" + FileSystemUtils::Utf8ToWide(item.id) + L".png";
}

// Resolves which folder native Windows File Explorer opens to, honoring Explorer's LaunchTo
// preference where LiteShell FileManager supports the target (Downloads / OneDrive / This PC).
[[nodiscard]] std::wstring ResolveNativeFileExplorerLaunchTarget() {
    DWORD launch_to = 0;
    DWORD data_size = sizeof(launch_to);
    DWORD value_type = 0;
    const LSTATUS status = ::RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
        L"LaunchTo",
        RRF_RT_REG_DWORD,
        &value_type,
        &launch_to,
        &data_size);

    if (status == ERROR_SUCCESS) {
        if (launch_to == 3u) { // Downloads
            PWSTR raw = nullptr;
            if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &raw)) && raw != nullptr) {
                std::wstring downloads(raw);
                ::CoTaskMemFree(raw);
                if (LocalDirectoryExistsOnDisk(downloads)) {
                    return downloads;
                }
            }
        } else if (launch_to == 4u) { // OneDrive
            for (const wchar_t* env_var : {L"%OneDrive%", L"%OneDriveConsumer%"}) {
                const std::wstring od = TrimQuotesAndWhitespace(ProcessLauncher::ExpandEnvStrings(env_var));
                if (!od.empty() && od.find(L'%') == std::wstring::npos && LocalDirectoryExistsOnDisk(od)) {
                    return od;
                }
            }
        }
    }
    // LaunchTo == 1 (This PC), 2 (Win11 Home, mapped to This PC), or unset -> This PC.
    return std::wstring(kVirtualPathThisPc);
}

[[nodiscard]] std::optional<MigratedPinnedEntry> BuildNativeFileExplorerEntry(
    std::wstring_view display_name,
    std::wstring_view explicit_target = {}) {
    const std::wstring target =
        explicit_target.empty() ? ResolveNativeFileExplorerLaunchTarget() : std::wstring(explicit_target);
    core::PinnedAppItem unpacked = PinnedItemsManager::UnpackAndDecoupleTarget(target, display_name);
    if (unpacked.id.empty()) {
        return std::nullopt;
    }
    unpacked.type = "folder";
    unpacked.target = target;
    unpacked.aumid = kFileManagerAumid;
    unpacked.args.clear();
    unpacked.working_dir.clear();
    RecomputeItemIdAndCache(unpacked);

    MigratedPinnedEntry entry{};
    entry.item = std::move(unpacked);
    entry.preferred_icon_source = target;
    entry.preferred_icon_is_uwp = false;
    return entry;
}

[[nodiscard]] std::optional<MigratedPinnedEntry> BuildNativeSettingsEntry(
    std::wstring_view display_name) {
    core::PinnedAppItem unpacked =
        PinnedItemsManager::UnpackAndDecoupleTarget(kSettingsTargetUri, display_name);
    if (unpacked.id.empty()) {
        return std::nullopt;
    }
    unpacked.type = "uri";
    unpacked.target = std::wstring(kSettingsTargetUri);
    unpacked.aumid = kSettingsAumid;
    unpacked.args.clear();
    unpacked.working_dir.clear();
    RecomputeItemIdAndCache(unpacked);

    MigratedPinnedEntry entry{};
    entry.item = std::move(unpacked);
    entry.preferred_icon_source = std::wstring(kSettingsAumid);
    entry.preferred_icon_is_uwp = false;
    return entry;
}

[[nodiscard]] std::optional<MigratedPinnedEntry> FinalizeMigratedEntry(MigratedPinnedEntry entry) {
    if (entry.item.id.empty()) {
        return std::nullopt;
    }
    if (entry.item.type == "uwp_app") {
        const std::wstring& aumid = !entry.item.aumid.empty() ? entry.item.aumid : entry.item.target;
        if (!IsPackagedAumidUsableWithoutNativeShell(aumid)) {
            return std::nullopt;
        }
    } else if (entry.item.type == "uri") {
        if (IsNativeShellOnlyUri(entry.item.target)) {
            return std::nullopt;
        }
    } else if (entry.item.type == "win32_app") {
        if (IsWin11UwpStubExecutable(entry.item.target) ||
            EndsWithIgnoreCaseW(entry.item.target, L".lnk") ||
            IsExplorerExePath(entry.item.target)) {
            return std::nullopt;
        }
        if (!entry.item.aumid.empty() &&
            entry.item.aumid.find(L'!') != std::wstring::npos &&
            !IsPackagedAumidUsableWithoutNativeShell(entry.item.aumid)) {
            return std::nullopt;
        }
    }
    return entry;
}

// Translates a shortcut targeting explorer.exe (with or without folder arguments) into a
// LiteShell FileManager / folder pin instead of launching native explorer.exe.
[[nodiscard]] std::optional<MigratedPinnedEntry> TryResolveExplorerExePin(
    std::wstring_view raw_args,
    std::wstring_view display_name) {
    std::wstring arg = TrimQuotesAndWhitespace(raw_args);
    // Strip leading explorer switches such as /e, /n, /root, /separate
    while (!arg.empty() && (arg[0] == L'/' || arg[0] == L'-')) {
        const size_t sep = arg.find_first_of(L", \t");
        if (sep == std::wstring::npos) {
            arg.clear();
            break;
        }
        const std::wstring_view token(arg.data(), sep);
        if (EqualsCaseInsensitiveAsciiW(token, L"/select")) {
            // /select,<file> opens a folder highlighting a file; not a generic folder pin
            return std::nullopt;
        }
        size_t next = sep + 1;
        while (next < arg.size() && (arg[next] == L',' || std::iswspace(arg[next]) != 0)) {
            ++next;
        }
        arg = TrimQuotesAndWhitespace(std::wstring_view(arg).substr(next));
    }

    if (arg.empty() || IsNativeFileExplorerVirtualClsid(arg)) {
        return BuildNativeFileExplorerEntry(display_name);
    }

    arg = ExpandKnownFolderGuidPrefix(arg);
    if (arg.find(L'%') != std::wstring::npos) {
        arg = TrimQuotesAndWhitespace(ProcessLauncher::ExpandEnvStrings(arg));
    }
    if (arg.empty()) {
        return BuildNativeFileExplorerEntry(display_name);
    }

    if (EqualsCaseInsensitiveAsciiW(arg, kVirtualPathThisPc) ||
        EqualsCaseInsensitiveAsciiW(arg, kClsidThisPc) ||
        EqualsCaseInsensitiveAsciiW(arg, L"shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}")) {
        return BuildNativeFileExplorerEntry(display_name, kVirtualPathThisPc);
    }

    if (StartsWithIgnoreCaseW(arg, L"shell:AppsFolder\\")) {
        const std::wstring aumid = arg.substr(17);
        if (IsNativeSettingsAumid(aumid)) {
            return BuildNativeSettingsEntry(display_name);
        }
        if (!IsPackagedAumidUsableWithoutNativeShell(aumid)) {
            return std::nullopt;
        }
        core::PinnedAppItem unpacked = PinnedItemsManager::UnpackAndDecoupleTarget(arg, display_name);
        if (unpacked.id.empty()) {
            return std::nullopt;
        }
        MigratedPinnedEntry entry{};
        entry.preferred_icon_is_uwp = (unpacked.type == "uwp_app");
        entry.preferred_icon_source = entry.preferred_icon_is_uwp ? arg : unpacked.target;
        entry.item = std::move(unpacked);
        return FinalizeMigratedEntry(std::move(entry));
    }

    if (StartsWithIgnoreCaseW(arg, L"shell:") || arg.starts_with(L"::{")) {
        core::PinnedAppItem unpacked = PinnedItemsManager::UnpackAndDecoupleTarget(arg, display_name);
        if (unpacked.target == kVirtualPathControlPanel) {
            MigratedPinnedEntry entry{};
            entry.item = std::move(unpacked);
            entry.preferred_icon_source = std::wstring(kVirtualPathControlPanel);
            entry.preferred_icon_is_uwp = false;
            return FinalizeMigratedEntry(std::move(entry));
        }
        if (unpacked.target == kVirtualPathDesktop ||
            unpacked.target == kVirtualPathRecycleBin ||
            unpacked.target == kVirtualPathNetwork ||
            unpacked.target == kVirtualPathUserFiles) {
            MigratedPinnedEntry entry{};
            entry.item = std::move(unpacked);
            entry.preferred_icon_source = entry.item.target;
            entry.preferred_icon_is_uwp = false;
            return FinalizeMigratedEntry(std::move(entry));
        }
        // Resolve other shell:<KnownFolder> targets (e.g. shell:Downloads) to a real folder path
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(arg.c_str(), nullptr, &pidl, 0, nullptr)) && pidl != nullptr) {
            PWSTR fs_raw = nullptr;
            std::wstring resolved_dir;
            if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &fs_raw)) && fs_raw != nullptr) {
                resolved_dir.assign(fs_raw);
                ::CoTaskMemFree(fs_raw);
            }
            ::CoTaskMemFree(pidl);
            if (LocalDirectoryExistsOnDisk(resolved_dir)) {
                core::PinnedAppItem dir_item =
                    PinnedItemsManager::UnpackAndDecoupleTarget(resolved_dir, display_name);
                if (!dir_item.id.empty()) {
                    MigratedPinnedEntry entry{};
                    entry.preferred_icon_source = dir_item.target;
                    entry.preferred_icon_is_uwp = false;
                    entry.item = std::move(dir_item);
                    return FinalizeMigratedEntry(std::move(entry));
                }
            }
        }
        return std::nullopt;
    }

    if (IsNativeSettingsRootUri(arg)) {
        return BuildNativeSettingsEntry(display_name);
    }

    if (LocalDirectoryExistsOnDisk(arg)) {
        core::PinnedAppItem dir_item = PinnedItemsManager::UnpackAndDecoupleTarget(arg, display_name);
        if (!dir_item.id.empty()) {
            MigratedPinnedEntry entry{};
            entry.preferred_icon_source = dir_item.target;
            entry.preferred_icon_is_uwp = false;
            entry.item = std::move(dir_item);
            return FinalizeMigratedEntry(std::move(entry));
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<MigratedPinnedEntry> ResolveCandidate(
    const RawPinCandidate& cand,
    const StartMenuShortcutIndex& lnk_index) {
    if (cand.value.empty()) {
        return std::nullopt;
    }

    // 1. Direct shortcut / file link (Export-StartLayout desktopAppLink or TaskBar .lnk)
    if (cand.kind == RawPinKind::DesktopAppLink) {
        std::wstring expanded = ExpandKnownFolderGuidPrefix(TrimQuotesAndWhitespace(cand.value));
        if (expanded.find(L'%') != std::wstring::npos) {
            expanded = ProcessLauncher::ExpandEnvStrings(expanded);
        }
        if (expanded.empty() || !LocalTargetExistsOnDisk(expanded)) {
            return std::nullopt;
        }
        if (EndsWithIgnoreCaseW(expanded, L".lnk")) {
            ParsedBinaryLnk parsed{};
            if (IconExtractionPipeline::ParseLnkBinaryInMemory(expanded, parsed)) {
                const std::wstring parsed_target = TrimQuotesAndWhitespace(parsed.target_path);
                if (EqualsCaseInsensitiveAsciiW(parsed.aumid, L"Microsoft.Windows.Explorer") ||
                    IsNativeFileExplorerVirtualClsid(parsed_target)) {
                    return BuildNativeFileExplorerEntry(cand.fallback_name);
                }
                if (IsNativeSettingsAumid(parsed.aumid) || IsNativeSettingsRootUri(parsed_target)) {
                    return BuildNativeSettingsEntry(cand.fallback_name);
                }
                if (IsExplorerExePath(parsed_target)) {
                    return TryResolveExplorerExePin(parsed.arguments, cand.fallback_name);
                }
            }
        }
        core::PinnedAppItem unpacked = PinnedItemsManager::UnpackAndDecoupleTarget(expanded, cand.fallback_name);
        if (unpacked.id.empty()) {
            return std::nullopt;
        }
        if (IsNativeSettingsAumid(unpacked.aumid) ||
            IsNativeSettingsAumid(unpacked.target) ||
            IsNativeSettingsRootUri(unpacked.target)) {
            return BuildNativeSettingsEntry(unpacked.name);
        }
        if (unpacked.type == "win32_app" && IsExplorerExePath(unpacked.target)) {
            return TryResolveExplorerExePin(unpacked.args, unpacked.name);
        }
        if (unpacked.type == "folder" && IsNativeFileExplorerVirtualClsid(unpacked.target)) {
            return BuildNativeFileExplorerEntry(unpacked.name);
        }
        if (unpacked.type != "uwp_app" && unpacked.type != "uri" && !LocalTargetExistsOnDisk(unpacked.target)) {
            return std::nullopt;
        }
        MigratedPinnedEntry entry{};
        const bool is_uwp = (unpacked.type == "uwp_app");
        entry.preferred_icon_is_uwp = is_uwp;
        entry.preferred_icon_source =
            is_uwp ? unpacked.aumid
                   : ((unpacked.target == kVirtualPathControlPanel || unpacked.type == "folder")
                          ? unpacked.target
                          : expanded);
        entry.item = std::move(unpacked);
        return FinalizeMigratedEntry(std::move(entry));
    }

    // 2. Query shell:AppsFolder\<id> via IShellItem2 (works even without Explorer running)
    const std::wstring apps_parsing = L"shell:AppsFolder\\" + cand.value;
    Microsoft::WRL::ComPtr<IShellItem2> shell_item;
    const HRESULT hr = ::SHCreateItemFromParsingName(
        apps_parsing.c_str(), nullptr, IID_PPV_ARGS(&shell_item));

    if (SUCCEEDED(hr) && shell_item) {
        std::wstring display_name;
        PWSTR raw_name = nullptr;
        if (SUCCEEDED(shell_item->GetDisplayName(SIGDN_NORMALDISPLAY, &raw_name)) && raw_name != nullptr) {
            display_name.assign(raw_name);
            ::CoTaskMemFree(raw_name);
        }
        if (display_name.empty()) {
            display_name = cand.fallback_name;
        }

        ULONG host_env = 0;
        const bool has_host_env = SUCCEEDED(shell_item->GetUInt32(kPkeyAppUserModelHostEnvironment, &host_env));
        const std::wstring pkg_full = QueryShellItemStringProp(shell_item.Get(), kPkeyAppUserModelPackageFullName);
        std::wstring target_path = TrimQuotesAndWhitespace(
            QueryShellItemStringProp(shell_item.Get(), kPkeyLinkTargetParsingPath));
        const std::wstring link_args = TrimQuotesAndWhitespace(
            QueryShellItemStringProp(shell_item.Get(), kPkeyLinkArguments));

        const bool is_packaged =
            (cand.kind == RawPinKind::AppsFolderPackaged) ||
            (has_host_env && host_env != 0u) ||
            !pkg_full.empty() ||
            (target_path.empty() && cand.value.find(L'!') != std::wstring::npos && !IsUriSchemePath(cand.value));

        if (is_packaged) {
            if (IsNativeSettingsAumid(cand.value)) {
                return BuildNativeSettingsEntry(display_name);
            }
            // Pure UWP CoreWindow apps (HostEnv == 1: Store, Calculator, Security, etc.)
            // require native Explorer's ImmersiveShell/ApplicationFrameHost and fail under LiteShell.
            if ((has_host_env && host_env == 1u) || IsKnownNativeShellOnlyAumid(cand.value)) {
                return std::nullopt;
            }
            core::PinnedAppItem unpacked =
                PinnedItemsManager::UnpackAndDecoupleTarget(apps_parsing, display_name);
            if (unpacked.id.empty()) {
                return std::nullopt;
            }
            MigratedPinnedEntry entry{};
            entry.item = std::move(unpacked);
            entry.preferred_icon_source = apps_parsing;
            entry.preferred_icon_is_uwp = true;
            return FinalizeMigratedEntry(std::move(entry));
        }

        // Win32 / non-software shortcut indexed in AppsFolder
        if (!target_path.empty()) {
            target_path = ExpandKnownFolderGuidPrefix(target_path);
            if (target_path.find(L'%') != std::wstring::npos) {
                target_path = ProcessLauncher::ExpandEnvStrings(target_path);
            }
        } else {
            // Rare: AppsFolder Win32 item without TargetParsingPath (e.g., File Explorer)
            if (EqualsCaseInsensitiveAsciiW(cand.value, L"Microsoft.Windows.Explorer")) {
                return BuildNativeFileExplorerEntry(display_name);
            }
            return std::nullopt;
        }

        if (IsNativeSettingsAumid(cand.value) || IsNativeSettingsRootUri(target_path)) {
            return BuildNativeSettingsEntry(display_name);
        }
        if (EqualsCaseInsensitiveAsciiW(cand.value, L"Microsoft.Windows.Explorer") ||
            IsNativeFileExplorerVirtualClsid(target_path)) {
            return BuildNativeFileExplorerEntry(display_name);
        }
        if (IsExplorerExePath(target_path)) {
            return TryResolveExplorerExePin(link_args, display_name);
        }

        // Check if an exact Start Menu .lnk exists (preserves WorkingDirectory & RunAsAdmin)
        const std::wstring matched_lnk = lnk_index.FindBestLnk(cand.value, target_path, link_args);
        if (!matched_lnk.empty()) {
            core::PinnedAppItem unpacked =
                PinnedItemsManager::UnpackAndDecoupleTarget(matched_lnk, display_name);
            if (!unpacked.id.empty() &&
                (unpacked.type == "uwp_app" || unpacked.type == "uri" || LocalTargetExistsOnDisk(unpacked.target))) {
                if (unpacked.aumid.empty() &&
                    cand.value.find(L'\\') == std::wstring::npos &&
                    cand.value.find(L':') == std::wstring::npos) {
                    unpacked.aumid = cand.value;
                }
                const bool is_uwp = (unpacked.type == "uwp_app");
                MigratedPinnedEntry entry{};
                entry.preferred_icon_is_uwp = is_uwp;
                entry.preferred_icon_source =
                    is_uwp ? apps_parsing
                           : (unpacked.target == kVirtualPathControlPanel ? unpacked.target : matched_lnk);
                entry.item = std::move(unpacked);
                return FinalizeMigratedEntry(std::move(entry));
            }
        }

        // Direct unpack from AppsFolder target_path + link_args
        if (!IsUriSchemePath(target_path) &&
            !StartsWithIgnoreCaseW(target_path, L"shell:") &&
            !target_path.starts_with(L"::{") &&
            !LocalTargetExistsOnDisk(target_path)) {
            return std::nullopt;
        }

        core::PinnedAppItem unpacked =
            PinnedItemsManager::UnpackAndDecoupleTarget(target_path, display_name);
        if (unpacked.id.empty()) {
            return std::nullopt;
        }
        if (!link_args.empty() && unpacked.args.empty()) {
            unpacked.args = link_args;
            RecomputeItemIdAndCache(unpacked);
        }
        if (unpacked.aumid.empty() &&
            cand.value.find(L'\\') == std::wstring::npos &&
            cand.value.find(L':') == std::wstring::npos) {
            unpacked.aumid = cand.value;
        }

        const bool is_uwp = (unpacked.type == "uwp_app");
        MigratedPinnedEntry entry{};
        entry.preferred_icon_is_uwp = is_uwp;
        entry.preferred_icon_source = is_uwp ? apps_parsing : std::wstring{};
        entry.item = std::move(unpacked);
        return FinalizeMigratedEntry(std::move(entry));
    }

    // 3. Not found in shell:AppsFolder
    if (IsNativeSettingsAumid(cand.value)) {
        return BuildNativeSettingsEntry(cand.fallback_name);
    }
    // If it was a packaged UWP app (P~... or AUMID with '!'), it is uninstalled or a ghost stub -> skip.
    if (cand.kind == RawPinKind::AppsFolderPackaged ||
        (cand.value.find(L'!') != std::wstring::npos &&
         cand.value.find(L":\\") == std::wstring::npos &&
         !IsUriSchemePath(cand.value))) {
        return std::nullopt;
    }

    // Win32 direct path / KnownFolder / physical folder / URI / document not in AppsFolder
    std::wstring expanded = ExpandKnownFolderGuidPrefix(TrimQuotesAndWhitespace(cand.value));
    if (expanded.find(L'%') != std::wstring::npos) {
        expanded = ProcessLauncher::ExpandEnvStrings(expanded);
    }
    if (expanded.empty()) {
        return std::nullopt;
    }

    if (IsNativeSettingsRootUri(expanded)) {
        return BuildNativeSettingsEntry(cand.fallback_name);
    }
    if (IsNativeFileExplorerVirtualClsid(expanded) || IsExplorerExePath(expanded)) {
        return BuildNativeFileExplorerEntry(cand.fallback_name);
    }

    const bool is_virtual_or_uri =
        IsUriSchemePath(expanded) ||
        StartsWithIgnoreCaseW(expanded, L"shell:") ||
        expanded.starts_with(L"::{");
    if (!is_virtual_or_uri && !IsStrictLocalDrivePath(expanded) && !expanded.starts_with(L"\\\\")) {
        // Unresolved Win32 AUMID (app uninstalled)
        return std::nullopt;
    }
    if (!is_virtual_or_uri && !LocalTargetExistsOnDisk(expanded)) {
        return std::nullopt;
    }

    core::PinnedAppItem unpacked =
        PinnedItemsManager::UnpackAndDecoupleTarget(expanded, cand.fallback_name);
    if (unpacked.id.empty()) {
        return std::nullopt;
    }
    if (unpacked.type != "uwp_app" && unpacked.type != "uri" && !LocalTargetExistsOnDisk(unpacked.target)) {
        return std::nullopt;
    }

    MigratedPinnedEntry entry{};
    entry.preferred_icon_is_uwp = (unpacked.type == "uwp_app");
    entry.preferred_icon_source =
        entry.preferred_icon_is_uwp ? unpacked.aumid : expanded;
    entry.item = std::move(unpacked);
    return FinalizeMigratedEntry(std::move(entry));
}

[[nodiscard]] bool TryExtractCandidatesFromJson(
    std::string_view json_text,
    std::vector<RawPinCandidate>& out) {
    out.clear();
    if (json_text.empty()) {
        return false;
    }
    JsonValue root{};
    MiniJsonParser parser(json_text);
    if (!parser.Parse(root) || root.kind != JsonValue::Kind::Object) {
        return false;
    }
    const JsonValue* pinned_list = root.Find("pinnedList");
    if (pinned_list == nullptr || pinned_list->kind != JsonValue::Kind::Array) {
        return false;
    }
    ExtractPinnedCandidatesRecursive(*pinned_list, out, 0);
    return !out.empty();
}

// ============================================================================
// Windows 11 Taskbar Pinned Items Extraction
// Priority 1: HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\Taskband\Favorites
// Priority 2: %APPDATA%\Microsoft\Internet Explorer\Quick Launch\User Pinned\TaskBar\*.lnk
// ============================================================================

[[nodiscard]] std::filesystem::path ResolveTaskbarPinnedLnkDir() {
    const std::wstring appdata = ProcessLauncher::ExpandEnvStrings(L"%APPDATA%");
    if (appdata.empty() || appdata.find(L'%') != std::wstring::npos) {
        return {};
    }
    return std::filesystem::path(appdata) /
           L"Microsoft" / L"Internet Explorer" / L"Quick Launch" / L"User Pinned" / L"TaskBar";
}

[[nodiscard]] bool IsValidTerminatedPidl(const uint8_t* data, size_t size) noexcept {
    if (data == nullptr || size < 2u) {
        return false;
    }
    size_t offset = 0;
    while (offset + 2u <= size) {
        const uint16_t cb = static_cast<uint16_t>(
            static_cast<uint16_t>(data[offset]) |
            (static_cast<uint16_t>(data[offset + 1u]) << 8u));
        if (cb == 0u) {
            return true;
        }
        if (cb < 2u || offset + cb > size) {
            return false;
        }
        offset += cb;
    }
    return false;
}

[[nodiscard]] std::wstring QueryNameFromPidl(PCIDLIST_ABSOLUTE pidl, SIGDN sigdn) {
    if (pidl == nullptr) {
        return {};
    }
    PWSTR raw = nullptr;
    if (SUCCEEDED(::SHGetNameFromIDList(pidl, sigdn, &raw)) && raw != nullptr) {
        std::wstring out(raw);
        ::CoTaskMemFree(raw);
        return out;
    }
    return {};
}

// Returns true if Taskband\Favorites existed and had a valid binary structure (even if empty).
[[nodiscard]] bool TryExtractTaskbarCandidatesFromRegistry(std::vector<RawPinCandidate>& out) {
    out.clear();

    HKEY key = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Taskband",
            0,
            KEY_READ,
            &key) != ERROR_SUCCESS ||
        key == nullptr) {
        return false;
    }

    DWORD value_type = 0;
    DWORD byte_size = 0;
    LSTATUS st = ::RegQueryValueExW(key, L"Favorites", nullptr, &value_type, nullptr, &byte_size);
    if (st != ERROR_SUCCESS || value_type != REG_BINARY ||
        byte_size == 0u || byte_size > kMaxMigrationFileBytes) {
        ::RegCloseKey(key);
        return false;
    }

    std::vector<uint8_t> blob(byte_size);
    st = ::RegQueryValueExW(key, L"Favorites", nullptr, &value_type, blob.data(), &byte_size);
    ::RegCloseKey(key);
    if (st != ERROR_SUCCESS || value_type != REG_BINARY || byte_size == 0u) {
        return false;
    }
    blob.resize(byte_size);

    const std::filesystem::path pinned_dir = ResolveTaskbarPinnedLnkDir();
    constexpr std::wstring_view kAppsFolderClsidPrefix =
        L"::{4234D49B-0245-4DF3-B780-3893943456E1}\\";

    size_t pos = 0;
    bool saw_valid_structure = false;
    while (pos < blob.size()) {
        const uint8_t tag = blob[pos];
        if (tag == 0xFFu) {
            saw_valid_structure = true;
            break;
        }
        if (tag != 0x00u || pos + 5u > blob.size()) {
            return saw_valid_structure;
        }

        const uint32_t pidl_size =
            static_cast<uint32_t>(blob[pos + 1u]) |
            (static_cast<uint32_t>(blob[pos + 2u]) << 8u) |
            (static_cast<uint32_t>(blob[pos + 3u]) << 16u) |
            (static_cast<uint32_t>(blob[pos + 4u]) << 24u);
        pos += 5u;

        if (pidl_size < 2u || pos + pidl_size > blob.size()) {
            return saw_valid_structure;
        }

        const uint8_t* pidl_bytes = blob.data() + pos;
        pos += pidl_size;

        if (!IsValidTerminatedPidl(pidl_bytes, pidl_size)) {
            continue;
        }
        saw_valid_structure = true;

        const auto* pidl = reinterpret_cast<PCIDLIST_ABSOLUTE>(pidl_bytes);
        const std::wstring display_name = QueryNameFromPidl(pidl, SIGDN_NORMALDISPLAY);
        const std::wstring fs_path = QueryNameFromPidl(pidl, SIGDN_FILESYSPATH);
        if (!fs_path.empty()) {
            out.push_back(RawPinCandidate{RawPinKind::DesktopAppLink, fs_path, display_name});
            continue;
        }

        std::wstring parsing = TrimQuotesAndWhitespace(
            QueryNameFromPidl(pidl, SIGDN_DESKTOPABSOLUTEPARSING));
        if (parsing.empty()) {
            continue;
        }

        if (StartsWithIgnoreCaseW(parsing, kAppsFolderClsidPrefix)) {
            parsing = parsing.substr(kAppsFolderClsidPrefix.size());
        } else if (StartsWithIgnoreCaseW(parsing, L"shell:AppsFolder\\")) {
            parsing = parsing.substr(17u);
        }

        if (EndsWithIgnoreCaseW(parsing, L".lnk") &&
            parsing.find(L'\\') == std::wstring::npos &&
            parsing.find(L':') == std::wstring::npos &&
            !pinned_dir.empty()) {
            const std::filesystem::path full_lnk = pinned_dir / parsing;
            out.push_back(RawPinCandidate{
                RawPinKind::DesktopAppLink, full_lnk.wstring(), display_name});
            continue;
        }

        const bool looks_packaged =
            (parsing.find(L'!') != std::wstring::npos &&
             parsing.find(L":\\") == std::wstring::npos &&
             !IsUriSchemePath(parsing));
        out.push_back(RawPinCandidate{
            looks_packaged ? RawPinKind::AppsFolderPackaged : RawPinKind::AppsFolderWin32,
            std::move(parsing),
            display_name});
    }

    return saw_valid_structure;
}

void CollectTaskbarCandidatesFromPinnedDir(std::vector<RawPinCandidate>& out) {
    out.clear();
    const std::filesystem::path pinned_dir = ResolveTaskbarPinnedLnkDir();
    if (pinned_dir.empty()) {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(pinned_dir, ec) || !std::filesystem::is_directory(pinned_dir, ec)) {
        return;
    }

    std::vector<std::filesystem::path> lnk_files;
    for (const auto& entry : std::filesystem::directory_iterator(pinned_dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code f_ec;
        if (!entry.is_regular_file(f_ec)) {
            continue;
        }
        const std::wstring ext = entry.path().extension().wstring();
        if (EqualsCaseInsensitiveAsciiW(ext, L".lnk")) {
            lnk_files.push_back(entry.path());
        }
    }

    std::sort(lnk_files.begin(), lnk_files.end(), [](const auto& a, const auto& b) {
        return ToLowerAsciiW(a.filename().wstring()) < ToLowerAsciiW(b.filename().wstring());
    });

    out.reserve(lnk_files.size());
    for (const auto& lnk : lnk_files) {
        std::wstring display_name;
        Microsoft::WRL::ComPtr<IShellItem> shell_item;
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                lnk.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) &&
            shell_item) {
            PWSTR raw = nullptr;
            if (SUCCEEDED(shell_item->GetDisplayName(SIGDN_NORMALDISPLAY, &raw)) && raw != nullptr) {
                display_name.assign(raw);
                ::CoTaskMemFree(raw);
            }
        }
        if (display_name.empty()) {
            display_name = lnk.stem().wstring();
        }
        out.push_back(RawPinCandidate{RawPinKind::DesktopAppLink, lnk.wstring(), std::move(display_name)});
    }
}

[[nodiscard]] std::vector<MigratedPinnedEntry> ResolveAndDeduplicateCandidates(
    const std::vector<RawPinCandidate>& candidates,
    bool build_start_menu_index) {
    if (candidates.empty()) {
        return {};
    }

    StartMenuShortcutIndex lnk_index{};
    if (build_start_menu_index) {
        lnk_index.Build();
    }

    std::vector<MigratedPinnedEntry> result;
    result.reserve(candidates.size());
    std::unordered_set<std::string> seen_ids;
    seen_ids.reserve(candidates.size());
    bool has_file_manager = false;

    for (const auto& cand : candidates) {
        auto resolved = ResolveCandidate(cand, lnk_index);
        if (!resolved.has_value() || resolved->item.id.empty()) {
            continue;
        }
        const bool is_fm = EqualsCaseInsensitiveAsciiW(resolved->item.aumid, kFileManagerAumid);
        if (is_fm && has_file_manager) {
            continue;
        }
        if (seen_ids.insert(resolved->item.id).second) {
            if (is_fm) {
                has_file_manager = true;
            }
            result.push_back(std::move(*resolved));
        }
    }

    return result;
}

class ScopedMigrationComMta {
public:
    ScopedMigrationComMta() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        should_uninit_ = SUCCEEDED(hr);
    }
    ~ScopedMigrationComMta() noexcept {
        if (should_uninit_) {
            ::CoUninitialize();
        }
    }
    ScopedMigrationComMta(const ScopedMigrationComMta&) = delete;
    ScopedMigrationComMta& operator=(const ScopedMigrationComMta&) = delete;

private:
    bool should_uninit_ = false;
};

} // namespace

std::vector<MigratedPinnedEntry> Win11StartMenuMigrator::CollectPinnedItems(
    const std::filesystem::path& snapshot_json_path) {
    ScopedMigrationComMta com_scope;
    std::vector<RawPinCandidate> candidates;

    // Priority 1: Pre-switch official Export-StartLayout snapshot (one-time staging file)
    if (!snapshot_json_path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(snapshot_json_path, ec)) {
            std::vector<uint8_t> raw_bytes;
            if (ReadBoundedBytes(snapshot_json_path, raw_bytes)) {
                const std::string_view snap_text(
                    reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size());
                (void)TryExtractCandidatesFromJson(snap_text, candidates);
            }
            std::filesystem::remove(snapshot_json_path, ec);
        }
    }

    // Priority 2: Offline decryption of Win11 StartMenuExperienceHost start2.bin
    if (candidates.empty()) {
        const std::filesystem::path start2_path = ResolveDefaultStart2BinPath();
        std::string start2_json;
        if (!start2_path.empty() && DecryptStart2BinFile(start2_path, start2_json)) {
            (void)TryExtractCandidatesFromJson(start2_json, candidates);
        }
    }

    return ResolveAndDeduplicateCandidates(candidates, true);
}

std::vector<MigratedPinnedEntry> Win11StartMenuMigrator::CollectTaskbarPinnedItems() {
    ScopedMigrationComMta com_scope;
    std::vector<RawPinCandidate> candidates;

    // Priority 1: HKCU\...\Explorer\Taskband\Favorites PIDL stream (exact display order + UWP/MSIX)
    const bool parsed_registry = TryExtractTaskbarCandidatesFromRegistry(candidates);

    // Priority 2: Offline fallback to User Pinned\TaskBar\*.lnk only if Favorites was missing/corrupt
    if (!parsed_registry) {
        CollectTaskbarCandidatesFromPinnedDir(candidates);
    }

    bool needs_start_menu_index = false;
    for (const auto& cand : candidates) {
        if (cand.kind != RawPinKind::DesktopAppLink) {
            needs_start_menu_index = true;
            break;
        }
    }

    return ResolveAndDeduplicateCandidates(candidates, needs_start_menu_index);
}

} // namespace liteshell::shell_view
