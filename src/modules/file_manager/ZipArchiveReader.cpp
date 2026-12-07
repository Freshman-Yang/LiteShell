#include "os/pch.h"
#include "modules/file_manager/ZipArchiveReader.h"
#include "os/system/FileSystemUtils.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace liteshell::modules::file_manager {

namespace {

constexpr uint32_t kSigLocalFileHeader = 0x04034B50U;
constexpr uint32_t kSigCentralDirHeader = 0x02014B50U;
constexpr uint32_t kSigEocd = 0x06054B50U;
constexpr uint32_t kSigZip64EocdLocator = 0x07064B50U;
constexpr uint32_t kSigZip64Eocd = 0x06064B50U;

constexpr uint64_t kMaxSingleExtractBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GiB safety cap
constexpr size_t kMaxCentralDirBytes = 64ULL * 1024ULL * 1024ULL;              // 64 MiB safety cap

struct ScopedFileHandle {
    HANDLE handle{INVALID_HANDLE_VALUE};
    ScopedFileHandle() noexcept = default;
    explicit ScopedFileHandle(HANDLE h) noexcept : handle(h) {}
    ~ScopedFileHandle() noexcept {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            ::CloseHandle(handle);
        }
    }
    ScopedFileHandle(const ScopedFileHandle&) = delete;
    ScopedFileHandle& operator=(const ScopedFileHandle&) = delete;
    [[nodiscard]] bool Valid() const noexcept {
        return handle != INVALID_HANDLE_VALUE && handle != nullptr;
    }
};

[[nodiscard]] uint16_t ReadU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

[[nodiscard]] uint32_t ReadU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

[[nodiscard]] uint64_t ReadU64(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(ReadU32(p)) | (static_cast<uint64_t>(ReadU32(p + 4)) << 32U);
}

[[nodiscard]] bool ReadExactAt(HANDLE h, uint64_t offset, void* buf, size_t len) noexcept {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!::SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
        return false;
    }
    auto* dst = static_cast<uint8_t*>(buf);
    size_t remaining = len;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(remaining, 64ULL * 1024ULL * 1024ULL));
        DWORD read_bytes = 0;
        if (!::ReadFile(h, dst, chunk, &read_bytes, nullptr) || read_bytes == 0) {
            return false;
        }
        dst += read_bytes;
        remaining -= read_bytes;
    }
    return true;
}

