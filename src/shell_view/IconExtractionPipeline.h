#pragma once

#include "os/pch.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/TextureResourcePool.h"
#include "shell_view/CloudSyncRootManager.h"
#include "shell_view/DesktopNamespaceModel.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.1.3 Heterogeneous Icon Extraction, Resident Cache & Overlay Pipeline
// Supports .lnk, .url, EXE, UWP AUMID, image/video thumbnails, and dynamic
// system virtual icons (e.g. Empty/Full Recycle Bin) across DPI tiers.
// ============================================================================

enum class IconSizeTier : uint8_t {
    Small = 0,      // 32 DIP
    Medium = 1,     // 48 DIP
    Large = 2,      // 96 DIP
    ExtraLarge = 3, // 256 DIP
};

[[nodiscard]] constexpr IconSizeTier ParseIconSizeTier(std::string_view tier_str) noexcept {
    if (tier_str == "small") {
        return IconSizeTier::Small;
    }
    if (tier_str == "large") {
        return IconSizeTier::Large;
    }
    if (tier_str == "extra_large") {
        return IconSizeTier::ExtraLarge;
    }
    return IconSizeTier::Medium;
}

[[nodiscard]] constexpr std::string_view ToIconSizeTierString(IconSizeTier tier) noexcept {
    switch (tier) {
        case IconSizeTier::Small:
            return "small";
        case IconSizeTier::Large:
            return "large";
        case IconSizeTier::ExtraLarge:
            return "extra_large";
        case IconSizeTier::Medium:
        default:
            return "medium";
    }
}

[[nodiscard]] constexpr float GetIconTierBaseDip(IconSizeTier tier) noexcept {
    switch (tier) {
        case IconSizeTier::Small:
            return 32.0f;
        case IconSizeTier::Medium:
            return 48.0f;
        case IconSizeTier::Large:
            return 96.0f;
        case IconSizeTier::ExtraLarge:
            return 256.0f;
        default:
            return 48.0f;
    }
}

[[nodiscard]] inline uint32_t ResolveTierPhysicalSizePx(
    IconSizeTier tier,
    uint32_t dpi = kDefaultSystemDpi) noexcept {
    const int32_t raw_px = DipToPhysical(GetIconTierBaseDip(tier), dpi);
    return static_cast<uint32_t>(std::clamp(raw_px, 16, 256));
}

enum class IconOverlayFlags : uint8_t {
    None                  = 0,
    ShortcutArrow         = 1u << 0,
    UacShield             = 1u << 1,
    CloudAlwaysAvailable  = 1u << 2,
    CloudOnlineOnly       = 1u << 3,
    CloudLocallyAvailable = 1u << 4,
    CloudSyncPending      = 1u << 5,
    CloudSynced           = CloudAlwaysAvailable,
    CloudPending          = CloudOnlineOnly,
};

[[nodiscard]] constexpr IconOverlayFlags CloudSyncStateToOverlayFlag(CloudSyncState state) noexcept {
    switch (state) {
        case CloudSyncState::OnlineOnly:       return IconOverlayFlags::CloudOnlineOnly;
        case CloudSyncState::SyncPending:      return IconOverlayFlags::CloudSyncPending;
        case CloudSyncState::LocallyAvailable: return IconOverlayFlags::CloudLocallyAvailable;
        case CloudSyncState::AlwaysAvailable:  return IconOverlayFlags::CloudAlwaysAvailable;
        case CloudSyncState::None:
        default:                               return IconOverlayFlags::None;
    }
}

[[nodiscard]] constexpr IconOverlayFlags operator|(IconOverlayFlags a, IconOverlayFlags b) noexcept {
    return static_cast<IconOverlayFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr IconOverlayFlags operator&(IconOverlayFlags a, IconOverlayFlags b) noexcept {
    return static_cast<IconOverlayFlags>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}

[[nodiscard]] constexpr bool HasIconOverlay(IconOverlayFlags flags, IconOverlayFlags test) noexcept {
    return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(test)) != 0;
}

struct RemotePathAnalysis {
    bool is_remote = false;
    bool is_ip_literal = false;
    std::wstring normalized_host; // Lowercase host/IP stripped of port/@SSL
};

struct ParsedUrlShortcut {
    std::wstring url;
    std::wstring icon_file;
    int icon_index = 0;
    bool icon_is_remote = false;
};

struct ParsedBinaryLnk {
    std::wstring target_path;
    std::wstring arguments;
    std::wstring working_dir;
    std::wstring icon_location;
    std::wstring aumid;
    int icon_index = 0;
    uint32_t file_attributes = 0;
    uint32_t link_flags = 0;
    int show_cmd = SW_SHOWNORMAL;
    bool run_as_admin = false;
    bool target_is_remote = false;
    bool icon_is_remote = false;
};

