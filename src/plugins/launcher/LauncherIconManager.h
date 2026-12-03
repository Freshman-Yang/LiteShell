#pragma once

#include "core/async/ThreadPool.h"
#include "core/render/RenderEngine.h"
#include "core/render/TextureResourcePool.h"
#include "os/pch.h"
#include <winrt/base.h>
#include "plugins/launcher/providers/SettingsProvider.h"
#include "shell_view/IconExtractionPipeline.h"
#include <atomic>
#include <cstdint>
#include <memory>
#include <unordered_set>
#include <vector>

#ifndef WM_ICON_LOADED
#define WM_ICON_LOADED (WM_USER + 101)
#endif

namespace liteshell::plugins::launcher {

inline constexpr UINT kMsgLauncherIconsReady = WM_ICON_LOADED;
inline constexpr int kDefaultAppIconResourceId = 101;
inline constexpr int kFallbackAppIconResourceId = 101;

struct PendingIconData {
    uint64_t Key = 0;
    std::unique_ptr<uint32_t[]> Pixels; // 64x64 32bpp PBGRA 预乘像素（为空代表提取失败/负缓存）
    UINT Width = 0;
    UINT Height = 0;
    uint64_t Generation = 0;
};

struct IconLoadTask {
    uint64_t Key = 0;
    std::wstring ActionPath;
    std::wstring TargetExePath;
    const wchar_t* IconPath = nullptr;
    int IconId = 0;
    AppItemType Type = AppItemType::Win32;
    HWND Hwnd = nullptr;
    uint64_t Generation = 0;
};

class LauncherIconManager {
public:
    LauncherIconManager() = default;
    ~LauncherIconManager() = default;

    [[nodiscard]] static LauncherIconManager& GetInstance() noexcept {
        static LauncherIconManager instance;
        return instance;
    }

    static void Initialize(
        core::ThreadPool* thread_pool = nullptr,
        core::RenderEngine* render_engine = nullptr,
        core::TextureResourcePool* texture_pool = nullptr,
        shell_view::IconExtractionPipeline* icon_pipeline = nullptr,
        int app_icon_resource_id = kDefaultAppIconResourceId);

    static ID2D1Bitmap* GetIcon(const SearchItem& item, ID2D1RenderTarget* pRT, HWND hwnd);
    static ID2D1Bitmap* GetCommandD2DBitmap(ID2D1RenderTarget* pRT);
    static void ProcessPendingIcons(ID2D1RenderTarget* pRT, HWND hwnd);
    static void CancelPendingTasks() noexcept;
    static void ClearResultCache() noexcept;
    static void ClearCache(bool trim_dxgi = true) noexcept;
    [[nodiscard]] static bool HasCachedResources() noexcept;
    static void OnRenderTargetDestroyed() noexcept;
    static void Shutdown() noexcept;

    void ClearD2DCache() noexcept {
        ClearCache(true);
    }

    // Compatibility helpers for LiteShell lifecycle & Phase6ALauncherTests
    void TrimDynamicTextures(bool trim_dxgi = true) noexcept;
    void OnDeviceLostRecovered() noexcept;
    [[nodiscard]] size_t GetTrackedDynamicTextureCount() const noexcept {
        return s_d2dCache.size();
    }

private:
    static void EnsureAppIconPixelsLoaded();
    static uint64_t GetItemKey(const SearchItem& item) noexcept;

    static void ExtractIconAsync(const IconLoadTask& task, IWICImagingFactory* pWicFactory);
    static std::unique_ptr<uint32_t[]> ExtractWin32Icon(
        const IconLoadTask& task,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);
    static std::unique_ptr<uint32_t[]> ExtractUwpIcon(
        const IconLoadTask& task,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);
    static std::unique_ptr<uint32_t[]> ExtractSettingsDllIcon(
        const IconLoadTask& task,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);

    static std::unique_ptr<uint32_t[]> ConvertHIconToPBGRA(
        HICON hIcon,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);
    static std::unique_ptr<uint32_t[]> ConvertHBitmapToPBGRA(
        HBITMAP hbmp,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);
    static std::unique_ptr<uint32_t[]> CopySourceToPBGRA(
        IWICBitmapSource* pSource,
        IWICImagingFactory* pWicFactory,
        UINT& outWidth,
        UINT& outHeight);

private:
    static constexpr size_t MAX_CACHE_SIZE = 32;

    struct CacheEntry {
        uint64_t Key = 0;
        winrt::com_ptr<ID2D1Bitmap> Bitmap; // 允许为 nullptr，代表负缓存（已尝试提取但失败/无图标）
    };

    static inline std::unique_ptr<uint32_t[]> s_appIconPixels;
    static inline UINT s_appIconWidth = 0;
    static inline UINT s_appIconHeight = 0;
    static inline int s_appIconResourceId = kDefaultAppIconResourceId;
    static inline winrt::com_ptr<ID2D1Bitmap> s_commandD2DBitmap;
    static inline std::vector<CacheEntry> s_d2dCache;
    static inline ID2D1RenderTarget* s_currentRT = nullptr;
    static inline core::RenderEngine* s_renderEngine = nullptr;
    static inline core::TextureResourcePool* s_texturePool = nullptr;
    static inline shell_view::IconExtractionPipeline* s_iconPipeline = nullptr;
    static inline std::shared_ptr<std::atomic<bool>> s_sharedLifetime;
    static inline std::unordered_set<uint64_t> s_pendingSharedKeys;
    static inline std::unordered_set<uint64_t> s_failedSettingsKeys;
};

using IconManager = LauncherIconManager;

} // namespace liteshell::plugins::launcher
