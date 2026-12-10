#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace liteshell::modules {

// ============================================================================
// Self-contained ISO/IEC 18004 QR Code Encoder (Byte Mode, ECC Level M)
// - Supports Versions 1..15 (up to 412 UTF-8 bytes — plenty for any Wi-Fi SSID/key)
// - Zero external dependencies; renders cleanly as Direct2D vector rectangles
// ============================================================================

struct QrCodeMatrix {
    int size = 0; // modules per side (21..77)
    std::vector<uint8_t> modules; // 1 = dark, 0 = light (row-major: y * size + x)

    [[nodiscard]] bool IsValid() const noexcept {
        return size > 0 && modules.size() == static_cast<size_t>(size) * static_cast<size_t>(size);
    }

    [[nodiscard]] bool Get(int x, int y) const noexcept {
        if (x < 0 || y < 0 || x >= size || y >= size) return false;
        return modules[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] != 0;
    }
};

namespace detail {

// ISO/IEC 18004 Table 9 for ECC Level M, Versions 1..15
// {total_codewords, ec_codewords_per_block, num_blocks}
struct QrVersionSpecM {
    uint16_t total_codewords;
    uint8_t ec_per_block;
    uint8_t num_blocks;
};

inline constexpr std::array<QrVersionSpecM, 16> kQrSpecM = {{
    {0, 0, 0},     // dummy 0
    {26, 10, 1},   // v1:  16 data
    {44, 16, 1},   // v2:  28 data
    {70, 26, 1},   // v3:  44 data
    {100, 18, 2},  // v4:  64 data
    {134, 24, 2},  // v5:  86 data
    {172, 16, 4},  // v6:  108 data
    {196, 18, 4},  // v7:  124 data
    {242, 22, 4},  // v8:  154 data
    {292, 22, 5},  // v9:  182 data
    {346, 26, 5},  // v10: 216 data
    {404, 30, 5},  // v11: 254 data
    {466, 22, 8},  // v12: 290 data
    {532, 22, 9},  // v13: 334 data
    {581, 24, 9},  // v14: 365 data
    {655, 24, 10}, // v15: 415 data
}};

[[nodiscard]] inline uint8_t GfMul(uint8_t x, uint8_t y) noexcept {
    int z = 0;
    for (int i = 7; i >= 0; --i) {
        z = (z << 1) ^ ((z >> 7) * 0x11D);
        z ^= ((y >> i) & 1) * x;
    }
    return static_cast<uint8_t>(z);
}

[[nodiscard]] inline std::vector<uint8_t> ComputeRsDivisor(int degree) {
    std::vector<uint8_t> result(static_cast<size_t>(degree), 0);
    result.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            result[static_cast<size_t>(j)] = GfMul(result[static_cast<size_t>(j)], root);
            if (j + 1 < degree) {
                result[static_cast<size_t>(j)] ^= result[static_cast<size_t>(j + 1)];
            }
        }
        root = GfMul(root, 0x02);
    }
    return result;
}

[[nodiscard]] inline std::vector<uint8_t> ComputeRsRemainder(
    const uint8_t* data,
    size_t data_len,
    const std::vector<uint8_t>& divisor) {
    std::vector<uint8_t> result(divisor.size(), 0);
    for (size_t i = 0; i < data_len; ++i) {
        const uint8_t factor = data[i] ^ result[0];
        result.erase(result.begin());
        result.push_back(0);
        for (size_t j = 0; j < divisor.size(); ++j) {
            result[j] ^= GfMul(divisor[j], factor);
        }
    }
    return result;
}

[[nodiscard]] inline std::vector<int> GetAlignmentPositions(int ver) {
    if (ver <= 1) return {};
    const int num_align = ver / 7 + 2;
    int step = 0;
    if (ver == 32) {
        step = 26;
    } else {
        step = ((ver * 4 + num_align * 2 + 1) / (num_align * 2 - 2)) * 2;
    }
    std::vector<int> pos;
    pos.reserve(static_cast<size_t>(num_align));
    pos.push_back(6);
    for (int i = num_align - 1, p = ver * 4 + 10; i >= 1; --i, p -= step) {
        pos.push_back(p);
    }
    std::sort(pos.begin(), pos.end());
    return pos;
}

inline void AppendBits(std::vector<uint8_t>& bits, uint32_t val, int len) {
    for (int i = len - 1; i >= 0; --i) {
        bits.push_back(static_cast<uint8_t>((val >> i) & 1u));
    }
}

