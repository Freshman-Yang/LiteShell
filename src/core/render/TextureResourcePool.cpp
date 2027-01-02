#include "os/pch.h"
#include "core/render/TextureResourcePool.h"

namespace liteshell::core {

using Microsoft::WRL::ComPtr;

namespace {

[[nodiscard]] Result<CpuBitmapData> DecodeWicDecoderFrameToCpuPixels(
    IWICImagingFactory* wic_factory,
    IWICBitmapDecoder* decoder,
    uint32_t target_width_px,
    uint32_t target_height_px) {
    if (wic_factory == nullptr || decoder == nullptr) {
        return Result<CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Null WIC factory or decoder");
    }

    UINT frame_count = 0;
    if (FAILED(decoder->GetFrameCount(&frame_count)) || frame_count == 0) {
        return Result<CpuBitmapData>::Err(ErrorCode::ComError, L"WIC image has no frames");
    }

    // For multi-frame ICO files, pick the frame closest to (and preferably >=) target size.
    UINT selected_frame_idx = 0;
    if (frame_count > 1 && (target_width_px > 0 || target_height_px > 0)) {
        const uint32_t desired = (std::max)(target_width_px, target_height_px);
        uint32_t best_diff = (std::numeric_limits<uint32_t>::max)();
        bool found_ge = false;

        for (UINT i = 0; i < frame_count; ++i) {
            ComPtr<IWICBitmapFrameDecode> candidate;
            UINT fw = 0;
            UINT fh = 0;
            if (SUCCEEDED(decoder->GetFrame(i, &candidate)) && candidate &&
                SUCCEEDED(candidate->GetSize(&fw, &fh))) {
                const uint32_t dim = (std::max)(fw, fh);
                if (dim >= desired) {
                    const uint32_t diff = dim - desired;
                    if (!found_ge || diff < best_diff) {
                        found_ge = true;
                        best_diff = diff;
                        selected_frame_idx = i;
                    }
                } else if (!found_ge) {
                    const uint32_t diff = desired - dim;
                    if (diff < best_diff) {
                        best_diff = diff;
                        selected_frame_idx = i;
                    }
                }
            }
        }
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = decoder->GetFrame(selected_frame_idx, &frame);
    if (FAILED(hr) || !frame) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"IWICBitmapDecoder::GetFrame failed", static_cast<int32_t>(hr));
    }

    UINT src_width = 0;
    UINT src_height = 0;
    hr = frame->GetSize(&src_width, &src_height);
    if (FAILED(hr) || src_width == 0 || src_height == 0) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"IWICBitmapFrameDecode::GetSize failed", static_cast<int32_t>(hr));
    }

    // Security & OOM guard against malformed huge image header bombs (e.g. 65535x65535 PNG/GIF):
    // cap source header to 16384x16384 and <= 64 MP (compatible with 8K/10K photography wallpapers).
    constexpr uint32_t kMaxWicSourceDimension = 16384u;
    constexpr uint64_t kMaxWicSourceTotalPixels = 64ULL * 1024ULL * 1024ULL;
    constexpr uint32_t kDefaultMaxDecodedDimension = 4096u;

    const uint64_t src_total_pixels =
        static_cast<uint64_t>(src_width) * static_cast<uint64_t>(src_height);
    if (src_width > kMaxWicSourceDimension ||
        src_height > kMaxWicSourceDimension ||
        src_total_pixels == 0 ||
        src_total_pixels > kMaxWicSourceTotalPixels) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::InvalidArgument,
            L"Image source dimensions exceed 16384px / 64MP safety limit");
    }

    uint32_t out_width = src_width;
    uint32_t out_height = src_height;

    const uint32_t clamped_target_w = (std::min)(target_width_px, kMaxWicSourceDimension);
    const uint32_t clamped_target_h = (std::min)(target_height_px, kMaxWicSourceDimension);

    if (clamped_target_w > 0 && clamped_target_h > 0) {
        // Downscale-only aspect-fit within target bounds (never waste RAM upscaling on CPU).
        const double scale_x = static_cast<double>(clamped_target_w) / static_cast<double>(src_width);
        const double scale_y = static_cast<double>(clamped_target_h) / static_cast<double>(src_height);
        const double scale = (std::min)(1.0, (std::min)(scale_x, scale_y));
        out_width = (std::max)(1u, static_cast<uint32_t>(std::lround(src_width * scale)));
        out_height = (std::max)(1u, static_cast<uint32_t>(std::lround(src_height * scale)));
    } else if (clamped_target_w > 0) {
        const double scale =
            (std::min)(1.0, static_cast<double>(clamped_target_w) / static_cast<double>(src_width));
        out_width = (std::max)(1u, static_cast<uint32_t>(std::lround(src_width * scale)));
        out_height = (std::max)(1u, static_cast<uint32_t>(std::lround(src_height * scale)));
    } else if (clamped_target_h > 0) {
        const double scale =
            (std::min)(1.0, static_cast<double>(clamped_target_h) / static_cast<double>(src_height));
        out_width = (std::max)(1u, static_cast<uint32_t>(std::lround(src_width * scale)));
        out_height = (std::max)(1u, static_cast<uint32_t>(std::lround(src_height * scale)));
    } else if (src_width > kDefaultMaxDecodedDimension || src_height > kDefaultMaxDecodedDimension) {
        // Unspecified target size: proportionally cap max edge at 4096px.
        const double scale_x =
            static_cast<double>(kDefaultMaxDecodedDimension) / static_cast<double>(src_width);
        const double scale_y =
            static_cast<double>(kDefaultMaxDecodedDimension) / static_cast<double>(src_height);
        const double scale = (std::min)(scale_x, scale_y);
        out_width = (std::max)(1u, static_cast<uint32_t>(std::lround(src_width * scale)));
        out_height = (std::max)(1u, static_cast<uint32_t>(std::lround(src_height * scale)));
    }

    ComPtr<IWICBitmapSource> final_source;

    if (out_width != src_width || out_height != src_height) {
        // Preferred fast path: attach IWICBitmapScaler directly to IWICBitmapFrameDecode BEFORE
        // format conversion so WIC JPEG/HEIF decoders perform native DCT decode-time downsampling.
        ComPtr<IWICBitmapScaler> pre_scaler;
        ComPtr<IWICFormatConverter> post_converter;
        if (SUCCEEDED(wic_factory->CreateBitmapScaler(&pre_scaler)) && pre_scaler &&
            SUCCEEDED(pre_scaler->Initialize(
                frame.Get(), out_width, out_height, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(wic_factory->CreateFormatConverter(&post_converter)) && post_converter &&
            SUCCEEDED(post_converter->Initialize(
                pre_scaler.Get(),
                GUID_WICPixelFormat32bppPBGRA,
                WICBitmapDitherTypeNone,
                nullptr,
                0.0f,
                WICBitmapPaletteTypeMedianCut))) {
            final_source = post_converter;
        } else {
            // Fallback for paletted/indexed frames: convert format first, then downscale.
            ComPtr<IWICFormatConverter> converter;
            if (FAILED(wic_factory->CreateFormatConverter(&converter)) || !converter ||
                FAILED(converter->Initialize(
                    frame.Get(),
                    GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone,
                    nullptr,
                    0.0f,
                    WICBitmapPaletteTypeMedianCut))) {
                return Result<CpuBitmapData>::Err(
                    ErrorCode::ComError, L"IWICFormatConverter::Initialize failed");
            }

            ComPtr<IWICBitmapScaler> post_scaler;
            if (SUCCEEDED(wic_factory->CreateBitmapScaler(&post_scaler)) && post_scaler &&
                SUCCEEDED(post_scaler->Initialize(
                    converter.Get(), out_width, out_height, WICBitmapInterpolationModeFant))) {
                final_source = post_scaler;
            } else {
                return Result<CpuBitmapData>::Err(
                    ErrorCode::ComError, L"IWICBitmapScaler::Initialize failed");
            }
        }
    } else {
        ComPtr<IWICFormatConverter> converter;
        hr = wic_factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) {
            return Result<CpuBitmapData>::Err(
                ErrorCode::ComError, L"CreateFormatConverter failed", static_cast<int32_t>(hr));
        }

        hr = converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0f,
            WICBitmapPaletteTypeMedianCut);
        if (FAILED(hr)) {
            return Result<CpuBitmapData>::Err(
                ErrorCode::ComError, L"IWICFormatConverter::Initialize failed", static_cast<int32_t>(hr));
        }
        final_source = converter;
    }

    const uint64_t stride64 = static_cast<uint64_t>(out_width) * 4ULL;
    const uint64_t total_bytes64 = stride64 * static_cast<uint64_t>(out_height);
    if (stride64 > (std::numeric_limits<uint32_t>::max)() ||
        total_bytes64 > (std::numeric_limits<size_t>::max)() ||
        !FitsWicBuffer(static_cast<size_t>(total_bytes64))) {
        return Result<CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Decoded image buffer exceeds UINT max");
    }

    const auto stride = static_cast<uint32_t>(stride64);
    const auto total_bytes = static_cast<size_t>(total_bytes64);

    CpuBitmapData result{};
    result.width = out_width;
    result.height = out_height;
    result.stride = stride;
    result.pixels_pbgra.resize(total_bytes);

    hr = final_source->CopyPixels(
        nullptr,
        stride,
        static_cast<UINT>(total_bytes),
        result.pixels_pbgra.data());
    if (FAILED(hr)) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"IWICBitmapSource::CopyPixels failed", static_cast<int32_t>(hr));
    }

    return Result<CpuBitmapData>::Ok(std::move(result));
}

} // namespace