[[nodiscard]] bool WriteAll(HANDLE h, const void* buf, size_t len) noexcept {
    const auto* src = static_cast<const uint8_t*>(buf);
    size_t remaining = len;
    while (remaining > 0) {
        const DWORD chunk = static_cast<DWORD>((std::min<size_t>)(remaining, 64ULL * 1024ULL * 1024ULL));
        DWORD written = 0;
        if (!::WriteFile(h, src, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        src += written;
        remaining -= written;
    }
    return true;
}

[[nodiscard]] bool EndsWithZipIcase(std::wstring_view sv) noexcept {
    if (sv.size() < 4) {
        return false;
    }
    const size_t n = sv.size();
    return sv[n - 4] == L'.' &&
           ::towlower(sv[n - 3]) == L'z' &&
           ::towlower(sv[n - 2]) == L'i' &&
           ::towlower(sv[n - 1]) == L'p';
}

[[nodiscard]] bool EqualsIcase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (::towlower(a[i]) != ::towlower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring ToLowerCopy(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(::towlower(ch));
    }
    return out;
}

[[nodiscard]] std::wstring NormalizeInnerPath(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size());
    bool prev_slash = false;
    for (wchar_t ch : raw) {
        if (ch == L'\\' || ch == L'/') {
            if (!out.empty() && !prev_slash) {
                out.push_back(L'/');
            }
            prev_slash = true;
        } else {
            out.push_back(ch);
            prev_slash = false;
        }
    }
    while (!out.empty() && out.back() == L'/') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] bool IsSafeInnerPath(std::wstring_view norm) noexcept {
    if (norm.empty()) {
        return false;
    }
    if (norm.front() == L'/' || norm.find(L':') != std::wstring_view::npos) {
        return false;
    }
    size_t start = 0;
    while (start <= norm.size()) {
        const size_t sep = norm.find(L'/', start);
        const std::wstring_view seg =
            (sep == std::wstring_view::npos) ? norm.substr(start) : norm.substr(start, sep - start);
        if (seg == L".." || seg == L".") {
            return false;
        }
        if (sep == std::wstring_view::npos) {
            break;
        }
        start = sep + 1;
    }
    return true;
}

[[nodiscard]] std::wstring DecodeZipEntryName(
    const uint8_t* name_bytes,
    size_t name_len,
    uint16_t general_flags,
    const uint8_t* extra,
    size_t extra_len) {
    if (name_len == 0) {
        return {};
    }

    auto decode_cp = [](UINT cp, DWORD flags, const char* data, int len) -> std::wstring {
        if (len <= 0) {
            return {};
        }
        const int needed = ::MultiByteToWideChar(cp, flags, data, len, nullptr, 0);
        if (needed <= 0) {
            return {};
        }
        std::wstring out(static_cast<size_t>(needed), L'\0');
        if (::MultiByteToWideChar(cp, flags, data, len, out.data(), needed) <= 0) {
            return {};
        }
        return out;
    };

    const auto* raw_chars = reinterpret_cast<const char*>(name_bytes);
    const int raw_len = static_cast<int>(name_len);

    // 1. General Purpose Bit 11 explicitly indicates UTF-8.
    if ((general_flags & 0x0800U) != 0) {
        std::wstring s = decode_cp(CP_UTF8, 0, raw_chars, raw_len);
        if (!s.empty()) {
            return s;
        }
    }

    // 2. Info-ZIP Unicode Path Extra Field (Header ID 0x7075).
    size_t pos = 0;
    while (pos + 4 <= extra_len) {
        const uint16_t hid = ReadU16(extra + pos);
        const uint16_t hsz = ReadU16(extra + pos + 2);
        pos += 4;
        if (pos + hsz > extra_len) {
            break;
        }
        if (hid == 0x7075U && hsz > 5 && extra[pos] == 1) {
            const auto* u_chars = reinterpret_cast<const char*>(extra + pos + 5);
            const int u_len = static_cast<int>(hsz - 5);
            std::wstring s = decode_cp(CP_UTF8, MB_ERR_INVALID_CHARS, u_chars, u_len);
            if (!s.empty()) {
                return s;
            }
        }
        pos += hsz;
    }

    // 3. Try strict UTF-8 first; if invalid (e.g. GBK/CP936 zips from WeChat/QQ), fall back to CP_ACP.
    std::wstring utf8_try = decode_cp(CP_UTF8, MB_ERR_INVALID_CHARS, raw_chars, raw_len);
    if (!utf8_try.empty()) {
        return utf8_try;
    }
    std::wstring acp_try = decode_cp(CP_ACP, 0, raw_chars, raw_len);
    if (!acp_try.empty()) {
        return acp_try;
    }
    return decode_cp(CP_OEMCP, 0, raw_chars, raw_len);
}

[[nodiscard]] uint64_t DosTimeToFileTime100ns(uint16_t dos_date, uint16_t dos_time) noexcept {
    FILETIME local_ft{};
    if (!::DosDateTimeToFileTime(dos_date, dos_time, &local_ft)) {
        return 0;
    }
    FILETIME utc_ft{};
    if (!::LocalFileTimeToFileTime(&local_ft, &utc_ft)) {
        utc_ft = local_ft;
    }
    ULARGE_INTEGER uli{};
    uli.LowPart = utc_ft.dwLowDateTime;
    uli.HighPart = utc_ft.dwHighDateTime;
    return uli.QuadPart;
}

struct CentralDirEntry {
    std::wstring norm_path; // normalized with '/', no leading/trailing '/'
    bool is_directory{false};
    bool is_encrypted{false};
    uint16_t method{0};
    uint64_t compressed_size{0};
    uint64_t uncompressed_size{0};
    uint64_t local_header_offset{0};
    uint64_t last_write_time_100ns{0};
};

[[nodiscard]] bool ReadCentralDirectory(
    HANDLE h_file,
    uint64_t file_size,
    std::vector<CentralDirEntry>& out_entries,
    DWORD* out_io_error = nullptr) {
    out_entries.clear();
    if (out_io_error != nullptr) {
        *out_io_error = ERROR_SUCCESS;
    }
    if (file_size < 22ULL) {
        return false;
    }

    const size_t tail_len = static_cast<size_t>((std::min<uint64_t>)(file_size, 65536ULL + 22ULL));
    const uint64_t tail_start = file_size - tail_len;
    std::vector<uint8_t> tail(tail_len);
    ::SetLastError(ERROR_SUCCESS);
    if (!ReadExactAt(h_file, tail_start, tail.data(), tail_len)) {
        const DWORD err = ::GetLastError();
        if (out_io_error != nullptr && err != ERROR_SUCCESS && err != ERROR_HANDLE_EOF) {
            *out_io_error = err;
        }
        return false;
    }

    // Locate End of Central Directory record scanning backwards.
    size_t eocd_pos = static_cast<size_t>(-1);
    for (size_t i = tail_len - 22; ; --i) {
        if (ReadU32(tail.data() + i) == kSigEocd) {
            const uint16_t comment_len = ReadU16(tail.data() + i + 20);
            if (i + 22 + comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
        if (i == 0) {
            break;
        }
    }
    if (eocd_pos == static_cast<size_t>(-1)) {
        return false;
    }

    uint64_t cd_size = ReadU32(tail.data() + eocd_pos + 12);
    uint64_t cd_offset = ReadU32(tail.data() + eocd_pos + 16);

    // Check ZIP64 EOCD Locator immediately preceding EOCD.
    if (eocd_pos >= 20 && ReadU32(tail.data() + eocd_pos - 20) == kSigZip64EocdLocator) {
        const uint64_t z64_eocd_offset = ReadU64(tail.data() + eocd_pos - 12);
        if (z64_eocd_offset + 56ULL <= file_size) {
            uint8_t z64_hdr[56]{};
            if (ReadExactAt(h_file, z64_eocd_offset, z64_hdr, sizeof(z64_hdr)) &&
                ReadU32(z64_hdr) == kSigZip64Eocd) {
                cd_size = ReadU64(z64_hdr + 40);
                cd_offset = ReadU64(z64_hdr + 48);
            }
        }
    }

    if (cd_size > kMaxCentralDirBytes || cd_offset > file_size || cd_size > file_size - cd_offset) {
        return false;
    }

    std::vector<uint8_t> cd_buf(static_cast<size_t>(cd_size));
    if (cd_size > 0) {
        ::SetLastError(ERROR_SUCCESS);
        if (!ReadExactAt(h_file, cd_offset, cd_buf.data(), cd_buf.size())) {
            const DWORD err = ::GetLastError();
            if (out_io_error != nullptr && err != ERROR_SUCCESS && err != ERROR_HANDLE_EOF) {
                *out_io_error = err;
            }
            return false;
        }
    }

    size_t pos = 0;
    while (pos + 46 <= cd_buf.size()) {
        const uint8_t* p = cd_buf.data() + pos;
        if (ReadU32(p) != kSigCentralDirHeader) {
            break;
        }
        const uint16_t flags = ReadU16(p + 8);
        const uint16_t method = ReadU16(p + 10);
        const uint16_t mod_time = ReadU16(p + 12);
        const uint16_t mod_date = ReadU16(p + 14);
        uint64_t comp_size = ReadU32(p + 20);
        uint64_t uncomp_size = ReadU32(p + 24);
        const uint16_t name_len = ReadU16(p + 28);
        const uint16_t extra_len = ReadU16(p + 30);
        const uint16_t comment_len = ReadU16(p + 32);
        const uint32_t ext_attrs = ReadU32(p + 38);
        uint64_t local_off = ReadU32(p + 42);

        const size_t next_pos = pos + 46 + name_len + extra_len + comment_len;
        if (next_pos > cd_buf.size()) {
            break;
        }

        const uint8_t* name_ptr = p + 46;
        const uint8_t* extra_ptr = name_ptr + name_len;

        // Parse ZIP64 Extended Information Extra Field (0x0001) when sentinel 0xFFFFFFFF is present.
        if (uncomp_size == 0xFFFFFFFFULL || comp_size == 0xFFFFFFFFULL || local_off == 0xFFFFFFFFULL) {
            size_t epos = 0;
            while (epos + 4 <= extra_len) {
                const uint16_t hid = ReadU16(extra_ptr + epos);
                const uint16_t hsz = ReadU16(extra_ptr + epos + 2);
                epos += 4;
                if (epos + hsz > extra_len) {
                    break;
                }
                if (hid == 0x0001U) {
                    size_t fpos = 0;
                    if (uncomp_size == 0xFFFFFFFFULL && fpos + 8 <= hsz) {
                        uncomp_size = ReadU64(extra_ptr + epos + fpos);
                        fpos += 8;
                    }
                    if (comp_size == 0xFFFFFFFFULL && fpos + 8 <= hsz) {
                        comp_size = ReadU64(extra_ptr + epos + fpos);
                        fpos += 8;
                    }
                    if (local_off == 0xFFFFFFFFULL && fpos + 8 <= hsz) {
                        local_off = ReadU64(extra_ptr + epos + fpos);
                        fpos += 8;
                    }
                    break;
                }
                epos += hsz;
            }
        }

        std::wstring raw_name = DecodeZipEntryName(name_ptr, name_len, flags, extra_ptr, extra_len);
        const bool trailing_slash = !raw_name.empty() && (raw_name.back() == L'/' || raw_name.back() == L'\\');
        const bool dos_dir = (ext_attrs & 0x10U) != 0;
        std::wstring norm = NormalizeInnerPath(raw_name);
        if (IsSafeInnerPath(norm)) {
            CentralDirEntry e;
            e.norm_path = std::move(norm);
            e.is_directory = trailing_slash || (dos_dir && uncomp_size == 0 && comp_size == 0);
            e.is_encrypted = (flags & 0x0001U) != 0;
            e.method = method;
            e.compressed_size = comp_size;
            e.uncompressed_size = uncomp_size;
            e.local_header_offset = local_off;
            e.last_write_time_100ns = DosTimeToFileTime100ns(mod_date, mod_time);
            out_entries.push_back(std::move(e));
        }

        pos = next_pos;
    }

    return true;
}

// ============================================================================
// Self-contained RFC 1951 Raw DEFLATE Decompressor (Zero external dependencies)
// ============================================================================
struct HuffmanTree {
    static constexpr int kMaxBits = 15;
    std::array<int, kMaxBits + 1> count{};
    std::array<int, 288> symbols{};

    [[nodiscard]] bool Build(const uint8_t* lengths, int num_symbols) noexcept {
        count.fill(0);
        for (int i = 0; i < num_symbols; ++i) {
            if (lengths[i] > kMaxBits) {
                return false;
            }
            ++count[lengths[i]];
        }
        if (count[0] == num_symbols) {
            return true;
        }
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) {
                return false;
            }
        }
        std::array<int, kMaxBits + 1> offsets{};
        offsets[1] = 0;
        for (int len = 1; len < kMaxBits; ++len) {
            offsets[len + 1] = offsets[len] + count[len];
        }
        for (int sym = 0; sym < num_symbols; ++sym) {
            if (lengths[sym] != 0) {
                symbols[offsets[lengths[sym]]++] = sym;
            }
        }
        return true;
    }
};

class DeflateBitReader {
public:
    DeflateBitReader(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    [[nodiscard]] bool ReadBits(int count, uint32_t& out) noexcept {
        while (bit_count_ < count) {
            if (pos_ >= size_) {
                return false;
            }
            bit_buf_ |= static_cast<uint64_t>(data_[pos_++]) << bit_count_;
            bit_count_ += 8;
        }
        out = static_cast<uint32_t>(bit_buf_ & ((1ULL << count) - 1ULL));
        bit_buf_ >>= count;
        bit_count_ -= count;
        return true;
    }

    void AlignToByte() noexcept {
        const int drop = bit_count_ & 7;
        bit_buf_ >>= drop;
        bit_count_ -= drop;
    }

    [[nodiscard]] bool ReadAlignedBytes(uint8_t* dst, size_t len) noexcept {
        AlignToByte();
        while (bit_count_ >= 8 && len > 0) {
            *dst++ = static_cast<uint8_t>(bit_buf_ & 0xFFU);
            bit_buf_ >>= 8;
            bit_count_ -= 8;
            --len;
        }
        if (pos_ + len > size_) {
            return false;
        }
        if (len > 0) {
            std::memcpy(dst, data_ + pos_, len);
            pos_ += len;
        }
        return true;
    }

    [[nodiscard]] bool DecodeSymbol(const HuffmanTree& tree, int& out_sym) noexcept {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= HuffmanTree::kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!ReadBits(1, bit)) {
                return false;
            }
            code |= static_cast<int>(bit);
            const int cnt = tree.count[len];
            if (code - cnt < first) {
                out_sym = tree.symbols[index + (code - first)];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return false;
    }

private:
    const uint8_t* data_{nullptr};
    size_t size_{0};
    size_t pos_{0};
    uint64_t bit_buf_{0};
    int bit_count_{0};
};

[[nodiscard]] bool InflateRawToHandle(
    const uint8_t* src,
    size_t src_len,
    uint64_t expected_out_limit,
    HANDLE h_out) {
    DeflateBitReader br(src, src_len);

    // 32 KiB sliding window + flush buffer
    constexpr size_t kWindowSize = 32768;
    std::vector<uint8_t> window(kWindowSize, 0);
    size_t win_pos = 0;
    std::vector<uint8_t> flush_buf;
    flush_buf.reserve(65536);
    uint64_t total_written = 0;

    auto flush_out = [&]() -> bool {
        if (flush_buf.empty()) {
            return true;
        }
        if (!WriteAll(h_out, flush_buf.data(), flush_buf.size())) {
            return false;
        }
        flush_buf.clear();
        return true;
    };

    auto emit_byte = [&](uint8_t b) -> bool {
        if (total_written >= expected_out_limit) {
            return false;
        }
        window[win_pos] = b;
        win_pos = (win_pos + 1) & (kWindowSize - 1);
        flush_buf.push_back(b);
        ++total_written;
        if (flush_buf.size() >= 65536) {
            return flush_out();
        }
        return true;
    };

    static constexpr uint16_t kLenBase[29] = {
        3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kDistBase[30] = {
        1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
        33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr uint8_t kCodeLenOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) {
            return false;
        }

        if (btype == 0) {
            // Uncompressed stored block
            uint8_t hdr[4]{};
            if (!br.ReadAlignedBytes(hdr, 4)) {
                return false;
            }
            const uint16_t len = ReadU16(hdr);
            const uint16_t nlen = ReadU16(hdr + 2);
            if (static_cast<uint16_t>(~len) != nlen) {
                return false;
            }
            std::vector<uint8_t> raw(len);
            if (len > 0 && !br.ReadAlignedBytes(raw.data(), len)) {
                return false;
            }
            for (uint8_t b : raw) {
                if (!emit_byte(b)) {
                    return false;
                }
            }
        } else if (btype == 1 || btype == 2) {
            HuffmanTree lit_tree;
            HuffmanTree dist_tree;
            if (btype == 1) {
                uint8_t lit_lens[288]{};
                for (int i = 0; i <= 143; ++i) lit_lens[i] = 8;
                for (int i = 144; i <= 255; ++i) lit_lens[i] = 9;
                for (int i = 256; i <= 279; ++i) lit_lens[i] = 7;
                for (int i = 280; i <= 287; ++i) lit_lens[i] = 8;
                uint8_t dist_lens[32]{};
                for (int i = 0; i < 32; ++i) dist_lens[i] = 5;
                if (!lit_tree.Build(lit_lens, 288) || !dist_tree.Build(dist_lens, 32)) {
                    return false;
                }
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) {
                    return false;
                }
                const int num_lit = static_cast<int>(hlit) + 257;
                const int num_dist = static_cast<int>(hdist) + 1;
                const int num_clen = static_cast<int>(hclen) + 4;
                if (num_lit > 286 || num_dist > 30) {
                    return false;
                }

                uint8_t clen_lens[19]{};
                for (int i = 0; i < num_clen; ++i) {
                    uint32_t v = 0;
                    if (!br.ReadBits(3, v)) {
                        return false;
                    }
                    clen_lens[kCodeLenOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffmanTree clen_tree;
                if (!clen_tree.Build(clen_lens, 19)) {
                    return false;
                }

                std::array<uint8_t, 320> combined{};
                const int total_codes = num_lit + num_dist;
                int idx = 0;
                while (idx < total_codes) {
                    int sym = 0;
                    if (!br.DecodeSymbol(clen_tree, sym)) {
                        return false;
                    }
                    if (sym < 16) {
                        combined[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) {
                            return false;
                        }
                        uint32_t extra = 0;
                        if (!br.ReadBits(2, extra)) {
                            return false;
                        }
                        const int rep = static_cast<int>(extra) + 3;
                        if (idx + rep > total_codes) {
                            return false;
                        }
                        const uint8_t prev = combined[idx - 1];
                        for (int r = 0; r < rep; ++r) {
                            combined[idx++] = prev;
                        }
                    } else if (sym == 17) {
                        uint32_t extra = 0;
                        if (!br.ReadBits(3, extra)) {
                            return false;
                        }
                        const int rep = static_cast<int>(extra) + 3;
                        if (idx + rep > total_codes) {
                            return false;
                        }
                        for (int r = 0; r < rep; ++r) {
                            combined[idx++] = 0;
                        }
                    } else if (sym == 18) {
                        uint32_t extra = 0;
                        if (!br.ReadBits(7, extra)) {
                            return false;
                        }
                        const int rep = static_cast<int>(extra) + 11;
                        if (idx + rep > total_codes) {
                            return false;
                        }
                        for (int r = 0; r < rep; ++r) {
                            combined[idx++] = 0;
                        }
                    } else {
                        return false;
                    }
                }
                if (!lit_tree.Build(combined.data(), num_lit) ||
                    !dist_tree.Build(combined.data() + num_lit, num_dist)) {
                    return false;
                }
            }

            while (true) {
                int sym = 0;
                if (!br.DecodeSymbol(lit_tree, sym)) {
                    return false;
                }
                if (sym < 256) {
                    if (!emit_byte(static_cast<uint8_t>(sym))) {
                        return false;
                    }
                } else if (sym == 256) {
                    break;
                } else {
                    const int len_idx = sym - 257;
                    if (len_idx < 0 || len_idx >= 29) {
                        return false;
                    }
                    uint32_t extra = 0;
                    if (kLenExtra[len_idx] > 0 && !br.ReadBits(kLenExtra[len_idx], extra)) {
                        return false;
                    }
                    const size_t match_len = static_cast<size_t>(kLenBase[len_idx]) + extra;

                    int dist_sym = 0;
                    if (!br.DecodeSymbol(dist_tree, dist_sym) || dist_sym < 0 || dist_sym >= 30) {
                        return false;
                    }
                    uint32_t dist_extra = 0;
                    if (kDistExtra[dist_sym] > 0 && !br.ReadBits(kDistExtra[dist_sym], dist_extra)) {
                        return false;
                    }
                    const size_t dist = static_cast<size_t>(kDistBase[dist_sym]) + dist_extra;
                    if (dist == 0 || dist > kWindowSize || dist > total_written) {
                        return false;
                    }
                    for (size_t k = 0; k < match_len; ++k) {
                        const uint8_t b = window[(win_pos + kWindowSize - dist) & (kWindowSize - 1)];
                        if (!emit_byte(b)) {
                            return false;
                        }
                    }
                }
            }
        } else {
            return false;
        }
    } while (bfinal == 0);

    return flush_out();
}

[[nodiscard]] bool ExtractSingleCentralEntry(
    HANDLE h_zip,
    uint64_t zip_size,
    const CentralDirEntry& entry,
    const std::filesystem::path& dest_file) {
    if (entry.is_encrypted) {
        return false;
    }
    if (entry.method != 0 && entry.method != 8) {
        return false;
    }
    if (entry.uncompressed_size > kMaxSingleExtractBytes) {
        return false;
    }
    if (entry.local_header_offset + 30ULL > zip_size) {
        return false;
    }

    uint8_t lfh[30]{};
    if (!ReadExactAt(h_zip, entry.local_header_offset, lfh, sizeof(lfh)) ||
        ReadU32(lfh) != kSigLocalFileHeader) {
        return false;
    }
    const uint16_t name_len = ReadU16(lfh + 26);
    const uint16_t extra_len = ReadU16(lfh + 28);
    const uint64_t data_offset = entry.local_header_offset + 30ULL + name_len + extra_len;
    if (data_offset > zip_size || entry.compressed_size > zip_size - data_offset) {
        return false;
    }

    std::error_code ec;
    if (dest_file.has_parent_path()) {
        std::filesystem::create_directories(dest_file.parent_path(), ec);
    }

    ScopedFileHandle h_out(::CreateFileW(
        dest_file.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h_out.Valid()) {
        return false;
    }

    bool ok = false;
    if (entry.method == 0) {
        // Stored: stream copy in chunks
        std::vector<uint8_t> buf(262144);
        uint64_t remaining = entry.compressed_size;
        uint64_t cur_off = data_offset;
        ok = true;
        while (remaining > 0) {
            const size_t chunk = static_cast<size_t>((std::min<uint64_t>)(remaining, buf.size()));
            if (!ReadExactAt(h_zip, cur_off, buf.data(), chunk) || !WriteAll(h_out.handle, buf.data(), chunk)) {
                ok = false;
                break;
            }
            cur_off += chunk;
            remaining -= chunk;
        }
    } else if (entry.method == 8) {
        if (entry.compressed_size > kMaxSingleExtractBytes) {
            return false;
        }
        std::vector<uint8_t> comp(static_cast<size_t>(entry.compressed_size));
        if (entry.compressed_size == 0 ||
            ReadExactAt(h_zip, data_offset, comp.data(), comp.size())) {
            const uint64_t limit = (std::max<uint64_t>)(entry.uncompressed_size, 1ULL) + 65536ULL;
            ok = InflateRawToHandle(
                comp.data(),
                comp.size(),
                (std::min<uint64_t>)(limit, kMaxSingleExtractBytes),
                h_out.handle);
        }
    }

    if (ok && entry.last_write_time_100ns != 0) {
        FILETIME ft{};
        ft.dwLowDateTime = static_cast<DWORD>(entry.last_write_time_100ns & 0xFFFFFFFFULL);
        ft.dwHighDateTime = static_cast<DWORD>(entry.last_write_time_100ns >> 32U);
        (void)::SetFileTime(h_out.handle, nullptr, nullptr, &ft);
    }

    if (!ok) {
        ::CloseHandle(h_out.handle);
        h_out.handle = INVALID_HANDLE_VALUE;
        std::filesystem::remove(dest_file, ec);
    }
    return ok;
}

[[nodiscard]] uint64_t Fnv1a64Wide(std::wstring_view s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        const wchar_t lo = static_cast<wchar_t>(::towlower(ch));
        h ^= static_cast<uint64_t>(lo & 0xFFU);
        h *= 1099511628211ULL;
        h ^= static_cast<uint64_t>((lo >> 8U) & 0xFFU);
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] std::filesystem::path RelativeInnerToFsPath(std::wstring_view norm_rel) {
    std::wstring rel(norm_rel);
    for (wchar_t& ch : rel) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    return std::filesystem::path(rel);
}

[[nodiscard]] std::wstring ReadHkcuRegString(const wchar_t* subkey, const wchar_t* value_name) {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, subkey, 0, KEY_READ, &key) != ERROR_SUCCESS || !key) {
        return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    std::wstring out;
    if (::RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t) && cb <= 2048) {
        out.resize(cb / sizeof(wchar_t));
        if (::RegQueryValueExW(key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(out.data()), &cb) ==
            ERROR_SUCCESS) {
            while (!out.empty() && out.back() == L'\0') {
                out.pop_back();
            }
        } else {
            out.clear();
        }
    }
    ::RegCloseKey(key);
    return out;
}

} // namespace

bool ZipArchiveReader::HasZipExtension(std::wstring_view path) noexcept {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.remove_suffix(1);
    }
    return EndsWithZipIcase(path);
}