struct IconExtractionRequest {
    std::wstring path_or_aumid;
    ShellItemKind item_kind = ShellItemKind::File;
    uint32_t target_size_px = 48;
    uint32_t file_attributes = INVALID_FILE_ATTRIBUTES;
    uint64_t folder_content_stamp = 0; // Physical folder LastWriteTime (100ns); invalidates cached icon on content change
    IconOverlayFlags overlay_flags = IconOverlayFlags::None;
    bool is_uwp_aumid = false;
    bool is_recycle_bin_empty = true;
    bool allow_content_thumbnail = true;
    bool suppress_auto_overlays = false;
    bool force_fresh_folder_thumbnail = false; // Internal hint: bypass stale Windows thumbcache on folder mutation
    bool is_cloud_reparse_only = false; // True when REPARSE_POINT is a CFAPI cloud placeholder tag, not a symlink/junction
    // Optional scoped cancellation token & owner dedup tag for breadth-on-demand viewports/pages.
    std::shared_ptr<const std::atomic<uint64_t>> cancel_token;
    uint64_t cancel_generation = 0;
    uint64_t callback_owner_id = 0;
};

// Shared icon decode size (48x48 BGRA = 9 KB/icon) for Start Menu All Apps & Win+S Launcher.
inline constexpr uint32_t kSharedAppCatalogIconSizePx = 48;

[[nodiscard]] inline IconExtractionRequest BuildSharedAppIconRequest(
    std::wstring_view path_or_aumid,
    bool is_uwp_aumid) {
    IconExtractionRequest req{};
    req.path_or_aumid = std::wstring(path_or_aumid);
    req.target_size_px = kSharedAppCatalogIconSizePx;
    req.is_uwp_aumid = is_uwp_aumid;
    req.overlay_flags = IconOverlayFlags::None;
    req.allow_content_thumbnail = false;
    req.suppress_auto_overlays = true;
    return req;
}

class IconExtractionPipeline {
public:
    using IconReadyCallback = std::function<void(uint64_t texture_key, ID2D1Bitmap1* bitmap)>;

    IconExtractionPipeline();
    ~IconExtractionPipeline();

    IconExtractionPipeline(const IconExtractionPipeline&) = delete;
    IconExtractionPipeline& operator=(const IconExtractionPipeline&) = delete;

    bool Initialize(
        core::TextureResourcePool* texture_pool,
        core::ThreadPool* thread_pool,
        core::ThemeManager* theme_manager = nullptr,
        core::EventBus* event_bus = nullptr);

    void Shutdown() noexcept;
    void ClearCache() noexcept;
    // Prunes negative failure cache and dead tracking keys whose textures were evicted
    // (preserving metadata for still-resident Pinned textures such as Desktop icons).
    void PruneEvictedMetadata() noexcept;
    void InvalidateExtensionIcons(std::wstring_view ext_with_dot) noexcept;
    void InvalidatePath(std::wstring_view path) noexcept;
    void InvalidatePaths(std::span<const std::wstring> paths) noexcept;

    [[nodiscard]] bool IsInitialized() const noexcept {
        return initialized_.load(std::memory_order_acquire);
    }

    // Computes a deterministic texture cache key incorporating path, size, overlays, and dynamic state.
    [[nodiscard]] uint64_t ComputeRequestKey(const IconExtractionRequest& req) const noexcept;

    // Lock-light direct TextureResourcePool lookup by pre-computed key hash (zero allocations).
    [[nodiscard]] ID2D1Bitmap1* FindCachedTexture(uint64_t key_hash) const noexcept;

    // True when bmp is the fallback translucent placeholder texture (not a real icon or fast-type icon).
    [[nodiscard]] bool IsPlaceholderBitmap(const ID2D1Bitmap1* bmp) const noexcept;

    // Queries or asynchronously extracts an icon for a ShellNamespaceItem into TextureResourcePool.
    // Desktop items default to TextureCacheTier::Pinned; File Manager items use DynamicLru.
    ID2D1Bitmap1* RequestNamespaceItemIcon(
        const ShellNamespaceItem& item,
        uint32_t target_size_px,
        core::TextureCacheTier cache_tier = core::TextureCacheTier::Pinned,
        IconReadyCallback on_ready = nullptr,
        std::shared_ptr<const std::atomic<uint64_t>> cancel_token = nullptr,
        uint64_t cancel_generation = 0,
        uint64_t callback_owner_id = 0);

