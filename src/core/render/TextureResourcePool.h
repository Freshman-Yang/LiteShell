#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/render/RenderEngine.h"
#include <deque>
#include <list>

namespace liteshell::core {

// ============================================================================
// 4.1.2 Dual-Tier Texture Cache Tier & CPU Decoded Pixel Buffer
// ============================================================================

enum class TextureCacheTier : uint8_t {
    // Resident core pool: system icons, taskbar pinned items, desktop icons,
    // and on-demand Start Menu pinned icons. Never evicted by LRU pressure.
    Pinned = 0,

    // Capacity-bounded LRU pool: File Manager icons/thumbnails, SMTC album art,
    // and Win+V clipboard image previews. Automatically evicted under pressure
    // and aggressively trimmed when File Manager windows close.
    DynamicLru = 1,

    // Dedicated bounded LRU pool for shared small app icons used by Start Menu
    // All Apps and Win+S Launcher. Isolated from heavy File Manager thumbnails
    // and preserved across flyout closes / TrimDynamicPool(0).
    AppIconLru = 2,

    // Dedicated shared extension/folder type icon pool (e.g. .txt, .pdf, default folder).
    // Read under shared_lock without LRU write contention; isolated from DynamicLru
    // thumbnail pressure and multi-monitor Pinned unpinning.
    SharedTypeIcon = 3,
};

struct CpuBitmapData {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    std::vector<uint8_t> pixels_pbgra; // 32-bit BGRA premultiplied alpha
    std::shared_ptr<const std::vector<uint8_t>> shared_pixels_pbgra; // Optional zero-copy shared pixel buffer

    [[nodiscard]] const uint8_t* PixelData() const noexcept {
        if (shared_pixels_pbgra && !shared_pixels_pbgra->empty()) {
            return shared_pixels_pbgra->data();
        }
        return pixels_pbgra.empty() ? nullptr : pixels_pbgra.data();
    }

    [[nodiscard]] bool IsValid() const noexcept {
        return width > 0 && height > 0 && stride >= width * 4 &&
               ByteSize() >= static_cast<size_t>(stride) * height;
    }

    [[nodiscard]] size_t ByteSize() const noexcept {
        if (shared_pixels_pbgra && !shared_pixels_pbgra->empty()) {
            return shared_pixels_pbgra->size();
        }
        return pixels_pbgra.size();
    }
};

// ============================================================================
// 4.1.2 TextureResourcePool: Pinned Pool + Dynamic LRU Pool + Async WIC Pipeline
// ============================================================================

class TextureResourcePool {
public:
    using TextureReadyCallback = std::function<void(uint64_t key_hash, ID2D1Bitmap1* bitmap)>;

    inline static constexpr size_t kDefaultMaxDynamicItems = 256;
    inline static constexpr size_t kDefaultMaxDynamicBytes = 64ULL * 1024ULL * 1024ULL; // 64 MB
    inline static constexpr size_t kDefaultMaxAppIconItems = 320;
    inline static constexpr size_t kDefaultMaxAppIconBytes = 4ULL * 1024ULL * 1024ULL;  // 4 MB
    inline static constexpr size_t kDefaultMaxSharedTypeItems = 256;
    inline static constexpr size_t kDefaultMaxSharedTypeBytes = 8ULL * 1024ULL * 1024ULL; // 8 MB

    TextureResourcePool();
    ~TextureResourcePool();

    TextureResourcePool(const TextureResourcePool&) = delete;
    TextureResourcePool& operator=(const TextureResourcePool&) = delete;

    bool Initialize(
        RenderEngine* render_engine,
        ThreadPool* thread_pool = nullptr,
        EventBus* event_bus = nullptr,
        size_t max_dynamic_items = kDefaultMaxDynamicItems,
        size_t max_dynamic_bytes = kDefaultMaxDynamicBytes);

    void Shutdown() noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // ------------------------------------------------------------------------
    // Key Computation & Immediate Cache Lookup
    // ------------------------------------------------------------------------

