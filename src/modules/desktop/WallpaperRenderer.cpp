#include "os/pch.h"
#include "WallpaperRenderer.h"
#include "common/Hash.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"

namespace liteshell::modules::desktop {

namespace {

constexpr UINT kMaxWallpaperSourceDimPx = 32768u;
constexpr uint64_t kMaxWallpaperSourceTotalPixels = 268435456ULL; // 256 MP ceiling against header bombs
constexpr UINT kMaxWallpaperTargetDimPx = 16384u;
constexpr uint64_t kDibCacheFormatSalt = 0x4C5357505F444942ULL; // "LSWP_DIB"
constexpr size_t kMaxSpareInactiveDibCacheFiles = 2;
constexpr uint32_t kSolidTileWidthPx = 512u;
constexpr uint32_t kSolidTileHeightPx = 64u;

[[nodiscard]] bool QueryRegularFileStamp(
    const std::filesystem::path& ext_path,
    uint64_t& out_size,
    uint64_t& out_write_time) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!::GetFileAttributesExW(ext_path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    out_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
               static_cast<uint64_t>(fad.nFileSizeLow);
    out_write_time = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    return out_size > 0;
}

[[nodiscard]] uint64_t HashCandidateFileStampIfPresent(
    std::wstring_view raw_path,
    uint64_t h) noexcept {
    if (raw_path.empty()) {
        return h;
    }
    const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(raw_path);
    if (expanded.empty()) {
        return h;
    }
    uint64_t fsize = 0;
    uint64_t ftime = 0;
    const std::filesystem::path ext_path(os::FileSystemUtils::ToExtendedLengthPath(expanded));
    if (QueryRegularFileStamp(ext_path, fsize, ftime)) {
        h ^= fsize * 0x9E3779B97F4A7C15ULL;
        h *= kFnv1aPrime64;
        h ^= ftime * 0xBF58476D1CE4E5B9ULL;
        h *= kFnv1aPrime64;
    }
    return h;
}

[[nodiscard]] uint32_t PackColorRgb24(const ColorRgba& c) noexcept {
    const auto r = static_cast<uint32_t>(std::clamp(std::lround(c.r * 255.0f), 0L, 255L));
    const auto g = static_cast<uint32_t>(std::clamp(std::lround(c.g * 255.0f), 0L, 255L));
    const auto b = static_cast<uint32_t>(std::clamp(std::lround(c.b * 255.0f), 0L, 255L));
    return (r << 16) | (g << 8) | b;
}

[[nodiscard]] uint32_t PackOpaquePbgraPixel(const ColorRgba& c) noexcept {
    return 0xFF000000u | PackColorRgb24(c);
}

void FillPbgraBuffer(
    uint8_t* dst_bytes,
    uint32_t width_px,
    uint32_t height_px,
    uint32_t dst_stride,
    uint32_t opaque_pbgra_pixel) noexcept {
    for (uint32_t y = 0; y < height_px; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(dst_bytes + static_cast<size_t>(y) * dst_stride);
        std::fill_n(row, width_px, opaque_pbgra_pixel);
    }
}

void CompositePbgraRowOverOpaqueMatte(
    const uint8_t* src_pbgra,
    uint8_t* dst_pbgra,
    uint32_t pixel_count,
    uint32_t matte_pbgra) noexcept {
    const uint32_t mb = matte_pbgra & 0xFFu;
    const uint32_t mg = (matte_pbgra >> 8) & 0xFFu;
    const uint32_t mr = (matte_pbgra >> 16) & 0xFFu;

    for (uint32_t x = 0; x < pixel_count; ++x) {
        const size_t off = static_cast<size_t>(x) * 4u;
        const uint32_t sb = src_pbgra[off + 0];
        const uint32_t sg = src_pbgra[off + 1];
        const uint32_t sr = src_pbgra[off + 2];
        const uint32_t sa = src_pbgra[off + 3];
        if (sa == 255u) {
            dst_pbgra[off + 0] = static_cast<uint8_t>(sb);
            dst_pbgra[off + 1] = static_cast<uint8_t>(sg);
            dst_pbgra[off + 2] = static_cast<uint8_t>(sr);
            dst_pbgra[off + 3] = 0xFFu;
        } else if (sa == 0u) {
            dst_pbgra[off + 0] = static_cast<uint8_t>(mb);
            dst_pbgra[off + 1] = static_cast<uint8_t>(mg);
            dst_pbgra[off + 2] = static_cast<uint8_t>(mr);
            dst_pbgra[off + 3] = 0xFFu;
        } else {
            const uint32_t inv_a = 255u - sa;
            dst_pbgra[off + 0] = static_cast<uint8_t>((std::min)(255u, sb + ((mb * inv_a + 127u) / 255u)));
            dst_pbgra[off + 1] = static_cast<uint8_t>((std::min)(255u, sg + ((mg * inv_a + 127u) / 255u)));
            dst_pbgra[off + 2] = static_cast<uint8_t>((std::min)(255u, sr + ((mr * inv_a + 127u) / 255u)));
            dst_pbgra[off + 3] = 0xFFu;
        }
    }
}

[[nodiscard]] std::wstring BuildDibCacheFilename(
    const std::filesystem::path& ext_file_path,
    uint64_t src_file_size,
    uint64_t src_write_time,
    uint32_t target_width_px,
    uint32_t target_height_px,
    core::WallpaperMode wallpaper_mode,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    uint64_t h = kFnv1aOffsetBasis64 ^ kDibCacheFormatSalt;
    h *= kFnv1aPrime64;
    h = HashNormalizedPathFnv1a64(ext_file_path.native(), h);
    h ^= src_file_size * 0x9E3779B97F4A7C15ULL;
    h *= kFnv1aPrime64;
    h ^= src_write_time * 0xBF58476D1CE4E5B9ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(target_width_px) * 0x94D049BB133111EBULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(target_height_px) * 0xD6E8FEB86659FD93ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(wallpaper_mode) * 0x517CC1B727220A95ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(fit_mode) * 0x2545F4914F6CDD1DULL;
    h *= kFnv1aPrime64;
    if (fit_mode == core::WallpaperFitMode::Fit ||
        fit_mode == core::WallpaperFitMode::Center) {
        h ^= static_cast<uint64_t>(PackColorRgb24(matte_color)) * 0xA0761D6478BD642FULL;
        h *= kFnv1aPrime64;
    }
    return std::format(L"wp_{}x{}_{:016x}.dib", target_width_px, target_height_px, h);
}

template <typename WriterFn>
[[nodiscard]] bool WriteDibCacheFileMapped(
    const std::filesystem::path& cache_dir,
    std::wstring_view final_filename,
    uint32_t target_width_px,
    uint32_t target_height_px,
    WriterFn&& writer_fn) noexcept {
    if (cache_dir.empty() || final_filename.empty()) {
        return false;
    }

    const uint64_t stride64 = static_cast<uint64_t>(target_width_px) * 4ULL;
    const uint64_t total_bytes = stride64 * static_cast<uint64_t>(target_height_px);
    if (total_bytes == 0 || total_bytes > 0x7FFFFFFFULL) {
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(cache_dir, ec);

    const std::filesystem::path final_path = cache_dir / final_filename;
    const std::filesystem::path tmp_path = cache_dir / std::format(
        L"{}.{}.{}.{}.tmp",
        final_filename,
        ::GetCurrentProcessId(),
        ::GetCurrentThreadId(),
        ::GetTickCount64());

    const std::wstring ext_tmp = os::FileSystemUtils::ToExtendedLengthPath(tmp_path.wstring());
    const std::wstring ext_final = os::FileSystemUtils::ToExtendedLengthPath(final_path.wstring());

    HANDLE hfile = ::CreateFileW(
        ext_tmp.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        return false;
    }

    const DWORD size_high = static_cast<DWORD>(total_bytes >> 32);
    const DWORD size_low = static_cast<DWORD>(total_bytes & 0xFFFFFFFFULL);
    HANDLE hmap = ::CreateFileMappingW(
        hfile,
        nullptr,
        PAGE_READWRITE,
        size_high,
        size_low,
        nullptr);
    if (hmap == nullptr) {
        ::CloseHandle(hfile);
        (void)::DeleteFileW(ext_tmp.c_str());
        return false;
    }

    auto* dst_bytes = static_cast<uint8_t*>(
        ::MapViewOfFile(hmap, FILE_MAP_WRITE, 0, 0, static_cast<SIZE_T>(total_bytes)));
    if (dst_bytes == nullptr) {
        ::CloseHandle(hmap);
        ::CloseHandle(hfile);
        (void)::DeleteFileW(ext_tmp.c_str());
        return false;
    }

    const uint32_t stride = static_cast<uint32_t>(stride64);
    const bool write_ok = writer_fn(dst_bytes, stride);

    (void)::UnmapViewOfFile(dst_bytes);
    ::CloseHandle(hmap);
    ::CloseHandle(hfile);

    if (!write_ok) {
        (void)::DeleteFileW(ext_tmp.c_str());
        return false;
    }

    if (::MoveFileExW(
            ext_tmp.c_str(),
            ext_final.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        (void)::DeleteFileW(ext_tmp.c_str());
        uint64_t existing_sz = 0;
        uint64_t existing_ts = 0;
        return QueryRegularFileStamp(std::filesystem::path(ext_final), existing_sz, existing_ts) &&
               existing_sz == total_bytes;
    }
    return true;
}

} // namespace

WallpaperRenderer::WallpaperRenderer() = default;

WallpaperRenderer::~WallpaperRenderer() {
    Shutdown();
}

bool WallpaperRenderer::Initialize(
    core::RenderEngine* render_engine,
    core::ThemeManager* theme_manager,
    core::ThreadPool* thread_pool,
    core::EventBus* event_bus,
    WallpaperReadyCallback on_ready,
    bool sync_system_wallpaper,
    std::filesystem::path cache_dir) {
    if (async_lifetime_ != nullptr) {
        async_lifetime_->alive.store(false, std::memory_order_release);
    }
    async_lifetime_ = std::make_shared<AsyncLifetime>();

    render_engine_ = render_engine;
    theme_manager_ = theme_manager;
    thread_pool_ = thread_pool;
    event_bus_ = event_bus;
    on_ready_ = std::move(on_ready);
    sync_system_wallpaper_ = sync_system_wallpaper;

    {
        std::unique_lock lock(mutex_);
        cache_dir_ = std::move(cache_dir);
        if (theme_manager_ != nullptr) {
            fallback_solid_color_ = theme_manager_->GetResolvedTheme().fallback_solid_color;
        }
        last_synced_system_wallpaper_path_.clear();
        last_synced_solid_color_rgb_.reset();
    }
    return render_engine_ != nullptr;
}

void WallpaperRenderer::Shutdown() noexcept {
    generation_token_.fetch_add(1, std::memory_order_acq_rel);
    if (async_lifetime_ != nullptr) {
        async_lifetime_->alive.store(false, std::memory_order_release);
        async_lifetime_.reset();
    }
    {
        std::unique_lock lock(mutex_);
        monitor_bindings_.clear();
        texture_cache_.clear();
        in_flight_keys_.clear();
        last_synced_system_wallpaper_path_.clear();
        last_synced_solid_color_rgb_.reset();
        on_ready_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> tile_lock(solid_tile_mutex_);
        solid_tile_bitmap_.reset();
        solid_tile_bgra_ = 0;
    }
}

std::shared_ptr<WallpaperRenderer::GdiWallpaperBitmap> WallpaperRenderer::AllocateGdiWallpaperBitmap(
    uint32_t width_px,
    uint32_t height_px) noexcept {
    if (width_px == 0 || height_px == 0 ||
        width_px > kMaxWallpaperTargetDimPx ||
        height_px > kMaxWallpaperTargetDimPx) {
        return nullptr;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(width_px);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(height_px); // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* raw_bits = nullptr;
    HBITMAP hbmp = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
    if (hbmp == nullptr || raw_bits == nullptr) {
        if (hbmp != nullptr) {
            ::DeleteObject(hbmp);
        }
        return nullptr;
    }

    auto out = std::make_shared<GdiWallpaperBitmap>();
    out->hbitmap = hbmp;
    out->dib_bits = static_cast<uint8_t*>(raw_bits);
    out->width_px = width_px;
    out->height_px = height_px;
    out->stride = width_px * 4u;
    return out;
}

std::shared_ptr<WallpaperRenderer::GdiWallpaperBitmap> WallpaperRenderer::TryOpenMappedGdiWallpaperBitmap(
    const std::filesystem::path& dib_file_path,
    uint32_t width_px,
    uint32_t height_px) noexcept {
    if (dib_file_path.empty() || width_px == 0 || height_px == 0 ||
        width_px > kMaxWallpaperTargetDimPx ||
        height_px > kMaxWallpaperTargetDimPx) {
        return nullptr;
    }

    const uint64_t stride64 = static_cast<uint64_t>(width_px) * 4ULL;
    const uint64_t total_bytes = stride64 * static_cast<uint64_t>(height_px);
    if (total_bytes == 0 || total_bytes > 0x7FFFFFFFULL) {
        return nullptr;
    }

    const std::wstring ext_path = os::FileSystemUtils::ToExtendedLengthPath(dib_file_path.wstring());
    HANDLE hfile = ::CreateFileW(
        ext_path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hfile == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    LARGE_INTEGER file_sz{};
    if (!::GetFileSizeEx(hfile, &file_sz) ||
        file_sz.QuadPart <= 0 ||
        static_cast<uint64_t>(file_sz.QuadPart) != total_bytes) {
        ::CloseHandle(hfile);
        (void)::DeleteFileW(ext_path.c_str());
        return nullptr;
    }

    const DWORD size_high = static_cast<DWORD>(total_bytes >> 32);
    const DWORD size_low = static_cast<DWORD>(total_bytes & 0xFFFFFFFFULL);
    HANDLE hsection = ::CreateFileMappingW(
        hfile,
        nullptr,
        PAGE_READWRITE,
        size_high,
        size_low,
        nullptr);
    ::CloseHandle(hfile);
    if (hsection == nullptr) {
        return nullptr;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(width_px);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(height_px); // Top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* raw_bits = nullptr;
    HBITMAP hbmp = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &raw_bits, hsection, 0);
    if (hbmp == nullptr || raw_bits == nullptr) {
        if (hbmp != nullptr) {
            ::DeleteObject(hbmp);
        }
        ::CloseHandle(hsection);
        return nullptr;
    }

    auto out = std::make_shared<GdiWallpaperBitmap>();
    out->hbitmap = hbmp;
    out->section_handle = hsection;
    out->dib_bits = static_cast<uint8_t*>(raw_bits);
    out->width_px = width_px;
    out->height_px = height_px;
    out->stride = static_cast<uint32_t>(stride64);
    return out;
}

std::shared_ptr<WallpaperRenderer::GdiWallpaperBitmap> WallpaperRenderer::CreateGdiWallpaperBitmap(
    const core::CpuBitmapData& cpu_data) noexcept {
    if (!cpu_data.IsValid() || cpu_data.width == 0 || cpu_data.height == 0) {
        return nullptr;
    }

    auto out = AllocateGdiWallpaperBitmap(cpu_data.width, cpu_data.height);
    if (out == nullptr) {
        return nullptr;
    }

    const uint32_t dst_stride = out->stride;
    uint8_t* dst_bytes = out->dib_bits;
    if (cpu_data.stride == dst_stride) {
        std::memcpy(
            dst_bytes,
            cpu_data.pixels_pbgra.data(),
            static_cast<size_t>(dst_stride) * static_cast<size_t>(cpu_data.height));
    } else {
        for (uint32_t y = 0; y < cpu_data.height; ++y) {
            std::memcpy(
                dst_bytes + static_cast<size_t>(y) * dst_stride,
                cpu_data.pixels_pbgra.data() + static_cast<size_t>(y) * cpu_data.stride,
                dst_stride);
        }
    }
    ::GdiFlush();

    if (!out->BindMemDc()) {
        return nullptr;
    }
    return out;
}

uint64_t WallpaperRenderer::ComputeSpecCacheKey(
    bool is_portrait,
    uint32_t width_px,
    uint32_t height_px,
    const core::ResolvedTheme& theme,
    std::wstring_view sys_wallpaper) const noexcept {
    uint64_t h = kFnv1aOffsetBasis64;
    h ^= static_cast<uint64_t>(theme.wallpaper_mode) * 0x517CC1B727220A95ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(theme.wallpaper_fit_mode) * 0x2545F4914F6CDD1DULL;
    h *= kFnv1aPrime64;
    if (theme.wallpaper_mode == core::WallpaperMode::Solid) {
        h ^= static_cast<uint64_t>(PackColorRgb24(theme.fallback_solid_color)) * 0x94D049BB133111EBULL;
        h *= kFnv1aPrime64;
    } else {
        h = HashNormalizedPathFnv1a64(theme.landscape_wallpaper_path, h);
        h = HashCandidateFileStampIfPresent(theme.landscape_wallpaper_path, h);
        h = HashNormalizedPathFnv1a64(theme.portrait_wallpaper_path, h);
        h = HashCandidateFileStampIfPresent(theme.portrait_wallpaper_path, h);
        h = HashNormalizedPathFnv1a64(sys_wallpaper, h);
        h = HashCandidateFileStampIfPresent(sys_wallpaper, h);
        if (theme.wallpaper_fit_mode == core::WallpaperFitMode::Fit ||
            theme.wallpaper_fit_mode == core::WallpaperFitMode::Center) {
            h ^= static_cast<uint64_t>(PackColorRgb24(theme.fallback_solid_color)) * 0x94D049BB133111EBULL;
            h *= kFnv1aPrime64;
        }
    }
    h ^= static_cast<uint64_t>(width_px) * 0x9E3779B97F4A7C15ULL;
    h *= kFnv1aPrime64;
    h ^= static_cast<uint64_t>(height_px) * 0xBF58476D1CE4E5B9ULL;
    h *= kFnv1aPrime64;
    h ^= is_portrait ? 0x1111ULL : 0x2222ULL;
    h *= kFnv1aPrime64;
    return h;
}

void WallpaperRenderer::EnsureMonitorWallpaper(
    HMONITOR monitor,
    int32_t physical_width_px,
    int32_t physical_height_px,
    bool is_portrait,
    bool decode_synchronously) {
    if (monitor == nullptr || render_engine_ == nullptr) {
        return;
    }

    const uint32_t width_px = static_cast<uint32_t>((std::max)(1, physical_width_px));
    const uint32_t height_px = static_cast<uint32_t>((std::max)(1, physical_height_px));

    core::ResolvedTheme theme{};
    if (theme_manager_ != nullptr) {
        theme = theme_manager_->GetResolvedTheme();
    }

    if (theme.wallpaper_mode == core::WallpaperMode::Solid) {
        const uint64_t spec_key = ComputeSpecCacheKey(is_portrait, width_px, height_px, theme, {});
        WallpaperReadyCallback ready_cb;
        bool visual_changed = false;
        {
            std::unique_lock lock(mutex_);
            fallback_solid_color_ = theme.fallback_solid_color;

            auto& binding = monitor_bindings_[monitor];
            const bool had_bitmap = (binding.displayed_bitmap != nullptr);
            const bool key_changed = (binding.active_cache_key != spec_key);
            binding.monitor = monitor;
            binding.width_px = width_px;
            binding.height_px = height_px;
            binding.is_portrait = is_portrait;
            binding.active_cache_key = spec_key;
            binding.displayed_bitmap.reset();

            auto cache_it = texture_cache_.find(spec_key);
            if (cache_it == texture_cache_.end() || !cache_it->second.is_fallback_only) {
                CachedWallpaperTexture fallback_entry;
                fallback_entry.cache_key = spec_key;
                fallback_entry.width_px = width_px;
                fallback_entry.height_px = height_px;
                fallback_entry.is_portrait = is_portrait;
                fallback_entry.is_fallback_only = true;
                texture_cache_[spec_key] = std::move(fallback_entry);
                visual_changed = true;
            }
            if (had_bitmap || key_changed) {
                visual_changed = true;
            }
            in_flight_keys_.erase(spec_key);
            ready_cb = on_ready_;
        }

        SyncOsSessionSolidWallpaperAsync(theme.fallback_solid_color);
        if (!decode_synchronously && visual_changed && ready_cb) {
            ready_cb(monitor);
        }
        return;
    }

    const std::wstring sys_wallpaper = core::ThemeManager::QuerySystemDesktopWallpaperPath();
    const uint64_t spec_key = ComputeSpecCacheKey(is_portrait, width_px, height_px, theme, sys_wallpaper);

    std::filesystem::path cache_dir_snapshot;
    {
        std::unique_lock lock(mutex_);
        fallback_solid_color_ = theme.fallback_solid_color;
        cache_dir_snapshot = cache_dir_;

        auto& binding = monitor_bindings_[monitor];
        binding.monitor = monitor;
        binding.width_px = width_px;
        binding.height_px = height_px;
        binding.is_portrait = is_portrait;
        binding.active_cache_key = spec_key;

        // Instant hit in memory cache (e.g. rotating Surface back and forth between Landscape & Portrait)
        auto cache_it = texture_cache_.find(spec_key);
        if (cache_it != texture_cache_.end()) {
            if (cache_it->second.is_fallback_only) {
                binding.displayed_bitmap.reset();
                return;
            }
            if (cache_it->second.gdi_bitmap != nullptr && cache_it->second.gdi_bitmap->IsValid()) {
                binding.displayed_bitmap = cache_it->second.gdi_bitmap;
                return;
            }
            texture_cache_.erase(cache_it);
        }
        if (!decode_synchronously) {
            if (in_flight_keys_.contains(spec_key)) {
                return;
            }
            in_flight_keys_.insert(spec_key);
        }
    }

    if (decode_synchronously) {
        std::wstring resolved_path;
        std::wstring cached_dib_name;
        bool wrote_new_cache = false;
        auto decode_res = DecodeAndScaleWallpaperToGdiBitmapWithFallback(
            is_portrait,
            width_px,
            height_px,
            theme.landscape_wallpaper_path,
            theme.portrait_wallpaper_path,
            sys_wallpaper,
            &resolved_path,
            cache_dir_snapshot,
            &cached_dib_name,
            &wrote_new_cache,
            theme.wallpaper_fit_mode,
            theme.fallback_solid_color);

        std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
        if (decode_res.IsOk() && decode_res.Value() != nullptr &&
            decode_res.Value()->BindMemDc() && decode_res.Value()->IsValid()) {
            gdi_bmp = std::move(decode_res.Value());
        }

        std::wstring path_to_sync;
        {
            std::unique_lock lock(mutex_);
            in_flight_keys_.erase(spec_key);
            if (gdi_bmp != nullptr && gdi_bmp->IsValid()) {
                path_to_sync = resolved_path;
                for (auto& [mon_h, b] : monitor_bindings_) {
                    (void)mon_h;
                    if (b.active_cache_key == spec_key) {
                        b.displayed_bitmap = gdi_bmp;
                    }
                }
                CachedWallpaperTexture entry;
                entry.cache_key = spec_key;
                entry.width_px = width_px;
                entry.height_px = height_px;
                entry.is_portrait = is_portrait;
                entry.is_fallback_only = false;
                entry.resolved_path = std::move(resolved_path);
                entry.cached_dib_filename = std::move(cached_dib_name);
                entry.gdi_bitmap = std::move(gdi_bmp);
                texture_cache_[spec_key] = std::move(entry);
            } else {
                for (auto& [mon_h, b] : monitor_bindings_) {
                    (void)mon_h;
                    if (b.active_cache_key == spec_key) {
                        b.displayed_bitmap.reset();
                    }
                }
                CachedWallpaperTexture fallback_entry;
                fallback_entry.cache_key = spec_key;
                fallback_entry.width_px = width_px;
                fallback_entry.height_px = height_px;
                fallback_entry.is_portrait = is_portrait;
                fallback_entry.is_fallback_only = true;
                texture_cache_[spec_key] = std::move(fallback_entry);
            }
        }

        if (wrote_new_cache) {
            const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
            if (lifetime != nullptr && thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                thread_pool_->SubmitMta([this, lifetime, width_px, height_px]() {
                    if (lifetime->alive.load(std::memory_order_acquire)) {
                        PruneStaleDiskCacheFiles(width_px, height_px);
                    }
                });
            } else {
                PruneStaleDiskCacheFiles(width_px, height_px);
            }
        }

        if (!path_to_sync.empty()) {
            SyncOsSessionWallpaperAsync(std::move(path_to_sync));
        }
        return;
    }

    SubmitAsyncDecode(
        monitor,
        spec_key,
        is_portrait,
        width_px,
        height_px,
        theme.landscape_wallpaper_path,
        theme.portrait_wallpaper_path,
        sys_wallpaper,
        theme.wallpaper_fit_mode,
        theme.fallback_solid_color);
}

bool WallpaperRenderer::IsApplyingSystemWallpaper() const noexcept {
    if (applying_system_wallpaper_depth_.load(std::memory_order_acquire) > 0) {
        return true;
    }

    const uint64_t sync_tick = last_self_sync_tick_ms_.load(std::memory_order_acquire);
    if (sync_tick == 0) {
        return false;
    }
    const uint64_t now_tick = ::GetTickCount64();
    if (now_tick < sync_tick || (now_tick - sync_tick) > 1500ULL) {
        return false;
    }

    std::wstring synced_path;
    bool synced_solid = false;
    {
        std::shared_lock lock(mutex_);
        synced_path = last_synced_system_wallpaper_path_;
        synced_solid = last_synced_solid_color_rgb_.has_value();
    }
    if (synced_solid) {
        const std::wstring current_sys = core::ThemeManager::QuerySystemDesktopWallpaperPath();
        return current_sys.empty();
    }
    if (synced_path.empty()) {
        return false;
    }
    const std::wstring current_sys = core::ThemeManager::QuerySystemDesktopWallpaperPath();
    return !current_sys.empty() &&
           (::_wcsicmp(current_sys.c_str(), synced_path.c_str()) == 0);
}

void WallpaperRenderer::SyncOsSessionWallpaperAsync(std::wstring resolved_path) {
    if (!sync_system_wallpaper_ || resolved_path.empty()) {
        return;
    }

    // Never pass Windows' own TranscodedWallpaper cache back into SPI_SETDESKWALLPAPER
    // (re-transcoding in place can truncate or corrupt the cached wallpaper).
    {
        const size_t sep = resolved_path.find_last_of(L"\\/");
        const std::wstring_view leaf = (sep == std::wstring::npos)
            ? std::wstring_view(resolved_path)
            : std::wstring_view(resolved_path).substr(sep + 1);
        if (::_wcsicmp(std::wstring(leaf).c_str(), L"TranscodedWallpaper") == 0) {
            return;
        }
    }

    {
        std::unique_lock lock(mutex_);
        if (!last_synced_solid_color_rgb_.has_value() &&
            ::_wcsicmp(last_synced_system_wallpaper_path_.c_str(), resolved_path.c_str()) == 0) {
            return;
        }
        last_synced_solid_color_rgb_.reset();
        last_synced_system_wallpaper_path_ = resolved_path;
    }

    const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    if (lifetime == nullptr || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    auto apply_fn = [this, lifetime, path = std::move(resolved_path)]() mutable {
        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        // Skip redundant SPI_SETDESKWALLPAPER when win32k already holds the exact same wallpaper.
        wchar_t cur_session_wp[MAX_PATH * 2]{};
        if (::SystemParametersInfoW(
                SPI_GETDESKWALLPAPER,
                static_cast<UINT>(std::size(cur_session_wp)),
                cur_session_wp,
                0) &&
            cur_session_wp[0] != L'\0' &&
            ::_wcsicmp(cur_session_wp, path.c_str()) == 0) {
            return;
        }
        applying_system_wallpaper_depth_.fetch_add(1, std::memory_order_acq_rel);
        last_self_sync_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        // Populate the live OS session desktop wallpaper path in win32k without modifying
        // HKCU\Control Panel\Desktop\Wallpaper or broadcasting WM_SETTINGCHANGE (fWinIni = 0),
        // preventing an asynchronous self-broadcast loop that would re-decode and flash on boot.
        (void)::SystemParametersInfoW(
            SPI_SETDESKWALLPAPER,
            0,
            const_cast<wchar_t*>(path.c_str()),
            0);
        last_self_sync_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        applying_system_wallpaper_depth_.fetch_sub(1, std::memory_order_acq_rel);
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(apply_fn));
    } else {
        apply_fn();
    }
}

void WallpaperRenderer::SyncOsSessionSolidWallpaperAsync(ColorRgba solid_color) {
    if (!sync_system_wallpaper_) {
        return;
    }

    const uint32_t rgb_key = PackColorRgb24(solid_color);
    {
        std::unique_lock lock(mutex_);
        if (last_synced_solid_color_rgb_.has_value() &&
            *last_synced_solid_color_rgb_ == rgb_key &&
            last_synced_system_wallpaper_path_.empty()) {
            return;
        }
        last_synced_solid_color_rgb_ = rgb_key;
        last_synced_system_wallpaper_path_.clear();
    }

    const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    if (lifetime == nullptr || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }

    auto apply_fn = [this, lifetime, solid_color]() noexcept {
        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }
        applying_system_wallpaper_depth_.fetch_add(1, std::memory_order_acq_rel);
        last_self_sync_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        // Session-only sync on startup/refresh: avoid wiping HKCU\Control Panel\Desktop\WallPaper on disk.
        (void)core::ThemeManager::ApplySystemSolidColorWallpaper(solid_color, /*persist_to_registry=*/false);
        last_self_sync_tick_ms_.store(::GetTickCount64(), std::memory_order_release);
        applying_system_wallpaper_depth_.fetch_sub(1, std::memory_order_acq_rel);
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(apply_fn));
    } else {
        apply_fn();
    }
}

void WallpaperRenderer::SubmitAsyncDecode(
    HMONITOR monitor,
    uint64_t spec_key,
    bool is_portrait,
    uint32_t width_px,
    uint32_t height_px,
    std::wstring landscape_path,
    std::wstring portrait_path,
    std::wstring sys_path,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    const std::shared_ptr<AsyncLifetime> lifetime = async_lifetime_;
    if (lifetime == nullptr || !lifetime->alive.load(std::memory_order_acquire)) {
        return;
    }
    const uint64_t token = generation_token_.load(std::memory_order_acquire);

    std::filesystem::path cache_dir_snapshot;
    {
        std::shared_lock lock(mutex_);
        cache_dir_snapshot = cache_dir_;
    }

    auto worker_fn = [this,
                      lifetime,
                      token,
                      monitor,
                      spec_key,
                      is_portrait,
                      width_px,
                      height_px,
                      fit_mode,
                      matte_color,
                      cache_dir = std::move(cache_dir_snapshot),
                      landscape = std::move(landscape_path),
                      portrait = std::move(portrait_path),
                      sys = std::move(sys_path)]() mutable {
        if (!lifetime->alive.load(std::memory_order_acquire) ||
            generation_token_.load(std::memory_order_acquire) != token) {
            return;
        }

        std::wstring resolved_path;
        std::wstring cached_dib_name;
        bool wrote_new_cache = false;
        auto decode_res = DecodeAndScaleWallpaperToGdiBitmapWithFallback(
            is_portrait,
            width_px,
            height_px,
            landscape,
            portrait,
            sys,
            &resolved_path,
            cache_dir,
            &cached_dib_name,
            &wrote_new_cache,
            fit_mode,
            matte_color);

        if (!lifetime->alive.load(std::memory_order_acquire)) {
            return;
        }

        auto finalize_on_main = [this,
                                 lifetime,
                                 token,
                                 monitor,
                                 spec_key,
                                 is_portrait,
                                 width_px,
                                 height_px,
                                 wrote_new_cache,
                                 dib_name = std::move(cached_dib_name),
                                 resolved = std::move(resolved_path),
                                 res = std::move(decode_res)]() mutable {
            if (!lifetime->alive.load(std::memory_order_acquire) ||
                generation_token_.load(std::memory_order_acquire) != token ||
                render_engine_ == nullptr) {
                return;
            }

            std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
            if (res.IsOk() && res.Value() != nullptr && res.Value()->BindMemDc() && res.Value()->IsValid()) {
                gdi_bmp = std::move(res.Value());
            }

            WallpaperReadyCallback ready_cb;
            std::wstring path_to_sync;
            {
                std::unique_lock lock(mutex_);
                in_flight_keys_.erase(spec_key);
                if (gdi_bmp != nullptr && gdi_bmp->IsValid()) {
                    path_to_sync = resolved;
                    for (auto& [mon_h, b] : monitor_bindings_) {
                        (void)mon_h;
                        if (b.active_cache_key == spec_key) {
                            b.displayed_bitmap = gdi_bmp;
                        }
                    }
                    CachedWallpaperTexture entry;
                    entry.cache_key = spec_key;
                    entry.width_px = width_px;
                    entry.height_px = height_px;
                    entry.is_portrait = is_portrait;
                    entry.is_fallback_only = false;
                    entry.resolved_path = std::move(resolved);
                    entry.cached_dib_filename = std::move(dib_name);
                    entry.gdi_bitmap = std::move(gdi_bmp);
                    texture_cache_[spec_key] = std::move(entry);
                } else {
                    for (auto& [mon_h, b] : monitor_bindings_) {
                        (void)mon_h;
                        if (b.active_cache_key == spec_key) {
                            b.displayed_bitmap.reset();
                        }
                    }
                    CachedWallpaperTexture fallback_entry;
                    fallback_entry.cache_key = spec_key;
                    fallback_entry.width_px = width_px;
                    fallback_entry.height_px = height_px;
                    fallback_entry.is_portrait = is_portrait;
                    fallback_entry.is_fallback_only = true;
                    texture_cache_[spec_key] = std::move(fallback_entry);
                }
                ready_cb = on_ready_;
            }

            if (wrote_new_cache) {
                if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
                    thread_pool_->SubmitMta([this, lifetime, width_px, height_px]() {
                        if (lifetime->alive.load(std::memory_order_acquire)) {
                            PruneStaleDiskCacheFiles(width_px, height_px);
                        }
                    });
                } else {
                    PruneStaleDiskCacheFiles(width_px, height_px);
                }
            }

            if (!path_to_sync.empty()) {
                SyncOsSessionWallpaperAsync(std::move(path_to_sync));
            }

            if (ready_cb) {
                ready_cb(monitor);
            }
        };

        if (event_bus_ != nullptr && !event_bus_->IsMainThread()) {
            event_bus_->PostCallbackToMainThread(std::move(finalize_on_main));
        } else {
            finalize_on_main();
        }
    };

    if (thread_pool_ != nullptr && thread_pool_->IsRunning()) {
        thread_pool_->SubmitMta(std::move(worker_fn));
    } else {
        worker_fn();
    }
}

void WallpaperRenderer::RefreshAllMonitors() {
    generation_token_.fetch_add(1, std::memory_order_acq_rel);

    core::ResolvedTheme theme{};
    if (theme_manager_ != nullptr) {
        theme = theme_manager_->GetResolvedTheme();
    }

    std::vector<MonitorBinding> snapshot;
    {
        std::unique_lock lock(mutex_);
        fallback_solid_color_ = theme.fallback_solid_color;
        texture_cache_.clear();
        in_flight_keys_.clear();
        snapshot.reserve(monitor_bindings_.size());
        for (auto& [mon, b] : monitor_bindings_) {
            (void)mon;
            if (theme.wallpaper_mode == core::WallpaperMode::Solid) {
                b.displayed_bitmap.reset();
            }
            snapshot.push_back(b);
        }
    }

    if (theme.wallpaper_mode == core::WallpaperMode::Solid && snapshot.empty()) {
        SyncOsSessionSolidWallpaperAsync(theme.fallback_solid_color);
        return;
    }

    for (const auto& b : snapshot) {
        EnsureMonitorWallpaper(
            b.monitor,
            static_cast<int32_t>(b.width_px),
            static_cast<int32_t>(b.height_px),
            b.is_portrait);
    }
}

void WallpaperRenderer::OnDeviceLostRecovered() {
    if (render_engine_ == nullptr) {
        return;
    }
    // GDI DIBSection bitmaps live in system memory and survive D3D11/D2D Device Lost without re-decoding!
    // Only re-ensure any monitor binding that lacks a valid cache entry.
    std::vector<MonitorBinding> missing_bindings;
    {
        std::shared_lock lock(mutex_);
        for (const auto& [mon, b] : monitor_bindings_) {
            (void)mon;
            auto it = texture_cache_.find(b.active_cache_key);
            if (it == texture_cache_.end() ||
                (!it->second.is_fallback_only &&
                 (it->second.gdi_bitmap == nullptr || !it->second.gdi_bitmap->IsValid()))) {
                missing_bindings.push_back(b);
            }
        }
    }
    for (const auto& b : missing_bindings) {
        EnsureMonitorWallpaper(
            b.monitor,
            static_cast<int32_t>(b.width_px),
            static_cast<int32_t>(b.height_px),
            b.is_portrait);
    }
}

void WallpaperRenderer::TrimInactiveTextures() {
    {
        std::unique_lock lock(mutex_);
        std::unordered_set<uint64_t> active_keys;
        for (const auto& [mon, b] : monitor_bindings_) {
            (void)mon;
            active_keys.insert(b.active_cache_key);
        }

        for (auto it = texture_cache_.begin(); it != texture_cache_.end();) {
            if (!active_keys.contains(it->first)) {
                it = texture_cache_.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void WallpaperRenderer::PruneStaleDiskCacheFiles(
    uint32_t replaced_width_px,
    uint32_t replaced_height_px) noexcept {
    std::filesystem::path cache_dir;
    std::vector<std::wstring> active_filenames;
    {
        std::shared_lock lock(mutex_);
        cache_dir = cache_dir_;
        active_filenames.reserve(texture_cache_.size());
        for (const auto& [key, entry] : texture_cache_) {
            (void)key;
            if (!entry.cached_dib_filename.empty()) {
                active_filenames.push_back(entry.cached_dib_filename);
            }
        }
    }

    if (cache_dir.empty()) {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(cache_dir, ec) || !std::filesystem::is_directory(cache_dir, ec)) {
        return;
    }

    auto is_active_file = [&](const std::wstring& fname) noexcept -> bool {
        for (const auto& active : active_filenames) {
            if (::_wcsicmp(active.c_str(), fname.c_str()) == 0) {
                return true;
            }
        }
        return false;
    };

    const std::wstring same_dim_prefix =
        (replaced_width_px > 0 && replaced_height_px > 0)
            ? std::format(L"wp_{}x{}_", replaced_width_px, replaced_height_px)
            : std::wstring{};

    struct InactiveEntry {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime{};
    };
    std::vector<InactiveEntry> remaining_inactive;

    const auto now_ft = std::filesystem::file_time_type::clock::now();
    for (const auto& dir_entry : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (ec) {
            break;
        }
        std::error_code entry_ec;
        if (!dir_entry.is_regular_file(entry_ec)) {
            continue;
        }
        const std::filesystem::path p = dir_entry.path();
        const std::wstring fname = p.filename().wstring();
        const std::wstring ext = p.extension().wstring();

        if (::_wcsicmp(ext.c_str(), L".tmp") == 0) {
            const auto mtime = dir_entry.last_write_time(entry_ec);
            if (!entry_ec && (now_ft > mtime) &&
                std::chrono::duration_cast<std::chrono::seconds>(now_ft - mtime).count() > 60) {
                const std::wstring ext_p = os::FileSystemUtils::ToExtendedLengthPath(p.wstring());
                (void)::DeleteFileW(ext_p.c_str());
            }
            continue;
        }

        if (::_wcsicmp(ext.c_str(), L".dib") != 0 || fname.rfind(L"wp_", 0) != 0) {
            continue;
        }

        if (is_active_file(fname)) {
            continue;
        }

        if (!same_dim_prefix.empty() &&
            fname.size() > same_dim_prefix.size() &&
            ::_wcsnicmp(fname.c_str(), same_dim_prefix.c_str(), same_dim_prefix.size()) == 0) {
            const std::wstring ext_p = os::FileSystemUtils::ToExtendedLengthPath(p.wstring());
            (void)::DeleteFileW(ext_p.c_str());
            continue;
        }

        InactiveEntry ie;
        ie.path = p;
        ie.mtime = dir_entry.last_write_time(entry_ec);
        remaining_inactive.push_back(std::move(ie));
    }

    if (remaining_inactive.size() > kMaxSpareInactiveDibCacheFiles) {
        std::sort(
            remaining_inactive.begin(),
            remaining_inactive.end(),
            [](const InactiveEntry& a, const InactiveEntry& b) {
                return a.mtime > b.mtime;
            });
        for (size_t i = kMaxSpareInactiveDibCacheFiles; i < remaining_inactive.size(); ++i) {
            const std::wstring ext_p =
                os::FileSystemUtils::ToExtendedLengthPath(remaining_inactive[i].path.wstring());
            (void)::DeleteFileW(ext_p.c_str());
        }
    }
}

HBITMAP WallpaperRenderer::GetMonitorWallpaperHBitmap(
    HMONITOR monitor,
    uint32_t* out_width_px,
    uint32_t* out_height_px) const noexcept {
    std::shared_lock lock(mutex_);
    auto bind_it = monitor_bindings_.find(monitor);
    if (bind_it == monitor_bindings_.end()) {
        return nullptr;
    }
    std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
    auto cache_it = texture_cache_.find(bind_it->second.active_cache_key);
    if (cache_it != texture_cache_.end()) {
        if (!cache_it->second.is_fallback_only &&
            cache_it->second.gdi_bitmap != nullptr &&
            cache_it->second.gdi_bitmap->IsValid()) {
            gdi_bmp = cache_it->second.gdi_bitmap;
        }
    } else if (bind_it->second.displayed_bitmap != nullptr &&
               bind_it->second.displayed_bitmap->IsValid()) {
        gdi_bmp = bind_it->second.displayed_bitmap;
    }
    if (gdi_bmp == nullptr) {
        return nullptr;
    }
    if (out_width_px != nullptr) {
        *out_width_px = gdi_bmp->width_px;
    }
    if (out_height_px != nullptr) {
        *out_height_px = gdi_bmp->height_px;
    }
    return gdi_bmp->hbitmap;
}

ColorRgba WallpaperRenderer::GetFallbackSolidColor() const noexcept {
    std::shared_lock lock(mutex_);
    return fallback_solid_color_;
}

bool WallpaperRenderer::BlitMonitorWallpaperToDc(
    HDC dst_dc,
    HMONITOR monitor,
    const RectI& dst_rect_px,
    PointI src_origin_px) const noexcept {
    if (dst_dc == nullptr || dst_rect_px.IsEmpty()) {
        return false;
    }

    std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
    ColorRgba fallback_color;
    {
        std::shared_lock lock(mutex_);
        fallback_color = fallback_solid_color_;
        auto bind_it = monitor_bindings_.find(monitor);
        if (bind_it != monitor_bindings_.end()) {
            auto cache_it = texture_cache_.find(bind_it->second.active_cache_key);
            if (cache_it != texture_cache_.end()) {
                if (!cache_it->second.is_fallback_only &&
                    cache_it->second.gdi_bitmap != nullptr &&
                    cache_it->second.gdi_bitmap->IsValid()) {
                    gdi_bmp = cache_it->second.gdi_bitmap;
                }
            } else if (bind_it->second.displayed_bitmap != nullptr &&
                       bind_it->second.displayed_bitmap->IsValid()) {
                gdi_bmp = bind_it->second.displayed_bitmap;
            }
        }
    }

    const int32_t w = dst_rect_px.Width();
    const int32_t h = dst_rect_px.Height();

    if (gdi_bmp != nullptr &&
        src_origin_px.x >= 0 &&
        src_origin_px.y >= 0 &&
        static_cast<uint32_t>(src_origin_px.x + w) <= gdi_bmp->width_px &&
        static_cast<uint32_t>(src_origin_px.y + h) <= gdi_bmp->height_px) {
        return ::BitBlt(
                   dst_dc,
                   dst_rect_px.left,
                   dst_rect_px.top,
                   w,
                   h,
                   gdi_bmp->mem_dc,
                   src_origin_px.x,
                   src_origin_px.y,
                   SRCCOPY) != FALSE;
    }

    // Tier 3 Fallback Solid Color (or out-of-bounds safety fill):
    // Fill a lazily-cached 32bpp opaque PBGRA DIBSection tile and blit exact integer strips
    // via ::BitBlt (SRCCOPY) so every pixel has Alpha = 0xFF with zero stretching seam
    // artifacts and rounding identical to D2D Clear().
    const uint8_t r_byte = static_cast<uint8_t>(std::clamp<long>(std::lround(fallback_color.r * 255.0f), 0L, 255L));
    const uint8_t g_byte = static_cast<uint8_t>(std::clamp<long>(std::lround(fallback_color.g * 255.0f), 0L, 255L));
    const uint8_t b_byte = static_cast<uint8_t>(std::clamp<long>(std::lround(fallback_color.b * 255.0f), 0L, 255L));
    const uint32_t opaque_bgra_pixel =
        (0xFFu << 24) |
        (static_cast<uint32_t>(r_byte) << 16) |
        (static_cast<uint32_t>(g_byte) << 8) |
        static_cast<uint32_t>(b_byte);

    std::lock_guard<std::mutex> tile_lock(solid_tile_mutex_);
    bool needs_fill = false;
    if (solid_tile_bitmap_ == nullptr || !solid_tile_bitmap_->IsValid()) {
        auto tile = AllocateGdiWallpaperBitmap(kSolidTileWidthPx, kSolidTileHeightPx);
        if (tile != nullptr && tile->BindMemDc() && tile->IsValid()) {
            solid_tile_bitmap_ = std::move(tile);
            needs_fill = true;
        } else {
            solid_tile_bitmap_.reset();
            solid_tile_bgra_ = 0;
            return false;
        }
    } else if (solid_tile_bgra_ != opaque_bgra_pixel) {
        needs_fill = true;
    }

    if (needs_fill) {
        FillPbgraBuffer(
            solid_tile_bitmap_->dib_bits,
            solid_tile_bitmap_->width_px,
            solid_tile_bitmap_->height_px,
            solid_tile_bitmap_->stride,
            opaque_bgra_pixel);
        ::GdiFlush();
        solid_tile_bgra_ = opaque_bgra_pixel;
    }

    bool all_ok = true;
    for (int32_t y = 0; y < h; y += static_cast<int32_t>(kSolidTileHeightPx)) {
        const int32_t strip_h = (std::min)(static_cast<int32_t>(kSolidTileHeightPx), h - y);
        for (int32_t x = 0; x < w; x += static_cast<int32_t>(kSolidTileWidthPx)) {
            const int32_t strip_w = (std::min)(static_cast<int32_t>(kSolidTileWidthPx), w - x);
            if (::BitBlt(
                    dst_dc,
                    dst_rect_px.left + x,
                    dst_rect_px.top + y,
                    strip_w,
                    strip_h,
                    solid_tile_bitmap_->mem_dc,
                    0,
                    0,
                    SRCCOPY) == FALSE) {
                all_ok = false;
            }
        }
    }
    return all_ok;
}

bool WallpaperRenderer::CopyMonitorWallpaperRegionToBitmap(
    HMONITOR monitor,
    const RectI& src_rect_px,
    ID2D1Bitmap1* dst_bitmap,
    PointI dst_origin_px) const noexcept {
    if (dst_bitmap == nullptr || src_rect_px.IsEmpty() || dst_origin_px.x < 0 || dst_origin_px.y < 0) {
        return false;
    }

    std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
    {
        std::shared_lock lock(mutex_);
        auto bind_it = monitor_bindings_.find(monitor);
        if (bind_it != monitor_bindings_.end()) {
            auto cache_it = texture_cache_.find(bind_it->second.active_cache_key);
            if (cache_it != texture_cache_.end()) {
                if (!cache_it->second.is_fallback_only &&
                    cache_it->second.gdi_bitmap != nullptr &&
                    cache_it->second.gdi_bitmap->IsValid()) {
                    gdi_bmp = cache_it->second.gdi_bitmap;
                }
            } else if (bind_it->second.displayed_bitmap != nullptr &&
                       bind_it->second.displayed_bitmap->IsValid()) {
                gdi_bmp = bind_it->second.displayed_bitmap;
            }
        }
    }

    if (gdi_bmp == nullptr) {
        return false;
    }

    const int32_t clamped_left = (std::max)(0, src_rect_px.left);
    const int32_t clamped_top = (std::max)(0, src_rect_px.top);
    const int32_t clamped_right = (std::min)(static_cast<int32_t>(gdi_bmp->width_px), src_rect_px.right);
    const int32_t clamped_bottom = (std::min)(static_cast<int32_t>(gdi_bmp->height_px), src_rect_px.bottom);
    if (clamped_right <= clamped_left || clamped_bottom <= clamped_top) {
        return false;
    }

    const uint32_t copy_w = static_cast<uint32_t>(clamped_right - clamped_left);
    const uint32_t copy_h = static_cast<uint32_t>(clamped_bottom - clamped_top);
    const uint32_t dst_x = static_cast<uint32_t>(dst_origin_px.x + (clamped_left - src_rect_px.left));
    const uint32_t dst_y = static_cast<uint32_t>(dst_origin_px.y + (clamped_top - src_rect_px.top));

    const D2D1_RECT_U dst_rect = D2D1::RectU(dst_x, dst_y, dst_x + copy_w, dst_y + copy_h);
    const uint8_t* src_ptr =
        gdi_bmp->dib_bits +
        static_cast<size_t>(clamped_top) * gdi_bmp->stride +
        static_cast<size_t>(clamped_left) * 4u;

    const HRESULT hr = dst_bitmap->CopyFromMemory(&dst_rect, src_ptr, gdi_bmp->stride);
    return SUCCEEDED(hr);
}

void WallpaperRenderer::PaintMonitorWallpaper(
    const ui::PaintContext& ctx,
    HMONITOR monitor,
    const RectF& target_rect_dip) {
    if (!ctx.IsValid() || target_rect_dip.IsEmpty() || precomposited_pass_depth_ > 0) {
        return;
    }

    std::shared_ptr<GdiWallpaperBitmap> gdi_bmp;
    ColorRgba fallback_color;
    {
        std::shared_lock lock(mutex_);
        fallback_color = fallback_solid_color_;
        auto bind_it = monitor_bindings_.find(monitor);
        if (bind_it != monitor_bindings_.end()) {
            auto cache_it = texture_cache_.find(bind_it->second.active_cache_key);
            if (cache_it != texture_cache_.end()) {
                if (!cache_it->second.is_fallback_only &&
                    cache_it->second.gdi_bitmap != nullptr &&
                    cache_it->second.gdi_bitmap->IsValid()) {
                    gdi_bmp = cache_it->second.gdi_bitmap;
                }
            } else if (bind_it->second.displayed_bitmap != nullptr &&
                       bind_it->second.displayed_bitmap->IsValid()) {
                gdi_bmp = bind_it->second.displayed_bitmap;
            }
        }
    }

    const RectF paint_dip = ctx.clip_rect_dip.IsEmpty()
        ? target_rect_dip
        : target_rect_dip.Intersect(ctx.clip_rect_dip);
    if (paint_dip.IsEmpty()) {
        return;
    }

    const D2D1_RECT_F dest_rect = D2D1::RectF(
        paint_dip.left,
        paint_dip.top,
        paint_dip.right,
        paint_dip.bottom);

    auto paint_fallback = [&]() {
        if (ctx.brushes == nullptr) {
            return;
        }
        ID2D1Brush* fallback_brush = ctx.brushes->GetBrush(core::ThemeBrushRole::WallpaperFallback);
        if (fallback_brush == nullptr) {
            fallback_brush = ctx.brushes->GetOrCreateSolidBrush(fallback_color);
        }
        if (fallback_brush != nullptr) {
            ctx.dc->FillRectangle(dest_rect, fallback_brush);
        }
    };

    if (gdi_bmp == nullptr) {
        paint_fallback();
        return;
    }

    const float scale = (ctx.scale_factor > 0.0f) ? ctx.scale_factor : 1.0f;
    const int32_t src_left = std::clamp(
        static_cast<int32_t>(std::floor((paint_dip.left - target_rect_dip.left) * scale)),
        0,
        static_cast<int32_t>(gdi_bmp->width_px));
    const int32_t src_top = std::clamp(
        static_cast<int32_t>(std::floor((paint_dip.top - target_rect_dip.top) * scale)),
        0,
        static_cast<int32_t>(gdi_bmp->height_px));
    const int32_t src_right = std::clamp(
        static_cast<int32_t>(std::ceil((paint_dip.right - target_rect_dip.left) * scale)),
        src_left,
        static_cast<int32_t>(gdi_bmp->width_px));
    const int32_t src_bottom = std::clamp(
        static_cast<int32_t>(std::ceil((paint_dip.bottom - target_rect_dip.top) * scale)),
        src_top,
        static_cast<int32_t>(gdi_bmp->height_px));

    const uint32_t sub_w = static_cast<uint32_t>((std::max)(0, src_right - src_left));
    const uint32_t sub_h = static_cast<uint32_t>((std::max)(0, src_bottom - src_top));
    if (sub_w == 0 || sub_h == 0) {
        paint_fallback();
        return;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        static_cast<float>(kDefaultSystemDpi),
        static_cast<float>(kDefaultSystemDpi));

    const uint8_t* src_ptr =
        gdi_bmp->dib_bits +
        static_cast<size_t>(src_top) * gdi_bmp->stride +
        static_cast<size_t>(src_left) * 4u;

    Microsoft::WRL::ComPtr<ID2D1Bitmap1> temp_tile;
    const HRESULT hr = ctx.dc->CreateBitmap(
        D2D1::SizeU(sub_w, sub_h),
        src_ptr,
        gdi_bmp->stride,
        &props,
        &temp_tile);
    if (FAILED(hr) || temp_tile == nullptr) {
        paint_fallback();
        return;
    }

    ctx.dc->DrawBitmap(
        temp_tile.Get(),
        dest_rect,
        1.0f,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}

Result<std::shared_ptr<WallpaperRenderer::GdiWallpaperBitmap>>
WallpaperRenderer::DecodeAndScaleWallpaperToGdiBitmapWithFallback(
    bool is_portrait,
    uint32_t target_width_px,
    uint32_t target_height_px,
    std::wstring_view configured_landscape_path,
    std::wstring_view configured_portrait_path,
    std::wstring_view system_registry_path,
    std::wstring* out_resolved_path,
    const std::filesystem::path& cache_dir,
    std::wstring* out_cached_dib_filename,
    bool* out_wrote_new_cache_file,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    if (out_cached_dib_filename != nullptr) {
        out_cached_dib_filename->clear();
    }
    if (out_wrote_new_cache_file != nullptr) {
        *out_wrote_new_cache_file = false;
    }

    // Build ordered candidate list for 3-tier fallback:
    // - Portrait: 1) wallpaper_portrait -> 2) wallpaper_landscape (center-cropped) -> 3) Registry wallpaper
    // - Landscape: 1) wallpaper_landscape -> 2) Registry wallpaper
    std::vector<std::wstring> candidates;
    candidates.reserve(3);

    auto add_candidate = [&](std::wstring_view raw_path) {
        if (raw_path.empty()) {
            return;
        }
        std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(raw_path);
        if (!expanded.empty()) {
            candidates.push_back(std::move(expanded));
        }
    };

    if (is_portrait) {
        add_candidate(configured_portrait_path);
        add_candidate(configured_landscape_path);
        add_candidate(system_registry_path);
    } else {
        add_candidate(configured_landscape_path);
        add_candidate(system_registry_path);
    }

    for (const auto& candidate : candidates) {
        std::error_code ec;
        const std::filesystem::path fs_path(os::FileSystemUtils::ToExtendedLengthPath(candidate));
        if (!std::filesystem::exists(fs_path, ec) || !std::filesystem::is_regular_file(fs_path, ec)) {
            continue;
        }

        std::wstring dib_name;
        bool wrote_new = false;
        auto decoded = DecodeImageCoverCropToGdiBitmap(
            fs_path,
            target_width_px,
            target_height_px,
            cache_dir,
            &dib_name,
            &wrote_new,
            fit_mode,
            matte_color);
        if (decoded.IsOk() && decoded.Value() != nullptr && decoded.Value()->dib_bits != nullptr) {
            if (out_resolved_path != nullptr) {
                *out_resolved_path = candidate;
            }
            if (out_cached_dib_filename != nullptr) {
                *out_cached_dib_filename = std::move(dib_name);
            }
            if (out_wrote_new_cache_file != nullptr) {
                *out_wrote_new_cache_file = wrote_new;
            }
            return decoded;
        }
    }

    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
        ErrorCode::NotFound,
        L"No valid wallpaper image available; using fallback solid color");
}

Result<core::CpuBitmapData> WallpaperRenderer::DecodeAndScaleWallpaperWithFallback(
    bool is_portrait,
    uint32_t target_width_px,
    uint32_t target_height_px,
    std::wstring_view configured_landscape_path,
    std::wstring_view configured_portrait_path,
    std::wstring_view system_registry_path,
    std::wstring* out_resolved_path,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    auto gdi_res = DecodeAndScaleWallpaperToGdiBitmapWithFallback(
        is_portrait,
        target_width_px,
        target_height_px,
        configured_landscape_path,
        configured_portrait_path,
        system_registry_path,
        out_resolved_path,
        {},
        nullptr,
        nullptr,
        fit_mode,
        matte_color);
    if (gdi_res.IsError() || gdi_res.Value() == nullptr || gdi_res.Value()->dib_bits == nullptr) {
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::NotFound,
            L"No valid wallpaper image available; using fallback solid color");
    }

    const auto& gdi_bmp = gdi_res.Value();
    core::CpuBitmapData out_data;
    out_data.width = gdi_bmp->width_px;
    out_data.height = gdi_bmp->height_px;
    out_data.stride = gdi_bmp->stride;
    const size_t total_bytes = static_cast<size_t>(out_data.stride) * static_cast<size_t>(out_data.height);
    out_data.pixels_pbgra.resize(total_bytes);
    std::memcpy(out_data.pixels_pbgra.data(), gdi_bmp->dib_bits, total_bytes);
    return Result<core::CpuBitmapData>::Ok(std::move(out_data));
}

Result<std::shared_ptr<WallpaperRenderer::GdiWallpaperBitmap>>
WallpaperRenderer::DecodeImageCoverCropToGdiBitmap(
    const std::filesystem::path& file_path,
    uint32_t target_width_px,
    uint32_t target_height_px,
    const std::filesystem::path& cache_dir,
    std::wstring* out_cached_dib_filename,
    bool* out_wrote_new_cache_file,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    if (out_cached_dib_filename != nullptr) {
        out_cached_dib_filename->clear();
    }
    if (out_wrote_new_cache_file != nullptr) {
        *out_wrote_new_cache_file = false;
    }

    if (target_width_px == 0 || target_height_px == 0 ||
        target_width_px > kMaxWallpaperTargetDimPx ||
        target_height_px > kMaxWallpaperTargetDimPx) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::InvalidArgument,
            L"Invalid target wallpaper dimensions");
    }

    const std::filesystem::path ext_src_path(
        os::FileSystemUtils::ToExtendedLengthPath(file_path.wstring()));
    uint64_t src_file_size = 0;
    uint64_t src_write_time = 0;
    std::wstring dib_cache_filename;
    if (!cache_dir.empty() &&
        QueryRegularFileStamp(ext_src_path, src_file_size, src_write_time)) {
        dib_cache_filename = BuildDibCacheFilename(
            ext_src_path,
            src_file_size,
            src_write_time,
            target_width_px,
            target_height_px,
            core::WallpaperMode::Image,
            fit_mode,
            matte_color);
        auto cached_bmp = TryOpenMappedGdiWallpaperBitmap(
            cache_dir / dib_cache_filename,
            target_width_px,
            target_height_px);
        if (cached_bmp != nullptr && cached_bmp->dib_bits != nullptr) {
            if (out_cached_dib_filename != nullptr) {
                *out_cached_dib_filename = std::move(dib_cache_filename);
            }
            return Result<std::shared_ptr<GdiWallpaperBitmap>>::Ok(std::move(cached_bmp));
        }
    }

    auto factory_res = core::RenderEngine::CreateWorkerWicFactory();
    if (factory_res.IsError() || factory_res.Value() == nullptr) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::ComError,
            L"Failed to create WIC factory");
    }
    auto wic_factory = factory_res.Value();

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wic_factory->CreateDecoderFromFilename(
        ext_src_path.c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,
        &decoder);
    if (FAILED(hr) || decoder == nullptr) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::IoError,
            L"WIC CreateDecoderFromFilename failed",
            hr);
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || frame == nullptr) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::ParseError,
            L"WIC GetFrame(0) failed",
            hr);
    }

    UINT src_w = 0;
    UINT src_h = 0;
    hr = frame->GetSize(&src_w, &src_h);
    if (FAILED(hr) || src_w == 0 || src_h == 0 ||
        src_w > kMaxWallpaperSourceDimPx ||
        src_h > kMaxWallpaperSourceDimPx ||
        (static_cast<uint64_t>(src_w) * static_cast<uint64_t>(src_h)) > kMaxWallpaperSourceTotalPixels) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::InvalidArgument,
            L"WIC frame exceeds safe pixel dimensions",
            hr);
    }

    Microsoft::WRL::ComPtr<IWICBitmapSource> source_stage = frame;
    uint32_t stage_w = target_width_px;
    uint32_t stage_h = target_height_px;
    uint32_t dst_x = 0;
    uint32_t dst_y = 0;

    if (fit_mode == core::WallpaperFitMode::Fill) {
        // Prefer Scale-then-Crop so IWICBitmapScaler attaches directly to IWICBitmapFrameDecode,
        // allowing WIC's JPEG decoder to execute hardware IDCT block downscaling (1/2, 1/4, 1/8)
        // and scanline streaming without expanding 4K/8K source frames onto the process Heap.
        const uint64_t lhs = static_cast<uint64_t>(src_w) * static_cast<uint64_t>(target_height_px);
        const uint64_t rhs = static_cast<uint64_t>(target_width_px) * static_cast<uint64_t>(src_h);

        UINT scaled_w = target_width_px;
        UINT scaled_h = target_height_px;
        bool use_scale_first = true;
        if (lhs > rhs) {
            const double exact_w =
                static_cast<double>(src_w) * static_cast<double>(target_height_px) / static_cast<double>(src_h);
            const long long rounded_w = std::llround(exact_w);
            if (rounded_w <= 0 || rounded_w > static_cast<long long>(kMaxWallpaperTargetDimPx)) {
                use_scale_first = false;
            } else {
                scaled_w = (std::max)(target_width_px, static_cast<UINT>(rounded_w));
            }
        } else if (lhs < rhs) {
            const double exact_h =
                static_cast<double>(src_h) * static_cast<double>(target_width_px) / static_cast<double>(src_w);
            const long long rounded_h = std::llround(exact_h);
            if (rounded_h <= 0 || rounded_h > static_cast<long long>(kMaxWallpaperTargetDimPx)) {
                use_scale_first = false;
            } else {
                scaled_h = (std::max)(target_height_px, static_cast<UINT>(rounded_h));
            }
        }

        if (use_scale_first) {
            if (scaled_w != src_w || scaled_h != src_h) {
                Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                hr = wic_factory->CreateBitmapScaler(&scaler);
                if (FAILED(hr) || scaler == nullptr) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ComError,
                        L"WIC CreateBitmapScaler failed",
                        hr);
                }
                hr = scaler->Initialize(
                    source_stage.Get(),
                    scaled_w,
                    scaled_h,
                    WICBitmapInterpolationModeHighQualityCubic);
                if (FAILED(hr)) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ParseError,
                        L"WIC BitmapScaler Initialize failed",
                        hr);
                }
                source_stage = scaler;
            }

            if (scaled_w != target_width_px || scaled_h != target_height_px) {
                const WICRect dst_crop_rect{
                    static_cast<INT>((scaled_w - target_width_px) / 2u),
                    static_cast<INT>((scaled_h - target_height_px) / 2u),
                    static_cast<INT>(target_width_px),
                    static_cast<INT>(target_height_px),
                };
                Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
                hr = wic_factory->CreateBitmapClipper(&clipper);
                if (FAILED(hr) || clipper == nullptr) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ComError,
                        L"WIC CreateBitmapClipper failed",
                        hr);
                }
                hr = clipper->Initialize(source_stage.Get(), &dst_crop_rect);
                if (FAILED(hr)) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ParseError,
                        L"WIC BitmapClipper Initialize failed",
                        hr);
                }
                source_stage = clipper;
            }
        } else {
            // Extreme aspect-ratio fallback: crop in source space first, then scale.
            UINT crop_w = src_w;
            UINT crop_h = src_h;
            if (lhs > rhs) {
                const double exact_w =
                    static_cast<double>(src_h) * static_cast<double>(target_width_px) / static_cast<double>(target_height_px);
                crop_w = std::clamp(static_cast<UINT>(std::lround(exact_w)), 1u, src_w);
            } else if (lhs < rhs) {
                const double exact_h =
                    static_cast<double>(src_w) * static_cast<double>(target_height_px) / static_cast<double>(target_width_px);
                crop_h = std::clamp(static_cast<UINT>(std::lround(exact_h)), 1u, src_h);
            }

            if (crop_w != src_w || crop_h != src_h) {
                const WICRect src_crop_rect{
                    static_cast<INT>((src_w - crop_w) / 2u),
                    static_cast<INT>((src_h - crop_h) / 2u),
                    static_cast<INT>(crop_w),
                    static_cast<INT>(crop_h),
                };
                Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
                hr = wic_factory->CreateBitmapClipper(&clipper);
                if (FAILED(hr) || clipper == nullptr) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ComError,
                        L"WIC CreateBitmapClipper failed",
                        hr);
                }
                hr = clipper->Initialize(frame.Get(), &src_crop_rect);
                if (FAILED(hr)) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ParseError,
                        L"WIC BitmapClipper Initialize failed",
                        hr);
                }
                source_stage = clipper;
            }

            if (crop_w != target_width_px || crop_h != target_height_px) {
                Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                hr = wic_factory->CreateBitmapScaler(&scaler);
                if (FAILED(hr) || scaler == nullptr) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ComError,
                        L"WIC CreateBitmapScaler failed",
                        hr);
                }
                hr = scaler->Initialize(
                    source_stage.Get(),
                    target_width_px,
                    target_height_px,
                    WICBitmapInterpolationModeHighQualityCubic);
                if (FAILED(hr)) {
                    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                        ErrorCode::ParseError,
                        L"WIC BitmapScaler Initialize failed",
                        hr);
                }
                source_stage = scaler;
            }
        }
    } else if (fit_mode == core::WallpaperFitMode::Stretch) {
        if (src_w != target_width_px || src_h != target_height_px) {
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            hr = wic_factory->CreateBitmapScaler(&scaler);
            if (FAILED(hr) || scaler == nullptr) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ComError,
                    L"WIC CreateBitmapScaler failed",
                    hr);
            }
            hr = scaler->Initialize(
                frame.Get(),
                target_width_px,
                target_height_px,
                WICBitmapInterpolationModeHighQualityCubic);
            if (FAILED(hr)) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ParseError,
                    L"WIC BitmapScaler Initialize failed",
                    hr);
            }
            source_stage = scaler;
        }
    } else if (fit_mode == core::WallpaperFitMode::Fit) {
        const uint64_t lhs = static_cast<uint64_t>(src_w) * static_cast<uint64_t>(target_height_px);
        const uint64_t rhs = static_cast<uint64_t>(target_width_px) * static_cast<uint64_t>(src_h);

        UINT fit_w = target_width_px;
        UINT fit_h = target_height_px;
        if (lhs > rhs) {
            const double exact_h =
                static_cast<double>(src_h) * static_cast<double>(target_width_px) / static_cast<double>(src_w);
            fit_h = static_cast<UINT>(
                std::clamp(std::llround(exact_h), 1LL, static_cast<long long>(target_height_px)));
        } else if (lhs < rhs) {
            const double exact_w =
                static_cast<double>(src_w) * static_cast<double>(target_height_px) / static_cast<double>(src_h);
            fit_w = static_cast<UINT>(
                std::clamp(std::llround(exact_w), 1LL, static_cast<long long>(target_width_px)));
        }

        if (fit_w != src_w || fit_h != src_h) {
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            hr = wic_factory->CreateBitmapScaler(&scaler);
            if (FAILED(hr) || scaler == nullptr) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ComError,
                    L"WIC CreateBitmapScaler failed",
                    hr);
            }
            hr = scaler->Initialize(
                frame.Get(),
                fit_w,
                fit_h,
                WICBitmapInterpolationModeHighQualityCubic);
            if (FAILED(hr)) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ParseError,
                    L"WIC BitmapScaler Initialize failed",
                    hr);
            }
            source_stage = scaler;
        }
        stage_w = fit_w;
        stage_h = fit_h;
        dst_x = (target_width_px - fit_w) / 2u;
        dst_y = (target_height_px - fit_h) / 2u;
    } else if (fit_mode == core::WallpaperFitMode::Center) {
        const UINT copy_w = (std::min)(src_w, target_width_px);
        const UINT copy_h = (std::min)(src_h, target_height_px);
        const UINT src_x = (src_w > target_width_px) ? ((src_w - target_width_px) / 2u) : 0u;
        const UINT src_y = (src_h > target_height_px) ? ((src_h - target_height_px) / 2u) : 0u;
        dst_x = (target_width_px > src_w) ? ((target_width_px - src_w) / 2u) : 0u;
        dst_y = (target_height_px > src_h) ? ((target_height_px - src_h) / 2u) : 0u;

        if (copy_w != src_w || copy_h != src_h) {
            const WICRect center_crop_rect{
                static_cast<INT>(src_x),
                static_cast<INT>(src_y),
                static_cast<INT>(copy_w),
                static_cast<INT>(copy_h),
            };
            Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
            hr = wic_factory->CreateBitmapClipper(&clipper);
            if (FAILED(hr) || clipper == nullptr) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ComError,
                    L"WIC CreateBitmapClipper failed",
                    hr);
            }
            hr = clipper->Initialize(frame.Get(), &center_crop_rect);
            if (FAILED(hr)) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ParseError,
                    L"WIC BitmapClipper Initialize failed",
                    hr);
            }
            source_stage = clipper;
        }
        stage_w = copy_w;
        stage_h = copy_h;
    } else {
        // WallpaperFitMode::Tile
        const UINT tile_w = (std::min)(src_w, target_width_px);
        const UINT tile_h = (std::min)(src_h, target_height_px);
        if (tile_w != src_w || tile_h != src_h) {
            const WICRect tile_clip_rect{
                0,
                0,
                static_cast<INT>(tile_w),
                static_cast<INT>(tile_h),
            };
            Microsoft::WRL::ComPtr<IWICBitmapClipper> clipper;
            hr = wic_factory->CreateBitmapClipper(&clipper);
            if (FAILED(hr) || clipper == nullptr) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ComError,
                    L"WIC CreateBitmapClipper failed",
                    hr);
            }
            hr = clipper->Initialize(frame.Get(), &tile_clip_rect);
            if (FAILED(hr)) {
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
                    ErrorCode::ParseError,
                    L"WIC BitmapClipper Initialize failed",
                    hr);
            }
            source_stage = clipper;
        }
        stage_w = tile_w;
        stage_h = tile_h;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    hr = wic_factory->CreateFormatConverter(&converter);
    if (FAILED(hr) || converter == nullptr) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::ComError,
            L"WIC CreateFormatConverter failed",
            hr);
    }

    hr = converter->Initialize(
        source_stage.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::ParseError,
            L"WIC FormatConverter Initialize failed",
            hr);
    }

    const uint32_t matte_pixel = PackOpaquePbgraPixel(matte_color);
    HRESULT copy_hr = S_OK;
    auto compose_to_target = [&](uint8_t* dst_bytes, uint32_t dst_stride) noexcept -> bool {
        constexpr UINT kBandRows = 64u;
        if (fit_mode == core::WallpaperFitMode::Fill ||
            fit_mode == core::WallpaperFitMode::Stretch) {
            for (UINT y = 0; y < target_height_px; y += kBandRows) {
                const UINT rows = (std::min)(kBandRows, target_height_px - y);
                const WICRect band_rect{
                    0,
                    static_cast<INT>(y),
                    static_cast<INT>(target_width_px),
                    static_cast<INT>(rows),
                };
                const UINT band_bytes = dst_stride * rows;
                copy_hr = converter->CopyPixels(
                    &band_rect,
                    dst_stride,
                    band_bytes,
                    dst_bytes + static_cast<size_t>(y) * dst_stride);
                if (FAILED(copy_hr)) {
                    return false;
                }
            }
            return true;
        }

        try {
            const uint32_t stage_stride = stage_w * 4u;
            const UINT max_band_rows = (std::min)(kBandRows, stage_h);
            std::vector<uint8_t> band_buf(
                static_cast<size_t>(stage_stride) * static_cast<size_t>(max_band_rows));

            if (fit_mode == core::WallpaperFitMode::Fit ||
                fit_mode == core::WallpaperFitMode::Center) {
                FillPbgraBuffer(dst_bytes, target_width_px, target_height_px, dst_stride, matte_pixel);
                for (UINT y = 0; y < stage_h; y += kBandRows) {
                    const UINT rows = (std::min)(kBandRows, stage_h - y);
                    const WICRect band_rect{
                        0,
                        static_cast<INT>(y),
                        static_cast<INT>(stage_w),
                        static_cast<INT>(rows),
                    };
                    copy_hr = converter->CopyPixels(
                        &band_rect,
                        stage_stride,
                        stage_stride * rows,
                        band_buf.data());
                    if (FAILED(copy_hr)) {
                        return false;
                    }
                    for (UINT r = 0; r < rows; ++r) {
                        const uint8_t* src_row = band_buf.data() + static_cast<size_t>(r) * stage_stride;
                        uint8_t* dst_row =
                            dst_bytes +
                            static_cast<size_t>(dst_y + y + r) * dst_stride +
                            static_cast<size_t>(dst_x) * 4u;
                        CompositePbgraRowOverOpaqueMatte(src_row, dst_row, stage_w, matte_pixel);
                    }
                }
                return true;
            }

            // WallpaperFitMode::Tile
            std::vector<uint8_t> composed_tile_row(stage_stride);
            for (UINT y = 0; y < stage_h; y += kBandRows) {
                const UINT rows = (std::min)(kBandRows, stage_h - y);
                const WICRect band_rect{
                    0,
                    static_cast<INT>(y),
                    static_cast<INT>(stage_w),
                    static_cast<INT>(rows),
                };
                copy_hr = converter->CopyPixels(
                    &band_rect,
                    stage_stride,
                    stage_stride * rows,
                    band_buf.data());
                if (FAILED(copy_hr)) {
                    return false;
                }
                for (UINT r = 0; r < rows; ++r) {
                    const uint32_t sy = y + r;
                    const uint8_t* src_row = band_buf.data() + static_cast<size_t>(r) * stage_stride;
                    CompositePbgraRowOverOpaqueMatte(
                        src_row,
                        composed_tile_row.data(),
                        stage_w,
                        matte_pixel);

                    uint8_t* first_dst_row = dst_bytes + static_cast<size_t>(sy) * dst_stride;
                    for (uint32_t x = 0; x < target_width_px; x += stage_w) {
                        const uint32_t chunk_px = (std::min)(stage_w, target_width_px - x);
                        std::memcpy(
                            first_dst_row + static_cast<size_t>(x) * 4u,
                            composed_tile_row.data(),
                            static_cast<size_t>(chunk_px) * 4u);
                    }
                    for (uint32_t dy = sy + stage_h; dy < target_height_px; dy += stage_h) {
                        std::memcpy(
                            dst_bytes + static_cast<size_t>(dy) * dst_stride,
                            first_dst_row,
                            dst_stride);
                    }
                }
            }
            return true;
        } catch (...) {
            copy_hr = E_OUTOFMEMORY;
            return false;
        }
    };

    // Primary path: stream/compose directly into a file-backed .dib cache
    // and open via CreateFileMappingW + CreateDIBSection(..., hSection, 0) -> 0 KB Private Bytes!
    if (!cache_dir.empty() && !dib_cache_filename.empty()) {
        if (WriteDibCacheFileMapped(
                cache_dir,
                dib_cache_filename,
                target_width_px,
                target_height_px,
                compose_to_target)) {
            auto mapped_bmp = TryOpenMappedGdiWallpaperBitmap(
                cache_dir / dib_cache_filename,
                target_width_px,
                target_height_px);
            if (mapped_bmp != nullptr && mapped_bmp->dib_bits != nullptr) {
                ::GdiFlush();
                if (out_cached_dib_filename != nullptr) {
                    *out_cached_dib_filename = std::move(dib_cache_filename);
                }
                if (out_wrote_new_cache_file != nullptr) {
                    *out_wrote_new_cache_file = true;
                }
                return Result<std::shared_ptr<GdiWallpaperBitmap>>::Ok(std::move(mapped_bmp));
            }
        }
    }

    // Defensive fallback (e.g. read-only media, disk full, or headless call without cache_dir):
    // compose into standard memory-backed CreateDIBSection(nullptr).
    auto gdi_bmp = AllocateGdiWallpaperBitmap(target_width_px, target_height_px);
    if (gdi_bmp == nullptr || gdi_bmp->dib_bits == nullptr) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::Win32Error,
            L"CreateDIBSection failed for wallpaper bitmap");
    }

    copy_hr = S_OK;
    if (!compose_to_target(gdi_bmp->dib_bits, gdi_bmp->stride)) {
        return Result<std::shared_ptr<GdiWallpaperBitmap>>::Err(
            ErrorCode::ParseError,
            L"WIC CopyPixels failed",
            copy_hr);
    }
    ::GdiFlush();

    return Result<std::shared_ptr<GdiWallpaperBitmap>>::Ok(std::move(gdi_bmp));
}

