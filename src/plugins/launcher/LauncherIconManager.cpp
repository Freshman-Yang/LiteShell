#include "plugins/launcher/LauncherIconManager.h"
#include "shell_view/IconExtractionPipeline.h"

#include <KnownFolders.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <shlobj.h>
#include <shobjidl.h>
#include <thread>

namespace liteshell::plugins::launcher {

namespace {

[[nodiscard]] constexpr uint64_t HashStringFNV1a(
    std::wstring_view sv, uint64_t basis = 14695981039346656037ULL) noexcept {
    uint64_t hash = basis;
    for (wchar_t c : sv) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    return hash;
}

[[nodiscard]] inline bool EndsWithCaseInsensitive(
    std::wstring_view sv, std::wstring_view suffix) noexcept {
    if (sv.size() < suffix.size()) {
        return false;
    }
    return ::FindStringOrdinal(
               FIND_FROMSTART,
               sv.data() + (sv.size() - suffix.size()),
               static_cast<int>(suffix.size()),
               suffix.data(),
               static_cast<int>(suffix.size()),
               TRUE) == 0;
}

// 跨线程同步状态（全部采用连续内存 std::vector，彻底消除 std::deque / std::unordered_set 节点驻留）
struct AsyncIconState {
    std::mutex Mutex;
    std::condition_variable Cv;
    std::condition_variable IdleCv;
    std::vector<IconLoadTask> TaskQueue;
    std::vector<uint64_t> LoadingKeys;
    std::vector<PendingIconData> PendingQueue;

    uint32_t ActiveWorkers{0};
    bool WorkerRunning{false};
    bool StopWorkerRequested{false};

    std::atomic<bool> IsShuttingDown{false};
    std::atomic<uint64_t> Generation{1};
};

AsyncIconState& GetAsyncState() {
    static AsyncIconState* s_state = new AsyncIconState();
    return *s_state;
}

// 排空当前 STA 线程隐藏套间窗口（OleMainThreadWndClass）的消息队列，确保 COM Stub/Proxy 延迟释放立即完成
void DrainCurrentThreadStaMessages() noexcept {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
}

bool ContainsKey(const std::vector<uint64_t>& vec, uint64_t key) noexcept {
    for (uint64_t k : vec) {
        if (k == key) {
            return true;
        }
    }
    return false;
}

void EraseKey(std::vector<uint64_t>& vec, uint64_t key) noexcept {
    for (size_t i = 0; i < vec.size(); ++i) {
        if (vec[i] == key) {
            vec[i] = vec.back();
            vec.pop_back();
            return;
        }
    }
}

[[nodiscard]] uint64_t ComputeCommandIconPoolKey(int resource_id) noexcept {
    uint64_t h = HashStringFNV1a(L"__liteshell_launcher_cmd_icon__");
    h ^= static_cast<uint64_t>(static_cast<uint32_t>(resource_id)) * 0x9E3779B97F4A7C15ULL;
    h *= 1099511628211ULL;
    return h;
}

void InvalidateLauncherResultArea(HWND hwnd) noexcept {
    if (!hwnd || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd)) {
        return;
    }
    RECT rcClient{};
    if (::GetClientRect(hwnd, &rcClient)) {
        const UINT dpi = ::GetDpiForWindow(hwnd);
        const LONG searchBarBottom =
            static_cast<LONG>(80.0f * (dpi > 0 ? dpi : 96) / 96.0f);
        if (rcClient.bottom > searchBarBottom) {
            rcClient.top = searchBarBottom;
        }
        ::InvalidateRect(hwnd, &rcClient, FALSE);
    } else {
        ::InvalidateRect(hwnd, nullptr, FALSE);
    }
}

} // namespace

void LauncherIconManager::Initialize(
    core::ThreadPool* /*thread_pool*/,
    core::RenderEngine* render_engine,
    core::TextureResourcePool* texture_pool,
    shell_view::IconExtractionPipeline* icon_pipeline,
    int app_icon_resource_id) {
    if (render_engine != nullptr) {
        s_renderEngine = render_engine;
    }
    s_texturePool = texture_pool;
    s_iconPipeline = icon_pipeline;
    if (app_icon_resource_id > 0) {
        s_appIconResourceId = app_icon_resource_id;
    }

    if (s_sharedLifetime) {
        s_sharedLifetime->store(false, std::memory_order_release);
    }
    s_sharedLifetime = std::make_shared<std::atomic<bool>>(true);
    s_pendingSharedKeys.clear();
    s_failedSettingsKeys.clear();

    auto& state = GetAsyncState();
    state.IsShuttingDown.store(false, std::memory_order_release);
}

