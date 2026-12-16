#include "WorkspaceThumbnailCompositor.h"

#include "os/window/ShellHooks.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace liteshell::modules::taskbar {

namespace {

// Undocumented dwmapi.dll ordinal 147: DwmpCreateSharedThumbnailVisual
// Available on Windows 10 1803+ and Windows 11 (verified on Win11 26H2 Medium IL).
// Creates a live DWM thumbnail backed by an IDCompositionVisual that composes
// directly inside the caller's DirectComposition visual tree with full Z-order
// and rounded-corner clip support.
using DwmpCreateSharedThumbnailVisualFn = HRESULT(WINAPI*)(
    HWND hwndDestination,
    HWND hwndSource,
    DWORD dwThumbnailFlags,
    DWM_THUMBNAIL_PROPERTIES* pThumbnailProperties,
    VOID* pDCompDevice,
    VOID** ppVisual,
    PHTHUMBNAIL phThumbnailId);

[[nodiscard]] DwmpCreateSharedThumbnailVisualFn GetDwmpCreateSharedThumbnailVisual() noexcept {
    static DwmpCreateSharedThumbnailVisualFn s_fn = []() noexcept -> DwmpCreateSharedThumbnailVisualFn {
        HMODULE hdwm = ::GetModuleHandleW(L"dwmapi.dll");
        if (hdwm == nullptr) {
            hdwm = ::LoadLibraryW(L"dwmapi.dll");
        }
        if (hdwm == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<DwmpCreateSharedThumbnailVisualFn>(
            ::GetProcAddress(hdwm, MAKEINTRESOURCEA(147)));
    }();
    return s_fn;
}

[[nodiscard]] bool IsSupportedDuplFormatForD2D(DXGI_FORMAT fmt) noexcept {
    return fmt == DXGI_FORMAT_B8G8R8A8_UNORM ||
           fmt == DXGI_FORMAT_R8G8B8A8_UNORM;
}

[[nodiscard]] bool RectEqualsPx(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

[[nodiscard]] bool RectEqualsDip(const RectF& a, const RectF& b) noexcept {
    return std::abs(a.left - b.left) < 0.25f &&
           std::abs(a.top - b.top) < 0.25f &&
           std::abs(a.right - b.right) < 0.25f &&
           std::abs(a.bottom - b.bottom) < 0.25f;
}

[[nodiscard]] bool QueryMonitorWorkAndBounds(HMONITOR monitor, RECT& out_mon, RECT& out_work) noexcept {
    if (monitor == nullptr) {
        return false;
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(monitor, &mi) == FALSE) {
        return false;
    }
    out_mon = mi.rcMonitor;
    out_work = mi.rcWork;
    if ((out_work.right - out_work.left) <= 32 || (out_work.bottom - out_work.top) <= 32) {
        out_work = out_mon;
    }
    return (out_mon.right - out_mon.left) > 32 && (out_mon.bottom - out_mon.top) > 32;
}

} // namespace

WorkspaceThumbnailCompositor::~WorkspaceThumbnailCompositor() noexcept {
    ReleaseThumbEntriesOnly();
    cache_.clear();
}

void WorkspaceThumbnailCompositor::Shutdown(core::RenderEngine* render_engine) noexcept {
    ReleaseLiveVisuals(render_engine, false);
    ClearAllCachedThumbnails();
}

// ============================================================================
// Track 1: One-Shot DXGI Desktop Duplication GPU Thumbnail Cache
// ============================================================================

void WorkspaceThumbnailCompositor::CaptureWorkspaceDesktop(
    core::RenderEngine* render_engine,
    uint32_t workspace_id,
    HMONITOR monitor,
    bool has_non_minimized_windows) {
    if (workspace_id == 0) {
        return;
    }
    if (monitor == nullptr) {
        POINT pt{};
        if (::GetCursorPos(&pt) != FALSE) {
            monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        }
        if (monitor == nullptr) {
            monitor = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        }
    }
    if (monitor == nullptr) {
        return;
    }
    const CacheKey cache_key{workspace_id, monitor};
    if (!has_non_minimized_windows) {
        cache_.erase(cache_key);
        return;
    }
    if (render_engine == nullptr || !render_engine->IsInitialized()) {
        return;
    }
    RECT mon_rc{};
    RECT work_rc{};
    if (!QueryMonitorWorkAndBounds(monitor, mon_rc, work_rc)) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    const uint64_t cur_gen = render_engine->GetDeviceGenerationId();
    if (auto it = cache_.find(cache_key); it != cache_.end()) {
        if (it->second.device_generation_id == cur_gen &&
            it->second.bitmap != nullptr &&
            now_ms >= it->second.captured_tick_ms &&
            (now_ms - it->second.captured_tick_ms) < kCaptureDebounceMs) {
            return;
        }
    }

    // Acquire strong COM references under device_mutex_ so concurrent background device-lost
    // recovery cannot release the device mid-duplication, then release the lock before DXGI calls.
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_dev;
    Microsoft::WRL::ComPtr<IDXGIDevice1> dxgi_dev;
    {
        auto dev_lock = render_engine->AcquireDeviceLock();
        if (ID3D11DeviceContext* dev_ctx = dev_lock.GetD3DImmediateContext()) {
            dev_ctx->GetDevice(&d3d_dev);
        }
    }
    if (!d3d_dev || FAILED(d3d_dev.As(&dxgi_dev)) || !dxgi_dev) {
        return;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_dev->GetAdapter(&adapter)) || !adapter) {
        return;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput> matched_output;
    for (UINT idx = 0; idx < 16; ++idx) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        if (adapter->EnumOutputs(idx, &output) == DXGI_ERROR_NOT_FOUND || !output) {
            break;
        }
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(output->GetDesc(&od)) && od.Monitor == monitor) {
            matched_output = std::move(output);
            break;
        }
    }
    if (!matched_output) {
        return;
    }