    [[nodiscard]] static uint64_t ComputeTextureKey(
        std::wstring_view identifier_or_path,
        uint32_t target_size_px = 0) noexcept;

    // Returns the default translucent placeholder bitmap returned on cache misses.
    [[nodiscard]] ID2D1Bitmap1* GetPlaceholderBitmap() const noexcept;

    // Queries Pinned Pool first, then Dynamic LRU Pool (promoting on hit).
    // Returns nullptr if not currently cached (use GetOrPlaceholder for non-null fallback).
    [[nodiscard]] ID2D1Bitmap1* FindTexture(uint64_t key_hash);
    [[nodiscard]] ID2D1Bitmap1* FindTexture(std::wstring_view key_str, uint32_t target_size_px = 0);

    [[nodiscard]] ID2D1Bitmap1* GetOrPlaceholder(uint64_t key_hash);

    // ------------------------------------------------------------------------
    // Synchronous Upload into Pinned Pool or Dynamic LRU Pool
    // ------------------------------------------------------------------------

    ID2D1Bitmap1* PutTextureFromPixels(
        uint64_t key_hash,
        const CpuBitmapData& cpu_data,
        TextureCacheTier tier = TextureCacheTier::DynamicLru,
        bool retain_cpu_copy_for_recovery = false,
        std::filesystem::path source_path = {});

    ID2D1Bitmap1* PutTextureFromHIcon(
        uint64_t key_hash,
        HICON hicon,
        uint32_t target_size_px = 0,
        TextureCacheTier tier = TextureCacheTier::DynamicLru);

    // ------------------------------------------------------------------------
    // Asynchronous WIC Decode & Upload Pipeline (Returns Placeholder on Miss)
    // ------------------------------------------------------------------------

    // Looks up key_hash in Pinned & Dynamic pools. On miss or pending/failed decode, returns
    // nullptr so callers can fall back cleanly without drawing an invisible placeholder.
    ID2D1Bitmap1* RequestFileTextureAsync(
        uint64_t key_hash,
        const std::filesystem::path& file_path,
        uint32_t target_width_px = 0,
        uint32_t target_height_px = 0,
        TextureCacheTier tier = TextureCacheTier::DynamicLru,
        TextureReadyCallback on_ready = nullptr);

    void ClearFailedFileCache() noexcept;
    void InvalidateKey(uint64_t key_hash) noexcept;
    void InvalidateBySourcePath(const std::filesystem::path& source_path) noexcept;

    ID2D1Bitmap1* RequestFileTextureAsync(
        const std::filesystem::path& file_path,
        uint32_t target_size_px = 0,
        TextureCacheTier tier = TextureCacheTier::DynamicLru,
        TextureReadyCallback on_ready = nullptr);

    // Decodes an in-memory image buffer (PNG/JPEG/BMP/ICO, e.g. SMTC album cover or clipboard)
    // asynchronously on the MTA thread pool and uploads to the specified tier.
    ID2D1Bitmap1* RequestMemoryTextureAsync(
        uint64_t key_hash,
        std::vector<uint8_t> encoded_bytes,
        uint32_t target_width_px = 0,
        uint32_t target_height_px = 0,
        TextureCacheTier tier = TextureCacheTier::DynamicLru,
        TextureReadyCallback on_ready = nullptr);

    // On-demand batch loader for Start Menu pinned icons from cache/icons/{id}.png
    // (invoked when Start Menu is first opened, never preloaded at process startup).
    void RequestPinnedIconsBatchAsync(
        std::span<const std::pair<uint64_t, std::filesystem::path>> id_and_paths,
        uint32_t target_size_px = 64,
        TextureReadyCallback on_each_ready = nullptr);

    // ------------------------------------------------------------------------
    // Pool Management, LRU Eviction, Trimming & Device Lost Recovery
    // ------------------------------------------------------------------------