TextureResourcePool::TextureResourcePool() = default;

TextureResourcePool::~TextureResourcePool() {
    Shutdown();
}

bool TextureResourcePool::Initialize(
    RenderEngine* render_engine,
    ThreadPool* thread_pool,
    EventBus* event_bus,
    size_t max_dynamic_items,
    size_t max_dynamic_bytes) {
    Shutdown();

    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return false;
    }

    render_engine_ = render_engine;
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    async_lifetime_ = std::make_shared<AsyncLifetime>();

    {
        std::unique_lock lock(pool_mutex_);
        max_dynamic_items_ = (std::max)(static_cast<size_t>(16), max_dynamic_items);
        max_dynamic_bytes_ = (std::max)(static_cast<size_t>(4ULL * 1024ULL * 1024ULL), max_dynamic_bytes);
    }

    if (!CreatePlaceholderBitmap()) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
        render_engine_ = nullptr;
        thread_pool_ = nullptr;
        event_bus_ = nullptr;
        return false;
    }

    if (event_bus_ != nullptr) {
        device_recovered_sub_ = event_bus_->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent& ev) {
                this->OnDeviceLostRecovered(ev.deviceGenerationId);
            });
        pinned_changed_sub_ = event_bus_->SubscribeScoped<events::PinnedItemsChangedEvent>(
            [this](const events::PinnedItemsChangedEvent&) {
                this->ClearFailedFileCache();
            });
    } else {
        engine_listener_id_ = render_engine_->AddDeviceRecoveredListener(
            [this](uint64_t gen_id) {
                this->OnDeviceLostRecovered(gen_id);
            });
    }

    pool_generation_token_.fetch_add(1, std::memory_order_acq_rel);
    initialized_.store(true, std::memory_order_release);
    return true;
}

void TextureResourcePool::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);
    pool_generation_token_.fetch_add(1, std::memory_order_acq_rel);
    if (async_lifetime_) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
    }

    device_recovered_sub_.Reset();
    pinned_changed_sub_.Reset();
    if (render_engine_ != nullptr && engine_listener_id_ != 0) {
        render_engine_->RemoveDeviceRecoveredListener(engine_listener_id_);
        engine_listener_id_ = 0;
    }

    {
        std::lock_guard lock(in_flight_mutex_);
        in_flight_requests_.clear();
        failed_file_keys_.clear();
    }

    {
        std::unique_lock lock(pool_mutex_);
        placeholder_bitmap_.Reset();
        placeholder_gen_id_ = 0;
        pinned_pool_.clear();
        pin_ref_counts_.clear();
        pinned_total_bytes_ = 0;
        shared_type_order_.clear();
        shared_type_pool_.clear();
        shared_type_total_bytes_ = 0;
        lru_order_.clear();
        dynamic_pool_.clear();
        dynamic_total_bytes_ = 0;
        app_icon_lru_order_.clear();
        app_icon_pool_.clear();
        app_icon_total_bytes_ = 0;
    }

    event_bus_ = nullptr;
    thread_pool_ = nullptr;
    render_engine_ = nullptr;
}

bool TextureResourcePool::CreatePlaceholderBitmap() {
    if (render_engine_ == nullptr || !render_engine_->IsInitialized()) {
        return false;
    }

    // Create a subtle 16x16 rounded translucent placeholder icon in premultiplied BGRA.
    constexpr uint32_t kSize = 16;
    constexpr uint32_t kStride = kSize * 4;
    std::array<uint8_t, kStride * kSize> pixels{};

    for (uint32_t y = 2; y < kSize - 2; ++y) {
        for (uint32_t x = 2; x < kSize - 2; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kSize + x) * 4;
            const bool is_border = (x == 2 || x == kSize - 3 || y == 2 || y == kSize - 3);
            const uint8_t alpha = is_border ? 48u : 22u;
            const uint8_t premul_gray = static_cast<uint8_t>((200u * alpha) / 255u);
            pixels[idx + 0] = premul_gray; // B
            pixels[idx + 1] = premul_gray; // G
            pixels[idx + 2] = premul_gray; // R
            pixels[idx + 3] = alpha;       // A
        }
    }

    uint64_t created_gen_id = 0;
    auto bmp_res = render_engine_->CreateBitmapFromMemory(
        kSize,
        kSize,
        kStride,
        pixels.data(),
        static_cast<float>(kDefaultSystemDpi),
        static_cast<float>(kDefaultSystemDpi),
        &created_gen_id);
    if (!bmp_res || created_gen_id == 0) {
        return false;
    }

    std::unique_lock lock(pool_mutex_);
    if (created_gen_id != render_engine_->GetDeviceGenerationId()) {
        return false;
    }
    placeholder_bitmap_ = std::move(bmp_res.Value());
    placeholder_gen_id_ = created_gen_id;
    return placeholder_bitmap_ != nullptr;
}

uint64_t TextureResourcePool::ComputeTextureKey(
    std::wstring_view identifier_or_path,
    uint32_t target_size_px) noexcept {
    uint64_t hash = HashNormalizedPathFnv1a64(identifier_or_path);
    hash ^= static_cast<uint64_t>(target_size_px);
    hash *= kFnv1aPrime64;
    return hash;
}

ID2D1Bitmap1* TextureResourcePool::GetPlaceholderBitmap() const noexcept {
    if (render_engine_ == nullptr) {
        return nullptr;
    }
    const uint64_t active_gen = render_engine_->GetDeviceGenerationId();
    std::shared_lock lock(pool_mutex_);
    if (placeholder_bitmap_ && placeholder_gen_id_ == active_gen) {
        return placeholder_bitmap_.Get();
    }
    return nullptr;
}

ID2D1Bitmap1* TextureResourcePool::FindTexture(uint64_t key_hash) {
    if (key_hash == 0 || render_engine_ == nullptr) {
        return nullptr;
    }

    const uint64_t active_gen = render_engine_->GetDeviceGenerationId();

    // Fast path: check Pinned Pool & SharedTypeIcon Pool under shared lock (zero write contention)
    {
        std::shared_lock lock(pool_mutex_);
        auto pinned_it = pinned_pool_.find(key_hash);
        if (pinned_it != pinned_pool_.end() &&
            pinned_it->second.bitmap &&
            pinned_it->second.bitmap_gen_id == active_gen) {
            return pinned_it->second.bitmap.Get();
        }
        auto shared_it = shared_type_pool_.find(key_hash);
        if (shared_it != shared_type_pool_.end() &&
            shared_it->second.bitmap &&
            shared_it->second.bitmap_gen_id == active_gen) {
            return shared_it->second.bitmap.Get();
        }
        if (app_icon_pool_.find(key_hash) == app_icon_pool_.end() &&
            dynamic_pool_.find(key_hash) == dynamic_pool_.end()) {
            return nullptr;
        }
    }

    // LRU hit (AppIconLru or DynamicLru): promote to MRU front under exclusive lock
    std::unique_lock lock(pool_mutex_);
    auto pinned_it = pinned_pool_.find(key_hash);
    if (pinned_it != pinned_pool_.end() &&
        pinned_it->second.bitmap &&
        pinned_it->second.bitmap_gen_id == active_gen) {
        return pinned_it->second.bitmap.Get();
    }

    auto app_it = app_icon_pool_.find(key_hash);
    if (app_it != app_icon_pool_.end()) {
        if (app_it->second.bitmap && app_it->second.bitmap_gen_id == active_gen) {
            app_icon_lru_order_.splice(
                app_icon_lru_order_.begin(), app_icon_lru_order_, app_it->second.lru_iterator);
            return app_it->second.bitmap.Get();
        }
        app_icon_total_bytes_ = (app_icon_total_bytes_ >= app_it->second.byte_size)
                                    ? (app_icon_total_bytes_ - app_it->second.byte_size)
                                    : 0;
        app_icon_lru_order_.erase(app_it->second.lru_iterator);
        app_icon_pool_.erase(app_it);
    }

    auto dyn_it = dynamic_pool_.find(key_hash);
    if (dyn_it != dynamic_pool_.end()) {
        if (dyn_it->second.bitmap && dyn_it->second.bitmap_gen_id == active_gen) {
            lru_order_.splice(lru_order_.begin(), lru_order_, dyn_it->second.lru_iterator);
            return dyn_it->second.bitmap.Get();
        }
        // Discard stale cross-device dynamic entry immediately
        dynamic_total_bytes_ = (dynamic_total_bytes_ >= dyn_it->second.byte_size)
                                   ? (dynamic_total_bytes_ - dyn_it->second.byte_size)
                                   : 0;
        lru_order_.erase(dyn_it->second.lru_iterator);
        dynamic_pool_.erase(dyn_it);
    }
    return nullptr;
}

ID2D1Bitmap1* TextureResourcePool::FindTexture(
    std::wstring_view key_str,
    uint32_t target_size_px) {
    return FindTexture(ComputeTextureKey(key_str, target_size_px));
}

ID2D1Bitmap1* TextureResourcePool::GetOrPlaceholder(uint64_t key_hash) {
    if (ID2D1Bitmap1* found = FindTexture(key_hash)) {
        return found;
    }
    return GetPlaceholderBitmap();
}