std::optional<ZipVirtualPath> ZipArchiveReader::SplitZipVirtualPath(std::wstring_view raw_path) {
    if (raw_path.size() < 5) {
        return std::nullopt;
    }
    if (raw_path.starts_with(L"shell:") || raw_path.starts_with(L"::{")) {
        return std::nullopt;
    }

    std::wstring clean(raw_path);
    if (clean.starts_with(L"\\\\?\\UNC\\")) {
        clean = L"\\\\" + clean.substr(8);
    } else if (clean.starts_with(L"\\\\?\\")) {
        clean.erase(0, 4);
    }
    for (wchar_t& ch : clean) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    while (clean.size() > 3 && clean.back() == L'\\') {
        clean.pop_back();
    }

    // Scan segments looking for a ".zip" segment that exists as a regular file on disk.
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t sep = clean.find(L'\\', pos);
        const size_t seg_end = (sep == std::wstring::npos) ? clean.size() : sep;
        const std::wstring_view candidate(clean.data(), seg_end);
        if (EndsWithZipIcase(candidate)) {
            std::wstring candidate_str(candidate);
            const std::wstring ext_candidate =
                os::FileSystemUtils::ToExtendedLengthPath(candidate_str);
            const DWORD attrs = ::GetFileAttributesW(ext_candidate.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                ZipVirtualPath result;
                result.archive_path = std::move(candidate_str);
                if (sep != std::wstring::npos && sep + 1 < clean.size()) {
                    result.inner_path = NormalizeInnerPath(std::wstring_view(clean).substr(sep + 1));
                }
                return result;
            }
        }
        if (sep == std::wstring::npos) {
            break;
        }
        pos = sep + 1;
    }

    return std::nullopt;
}