Result<core::CpuBitmapData> WallpaperRenderer::DecodeImageCoverCropToPixels(
    const std::filesystem::path& file_path,
    uint32_t target_width_px,
    uint32_t target_height_px,
    core::WallpaperFitMode fit_mode,
    ColorRgba matte_color) {
    auto gdi_res = DecodeImageCoverCropToGdiBitmap(
        file_path,
        target_width_px,
        target_height_px,
        {},
        nullptr,
        nullptr,
        fit_mode,
        matte_color);
    if (gdi_res.IsError() || gdi_res.Value() == nullptr || gdi_res.Value()->dib_bits == nullptr) {
        if (gdi_res.IsError()) {
            return Result<core::CpuBitmapData>::Err(gdi_res.Error());
        }
        return Result<core::CpuBitmapData>::Err(
            ErrorCode::InternalError,
            L"DecodeImageCoverCropToGdiBitmap failed");
    }

    const auto& gdi_bmp = gdi_res.Value();
    core::CpuBitmapData out_data;
    out_data.width = gdi_bmp->width_px;
    out_data.height = gdi_bmp->height_px;
    out_data.stride = gdi_bmp->stride;
    const size_t total_bytes = static_cast<size_t>(out_data.stride) * static_cast<size_t>(out_data.height);
    out_data.pixels_pbgra.resize(total_bytes);
    std::memcpy(out_data.pixels_pbgra.data(), gdi_bmp->dib_bits, total_bytes);
    return Result<core::CpuBitmapData>::Ok(std::move(out_data));
}

} // namespace liteshell::modules::desktop
