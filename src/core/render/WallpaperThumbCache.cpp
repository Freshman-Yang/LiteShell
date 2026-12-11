#include "os/pch.h"
#include "core/render/WallpaperThumbCache.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace liteshell::core {

namespace {

[[nodiscard]] bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return a.empty() || ::_wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

void ApplySubtleBezelHighlight(uint8_t* p) noexcept {
    p[0] = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(p[0] * 0.84f + 255.0f * 0.16f)));
    p[1] = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(p[1] * 0.84f + 255.0f * 0.16f)));
    p[2] = static_cast<uint8_t>(std::min<int>(255, static_cast<int>(p[2] * 0.84f + 255.0f * 0.16f)));
}

void FillSolidOpaquePbgra(std::vector<uint8_t>& pixels, ColorRgba color) noexcept {
    const uint8_t b = static_cast<uint8_t>(std::clamp(std::lround(color.b * 255.0f), 0L, 255L));
    const uint8_t g = static_cast<uint8_t>(std::clamp(std::lround(color.g * 255.0f), 0L, 255L));
    const uint8_t r = static_cast<uint8_t>(std::clamp(std::lround(color.r * 255.0f), 0L, 255L));
    for (size_t i = 0; i + 3u < pixels.size(); i += 4u) {
        pixels[i + 0u] = b;
        pixels[i + 1u] = g;
        pixels[i + 2u] = r;
        pixels[i + 3u] = 255u;
    }
}

bool DecodeWicScaledSourcePbgra(
    IWICImagingFactory* factory,
    IWICBitmapSource* src,
    UINT dst_w,
    UINT dst_h,
    std::vector<uint8_t>& out_buf) {
    if (factory == nullptr || src == nullptr || dst_w == 0u || dst_h == 0u) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(factory->CreateBitmapScaler(&scaler)) || !scaler ||
        FAILED(scaler->Initialize(src, dst_w, dst_h, WICBitmapInterpolationModeFant))) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(&conv)) || !conv ||
        FAILED(conv->Initialize(
            scaler.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }
    const uint32_t stride = dst_w * 4u;
    out_buf.resize(static_cast<size_t>(stride) * static_cast<size_t>(dst_h));
    return SUCCEEDED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(out_buf.size()), out_buf.data()));
}

} // namespace