void LauncherIconManager::EnsureAppIconPixelsLoaded() {
    if (s_appIconPixels) {
        return;
    }

    const int app_icon_resource_id =
        (s_appIconResourceId > 0) ? s_appIconResourceId : kDefaultAppIconResourceId;
    HICON hAppIcon = static_cast<HICON>(::LoadImageW(
        ::GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(app_icon_resource_id),
        IMAGE_ICON,
        64,
        64,
        LR_DEFAULTCOLOR));
    if (!hAppIcon && app_icon_resource_id != kFallbackAppIconResourceId) {
        hAppIcon = static_cast<HICON>(::LoadImageW(
            ::GetModuleHandleW(nullptr),
            MAKEINTRESOURCEW(kFallbackAppIconResourceId),
            IMAGE_ICON,
            64,
            64,
            LR_DEFAULTCOLOR));
    }
    if (!hAppIcon) {
        return;
    }

    {
        winrt::com_ptr<IWICImagingFactory> wicFactory;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_WICImagingFactory,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(wicFactory.put())))) {
            s_appIconPixels = ConvertHIconToPBGRA(
                hAppIcon, wicFactory.get(), s_appIconWidth, s_appIconHeight);
        }
    }
    ::DestroyIcon(hAppIcon);

    // 立即卸载按需加载阶段临时使用的 WIC 工厂，不在主线程保留任何 WIC COM 引用
    ::CoFreeUnusedLibrariesEx(0, 0);
}

void LauncherIconManager::Shutdown() noexcept {
    auto& state = GetAsyncState();
    state.IsShuttingDown.store(true, std::memory_order_release);

    if (s_sharedLifetime) {
        s_sharedLifetime->store(false, std::memory_order_release);
        s_sharedLifetime.reset();
    }
    s_pendingSharedKeys.clear();
    s_failedSettingsKeys.clear();

    ClearCache(false);

    {
        std::unique_lock<std::mutex> lock(state.Mutex);
        state.StopWorkerRequested = true;
        state.TaskQueue.clear();
        state.TaskQueue.shrink_to_fit();
        state.LoadingKeys.clear();
        state.LoadingKeys.shrink_to_fit();
        state.PendingQueue.clear();
        state.PendingQueue.shrink_to_fit();
        state.Cv.notify_all();
        state.IdleCv.wait(lock, [&state]() { return state.ActiveWorkers == 0; });
    }

    s_d2dCache.clear();
    s_d2dCache.shrink_to_fit();
    s_commandD2DBitmap = nullptr;
    s_appIconPixels.reset();
    s_appIconWidth = 0;
    s_appIconHeight = 0;
    s_currentRT = nullptr;
    s_renderEngine = nullptr;
    s_texturePool = nullptr;
    s_iconPipeline = nullptr;
}

void LauncherIconManager::TrimDynamicTextures(bool trim_dxgi) noexcept {
    ClearCache(trim_dxgi);
}

void LauncherIconManager::OnDeviceLostRecovered() noexcept {
    s_failedSettingsKeys.clear();
    OnRenderTargetDestroyed();
}

uint64_t LauncherIconManager::GetItemKey(const SearchItem& item) noexcept {
    if (item.type == AppItemType::Settings && item.icon_path && item.icon_path[0] != L'\0') {
        uint64_t h = HashStringFNV1a(item.icon_path, HashStringFNV1a(L"S_"));
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(item.icon_id));
        return h * 1099511628211ULL;
    }
    const uint64_t basis = static_cast<uint64_t>(item.type) + 14695981039346656037ULL;
    return HashStringFNV1a(item.action_path, basis);
}