bool ZipArchiveReader::ListDirectory(
    const std::wstring& archive_path,
    std::wstring_view inner_dir,
    std::vector<ZipDirectoryItem>& out_items,
    ZipOpenError* out_error,
    uint32_t* out_win32_error) {
    out_items.clear();
    if (out_error != nullptr) {
        *out_error = ZipOpenError::None;
    }
    if (out_win32_error != nullptr) {
        *out_win32_error = 0;
    }

    const std::wstring ext_archive =
        os::FileSystemUtils::ToExtendedLengthPath(archive_path);
    ScopedFileHandle h_zip(::CreateFileW(
        ext_archive.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h_zip.Valid()) {
        const DWORD err = ::GetLastError();
        if (out_win32_error != nullptr) {
            *out_win32_error = static_cast<uint32_t>(err);
        }
        if (out_error != nullptr) {
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                *out_error = ZipOpenError::FileNotFound;
            } else if (err == ERROR_ACCESS_DENIED) {
                *out_error = ZipOpenError::AccessDenied;
            } else {
                *out_error = ZipOpenError::IoError;
            }
        }
        return false;
    }

    LARGE_INTEGER file_size_li{};
    if (!::GetFileSizeEx(h_zip.handle, &file_size_li)) {
        const DWORD err = ::GetLastError();
        if (out_win32_error != nullptr) {
            *out_win32_error = static_cast<uint32_t>(err);
        }
        if (out_error != nullptr) {
            *out_error = ZipOpenError::IoError;
        }
        return false;
    }
    if (file_size_li.QuadPart <= 0) {
        if (out_error != nullptr) {
            *out_error = ZipOpenError::InvalidArchive;
        }
        return false;
    }

    std::vector<CentralDirEntry> all_entries;
    DWORD io_err = ERROR_SUCCESS;
    if (!ReadCentralDirectory(h_zip.handle, static_cast<uint64_t>(file_size_li.QuadPart), all_entries, &io_err)) {
        if (io_err != ERROR_SUCCESS) {
            if (out_win32_error != nullptr) {
                *out_win32_error = static_cast<uint32_t>(io_err);
            }
            if (out_error != nullptr) {
                *out_error = ZipOpenError::IoError;
            }
        } else if (out_error != nullptr) {
            *out_error = ZipOpenError::InvalidArchive;
        }
        return false;
    }

    const std::wstring norm_prefix = NormalizeInnerPath(inner_dir);
    const std::wstring prefix_lower = ToLowerCopy(norm_prefix);

    bool matched_dir = norm_prefix.empty();
    bool matched_file = false;

    std::unordered_map<std::wstring, size_t> seen_child_index;
    seen_child_index.reserve(64);

    for (const auto& entry : all_entries) {
        std::wstring_view rest;
        if (prefix_lower.empty()) {
            rest = entry.norm_path;
        } else {
            if (EqualsIcase(entry.norm_path, norm_prefix)) {
                if (entry.is_directory) {
                    matched_dir = true;
                } else {
                    matched_file = true;
                }
                continue;
            }
            if (entry.norm_path.size() <= norm_prefix.size() + 1) {
                continue;
            }
            if (entry.norm_path[norm_prefix.size()] != L'/') {
                continue;
            }
            if (!EqualsIcase(std::wstring_view(entry.norm_path).substr(0, norm_prefix.size()), norm_prefix)) {
                continue;
            }
            matched_dir = true;
            rest = std::wstring_view(entry.norm_path).substr(norm_prefix.size() + 1);
        }

        if (rest.empty()) {
            continue;
        }

        const size_t slash = rest.find(L'/');
        const bool is_nested_child = (slash != std::wstring_view::npos);
        const std::wstring_view child_name = is_nested_child ? rest.substr(0, slash) : rest;
        if (child_name.empty()) {
            continue;
        }

        const std::wstring key = ToLowerCopy(child_name);
        const bool child_is_dir = is_nested_child || entry.is_directory;

        auto it = seen_child_index.find(key);
        if (it == seen_child_index.end()) {
            ZipDirectoryItem item;
            item.name = std::wstring(child_name);
            item.inner_path = norm_prefix.empty()
                                  ? item.name
                                  : (norm_prefix + L"/" + item.name);
            item.is_directory = child_is_dir;
            item.is_encrypted = !child_is_dir && entry.is_encrypted;
            item.uncompressed_size = child_is_dir ? 0ULL : entry.uncompressed_size;
            item.last_write_time_100ns = entry.last_write_time_100ns;
            seen_child_index.emplace(key, out_items.size());
            out_items.push_back(std::move(item));
        } else {
            auto& existing = out_items[it->second];
            if (child_is_dir) {
                existing.is_directory = true;
                existing.uncompressed_size = 0;
            }
            if (entry.last_write_time_100ns > existing.last_write_time_100ns) {
                existing.last_write_time_100ns = entry.last_write_time_100ns;
            }
        }
    }

    if (!matched_dir) {
        if (out_error != nullptr) {
            *out_error = matched_file ? ZipOpenError::NotADirectory : ZipOpenError::FileNotFound;
        }
        return false;
    }

    return true;
}