    // Promotes an existing Dynamic LRU texture to the Pinned Pool, or removes from Pinned.
    bool PromoteToPinned(uint64_t key_hash);
    bool UnpinTexture(uint64_t key_hash, bool move_to_dynamic = false);
    bool DemotePinnedToLru(uint64_t key_hash) {
        return UnpinTexture(key_hash, true);
    }

    // Batch unpins or demotes a span of Pinned texture keys. Returns the number of affected entries.
    size_t UnpinTextures(std::span<const uint64_t> key_hashes, bool move_to_dynamic = false);

    // Sweeps the Pinned Pool and unpins (or demotes to Dynamic LRU) any entry whose key is not in active_keys.
    // Returns the number of reclaimed or demoted Pinned textures.
    size_t RetainPinnedKeys(
        const std::unordered_set<uint64_t>& active_keys,
        bool move_to_dynamic = false);

    // Demotes all currently Pinned textures into the capacity-bounded Dynamic LRU Pool.
    size_t DemoteAllPinnedToLru() {
        return RetainPinnedKeys({}, true);
    }

    // Reference-counted pin acquisition/release for multi-monitor desktop views sharing this pool.
    // AcquirePinRefs promotes any warm DynamicLru hit into Pinned; ReleasePinRefs only unpins/demotes
    // a key once its reference count reaches zero.
    void AcquirePinRefs(std::span<const uint64_t> key_hashes);
    size_t ReleasePinRefs(std::span<const uint64_t> key_hashes, bool move_to_dynamic = true);

    // Evicts a specific entry from the Dynamic LRU Pool.
    bool EvictDynamic(uint64_t key_hash) noexcept;

    // Trims the Dynamic LRU Pool down to target_bytes (0 clears all dynamic textures).
    // Pinned Pool and AppIconLru Pool textures are strictly preserved.
    void TrimDynamicPool(size_t target_bytes = 0) noexcept;

    // Trims the shared AppIcon LRU Pool down to target_bytes (0 clears all app icon textures).
    void TrimAppIconPool(size_t target_bytes = 0) noexcept;

    // Trims the SharedTypeIcon Pool down to target_bytes (0 clears all shared type textures).
    void TrimSharedTypePool(size_t target_bytes = 0) noexcept;

    void SetDynamicPoolLimits(size_t max_items, size_t max_bytes) noexcept;

    [[nodiscard]] size_t GetPinnedCount() const noexcept;
    [[nodiscard]] size_t GetPinnedBytes() const noexcept;
    [[nodiscard]] size_t GetDynamicCount() const noexcept;
    [[nodiscard]] size_t GetDynamicBytes() const noexcept;
    [[nodiscard]] size_t GetAppIconCount() const noexcept;
    [[nodiscard]] size_t GetAppIconBytes() const noexcept;

    // Rebuilds placeholder and Pinned Pool GPU bitmaps after D2DDeviceLostRecoveredEvent.
    void OnDeviceLostRecovered(uint64_t new_generation_id);

    // ------------------------------------------------------------------------
    // Static WIC & GDI Pixel Conversion Utilities (Thread-Safe for MTA Workers)
    // ------------------------------------------------------------------------

    [[nodiscard]] static Result<CpuBitmapData> DecodeWicFileToCpuPixels(
        const std::filesystem::path& file_path,
        uint32_t target_width_px = 0,
        uint32_t target_height_px = 0,
        IWICImagingFactory* optional_factory = nullptr);

    [[nodiscard]] static Result<CpuBitmapData> DecodeWicMemoryToCpuPixels(
        const void* data,
        size_t data_size,
        uint32_t target_width_px = 0,
        uint32_t target_height_px = 0,
        IWICImagingFactory* optional_factory = nullptr);

    [[nodiscard]] static Result<CpuBitmapData> ConvertHIconToCpuPixels(
        HICON hicon,
        uint32_t target_size_px = 0);