ID2D1Bitmap* LauncherIconManager::GetCommandD2DBitmap(ID2D1RenderTarget* pRT) {
    if (!pRT) {
        return nullptr;
    }

    if (s_texturePool != nullptr) {
        const int res_id =
            (s_appIconResourceId > 0) ? s_appIconResourceId : kDefaultAppIconResourceId;
        const uint64_t pool_key = ComputeCommandIconPoolKey(res_id);
        if (ID2D1Bitmap1* cached = s_texturePool->FindTexture(pool_key); cached != nullptr) {
            return cached;
        }
        if (!s_appIconPixels) {
            EnsureAppIconPixelsLoaded();
        }
        if (s_appIconPixels && s_appIconWidth > 0 && s_appIconHeight > 0) {
            core::CpuBitmapData cpu{};
            cpu.width = s_appIconWidth;
            cpu.height = s_appIconHeight;
            cpu.stride = s_appIconWidth * sizeof(uint32_t);
            const size_t byte_count = static_cast<size_t>(cpu.stride) * static_cast<size_t>(cpu.height);
            cpu.pixels_pbgra.resize(byte_count);
            std::memcpy(cpu.pixels_pbgra.data(), s_appIconPixels.get(), byte_count);
            // Release CPU buffer immediately once uploaded into shared AppIconLru pool.
            s_appIconPixels.reset();
            s_appIconWidth = 0;
            s_appIconHeight = 0;
            if (ID2D1Bitmap1* uploaded = s_texturePool->PutTextureFromPixels(
                    pool_key, cpu, core::TextureCacheTier::AppIconLru, false);
                uploaded != nullptr) {
                return uploaded;
            }
        }
        return nullptr;
    }

    if (s_currentRT != pRT) {
        s_d2dCache.clear();
        s_d2dCache.shrink_to_fit();
        s_commandD2DBitmap = nullptr;
        s_currentRT = pRT;
    }

    if (s_commandD2DBitmap) {
        return s_commandD2DBitmap.get();
    }

    if (!s_appIconPixels) {
        EnsureAppIconPixelsLoaded();
    }

    if (s_appIconPixels && s_appIconWidth > 0 && s_appIconHeight > 0) {
        const D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        winrt::com_ptr<ID2D1Bitmap> d2dBitmap;
        if (SUCCEEDED(pRT->CreateBitmap(
                D2D1::SizeU(s_appIconWidth, s_appIconHeight),
                s_appIconPixels.get(),
                s_appIconWidth * sizeof(uint32_t),
                &bmpProps,
                d2dBitmap.put()))) {
            s_commandD2DBitmap = d2dBitmap;
            return s_commandD2DBitmap.get();
        }
    }
    return nullptr;
}

