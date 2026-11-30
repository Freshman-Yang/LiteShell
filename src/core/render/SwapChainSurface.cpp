#include "os/pch.h"
#include "core/render/SwapChainSurface.h"

namespace liteshell::core {

using Microsoft::WRL::ComPtr;

namespace {

[[nodiscard]] D2D1_COLOR_F ToD2DColorF(const ColorRgba& c) noexcept {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

} // namespace

SwapChainSurface::SwapChainSurface() = default;

SwapChainSurface::~SwapChainSurface() {
    Shutdown();
}

bool SwapChainSurface::Initialize(
    RenderEngine* render_engine,
    HWND hwnd,
    int32_t width_px,
    int32_t height_px,
    uint32_t dpi) {
    Shutdown();

    if (render_engine == nullptr || !render_engine->IsInitialized() || hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    render_engine_ = render_engine;
    hwnd_ = hwnd;
    dpi_ = (dpi > 0) ? dpi : kDefaultSystemDpi;

    if (width_px <= 0 || height_px <= 0) {
        RECT client_rc{};
        if (::GetClientRect(hwnd_, &client_rc)) {
            width_px = client_rc.right - client_rc.left;
            height_px = client_rc.bottom - client_rc.top;
        }
    }

    width_px_ = std::clamp(width_px, 1, static_cast<int32_t>(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION));
    height_px_ = std::clamp(height_px, 1, static_cast<int32_t>(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION));

    if (!RecreateSurfaceResources()) {
        Shutdown();
        return false;
    }
    return true;
}

void SwapChainSurface::Shutdown() noexcept {
    const bool had_active_resources =
        (d2d_context_ != nullptr || swap_chain_ != nullptr || target_bitmap_ != nullptr ||
         dcomp_visual_ != nullptr || dcomp_target_ != nullptr);
    RenderEngine* engine = render_engine_;
    ReleaseSurfaceResources();
    hwnd_ = nullptr;
    render_engine_ = nullptr;
    bound_generation_id_ = 0;
    is_suspended_ = false;
    if (had_active_resources && engine != nullptr && engine->IsInitialized()) {
        engine->TrimDxgiDevice();
    }
}

void SwapChainSurface::SuspendSurfaceResources() noexcept {
    const bool had_active_resources =
        (d2d_context_ != nullptr || swap_chain_ != nullptr || target_bitmap_ != nullptr ||
         dcomp_visual_ != nullptr || dcomp_target_ != nullptr);
    ReleaseSurfaceResources();
    bound_generation_id_ = 0;
    first_present_after_resize_ = true;
    full_surface_dirty_ = true;
    dirty_rects_px_.clear();
    if (render_engine_ != nullptr && hwnd_ != nullptr) {
        is_suspended_ = true;
        if (had_active_resources) {
            render_engine_->TrimDxgiDevice();
        }
    } else {
        is_suspended_ = false;
    }
}

void SwapChainSurface::ReleaseSurfaceResources() noexcept {
    if (d2d_context_) {
        if (is_drawing_) {
            if (clip_pushed_in_draw_) {
                d2d_context_->PopAxisAlignedClip();
                clip_pushed_in_draw_ = false;
            }
            (void)d2d_context_->EndDraw();
            is_drawing_ = false;
        }
        d2d_context_->SetTarget(nullptr);
    }

    target_bitmap_.Reset();

    if (dcomp_visual_) {
        dcomp_visual_->SetContent(nullptr);
    }
    if (dcomp_target_) {
        dcomp_target_->SetRoot(nullptr);
    }
    if (using_dcomp_ && render_engine_ != nullptr) {
        if (IDCompositionDevice* dcomp = render_engine_->GetDCompDevice()) {
            (void)dcomp->Commit();
        }
    }

    dcomp_visual_.Reset();
    dcomp_target_.Reset();
    swap_chain_.Reset();
    d2d_context_.Reset();
    using_dcomp_ = false;

    if (render_engine_ != nullptr && render_engine_->IsInitialized()) {
        auto lock = render_engine_->AcquireDeviceLock();
        if (ID2D1DeviceContext* shared_d2d = lock.GetSharedD2DContext()) {
            (void)shared_d2d->Flush();
        }
        if (ID3D11DeviceContext* d3d_ctx = lock.GetD3DImmediateContext()) {
            d3d_ctx->ClearState();
            d3d_ctx->Flush();
        }
    }
}

bool SwapChainSurface::RecreateSurfaceResources() {
    if (render_engine_ == nullptr || !render_engine_->IsInitialized() || hwnd_ == nullptr || !::IsWindow(hwnd_)) {
        return false;
    }

    ReleaseSurfaceResources();

    const uint64_t attempt_gen = render_engine_->GetDeviceGenerationId();
    auto ctx_res = render_engine_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE);
    if (!ctx_res) {
        if (ctx_res.Error().code == ErrorCode::DeviceLost) {
            const HRESULT lost_hr = ctx_res.Error().native_code != 0
                ? static_cast<HRESULT>(ctx_res.Error().native_code)
                : DXGI_ERROR_DEVICE_REMOVED;
            (void)render_engine_->HandleDeviceLost(lost_hr, attempt_gen);
        }
        return false;
    }
    d2d_context_ = std::move(ctx_res.Value());
    d2d_context_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    d2d_context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    // Do NOT force WS_EX_NOREDIRECTIONBITMAP onto hwnd_: Windows 11 DWM requires the default
    // redirection surface on popup/flyout/taskbar windows in order to attach the WCA_ACCENT_POLICY
    // Acrylic/Blur backdrop behind the DirectComposition visual tree.
    IDXGIFactory2* dxgi_factory = render_engine_->GetDxgiFactory();
    ID3D11Device* d3d_device = render_engine_->GetD3DDevice();
    if (dxgi_factory == nullptr || d3d_device == nullptr) {
        ReleaseSurfaceResources();
        (void)render_engine_->HandleDeviceLost(DXGI_ERROR_DEVICE_REMOVED, attempt_gen);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 sc_desc{};
    sc_desc.Width = static_cast<UINT>((std::max)(1, width_px_));
    sc_desc.Height = static_cast<UINT>((std::max)(1, height_px_));
    sc_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc_desc.Stereo = FALSE;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.SampleDesc.Quality = 0;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = 2;
    sc_desc.Scaling = DXGI_SCALING_STRETCH;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc_desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    sc_desc.Flags = 0;

    bool dcomp_bound = false;
    HRESULT device_lost_hr = S_OK;
    if (IDCompositionDevice* dcomp_dev = render_engine_->GetDCompDevice()) {
        HRESULT hr = dxgi_factory->CreateSwapChainForComposition(
            d3d_device,
            &sc_desc,
            nullptr,
            &swap_chain_);
        if (FAILED(hr) || !swap_chain_) {
            if (RenderEngine::IsDeviceLostHResult(hr)) {
                device_lost_hr = hr;
            }
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = dxgi_factory->CreateSwapChainForComposition(
                d3d_device,
                &sc_desc,
                nullptr,
                &swap_chain_);
        }
        if (SUCCEEDED(hr) && swap_chain_) {
            hr = dcomp_dev->CreateTargetForHwnd(hwnd_, TRUE, &dcomp_target_);
            if (SUCCEEDED(hr) && dcomp_target_) {
                hr = dcomp_dev->CreateVisual(&dcomp_visual_);
                if (SUCCEEDED(hr) && dcomp_visual_) {
                    hr = dcomp_visual_->SetContent(swap_chain_.Get());
                    if (SUCCEEDED(hr)) {
                        hr = dcomp_target_->SetRoot(dcomp_visual_.Get());
                    }
                    if (SUCCEEDED(hr)) {
                        hr = dcomp_dev->Commit();
                    }
                    if (SUCCEEDED(hr)) {
                        dcomp_bound = true;
                        using_dcomp_ = true;
                    }
                }
            }
        }
        if (!dcomp_bound) {
            if (FAILED(hr) && RenderEngine::IsDeviceLostHResult(hr)) {
                device_lost_hr = hr;
            }
            dcomp_visual_.Reset();
            dcomp_target_.Reset();
            swap_chain_.Reset();
        }
    }

    // Fallback to CreateSwapChainForHwnd if DirectComposition binding was not possible
    // (e.g. window created without WS_EX_NOREDIRECTIONBITMAP in test harnesses).
    if (!dcomp_bound) {
        sc_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sc_desc.Scaling = DXGI_SCALING_NONE;
        HRESULT hr = dxgi_factory->CreateSwapChainForHwnd(
            d3d_device,
            hwnd_,
            &sc_desc,
            nullptr,
            nullptr,
            &swap_chain_);
        if (FAILED(hr) || !swap_chain_) {
            if (RenderEngine::IsDeviceLostHResult(hr)) {
                device_lost_hr = hr;
            }
            sc_desc.Scaling = DXGI_SCALING_STRETCH;
            hr = dxgi_factory->CreateSwapChainForHwnd(
                d3d_device,
                hwnd_,
                &sc_desc,
                nullptr,
                nullptr,
                &swap_chain_);
        }
        if (FAILED(hr) || !swap_chain_) {
            if (FAILED(hr) && RenderEngine::IsDeviceLostHResult(hr)) {
                device_lost_hr = hr;
            }
            ReleaseSurfaceResources();
            if (FAILED(device_lost_hr)) {
                (void)render_engine_->HandleDeviceLost(device_lost_hr, attempt_gen);
            }
            return false;
        }
        (void)dxgi_factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);
        using_dcomp_ = false;
    }

    if (!CreateBackBufferTargetBitmap()) {
        const HRESULT removed_reason = d3d_device->GetDeviceRemovedReason();
        ReleaseSurfaceResources();
        if (FAILED(removed_reason)) {
            (void)render_engine_->HandleDeviceLost(removed_reason, attempt_gen);
        }
        return false;
    }

    bound_generation_id_ = render_engine_->GetDeviceGenerationId();
    is_suspended_ = false;
    first_present_after_resize_ = true;
    full_surface_dirty_ = true;
    dirty_rects_px_.clear();
    return true;
}

bool SwapChainSurface::CreateBackBufferTargetBitmap() {
    if (!swap_chain_ || !d2d_context_) {
        return false;
    }

    d2d_context_->SetTarget(nullptr);
    target_bitmap_.Reset();

    ComPtr<IDXGISurface> dxgi_backbuffer;
    HRESULT hr = swap_chain_->GetBuffer(0, IID_PPV_ARGS(&dxgi_backbuffer));
    if (FAILED(hr) || !dxgi_backbuffer) {
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 bitmap_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(
            DXGI_FORMAT_B8G8R8A8_UNORM,
            using_dcomp_ ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        static_cast<float>(dpi_),
        static_cast<float>(dpi_));

    hr = d2d_context_->CreateBitmapFromDxgiSurface(
        dxgi_backbuffer.Get(),
        &bitmap_props,
        &target_bitmap_);
    if (FAILED(hr) || !target_bitmap_) {
        return false;
    }

    d2d_context_->SetTarget(target_bitmap_.Get());
    d2d_context_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    return true;
}

bool SwapChainSurface::Resize(int32_t width_px, int32_t height_px, uint32_t dpi) {
    const int32_t clamped_w =
        std::clamp(width_px, 1, static_cast<int32_t>(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION));
    const int32_t clamped_h =
        std::clamp(height_px, 1, static_cast<int32_t>(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION));
    const uint32_t target_dpi = (dpi > 0) ? dpi : dpi_;

    if (!is_suspended_ && d2d_context_ != nullptr && target_bitmap_ != nullptr && swap_chain_ != nullptr &&
        clamped_w == width_px_ && clamped_h == height_px_ && target_dpi == dpi_) {
        return true;
    }

    width_px_ = clamped_w;
    height_px_ = clamped_h;
    dpi_ = target_dpi;

    if (is_suspended_ || !swap_chain_ || !d2d_context_ || !target_bitmap_) {
        return RecreateSurfaceResources();
    }

    // Must detach D2D target bitmap before resizing DXGI swap chain buffers.
    d2d_context_->SetTarget(nullptr);
    target_bitmap_.Reset();

    const HRESULT hr = swap_chain_->ResizeBuffers(
        0,
        static_cast<UINT>(width_px_),
        static_cast<UINT>(height_px_),
        DXGI_FORMAT_UNKNOWN,
        0);

    if (FAILED(hr)) {
        if (RenderEngine::IsDeviceLostHResult(hr) && render_engine_ != nullptr) {
            (void)render_engine_->HandleDeviceLost(hr, bound_generation_id_);
        }
        return RecreateSurfaceResources();
    }

    if (!CreateBackBufferTargetBitmap()) {
        return RecreateSurfaceResources();
    }

    if (using_dcomp_ && render_engine_ != nullptr) {
        if (IDCompositionDevice* dcomp = render_engine_->GetDCompDevice()) {
            (void)dcomp->Commit();
        }
    }

    first_present_after_resize_ = true;
    full_surface_dirty_ = true;
    dirty_rects_px_.clear();
    return true;
}

void SwapChainSurface::SetDpi(uint32_t dpi) noexcept {
    if (dpi == 0 || dpi == dpi_) {
        return;
    }
    dpi_ = dpi;
    if (d2d_context_) {
        d2d_context_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    }
    Invalidate();
}

void SwapChainSurface::Invalidate() noexcept {
    full_surface_dirty_ = true;
    dirty_rects_px_.clear();
}

void SwapChainSurface::InvalidateRect(const RectF& dip_rect) noexcept {
    if (full_surface_dirty_ || dip_rect.IsEmpty()) {
        return;
    }

    const float scale = GetScaleFactor();
    const RectI px_rect{
        static_cast<int32_t>(std::floor(dip_rect.left * scale)),
        static_cast<int32_t>(std::floor(dip_rect.top * scale)),
        static_cast<int32_t>(std::ceil(dip_rect.right * scale)),
        static_cast<int32_t>(std::ceil(dip_rect.bottom * scale)),
    };
    InvalidateRectPx(px_rect);
}

void SwapChainSurface::InvalidateRectPx(const RectI& px_rect) noexcept {
    if (full_surface_dirty_) {
        return;
    }

    const RectI clamped = ClampToSurfacePx(px_rect);
    if (clamped.IsEmpty()) {
        return;
    }

    // Coalesce any valid dirty region to a full-surface redraw so BeginDraw() always issues
    // an unclipped full-target ClearRenderTargetView. On tile-based UMA GPUs (e.g. Qualcomm
    // Adreno on Surface Pro 11), partial-target preserve passes force GMEM unresolve and pin
    // ~65 MB of 8 MB / 16 MB VidMm ring/binning slabs on the shared D3D11 device.
    Invalidate();
}

RectI SwapChainSurface::ClampToSurfacePx(const RectI& rect) const noexcept {
    const int32_t l = (std::max)(0, rect.left);
    const int32_t t = (std::max)(0, rect.top);
    const int32_t r = (std::min)(width_px_, rect.right);
    const int32_t b = (std::min)(height_px_, rect.bottom);
    if (r <= l || b <= t) {
        return {};
    }
    return RectI{l, t, r, b};
}

RectI SwapChainSurface::GetDirtyBoundsPx() const noexcept {
    if (full_surface_dirty_ || first_present_after_resize_) {
        return RectI{0, 0, width_px_, height_px_};
    }
    if (dirty_rects_px_.empty()) {
        return {};
    }

    RectI bounds{
        dirty_rects_px_.front().left,
        dirty_rects_px_.front().top,
        dirty_rects_px_.front().right,
        dirty_rects_px_.front().bottom,
    };
    for (size_t i = 1; i < dirty_rects_px_.size(); ++i) {
        const RECT& rc = dirty_rects_px_[i];
        bounds.left = (std::min)(bounds.left, static_cast<int32_t>(rc.left));
        bounds.top = (std::min)(bounds.top, static_cast<int32_t>(rc.top));
        bounds.right = (std::max)(bounds.right, static_cast<int32_t>(rc.right));
        bounds.bottom = (std::max)(bounds.bottom, static_cast<int32_t>(rc.bottom));
    }
    return ClampToSurfacePx(bounds);
}

RectF SwapChainSurface::GetDirtyBoundsDip() const noexcept {
    const RectI px = GetDirtyBoundsPx();
    if (px.IsEmpty()) {
        return {};
    }
    return RectF{
        PhysicalToDip(px.left, dpi_),
        PhysicalToDip(px.top, dpi_),
        PhysicalToDip(px.right, dpi_),
        PhysicalToDip(px.bottom, dpi_),
    };
}

bool SwapChainSurface::BeginDraw(std::optional<ColorRgba> clear_color) {
    if (render_engine_ == nullptr || !render_engine_->IsInitialized() || hwnd_ == nullptr) {
        return false;
    }

    if (is_suspended_ || !d2d_context_ || !target_bitmap_ || !swap_chain_ ||
        bound_generation_id_ != render_engine_->GetDeviceGenerationId()) {
        if (!RecreateSurfaceResources()) {
            return false;
        }
    }

    if (!HasDirtyRegion()) {
        full_surface_dirty_ = true;
    }

    d2d_context_->BeginDraw();
    d2d_context_->SetTransform(D2D1::Matrix3x2F::Identity());
    is_drawing_ = true;
    clip_pushed_in_draw_ = false;

    if (clear_color.has_value()) {
        d2d_context_->Clear(ToD2DColorF(*clear_color));
    } else if (using_dcomp_) {
        d2d_context_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    }

    return true;
}

bool SwapChainSurface::EndDrawAndPresent(bool wait_for_vblank) {
    if (!is_drawing_ || !d2d_context_ || !swap_chain_) {
        return false;
    }

    if (clip_pushed_in_draw_) {
        d2d_context_->PopAxisAlignedClip();
        clip_pushed_in_draw_ = false;
    }

    HRESULT hr = S_OK;
    bool end_draw_failed = false;
    {
        std::optional<RenderEngine::ScopedDeviceLock> device_lock;
        if (render_engine_ != nullptr) {
            device_lock.emplace(render_engine_->AcquireDeviceLock());
        }

        hr = d2d_context_->EndDraw();
        is_drawing_ = false;
        if (FAILED(hr)) {
            end_draw_failed = true;
        } else {
            const UINT sync_interval = wait_for_vblank ? 1u : 0u;
            hr = swap_chain_->Present(sync_interval, 0);
        }
    }

    if (end_draw_failed || FAILED(hr)) {
        if (RenderEngine::IsDeviceLostHResult(hr) && render_engine_ != nullptr) {
            (void)render_engine_->HandleDeviceLost(hr, bound_generation_id_);
        }
        Invalidate();
        return false;
    }

    first_present_after_resize_ = false;
    full_surface_dirty_ = false;
    dirty_rects_px_.clear();
    return true;
}

} // namespace liteshell::core