ID2D1Bitmap1* TextureResourcePool::PutTextureFromPixels(
    uint64_t key_hash,
    const CpuBitmapData& cpu_data,
    TextureCacheTier tier,
    bool retain_cpu_copy_for_recovery,
    std::filesystem::path source_path) {
    if (key_hash == 0 || !cpu_data.IsValid() || render_engine_ == nullptr) {
        return nullptr;
    }

    uint64_t created_gen_id = 0;
    auto bmp_res = render_engine_->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        cpu_data.stride,
        cpu_data.PixelData(),
        static_cast<float>(kDefaultSystemDpi),
        static_cast<float>(kDefaultSystemDpi),
        &created_gen_id);
    if (!bmp_res || !bmp_res.Value() || created_gen_id == 0) {
        return nullptr;
    }

    ComPtr<ID2D1Bitmap1> gpu_bitmap = std::move(bmp_res.Value());
    ID2D1Bitmap1* raw_ptr = gpu_bitmap.Get();
    const size_t byte_size = cpu_data.ByteSize();

    {
        std::lock_guard lock(in_flight_mutex_);
        failed_file_keys_.erase(key_hash);
    }

    std::unique_lock lock(pool_mutex_);

    // Reject stale cross-device bitmap if RenderEngine recovered between upload and lock acquisition.
    const uint64_t active_gen_id = render_engine_->GetDeviceGenerationId();
    if (created_gen_id != active_gen_id) {
        return nullptr;
    }

    if (tier == TextureCacheTier::Pinned) {
        // Remove from dynamic / app-icon pools if previously stored there
        auto app_it = app_icon_pool_.find(key_hash);
        if (app_it != app_icon_pool_.end()) {
            if (source_path.empty() && !app_it->second.source_path.empty()) {
                source_path = std::move(app_it->second.source_path);
            }
            app_icon_total_bytes_ = (app_icon_total_bytes_ >= app_it->second.byte_size)
                                        ? (app_icon_total_bytes_ - app_it->second.byte_size)
                                        : 0;
            app_icon_lru_order_.erase(app_it->second.lru_iterator);
            app_icon_pool_.erase(app_it);
        }
        auto dyn_it = dynamic_pool_.find(key_hash);
        if (dyn_it != dynamic_pool_.end()) {
            if (source_path.empty() && !dyn_it->second.source_path.empty()) {
                source_path = std::move(dyn_it->second.source_path);
            }
            dynamic_total_bytes_ = (dynamic_total_bytes_ >= dyn_it->second.byte_size)
                                       ? (dynamic_total_bytes_ - dyn_it->second.byte_size)
                                       : 0;
            lru_order_.erase(dyn_it->second.lru_iterator);
            dynamic_pool_.erase(dyn_it);
        }

        auto old_it = pinned_pool_.find(key_hash);
        if (old_it != pinned_pool_.end()) {
            if (source_path.empty() && !old_it->second.source_path.empty()) {
                source_path = std::move(old_it->second.source_path);
            }
            pinned_total_bytes_ = (pinned_total_bytes_ >= old_it->second.byte_size)
                                      ? (pinned_total_bytes_ - old_it->second.byte_size)
                                      : 0;
        }

        PinnedEntry entry{};
        entry.key_hash = key_hash;
        entry.width = cpu_data.width;
        entry.height = cpu_data.height;
        entry.byte_size = byte_size;
        entry.bitmap_gen_id = created_gen_id;
        entry.bitmap = std::move(gpu_bitmap);
        if (retain_cpu_copy_for_recovery) {
            entry.retained_cpu_data = cpu_data;
        }
        entry.source_path = std::move(source_path);

        pinned_pool_[key_hash] = std::move(entry);
        pinned_total_bytes_ += byte_size;
        return raw_ptr;
    }

    if (tier == TextureCacheTier::SharedTypeIcon) {
        auto existing = shared_type_pool_.find(key_hash);
        if (existing != shared_type_pool_.end()) {
            shared_type_total_bytes_ = (shared_type_total_bytes_ >= existing->second.byte_size)
                                           ? (shared_type_total_bytes_ - existing->second.byte_size)
                                           : 0;
            existing->second.width = cpu_data.width;
            existing->second.height = cpu_data.height;
            existing->second.byte_size = byte_size;
            existing->second.bitmap_gen_id = created_gen_id;
            existing->second.bitmap = std::move(gpu_bitmap);
            shared_type_total_bytes_ += byte_size;
        } else {
            PinnedEntry entry{};
            entry.key_hash = key_hash;
            entry.width = cpu_data.width;
            entry.height = cpu_data.height;
            entry.byte_size = byte_size;
            entry.bitmap_gen_id = created_gen_id;
            entry.bitmap = std::move(gpu_bitmap);
            shared_type_order_.push_back(key_hash);
            shared_type_pool_.emplace(key_hash, std::move(entry));
            shared_type_total_bytes_ += byte_size;
            EvictSharedTypeIfNeededLocked();
        }
        return raw_ptr;
    }

    // If key is already in Pinned Pool, update Pinned Pool in-place instead of demoting
    auto pinned_it = pinned_pool_.find(key_hash);
    if (pinned_it != pinned_pool_.end()) {
        pinned_total_bytes_ = (pinned_total_bytes_ >= pinned_it->second.byte_size)
                                  ? (pinned_total_bytes_ - pinned_it->second.byte_size)
                                  : 0;
        pinned_it->second.width = cpu_data.width;
        pinned_it->second.height = cpu_data.height;
        pinned_it->second.byte_size = byte_size;
        pinned_it->second.bitmap_gen_id = created_gen_id;
        pinned_it->second.bitmap = std::move(gpu_bitmap);
        if (retain_cpu_copy_for_recovery) {
            pinned_it->second.retained_cpu_data = cpu_data;
        }
        if (!source_path.empty()) {
            pinned_it->second.source_path = std::move(source_path);
        }
        pinned_total_bytes_ += byte_size;
        return raw_ptr;
    }

    // If key is already in AppIcon LRU Pool, update it in-place (or move from DynamicLru when tier == AppIconLru)
    auto app_it = app_icon_pool_.find(key_hash);
    if (tier == TextureCacheTier::AppIconLru || app_it != app_icon_pool_.end()) {
        auto dyn_it = dynamic_pool_.find(key_hash);
        if (dyn_it != dynamic_pool_.end()) {
            if (source_path.empty() && !dyn_it->second.source_path.empty()) {
                source_path = std::move(dyn_it->second.source_path);
            }
            dynamic_total_bytes_ = (dynamic_total_bytes_ >= dyn_it->second.byte_size)
                                       ? (dynamic_total_bytes_ - dyn_it->second.byte_size)
                                       : 0;
            lru_order_.erase(dyn_it->second.lru_iterator);
            dynamic_pool_.erase(dyn_it);
        }

        if (app_it != app_icon_pool_.end()) {
            app_icon_total_bytes_ = (app_icon_total_bytes_ >= app_it->second.byte_size)
                                        ? (app_icon_total_bytes_ - app_it->second.byte_size)
                                        : 0;
            app_it->second.width = cpu_data.width;
            app_it->second.height = cpu_data.height;
            app_it->second.byte_size = byte_size;
            app_it->second.bitmap_gen_id = created_gen_id;
            app_it->second.bitmap = std::move(gpu_bitmap);
            if (!source_path.empty()) {
                app_it->second.source_path = std::move(source_path);
            }
            app_icon_total_bytes_ += byte_size;
            app_icon_lru_order_.splice(
                app_icon_lru_order_.begin(), app_icon_lru_order_, app_it->second.lru_iterator);
        } else {
            app_icon_lru_order_.push_front(key_hash);
            DynamicLruEntry entry{};
            entry.key_hash = key_hash;
            entry.width = cpu_data.width;
            entry.height = cpu_data.height;
            entry.byte_size = byte_size;
            entry.bitmap_gen_id = created_gen_id;
            entry.bitmap = std::move(gpu_bitmap);
            entry.source_path = std::move(source_path);
            entry.lru_iterator = app_icon_lru_order_.begin();
            app_icon_pool_.emplace(key_hash, std::move(entry));
            app_icon_total_bytes_ += byte_size;
        }

        EvictAppIconLruIfNeededLocked();
        return raw_ptr;
    }

    // Insert or update in Dynamic LRU Pool
    auto dyn_it = dynamic_pool_.find(key_hash);
    if (dyn_it != dynamic_pool_.end()) {
        dynamic_total_bytes_ = (dynamic_total_bytes_ >= dyn_it->second.byte_size)
                                   ? (dynamic_total_bytes_ - dyn_it->second.byte_size)
                                   : 0;
        dyn_it->second.width = cpu_data.width;
        dyn_it->second.height = cpu_data.height;
        dyn_it->second.byte_size = byte_size;
        dyn_it->second.bitmap_gen_id = created_gen_id;
        dyn_it->second.bitmap = std::move(gpu_bitmap);
        if (!source_path.empty()) {
            dyn_it->second.source_path = std::move(source_path);
        }
        dynamic_total_bytes_ += byte_size;
        lru_order_.splice(lru_order_.begin(), lru_order_, dyn_it->second.lru_iterator);
    } else {
        lru_order_.push_front(key_hash);
        DynamicLruEntry entry{};
        entry.key_hash = key_hash;
        entry.width = cpu_data.width;
        entry.height = cpu_data.height;
        entry.byte_size = byte_size;
        entry.bitmap_gen_id = created_gen_id;
        entry.bitmap = std::move(gpu_bitmap);
        entry.source_path = std::move(source_path);
        entry.lru_iterator = lru_order_.begin();
        dynamic_pool_.emplace(key_hash, std::move(entry));
        dynamic_total_bytes_ += byte_size;
    }

    EvictLruIfNeededLocked();
    return raw_ptr;
}

