#include "os/pch.h"
#include "plugins/screen_capture/ocr/TextExtractSession.h"

#include "common/I18n.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "os/services/OcrModelManager.h"
#include "os/system/FileSystemUtils.h"
#include "os/window/Win32Window.h"
#include "plugins/screen_capture/common/CaptureCommon.h"
#include "plugins/screen_capture/ocr/PpOcrEngine.h"

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <MemoryBuffer.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;
using winrt::Windows::Foundation::IMemoryBufferReference;
using OcrLanguage = winrt::Windows::Globalization::Language;
using winrt::Windows::Graphics::Imaging::BitmapAlphaMode;
using winrt::Windows::Graphics::Imaging::BitmapBuffer;
using winrt::Windows::Graphics::Imaging::BitmapBufferAccessMode;
using winrt::Windows::Graphics::Imaging::BitmapPixelFormat;
using winrt::Windows::Graphics::Imaging::BitmapPlaneDescription;
using winrt::Windows::Graphics::Imaging::SoftwareBitmap;
using winrt::Windows::Media::Ocr::OcrEngine;
using winrt::Windows::Media::Ocr::OcrLine;
using winrt::Windows::Media::Ocr::OcrResult;
using winrt::Windows::Media::Ocr::OcrWord;

constexpr wchar_t kOverlayWindowClassName[] = L"LiteShell_TextExtractOverlayWindow";
constexpr int32_t kMinSelectionEdgePx = 8;
constexpr uint32_t kOcrPadPx = 32u;

enum class SessionState : uint8_t {
    SelectingRect = 0,
    Recognizing = 1,
    ShowingResults = 2,
};

enum class ActionButtonId : uint8_t {
    None = 0,
    HintClose,
    CopySelected,
    CopyAll,
    Close,
};

struct RecognizedGlyph {
    RectF box_local_px{};
    uint32_t text_offset{0};
    uint32_t text_length{0};
    uint32_t line_index{0};
    uint32_t word_index{0};
};

struct RecognizedLine {
    RectF bounds_local_px{};
    uint32_t first_glyph_index{0};
    uint32_t glyph_count{0};
};

struct OcrSessionOutput {
    std::wstring full_text;
    std::vector<RecognizedGlyph> glyphs;
    std::vector<RecognizedLine> lines;
    std::vector<RectF> backdrop_runs_local_px;
};

struct MonitorUiMetrics {
    RectI bounds_local_px{};
    uint32_t dpi{kDefaultSystemDpi};
    float scale{1.0f};
};

struct DecodedCharSlice {
    uint32_t offset{0};
    uint32_t length{0};
    uint32_t codepoint{0};
};

[[nodiscard]] constexpr bool IsLowSurrogateChar(wchar_t ch) noexcept {
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

[[nodiscard]] constexpr bool IsCjkForOcrSpacing(uint32_t codepoint) noexcept {
    return codepoint >= 0x2E80u;
}

[[nodiscard]] constexpr bool IsFullwidthCjkPunct(uint32_t cp) noexcept {
    if (cp >= 0x3000u && cp <= 0x303Fu) {
        return true;
    }
    if (cp >= 0x2014u && cp <= 0x2026u) {
        return true;
    }
    if ((cp >= 0xFF01u && cp <= 0xFF0Fu) ||
        (cp >= 0xFF1Au && cp <= 0xFF20u) ||
        (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
        (cp >= 0xFF5Bu && cp <= 0xFF65u)) {
        return true;
    }
    return false;
}

[[nodiscard]] bool StartsWithIgnoreCaseWide(std::wstring_view str, std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        wchar_t ca = str[i];
        wchar_t cb = prefix[i];
        if (ca >= L'A' && ca <= L'Z') {
            ca = static_cast<wchar_t>(ca - L'A' + L'a');
        }
        if (cb >= L'A' && cb <= L'Z') {
            cb = static_cast<wchar_t>(cb - L'A' + L'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] RectI NormalizeDragRect(PointI a, PointI b) noexcept {
    const int32_t left = (std::min)(a.x, b.x);
    const int32_t top = (std::min)(a.y, b.y);
    const int32_t right = (std::max)(a.x, b.x);
    const int32_t bottom = (std::max)(a.y, b.y);
    return RectI{left, top, right, bottom};
}

[[nodiscard]] D2D1_RECT_F ToD2DRectF(const RectF& rc) noexcept {
    return D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
}

[[nodiscard]] RectF ToRectF(const RectI& rc) noexcept {
    return RectF{
        static_cast<float>(rc.left),
        static_cast<float>(rc.top),
        static_cast<float>(rc.right),
        static_cast<float>(rc.bottom),
    };
}

[[nodiscard]] std::vector<DecodedCharSlice> SliceUtf16Codepoints(std::wstring_view text) {
    std::vector<DecodedCharSlice> slices;
    slices.reserve(text.size());

    size_t i = 0;
    while (i < text.size()) {
        const wchar_t lead = text[i];
        if (os::IsHighSurrogateChar(lead) && (i + 1 < text.size()) && IsLowSurrogateChar(text[i + 1])) {
            const uint32_t hi = static_cast<uint32_t>(lead) - 0xD800u;
            const uint32_t lo = static_cast<uint32_t>(text[i + 1]) - 0xDC00u;
            const uint32_t cp = 0x10000u + (hi << 10u) + lo;
            slices.push_back(DecodedCharSlice{
                static_cast<uint32_t>(i),
                2u,
                cp,
            });
            i += 2;
        } else {
            slices.push_back(DecodedCharSlice{
                static_cast<uint32_t>(i),
                1u,
                static_cast<uint32_t>(lead),
            });
            ++i;
        }
    }
    return slices;
}

[[nodiscard]] OcrEngine CreateBestAvailableOcrEngine() {
    OcrEngine engine = OcrEngine::TryCreateFromUserProfileLanguages();
    if (engine) {
        return engine;
    }

    const auto languages = OcrEngine::AvailableRecognizerLanguages();
    OcrLanguage preferred_zh_hans{nullptr};
    OcrLanguage fallback_zh{nullptr};
    OcrLanguage first_available{nullptr};

    for (const auto& lang : languages) {
        if (!first_available) {
            first_available = lang;
        }
        const std::wstring_view tag = lang.LanguageTag();
        if (StartsWithIgnoreCaseWide(tag, L"zh-hans") || StartsWithIgnoreCaseWide(tag, L"zh-cn")) {
            preferred_zh_hans = lang;
            break;
        }
        if (!fallback_zh && StartsWithIgnoreCaseWide(tag, L"zh")) {
            fallback_zh = lang;
        }
    }

    const OcrLanguage selected = preferred_zh_hans
        ? preferred_zh_hans
        : (fallback_zh ? fallback_zh : first_available);
    if (selected) {
        return OcrEngine::TryCreateFromLanguage(selected);
    }
    return OcrEngine{nullptr};
}

struct BgrColor {
    uint8_t b{255u};
    uint8_t g{255u};
    uint8_t r{255u};
};

struct SnapshotView {
    const uint8_t* data{nullptr};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t stride{0};
    uint32_t origin_x{0};
    uint32_t origin_y{0};

    [[nodiscard]] bool IsValid() const noexcept {
        return data != nullptr && width > 0 && height > 0 && stride >= width * 4u;
    }
};

[[nodiscard]] SnapshotView MakeSnapshotView(
    const CpuDesktopSnapshot& snapshot,
    uint32_t x0,
    uint32_t y0,
    uint32_t w,
    uint32_t h) noexcept {
    if (!snapshot.IsValid() || x0 >= snapshot.width || y0 >= snapshot.height || w == 0 || h == 0) {
        return SnapshotView{};
    }
    const uint32_t clamped_w = (std::min)(w, snapshot.width - x0);
    const uint32_t clamped_h = (std::min)(h, snapshot.height - y0);
    if (clamped_w == 0 || clamped_h == 0) {
        return SnapshotView{};
    }
    const uint8_t* origin =
        snapshot.pixels_pbgra.data() +
        static_cast<size_t>(y0) * static_cast<size_t>(snapshot.stride) +
        static_cast<size_t>(x0) * 4u;
    return SnapshotView{origin, clamped_w, clamped_h, snapshot.stride, x0, y0};
}

struct CubicTap4 {
    uint32_t idx[4]{};
    int32_t w[4]{}; // Q14 fixed-point weights summing to 16384
};

struct RawWordCandidate {
    std::wstring text;
    std::vector<DecodedCharSlice> slices;
    RectF rect_local{};
};

struct VisualLine {
    std::vector<RawWordCandidate> words;
    double weighted_cy_sum{0.0};
    double weighted_h_sum{0.0};
    double weight_sum{0.0};
    float avg_cy{0.0f};
    float avg_h{0.0f};
    float min_top{0.0f};
    float max_bottom{0.0f};
};

struct UncoveredRoiBox {
    uint32_t x0{0};
    uint32_t y0{0};
    uint32_t x1{0};
    uint32_t y1{0};
    uint32_t active_cells{0};
    float score{0.0f};

    [[nodiscard]] uint32_t Width() const noexcept {
        return (x1 > x0) ? (x1 - x0) : 0u;
    }

    [[nodiscard]] uint32_t Height() const noexcept {
        return (y1 > y0) ? (y1 - y0) : 0u;
    }
};

struct RegionOcrOptions {
    bool use_roi_scale{false};
    bool run_gray_pass{true};
    bool gray_only_if_insufficient{false};
    bool allow_polarity_invert{true};
    bool reject_internal_tile_edges{false};
    bool reject_left_edge{false};
    bool reject_top_edge{false};
    bool reject_right_edge{false};
    bool reject_bottom_edge{false};
    bool filter_roi_noise{false};
    RectF core_bounds_local_px{};
};

inline void LoadOpaqueBgrPixel(
    const uint8_t* px,
    int32_t& out_b,
    int32_t& out_g,
    int32_t& out_r) noexcept {
    const uint32_t b = px[0];
    const uint32_t g = px[1];
    const uint32_t r = px[2];
    const uint32_t a = px[3];
    if (a == 255u || a == 0u) {
        out_b = static_cast<int32_t>(b);
        out_g = static_cast<int32_t>(g);
        out_r = static_cast<int32_t>(r);
    } else {
        const uint32_t half_a = a >> 1u;
        out_b = static_cast<int32_t>((std::min)(255u, (b * 255u + half_a) / a));
        out_g = static_cast<int32_t>((std::min)(255u, (g * 255u + half_a) / a));
        out_r = static_cast<int32_t>((std::min)(255u, (r * 255u + half_a) / a));
    }
}

inline void FillBgraPixels(uint8_t* dst, uint32_t count, uint8_t b, uint8_t g, uint8_t r) noexcept {
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t* px = dst + static_cast<size_t>(i) * 4u;
        px[0] = b;
        px[1] = g;
        px[2] = r;
        px[3] = 255u;
    }
}

[[nodiscard]] uint8_t HistogramMedian(const std::array<uint32_t, 256>& hist, uint32_t total) noexcept {
    if (total == 0) {
        return 255u;
    }
    const uint32_t target = total / 2u;
    uint32_t acc = 0;
    for (uint32_t i = 0; i < 256u; ++i) {
        acc += hist[i];
        if (acc > target) {
            return static_cast<uint8_t>(i);
        }
    }
    return 255u;
}

[[nodiscard]] BgrColor EstimatePerimeterBackgroundColor(const SnapshotView& view) noexcept {
    std::array<uint32_t, 256> hist_b{};
    std::array<uint32_t, 256> hist_g{};
    std::array<uint32_t, 256> hist_r{};
    uint32_t count = 0;

    auto sample_px = [&](uint32_t x, uint32_t y) noexcept {
        const uint8_t* px =
            view.data +
            static_cast<size_t>(y) * static_cast<size_t>(view.stride) +
            static_cast<size_t>(x) * 4u;
        int32_t b = 0;
        int32_t g = 0;
        int32_t r = 0;
        LoadOpaqueBgrPixel(px, b, g, r);
        ++hist_b[static_cast<size_t>(b)];
        ++hist_g[static_cast<size_t>(g)];
        ++hist_r[static_cast<size_t>(r)];
        ++count;
    };

    const uint32_t w = view.width;
    const uint32_t h = view.height;
    const uint32_t ring_depth = (w >= 8u && h >= 8u) ? 3u : 1u;

    for (uint32_t d = 0; d < ring_depth; ++d) {
        const uint32_t top_y = d;
        const uint32_t bot_y = h - 1u - d;
        const uint32_t left_x = d;
        const uint32_t right_x = w - 1u - d;

        for (uint32_t x = left_x; x <= right_x; ++x) {
            sample_px(x, top_y);
            if (bot_y > top_y) {
                sample_px(x, bot_y);
            }
        }
        for (uint32_t y = top_y + 1u; y < bot_y; ++y) {
            sample_px(left_x, y);
            if (right_x > left_x) {
                sample_px(right_x, y);
            }
        }
    }

    return BgrColor{
        HistogramMedian(hist_b, count),
        HistogramMedian(hist_g, count),
        HistogramMedian(hist_r, count),
    };
}

// Mitchell-Netravali cubic kernel (B = 1/3, C = 1/3)
[[nodiscard]] float EvalMitchellNetravali(float x) noexcept {
    const float t = std::abs(x);
    if (t < 1.0f) {
        return ((21.0f * t - 36.0f) * t * t + 16.0f) * (1.0f / 18.0f);
    }
    if (t < 2.0f) {
        return (((-7.0f * t + 36.0f) * t - 60.0f) * t + 32.0f) * (1.0f / 18.0f);
    }
    return 0.0f;
}

[[nodiscard]] std::vector<CubicTap4> BuildMitchellAxisTaps(uint32_t src_len, uint32_t dst_len) {
    std::vector<CubicTap4> taps(dst_len);
    if (src_len == 0 || dst_len == 0) {
        return taps;
    }

    if (src_len == dst_len) {
        for (uint32_t d = 0; d < dst_len; ++d) {
            taps[d].idx[0] = d;
            taps[d].idx[1] = d;
            taps[d].idx[2] = d;
            taps[d].idx[3] = d;
            taps[d].w[0] = 0;
            taps[d].w[1] = 16384;
            taps[d].w[2] = 0;
            taps[d].w[3] = 0;
        }
        return taps;
    }

    const int32_t max_src = static_cast<int32_t>(src_len) - 1;
    const float step = static_cast<float>(src_len) / static_cast<float>(dst_len);
    const float scale = static_cast<float>(dst_len) / static_cast<float>(src_len);

    for (uint32_t d = 0; d < dst_len; ++d) {
        const float src_pos = (static_cast<float>(d) + 0.5f) * step - 0.5f;
        const int32_t base = static_cast<int32_t>(std::floor(src_pos));
        const float frac = src_pos - static_cast<float>(base);

        CubicTap4& tap = taps[d];
        float fw[4]{};
        float sum = 0.0f;
        for (int32_t k = 0; k < 4; ++k) {
            const int32_t s_idx = std::clamp(base - 1 + k, 0, max_src);
            tap.idx[k] = static_cast<uint32_t>(s_idx);
            const float dist = static_cast<float>(k - 1) - frac;
            const float wk = EvalMitchellNetravali(scale < 1.0f ? (dist * scale) : dist);
            fw[k] = wk;
            sum += wk;
        }

        const float inv_sum = (sum > 1e-6f) ? (16384.0f / sum) : 4096.0f;
        int32_t w_sum = 0;
        for (int32_t k = 0; k < 4; ++k) {
            tap.w[k] = static_cast<int32_t>(std::lround(fw[k] * inv_sum));
            w_sum += tap.w[k];
        }
        tap.w[1] += (16384 - w_sum);
    }
    return taps;
}

template <typename FillFn>
[[nodiscard]] SoftwareBitmap CreateAndFillBgraSoftwareBitmap(
    uint32_t bmp_w,
    uint32_t bmp_h,
    FillFn&& fill_fn) {
    if (bmp_w == 0 || bmp_h == 0) {
        return SoftwareBitmap{nullptr};
    }

    SoftwareBitmap software_bitmap(
        BitmapPixelFormat::Bgra8,
        static_cast<int32_t>(bmp_w),
        static_cast<int32_t>(bmp_h),
        BitmapAlphaMode::Premultiplied);

    BitmapBuffer buffer = software_bitmap.LockBuffer(BitmapBufferAccessMode::Write);
    const BitmapPlaneDescription plane = buffer.GetPlaneDescription(0);
    IMemoryBufferReference mem_ref = buffer.CreateReference();
    const auto byte_access = mem_ref.as<::Windows::Foundation::IMemoryBufferByteAccess>();

    BYTE* dst_ptr = nullptr;
    UINT32 dst_capacity = 0;
    if (FAILED(byte_access->GetBuffer(&dst_ptr, &dst_capacity)) || dst_ptr == nullptr ||
        plane.StartIndex < 0 || plane.Stride < static_cast<int32_t>(bmp_w * 4u)) {
        mem_ref.Close();
        buffer.Close();
        return SoftwareBitmap{nullptr};
    }

    const size_t dst_stride = static_cast<size_t>(plane.Stride);
    const size_t required_bytes =
        static_cast<size_t>(plane.StartIndex) +
        static_cast<size_t>(bmp_h - 1u) * dst_stride +
        static_cast<size_t>(bmp_w) * 4u;
    if (required_bytes > static_cast<size_t>(dst_capacity)) {
        mem_ref.Close();
        buffer.Close();
        return SoftwareBitmap{nullptr};
    }

    uint8_t* dst_origin = dst_ptr + plane.StartIndex;
    fill_fn(dst_origin, dst_stride);

    mem_ref.Close();
    buffer.Close();
    return software_bitmap;
}

void ComputeOcrScaleAndDimensions(
    uint32_t src_w,
    uint32_t src_h,
    uint32_t max_dim,
    bool use_roi_scale,
    uint32_t& out_scaled_w,
    uint32_t& out_scaled_h,
    uint32_t& out_pad) noexcept {
    out_pad = (max_dim > 2u * kOcrPadPx + 8u) ? kOcrPadPx : 0u;
    const uint32_t max_inner = (max_dim > 2u * out_pad) ? (max_dim - 2u * out_pad) : max_dim;

    float desired_scale = 1.0f;
    if (use_roi_scale) {
        if (src_h <= 20u) {
            desired_scale = 2.0f;
        } else if (src_h <= 32u) {
            desired_scale = 1.5f;
        } else {
            desired_scale = 1.0f;
        }
    } else if (src_h <= 28u) {
        // Only apply mild upscaling when the entire selection is a very short single-line strip.
        // Blind 2x-3x upscaling on normal/thin UI fonts blurs 1px strokes and breaks WinRT OCR CJK recognition.
        desired_scale = 1.5f;
    }

    const float max_scale_x = static_cast<float>(max_inner) / static_cast<float>(src_w);
    const float max_scale_y = static_cast<float>(max_inner) / static_cast<float>(src_h);
    const float actual_scale = (std::min)(desired_scale, (std::min)(max_scale_x, max_scale_y));

    out_scaled_w = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(src_w) * static_cast<double>(actual_scale))),
        1u,
        max_inner);
    out_scaled_h = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(src_h) * static_cast<double>(actual_scale))),
        1u,
        max_inner);
}