    ID2D1Bitmap1* RequestIconAsync(
        const IconExtractionRequest& req,
        core::TextureCacheTier cache_tier = core::TextureCacheTier::DynamicLru,
        IconReadyCallback on_ready = nullptr);

    // Non-submitting cache + fast-type lookup used during high-velocity smooth scrolling
    // so transient off-screen-bound rows never flood the shared MTA decode ThreadPool.
    [[nodiscard]] ID2D1Bitmap1* TryGetCachedOrFastTypeIcon(
        const IconExtractionRequest& req,
        core::TextureCacheTier cache_tier = core::TextureCacheTier::DynamicLru,
        bool* out_needs_async_decode = nullptr);

    // Synchronously resolves or uploads a shared type-based GPU bitmap keyed by
    // (is_dir, lowercase_ext, target_size_px, overlay_flags) via SHGetFileInfoW(SHGFI_USEFILEATTRIBUTES)
    // so standard folders and generic document extensions render on Frame 1 without blank square flicker,
    // and per-instance formats (.exe/.lnk/custom folders/thumbnails) show a clean type icon while in-flight.
    [[nodiscard]] ID2D1Bitmap1* GetOrCreateFastTypeFallbackBitmap(
        const IconExtractionRequest& req,
        core::TextureCacheTier cache_tier = core::TextureCacheTier::DynamicLru);

    [[nodiscard]] static bool CanUsePureSharedTypeIcon(const IconExtractionRequest& req) noexcept;
    [[nodiscard]] static uint64_t ComputeSharedTypeIconKey(const IconExtractionRequest& req) noexcept;

    // Synchronously extracts a 32-bit PBGRA premultiplied CPU bitmap (safe on MTA/STA worker threads).
    [[nodiscard]] static Result<core::CpuBitmapData> ExtractIconCpuBitmapSync(
        const IconExtractionRequest& req);

    // Synchronously extracts an icon from an explicit PE module/image path and resource index
    // (.exe/.dll/.cpl/.ocx/.mun/.scr, .ico, or raster image), selecting the smallest RT_GROUP_ICON
    // frame >= target_size_px to avoid GDI upscaling of smaller frames at fractional DPI.
    [[nodiscard]] static Result<core::CpuBitmapData> ExtractModuleIconCpuBitmapSync(
        const std::wstring& module_or_image_path,
        int icon_index,
        uint32_t target_size_px);

    // Extracts a 256x256 icon for the target and encodes it atomically to a PNG file (for cache/icons/{id}.png).
    [[nodiscard]] static Status Bake256PngToCacheFile(
        std::wstring_view target_or_aumid,
        bool is_uwp_aumid,
        const std::filesystem::path& output_png_path);

    // ------------------------------------------------------------------------
    // Pure In-Memory Safe .url / [MS-SHLLINK] .lnk Parsers & Remote UNC Guards
    // ------------------------------------------------------------------------

    // Expands environment strings, normalizes slashes/prefixes, and detects remote UNC / WebDAV /
    // HTTP / mapped network drive characteristics without touching the network.
    [[nodiscard]] static RemotePathAnalysis AnalyzePathRemoteCharacteristics(
        std::wstring_view raw_path);

    // Returns true if attributes indicate an unhydrated cloud placeholder file
    // (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_OFFLINE).
    [[nodiscard]] static bool IsCloudPlaceholderAttributes(uint32_t file_attributes) noexcept;

    // Bounded 64 KB / 4096-char-line .url INI parser (never invokes url.dll; flags remote IconFile).
    [[nodiscard]] static bool ParseUrlFileBounded(
        const std::wstring& url_file_path,
        ParsedUrlShortcut& out_parsed);

    // Pure in-memory [MS-SHLLINK] binary .lnk parser (never invokes IShellLink::Resolve or IExtractIcon).
    [[nodiscard]] static bool ParseLnkBinaryInMemory(
        const std::wstring& lnk_file_path,
        ParsedBinaryLnk& out_parsed);

    // Reads NTFS Alternate Data Stream "<path>:Zone.Identifier" and returns ZoneId (0 if absent).
    [[nodiscard]] static uint32_t QueryZoneIdentifierId(const std::wstring& file_path) noexcept;

    // If a local .lnk has Internet Mark-of-the-Web (ZoneId >= 3) and references a remote UNC/WebDAV
    // target, prompts a high-risk confirmation dialog on the UI thread (returns true iff allowed).
    [[nodiscard]] static bool ConfirmOpenInternetRemoteShortcut(
        const std::wstring& lnk_file_path,
        const ParsedBinaryLnk& parsed,
        HWND owner_hwnd = nullptr);