bool ZipArchiveReader::ExtractToDirectory(
    const std::wstring& archive_path,
    std::wstring_view inner_target,
    const std::wstring& dest_root,
    bool preserve_target_name) {
    const std::wstring ext_archive =
        os::FileSystemUtils::ToExtendedLengthPath(archive_path);
    ScopedFileHandle h_zip(::CreateFileW(
        ext_archive.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h_zip.Valid()) {
        return false;
    }

    LARGE_INTEGER file_size_li{};
    if (!::GetFileSizeEx(h_zip.handle, &file_size_li) || file_size_li.QuadPart <= 0) {
        return false;
    }
    const uint64_t zip_size = static_cast<uint64_t>(file_size_li.QuadPart);

    std::vector<CentralDirEntry> all_entries;
    if (!ReadCentralDirectory(h_zip.handle, zip_size, all_entries)) {
        return false;
    }

    const std::wstring norm_target = NormalizeInnerPath(inner_target);
    std::error_code ec;
    const std::filesystem::path base_dir(dest_root);
    std::filesystem::create_directories(base_dir, ec);

    std::wstring target_leaf;
    if (!norm_target.empty()) {
        const size_t slash = norm_target.rfind(L'/');
        target_leaf = (slash == std::wstring::npos) ? norm_target : norm_target.substr(slash + 1);
    }

    size_t extracted_count = 0;
    for (const auto& entry : all_entries) {
        std::wstring rel_out;
        if (norm_target.empty()) {
            rel_out = entry.norm_path;
        } else if (EqualsIcase(entry.norm_path, norm_target)) {
            if (entry.is_directory) {
                if (preserve_target_name && !target_leaf.empty()) {
                    std::filesystem::create_directories(base_dir / target_leaf, ec);
                    ++extracted_count;
                }
                continue;
            }
            rel_out = target_leaf;
        } else if (entry.norm_path.size() > norm_target.size() + 1 &&
                   entry.norm_path[norm_target.size()] == L'/' &&
                   EqualsIcase(std::wstring_view(entry.norm_path).substr(0, norm_target.size()), norm_target)) {
            const std::wstring suffix = entry.norm_path.substr(norm_target.size() + 1);
            rel_out = (preserve_target_name && !target_leaf.empty())
                          ? (target_leaf + L"/" + suffix)
                          : suffix;
        } else {
            continue;
        }

        if (!IsSafeInnerPath(rel_out)) {
            continue;
        }
        const std::filesystem::path out_path = base_dir / RelativeInnerToFsPath(rel_out);
        if (entry.is_directory) {
            std::filesystem::create_directories(out_path, ec);
            ++extracted_count;
        } else {
            if (ExtractSingleCentralEntry(h_zip.handle, zip_size, entry, out_path)) {
                ++extracted_count;
            }
        }
    }

    return extracted_count > 0;
}

std::wstring ZipArchiveReader::ExtractVirtualFileToTemp(
    const std::wstring& archive_path,
    std::wstring_view inner_file_path) {
    const std::wstring norm_inner = NormalizeInnerPath(inner_file_path);
    if (!IsSafeInnerPath(norm_inner)) {
        return {};
    }

    const std::wstring ext_archive =
        os::FileSystemUtils::ToExtendedLengthPath(archive_path);
    ScopedFileHandle h_zip(::CreateFileW(
        ext_archive.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!h_zip.Valid()) {
        return {};
    }

    LARGE_INTEGER file_size_li{};
    if (!::GetFileSizeEx(h_zip.handle, &file_size_li) || file_size_li.QuadPart <= 0) {
        return {};
    }
    const uint64_t zip_size = static_cast<uint64_t>(file_size_li.QuadPart);

    std::vector<CentralDirEntry> all_entries;
    if (!ReadCentralDirectory(h_zip.handle, zip_size, all_entries)) {
        return {};
    }

    const CentralDirEntry* match = nullptr;
    for (const auto& entry : all_entries) {
        if (!entry.is_directory && EqualsIcase(entry.norm_path, norm_inner)) {
            match = &entry;
            break;
        }
    }
    if (!match) {
        return {};
    }

    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_len = ::GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (temp_len == 0 || temp_len >= std::size(temp_dir)) {
        return {};
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    uint64_t mtime = 0;
    if (::GetFileAttributesExW(ext_archive.c_str(), GetFileExInfoStandard, &fad)) {
        mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32U) |
                static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    }

    const uint64_t hash = Fnv1a64Wide(archive_path) ^ (mtime * 1099511628211ULL);
    wchar_t sub[32]{};
    ::swprintf_s(sub, L"%016llx", static_cast<unsigned long long>(hash));

    const std::filesystem::path dest_file =
        std::filesystem::path(temp_dir) / L"LiteShellZipView" / sub / RelativeInnerToFsPath(norm_inner);

    if (!ExtractSingleCentralEntry(h_zip.handle, zip_size, *match, dest_file)) {
        return {};
    }
    return dest_file.wstring();
}

std::vector<std::wstring> ZipArchiveReader::ExtractVirtualPathsToTempStage(
    const std::vector<std::wstring>& virtual_paths) {
    std::vector<std::wstring> staged_paths;
    if (virtual_paths.empty()) {
        return staged_paths;
    }

    wchar_t temp_dir[MAX_PATH]{};
    const DWORD temp_len = ::GetTempPathW(static_cast<DWORD>(std::size(temp_dir)), temp_dir);
    if (temp_len == 0 || temp_len >= std::size(temp_dir)) {
        return staged_paths;
    }

    static std::atomic<uint32_t> s_stage_seq{0};
    const uint32_t seq = s_stage_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    wchar_t stage_name[64]{};
    ::swprintf_s(
        stage_name,
        L"stage_%llu_%u",
        static_cast<unsigned long long>(::GetTickCount64()),
        seq);

    const std::filesystem::path stage_root =
        std::filesystem::path(temp_dir) / L"LiteShellZipStage" / stage_name;
    std::error_code ec;
    std::filesystem::create_directories(stage_root, ec);

    for (const auto& vp : virtual_paths) {
        const auto split = SplitZipVirtualPath(vp);
        if (!split || split->inner_path.empty()) {
            continue;
        }
        const size_t slash = split->inner_path.rfind(L'/');
        const std::wstring leaf =
            (slash == std::wstring::npos) ? split->inner_path : split->inner_path.substr(slash + 1);
        if (leaf.empty()) {
            continue;
        }
        if (ExtractToDirectory(split->archive_path, split->inner_path, stage_root.wstring(), true)) {
            const std::filesystem::path out_item = stage_root / leaf;
            if (std::filesystem::exists(out_item, ec)) {
                staged_paths.push_back(out_item.wstring());
            }
        }
    }

    return staged_paths;
}

bool ZipArchiveReader::ShouldBrowseZipInLiteShell() noexcept {
    // 1. Respect explicit user override stored by LiteShell's OpenWithDialog.
    const std::wstring override_prog =
        ReadHkcuRegString(L"Software\\LiteShell\\FileAssociations\\.zip", L"Program");
    const std::wstring override_aumid =
        ReadHkcuRegString(L"Software\\LiteShell\\FileAssociations\\.zip", L"AppUserModelId");
    if (!override_prog.empty() || !override_aumid.empty()) {
        return false;
    }

    // 2. Check Windows UserChoice / UserChoiceLatest for .zip.
    std::wstring prog_id = ReadHkcuRegString(
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoiceLatest\\ProgId",
        L"ProgId");
    if (prog_id.empty()) {
        prog_id = ReadHkcuRegString(
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\.zip\\UserChoice",
            L"ProgId");
    }

    // If unset, CompressedFolder, or LiteShell's own ProgId, browse directly inside LiteShell.
    if (prog_id.empty() ||
        EqualsIcase(prog_id, L"CompressedFolder") ||
        EqualsIcase(prog_id, L"ArchiveFolder") ||
        prog_id.starts_with(L"LiteShell.")) {
        return true;
    }
    return false;
}

} // namespace liteshell::modules::file_manager
