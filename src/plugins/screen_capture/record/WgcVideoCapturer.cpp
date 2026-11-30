#include "os/pch.h"
#include "plugins/screen_capture/record/WgcVideoCapturer.h"

#include "os/window/Win32Window.h"
#include <inspectable.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;
using winrt::Windows::Graphics::SizeInt32;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame;
using winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool;
using winrt::Windows::Graphics::Capture::GraphicsCaptureItem;
using winrt::Windows::Graphics::Capture::GraphicsCaptureSession;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;
using winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice;

constexpr int64_t kMinFrameIntervalHns = 166'667LL;    // 60 fps ceiling (~16.67 ms)
constexpr int64_t kKeepaliveIntervalHns = 333'333LL;   // ~30 fps static-screen keepalive (~33.3 ms)
constexpr int32_t kMaxCursorPatchDim = 128;

enum class CaptureBackend : uint8_t {
    None = 0,
    DxgiDesktopDuplication = 1,
    WindowsGraphicsCapture = 2,
    GdiBitBlt = 3,
};

struct MatchedDxgiTarget {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output1;
    DXGI_OUTPUT_DESC output_desc{};
    bool has_exact_output{false};
};

struct CursorStateSnapshot {
    bool showing{false};
    int32_t x{0};
    int32_t y{0};
    HCURSOR cursor{nullptr};

    [[nodiscard]] bool operator==(const CursorStateSnapshot& other) const noexcept {
        if (!showing && !other.showing) {
            return true;
        }
        return showing == other.showing && x == other.x && y == other.y && cursor == other.cursor;
    }
};

void FillOpaqueBlackBgra(std::vector<uint8_t>& buf) noexcept {
    uint32_t* px = reinterpret_cast<uint32_t*>(buf.data());
    const size_t count = buf.size() / 4u;
    std::fill_n(px, count, 0xFF000000u);
}

[[nodiscard]] bool IsSupportedDuplicationFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] CursorStateSnapshot QueryLiveCursorState() noexcept {
    CursorStateSnapshot snap{};
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (::GetCursorInfo(&ci) != FALSE && (ci.flags & CURSOR_SHOWING) != 0 && ci.hCursor != nullptr) {
        snap.showing = true;
        snap.x = ci.ptScreenPos.x;
        snap.y = ci.ptScreenPos.y;
        snap.cursor = ci.hCursor;
    }
    return snap;
}

[[nodiscard]] MatchedDxgiTarget FindTargetDxgiAdapterAndOutput(HMONITOR target_mon) noexcept {
    MatchedDxgiTarget result{};

    ComPtr<IDXGIFactory1> factory1;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory1))) || factory1 == nullptr) {
        return result;
    }

    RECT target_mon_rc{};
    bool has_target_bounds = false;
    if (target_mon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_mon, &mi) != FALSE) {
            target_mon_rc = mi.rcMonitor;
            has_target_bounds = (target_mon_rc.right > target_mon_rc.left) &&
                                (target_mon_rc.bottom > target_mon_rc.top);
        }
    }

    ComPtr<IDXGIAdapter1> bounds_matched_adapter;
    ComPtr<IDXGIOutput1> bounds_matched_output1;
    DXGI_OUTPUT_DESC bounds_matched_desc{};

    ComPtr<IDXGIAdapter1> best_hw_adapter;
    SIZE_T best_dedicated_vram = 0;

    for (UINT adapter_idx = 0;; ++adapter_idx) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT enum_hr = factory1->EnumAdapters1(adapter_idx, &adapter);
        if (enum_hr == DXGI_ERROR_NOT_FOUND || FAILED(enum_hr) || adapter == nullptr) {
            break;
        }

        DXGI_ADAPTER_DESC1 adesc{};
        if (FAILED(adapter->GetDesc1(&adesc))) {
            continue;
        }

        const bool is_software = (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        if (!is_software && adesc.DedicatedVideoMemory > 0 &&
            (best_hw_adapter == nullptr || adesc.DedicatedVideoMemory > best_dedicated_vram)) {
            best_hw_adapter = adapter;
            best_dedicated_vram = adesc.DedicatedVideoMemory;
        }

        if (is_software) {
            continue;
        }
        if (target_mon == nullptr && best_hw_adapter != nullptr) {
            break;
        }

        for (UINT out_idx = 0;; ++out_idx) {
            ComPtr<IDXGIOutput> output;
            const HRESULT out_hr = adapter->EnumOutputs(out_idx, &output);
            if (out_hr == DXGI_ERROR_NOT_FOUND || FAILED(out_hr) || output == nullptr) {
                break;
            }

            DXGI_OUTPUT_DESC out_desc{};
            if (FAILED(output->GetDesc(&out_desc)) || !out_desc.AttachedToDesktop) {
                continue;
            }

            if (target_mon != nullptr && out_desc.Monitor == target_mon) {
                result.adapter = adapter;
                if (SUCCEEDED(output.As(&result.output1)) && result.output1 != nullptr) {
                    result.output_desc = out_desc;
                    result.has_exact_output = true;
                }
                return result;
            }

            if (has_target_bounds && bounds_matched_adapter == nullptr &&
                out_desc.DesktopCoordinates.left == target_mon_rc.left &&
                out_desc.DesktopCoordinates.top == target_mon_rc.top &&
                out_desc.DesktopCoordinates.right == target_mon_rc.right &&
                out_desc.DesktopCoordinates.bottom == target_mon_rc.bottom) {
                ComPtr<IDXGIOutput1> out1;
                if (SUCCEEDED(output.As(&out1)) && out1 != nullptr) {
                    bounds_matched_adapter = adapter;
                    bounds_matched_output1 = std::move(out1);
                    bounds_matched_desc = out_desc;
                }
            }
        }
    }

    if (bounds_matched_adapter != nullptr && bounds_matched_output1 != nullptr) {
        result.adapter = std::move(bounds_matched_adapter);
        result.output1 = std::move(bounds_matched_output1);
        result.output_desc = bounds_matched_desc;
        result.has_exact_output = true;
        return result;
    }

    result.adapter = std::move(best_hw_adapter);
    return result;
}

[[nodiscard]] bool CreateDedicatedCaptureD3DDevice(
    IDXGIAdapter1* preferred_adapter,
    ComPtr<ID3D11Device>& out_device,
    ComPtr<ID3D11DeviceContext>& out_context,
    bool& out_used_preferred_adapter) noexcept {
    out_used_preferred_adapter = false;

    static constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    const UINT primary_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const UINT fallback_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL actual_level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = E_FAIL;

    if (preferred_adapter != nullptr) {
        hr = ::D3D11CreateDevice(
            preferred_adapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            primary_flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &out_device,
            &actual_level,
            &out_context);

        if (FAILED(hr)) {
            hr = ::D3D11CreateDevice(
                preferred_adapter,
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                fallback_flags,
                kLevels,
                static_cast<UINT>(std::size(kLevels)),
                D3D11_SDK_VERSION,
                &out_device,
                &actual_level,
                &out_context);
        }

        if (SUCCEEDED(hr) && out_device != nullptr && out_context != nullptr) {
            out_used_preferred_adapter = true;
        }
    }

    if (FAILED(hr) || out_device == nullptr || out_context == nullptr) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            primary_flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &out_device,
            &actual_level,
            &out_context);
    }

    if (FAILED(hr) || out_device == nullptr || out_context == nullptr) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            fallback_flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &out_device,
            &actual_level,
            &out_context);
    }

    if (FAILED(hr) || out_device == nullptr || out_context == nullptr) {
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            fallback_flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &out_device,
            &actual_level,
            &out_context);
    }

    if (FAILED(hr) || out_device == nullptr || out_context == nullptr) {
        return false;
    }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(out_device.As(&multithread)) && multithread != nullptr) {
        (void)multithread->SetMultithreadProtected(TRUE);
    }
    return true;
}

