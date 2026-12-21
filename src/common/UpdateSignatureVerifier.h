#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace liteshell::update_security {

inline constexpr uint64_t kMaxManifestBytes = 64ULL * 1024ULL;               // 64 KB
inline constexpr uint64_t kMaxSignatureBytes = 1024ULL;                      // 1 KB (RSA-3072 sig = 384 B)
inline constexpr uint64_t kMaxUpdateZipBytes = 256ULL * 1024ULL * 1024ULL;   // 256 MB

inline constexpr wchar_t kManifestFileNameW[] = L"SHA256SUMS.txt";
inline constexpr wchar_t kSignatureFileNameW[] = L"SHA256SUMS.txt.sig";

// Pinned RSA-3072 release signing public keys (X.509 SubjectPublicKeyInfo DER).
// Stored as a list so future key rotation can ship [old_key, new_key] in a transition release.
inline constexpr std::array<uint8_t, 422> kReleaseSigningPublicKeyV1 = {
    0x30, 0x82, 0x01, 0xA2, 0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01,
    0x01, 0x05, 0x00, 0x03, 0x82, 0x01, 0x8F, 0x00, 0x30, 0x82, 0x01, 0x8A, 0x02, 0x82, 0x01, 0x81,
    0x00, 0xA7, 0xAC, 0xAE, 0xC2, 0x90, 0xEC, 0x46, 0xF7, 0xBA, 0x0D, 0xBC, 0x44, 0x50, 0xC9, 0xD2,
    0xC0, 0xA0, 0x68, 0x13, 0xB5, 0x0E, 0x35, 0x55, 0x9C, 0x04, 0xA9, 0xA2, 0x88, 0x02, 0x03, 0x6B,
    0x5B, 0xA4, 0x0A, 0x6D, 0x71, 0x2D, 0xAB, 0x9A, 0x48, 0xD4, 0x10, 0x48, 0x65, 0xB2, 0x0B, 0xCB,
    0x4C, 0xB2, 0x29, 0xCB, 0x9D, 0x92, 0x31, 0xAB, 0x48, 0xD6, 0xAC, 0x69, 0xE6, 0xCD, 0xD2, 0xB1,
    0xCA, 0x46, 0xD1, 0xF7, 0xA8, 0x5C, 0xD4, 0x28, 0x82, 0x71, 0xA3, 0x69, 0xC8, 0x78, 0x73, 0xAE,
    0xCE, 0x6C, 0x47, 0xAD, 0x40, 0x50, 0x86, 0x8F, 0x05, 0xAE, 0x76, 0x98, 0xE6, 0xF8, 0x10, 0xF5,
    0xEB, 0x2A, 0x0A, 0x59, 0xBC, 0xC5, 0xCF, 0x90, 0x12, 0x3D, 0x1F, 0x28, 0x4A, 0xF7, 0x21, 0xE2,
    0x12, 0x40, 0xCF, 0x55, 0x07, 0xA9, 0xC4, 0x22, 0x37, 0xF2, 0x21, 0x89, 0x7E, 0xB7, 0x1E, 0x77,
    0xB5, 0x23, 0x80, 0xB8, 0x33, 0xB7, 0x89, 0x2C, 0x53, 0x4A, 0xFA, 0xB1, 0x3A, 0x48, 0x58, 0xE2,
    0x57, 0xB8, 0xEA, 0x01, 0x6D, 0xB3, 0x53, 0xE8, 0xF3, 0xEF, 0x35, 0xAB, 0x8C, 0x3F, 0x70, 0x69,
    0xA9, 0x0B, 0xEA, 0xDA, 0x18, 0x50, 0x04, 0xB8, 0x3A, 0x1B, 0x70, 0x7D, 0x9D, 0x71, 0x3B, 0x45,
    0xB0, 0xFC, 0xEF, 0x1E, 0xA2, 0x82, 0x44, 0xD8, 0x39, 0xA8, 0x7C, 0x52, 0x0C, 0x12, 0xBA, 0x97,
    0x51, 0x61, 0x5E, 0x24, 0x2F, 0x20, 0x29, 0x87, 0xBD, 0x77, 0xC3, 0xD3, 0x2A, 0xF9, 0x6D, 0x7A,
    0x49, 0x38, 0xD8, 0xF2, 0x1B, 0x52, 0x18, 0x77, 0x3B, 0xB1, 0x8D, 0xAA, 0xA1, 0x63, 0xFE, 0x46,
    0x83, 0x97, 0x69, 0x30, 0x4C, 0xAE, 0x71, 0xCB, 0x7C, 0xBB, 0x0E, 0x64, 0xDA, 0xE1, 0x6E, 0x6A,
    0x80, 0x5F, 0xEB, 0x63, 0x2F, 0xF8, 0x49, 0x63, 0xF8, 0x67, 0xA7, 0x14, 0x4B, 0x6A, 0x1B, 0x9C,
    0x71, 0x68, 0xDB, 0xE0, 0xA5, 0x11, 0xF7, 0x65, 0x65, 0xDB, 0xDB, 0xCE, 0xCA, 0xFA, 0x0D, 0x4B,
    0xD0, 0x47, 0x49, 0x49, 0x4F, 0xEF, 0x03, 0x1D, 0x18, 0x3B, 0x77, 0xB4, 0xE1, 0xA9, 0xD4, 0x10,
    0x23, 0xD0, 0x9A, 0xED, 0x7F, 0xA3, 0xC2, 0x06, 0xD9, 0x90, 0xBA, 0xA9, 0xA3, 0xE1, 0x71, 0xB4,
    0xE5, 0xAB, 0x27, 0x55, 0xEA, 0x38, 0x48, 0x24, 0x9D, 0x6B, 0x9D, 0x96, 0x60, 0xCB, 0x59, 0xBE,
    0x5A, 0x20, 0x50, 0x2C, 0x14, 0x8C, 0x71, 0xD0, 0x68, 0x99, 0xB7, 0xE6, 0x14, 0xAA, 0x02, 0x3C,
    0x96, 0x50, 0x60, 0x25, 0xF6, 0x99, 0x4F, 0xDB, 0x9C, 0xB1, 0x12, 0xE7, 0x99, 0x43, 0xBB, 0x03,
    0xE0, 0x6D, 0x1F, 0x7C, 0x33, 0xF0, 0xB3, 0x8D, 0x0E, 0x67, 0x7F, 0x47, 0x2A, 0x00, 0xA1, 0xC2,
    0x8B, 0xA6, 0x64, 0xD4, 0x88, 0x88, 0x98, 0xB8, 0xE4, 0x9B, 0x54, 0x08, 0xB6, 0x37, 0xA3, 0xC0,
    0x85, 0x02, 0x03, 0x01, 0x00, 0x01,
};

