#include "plugins/clipboard/clipboard/ImageCodecWic.h"

#include "common/Hash.h"
#include "os/system/GlobalMemoryGuard.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

namespace liteshell::plugins::clipboard {

using Microsoft::WRL::ComPtr;

namespace {

ComPtr<IWICImagingFactory> CreateWicFactoryInstance() {
    ComPtr<IWICImagingFactory> factory;
    ::CoCreateInstance(
        CLSID_WICImagingFactory2,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (!factory) {
        ::CoCreateInstance(
            CLSID_WICImagingFactory1,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory));
    }
    return factory;
}

IWICImagingFactory* ResolveFactory(
    IWICImagingFactory* cached_factory,
    ComPtr<IWICImagingFactory>& out_temp_holder) {
    if (cached_factory) {
        return cached_factory;
    }
    out_temp_holder = CreateWicFactoryInstance();
    return out_temp_holder.Get();
}

bool EncodeWicSourceToPngVector(
    IWICImagingFactory* factory,
    IWICBitmapSource* source,
    std::vector<uint8_t>& out_png,
    uint32_t& out_width,
    uint32_t& out_height) {
    if (!factory || !source) {
        return false;
    }

    UINT w = 0;
    UINT h = 0;
    if (FAILED(source->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxClipImageDim || h > kMaxClipImageDim) {
        return false;
    }
    if (!FitsWicBuffer(static_cast<size_t>(w) * static_cast<size_t>(h) * 4ULL)) {
        return false;
    }

    ComPtr<IWICBitmapSource> encode_source = source;
    WICPixelFormatGUID src_pixel_format = GUID_WICPixelFormatDontCare;
    if (FAILED(source->GetPixelFormat(&src_pixel_format)) ||
        !IsEqualGUID(src_pixel_format, GUID_WICPixelFormat32bppBGRA)) {
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) || !converter) {
            return false;
        }
        if (FAILED(converter->Initialize(
                source,
                GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0,
                WICBitmapPaletteTypeCustom))) {
            return false;
        }
        encode_source = converter;
    }

    ComPtr<IStream> mem_stream;
    if (FAILED(::CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) {
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || !encoder) {
        return false;
    }
    if (FAILED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame_encode;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(&frame_encode, &props)) || !frame_encode) {
        return false;
    }
    if (FAILED(frame_encode->Initialize(props.Get()))) {
        return false;
    }
    if (FAILED(frame_encode->SetSize(w, h))) {
        return false;
    }

    WICPixelFormatGUID target_format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame_encode->SetPixelFormat(&target_format))) {
        return false;
    }
    if (FAILED(frame_encode->WriteSource(encode_source.Get(), nullptr))) {
        return false;
    }
    if (FAILED(frame_encode->Commit()) || FAILED(encoder->Commit())) {
        return false;
    }

    STATSTG stat{};
    if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME)) ||
        stat.cbSize.QuadPart == 0 ||
        stat.cbSize.QuadPart > (std::numeric_limits<ULONG>::max)()) {
        return false;
    }

    const size_t png_bytes = static_cast<size_t>(stat.cbSize.QuadPart);
    LARGE_INTEGER seek_zero{};
    if (FAILED(mem_stream->Seek(seek_zero, STREAM_SEEK_SET, nullptr))) {
        return false;
    }

    try {
        out_png.resize(png_bytes);
    } catch (...) {
        return false;
    }

    ULONG bytes_read = 0;
    if (FAILED(mem_stream->Read(out_png.data(), static_cast<ULONG>(png_bytes), &bytes_read)) ||
        bytes_read != png_bytes) {
        out_png.clear();
        return false;
    }

    out_width = w;
    out_height = h;
    return true;
}

} // namespace

uint32_t ReadBigEndianU32(const uint8_t* ptr) noexcept {
    return (static_cast<uint32_t>(ptr[0]) << 24) |
           (static_cast<uint32_t>(ptr[1]) << 16) |
           (static_cast<uint32_t>(ptr[2]) << 8)  |
           static_cast<uint32_t>(ptr[3]);
}

