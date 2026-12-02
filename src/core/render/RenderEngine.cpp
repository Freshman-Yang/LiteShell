#include "os/pch.h"
#include "common/Logger.h"
#include "core/render/RenderEngine.h"

namespace liteshell::core {

using Microsoft::WRL::ComPtr;

RenderEngine::RenderEngine() = default;

RenderEngine::~RenderEngine() {
    Shutdown();
}

bool RenderEngine::Initialize(EventBus* event_bus) {
    event_bus_ = event_bus;

    if (!CreateIndependentFactories()) {
        LS_LOG_ERROR("Render", "CreateIndependentFactories failed");
        return false;
    }

    {
        std::unique_lock lock(device_mutex_);
        if (!CreateGpuDevicePipeline()) {
            LS_LOG_ERROR("Render", "CreateGpuDevicePipeline failed during Initialize");
            return false;
        }
    }

    device_generation_id_.store(1, std::memory_order_release);
    initialized_.store(true, std::memory_order_release);
    return true;
}

void RenderEngine::Shutdown() noexcept {
    initialized_.store(false, std::memory_order_release);

    {
        std::lock_guard lock(listeners_mutex_);
        recovery_listeners_.clear();
    }

    {
        std::unique_lock lock(device_mutex_);
        ReleaseGpuDevicePipeline();
        force_warp_fallback_ = false;
        last_failed_recovery_tick_ms_ = 0;
        last_successful_recovery_tick_ms_ = 0;
        recent_recovery_ticks_ms_.clear();
    }

    wic_factory2_.Reset();
    wic_factory_.Reset();
    dwrite_factory3_.Reset();
    dwrite_factory_.Reset();
    d2d_factory_.Reset();
    event_bus_ = nullptr;
}

bool RenderEngine::CreateIndependentFactories() {
    if (!d2d_factory_) {
        D2D1_FACTORY_OPTIONS options{};
#if defined(_DEBUG)
        options.debugLevel = D2D1_DEBUG_LEVEL_NONE;
#endif
        HRESULT hr = ::D2D1CreateFactory(
            D2D1_FACTORY_TYPE_MULTI_THREADED,
            __uuidof(ID2D1Factory3),
            &options,
            reinterpret_cast<void**>(d2d_factory_.GetAddressOf()));
        if (FAILED(hr) || !d2d_factory_) {
            return false;
        }
    }

    if (!dwrite_factory_) {
        HRESULT hr = ::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory3),
            reinterpret_cast<IUnknown**>(dwrite_factory3_.GetAddressOf()));
        if (SUCCEEDED(hr) && dwrite_factory3_) {
            dwrite_factory_ = dwrite_factory3_;
        } else {
            hr = ::DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwrite_factory_.GetAddressOf()));
            if (FAILED(hr) || !dwrite_factory_) {
                return false;
            }
            dwrite_factory_.As(&dwrite_factory3_);
        }
    }

    if (!wic_factory_) {
        HRESULT hr = ::CoCreateInstance(
            CLSID_WICImagingFactory2,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&wic_factory2_));
        if (SUCCEEDED(hr) && wic_factory2_) {
            wic_factory_ = wic_factory2_;
        } else {
            hr = ::CoCreateInstance(
                CLSID_WICImagingFactory,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&wic_factory_));
            if (FAILED(hr) || !wic_factory_) {
                return false;
            }
            wic_factory_.As(&wic_factory2_);
        }
    }

    return true;
}