ID2D1Bitmap1* TextureResourcePool::PutTextureFromHIcon(
    uint64_t key_hash,
    HICON hicon,
    uint32_t target_size_px,
    TextureCacheTier tier) {
    auto cpu_res = ConvertHIconToCpuPixels(hicon, target_size_px);
    if (!cpu_res) {
        return nullptr;
    }
    return PutTextureFromPixels(
        key_hash,
        cpu_res.Value(),
        tier,
        false);
}

ID2D1Bitmap1* TextureResourcePool::RequestFileTextureAsync(
    uint64_t key_hash,
    const std::filesystem::path& file_path,
    uint32_t target_width_px,
    uint32_t target_height_px,
    TextureCacheTier tier,
    TextureReadyCallback on_ready) {
    if (key_hash == 0) {
        key_hash = ComputeTextureKey(file_path.native(), (std::max)(target_width_px, target_height_px));
    }

    if (ID2D1Bitmap1* existing = FindTexture(key_hash)) {
        if (tier == TextureCacheTier::Pinned) {
            (void)PromoteToPinned(key_hash);
        }
        return existing;
    }

    if (file_path.empty()) {
        return nullptr;
    }

    {
        std::lock_guard lock(in_flight_mutex_);
        if (failed_file_keys_.contains(key_hash)) {
            return nullptr;
        }
    }

    // Fallback to synchronous decode if no ThreadPool is attached
    if (thread_pool_ == nullptr || !thread_pool_->IsRunning()) {
        auto decoded = DecodeWicFileToCpuPixels(
            file_path,
            target_width_px,
            target_height_px,
            render_engine_ ? render_engine_->GetWicFactoryBase() : nullptr);
        if (decoded) {
            ID2D1Bitmap1* uploaded = PutTextureFromPixels(
                key_hash,
                decoded.Value(),
                tier,
                false,
                file_path);
            if (uploaded != nullptr) {
                if (on_ready) {
                    on_ready(key_hash, uploaded);
                }
                return uploaded;
            }
        }
        {
            std::lock_guard lock(in_flight_mutex_);
            failed_file_keys_.insert(key_hash);
        }
        if (on_ready) {
            on_ready(key_hash, nullptr);
        }
        return nullptr;
    }

    const uint64_t submit_device_gen =
        (render_engine_ != nullptr) ? render_engine_->GetDeviceGenerationId() : 0;

    // Deduplicate in-flight requests for the same key_hash
    {
        std::lock_guard lock(in_flight_mutex_);
        if (failed_file_keys_.contains(key_hash)) {
            return nullptr;
        }
        auto it = in_flight_requests_.find(key_hash);
        if (it != in_flight_requests_.end()) {
            if (tier == TextureCacheTier::Pinned) {
                it->second.tier = TextureCacheTier::Pinned;
            } else if (tier == TextureCacheTier::AppIconLru &&
                       it->second.tier == TextureCacheTier::DynamicLru) {
                it->second.tier = TextureCacheTier::AppIconLru;
            }
            it->second.submit_device_gen_id = submit_device_gen;
            if (on_ready) {
                it->second.callbacks.push_back(std::move(on_ready));
            }
            return nullptr;
        }

        InFlightRequest req{};
        req.tier = tier;
        req.submit_device_gen_id = submit_device_gen;
        req.source_path = file_path;
        if (on_ready) {
            req.callbacks.push_back(std::move(on_ready));
        }
        in_flight_requests_.emplace(key_hash, std::move(req));
    }

    const uint64_t token = pool_generation_token_.load(std::memory_order_acquire);
    std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    EventBus* bus = event_bus_;
    thread_pool_->SubmitUiMta(
        [this, lifetime, bus, token, submit_device_gen, key_hash, file_path, target_width_px, target_height_px]() {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                !initialized_.load(std::memory_order_acquire) ||
                pool_generation_token_.load(std::memory_order_acquire) != token) {
                return;
            }

            auto decoded = DecodeWicFileToCpuPixels(file_path, target_width_px, target_height_px);
            if (!lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }

            if (bus != nullptr) {
                bus->PostCallbackToMainThread(
                    [this, lifetime, token, submit_device_gen, key_hash, res = std::move(decoded)]() mutable {
                        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        this->CompleteAsyncDecodeOnMainThread(
                            token, submit_device_gen, key_hash, std::move(res));
                    });
            } else {
                this->CompleteAsyncDecodeOnMainThread(
                    token, submit_device_gen, key_hash, std::move(decoded));
            }
        });

    return nullptr;
}

ID2D1Bitmap1* TextureResourcePool::RequestFileTextureAsync(
    const std::filesystem::path& file_path,
    uint32_t target_size_px,
    TextureCacheTier tier,
    TextureReadyCallback on_ready) {
    const uint64_t key = ComputeTextureKey(file_path.native(), target_size_px);
    return RequestFileTextureAsync(
        key,
        file_path,
        target_size_px,
        target_size_px,
        tier,
        std::move(on_ready));
}

ID2D1Bitmap1* TextureResourcePool::RequestMemoryTextureAsync(
    uint64_t key_hash,
    std::vector<uint8_t> encoded_bytes,
    uint32_t target_width_px,
    uint32_t target_height_px,
    TextureCacheTier tier,
    TextureReadyCallback on_ready) {
    if (key_hash == 0 && !encoded_bytes.empty()) {
        key_hash = ComputeFnv1aHash(encoded_bytes.data(), encoded_bytes.size());
    }
    if (key_hash == 0) {
        return GetPlaceholderBitmap();
    }

    if (ID2D1Bitmap1* existing = FindTexture(key_hash)) {
        if (tier == TextureCacheTier::Pinned) {
            (void)PromoteToPinned(key_hash);
        }
        return existing;
    }

    if (!FitsWicBuffer(encoded_bytes.size())) {
        return GetPlaceholderBitmap();
    }

    if (thread_pool_ == nullptr || !thread_pool_->IsRunning()) {
        auto decoded = DecodeWicMemoryToCpuPixels(
            encoded_bytes.data(),
            encoded_bytes.size(),
            target_width_px,
            target_height_px,
            render_engine_ ? render_engine_->GetWicFactoryBase() : nullptr);
        if (decoded) {
            ID2D1Bitmap1* uploaded = PutTextureFromPixels(
                key_hash,
                decoded.Value(),
                tier,
                false);
            if (uploaded != nullptr) {
                if (on_ready) {
                    on_ready(key_hash, uploaded);
                }
                return uploaded;
            }
        }
        return GetPlaceholderBitmap();
    }

    const uint64_t submit_device_gen =
        (render_engine_ != nullptr) ? render_engine_->GetDeviceGenerationId() : 0;

    {
        std::lock_guard lock(in_flight_mutex_);
        auto it = in_flight_requests_.find(key_hash);
        if (it != in_flight_requests_.end()) {
            if (tier == TextureCacheTier::Pinned) {
                it->second.tier = TextureCacheTier::Pinned;
            } else if (tier == TextureCacheTier::AppIconLru &&
                       it->second.tier == TextureCacheTier::DynamicLru) {
                it->second.tier = TextureCacheTier::AppIconLru;
            }
            it->second.submit_device_gen_id = submit_device_gen;
            if (on_ready) {
                it->second.callbacks.push_back(std::move(on_ready));
            }
            return GetPlaceholderBitmap();
        }

        InFlightRequest req{};
        req.tier = tier;
        req.submit_device_gen_id = submit_device_gen;
        if (on_ready) {
            req.callbacks.push_back(std::move(on_ready));
        }
        in_flight_requests_.emplace(key_hash, std::move(req));
    }

    const uint64_t token = pool_generation_token_.load(std::memory_order_acquire);
    std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    EventBus* bus = event_bus_;
    thread_pool_->SubmitUiMta(
        [this,
         lifetime,
         bus,
         token,
         submit_device_gen,
         key_hash,
         bytes = std::move(encoded_bytes),
         target_width_px,
         target_height_px]() {
            if (!lifetime || !lifetime->alive.load(std::memory_order_acquire) ||
                !initialized_.load(std::memory_order_acquire) ||
                pool_generation_token_.load(std::memory_order_acquire) != token) {
                return;
            }

            auto decoded = DecodeWicMemoryToCpuPixels(
                bytes.data(),
                bytes.size(),
                target_width_px,
                target_height_px);
            if (!lifetime->alive.load(std::memory_order_acquire)) {
                return;
            }

            if (bus != nullptr) {
                bus->PostCallbackToMainThread(
                    [this, lifetime, token, submit_device_gen, key_hash, res = std::move(decoded)]() mutable {
                        if (!lifetime || !lifetime->alive.load(std::memory_order_acquire)) {
                            return;
                        }
                        this->CompleteAsyncDecodeOnMainThread(
                            token, submit_device_gen, key_hash, std::move(res));
                    });
            } else {
                this->CompleteAsyncDecodeOnMainThread(
                    token, submit_device_gen, key_hash, std::move(decoded));
            }
        });

    return GetPlaceholderBitmap();
}

void TextureResourcePool::RequestPinnedIconsBatchAsync(
    std::span<const std::pair<uint64_t, std::filesystem::path>> id_and_paths,
    uint32_t target_size_px,
    TextureReadyCallback on_each_ready) {
    for (const auto& [key_hash, path] : id_and_paths) {
        if (key_hash == 0 || path.empty()) {
            continue;
        }
        if (FindTexture(key_hash) != nullptr) {
            continue;
        }
        (void)RequestFileTextureAsync(
            key_hash,
            path,
            target_size_px,
            target_size_px,
            TextureCacheTier::Pinned,
            on_each_ready);
    }
}