    // Parses .url INI file to retrieve custom local IconFile and IconIndex if present and non-remote.
    [[nodiscard]] static bool ParseUrlShortcutIconLocation(
        const std::wstring& url_file_path,
        std::wstring& out_icon_file,
        int& out_icon_index);

    // Checks whether a .lnk file has the SLDF_RUNAS_USER (Run as Administrator) flag set.
    [[nodiscard]] static bool QueryLnkRunAsAdminFlag(const std::wstring& lnk_file_path) noexcept;

    [[nodiscard]] static Result<core::CpuBitmapData> ExtractCachedTypeIconByAttributes(
        std::wstring_view file_name_or_ext,
        uint32_t file_attributes,
        uint32_t target_size_px);

    // Extracts an icon by system image list index (from SHGFI_SYSICONINDEX / SHGSI_SYSICONINDEX),
    // automatically un-stamping legacy <=48px icons that Windows places in the top-left corner of
    // 256x256 SHIL_JUMBO slots and scaling cleanly to target_size_px.
    [[nodiscard]] static Result<core::CpuBitmapData> ExtractSystemImageListIconPixels(
        int sys_icon_index,
        uint32_t target_size_px);

    // Converts a GDI HBITMAP (shell icon or thumbnail) to 32-bit PBGRA pixels while
    // preserving aspect ratio (fitting within target_size_px if > 0) and auto-detecting
    // opaque/BGRX (all-zero alpha) vs premultiplied vs straight alpha.
    [[nodiscard]] static Result<core::CpuBitmapData> ConvertHBitmapToCpuPixels(
        HBITMAP hbmp,
        uint32_t target_size_px,
        bool unstamp_top_left_legacy_icon = false);

    // Resolves the best unplated PNG logo file directly from a packaged UWP/MSIX app's
    // install directory via IShellItem2 (PackageInstallPath + Tile.SmallLogoPath).
    // Avoids the solid accent-blue tile plate returned by IShellItemImageFactory +
    // SIIGBF_ICONONLY on Windows 11 24H2 (26100). Returns empty string if unavailable.
    [[nodiscard]] static std::wstring ResolveUnplatedUwpLogoPath(
        std::wstring_view aumid_or_apps_folder_path,
        uint32_t target_size_px,
        std::optional<bool> prefer_light = std::nullopt);