bool RenderEngine::CreateGpuDevicePipeline() {
    ReleaseGpuDevicePipeline();

    static constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    const UINT create_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL achieved_level = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = E_FAIL;
    if (!force_warp_fallback_) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            create_flags,
            kFeatureLevels,
            static_cast<UINT>(std::size(kFeatureLevels)),
            D3D11_SDK_VERSION,
            &d3d_device_,
            &achieved_level,
            &d3d_context_);
    }

    if (!force_warp_fallback_ && SUCCEEDED(hr) && d3d_device_) {
        using_warp_fallback_.store(false, std::memory_order_release);
    } else {
        const HRESULT hw_hr = hr;
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            create_flags,
            kFeatureLevels,
            static_cast<UINT>(std::size(kFeatureLevels)),
            D3D11_SDK_VERSION,
            &d3d_device_,
            &achieved_level,
            &d3d_context_);
        if (FAILED(hr) || !d3d_device_) {
            LS_LOG_ERROR(
                "Render",
                "D3D11CreateDevice failed (hw_hr=0x{:08X}, warp_hr=0x{:08X}, forced_warp={})",
                static_cast<uint32_t>(hw_hr),
                static_cast<uint32_t>(hr),
                force_warp_fallback_);
            return false;
        }
        using_warp_fallback_.store(true, std::memory_order_release);
        LS_LOG_WARN(
            "Render",
            "Using D3D11 WARP software fallback (hw_hr=0x{:08X}, forced_warp={})",
            static_cast<uint32_t>(hw_hr),
            force_warp_fallback_);
    }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(d3d_device_.As(&multithread)) && multithread) {
        (void)multithread->SetMultithreadProtected(TRUE);
    }

    hr = d3d_device_.As(&dxgi_device_);
    if (FAILED(hr) || !dxgi_device_) {
        LS_LOG_ERROR("Render", "QueryInterface IDXGIDevice failed (hr=0x{:08X})", static_cast<uint32_t>(hr));
        ReleaseGpuDevicePipeline();
        return false;
    }

    // Set maximum frame latency to 1 to minimize input-to-photon latency and memory footprint.
    dxgi_device_->SetMaximumFrameLatency(1);

    ComPtr<IDXGIAdapter> dxgi_adapter;
    hr = dxgi_device_->GetAdapter(&dxgi_adapter);
    if (FAILED(hr) || !dxgi_adapter) {
        LS_LOG_ERROR("Render", "IDXGIDevice::GetAdapter failed (hr=0x{:08X})", static_cast<uint32_t>(hr));
        ReleaseGpuDevicePipeline();
        return false;
    }

    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(dxgi_adapter->GetDesc(&adapter_desc))) {
        LS_LOG_INFO(
            "Render",
            "GPU pipeline ready: mode={} adapter=\"{}\" FL=0x{:X}",
            using_warp_fallback_.load(std::memory_order_relaxed) ? "WARP" : "HW",
            Logger::WideToUtf8(adapter_desc.Description),
            static_cast<uint32_t>(achieved_level));
    }

    hr = dxgi_adapter->GetParent(IID_PPV_ARGS(&dxgi_factory_));
    if (FAILED(hr) || !dxgi_factory_) {
        LS_LOG_ERROR("Render", "IDXGIAdapter::GetParent(IDXGIFactory) failed (hr=0x{:08X})", static_cast<uint32_t>(hr));
        ReleaseGpuDevicePipeline();
        return false;
    }

    hr = d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_);
    if (FAILED(hr) || !d2d_device_) {
        LS_LOG_ERROR("Render", "ID2D1Factory::CreateDevice failed (hr=0x{:08X})", static_cast<uint32_t>(hr));
        ReleaseGpuDevicePipeline();
        return false;
    }

    // Cap Direct2D's internal unused-resource cache (default is 64 MB) so closed flyout
    // staging/glyph/layer surfaces do not pin 8 MB UMA VidMm slabs at idle.
    d2d_device_->SetMaximumTextureMemory(4ULL * 1024ULL * 1024ULL);

    hr = d2d_device_->CreateDeviceContext(
        D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
        &shared_d2d_context_);
    if (FAILED(hr) || !shared_d2d_context_) {
        LS_LOG_ERROR("Render", "ID2D1Device::CreateDeviceContext failed (hr=0x{:08X})", static_cast<uint32_t>(hr));
        ReleaseGpuDevicePipeline();
        return false;
    }

    // Initialize DirectComposition device (best-effort; falls back gracefully if unavailable in headless test environments).
    hr = ::DCompositionCreateDevice2(
        d2d_device_.Get(),
        IID_PPV_ARGS(&dcomp_desktop_device_));
    if (SUCCEEDED(hr) && dcomp_desktop_device_) {
        dcomp_desktop_device_.As(&dcomp_device_);
    } else {
        const HRESULT dcomp1_hr = ::DCompositionCreateDevice(
            dxgi_device_.Get(),
            IID_PPV_ARGS(&dcomp_device_));
        if (FAILED(dcomp1_hr)) {
            LS_LOG_WARN(
                "Render",
                "DirectComposition unavailable (dcomp2_hr=0x{:08X}, dcomp1_hr=0x{:08X})",
                static_cast<uint32_t>(hr),
                static_cast<uint32_t>(dcomp1_hr));
        }
    }

    return true;
}