bool ValidatePngAndFindActualSize(
    const uint8_t* data,
    size_t raw_size,
    size_t& out_actual_png_size,
    uint32_t& out_width,
    uint32_t& out_height) noexcept {
    if (!data || raw_size < 33 || !FitsWicBuffer(raw_size)) {
        return false;
    }

    static constexpr uint8_t kPngSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (std::memcmp(data, kPngSignature, 8) != 0) {
        return false;
    }

    if (ReadBigEndianU32(data + 8) != 13U || std::memcmp(data + 12, "IHDR", 4) != 0) {
        return false;
    }

    const uint32_t ihdr_w = ReadBigEndianU32(data + 16);
    const uint32_t ihdr_h = ReadBigEndianU32(data + 20);
    if (ihdr_w == 0 || ihdr_h == 0 || ihdr_w > kMaxClipImageDim || ihdr_h > kMaxClipImageDim) {
        return false;
    }
    if (!FitsWicBuffer(static_cast<size_t>(ihdr_w) * static_cast<size_t>(ihdr_h) * 4ULL)) {
        return false;
    }

    size_t actual_size = raw_size;
    bool found_iend = false;
    size_t pos = 8;
    while (pos + 12 <= raw_size) {
        const uint32_t chunk_len = ReadBigEndianU32(data + pos);
        const size_t next_pos = pos + 12ULL + static_cast<size_t>(chunk_len);
        if (next_pos > raw_size) {
            break;
        }
        if (std::memcmp(data + pos + 4, "IEND", 4) == 0) {
            actual_size = next_pos;
            found_iend = true;
            break;
        }
        pos = next_pos;
    }

    if (!found_iend) {
        return false;
    }

    out_actual_png_size = actual_size;
    out_width = ihdr_w;
    out_height = ihdr_h;
    return true;
}

bool ValidateDibHeaderAndRange(
    const uint8_t* base_ptr,
    size_t total_size,
    uint32_t& out_width,
    uint32_t& out_height,
    bool& out_is_top_down,
    uint16_t& out_bit_count,
    DWORD& out_compression,
    size_t& out_pixel_offset,
    size_t& out_src_stride,
    size_t& out_required_pixel_bytes) noexcept {
    if (!base_ptr || total_size < sizeof(BITMAPINFOHEADER)) {
        return false;
    }

    const auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(base_ptr);
    if (bih->biSize < sizeof(BITMAPINFOHEADER) || static_cast<size_t>(bih->biSize) > total_size) {
        return false;
    }

    const int64_t raw_w = static_cast<int64_t>(bih->biWidth);
    const int64_t raw_h = static_cast<int64_t>(bih->biHeight);
    if (raw_w <= 0 || raw_w > static_cast<int64_t>(kMaxClipImageDim) || raw_h == 0) {
        return false;
    }

    const bool is_top_down = (raw_h < 0);
    const int64_t abs_h = is_top_down ? -raw_h : raw_h;
    if (abs_h <= 0 || abs_h > static_cast<int64_t>(kMaxClipImageDim)) {
        return false;
    }

    const uint32_t width = static_cast<uint32_t>(raw_w);
    const uint32_t height = static_cast<uint32_t>(abs_h);
    if (!FitsWicBuffer(static_cast<size_t>(width) * static_cast<size_t>(height) * 4ULL)) {
        return false;
    }

    const uint16_t bit_count = bih->biBitCount;
    const DWORD compression = bih->biCompression;
    if (bit_count != 1 && bit_count != 4 && bit_count != 8 &&
        bit_count != 16 && bit_count != 24 && bit_count != 32) {
        return false;
    }
    if (compression != BI_RGB && compression != BI_BITFIELDS && compression != kBiAlphaBitfields) {
        return false;
    }

    const size_t rem_after_header = total_size - static_cast<size_t>(bih->biSize);
    DWORD palette_entries = bih->biClrUsed;
    if (palette_entries == 0 && bit_count <= 8) {
        palette_entries = 1u << bit_count;
    }
    if (palette_entries > 65536U || static_cast<size_t>(palette_entries) > (rem_after_header / sizeof(RGBQUAD))) {
        return false;
    }

    size_t color_table_bytes = static_cast<size_t>(palette_entries) * sizeof(RGBQUAD);
    if (bih->biSize == sizeof(BITMAPINFOHEADER) &&
        (compression == BI_BITFIELDS || compression == kBiAlphaBitfields)) {
        const size_t mask_bytes = (compression == kBiAlphaBitfields ? 4u : 3u) * sizeof(DWORD);
        if (mask_bytes > (rem_after_header - color_table_bytes)) {
            return false;
        }
        color_table_bytes += mask_bytes;
    }

    const size_t pixel_offset = static_cast<size_t>(bih->biSize) + color_table_bytes;
    if (pixel_offset >= total_size) {
        return false;
    }

    const size_t src_stride = ((static_cast<size_t>(width) * bit_count + 31ULL) / 32ULL) * 4ULL;
    if (src_stride == 0 || src_stride > ((total_size - pixel_offset) / static_cast<size_t>(height))) {
        return false;
    }
    const size_t required_pixel_bytes = src_stride * static_cast<size_t>(height);

    out_width = width;
    out_height = height;
    out_is_top_down = is_top_down;
    out_bit_count = bit_count;
    out_compression = compression;
    out_pixel_offset = pixel_offset;
    out_src_stride = src_stride;
    out_required_pixel_bytes = required_pixel_bytes;
    return true;
}