inline constexpr std::array<std::span<const uint8_t>, 1> kPinnedUpdatePublicKeys = {
    std::span<const uint8_t>{kReleaseSigningPublicKeyV1},
};

[[nodiscard]] inline constexpr std::string_view GetNativeTargetAssetFileName() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "LiteShell-win-arm64.zip";
#else
    return "LiteShell-win-x64.zip";
#endif
}

[[nodiscard]] inline constexpr std::wstring_view GetNativeTargetAssetFileNameW() noexcept {
#if defined(_M_ARM64) || defined(__aarch64__)
    return L"LiteShell-win-arm64.zip";
#else
    return L"LiteShell-win-x64.zip";
#endif
}

struct SemVer {
    uint32_t major{0};
    uint32_t minor{0};
    uint32_t patch{0};

    [[nodiscard]] bool operator>(const SemVer& rhs) const noexcept {
        return std::tie(major, minor, patch) > std::tie(rhs.major, rhs.minor, rhs.patch);
    }
    [[nodiscard]] bool operator==(const SemVer& rhs) const noexcept {
        return std::tie(major, minor, patch) == std::tie(rhs.major, rhs.minor, rhs.patch);
    }
};

[[nodiscard]] inline std::optional<SemVer> ParseSemVer(std::string_view raw) noexcept {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() &&
           (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) {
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

[[nodiscard]] inline std::string NormalizeSemVerString(std::string_view raw) {
    const auto parsed = ParseSemVer(raw);
    if (!parsed.has_value()) {
        return {};
    }
    return std::to_string(parsed->major) + "." +
           std::to_string(parsed->minor) + "." +
           std::to_string(parsed->patch);
}

[[nodiscard]] inline bool IsStrictlyNewerSemVer(
    std::string_view candidate,
    std::string_view current) noexcept {
    const auto lhs = ParseSemVer(candidate);
    const auto rhs = ParseSemVer(current);
    return lhs.has_value() && rhs.has_value() && (*lhs > *rhs);
}

[[nodiscard]] inline std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

[[nodiscard]] inline std::string BytesToLowerHex(std::span<const uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

[[nodiscard]] inline bool ComputeSha256Digest(
    std::span<const uint8_t> data,
    std::array<uint8_t, 32>& out_digest) noexcept {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD obj_len = 0;
    DWORD cb = 0;
    bool ok = false;

    if (BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
        BCRYPT_SUCCESS(::BCryptGetProperty(
            alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0)) &&
        obj_len > 0) {
        std::vector<uint8_t> hash_obj(obj_len);
        if (BCRYPT_SUCCESS(::BCryptCreateHash(
                alg, &hash, hash_obj.data(), static_cast<ULONG>(hash_obj.size()), nullptr, 0, 0))) {
            const ULONG len = static_cast<ULONG>(data.size());
            if ((len == 0 || BCRYPT_SUCCESS(::BCryptHashData(hash, const_cast<PUCHAR>(data.data()), len, 0))) &&
                BCRYPT_SUCCESS(::BCryptFinishHash(hash, out_digest.data(), static_cast<ULONG>(out_digest.size()), 0))) {
                ok = true;
            }
        }
    }

    if (hash != nullptr) {
        ::BCryptDestroyHash(hash);
    }
    if (alg != nullptr) {
        ::BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

[[nodiscard]] inline std::string ComputeFileHandleSha256Hex(HANDLE hFile, uint64_t max_bytes) {
    if (hFile == nullptr || hFile == INVALID_HANDLE_VALUE) {
        return {};
    }

    LARGE_INTEGER zero{};
    if (::SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN) == FALSE) {
        return {};
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD obj_len = 0;
    DWORD cb = 0;
    std::array<uint8_t, 32> digest{};
    bool ok = false;

    if (BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
        BCRYPT_SUCCESS(::BCryptGetProperty(
            alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0)) &&
        obj_len > 0) {
        std::vector<uint8_t> hash_obj(obj_len);
        if (BCRYPT_SUCCESS(::BCryptCreateHash(
                alg, &hash, hash_obj.data(), static_cast<ULONG>(hash_obj.size()), nullptr, 0, 0))) {
            std::vector<uint8_t> buf(64 * 1024);
            uint64_t total_read = 0;
            bool read_ok = true;
            for (;;) {
                DWORD bytes_read = 0;
                if (::ReadFile(hFile, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read, nullptr) == FALSE) {
                    read_ok = false;
                    break;
                }
                if (bytes_read == 0) {
                    break;
                }
                total_read += bytes_read;
                if (total_read > max_bytes) {
                    read_ok = false;
                    break;
                }
                if (!BCRYPT_SUCCESS(::BCryptHashData(hash, buf.data(), bytes_read, 0))) {
                    read_ok = false;
                    break;
                }
            }
            if (read_ok && total_read > 0 &&
                BCRYPT_SUCCESS(::BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0))) {
                ok = true;
            }
        }
    }

    if (hash != nullptr) {
        ::BCryptDestroyHash(hash);
    }
    if (alg != nullptr) {
        ::BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok ? BytesToLowerHex(digest) : std::string{};
}

[[nodiscard]] inline bool VerifyRsaPssSha256WithSpkiKey(
    std::span<const uint8_t> spki_der,
    std::span<const uint8_t> sha256_digest,
    std::span<const uint8_t> signature) noexcept {
    if (spki_der.empty() || sha256_digest.size() != 32 ||
        signature.empty() || signature.size() > kMaxSignatureBytes) {
        return false;
    }

    CERT_PUBLIC_KEY_INFO* pub_info = nullptr;
    DWORD pub_info_cb = 0;
    if (::CryptDecodeObjectEx(
            X509_ASN_ENCODING,
            X509_PUBLIC_KEY_INFO,
            spki_der.data(),
            static_cast<DWORD>(spki_der.size()),
            CRYPT_DECODE_ALLOC_FLAG,
            nullptr,
            &pub_info,
            &pub_info_cb) == FALSE ||
        pub_info == nullptr) {
        return false;
    }

    BCRYPT_KEY_HANDLE key_handle = nullptr;
    const BOOL imported = ::CryptImportPublicKeyInfoEx2(
        X509_ASN_ENCODING,
        pub_info,
        0,
        nullptr,
        &key_handle);
    ::LocalFree(pub_info);

    if (imported == FALSE || key_handle == nullptr) {
        return false;
    }

    BCRYPT_PSS_PADDING_INFO pss_info{};
    pss_info.pszAlgId = BCRYPT_SHA256_ALGORITHM;
    pss_info.cbSalt = 32; // Matches OpenSSL -sigopt rsa_pss_saltlen:digest for SHA-256

    const NTSTATUS status = ::BCryptVerifySignature(
        key_handle,
        &pss_info,
        const_cast<PUCHAR>(sha256_digest.data()),
        static_cast<ULONG>(sha256_digest.size()),
        const_cast<PUCHAR>(signature.data()),
        static_cast<ULONG>(signature.size()),
        BCRYPT_PAD_PSS);

    ::BCryptDestroyKey(key_handle);
    return BCRYPT_SUCCESS(status);
}

[[nodiscard]] inline bool VerifyPinnedManifestSignature(
    std::span<const uint8_t> manifest_bytes,
    std::span<const uint8_t> signature_bytes) noexcept {
    if (manifest_bytes.empty() || manifest_bytes.size() > kMaxManifestBytes ||
        signature_bytes.empty() || signature_bytes.size() > kMaxSignatureBytes) {
        return false;
    }

    std::array<uint8_t, 32> digest{};
    if (!ComputeSha256Digest(manifest_bytes, digest)) {
        return false;
    }

    for (const auto& spki : kPinnedUpdatePublicKeys) {
        if (VerifyRsaPssSha256WithSpkiKey(spki, digest, signature_bytes)) {
            return true;
        }
    }
    return false;
}

// Parses a signed SHA256SUMS.txt manifest:
//   # version: 1.2.3
//   <64-hex>  LiteShell-win-x64.zip
//   <64-hex>  LiteShell-win-arm64.zip
// Fails closed if the # version header is missing/duplicated/malformed or if the target asset
// entry is missing/duplicated.
[[nodiscard]] inline bool ParseSignedManifest(
    std::string_view manifest_text,
    std::string_view asset_name,
    std::string& out_version,
    std::string& out_expected_sha256_hex) {
    out_version.clear();
    out_expected_sha256_hex.clear();

    if (manifest_text.empty() || manifest_text.size() > kMaxManifestBytes || asset_name.empty()) {
        return false;
    }

    // Strip UTF-8 BOM if present
    if (manifest_text.size() >= 3 &&
        static_cast<uint8_t>(manifest_text[0]) == 0xEF &&
        static_cast<uint8_t>(manifest_text[1]) == 0xBB &&
        static_cast<uint8_t>(manifest_text[2]) == 0xBF) {
        manifest_text.remove_prefix(3);
    }

    const std::string target_lower = ToLowerAscii(asset_name);
    bool found_version = false;
    bool found_asset = false;

    size_t pos = 0;
    while (pos < manifest_text.size()) {
        size_t eol = manifest_text.find('\n', pos);
        if (eol == std::string_view::npos) {
            eol = manifest_text.size();
        }
        std::string_view line = manifest_text.substr(pos, eol - pos);
        pos = (eol < manifest_text.size()) ? (eol + 1) : manifest_text.size();

        while (!line.empty() &&
               (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.remove_suffix(1);
        }
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
            line.remove_prefix(1);
        }
        if (line.empty()) {
            continue;
        }

        if (line.front() == '#') {
            std::string_view comment = line.substr(1);
            while (!comment.empty() && (comment.front() == ' ' || comment.front() == '\t')) {
                comment.remove_prefix(1);
            }
            const std::string comment_lower = ToLowerAscii(comment);
            constexpr std::string_view kVersionPrefix = "version:";
            if (comment_lower.starts_with(kVersionPrefix)) {
                if (found_version) {
                    return false; // Reject ambiguous duplicate version headers
                }
                const std::string norm = NormalizeSemVerString(comment.substr(kVersionPrefix.size()));
                if (norm.empty()) {
                    return false;
                }
                out_version = norm;
                found_version = true;
            }
            continue;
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
        if (line[64] != ' ' && line[64] != '\t') {
            continue;
        }
        std::string_view rest = line.substr(64);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '*')) {
            rest.remove_prefix(1);
        }
        if (const size_t slash = rest.find_last_of("/\\"); slash != std::string_view::npos) {
            rest = rest.substr(slash + 1);
        }
        if (ToLowerAscii(rest) == target_lower) {
            if (found_asset) {
                return false; // Reject ambiguous duplicate asset entries
            }
            out_expected_sha256_hex = ToLowerAscii(hex);
            found_asset = true;
        }
    }

    return found_version && found_asset;
}

[[nodiscard]] inline bool IsPathReparsePoint(const wchar_t* path) noexcept {
    if (path == nullptr || path[0] == L'\0') {
        return true;
    }
    const DWORD attrs = ::GetFileAttributesW(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

[[nodiscard]] inline bool SafeOpenRegularFileNoReparse(
    const wchar_t* path,
    uint64_t max_bytes,
    HANDLE& out_handle,
    uint64_t& out_size) noexcept {
    out_handle = INVALID_HANDLE_VALUE;
    out_size = 0;

    if (path == nullptr || path[0] == L'\0') {
        return false;
    }

    HANDLE h = ::CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN |
            SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    if (::GetFileType(h) != FILE_TYPE_DISK) {
        ::CloseHandle(h);
        return false;
    }

    BY_HANDLE_FILE_INFORMATION info{};
    if (::GetFileInformationByHandle(h, &info) == FALSE ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        ::CloseHandle(h);
        return false;
    }

    const uint64_t file_size =
        (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | static_cast<uint64_t>(info.nFileSizeLow);
    if (file_size == 0 || file_size > max_bytes) {
        ::CloseHandle(h);
        return false;
    }

    out_handle = h;
    out_size = file_size;
    return true;
}

[[nodiscard]] inline bool ReadAllBytesFromHandle(
    HANDLE hFile,
    uint64_t max_bytes,
    std::vector<uint8_t>& out_bytes) {
    out_bytes.clear();
    if (hFile == nullptr || hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER file_size{};
    if (::GetFileSizeEx(hFile, &file_size) == FALSE ||
        file_size.QuadPart <= 0 ||
        static_cast<uint64_t>(file_size.QuadPart) > max_bytes) {
        return false;
    }

    LARGE_INTEGER zero{};
    if (::SetFilePointerEx(hFile, zero, nullptr, FILE_BEGIN) == FALSE) {
        return false;
    }

    out_bytes.resize(static_cast<size_t>(file_size.QuadPart));
    size_t offset = 0;
    while (offset < out_bytes.size()) {
        const DWORD to_read = static_cast<DWORD>(
            (std::min)(out_bytes.size() - offset, static_cast<size_t>(64 * 1024)));
        DWORD read_now = 0;
        if (::ReadFile(hFile, out_bytes.data() + offset, to_read, &read_now, nullptr) == FALSE ||
            read_now == 0) {
            out_bytes.clear();
            return false;
        }
        offset += read_now;
    }
    return true;
}

// Verifies SHA256SUMS.txt + SHA256SUMS.txt.sig + LiteShell-win-<arch>.zip inside a directory
// using already-opened no-reparse handles. Enforces pinned RSA-3072 PSS signature, version
// header (> current_version and optionally == expected_version), and ZIP SHA-256.
[[nodiscard]] inline bool VerifyUpdatePackageDirectory(
    const std::wstring& dir_path,
    std::string_view current_version,
    std::string_view expected_version_or_empty,
    std::string& out_verified_version,
    std::string& out_verified_sha256) {
    out_verified_version.clear();
    out_verified_sha256.clear();

    if (dir_path.empty() || IsPathReparsePoint(dir_path.c_str())) {
        return false;
    }

    std::wstring base = dir_path;
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    if (base.empty()) {
        return false;
    }

    const std::wstring manifest_path = base + L"\\" + kManifestFileNameW;
    const std::wstring sig_path = base + L"\\" + kSignatureFileNameW;
    const std::wstring zip_path = base + L"\\" + std::wstring(GetNativeTargetAssetFileNameW());

    HANDLE hManifest = INVALID_HANDLE_VALUE;
    HANDLE hSig = INVALID_HANDLE_VALUE;
    HANDLE hZip = INVALID_HANDLE_VALUE;
    uint64_t manifest_size = 0;
    uint64_t sig_size = 0;
    uint64_t zip_size = 0;

    auto close_all = [&]() noexcept {
        if (hManifest != INVALID_HANDLE_VALUE) { ::CloseHandle(hManifest); hManifest = INVALID_HANDLE_VALUE; }
        if (hSig != INVALID_HANDLE_VALUE) { ::CloseHandle(hSig); hSig = INVALID_HANDLE_VALUE; }
        if (hZip != INVALID_HANDLE_VALUE) { ::CloseHandle(hZip); hZip = INVALID_HANDLE_VALUE; }
    };

    if (!SafeOpenRegularFileNoReparse(manifest_path.c_str(), kMaxManifestBytes, hManifest, manifest_size) ||
        !SafeOpenRegularFileNoReparse(sig_path.c_str(), kMaxSignatureBytes, hSig, sig_size) ||
        !SafeOpenRegularFileNoReparse(zip_path.c_str(), kMaxUpdateZipBytes, hZip, zip_size)) {
        close_all();
        return false;
    }

    std::vector<uint8_t> manifest_bytes;
    std::vector<uint8_t> sig_bytes;
    if (!ReadAllBytesFromHandle(hManifest, kMaxManifestBytes, manifest_bytes) ||
        !ReadAllBytesFromHandle(hSig, kMaxSignatureBytes, sig_bytes)) {
        close_all();
        return false;
    }

    if (!VerifyPinnedManifestSignature(manifest_bytes, sig_bytes)) {
        close_all();
        return false;
    }

    const std::string_view manifest_view(
        reinterpret_cast<const char*>(manifest_bytes.data()), manifest_bytes.size());
    std::string signed_version;
    std::string expected_sha256;
    if (!ParseSignedManifest(manifest_view, GetNativeTargetAssetFileName(), signed_version, expected_sha256)) {
        close_all();
        return false;
    }

    if (!IsStrictlyNewerSemVer(signed_version, current_version)) {
        close_all();
        return false;
    }

    if (!expected_version_or_empty.empty()) {
        const std::string expected_norm = NormalizeSemVerString(expected_version_or_empty);
        if (expected_norm.empty() || signed_version != expected_norm) {
            close_all();
            return false;
        }
    }

    const std::string actual_sha256 = ComputeFileHandleSha256Hex(hZip, kMaxUpdateZipBytes);
    close_all();

    if (actual_sha256.empty() || actual_sha256 != expected_sha256) {
        return false;
    }

    out_verified_version = std::move(signed_version);
    out_verified_sha256 = std::move(expected_sha256);
    return true;
}

} // namespace liteshell::update_security