    // One-shot DuplicateOutput1 (preferred: requests BGRA8 so DWM/DXGI converts 10-bit SDR &
    // HDR outputs on GPU without gamma corruption), falling back to DXGI 1.2 DuplicateOutput.
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> dupl;
    HRESULT hr_dupl = E_NOINTERFACE;
    Microsoft::WRL::ComPtr<IDXGIOutput5> matched_output5;
    if (SUCCEEDED(matched_output.As(&matched_output5)) && matched_output5) {
        const DXGI_FORMAT supported_formats[1] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        hr_dupl = matched_output5->DuplicateOutput1(
            d3d_dev.Get(),
            0u,
            1u,
            supported_formats,
            &dupl);
    }
    if (FAILED(hr_dupl) || !dupl) {
        Microsoft::WRL::ComPtr<IDXGIOutput1> matched_output1;
        if (SUCCEEDED(matched_output.As(&matched_output1)) && matched_output1) {
            hr_dupl = matched_output1->DuplicateOutput(d3d_dev.Get(), &dupl);
        }
    }
    if (FAILED(hr_dupl) || !dupl) {
        return;
    }

    DXGI_OUTDUPL_DESC dupl_desc{};
    dupl->GetDesc(&dupl_desc);
    if (dupl_desc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
        !IsSupportedDuplFormatForD2D(dupl_desc.ModeDesc.Format)) {
        return;
    }