bool ImageCodecWic::EnsureWicFactory() {
    if (wic_factory_) {
        return true;
    }
    wic_factory_ = CreateWicFactoryInstance();
    return wic_factory_ != nullptr;
}

void ImageCodecWic::Reset() noexcept {
    wic_factory_.Reset();
}

bool ImageCodecWic::ReadImageDimensions(
    const void* data,
    size_t size,
    uint32_t& out_width,
    uint32_t& out_height,
    IWICImagingFactory* cached_factory) {
    if (!data || !FitsWicBuffer(size)) {
        return false;
    }

    ComPtr<IWICImagingFactory> temp_factory;
    IWICImagingFactory* factory = ResolveFactory(cached_factory, temp_factory);
    if (!factory) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || !stream) {
        return false;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(static_cast<const BYTE*>(data)),
            static_cast<DWORD>(size)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) || !decoder) {
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return false;
    }

    UINT w = 0;
    UINT h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxClipImageDim || h > kMaxClipImageDim) {
        return false;
    }

    out_width = w;
    out_height = h;
    return true;
}

bool ImageCodecWic::EncodeDibToPng(
    const void* dib_data,
    size_t dib_size,
    std::vector<uint8_t>& out_png,
    uint32_t& out_width,
    uint32_t& out_height,
    IWICImagingFactory* cached_factory) {
    const auto* base_ptr = static_cast<const uint8_t*>(dib_data);
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_top_down = false;
    uint16_t bit_count = 0;
    DWORD compression = 0;
    size_t pixel_offset = 0;
    size_t src_stride = 0;
    size_t required_pixel_bytes = 0;

    if (!ValidateDibHeaderAndRange(
            base_ptr,
            dib_size,
            width,
            height,
            is_top_down,
            bit_count,
            compression,
            pixel_offset,
            src_stride,
            required_pixel_bytes)) {
        return false;
    }

    ComPtr<IWICImagingFactory> temp_factory;
    IWICImagingFactory* factory = ResolveFactory(cached_factory, temp_factory);
    if (!factory) {
        return false;
    }

    const auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(base_ptr);
    const uint8_t* src_pixels = base_ptr + pixel_offset;

    // Fast direct WIC memory path for 32-bit DIB / DIBV5 (including custom BI_BITFIELDS masks)
    if (bit_count == 32) {
        uint32_t r_mask = 0x00FF0000U;
        uint32_t g_mask = 0x0000FF00U;
        uint32_t b_mask = 0x000000FFU;
        uint32_t a_mask = 0xFF000000U;

        if (compression == BI_BITFIELDS || compression == kBiAlphaBitfields) {
            if (bih->biSize >= sizeof(BITMAPV4HEADER)) {
                const auto* v4 = reinterpret_cast<const BITMAPV4HEADER*>(bih);
                r_mask = v4->bV4RedMask;
                g_mask = v4->bV4GreenMask;
                b_mask = v4->bV4BlueMask;
                a_mask = v4->bV4AlphaMask;
            } else if (compression == kBiAlphaBitfields &&
                       static_cast<size_t>(bih->biSize) + 4 * sizeof(DWORD) <= dib_size) {
                const auto* masks = reinterpret_cast<const DWORD*>(base_ptr + bih->biSize);
                r_mask = masks[0];
                g_mask = masks[1];
                b_mask = masks[2];
                a_mask = masks[3];
            } else if (static_cast<size_t>(bih->biSize) + 3 * sizeof(DWORD) <= dib_size) {
                const auto* masks = reinterpret_cast<const DWORD*>(base_ptr + bih->biSize);
                r_mask = masks[0];
                g_mask = masks[1];
                b_mask = masks[2];
                a_mask = 0U;
            }
        }

        const size_t dst_stride = static_cast<size_t>(width) * 4ULL;
        std::vector<uint8_t> top_down_bgra;
        try {
            top_down_bgra.resize(dst_stride * static_cast<size_t>(height));
        } catch (...) {
            return false;
        }

        bool has_nonzero_alpha = false;
        const bool is_standard_bgra =
            (r_mask == 0x00FF0000U) &&
            (g_mask == 0x0000FF00U) &&
            (b_mask == 0x000000FFU) &&
            (a_mask == 0xFF000000U || a_mask == 0U);

        auto extract_channel = [](uint32_t pixel, uint32_t mask) noexcept -> uint8_t {
            if (mask == 0) {
                return 0;
            }
            const int shift = std::countr_zero(mask);
            const uint32_t max_val = mask >> shift;
            const uint32_t val = (pixel & mask) >> shift;
            if (max_val == 0xFFU) {
                return static_cast<uint8_t>(val);
            }
            return static_cast<uint8_t>((static_cast<uint64_t>(val) * 255ULL + (max_val / 2ULL)) / max_val);
        };

        for (uint32_t y = 0; y < height; ++y) {
            const uint32_t src_y = is_top_down ? y : (height - 1U - y);
            const uint8_t* src_row = src_pixels + static_cast<size_t>(src_y) * src_stride;
            uint8_t* dst_row = top_down_bgra.data() + static_cast<size_t>(y) * dst_stride;

            if (is_standard_bgra) {
                std::memcpy(dst_row, src_row, dst_stride);
                if (a_mask != 0U && !has_nonzero_alpha) {
                    for (uint32_t x = 0; x < width; ++x) {
                        if (dst_row[x * 4 + 3] != 0) {
                            has_nonzero_alpha = true;
                            break;
                        }
                    }
                }
            } else {
                const auto* src_px = reinterpret_cast<const uint32_t*>(src_row);
                for (uint32_t x = 0; x < width; ++x) {
                    const uint32_t px = src_px[x];
                    const uint8_t a = a_mask ? extract_channel(px, a_mask) : 0xFFU;
                    dst_row[x * 4 + 0] = extract_channel(px, b_mask);
                    dst_row[x * 4 + 1] = extract_channel(px, g_mask);
                    dst_row[x * 4 + 2] = extract_channel(px, r_mask);
                    dst_row[x * 4 + 3] = a;
                    if (a != 0) {
                        has_nonzero_alpha = true;
                    }
                }
            }
        }

        if (!has_nonzero_alpha || ((compression == BI_BITFIELDS || compression == kBiAlphaBitfields) && a_mask == 0U)) {
            for (size_t i = 3; i < top_down_bgra.size(); i += 4) {
                top_down_bgra[i] = 0xFFU;
            }
        }

        ComPtr<IWICBitmap> wic_bitmap;
        if (FAILED(factory->CreateBitmapFromMemory(
                width,
                height,
                GUID_WICPixelFormat32bppBGRA,
                static_cast<UINT>(dst_stride),
                static_cast<UINT>(top_down_bgra.size()),
                top_down_bgra.data(),
                &wic_bitmap)) || !wic_bitmap) {
            return false;
        }

        return EncodeWicSourceToPngVector(factory, wic_bitmap.Get(), out_png, out_width, out_height);
    }

    // Fast direct WIC memory path for 24-bit BGR DIB
    if (bit_count == 24) {
        std::vector<uint8_t> top_down_bgr;
        try {
            top_down_bgr.resize(required_pixel_bytes);
        } catch (...) {
            return false;
        }
        for (uint32_t y = 0; y < height; ++y) {
            const uint32_t src_y = is_top_down ? y : (height - 1U - y);
            const uint8_t* src_row = src_pixels + static_cast<size_t>(src_y) * src_stride;
            uint8_t* dst_row = top_down_bgr.data() + static_cast<size_t>(y) * src_stride;
            std::memcpy(dst_row, src_row, src_stride);
        }

        ComPtr<IWICBitmap> wic_bitmap;
        if (FAILED(factory->CreateBitmapFromMemory(
                width,
                height,
                GUID_WICPixelFormat24bppBGR,
                static_cast<UINT>(src_stride),
                static_cast<UINT>(top_down_bgr.size()),
                top_down_bgr.data(),
                &wic_bitmap)) || !wic_bitmap) {
            return false;
        }

        return EncodeWicSourceToPngVector(factory, wic_bitmap.Get(), out_png, out_width, out_height);
    }

    // Fallback for 1/4/8/16-bit paletted DIBs via BMP header synthesis
    const size_t valid_dib_bytes = pixel_offset + required_pixel_bytes;
    if (valid_dib_bytes > (SIZE_MAX - sizeof(BITMAPFILEHEADER))) {
        return false;
    }
    const size_t bmp_total_size = sizeof(BITMAPFILEHEADER) + valid_dib_bytes;
    if (!FitsWicBuffer(bmp_total_size)) {
        return false;
    }

    std::vector<uint8_t> bmp_buffer;
    try {
        bmp_buffer.resize(bmp_total_size);
    } catch (...) {
        return false;
    }

    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42;
    bfh.bfSize = static_cast<DWORD>(bmp_total_size);
    bfh.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + pixel_offset);

    std::memcpy(bmp_buffer.data(), &bfh, sizeof(BITMAPFILEHEADER));
    std::memcpy(bmp_buffer.data() + sizeof(BITMAPFILEHEADER), base_ptr, valid_dib_bytes);

    return TranscodeMemoryToPng(bmp_buffer.data(), bmp_buffer.size(), out_png, out_width, out_height, 0, factory);
}