void TextureResourcePool::CompleteAsyncDecodeOnMainThread(
    uint64_t generation_token,
    uint64_t submit_device_gen_id,
    uint64_t key_hash,
    Result<CpuBitmapData> decode_result) {
    if (!initialized_.load(std::memory_order_acquire) ||
        pool_generation_token_.load(std::memory_order_acquire) != generation_token ||
        render_engine_ == nullptr) {
        return;
    }

    InFlightRequest completed_req{};
    {
        std::lock_guard lock(in_flight_mutex_);
        auto it = in_flight_requests_.find(key_hash);
        if (it == in_flight_requests_.end()) {
            return;
        }
        completed_req = std::move(it->second);
        in_flight_requests_.erase(it);
    }

    if (!decode_result) {
        if (!completed_req.source_path.empty()) {
            std::lock_guard lock(in_flight_mutex_);
            if (failed_file_keys_.size() > 4096) {
                failed_file_keys_.clear();
            }
            failed_file_keys_.insert(key_hash);
        }
        for (const auto& cb : completed_req.callbacks) {
            if (cb) {
                try {
                    cb(key_hash, nullptr);
                } catch (...) {
                }
            }
        }
        return;
    }

    // Validate deviceGenerationId: if D2D device was lost & rebuilt while this decode was in flight,
    // discard stale DynamicLru requests & pre-reset callbacks so views never mix cross-device bitmaps.
    const uint64_t active_device_gen = render_engine_->GetDeviceGenerationId();
    const uint64_t effective_req_gen =
        (completed_req.submit_device_gen_id != 0) ? completed_req.submit_device_gen_id : submit_device_gen_id;

    if (effective_req_gen != active_device_gen &&
        completed_req.tier != TextureCacheTier::Pinned) {
        return;
    }

    ID2D1Bitmap1* uploaded = PutTextureFromPixels(
        key_hash,
        decode_result.Value(),
        completed_req.tier,
        false,
        std::move(completed_req.source_path));

    if (uploaded != nullptr && effective_req_gen == render_engine_->GetDeviceGenerationId()) {
        for (const auto& cb : completed_req.callbacks) {
            if (cb) {
                try {
                    cb(key_hash, uploaded);
                } catch (...) {
                }
            }
        }
    }
}

bool TextureResourcePool::PromoteToPinned(uint64_t key_hash) {
    std::unique_lock lock(pool_mutex_);
    if (pinned_pool_.find(key_hash) != pinned_pool_.end()) {
        return true;
    }

    if (auto app_it = app_icon_pool_.find(key_hash); app_it != app_icon_pool_.end()) {
        PinnedEntry pinned{};
        pinned.key_hash = key_hash;
        pinned.width = app_it->second.width;
        pinned.height = app_it->second.height;
        pinned.byte_size = app_it->second.byte_size;
        pinned.bitmap_gen_id = app_it->second.bitmap_gen_id;
        pinned.bitmap = std::move(app_it->second.bitmap);
        pinned.source_path = std::move(app_it->second.source_path);

        app_icon_total_bytes_ = (app_icon_total_bytes_ >= app_it->second.byte_size)
                                    ? (app_icon_total_bytes_ - app_it->second.byte_size)
                                    : 0;
        app_icon_lru_order_.erase(app_it->second.lru_iterator);
        app_icon_pool_.erase(app_it);

        pinned_total_bytes_ += pinned.byte_size;
        pinned_pool_.emplace(key_hash, std::move(pinned));
        return true;
    }

    auto dyn_it = dynamic_pool_.find(key_hash);
    if (dyn_it == dynamic_pool_.end()) {
        return false;
    }

    PinnedEntry pinned{};
    pinned.key_hash = key_hash;
    pinned.width = dyn_it->second.width;
    pinned.height = dyn_it->second.height;
    pinned.byte_size = dyn_it->second.byte_size;
    pinned.bitmap_gen_id = dyn_it->second.bitmap_gen_id;
    pinned.bitmap = std::move(dyn_it->second.bitmap);
    pinned.source_path = std::move(dyn_it->second.source_path);

    dynamic_total_bytes_ = (dynamic_total_bytes_ >= dyn_it->second.byte_size)
                               ? (dynamic_total_bytes_ - dyn_it->second.byte_size)
                               : 0;
    lru_order_.erase(dyn_it->second.lru_iterator);
    dynamic_pool_.erase(dyn_it);

    pinned_total_bytes_ += pinned.byte_size;
    pinned_pool_.emplace(key_hash, std::move(pinned));
    return true;
}

void TextureResourcePool::ClearFailedFileCache() noexcept {
    std::lock_guard lock(in_flight_mutex_);
    failed_file_keys_.clear();
}

void TextureResourcePool::InvalidateKey(uint64_t key_hash) noexcept {
    if (key_hash == 0) {
        return;
    }
    {
        std::lock_guard lock(in_flight_mutex_);
        in_flight_requests_.erase(key_hash);
        failed_file_keys_.erase(key_hash);
    }
    (void)UnpinTexture(key_hash, false);
    (void)EvictDynamic(key_hash);
    {
        std::unique_lock lock(pool_mutex_);
        if (auto shared_it = shared_type_pool_.find(key_hash); shared_it != shared_type_pool_.end()) {
            shared_type_total_bytes_ = (shared_type_total_bytes_ >= shared_it->second.byte_size)
                                           ? (shared_type_total_bytes_ - shared_it->second.byte_size)
                                           : 0;
            shared_type_pool_.erase(shared_it);
        }
        if (auto app_it = app_icon_pool_.find(key_hash); app_it != app_icon_pool_.end()) {
            app_icon_total_bytes_ = (app_icon_total_bytes_ >= app_it->second.byte_size)
                                        ? (app_icon_total_bytes_ - app_it->second.byte_size)
                                        : 0;
            app_icon_lru_order_.erase(app_it->second.lru_iterator);
            app_icon_pool_.erase(app_it);
        }
    }
}