[[nodiscard]] SoftwareBitmap BuildPaddedColorOcrBitmapAndLuminance(
    const SnapshotView& view,
    uint32_t scaled_w,
    uint32_t scaled_h,
    uint32_t pad,
    BgrColor border_color,
    std::vector<uint8_t>& out_inner_lum,
    std::array<uint32_t, 256>& out_lum_hist) {
    out_lum_hist.fill(0u);
    out_inner_lum.assign(static_cast<size_t>(scaled_w) * static_cast<size_t>(scaled_h), 0u);

    const uint32_t src_w = view.width;
    const uint32_t src_h = view.height;
    const uint32_t total_w = scaled_w + 2u * pad;
    const uint32_t total_h = scaled_h + 2u * pad;

    const std::vector<CubicTap4> x_taps = BuildMitchellAxisTaps(src_w, scaled_w);
    const std::vector<CubicTap4> y_taps = BuildMitchellAxisTaps(src_h, scaled_h);

    // 4-row ring buffer storing horizontally resampled BGR in Q4 fixed-point (3 channels per pixel).
    const size_t hrow_elems = static_cast<size_t>(scaled_w) * 3u;
    std::vector<int16_t> hrow_ring(4u * hrow_elems, 0);
    std::array<int32_t, 4> cached_src_y{-1, -1, -1, -1};
    std::vector<int32_t> unpremul_src_row(static_cast<size_t>(src_w) * 3u, 0);

    auto ensure_horiz_row = [&](uint32_t sy) -> const int16_t* {
        const size_t slot = static_cast<size_t>(sy & 3u);
        if (cached_src_y[slot] == static_cast<int32_t>(sy)) {
            return hrow_ring.data() + slot * hrow_elems;
        }

        const uint8_t* src_row =
            view.data + static_cast<size_t>(sy) * static_cast<size_t>(view.stride);
        for (uint32_t sx = 0; sx < src_w; ++sx) {
            const size_t off3 = static_cast<size_t>(sx) * 3u;
            LoadOpaqueBgrPixel(
                src_row + static_cast<size_t>(sx) * 4u,
                unpremul_src_row[off3 + 0u],
                unpremul_src_row[off3 + 1u],
                unpremul_src_row[off3 + 2u]);
        }

        int16_t* dst_hrow = hrow_ring.data() + slot * hrow_elems;
        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const CubicTap4& xt = x_taps[dx];
            const int32_t* p0 = unpremul_src_row.data() + static_cast<size_t>(xt.idx[0]) * 3u;
            const int32_t* p1 = unpremul_src_row.data() + static_cast<size_t>(xt.idx[1]) * 3u;
            const int32_t* p2 = unpremul_src_row.data() + static_cast<size_t>(xt.idx[2]) * 3u;
            const int32_t* p3 = unpremul_src_row.data() + static_cast<size_t>(xt.idx[3]) * 3u;

            const int32_t acc_b = p0[0] * xt.w[0] + p1[0] * xt.w[1] + p2[0] * xt.w[2] + p3[0] * xt.w[3];
            const int32_t acc_g = p0[1] * xt.w[0] + p1[1] * xt.w[1] + p2[1] * xt.w[2] + p3[1] * xt.w[3];
            const int32_t acc_r = p0[2] * xt.w[0] + p1[2] * xt.w[1] + p2[2] * xt.w[2] + p3[2] * xt.w[3];

            const size_t d_off = static_cast<size_t>(dx) * 3u;
            dst_hrow[d_off + 0u] = static_cast<int16_t>((acc_b + 512) >> 10);
            dst_hrow[d_off + 1u] = static_cast<int16_t>((acc_g + 512) >> 10);
            dst_hrow[d_off + 2u] = static_cast<int16_t>((acc_r + 512) >> 10);
        }

        cached_src_y[slot] = static_cast<int32_t>(sy);
        return dst_hrow;
    };

    return CreateAndFillBgraSoftwareBitmap(
        total_w,
        total_h,
        [&](uint8_t* dst_origin, size_t dst_stride) {
            for (uint32_t py = 0; py < pad; ++py) {
                FillBgraPixels(
                    dst_origin + static_cast<size_t>(py) * dst_stride,
                    total_w,
                    border_color.b,
                    border_color.g,
                    border_color.r);
            }

            for (uint32_t dy = 0; dy < scaled_h; ++dy) {
                uint8_t* dst_row = dst_origin + static_cast<size_t>(pad + dy) * dst_stride;
                if (pad > 0) {
                    FillBgraPixels(dst_row, pad, border_color.b, border_color.g, border_color.r);
                    FillBgraPixels(
                        dst_row + static_cast<size_t>(pad + scaled_w) * 4u,
                        pad,
                        border_color.b,
                        border_color.g,
                        border_color.r);
                }

                const CubicTap4& yt = y_taps[dy];
                const int16_t* r0 = ensure_horiz_row(yt.idx[0]);
                const int16_t* r1 = ensure_horiz_row(yt.idx[1]);
                const int16_t* r2 = ensure_horiz_row(yt.idx[2]);
                const int16_t* r3 = ensure_horiz_row(yt.idx[3]);

                uint8_t* out_px = dst_row + static_cast<size_t>(pad) * 4u;
                uint8_t* lum_row = out_inner_lum.data() + static_cast<size_t>(dy) * static_cast<size_t>(scaled_w);

                for (uint32_t dx = 0; dx < scaled_w; ++dx) {
                    const size_t off3 = static_cast<size_t>(dx) * 3u;
                    const int32_t vb =
                        r0[off3 + 0u] * yt.w[0] + r1[off3 + 0u] * yt.w[1] +
                        r2[off3 + 0u] * yt.w[2] + r3[off3 + 0u] * yt.w[3];
                    const int32_t vg =
                        r0[off3 + 1u] * yt.w[0] + r1[off3 + 1u] * yt.w[1] +
                        r2[off3 + 1u] * yt.w[2] + r3[off3 + 1u] * yt.w[3];
                    const int32_t vr =
                        r0[off3 + 2u] * yt.w[0] + r1[off3 + 2u] * yt.w[1] +
                        r2[off3 + 2u] * yt.w[2] + r3[off3 + 2u] * yt.w[3];

                    const uint32_t b8 = static_cast<uint32_t>(std::clamp((vb + (1 << 17)) >> 18, 0, 255));
                    const uint32_t g8 = static_cast<uint32_t>(std::clamp((vg + (1 << 17)) >> 18, 0, 255));
                    const uint32_t r8 = static_cast<uint32_t>(std::clamp((vr + (1 << 17)) >> 18, 0, 255));

                    out_px[0] = static_cast<uint8_t>(b8);
                    out_px[1] = static_cast<uint8_t>(g8);
                    out_px[2] = static_cast<uint8_t>(r8);
                    out_px[3] = 255u;
                    out_px += 4u;

                    const uint8_t y_lum = static_cast<uint8_t>((77u * r8 + 150u * g8 + 29u * b8 + 128u) >> 8u);
                    lum_row[dx] = y_lum;
                    ++out_lum_hist[y_lum];
                }
            }

            for (uint32_t py = 0; py < pad; ++py) {
                FillBgraPixels(
                    dst_origin + static_cast<size_t>(pad + scaled_h + py) * dst_stride,
                    total_w,
                    border_color.b,
                    border_color.g,
                    border_color.r);
            }
        });
}

[[nodiscard]] SoftwareBitmap BuildContrastEnhancedGrayOcrBitmap(
    uint32_t scaled_w,
    uint32_t scaled_h,
    uint32_t pad,
    BgrColor border_color,
    std::vector<uint8_t>& inner_lum,
    const std::array<uint32_t, 256>& lum_hist,
    bool allow_polarity_invert,
    bool* out_did_invert_polarity = nullptr) {
    if (out_did_invert_polarity) {
        *out_did_invert_polarity = false;
    }
    const uint64_t total_px = static_cast<uint64_t>(scaled_w) * static_cast<uint64_t>(scaled_h);
    if (total_px == 0 || inner_lum.size() < total_px) {
        return SoftwareBitmap{nullptr};
    }

    auto percentile_bin = [&](double frac) noexcept -> int32_t {
        const uint64_t raw_target = static_cast<uint64_t>(std::llround(static_cast<double>(total_px) * frac));
        const uint64_t target = (std::min)(raw_target, total_px - 1u);
        uint64_t acc = 0;
        for (int32_t i = 0; i < 256; ++i) {
            acc += lum_hist[static_cast<size_t>(i)];
            if (acc > target) {
                return i;
            }
        }
        return 255;
    };

    int32_t p_lo = percentile_bin(0.02);
    int32_t p_hi = percentile_bin(0.98);
    if (p_hi - p_lo < 16) {
        p_lo = (std::min)(p_lo, percentile_bin(0.001));
        p_hi = (std::max)(p_hi, percentile_bin(0.999));
    }
    if (p_hi - p_lo < 8) {
        int32_t min_bin = 255;
        int32_t max_bin = 0;
        for (int32_t i = 0; i < 256; ++i) {
            if (lum_hist[static_cast<size_t>(i)] > 0) {
                min_bin = (std::min)(min_bin, i);
                max_bin = (std::max)(max_bin, i);
            }
        }
        if (max_bin > min_bin) {
            p_lo = min_bin;
            p_hi = max_bin;
        }
    }

    const uint8_t border_lum_raw = static_cast<uint8_t>(
        (77u * static_cast<uint32_t>(border_color.r) +
         150u * static_cast<uint32_t>(border_color.g) +
         29u * static_cast<uint32_t>(border_color.b) + 128u) >> 8u);
    const bool invert_polarity =
        allow_polarity_invert &&
        (p_hi > p_lo + 16) &&
        ((p_hi - static_cast<int32_t>(border_lum_raw)) >
         (static_cast<int32_t>(border_lum_raw) - p_lo) + 12);
    if (out_did_invert_polarity) {
        *out_did_invert_polarity = invert_polarity;
    }

    std::array<uint8_t, 256> stretch_lut{};
    if (p_hi > p_lo) {
        const float span = static_cast<float>(p_hi - p_lo);
        for (int32_t v = 0; v < 256; ++v) {
            float mapped = 0.0f;
            if (v <= p_lo) {
                mapped = (p_lo > 0)
                    ? (static_cast<float>(v) / static_cast<float>(p_lo)) * 10.0f
                    : 10.0f;
            } else if (v >= p_hi) {
                mapped = (p_hi < 255)
                    ? (245.0f + (static_cast<float>(v - p_hi) / static_cast<float>(255 - p_hi)) * 10.0f)
                    : 245.0f;
            } else {
                mapped = 10.0f + (static_cast<float>(v - p_lo) / span) * 235.0f;
            }
            const int32_t clamped = std::clamp(static_cast<int32_t>(std::lround(mapped)), 0, 255);
            stretch_lut[static_cast<size_t>(v)] =
                static_cast<uint8_t>(invert_polarity ? (255 - clamped) : clamped);
        }
    } else {
        for (int32_t v = 0; v < 256; ++v) {
            stretch_lut[static_cast<size_t>(v)] =
                static_cast<uint8_t>(invert_polarity ? (255 - v) : v);
        }
    }

    for (uint8_t& y_val : inner_lum) {
        y_val = stretch_lut[y_val];
    }

    const uint8_t border_lum = stretch_lut[border_lum_raw];

    const uint32_t total_w = scaled_w + 2u * pad;
    const uint32_t total_h = scaled_h + 2u * pad;

    return CreateAndFillBgraSoftwareBitmap(
        total_w,
        total_h,
        [&](uint8_t* dst_origin, size_t dst_stride) {
            for (uint32_t py = 0; py < pad; ++py) {
                FillBgraPixels(
                    dst_origin + static_cast<size_t>(py) * dst_stride,
                    total_w,
                    border_lum,
                    border_lum,
                    border_lum);
            }

            const size_t stride_lum = static_cast<size_t>(scaled_w);
            for (uint32_t dy = 0; dy < scaled_h; ++dy) {
                uint8_t* dst_row = dst_origin + static_cast<size_t>(pad + dy) * dst_stride;
                if (pad > 0) {
                    FillBgraPixels(dst_row, pad, border_lum, border_lum, border_lum);
                    FillBgraPixels(
                        dst_row + static_cast<size_t>(pad + scaled_w) * 4u,
                        pad,
                        border_lum,
                        border_lum,
                        border_lum);
                }

                const uint8_t* row_cur = inner_lum.data() + static_cast<size_t>(dy) * stride_lum;
                const uint8_t* row_up = (dy > 0) ? (row_cur - stride_lum) : row_cur;
                const uint8_t* row_dn = (dy + 1u < scaled_h) ? (row_cur + stride_lum) : row_cur;
                uint8_t* out_px = dst_row + static_cast<size_t>(pad) * 4u;

                for (uint32_t dx = 0; dx < scaled_w; ++dx) {
                    const int32_t center = row_cur[dx];
                    const int32_t up = row_up[dx];
                    const int32_t down = row_dn[dx];
                    const int32_t left = (dx > 0) ? row_cur[dx - 1u] : center;
                    const int32_t right = (dx + 1u < scaled_w) ? row_cur[dx + 1u] : center;

                    const int32_t val = std::clamp(
                        center + ((4 * center - up - down - left - right) >> 2),
                        0,
                        255);
                    const uint8_t g8 = static_cast<uint8_t>(val);
                    out_px[0] = g8;
                    out_px[1] = g8;
                    out_px[2] = g8;
                    out_px[3] = 255u;
                    out_px += 4u;
                }
            }

            for (uint32_t py = 0; py < pad; ++py) {
                FillBgraPixels(
                    dst_origin + static_cast<size_t>(pad + scaled_h + py) * dst_stride,
                    total_w,
                    border_lum,
                    border_lum,
                    border_lum);
            }
        });
}

[[nodiscard]] bool IsSinglePunctuationHallucination(const std::vector<DecodedCharSlice>& slices) noexcept {
    if (slices.size() != 1u) {
        return false;
    }
    const uint32_t cp = slices[0].codepoint;
    switch (cp) {
        case L'.':
        case L',':
        case L'\'':
        case L'"':
        case L'`':
        case L'~':
        case L'_':
        case L'|':
        case L'-':
        case L':':
        case L';':
        case L'\\':
        case L'/':
        case L'^':
        case 0x3008u: // 〈
        case 0x3009u: // 〉
        case 0x300Au: // 《
        case 0x300Bu: // 》
        case 0x300Cu: // 「
        case 0x300Du: // 」
        case 0x300Eu: // 『
        case 0x300Fu: // 』
        case 0x3010u: // 【
        case 0x3011u: // 】
        case 0x3014u: // 〔
        case 0x3015u: // 〕
        case 0x3016u: // 〖
        case 0x3017u: // 〗
            return true;
        default:
            return false;
    }
}

[[nodiscard]] std::vector<RawWordCandidate> ExtractWordCandidatesFromOcrResult(
    const OcrResult& ocr_result,
    const RectF& region_bounds_f,
    uint32_t bmp_w,
    uint32_t bmp_h,
    float pad_f,
    float inv_scale_x,
    float inv_scale_y) {
    std::vector<RawWordCandidate> candidates;
    if (!ocr_result) {
        return candidates;
    }

    double angle_deg = 0.0;
    bool has_rotation = false;
    if (const auto text_angle = ocr_result.TextAngle()) {
        const double raw_angle = text_angle.Value();
        if (std::isfinite(raw_angle) && std::abs(raw_angle) > 0.05) {
            angle_deg = raw_angle;
            has_rotation = true;
        }
    }

    const float bmp_cx = static_cast<float>(bmp_w) * 0.5f;
    const float bmp_cy = static_cast<float>(bmp_h) * 0.5f;
    const double angle_rad = angle_deg * (3.14159265358979323846 / 180.0);
    const float cos_a = has_rotation ? static_cast<float>(std::cos(angle_rad)) : 1.0f;
    const float sin_a = has_rotation ? static_cast<float>(std::sin(angle_rad)) : 0.0f;

    const auto ocr_lines = ocr_result.Lines();
    for (const OcrLine& ocr_line : ocr_lines) {
        const auto ocr_words = ocr_line.Words();
        for (const OcrWord& word : ocr_words) {
            const winrt::hstring raw_word_hstr = word.Text();
            const std::wstring_view word_view(raw_word_hstr.c_str(), raw_word_hstr.size());
            if (word_view.empty()) {
                continue;
            }

            std::vector<DecodedCharSlice> slices = SliceUtf16Codepoints(word_view);
            if (slices.empty()) {
                continue;
            }

            const winrt::Windows::Foundation::Rect wr = word.BoundingRect();
            if (!std::isfinite(wr.X) || !std::isfinite(wr.Y) ||
                !std::isfinite(wr.Width) || !std::isfinite(wr.Height) ||
                wr.Width <= 0.0f || wr.Height <= 0.0f) {
                continue;
            }

            float unrot_x = wr.X;
            float unrot_y = wr.Y;
            if (has_rotation) {
                const float w_cx = wr.X + wr.Width * 0.5f;
                const float w_cy = wr.Y + wr.Height * 0.5f;
                const float dx = w_cx - bmp_cx;
                const float dy = w_cy - bmp_cy;
                const float orig_cx = bmp_cx + dx * cos_a - dy * sin_a;
                const float orig_cy = bmp_cy + dx * sin_a + dy * cos_a;
                unrot_x = orig_cx - wr.Width * 0.5f;
                unrot_y = orig_cy - wr.Height * 0.5f;
            }

            const float raw_left = region_bounds_f.left + (unrot_x - pad_f) * inv_scale_x;
            const float raw_top = region_bounds_f.top + (unrot_y - pad_f) * inv_scale_y;
            const float raw_right = region_bounds_f.left + (unrot_x + wr.Width - pad_f) * inv_scale_x;
            const float raw_bottom = region_bounds_f.top + (unrot_y + wr.Height - pad_f) * inv_scale_y;

            if (raw_right <= region_bounds_f.left + 0.25f ||
                raw_left >= region_bounds_f.right - 0.25f ||
                raw_bottom <= region_bounds_f.top + 0.25f ||
                raw_top >= region_bounds_f.bottom - 0.25f) {
                continue;
            }

            const float w_left = std::clamp(raw_left, region_bounds_f.left, region_bounds_f.right - 1.0f);
            const float w_top = std::clamp(raw_top, region_bounds_f.top, region_bounds_f.bottom - 1.0f);
            const float w_right = std::clamp((std::max)(raw_right, w_left + 1.0f), w_left + 1.0f, region_bounds_f.right);
            const float w_bottom = std::clamp((std::max)(raw_bottom, w_top + 1.0f), w_top + 1.0f, region_bounds_f.bottom);

            candidates.push_back(RawWordCandidate{
                std::wstring(word_view),
                std::move(slices),
                RectF{w_left, w_top, w_right, w_bottom},
            });
        }
    }
    return candidates;
}

[[nodiscard]] float ComputeCoveredWidthFraction(
    const RectF& target,
    std::span<const RawWordCandidate> existing) {
    const float target_w = target.Width();
    const float target_h = target.Height();
    if (target_w <= 0.0f || target_h <= 0.0f || existing.empty()) {
        return 0.0f;
    }

    std::vector<std::pair<float, float>> intervals;
    for (const RawWordCandidate& cand : existing) {
        const RectF& r = cand.rect_local;
        const float v_overlap = (std::min)(r.bottom, target.bottom) - (std::max)(r.top, target.top);
        const float min_h = (std::min)(r.Height(), target_h);
        if (v_overlap <= 0.40f * min_h) {
            continue;
        }
        const float xl = (std::max)(r.left, target.left);
        const float xr = (std::min)(r.right, target.right);
        if (xr > xl) {
            intervals.emplace_back(xl, xr);
        }
    }

    if (intervals.empty()) {
        return 0.0f;
    }

    std::sort(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) noexcept {
        return a.first < b.first;
    });

    float covered = 0.0f;
    float cur_l = intervals[0].first;
    float cur_r = intervals[0].second;
    for (size_t i = 1; i < intervals.size(); ++i) {
        if (intervals[i].first <= cur_r) {
            cur_r = (std::max)(cur_r, intervals[i].second);
        } else {
            covered += (cur_r - cur_l);
            cur_l = intervals[i].first;
            cur_r = intervals[i].second;
        }
    }
    covered += (cur_r - cur_l);
    return covered / target_w;
}

void MergeComplementaryPassCandidates(
    std::vector<RawWordCandidate>& primary,
    std::vector<RawWordCandidate>&& secondary) {
    for (RawWordCandidate& sec : secondary) {
        const float covered = ComputeCoveredWidthFraction(sec.rect_local, primary);
        if (covered >= 0.72f) {
            continue;
        }

        const float sec_w = sec.rect_local.Width();
        const float sec_h = sec.rect_local.Height();
        const size_t sec_len = sec.slices.size();

        auto is_subsumed_fragment = [&](const RawWordCandidate& existing) noexcept {
            const float ex_w = existing.rect_local.Width();
            if (ex_w <= 0.0f || sec_w <= ex_w * 1.35f || sec_len <= existing.slices.size()) {
                return false;
            }
            const float v_overlap =
                (std::min)(existing.rect_local.bottom, sec.rect_local.bottom) -
                (std::max)(existing.rect_local.top, sec.rect_local.top);
            if (v_overlap <= 0.40f * (std::min)(existing.rect_local.Height(), sec_h)) {
                return false;
            }
            const float h_overlap =
                (std::min)(existing.rect_local.right, sec.rect_local.right) -
                (std::max)(existing.rect_local.left, sec.rect_local.left);
            return h_overlap >= 0.75f * ex_w;
        };

        bool has_subsumed = false;
        for (const RawWordCandidate& existing : primary) {
            if (is_subsumed_fragment(existing)) {
                has_subsumed = true;
                break;
            }
        }

        if (has_subsumed) {
            std::vector<RawWordCandidate> non_subsumed;
            non_subsumed.reserve(primary.size());
            for (const RawWordCandidate& existing : primary) {
                if (!is_subsumed_fragment(existing)) {
                    non_subsumed.push_back(existing);
                }
            }
            if (ComputeCoveredWidthFraction(sec.rect_local, non_subsumed) < 0.25f) {
                std::erase_if(primary, is_subsumed_fragment);
                primary.push_back(std::move(sec));
                continue;
            }
        }

        if (covered >= 0.30f) {
            continue;
        }

        primary.push_back(std::move(sec));
    }
}

void FilterRegionCandidates(
    std::vector<RawWordCandidate>& candidates,
    const RectF& region_bounds_f,
    const RegionOcrOptions& opts) {
    if (!opts.reject_internal_tile_edges && !opts.filter_roi_noise) {
        return;
    }

    constexpr float kTileEdgeMarginPx = 1.5f;
    constexpr float kCoreExpandPx = 4.0f;

    std::erase_if(candidates, [&](const RawWordCandidate& cand) noexcept {
        const RectF& r = cand.rect_local;
        if (opts.reject_internal_tile_edges) {
            if ((opts.reject_left_edge && r.left <= region_bounds_f.left + kTileEdgeMarginPx) ||
                (opts.reject_top_edge && r.top <= region_bounds_f.top + kTileEdgeMarginPx) ||
                (opts.reject_right_edge && r.right >= region_bounds_f.right - kTileEdgeMarginPx) ||
                (opts.reject_bottom_edge && r.bottom >= region_bounds_f.bottom - kTileEdgeMarginPx)) {
                return true;
            }
        }

        if (opts.filter_roi_noise) {
            if (IsSinglePunctuationHallucination(cand.slices)) {
                return true;
            }
            if (opts.core_bounds_local_px.Width() > 0.0f && opts.core_bounds_local_px.Height() > 0.0f) {
                const bool intersects_core =
                    r.right >= opts.core_bounds_local_px.left - kCoreExpandPx &&
                    r.left <= opts.core_bounds_local_px.right + kCoreExpandPx &&
                    r.bottom >= opts.core_bounds_local_px.top - kCoreExpandPx &&
                    r.top <= opts.core_bounds_local_px.bottom + kCoreExpandPx;
                if (!intersects_core) {
                    return true;
                }
            }
        }
        return false;
    });
}