[[nodiscard]] inline int ComputePenaltyScore(const std::vector<uint8_t>& grid, int sz) noexcept {
    int penalty = 0;
    auto at = [&](int x, int y) noexcept -> uint8_t {
        return grid[static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x)];
    };

    // Rule 1: Adjacent modules in row/column with same color
    for (int y = 0; y < sz; ++y) {
        int run = 1;
        for (int x = 1; x < sz; ++x) {
            if (at(x, y) == at(x - 1, y)) {
                ++run;
                if (run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int x = 0; x < sz; ++x) {
        int run = 1;
        for (int y = 1; y < sz; ++y) {
            if (at(x, y) == at(x, y - 1)) {
                ++run;
                if (run == 5) penalty += 3;
                else if (run > 5) penalty += 1;
            } else {
                run = 1;
            }
        }
    }

    // Rule 2: 2x2 blocks of same color
    for (int y = 0; y < sz - 1; ++y) {
        for (int x = 0; x < sz - 1; ++x) {
            const uint8_t c = at(x, y);
            if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1)) {
                penalty += 3;
            }
        }
    }

    // Rule 3: Finder-like patterns (1:1:3:1:1 with 4 light modules on either side)
    auto matches_finder_11 = [](const auto& getter, int start) noexcept {
        // 10111010000 or 00001011101
        static constexpr uint8_t p1[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
        static constexpr uint8_t p2[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
        bool m1 = true;
        bool m2 = true;
        for (int k = 0; k < 11; ++k) {
            const uint8_t v = getter(start + k);
            if (v != p1[k]) m1 = false;
            if (v != p2[k]) m2 = false;
        }
        return m1 || m2;
    };
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x <= sz - 11; ++x) {
            if (matches_finder_11([&](int cx) { return at(cx, y); }, x)) {
                penalty += 40;
            }
        }
    }
    for (int x = 0; x < sz; ++x) {
        for (int y = 0; y <= sz - 11; ++y) {
            if (matches_finder_11([&](int cy) { return at(x, cy); }, y)) {
                penalty += 40;
            }
        }
    }

    // Rule 4: Dark/light balance
    int dark = 0;
    for (uint8_t v : grid) {
        dark += (v != 0) ? 1 : 0;
    }
    const int total = sz * sz;
    const int k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
    if (k > 0) {
        penalty += k * 10;
    }
    return penalty;
}

} // namespace detail