void TextureResourcePool::InvalidateBySourcePath(const std::filesystem::path& source_path) noexcept {
    if (source_path.empty()) {
        return;
    }
    std::wstring target = source_path.lexically_normal().wstring();
    auto matches_path = [&target](const std::filesystem::path& candidate) noexcept -> bool {
        if (candidate.empty()) {
            return false;
        }
        const std::wstring norm = candidate.lexically_normal().wstring();
        return norm.size() == target.size() &&
               ::CompareStringOrdinal(
                   norm.c_str(), static_cast<int>(norm.size()),
                   target.c_str(), static_cast<int>(target.size()),
                   TRUE) == CSTR_EQUAL;
    };

    std::vector<uint64_t> evicted_keys;
    {
        std::unique_lock lock(pool_mutex_);
        for (auto it = pinned_pool_.begin(); it != pinned_pool_.end();) {
            if (matches_path(it->second.source_path)) {
                evicted_keys.push_back(it->first);
                pinned_total_bytes_ = (pinned_total_bytes_ >= it->second.byte_size)
                                          ? (pinned_total_bytes_ - it->second.byte_size)
                                          : 0;
                it = pinned_pool_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = dynamic_pool_.begin(); it != dynamic_pool_.end();) {
            if (matches_path(it->second.source_path)) {
                evicted_keys.push_back(it->first);
                dynamic_total_bytes_ = (dynamic_total_bytes_ >= it->second.byte_size)
                                           ? (dynamic_total_bytes_ - it->second.byte_size)
                                           : 0;
                lru_order_.erase(it->second.lru_iterator);
                it = dynamic_pool_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = app_icon_pool_.begin(); it != app_icon_pool_.end();) {
            if (matches_path(it->second.source_path)) {
                evicted_keys.push_back(it->first);
                app_icon_total_bytes_ = (app_icon_total_bytes_ >= it->second.byte_size)
                                            ? (app_icon_total_bytes_ - it->second.byte_size)
                                            : 0;
                app_icon_lru_order_.erase(it->second.lru_iterator);
                it = app_icon_pool_.erase(it);
            } else {
                ++it;
            }
        }
    }

    {
        std::lock_guard lock(in_flight_mutex_);
        for (uint64_t k : evicted_keys) {
            in_flight_requests_.erase(k);
            failed_file_keys_.erase(k);
        }
        for (auto it = in_flight_requests_.begin(); it != in_flight_requests_.end();) {
            if (matches_path(it->second.source_path)) {
                failed_file_keys_.erase(it->first);
                it = in_flight_requests_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool TextureResourcePool::UnpinTexture(uint64_t key_hash, bool move_to_dynamic) {
    {
        std::lock_guard lock(in_flight_mutex_);
        failed_file_keys_.erase(key_hash);
    }
    std::unique_lock lock(pool_mutex_);
    auto it = pinned_pool_.find(key_hash);
    if (it == pinned_pool_.end()) {
        return false;
    }

    PinnedEntry removed = std::move(it->second);
    pinned_total_bytes_ = (pinned_total_bytes_ >= removed.byte_size)
                              ? (pinned_total_bytes_ - removed.byte_size)
                              : 0;
    pinned_pool_.erase(it);

    if (move_to_dynamic && removed.bitmap) {
        lru_order_.push_front(key_hash);
        DynamicLruEntry dyn{};
        dyn.key_hash = key_hash;
        dyn.width = removed.width;
        dyn.height = removed.height;
        dyn.byte_size = removed.byte_size;
        dyn.bitmap_gen_id = removed.bitmap_gen_id;
        dyn.bitmap = std::move(removed.bitmap);
        dyn.source_path = std::move(removed.source_path);
        dyn.lru_iterator = lru_order_.begin();
        dynamic_pool_.emplace(key_hash, std::move(dyn));
        dynamic_total_bytes_ += removed.byte_size;
        EvictLruIfNeededLocked();
    }

    return true;
}

size_t TextureResourcePool::UnpinTextures(
    std::span<const uint64_t> key_hashes,
    bool move_to_dynamic) {
    if (key_hashes.empty()) {
        return 0;
    }

    {
        std::lock_guard lock(in_flight_mutex_);
        for (uint64_t key_hash : key_hashes) {
            if (key_hash != 0) {
                failed_file_keys_.erase(key_hash);
            }
        }
    }

    std::unique_lock lock(pool_mutex_);
    size_t unpinned_count = 0;
    bool moved_any = false;

    for (uint64_t key_hash : key_hashes) {
        if (key_hash == 0) {
            continue;
        }
        auto it = pinned_pool_.find(key_hash);
        if (it == pinned_pool_.end()) {
            continue;
        }

        PinnedEntry removed = std::move(it->second);
        pinned_total_bytes_ = (pinned_total_bytes_ >= removed.byte_size)
                                  ? (pinned_total_bytes_ - removed.byte_size)
                                  : 0;
        pinned_pool_.erase(it);
        ++unpinned_count;

        if (move_to_dynamic && removed.bitmap) {
            auto existing_dyn = dynamic_pool_.find(key_hash);
            if (existing_dyn != dynamic_pool_.end()) {
                dynamic_total_bytes_ = (dynamic_total_bytes_ >= existing_dyn->second.byte_size)
                                           ? (dynamic_total_bytes_ - existing_dyn->second.byte_size)
                                           : 0;
                lru_order_.erase(existing_dyn->second.lru_iterator);
                dynamic_pool_.erase(existing_dyn);
            }

            lru_order_.push_front(key_hash);
            DynamicLruEntry dyn{};
            dyn.key_hash = key_hash;
            dyn.width = removed.width;
            dyn.height = removed.height;
            dyn.byte_size = removed.byte_size;
            dyn.bitmap_gen_id = removed.bitmap_gen_id;
            dyn.bitmap = std::move(removed.bitmap);
            dyn.source_path = std::move(removed.source_path);
            dyn.lru_iterator = lru_order_.begin();
            dynamic_pool_.emplace(key_hash, std::move(dyn));
            dynamic_total_bytes_ += removed.byte_size;
            moved_any = true;
        }
    }

    if (moved_any) {
        EvictLruIfNeededLocked();
    }
    return unpinned_count;
}

void TextureResourcePool::AcquirePinRefs(std::span<const uint64_t> key_hashes) {
    if (key_hashes.empty()) {
        return;
    }
    std::unique_lock lock(pool_mutex_);
    const uint64_t active_gen = (render_engine_ != nullptr) ? render_engine_->GetDeviceGenerationId() : 0;
    for (uint64_t key_hash : key_hashes) {
        if (key_hash == 0) {
            continue;
        }
        ++pin_ref_counts_[key_hash];
        // Promote warm DynamicLru hit into Pinned Pool so back-and-forth page flips reuse bitmaps directly.
        if (pinned_pool_.find(key_hash) == pinned_pool_.end()) {
            auto dyn_it = dynamic_pool_.find(key_hash);
            if (dyn_it != dynamic_pool_.end() &&
                dyn_it->second.bitmap &&
                dyn_it->second.bitmap_gen_id == active_gen) {
                DynamicLruEntry promoted = std::move(dyn_it->second);
                dynamic_total_bytes_ = (dynamic_total_bytes_ >= promoted.byte_size)
                                           ? (dynamic_total_bytes_ - promoted.byte_size)
                                           : 0;
                lru_order_.erase(promoted.lru_iterator);
                dynamic_pool_.erase(dyn_it);

                PinnedEntry pin{};
                pin.key_hash = promoted.key_hash;
                pin.width = promoted.width;
                pin.height = promoted.height;
                pin.byte_size = promoted.byte_size;
                pin.bitmap_gen_id = promoted.bitmap_gen_id;
                pin.bitmap = std::move(promoted.bitmap);
                pin.source_path = std::move(promoted.source_path);
                pinned_total_bytes_ += pin.byte_size;
                pinned_pool_.emplace(key_hash, std::move(pin));
            }
        }
    }
}

size_t TextureResourcePool::ReleasePinRefs(
    std::span<const uint64_t> key_hashes,
    bool move_to_dynamic) {
    if (key_hashes.empty()) {
        return 0;
    }

    std::vector<uint64_t> keys_to_unpin;
    keys_to_unpin.reserve(key_hashes.size());
    {
        std::unique_lock lock(pool_mutex_);
        for (uint64_t key_hash : key_hashes) {
            if (key_hash == 0) {
                continue;
            }
            auto ref_it = pin_ref_counts_.find(key_hash);
            if (ref_it == pin_ref_counts_.end()) {
                keys_to_unpin.push_back(key_hash);
                continue;
            }
            if (ref_it->second <= 1u) {
                pin_ref_counts_.erase(ref_it);
                keys_to_unpin.push_back(key_hash);
            } else {
                --ref_it->second;
            }
        }
    }

    if (keys_to_unpin.empty()) {
        return 0;
    }
    return UnpinTextures(keys_to_unpin, move_to_dynamic);
}

size_t TextureResourcePool::RetainPinnedKeys(
    const std::unordered_set<uint64_t>& active_keys,
    bool move_to_dynamic) {
    std::vector<uint64_t> stale_keys;
    size_t unpinned_count = 0;
    bool moved_any = false;

    {
        std::unique_lock lock(pool_mutex_);
        for (auto it = pinned_pool_.begin(); it != pinned_pool_.end();) {
            const uint64_t key_hash = it->first;
            if (active_keys.contains(key_hash)) {
                ++it;
                continue;
            }

            stale_keys.push_back(key_hash);
            PinnedEntry removed = std::move(it->second);
            pinned_total_bytes_ = (pinned_total_bytes_ >= removed.byte_size)
                                      ? (pinned_total_bytes_ - removed.byte_size)
                                      : 0;
            it = pinned_pool_.erase(it);
            ++unpinned_count;

            if (move_to_dynamic && removed.bitmap) {
                auto existing_dyn = dynamic_pool_.find(key_hash);
                if (existing_dyn != dynamic_pool_.end()) {
                    dynamic_total_bytes_ = (dynamic_total_bytes_ >= existing_dyn->second.byte_size)
                                               ? (dynamic_total_bytes_ - existing_dyn->second.byte_size)
                                               : 0;
                    lru_order_.erase(existing_dyn->second.lru_iterator);
                    dynamic_pool_.erase(existing_dyn);
                }

                lru_order_.push_front(key_hash);
                DynamicLruEntry dyn{};
                dyn.key_hash = key_hash;
                dyn.width = removed.width;
                dyn.height = removed.height;
                dyn.byte_size = removed.byte_size;
                dyn.bitmap_gen_id = removed.bitmap_gen_id;
                dyn.bitmap = std::move(removed.bitmap);
                dyn.source_path = std::move(removed.source_path);
                dyn.lru_iterator = lru_order_.begin();
                dynamic_pool_.emplace(key_hash, std::move(dyn));
                dynamic_total_bytes_ += removed.byte_size;
                moved_any = true;
            }
        }

        if (moved_any) {
            EvictLruIfNeededLocked();
        }
    }

    if (!stale_keys.empty()) {
        std::lock_guard lock(in_flight_mutex_);
        for (uint64_t key_hash : stale_keys) {
            failed_file_keys_.erase(key_hash);
        }
    }

    return unpinned_count;
}

bool TextureResourcePool::EvictDynamic(uint64_t key_hash) noexcept {
    {
        std::lock_guard lock(in_flight_mutex_);
        failed_file_keys_.erase(key_hash);
    }
    std::unique_lock lock(pool_mutex_);
    auto it = dynamic_pool_.find(key_hash);
    if (it == dynamic_pool_.end()) {
        return false;
    }

    dynamic_total_bytes_ = (dynamic_total_bytes_ >= it->second.byte_size)
                               ? (dynamic_total_bytes_ - it->second.byte_size)
                               : 0;
    lru_order_.erase(it->second.lru_iterator);
    dynamic_pool_.erase(it);
    return true;
}

void TextureResourcePool::EvictLruIfNeededLocked() noexcept {
    while (!lru_order_.empty() &&
           (dynamic_pool_.size() > max_dynamic_items_ || dynamic_total_bytes_ > max_dynamic_bytes_)) {
        // Always keep at least 1 item if a single texture is larger than max_dynamic_bytes_
        if (dynamic_pool_.size() <= 1) {
            break;
        }
        const uint64_t oldest_key = lru_order_.back();
        lru_order_.pop_back();
        auto it = dynamic_pool_.find(oldest_key);
        if (it != dynamic_pool_.end()) {
            dynamic_total_bytes_ = (dynamic_total_bytes_ >= it->second.byte_size)
                                       ? (dynamic_total_bytes_ - it->second.byte_size)
                                       : 0;
            dynamic_pool_.erase(it);
        }
    }
}

void TextureResourcePool::EvictAppIconLruIfNeededLocked() noexcept {
    while (!app_icon_lru_order_.empty() &&
           (app_icon_pool_.size() > max_app_icon_items_ || app_icon_total_bytes_ > max_app_icon_bytes_)) {
        if (app_icon_pool_.size() <= 1) {
            break;
        }
        const uint64_t oldest_key = app_icon_lru_order_.back();
        app_icon_lru_order_.pop_back();
        auto it = app_icon_pool_.find(oldest_key);
        if (it != app_icon_pool_.end()) {
            app_icon_total_bytes_ = (app_icon_total_bytes_ >= it->second.byte_size)
                                        ? (app_icon_total_bytes_ - it->second.byte_size)
                                        : 0;
            app_icon_pool_.erase(it);
        }
    }
}

void TextureResourcePool::EvictSharedTypeIfNeededLocked() noexcept {
    while (!shared_type_order_.empty() &&
           (shared_type_pool_.size() > max_shared_type_items_ ||
            shared_type_total_bytes_ > max_shared_type_bytes_)) {
        if (shared_type_pool_.size() <= 1) {
            break;
        }
        const uint64_t oldest_key = shared_type_order_.front();
        shared_type_order_.pop_front();
        auto it = shared_type_pool_.find(oldest_key);
        if (it != shared_type_pool_.end()) {
            shared_type_total_bytes_ = (shared_type_total_bytes_ >= it->second.byte_size)
                                           ? (shared_type_total_bytes_ - it->second.byte_size)
                                           : 0;
            shared_type_pool_.erase(it);
        }
    }
}

void TextureResourcePool::TrimDynamicPool(size_t target_bytes) noexcept {
    if (target_bytes == 0) {
        std::lock_guard lock(in_flight_mutex_);
        failed_file_keys_.clear();
    }
    {
        std::unique_lock lock(pool_mutex_);
        if (target_bytes == 0) {
            lru_order_.clear();
            dynamic_pool_.clear();
            dynamic_total_bytes_ = 0;
        } else {
            while (!lru_order_.empty() && dynamic_total_bytes_ > target_bytes) {
                const uint64_t oldest_key = lru_order_.back();
                lru_order_.pop_back();
                auto it = dynamic_pool_.find(oldest_key);
                if (it != dynamic_pool_.end()) {
                    dynamic_total_bytes_ = (dynamic_total_bytes_ >= it->second.byte_size)
                                               ? (dynamic_total_bytes_ - it->second.byte_size)
                                               : 0;
                    dynamic_pool_.erase(it);
                }
            }
        }
    }
}

void TextureResourcePool::TrimAppIconPool(size_t target_bytes) noexcept {
    std::unique_lock lock(pool_mutex_);
    if (target_bytes == 0) {
        app_icon_lru_order_.clear();
        app_icon_pool_.clear();
        app_icon_total_bytes_ = 0;
    } else {
        while (!app_icon_lru_order_.empty() && app_icon_total_bytes_ > target_bytes) {
            const uint64_t oldest_key = app_icon_lru_order_.back();
            app_icon_lru_order_.pop_back();
            auto it = app_icon_pool_.find(oldest_key);
            if (it != app_icon_pool_.end()) {
                app_icon_total_bytes_ = (app_icon_total_bytes_ >= it->second.byte_size)
                                            ? (app_icon_total_bytes_ - it->second.byte_size)
                                            : 0;
                app_icon_pool_.erase(it);
            }
        }
    }
}

void TextureResourcePool::TrimSharedTypePool(size_t target_bytes) noexcept {
    std::unique_lock lock(pool_mutex_);
    if (target_bytes == 0) {
        shared_type_order_.clear();
        shared_type_pool_.clear();
        shared_type_total_bytes_ = 0;
    } else {
        while (!shared_type_order_.empty() && shared_type_total_bytes_ > target_bytes) {
            const uint64_t oldest_key = shared_type_order_.front();
            shared_type_order_.pop_front();
            auto it = shared_type_pool_.find(oldest_key);
            if (it != shared_type_pool_.end()) {
                shared_type_total_bytes_ = (shared_type_total_bytes_ >= it->second.byte_size)
                                               ? (shared_type_total_bytes_ - it->second.byte_size)
                                               : 0;
                shared_type_pool_.erase(it);
            }
        }
    }
}

void TextureResourcePool::SetDynamicPoolLimits(size_t max_items, size_t max_bytes) noexcept {
    std::unique_lock lock(pool_mutex_);
    max_dynamic_items_ = (std::max)(static_cast<size_t>(1), max_items);
    max_dynamic_bytes_ = (std::max)(static_cast<size_t>(1024 * 1024), max_bytes);
    EvictLruIfNeededLocked();
}

size_t TextureResourcePool::GetPinnedCount() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return pinned_pool_.size();
}

size_t TextureResourcePool::GetPinnedBytes() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return pinned_total_bytes_;
}

size_t TextureResourcePool::GetDynamicCount() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return dynamic_pool_.size();
}

size_t TextureResourcePool::GetDynamicBytes() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return dynamic_total_bytes_;
}

size_t TextureResourcePool::GetAppIconCount() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return app_icon_pool_.size();
}

size_t TextureResourcePool::GetAppIconBytes() const noexcept {
    std::shared_lock lock(pool_mutex_);
    return app_icon_total_bytes_;
}

void TextureResourcePool::OnDeviceLostRecovered(uint64_t /*new_generation_id*/) {
    if (render_engine_ == nullptr || !render_engine_->IsInitialized()) {
        return;
    }

    (void)CreatePlaceholderBitmap();

    struct PinnedReloadSpec {
        uint64_t key_hash{0};
        std::filesystem::path source_path;
        uint32_t width{0};
        uint32_t height{0};
    };
    std::vector<PinnedReloadSpec> paths_to_reload;

    {
        std::unique_lock lock(pool_mutex_);
        const uint64_t active_gen_id = render_engine_->GetDeviceGenerationId();

        // Purge SharedTypeIcon bitmaps bound to any previous lost device generation.
        for (auto it = shared_type_pool_.begin(); it != shared_type_pool_.end();) {
            if (!it->second.bitmap || it->second.bitmap_gen_id != active_gen_id) {
                shared_type_total_bytes_ = (shared_type_total_bytes_ >= it->second.byte_size)
                                               ? (shared_type_total_bytes_ - it->second.byte_size)
                                               : 0;
                it = shared_type_pool_.erase(it);
            } else {
                ++it;
            }
        }
        if (shared_type_pool_.empty()) {
            shared_type_order_.clear();
        }

        // Purge AppIcon LRU bitmaps bound to any previous lost device generation.
        for (auto it = app_icon_pool_.begin(); it != app_icon_pool_.end();) {
            if (!it->second.bitmap || it->second.bitmap_gen_id != active_gen_id) {
                app_icon_total_bytes_ = (app_icon_total_bytes_ >= it->second.byte_size)
                                            ? (app_icon_total_bytes_ - it->second.byte_size)
                                            : 0;
                app_icon_lru_order_.erase(it->second.lru_iterator);
                it = app_icon_pool_.erase(it);
            } else {
                ++it;
            }
        }

        // Purge Dynamic LRU bitmaps bound to any previous lost device generation.
        for (auto it = dynamic_pool_.begin(); it != dynamic_pool_.end();) {
            if (!it->second.bitmap || it->second.bitmap_gen_id != active_gen_id) {
                dynamic_total_bytes_ = (dynamic_total_bytes_ >= it->second.byte_size)
                                           ? (dynamic_total_bytes_ - it->second.byte_size)
                                           : 0;
                lru_order_.erase(it->second.lru_iterator);
                it = dynamic_pool_.erase(it);
            } else {
                ++it;
            }
        }

        // Transparently reconstruct Pinned Pool bitmaps from retained CPU buffers or queue file reload
        // preserving exact target dimensions; drop unrecoverable entries so views re-extract cleanly.
        for (auto it = pinned_pool_.begin(); it != pinned_pool_.end();) {
            auto& entry = it->second;
            if (entry.bitmap && entry.bitmap_gen_id == active_gen_id) {
                ++it;
                continue;
            }
            entry.bitmap.Reset();
            entry.bitmap_gen_id = 0;

            if (entry.retained_cpu_data.IsValid()) {
                uint64_t created_gen_id = 0;
                auto bmp_res = render_engine_->CreateBitmapFromMemory(
                    entry.retained_cpu_data.width,
                    entry.retained_cpu_data.height,
                    entry.retained_cpu_data.stride,
                    entry.retained_cpu_data.PixelData(),
                    static_cast<float>(kDefaultSystemDpi),
                    static_cast<float>(kDefaultSystemDpi),
                    &created_gen_id);
                if (bmp_res && bmp_res.Value() &&
                    created_gen_id == render_engine_->GetDeviceGenerationId()) {
                    entry.bitmap = std::move(bmp_res.Value());
                    entry.bitmap_gen_id = created_gen_id;
                }
                ++it;
            } else if (!entry.source_path.empty()) {
                paths_to_reload.push_back(
                    PinnedReloadSpec{it->first, entry.source_path, entry.width, entry.height});
                ++it;
            } else {
                pinned_total_bytes_ = (pinned_total_bytes_ >= entry.byte_size)
                                          ? (pinned_total_bytes_ - entry.byte_size)
                                          : 0;
                it = pinned_pool_.erase(it);
            }
        }
    }

    for (const auto& spec : paths_to_reload) {
        (void)RequestFileTextureAsync(
            spec.key_hash,
            spec.source_path,
            spec.width,
            spec.height,
            TextureCacheTier::Pinned);
    }
}

Result<CpuBitmapData> TextureResourcePool::DecodeWicFileToCpuPixels(
    const std::filesystem::path& file_path,
    uint32_t target_width_px,
    uint32_t target_height_px,
    IWICImagingFactory* optional_factory) {
    if (file_path.empty()) {
        return Result<CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Empty image file path");
    }

    ComPtr<IWICImagingFactory> local_factory;
    IWICImagingFactory* wic = optional_factory;
    if (wic == nullptr) {
        auto fac_res = RenderEngine::CreateWorkerWicFactory();
        if (!fac_res) {
            return Result<CpuBitmapData>::Err(fac_res.Error());
        }
        local_factory = std::move(fac_res.Value());
        wic = local_factory.Get();
    }

    ComPtr<IWICBitmapDecoder> decoder;
    const HRESULT hr = wic->CreateDecoderFromFilename(
        file_path.c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr) || !decoder) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::IoError,
            L"CreateDecoderFromFilename failed",
            static_cast<int32_t>(hr));
    }

    return DecodeWicDecoderFrameToCpuPixels(wic, decoder.Get(), target_width_px, target_height_px);
}