bool ImageCodecWic::EncodeBgraPixelsToPng(
    const uint8_t* bgra_pixels,
    size_t bgra_size,
    uint32_t width,
    uint32_t height,
    std::vector<uint8_t>& out_png,
    uint32_t& out_width,
    uint32_t& out_height,
    IWICImagingFactory* cached_factory) {
    if (!bgra_pixels || !FitsWicBuffer(bgra_size) ||
        width == 0 || height == 0 || width > kMaxClipImageDim || height > kMaxClipImageDim) {
        return false;
    }
    const size_t stride = static_cast<size_t>(width) * 4ULL;
    if (!FitsWicBuffer(stride * static_cast<size_t>(height)) ||
        bgra_size < stride * static_cast<size_t>(height)) {
        return false;
    }

    ComPtr<IWICImagingFactory> temp_factory;
    IWICImagingFactory* factory = ResolveFactory(cached_factory, temp_factory);
    if (!factory) {
        return false;
    }

    ComPtr<IWICBitmap> wic_bitmap;
    if (FAILED(factory->CreateBitmapFromMemory(
            width,
            height,
            GUID_WICPixelFormat32bppBGRA,
            static_cast<UINT>(stride),
            static_cast<UINT>(stride * static_cast<size_t>(height)),
            const_cast<BYTE*>(bgra_pixels),
            &wic_bitmap)) || !wic_bitmap) {
        return false;
    }

    return EncodeWicSourceToPngVector(factory, wic_bitmap.Get(), out_png, out_width, out_height);
}