[[nodiscard]] std::vector<RawWordCandidate> RunOcrOnView(
    const OcrEngine& engine,
    const SnapshotView& view,
    const RectF& sel_bounds_f,
    uint32_t max_dim,
    const RegionOcrOptions& opts,
    const std::atomic<bool>& alive_flag) {
    std::vector<RawWordCandidate> candidates;
    if (!view.IsValid() || !alive_flag.load(std::memory_order_acquire)) {
        return candidates;
    }

    uint32_t scaled_w = 0;
    uint32_t scaled_h = 0;
    uint32_t pad = 0;
    ComputeOcrScaleAndDimensions(
        view.width,
        view.height,
        max_dim,
        opts.use_roi_scale,
        scaled_w,
        scaled_h,
        pad);

    const BgrColor border_color = EstimatePerimeterBackgroundColor(view);
    std::vector<uint8_t> inner_lum;
    std::array<uint32_t, 256> lum_hist{};

    SoftwareBitmap color_bitmap = BuildPaddedColorOcrBitmapAndLuminance(
        view,
        scaled_w,
        scaled_h,
        pad,
        border_color,
        inner_lum,
        lum_hist);
    if (!color_bitmap) {
        return candidates;
    }
    if (!alive_flag.load(std::memory_order_acquire)) {
        color_bitmap.Close();
        color_bitmap = nullptr;
        return candidates;
    }

    const uint32_t total_w = scaled_w + 2u * pad;
    const uint32_t total_h = scaled_h + 2u * pad;
    const float inv_scale_x = static_cast<float>(view.width) / static_cast<float>(scaled_w);
    const float inv_scale_y = static_cast<float>(view.height) / static_cast<float>(scaled_h);
    const float pad_f = static_cast<float>(pad);
    const RectF region_bounds_f{
        sel_bounds_f.left + static_cast<float>(view.origin_x),
        sel_bounds_f.top + static_cast<float>(view.origin_y),
        sel_bounds_f.left + static_cast<float>(view.origin_x + view.width),
        sel_bounds_f.top + static_cast<float>(view.origin_y + view.height),
    };

    const OcrResult color_result = engine.RecognizeAsync(color_bitmap).get();
    color_bitmap.Close();
    color_bitmap = nullptr;
    if (!alive_flag.load(std::memory_order_acquire)) {
        return candidates;
    }

    candidates = ExtractWordCandidatesFromOcrResult(
        color_result,
        region_bounds_f,
        total_w,
        total_h,
        pad_f,
        inv_scale_x,
        inv_scale_y);
    FilterRegionCandidates(candidates, region_bounds_f, opts);

    bool should_run_gray = opts.run_gray_pass && alive_flag.load(std::memory_order_acquire);
    if (should_run_gray && opts.gray_only_if_insufficient && !candidates.empty()) {
        if (opts.core_bounds_local_px.Width() > 0.0f) {
            const float core_covered = ComputeCoveredWidthFraction(opts.core_bounds_local_px, candidates);
            if (core_covered >= 0.45f) {
                should_run_gray = false;
            }
        } else {
            should_run_gray = false;
        }
    }

    if (should_run_gray) {
        bool did_invert_polarity = false;
        SoftwareBitmap gray_bitmap = BuildContrastEnhancedGrayOcrBitmap(
            scaled_w,
            scaled_h,
            pad,
            border_color,
            inner_lum,
            lum_hist,
            opts.allow_polarity_invert,
            &did_invert_polarity);
        inner_lum.clear();
        inner_lum.shrink_to_fit();

        if (gray_bitmap) {
            if (!alive_flag.load(std::memory_order_acquire)) {
                gray_bitmap.Close();
                gray_bitmap = nullptr;
                return candidates;
            }

            const OcrResult gray_result = engine.RecognizeAsync(gray_bitmap).get();
            gray_bitmap.Close();
            gray_bitmap = nullptr;
            if (!alive_flag.load(std::memory_order_acquire)) {
                return candidates;
            }

            std::vector<RawWordCandidate> gray_candidates = ExtractWordCandidatesFromOcrResult(
                gray_result,
                region_bounds_f,
                total_w,
                total_h,
                pad_f,
                inv_scale_x,
                inv_scale_y);
            FilterRegionCandidates(gray_candidates, region_bounds_f, opts);
            if (did_invert_polarity && !gray_candidates.empty()) {
                // On dark-mode captures, WinRT OCR is substantially more accurate on polarity-inverted
                // dark-on-light grayscale than raw light-on-dark color; let gray take priority and keep
                // color only for uncovered regions (e.g. saturated colored text).
                MergeComplementaryPassCandidates(gray_candidates, std::move(candidates));
                candidates = std::move(gray_candidates);
            } else {
                MergeComplementaryPassCandidates(candidates, std::move(gray_candidates));
            }
        }
    }

    return candidates;
}

[[nodiscard]] std::vector<UncoveredRoiBox> DetectUncoveredTextRois(
    const CpuDesktopSnapshot& cropped,
    const RectF& sel_bounds_f,
    std::span<const RawWordCandidate> existing_candidates) {
    std::vector<UncoveredRoiBox> rois;
    if (!cropped.IsValid() || cropped.width < 12u || cropped.height < 12u) {
        return rois;
    }

    const uint32_t img_w = cropped.width;
    const uint32_t img_h = cropped.height;
    const uint32_t ds = ((std::max)(img_w, img_h) > 1800u) ? 2u : 1u;
    const uint32_t cell_src = 4u * ds;
    const uint32_t grid_w = (img_w + cell_src - 1u) / cell_src;
    const uint32_t grid_h = (img_h + cell_src - 1u) / cell_src;
    if (grid_w == 0 || grid_h == 0) {
        return rois;
    }

    const size_t grid_count = static_cast<size_t>(grid_w) * static_cast<size_t>(grid_h);
    std::vector<uint8_t> covered(grid_count, 0u);

    for (const RawWordCandidate& cand : existing_candidates) {
        const float rel_l = std::clamp(cand.rect_local.left - sel_bounds_f.left, 0.0f, static_cast<float>(img_w));
        const float rel_t = std::clamp(cand.rect_local.top - sel_bounds_f.top, 0.0f, static_cast<float>(img_h));
        const float rel_r = std::clamp(cand.rect_local.right - sel_bounds_f.left, 0.0f, static_cast<float>(img_w));
        const float rel_b = std::clamp(cand.rect_local.bottom - sel_bounds_f.top, 0.0f, static_cast<float>(img_h));
        if (rel_r <= rel_l || rel_b <= rel_t) {
            continue;
        }

        const uint32_t cx0 = (std::min)(grid_w - 1u, static_cast<uint32_t>(std::floor(rel_l / static_cast<float>(cell_src))));
        const uint32_t cy0 = (std::min)(grid_h - 1u, static_cast<uint32_t>(std::floor(rel_t / static_cast<float>(cell_src))));
        const uint32_t cx1 = (std::min)(grid_w, static_cast<uint32_t>(std::ceil(rel_r / static_cast<float>(cell_src))));
        const uint32_t cy1 = (std::min)(grid_h, static_cast<uint32_t>(std::ceil(rel_b / static_cast<float>(cell_src))));
        for (uint32_t cy = cy0; cy < cy1; ++cy) {
            uint8_t* row = covered.data() + static_cast<size_t>(cy) * static_cast<size_t>(grid_w);
            for (uint32_t cx = cx0; cx < cx1; ++cx) {
                row[cx] = 1u;
            }
        }
    }

    constexpr int32_t kEdgeThresh = 18;
    const uint8_t* base_ptr = cropped.pixels_pbgra.data();
    const size_t stride_bytes = static_cast<size_t>(cropped.stride);
    std::vector<uint8_t> active(grid_count, 0u);

    for (uint32_t cy = 0; cy < grid_h; ++cy) {
        const uint32_t sy_start = cy * cell_src;
        const uint32_t sy_end = (std::min)(img_h, sy_start + cell_src);
        const size_t row_grid_off = static_cast<size_t>(cy) * static_cast<size_t>(grid_w);

        for (uint32_t cx = 0; cx < grid_w; ++cx) {
            if (covered[row_grid_off + cx] != 0u) {
                continue;
            }

            const uint32_t sx_start = cx * cell_src;
            const uint32_t sx_end = (std::min)(img_w, sx_start + cell_src);
            uint32_t hx_cnt = 0;
            uint32_t vy_cnt = 0;

            for (uint32_t sy = sy_start; sy < sy_end; sy += ds) {
                const uint8_t* row_cur = base_ptr + static_cast<size_t>(sy) * stride_bytes;
                const uint8_t* row_up = (sy >= ds)
                    ? (base_ptr + static_cast<size_t>(sy - ds) * stride_bytes)
                    : row_cur;

                for (uint32_t sx = sx_start; sx < sx_end; sx += ds) {
                    const uint8_t* px = row_cur + static_cast<size_t>(sx) * 4u;
                    if (sx >= ds) {
                        const uint8_t* px_l = row_cur + static_cast<size_t>(sx - ds) * 4u;
                        const int32_t db = std::abs(static_cast<int32_t>(px[0]) - static_cast<int32_t>(px_l[0]));
                        const int32_t dg = std::abs(static_cast<int32_t>(px[1]) - static_cast<int32_t>(px_l[1]));
                        const int32_t dr = std::abs(static_cast<int32_t>(px[2]) - static_cast<int32_t>(px_l[2]));
                        if ((std::max)(db, (std::max)(dg, dr)) >= kEdgeThresh) {
                            ++hx_cnt;
                        }
                    }
                    if (sy >= ds) {
                        const uint8_t* px_u = row_up + static_cast<size_t>(sx) * 4u;
                        const int32_t db = std::abs(static_cast<int32_t>(px[0]) - static_cast<int32_t>(px_u[0]));
                        const int32_t dg = std::abs(static_cast<int32_t>(px[1]) - static_cast<int32_t>(px_u[1]));
                        const int32_t dr = std::abs(static_cast<int32_t>(px[2]) - static_cast<int32_t>(px_u[2]));
                        if ((std::max)(db, (std::max)(dg, dr)) >= kEdgeThresh) {
                            ++vy_cnt;
                        }
                    }
                }
            }

            // Text glyphs exhibit both horizontal and vertical stroke transitions,
            // whereas straight UI card borders/dividers only trigger one axis.
            if (hx_cnt >= 1u && vy_cnt >= 1u && (hx_cnt + vy_cnt) >= 3u) {
                active[row_grid_off + cx] = 1u;
            }
        }
    }

    // 1-cell horizontal gap closing bridges tight inter-character gaps without bloating
    // outer bounds or gluing nearby UI icons (8px+ away) onto short text labels.
    std::vector<uint8_t> dilated = active;
    for (uint32_t cy = 0; cy < grid_h; ++cy) {
        const size_t row_off = static_cast<size_t>(cy) * static_cast<size_t>(grid_w);
        for (uint32_t cx = 1u; cx + 1u < grid_w; ++cx) {
            if (dilated[row_off + cx] == 0u &&
                covered[row_off + cx] == 0u &&
                active[row_off + cx - 1u] != 0u &&
                active[row_off + cx + 1u] != 0u) {
                dilated[row_off + cx] = 1u;
            }
        }
    }

    std::vector<uint8_t> visited(grid_count, 0u);
    std::vector<uint32_t> stack;
    stack.reserve(256u);

    for (uint32_t cy = 0; cy < grid_h; ++cy) {
        for (uint32_t cx = 0; cx < grid_w; ++cx) {
            const size_t start_idx = static_cast<size_t>(cy) * static_cast<size_t>(grid_w) + cx;
            if (dilated[start_idx] == 0u || visited[start_idx] != 0u) {
                continue;
            }

            visited[start_idx] = 1u;
            stack.clear();
            stack.push_back(static_cast<uint32_t>(start_idx));

            uint32_t min_cx = cx;
            uint32_t max_cx = cx;
            uint32_t min_cy = cy;
            uint32_t max_cy = cy;
            uint32_t raw_active = 0;

            while (!stack.empty()) {
                const uint32_t cur = stack.back();
                stack.pop_back();
                const uint32_t ux = cur % grid_w;
                const uint32_t uy = cur / grid_w;

                min_cx = (std::min)(min_cx, ux);
                max_cx = (std::max)(max_cx, ux);
                min_cy = (std::min)(min_cy, uy);
                max_cy = (std::max)(max_cy, uy);
                if (active[cur] != 0u) {
                    ++raw_active;
                }

                const uint32_t ny0 = (uy > 0u) ? (uy - 1u) : 0u;
                const uint32_t ny1 = (uy + 1u < grid_h) ? (uy + 1u) : (grid_h - 1u);
                const uint32_t nx0 = (ux > 0u) ? (ux - 1u) : 0u;
                const uint32_t nx1 = (ux + 1u < grid_w) ? (ux + 1u) : (grid_w - 1u);

                for (uint32_t ny = ny0; ny <= ny1; ++ny) {
                    const size_t nrow = static_cast<size_t>(ny) * static_cast<size_t>(grid_w);
                    for (uint32_t nx = nx0; nx <= nx1; ++nx) {
                        const size_t nidx = nrow + nx;
                        if (dilated[nidx] != 0u && visited[nidx] == 0u) {
                            visited[nidx] = 1u;
                            stack.push_back(static_cast<uint32_t>(nidx));
                        }
                    }
                }
            }

            if (raw_active < 2u) {
                continue;
            }

            // Trim the 1-cell horizontal dilation apron back toward active strokes.
            const uint32_t tight_x0 = min_cx * cell_src;
            const uint32_t tight_y0 = min_cy * cell_src;
            const uint32_t tight_x1 = (std::min)(img_w, (max_cx + 1u) * cell_src);
            const uint32_t tight_y1 = (std::min)(img_h, (max_cy + 1u) * cell_src);
            const uint32_t box_w = tight_x1 - tight_x0;
            const uint32_t box_h = tight_y1 - tight_y0;

            if (box_w < 10u || box_h < 8u) {
                continue;
            }
            if (box_h > box_w * 4u && box_w <= cell_src * 2u) {
                continue;
            }

            const uint32_t bbox_cells = (max_cx - min_cx + 1u) * (max_cy - min_cy + 1u);
            const float fill_ratio = (bbox_cells > 0u)
                ? (static_cast<float>(raw_active) / static_cast<float>(bbox_cells))
                : 0.0f;

            // Reject large dense non-text photo/illustration blobs.
            if (box_w > 360u && box_h > 220u && fill_ratio > 0.40f) {
                continue;
            }
            if (box_h > 280u && box_w > 280u) {
                continue;
            }

            rois.push_back(UncoveredRoiBox{
                tight_x0,
                tight_y0,
                tight_x1,
                tight_y1,
                raw_active,
                0.0f,
            });
        }
    }

    if (rois.empty()) {
        return rois;
    }

    // Merge closely adjacent fragments on the same horizontal text line (e.g. short words
    // inside one button/card) without merging separate vertical lines.
    std::sort(rois.begin(), rois.end(), [](const UncoveredRoiBox& a, const UncoveredRoiBox& b) noexcept {
        if (a.y0 != b.y0) {
            return a.y0 < b.y0;
        }
        return a.x0 < b.x0;
    });

    std::vector<UncoveredRoiBox> merged;
    merged.reserve(rois.size());
    for (const UncoveredRoiBox& box : rois) {
        bool did_merge = false;
        for (UncoveredRoiBox& dst : merged) {
            const uint32_t ov_top = (std::max)(dst.y0, box.y0);
            const uint32_t ov_bot = (std::min)(dst.y1, box.y1);
            if (ov_bot <= ov_top) {
                continue;
            }
            const uint32_t v_ov = ov_bot - ov_top;
            const uint32_t min_h = (std::min)(dst.Height(), box.Height());
            const uint32_t max_h = (std::max)(dst.Height(), box.Height());
            if (v_ov * 2u < min_h || max_h > min_h * 2u + 8u) {
                continue;
            }

            const uint32_t h_gap = (box.x0 > dst.x1)
                ? (box.x0 - dst.x1)
                : ((dst.x0 > box.x1) ? (dst.x0 - box.x1) : 0u);
            const uint32_t max_h_gap = std::clamp(min_h / 2u, 6u, 18u);
            const uint32_t cand_x0 = (std::min)(dst.x0, box.x0);
            const uint32_t cand_x1 = (std::max)(dst.x1, box.x1);
            const uint32_t cand_y0 = (std::min)(dst.y0, box.y0);
            const uint32_t cand_y1 = (std::max)(dst.y1, box.y1);

            if (h_gap <= max_h_gap && (cand_x1 - cand_x0) <= 680u && (cand_y1 - cand_y0) <= 120u) {
                dst.x0 = cand_x0;
                dst.y0 = cand_y0;
                dst.x1 = cand_x1;
                dst.y1 = cand_y1;
                dst.active_cells += box.active_cells;
                did_merge = true;
                break;
            }
        }
        if (!did_merge) {
            merged.push_back(box);
        }
    }

    for (UncoveredRoiBox& box : merged) {
        const float w = static_cast<float>(box.Width());
        const float h = static_cast<float>(box.Height());
        const float cell_area = (std::max)(1.0f, (w / static_cast<float>(cell_src)) * (h / static_cast<float>(cell_src)));
        const float density = std::clamp(static_cast<float>(box.active_cells) / cell_area, 0.0f, 1.0f);

        float height_score = 1.0f;
        if (h >= 10.0f && h <= 88.0f) {
            height_score = 2.5f;
        } else if (h <= 140.0f) {
            height_score = 1.5f;
        } else {
            height_score = 0.6f;
        }

        const float aspect = w / (std::max)(1.0f, h);
        const float aspect_score = (aspect >= 1.15f && aspect <= 18.0f)
            ? 1.8f
            : ((aspect >= 0.75f && aspect <= 18.0f) ? 1.2f : 0.7f);
        const float size_bonus = (box.Width() >= cell_src * 3u || box.active_cells >= 6u) ? 1.3f : 0.85f;
        const float density_score = (density >= 0.12f && density <= 0.88f) ? (1.0f + density) : 0.6f;
        box.score = height_score * aspect_score * size_bonus * density_score;
    }

    std::sort(merged.begin(), merged.end(), [](const UncoveredRoiBox& a, const UncoveredRoiBox& b) noexcept {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        if (a.y0 != b.y0) {
            return a.y0 < b.y0;
        }
        return a.x0 < b.x0;
    });

    constexpr size_t kMaxRawRescueRois = 160u;
    if (merged.size() > kMaxRawRescueRois) {
        merged.resize(kMaxRawRescueRois);
    }

    return merged;
}

struct AtlasRoiPatch {
    size_t roi_index{0};
    uint32_t crop_x0{0};
    uint32_t crop_y0{0};
    uint32_t crop_w{0};
    uint32_t crop_h{0};
    uint32_t scaled_w{0};
    uint32_t scaled_h{0};
    bool is_light_bg{true};
    RectF core_bounds_local_px{};
    std::vector<uint8_t> bgra_pixels; // scaled_w * scaled_h * 4 (opaque BGRA)
};