    [[nodiscard]] static Status EncodeCpuPixelsToPngFile(
        const CpuBitmapData& cpu_data,
        const std::filesystem::path& output_png_path,
        IWICImagingFactory* optional_factory = nullptr);

private:
    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    struct PinnedEntry {
        uint64_t key_hash{0};
        uint32_t width{0};
        uint32_t height{0};
        size_t byte_size{0};
        uint64_t bitmap_gen_id{0};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        CpuBitmapData retained_cpu_data;
        std::filesystem::path source_path;
    };

    struct DynamicLruEntry {
        uint64_t key_hash{0};
        uint32_t width{0};
        uint32_t height{0};
        size_t byte_size{0};
        uint64_t bitmap_gen_id{0};
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap;
        std::filesystem::path source_path;
        std::list<uint64_t>::iterator lru_iterator;
    };

    struct InFlightRequest {
        TextureCacheTier tier{TextureCacheTier::DynamicLru};
        uint64_t submit_device_gen_id{0};
        std::filesystem::path source_path;
        std::vector<TextureReadyCallback> callbacks;
    };

    bool CreatePlaceholderBitmap();
    void EvictLruIfNeededLocked() noexcept;
    void EvictAppIconLruIfNeededLocked() noexcept;
    void EvictSharedTypeIfNeededLocked() noexcept;
    void CompleteAsyncDecodeOnMainThread(
        uint64_t generation_token,
        uint64_t submit_device_gen_id,
        uint64_t key_hash,
        Result<CpuBitmapData> decode_result);

    RenderEngine* render_engine_{nullptr};
    ThreadPool* thread_pool_{nullptr};
    EventBus* event_bus_{nullptr};
    EventBus::ScopedSubscription device_recovered_sub_;
    EventBus::ScopedSubscription pinned_changed_sub_;
    uint64_t engine_listener_id_{0};

    std::shared_ptr<AsyncLifetime> async_lifetime_;
    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> pool_generation_token_{1};

    mutable std::shared_mutex pool_mutex_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> placeholder_bitmap_;
    uint64_t placeholder_gen_id_{0};

    // Tier 1: Pinned Pool (Never evicted by LRU pressure)
    std::unordered_map<uint64_t, PinnedEntry> pinned_pool_;
    std::unordered_map<uint64_t, uint32_t> pin_ref_counts_;
    size_t pinned_total_bytes_{0};

    // Tier 4: Shared Type Icon Pool (lock-free shared_lock reads, FIFO bounded on insert)
    std::deque<uint64_t> shared_type_order_;
    std::unordered_map<uint64_t, PinnedEntry> shared_type_pool_;
    size_t shared_type_total_bytes_{0};
    size_t max_shared_type_items_{kDefaultMaxSharedTypeItems};
    size_t max_shared_type_bytes_{kDefaultMaxSharedTypeBytes};

    // Tier 2: Dynamic LRU Pool (Front = Most Recently Used, Back = Least Recently Used)
    std::list<uint64_t> lru_order_;
    std::unordered_map<uint64_t, DynamicLruEntry> dynamic_pool_;
    size_t dynamic_total_bytes_{0};
    size_t max_dynamic_items_{kDefaultMaxDynamicItems};
    size_t max_dynamic_bytes_{kDefaultMaxDynamicBytes};

    // Tier 3: Shared App Icon LRU Pool (Start Menu All Apps + Win+S Launcher)
    std::list<uint64_t> app_icon_lru_order_;
    std::unordered_map<uint64_t, DynamicLruEntry> app_icon_pool_;
    size_t app_icon_total_bytes_{0};
    size_t max_app_icon_items_{kDefaultMaxAppIconItems};
    size_t max_app_icon_bytes_{kDefaultMaxAppIconBytes};

    // In-flight async decode deduplication table & negative cache for missing/corrupt files
    std::mutex in_flight_mutex_;
    std::unordered_map<uint64_t, InFlightRequest> in_flight_requests_;
    std::unordered_set<uint64_t> failed_file_keys_;
};

} // namespace liteshell::core

namespace liteshell {
using core::CpuBitmapData;
using core::TextureCacheTier;
using core::TextureResourcePool;
} // namespace liteshell