Result<CpuBitmapData> TextureResourcePool::DecodeWicMemoryToCpuPixels(
    const void* data,
    size_t data_size,
    uint32_t target_width_px,
    uint32_t target_height_px,
    IWICImagingFactory* optional_factory) {
    if (data == nullptr || !FitsWicBuffer(data_size)) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::InvalidArgument, L"Invalid or oversized memory buffer for WIC");
    }

    ComPtr<IWICImagingFactory> local_factory;
    IWICImagingFactory* wic = optional_factory;
    if (wic == nullptr) {
        auto fac_res = RenderEngine::CreateWorkerWicFactory();
        if (!fac_res) {
            return Result<CpuBitmapData>::Err(fac_res.Error());
        }
        local_factory = std::move(fac_res.Value());
        wic = local_factory.Get();
    }

    ComPtr<IWICStream> stream;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr) || !stream) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"IWICImagingFactory::CreateStream failed", static_cast<int32_t>(hr));
    }

    hr = stream->InitializeFromMemory(
        const_cast<BYTE*>(static_cast<const BYTE*>(data)),
        static_cast<DWORD>(data_size));
    if (FAILED(hr)) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"IWICStream::InitializeFromMemory failed", static_cast<int32_t>(hr));
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromStream(
        stream.Get(),
        nullptr,
        WICDecodeMetadataCacheOnLoad,
        &decoder);
    if (FAILED(hr) || !decoder) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"CreateDecoderFromStream failed", static_cast<int32_t>(hr));
    }

    return DecodeWicDecoderFrameToCpuPixels(wic, decoder.Get(), target_width_px, target_height_px);
}