[[nodiscard]] AtlasRoiPatch BuildNormalizedGrayAtlasPatch(
    const CpuDesktopSnapshot& cropped,
    const RectF& sel_bounds_f,
    const UncoveredRoiBox& roi,
    size_t roi_index) {
    AtlasRoiPatch patch{};
    patch.roi_index = roi_index;
    if (!cropped.IsValid() || roi.Width() == 0u || roi.Height() == 0u) {
        return patch;
    }

    const uint32_t margin_x = 4u;
    const uint32_t margin_y = (roi.Height() <= 20u) ? 5u : 4u;
    const uint32_t crop_x0 = (roi.x0 > margin_x) ? (roi.x0 - margin_x) : 0u;
    const uint32_t crop_y0 = (roi.y0 > margin_y) ? (roi.y0 - margin_y) : 0u;
    const uint32_t crop_x1 = (std::min)(cropped.width, roi.x1 + margin_x);
    const uint32_t crop_y1 = (std::min)(cropped.height, roi.y1 + margin_y);
    const uint32_t crop_w = crop_x1 - crop_x0;
    const uint32_t crop_h = crop_y1 - crop_y0;
    if (crop_w == 0u || crop_h == 0u) {
        return patch;
    }

    // Estimate true local background from the unexpanded core box so colored pills on light pages
    // are not misled by outer page background pixels.
    std::array<uint32_t, 256> hist_b{};
    std::array<uint32_t, 256> hist_g{};
    std::array<uint32_t, 256> hist_r{};
    std::array<uint32_t, 256> hist_lum{};
    uint32_t core_px_count = 0;

    for (uint32_t sy = roi.y0; sy < roi.y1; ++sy) {
        const uint8_t* src_row =
            cropped.pixels_pbgra.data() + static_cast<size_t>(sy) * static_cast<size_t>(cropped.stride);
        for (uint32_t sx = roi.x0; sx < roi.x1; ++sx) {
            int32_t b = 0;
            int32_t g = 0;
            int32_t r = 0;
            LoadOpaqueBgrPixel(src_row + static_cast<size_t>(sx) * 4u, b, g, r);
            ++hist_b[static_cast<size_t>(b)];
            ++hist_g[static_cast<size_t>(g)];
            ++hist_r[static_cast<size_t>(r)];
            const uint8_t lum = static_cast<uint8_t>((77u * static_cast<uint32_t>(r) +
                                                      150u * static_cast<uint32_t>(g) +
                                                      29u * static_cast<uint32_t>(b) + 128u) >> 8u);
            ++hist_lum[lum];
            ++core_px_count;
        }
    }
    if (core_px_count == 0u) {
        return patch;
    }

    const int32_t core_bg_b = static_cast<int32_t>(HistogramMedian(hist_b, core_px_count));
    const int32_t core_bg_g = static_cast<int32_t>(HistogramMedian(hist_g, core_px_count));
    const int32_t core_bg_r = static_cast<int32_t>(HistogramMedian(hist_r, core_px_count));
    const int32_t core_bg_lum = static_cast<int32_t>(HistogramMedian(hist_lum, core_px_count));

    auto percentile_bin = [&](double frac) noexcept -> int32_t {
        const uint32_t raw_target = static_cast<uint32_t>(std::lround(static_cast<double>(core_px_count) * frac));
        const uint32_t target = (std::min)(raw_target, core_px_count - 1u);
        uint32_t acc = 0;
        for (int32_t i = 0; i < 256; ++i) {
            acc += hist_lum[static_cast<size_t>(i)];
            if (acc > target) {
                return i;
            }
        }
        return 255;
    };

    int32_t p_lo = percentile_bin(0.02);
    int32_t p_hi = percentile_bin(0.98);
    if (p_hi - p_lo < 14) {
        p_lo = (std::min)(p_lo, percentile_bin(0.002));
        p_hi = (std::max)(p_hi, percentile_bin(0.998));
    }
    if (p_hi - p_lo < 8) {
        int32_t min_bin = 255;
        int32_t max_bin = 0;
        for (int32_t i = 0; i < 256; ++i) {
            if (hist_lum[static_cast<size_t>(i)] > 0u) {
                min_bin = (std::min)(min_bin, i);
                max_bin = (std::max)(max_bin, i);
            }
        }
        if (max_bin > min_bin) {
            p_lo = min_bin;
            p_hi = max_bin;
        }
    }

    // Reject tiny very-low-contrast UI corner artifacts (e.g., subtle card border corners).
    if (roi.Width() <= 24u && roi.Height() <= 20u && (p_hi - p_lo) < 42) {
        return patch;
    }

    const bool invert_polarity =
        (p_hi > p_lo + 12) &&
        ((p_hi - core_bg_lum) > (core_bg_lum - p_lo) + 8);
    patch.is_light_bg = (!invert_polarity && core_bg_lum >= 150);

    // Map each patch's own local background cleanly to pure white (255) and text strokes to near-black (10)
    // with a minimum contrast floor so faint 1px UI borders are not amplified to harsh black.
    std::array<uint8_t, 256> norm_lut{};
    if (!invert_polarity) {
        const int32_t bg_anchor = (std::max)(p_lo + 8, core_bg_lum - 3);
        const int32_t fg_anchor = (std::min)(p_lo, bg_anchor - 8);
        const float span = (std::max)(48.0f, static_cast<float>(bg_anchor - fg_anchor));
        for (int32_t v = 0; v < 256; ++v) {
            if (v >= bg_anchor) {
                norm_lut[static_cast<size_t>(v)] = 255u;
            } else {
                const float dist = static_cast<float>(bg_anchor - v);
                const float t = std::clamp(dist / span, 0.0f, 1.0f);
                norm_lut[static_cast<size_t>(v)] = static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::lround(255.0f - t * 245.0f)), 10, 255));
            }
        }
    } else {
        const int32_t bg_anchor = (std::min)(p_hi - 8, core_bg_lum + 3);
        const int32_t fg_anchor = (std::max)(p_hi, bg_anchor + 8);
        const float span = (std::max)(48.0f, static_cast<float>(fg_anchor - bg_anchor));
        for (int32_t v = 0; v < 256; ++v) {
            if (v <= bg_anchor) {
                norm_lut[static_cast<size_t>(v)] = 255u;
            } else {
                const float dist = static_cast<float>(v - bg_anchor);
                const float t = std::clamp(dist / span, 0.0f, 1.0f);
                norm_lut[static_cast<size_t>(v)] = static_cast<uint8_t>(std::clamp(static_cast<int32_t>(std::lround(255.0f - t * 245.0f)), 10, 255));
            }
        }
    }

    const size_t crop_px_count = static_cast<size_t>(crop_w) * static_cast<size_t>(crop_h);
    std::vector<uint8_t> crop_gray(crop_px_count, 255u);
    std::vector<uint8_t> crop_bgr(crop_px_count * 3u, 255u);

    for (uint32_t y = 0; y < crop_h; ++y) {
        const uint8_t* src_row =
            cropped.pixels_pbgra.data() + static_cast<size_t>(crop_y0 + y) * static_cast<size_t>(cropped.stride);
        for (uint32_t x = 0; x < crop_w; ++x) {
            int32_t b = 0;
            int32_t g = 0;
            int32_t r = 0;
            LoadOpaqueBgrPixel(src_row + static_cast<size_t>(crop_x0 + x) * 4u, b, g, r);
            const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(crop_w) + x;
            crop_bgr[idx * 3u + 0u] = static_cast<uint8_t>(b);
            crop_bgr[idx * 3u + 1u] = static_cast<uint8_t>(g);
            crop_bgr[idx * 3u + 2u] = static_cast<uint8_t>(r);
            const uint8_t lum = static_cast<uint8_t>((77u * static_cast<uint32_t>(r) +
                                                      150u * static_cast<uint32_t>(g) +
                                                      29u * static_cast<uint32_t>(b) + 128u) >> 8u);
            crop_gray[idx] = norm_lut[lum];
        }
    }

    // Erase dark exterior frame/corner artifacts touching the crop perimeter (e.g., white page corners
    // outside a colored rounded pill that inverted to black, or card borders crossing the edge).
    std::vector<uint8_t> flood_seen(crop_px_count, 0u);
    std::vector<uint8_t> erased_mask(crop_px_count, 0u);
    std::vector<uint32_t> flood_queue;
    std::vector<uint32_t> flood_region;
    bool any_erased = false;
    const size_t max_erased_px = (crop_px_count * 65u) / 100u;

    auto try_clean_exterior_seed = [&](uint32_t sx, uint32_t sy) {
        const size_t sidx = static_cast<size_t>(sy) * static_cast<size_t>(crop_w) + sx;
        if (flood_seen[sidx] != 0u || crop_gray[sidx] >= 225u) {
            return;
        }
        const int32_t sb = crop_bgr[sidx * 3u + 0u];
        const int32_t sg = crop_bgr[sidx * 3u + 1u];
        const int32_t sr = crop_bgr[sidx * 3u + 2u];
        const int32_t bg_diff = (std::max)(std::abs(sb - core_bg_b),
            (std::max)(std::abs(sg - core_bg_g), std::abs(sr - core_bg_r)));
        if (bg_diff < 18) {
            return;
        }

        flood_queue.clear();
        flood_region.clear();
        flood_seen[sidx] = 1u;
        flood_queue.push_back(static_cast<uint32_t>(sidx));

        while (!flood_queue.empty()) {
            const uint32_t cur = flood_queue.back();
            flood_queue.pop_back();
            flood_region.push_back(cur);
            if (flood_region.size() > max_erased_px) {
                return;
            }

            const uint32_t ux = cur % crop_w;
            const uint32_t uy = cur / crop_w;
            const auto try_push = [&](uint32_t nx, uint32_t ny) {
                const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(crop_w) + nx;
                if (flood_seen[nidx] != 0u || crop_gray[nidx] >= 235u) {
                    return;
                }
                const int32_t nb = crop_bgr[nidx * 3u + 0u];
                const int32_t ng = crop_bgr[nidx * 3u + 1u];
                const int32_t nr = crop_bgr[nidx * 3u + 2u];
                const int32_t seed_diff = (std::max)(std::abs(nb - sb),
                    (std::max)(std::abs(ng - sg), std::abs(nr - sr)));
                if (seed_diff <= 48) {
                    flood_seen[nidx] = 1u;
                    flood_queue.push_back(static_cast<uint32_t>(nidx));
                }
            };

            if (ux > 0u) try_push(ux - 1u, uy);
            if (ux + 1u < crop_w) try_push(ux + 1u, uy);
            if (uy > 0u) try_push(ux, uy - 1u);
            if (uy + 1u < crop_h) try_push(ux, uy + 1u);
        }

        for (uint32_t idx : flood_region) {
            crop_gray[idx] = 255u;
            erased_mask[idx] = 1u;
            any_erased = true;
        }
    };

    for (uint32_t x = 0; x < crop_w; ++x) {
        try_clean_exterior_seed(x, 0u);
        if (crop_h > 1u) {
            try_clean_exterior_seed(x, crop_h - 1u);
        }
    }
    for (uint32_t y = 1u; y + 1u < crop_h; ++y) {
        try_clean_exterior_seed(0u, y);
        if (crop_w > 1u) {
            try_clean_exterior_seed(crop_w - 1u, y);
        }
    }

    // Clean the 2px anti-aliased transition rim adjacent to erased exterior page regions
    // (eliminates dark semicircle ghost frames around inverted colored rounded pills).
    if (any_erased) {
        for (int32_t pass = 0; pass < 2; ++pass) {
            std::vector<uint32_t> rim_pixels;
            for (uint32_t y = 0; y < crop_h; ++y) {
                for (uint32_t x = 0; x < crop_w; ++x) {
                    const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(crop_w) + x;
                    if (erased_mask[idx] != 0u || crop_gray[idx] >= 240u) {
                        continue;
                    }
                    bool touches_erased = false;
                    const uint32_t ny0 = (y > 0u) ? (y - 1u) : 0u;
                    const uint32_t ny1 = (y + 1u < crop_h) ? (y + 1u) : (crop_h - 1u);
                    const uint32_t nx0 = (x > 0u) ? (x - 1u) : 0u;
                    const uint32_t nx1 = (x + 1u < crop_w) ? (x + 1u) : (crop_w - 1u);
                    for (uint32_t ny = ny0; ny <= ny1 && !touches_erased; ++ny) {
                        for (uint32_t nx = nx0; nx <= nx1; ++nx) {
                            if (erased_mask[static_cast<size_t>(ny) * static_cast<size_t>(crop_w) + nx] != 0u) {
                                touches_erased = true;
                                break;
                            }
                        }
                    }
                    if (touches_erased) {
                        rim_pixels.push_back(static_cast<uint32_t>(idx));
                    }
                }
            }
            if (rim_pixels.empty()) {
                break;
            }
            for (uint32_t idx : rim_pixels) {
                crop_gray[idx] = 255u;
                erased_mask[idx] = 1u;
            }
        }
    }

    // Re-tighten crop bounds around remaining foreground strokes after exterior cleanup.
    // This drops empty pill end-caps / erased card corners and restores optimal text scaling inside pills.
    uint32_t fg_min_x = crop_w;
    uint32_t fg_max_x = 0u;
    uint32_t fg_min_y = crop_h;
    uint32_t fg_max_y = 0u;
    uint32_t fg_count = 0u;
    for (uint32_t y = 0; y < crop_h; ++y) {
        const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(crop_w);
        for (uint32_t x = 0; x < crop_w; ++x) {
            if (crop_gray[row_off + x] < 200u) {
                fg_min_x = (std::min)(fg_min_x, x);
                fg_max_x = (std::max)(fg_max_x, x);
                fg_min_y = (std::min)(fg_min_y, y);
                fg_max_y = (std::max)(fg_max_y, y);
                ++fg_count;
            }
        }
    }

    if (fg_count < 10u || fg_max_x < fg_min_x + 4u || fg_max_y < fg_min_y + 4u) {
        return patch;
    }

    constexpr uint32_t kTrimPad = 2u;
    const uint32_t trim_x0 = (fg_min_x > kTrimPad) ? (fg_min_x - kTrimPad) : 0u;
    const uint32_t trim_y0 = (fg_min_y > kTrimPad) ? (fg_min_y - kTrimPad) : 0u;
    const uint32_t trim_x1 = (std::min)(crop_w, fg_max_x + 1u + kTrimPad);
    const uint32_t trim_y1 = (std::min)(crop_h, fg_max_y + 1u + kTrimPad);
    const uint32_t trim_w = trim_x1 - trim_x0;
    const uint32_t trim_h = trim_y1 - trim_y0;
    if (trim_w < 6u || trim_h < 6u) {
        return patch;
    }

    // Scale uniformly to WinRT OCR's optimal glyph height (~56px for single-line labels).
    float target_scale = (trim_h <= 64u)
        ? std::clamp(56.0f / static_cast<float>(trim_h), 1.5f, 3.5f)
        : std::clamp(96.0f / static_cast<float>(trim_h), 1.0f, 2.0f);
    if (static_cast<float>(trim_w) * target_scale > 1100.0f) {
        target_scale = 1100.0f / static_cast<float>(trim_w);
    }

    const uint32_t scaled_w = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(trim_w) * static_cast<double>(target_scale))),
        1u,
        1100u);
    const uint32_t scaled_h = std::clamp(
        static_cast<uint32_t>(std::lround(static_cast<double>(trim_h) * static_cast<double>(target_scale))),
        1u,
        280u);

    const std::vector<CubicTap4> x_taps = BuildMitchellAxisTaps(trim_w, scaled_w);
    const std::vector<CubicTap4> y_taps = BuildMitchellAxisTaps(trim_h, scaled_h);

    std::vector<int16_t> hrow_ring(4u * static_cast<size_t>(scaled_w), 0);
    std::array<int32_t, 4> cached_sy{-1, -1, -1, -1};
    auto ensure_hrow = [&](uint32_t sy) -> const int16_t* {
        const size_t slot = static_cast<size_t>(sy & 3u);
        if (cached_sy[slot] == static_cast<int32_t>(sy)) {
            return hrow_ring.data() + slot * static_cast<size_t>(scaled_w);
        }
        const uint8_t* srow =
            crop_gray.data() + static_cast<size_t>(trim_y0 + sy) * static_cast<size_t>(crop_w) + trim_x0;
        int16_t* drow = hrow_ring.data() + slot * static_cast<size_t>(scaled_w);
        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const CubicTap4& xt = x_taps[dx];
            const int32_t acc =
                static_cast<int32_t>(srow[xt.idx[0]]) * xt.w[0] +
                static_cast<int32_t>(srow[xt.idx[1]]) * xt.w[1] +
                static_cast<int32_t>(srow[xt.idx[2]]) * xt.w[2] +
                static_cast<int32_t>(srow[xt.idx[3]]) * xt.w[3];
            drow[dx] = static_cast<int16_t>((acc + 512) >> 10);
        }
        cached_sy[slot] = static_cast<int32_t>(sy);
        return drow;
    };

    std::vector<uint8_t> scaled_gray(static_cast<size_t>(scaled_w) * static_cast<size_t>(scaled_h), 255u);
    for (uint32_t dy = 0; dy < scaled_h; ++dy) {
        const CubicTap4& yt = y_taps[dy];
        const int16_t* r0 = ensure_hrow(yt.idx[0]);
        const int16_t* r1 = ensure_hrow(yt.idx[1]);
        const int16_t* r2 = ensure_hrow(yt.idx[2]);
        const int16_t* r3 = ensure_hrow(yt.idx[3]);
        uint8_t* out_row = scaled_gray.data() + static_cast<size_t>(dy) * static_cast<size_t>(scaled_w);
        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const int32_t v =
                r0[dx] * yt.w[0] + r1[dx] * yt.w[1] + r2[dx] * yt.w[2] + r3[dx] * yt.w[3];
            out_row[dx] = static_cast<uint8_t>(std::clamp((v + (1 << 17)) >> 18, 0, 255));
        }
    }

    patch.crop_x0 = crop_x0 + trim_x0;
    patch.crop_y0 = crop_y0 + trim_y0;
    patch.crop_w = trim_w;
    patch.crop_h = trim_h;
    patch.scaled_w = scaled_w;
    patch.scaled_h = scaled_h;
    patch.core_bounds_local_px = RectF{
        sel_bounds_f.left + static_cast<float>(roi.x0),
        sel_bounds_f.top + static_cast<float>(roi.y0),
        sel_bounds_f.left + static_cast<float>(roi.x1),
        sel_bounds_f.top + static_cast<float>(roi.y1),
    };
    patch.bgra_pixels.resize(static_cast<size_t>(scaled_w) * static_cast<size_t>(scaled_h) * 4u);

    const size_t stride_g = static_cast<size_t>(scaled_w);
    for (uint32_t dy = 0; dy < scaled_h; ++dy) {
        const uint8_t* row_cur = scaled_gray.data() + static_cast<size_t>(dy) * stride_g;
        const uint8_t* row_up = (dy > 0u) ? (row_cur - stride_g) : row_cur;
        const uint8_t* row_dn = (dy + 1u < scaled_h) ? (row_cur + stride_g) : row_cur;
        uint8_t* out_px = patch.bgra_pixels.data() + static_cast<size_t>(dy) * stride_g * 4u;

        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const int32_t center = row_cur[dx];
            const int32_t up = row_up[dx];
            const int32_t down = row_dn[dx];
            const int32_t left = (dx > 0u) ? row_cur[dx - 1u] : center;
            const int32_t right = (dx + 1u < scaled_w) ? row_cur[dx + 1u] : center;

            // Gentle sharpening (1/8) preserves thin anti-aliased CJK strokes without splitting glyphs.
            int32_t val = std::clamp(center + ((4 * center - up - down - left - right) >> 3), 0, 255);
            if (val >= 250) {
                val = 255;
            }
            const uint8_t g8 = static_cast<uint8_t>(val);
            out_px[0] = g8;
            out_px[1] = g8;
            out_px[2] = g8;
            out_px[3] = 255u;
            out_px += 4u;
        }
    }

    return patch;
}

[[nodiscard]] AtlasRoiPatch BuildColorAtlasPatchFromTrimmed(
    const CpuDesktopSnapshot& cropped,
    const AtlasRoiPatch& trimmed_ref) {
    AtlasRoiPatch patch{};
    patch.roi_index = trimmed_ref.roi_index;
    patch.is_light_bg = trimmed_ref.is_light_bg;
    if (!cropped.IsValid() || !trimmed_ref.is_light_bg ||
        trimmed_ref.crop_w == 0u || trimmed_ref.crop_h == 0u ||
        trimmed_ref.crop_x0 + trimmed_ref.crop_w > cropped.width ||
        trimmed_ref.crop_y0 + trimmed_ref.crop_h > cropped.height) {
        return patch;
    }

    const uint32_t crop_x0 = trimmed_ref.crop_x0;
    const uint32_t crop_y0 = trimmed_ref.crop_y0;
    const uint32_t crop_w = trimmed_ref.crop_w;
    const uint32_t crop_h = trimmed_ref.crop_h;
    const uint32_t scaled_w = trimmed_ref.scaled_w;
    const uint32_t scaled_h = trimmed_ref.scaled_h;
    if (scaled_w == 0u || scaled_h == 0u) {
        return patch;
    }

    const std::vector<CubicTap4> x_taps = BuildMitchellAxisTaps(crop_w, scaled_w);
    const std::vector<CubicTap4> y_taps = BuildMitchellAxisTaps(crop_h, scaled_h);

    const size_t hrow_elems = static_cast<size_t>(scaled_w) * 3u;
    std::vector<int16_t> hrow_ring(4u * hrow_elems, 0);
    std::array<int32_t, 4> cached_sy{-1, -1, -1, -1};
    std::vector<int32_t> unpremul_row(static_cast<size_t>(crop_w) * 3u, 0);

    auto ensure_hrow = [&](uint32_t sy) -> const int16_t* {
        const size_t slot = static_cast<size_t>(sy & 3u);
        if (cached_sy[slot] == static_cast<int32_t>(sy)) {
            return hrow_ring.data() + slot * hrow_elems;
        }
        const uint8_t* srow =
            cropped.pixels_pbgra.data() + static_cast<size_t>(crop_y0 + sy) * static_cast<size_t>(cropped.stride);
        for (uint32_t sx = 0; sx < crop_w; ++sx) {
            const size_t off3 = static_cast<size_t>(sx) * 3u;
            LoadOpaqueBgrPixel(
                srow + static_cast<size_t>(crop_x0 + sx) * 4u,
                unpremul_row[off3 + 0u],
                unpremul_row[off3 + 1u],
                unpremul_row[off3 + 2u]);
        }
        int16_t* drow = hrow_ring.data() + slot * hrow_elems;
        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const CubicTap4& xt = x_taps[dx];
            const int32_t* p0 = unpremul_row.data() + static_cast<size_t>(xt.idx[0]) * 3u;
            const int32_t* p1 = unpremul_row.data() + static_cast<size_t>(xt.idx[1]) * 3u;
            const int32_t* p2 = unpremul_row.data() + static_cast<size_t>(xt.idx[2]) * 3u;
            const int32_t* p3 = unpremul_row.data() + static_cast<size_t>(xt.idx[3]) * 3u;
            const size_t doff = static_cast<size_t>(dx) * 3u;
            drow[doff + 0u] = static_cast<int16_t>((p0[0] * xt.w[0] + p1[0] * xt.w[1] + p2[0] * xt.w[2] + p3[0] * xt.w[3] + 512) >> 10);
            drow[doff + 1u] = static_cast<int16_t>((p0[1] * xt.w[0] + p1[1] * xt.w[1] + p2[1] * xt.w[2] + p3[1] * xt.w[3] + 512) >> 10);
            drow[doff + 2u] = static_cast<int16_t>((p0[2] * xt.w[0] + p1[2] * xt.w[1] + p2[2] * xt.w[2] + p3[2] * xt.w[3] + 512) >> 10);
        }
        cached_sy[slot] = static_cast<int32_t>(sy);
        return drow;
    };

    patch.crop_x0 = crop_x0;
    patch.crop_y0 = crop_y0;
    patch.crop_w = crop_w;
    patch.crop_h = crop_h;
    patch.scaled_w = scaled_w;
    patch.scaled_h = scaled_h;
    patch.core_bounds_local_px = trimmed_ref.core_bounds_local_px;
    patch.bgra_pixels.resize(static_cast<size_t>(scaled_w) * static_cast<size_t>(scaled_h) * 4u);

    for (uint32_t dy = 0; dy < scaled_h; ++dy) {
        const CubicTap4& yt = y_taps[dy];
        const int16_t* r0 = ensure_hrow(yt.idx[0]);
        const int16_t* r1 = ensure_hrow(yt.idx[1]);
        const int16_t* r2 = ensure_hrow(yt.idx[2]);
        const int16_t* r3 = ensure_hrow(yt.idx[3]);
        uint8_t* out_px = patch.bgra_pixels.data() + static_cast<size_t>(dy) * static_cast<size_t>(scaled_w) * 4u;
        for (uint32_t dx = 0; dx < scaled_w; ++dx) {
            const size_t off3 = static_cast<size_t>(dx) * 3u;
            const int32_t vb = r0[off3 + 0u] * yt.w[0] + r1[off3 + 0u] * yt.w[1] + r2[off3 + 0u] * yt.w[2] + r3[off3 + 0u] * yt.w[3];
            const int32_t vg = r0[off3 + 1u] * yt.w[0] + r1[off3 + 1u] * yt.w[1] + r2[off3 + 1u] * yt.w[2] + r3[off3 + 1u] * yt.w[3];
            const int32_t vr = r0[off3 + 2u] * yt.w[0] + r1[off3 + 2u] * yt.w[1] + r2[off3 + 2u] * yt.w[2] + r3[off3 + 2u] * yt.w[3];
            out_px[0] = static_cast<uint8_t>(std::clamp((vb + (1 << 17)) >> 18, 0, 255));
            out_px[1] = static_cast<uint8_t>(std::clamp((vg + (1 << 17)) >> 18, 0, 255));
            out_px[2] = static_cast<uint8_t>(std::clamp((vr + (1 << 17)) >> 18, 0, 255));
            out_px[3] = 255u;
            out_px += 4u;
        }
    }

    return patch;
}

