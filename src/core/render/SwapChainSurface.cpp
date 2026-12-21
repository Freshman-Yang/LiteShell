#include "os/pch.h"
#include "core/render/SwapChainSurface.h"
#include "common/Logger.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace liteshell::core {

using Microsoft::WRL::ComPtr;

namespace {

std::mutex g_surface_registry_mutex;
std::unordered_map<HWND, SwapChainSurface*> g_surface_registry;
SwapChainSurface::PreMinimizeCaptureCallback g_pre_minimize_capture_cb = nullptr;
void* g_pre_minimize_capture_user = nullptr;

[[nodiscard]] D2D1_COLOR_F ToD2DColorF(const ColorRgba& c) noexcept {
    return D2D1::ColorF(c.r, c.g, c.b, c.a);
}

} // namespace

SwapChainSurface* SwapChainSurface::FindByHwnd(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_surface_registry_mutex);
    auto it = g_surface_registry.find(hwnd);
    return (it != g_surface_registry.end()) ? it->second : nullptr;
}

void SwapChainSurface::SetPreMinimizeCaptureCallback(
    PreMinimizeCaptureCallback callback,
    void* user_data) noexcept {
    std::lock_guard<std::mutex> lock(g_surface_registry_mutex);
    g_pre_minimize_capture_cb = callback;
    g_pre_minimize_capture_user = user_data;
}

void SwapChainSurface::NotifyWindowBeforeMinimize(HWND hwnd) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    PreMinimizeCaptureCallback cb = nullptr;
    void* user = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_surface_registry_mutex);
        cb = g_pre_minimize_capture_cb;
        user = g_pre_minimize_capture_user;
    }
    if (cb != nullptr) {
        cb(hwnd, user);
    }
}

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
    {
        std::lock_guard<std::mutex> lock(g_surface_registry_mutex);
        g_surface_registry[hwnd_] = this;
    }
    return true;
}