    // Acquire the first real composited frame (skipping initial LastPresentTime==0 metadata
    // frames) within a strict 35ms total wall-clock budget so static desktops never stall UI.
    constexpr uint64_t kMaxAcquireBudgetMs = 35;
    const uint64_t acquire_start_ms = ::GetTickCount64();
    Microsoft::WRL::ComPtr<IDXGIResource> desktop_res;
    bool frame_acquired = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint64_t elapsed_ms = ::GetTickCount64() - acquire_start_ms;
        if (attempt > 0 && elapsed_ms >= kMaxAcquireBudgetMs) {
            break;
        }
        const UINT wait_ms = static_cast<UINT>(
            (elapsed_ms < kMaxAcquireBudgetMs) ? (kMaxAcquireBudgetMs - elapsed_ms) : 0u);
        DXGI_OUTDUPL_FRAME_INFO fi{};
        Microsoft::WRL::ComPtr<IDXGIResource> res;
        const HRESULT hr_acq = dupl->AcquireNextFrame(wait_ms, &fi, &res);
        if (FAILED(hr_acq)) {
            break;
        }
        if (fi.LastPresentTime.QuadPart != 0 && res != nullptr) {
            desktop_res = std::move(res);
            frame_acquired = true;
            break;
        }
        res.Reset();
        (void)dupl->ReleaseFrame();
    }
    if (!frame_acquired || !desktop_res) {
        return;
    }

    struct ScopedFrameRelease {
        IDXGIOutputDuplication* d = nullptr;
        ~ScopedFrameRelease() noexcept {
            if (d != nullptr) {
                (void)d->ReleaseFrame();
            }
        }
    } release_guard{dupl.Get()};

    Microsoft::WRL::ComPtr<ID3D11Texture2D> src_tex;
    Microsoft::WRL::ComPtr<IDXGISurface> src_surf;
    const HRESULT hr_tex = desktop_res.As(&src_tex);
    const HRESULT hr_surf = desktop_res.As(&src_surf);
    // Release desktop_res BEFORE release_guard destructs (DXGI requires all acquired frame
    // COM references to be released prior to ReleaseFrame()).
    desktop_res.Reset();
    if (FAILED(hr_tex) || !src_tex || FAILED(hr_surf) || !src_surf) {
        return;
    }

    D3D11_TEXTURE2D_DESC src_desc{};
    src_tex->GetDesc(&src_desc);
    if (!IsSupportedDuplFormatForD2D(src_desc.Format) ||
        src_desc.Width < 32 || src_desc.Height < 32) {
        return;
    }

    // Compute work-area crop rect inside the monitor texture.
    const float crop_l = std::clamp(
        static_cast<float>(work_rc.left - mon_rc.left),
        0.0f,
        static_cast<float>(src_desc.Width - 1));
    const float crop_t = std::clamp(
        static_cast<float>(work_rc.top - mon_rc.top),
        0.0f,
        static_cast<float>(src_desc.Height - 1));
    const float crop_r = std::clamp(
        static_cast<float>(work_rc.right - mon_rc.left),
        crop_l + 1.0f,
        static_cast<float>(src_desc.Width));
    const float crop_b = std::clamp(
        static_cast<float>(work_rc.bottom - mon_rc.top),
        crop_t + 1.0f,
        static_cast<float>(src_desc.Height));
    const D2D1_RECT_F src_rect = D2D1::RectF(crop_l, crop_t, crop_r, crop_b);

    // Reuse existing destination 352x198 GPU render-target texture if valid for this device gen;
    // do not insert into cache_ until GPU downsampling succeeds.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dst_tex;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> dst_bmp;
    if (auto existing_it = cache_.find(cache_key);
        existing_it != cache_.end() &&
        existing_it->second.device_generation_id == cur_gen &&
        existing_it->second.texture &&
        existing_it->second.bitmap) {
        dst_tex = existing_it->second.texture;
        dst_bmp = existing_it->second.bitmap;
    }

    HRESULT fail_hr = S_OK;
    {
        auto device_lock = render_engine->AcquireDeviceLock();
        ID2D1DeviceContext* shared_dc = device_lock.GetSharedD2DContext();
        ID3D11DeviceContext* d3d_ctx = device_lock.GetD3DImmediateContext();
        if (shared_dc == nullptr || d3d_ctx == nullptr) {
            return;
        }

        do {
            if (!dst_tex || !dst_bmp) {
                D3D11_TEXTURE2D_DESC rtd{};
                rtd.Width = kCapturedThumbWidthPx;
                rtd.Height = kCapturedThumbHeightPx;
                rtd.MipLevels = 1;
                rtd.ArraySize = 1;
                rtd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                rtd.SampleDesc.Count = 1;
                rtd.Usage = D3D11_USAGE_DEFAULT;
                rtd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

                fail_hr = d3d_dev->CreateTexture2D(&rtd, nullptr, &dst_tex);
                if (FAILED(fail_hr) || !dst_tex) {
                    break;
                }
                Microsoft::WRL::ComPtr<IDXGISurface> dst_surf;
                fail_hr = dst_tex.As(&dst_surf);
                if (FAILED(fail_hr) || !dst_surf) {
                    break;
                }
                const D2D1_BITMAP_PROPERTIES1 rt_props = D2D1::BitmapProperties1(
                    D2D1_BITMAP_OPTIONS_TARGET,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f,
                    96.0f);
                fail_hr = shared_dc->CreateBitmapFromDxgiSurface(dst_surf.Get(), &rt_props, &dst_bmp);
                if (FAILED(fail_hr) || !dst_bmp) {
                    break;
                }
            }

            const D2D1_BITMAP_PROPERTIES1 src_props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(src_desc.Format, D2D1_ALPHA_MODE_IGNORE),
                96.0f,
                96.0f);
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> src_bmp;
            fail_hr = shared_dc->CreateBitmapFromDxgiSurface(src_surf.Get(), &src_props, &src_bmp);
            if (FAILED(fail_hr) || !src_bmp) {
                break;
            }

            Microsoft::WRL::ComPtr<ID2D1Image> prev_target;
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
            shared_dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
            shared_dc->DrawBitmap(
                src_bmp.Get(),
                D2D1::RectF(
                    0.0f,
                    0.0f,
                    static_cast<float>(kCapturedThumbWidthPx),
                    static_cast<float>(kCapturedThumbHeightPx)),
                1.0f,
                D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
                &src_rect);
            fail_hr = shared_dc->EndDraw();

            shared_dc->SetTarget(prev_target.Get());
            shared_dc->SetUnitMode(prev_unit_mode);
            shared_dc->SetDpi(prev_dpi_x, prev_dpi_y);
            shared_dc->SetTransform(prev_transform);
            if (SUCCEEDED(fail_hr)) {
                d3d_ctx->Flush();
            }
        } while (false);
    }

    if (FAILED(fail_hr) || !dst_tex || !dst_bmp) {
        if (core::RenderEngine::IsDeviceLostHResult(fail_hr)) {
            (void)render_engine->HandleDeviceLost(fail_hr, cur_gen);
        }
        return;
    }

    CachedWorkspaceThumb& slot = cache_[cache_key];
    slot.texture = std::move(dst_tex);
    slot.bitmap = std::move(dst_bmp);
    slot.captured_tick_ms = now_ms;
    slot.device_generation_id = cur_gen;
}