[[nodiscard]] std::vector<RawWordCandidate> RunContactSheetAtlasPass(
    const OcrEngine& engine,
    const std::vector<AtlasRoiPatch>& patches,
    const RectF& sel_bounds_f,
    uint32_t max_dim,
    const std::atomic<bool>& alive_flag,
    std::vector<uint8_t>& out_roi_hit_flags) {
    std::vector<RawWordCandidate> rescued;
    if (patches.empty() || !alive_flag.load(std::memory_order_acquire)) {
        return rescued;
    }

    constexpr uint32_t kAtlasPad = 48u;
    constexpr uint32_t kSlotGapX = 36u;
    constexpr uint32_t kRowGapY = 56u;
    constexpr uint32_t kMinRowContentW = 300u;

    const uint32_t max_row_w = (max_dim > 2u * kAtlasPad + 320u)
        ? (std::min)(1400u, max_dim - 2u * kAtlasPad)
        : 0u;
    if (max_row_w < 320u) {
        return rescued;
    }

    std::vector<size_t> order;
    order.reserve(patches.size());
    for (size_t i = 0; i < patches.size(); ++i) {
        if (patches[i].scaled_w > 0u && patches[i].scaled_h > 0u &&
            patches[i].scaled_w <= max_row_w &&
            !patches[i].bgra_pixels.empty()) {
            order.push_back(i);
        }
    }
    if (order.empty()) {
        return rescued;
    }

    // Group patches of similar vertical height into the same horizontal strip so WinRT OCR
    // treats each row as one clean uniform-size line of text.
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) noexcept {
        if (patches[a].scaled_h != patches[b].scaled_h) {
            return patches[a].scaled_h < patches[b].scaled_h;
        }
        return patches[a].roi_index < patches[b].roi_index;
    });

    struct AtlasSlot {
        size_t patch_idx{0};
        uint32_t x{0};
        uint32_t y{0};
        uint32_t w{0};
        uint32_t h{0};
        uint32_t mirror_copy{0}; // 0 = primary, 1..2 = short-row anti-rejection mirror
    };

    struct AtlasRow {
        std::vector<AtlasSlot> slots;
        uint32_t used_w{0};
        uint32_t min_h{0};
        uint32_t max_h{0};
        uint32_t y_origin{0};
    };

    std::vector<AtlasRow> rows;
    for (size_t pidx : order) {
        const AtlasRoiPatch& p = patches[pidx];
        bool placed = false;
        if (!rows.empty()) {
            AtlasRow& cur = rows.back();
            const uint32_t next_w = cur.used_w + kSlotGapX + p.scaled_w;
            if (next_w <= max_row_w && p.scaled_h <= (cur.min_h * 3u) / 2u + 14u) {
                cur.slots.push_back(AtlasSlot{pidx, cur.used_w + kSlotGapX, 0u, p.scaled_w, p.scaled_h, 0u});
                cur.used_w = next_w;
                cur.min_h = (std::min)(cur.min_h, p.scaled_h);
                cur.max_h = (std::max)(cur.max_h, p.scaled_h);
                placed = true;
            }
        }
        if (!placed) {
            AtlasRow fresh{};
            fresh.slots.push_back(AtlasSlot{pidx, 0u, 0u, p.scaled_w, p.scaled_h, 0u});
            fresh.used_w = p.scaled_w;
            fresh.min_h = p.scaled_h;
            fresh.max_h = p.scaled_h;
            rows.push_back(std::move(fresh));
        }
    }

    // Mirror-repeat short rows (e.g. a screenshot with only 1~2 isolated 2-char modules)
    // so the strip satisfies WinRT OCR's minimum line-length heuristic.
    for (AtlasRow& row : rows) {
        const size_t primary_count = row.slots.size();
        for (uint32_t copy = 1u; copy <= 2u && row.used_w < kMinRowContentW; ++copy) {
            for (size_t i = 0; i < primary_count; ++i) {
                const AtlasSlot orig = row.slots[i];
                const uint32_t next_w = row.used_w + kSlotGapX + orig.w;
                if (next_w > max_row_w) {
                    break;
                }
                row.slots.push_back(AtlasSlot{
                    orig.patch_idx,
                    row.used_w + kSlotGapX,
                    0u,
                    orig.w,
                    orig.h,
                    copy,
                });
                row.used_w = next_w;
            }
        }
    }

    uint32_t atlas_w = 0;
    uint32_t cur_y = kAtlasPad;
    std::vector<AtlasSlot> all_slots;
    for (AtlasRow& row : rows) {
        if (cur_y + row.max_h + kAtlasPad > max_dim) {
            break;
        }
        row.y_origin = cur_y;
        atlas_w = (std::max)(atlas_w, row.used_w + 2u * kAtlasPad);
        for (AtlasSlot& slot : row.slots) {
            slot.x += kAtlasPad;
            slot.y = cur_y + (row.max_h - slot.h) / 2u;
            all_slots.push_back(slot);
        }
        cur_y += row.max_h + kRowGapY;
    }

    if (all_slots.empty() || atlas_w == 0u || cur_y <= kAtlasPad + kRowGapY) {
        return rescued;
    }
    const uint32_t atlas_h = (cur_y - kRowGapY) + kAtlasPad;
    if (atlas_w > max_dim || atlas_h > max_dim) {
        return rescued;
    }

    SoftwareBitmap atlas_bitmap = CreateAndFillBgraSoftwareBitmap(
        atlas_w,
        atlas_h,
        [&](uint8_t* dst_origin, size_t dst_stride) {
            for (uint32_t y = 0; y < atlas_h; ++y) {
                FillBgraPixels(dst_origin + static_cast<size_t>(y) * dst_stride, atlas_w, 255u, 255u, 255u);
            }
            for (const AtlasSlot& slot : all_slots) {
                const AtlasRoiPatch& p = patches[slot.patch_idx];
                const size_t src_row_bytes = static_cast<size_t>(slot.w) * 4u;
                for (uint32_t y = 0; y < slot.h; ++y) {
                    const uint8_t* srow = p.bgra_pixels.data() + static_cast<size_t>(y) * src_row_bytes;
                    uint8_t* drow =
                        dst_origin +
                        static_cast<size_t>(slot.y + y) * dst_stride +
                        static_cast<size_t>(slot.x) * 4u;
                    std::memcpy(drow, srow, src_row_bytes);
                }
            }
        });
    if (!atlas_bitmap) {
        return rescued;
    }
    if (!alive_flag.load(std::memory_order_acquire)) {
        atlas_bitmap.Close();
        atlas_bitmap = nullptr;
        return rescued;
    }

    const OcrResult atlas_result = engine.RecognizeAsync(atlas_bitmap).get();
    atlas_bitmap.Close();
    atlas_bitmap = nullptr;
    if (!atlas_result || !alive_flag.load(std::memory_order_acquire)) {
        return rescued;
    }

    const RectF atlas_bounds{0.0f, 0.0f, static_cast<float>(atlas_w), static_cast<float>(atlas_h)};
    const std::vector<RawWordCandidate> atlas_words = ExtractWordCandidatesFromOcrResult(
        atlas_result,
        atlas_bounds,
        atlas_w,
        atlas_h,
        0.0f,
        1.0f,
        1.0f);

    // Bucket recognized words by slot (distinguishing primary copy 0 vs mirror copies 1..2).
    std::vector<std::vector<RawWordCandidate>> slot_words(all_slots.size());
    for (const RawWordCandidate& w : atlas_words) {
        const PointF center = w.rect_local.Center();
        size_t best_slot = all_slots.size();
        float best_overlap_area = 0.0f;

        for (size_t si = 0; si < all_slots.size(); ++si) {
            const AtlasSlot& s = all_slots[si];
            const float sl = static_cast<float>(s.x);
            const float st = static_cast<float>(s.y);
            const float sr = static_cast<float>(s.x + s.w);
            const float sb = static_cast<float>(s.y + s.h);

            if (center.x < sl - 10.0f || center.x > sr + 10.0f ||
                center.y < st - 12.0f || center.y > sb + 12.0f) {
                continue;
            }
            const float ov_w = (std::max)(0.0f, (std::min)(w.rect_local.right, sr) - (std::max)(w.rect_local.left, sl));
            const float ov_h = (std::max)(0.0f, (std::min)(w.rect_local.bottom, sb) - (std::max)(w.rect_local.top, st));
            const float area = ov_w * ov_h;
            if (area > best_overlap_area) {
                best_overlap_area = area;
                best_slot = si;
            }
        }

        if (best_slot >= all_slots.size() || best_overlap_area <= 0.0f) {
            continue;
        }

        const AtlasSlot& s = all_slots[best_slot];
        const AtlasRoiPatch& p = patches[s.patch_idx];
        const float sl = static_cast<float>(s.x);
        const float st = static_cast<float>(s.y);
        const float sr = static_cast<float>(s.x + s.w);
        const float sb = static_cast<float>(s.y + s.h);

        const float clipped_l = std::clamp(w.rect_local.left, sl, sr - 0.5f);
        const float clipped_t = std::clamp(w.rect_local.top, st, sb - 0.5f);
        const float clipped_r = std::clamp(w.rect_local.right, clipped_l + 0.5f, sr);
        const float clipped_b = std::clamp(w.rect_local.bottom, clipped_t + 0.5f, sb);

        const float inv_sx = static_cast<float>(p.crop_w) / static_cast<float>(p.scaled_w);
        const float inv_sy = static_cast<float>(p.crop_h) / static_cast<float>(p.scaled_h);
        const float region_l = sel_bounds_f.left + static_cast<float>(p.crop_x0);
        const float region_t = sel_bounds_f.top + static_cast<float>(p.crop_y0);
        const float region_r = region_l + static_cast<float>(p.crop_w);
        const float region_b = region_t + static_cast<float>(p.crop_h);

        const float mapped_l = std::clamp(region_l + (clipped_l - sl) * inv_sx, region_l, region_r - 1.0f);
        const float mapped_t = std::clamp(region_t + (clipped_t - st) * inv_sy, region_t, region_b - 1.0f);
        const float mapped_r = std::clamp(region_l + (clipped_r - sl) * inv_sx, mapped_l + 1.0f, region_r);
        const float mapped_b = std::clamp(region_t + (clipped_b - st) * inv_sy, mapped_t + 1.0f, region_b);

        RawWordCandidate mapped{
            w.text,
            w.slices,
            RectF{mapped_l, mapped_t, mapped_r, mapped_b},
        };
        if (IsSinglePunctuationHallucination(mapped.slices)) {
            continue;
        }
        constexpr float kCoreExpandPx = 4.0f;
        const bool intersects_core =
            mapped.rect_local.right >= p.core_bounds_local_px.left - kCoreExpandPx &&
            mapped.rect_local.left <= p.core_bounds_local_px.right + kCoreExpandPx &&
            mapped.rect_local.bottom >= p.core_bounds_local_px.top - kCoreExpandPx &&
            mapped.rect_local.top <= p.core_bounds_local_px.bottom + kCoreExpandPx;
        if (!intersects_core) {
            continue;
        }

        slot_words[best_slot].push_back(std::move(mapped));
    }

    // For each patch, prefer its primary slot; fall back to the richest mirror slot if primary was empty.
    std::vector<size_t> chosen_slot_for_patch(patches.size(), all_slots.size());
    std::vector<size_t> chosen_chars_for_patch(patches.size(), 0u);
    std::vector<bool> chosen_is_primary(patches.size(), false);

    for (size_t si = 0; si < all_slots.size(); ++si) {
        if (slot_words[si].empty()) {
            continue;
        }
        const AtlasSlot& s = all_slots[si];
        size_t total_chars = 0;
        for (const RawWordCandidate& cand : slot_words[si]) {
            total_chars += cand.slices.size();
        }
        const bool is_primary = (s.mirror_copy == 0u);
        if (chosen_slot_for_patch[s.patch_idx] >= all_slots.size() ||
            (is_primary && !chosen_is_primary[s.patch_idx]) ||
            (is_primary == chosen_is_primary[s.patch_idx] && total_chars > chosen_chars_for_patch[s.patch_idx])) {
            chosen_slot_for_patch[s.patch_idx] = si;
            chosen_chars_for_patch[s.patch_idx] = total_chars;
            chosen_is_primary[s.patch_idx] = is_primary;
        }
    }

    for (size_t pi = 0; pi < patches.size(); ++pi) {
        const size_t si = chosen_slot_for_patch[pi];
        if (si >= all_slots.size()) {
            continue;
        }
        const size_t roi_idx = patches[pi].roi_index;
        if (roi_idx < out_roi_hit_flags.size()) {
            out_roi_hit_flags[roi_idx] = 1u;
        }
        for (RawWordCandidate& cand : slot_words[si]) {
            rescued.push_back(std::move(cand));
        }
    }

    return rescued;
}

[[nodiscard]] std::vector<VisualLine> ClusterWordsIntoVisualLines(std::vector<RawWordCandidate> candidates) {
    std::sort(candidates.begin(), candidates.end(), [](const RawWordCandidate& a, const RawWordCandidate& b) noexcept {
        const float cy_a = a.rect_local.Center().y;
        const float cy_b = b.rect_local.Center().y;
        if (cy_a != cy_b) {
            return cy_a < cy_b;
        }
        return a.rect_local.left < b.rect_local.left;
    });

    std::vector<VisualLine> lines;
    lines.reserve(candidates.size());

    for (RawWordCandidate& cand : candidates) {
        const float word_cy = cand.rect_local.Center().y;
        const float word_h = cand.rect_local.Height();

        size_t best_idx = lines.size();
        float best_cy_diff = (std::numeric_limits<float>::max)();

        for (size_t i = 0; i < lines.size(); ++i) {
            const VisualLine& line = lines[i];
            const float cy_diff = std::abs(word_cy - line.avg_cy);
            const float min_h = (std::min)(word_h, line.avg_h);
            const float max_h = (std::max)(word_h, line.avg_h);

            bool vertically_compatible = (cy_diff <= 0.55f * min_h);
            if (!vertically_compatible && min_h < 0.72f * max_h) {
                const float v_overlap =
                    (std::min)(cand.rect_local.bottom, line.max_bottom) -
                    (std::max)(cand.rect_local.top, line.min_top);
                if (cy_diff <= 0.48f * max_h && v_overlap >= 0.50f * min_h) {
                    vertically_compatible = true;
                }
            }
            if (!vertically_compatible) {
                continue;
            }

            bool overlaps_x = false;
            for (const RawWordCandidate& existing : line.words) {
                const float h_overlap =
                    (std::min)(existing.rect_local.right, cand.rect_local.right) -
                    (std::max)(existing.rect_local.left, cand.rect_local.left);
                const float min_w = (std::min)(existing.rect_local.Width(), cand.rect_local.Width());
                if (h_overlap > 0.35f * min_w) {
                    overlaps_x = true;
                    break;
                }
            }
            if (overlaps_x) {
                continue;
            }

            if (cy_diff < best_cy_diff) {
                best_cy_diff = cy_diff;
                best_idx = i;
            }
        }

        const double weight = (std::max)(1.0, static_cast<double>(word_h));
        if (best_idx < lines.size()) {
            VisualLine& target = lines[best_idx];
            target.weighted_cy_sum += static_cast<double>(word_cy) * weight;
            target.weighted_h_sum += static_cast<double>(word_h) * weight;
            target.weight_sum += weight;
            target.avg_cy = static_cast<float>(target.weighted_cy_sum / target.weight_sum);
            target.avg_h = static_cast<float>(target.weighted_h_sum / target.weight_sum);
            target.min_top = (std::min)(target.min_top, cand.rect_local.top);
            target.max_bottom = (std::max)(target.max_bottom, cand.rect_local.bottom);
            target.words.push_back(std::move(cand));
        } else {
            VisualLine fresh{};
            fresh.weighted_cy_sum = static_cast<double>(word_cy) * weight;
            fresh.weighted_h_sum = static_cast<double>(word_h) * weight;
            fresh.weight_sum = weight;
            fresh.avg_cy = word_cy;
            fresh.avg_h = word_h;
            fresh.min_top = cand.rect_local.top;
            fresh.max_bottom = cand.rect_local.bottom;
            fresh.words.push_back(std::move(cand));
            lines.push_back(std::move(fresh));
        }
    }

    for (VisualLine& line : lines) {
        std::sort(line.words.begin(), line.words.end(), [](const RawWordCandidate& a, const RawWordCandidate& b) noexcept {
            if (a.rect_local.left != b.rect_local.left) {
                return a.rect_local.left < b.rect_local.left;
            }
            return a.rect_local.right < b.rect_local.right;
        });
    }

    std::sort(lines.begin(), lines.end(), [](const VisualLine& a, const VisualLine& b) noexcept {
        if (a.avg_cy != b.avg_cy) {
            return a.avg_cy < b.avg_cy;
        }
        return a.words.front().rect_local.left < b.words.front().rect_local.left;
    });

    return lines;
}

[[nodiscard]] OcrSessionOutput AssembleOcrSessionOutput(const std::vector<VisualLine>& visual_lines) {
    OcrSessionOutput output;
    uint32_t global_word_index = 0;

    for (const VisualLine& vline : visual_lines) {
        if (vline.words.empty()) {
            continue;
        }

        const uint32_t line_idx = static_cast<uint32_t>(output.lines.size());
        const uint32_t line_first_glyph = static_cast<uint32_t>(output.glyphs.size());
        const size_t text_size_before_line = output.full_text.size();

        bool has_word_on_line = false;
        uint32_t prev_word_last_cp = 0;
        RectF prev_word_rect{};
        RectF line_union{};
        RectF current_backdrop_run{};
        bool has_backdrop_run = false;

        for (const RawWordCandidate& word : vline.words) {
            if (word.text.empty() || word.slices.empty()) {
                continue;
            }

            const RectF& word_rect = word.rect_local;
            if (!has_word_on_line) {
                if (!output.full_text.empty()) {
                    output.full_text.append(L"\r\n");
                }
                line_union = word_rect;
                current_backdrop_run = word_rect;
                has_backdrop_run = true;
            } else {
                const float gap = word_rect.left - prev_word_rect.right;
                const float pair_h = 0.5f * (prev_word_rect.Height() + word_rect.Height());
                const float ref_h = (std::max)(pair_h, vline.avg_h * 0.80f);
                const uint32_t next_first_cp = word.slices.front().codepoint;
                const bool non_cjk_pair =
                    !IsCjkForOcrSpacing(prev_word_last_cp) && !IsCjkForOcrSpacing(next_first_cp);
                const float cjk_col_gap_factor =
                    (IsFullwidthCjkPunct(prev_word_last_cp) || IsFullwidthCjkPunct(next_first_cp)) ? 1.40f : 0.90f;

                if ((non_cjk_pair && gap > ref_h * 0.16f) || (gap > ref_h * cjk_col_gap_factor)) {
                    output.full_text.push_back(L' ');
                }

                line_union.left = (std::min)(line_union.left, word_rect.left);
                line_union.top = (std::min)(line_union.top, word_rect.top);
                line_union.right = (std::max)(line_union.right, word_rect.right);
                line_union.bottom = (std::max)(line_union.bottom, word_rect.bottom);

                const float max_merge_gap = (std::max)(current_backdrop_run.Height(), word_rect.Height()) * 1.25f;
                if (word_rect.left >= current_backdrop_run.left &&
                    (word_rect.left - current_backdrop_run.right) <= max_merge_gap) {
                    current_backdrop_run.left = (std::min)(current_backdrop_run.left, word_rect.left);
                    current_backdrop_run.top = (std::min)(current_backdrop_run.top, word_rect.top);
                    current_backdrop_run.right = (std::max)(current_backdrop_run.right, word_rect.right);
                    current_backdrop_run.bottom = (std::max)(current_backdrop_run.bottom, word_rect.bottom);
                } else {
                    output.backdrop_runs_local_px.push_back(current_backdrop_run);
                    current_backdrop_run = word_rect;
                }
            }

            const uint32_t word_base_offset = static_cast<uint32_t>(output.full_text.size());
            output.full_text.append(word.text);

            const size_t slice_count = word.slices.size();
            const float inv_slice_count = 1.0f / static_cast<float>(slice_count);
            const float word_width = word_rect.Width();
            const uint32_t cur_word_id = global_word_index++;

            for (size_t k = 0; k < slice_count; ++k) {
                const float gx0 = word_rect.left + word_width * (static_cast<float>(k) * inv_slice_count);
                const float gx1 = (k + 1 == slice_count)
                    ? word_rect.right
                    : (word_rect.left + word_width * (static_cast<float>(k + 1) * inv_slice_count));
                output.glyphs.push_back(RecognizedGlyph{
                    RectF{gx0, word_rect.top, (std::max)(gx0 + 0.5f, gx1), word_rect.bottom},
                    word_base_offset + word.slices[k].offset,
                    word.slices[k].length,
                    line_idx,
                    cur_word_id,
                });
            }

            prev_word_last_cp = word.slices.back().codepoint;
            prev_word_rect = word_rect;
            has_word_on_line = true;
        }

        const uint32_t line_glyph_count = static_cast<uint32_t>(output.glyphs.size()) - line_first_glyph;
        if (has_word_on_line && line_glyph_count > 0) {
            if (has_backdrop_run) {
                output.backdrop_runs_local_px.push_back(current_backdrop_run);
            }
            output.lines.push_back(RecognizedLine{
                line_union,
                line_first_glyph,
                line_glyph_count,
            });
        } else {
            output.full_text.resize(text_size_before_line);
        }
    }

    return output;
}

[[nodiscard]] OcrSessionOutput AssemblePpOcrSessionOutput(const std::vector<PpOcrTextBox>& boxes) {
    OcrSessionOutput output;
    if (boxes.empty()) {
        return output;
    }

    // Group horizontally aligned boxes onto the same visual line.
    struct BoxRow {
        std::vector<const PpOcrTextBox*> items;
        float sum_cy{0.0f};
        float sum_h{0.0f};
        [[nodiscard]] float AvgCy() const noexcept { return sum_cy / static_cast<float>(items.size()); }
        [[nodiscard]] float AvgH() const noexcept { return sum_h / static_cast<float>(items.size()); }
    };

    std::vector<BoxRow> rows;
    for (const PpOcrTextBox& box : boxes) {
        if (box.text.empty() || box.glyphs.empty()) {
            continue;
        }
        const float cy = 0.5f * (box.box_local_px.top + box.box_local_px.bottom);
        const float h = (std::max)(1.0f, box.box_local_px.Height());
        BoxRow* best_row = nullptr;
        float best_dy = 1e9f;
        for (BoxRow& row : rows) {
            const float ref_h = (std::min)(h, row.AvgH());
            const float dy = std::abs(cy - row.AvgCy());
            if (dy <= ref_h * 0.55f && dy < best_dy) {
                best_dy = dy;
                best_row = &row;
            }
        }
        if (best_row) {
            best_row->items.push_back(&box);
            best_row->sum_cy += cy;
            best_row->sum_h += h;
        } else {
            BoxRow nr{};
            nr.items.push_back(&box);
            nr.sum_cy = cy;
            nr.sum_h = h;
            rows.push_back(std::move(nr));
        }
    }

    std::sort(rows.begin(), rows.end(), [](const BoxRow& a, const BoxRow& b) noexcept {
        return a.AvgCy() < b.AvgCy();
    });

    uint32_t global_word_index = 0;
    for (BoxRow& row : rows) {
        std::sort(row.items.begin(), row.items.end(), [](const PpOcrTextBox* a, const PpOcrTextBox* b) noexcept {
            return a->box_local_px.left < b->box_local_px.left;
        });

        const uint32_t line_idx = static_cast<uint32_t>(output.lines.size());
        const uint32_t line_first_glyph = static_cast<uint32_t>(output.glyphs.size());
        const size_t text_size_before = output.full_text.size();

        bool has_item = false;
        RectF line_union{};
        RectF prev_rect{};

        for (const PpOcrTextBox* box : row.items) {
            const RectF& r = box->box_local_px;
            if (!has_item) {
                if (!output.full_text.empty()) {
                    output.full_text.append(L"\r\n");
                }
                line_union = r;
            } else {
                const float gap = r.left - prev_rect.right;
                const float ref_h = (std::max)(1.0f, 0.5f * (prev_rect.Height() + r.Height()));
                if (gap > ref_h * 0.25f) {
                    output.full_text.push_back(L' ');
                }
                line_union.left = (std::min)(line_union.left, r.left);
                line_union.top = (std::min)(line_union.top, r.top);
                line_union.right = (std::max)(line_union.right, r.right);
                line_union.bottom = (std::max)(line_union.bottom, r.bottom);
            }

            output.backdrop_runs_local_px.push_back(r);

            bool in_ascii_word = false;
            uint32_t cur_word_id = global_word_index;
            for (const PpOcrGlyphSpan& g : box->glyphs) {
                if (g.text.empty()) {
                    continue;
                }
                const wchar_t first_ch = g.text[0];
                const bool is_space = (first_ch == L' ' || first_ch == L'\t');
                const bool is_ascii_alnum =
                    (first_ch >= L'0' && first_ch <= L'9') ||
                    (first_ch >= L'A' && first_ch <= L'Z') ||
                    (first_ch >= L'a' && first_ch <= L'z') ||
                    first_ch == L'_';
                if (is_space) {
                    if (in_ascii_word) {
                        ++global_word_index;
                        in_ascii_word = false;
                    }
                    cur_word_id = global_word_index++;
                } else if (is_ascii_alnum) {
                    if (!in_ascii_word) {
                        cur_word_id = global_word_index++;
                        in_ascii_word = true;
                    }
                } else {
                    in_ascii_word = false;
                    cur_word_id = global_word_index++;
                }

                const uint32_t offset = static_cast<uint32_t>(output.full_text.size());
                output.full_text.append(g.text);
                output.glyphs.push_back(RecognizedGlyph{
                    g.box_local_px,
                    offset,
                    static_cast<uint32_t>(g.text.size()),
                    line_idx,
                    cur_word_id,
                });
            }
            if (in_ascii_word) {
                ++global_word_index;
            }

            prev_rect = r;
            has_item = true;
        }

        const uint32_t glyph_count = static_cast<uint32_t>(output.glyphs.size()) - line_first_glyph;
        if (has_item && glyph_count > 0) {
            output.lines.push_back(RecognizedLine{
                line_union,
                line_first_glyph,
                glyph_count,
            });
        } else {
            output.full_text.resize(text_size_before);
        }
    }

    return output;
}