    [[nodiscard]] static bool PreferLightUwpLogos() noexcept;

private:
    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };

    [[nodiscard]] static Result<core::CpuBitmapData> ExtractViaShellItemImageFactory(
        std::wstring_view parsing_name,
        uint32_t target_size_px,
        bool allow_thumbnail,
        bool force_cache_only = false,
        bool prefer_thumbnail_only = false);

    [[nodiscard]] static Result<core::CpuBitmapData> ExtractStockIconPixels(
        SHSTOCKICONID stock_id,
        uint32_t target_size_px);

    [[nodiscard]] static std::optional<core::CpuBitmapData> TryExtractSpecializedDriveIconPixels(
        wchar_t drive_letter,
        uint32_t target_size_px);

    static void CompositeOverlaysInPlace(
        core::CpuBitmapData& base_bitmap,
        IconOverlayFlags overlays);

    static void RenderCloudStatusBadge(
        core::CpuBitmapData& dest,
        CloudSyncState state);

    static void AlphaBlendOverlayBottomRight(
        core::CpuBitmapData& dest,
        const core::CpuBitmapData& badge,
        bool bottom_left);

    [[nodiscard]] static bool ShouldRouteToSlowRemotePool(const IconExtractionRequest& req);
    void RecordExtensionCachedKey(std::wstring_view ext_view, uint64_t key_hash) noexcept;
    void RecordPathCachedKey(uint64_t path_hash, uint64_t key_hash) noexcept;
    void StartShellNotifyWatcherIfNeeded();
    void StopShellNotifyWatcher() noexcept;
    void ShellNotifyWatcherLoop();
    void SubmitSlowRemoteIconTask(std::function<void()> task, std::function<void()> on_dropped);
    void StartSlowIoWorkersIfNeeded();
    void StopSlowIoWorkers() noexcept;
    void SlowIoWorkerLoop();
    void EnqueueCompletedUpload(
        uint64_t gen,
        uint64_t key_hash,
        core::TextureCacheTier cache_tier,
        std::wstring tracked_ext_lower,
        uint64_t tracked_path_hash,
        uint64_t start_inval_seq,
        Result<core::CpuBitmapData>&& extracted,
        std::shared_ptr<const std::atomic<uint64_t>> cancel_token,
        uint64_t cancel_generation);
    void DrainCompletedUploadsOnMainThread();

    core::TextureResourcePool* texture_pool_{nullptr};
    core::ThreadPool* thread_pool_{nullptr};
    core::ThemeManager* theme_manager_{nullptr};
    core::EventBus* event_bus_{nullptr};
    core::EventBus::ScopedSubscription device_recovered_sub_;
    core::EventBus::ScopedSubscription assoc_changed_sub_;
    core::EventBus::ScopedSubscription theme_changed_sub_;
    core::EventBus::ScopedSubscription namespace_changed_sub_;

    std::shared_ptr<AsyncLifetime> async_lifetime_;
    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> generation_token_{1};

    struct PendingCallback {
        uint64_t owner_id = 0;
        IconReadyCallback callback;
        std::shared_ptr<const std::atomic<uint64_t>> cancel_token;
        uint64_t cancel_generation = 0;
    };

    [[nodiscard]] static bool IsPendingCallbackCancelled(const PendingCallback& cb) noexcept {
        return cb.cancel_token &&
               cb.cancel_token->load(std::memory_order_acquire) != cb.cancel_generation;
    }

    [[nodiscard]] static bool AreAllPendingCallbacksCancelled(
        const std::vector<PendingCallback>& callbacks,
        const std::shared_ptr<const std::atomic<uint64_t>>& fallback_token,
        uint64_t fallback_gen) noexcept {
        if (callbacks.empty()) {
            return fallback_token &&
                   fallback_token->load(std::memory_order_acquire) != fallback_gen;
        }
        for (const auto& cb : callbacks) {
            if (!IsPendingCallbackCancelled(cb)) {
                return false;
            }
        }
        return true;
    }
    struct CompletedIconUpload {
        uint64_t gen = 0;
        uint64_t key_hash = 0;
        core::TextureCacheTier cache_tier = core::TextureCacheTier::DynamicLru;
        std::wstring tracked_ext_lower;
        uint64_t tracked_path_hash = 0;
        uint64_t start_inval_seq = 0;
        Result<core::CpuBitmapData> extracted;
        std::shared_ptr<const std::atomic<uint64_t>> cancel_token;
        uint64_t cancel_generation = 0;
    };

    std::mutex in_flight_mutex_;
    std::unordered_map<uint64_t, std::vector<PendingCallback>> in_flight_callbacks_;
    std::unordered_set<uint64_t> failed_keys_;

    std::mutex completed_uploads_mutex_;
    std::deque<CompletedIconUpload> completed_uploads_;
    std::atomic<bool> upload_drain_scheduled_{false};

    std::mutex ext_keys_mutex_;
    std::unordered_map<std::wstring, std::vector<uint64_t>> ext_cached_keys_;

    std::mutex path_keys_mutex_;
    std::unordered_map<uint64_t, std::vector<uint64_t>> path_cached_keys_;
    std::unordered_map<uint64_t, uint64_t> path_last_folder_stamp_;
    std::unordered_map<uint64_t, uint64_t> path_fresh_folder_stamp_;
    std::unordered_map<uint64_t, uint64_t> path_invalidated_seq_;
    std::unordered_set<uint64_t> path_force_fresh_;
    std::atomic<uint64_t> path_invalidation_seq_{0};
    std::atomic<uint64_t> global_invalidation_seq_{0};

    // Lightweight SHCNRF_ShellLevel watcher for folder icon / desktop.ini / SHCNE_UPDATEITEM updates
    HANDLE shell_notify_stop_event_{nullptr};
    std::atomic<bool> shell_notify_stop_{false};
    std::thread shell_notify_thread_;

    // Isolated bounded slow-I/O pool (max 2 threads, bounded queue & timeout) for same-host SMB icons
    std::mutex slow_io_mutex_;
    std::condition_variable slow_io_cv_;
    bool slow_io_stop_{false};
    struct SlowIoQueuedItem {
        uint64_t enqueue_tick_ms = 0;
        std::function<void()> work;
        std::function<void()> on_expired;
    };
    std::deque<SlowIoQueuedItem> slow_io_queue_;
    std::vector<std::thread> slow_io_threads_;
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::HasIconOverlay;
using shell_view::IconExtractionPipeline;
using shell_view::IconExtractionRequest;
using shell_view::IconOverlayFlags;
using shell_view::IconSizeTier;
using shell_view::ParsedBinaryLnk;
using shell_view::ParsedUrlShortcut;
using shell_view::ParseIconSizeTier;
using shell_view::RemotePathAnalysis;
using shell_view::ResolveTierPhysicalSizePx;
using shell_view::ToIconSizeTierString;
} // namespace liteshell