ID2D1Bitmap* LauncherIconManager::GetIcon(
    const SearchItem& item, ID2D1RenderTarget* pRT, HWND hwnd) {
    auto& state = GetAsyncState();
    if (state.IsShuttingDown.load(std::memory_order_acquire)) {
        return nullptr;
    }
    if (!pRT) {
        return nullptr;
    }

    if (item.type == AppItemType::Command) {
        return nullptr;
    }

    if (item.type == AppItemType::Calculator) {
        return nullptr;
    }

    const bool is_native_settings_icon =
        (item.type == AppItemType::Settings && item.action_path == L"internal://settings");

    // Shared AppIconLru path for Win32, UWP, and native Windows Settings icon:
    // shares decoded 48x48 GPU icons with Start Menu & Taskbar.
    if ((item.type == AppItemType::Win32 || item.type == AppItemType::UWP ||
         is_native_settings_icon) &&
        s_iconPipeline != nullptr && s_texturePool != nullptr && !item.action_path.empty()) {
        const auto req = shell_view::BuildSharedAppIconRequest(
            item.action_path, item.type == AppItemType::UWP);
        const uint64_t shared_key = s_iconPipeline->ComputeRequestKey(req);
        if (ID2D1Bitmap1* cached = s_texturePool->FindTexture(shared_key); cached != nullptr) {
            return cached;
        }

        if (s_pendingSharedKeys.insert(shared_key).second) {
            auto lifetime = s_sharedLifetime;
            core::TextureResourcePool* pool_ptr = s_texturePool;
            (void)s_iconPipeline->RequestIconAsync(
                req,
                core::TextureCacheTier::AppIconLru,
                [lifetime, pool_ptr, hwnd](uint64_t ready_key, ID2D1Bitmap1* bmp) {
                    if (!lifetime || !lifetime->load(std::memory_order_acquire)) {
                        return;
                    }
                    s_pendingSharedKeys.erase(ready_key);
                    ID2D1Bitmap1* placeholder =
                        (pool_ptr != nullptr) ? pool_ptr->GetPlaceholderBitmap() : nullptr;
                    if (bmp != nullptr && bmp != placeholder) {
                        InvalidateLauncherResultArea(hwnd);
                    }
                });
        }
        return nullptr;
    }

    if (item.type == AppItemType::Settings && (!item.icon_path || item.icon_path[0] == L'\0')) {
        return nullptr;
    }

    // Shared AppIconLru lookup for Windows Settings DLL icons (extracted on demand via STA worker).
    if (item.type == AppItemType::Settings && s_texturePool != nullptr) {
        const uint64_t settings_key = GetItemKey(item);
        if (ID2D1Bitmap1* cached = s_texturePool->FindTexture(settings_key); cached != nullptr) {
            return cached;
        }
        if (s_failedSettingsKeys.contains(settings_key)) {
            return nullptr;
        }
    }

    if (s_currentRT != pRT) {
        s_d2dCache.clear();
        s_d2dCache.shrink_to_fit();
        s_commandD2DBitmap = nullptr;
        s_currentRT = pRT;
    }

    const uint64_t key = GetItemKey(item);

    // 平坦连续数组查找（最多 32 项，完全位于 CPU L1 缓存行内，零节点分配开销）
    for (size_t i = 0; i < s_d2dCache.size(); ++i) {
        if (s_d2dCache[i].Key == key) {
            ID2D1Bitmap* bmp = s_d2dCache[i].Bitmap.get();
            if (i > 0) {
                CacheEntry hit = std::move(s_d2dCache[i]);
                for (size_t j = i; j > 0; --j) {
                    s_d2dCache[j] = std::move(s_d2dCache[j - 1]);
                }
                s_d2dCache[0] = std::move(hit);
            }
            return bmp;
        }
    }

    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        if (!state.IsShuttingDown.load(std::memory_order_relaxed) &&
            !ContainsKey(state.LoadingKeys, key)) {
            state.LoadingKeys.push_back(key);
            state.StopWorkerRequested = false;
            const uint64_t currentGen = state.Generation.load(std::memory_order_relaxed);

            IconLoadTask task;
            task.Key = key;
            task.ActionPath = item.action_path;
            if (item.type == AppItemType::Win32) {
                task.TargetExePath = item.target_exe_path;
            }
            task.IconPath = item.icon_path;
            task.IconId = item.icon_id;
            task.Type = item.type;
            task.Hwnd = hwnd;
            task.Generation = currentGen;

            state.TaskQueue.push_back(std::move(task));

            if (!state.WorkerRunning) {
                state.WorkerRunning = true;
                ++state.ActiveWorkers;
                try {
                    // 专用按需 STA 图标线程：立即 detach 使线程退出后内核立即回收 HANDLE / ETHREAD，
                    // 并通过 ActiveWorkers + IdleCv 在 Shutdown() 中安全等待归零
                    std::thread([]() {
                        auto& st = GetAsyncState();
                        struct WorkerScopeGuard {
                            AsyncIconState& s;
                            ~WorkerScopeGuard() noexcept {
                                {
                                    std::lock_guard<std::mutex> lk(s.Mutex);
                                    if (s.ActiveWorkers > 0) {
                                        --s.ActiveWorkers;
                                    }
                                }
                                s.IdleCv.notify_all();
                            }
                        } workerGuard{st};

                        const HRESULT hr = ::CoInitializeEx(
                            nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                        winrt::com_ptr<IWICImagingFactory> wicFactory;

                        for (;;) {
                            IconLoadTask workerTask;
                            {
                                std::unique_lock<std::mutex> lk(st.Mutex);
                                if (st.TaskQueue.empty() &&
                                    !st.IsShuttingDown.load(std::memory_order_acquire) &&
                                    !st.StopWorkerRequested) {
                                    st.TaskQueue.shrink_to_fit();
                                    st.LoadingKeys.shrink_to_fit();

                                    // 保持短暂 120ms 热待命以吸收连续打字期间的图标请求；超时或显式清理时立即退出销毁 STA 套间
                                    st.Cv.wait_for(
                                        lk, std::chrono::milliseconds(120), [&st]() {
                                            return st.IsShuttingDown.load(
                                                       std::memory_order_acquire) ||
                                                   st.StopWorkerRequested ||
                                                   !st.TaskQueue.empty();
                                        });
                                }

                                if (st.IsShuttingDown.load(std::memory_order_acquire) ||
                                    st.StopWorkerRequested || st.TaskQueue.empty()) {
                                    st.TaskQueue.clear();
                                    st.TaskQueue.shrink_to_fit();
                                    st.LoadingKeys.clear();
                                    st.LoadingKeys.shrink_to_fit();
                                    st.WorkerRunning = false;
                                    break;
                                }

                                workerTask = std::move(st.TaskQueue.front());
                                st.TaskQueue.erase(st.TaskQueue.begin());
                            }

                            if (!wicFactory && SUCCEEDED(hr)) {
                                ::CoCreateInstance(
                                    CLSID_WICImagingFactory,
                                    nullptr,
                                    CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(wicFactory.put()));
                            }

                            LauncherIconManager::ExtractIconAsync(workerTask, wicFactory.get());
                            DrainCurrentThreadStaMessages();
                        }

                        // 严格按序释放 WIC 工厂 -> 排空 STA 隐藏窗口消息 -> 清理 WinRT/COM 缓存 -> 销毁 STA 套间
                        wicFactory = nullptr;
                        DrainCurrentThreadStaMessages();
                        winrt::clear_factory_cache();
                        ::CoFreeUnusedLibrariesEx(0, 0);
                        DrainCurrentThreadStaMessages();

                        if (SUCCEEDED(hr)) {
                            ::CoUninitialize();
                        }
                        ::CoFreeUnusedLibrariesEx(0, 0);
                    }).detach();
                } catch (...) {
                    state.WorkerRunning = false;
                    if (state.ActiveWorkers > 0) {
                        --state.ActiveWorkers;
                    }
                    state.TaskQueue.clear();
                    state.LoadingKeys.clear();
                }
            }
            state.Cv.notify_one();
        }
    }

    return nullptr;
}