void SwapChainSurface::Shutdown() noexcept {
    if (hwnd_ != nullptr) {
        std::lock_guard<std::mutex> lock(g_surface_registry_mutex);
        auto it = g_surface_registry.find(hwnd_);
        if (it != g_surface_registry.end() && it->second == this) {
            g_surface_registry.erase(it);
        }
    }
    pending_capture_ = nullptr;
    pending_raw_capture_ = nullptr;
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

void SwapChainSurface::SuspendSurfaceResources(bool trim_dxgi) noexcept {
    const bool had_active_resources =
        (d2d_context_ != nullptr || swap_chain_ != nullptr || target_bitmap_ != nullptr ||
         dcomp_visual_ != nullptr || dcomp_target_ != nullptr);
    ReleaseSurfaceResources();
    bound_generation_id_ = 0;
    first_present_after_resize_ = true;
    full_surface_dirty_ = true;
    pending_dirty_bounds_px_ = {};
    ResetDirtyRectHistory();
    if (render_engine_ != nullptr && hwnd_ != nullptr) {
        is_suspended_ = true;
        if (had_active_resources && trim_dxgi) {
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
    swap_chain_opaque_alpha_mode_ = false;
    swap_chain_flip_sequential_ = false;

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

    const DXGI_SWAP_EFFECT preferred_swap_effect =
        dirty_rect_mode_enabled_
            ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
            : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const DXGI_SWAP_EFFECT fallback_swap_effect =
        dirty_rect_mode_enabled_
            ? DXGI_SWAP_EFFECT_FLIP_DISCARD
            : DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;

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
    sc_desc.SwapEffect = preferred_swap_effect;
    sc_desc.AlphaMode = opaque_alpha_mode_ ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED;
    sc_desc.Flags = 0;

    bool dcomp_bound = false;
    bool actual_opaque_alpha = opaque_alpha_mode_;
    HRESULT device_lost_hr = S_OK;
    if (IDCompositionDevice* dcomp_dev = render_engine_->GetDCompDevice()) {
        auto try_create_dcomp_swap_chain = [&](DXGI_ALPHA_MODE alpha_mode) -> HRESULT {
            sc_desc.AlphaMode = alpha_mode;
            sc_desc.SwapEffect = preferred_swap_effect;
            HRESULT local_hr = dxgi_factory->CreateSwapChainForComposition(
                d3d_device,
                &sc_desc,
                nullptr,
                &swap_chain_);
            if (FAILED(local_hr) || !swap_chain_) {
                if (RenderEngine::IsDeviceLostHResult(local_hr)) {
                    device_lost_hr = local_hr;
                    return local_hr;
                }
                sc_desc.SwapEffect = fallback_swap_effect;
                local_hr = dxgi_factory->CreateSwapChainForComposition(
                    d3d_device,
                    &sc_desc,
                    nullptr,
                    &swap_chain_);
                if (FAILED(local_hr) && RenderEngine::IsDeviceLostHResult(local_hr)) {
                    device_lost_hr = local_hr;
                }
            }
            return local_hr;
        };

        HRESULT hr = try_create_dcomp_swap_chain(
            opaque_alpha_mode_ ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_PREMULTIPLIED);
        if ((FAILED(hr) || !swap_chain_) && opaque_alpha_mode_ && !FAILED(device_lost_hr)) {
            swap_chain_.Reset();
            hr = try_create_dcomp_swap_chain(DXGI_ALPHA_MODE_PREMULTIPLIED);
        }
        if (SUCCEEDED(hr) && swap_chain_) {
            actual_opaque_alpha = (sc_desc.AlphaMode == DXGI_ALPHA_MODE_IGNORE);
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
        sc_desc.SwapEffect = preferred_swap_effect;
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
        actual_opaque_alpha = true;
    }

    applied_opaque_alpha_request_ = opaque_alpha_mode_;
    swap_chain_opaque_alpha_mode_ = dcomp_bound ? actual_opaque_alpha : true;
    applied_dirty_rect_mode_ = dirty_rect_mode_enabled_;
    swap_chain_flip_sequential_ = (sc_desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);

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
    pending_dirty_bounds_px_ = {};
    ResetDirtyRectHistory();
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
            (using_dcomp_ && !swap_chain_opaque_alpha_mode_)
                ? D2D1_ALPHA_MODE_PREMULTIPLIED
                : D2D1_ALPHA_MODE_IGNORE),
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
        applied_opaque_alpha_request_ == opaque_alpha_mode_ &&
        applied_dirty_rect_mode_ == dirty_rect_mode_enabled_ &&
        clamped_w == width_px_ && clamped_h == height_px_ && target_dpi == dpi_) {
        return true;
    }

    width_px_ = clamped_w;
    height_px_ = clamped_h;
    dpi_ = target_dpi;

    if (is_suspended_ || !swap_chain_ || !d2d_context_ || !target_bitmap_ ||
        applied_opaque_alpha_request_ != opaque_alpha_mode_ ||
        applied_dirty_rect_mode_ != dirty_rect_mode_enabled_) {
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
    pending_dirty_bounds_px_ = {};
    ResetDirtyRectHistory();
    return true;
}

void SwapChainSurface::SetOpaqueAlphaMode(bool opaque) noexcept {
    if (opaque_alpha_mode_ == opaque) {
        return;
    }
    opaque_alpha_mode_ = opaque;
    Invalidate();
    ResetDirtyRectHistory();
}

void SwapChainSurface::SetDirtyRectEnabled(bool enabled) noexcept {
    if (dirty_rect_mode_enabled_ == enabled) {
        return;
    }
    dirty_rect_mode_enabled_ = enabled;
    Invalidate();
    ResetDirtyRectHistory();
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
    ResetDirtyRectHistory();
}

void SwapChainSurface::ResetDirtyRectHistory() noexcept {
    full_init_frames_remaining_ = 2;
    prev_frame_dirty_bounds_px_ = {};
    frame_is_full_redraw_ = true;
    frame_caller_dirty_bounds_px_ = {};
    frame_redraw_bounds_px_ = {};
}

void SwapChainSurface::Invalidate() noexcept {
    full_surface_dirty_ = true;
    pending_dirty_bounds_px_ = {};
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

    if (!IsDirtyRectActive()) {
        Invalidate();
        return;
    }

    if (clamped.left == 0 && clamped.top == 0 &&
        clamped.right == width_px_ && clamped.bottom == height_px_) {
        Invalidate();
        return;
    }

    pending_dirty_bounds_px_ = UnionRectPx(pending_dirty_bounds_px_, clamped);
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

RectI SwapChainSurface::UnionRectPx(const RectI& a, const RectI& b) noexcept {
    if (a.IsEmpty()) {
        return b;
    }
    if (b.IsEmpty()) {
        return a;
    }
    return RectI{
        (std::min)(a.left, b.left),
        (std::min)(a.top, b.top),
        (std::max)(a.right, b.right),
        (std::max)(a.bottom, b.bottom),
    };
}

RectI SwapChainSurface::GetDirtyBoundsPx() const noexcept {
    if (is_drawing_) {
        return frame_is_full_redraw_
                   ? RectI{0, 0, width_px_, height_px_}
                   : frame_redraw_bounds_px_;
    }
    if (!HasDirtyRegion()) {
        return {};
    }
    if (IsFullSurfaceDirty()) {
        return RectI{0, 0, width_px_, height_px_};
    }

    RectI bounds = pending_dirty_bounds_px_;
    if (IsDirtyRectActive() && !prev_frame_dirty_bounds_px_.IsEmpty()) {
        bounds = UnionRectPx(bounds, prev_frame_dirty_bounds_px_);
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
        applied_opaque_alpha_request_ != opaque_alpha_mode_ ||
        applied_dirty_rect_mode_ != dirty_rect_mode_enabled_ ||
        bound_generation_id_ != render_engine_->GetDeviceGenerationId()) {
        if (!RecreateSurfaceResources()) {
            return false;
        }
    }

    if (!HasDirtyRegion()) {
        full_surface_dirty_ = true;
    }

    frame_caller_dirty_bounds_px_ =
        full_surface_dirty_
            ? RectI{0, 0, width_px_, height_px_}
            : ClampToSurfacePx(pending_dirty_bounds_px_);

    // Allow partial redraw up to 85% surface area so large-window scrollable viewports
    // (e.g. FileExplorer ~64-75%, Settings ~70-80%) still skip surrounding static chrome
    // (tab/address/command bars, sidebars, status bar) during 120Hz smooth scrolling.
    constexpr int64_t kPartialRedrawMaxAreaPct = 85;
    bool use_partial =
        IsDirtyRectActive() &&
        !first_present_after_resize_ &&
        full_init_frames_remaining_ == 0 &&
        !full_surface_dirty_ &&
        pending_capture_ == nullptr &&
        pending_raw_capture_ == nullptr;

    RectI redraw_px{};
    if (use_partial) {
        // Double-buffered FLIP_SEQUENTIAL backbuffer holds frame N-2, so redraw the
        // historical union dirty[N-1] | dirty[N] and fall back to full redraw if > kPartialRedrawMaxAreaPct.
        redraw_px = ClampToSurfacePx(
            UnionRectPx(frame_caller_dirty_bounds_px_, prev_frame_dirty_bounds_px_));
        const int64_t surface_area =
            static_cast<int64_t>(width_px_) * static_cast<int64_t>(height_px_);
        const int64_t redraw_area =
            static_cast<int64_t>(redraw_px.Width()) * static_cast<int64_t>(redraw_px.Height());
        if (redraw_px.IsEmpty() || surface_area <= 0 ||
            (redraw_area * 100) > (surface_area * kPartialRedrawMaxAreaPct)) {
            use_partial = false;
        }
    }

    frame_is_full_redraw_ = !use_partial;
    frame_redraw_bounds_px_ = use_partial ? redraw_px : RectI{0, 0, width_px_, height_px_};

    d2d_context_->BeginDraw();
    d2d_context_->SetTransform(D2D1::Matrix3x2F::Identity());
    is_drawing_ = true;
    clip_pushed_in_draw_ = false;
    frame_begin_qpc_ =
        Logger::Instance().IsEnabled(LogLevel::Warn) ? Logger::NowQpcTicks() : 0;

    if (!frame_is_full_redraw_) {
        const RectF dirty_dip{
            PhysicalToDip(frame_redraw_bounds_px_.left, dpi_),
            PhysicalToDip(frame_redraw_bounds_px_.top, dpi_),
            PhysicalToDip(frame_redraw_bounds_px_.right, dpi_),
            PhysicalToDip(frame_redraw_bounds_px_.bottom, dpi_),
        };
        core::PushPixelSnappedClip(d2d_context_.Get(), dirty_dip, GetScaleFactor());
        clip_pushed_in_draw_ = true;
    }

    if (clear_color.has_value()) {
        d2d_context_->Clear(ToD2DColorF(*clear_color));
    } else {
        d2d_context_->Clear(
            (using_dcomp_ && !swap_chain_opaque_alpha_mode_)
                ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f)
                : D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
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
    bool fell_back_to_full_present = false;
    const int64_t present_start_qpc = (frame_begin_qpc_ != 0) ? Logger::NowQpcTicks() : 0;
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
            if (pending_capture_ != nullptr && device_lock.has_value()) {
                CaptureBackBufferBeforePresentLocked(
                    *pending_capture_,
                    device_lock->GetSharedD2DContext(),
                    device_lock->GetD3DImmediateContext());
                pending_capture_ = nullptr;
            }
            if (pending_raw_capture_ != nullptr && device_lock.has_value()) {
                CaptureRawBackBufferBeforePresentLocked(
                    *pending_raw_capture_,
                    device_lock->GetD3DImmediateContext());
                pending_raw_capture_ = nullptr;
            }
            const UINT sync_interval = wait_for_vblank ? 1u : 0u;
            if (IsDirtyRectActive() && !frame_is_full_redraw_ && !frame_redraw_bounds_px_.IsEmpty()) {
                RECT dirty_rc{
                    frame_redraw_bounds_px_.left,
                    frame_redraw_bounds_px_.top,
                    frame_redraw_bounds_px_.right,
                    frame_redraw_bounds_px_.bottom,
                };
                DXGI_PRESENT_PARAMETERS present_params{};
                present_params.DirtyRectsCount = 1;
                present_params.pDirtyRects = &dirty_rc;
                present_params.pScrollRect = nullptr;
                present_params.pScrollOffset = nullptr;
                hr = swap_chain_->Present1(sync_interval, 0, &present_params);
                if (hr == DXGI_ERROR_INVALID_CALL) {
                    hr = swap_chain_->Present(sync_interval, 0);
                    fell_back_to_full_present = true;
                }
            } else {
                hr = swap_chain_->Present(sync_interval, 0);
            }
        }
    }

    const bool was_first_after_resize = first_present_after_resize_;
    const int64_t begin_qpc = frame_begin_qpc_;
    frame_begin_qpc_ = 0;

    if (end_draw_failed || FAILED(hr)) {
        if (RenderEngine::IsDeviceLostHResult(hr) && render_engine_ != nullptr) {
            (void)render_engine_->HandleDeviceLost(hr, bound_generation_id_);
        }
        ResetDirtyRectHistory();
        Invalidate();
        return false;
    }

    if (begin_qpc != 0 && !Logger::IsSlowOpSuppressed()) {
        static LogRateLimiter slow_frame_limiter(3, 15000);
        constexpr double kSlowFrameThresholdMs = 100.0;
        const int64_t end_qpc = Logger::NowQpcTicks();
        const double total_ms = Logger::QpcElapsedMs(begin_qpc, end_qpc);
        if (total_ms >= kSlowFrameThresholdMs) {
            const double present_ms =
                (present_start_qpc != 0) ? Logger::QpcElapsedMs(present_start_qpc, end_qpc) : 0.0;
            uint32_t suppressed = 0;
            if (slow_frame_limiter.Allow(suppressed)) {
                LS_LOG_WARN(
                    "Perf",
                    "Slow frame render: hwnd=0x{:X} size={}x{} total={:.1f}ms present={:.1f}ms resize={} (suppressed={})",
                    reinterpret_cast<uintptr_t>(hwnd_),
                    width_px_,
                    height_px_,
                    total_ms,
                    present_ms,
                    was_first_after_resize ? 1 : 0,
                    suppressed);
            }
        }
    }

    if (fell_back_to_full_present) {
        ResetDirtyRectHistory();
    } else {
        if (full_init_frames_remaining_ > 0) {
            --full_init_frames_remaining_;
        }
        prev_frame_dirty_bounds_px_ =
            IsDirtyRectActive() ? frame_caller_dirty_bounds_px_ : RectI{};
    }

    first_present_after_resize_ = false;
    full_surface_dirty_ = false;
    pending_dirty_bounds_px_ = {};
    return true;
}

void SwapChainSurface::WaitForPendingGpuWork(uint32_t timeout_ms) noexcept {
    if (!IsValid() || is_suspended_ || is_drawing_ || !swap_chain_ ||
        render_engine_ == nullptr || !render_engine_->IsInitialized()) {
        return;
    }

    ComPtr<ID3D11Query> event_query;
    {
        auto device_lock = render_engine_->AcquireDeviceLock();
        ID3D11DeviceContext* d3d_ctx = device_lock.GetD3DImmediateContext();
        if (d3d_ctx == nullptr) {
            return;
        }
        ComPtr<ID3D11Device> d3d_dev;
        d3d_ctx->GetDevice(&d3d_dev);
        if (!d3d_dev) {
            return;
        }
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        if (FAILED(d3d_dev->CreateQuery(&qd, &event_query)) || !event_query) {
            return;
        }
        d3d_ctx->End(event_query.Get());
        d3d_ctx->Flush();
    }

    const int64_t start_qpc = Logger::NowQpcTicks();
    const double max_ms = static_cast<double>(timeout_ms);
    for (;;) {
        HRESULT hr = S_OK;
        BOOL completed = FALSE;
        {
            auto device_lock = render_engine_->AcquireDeviceLock();
            ID3D11DeviceContext* d3d_ctx = device_lock.GetD3DImmediateContext();
            if (d3d_ctx == nullptr) {
                return;
            }
            hr = d3d_ctx->GetData(
                event_query.Get(), &completed, sizeof(completed), D3D11_ASYNC_GETDATA_DONOTFLUSH);
        }
        if (hr != S_FALSE) {
            return;
        }
        const double elapsed_ms = Logger::QpcElapsedMs(start_qpc, Logger::NowQpcTicks());
        if (elapsed_ms >= max_ms) {
            return;
        }
        ::Sleep(elapsed_ms < 2.0 ? 0u : 1u);
    }
}

bool SwapChainSurface::CaptureDownsampledPbgra(
    int32_t max_width,
    int32_t max_height,
    std::optional<ColorRgba> composite_backdrop,
    std::vector<uint8_t>& out_pbgra,
    uint32_t& out_width,
    uint32_t& out_height) {
    if (!IsValid() || is_suspended_ || is_drawing_ || pending_capture_ != nullptr ||
        max_width <= 0 || max_height <= 0 || width_px_ <= 16 || height_px_ <= 16 ||
        !::IsWindow(hwnd_) || !::IsWindowVisible(hwnd_) || ::IsIconic(hwnd_)) {
        return false;
    }

    PendingSnapshotCapture req{};
    req.max_width = max_width;
    req.max_height = max_height;
    req.composite_backdrop = composite_backdrop;
    req.out_pbgra = &out_pbgra;
    req.out_width = &out_width;
    req.out_height = &out_height;

    pending_capture_ = &req;
    struct ScopedCaptureReset {
        PendingSnapshotCapture*& slot;
        ~ScopedCaptureReset() noexcept { slot = nullptr; }
    } reset_guard{pending_capture_};

    Invalidate();
    ::InvalidateRect(hwnd_, nullptr, FALSE);
    ::UpdateWindow(hwnd_);

    return req.succeeded;
}

void SwapChainSurface::CaptureRawBackBufferBeforePresentLocked(
    PendingRawBgraCapture& req,
    ID3D11DeviceContext* d3d_ctx) noexcept {
    if (!swap_chain_ || d3d_ctx == nullptr ||
        req.out_bgra == nullptr || req.out_width == nullptr || req.out_height == nullptr) {
        return;
    }

    ComPtr<ID3D11Texture2D> backbuf;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&backbuf))) || !backbuf) {
        return;
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    backbuf->GetDesc(&src_desc);
    if (src_desc.Width == 0u || src_desc.Height == 0u ||
        src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return;
    }

    ComPtr<ID3D11Device> d3d_dev;
    backbuf->GetDevice(&d3d_dev);
    if (!d3d_dev) {
        return;
    }

    D3D11_TEXTURE2D_DESC staging_desc{};
    staging_desc.Width = src_desc.Width;
    staging_desc.Height = src_desc.Height;
    staging_desc.MipLevels = 1;
    staging_desc.ArraySize = 1;
    staging_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    staging_desc.SampleDesc.Count = 1;
    staging_desc.SampleDesc.Quality = 0;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(d3d_dev->CreateTexture2D(&staging_desc, nullptr, &staging)) || !staging) {
        return;
    }

    d3d_ctx->CopyResource(staging.Get(), backbuf.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3d_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) ||
        mapped.pData == nullptr) {
        return;
    }

    const size_t row_bytes = static_cast<size_t>(src_desc.Width) * 4u;
    try {
        req.out_bgra->resize(row_bytes * static_cast<size_t>(src_desc.Height));
        const auto* src_bytes = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* dst_bytes = req.out_bgra->data();
        for (uint32_t y = 0; y < src_desc.Height; ++y) {
            std::memcpy(
                dst_bytes + static_cast<size_t>(y) * row_bytes,
                src_bytes + static_cast<size_t>(y) * mapped.RowPitch,
                row_bytes);
        }
        *req.out_width = src_desc.Width;
        *req.out_height = src_desc.Height;
        req.succeeded = true;
    } catch (...) {
        req.out_bgra->clear();
        req.succeeded = false;
    }

    d3d_ctx->Unmap(staging.Get(), 0);
}