[[nodiscard]] OcrSessionOutput RunSystemOcrOnSnapshot(
    const CpuDesktopSnapshot& cropped,
    const RectI& selection_local_px,
    const std::atomic<bool>& alive_flag) {
    OcrSessionOutput output;
    if (!cropped.IsValid() || !alive_flag.load(std::memory_order_acquire)) {
        return output;
    }

    try {
        const uint32_t max_dim = OcrEngine::MaxImageDimension();
        if (max_dim == 0) {
            return output;
        }

        OcrEngine engine = CreateBestAvailableOcrEngine();
        if (!engine || !alive_flag.load(std::memory_order_acquire)) {
            return output;
        }

        const RectF sel_bounds_f = ToRectF(selection_local_px);
        const SnapshotView full_view = MakeSnapshotView(cropped, 0u, 0u, cropped.width, cropped.height);
        const uint32_t max_inner = (max_dim > 2u * kOcrPadPx + 8u) ? (max_dim - 2u * kOcrPadPx) : max_dim;
        const bool needs_anti_downscale_tiles = (cropped.width > max_inner || cropped.height > max_inner);

        // Stage 1: Full-image color + contrast/polarity-enhanced gray pass.
        // Preserves continuous multi-word line structure with TextAngle coordinate un-rotation.
        RegionOcrOptions full_opts{};
        full_opts.use_roi_scale = false;
        full_opts.run_gray_pass = !needs_anti_downscale_tiles;
        full_opts.gray_only_if_insufficient = false;
        full_opts.allow_polarity_invert = true;

        std::vector<RawWordCandidate> candidates = RunOcrOnView(
            engine,
            full_view,
            sel_bounds_f,
            max_dim,
            full_opts,
            alive_flag);
        if (!alive_flag.load(std::memory_order_acquire)) {
            return output;
        }

        // Only tile when the capture genuinely exceeds OcrEngine::MaxImageDimension() and would be downscaled.
        if (needs_anti_downscale_tiles) {
            const uint32_t cols = (cropped.width > max_inner) ? 2u : 1u;
            const uint32_t rows = (cropped.height > max_inner) ? 2u : 1u;
            const uint32_t overlap_x = (cols > 1u) ? (std::min)(96u, cropped.width / 6u) : 0u;
            const uint32_t overlap_y = (rows > 1u) ? (std::min)(96u, cropped.height / 6u) : 0u;

            for (uint32_t r = 0; r < rows && alive_flag.load(std::memory_order_acquire); ++r) {
                const uint32_t base_y0 = (r * cropped.height) / rows;
                const uint32_t base_y1 = ((r + 1u) * cropped.height) / rows;
                const uint32_t tile_y0 = (r > 0u && base_y0 > overlap_y) ? (base_y0 - overlap_y) : 0u;
                const uint32_t tile_y1 = (r + 1u < rows)
                    ? (std::min)(cropped.height, base_y1 + overlap_y)
                    : cropped.height;

                for (uint32_t c = 0; c < cols && alive_flag.load(std::memory_order_acquire); ++c) {
                    const uint32_t base_x0 = (c * cropped.width) / cols;
                    const uint32_t base_x1 = ((c + 1u) * cropped.width) / cols;
                    const uint32_t tile_x0 = (c > 0u && base_x0 > overlap_x) ? (base_x0 - overlap_x) : 0u;
                    const uint32_t tile_x1 = (c + 1u < cols)
                        ? (std::min)(cropped.width, base_x1 + overlap_x)
                        : cropped.width;

                    const SnapshotView tile_view = MakeSnapshotView(
                        cropped,
                        tile_x0,
                        tile_y0,
                        tile_x1 - tile_x0,
                        tile_y1 - tile_y0);

                    RegionOcrOptions tile_opts{};
                    tile_opts.use_roi_scale = false;
                    tile_opts.run_gray_pass = false;
                    tile_opts.reject_internal_tile_edges = true;
                    tile_opts.reject_left_edge = (tile_x0 > 0u);
                    tile_opts.reject_top_edge = (tile_y0 > 0u);
                    tile_opts.reject_right_edge = (tile_x1 < cropped.width);
                    tile_opts.reject_bottom_edge = (tile_y1 < cropped.height);

                    std::vector<RawWordCandidate> tile_candidates = RunOcrOnView(
                        engine,
                        tile_view,
                        sel_bounds_f,
                        max_dim,
                        tile_opts,
                        alive_flag);
                    if (!alive_flag.load(std::memory_order_acquire)) {
                        return output;
                    }
                    MergeComplementaryPassCandidates(candidates, std::move(tile_candidates));
                }
            }
        }

        // Stage 2: Uncovered scattered-module Contact-Sheet Atlas rescue.
        // Packs isolated 1~5 char labels/buttons/badges into uniform horizontal strips so WinRT OCR
        // does not reject short isolated blocks, using only 1~2 RecognizeAsync calls total.
        if (alive_flag.load(std::memory_order_acquire)) {
            const std::vector<UncoveredRoiBox> uncovered_rois =
                DetectUncoveredTextRois(cropped, sel_bounds_f, candidates);

            if (!uncovered_rois.empty() && alive_flag.load(std::memory_order_acquire)) {
                std::vector<uint8_t> roi_hit_flags(uncovered_rois.size(), 0u);

                // Atlas Pass 1: Locally polarity-normalized dark-on-white grayscale strips.
                constexpr size_t kMaxAtlasPatches = 40u;
                std::vector<AtlasRoiPatch> norm_patches;
                norm_patches.reserve((std::min)(uncovered_rois.size(), kMaxAtlasPatches));
                for (size_t i = 0; i < uncovered_rois.size() && norm_patches.size() < kMaxAtlasPatches; ++i) {
                    AtlasRoiPatch patch = BuildNormalizedGrayAtlasPatch(cropped, sel_bounds_f, uncovered_rois[i], i);
                    if (!patch.bgra_pixels.empty()) {
                        norm_patches.push_back(std::move(patch));
                    }
                }

                if (!norm_patches.empty() && alive_flag.load(std::memory_order_acquire)) {
                    std::vector<RawWordCandidate> atlas_norm_candidates = RunContactSheetAtlasPass(
                        engine,
                        norm_patches,
                        sel_bounds_f,
                        max_dim,
                        alive_flag,
                        roi_hit_flags);
                    for (AtlasRoiPatch& p : norm_patches) {
                        p.bgra_pixels.clear();
                        p.bgra_pixels.shrink_to_fit();
                    }

                    if (!alive_flag.load(std::memory_order_acquire)) {
                        return output;
                    }
                    if (!atlas_norm_candidates.empty()) {
                        MergeComplementaryPassCandidates(candidates, std::move(atlas_norm_candidates));
                    }
                }

                // Atlas Pass 2: Color strips only for light-bg trimmed ROIs that Atlas Pass 1 still missed.
                if (alive_flag.load(std::memory_order_acquire)) {
                    std::vector<AtlasRoiPatch> color_patches;
                    for (const AtlasRoiPatch& ref : norm_patches) {
                        if (!ref.is_light_bg ||
                            (ref.roi_index < roi_hit_flags.size() && roi_hit_flags[ref.roi_index] != 0u)) {
                            continue;
                        }
                        AtlasRoiPatch patch = BuildColorAtlasPatchFromTrimmed(cropped, ref);
                        if (!patch.bgra_pixels.empty()) {
                            color_patches.push_back(std::move(patch));
                        }
                    }
                    norm_patches.clear();
                    norm_patches.shrink_to_fit();

                    if (!color_patches.empty() && alive_flag.load(std::memory_order_acquire)) {
                        std::vector<RawWordCandidate> atlas_color_candidates = RunContactSheetAtlasPass(
                            engine,
                            color_patches,
                            sel_bounds_f,
                            max_dim,
                            alive_flag,
                            roi_hit_flags);
                        color_patches.clear();
                        color_patches.shrink_to_fit();

                        if (!alive_flag.load(std::memory_order_acquire)) {
                            return output;
                        }
                        if (!atlas_color_candidates.empty()) {
                            MergeComplementaryPassCandidates(candidates, std::move(atlas_color_candidates));
                        }
                    }
                }
            }
        }

        if (candidates.empty() || !alive_flag.load(std::memory_order_acquire)) {
            return output;
        }

        const std::vector<VisualLine> visual_lines = ClusterWordsIntoVisualLines(std::move(candidates));
        output = AssembleOcrSessionOutput(visual_lines);
    } catch (...) {
        output = OcrSessionOutput{};
    }

    return output;
}

class TextExtractSessionImpl final : public ISessionBase {
public:
    TextExtractSessionImpl(const ShellHostContext& ctx, SessionFinishedCallback on_finished)
        : ctx_(ctx),
          on_finished_(std::move(on_finished)),
          alive_token_(std::make_shared<std::atomic<bool>>(true)) {}

    ~TextExtractSessionImpl() noexcept override {
        Cancel();
        window_.SetMessageCallback(nullptr);
    }

    [[nodiscard]] bool Start() {
        if (ctx_.renderEngine == nullptr ||
            ctx_.brushFontCache == nullptr ||
            ctx_.eventBus == nullptr ||
            ctx_.threadPool == nullptr) {
            return false;
        }

        // Freeze virtual desktop BEFORE creating/showing any overlay window.
        snapshot_ = CaptureVirtualDesktopSnapshot(ctx_.renderEngine);
        if (!snapshot_.IsValid() || snapshot_.virtual_bounds_px.IsEmpty()) {
            snapshot_ = {};
            return false;
        }

        if (!InitializeSoftwareCanvas()) {
            Cancel();
            return false;
        }

        POINT initial_cursor{};
        if (!::GetCursorPos(&initial_cursor)) {
            initial_cursor.x = snapshot_.virtual_bounds_px.Center().x;
            initial_cursor.y = snapshot_.virtual_bounds_px.Center().y;
        }
        last_mouse_local_px_ = PointI{
            initial_cursor.x - snapshot_.virtual_bounds_px.left,
            initial_cursor.y - snapshot_.virtual_bounds_px.top,
        };
        initial_cursor_local_px_ = last_mouse_local_px_;

        os::WindowCreateParams create_params{};
        create_params.class_name = kOverlayWindowClassName;
        create_params.window_name = L"";
        create_params.style = WS_POPUP;
        create_params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        create_params.bounds = snapshot_.virtual_bounds_px;
        create_params.cursor = ::LoadCursorW(nullptr, IDC_CROSS);
        create_params.class_style = CS_DBLCLKS;

        if (!window_.Create(create_params)) {
            Cancel();
            return false;
        }

        (void)window_.SetCornerPreference(os::WindowCornerMode::DoNotRound);

        window_.SetMessageCallback(
            [this](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> std::optional<LRESULT> {
                return OnWindowMessage(hwnd, msg, wparam, lparam);
            });

        // Enforce exact multi-monitor physical virtual desktop bounds regardless of monitor DPI.
        window_.SetBounds(
            snapshot_.virtual_bounds_px,
            SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);

        UpdateLayouts();
        RenderToOffscreenBuffer();
        buffer_dirty_ = false;

        ::SetWindowPos(
            window_.GetHwnd(),
            HWND_TOPMOST,
            snapshot_.virtual_bounds_px.left,
            snapshot_.virtual_bounds_px.top,
            snapshot_.virtual_bounds_px.Width(),
            snapshot_.virtual_bounds_px.Height(),
            SWP_SHOWWINDOW);
        ::UpdateWindow(window_.GetHwnd());
        (void)window_.ForceActivateWindow();

        return true;
    }

    void Cancel() noexcept override {
        if (cancelled_) {
            return;
        }
        cancelled_ = true;

        if (alive_token_) {
            alive_token_->store(false, std::memory_order_release);
        }

        if (window_.IsValid()) {
            const HWND hwnd = window_.GetHwnd();
            if (::GetCapture() == hwnd) {
                ::ReleaseCapture();
            }
        }

        is_dragging_rect_ = false;
        is_selecting_text_ = false;

        solid_brush_.Reset();
        ui_format_.Reset();
        ui_semibold_format_.Reset();
        icon_format_.Reset();
        cached_format_scale_ = 0.0f;
        patch_rt_.Reset();
        canvas_.Reset();

        window_.Destroy();

        snapshot_.pixels_pbgra.clear();
        snapshot_.pixels_pbgra.shrink_to_fit();
        snapshot_.monitors.clear();
        snapshot_.monitors.shrink_to_fit();
        snapshot_ = {};

        ocr_output_.full_text.clear();
        ocr_output_.full_text.shrink_to_fit();
        ocr_output_.glyphs.clear();
        ocr_output_.glyphs.shrink_to_fit();
        ocr_output_.lines.clear();
        ocr_output_.lines.shrink_to_fit();
        ocr_output_.backdrop_runs_local_px.clear();
        ocr_output_.backdrop_runs_local_px.shrink_to_fit();

        action_buttons_.clear();
        action_buttons_.shrink_to_fit();
    }

    void OnDeviceLostRecovered() override {
        if (cancelled_ || !window_.IsValid() || ctx_.renderEngine == nullptr) {
            return;
        }
        solid_brush_.Reset();
        if (patch_rt_.Initialize(ctx_.renderEngine)) {
            (void)patch_rt_.dc->CreateSolidColorBrush(
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                &solid_brush_);
        }
        ui_format_.Reset();
        ui_semibold_format_.Reset();
        icon_format_.Reset();
        cached_format_scale_ = 0.0f;
        InvalidateAndPresent();
    }

private:
    static constexpr int32_t kMaxOcrOverlayStripHeightPx = 256;

    struct ActionButtonSlot {
        ActionButtonId id{ActionButtonId::None};
        RectI rect_px{};
        std::wstring_view label{};
        bool enabled{true};
    };

    void FinishSession() noexcept {
        if (cancelled_) {
            return;
        }
        SessionFinishedCallback cb = std::move(on_finished_);
        Cancel();
        if (cb) {
            cb();
        }
    }

    [[nodiscard]] bool InitializeSoftwareCanvas() {
        if (ctx_.renderEngine == nullptr || !snapshot_.IsValid()) {
            return false;
        }

        if (!canvas_.Initialize(
                static_cast<int32_t>(snapshot_.width),
                static_cast<int32_t>(snapshot_.height))) {
            return false;
        }

        if (!patch_rt_.Initialize(ctx_.renderEngine)) {
            canvas_.Reset();
            return false;
        }

        solid_brush_.Reset();
        if (FAILED(patch_rt_.dc->CreateSolidColorBrush(
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                &solid_brush_)) ||
            !solid_brush_) {
            patch_rt_.Reset();
            canvas_.Reset();
            return false;
        }

        buffer_dirty_ = true;
        return true;
    }

    [[nodiscard]] ID2D1SolidColorBrush* UseBrush(const ColorRgba& color) const noexcept {
        if (!solid_brush_) {
            return nullptr;
        }
        solid_brush_->SetColor(D2D1::ColorF(color.r, color.g, color.b, color.a));
        return solid_brush_.Get();
    }

    [[nodiscard]] ID2D1SolidColorBrush* UseThemeBrush(ThemeBrushRole role) const noexcept {
        if (ctx_.brushFontCache == nullptr) {
            return nullptr;
        }
        return UseBrush(ctx_.brushFontCache->GetBrushColor(role));
    }

    [[nodiscard]] RectI CanvasBoundsLocalPx() const noexcept {
        return RectI{
            0,
            0,
            static_cast<int32_t>(snapshot_.width),
            static_cast<int32_t>(snapshot_.height),
        };
    }

    [[nodiscard]] MonitorUiMetrics GetMonitorMetricsForLocalPoint(PointI local_pt) const noexcept {
        const RectI canvas = CanvasBoundsLocalPx();
        const POINT screen_pt{
            local_pt.x + snapshot_.virtual_bounds_px.left,
            local_pt.y + snapshot_.virtual_bounds_px.top,
        };
        const HMONITOR hmon = ::MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST);
        const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(hmon);

        RectI mon_local = canvas;
        MONITORINFO mi{};
        mi.cbSize = sizeof(MONITORINFO);
        if (hmon != nullptr && ::GetMonitorInfoW(hmon, &mi) != FALSE) {
            const RectI raw_local = os::Win32Window::FromWin32Rect(mi.rcMonitor).Offset(
                -snapshot_.virtual_bounds_px.left,
                -snapshot_.virtual_bounds_px.top);
            const RectI clipped = raw_local.Intersect(canvas);
            if (!clipped.IsEmpty()) {
                mon_local = clipped;
            }
        }

        return MonitorUiMetrics{
            mon_local,
            dpi,
            GetDpiScaleFactor(dpi),
        };
    }