MonitorOrientationAspect QueryMonitorOrientationAspect(HMONITOR monitor) noexcept {
    MonitorOrientationAspect out{};
    HMONITOR target = monitor;
    if (target == nullptr) {
        target = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (target != nullptr && ::GetMonitorInfoW(target, &mi) != FALSE) {
        const int w = std::abs(mi.rcMonitor.right - mi.rcMonitor.left);
        const int h = std::abs(mi.rcMonitor.bottom - mi.rcMonitor.top);
        if (w > 0 && h > 0) {
            out.is_portrait = (h > w);
            const float long_side = static_cast<float>((std::max)(w, h));
            const float short_side = static_cast<float>((std::min)(w, h));
            out.landscape_aspect = std::clamp(long_side / short_side, 1.25f, 2.40f);
            out.actual_aspect = out.is_portrait
                ? (1.0f / out.landscape_aspect)
                : out.landscape_aspect;
            return out;
        }
    }
    return out;
}

float QueryMonitorLandscapeAspect(HMONITOR monitor) noexcept {
    return QueryMonitorOrientationAspect(monitor).landscape_aspect;
}

std::pair<uint32_t, uint32_t> ComputeDesktopWallpaperMainThumbSize(float aspect) noexcept {
    constexpr uint32_t kShortPx = 240u;
    if (aspect < 1.0f) {
        const float clamped = std::clamp(aspect, 1.0f / 2.40f, 1.0f);
        const uint32_t main_px_h = std::max<uint32_t>(
            kShortPx,
            static_cast<uint32_t>(std::lround(static_cast<float>(kShortPx) / clamped)));
        return {kShortPx, main_px_h};
    }
    const float clamped = std::clamp(aspect, 1.0f, 2.40f);
    const uint32_t main_px_w = std::max<uint32_t>(
        kShortPx,
        static_cast<uint32_t>(std::lround(static_cast<float>(kShortPx) * clamped)));
    return {main_px_w, kShortPx};
}

void ApplySeparableBoxBlurOpaquePbgra(
    std::vector<uint8_t>& pixels,
    uint32_t width,
    uint32_t height,
    int32_t radius,
    int32_t passes) noexcept {
    if (width == 0u || height == 0u || radius <= 0 || passes <= 0 ||
        pixels.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) {
        return;
    }

    const int32_t w = static_cast<int32_t>(width);
    const int32_t h = static_cast<int32_t>(height);
    const int32_t window = 2 * radius + 1;
    const int32_t half_win = window / 2;
    std::vector<uint8_t> tmp(pixels.size());

    for (int32_t pass = 0; pass < passes; ++pass) {
        // Horizontal pass: pixels -> tmp
        for (int32_t y = 0; y < h; ++y) {
            const uint8_t* src_row = pixels.data() + static_cast<size_t>(y) * width * 4u;
            uint8_t* dst_row = tmp.data() + static_cast<size_t>(y) * width * 4u;
            int32_t sum_b = 0;
            int32_t sum_g = 0;
            int32_t sum_r = 0;
            for (int32_t k = -radius; k <= radius; ++k) {
                const int32_t sx = std::clamp(k, 0, w - 1);
                const uint8_t* p = src_row + static_cast<size_t>(sx) * 4u;
                sum_b += p[0];
                sum_g += p[1];
                sum_r += p[2];
            }
            for (int32_t x = 0; x < w; ++x) {
                uint8_t* out = dst_row + static_cast<size_t>(x) * 4u;
                out[0] = static_cast<uint8_t>((sum_b + half_win) / window);
                out[1] = static_cast<uint8_t>((sum_g + half_win) / window);
                out[2] = static_cast<uint8_t>((sum_r + half_win) / window);
                out[3] = 255u;

                const int32_t rem_x = std::clamp(x - radius, 0, w - 1);
                const int32_t add_x = std::clamp(x + radius + 1, 0, w - 1);
                const uint8_t* p_rem = src_row + static_cast<size_t>(rem_x) * 4u;
                const uint8_t* p_add = src_row + static_cast<size_t>(add_x) * 4u;
                sum_b += static_cast<int32_t>(p_add[0]) - static_cast<int32_t>(p_rem[0]);
                sum_g += static_cast<int32_t>(p_add[1]) - static_cast<int32_t>(p_rem[1]);
                sum_r += static_cast<int32_t>(p_add[2]) - static_cast<int32_t>(p_rem[2]);
            }
        }

        // Vertical pass: tmp -> pixels
        const size_t stride = static_cast<size_t>(width) * 4u;
        for (int32_t x = 0; x < w; ++x) {
            const size_t x_off = static_cast<size_t>(x) * 4u;
            int32_t sum_b = 0;
            int32_t sum_g = 0;
            int32_t sum_r = 0;
            for (int32_t k = -radius; k <= radius; ++k) {
                const int32_t sy = std::clamp(k, 0, h - 1);
                const uint8_t* p = tmp.data() + static_cast<size_t>(sy) * stride + x_off;
                sum_b += p[0];
                sum_g += p[1];
                sum_r += p[2];
            }
            for (int32_t y = 0; y < h; ++y) {
                uint8_t* out = pixels.data() + static_cast<size_t>(y) * stride + x_off;
                out[0] = static_cast<uint8_t>((sum_b + half_win) / window);
                out[1] = static_cast<uint8_t>((sum_g + half_win) / window);
                out[2] = static_cast<uint8_t>((sum_r + half_win) / window);
                out[3] = 255u;

                const int32_t rem_y = std::clamp(y - radius, 0, h - 1);
                const int32_t add_y = std::clamp(y + radius + 1, 0, h - 1);
                const uint8_t* p_rem = tmp.data() + static_cast<size_t>(rem_y) * stride + x_off;
                const uint8_t* p_add = tmp.data() + static_cast<size_t>(add_y) * stride + x_off;
                sum_b += static_cast<int32_t>(p_add[0]) - static_cast<int32_t>(p_rem[0]);
                sum_g += static_cast<int32_t>(p_add[1]) - static_cast<int32_t>(p_rem[1]);
                sum_r += static_cast<int32_t>(p_add[2]) - static_cast<int32_t>(p_rem[2]);
            }
        }
    }
}

void BakeRoundedCornersAndBezelPbgra(
    std::vector<uint8_t>& pixels,
    uint32_t width,
    uint32_t height,
    float radius_px,
    bool draw_bezel) noexcept {
    if (width == 0u || height == 0u ||
        pixels.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) {
        return;
    }

    const float wf = static_cast<float>(width);
    const float hf = static_cast<float>(height);
    const float r = std::clamp(radius_px, 0.0f, static_cast<float>((std::min)(width, height)) * 0.5f);
    const bool round_corners = (r > 0.5f);
    const uint32_t margin = round_corners
        ? (std::min)((std::min)(width, height), static_cast<uint32_t>(std::ceil(r)) + 1u)
        : 0u;

    if (round_corners) {
        const float r2 = r * r;
        const float inner_r = (std::max)(0.0f, r - 1.5f);
        const float inner_r2 = inner_r * inner_r;

        auto process_corner_box = [&](uint32_t y_beg, uint32_t y_end, uint32_t x_beg, uint32_t x_end) {
            for (uint32_t py = y_beg; py < y_end; ++py) {
                const bool in_top = (py < margin);
                const float cy = in_top ? r : (hf - r);
                for (uint32_t px = x_beg; px < x_end; ++px) {
                    uint8_t* p = pixels.data() + (static_cast<size_t>(py) * width + px) * 4u;
                    int hits = 0;
                    for (int sy_i = 0; sy_i < 4; ++sy_i) {
                        const float y_s = static_cast<float>(py) + (static_cast<float>(sy_i) + 0.5f) * 0.25f;
                        const float dy = (y_s < r) ? (y_s - r) : ((y_s > hf - r) ? (y_s - (hf - r)) : 0.0f);
                        for (int sx_i = 0; sx_i < 4; ++sx_i) {
                            const float x_s = static_cast<float>(px) + (static_cast<float>(sx_i) + 0.5f) * 0.25f;
                            const float dx = (x_s < r) ? (x_s - r) : ((x_s > wf - r) ? (x_s - (wf - r)) : 0.0f);
                            if (dx == 0.0f || dy == 0.0f || (dx * dx + dy * dy <= r2)) {
                                ++hits;
                            }
                        }
                    }
                    if (hits == 0) {
                        p[0] = p[1] = p[2] = p[3] = 0u;
                        continue;
                    }
                    if (draw_bezel) {
                        bool on_edge = (px == 0u || py == 0u || px + 1u == width || py + 1u == height);
                        if (!on_edge) {
                            const bool in_left = (px < margin);
                            const float cx = in_left ? r : (wf - r);
                            const float dx = (static_cast<float>(px) + 0.5f) - cx;
                            const float dy = (static_cast<float>(py) + 0.5f) - cy;
                            const float d2 = dx * dx + dy * dy;
                            if (d2 >= inner_r2 && d2 <= r2) {
                                on_edge = true;
                            }
                        }
                        if (on_edge) {
                            ApplySubtleBezelHighlight(p);
                        }
                    }
                    if (hits < 16) {
                        const float cov = static_cast<float>(hits) * (1.0f / 16.0f);
                        p[0] = static_cast<uint8_t>(std::lround(static_cast<float>(p[0]) * cov));
                        p[1] = static_cast<uint8_t>(std::lround(static_cast<float>(p[1]) * cov));
                        p[2] = static_cast<uint8_t>(std::lround(static_cast<float>(p[2]) * cov));
                        p[3] = static_cast<uint8_t>(std::lround(static_cast<float>(p[3]) * cov));
                    }
                }
            }
        };

        const uint32_t right_beg = (width > margin) ? (std::max)(margin, width - margin) : width;
        const uint32_t bot_beg = (height > margin) ? (std::max)(margin, height - margin) : height;

        // Top-left & Top-right corners
        process_corner_box(0u, margin, 0u, margin);
        if (right_beg < width) {
            process_corner_box(0u, margin, right_beg, width);
        }
        // Bottom-left & Bottom-right corners
        if (bot_beg < height) {
            process_corner_box(bot_beg, height, 0u, margin);
            if (right_beg < width) {
                process_corner_box(bot_beg, height, right_beg, width);
            }
        }
    }

    if (draw_bezel) {
        const uint32_t x_start = margin;
        const uint32_t x_end = (width > margin) ? (width - margin) : 0u;
        if (x_start < x_end) {
            uint8_t* top_row = pixels.data();
            for (uint32_t x = x_start; x < x_end; ++x) {
                ApplySubtleBezelHighlight(top_row + static_cast<size_t>(x) * 4u);
            }
            if (height > 1u) {
                uint8_t* bot_row = pixels.data() + static_cast<size_t>(height - 1u) * width * 4u;
                for (uint32_t x = x_start; x < x_end; ++x) {
                    ApplySubtleBezelHighlight(bot_row + static_cast<size_t>(x) * 4u);
                }
            }
        }

        const uint32_t y_start = (margin > 0u) ? margin : 1u;
        const uint32_t y_end = (margin > 0u)
            ? ((height > margin) ? (height - margin) : 0u)
            : ((height > 1u) ? (height - 1u) : 0u);
        for (uint32_t y = y_start; y < y_end; ++y) {
            uint8_t* row = pixels.data() + static_cast<size_t>(y) * width * 4u;
            ApplySubtleBezelHighlight(row);
            if (width > 1u) {
                ApplySubtleBezelHighlight(row + static_cast<size_t>(width - 1u) * 4u);
            }
        }
    }
}

std::vector<uint8_t> CropAndScalePbgra(
    const std::vector<uint8_t>& src_pixels,
    uint32_t src_w,
    uint32_t src_h,
    uint32_t dst_w,
    uint32_t dst_h) {
    std::vector<uint8_t> out;
    if (src_w == 0u || src_h == 0u || dst_w == 0u || dst_h == 0u) {
        return out;
    }
    const size_t expected_src_bytes = static_cast<size_t>(src_w) * static_cast<size_t>(src_h) * 4u;
    if (src_pixels.size() < expected_src_bytes) {
        return out;
    }
    if (src_w == dst_w && src_h == dst_h) {
        out.assign(src_pixels.begin(), src_pixels.begin() + static_cast<std::ptrdiff_t>(expected_src_bytes));
        return out;
    }

    out.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);

    const double src_ar = static_cast<double>(src_w) / static_cast<double>(src_h);
    const double dst_ar = static_cast<double>(dst_w) / static_cast<double>(dst_h);
    double crop_x0 = 0.0;
    double crop_y0 = 0.0;
    double crop_w = static_cast<double>(src_w);
    double crop_h = static_cast<double>(src_h);
    if (src_ar > dst_ar) {
        crop_w = static_cast<double>(src_h) * dst_ar;
        crop_x0 = (static_cast<double>(src_w) - crop_w) * 0.5;
    } else if (src_ar < dst_ar) {
        crop_h = static_cast<double>(src_w) / dst_ar;
        crop_y0 = (static_cast<double>(src_h) - crop_h) * 0.5;
    }

    const double scale_x = crop_w / static_cast<double>(dst_w);
    const double scale_y = crop_h / static_cast<double>(dst_h);
    const bool use_area_box = (scale_x > 1.001 || scale_y > 1.001);

    if (use_area_box) {
        const double max_sx = static_cast<double>(src_w);
        const double max_sy = static_cast<double>(src_h);
        for (uint32_t dy = 0; dy < dst_h; ++dy) {
            const double sy0 = std::clamp(crop_y0 + static_cast<double>(dy) * scale_y, 0.0, max_sy);
            const double sy1 = std::clamp(crop_y0 + static_cast<double>(dy + 1u) * scale_y, sy0 + 1e-6, max_sy);
            const uint32_t iy0 = static_cast<uint32_t>(std::floor(sy0));
            const uint32_t iy1 = (std::min)(src_h - 1u, static_cast<uint32_t>(std::floor(sy1 - 1e-6)));

            uint8_t* dst_row = out.data() + static_cast<size_t>(dy) * dst_w * 4u;
            for (uint32_t dx = 0; dx < dst_w; ++dx) {
                const double sx0 = std::clamp(crop_x0 + static_cast<double>(dx) * scale_x, 0.0, max_sx);
                const double sx1 = std::clamp(crop_x0 + static_cast<double>(dx + 1u) * scale_x, sx0 + 1e-6, max_sx);
                const uint32_t ix0 = static_cast<uint32_t>(std::floor(sx0));
                const uint32_t ix1 = (std::min)(src_w - 1u, static_cast<uint32_t>(std::floor(sx1 - 1e-6)));

                double sum_b = 0.0, sum_g = 0.0, sum_r = 0.0, sum_a = 0.0, w_total = 0.0;
                for (uint32_t iy = iy0; iy <= iy1; ++iy) {
                    const double wy = (std::min)(static_cast<double>(iy + 1u), sy1) -
                                      (std::max)(static_cast<double>(iy), sy0);
                    if (wy <= 0.0) continue;
                    const uint8_t* src_row = src_pixels.data() + static_cast<size_t>(iy) * src_w * 4u;
                    for (uint32_t ix = ix0; ix <= ix1; ++ix) {
                        const double wx = (std::min)(static_cast<double>(ix + 1u), sx1) -
                                          (std::max)(static_cast<double>(ix), sx0);
                        if (wx <= 0.0) continue;
                        const double w = wx * wy;
                        const uint8_t* sp = src_row + static_cast<size_t>(ix) * 4u;
                        sum_b += static_cast<double>(sp[0]) * w;
                        sum_g += static_cast<double>(sp[1]) * w;
                        sum_r += static_cast<double>(sp[2]) * w;
                        sum_a += static_cast<double>(sp[3]) * w;
                        w_total += w;
                    }
                }
                uint8_t* dp = dst_row + static_cast<size_t>(dx) * 4u;
                if (w_total > 0.0) {
                    const double inv_w = 1.0 / w_total;
                    dp[0] = static_cast<uint8_t>(std::clamp(std::lround(sum_b * inv_w), 0L, 255L));
                    dp[1] = static_cast<uint8_t>(std::clamp(std::lround(sum_g * inv_w), 0L, 255L));
                    dp[2] = static_cast<uint8_t>(std::clamp(std::lround(sum_r * inv_w), 0L, 255L));
                    dp[3] = static_cast<uint8_t>(std::clamp(std::lround(sum_a * inv_w), 0L, 255L));
                } else {
                    dp[0] = dp[1] = dp[2] = dp[3] = 0u;
                }
            }
        }
    } else {
        const double max_x = static_cast<double>(src_w - 1u);
        const double max_y = static_cast<double>(src_h - 1u);
        for (uint32_t dy = 0; dy < dst_h; ++dy) {
            const double fy = std::clamp(crop_y0 + (static_cast<double>(dy) + 0.5) * scale_y - 0.5, 0.0, max_y);
            const uint32_t y0 = static_cast<uint32_t>(std::floor(fy));
            const uint32_t y1 = (std::min)(src_h - 1u, y0 + 1u);
            const double ty = fy - static_cast<double>(y0);
            const uint8_t* row0 = src_pixels.data() + static_cast<size_t>(y0) * src_w * 4u;
            const uint8_t* row1 = src_pixels.data() + static_cast<size_t>(y1) * src_w * 4u;
            uint8_t* dst_row = out.data() + static_cast<size_t>(dy) * dst_w * 4u;

            for (uint32_t dx = 0; dx < dst_w; ++dx) {
                const double fx = std::clamp(crop_x0 + (static_cast<double>(dx) + 0.5) * scale_x - 0.5, 0.0, max_x);
                const uint32_t x0 = static_cast<uint32_t>(std::floor(fx));
                const uint32_t x1 = (std::min)(src_w - 1u, x0 + 1u);
                const double tx = fx - static_cast<double>(x0);

                const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4u;
                const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4u;
                const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4u;
                const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4u;

                const double w00 = (1.0 - tx) * (1.0 - ty);
                const double w10 = tx * (1.0 - ty);
                const double w01 = (1.0 - tx) * ty;
                const double w11 = tx * ty;

                uint8_t* dp = dst_row + static_cast<size_t>(dx) * 4u;
                for (int c = 0; c < 4; ++c) {
                    const double val =
                        static_cast<double>(p00[c]) * w00 +
                        static_cast<double>(p10[c]) * w10 +
                        static_cast<double>(p01[c]) * w01 +
                        static_cast<double>(p11[c]) * w11;
                    dp[c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0L, 255L));
                }
            }
        }
    }

    return out;
}