void SwapChainSurface::CaptureBackBufferBeforePresentLocked(
    PendingSnapshotCapture& req,
    ID2D1DeviceContext* shared_dc,
    ID3D11DeviceContext* d3d_ctx) noexcept {
    if (!swap_chain_ || shared_dc == nullptr || d3d_ctx == nullptr ||
        req.out_pbgra == nullptr || req.out_width == nullptr || req.out_height == nullptr) {
        return;
    }

    ComPtr<ID3D11Texture2D> backbuf;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&backbuf))) || !backbuf) {
        return;
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    backbuf->GetDesc(&src_desc);
    if (src_desc.Width <= 16u || src_desc.Height <= 16u ||
        src_desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        return;
    }

    ComPtr<ID3D11Device> d3d_dev;
    backbuf->GetDevice(&d3d_dev);
    if (!d3d_dev) {
        return;
    }

    const double scale_x = static_cast<double>(req.max_width) / static_cast<double>(src_desc.Width);
    const double scale_y = static_cast<double>(req.max_height) / static_cast<double>(src_desc.Height);
    const double scale = (std::min)(1.0, (std::min)(scale_x, scale_y));
    const uint32_t dst_w = static_cast<uint32_t>(
        (std::max)(16L, std::lround(static_cast<double>(src_desc.Width) * scale)));
    const uint32_t dst_h = static_cast<uint32_t>(
        (std::max)(16L, std::lround(static_cast<double>(src_desc.Height) * scale)));

    D3D11_TEXTURE2D_DESC copy_desc{};
    copy_desc.Width = src_desc.Width;
    copy_desc.Height = src_desc.Height;
    copy_desc.MipLevels = 1;
    copy_desc.ArraySize = 1;
    copy_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    copy_desc.SampleDesc.Count = 1;
    copy_desc.SampleDesc.Quality = 0;
    copy_desc.Usage = D3D11_USAGE_DEFAULT;
    copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> src_copy;
    if (FAILED(d3d_dev->CreateTexture2D(&copy_desc, nullptr, &src_copy)) || !src_copy) {
        return;
    }
    d3d_ctx->CopyResource(src_copy.Get(), backbuf.Get());

    ComPtr<IDXGISurface> src_dxgi_surface;
    if (FAILED(src_copy.As(&src_dxgi_surface)) || !src_dxgi_surface) {
        return;
    }

    const D2D1_BITMAP_PROPERTIES1 src_bmp_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(
            DXGI_FORMAT_B8G8R8A8_UNORM,
            (using_dcomp_ && !swap_chain_opaque_alpha_mode_)
                ? D2D1_ALPHA_MODE_PREMULTIPLIED
                : D2D1_ALPHA_MODE_IGNORE),
        96.0f,
        96.0f);
    ComPtr<ID2D1Bitmap1> src_bmp;
    if (FAILED(shared_dc->CreateBitmapFromDxgiSurface(
            src_dxgi_surface.Get(), &src_bmp_props, &src_bmp)) ||
        !src_bmp) {
        return;
    }

    D3D11_TEXTURE2D_DESC rt_desc{};
    rt_desc.Width = dst_w;
    rt_desc.Height = dst_h;
    rt_desc.MipLevels = 1;
    rt_desc.ArraySize = 1;
    rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    rt_desc.SampleDesc.Count = 1;
    rt_desc.SampleDesc.Quality = 0;
    rt_desc.Usage = D3D11_USAGE_DEFAULT;
    rt_desc.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> dst_rt;
    if (FAILED(d3d_dev->CreateTexture2D(&rt_desc, nullptr, &dst_rt)) || !dst_rt) {
        return;
    }

    ComPtr<IDXGISurface> dst_dxgi_surface;
    if (FAILED(dst_rt.As(&dst_dxgi_surface)) || !dst_dxgi_surface) {
        return;
    }

    const D2D1_BITMAP_PROPERTIES1 dst_bmp_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);
    ComPtr<ID2D1Bitmap1> dst_bmp;
    if (FAILED(shared_dc->CreateBitmapFromDxgiSurface(
            dst_dxgi_surface.Get(), &dst_bmp_props, &dst_bmp)) ||
        !dst_bmp) {
        return;
    }

    ComPtr<ID2D1Image> prev_target;
    shared_dc->GetTarget(&prev_target);
    const D2D1_UNIT_MODE prev_unit_mode = shared_dc->GetUnitMode();
    float prev_dpi_x = 96.0f;
    float prev_dpi_y = 96.0f;
    shared_dc->GetDpi(&prev_dpi_x, &prev_dpi_y);
    D2D1_MATRIX_3X2_F prev_transform{};
    shared_dc->GetTransform(&prev_transform);

    shared_dc->SetTarget(dst_bmp.Get());
    shared_dc->SetDpi(96.0f, 96.0f);
    shared_dc->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    shared_dc->SetTransform(D2D1::Matrix3x2F::Identity());
    shared_dc->BeginDraw();
    if (req.composite_backdrop.has_value()) {
        shared_dc->Clear(ToD2DColorF(*req.composite_backdrop));
    } else {
        shared_dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    }
    shared_dc->DrawBitmap(
        src_bmp.Get(),
        D2D1::RectF(0.0f, 0.0f, static_cast<float>(dst_w), static_cast<float>(dst_h)),
        1.0f,
        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    const HRESULT draw_hr = shared_dc->EndDraw();

    shared_dc->SetTarget(prev_target.Get());
    shared_dc->SetDpi(prev_dpi_x, prev_dpi_y);
    shared_dc->SetUnitMode(prev_unit_mode);
    shared_dc->SetTransform(prev_transform);

    if (FAILED(draw_hr)) {
        return;
    }

    D3D11_TEXTURE2D_DESC staging_desc = rt_desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(d3d_dev->CreateTexture2D(&staging_desc, nullptr, &staging)) || !staging) {
        return;
    }
    d3d_ctx->CopyResource(staging.Get(), dst_rt.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3d_ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) ||
        mapped.pData == nullptr) {
        return;
    }

    const size_t row_bytes = static_cast<size_t>(dst_w) * 4u;
    const size_t total_bytes = row_bytes * static_cast<size_t>(dst_h);
    try {
        req.out_pbgra->resize(total_bytes);
    } catch (...) {
        d3d_ctx->Unmap(staging.Get(), 0);
        return;
    }

    const uint8_t* src_row = static_cast<const uint8_t*>(mapped.pData);
    uint8_t* dst_row = req.out_pbgra->data();
    for (uint32_t y = 0; y < dst_h; ++y) {
        std::memcpy(dst_row, src_row, row_bytes);
        src_row += mapped.RowPitch;
        dst_row += row_bytes;
    }
    d3d_ctx->Unmap(staging.Get(), 0);

    if (req.composite_backdrop.has_value()) {
        uint8_t* px = req.out_pbgra->data();
        for (size_t i = 0; i < total_bytes; i += 4u) {
            px[i + 3] = 255;
        }
    }

    *req.out_width = dst_w;
    *req.out_height = dst_h;
    req.succeeded = true;
}

} // namespace liteshell::core