bool ImageCodecWic::TranscodeMemoryToPng(
    const void* img_data,
    size_t img_size,
    std::vector<uint8_t>& out_png,
    uint32_t& out_width,
    uint32_t& out_height,
    uint32_t max_dimension,
    IWICImagingFactory* cached_factory) {
    if (!img_data || img_size < 8 || !FitsWicBuffer(img_size)) {
        return false;
    }

    ComPtr<IWICImagingFactory> temp_factory;
    IWICImagingFactory* factory = ResolveFactory(cached_factory, temp_factory);
    if (!factory) {
        return false;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || !stream) {
        return false;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(static_cast<const BYTE*>(img_data)),
            static_cast<DWORD>(img_size)))) {
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) || !decoder) {
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return false;
    }

    ComPtr<IWICBitmapSource> source_to_encode = frame;
    if (max_dimension > 0) {
        UINT orig_w = 0;
        UINT orig_h = 0;
        if (SUCCEEDED(frame->GetSize(&orig_w, &orig_h)) &&
            orig_w > 0 && orig_h > 0 &&
            (orig_w > max_dimension || orig_h > max_dimension)) {
            UINT target_w = orig_w;
            UINT target_h = orig_h;
            if (orig_w >= orig_h) {
                target_w = max_dimension;
                target_h = (std::max<UINT>)(1U, static_cast<UINT>((static_cast<uint64_t>(orig_h) * max_dimension) / orig_w));
            } else {
                target_h = max_dimension;
                target_w = (std::max<UINT>)(1U, static_cast<UINT>((static_cast<uint64_t>(orig_w) * max_dimension) / orig_h));
            }

            ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) && scaler &&
                SUCCEEDED(scaler->Initialize(frame.Get(), target_w, target_h, WICBitmapInterpolationModeFant))) {
                source_to_encode = scaler;
            }
        }
    }

    return EncodeWicSourceToPngVector(factory, source_to_encode.Get(), out_png, out_width, out_height);
}