void LauncherIconManager::ExtractIconAsync(
    const IconLoadTask& task, IWICImagingFactory* pWicFactory) {
    auto& state = GetAsyncState();
    if (state.IsShuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    if (task.Generation != state.Generation.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(state.Mutex);
        EraseKey(state.LoadingKeys, task.Key);
        return;
    }

    std::unique_ptr<uint32_t[]> pixels;
    UINT width = 0;
    UINT height = 0;

    try {
        if (pWicFactory) {
            if (task.Type == AppItemType::Win32) {
                pixels = ExtractWin32Icon(task, pWicFactory, width, height);
            } else if (task.Type == AppItemType::UWP) {
                pixels = ExtractUwpIcon(task, pWicFactory, width, height);
            } else if (task.Type == AppItemType::Settings) {
                pixels = ExtractSettingsDllIcon(task, pWicFactory, width, height);
            }
        }
    } catch (...) {
    }

    if (state.IsShuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    bool shouldNotify = false;
    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        EraseKey(state.LoadingKeys, task.Key);
        if (!state.IsShuttingDown.load(std::memory_order_acquire) &&
            !state.StopWorkerRequested &&
            task.Generation == state.Generation.load(std::memory_order_acquire)) {
            shouldNotify = state.PendingQueue.empty();
            PendingIconData pending;
            pending.Key = task.Key;
            pending.Pixels = std::move(pixels);
            pending.Width = width;
            pending.Height = height;
            pending.Generation = task.Generation;
            state.PendingQueue.push_back(std::move(pending));
        }
    }

    if (shouldNotify && task.Hwnd && ::IsWindow(task.Hwnd)) {
        ::PostMessageW(task.Hwnd, WM_ICON_LOADED, 0, 0);
    }
}

std::unique_ptr<uint32_t[]> LauncherIconManager::ExtractWin32Icon(
    const IconLoadTask& task,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    const std::wstring& primaryPath =
        !task.TargetExePath.empty() ? task.TargetExePath : task.ActionPath;

    const std::wstring* pathsToTry[2] = {&primaryPath, &task.ActionPath};
    const size_t tryCount = (primaryPath == task.ActionPath) ? 1 : 2;

    for (size_t i = 0; i < tryCount; ++i) {
        const std::wstring& path = *pathsToTry[i];
        if (path.empty()) {
            continue;
        }

        // 优化 1：若目标不是 .lnk 快捷方式（如直连 .exe），优先使用轻量级 SHDefExtractIconW 直接从 PE 资源提取
        if (!EndsWithCaseInsensitive(path, L".lnk")) {
            HICON hIcon = nullptr;
            const HRESULT hrIcon = ::SHDefExtractIconW(
                path.c_str(), 0, 0, &hIcon, nullptr, MAKELONG(64, 0));
            if (hrIcon == S_OK && hIcon) {
                auto result = ConvertHIconToPBGRA(hIcon, pWicFactory, outWidth, outHeight);
                ::DestroyIcon(hIcon);
                if (result) {
                    return result;
                }
            } else if (hIcon) {
                ::DestroyIcon(hIcon);
            }
        }

        // 回退路径：使用 IShellItemImageFactory 处理自定义图标快捷方式或无内嵌图标的特殊可执行程序
        winrt::com_ptr<IShellItemImageFactory> imageFactory;
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                path.c_str(), nullptr, IID_PPV_ARGS(imageFactory.put())))) {
            HBITMAP hbmp = nullptr;
            if (SUCCEEDED(imageFactory->GetImage({64, 64}, SIIGBF_ICONONLY, &hbmp)) &&
                hbmp) {
                auto result = ConvertHBitmapToPBGRA(hbmp, pWicFactory, outWidth, outHeight);
                ::DeleteObject(hbmp);
                if (result) {
                    return result;
                }
            }
        }
    }

    return nullptr;
}