ID2D1Bitmap1* WorkspaceThumbnailCompositor::GetCachedWorkspaceBitmap(
    core::RenderEngine* render_engine,
    uint32_t workspace_id,
    HMONITOR monitor) const noexcept {
    if (render_engine == nullptr || workspace_id == 0 || monitor == nullptr) {
        return nullptr;
    }
    const auto it = cache_.find(CacheKey{workspace_id, monitor});
    if (it == cache_.end() || !it->second.bitmap) {
        return nullptr;
    }
    if (it->second.device_generation_id != render_engine->GetDeviceGenerationId()) {
        return nullptr;
    }
    return it->second.bitmap.Get();
}

void WorkspaceThumbnailCompositor::ClearWorkspaceCache(
    uint32_t workspace_id,
    HMONITOR monitor) noexcept {
    if (workspace_id == 0) {
        return;
    }
    if (monitor != nullptr) {
        cache_.erase(CacheKey{workspace_id, monitor});
        return;
    }
    for (auto it = cache_.begin(); it != cache_.end(); ) {
        if (it->first.workspace_id == workspace_id) {
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void WorkspaceThumbnailCompositor::PruneWorkspaceCache(
    const std::vector<WorkspaceDescriptor>& valid_workspaces) noexcept {
    if (cache_.empty()) {
        return;
    }
    std::unordered_set<uint32_t> valid_ids;
    valid_ids.reserve(valid_workspaces.size());
    for (const auto& ws : valid_workspaces) {
        valid_ids.insert(ws.id);
    }
    for (auto it = cache_.begin(); it != cache_.end(); ) {
        if (valid_ids.find(it->first.workspace_id) == valid_ids.end()) {
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }
}

void WorkspaceThumbnailCompositor::ClearAllCachedThumbnails() noexcept {
    cache_.clear();
}

// ============================================================================
// Track 2: Active Workspace Live DirectComposition Tile Compositor (Ord 147)
// ============================================================================

void WorkspaceThumbnailCompositor::ReleaseThumbEntriesOnly() noexcept {
    if (thumb_container_vis_) {
        (void)thumb_container_vis_->RemoveAllVisuals();
    }
    for (auto& entry : live_thumbs_) {
        if (entry.thumb != nullptr) {
            (void)::DwmUnregisterThumbnail(entry.thumb);
            entry.thumb = nullptr;
        }
        entry.visual.Reset();
    }
    live_thumbs_.clear();
}

void WorkspaceThumbnailCompositor::CommitDComp(core::RenderEngine* render_engine) noexcept {
    if (render_engine == nullptr) {
        return;
    }
    if (IDCompositionDesktopDevice* dcomp = render_engine->GetDCompDesktopDevice()) {
        (void)dcomp->Commit();
    }
}

void WorkspaceThumbnailCompositor::ReleaseLiveVisuals(
    core::RenderEngine* render_engine,
    bool commit_dcomp) noexcept {
    const bool had_anything =
        live_active_ || attached_to_parent_ || !live_thumbs_.empty() ||
        viewport_clip_vis_ != nullptr || overlay_surface_ != nullptr;

    ReleaseThumbEntriesOnly();

    if (attached_to_parent_ && parent_visual_ && viewport_clip_vis_) {
        (void)parent_visual_->RemoveVisual(viewport_clip_vis_.Get());
    }
    attached_to_parent_ = false;
    if (viewport_clip_vis_) {
        (void)viewport_clip_vis_->RemoveAllVisuals();
    }
    if (overlay_vis_) {
        (void)overlay_vis_->SetContent(nullptr);
    }

    overlay_surface_.Reset();
    overlay_vis_.Reset();
    tile_round_clip_.Reset();
    thumb_container_vis_.Reset();
    viewport_clip_vis_.Reset();
    parent_visual_.Reset();

    live_active_ = false;
    pending_dcomp_commit_ = false;
    bound_device_gen_ = 0;
    overlay_width_px_ = 0;
    overlay_height_px_ = 0;
    overlay_dpi_ = 0;
    overlay_offset_x_px_ = INT32_MIN;
    overlay_offset_y_px_ = INT32_MIN;
    overlay_painted_hash_ = 0;
    overlay_painted_valid_ = false;
    last_scale_ = 0.0f;
    last_tile_rect_dip_ = {};
    last_has_viewport_clip_ = false;
    last_viewport_clip_dip_ = {};

    if (commit_dcomp && had_anything) {
        CommitDComp(render_engine);
    }
}

void WorkspaceThumbnailCompositor::FlushPendingCommit(core::RenderEngine* render_engine) noexcept {
    if (pending_dcomp_commit_) {
        pending_dcomp_commit_ = false;
        CommitDComp(render_engine);
    }
}

bool WorkspaceThumbnailCompositor::SyncActiveTileLive(const ActiveTileSyncParams& params) {
    if (!params.allow_live || shared_thumb_api_failed_ ||
        params.dest_hwnd == nullptr || params.render_engine == nullptr ||
        params.surface == nullptr || !params.surface->IsUsingDComp() ||
        params.ordered_windows_bottom_to_top.empty() ||
        params.tile_rect_dip.Width() <= 8.0f || params.tile_rect_dip.Height() <= 8.0f) {
        if (live_active_ || attached_to_parent_ || !live_thumbs_.empty()) {
            ReleaseLiveVisuals(params.render_engine, true);
        }
        return false;
    }

    auto pCreateSharedThumb = GetDwmpCreateSharedThumbnailVisual();
    if (pCreateSharedThumb == nullptr) {
        shared_thumb_api_failed_ = true;
        ReleaseLiveVisuals(params.render_engine, true);
        return false;
    }

    IDCompositionDesktopDevice* dcomp = params.render_engine->GetDCompDesktopDevice();
    IDCompositionVisual* root_visual = params.surface->GetDCompVisual();
    const uint64_t cur_gen = params.surface->GetBoundDeviceGenerationId();
    if (dcomp == nullptr || root_visual == nullptr) {
        ReleaseLiveVisuals(params.render_engine, false);
        return false;
    }

    RECT mon_rc{};
    RECT work_rc{};
    if (!QueryMonitorWorkAndBounds(params.target_monitor, mon_rc, work_rc)) {
        ReleaseLiveVisuals(params.render_engine, true);
        return false;
    }
    const float work_w = static_cast<float>(work_rc.right - work_rc.left);
    const float work_h = static_cast<float>(work_rc.bottom - work_rc.top);
    if (work_w <= 32.0f || work_h <= 32.0f) {
        ReleaseLiveVisuals(params.render_engine, true);
        return false;
    }

    // Check if the active tile is completely outside the horizontal scroll viewport.
    if (params.has_viewport_clip &&
        (params.tile_rect_dip.right < params.viewport_clip_dip.left - 4.0f ||
         params.tile_rect_dip.left > params.viewport_clip_dip.right + 4.0f)) {
        ReleaseLiveVisuals(params.render_engine, true);
        return false;
    }

    // Rebind DComp container visuals if SwapChainSurface recreated its root visual / device.
    if (bound_device_gen_ != cur_gen || parent_visual_.Get() != root_visual) {
        ReleaseLiveVisuals(params.render_engine, false);
        bound_device_gen_ = cur_gen;
        parent_visual_ = root_visual;
    }

    bool need_commit = false;

    if (!viewport_clip_vis_ || !thumb_container_vis_ || !tile_round_clip_ || !overlay_vis_) {
        HRESULT hr = dcomp->CreateVisual(&viewport_clip_vis_);
        if (SUCCEEDED(hr)) {
            hr = dcomp->CreateVisual(&thumb_container_vis_);
        }
        if (SUCCEEDED(hr)) {
            hr = dcomp->CreateRectangleClip(&tile_round_clip_);
        }
        if (SUCCEEDED(hr)) {
            hr = dcomp->CreateVisual(&overlay_vis_);
        }
        if (FAILED(hr) || !viewport_clip_vis_ || !thumb_container_vis_ ||
            !tile_round_clip_ || !overlay_vis_) {
            if (core::RenderEngine::IsDeviceLostHResult(hr)) {
                (void)params.render_engine->HandleDeviceLost(hr, cur_gen);
            }
            ReleaseLiveVisuals(params.render_engine, false);
            return false;
        }
        (void)thumb_container_vis_->SetClip(tile_round_clip_.Get());
        (void)viewport_clip_vis_->AddVisual(thumb_container_vis_.Get(), FALSE, nullptr);
        (void)viewport_clip_vis_->AddVisual(overlay_vis_.Get(), TRUE, thumb_container_vis_.Get());
        attached_to_parent_ = false;
        need_commit = true;
    }

    const uint32_t safe_dpi = (params.dpi >= 96) ? params.dpi : 96u;
    const float scale = static_cast<float>(safe_dpi) / 96.0f;
    const bool scale_changed = std::fabs(last_scale_ - scale) > 0.001f;
    const float tile_l_px = params.tile_rect_dip.left * scale;
    const float tile_t_px = params.tile_rect_dip.top * scale;
    const float tile_r_px = params.tile_rect_dip.right * scale;
    const float tile_b_px = params.tile_rect_dip.bottom * scale;
    const float tile_w_px = tile_r_px - tile_l_px;
    const float tile_h_px = tile_b_px - tile_t_px;
    const float radius_px = params.corner_radius_dip * scale;

    if (scale_changed || !RectEqualsDip(last_tile_rect_dip_, params.tile_rect_dip)) {
        (void)tile_round_clip_->SetLeft(tile_l_px);
        (void)tile_round_clip_->SetTop(tile_t_px);
        (void)tile_round_clip_->SetRight(tile_r_px);
        (void)tile_round_clip_->SetBottom(tile_b_px);
        (void)tile_round_clip_->SetTopLeftRadiusX(radius_px);
        (void)tile_round_clip_->SetTopLeftRadiusY(radius_px);
        (void)tile_round_clip_->SetTopRightRadiusX(radius_px);
        (void)tile_round_clip_->SetTopRightRadiusY(radius_px);
        (void)tile_round_clip_->SetBottomLeftRadiusX(radius_px);
        (void)tile_round_clip_->SetBottomLeftRadiusY(radius_px);
        (void)tile_round_clip_->SetBottomRightRadiusX(radius_px);
        (void)tile_round_clip_->SetBottomRightRadiusY(radius_px);
        last_tile_rect_dip_ = params.tile_rect_dip;
        overlay_painted_valid_ = false;
        need_commit = true;
    }

    if (scale_changed || last_has_viewport_clip_ != params.has_viewport_clip ||
        (params.has_viewport_clip && !RectEqualsDip(last_viewport_clip_dip_, params.viewport_clip_dip))) {
        if (params.has_viewport_clip) {
            const D2D1_RECT_F vp_px = D2D1::RectF(
                (params.viewport_clip_dip.left - 2.0f) * scale,
                params.viewport_clip_dip.top * scale,
                (params.viewport_clip_dip.right + 2.0f) * scale,
                params.viewport_clip_dip.bottom * scale);
            (void)viewport_clip_vis_->SetClip(vp_px);
        } else {
            (void)viewport_clip_vis_->SetClip(nullptr);
        }
        last_has_viewport_clip_ = params.has_viewport_clip;
        last_viewport_clip_dip_ = params.viewport_clip_dip;
        need_commit = true;
    }
    last_scale_ = scale;

    // Map each window's GetWindowRect linearly from work_rc into tile_px (so invisible Win11
    // resize borders fall outside tile_round_clip_ and visible client/frame edges align cleanly).
    const float sx = tile_w_px / work_w;
    const float sy = tile_h_px / work_h;

    struct DesiredWin {
        HWND hwnd = nullptr;
        RECT dest_px{};
    };
    std::vector<DesiredWin> desired;
    desired.reserve((std::min)(params.ordered_windows_bottom_to_top.size(), kMaxLiveTileWindows));

    for (HWND h : params.ordered_windows_bottom_to_top) {
        if (desired.size() >= kMaxLiveTileWindows) {
            break;
        }
        if (h == nullptr || h == params.dest_hwnd || !::IsWindow(h) ||
            !::IsWindowVisible(h) || ::IsIconic(h) || os::ShellHooks::IsWindowCloaked(h)) {
            continue;
        }
        RECT win_rc{};
        if (::GetWindowRect(h, &win_rc) == FALSE) {
            continue;
        }
        const int32_t dl = static_cast<int32_t>(std::lround(tile_l_px + static_cast<float>(win_rc.left - work_rc.left) * sx));
        const int32_t dt = static_cast<int32_t>(std::lround(tile_t_px + static_cast<float>(win_rc.top - work_rc.top) * sy));
        const int32_t dw = static_cast<int32_t>(std::lround(static_cast<float>(win_rc.right - win_rc.left) * sx));
        const int32_t dh = static_cast<int32_t>(std::lround(static_cast<float>(win_rc.bottom - win_rc.top) * sy));
        if (dw <= 1 || dh <= 1) {
            continue;
        }
        const int32_t dr = dl + dw;
        const int32_t db = dt + dh;
        // Skip if completely outside the tile bounds.
        if (dr <= static_cast<int32_t>(std::floor(tile_l_px)) ||
            dl >= static_cast<int32_t>(std::ceil(tile_r_px)) ||
            db <= static_cast<int32_t>(std::floor(tile_t_px)) ||
            dt >= static_cast<int32_t>(std::ceil(tile_b_px))) {
            continue;
        }
        desired.push_back(DesiredWin{h, RECT{dl, dt, dr, db}});
    }

    if (desired.empty()) {
        ReleaseLiveVisuals(params.render_engine, true);
        return false;
    }

    // Fast path: if the exact bottom-to-top HWND order matches existing live_thumbs_,
    // only update changed destination rects (e.g. during horizontal strip scroll).
    bool same_order = (desired.size() == live_thumbs_.size());
    if (same_order) {
        for (size_t i = 0; i < desired.size(); ++i) {
            if (desired[i].hwnd != live_thumbs_[i].hwnd) {
                same_order = false;
                break;
            }
        }
    }

    if (same_order) {
        for (size_t i = 0; i < desired.size(); ++i) {
            const RECT& want = desired[i].dest_px;
            const RECT& prev = live_thumbs_[i].last_dest_px;
            if (live_thumbs_[i].thumb == nullptr) {
                // Tombstone for an un-capturable window (e.g. elevated/protected); keep slot
                // matched so healthy sibling thumbnails are not torn down every paint.
                live_thumbs_[i].last_dest_px = want;
                continue;
            }
            if (!RectEqualsPx(want, prev)) {
                const int32_t want_w = want.right - want.left;
                const int32_t want_h = want.bottom - want.top;
                const int32_t prev_w = prev.right - prev.left;
                const int32_t prev_h = prev.bottom - prev.top;
                if (want_w != prev_w || want_h != prev_h || !live_thumbs_[i].visual) {
                    // Shared thumbnail handles reject DwmUpdateThumbnailProperties (E_INVALIDARG);
                    // recreate only when dimensions actually change.
                    same_order = false;
                    break;
                }
                const HRESULT hr_ox = live_thumbs_[i].visual->SetOffsetX(static_cast<float>(want.left));
                const HRESULT hr_oy = live_thumbs_[i].visual->SetOffsetY(static_cast<float>(want.top));
                if (FAILED(hr_ox) || FAILED(hr_oy)) {
                    same_order = false;
                    break;
                }
                live_thumbs_[i].last_dest_px = want;
                need_commit = true;
            }
        }
    }
    if (!same_order) {
        ReleaseThumbEntriesOnly();
        live_thumbs_.reserve(desired.size());

        IDCompositionVisual* prev_visual = nullptr;
        size_t created_count = 0;
        for (const auto& item : desired) {
            const int32_t dest_w = item.dest_px.right - item.dest_px.left;
            const int32_t dest_h = item.dest_px.bottom - item.dest_px.top;
            // DwmpCreateSharedThumbnailVisual strictly enforces rcDestination.left == 0 &&
            // rcDestination.top == 0 (returning E_INVALIDARG otherwise); placement is controlled
            // via IDCompositionVisual::SetOffsetX/Y.
            DWM_THUMBNAIL_PROPERTIES props{};
            props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE |
                            DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
            props.rcDestination = RECT{0, 0, dest_w, dest_h};
            props.fVisible = TRUE;
            props.opacity = 255;
            props.fSourceClientAreaOnly = FALSE;

            Microsoft::WRL::ComPtr<IDCompositionVisual> tv;
            HTHUMBNAIL tid = nullptr;
            const HRESULT hr = pCreateSharedThumb(
                params.dest_hwnd,
                item.hwnd,
                2u,
                &props,
                dcomp,
                reinterpret_cast<VOID**>(tv.GetAddressOf()),
                &tid);
            if (SUCCEEDED(hr) && tv && tid != nullptr) {
                HRESULT hr_add = tv->SetOffsetX(static_cast<float>(item.dest_px.left));
                if (SUCCEEDED(hr_add)) {
                    hr_add = tv->SetOffsetY(static_cast<float>(item.dest_px.top));
                }
                if (SUCCEEDED(hr_add)) {
                    hr_add = thumb_container_vis_->AddVisual(
                        tv.Get(),
                        prev_visual != nullptr ? TRUE : FALSE,
                        prev_visual);
                }
                if (SUCCEEDED(hr_add)) {
                    prev_visual = tv.Get();
                    live_thumbs_.push_back(LiveWindowThumb{
                        item.hwnd,
                        tid,
                        std::move(tv),
                        item.dest_px});
                    ++created_count;
                } else {
                    (void)::DwmUnregisterThumbnail(tid);
                    live_thumbs_.push_back(LiveWindowThumb{
                        item.hwnd,
                        nullptr,
                        nullptr,
                        item.dest_px});
                }
            } else if (hr == E_NOTIMPL || hr == E_NOINTERFACE) {
                shared_thumb_api_failed_ = true;
                ReleaseLiveVisuals(params.render_engine, true);
                return false;
            } else {
                live_thumbs_.push_back(LiveWindowThumb{
                    item.hwnd,
                    nullptr,
                    nullptr,
                    item.dest_px});
            }
        }
        if (created_count == 0) {
            ReleaseLiveVisuals(params.render_engine, true);
            return false;
        }
        need_commit = true;
    }

    if (!attached_to_parent_) {
        const HRESULT hr_attach = parent_visual_->AddVisual(
            viewport_clip_vis_.Get(),
            TRUE,
            nullptr);
        if (FAILED(hr_attach)) {
            ReleaseLiveVisuals(params.render_engine, false);
            return false;
        }
        attached_to_parent_ = true;
        need_commit = true;
    }

    live_active_ = true;
    if (need_commit) {
        // Defer Commit() so live thumbnail rects/clips and the top overlay surface commit
        // atomically in PaintActiveTileOverlay() without mid-frame visual tearing.
        pending_dcomp_commit_ = true;
    }
    return true;
}

void WorkspaceThumbnailCompositor::PaintActiveTileOverlay(
    core::RenderEngine* render_engine,
    uint32_t dpi,
    const RectF& tile_rect_dip,
    uint64_t overlay_state_hash,
    const OverlayPaintFn& paint_fn) {
    if (!live_active_ || render_engine == nullptr || !overlay_vis_ || !paint_fn) {
        return;
    }
    IDCompositionDesktopDevice* dcomp = render_engine->GetDCompDesktopDevice();
    if (dcomp == nullptr) {
        return;
    }

    const uint32_t safe_dpi = (dpi >= 96) ? dpi : 96u;
    const float safe_scale = static_cast<float>(safe_dpi) / 96.0f;
    const int32_t origin_x_px = static_cast<int32_t>(std::floor((tile_rect_dip.left - kOverlayPadDip) * safe_scale));
    const int32_t origin_y_px = static_cast<int32_t>(std::floor((tile_rect_dip.top - kOverlayPadDip) * safe_scale));
    const int32_t right_px = static_cast<int32_t>(std::ceil((tile_rect_dip.right + kOverlayPadDip) * safe_scale)) + 1;
    const int32_t bottom_px = static_cast<int32_t>(std::ceil((tile_rect_dip.bottom + kOverlayPadDip) * safe_scale)) + 1;
    const uint32_t surf_w_px = static_cast<uint32_t>((std::max)(1, right_px - origin_x_px));
    const uint32_t surf_h_px = static_cast<uint32_t>((std::max)(1, bottom_px - origin_y_px));

    bool need_commit = pending_dcomp_commit_;
    bool need_paint = !overlay_painted_valid_ || (overlay_painted_hash_ != overlay_state_hash);

    if (!overlay_surface_ ||
        overlay_width_px_ != surf_w_px ||
        overlay_height_px_ != surf_h_px ||
        overlay_dpi_ != safe_dpi) {
        Microsoft::WRL::ComPtr<IDCompositionSurface> new_surf;
        const HRESULT hr = dcomp->CreateSurface(
            surf_w_px,
            surf_h_px,
            DXGI_FORMAT_B8G8R8A8_UNORM,
            DXGI_ALPHA_MODE_PREMULTIPLIED,
            &new_surf);
        if (FAILED(hr) || !new_surf) {
            if (core::RenderEngine::IsDeviceLostHResult(hr)) {
                (void)render_engine->HandleDeviceLost(hr, bound_device_gen_);
            } else {
                FlushPendingCommit(render_engine);
            }
            return;
        }
        overlay_surface_ = std::move(new_surf);
        overlay_width_px_ = surf_w_px;
        overlay_height_px_ = surf_h_px;
        overlay_dpi_ = safe_dpi;
        (void)overlay_vis_->SetContent(overlay_surface_.Get());
        need_commit = true;
        need_paint = true;
    }

    if (overlay_offset_x_px_ != origin_x_px || overlay_offset_y_px_ != origin_y_px) {
        (void)overlay_vis_->SetOffsetX(static_cast<float>(origin_x_px));
        (void)overlay_vis_->SetOffsetY(static_cast<float>(origin_y_px));
        overlay_offset_x_px_ = origin_x_px;
        overlay_offset_y_px_ = origin_y_px;
        need_commit = true;
    }

    if (need_paint) {
        HRESULT begin_hr = S_OK;
        HRESULT end_hr = S_OK;
        {
            auto device_lock = render_engine->AcquireDeviceLock();
            Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
            POINT atlas_offset_px{};
            begin_hr = overlay_surface_->BeginDraw(
                nullptr,
                IID_PPV_ARGS(&dc),
                &atlas_offset_px);
            if (SUCCEEDED(begin_hr) && dc) {
                dc->SetDpi(static_cast<float>(safe_dpi), static_cast<float>(safe_dpi));
                dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
                // Map window-local DIP coordinates directly into the overlay atlas rect.
                const float dx_dip = PhysicalToDip(atlas_offset_px.x - origin_x_px, safe_dpi);
                const float dy_dip = PhysicalToDip(atlas_offset_px.y - origin_y_px, safe_dpi);
                dc->SetTransform(D2D1::Matrix3x2F::Translation(dx_dip, dy_dip));
                dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                paint_fn(dc.Get());
                end_hr = overlay_surface_->EndDraw();
            }
        }
        if (FAILED(begin_hr) || FAILED(end_hr)) {
            const HRESULT fail_hr = FAILED(begin_hr) ? begin_hr : end_hr;
            if (core::RenderEngine::IsDeviceLostHResult(fail_hr)) {
                (void)render_engine->HandleDeviceLost(fail_hr, bound_device_gen_);
            } else {
                FlushPendingCommit(render_engine);
            }
            return;
        }
        overlay_painted_hash_ = overlay_state_hash;
        overlay_painted_valid_ = true;
        need_commit = true;
    }

    if (need_commit) {
        pending_dcomp_commit_ = false;
        (void)dcomp->Commit();
    }
}

} // namespace liteshell::modules::taskbar