bool DecodeWallpaperThumbAndBackdropPbgra(
    const std::wstring& path,
    uint32_t main_w,
    uint32_t main_h,
    WallpaperFitMode fit_mode,
    ColorRgba fallback_color,
    std::vector<uint8_t>* out_main_pixels,
    std::vector<uint8_t>* out_bg_pixels,
    uint32_t* out_bg_w,
    uint32_t* out_bg_h) {
    if (out_main_pixels != nullptr) {
        out_main_pixels->clear();
    }
    if (out_bg_pixels != nullptr) {
        out_bg_pixels->clear();
    }
    if (out_bg_w != nullptr) {
        *out_bg_w = 0u;
    }
    if (out_bg_h != nullptr) {
        *out_bg_h = 0u;
    }

    const bool want_main = (out_main_pixels != nullptr && main_w > 0u && main_h > 0u);
    const bool want_bg = (out_bg_pixels != nullptr && out_bg_w != nullptr && out_bg_h != nullptr);
    if (path.empty() || (!want_main && !want_bg)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
    if (FAILED(::CoCreateInstance(
            CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        !factory) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(
            path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        !decoder) {
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return false;
    }
    UINT src_w = 0, src_h = 0;
    if (FAILED(frame->GetSize(&src_w, &src_h)) || src_w == 0u || src_h == 0u) {
        return false;
    }

    bool main_ok = !want_main;
    if (want_main) {
        const uint32_t stride = main_w * 4u;
        std::vector<uint8_t> pixels(static_cast<size_t>(stride) * static_cast<size_t>(main_h));
        const double sx = static_cast<double>(main_w) / static_cast<double>(src_w);
        const double sy = static_cast<double>(main_h) / static_cast<double>(src_h);

        if (fit_mode == WallpaperFitMode::Stretch) {
            main_ok = DecodeWicScaledSourcePbgra(factory.Get(), frame.Get(), main_w, main_h, pixels);
        } else if (fit_mode == WallpaperFitMode::Fit) {
            FillSolidOpaquePbgra(pixels, fallback_color);
            const double scale = (std::min)(sx, sy);
            const UINT draw_w = std::clamp<UINT>(
                static_cast<UINT>(std::lround(static_cast<double>(src_w) * scale)), 1u, main_w);
            const UINT draw_h = std::clamp<UINT>(
                static_cast<UINT>(std::lround(static_cast<double>(src_h) * scale)), 1u, main_h);
            std::vector<uint8_t> sub;
            if (DecodeWicScaledSourcePbgra(factory.Get(), frame.Get(), draw_w, draw_h, sub)) {
                const uint32_t ox = (main_w - draw_w) / 2u;
                const uint32_t oy = (main_h - draw_h) / 2u;
                for (uint32_t y = 0; y < draw_h; ++y) {
                    std::memcpy(
                        pixels.data() + (static_cast<size_t>(oy + y) * main_w + ox) * 4u,
                        sub.data() + (static_cast<size_t>(y) * draw_w) * 4u,
                        static_cast<size_t>(draw_w) * 4u);
                }
                main_ok = true;
            }
        } else if (fit_mode == WallpaperFitMode::Center) {
            FillSolidOpaquePbgra(pixels, fallback_color);
            const double desk_scale = static_cast<double>(main_h) / 1080.0;
            const UINT scaled_w = std::max<UINT>(
                1u, static_cast<UINT>(std::lround(static_cast<double>(src_w) * desk_scale)));
            const UINT scaled_h = std::max<UINT>(
                1u, static_cast<UINT>(std::lround(static_cast<double>(src_h) * desk_scale)));
            std::vector<uint8_t> sub;
            if (DecodeWicScaledSourcePbgra(factory.Get(), frame.Get(), scaled_w, scaled_h, sub)) {
                const int dst_ox = (static_cast<int>(main_w) - static_cast<int>(scaled_w)) / 2;
                const int dst_oy = (static_cast<int>(main_h) - static_cast<int>(scaled_h)) / 2;
                const int copy_x0 = (std::max)(0, dst_ox);
                const int copy_y0 = (std::max)(0, dst_oy);
                const int copy_x1 = (std::min)(static_cast<int>(main_w), dst_ox + static_cast<int>(scaled_w));
                const int copy_y1 = (std::min)(static_cast<int>(main_h), dst_oy + static_cast<int>(scaled_h));
                if (copy_x1 > copy_x0 && copy_y1 > copy_y0) {
                    const uint32_t copy_w = static_cast<uint32_t>(copy_x1 - copy_x0);
                    for (int y = copy_y0; y < copy_y1; ++y) {
                        const uint32_t src_y = static_cast<uint32_t>(y - dst_oy);
                        const uint32_t src_x = static_cast<uint32_t>(copy_x0 - dst_ox);
                        std::memcpy(
                            pixels.data() + (static_cast<size_t>(y) * main_w + static_cast<size_t>(copy_x0)) * 4u,
                            sub.data() + (static_cast<size_t>(src_y) * scaled_w + src_x) * 4u,
                            static_cast<size_t>(copy_w) * 4u);
                    }
                }
                main_ok = true;
            }
        } else if (fit_mode == WallpaperFitMode::Tile) {
            const double desk_scale = static_cast<double>(main_h) / 1080.0;
            const UINT tile_w = std::clamp<UINT>(
                static_cast<UINT>(std::lround(static_cast<double>(src_w) * desk_scale)),
                16u,
                std::max<UINT>(16u, main_w / 2u));
            const UINT tile_h = std::clamp<UINT>(
                static_cast<UINT>(std::lround(static_cast<double>(src_h) * desk_scale)),
                16u,
                std::max<UINT>(16u, main_h / 2u));
            std::vector<uint8_t> tile;
            if (DecodeWicScaledSourcePbgra(factory.Get(), frame.Get(), tile_w, tile_h, tile)) {
                for (uint32_t y = 0; y < main_h; ++y) {
                    const uint32_t ty = y % tile_h;
                    uint32_t x = 0;
                    while (x < main_w) {
                        const uint32_t chunk = (std::min)(tile_w, main_w - x);
                        std::memcpy(
                            pixels.data() + (static_cast<size_t>(y) * main_w + x) * 4u,
                            tile.data() + (static_cast<size_t>(ty) * tile_w) * 4u,
                            static_cast<size_t>(chunk) * 4u);
                        x += chunk;
                    }
                }
                main_ok = true;
            }
        } else {
            // Fill (default): center-cover crop
            const double scale = (std::max)(sx, sy);
            const UINT scaled_w = (std::max)(
                main_w, static_cast<UINT>(std::lround(static_cast<double>(src_w) * scale)));
            const UINT scaled_h = (std::max)(
                main_h, static_cast<UINT>(std::lround(static_cast<double>(src_h) * scale)));

            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
            Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
            WICRect crop{};
            crop.X = static_cast<INT>((scaled_w - main_w) / 2u);
            crop.Y = static_cast<INT>((scaled_h - main_h) / 2u);
            crop.Width = static_cast<INT>(main_w);
            crop.Height = static_cast<INT>(main_h);

            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(frame.Get(), scaled_w, scaled_h, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(factory->CreateBitmapClipper(&clipper)) && clipper &&
                SUCCEEDED(clipper->Initialize(scaler.Get(), &crop)) &&
                SUCCEEDED(factory->CreateFormatConverter(&conv)) && conv &&
                SUCCEEDED(conv->Initialize(
                    clipper.Get(),
                    GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone,
                    nullptr,
                    0.0,
                    WICBitmapPaletteTypeCustom)) &&
                SUCCEEDED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) {
                main_ok = true;
            }
        }

        if (main_ok) {
            for (size_t i = 3u; i < pixels.size(); i += 4u) {
                pixels[i] = 255u;
            }
            *out_main_pixels = std::move(pixels);
        }
    }

    bool bg_ok = !want_bg;
    if (want_bg) {
        constexpr double kMaxBgLongEdge = 320.0;
        const double long_edge = static_cast<double>((std::max)(src_w, src_h));
        const double scale = (std::min)(1.0, kMaxBgLongEdge / (std::max)(1.0, long_edge));
        const uint32_t bg_w = static_cast<uint32_t>((std::max)(16L, std::lround(static_cast<double>(src_w) * scale)));
        const uint32_t bg_h = static_cast<uint32_t>((std::max)(16L, std::lround(static_cast<double>(src_h) * scale)));

        std::vector<uint8_t> bg_pixels;
        if (DecodeWicScaledSourcePbgra(factory.Get(), frame.Get(), bg_w, bg_h, bg_pixels)) {
            for (size_t i = 3u; i < bg_pixels.size(); i += 4u) {
                bg_pixels[i] = 255u;
            }
            const int32_t blur_radius = std::clamp(
                static_cast<int32_t>(std::lround(static_cast<double>((std::max)(bg_w, bg_h)) / 28.0)),
                4,
                14);
            ApplySeparableBoxBlurOpaquePbgra(bg_pixels, bg_w, bg_h, blur_radius, 3);
            *out_bg_pixels = std::move(bg_pixels);
            *out_bg_w = bg_w;
            *out_bg_h = bg_h;
            bg_ok = true;
        }
    }

    return main_ok && bg_ok;
}

std::vector<uint8_t> DecodeWallpaperThumbPbgra(
    const std::wstring& path,
    uint32_t dst_w,
    uint32_t dst_h,
    WallpaperFitMode fit_mode,
    ColorRgba fallback_color) {
    std::vector<uint8_t> pixels;
    if (!DecodeWallpaperThumbAndBackdropPbgra(
            path,
            dst_w,
            dst_h,
            fit_mode,
            fallback_color,
            &pixels,
            nullptr,
            nullptr,
            nullptr)) {
        pixels.clear();
    }
    return pixels;
}

// ============================================================================
// DesktopWallpaperThumbCache
// ============================================================================

DesktopWallpaperThumbCache::DesktopWallpaperThumbCache()
    : state_(std::make_shared<SharedState>()) {}

DesktopWallpaperThumbCache::~DesktopWallpaperThumbCache() {
    Shutdown();
}

void DesktopWallpaperThumbCache::Initialize(ThreadPool* thread_pool, EventBus* event_bus) {
    Shutdown();
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    state_ = std::make_shared<SharedState>();
}

void DesktopWallpaperThumbCache::Shutdown() noexcept {
    if (state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->alive = false;
        ++state_->request_seq;
        state_->has_pending = false;
        state_->pending_path.clear();
        state_->snapshot.reset();
    }
    thread_pool_ = nullptr;
    event_bus_ = nullptr;
}

void DesktopWallpaperThumbCache::RequestRefresh(
    WallpaperMode mode,
    std::wstring wallpaper_path,
    WallpaperFitMode fit_mode,
    ColorRgba fallback_color,
    HMONITOR primary_monitor) {
    if (!state_) {
        return;
    }

    if (mode == WallpaperMode::Image && wallpaper_path.empty()) {
        wallpaper_path = ThemeManager::QuerySystemDesktopWallpaperPath();
    }

    const uint32_t fallback_rgba = ThemeManager::PackColorRgbaToUint32(fallback_color);
    const MonitorOrientationAspect orient = QueryMonitorOrientationAspect(primary_monitor);
    const auto [main_w, main_h] = ComputeDesktopWallpaperMainThumbSize(orient.actual_aspect);
    const bool is_portrait = orient.is_portrait;

    const bool is_solid = (mode == WallpaperMode::Solid || wallpaper_path.empty());
    const WallpaperMode eff_mode = is_solid ? WallpaperMode::Solid : WallpaperMode::Image;
    if (is_solid) {
        wallpaper_path.clear();
    }

    uint64_t seq = 0;
    uint64_t solid_notify_gen = 0;

    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->alive) {
            return;
        }

        const auto& cur = state_->snapshot;
        if (is_solid) {
            if (!state_->has_pending && cur &&
                cur->mode == WallpaperMode::Solid &&
                cur->fallback_solid_rgba == fallback_rgba) {
                return;
            }
            ++state_->request_seq;
            state_->has_pending = false;
            state_->pending_path.clear();
            auto snap = std::make_shared<CachedDesktopWallpaperThumb>();
            snap->generation = ++state_->published_generation;
            snap->mode = WallpaperMode::Solid;
            snap->fit_mode = fit_mode;
            snap->fallback_solid_rgba = fallback_rgba;
            snap->fallback_solid_color = fallback_color;
            snap->is_portrait = is_portrait;
            state_->snapshot = std::move(snap);
            solid_notify_gen = state_->published_generation;
        } else {
            if (state_->has_pending &&
                state_->pending_mode == eff_mode &&
                state_->pending_fit_mode == fit_mode &&
                state_->pending_fallback_rgba == fallback_rgba &&
                state_->pending_main_w == main_w &&
                state_->pending_main_h == main_h &&
                EqualsIgnoreCase(state_->pending_path, wallpaper_path)) {
                return;
            }
            if (!state_->has_pending && cur &&
                !cur->failed &&
                cur->mode == eff_mode &&
                cur->fit_mode == fit_mode &&
                cur->fallback_solid_rgba == fallback_rgba &&
                cur->main_w == main_w &&
                cur->main_h == main_h &&
                !cur->main_pixels.empty() &&
                !cur->bg_pixels.empty() &&
                EqualsIgnoreCase(cur->path, wallpaper_path)) {
                return;
            }

            seq = ++state_->request_seq;
            state_->has_pending = true;
            state_->pending_mode = eff_mode;
            state_->pending_fit_mode = fit_mode;
            state_->pending_fallback_rgba = fallback_rgba;
            state_->pending_main_w = main_w;
            state_->pending_main_h = main_h;
            state_->pending_path = wallpaper_path;
        }
    }

    if (solid_notify_gen != 0u) {
        if (event_bus_ != nullptr) {
            const events::DesktopWallpaperThumbUpdatedEvent evt{solid_notify_gen};
            if (event_bus_->IsMainThread()) {
                event_bus_->Publish(evt);
            } else {
                event_bus_->PostToMainThread(evt);
            }
        }
        return;
    }

    if (thread_pool_ == nullptr) {
        // Without a ThreadPool (e.g. headless tool/test), do not block caller with disk WIC decode.
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->request_seq == seq) {
            state_->has_pending = false;
            state_->pending_path.clear();
        }
        return;
    }

    std::weak_ptr<SharedState> weak_state = state_;
    EventBus* bus = event_bus_;
    thread_pool_->SubmitMta(
        [weak_state,
         bus,
         seq,
         path = std::move(wallpaper_path),
         main_w,
         main_h,
         is_portrait,
         fit_mode,
         fallback_color,
         fallback_rgba]() mutable {
            auto next = std::make_shared<CachedDesktopWallpaperThumb>();
            next->mode = WallpaperMode::Image;
            next->fit_mode = fit_mode;
            next->fallback_solid_rgba = fallback_rgba;
            next->fallback_solid_color = fallback_color;
            next->path = path;
            next->is_portrait = is_portrait;

            const bool ok = DecodeWallpaperThumbAndBackdropPbgra(
                path,
                main_w,
                main_h,
                fit_mode,
                fallback_color,
                &next->main_pixels,
                &next->bg_pixels,
                &next->bg_w,
                &next->bg_h);
            if (ok && !next->main_pixels.empty() && !next->bg_pixels.empty()) {
                next->main_w = main_w;
                next->main_h = main_h;
                next->failed = false;
            } else {
                next->main_pixels.clear();
                next->main_w = 0u;
                next->main_h = 0u;
                next->bg_pixels.clear();
                next->bg_w = 0u;
                next->bg_h = 0u;
                next->failed = true;
            }

            uint64_t notify_gen = 0u;
            if (auto state = weak_state.lock()) {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->alive || state->request_seq != seq) {
                    return;
                }
                next->generation = ++state->published_generation;
                notify_gen = next->generation;
                state->has_pending = false;
                state->pending_path.clear();
                state->snapshot = std::move(next);
            } else {
                return;
            }

            if (bus != nullptr && notify_gen != 0u) {
                bus->PostToMainThread(events::DesktopWallpaperThumbUpdatedEvent{notify_gen});
            }
        });
}