std::unique_ptr<uint32_t[]> LauncherIconManager::ExtractUwpIcon(
    const IconLoadTask& task,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    // 1. Prefer direct unplated PNG asset from the UWP package (avoids Win11 24H2's
    //    solid accent-blue tile plate returned by IShellItemImageFactory + SIIGBF_ICONONLY).
    if (pWicFactory != nullptr && !task.ActionPath.empty()) {
        const std::wstring unplated_png =
            shell_view::IconExtractionPipeline::ResolveUnplatedUwpLogoPath(task.ActionPath, 64u);
        if (!unplated_png.empty()) {
            winrt::com_ptr<IWICBitmapDecoder> decoder;
            if (SUCCEEDED(pWicFactory->CreateDecoderFromFilename(
                    unplated_png.c_str(),
                    nullptr,
                    GENERIC_READ,
                    WICDecodeMetadataCacheOnDemand,
                    decoder.put())) &&
                decoder) {
                winrt::com_ptr<IWICBitmapFrameDecode> frame;
                if (SUCCEEDED(decoder->GetFrame(0, frame.put())) && frame) {
                    UINT fw = 0;
                    UINT fh = 0;
                    if (SUCCEEDED(frame->GetSize(&fw, &fh)) && fw > 0 && fh > 0) {
                        IWICBitmapSource* source = frame.get();
                        winrt::com_ptr<IWICBitmapScaler> scaler;
                        if (fw > 64u || fh > 64u) {
                            const double scale =
                                (std::min)(64.0 / static_cast<double>(fw), 64.0 / static_cast<double>(fh));
                            const UINT dst_w = (std::max)(1u, static_cast<UINT>(fw * scale + 0.5));
                            const UINT dst_h = (std::max)(1u, static_cast<UINT>(fh * scale + 0.5));
                            if (SUCCEEDED(pWicFactory->CreateBitmapScaler(scaler.put())) &&
                                scaler &&
                                SUCCEEDED(scaler->Initialize(
                                    frame.get(), dst_w, dst_h, WICBitmapInterpolationModeFant))) {
                                source = scaler.get();
                            }
                        }
                        if (auto result = CopySourceToPBGRA(source, pWicFactory, outWidth, outHeight)) {
                            return result;
                        }
                    }
                }
            }
        }
    }

    // 2. Fallback: IShellItemImageFactory without SIIGBF_ICONONLY first (unplated on 24H2),
    //    then SIIGBF_ICONONLY as a last resort.
    winrt::com_ptr<IShellItem> shellItem;
    if (SUCCEEDED(::SHCreateItemInKnownFolder(
            FOLDERID_AppsFolder,
            0,
            task.ActionPath.c_str(),
            IID_PPV_ARGS(shellItem.put())))) {
        if (auto imageFactory = shellItem.try_as<IShellItemImageFactory>()) {
            HBITMAP hbmp = nullptr;
            HRESULT hr = imageFactory->GetImage({64, 64}, SIIGBF_RESIZETOFIT, &hbmp);
            if (FAILED(hr) || !hbmp) {
                if (hbmp) {
                    ::DeleteObject(hbmp);
                    hbmp = nullptr;
                }
                hr = imageFactory->GetImage({64, 64}, SIIGBF_RESIZETOFIT | SIIGBF_ICONONLY, &hbmp);
            }
            if (SUCCEEDED(hr) && hbmp) {
                auto result = ConvertHBitmapToPBGRA(hbmp, pWicFactory, outWidth, outHeight);
                ::DeleteObject(hbmp);
                if (result) {
                    return result;
                }
            } else if (hbmp) {
                ::DeleteObject(hbmp);
            }
        }
    }
    return nullptr;
}

std::unique_ptr<uint32_t[]> LauncherIconManager::ConvertHIconToPBGRA(
    HICON hIcon,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    if (!hIcon || !pWicFactory) {
        return nullptr;
    }

    winrt::com_ptr<IWICBitmap> wicBitmap;
    if (SUCCEEDED(pWicFactory->CreateBitmapFromHICON(hIcon, wicBitmap.put())) && wicBitmap) {
        return CopySourceToPBGRA(wicBitmap.get(), pWicFactory, outWidth, outHeight);
    }
    return nullptr;
}

std::unique_ptr<uint32_t[]> LauncherIconManager::ConvertHBitmapToPBGRA(
    HBITMAP hbmp,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    if (!hbmp || !pWicFactory) {
        return nullptr;
    }

    winrt::com_ptr<IWICBitmap> wicBitmap;
    if (SUCCEEDED(pWicFactory->CreateBitmapFromHBITMAP(
            hbmp, nullptr, WICBitmapUseAlpha, wicBitmap.put())) &&
        wicBitmap) {
        return CopySourceToPBGRA(wicBitmap.get(), pWicFactory, outWidth, outHeight);
    }
    return nullptr;
}

