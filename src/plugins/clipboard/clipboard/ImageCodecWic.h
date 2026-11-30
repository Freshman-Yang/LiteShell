#pragma once

#include "os/pch.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace liteshell::plugins::clipboard {

inline constexpr uint32_t kMaxClipImageDim = 32768U;
inline constexpr uint32_t kRichTextThumbnailMaxDim = 800U;
inline constexpr DWORD kBiAlphaBitfields = 6U;

[[nodiscard]] uint32_t ReadBigEndianU32(const uint8_t* ptr) noexcept;

// Validates PNG signature + IHDR dimensions (1..32768) and locates exact IEND chunk end
// so padded HGLOBAL buffers are cleanly truncated to valid PNG bytes.
[[nodiscard]] bool ValidatePngAndFindActualSize(
    const uint8_t* data,
    size_t raw_size,
    size_t& out_actual_png_size,
    uint32_t& out_width,
    uint32_t& out_height) noexcept;

[[nodiscard]] bool ValidateDibHeaderAndRange(
    const uint8_t* base_ptr,
    size_t total_size,
    uint32_t& out_width,
    uint32_t& out_height,
    bool& out_is_top_down,
    uint16_t& out_bit_count,
    DWORD& out_compression,
    size_t& out_pixel_offset,
    size_t& out_src_stride,
    size_t& out_required_pixel_bytes) noexcept;

class ImageCodecWic {
public:
    ImageCodecWic() = default;
    ~ImageCodecWic() = default;

    bool EnsureWicFactory();
    void Reset() noexcept;

    // Validates PNG/image bytes in memory and extracts pixel dimensions without full decode.
    static bool ReadImageDimensions(
        const void* data,
        size_t size,
        uint32_t& out_width,
        uint32_t& out_height,
        IWICImagingFactory* cached_factory = nullptr);

    // Encodes raw CF_DIB or CF_DIBV5 memory buffer into PNG bytes (supports custom BI_BITFIELDS masks,
    // 24/32-bit zero-copy WIC wrapping, all-zero alpha fixup, and 1/4/8/16-bit paletted fallback).
    static bool EncodeDibToPng(
        const void* dib_data,
        size_t dib_size,
        std::vector<uint8_t>& out_png,
        uint32_t& out_width,
        uint32_t& out_height,
        IWICImagingFactory* cached_factory = nullptr);

    // Encodes top-down 32-bit BGRA pixels (e.g. extracted from CF_BITMAP HBITMAP) into PNG bytes.
    static bool EncodeBgraPixelsToPng(
        const uint8_t* bgra_pixels,
        size_t bgra_size,
        uint32_t width,
        uint32_t height,
        std::vector<uint8_t>& out_png,
        uint32_t& out_width,
        uint32_t& out_height,
        IWICImagingFactory* cached_factory = nullptr);

    // Transcodes arbitrary image bytes (PNG/JPEG/BMP/GIF/WebP/ICO/TIFF) from memory into PNG bytes,
    // with optional in-pipeline WIC Fant downscaling when max_dimension > 0.
    static bool TranscodeMemoryToPng(
        const void* img_data,
        size_t img_size,
        std::vector<uint8_t>& out_png,
        uint32_t& out_width,
        uint32_t& out_height,
        uint32_t max_dimension = 0,
        IWICImagingFactory* cached_factory = nullptr);

    // Decodes PNG bytes into a newly allocated CF_DIB HGLOBAL (32-bit BGRA bottom-up BITMAPINFOHEADER).
    static HGLOBAL DecodePngToDibGlobal(
        const void* png_data,
        size_t png_size,
        IWICImagingFactory* cached_factory = nullptr);

    [[nodiscard]] IWICImagingFactory* GetFactory() const noexcept { return wic_factory_.Get(); }

private:
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory_;
};

} // namespace liteshell::plugins::clipboard