void RenderEngine::ReleaseGpuDevicePipeline() noexcept {
    dcomp_device_.Reset();
    dcomp_desktop_device_.Reset();
    shared_d2d_context_.Reset();
    d2d_device_.Reset();
    dxgi_factory_.Reset();
    dxgi_device_.Reset();
    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
    }
    d3d_context_.Reset();
    d3d_device_.Reset();
    pending_texture_upload_bytes_.store(0, std::memory_order_relaxed);
}

ID3D11Device* RenderEngine::GetD3DDevice() const noexcept {
    std::shared_lock lock(device_mutex_);
    return d3d_device_.Get();
}

ID3D11DeviceContext* RenderEngine::GetD3DImmediateContext() const noexcept {
    std::shared_lock lock(device_mutex_);
    return d3d_context_.Get();
}

IDXGIDevice1* RenderEngine::GetDxgiDevice() const noexcept {
    std::shared_lock lock(device_mutex_);
    return dxgi_device_.Get();
}

IDXGIFactory2* RenderEngine::GetDxgiFactory() const noexcept {
    std::shared_lock lock(device_mutex_);
    return dxgi_factory_.Get();
}

ID2D1Device2* RenderEngine::GetD2DDevice() const noexcept {
    std::shared_lock lock(device_mutex_);
    return d2d_device_.Get();
}

ID2D1DeviceContext* RenderEngine::GetSharedD2DContext() const noexcept {
    std::shared_lock lock(device_mutex_);
    return shared_d2d_context_.Get();
}

IDCompositionDesktopDevice* RenderEngine::GetDCompDesktopDevice() const noexcept {
    std::shared_lock lock(device_mutex_);
    return dcomp_desktop_device_.Get();
}

IDCompositionDevice* RenderEngine::GetDCompDevice() const noexcept {
    std::shared_lock lock(device_mutex_);
    return dcomp_device_.Get();
}

Result<ComPtr<ID2D1DeviceContext>> RenderEngine::CreateDeviceContext(
    D2D1_DEVICE_CONTEXT_OPTIONS options) const {
    std::shared_lock lock(device_mutex_);
    if (!d2d_device_) {
        return Result<ComPtr<ID2D1DeviceContext>>::Err(
            ErrorCode::DeviceLost, L"D2D device is not initialized");
    }

    ComPtr<ID2D1DeviceContext> ctx;
    const HRESULT hr = d2d_device_->CreateDeviceContext(options, &ctx);
    if (FAILED(hr) || !ctx) {
        return Result<ComPtr<ID2D1DeviceContext>>::Err(
            IsDeviceLostHResult(hr) ? ErrorCode::DeviceLost : ErrorCode::ComError,
            L"ID2D1Device::CreateDeviceContext failed",
            static_cast<int32_t>(hr));
    }

    return Result<ComPtr<ID2D1DeviceContext>>::Ok(std::move(ctx));
}

Result<ComPtr<ID2D1Bitmap1>> RenderEngine::CreateBitmapFromMemory(
    uint32_t width,
    uint32_t height,
    uint32_t stride,
    const void* pixels_pbgra,
    float dpi_x,
    float dpi_y,
    uint64_t* out_device_generation_id) const {
    if (out_device_generation_id != nullptr) {
        *out_device_generation_id = 0;
    }

    if (width == 0 || height == 0 ||
        width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        stride < static_cast<uint64_t>(width) * 4ULL ||
        pixels_pbgra == nullptr) {
        return Result<ComPtr<ID2D1Bitmap1>>::Err(
            ErrorCode::InvalidArgument, L"Invalid bitmap dimensions or buffer pointer");
    }

    auto device_lock = AcquireDeviceLock();
    if (!shared_d2d_context_) {
        return Result<ComPtr<ID2D1Bitmap1>>::Err(
            ErrorCode::DeviceLost, L"Shared D2D DeviceContext is unavailable");
    }

    const uint64_t gen_id = device_generation_id_.load(std::memory_order_acquire);

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi_x,
        dpi_y);

    ComPtr<ID2D1Bitmap1> bitmap;
    const HRESULT hr = shared_d2d_context_->CreateBitmap(
        D2D1::SizeU(width, height),
        pixels_pbgra,
        stride,
        &props,
        &bitmap);

    if (FAILED(hr) || !bitmap) {
        return Result<ComPtr<ID2D1Bitmap1>>::Err(
            IsDeviceLostHResult(hr) ? ErrorCode::DeviceLost : ErrorCode::ComError,
            L"ID2D1DeviceContext::CreateBitmap failed",
            static_cast<int32_t>(hr));
    }

    const size_t uploaded_bytes = static_cast<size_t>(stride) * static_cast<size_t>(height);
    if (d3d_context_ &&
        pending_texture_upload_bytes_.fetch_add(uploaded_bytes, std::memory_order_relaxed) +
            uploaded_bytes >= kTextureUploadFlushThresholdBytes) {
        pending_texture_upload_bytes_.store(0, std::memory_order_relaxed);
        d3d_context_->Flush();
    }

    if (out_device_generation_id != nullptr) {
        *out_device_generation_id = gen_id;
    }
    return Result<ComPtr<ID2D1Bitmap1>>::Ok(std::move(bitmap));
}