void DesktopWallpaperThumbCache::RequestRefresh(
    const ResolvedTheme& theme,
    HMONITOR primary_monitor) {
    const MonitorOrientationAspect orient = QueryMonitorOrientationAspect(primary_monitor);
    const std::wstring& effective_path =
        (orient.is_portrait && !theme.portrait_wallpaper_path.empty())
            ? theme.portrait_wallpaper_path
            : theme.landscape_wallpaper_path;
    RequestRefresh(
        theme.wallpaper_mode,
        effective_path,
        theme.wallpaper_fit_mode,
        theme.fallback_solid_color,
        primary_monitor);
}

std::shared_ptr<const CachedDesktopWallpaperThumb> DesktopWallpaperThumbCache::GetSnapshot() const noexcept {
    if (!state_) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->snapshot;
}

bool DesktopWallpaperThumbCache::IsPendingFor(
    std::wstring_view path,
    uint32_t main_w,
    uint32_t main_h,
    WallpaperFitMode fit_mode,
    uint32_t fallback_solid_rgba) const noexcept {
    if (!state_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->alive &&
           state_->has_pending &&
           state_->pending_mode == WallpaperMode::Image &&
           state_->pending_fit_mode == fit_mode &&
           state_->pending_fallback_rgba == fallback_solid_rgba &&
           state_->pending_main_w == main_w &&
           state_->pending_main_h == main_h &&
           EqualsIgnoreCase(state_->pending_path, path);
}

bool DesktopWallpaperThumbCache::IsPendingForPath(std::wstring_view path) const noexcept {
    if (!state_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->alive &&
           state_->has_pending &&
           state_->pending_mode == WallpaperMode::Image &&
           EqualsIgnoreCase(state_->pending_path, path);
}

bool DesktopWallpaperThumbCache::IsPendingForPathAndOrientation(
    std::wstring_view path,
    bool is_portrait) const noexcept {
    if (!state_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->alive &&
           state_->has_pending &&
           state_->pending_mode == WallpaperMode::Image &&
           ((state_->pending_main_h > state_->pending_main_w) == is_portrait) &&
           EqualsIgnoreCase(state_->pending_path, path);
}

} // namespace liteshell::core