Result<CpuBitmapData> TextureResourcePool::ConvertHIconToCpuPixels(
    HICON hicon,
    uint32_t target_size_px) {
    if (hicon == nullptr) {
        return Result<CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"Null HICON handle");
    }

    auto fac_res = RenderEngine::CreateWorkerWicFactory();
    if (!fac_res) {
        return Result<CpuBitmapData>::Err(fac_res.Error());
    }
    ComPtr<IWICImagingFactory> wic = std::move(fac_res.Value());

    ComPtr<IWICBitmap> wic_bitmap;
    HRESULT hr = wic->CreateBitmapFromHICON(hicon, &wic_bitmap);
    if (FAILED(hr) || !wic_bitmap) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"CreateBitmapFromHICON failed", static_cast<int32_t>(hr));
    }

    UINT src_w = 0;
    UINT src_h = 0;
    if (FAILED(wic_bitmap->GetSize(&src_w, &src_h)) ||
        src_w == 0 || src_h == 0 ||
        src_w > 16384u || src_h > 16384u) {
        return Result<CpuBitmapData>::Err(ErrorCode::ComError, L"WIC HICON bitmap has invalid size");
    }

    constexpr uint32_t kMaxIconDimensionPx = 1024u;
    const uint32_t out_w = (std::min)(
        kMaxIconDimensionPx, (target_size_px > 0) ? target_size_px : src_w);
    const uint32_t out_h = (std::min)(
        kMaxIconDimensionPx, (target_size_px > 0) ? target_size_px : src_h);

    ComPtr<IWICFormatConverter> converter;
    hr = wic->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) {
        return Result<CpuBitmapData>::Err(ErrorCode::ComError, L"CreateFormatConverter failed");
    }

    hr = converter->Initialize(
        wic_bitmap.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0f,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        return Result<CpuBitmapData>::Err(ErrorCode::ComError, L"FormatConverter Initialize failed");
    }

    ComPtr<IWICBitmapSource> source = converter;
    if (out_w != src_w || out_h != src_h) {
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(
                converter.Get(), out_w, out_h, WICBitmapInterpolationModeHighQualityCubic))) {
            source = scaler;
        } else {
            return Result<CpuBitmapData>::Err(ErrorCode::ComError, L"HICON Scaler Initialize failed");
        }
    }

    const uint64_t stride64 = static_cast<uint64_t>(out_w) * 4ULL;
    const uint64_t total_bytes64 = stride64 * static_cast<uint64_t>(out_h);
    if (stride64 > (std::numeric_limits<uint32_t>::max)() ||
        !FitsWicBuffer(static_cast<size_t>(total_bytes64))) {
        return Result<CpuBitmapData>::Err(ErrorCode::InvalidArgument, L"HICON buffer exceeds UINT max");
    }

    const auto stride = static_cast<uint32_t>(stride64);
    const auto total_bytes = static_cast<size_t>(total_bytes64);
    CpuBitmapData out{};
    out.width = out_w;
    out.height = out_h;
    out.stride = stride;
    out.pixels_pbgra.resize(total_bytes);

    hr = source->CopyPixels(
        nullptr,
        stride,
        static_cast<UINT>(total_bytes),
        out.pixels_pbgra.data());
    if (FAILED(hr)) {
        return Result<CpuBitmapData>::Err(
            ErrorCode::ComError, L"HICON CopyPixels failed", static_cast<int32_t>(hr));
    }

    return Result<CpuBitmapData>::Ok(std::move(out));
}

Status TextureResourcePool::EncodeCpuPixelsToPngFile(
    const CpuBitmapData& cpu_data,
    const std::filesystem::path& output_png_path,
    IWICImagingFactory* optional_factory) {
    if (!cpu_data.IsValid() || output_png_path.empty()) {
        return Status::Err(ErrorCode::InvalidArgument, L"Invalid CpuBitmapData or output PNG path");
    }

    std::error_code ec;
    if (output_png_path.has_parent_path()) {
        std::filesystem::create_directories(output_png_path.parent_path(), ec);
    }

    ComPtr<IWICImagingFactory> local_factory;
    IWICImagingFactory* wic = optional_factory;
    if (wic == nullptr) {
        auto fac_res = RenderEngine::CreateWorkerWicFactory();
        if (!fac_res) {
            return Status::Err(fac_res.Error());
        }
        local_factory = std::move(fac_res.Value());
        wic = local_factory.Get();
    }

    ComPtr<IWICStream> stream;
    HRESULT hr = wic->CreateStream(&stream);
    if (FAILED(hr) || !stream) {
        return Status::Err(ErrorCode::ComError, L"CreateStream failed", static_cast<int32_t>(hr));
    }

    hr = stream->InitializeFromFilename(output_png_path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::IoError, L"InitializeFromFilename failed", static_cast<int32_t>(hr));
    }

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr) || !encoder) {
        return Status::Err(ErrorCode::ComError, L"CreateEncoder PNG failed", static_cast<int32_t>(hr));
    }

    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Encoder Initialize failed", static_cast<int32_t>(hr));
    }

    ComPtr<IWICBitmapFrameEncode> frame_encode;
    hr = encoder->CreateNewFrame(&frame_encode, nullptr);
    if (FAILED(hr) || !frame_encode) {
        return Status::Err(ErrorCode::ComError, L"CreateNewFrame failed", static_cast<int32_t>(hr));
    }

    hr = frame_encode->Initialize(nullptr);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Frame Initialize failed", static_cast<int32_t>(hr));
    }

    hr = frame_encode->SetSize(cpu_data.width, cpu_data.height);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Frame SetSize failed", static_cast<int32_t>(hr));
    }

    WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
    hr = frame_encode->SetPixelFormat(&pixel_format);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Frame SetPixelFormat failed", static_cast<int32_t>(hr));
    }

    // Create a WIC bitmap wrapper over the PBGRA pixels and convert to straight BGRA if PNG requires it
    ComPtr<IWICBitmap> mem_bitmap;
    hr = wic->CreateBitmapFromMemory(
        cpu_data.width,
        cpu_data.height,
        GUID_WICPixelFormat32bppPBGRA,
        cpu_data.stride,
        static_cast<UINT>(cpu_data.ByteSize()),
        const_cast<BYTE*>(cpu_data.PixelData()),
        &mem_bitmap);
    if (FAILED(hr) || !mem_bitmap) {
        return Status::Err(ErrorCode::ComError, L"CreateBitmapFromMemory failed", static_cast<int32_t>(hr));
    }

    hr = frame_encode->WriteSource(mem_bitmap.Get(), nullptr);
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"WriteSource failed", static_cast<int32_t>(hr));
    }

    hr = frame_encode->Commit();
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Frame Commit failed", static_cast<int32_t>(hr));
    }

    hr = encoder->Commit();
    if (FAILED(hr)) {
        return Status::Err(ErrorCode::ComError, L"Encoder Commit failed", static_cast<int32_t>(hr));
    }

    return Status::Ok();
}

} // namespace liteshell::core