Result<ComPtr<IWICImagingFactory>> RenderEngine::CreateWorkerWicFactory() {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = ::CoCreateInstance(
        CLSID_WICImagingFactory2,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        hr = ::CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&factory));
    }
    if (FAILED(hr) || !factory) {
        return Result<ComPtr<IWICImagingFactory>>::Err(
            ErrorCode::ComError,
            L"Failed to create worker IWICImagingFactory",
            static_cast<int32_t>(hr));
    }
    return Result<ComPtr<IWICImagingFactory>>::Ok(std::move(factory));
}

bool RenderEngine::HandleDeviceLost(HRESULT reason_hr, uint64_t failed_generation_id) {
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }

    // Re-entrancy guard: prevent nested HandleDeviceLost() inside D2DDeviceLostRecoveredEvent.
    bool expected_recovering = false;
    if (!recovering_.compare_exchange_strong(
            expected_recovering, true, std::memory_order_acq_rel)) {
        return false;
    }

    struct ScopedAtomicFlagReset {
        std::atomic<bool>& flag;
        ~ScopedAtomicFlagReset() noexcept { flag.store(false, std::memory_order_release); }
    } reset_guard{recovering_};

    constexpr uint64_t kRecoveryWindowMs = 10000ULL;
    constexpr uint64_t kFailedRetryCooldownMs = 500ULL;
    constexpr uint64_t kDuplicateSuccessCooldownMs = 200ULL;
    constexpr uint64_t kStormThrottleCooldownMs = 2000ULL;
    constexpr size_t kHardwareToWarpThreshold = 2; // 3rd loss within 10s forces WARP
    constexpr size_t kMaxRecoveriesPerWindow = 5;

    uint64_t new_generation = 0;
    {
        std::unique_lock lock(device_mutex_);
        const uint64_t current_gen = device_generation_id_.load(std::memory_order_acquire);
        const bool current_device_healthy =
            d3d_device_ != nullptr && SUCCEEDED(d3d_device_->GetDeviceRemovedReason());

        // Sibling surface reporting an already-recovered older generation: skip duplicate rebuild.
        if (failed_generation_id != 0 &&
            failed_generation_id != current_gen &&
            current_device_healthy) {
            return true;
        }

        const uint64_t now_tick = ::GetTickCount64();

        // Cooldown after a recent failed recovery attempt so WM_PAINT cannot spin CPU at 100%.
        if (last_failed_recovery_tick_ms_ != 0 &&
            now_tick >= last_failed_recovery_tick_ms_ &&
            (now_tick - last_failed_recovery_tick_ms_) < kFailedRetryCooldownMs) {
            return false;
        }

        // Coalesce back-to-back calls when the newly built device is still healthy.
        if (current_device_healthy &&
            last_successful_recovery_tick_ms_ != 0 &&
            now_tick >= last_successful_recovery_tick_ms_ &&
            (now_tick - last_successful_recovery_tick_ms_) < kDuplicateSuccessCooldownMs) {
            return true;
        }

        std::erase_if(recent_recovery_ticks_ms_, [now_tick](uint64_t tick) {
            return now_tick >= tick && (now_tick - tick) > kRecoveryWindowMs;
        });

        // Circuit breaker: if even WARP keeps losing surfaces in a storm, throttle rebuilds.
        const HRESULT removed_reason =
            (d3d_device_ != nullptr) ? d3d_device_->GetDeviceRemovedReason() : reason_hr;
        if (recent_recovery_ticks_ms_.size() >= kMaxRecoveriesPerWindow) {
            force_warp_fallback_ = true;
            if (!recent_recovery_ticks_ms_.empty() &&
                now_tick >= recent_recovery_ticks_ms_.back() &&
                (now_tick - recent_recovery_ticks_ms_.back()) < kStormThrottleCooldownMs) {
                LS_LOG_WARN(
                    "Render",
                    "Device lost recovery throttled (reason=0x{:08X}, removed=0x{:08X}, recent={})",
                    static_cast<uint32_t>(reason_hr),
                    static_cast<uint32_t>(removed_reason),
                    recent_recovery_ticks_ms_.size());
                return false;
            }
        } else if (recent_recovery_ticks_ms_.size() >= kHardwareToWarpThreshold &&
                   !force_warp_fallback_) {
            // Hardware GPU driver reset >= 3 times within 10s: switch to WARP rasterizer.
            LS_LOG_WARN(
                "Render",
                "Repeated GPU device loss ({} in 10s), switching to WARP fallback",
                recent_recovery_ticks_ms_.size() + 1);
            force_warp_fallback_ = true;
        }

        LS_LOG_WARN(
            "Render",
            "Rebuilding GPU device after loss (reason=0x{:08X}, removed=0x{:08X}, gen={})",
            static_cast<uint32_t>(reason_hr),
            static_cast<uint32_t>(removed_reason),
            current_gen);

        if (!CreateGpuDevicePipeline()) {
            last_failed_recovery_tick_ms_ = ::GetTickCount64();
            LS_LOG_ERROR("Render", "GPU device recovery failed");
            return false;
        }

        const uint64_t done_tick = ::GetTickCount64();
        last_failed_recovery_tick_ms_ = 0;
        last_successful_recovery_tick_ms_ = done_tick;
        recent_recovery_ticks_ms_.push_back(done_tick);
        new_generation = device_generation_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
        LS_LOG_INFO("Render", "GPU device recovered (new_gen={})", new_generation);
    }

    // Notify internal synchronous listeners (e.g. BrushAndFontCache) first.
    std::vector<DeviceRecoveredCallback> callbacks;
    {
        std::lock_guard lock(listeners_mutex_);
        callbacks.reserve(recovery_listeners_.size());
        for (const auto& entry : recovery_listeners_) {
            if (entry.callback) {
                callbacks.push_back(entry.callback);
            }
        }
    }
    for (const auto& cb : callbacks) {
        try {
            cb(new_generation);
        } catch (...) {
        }
    }

    // Broadcast D2DDeviceLostRecoveredEvent to TextureResourcePool and all shell modules/windows.
    if (event_bus_ != nullptr) {
        const events::D2DDeviceLostRecoveredEvent ev{new_generation};
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(ev);
        } else {
            event_bus_->PostToMainThread(ev);
        }
    }

    return true;
}