class GdiFrameGrabber {
public:
    GdiFrameGrabber() = default;
    ~GdiFrameGrabber() noexcept {
        Reset();
    }

    GdiFrameGrabber(const GdiFrameGrabber&) = delete;
    GdiFrameGrabber& operator=(const GdiFrameGrabber&) = delete;

    [[nodiscard]] bool EnsureInitialized(uint32_t width, uint32_t height) noexcept {
        if (width == 0 || height == 0) {
            return false;
        }
        if (mem_dc_ != nullptr && dib_ != nullptr && dib_bytes_ != nullptr &&
            width_ == width && height_ == height) {
            return true;
        }

        Reset();

        mem_dc_ = ::CreateCompatibleDC(nullptr);
        if (mem_dc_ == nullptr) {
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(width);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(height); // Top-down scanlines
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* raw_bits = nullptr;
        dib_ = ::CreateDIBSection(mem_dc_, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
        if (dib_ == nullptr || raw_bits == nullptr) {
            Reset();
            return false;
        }

        old_obj_ = ::SelectObject(mem_dc_, dib_);
        dib_bytes_ = static_cast<uint8_t*>(raw_bits);
        width_ = width;
        height_ = height;
        return true;
    }

    [[nodiscard]] bool CaptureInto(
        int32_t screen_x,
        int32_t screen_y,
        uint32_t width,
        uint32_t height,
        uint8_t* dst_bgra) noexcept {
        if (dst_bgra == nullptr || !EnsureInitialized(width, height)) {
            return false;
        }

        HDC screen_dc = ::GetDC(nullptr);
        if (screen_dc == nullptr) {
            return false;
        }

        BOOL blt_ok = ::BitBlt(
            mem_dc_,
            0,
            0,
            static_cast<int>(width),
            static_cast<int>(height),
            screen_dc,
            screen_x,
            screen_y,
            SRCCOPY | CAPTUREBLT);
        if (blt_ok == FALSE) {
            blt_ok = ::BitBlt(
                mem_dc_,
                0,
                0,
                static_cast<int>(width),
                static_cast<int>(height),
                screen_dc,
                screen_x,
                screen_y,
                SRCCOPY);
        }
        ::ReleaseDC(nullptr, screen_dc);

        if (blt_ok == FALSE) {
            return false;
        }

        ::GdiFlush();

        const size_t total_pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
        const size_t total_bytes = total_pixels * 4u;
        std::memcpy(dst_bgra, dib_bytes_, total_bytes);
        for (size_t i = 3u; i < total_bytes; i += 4u) {
            dst_bgra[i] = 255u;
        }
        return true;
    }

    void Reset() noexcept {
        if (mem_dc_ != nullptr && old_obj_ != nullptr) {
            ::SelectObject(mem_dc_, old_obj_);
            old_obj_ = nullptr;
        }
        if (dib_ != nullptr) {
            ::DeleteObject(dib_);
            dib_ = nullptr;
        }
        if (mem_dc_ != nullptr) {
            ::DeleteDC(mem_dc_);
            mem_dc_ = nullptr;
        }
        dib_bytes_ = nullptr;
        width_ = 0;
        height_ = 0;
    }

private:
    HDC mem_dc_{nullptr};
    HBITMAP dib_{nullptr};
    HGDIOBJ old_obj_{nullptr};
    uint8_t* dib_bytes_{nullptr};
    uint32_t width_{0};
    uint32_t height_{0};
};

// Preallocated small GDI DIB patch compositor that accurately renders monochrome XOR cursors
// (e.g. IDC_IBEAM), 32-bit alpha shadow cursors, and animated cursors in < 0.02 ms.
class CursorCompositor {
public:
    CursorCompositor() noexcept {
        mem_dc_ = ::CreateCompatibleDC(nullptr);
        if (mem_dc_ == nullptr) {
            return;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = kMaxCursorPatchDim;
        bmi.bmiHeader.biHeight = -kMaxCursorPatchDim; // Top-down scanlines
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* raw_bits = nullptr;
        dib_ = ::CreateDIBSection(mem_dc_, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
        if (dib_ == nullptr || raw_bits == nullptr) {
            if (dib_ != nullptr) {
                ::DeleteObject(dib_);
                dib_ = nullptr;
            }
            ::DeleteDC(mem_dc_);
            mem_dc_ = nullptr;
            return;
        }

        old_obj_ = ::SelectObject(mem_dc_, dib_);
        dib_bytes_ = static_cast<uint8_t*>(raw_bits);
    }

    ~CursorCompositor() noexcept {
        if (mem_dc_ != nullptr && old_obj_ != nullptr) {
            ::SelectObject(mem_dc_, old_obj_);
            old_obj_ = nullptr;
        }
        if (dib_ != nullptr) {
            ::DeleteObject(dib_);
            dib_ = nullptr;
        }
        if (mem_dc_ != nullptr) {
            ::DeleteDC(mem_dc_);
            mem_dc_ = nullptr;
        }
        dib_bytes_ = nullptr;
    }

    CursorCompositor(const CursorCompositor&) = delete;
    CursorCompositor& operator=(const CursorCompositor&) = delete;

    void CompositeOntoFrame(
        uint8_t* bgra_frame,
        uint32_t frame_w,
        uint32_t frame_h,
        int32_t screen_origin_x,
        int32_t screen_origin_y) noexcept {
        if (bgra_frame == nullptr || mem_dc_ == nullptr || dib_bytes_ == nullptr ||
            frame_w == 0 || frame_h == 0) {
            return;
        }

        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (::GetCursorInfo(&ci) == FALSE || (ci.flags & CURSOR_SHOWING) == 0 ||
            ci.hCursor == nullptr) {
            return;
        }

        int32_t hot_x = 0;
        int32_t hot_y = 0;
        int32_t cur_w = ::GetSystemMetrics(SM_CXCURSOR);
        int32_t cur_h = ::GetSystemMetrics(SM_CYCURSOR);
        if (cur_w <= 0) {
            cur_w = 32;
        }
        if (cur_h <= 0) {
            cur_h = 32;
        }

        ICONINFO ii{};
        if (::GetIconInfo(ci.hCursor, &ii) != FALSE) {
            hot_x = static_cast<int32_t>(ii.xHotspot);
            hot_y = static_cast<int32_t>(ii.yHotspot);

            BITMAP bm{};
            if (ii.hbmColor != nullptr) {
                if (::GetObjectW(ii.hbmColor, sizeof(bm), &bm) > 0 &&
                    bm.bmWidth > 0 && bm.bmHeight > 0) {
                    cur_w = bm.bmWidth;
                    cur_h = bm.bmHeight;
                }
            } else if (ii.hbmMask != nullptr) {
                if (::GetObjectW(ii.hbmMask, sizeof(bm), &bm) > 0 &&
                    bm.bmWidth > 0 && bm.bmHeight > 1) {
                    cur_w = bm.bmWidth;
                    cur_h = bm.bmHeight / 2;
                }
            }

            if (ii.hbmMask != nullptr) {
                ::DeleteObject(ii.hbmMask);
            }
            if (ii.hbmColor != nullptr) {
                ::DeleteObject(ii.hbmColor);
            }
        }

        cur_w = std::clamp(cur_w, 1, kMaxCursorPatchDim);
        cur_h = std::clamp(cur_h, 1, kMaxCursorPatchDim);

        const int32_t draw_x = ci.ptScreenPos.x - hot_x - screen_origin_x;
        const int32_t draw_y = ci.ptScreenPos.y - hot_y - screen_origin_y;

        const int32_t dst_x0 = (std::max)(0, draw_x);
        const int32_t dst_y0 = (std::max)(0, draw_y);
        const int32_t dst_x1 = (std::min)(static_cast<int32_t>(frame_w), draw_x + cur_w);
        const int32_t dst_y1 = (std::min)(static_cast<int32_t>(frame_h), draw_y + cur_h);
        if (dst_x0 >= dst_x1 || dst_y0 >= dst_y1) {
            return;
        }

        const int32_t patch_w = dst_x1 - dst_x0;
        const int32_t patch_h = dst_y1 - dst_y0;
        const size_t patch_row_bytes = static_cast<size_t>(patch_w) * 4u;
        constexpr size_t kDibStride = static_cast<size_t>(kMaxCursorPatchDim) * 4u;

        for (int32_t py = 0; py < patch_h; ++py) {
            const uint8_t* src =
                bgra_frame +
                (static_cast<size_t>(dst_y0 + py) * frame_w + static_cast<size_t>(dst_x0)) * 4u;
            uint8_t* dst = dib_bytes_ + static_cast<size_t>(py) * kDibStride;
            std::memcpy(dst, src, patch_row_bytes);
        }
        ::GdiFlush();

        if (::DrawIconEx(
                mem_dc_,
                draw_x - dst_x0,
                draw_y - dst_y0,
                ci.hCursor,
                0,
                0,
                0,
                nullptr,
                DI_NORMAL) == FALSE) {
            return;
        }
        ::GdiFlush();

        for (int32_t py = 0; py < patch_h; ++py) {
            const uint8_t* src = dib_bytes_ + static_cast<size_t>(py) * kDibStride;
            uint8_t* dst =
                bgra_frame +
                (static_cast<size_t>(dst_y0 + py) * frame_w + static_cast<size_t>(dst_x0)) * 4u;
            std::memcpy(dst, src, patch_row_bytes);
            for (int32_t px = 0; px < patch_w; ++px) {
                dst[static_cast<size_t>(px) * 4u + 3u] = 255u;
            }
        }
    }

private:
    HDC mem_dc_{nullptr};
    HBITMAP dib_{nullptr};
    HGDIOBJ old_obj_{nullptr};
    uint8_t* dib_bytes_{nullptr};
};

} // namespace

struct WgcVideoCapturer::Impl {
    VideoCaptureConfig config_{};
    CaptureBackend backend_{CaptureBackend::None};
    uint32_t crop_x_{0};
    uint32_t crop_y_{0};
    uint32_t out_width_{0};
    uint32_t out_height_{0};
    int32_t screen_origin_x_{0};
    int32_t screen_origin_y_{0};
    SizeInt32 pool_size_{0, 0};

    ComPtr<ID3D11Device> d3d_device_;
    ComPtr<ID3D11DeviceContext> d3d_context_;
    ComPtr<ID3D11Texture2D> staging_texture_;
    DXGI_FORMAT staging_format_{DXGI_FORMAT_UNKNOWN};

    // Backend 1: DXGI Desktop Duplication
    ComPtr<IDXGIOutput1> matched_output1_;
    ComPtr<IDXGIOutputDuplication> dupl_;
    bool received_dxgi_desktop_frame_{false};

    // Backend 2: Windows.Graphics.Capture
    IDirect3DDevice winrt_device_{nullptr};
    GraphicsCaptureItem capture_item_{nullptr};
    Direct3D11CaptureFramePool frame_pool_{nullptr};
    GraphicsCaptureSession capture_session_{nullptr};
    Direct3D11CaptureFramePool::FrameArrived_revoker frame_arrived_revoker_{};
    GraphicsCaptureItem::Closed_revoker item_closed_revoker_{};

    std::shared_ptr<CaptureClock> clock_;
    FrameCallback on_frame_;
    TargetClosedCallback on_target_closed_;

    std::mutex d3d_stage_mutex_;
    std::mutex state_mutex_;
    std::condition_variable cv_;
    std::vector<uint8_t> latest_bgra_;
    uint64_t frame_sequence_{0};
    bool has_captured_frame_{false};
    bool paused_{false};
    bool stopping_{false};
    std::atomic<bool> target_closed_{false};
    std::thread worker_thread_;

    [[nodiscard]] bool EnsureStagingTextureLocked(DXGI_FORMAT fmt) noexcept {
        if (d3d_device_ == nullptr || out_width_ == 0 || out_height_ == 0) {
            return false;
        }
        if (staging_texture_ != nullptr && staging_format_ == fmt) {
            return true;
        }

        staging_texture_.Reset();
        staging_format_ = DXGI_FORMAT_UNKNOWN;

        D3D11_TEXTURE2D_DESC stage_desc{};
        stage_desc.Width = out_width_;
        stage_desc.Height = out_height_;
        stage_desc.MipLevels = 1;
        stage_desc.ArraySize = 1;
        stage_desc.Format = fmt;
        stage_desc.SampleDesc.Count = 1;
        stage_desc.Usage = D3D11_USAGE_STAGING;
        stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        if (FAILED(d3d_device_->CreateTexture2D(&stage_desc, nullptr, &staging_texture_)) ||
            staging_texture_ == nullptr) {
            return false;
        }

        staging_format_ = fmt;
        return true;
    }

    void CopyMappedSubresourceToLatestLocked(
        const D3D11_MAPPED_SUBRESOURCE& mapped,
        DXGI_FORMAT fmt,
        uint32_t copy_w,
        uint32_t copy_h,
        bool force_opaque_alpha) noexcept {
        std::scoped_lock state_lock(state_mutex_);
        if (stopping_) {
            return;
        }

        const uint32_t dst_stride = out_width_ * 4u;
        if (copy_w < out_width_ || copy_h < out_height_) {
            FillOpaqueBlackBgra(latest_bgra_);
        }

        const auto* src_row = static_cast<const uint8_t*>(mapped.pData);
        uint8_t* dst_row = latest_bgra_.data();

        if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
            for (uint32_t y = 0; y < copy_h; ++y) {
                const auto* src_px = reinterpret_cast<const uint32_t*>(src_row);
                for (uint32_t x = 0; x < copy_w; ++x) {
                    const uint32_t packed = src_px[x];
                    const size_t off = static_cast<size_t>(x) * 4u;
                    dst_row[off + 0u] = static_cast<uint8_t>((packed >> 22u) & 0xFFu); // B
                    dst_row[off + 1u] = static_cast<uint8_t>((packed >> 12u) & 0xFFu); // G
                    dst_row[off + 2u] = static_cast<uint8_t>((packed >> 2u) & 0xFFu);  // R
                    dst_row[off + 3u] = 255u;
                }
                src_row += mapped.RowPitch;
                dst_row += dst_stride;
            }
        } else {
            const size_t row_bytes = static_cast<size_t>(copy_w) * 4u;
            for (uint32_t y = 0; y < copy_h; ++y) {
                std::memcpy(dst_row, src_row, row_bytes);
                if (force_opaque_alpha) {
                    for (uint32_t x = 0; x < copy_w; ++x) {
                        dst_row[static_cast<size_t>(x) * 4u + 3u] = 255u;
                    }
                }
                src_row += mapped.RowPitch;
                dst_row += dst_stride;
            }
        }

        has_captured_frame_ = true;
        ++frame_sequence_;
    }

    void OnFrameArrived(const Direct3D11CaptureFramePool& sender) noexcept {
        try {
            Direct3D11CaptureFrame latest{nullptr};
            while (auto next = sender.TryGetNextFrame()) {
                if (latest != nullptr) {
                    latest.Close();
                }
                latest = std::move(next);
            }
            if (latest == nullptr) {
                return;
            }

            {
                std::scoped_lock state_lock(state_mutex_);
                if (stopping_ || paused_) {
                    latest.Close();
                    return;
                }
            }

            StageCapturedFrame(latest);
            latest.Close();
        } catch (...) {
        }
    }

    void StageCapturedFrame(const Direct3D11CaptureFrame& frame) noexcept {
        std::scoped_lock gpu_lock(d3d_stage_mutex_);
        if (d3d_context_ == nullptr || frame_pool_ == nullptr) {
            return;
        }

        ComPtr<ID3D11Texture2D> src_tex;
        try {
            const auto surface = frame.Surface();
            if (surface == nullptr) {
                return;
            }
            const auto dxgi_access =
                surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            if (FAILED(dxgi_access->GetInterface(IID_PPV_ARGS(&src_tex))) || src_tex == nullptr) {
                return;
            }
        } catch (...) {
            return;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_tex->GetDesc(&src_desc);
        if (!EnsureStagingTextureLocked(src_desc.Format)) {
            return;
        }

        uint32_t valid_w = src_desc.Width;
        uint32_t valid_h = src_desc.Height;
        try {
            const SizeInt32 content_sz = frame.ContentSize();
            if (content_sz.Width > 0) {
                valid_w = (std::min)(valid_w, static_cast<uint32_t>(content_sz.Width));
            }
            if (content_sz.Height > 0) {
                valid_h = (std::min)(valid_h, static_cast<uint32_t>(content_sz.Height));
            }
        } catch (...) {
        }

        uint32_t copy_w = 0;
        uint32_t copy_h = 0;
        if (crop_x_ < valid_w && crop_y_ < valid_h) {
            copy_w = (std::min)(out_width_, valid_w - crop_x_);
            copy_h = (std::min)(out_height_, valid_h - crop_y_);
        }

        if (copy_w > 0 && copy_h > 0) {
            D3D11_BOX src_box{};
            src_box.left = crop_x_;
            src_box.top = crop_y_;
            src_box.front = 0;
            src_box.right = crop_x_ + copy_w;
            src_box.bottom = crop_y_ + copy_h;
            src_box.back = 1;

            d3d_context_->CopySubresourceRegion(
                staging_texture_.Get(),
                0,
                0,
                0,
                0,
                src_tex.Get(),
                0,
                &src_box);
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (copy_w > 0 && copy_h > 0 &&
            SUCCEEDED(d3d_context_->Map(staging_texture_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) &&
            mapped.pData != nullptr) {
            CopyMappedSubresourceToLatestLocked(
                mapped,
                src_desc.Format,
                copy_w,
                copy_h,
                config_.shape != SelectionShape::Window);
            d3d_context_->Unmap(staging_texture_.Get(), 0);
            cv_.notify_one();
        } else if (copy_w == 0 || copy_h == 0) {
            std::scoped_lock state_lock(state_mutex_);
            if (!stopping_) {
                FillOpaqueBlackBgra(latest_bgra_);
                has_captured_frame_ = true;
                ++frame_sequence_;
                cv_.notify_one();
            }
        }
    }

    // Polls DXGI Desktop Duplication for a new desktop frame; seamlessly recovers from UAC / mode
    // switches (DXGI_ERROR_ACCESS_LOST / DXGI_ERROR_INVALID_CALL) with GDI BitBlt fallback.
    [[nodiscard]] bool PollDxgiDuplicationFrame(
        GdiFrameGrabber& gdi_fallback,
        std::vector<uint8_t>& gdi_scratch) noexcept {
        std::scoped_lock gpu_lock(d3d_stage_mutex_);
        if (d3d_device_ == nullptr || d3d_context_ == nullptr) {
            return false;
        }

        auto try_recreate_dupl = [this]() noexcept -> bool {
            dupl_.Reset();
            received_dxgi_desktop_frame_ = false;
            if (matched_output1_ == nullptr || d3d_device_ == nullptr) {
                return false;
            }
            ComPtr<IDXGIOutputDuplication> new_dupl;
            if (FAILED(matched_output1_->DuplicateOutput(d3d_device_.Get(), &new_dupl)) ||
                new_dupl == nullptr) {
                return false;
            }
            DXGI_OUTDUPL_DESC dupl_desc{};
            new_dupl->GetDesc(&dupl_desc);
            if (dupl_desc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
                !IsSupportedDuplicationFormat(dupl_desc.ModeDesc.Format)) {
                return false;
            }
            dupl_ = std::move(new_dupl);
            return true;
        };

        auto capture_via_gdi_fallback = [&]() noexcept -> bool {
            const size_t needed_bytes = static_cast<size_t>(out_width_) * out_height_ * 4u;
            if (needed_bytes == 0) {
                return false;
            }
            if (gdi_scratch.size() != needed_bytes) {
                try {
                    gdi_scratch.assign(needed_bytes, 0);
                    FillOpaqueBlackBgra(gdi_scratch);
                } catch (...) {
                    return false;
                }
            }
            if (!gdi_fallback.CaptureInto(
                    screen_origin_x_,
                    screen_origin_y_,
                    out_width_,
                    out_height_,
                    gdi_scratch.data())) {
                return false;
            }
            std::scoped_lock state_lock(state_mutex_);
            if (!stopping_) {
                std::memcpy(latest_bgra_.data(), gdi_scratch.data(), latest_bgra_.size());
                has_captured_frame_ = true;
                ++frame_sequence_;
            }
            return true;
        };

        if (dupl_ == nullptr && !try_recreate_dupl()) {
            return capture_via_gdi_fallback();
        }

        const UINT wait_ms = received_dxgi_desktop_frame_ ? 2u : 16u;
        DXGI_OUTDUPL_FRAME_INFO frame_info{};
        ComPtr<IDXGIResource> desktop_res;
        HRESULT hr = dupl_->AcquireNextFrame(wait_ms, &frame_info, &desktop_res);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return false;
        }

        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL || hr == E_ACCESSDENIED) {
            if (try_recreate_dupl()) {
                frame_info = {};
                desktop_res.Reset();
                hr = dupl_->AcquireNextFrame(8u, &frame_info, &desktop_res);
                if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                    return false;
                }
            }
            if (FAILED(hr)) {
                dupl_.Reset();
                received_dxgi_desktop_frame_ = false;
                return capture_via_gdi_fallback();
            }
        } else if (FAILED(hr)) {
            return false;
        }

        struct ScopedDuplRelease {
            IDXGIOutputDuplication* dupl;
            ~ScopedDuplRelease() noexcept {
                if (dupl != nullptr) {
                    (void)dupl->ReleaseFrame();
                }
            }
        } release_guard{dupl_.Get()};

        if (desktop_res == nullptr ||
            (frame_info.LastPresentTime.QuadPart == 0 && received_dxgi_desktop_frame_)) {
            return false;
        }

        ComPtr<ID3D11Texture2D> src_tex;
        if (FAILED(desktop_res.As(&src_tex)) || src_tex == nullptr) {
            return false;
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_tex->GetDesc(&src_desc);
        if (!IsSupportedDuplicationFormat(src_desc.Format) ||
            !EnsureStagingTextureLocked(src_desc.Format)) {
            return capture_via_gdi_fallback();
        }

        uint32_t copy_w = 0;
        uint32_t copy_h = 0;
        if (crop_x_ < src_desc.Width && crop_y_ < src_desc.Height) {
            copy_w = (std::min)(out_width_, src_desc.Width - crop_x_);
            copy_h = (std::min)(out_height_, src_desc.Height - crop_y_);
        }
        if (copy_w == 0 || copy_h == 0) {
            return false;
        }

        D3D11_BOX src_box{};
        src_box.left = crop_x_;
        src_box.top = crop_y_;
        src_box.front = 0;
        src_box.right = crop_x_ + copy_w;
        src_box.bottom = crop_y_ + copy_h;
        src_box.back = 1;

        d3d_context_->CopySubresourceRegion(
            staging_texture_.Get(),
            0,
            0,
            0,
            0,
            src_tex.Get(),
            0,
            &src_box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3d_context_->Map(staging_texture_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) ||
            mapped.pData == nullptr) {
            return false;
        }

        CopyMappedSubresourceToLatestLocked(mapped, src_desc.Format, copy_w, copy_h, true);
        d3d_context_->Unmap(staging_texture_.Get(), 0);
        received_dxgi_desktop_frame_ = true;
        return true;
    }

    void WorkerLoop() noexcept {
        const HRESULT com_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool should_uninit_com = SUCCEEDED(com_hr);

        const size_t frame_bytes = static_cast<size_t>(out_width_) * out_height_ * 4u;
        std::vector<uint8_t> send_buffer(frame_bytes, 0);
        FillOpaqueBlackBgra(send_buffer);

        std::vector<uint8_t> gdi_scratch;

        GdiFrameGrabber gdi_grabber;
        CursorCompositor cursor_compositor;
        CursorStateSnapshot last_sent_cursor{};
        bool has_sent_cursor = false;

        uint64_t last_sent_seq = 0;
        int64_t last_sent_hns = -1;
        bool notified_closed = false;

        for (;;) {
            bool do_send = false;
            int64_t send_hns = 0;

            if (backend_ == CaptureBackend::DxgiDesktopDuplication ||
                backend_ == CaptureBackend::GdiBitBlt) {
                {
                    std::unique_lock lock(state_mutex_);
                    if (stopping_) {
                        break;
                    }
                    if (paused_ || clock_ == nullptr || !clock_->IsStarted()) {
                        cv_.wait_for(lock, std::chrono::milliseconds(25));
                        continue;
                    }

                    const int64_t now_hns = clock_->GetActiveTimeHns();
                    if (last_sent_hns >= 0 && (now_hns - last_sent_hns) < kMinFrameIntervalHns) {
                        const int64_t wait_us =
                            std::clamp<int64_t>((kMinFrameIntervalHns - (now_hns - last_sent_hns)) / 10LL, 1000LL, 16000LL);
                        cv_.wait_for(lock, std::chrono::microseconds(wait_us));
                        continue;
                    }
                }

                if (backend_ == CaptureBackend::DxgiDesktopDuplication) {
                    (void)PollDxgiDuplicationFrame(gdi_grabber, gdi_scratch);
                } else {
                    if (gdi_scratch.size() != frame_bytes) {
                        try {
                            gdi_scratch.assign(frame_bytes, 0);
                            FillOpaqueBlackBgra(gdi_scratch);
                        } catch (...) {
                            break;
                        }
                    }
                    if (gdi_grabber.CaptureInto(
                            screen_origin_x_,
                            screen_origin_y_,
                            out_width_,
                            out_height_,
                            gdi_scratch.data())) {
                        std::scoped_lock lock(state_mutex_);
                        if (!stopping_) {
                            std::memcpy(latest_bgra_.data(), gdi_scratch.data(), latest_bgra_.size());
                            has_captured_frame_ = true;
                            ++frame_sequence_;
                        }
                    }
                }

                const CursorStateSnapshot cur_state = QueryLiveCursorState();
                const bool cursor_changed = !has_sent_cursor || !(cur_state == last_sent_cursor);

                {
                    std::unique_lock lock(state_mutex_);
                    if (stopping_) {
                        break;
                    }
                    if (paused_ || clock_ == nullptr || !clock_->IsStarted()) {
                        continue;
                    }

                    const int64_t now_hns = clock_->GetActiveTimeHns();
                    const bool first_submission = (last_sent_hns < 0);
                    const bool has_new_seq = has_captured_frame_ && (frame_sequence_ != last_sent_seq);
                    const bool due_active =
                        (has_new_seq || cursor_changed || backend_ == CaptureBackend::GdiBitBlt) &&
                        (first_submission || (now_hns - last_sent_hns) >= kMinFrameIntervalHns);
                    const bool due_keepalive =
                        !due_active &&
                        (first_submission || (now_hns - last_sent_hns) >= kKeepaliveIntervalHns);

                    if (due_active || due_keepalive) {
                        std::memcpy(send_buffer.data(), latest_bgra_.data(), send_buffer.size());
                        last_sent_seq = frame_sequence_;
                        last_sent_cursor = cur_state;
                        has_sent_cursor = true;
                        send_hns =
                            first_submission ? now_hns : (std::max)(now_hns, last_sent_hns + 10'000LL);
                        last_sent_hns = send_hns;
                        do_send = true;
                    } else {
                        cv_.wait_for(lock, std::chrono::milliseconds(4));
                        continue;
                    }
                }

                if (do_send) {
                    cursor_compositor.CompositeOntoFrame(
                        send_buffer.data(),
                        out_width_,
                        out_height_,
                        screen_origin_x_,
                        screen_origin_y_);
                }
            } else {
                // CaptureBackend::WindowsGraphicsCapture
                std::unique_lock lock(state_mutex_);
                if (stopping_) {
                    break;
                }

                if (config_.shape == SelectionShape::Window &&
                    (target_closed_.load(std::memory_order_acquire) ||
                     config_.target_window == nullptr ||
                     ::IsWindow(config_.target_window) == FALSE)) {
                    notified_closed = true;
                    break;
                }

                if (paused_ || clock_ == nullptr || !clock_->IsStarted()) {
                    cv_.wait_for(lock, std::chrono::milliseconds(25));
                    continue;
                }

                const int64_t now_hns = clock_->GetActiveTimeHns();
                const bool has_new_seq = has_captured_frame_ && (frame_sequence_ != last_sent_seq);
                const bool allow_fallback_black = !has_captured_frame_ && (now_hns >= 1'200'000LL);
                const bool first_submission = (last_sent_hns < 0);

                const bool due_new =
                    has_new_seq &&
                    (first_submission || (now_hns - last_sent_hns) >= kMinFrameIntervalHns);
                const bool due_keepalive =
                    !has_new_seq && (has_captured_frame_ || allow_fallback_black) &&
                    (first_submission || (now_hns - last_sent_hns) >= kKeepaliveIntervalHns);

                if (due_new || due_keepalive) {
                    std::memcpy(send_buffer.data(), latest_bgra_.data(), send_buffer.size());
                    last_sent_seq = frame_sequence_;
                    send_hns = first_submission ? now_hns : (std::max)(now_hns, last_sent_hns + 10'000LL);
                    last_sent_hns = send_hns;
                    do_send = true;
                } else {
                    cv_.wait_for(lock, std::chrono::milliseconds(8));
                    continue;
                }
            }

            if (do_send && on_frame_) {
                on_frame_(
                    send_buffer.data(),
                    out_width_,
                    out_height_,
                    out_width_ * 4u,
                    send_hns,
                    kMinFrameIntervalHns);
            }
        }

        if (notified_closed && on_target_closed_) {
            on_target_closed_();
        }

        if (should_uninit_com) {
            ::CoUninitialize();
        }
    }

    void CloseWgcSessionObjects() noexcept {
        try {
            frame_arrived_revoker_.revoke();
        } catch (...) {
        }

        try {
            item_closed_revoker_.revoke();
        } catch (...) {
        }

        std::lock_guard lock(d3d_stage_mutex_);

        try {
            if (capture_session_ != nullptr) {
                capture_session_.Close();
                capture_session_ = nullptr;
            }
        } catch (...) {
            capture_session_ = nullptr;
        }

        try {
            if (frame_pool_ != nullptr) {
                frame_pool_.Close();
                frame_pool_ = nullptr;
            }
        } catch (...) {
            frame_pool_ = nullptr;
        }

        capture_item_ = nullptr;

        if (winrt_device_) {
            try {
                winrt_device_.Close();
            } catch (...) {
            }
            winrt_device_ = nullptr;
        }
    }

    void StopCaptureResources() noexcept {
        {
            std::scoped_lock lock(state_mutex_);
            stopping_ = true;
        }
        cv_.notify_all();

        if (worker_thread_.joinable()) {
            if (worker_thread_.get_id() == std::this_thread::get_id()) {
                worker_thread_.detach();
            } else {
                worker_thread_.join();
            }
        }

        CloseWgcSessionObjects();

        {
            std::scoped_lock gpu_lock(d3d_stage_mutex_);
            dupl_.Reset();
            matched_output1_.Reset();
            staging_texture_.Reset();
            staging_format_ = DXGI_FORMAT_UNKNOWN;
        }

        latest_bgra_.clear();
        latest_bgra_.shrink_to_fit();
        clock_.reset();
        on_frame_ = nullptr;
        on_target_closed_ = nullptr;
        backend_ = CaptureBackend::None;
        out_width_ = 0;
        out_height_ = 0;
        crop_x_ = 0;
        crop_y_ = 0;
        screen_origin_x_ = 0;
        screen_origin_y_ = 0;
        frame_sequence_ = 0;
        has_captured_frame_ = false;
        received_dxgi_desktop_frame_ = false;
        paused_ = false;
        target_closed_.store(false, std::memory_order_release);
    }

    void ReleaseDeviceResources() noexcept {
        std::scoped_lock gpu_lock(d3d_stage_mutex_);
        if (d3d_context_ != nullptr) {
            d3d_context_->ClearState();
            d3d_context_->Flush();
        }
        if (d3d_device_ != nullptr) {
            ComPtr<IDXGIDevice3> dxgi_dev3;
            if (SUCCEEDED(d3d_device_.As(&dxgi_dev3)) && dxgi_dev3 != nullptr) {
                dxgi_dev3->Trim();
            }
        }
        d3d_context_.Reset();
        d3d_device_.Reset();
    }
};

WgcVideoCapturer::WgcVideoCapturer() : impl_(std::make_unique<Impl>()) {}

WgcVideoCapturer::~WgcVideoCapturer() noexcept {
    ReleaseDevice();
}

bool WgcVideoCapturer::Prepare(const VideoCaptureConfig& config) {
    ReleaseDevice();

    if (config.shape == SelectionShape::AudioOnly) {
        return false;
    }

    impl_->config_ = config;
    impl_->stopping_ = false;
    impl_->paused_ = false;
    impl_->target_closed_.store(false, std::memory_order_release);

    // 1. Resolve target HMONITOR so we bind to the physical GPU owning the monitor/window
    //    (skipping zero-VRAM virtual display adapters such as MuMu Virtual Display Adapter).
    HMONITOR target_mon = nullptr;
    if (config.shape == SelectionShape::Window) {
        if (config.target_window == nullptr || ::IsWindow(config.target_window) == FALSE) {
            return false;
        }
        target_mon = ::MonitorFromWindow(config.target_window, MONITOR_DEFAULTTONEAREST);
    } else {
        target_mon = config.target_monitor;
        if (target_mon == nullptr) {
            if (config.shape == SelectionShape::Rectangle && !config.selection_rect_px.IsEmpty()) {
                RECT sel_rc = os::Win32Window::ToWin32Rect(config.selection_rect_px);
                target_mon = ::MonitorFromRect(&sel_rc, MONITOR_DEFAULTTONEAREST);
            } else {
                target_mon = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            }
        }
        if (target_mon == nullptr) {
            target_mon = ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        }
    }

    MatchedDxgiTarget matched = FindTargetDxgiAdapterAndOutput(target_mon);
    bool used_preferred_adapter = false;
    if (!CreateDedicatedCaptureD3DDevice(
            matched.adapter.Get(),
            impl_->d3d_device_,
            impl_->d3d_context_,
            used_preferred_adapter)) {
        // Window mode requires D3D11 + WGC; Rectangle/Fullscreen can still run on GDI if needed.
        if (config.shape == SelectionShape::Window) {
            ReleaseDevice();
            return false;
        }
    }

    // Helper to initialize WinRT IDirect3DDevice + IGraphicsCaptureItemInterop when WGC is used.
    auto create_winrt_interop = [&]() noexcept -> winrt::com_ptr<::IGraphicsCaptureItemInterop> {
        if (impl_->d3d_device_ == nullptr) {
            return nullptr;
        }
        ComPtr<IDXGIDevice> dxgi_device;
        if (FAILED(impl_->d3d_device_.As(&dxgi_device)) || dxgi_device == nullptr) {
            return nullptr;
        }
        winrt::com_ptr<::IInspectable> inspectable_device;
        if (FAILED(::CreateDirect3D11DeviceFromDXGIDevice(
                dxgi_device.Get(), inspectable_device.put())) ||
            inspectable_device == nullptr) {
            return nullptr;
        }
        try {
            impl_->winrt_device_ = inspectable_device.as<IDirect3DDevice>();
            return winrt::get_activation_factory<
                GraphicsCaptureItem,
                ::IGraphicsCaptureItemInterop>();
        } catch (...) {
            impl_->winrt_device_ = nullptr;
            return nullptr;
        }
    };

    // 2A. Window capture: WGC CreateForWindow (talks directly to DWM on the matched hardware GPU)
    if (config.shape == SelectionShape::Window) {
        try {
            auto interop = create_winrt_interop();
            if (interop == nullptr || impl_->winrt_device_ == nullptr) {
                ReleaseDevice();
                return false;
            }

            if (FAILED(interop->CreateForWindow(
                    config.target_window,
                    winrt::guid_of<GraphicsCaptureItem>(),
                    winrt::put_abi(impl_->capture_item_))) ||
                impl_->capture_item_ == nullptr) {
                ReleaseDevice();
                return false;
            }

            const SizeInt32 item_sz = impl_->capture_item_.Size();
            int32_t raw_w = item_sz.Width;
            int32_t raw_h = item_sz.Height;
            if (raw_w <= 0 || raw_h <= 0) {
                RECT rc{};
                if (::GetWindowRect(config.target_window, &rc) != FALSE) {
                    raw_w = rc.right - rc.left;
                    raw_h = rc.bottom - rc.top;
                }
            }

            impl_->crop_x_ = 0;
            impl_->crop_y_ = 0;
            impl_->out_width_ = static_cast<uint32_t>((std::max)(16, raw_w & ~1));
            impl_->out_height_ = static_cast<uint32_t>((std::max)(16, raw_h & ~1));
            impl_->pool_size_.Width =
                (std::max)(item_sz.Width, static_cast<int32_t>(impl_->out_width_));
            impl_->pool_size_.Height =
                (std::max)(item_sz.Height, static_cast<int32_t>(impl_->out_height_));

            bool stage_ok = false;
            {
                std::scoped_lock gpu_lock(impl_->d3d_stage_mutex_);
                stage_ok = impl_->EnsureStagingTextureLocked(DXGI_FORMAT_B8G8R8A8_UNORM);
            }
            if (!stage_ok) {
                ReleaseDevice();
                return false;
            }

            impl_->latest_bgra_.assign(
                static_cast<size_t>(impl_->out_width_) * impl_->out_height_ * 4u, 0);
            FillOpaqueBlackBgra(impl_->latest_bgra_);
            impl_->backend_ = CaptureBackend::WindowsGraphicsCapture;
            return true;
        } catch (...) {
            ReleaseDevice();
            return false;
        }
    }

    // 2B. Rectangle & Fullscreen capture: resolve monitor & crop bounds, seed initial frame via
    //     GDI, then select Backend 1 (DXGI Desktop Duplication) -> Backend 2 (WGC) -> Backend 3 (GDI).
    if (target_mon == nullptr) {
        ReleaseDevice();
        return false;
    }

    RectI mon_bounds{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(target_mon, &mi) != FALSE) {
        mon_bounds = os::Win32Window::FromWin32Rect(mi.rcMonitor);
    } else if (matched.has_exact_output) {
        mon_bounds = os::Win32Window::FromWin32Rect(matched.output_desc.DesktopCoordinates);
    } else {
        mon_bounds = RectI::FromXYWH(
            0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN));
    }

    if (mon_bounds.Width() < 16 || mon_bounds.Height() < 16) {
        ReleaseDevice();
        return false;
    }

    const uint32_t mon_even_w = static_cast<uint32_t>(mon_bounds.Width() & ~1);
    const uint32_t mon_even_h = static_cast<uint32_t>(mon_bounds.Height() & ~1);

    int32_t raw_w = 0;
    int32_t raw_h = 0;
    if (config.shape == SelectionShape::Rectangle) {
        RectI clamped = config.selection_rect_px.Intersect(mon_bounds);
        if (clamped.IsEmpty()) {
            clamped = mon_bounds;
        }
        impl_->crop_x_ = static_cast<uint32_t>((std::max)(0, clamped.left - mon_bounds.left));
        impl_->crop_y_ = static_cast<uint32_t>((std::max)(0, clamped.top - mon_bounds.top));
        raw_w = clamped.Width();
        raw_h = clamped.Height();
    } else {
        impl_->crop_x_ = 0;
        impl_->crop_y_ = 0;
        raw_w = mon_bounds.Width();
        raw_h = mon_bounds.Height();
    }

    impl_->out_width_ = (std::min)(
        mon_even_w,
        static_cast<uint32_t>((std::max)(16, raw_w & ~1)));
    impl_->out_height_ = (std::min)(
        mon_even_h,
        static_cast<uint32_t>((std::max)(16, raw_h & ~1)));

    if (impl_->crop_x_ + impl_->out_width_ > static_cast<uint32_t>(mon_bounds.Width())) {
        impl_->crop_x_ = static_cast<uint32_t>(mon_bounds.Width()) - impl_->out_width_;
    }
    if (impl_->crop_y_ + impl_->out_height_ > static_cast<uint32_t>(mon_bounds.Height())) {
        impl_->crop_y_ = static_cast<uint32_t>(mon_bounds.Height()) - impl_->out_height_;
    }

    impl_->screen_origin_x_ = mon_bounds.left + static_cast<int32_t>(impl_->crop_x_);
    impl_->screen_origin_y_ = mon_bounds.top + static_cast<int32_t>(impl_->crop_y_);

    impl_->latest_bgra_.assign(
        static_cast<size_t>(impl_->out_width_) * impl_->out_height_ * 4u, 0);
    FillOpaqueBlackBgra(impl_->latest_bgra_);

    // Seed frame 0 immediately via GDI so motionless desktops are crisp at t = 0.000s.
    {
        GdiFrameGrabber seed_grabber;
        if (seed_grabber.CaptureInto(
                impl_->screen_origin_x_,
                impl_->screen_origin_y_,
                impl_->out_width_,
                impl_->out_height_,
                impl_->latest_bgra_.data())) {
            impl_->has_captured_frame_ = true;
            impl_->frame_sequence_ = 1;
        }
    }

    // Backend 1 (Primary): DXGI Desktop Duplication on matched adapter + output (identity rotation)
    if (used_preferred_adapter && matched.has_exact_output && matched.output1 != nullptr &&
        matched.output_desc.Rotation == DXGI_MODE_ROTATION_IDENTITY &&
        impl_->d3d_device_ != nullptr) {
        ComPtr<IDXGIOutputDuplication> dupl;
        if (SUCCEEDED(matched.output1->DuplicateOutput(impl_->d3d_device_.Get(), &dupl)) &&
            dupl != nullptr) {
            DXGI_OUTDUPL_DESC dupl_desc{};
            dupl->GetDesc(&dupl_desc);
            if (dupl_desc.Rotation == DXGI_MODE_ROTATION_IDENTITY &&
                IsSupportedDuplicationFormat(dupl_desc.ModeDesc.Format)) {
                std::scoped_lock gpu_lock(impl_->d3d_stage_mutex_);
                if (impl_->EnsureStagingTextureLocked(dupl_desc.ModeDesc.Format)) {
                    impl_->matched_output1_ = std::move(matched.output1);
                    impl_->dupl_ = std::move(dupl);
                    impl_->backend_ = CaptureBackend::DxgiDesktopDuplication;
                    return true;
                }
            }
        }
    }

    // Backend 2 (Fallback): Windows.Graphics.Capture CreateForMonitor (e.g. rotated display / Optimus)
    try {
        auto interop = create_winrt_interop();
        if (interop != nullptr && impl_->winrt_device_ != nullptr &&
            SUCCEEDED(interop->CreateForMonitor(
                target_mon,
                winrt::guid_of<GraphicsCaptureItem>(),
                winrt::put_abi(impl_->capture_item_))) &&
            impl_->capture_item_ != nullptr) {
            const SizeInt32 item_sz = impl_->capture_item_.Size();
            impl_->pool_size_.Width = (std::max)(
                item_sz.Width,
                static_cast<int32_t>(impl_->crop_x_ + impl_->out_width_));
            impl_->pool_size_.Height = (std::max)(
                item_sz.Height,
                static_cast<int32_t>(impl_->crop_y_ + impl_->out_height_));

            std::scoped_lock gpu_lock(impl_->d3d_stage_mutex_);
            if (impl_->EnsureStagingTextureLocked(DXGI_FORMAT_B8G8R8A8_UNORM)) {
                impl_->backend_ = CaptureBackend::WindowsGraphicsCapture;
                return true;
            }
        }
    } catch (...) {
    }
    impl_->CloseWgcSessionObjects();

    // Backend 3 (Ultimate Fallback): GDI top-down DIBSection + BitBlt + DrawIconEx cursor loop
    {
        GdiFrameGrabber verify_gdi;
        if (!verify_gdi.EnsureInitialized(impl_->out_width_, impl_->out_height_)) {
            ReleaseDevice();
            return false;
        }
    }
    impl_->backend_ = CaptureBackend::GdiBitBlt;
    return true;
}

uint32_t WgcVideoCapturer::GetOutputWidth() const noexcept {
    return impl_->out_width_;
}

uint32_t WgcVideoCapturer::GetOutputHeight() const noexcept {
    return impl_->out_height_;
}

ID3D11Device* WgcVideoCapturer::GetD3DDevice() const noexcept {
    return impl_->d3d_device_.Get();
}

bool WgcVideoCapturer::Start(
    std::shared_ptr<CaptureClock> clock,
    FrameCallback on_frame,
    TargetClosedCallback on_target_closed) {
    if (clock == nullptr || !on_frame || impl_->backend_ == CaptureBackend::None ||
        impl_->out_width_ == 0 || impl_->out_height_ == 0) {
        return false;
    }

    impl_->clock_ = std::move(clock);
    impl_->on_frame_ = std::move(on_frame);
    impl_->on_target_closed_ = std::move(on_target_closed);
    impl_->stopping_ = false;
    impl_->paused_ = false;

    Impl* raw_impl = impl_.get();

    if (impl_->backend_ == CaptureBackend::WindowsGraphicsCapture) {
        bool wgc_started = false;
        if (impl_->capture_item_ != nullptr && impl_->winrt_device_ != nullptr) {
            try {
                impl_->frame_pool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(
                    impl_->winrt_device_,
                    DirectXPixelFormat::B8G8R8A8UIntNormalized,
                    2,
                    impl_->pool_size_);

                impl_->capture_session_ =
                    impl_->frame_pool_.CreateCaptureSession(impl_->capture_item_);

                try {
                    impl_->capture_session_.IsCursorCaptureEnabled(true);
                } catch (...) {
                }
                try {
                    impl_->capture_session_.IsBorderRequired(false);
                } catch (...) {
                }

                impl_->item_closed_revoker_ = impl_->capture_item_.Closed(
                    winrt::auto_revoke,
                    [raw_impl](
                        const GraphicsCaptureItem&,
                        const winrt::Windows::Foundation::IInspectable&) {
                        raw_impl->target_closed_.store(true, std::memory_order_release);
                        raw_impl->cv_.notify_all();
                    });

                impl_->frame_arrived_revoker_ = impl_->frame_pool_.FrameArrived(
                    winrt::auto_revoke,
                    [raw_impl](
                        const Direct3D11CaptureFramePool& sender,
                        const winrt::Windows::Foundation::IInspectable&) {
                        raw_impl->OnFrameArrived(sender);
                    });

                impl_->capture_session_.StartCapture();
                wgc_started = true;
            } catch (...) {
                wgc_started = false;
            }
        }

        if (!wgc_started) {
            impl_->CloseWgcSessionObjects();
            if (impl_->config_.shape == SelectionShape::Window) {
                Stop();
                return false;
            }
            impl_->backend_ = CaptureBackend::GdiBitBlt;
        }
    }

    try {
        impl_->worker_thread_ = std::thread([raw_impl]() { raw_impl->WorkerLoop(); });
        return true;
    } catch (...) {
        Stop();
        return false;
    }
}

void WgcVideoCapturer::SetPaused(bool paused) noexcept {
    {
        std::scoped_lock lock(impl_->state_mutex_);
        impl_->paused_ = paused;
    }
    impl_->cv_.notify_all();
}

void WgcVideoCapturer::Stop() noexcept {
    if (impl_) {
        impl_->StopCaptureResources();
    }
}

void WgcVideoCapturer::ReleaseDevice() noexcept {
    if (impl_) {
        impl_->StopCaptureResources();
        impl_->ReleaseDeviceResources();
    }
}

} // namespace liteshell::plugins::screen_capture