[[nodiscard]] inline QrCodeMatrix EncodeQrCodeUtf8(std::string_view payload_utf8) {
    QrCodeMatrix result{};
    if (payload_utf8.empty()) {
        return result;
    }

    // 1. Pick smallest version (1..15) at ECC Level M that holds payload in Byte mode
    int ver = 0;
    int data_codewords = 0;
    for (int v = 1; v <= 15; ++v) {
        const auto& spec = detail::kQrSpecM[static_cast<size_t>(v)];
        const int dc = static_cast<int>(spec.total_codewords) -
            static_cast<int>(spec.ec_per_block) * static_cast<int>(spec.num_blocks);
        const int count_bits = (v <= 9) ? 8 : 16;
        const size_t needed_bits = 4u + static_cast<size_t>(count_bits) + payload_utf8.size() * 8u;
        if (needed_bits <= static_cast<size_t>(dc) * 8u) {
            ver = v;
            data_codewords = dc;
            break;
        }
    }
    if (ver == 0) {
        return result;
    }

    const auto& spec = detail::kQrSpecM[static_cast<size_t>(ver)];
    const int sz = ver * 4 + 17;

    // 2. Build data bitstream (Byte mode indicator 0100)
    std::vector<uint8_t> bits;
    bits.reserve(static_cast<size_t>(data_codewords) * 8u);
    detail::AppendBits(bits, 0b0100u, 4);
    detail::AppendBits(bits, static_cast<uint32_t>(payload_utf8.size()), (ver <= 9) ? 8 : 16);
    for (char ch : payload_utf8) {
        detail::AppendBits(bits, static_cast<uint8_t>(ch), 8);
    }

    const size_t capacity_bits = static_cast<size_t>(data_codewords) * 8u;
    const size_t term_bits = (std::min<size_t>)(4u, capacity_bits - bits.size());
    detail::AppendBits(bits, 0u, static_cast<int>(term_bits));
    while ((bits.size() % 8u) != 0u) {
        bits.push_back(0u);
    }
    std::vector<uint8_t> data_bytes;
    data_bytes.reserve(static_cast<size_t>(data_codewords));
    for (size_t i = 0; i < bits.size(); i += 8u) {
        uint8_t b = 0;
        for (size_t j = 0; j < 8u; ++j) {
            b = static_cast<uint8_t>((b << 1) | bits[i + j]);
        }
        data_bytes.push_back(b);
    }
    for (uint8_t pad = 0xEC; data_bytes.size() < static_cast<size_t>(data_codewords);
         pad = (pad == 0xEC) ? 0x11 : 0xEC) {
        data_bytes.push_back(pad);
    }

    // 3. Split into blocks, compute Reed-Solomon ECC, and interleave
    const int num_blocks = spec.num_blocks;
    const int ec_len = spec.ec_per_block;
    const int num_short_blocks = num_blocks - (spec.total_codewords % num_blocks);
    const int short_block_total = spec.total_codewords / num_blocks;
    const int short_block_data = short_block_total - ec_len;
    const std::vector<uint8_t> rs_div = detail::ComputeRsDivisor(ec_len);

    std::vector<std::vector<uint8_t>> data_blocks(static_cast<size_t>(num_blocks));
    std::vector<std::vector<uint8_t>> ec_blocks(static_cast<size_t>(num_blocks));
    size_t offset = 0;
    for (int b = 0; b < num_blocks; ++b) {
        const int b_data_len = short_block_data + ((b >= num_short_blocks) ? 1 : 0);
        data_blocks[static_cast<size_t>(b)].assign(
            data_bytes.begin() + static_cast<ptrdiff_t>(offset),
            data_bytes.begin() + static_cast<ptrdiff_t>(offset + static_cast<size_t>(b_data_len)));
        ec_blocks[static_cast<size_t>(b)] = detail::ComputeRsRemainder(
            data_blocks[static_cast<size_t>(b)].data(),
            data_blocks[static_cast<size_t>(b)].size(),
            rs_div);
        offset += static_cast<size_t>(b_data_len);
    }

    std::vector<uint8_t> all_codewords;
    all_codewords.reserve(spec.total_codewords);
    for (int i = 0; i < short_block_data + 1; ++i) {
        for (int b = 0; b < num_blocks; ++b) {
            if (static_cast<size_t>(i) < data_blocks[static_cast<size_t>(b)].size()) {
                all_codewords.push_back(data_blocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
            }
        }
    }
    for (int i = 0; i < ec_len; ++i) {
        for (int b = 0; b < num_blocks; ++b) {
            all_codewords.push_back(ec_blocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
        }
    }

    // 4. Draw function patterns & mark function module mask
    std::vector<uint8_t> base_grid(static_cast<size_t>(sz) * static_cast<size_t>(sz), 0);
    std::vector<uint8_t> is_func(static_cast<size_t>(sz) * static_cast<size_t>(sz), 0);
    auto set_func = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= sz || y >= sz) return;
        const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x);
        base_grid[idx] = dark ? 1u : 0u;
        is_func[idx] = 1u;
    };

    // Timing patterns
    for (int i = 0; i < sz; ++i) {
        set_func(6, i, (i % 2) == 0);
        set_func(i, 6, (i % 2) == 0);
    }

    // Finder patterns + separators
    auto draw_finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                const int d = (std::max)(std::abs(dx), std::abs(dy));
                set_func(cx + dx, cy + dy, d != 2 && d != 4);
            }
        }
    };
    draw_finder(3, 3);
    draw_finder(sz - 4, 3);
    draw_finder(3, sz - 4);

    // Alignment patterns
    const auto align_pos = detail::GetAlignmentPositions(ver);
    for (size_t i = 0; i < align_pos.size(); ++i) {
        for (size_t j = 0; j < align_pos.size(); ++j) {
            const bool is_corner =
                (i == 0 && j == 0) ||
                (i == 0 && j + 1 == align_pos.size()) ||
                (i + 1 == align_pos.size() && j == 0);
            if (is_corner) continue;
            const int cx = align_pos[i];
            const int cy = align_pos[j];
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    const int d = (std::max)(std::abs(dx), std::abs(dy));
                    set_func(cx + dx, cy + dy, d != 1);
                }
            }
        }
    }

    // Reserve format info cells (written per mask below) + dark module
    auto draw_format_bits = [&](std::vector<uint8_t>& grid, int mask_id, bool mark_func) {
        // ECC Level M format bits = 00
        const int data = (0b00 << 3) | mask_id;
        int rem = data;
        for (int i = 0; i < 10; ++i) {
            rem = (rem << 1) ^ ((rem >> 9) * 0x537);
        }
        const int fmt = ((data << 10) | rem) ^ 0x5412;
        auto set_fmt = [&](int x, int y, bool dark) {
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x);
            grid[idx] = dark ? 1u : 0u;
            if (mark_func) is_func[idx] = 1u;
        };
        for (int i = 0; i <= 5; ++i) set_fmt(8, i, ((fmt >> i) & 1) != 0);
        set_fmt(8, 7, ((fmt >> 6) & 1) != 0);
        set_fmt(8, 8, ((fmt >> 7) & 1) != 0);
        set_fmt(7, 8, ((fmt >> 8) & 1) != 0);
        for (int i = 9; i < 15; ++i) set_fmt(14 - i, 8, ((fmt >> i) & 1) != 0);
        for (int i = 0; i < 8; ++i) set_fmt(sz - 1 - i, 8, ((fmt >> i) & 1) != 0);
        for (int i = 8; i < 15; ++i) set_fmt(8, sz - 15 + i, ((fmt >> i) & 1) != 0);
        set_fmt(8, sz - 8, true); // Dark module
    };
    draw_format_bits(base_grid, 0, true);

    // Version info (versions 7..15)
    if (ver >= 7) {
        int rem = ver;
        for (int i = 0; i < 12; ++i) {
            rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
        }
        const int vbits = (ver << 12) | rem;
        for (int i = 0; i < 18; ++i) {
            const bool dark = ((vbits >> i) & 1) != 0;
            const int a = sz - 11 + (i % 3);
            const int b = i / 3;
            set_func(a, b, dark);
            set_func(b, a, dark);
        }
    }

    // 5. Place data codewords in zig-zag order
    size_t bit_idx = 0;
    const size_t total_data_bits = all_codewords.size() * 8u;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < sz; ++vert) {
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const bool upward = (((right + 1) & 2) == 0);
                const int y = upward ? (sz - 1 - vert) : vert;
                const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x);
                if (!is_func[idx]) {
                    bool dark = false;
                    if (bit_idx < total_data_bits) {
                        dark = ((all_codewords[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1) != 0;
                    }
                    base_grid[idx] = dark ? 1u : 0u;
                    ++bit_idx;
                }
            }
        }
    }

    // 6. Evaluate all 8 mask patterns and select the lowest-penalty mask
    int best_penalty = INT32_MAX;
    std::vector<uint8_t> best_grid;
    for (int mask = 0; mask < 8; ++mask) {
        std::vector<uint8_t> cand = base_grid;
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(sz) + static_cast<size_t>(x);
                if (is_func[idx]) continue;
                bool invert = false;
                switch (mask) {
                    case 0: invert = ((x + y) % 2) == 0; break;
                    case 1: invert = (y % 2) == 0; break;
                    case 2: invert = (x % 3) == 0; break;
                    case 3: invert = ((x + y) % 3) == 0; break;
                    case 4: invert = ((x / 3 + y / 2) % 2) == 0; break;
                    case 5: invert = ((x * y) % 2 + (x * y) % 3) == 0; break;
                    case 6: invert = (((x * y) % 2 + (x * y) % 3) % 2) == 0; break;
                    case 7: invert = (((x + y) % 2 + (x * y) % 3) % 2) == 0; break;
                }
                if (invert) {
                    cand[idx] ^= 1u;
                }
            }
        }
        draw_format_bits(cand, mask, false);
        const int pen = detail::ComputePenaltyScore(cand, sz);
        if (pen < best_penalty) {
            best_penalty = pen;
            best_grid = std::move(cand);
        }
    }

    result.size = sz;
    result.modules = std::move(best_grid);
    return result;
}

[[nodiscard]] inline std::string EscapeWifiQrFieldUtf8(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 4u);
    for (char ch : raw) {
        if (ch == '\\' || ch == ';' || ch == ',' || ch == '"' || ch == ':') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    return out;
}

[[nodiscard]] inline std::string FormatWifiQrPayloadUtf8(
    std::string_view ssid_utf8,
    std::string_view password_utf8,
    std::string_view auth_type_ascii,
    bool is_hidden) {
    std::string out = "WIFI:T:";
    if (auth_type_ascii == "nopass" || auth_type_ascii == "WEP" || auth_type_ascii == "WPA") {
        out.append(auth_type_ascii);
    } else {
        out.append(password_utf8.empty() ? "nopass" : "WPA");
    }
    out.append(";S:");
    out.append(EscapeWifiQrFieldUtf8(ssid_utf8));
    if (!password_utf8.empty() && auth_type_ascii != "nopass") {
        out.append(";P:");
        out.append(EscapeWifiQrFieldUtf8(password_utf8));
    }
    if (is_hidden) {
        out.append(";H:true");
    }
    out.append(";;");
    return out;
}

} // namespace liteshell::modules