    [[nodiscard]] IDWriteTextFormat* GetUiTextFormat(float ui_scale, bool semi_bold = false) const {
        if (ctx_.renderEngine == nullptr || ctx_.brushFontCache == nullptr) {
            return nullptr;
        }
        if (std::fabs(cached_format_scale_ - ui_scale) > 0.001f ||
            !ui_format_ || !ui_semibold_format_) {
            const float font_px = (std::max)(11.0f, std::round(13.0f * ui_scale));
            ui_format_ = CreateLocalUiTextFormat(
                ctx_.renderEngine,
                ctx_.brushFontCache,
                font_px,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            ui_semibold_format_ = CreateLocalUiTextFormat(
                ctx_.renderEngine,
                ctx_.brushFontCache,
                font_px,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            icon_format_ = CreateLocalIconTextFormat(
                ctx_.renderEngine,
                ctx_.brushFontCache,
                (std::max)(10.0f, std::round(11.5f * ui_scale)));
            cached_format_scale_ = ui_scale;
        }
        return semi_bold ? ui_semibold_format_.Get() : ui_format_.Get();
    }

    [[nodiscard]] SizeF MeasureTextPx(std::wstring_view text, IDWriteTextFormat* format) const {
        if (ctx_.brushFontCache == nullptr || format == nullptr || text.empty()) {
            return {};
        }
        auto layout = ctx_.brushFontCache->CreateTextLayout(text, format, 4096.0f, 512.0f, false);
        if (!layout) {
            return {};
        }
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics))) {
            return {};
        }
        return SizeF{
            std::ceil(metrics.widthIncludingTrailingWhitespace),
            std::ceil(metrics.height),
        };
    }

    void DrawCenteredTextPx(
        ID2D1RenderTarget* d2d,
        std::wstring_view text,
        IDWriteTextFormat* format,
        const RectF& bounds,
        ID2D1Brush* brush) const {
        if (d2d == nullptr || ctx_.brushFontCache == nullptr || format == nullptr || brush == nullptr || text.empty()) {
            return;
        }
        auto layout = ctx_.brushFontCache->CreateTextLayout(text, format, 4096.0f, 512.0f, false);
        if (!layout) {
            return;
        }
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics))) {
            return;
        }
        const float tx = std::round(bounds.left + (bounds.Width() - metrics.widthIncludingTrailingWhitespace) * 0.5f);
        const float ty = std::round(bounds.top + (bounds.Height() - metrics.height) * 0.5f);
        d2d->DrawTextLayout(
            D2D1::Point2F(tx, ty),
            layout.Get(),
            brush,
            D2D1_DRAW_TEXT_OPTIONS_NONE);
    }

    [[nodiscard]] RectI PlaceFloatingPillAnchoredToSelection(
        int32_t pill_w,
        int32_t pill_h,
        const MonitorUiMetrics& mon) const noexcept {
        const int32_t gap_px = DipToPhysical(8.0f, mon.dpi);
        const int32_t edge_margin_px = DipToPhysical(8.0f, mon.dpi);

        const int32_t min_x = mon.bounds_local_px.left + edge_margin_px;
        const int32_t max_x = (std::max)(min_x, mon.bounds_local_px.right - edge_margin_px - pill_w);
        const int32_t centered_x = selection_local_px_.Center().x - pill_w / 2;
        const int32_t x = std::clamp(centered_x, min_x, max_x);

        const int32_t min_y = mon.bounds_local_px.top + edge_margin_px;
        const int32_t max_y = (std::max)(min_y, mon.bounds_local_px.bottom - edge_margin_px - pill_h);

        int32_t y = selection_local_px_.bottom + gap_px;
        if (y + pill_h > mon.bounds_local_px.bottom - edge_margin_px) {
            const int32_t flipped_y = selection_local_px_.top - gap_px - pill_h;
            if (flipped_y >= min_y) {
                y = flipped_y;
            } else {
                y = max_y;
            }
        }
        y = std::clamp(y, min_y, max_y);
        return RectI::FromXYWH(x, y, pill_w, pill_h);
    }

    void UpdateLayouts() {
        hint_pill_rect_px_ = {};
        hint_close_rect_px_ = {};
        recognizing_pill_rect_px_ = {};
        action_bar_rect_px_ = {};
        no_text_label_rect_px_ = {};
        action_buttons_.clear();

        if (state_ == SessionState::SelectingRect) {
            const MonitorUiMetrics mon = GetMonitorMetricsForLocalPoint(initial_cursor_local_px_);
            ui_scale_ = mon.scale;
            IDWriteTextFormat* fmt = GetUiTextFormat(ui_scale_, false);
            const std::wstring_view hint_text =
                TrZhEn(L"拖拽框选要提取文字的区域", L"Drag to select area to extract text");
            const SizeF hint_sz = MeasureTextPx(hint_text, fmt);
            const SizeF close_sz = MeasureTextPx(L"\u2715", fmt);

            const int32_t pill_h = DipToPhysical(36.0f, mon.dpi);
            const int32_t pad_left = DipToPhysical(16.0f, mon.dpi);
            const int32_t pad_mid = DipToPhysical(12.0f, mon.dpi);
            const int32_t close_btn_w = (std::max)(
                DipToPhysical(32.0f, mon.dpi),
                static_cast<int32_t>(close_sz.width) + DipToPhysical(18.0f, mon.dpi));
            const int32_t outer_pad = DipToPhysical(4.0f, mon.dpi);
            const int32_t pill_w =
                pad_left + static_cast<int32_t>(hint_sz.width) + pad_mid + 1 + outer_pad + close_btn_w + outer_pad;

            const int32_t pill_x = mon.bounds_local_px.Center().x - pill_w / 2;
            const int32_t pill_y = mon.bounds_local_px.top + DipToPhysical(28.0f, mon.dpi);
            hint_pill_rect_px_ = RectI::FromXYWH(pill_x, pill_y, pill_w, pill_h);
            hint_close_rect_px_ = RectI::FromXYWH(
                hint_pill_rect_px_.right - outer_pad - close_btn_w,
                hint_pill_rect_px_.top + outer_pad,
                close_btn_w,
                pill_h - outer_pad * 2);
            return;
        }

        const MonitorUiMetrics mon = GetMonitorMetricsForLocalPoint(selection_local_px_.Center());
        ui_scale_ = mon.scale;
        IDWriteTextFormat* fmt = GetUiTextFormat(ui_scale_, false);

        if (state_ == SessionState::Recognizing) {
            const std::wstring_view rec_text =
                TrZhEn(L"正在识别文字...", L"Recognizing text...");
            const SizeF txt_sz = MeasureTextPx(rec_text, fmt);
            const int32_t pill_h = DipToPhysical(36.0f, mon.dpi);
            const int32_t pill_w = static_cast<int32_t>(txt_sz.width) + DipToPhysical(32.0f, mon.dpi);
            recognizing_pill_rect_px_ = PlaceFloatingPillAnchoredToSelection(pill_w, pill_h, mon);
            return;
        }

        // State 3: ShowingResults
        const int32_t bar_h = DipToPhysical(38.0f, mon.dpi);
        const int32_t outer_pad = DipToPhysical(4.0f, mon.dpi);
        const int32_t btn_h = bar_h - outer_pad * 2;
        const int32_t btn_hpad = DipToPhysical(12.0f, mon.dpi);
        const int32_t sep_gap = DipToPhysical(4.0f, mon.dpi);

        const std::wstring_view close_label = TrZhEn(L"关闭", L"Close");

        if (ocr_output_.glyphs.empty()) {
            const std::wstring_view no_text_msg =
                TrZhEn(L"未识别到文字", L"No text recognized");
            const SizeF msg_sz = MeasureTextPx(no_text_msg, fmt);
            const SizeF close_sz = MeasureTextPx(close_label, fmt);
            const int32_t msg_w = static_cast<int32_t>(msg_sz.width) + DipToPhysical(24.0f, mon.dpi);
            const int32_t close_w = static_cast<int32_t>(close_sz.width) + btn_hpad * 2;
            const int32_t bar_w = outer_pad + msg_w + 1 + sep_gap + close_w + outer_pad;

            action_bar_rect_px_ = PlaceFloatingPillAnchoredToSelection(bar_w, bar_h, mon);
            no_text_label_rect_px_ = RectI::FromXYWH(
                action_bar_rect_px_.left + outer_pad,
                action_bar_rect_px_.top + outer_pad,
                msg_w,
                btn_h);
            action_buttons_.push_back(ActionButtonSlot{
                ActionButtonId::Close,
                RectI::FromXYWH(
                    action_bar_rect_px_.right - outer_pad - close_w,
                    action_bar_rect_px_.top + outer_pad,
                    close_w,
                    btn_h),
                close_label,
                true,
            });
            return;
        }

        const std::wstring_view copy_sel_label = TrZhEn(L"复制已选", L"Copy selected");
        const std::wstring_view copy_all_label = TrZhEn(L"复制全部", L"Copy all");

        const SizeF copy_sel_sz = MeasureTextPx(copy_sel_label, fmt);
        const SizeF copy_all_sz = MeasureTextPx(copy_all_label, fmt);
        const SizeF close_sz = MeasureTextPx(close_label, fmt);

        const int32_t w_copy_sel = static_cast<int32_t>(copy_sel_sz.width) + btn_hpad * 2;
        const int32_t w_copy_all = static_cast<int32_t>(copy_all_sz.width) + btn_hpad * 2;
        const int32_t w_close = static_cast<int32_t>(close_sz.width) + btn_hpad * 2;

        const int32_t bar_w =
            outer_pad +
            w_copy_sel + sep_gap + 1 + sep_gap +
            w_copy_all + sep_gap + 1 + sep_gap +
            w_close +
            outer_pad;

        action_bar_rect_px_ = PlaceFloatingPillAnchoredToSelection(bar_w, bar_h, mon);

        int32_t cur_x = action_bar_rect_px_.left + outer_pad;
        const int32_t btn_y = action_bar_rect_px_.top + outer_pad;

        action_buttons_.push_back(ActionButtonSlot{
            ActionButtonId::CopySelected,
            RectI::FromXYWH(cur_x, btn_y, w_copy_sel, btn_h),
            copy_sel_label,
            !GetSelectedTextView().empty(),
        });
        cur_x += w_copy_sel + sep_gap + 1 + sep_gap;

        action_buttons_.push_back(ActionButtonSlot{
            ActionButtonId::CopyAll,
            RectI::FromXYWH(cur_x, btn_y, w_copy_all, btn_h),
            copy_all_label,
            !ocr_output_.full_text.empty(),
        });
        cur_x += w_copy_all + sep_gap + 1 + sep_gap;

        action_buttons_.push_back(ActionButtonSlot{
            ActionButtonId::Close,
            RectI::FromXYWH(cur_x, btn_y, w_close, btn_h),
            close_label,
            true,
        });
    }

    [[nodiscard]] ActionButtonId HitTestInteractiveButton(PointI local_pt) const noexcept {
        if (state_ == SessionState::SelectingRect) {
            if (!is_dragging_rect_ && hint_close_rect_px_.Contains(local_pt)) {
                return ActionButtonId::HintClose;
            }
            return ActionButtonId::None;
        }
        if (state_ == SessionState::ShowingResults) {
            for (const auto& btn : action_buttons_) {
                if (btn.enabled && btn.rect_px.Contains(local_pt)) {
                    return btn.id;
                }
            }
        }
        return ActionButtonId::None;
    }

    [[nodiscard]] bool IsPointOverRecognizedText(PointF local_pt, float inflate_px = 2.0f) const noexcept {
        if (state_ != SessionState::ShowingResults || ocr_output_.glyphs.empty()) {
            return false;
        }
        for (const auto& run : ocr_output_.backdrop_runs_local_px) {
            if (run.Inflate(inflate_px, inflate_px).Contains(local_pt)) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] uint32_t HitTestNearestGlyphInReadingOrder(PointF pt) const noexcept {
        if (ocr_output_.glyphs.empty() || ocr_output_.lines.empty()) {
            return 0;
        }

        const auto& first_line = ocr_output_.lines.front();
        if (pt.y < first_line.bounds_local_px.top - first_line.bounds_local_px.Height() * 0.6f) {
            return 0;
        }

        const auto& last_line = ocr_output_.lines.back();
        if (pt.y > last_line.bounds_local_px.bottom + last_line.bounds_local_px.Height() * 0.6f) {
            return static_cast<uint32_t>(ocr_output_.glyphs.size() - 1);
        }

        // First prefer lines whose vertical band contains pt.y; break ties by horizontal distance.
        size_t best_line_idx = 0;
        bool found_in_band = false;
        float best_x_dist_in_band = (std::numeric_limits<float>::max)();
        float best_y_dist = (std::numeric_limits<float>::max)();
        float best_x_dist_fallback = (std::numeric_limits<float>::max)();

        for (size_t i = 0; i < ocr_output_.lines.size(); ++i) {
            const RectF& lb = ocr_output_.lines[i].bounds_local_px;
            const float x_dist = (pt.x < lb.left)
                ? (lb.left - pt.x)
                : ((pt.x > lb.right) ? (pt.x - lb.right) : 0.0f);
            const float y_dist = (pt.y < lb.top)
                ? (lb.top - pt.y)
                : ((pt.y > lb.bottom) ? (pt.y - lb.bottom) : 0.0f);

            if (pt.y >= lb.top - 2.0f && pt.y <= lb.bottom + 2.0f) {
                if (!found_in_band || x_dist < best_x_dist_in_band) {
                    found_in_band = true;
                    best_x_dist_in_band = x_dist;
                    best_line_idx = i;
                }
            } else if (!found_in_band) {
                if (y_dist < best_y_dist ||
                    (std::abs(y_dist - best_y_dist) <= 1.0f && x_dist < best_x_dist_fallback)) {
                    best_y_dist = y_dist;
                    best_x_dist_fallback = x_dist;
                    best_line_idx = i;
                }
            }
        }

        const RecognizedLine& target_line = ocr_output_.lines[best_line_idx];
        uint32_t best_glyph_idx = target_line.first_glyph_index;
        float best_center_dx = (std::numeric_limits<float>::max)();

        for (uint32_t offset = 0; offset < target_line.glyph_count; ++offset) {
            const uint32_t g_idx = target_line.first_glyph_index + offset;
            const float center_x = ocr_output_.glyphs[g_idx].box_local_px.Center().x;
            const float dx = std::abs(pt.x - center_x);
            if (dx < best_center_dx) {
                best_center_dx = dx;
                best_glyph_idx = g_idx;
            }
        }
        return best_glyph_idx;
    }

    [[nodiscard]] std::wstring_view GetSelectedTextView() const noexcept {
        if (!has_text_selection_ || ocr_output_.glyphs.empty() || ocr_output_.full_text.empty()) {
            return {};
        }
        const uint32_t max_valid = static_cast<uint32_t>(ocr_output_.glyphs.size() - 1);
        const uint32_t idx_min = (std::min)((std::min)(sel_anchor_idx_, sel_focus_idx_), max_valid);
        const uint32_t idx_max = (std::min)((std::max)(sel_anchor_idx_, sel_focus_idx_), max_valid);

        const uint32_t start_off = ocr_output_.glyphs[idx_min].text_offset;
        const uint32_t end_off = ocr_output_.glyphs[idx_max].text_offset + ocr_output_.glyphs[idx_max].text_length;
        if (start_off >= end_off || end_off > ocr_output_.full_text.size()) {
            return {};
        }
        return std::wstring_view(ocr_output_.full_text).substr(start_off, end_off - start_off);
    }

    [[nodiscard]] bool CopySelectedToClipboard() {
        if (cancelled_ || state_ != SessionState::ShowingResults || !window_.IsValid()) {
            return false;
        }
        const std::wstring_view sel_text = GetSelectedTextView();
        if (sel_text.empty()) {
            return false;
        }
        return WriteUnicodeTextToClipboard(nullptr, sel_text);
    }

    [[nodiscard]] bool CopyAllToClipboard() {
        if (cancelled_ || state_ != SessionState::ShowingResults ||
            ocr_output_.full_text.empty() || !window_.IsValid()) {
            return false;
        }
        return WriteUnicodeTextToClipboard(nullptr, ocr_output_.full_text);
    }

    void BeginOcrRecognition(const RectI& selected_local_rect) {
        selection_local_px_ = selected_local_rect.Intersect(CanvasBoundsLocalPx());
        if (selection_local_px_.Width() < kMinSelectionEdgePx ||
            selection_local_px_.Height() < kMinSelectionEdgePx) {
            has_drag_rect_ = false;
            InvalidateAndPresent();
            return;
        }

        state_ = SessionState::Recognizing;
        hovered_button_ = ActionButtonId::None;
        pressed_button_ = ActionButtonId::None;
        UpdateLayouts();
        InvalidateAndPresent();
        if (window_.IsValid()) {
            ::UpdateWindow(window_.GetHwnd());
        }
        UpdateCursorForLocalPoint(last_mouse_local_px_);

        const RectI screen_crop_rect = selection_local_px_.Offset(
            snapshot_.virtual_bounds_px.left,
            snapshot_.virtual_bounds_px.top);
        CpuDesktopSnapshot cropped = CropRectangleFromSnapshot(snapshot_, screen_crop_rect);

        const RectI sel_local = selection_local_px_;
        const bool use_enhanced_ocr =
            ctx_.configCenter &&
            ctx_.configCenter->GetConfig().screen_capture_plugin.use_enhanced_ocr;
        std::shared_ptr<std::atomic<bool>> token = alive_token_;
        core::EventBus* event_bus = ctx_.eventBus;
        TextExtractSessionImpl* self = this;

        ctx_.threadPool->SubmitMta([self, event_bus, token, sel_local, use_enhanced_ocr, cropped = std::move(cropped)]() mutable {
            if (!token->load(std::memory_order_acquire)) {
                return;
            }
            OcrSessionOutput result;
            bool used_ppocr = false;
            if (use_enhanced_ocr && os::OcrModelManager::Instance().IsReady()) {
                std::vector<PpOcrTextBox> pp_boxes;
                if (RunPpOcrOnSnapshot(cropped, sel_local, *token, pp_boxes)) {
                    result = AssemblePpOcrSessionOutput(pp_boxes);
                    used_ppocr = true;
                }
            }
            if (!used_ppocr && token->load(std::memory_order_acquire)) {
                result = RunSystemOcrOnSnapshot(cropped, sel_local, *token);
            }
            cropped.pixels_pbgra.clear();
            cropped.pixels_pbgra.shrink_to_fit();

            if (!token->load(std::memory_order_acquire)) {
                return;
            }
            event_bus->PostCallbackToMainThread([self, token, result = std::move(result)]() mutable {
                if (!token->load(std::memory_order_acquire)) {
                    return;
                }
                self->OnOcrCompletedMainThread(std::move(result));
            });
        });
    }

    void OnOcrCompletedMainThread(OcrSessionOutput result) {
        if (cancelled_ || state_ != SessionState::Recognizing) {
            return;
        }
        ocr_output_ = std::move(result);
        state_ = SessionState::ShowingResults;
        has_text_selection_ = false;
        sel_anchor_idx_ = 0;
        sel_focus_idx_ = 0;

        UpdateLayouts();
        hovered_button_ = HitTestInteractiveButton(last_mouse_local_px_);
        InvalidateAndPresent();
        UpdateCursorForLocalPoint(last_mouse_local_px_);
    }

    void UpdateCursorForLocalPoint(PointI local_pt) const noexcept {
        LPCWSTR cursor_id = IDC_ARROW;
        if (state_ == SessionState::SelectingRect) {
            if (!is_dragging_rect_ && hint_close_rect_px_.Contains(local_pt)) {
                cursor_id = IDC_ARROW;
            } else {
                cursor_id = IDC_CROSS;
            }
        } else if (state_ == SessionState::Recognizing) {
            cursor_id = IDC_WAIT;
        } else if (state_ == SessionState::ShowingResults) {
            if (is_selecting_text_) {
                cursor_id = IDC_IBEAM;
            } else if (HitTestInteractiveButton(local_pt) != ActionButtonId::None) {
                cursor_id = IDC_ARROW;
            } else if (!action_bar_rect_px_.Contains(local_pt) &&
                       IsPointOverRecognizedText(PointF{static_cast<float>(local_pt.x), static_cast<float>(local_pt.y)}, 3.0f)) {
                cursor_id = IDC_IBEAM;
            } else {
                cursor_id = IDC_ARROW;
            }
        }
        ::SetCursor(::LoadCursorW(nullptr, cursor_id));
    }

    void CompositeExteriorMaskAndSelectionBorder(
        const RectI& hole_px,
        uint8_t mask_alpha) {
        const RectI canvas_rc = CanvasBoundsLocalPx();
        const RectI hole = hole_px.Intersect(canvas_rc);
        CompositeDarkenedSnapshotToCanvas(snapshot_, hole, mask_alpha, canvas_);

        if (!hole.IsEmpty() && ctx_.brushFontCache != nullptr) {
            const ColorRgba accent_col = ctx_.brushFontCache->GetBrushColor(ThemeBrushRole::Accent);
            const int32_t t = (std::max)(1, static_cast<int32_t>(std::lround(1.5f * ui_scale_)));
            FillCanvasRect(
                canvas_,
                RectI{hole.left, hole.top, hole.right, (std::min)(hole.bottom, hole.top + t)},
                accent_col);
            FillCanvasRect(
                canvas_,
                RectI{hole.left, (std::max)(hole.top, hole.bottom - t), hole.right, hole.bottom},
                accent_col);
            FillCanvasRect(
                canvas_,
                RectI{hole.left, hole.top, (std::min)(hole.right, hole.left + t), hole.bottom},
                accent_col);
            FillCanvasRect(
                canvas_,
                RectI{(std::max)(hole.left, hole.right - t), hole.top, hole.right, hole.bottom},
                accent_col);
        }
    }

    template <typename DrawFn>
    void BindAndDrawSubRect(const RectI& bounds_px, DrawFn&& draw_fn) {
        if (!canvas_.IsValid() || !patch_rt_.IsValid() || !solid_brush_) {
            return;
        }
        const RectI clipped = bounds_px.Intersect(CanvasBoundsLocalPx());
        if (clipped.IsEmpty()) {
            return;
        }
        (void)patch_rt_.DrawIntoCanvas(
            canvas_,
            clipped,
            /*upload_existing_pixels=*/true,
            [&](ID2D1DeviceContext* d2d, const RectI&) {
                draw_fn(d2d);
            });
    }

    void DrawPillShell(ID2D1RenderTarget* d2d, const RectI& pill_px, float radius_dip) const {
        if (pill_px.IsEmpty() || ctx_.brushFontCache == nullptr) {
            return;
        }
        const float radius = std::round(radius_dip * ui_scale_);
        const RectF rc = ToRectF(pill_px);

        if (ID2D1SolidColorBrush* shadow_brush = UseBrush(ColorRgba::FromBytes(0, 0, 0, 72))) {
            const D2D1_ROUNDED_RECT shadow_rr = D2D1::RoundedRect(
                ToD2DRectF(rc.Offset(0.0f, std::round(2.0f * ui_scale_)).Inflate(1.0f, 1.0f)),
                radius + 1.0f,
                radius + 1.0f);
            d2d->FillRoundedRectangle(shadow_rr, shadow_brush);
        }

        ColorRgba bg_color = ctx_.brushFontCache->GetBrushColor(ThemeBrushRole::BgElevated);
        bg_color.a = 0.94f;
        if (ID2D1SolidColorBrush* bg_brush = UseBrush(bg_color)) {
            d2d->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRectF(rc), radius, radius), bg_brush);
        }

        if (ID2D1SolidColorBrush* border_brush = UseThemeBrush(ThemeBrushRole::BorderSubtle)) {
            d2d->DrawRoundedRectangle(
                D2D1::RoundedRect(ToD2DRectF(rc.Inflate(-0.5f, -0.5f)), radius, radius),
                border_brush,
                1.0f);
        }
    }

    void DrawActionButton(ID2D1RenderTarget* d2d, const ActionButtonSlot& btn, IDWriteTextFormat* fmt) const {
        const RectF rc = ToRectF(btn.rect_px);
        const float radius = std::round(6.0f * ui_scale_);

        if (btn.enabled) {
            if (pressed_button_ == btn.id && hovered_button_ == btn.id) {
                if (ID2D1SolidColorBrush* br = UseThemeBrush(ThemeBrushRole::PressedOverlay)) {
                    d2d->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRectF(rc), radius, radius), br);
                }
            } else if (hovered_button_ == btn.id) {
                if (ID2D1SolidColorBrush* br = UseThemeBrush(ThemeBrushRole::HoverOverlay)) {
                    d2d->FillRoundedRectangle(D2D1::RoundedRect(ToD2DRectF(rc), radius, radius), br);
                }
            }
        }

        ID2D1Brush* text_brush = UseThemeBrush(
            btn.enabled ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);

        if (btn.id == ActionButtonId::HintClose && icon_format_ && text_brush != nullptr) {
            const wchar_t close_glyph[2] = {
                static_cast<wchar_t>(core::FluentIconGlyph::Cancel),
                L'\0',
            };
            d2d->DrawText(
                close_glyph,
                1u,
                icon_format_.Get(),
                ToD2DRectF(rc),
                text_brush,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            return;
        }

        DrawCenteredTextPx(d2d, btn.label, fmt, rc, text_brush);
    }

    void DrawState3WordHighlights(
        ID2D1RenderTarget* d2d,
        float strip_top_f,
        float strip_bot_f) const {
        if (ctx_.brushFontCache == nullptr) {
            return;
        }

        // 1. Subtle translucent highlight backdrop behind each recognized line/phrase
        const ColorRgba backdrop_fill_col = ColorRgba::FromBytes(255, 255, 255, 28);
        const ColorRgba subtle_border_col =
            ctx_.brushFontCache->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(0.30f);
        const float run_radius = std::round(2.5f * ui_scale_);
        const RectF sel_rc_f = ToRectF(selection_local_px_);

        for (const RectF& run : ocr_output_.backdrop_runs_local_px) {
            const RectF padded = run.Inflate(1.0f, 1.0f).Intersect(sel_rc_f);
            if (padded.IsEmpty() || padded.bottom <= strip_top_f - 2.0f || padded.top >= strip_bot_f + 2.0f) {
                continue;
            }
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(ToD2DRectF(padded), run_radius, run_radius);
            if (ID2D1SolidColorBrush* backdrop_fill = UseBrush(backdrop_fill_col)) {
                d2d->FillRoundedRectangle(rr, backdrop_fill);
            }
            if (ID2D1SolidColorBrush* backdrop_border = UseBrush(subtle_border_col)) {
                d2d->DrawRoundedRectangle(rr, backdrop_border, 1.0f);
            }
        }

        // 2. Active text selection range highlight
        if (has_text_selection_ && !ocr_output_.glyphs.empty()) {
            const ColorRgba sel_col =
                ctx_.brushFontCache->GetBrushColor(ThemeBrushRole::Accent).WithAlpha(0.42f);
            if (ID2D1SolidColorBrush* sel_brush = UseBrush(sel_col)) {
                const uint32_t max_valid = static_cast<uint32_t>(ocr_output_.glyphs.size() - 1);
                const uint32_t sel_min = (std::min)((std::min)(sel_anchor_idx_, sel_focus_idx_), max_valid);
                const uint32_t sel_max = (std::min)((std::max)(sel_anchor_idx_, sel_focus_idx_), max_valid);

                uint32_t i = sel_min;
                while (i <= sel_max) {
                    RectF merged = ocr_output_.glyphs[i].box_local_px;
                    const uint32_t line_id = ocr_output_.glyphs[i].line_index;
                    uint32_t word_id = ocr_output_.glyphs[i].word_index;
                    uint32_t j = i + 1;
                    while (j <= sel_max) {
                        const RecognizedGlyph& next_g = ocr_output_.glyphs[j];
                        if (next_g.line_index != line_id || next_g.box_local_px.left < merged.left) {
                            break;
                        }
                        const float gap = next_g.box_local_px.left - merged.right;
                        if (next_g.word_index != word_id && gap > merged.Height() * 0.75f) {
                            break;
                        }
                        merged.top = (std::min)(merged.top, next_g.box_local_px.top);
                        merged.right = (std::max)(merged.right, next_g.box_local_px.right);
                        merged.bottom = (std::max)(merged.bottom, next_g.box_local_px.bottom);
                        word_id = next_g.word_index;
                        ++j;
                    }
                    if (merged.bottom > strip_top_f - 2.0f && merged.top < strip_bot_f + 2.0f) {
                        d2d->FillRectangle(ToD2DRectF(merged), sel_brush);
                    }
                    i = j;
                }
            }
        }
    }

    void DrawState3ActionBar(ID2D1RenderTarget* d2d) const {
        if (action_bar_rect_px_.IsEmpty() || ctx_.brushFontCache == nullptr) {
            return;
        }
        DrawPillShell(d2d, action_bar_rect_px_, 8.0f);
        IDWriteTextFormat* fmt = GetUiTextFormat(ui_scale_, false);
        const float sep_vpad = std::round(10.0f * ui_scale_);

        if (ocr_output_.glyphs.empty()) {
            const std::wstring_view no_text_msg =
                TrZhEn(L"未识别到文字", L"No text recognized");
            DrawCenteredTextPx(
                d2d,
                no_text_msg,
                fmt,
                ToRectF(no_text_label_rect_px_),
                UseThemeBrush(ThemeBrushRole::TextSecondary));
            if (!action_buttons_.empty()) {
                if (ID2D1SolidColorBrush* sep_brush = UseThemeBrush(ThemeBrushRole::BorderSubtle)) {
                    const float sep_x = static_cast<float>(no_text_label_rect_px_.right) + 0.5f;
                    d2d->DrawLine(
                        D2D1::Point2F(sep_x, static_cast<float>(action_bar_rect_px_.top) + sep_vpad),
                        D2D1::Point2F(sep_x, static_cast<float>(action_bar_rect_px_.bottom) - sep_vpad),
                        sep_brush,
                        1.0f);
                }
            }
        } else if (action_buttons_.size() >= 2) {
            if (ID2D1SolidColorBrush* sep_brush = UseThemeBrush(ThemeBrushRole::BorderSubtle)) {
                for (size_t k = 0; k + 1 < action_buttons_.size(); ++k) {
                    const float mid_x = std::floor(
                        (static_cast<float>(action_buttons_[k].rect_px.right) +
                         static_cast<float>(action_buttons_[k + 1].rect_px.left)) * 0.5f) + 0.5f;
                    d2d->DrawLine(
                        D2D1::Point2F(mid_x, static_cast<float>(action_bar_rect_px_.top) + sep_vpad),
                        D2D1::Point2F(mid_x, static_cast<float>(action_bar_rect_px_.bottom) - sep_vpad),
                        sep_brush,
                        1.0f);
                }
            }
        }

        for (const ActionButtonSlot& btn : action_buttons_) {
            DrawActionButton(d2d, btn, fmt);
        }
    }

    void RenderToOffscreenBuffer() {
        if (cancelled_ || !snapshot_.IsValid() || !canvas_.IsValid() ||
            !patch_rt_.IsValid() || !solid_brush_ || ctx_.renderEngine == nullptr || ctx_.brushFontCache == nullptr) {
            return;
        }

        const int32_t pill_shadow_pad = static_cast<int32_t>(std::ceil(6.0f * ui_scale_)) + 4;

        if (state_ == SessionState::SelectingRect) {
            const RectI hole = has_drag_rect_
                ? NormalizeDragRect(drag_start_local_px_, drag_current_local_px_).Intersect(CanvasBoundsLocalPx())
                : RectI{};
            CompositeExteriorMaskAndSelectionBorder(hole, 120u);

            if (!hint_pill_rect_px_.IsEmpty() && (!has_drag_rect_ || !hole.Intersects(hint_pill_rect_px_))) {
                BindAndDrawSubRect(
                    hint_pill_rect_px_.Inflate(pill_shadow_pad, pill_shadow_pad),
                    [&](ID2D1RenderTarget* d2d) {
                        DrawPillShell(d2d, hint_pill_rect_px_, 8.0f);
                        IDWriteTextFormat* fmt = GetUiTextFormat(ui_scale_, false);
                        const float sep_x =
                            static_cast<float>(hint_close_rect_px_.left - std::lround(4.0f * ui_scale_)) - 0.5f;
                        const RectF label_rc{
                            static_cast<float>(hint_pill_rect_px_.left),
                            static_cast<float>(hint_pill_rect_px_.top),
                            sep_x,
                            static_cast<float>(hint_pill_rect_px_.bottom),
                        };
                        const std::wstring_view hint_text =
                            TrZhEn(L"拖拽框选要提取文字的区域", L"Drag to select area to extract text");
                        DrawCenteredTextPx(
                            d2d,
                            hint_text,
                            fmt,
                            label_rc,
                            UseThemeBrush(ThemeBrushRole::TextPrimary));

                        if (ID2D1SolidColorBrush* sep_brush = UseThemeBrush(ThemeBrushRole::BorderSubtle)) {
                            const float vpad = std::round(9.0f * ui_scale_);
                            d2d->DrawLine(
                                D2D1::Point2F(sep_x, static_cast<float>(hint_pill_rect_px_.top) + vpad),
                                D2D1::Point2F(sep_x, static_cast<float>(hint_pill_rect_px_.bottom) - vpad),
                                sep_brush,
                                1.0f);
                        }

                        ActionButtonSlot close_slot{
                            ActionButtonId::HintClose,
                            hint_close_rect_px_,
                            L"\u2715",
                            true,
                        };
                        DrawActionButton(d2d, close_slot, fmt);
                    });
            }
        } else if (state_ == SessionState::Recognizing) {
            CompositeExteriorMaskAndSelectionBorder(selection_local_px_, 135u);
            if (!recognizing_pill_rect_px_.IsEmpty()) {
                BindAndDrawSubRect(
                    recognizing_pill_rect_px_.Inflate(pill_shadow_pad, pill_shadow_pad),
                    [&](ID2D1RenderTarget* d2d) {
                        DrawPillShell(d2d, recognizing_pill_rect_px_, 8.0f);
                        IDWriteTextFormat* fmt = GetUiTextFormat(ui_scale_, false);
                        const std::wstring_view rec_text =
                            TrZhEn(L"正在识别文字...", L"Recognizing text...");
                        DrawCenteredTextPx(
                            d2d,
                            rec_text,
                            fmt,
                            ToRectF(recognizing_pill_rect_px_),
                            UseThemeBrush(ThemeBrushRole::TextPrimary));
                    });
            }
        } else {
            CompositeExteriorMaskAndSelectionBorder(selection_local_px_, 135u);

            if (!ocr_output_.backdrop_runs_local_px.empty()) {
                float min_x = ocr_output_.backdrop_runs_local_px[0].left;
                float min_y = ocr_output_.backdrop_runs_local_px[0].top;
                float max_x = ocr_output_.backdrop_runs_local_px[0].right;
                float max_y = ocr_output_.backdrop_runs_local_px[0].bottom;
                for (const RectF& run : ocr_output_.backdrop_runs_local_px) {
                    min_x = (std::min)(min_x, run.left);
                    min_y = (std::min)(min_y, run.top);
                    max_x = (std::max)(max_x, run.right);
                    max_y = (std::max)(max_y, run.bottom);
                }

                const RectI word_bounds = RectI{
                    static_cast<int32_t>(std::floor(min_x)) - 4,
                    static_cast<int32_t>(std::floor(min_y)) - 4,
                    static_cast<int32_t>(std::ceil(max_x)) + 4,
                    static_cast<int32_t>(std::ceil(max_y)) + 4,
                }.Intersect(selection_local_px_).Intersect(CanvasBoundsLocalPx());

                for (int32_t strip_top = word_bounds.top;
                     strip_top < word_bounds.bottom;
                     strip_top += kMaxOcrOverlayStripHeightPx) {
                    const int32_t strip_bot =
                        (std::min)(word_bounds.bottom, strip_top + kMaxOcrOverlayStripHeightPx);
                    BindAndDrawSubRect(
                        RectI{word_bounds.left, strip_top, word_bounds.right, strip_bot},
                        [&](ID2D1RenderTarget* d2d) {
                            DrawState3WordHighlights(
                                d2d,
                                static_cast<float>(strip_top),
                                static_cast<float>(strip_bot));
                        });
                }
            }

            if (!action_bar_rect_px_.IsEmpty()) {
                BindAndDrawSubRect(
                    action_bar_rect_px_.Inflate(pill_shadow_pad, pill_shadow_pad),
                    [&](ID2D1RenderTarget* d2d) {
                        DrawState3ActionBar(d2d);
                    });
            }
        }
    }

    void InvalidateAndPresent() {
        if (cancelled_ || !window_.IsValid()) {
            return;
        }
        buffer_dirty_ = true;
        ::InvalidateRect(window_.GetHwnd(), nullptr, FALSE);
    }

    std::optional<LRESULT> OnWindowMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
        if (cancelled_) {
            return std::nullopt;
        }

        switch (msg) {
            case WM_ERASEBKGND:
                return 1;

            case WM_DPICHANGED: {
                // Keep exact virtual desktop pixel span across mixed-DPI monitors.
                window_.SetBounds(
                    snapshot_.virtual_bounds_px,
                    SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
                return 0;
            }

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                const HDC paint_dc = ::BeginPaint(hwnd, &ps);
                if (paint_dc != nullptr && canvas_.IsValid()) {
                    if (buffer_dirty_) {
                        RenderToOffscreenBuffer();
                        buffer_dirty_ = false;
                    }
                    const int32_t rc_x = ps.rcPaint.left;
                    const int32_t rc_y = ps.rcPaint.top;
                    const int32_t rc_w = ps.rcPaint.right - ps.rcPaint.left;
                    const int32_t rc_h = ps.rcPaint.bottom - ps.rcPaint.top;
                    if (rc_w > 0 && rc_h > 0) {
                        (void)::BitBlt(
                            paint_dc,
                            rc_x,
                            rc_y,
                            rc_w,
                            rc_h,
                            canvas_.mem_dc,
                            rc_x,
                            rc_y,
                            SRCCOPY);
                    }
                }
                ::EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_SETCURSOR: {
                if (LOWORD(lparam) == HTCLIENT) {
                    UpdateCursorForLocalPoint(last_mouse_local_px_);
                    return TRUE;
                }
                return std::nullopt;
            }

            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                if (wparam == VK_ESCAPE) {
                    FinishSession();
                    return 0;
                }
                if (state_ == SessionState::ShowingResults) {
                    const bool ctrl_down = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    if (ctrl_down && wparam == 'A') {
                        if (!ocr_output_.glyphs.empty()) {
                            sel_anchor_idx_ = 0;
                            sel_focus_idx_ = static_cast<uint32_t>(ocr_output_.glyphs.size() - 1);
                            has_text_selection_ = true;
                            UpdateLayouts();
                            InvalidateAndPresent();
                        }
                        return 0;
                    }
                    if (ctrl_down && wparam == 'C') {
                        const bool copied = has_text_selection_
                            ? CopySelectedToClipboard()
                            : CopyAllToClipboard();
                        if (copied) {
                            FinishSession();
                        }
                        return 0;
                    }
                }
                return 0;
            }

            case WM_CLOSE:
            case WM_RBUTTONUP: {
                FinishSession();
                return 0;
            }

            case WM_MOUSEMOVE: {
                const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                last_mouse_local_px_ = pt;

                if (state_ == SessionState::SelectingRect) {
                    if (is_dragging_rect_) {
                        drag_current_local_px_ = pt;
                        has_drag_rect_ = true;
                        InvalidateAndPresent();
                    } else {
                        const ActionButtonId hit = HitTestInteractiveButton(pt);
                        if (hit != hovered_button_) {
                            hovered_button_ = hit;
                            InvalidateAndPresent();
                        }
                    }
                    UpdateCursorForLocalPoint(pt);
                    return 0;
                }

                if (state_ == SessionState::ShowingResults) {
                    if (is_selecting_text_ && !ocr_output_.glyphs.empty()) {
                        const int32_t dx = std::abs(pt.x - text_press_local_px_.x);
                        const int32_t dy = std::abs(pt.y - text_press_local_px_.y);
                        if (!has_text_selection_ && (dx >= 3 || dy >= 3)) {
                            has_text_selection_ = true;
                            UpdateLayouts();
                        }
                        if (has_text_selection_) {
                            const uint32_t new_focus = HitTestNearestGlyphInReadingOrder(
                                PointF{static_cast<float>(pt.x), static_cast<float>(pt.y)});
                            if (new_focus != sel_focus_idx_) {
                                sel_focus_idx_ = new_focus;
                                InvalidateAndPresent();
                            }
                        }
                        UpdateCursorForLocalPoint(pt);
                        return 0;
                    }

                    const ActionButtonId hit = HitTestInteractiveButton(pt);
                    if (hit != hovered_button_) {
                        hovered_button_ = hit;
                        InvalidateAndPresent();
                    }
                    UpdateCursorForLocalPoint(pt);
                    return 0;
                }

                UpdateCursorForLocalPoint(pt);
                return 0;
            }

            case WM_LBUTTONDOWN: {
                const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                last_mouse_local_px_ = pt;

                if (state_ == SessionState::SelectingRect) {
                    if (hint_close_rect_px_.Contains(pt)) {
                        pressed_button_ = ActionButtonId::HintClose;
                        hovered_button_ = ActionButtonId::HintClose;
                        ::SetCapture(hwnd);
                        InvalidateAndPresent();
                        return 0;
                    }
                    pressed_button_ = ActionButtonId::None;
                    is_dragging_rect_ = true;
                    has_drag_rect_ = false;
                    drag_start_local_px_ = pt;
                    drag_current_local_px_ = pt;
                    ::SetCapture(hwnd);
                    UpdateCursorForLocalPoint(pt);
                    return 0;
                }

                if (state_ == SessionState::ShowingResults) {
                    if (action_bar_rect_px_.Contains(pt)) {
                        pressed_button_ = HitTestInteractiveButton(pt);
                        hovered_button_ = pressed_button_;
                        ::SetCapture(hwnd);
                        InvalidateAndPresent();
                        return 0;
                    }

                    if (!selection_local_px_.Contains(pt)) {
                        FinishSession();
                        return 0;
                    }

                    pressed_button_ = ActionButtonId::None;
                    if (!ocr_output_.glyphs.empty()) {
                        const PointF ptf{static_cast<float>(pt.x), static_cast<float>(pt.y)};
                        const uint32_t nearest = HitTestNearestGlyphInReadingOrder(ptf);
                        const bool directly_over_text = IsPointOverRecognizedText(ptf, 4.0f);

                        is_selecting_text_ = true;
                        text_press_local_px_ = pt;
                        sel_anchor_idx_ = nearest;
                        sel_focus_idx_ = nearest;
                        has_text_selection_ = directly_over_text;
                        ::SetCapture(hwnd);
                        UpdateLayouts();
                        InvalidateAndPresent();
                        UpdateCursorForLocalPoint(pt);
                    }
                    return 0;
                }
                return 0;
            }

            case WM_LBUTTONDBLCLK: {
                const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                last_mouse_local_px_ = pt;

                if (state_ == SessionState::ShowingResults &&
                    !action_bar_rect_px_.Contains(pt) &&
                    selection_local_px_.Contains(pt) &&
                    !ocr_output_.glyphs.empty()) {
                    const PointF ptf{static_cast<float>(pt.x), static_cast<float>(pt.y)};
                    const uint32_t g_idx = HitTestNearestGlyphInReadingOrder(ptf);
                    const uint32_t line_idx = ocr_output_.glyphs[g_idx].line_index;
                    if (line_idx < ocr_output_.lines.size()) {
                        const RecognizedLine& line = ocr_output_.lines[line_idx];
                        if (line.glyph_count > 0) {
                            sel_anchor_idx_ = line.first_glyph_index;
                            sel_focus_idx_ = line.first_glyph_index + line.glyph_count - 1;
                            has_text_selection_ = true;
                            is_selecting_text_ = false;
                            if (::GetCapture() == hwnd) {
                                ::ReleaseCapture();
                            }
                            UpdateLayouts();
                            InvalidateAndPresent();
                            UpdateCursorForLocalPoint(pt);
                        }
                    }
                    return 0;
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                const PointI pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                last_mouse_local_px_ = pt;

                // Snapshot & reset state BEFORE ReleaseCapture() synchronously fires WM_CAPTURECHANGED.
                const ActionButtonId prev_pressed = pressed_button_;
                const bool was_dragging_rect = is_dragging_rect_;
                const bool was_selecting_text = is_selecting_text_;
                pressed_button_ = ActionButtonId::None;
                is_dragging_rect_ = false;
                is_selecting_text_ = false;

                if (::GetCapture() == hwnd) {
                    ::ReleaseCapture();
                }

                if (state_ == SessionState::SelectingRect) {
                    if (prev_pressed == ActionButtonId::HintClose) {
                        if (hint_close_rect_px_.Contains(pt)) {
                            FinishSession();
                            return 0;
                        }
                        hovered_button_ = HitTestInteractiveButton(pt);
                        InvalidateAndPresent();
                        return 0;
                    }

                    if (was_dragging_rect) {
                        drag_current_local_px_ = pt;
                        const RectI sel = NormalizeDragRect(drag_start_local_px_, drag_current_local_px_)
                                              .Intersect(CanvasBoundsLocalPx());
                        if (sel.Width() >= kMinSelectionEdgePx && sel.Height() >= kMinSelectionEdgePx) {
                            BeginOcrRecognition(sel);
                        } else {
                            has_drag_rect_ = false;
                            InvalidateAndPresent();
                        }
                        return 0;
                    }
                    return 0;
                }

                if (state_ == SessionState::ShowingResults) {
                    if (was_selecting_text) {
                        UpdateLayouts();
                        hovered_button_ = HitTestInteractiveButton(pt);
                        InvalidateAndPresent();
                        UpdateCursorForLocalPoint(pt);
                        return 0;
                    }

                    const ActionButtonId released_on = HitTestInteractiveButton(pt);
                    const ActionButtonId activated =
                        (prev_pressed != ActionButtonId::None && prev_pressed == released_on)
                            ? released_on
                            : ActionButtonId::None;
                    hovered_button_ = released_on;

                    if (activated == ActionButtonId::CopySelected) {
                        if (CopySelectedToClipboard()) {
                            FinishSession();
                            return 0;
                        }
                        InvalidateAndPresent();
                    } else if (activated == ActionButtonId::CopyAll) {
                        if (CopyAllToClipboard()) {
                            FinishSession();
                            return 0;
                        }
                        InvalidateAndPresent();
                    } else if (activated == ActionButtonId::Close) {
                        FinishSession();
                        return 0;
                    } else {
                        InvalidateAndPresent();
                    }
                    UpdateCursorForLocalPoint(pt);
                    return 0;
                }
                return 0;
            }

            case WM_CAPTURECHANGED: {
                if (reinterpret_cast<HWND>(lparam) != hwnd && !cancelled_) {
                    if (is_dragging_rect_ || is_selecting_text_ || pressed_button_ != ActionButtonId::None) {
                        is_dragging_rect_ = false;
                        is_selecting_text_ = false;
                        pressed_button_ = ActionButtonId::None;
                        InvalidateAndPresent();
                    }
                }
                return 0;
            }

            default:
                return std::nullopt;
        }
    }

    ShellHostContext ctx_{};
    SessionFinishedCallback on_finished_;
    std::shared_ptr<std::atomic<bool>> alive_token_;
    bool cancelled_{false};

    os::Win32Window window_;
    OffscreenDibCanvas canvas_;
    OffscreenD2DPatchRenderer patch_rt_;
    ComPtr<ID2D1SolidColorBrush> solid_brush_;
    mutable ComPtr<IDWriteTextFormat> ui_format_;
    mutable ComPtr<IDWriteTextFormat> ui_semibold_format_;
    mutable ComPtr<IDWriteTextFormat> icon_format_;
    mutable float cached_format_scale_{0.0f};
    bool buffer_dirty_{true};

    CpuDesktopSnapshot snapshot_{};

    SessionState state_{SessionState::SelectingRect};
    float ui_scale_{1.0f};
    PointI initial_cursor_local_px_{};
    PointI last_mouse_local_px_{};

    // State 1: Rectangle selection
    bool is_dragging_rect_{false};
    bool has_drag_rect_{false};
    PointI drag_start_local_px_{};
    PointI drag_current_local_px_{};
    RectI hint_pill_rect_px_{};
    RectI hint_close_rect_px_{};

    // State 2 & 3: Selected region & OCR results
    RectI selection_local_px_{};
    RectI recognizing_pill_rect_px_{};
    OcrSessionOutput ocr_output_{};

    bool is_selecting_text_{false};
    bool has_text_selection_{false};
    PointI text_press_local_px_{};
    uint32_t sel_anchor_idx_{0};
    uint32_t sel_focus_idx_{0};

    RectI action_bar_rect_px_{};
    RectI no_text_label_rect_px_{};
    std::vector<ActionButtonSlot> action_buttons_;
    ActionButtonId hovered_button_{ActionButtonId::None};
    ActionButtonId pressed_button_{ActionButtonId::None};
};

} // namespace

std::unique_ptr<ISessionBase> StartTextExtractSession(
    const ShellHostContext& ctx,
    SessionFinishedCallback on_finished) {
    auto session = std::make_unique<TextExtractSessionImpl>(ctx, std::move(on_finished));
    if (!session->Start()) {
        return nullptr;
    }
    return session;
}

} // namespace liteshell::plugins::screen_capture