std::unique_ptr<uint32_t[]> LauncherIconManager::CopySourceToPBGRA(
    IWICBitmapSource* pSource,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    outWidth = 0;
    outHeight = 0;
    if (!pSource || !pWicFactory) {
        return nullptr;
    }

    UINT width = 0;
    UINT height = 0;
    if (FAILED(pSource->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 256 || height > 256) {
        return nullptr;
    }

    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(pWicFactory->CreateFormatConverter(converter.put()))) {
        return nullptr;
    }

    // 使用 WICBitmapPaletteTypeCustom 避免 32bppPBGRA 转换时无谓初始化 MedianCut 调色板量化器
    if (FAILED(converter->Initialize(
            pSource,
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0f,
            WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
    auto pixels = std::make_unique<uint32_t[]>(pixelCount);
    const UINT stride = width * sizeof(uint32_t);
    const UINT bufferSize = static_cast<UINT>(pixelCount * sizeof(uint32_t));

    if (SUCCEEDED(converter->CopyPixels(
            nullptr, stride, bufferSize, reinterpret_cast<BYTE*>(pixels.get())))) {
        outWidth = width;
        outHeight = height;
        return pixels;
    }

    return nullptr;
}

void LauncherIconManager::ProcessPendingIcons(ID2D1RenderTarget* pRT, HWND hwnd) {
    if (!pRT) {
        CancelPendingTasks();
        return;
    }

    if (s_currentRT != pRT) {
        s_d2dCache.clear();
        s_d2dCache.shrink_to_fit();
        s_commandD2DBitmap = nullptr;
        s_currentRT = pRT;
    }

    auto& state = GetAsyncState();
    std::vector<PendingIconData> localQueue;
    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        localQueue.swap(state.PendingQueue);
        state.PendingQueue.shrink_to_fit();
    }

    bool anyCreated = false;
    const uint64_t currentGen = state.Generation.load(std::memory_order_acquire);
    const D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    for (auto& data : localQueue) {
        if (data.Generation == currentGen) {
            if (s_texturePool != nullptr) {
                if (data.Pixels && data.Width > 0 && data.Height > 0) {
                    core::CpuBitmapData cpu{};
                    cpu.width = data.Width;
                    cpu.height = data.Height;
                    cpu.stride = data.Width * sizeof(uint32_t);
                    const size_t byte_count =
                        static_cast<size_t>(cpu.stride) * static_cast<size_t>(cpu.height);
                    cpu.pixels_pbgra.resize(byte_count);
                    std::memcpy(cpu.pixels_pbgra.data(), data.Pixels.get(), byte_count);
                    data.Pixels.reset();

                    if (s_texturePool->PutTextureFromPixels(
                            data.Key, cpu, core::TextureCacheTier::AppIconLru, false) != nullptr) {
                        anyCreated = true;
                    } else {
                        s_failedSettingsKeys.insert(data.Key);
                    }
                } else {
                    s_failedSettingsKeys.insert(data.Key);
                }
                continue;
            }

            winrt::com_ptr<ID2D1Bitmap> d2dBitmap;
            if (data.Pixels && data.Width > 0 && data.Height > 0) {
                const HRESULT createHr = pRT->CreateBitmap(
                    D2D1::SizeU(data.Width, data.Height),
                    data.Pixels.get(),
                    data.Width * sizeof(uint32_t),
                    &bmpProps,
                    d2dBitmap.put());
                data.Pixels.reset();
                if (SUCCEEDED(createHr) && s_renderEngine != nullptr) {
                    s_renderEngine->NotifyTextureUploadBytes(
                        static_cast<size_t>(data.Width) * static_cast<size_t>(data.Height) * sizeof(uint32_t));
                }
            }

            bool found = false;
            for (size_t i = 0; i < s_d2dCache.size(); ++i) {
                if (s_d2dCache[i].Key == data.Key) {
                    s_d2dCache[i].Bitmap = d2dBitmap;
                    if (i > 0) {
                        CacheEntry updated = std::move(s_d2dCache[i]);
                        for (size_t j = i; j > 0; --j) {
                            s_d2dCache[j] = std::move(s_d2dCache[j - 1]);
                        }
                        s_d2dCache[0] = std::move(updated);
                    }
                    found = true;
                    break;
                }
            }

            if (!found) {
                if (s_d2dCache.size() >= MAX_CACHE_SIZE) {
                    s_d2dCache.pop_back();
                } else if (s_d2dCache.capacity() == 0) {
                    s_d2dCache.reserve(MAX_CACHE_SIZE);
                }
                s_d2dCache.insert(s_d2dCache.begin(), CacheEntry{data.Key, d2dBitmap});
            }

            if (d2dBitmap) {
                anyCreated = true;
            }
        }
    }

    if (anyCreated) {
        InvalidateLauncherResultArea(hwnd);
    }
}

void LauncherIconManager::CancelPendingTasks() noexcept {
    s_pendingSharedKeys.clear();
    auto& state = GetAsyncState();
    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        state.Generation.fetch_add(1, std::memory_order_acq_rel);
        state.TaskQueue.clear();
        state.TaskQueue.shrink_to_fit();
        state.PendingQueue.clear();
        state.PendingQueue.shrink_to_fit();
        state.LoadingKeys.clear();
        state.LoadingKeys.shrink_to_fit();
    }
    state.Cv.notify_all();
}

void LauncherIconManager::ClearResultCache() noexcept {
    s_pendingSharedKeys.clear();
    auto& state = GetAsyncState();
    {
        std::lock_guard<std::mutex> lock(state.Mutex);
        state.Generation.fetch_add(1, std::memory_order_acq_rel);
        state.StopWorkerRequested = true;
        state.TaskQueue.clear();
        state.TaskQueue.shrink_to_fit();
        state.PendingQueue.clear();
        state.PendingQueue.shrink_to_fit();
        state.LoadingKeys.clear();
        state.LoadingKeys.shrink_to_fit();
    }
    state.Cv.notify_all();

    s_d2dCache.clear();
    s_d2dCache.shrink_to_fit();
}

void LauncherIconManager::ClearCache(bool trim_dxgi) noexcept {
    const bool hadGpuResources =
        !s_d2dCache.empty() || (s_commandD2DBitmap != nullptr);

    ClearResultCache();

    s_commandD2DBitmap = nullptr;
    s_appIconPixels.reset();
    s_appIconWidth = 0;
    s_appIconHeight = 0;
    if (trim_dxgi && hadGpuResources && s_renderEngine != nullptr) {
        s_renderEngine->TrimDxgiDevice();
    }
}

bool LauncherIconManager::HasCachedResources() noexcept {
    return !s_d2dCache.empty() || (s_commandD2DBitmap != nullptr) ||
           (s_appIconPixels != nullptr);
}

void LauncherIconManager::OnRenderTargetDestroyed() noexcept {
    ClearCache(false);
    s_currentRT = nullptr;
}

std::unique_ptr<uint32_t[]> LauncherIconManager::ExtractSettingsDllIcon(
    const IconLoadTask& task,
    IWICImagingFactory* pWicFactory,
    UINT& outWidth,
    UINT& outHeight) {
    if (!task.IconPath || task.IconPath[0] == L'\0' || !pWicFactory) {
        return nullptr;
    }

    static const std::wstring s_sysDirPrefix = []() {
        WCHAR buf[MAX_PATH];
        const UINT len = ::GetSystemDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? (std::wstring(buf, len) + L'\\') : std::wstring();
    }();

    static const std::wstring s_winDirPrefix = []() {
        WCHAR buf[MAX_PATH];
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? (std::wstring(buf, len) + L'\\') : std::wstring();
    }();

    const std::wstring_view iconView(task.IconPath);
    std::wstring fullDllPath;
    if (iconView.find(L':') != std::wstring_view::npos) {
        fullDllPath.assign(iconView);
    } else {
        if (s_sysDirPrefix.empty()) {
            return nullptr;
        }
        fullDllPath = s_sysDirPrefix;
        fullDllPath.append(iconView);
        if (::GetFileAttributesW(fullDllPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
            !s_winDirPrefix.empty()) {
            std::wstring winCandidate = s_winDirPrefix;
            winCandidate.append(iconView);
            if (::GetFileAttributesW(winCandidate.c_str()) != INVALID_FILE_ATTRIBUTES) {
                fullDllPath = std::move(winCandidate);
            }
        }
    }

    HICON hIcon = nullptr;
    const HRESULT hr = ::SHDefExtractIconW(
        fullDllPath.c_str(), task.IconId, 0, &hIcon, nullptr, MAKELONG(64, 0));
    if (hr == S_OK && hIcon) {
        auto result = ConvertHIconToPBGRA(hIcon, pWicFactory, outWidth, outHeight);
        ::DestroyIcon(hIcon);
        return result;
    }
    if (hIcon) {
        ::DestroyIcon(hIcon);
    }
    return nullptr;
}

} // namespace liteshell::plugins::launcher