uint64_t RenderEngine::AddDeviceRecoveredListener(DeviceRecoveredCallback callback) {
    if (!callback) {
        return 0;
    }
    const uint64_t id = next_listener_id_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(listeners_mutex_);
    recovery_listeners_.push_back(ListenerEntry{id, std::move(callback)});
    return id;
}

void RenderEngine::RemoveDeviceRecoveredListener(uint64_t listener_id) noexcept {
    if (listener_id == 0) {
        return;
    }
    std::lock_guard lock(listeners_mutex_);
    std::erase_if(recovery_listeners_, [listener_id](const ListenerEntry& entry) {
        return entry.id == listener_id;
    });
}

void RenderEngine::TrimDxgiDevice() noexcept {
    auto lock = AcquireDeviceLock();
    if (!dxgi_device_) {
        return;
    }
    if (shared_d2d_context_) {
        (void)shared_d2d_context_->Flush();
    }
    if (d2d_device_) {
        d2d_device_->ClearResources(0);
    }
    if (d3d_context_) {
        d3d_context_->ClearState();
        d3d_context_->Flush();
        pending_texture_upload_bytes_.store(0, std::memory_order_relaxed);
    }
    ComPtr<IDXGIDevice3> dxgi_device3;
    if (SUCCEEDED(dxgi_device_.As(&dxgi_device3)) && dxgi_device3) {
        dxgi_device3->Trim();
    }
}

void RenderEngine::NotifyTextureUploadBytes(size_t uploaded_bytes) const noexcept {
    if (uploaded_bytes == 0) {
        return;
    }
    if (pending_texture_upload_bytes_.fetch_add(uploaded_bytes, std::memory_order_relaxed) +
            uploaded_bytes < kTextureUploadFlushThresholdBytes) {
        return;
    }
    auto lock = AcquireDeviceLock();
    if (d3d_context_) {
        pending_texture_upload_bytes_.store(0, std::memory_order_relaxed);
        d3d_context_->Flush();
    }
}

} // namespace liteshell::core