HGLOBAL ImageCodecWic::DecodePngToDibGlobal(
    const void* png_data,
    size_t png_size,
    IWICImagingFactory* cached_factory) {
    if (!png_data || !FitsWicBuffer(png_size)) {
        return nullptr;
    }

    ComPtr<IWICImagingFactory> temp_factory;
    IWICImagingFactory* factory = ResolveFactory(cached_factory, temp_factory);
    if (!factory) {
        return nullptr;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream)) || !stream) {
        return nullptr;
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(static_cast<const BYTE*>(png_data)),
            static_cast<DWORD>(png_size)))) {
        return nullptr;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) || !decoder) {
        return nullptr;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return nullptr;
    }

    UINT w = 0;
    UINT h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > kMaxClipImageDim || h > kMaxClipImageDim) {
        return nullptr;
    }

    const size_t stride = static_cast<size_t>(w) * 4ULL;
    const size_t pixel_bytes = stride * static_cast<size_t>(h);
    if (!FitsWicBuffer(pixel_bytes)) {
        return nullptr;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) || !converter) {
        return nullptr;
    }
    if (FAILED(converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    std::vector<uint8_t> top_down_pixels;
    try {
        top_down_pixels.resize(pixel_bytes);
    } catch (...) {
        return nullptr;
    }

    if (FAILED(converter->CopyPixels(
            nullptr,
            static_cast<UINT>(stride),
            static_cast<UINT>(pixel_bytes),
            top_down_pixels.data()))) {
        return nullptr;
    }

    const size_t total_dib_bytes = sizeof(BITMAPINFOHEADER) + pixel_bytes;
    os::ScopedGlobalMem hmem(::GlobalAlloc(GMEM_MOVEABLE, total_dib_bytes));
    if (!hmem) {
        return nullptr;
    }

    {
        os::ScopedGlobalLock lock(hmem.Get());
        if (!lock) {
            return nullptr;
        }

        auto* bmi = static_cast<BITMAPINFOHEADER*>(lock.Get());
        std::memset(bmi, 0, sizeof(BITMAPINFOHEADER));
        bmi->biSize = sizeof(BITMAPINFOHEADER);
        bmi->biWidth = static_cast<LONG>(w);
        bmi->biHeight = static_cast<LONG>(h); // Positive height = standard bottom-up DIB
        bmi->biPlanes = 1;
        bmi->biBitCount = 32;
        bmi->biCompression = BI_RGB;
        bmi->biSizeImage = static_cast<DWORD>(pixel_bytes);

        uint8_t* dst_rows = static_cast<uint8_t*>(lock.Get()) + sizeof(BITMAPINFOHEADER);
        for (UINT y = 0; y < h; ++y) {
            const uint8_t* src_row = top_down_pixels.data() + static_cast<size_t>(h - 1U - y) * stride;
            std::memcpy(dst_rows + static_cast<size_t>(y) * stride, src_row, stride);
        }
    }

    return hmem.Release();
}

} // namespace liteshell::plugins::clipboard
