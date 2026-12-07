#include "os/pch.h"
#include "plugins/screen_capture/common/CaptureCommon.h"

#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/GlobalMemoryGuard.h"
#include "os/window/Win32Window.h"
#if defined(_MSC_VER)
#include <delayimp.h>
extern "C" IMAGE_DOS_HEADER __ImageBase;
#endif
#include <winrt/base.h>

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

constexpr uint32_t kMaxVirtualScreenDimensionPx = 32768u;
constexpr size_t kMaxSanitizedComponentChars = 48u;
constexpr wchar_t kClipboardHostWindowClassName[] = L"LiteShell_ScreenCaptureClipboardHost";

struct CaptureClipboardHostState {
    std::mutex mutex;
    HWND hwnd{nullptr};
    bool shutting_down{false};
    std::vector<uint8_t> delayed_png_bytes;
};

CaptureClipboardHostState& GetClipboardHostState() noexcept {
    static CaptureClipboardHostState s_state;
    return s_state;
}

void ClearDelayedClipboardPngBytes() noexcept {
    auto& state = GetClipboardHostState();
    std::lock_guard lock(state.mutex);
    state.delayed_png_bytes.clear();
    state.delayed_png_bytes.shrink_to_fit();
}

void StoreDelayedClipboardPngBytes(std::vector<uint8_t>&& png_bytes) noexcept {
    png_bytes.shrink_to_fit();
    auto& state = GetClipboardHostState();
    std::lock_guard lock(state.mutex);
    state.delayed_png_bytes = std::move(png_bytes);
}

[[nodiscard]] std::vector<uint8_t> SnapshotDelayedClipboardPngBytes() {
    auto& state = GetClipboardHostState();
    std::lock_guard lock(state.mutex);
    return state.delayed_png_bytes;
}

[[nodiscard]] os::ScopedGlobalMem BuildDibV5GlobalFromPngBytes(
    std::span<const uint8_t> png_bytes) noexcept {
    if (png_bytes.empty() ||
        png_bytes.size() > static_cast<size_t>((std::numeric_limits<DWORD>::max)())) {
        return os::ScopedGlobalMem{};
    }

    auto wic_res = core::RenderEngine::CreateWorkerWicFactory();
    if (!wic_res) {
        return os::ScopedGlobalMem{};
    }
    ComPtr<IWICImagingFactory> wic_factory = std::move(wic_res.Value());

    ComPtr<IWICStream> stream;
    if (FAILED(wic_factory->CreateStream(&stream)) || !stream) {
        return os::ScopedGlobalMem{};
    }
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(png_bytes.data()),
            static_cast<DWORD>(png_bytes.size())))) {
        return os::ScopedGlobalMem{};
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic_factory->CreateDecoderFromStream(
            stream.Get(),
            nullptr,
            WICDecodeMetadataCacheOnDemand,
            &decoder)) ||
        !decoder) {
        return os::ScopedGlobalMem{};
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return os::ScopedGlobalMem{};
    }

    UINT width = 0;
    UINT height = 0;
    if (FAILED(frame->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > kMaxVirtualScreenDimensionPx || height > kMaxVirtualScreenDimensionPx) {
        return os::ScopedGlobalMem{};
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic_factory->CreateFormatConverter(&converter)) || !converter) {
        return os::ScopedGlobalMem{};
    }
    if (FAILED(converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return os::ScopedGlobalMem{};
    }

    const uint64_t row_bytes_64 = static_cast<uint64_t>(width) * 4ULL;
    const uint64_t pixel_bytes_64 = row_bytes_64 * static_cast<uint64_t>(height);
    if (pixel_bytes_64 == 0 ||
        pixel_bytes_64 > static_cast<uint64_t>((std::numeric_limits<UINT>::max)())) {
        return os::ScopedGlobalMem{};
    }

    const size_t row_bytes = static_cast<size_t>(row_bytes_64);
    const size_t pixel_bytes = static_cast<size_t>(pixel_bytes_64);
    const size_t dib_total_bytes = sizeof(BITMAPV5HEADER) + pixel_bytes;

    os::ScopedGlobalMem dib_mem(::GlobalAlloc(GMEM_MOVEABLE, dib_total_bytes));
    if (!dib_mem) {
        return os::ScopedGlobalMem{};
    }

    {
        os::ScopedGlobalLock dib_lock(dib_mem.Get());
        if (!dib_lock || dib_lock.Size() < dib_total_bytes) {
            return os::ScopedGlobalMem{};
        }

        BITMAPV5HEADER hdr{};
        hdr.bV5Size = sizeof(BITMAPV5HEADER);
        hdr.bV5Width = static_cast<LONG>(width);
        hdr.bV5Height = static_cast<LONG>(height); // Positive = bottom-up scanlines
        hdr.bV5Planes = 1;
        hdr.bV5BitCount = 32;
        hdr.bV5Compression = BI_BITFIELDS;
        hdr.bV5SizeImage = static_cast<DWORD>(pixel_bytes);
        hdr.bV5RedMask = 0x00FF0000u;
        hdr.bV5GreenMask = 0x0000FF00u;
        hdr.bV5BlueMask = 0x000000FFu;
        hdr.bV5AlphaMask = 0xFF000000u;
        hdr.bV5CSType = LCS_sRGB;

        auto* base_ptr = static_cast<uint8_t*>(dib_lock.Get());
        std::memcpy(base_ptr, &hdr, sizeof(hdr));

        uint8_t* dst_pixels = base_ptr + sizeof(BITMAPV5HEADER);
        if (FAILED(converter->CopyPixels(
                nullptr,
                static_cast<UINT>(row_bytes),
                static_cast<UINT>(pixel_bytes),
                dst_pixels))) {
            return os::ScopedGlobalMem{};
        }

        // Flip top-down WIC output into bottom-up CF_DIBV5 scanline order in-place (zero extra heap).
        const uint32_t half_h = height / 2u;
        for (uint32_t y = 0; y < half_h; ++y) {
            auto* top_row = reinterpret_cast<uint32_t*>(dst_pixels + static_cast<size_t>(y) * row_bytes);
            auto* bot_row = reinterpret_cast<uint32_t*>(
                dst_pixels + static_cast<size_t>(height - 1u - y) * row_bytes);
            for (uint32_t x = 0; x < width; ++x) {
                std::swap(top_row[x], bot_row[x]);
            }
        }
    }

    return dib_mem;
}

[[nodiscard]] os::ScopedGlobalMem BuildDibV5FromOpenClipboardOrFallback() noexcept {
    const UINT cf_png = ::RegisterClipboardFormatW(L"PNG");
    if (cf_png != 0 && ::IsClipboardFormatAvailable(cf_png)) {
        if (HGLOBAL h_png = ::GetClipboardData(cf_png)) {
            os::ScopedGlobalLock png_lock(h_png);
            if (png_lock && png_lock.Size() > 0) {
                os::ScopedGlobalMem dib = BuildDibV5GlobalFromPngBytes(
                    std::span<const uint8_t>(png_lock.Bytes(), png_lock.Size()));
                if (dib) {
                    return dib;
                }
            }
        }
    }

    std::vector<uint8_t> png_copy;
    try {
        png_copy = SnapshotDelayedClipboardPngBytes();
    } catch (...) {
        return os::ScopedGlobalMem{};
    }
    if (png_copy.empty()) {
        return os::ScopedGlobalMem{};
    }
    return BuildDibV5GlobalFromPngBytes(png_copy);
}

LRESULT CALLBACK ClipboardHostWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    switch (msg) {
        case WM_RENDERFORMAT: {
            if (static_cast<UINT>(wparam) == CF_DIBV5) {
                // Clipboard is already opened by the system during WM_RENDERFORMAT;
                // never call OpenClipboard or EmptyClipboard here.
                os::ScopedGlobalMem dib_mem = BuildDibV5FromOpenClipboardOrFallback();
                if (dib_mem && ::SetClipboardData(CF_DIBV5, dib_mem.Get()) != nullptr) {
                    (void)dib_mem.Release();
                    ClearDelayedClipboardPngBytes();
                }
            }
            return 0;
        }

        case WM_RENDERALLFORMATS: {
            if (::GetClipboardOwner() == hwnd && ::OpenClipboard(hwnd)) {
                if (::GetClipboardOwner() == hwnd) {
                    os::ScopedGlobalMem dib_mem = BuildDibV5FromOpenClipboardOrFallback();
                    if (dib_mem && ::SetClipboardData(CF_DIBV5, dib_mem.Get()) != nullptr) {
                        (void)dib_mem.Release();
                    }
                }
                ::CloseClipboard();
            }
            ClearDelayedClipboardPngBytes();
            return 0;
        }

        case WM_DESTROYCLIPBOARD: {
            ClearDelayedClipboardPngBytes();
            return 0;
        }

        default:
            return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

[[nodiscard]] HWND EnsureCaptureClipboardHostHwnd() noexcept {
    auto& state = GetClipboardHostState();
    {
        std::lock_guard lock(state.mutex);
        if (state.shutting_down) {
            return nullptr;
        }
        if (state.hwnd != nullptr && ::IsWindow(state.hwnd)) {
            return state.hwnd;
        }
        state.hwnd = nullptr;
    }

    HINSTANCE hinst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    if (!::GetClassInfoExW(hinst, kClipboardHostWindowClassName, &wc)) {
        wc.cbSize = sizeof(WNDCLASSEXW);
        wc.lpfnWndProc = &ClipboardHostWndProc;
        wc.hInstance = hinst;
        wc.lpszClassName = kClipboardHostWindowClassName;
        if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return nullptr;
        }
    }

    HWND created = ::CreateWindowExW(
        0,
        kClipboardHostWindowClassName,
        L"",
        0,
        0,
        0,
        0,
        0,
        HWND_MESSAGE,
        nullptr,
        hinst,
        nullptr);
    if (created == nullptr) {
        return nullptr;
    }

    HWND redundant = nullptr;
    HWND result = nullptr;
    {
        std::lock_guard lock(state.mutex);
        if (state.shutting_down) {
            redundant = created;
        } else if (state.hwnd != nullptr && ::IsWindow(state.hwnd)) {
            redundant = created;
            result = state.hwnd;
        } else {
            state.hwnd = created;
            result = created;
        }
    }

    if (redundant != nullptr) {
        ::DestroyWindow(redundant);
    }
    return result;
}

void DarkenPbgraSpan(
    const uint8_t* src_bytes,
    uint8_t* dst_bytes,
    int32_t pixel_count,
    uint64_t scale_256) noexcept {
    if (pixel_count <= 0) {
        return;
    }
    const auto* src32 = reinterpret_cast<const uint32_t*>(src_bytes);
    auto* dst32 = reinterpret_cast<uint32_t*>(dst_bytes);
    int32_t x = 0;
    for (; x + 2 <= pixel_count; x += 2) {
        uint64_t px2 = 0;
        std::memcpy(&px2, src32 + x, sizeof(uint64_t));
        const uint64_t rb =
            (((px2 & 0x00FF00FF00FF00FFULL) * scale_256) >> 8u) & 0x00FF00FF00FF00FFULL;
        const uint64_t g =
            (((px2 & 0x0000FF000000FF00ULL) * scale_256) >> 8u) & 0x0000FF000000FF00ULL;
        const uint64_t out2 = rb | g | 0xFF000000FF000000ULL;
        std::memcpy(dst32 + x, &out2, sizeof(uint64_t));
    }
    const auto scale_32 = static_cast<uint32_t>(scale_256);
    for (; x < pixel_count; ++x) {
        const uint32_t px = src32[x];
        const uint32_t rb = (((px & 0x00FF00FFu) * scale_32) >> 8u) & 0x00FF00FFu;
        const uint32_t g = (((px & 0x0000FF00u) * scale_32) >> 8u) & 0x0000FF00u;
        dst32[x] = rb | g | 0xFF000000u;
    }
}

void UnpremultiplyRowToStraightBgra(
    const uint8_t* src_pbgra,
    uint8_t* dst_bgra,
    uint32_t width) noexcept {
    for (uint32_t x = 0; x < width; ++x) {
        const size_t offset = static_cast<size_t>(x) * 4u;
        const uint8_t b = src_pbgra[offset + 0u];
        const uint8_t g = src_pbgra[offset + 1u];
        const uint8_t r = src_pbgra[offset + 2u];
        const uint8_t a = src_pbgra[offset + 3u];

        if (a == 0u) {
            dst_bgra[offset + 0u] = 0u;
            dst_bgra[offset + 1u] = 0u;
            dst_bgra[offset + 2u] = 0u;
            dst_bgra[offset + 3u] = 0u;
        } else if (a == 255u) {
            dst_bgra[offset + 0u] = b;
            dst_bgra[offset + 1u] = g;
            dst_bgra[offset + 2u] = r;
            dst_bgra[offset + 3u] = 255u;
        } else {
            const uint32_t half_a = static_cast<uint32_t>(a) / 2u;
            dst_bgra[offset + 0u] = static_cast<uint8_t>(
                (std::min)(255u, (static_cast<uint32_t>(b) * 255u + half_a) / a));
            dst_bgra[offset + 1u] = static_cast<uint8_t>(
                (std::min)(255u, (static_cast<uint32_t>(g) * 255u + half_a) / a));
            dst_bgra[offset + 2u] = static_cast<uint8_t>(
                (std::min)(255u, (static_cast<uint32_t>(r) * 255u + half_a) / a));
            dst_bgra[offset + 3u] = a;
        }
    }
}

BOOL CALLBACK EnumMonitorsCollectProc(
    HMONITOR hmon,
    HDC /*hdc*/,
    LPRECT /*clip_rc*/,
    LPARAM user_data) {
    auto* out_monitors = reinterpret_cast<std::vector<MonitorSnapshotInfo>*>(user_data);
    if (out_monitors == nullptr || hmon == nullptr) {
        return TRUE;
    }

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(hmon, &mi)) {
        MonitorSnapshotInfo info{};
        info.handle = hmon;
        info.bounds_px = os::Win32Window::FromWin32Rect(mi.rcMonitor);
        info.dpi = os::Win32Window::GetDpiForMonitorSafe(hmon);
        info.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        if (!info.bounds_px.IsEmpty()) {
            out_monitors->push_back(info);
        }
    }
    return TRUE;
}

[[nodiscard]] bool CaptureRectViaGdiIntoSnapshot(
    HDC screen_dc,
    const RectI& capture_screen_rc,
    CpuDesktopSnapshot& dst_snap) noexcept {
    const RectI clipped = capture_screen_rc.Intersect(dst_snap.virtual_bounds_px);
    if (screen_dc == nullptr || clipped.IsEmpty()) {
        return false;
    }

    const int32_t w = clipped.Width();
    const int32_t h = clipped.Height();

    HDC mem_dc = ::CreateCompatibleDC(screen_dc);
    if (mem_dc == nullptr) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // Top-down scanlines
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dib_bits = nullptr;
    HBITMAP dib = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &dib_bits, nullptr, 0);
    if (dib == nullptr || dib_bits == nullptr) {
        if (dib != nullptr) {
            ::DeleteObject(dib);
        }
        ::DeleteDC(mem_dc);
        return false;
    }

    HGDIOBJ old_obj = ::SelectObject(mem_dc, dib);
    // Use pure SRCCOPY without CAPTUREBLT: DWM composes layered windows into the desktop surface
    // directly while avoiding the layered-window/cursor flicker triggered by CAPTUREBLT.
    const BOOL blt_ok = ::BitBlt(
        mem_dc,
        0,
        0,
        w,
        h,
        screen_dc,
        clipped.left,
        clipped.top,
        SRCCOPY);
    ::GdiFlush();

    if (blt_ok) {
        const auto* src_bytes = static_cast<const uint8_t*>(dib_bits);
        const size_t src_stride = static_cast<size_t>(w) * 4u;
        const int32_t dst_x0 = clipped.left - dst_snap.virtual_bounds_px.left;
        const int32_t dst_y0 = clipped.top - dst_snap.virtual_bounds_px.top;

        for (int32_t row = 0; row < h; ++row) {
            const auto* src_row32 =
                reinterpret_cast<const uint32_t*>(src_bytes + static_cast<size_t>(row) * src_stride);
            auto* dst_row32 = reinterpret_cast<uint32_t*>(
                dst_snap.pixels_pbgra.data() +
                static_cast<size_t>(dst_y0 + row) * dst_snap.stride +
                static_cast<size_t>(dst_x0) * 4u);
            for (int32_t x = 0; x < w; ++x) {
                dst_row32[x] = src_row32[x] | 0xFF000000u;
            }
        }
    }

    ::SelectObject(mem_dc, old_obj);
    ::DeleteObject(dib);
    ::DeleteDC(mem_dc);
    return blt_ok != FALSE;
}

struct EnumWindowsContext {
    HWND exclude_hwnd{nullptr};
    RectI virtual_bounds{};
    std::vector<WindowHitInfo>* out_windows{nullptr};
};

BOOL CALLBACK EnumVisibleWindowsProc(HWND hwnd, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lparam);
    if (ctx == nullptr || ctx->out_windows == nullptr || hwnd == nullptr) {
        return TRUE;
    }

    if (hwnd == ctx->exclude_hwnd || !::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return TRUE;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0) {
        return TRUE;
    }

    const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex_style & WS_EX_TRANSPARENT) != 0 &&
        ((ex_style & WS_EX_TOOLWINDOW) != 0 || (ex_style & WS_EX_LAYERED) != 0)) {
        return TRUE;
    }

    wchar_t class_name[128]{};
    if (::GetClassNameW(hwnd, class_name, static_cast<int>(std::size(class_name))) > 0) {
        const std::wstring_view cls(class_name);
        if (cls == L"Progman" || cls == L"WorkerW" || cls == kDesktopWindowClass) {
            return TRUE;
        }
        if (cls == L"ApplicationFrameWindow") {
            const HWND core_child =
                ::FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
            if (core_child == nullptr || !::IsWindowVisible(core_child)) {
                return TRUE;
            }
        }
    }

    RECT raw_rc{};
    if (FAILED(::DwmGetWindowAttribute(
            hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &raw_rc, sizeof(raw_rc)))) {
        if (!::GetWindowRect(hwnd, &raw_rc)) {
            return TRUE;
        }
    }

    const RectI clamped =
        os::Win32Window::FromWin32Rect(raw_rc).Intersect(ctx->virtual_bounds);
    if (clamped.IsEmpty()) {
        return TRUE;
    }

    WindowHitInfo info{};
    info.hwnd = hwnd;
    info.bounds_px = clamped;

    wchar_t title_buf[256]{};
    const int title_len =
        ::GetWindowTextW(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
    if (title_len > 0) {
        info.title.assign(title_buf, static_cast<size_t>(title_len));
    }

    ctx->out_windows->push_back(std::move(info));
    return TRUE;
}

[[nodiscard]] bool IsDosReservedDeviceStem(std::wstring_view name) noexcept {
    if (name.size() < 3 || name.size() > 4) {
        return false;
    }
    if (EqualsCaseInsensitiveAsciiW(name, L"CON") ||
        EqualsCaseInsensitiveAsciiW(name, L"PRN") ||
        EqualsCaseInsensitiveAsciiW(name, L"AUX") ||
        EqualsCaseInsensitiveAsciiW(name, L"NUL")) {
        return true;
    }
    if (name.size() == 4 && name[3] >= L'1' && name[3] <= L'9') {
        const std::wstring_view prefix = name.substr(0, 3);
        if (EqualsCaseInsensitiveAsciiW(prefix, L"COM") ||
            EqualsCaseInsensitiveAsciiW(prefix, L"LPT")) {
            return true;
        }
    }
    return false;
}

} // namespace

bool OffscreenDibCanvas::Initialize(int32_t width_px, int32_t height_px) noexcept {
    Reset();
    if (width_px <= 0 || height_px <= 0 ||
        static_cast<uint32_t>(width_px) > kMaxVirtualScreenDimensionPx ||
        static_cast<uint32_t>(height_px) > kMaxVirtualScreenDimensionPx) {
        return false;
    }

    HDC screen_dc = ::GetDC(nullptr);
    mem_dc = ::CreateCompatibleDC(screen_dc);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width_px;
    bmi.bmiHeader.biHeight = -height_px; // Top-down scanlines
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* raw_bits = nullptr;
    if (mem_dc != nullptr) {
        dib_section = ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
    }
    if (screen_dc != nullptr) {
        ::ReleaseDC(nullptr, screen_dc);
    }

    if (mem_dc == nullptr || dib_section == nullptr || raw_bits == nullptr) {
        Reset();
        return false;
    }

    prev_bitmap = ::SelectObject(mem_dc, dib_section);
    pixels = static_cast<uint8_t*>(raw_bits);
    width = width_px;
    height = height_px;
    stride = static_cast<uint32_t>(width_px) * 4u;
    return true;
}

void OffscreenDibCanvas::Reset() noexcept {
    pixels = nullptr;
    if (mem_dc != nullptr && prev_bitmap != nullptr) {
        ::SelectObject(mem_dc, prev_bitmap);
        prev_bitmap = nullptr;
    }
    if (dib_section != nullptr) {
        ::DeleteObject(dib_section);
        dib_section = nullptr;
    }
    if (mem_dc != nullptr) {
        ::DeleteDC(mem_dc);
        mem_dc = nullptr;
    }
    width = 0;
    height = 0;
    stride = 0;
}

void CompositeDarkenedSnapshotToCanvas(
    const CpuDesktopSnapshot& snapshot,
    const RectI& bright_hole_local_px,
    uint8_t mask_alpha,
    OffscreenDibCanvas& dst_canvas) noexcept {
    if (!snapshot.IsValid() || !dst_canvas.IsValid() ||
        static_cast<int32_t>(snapshot.width) != dst_canvas.width ||
        static_cast<int32_t>(snapshot.height) != dst_canvas.height) {
        return;
    }

    ::GdiFlush();

    const int32_t w = dst_canvas.width;
    const int32_t h = dst_canvas.height;
    const RectI hole = bright_hole_local_px.Intersect(RectI{0, 0, w, h});

    if (mask_alpha == 0u || (hole.left == 0 && hole.top == 0 && hole.right == w && hole.bottom == h)) {
        const size_t row_bytes = static_cast<size_t>(w) * 4u;
        for (int32_t y = 0; y < h; ++y) {
            std::memcpy(
                dst_canvas.pixels + static_cast<size_t>(y) * dst_canvas.stride,
                snapshot.pixels_pbgra.data() + static_cast<size_t>(y) * snapshot.stride,
                row_bytes);
        }
        return;
    }

    const uint64_t scale_256 = 256u - static_cast<uint64_t>(mask_alpha);
    if (hole.IsEmpty()) {
        for (int32_t y = 0; y < h; ++y) {
            DarkenPbgraSpan(
                snapshot.pixels_pbgra.data() + static_cast<size_t>(y) * snapshot.stride,
                dst_canvas.pixels + static_cast<size_t>(y) * dst_canvas.stride,
                w,
                scale_256);
        }
        return;
    }

    const int32_t hole_w = hole.Width();
    const size_t hole_bytes = static_cast<size_t>(hole_w) * 4u;
    const int32_t right_w = w - hole.right;

    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* src_row = snapshot.pixels_pbgra.data() + static_cast<size_t>(y) * snapshot.stride;
        uint8_t* dst_row = dst_canvas.pixels + static_cast<size_t>(y) * dst_canvas.stride;

        if (y < hole.top || y >= hole.bottom) {
            DarkenPbgraSpan(src_row, dst_row, w, scale_256);
        } else {
            if (hole.left > 0) {
                DarkenPbgraSpan(src_row, dst_row, hole.left, scale_256);
            }
            const size_t hole_off = static_cast<size_t>(hole.left) * 4u;
            std::memcpy(dst_row + hole_off, src_row + hole_off, hole_bytes);
            if (right_w > 0) {
                const size_t right_off = static_cast<size_t>(hole.right) * 4u;
                DarkenPbgraSpan(src_row + right_off, dst_row + right_off, right_w, scale_256);
            }
        }
    }
}

void FillCanvasRect(
    OffscreenDibCanvas& dst_canvas,
    const RectI& rect_px,
    const ColorRgba& color) noexcept {
    if (!dst_canvas.IsValid() || rect_px.IsEmpty()) {
        return;
    }

    const RectI clipped = rect_px.Intersect(RectI{0, 0, dst_canvas.width, dst_canvas.height});
    if (clipped.IsEmpty()) {
        return;
    }

    const auto a = static_cast<uint32_t>(std::clamp(std::lround(color.a * 255.0f), 0L, 255L));
    if (a == 0u) {
        return;
    }
    const auto r = static_cast<uint32_t>(std::clamp(std::lround(color.r * 255.0f), 0L, 255L));
    const auto g = static_cast<uint32_t>(std::clamp(std::lround(color.g * 255.0f), 0L, 255L));
    const auto b = static_cast<uint32_t>(std::clamp(std::lround(color.b * 255.0f), 0L, 255L));

    const int32_t fill_w = clipped.Width();
    if (a >= 255u) {
        const uint32_t packed = 0xFF000000u | (r << 16u) | (g << 8u) | b;
        for (int32_t y = clipped.top; y < clipped.bottom; ++y) {
            auto* dst32 = reinterpret_cast<uint32_t*>(
                dst_canvas.pixels + static_cast<size_t>(y) * dst_canvas.stride +
                static_cast<size_t>(clipped.left) * 4u);
            std::fill_n(dst32, fill_w, packed);
        }
        return;
    }

    const uint32_t pr = (r * a + 127u) / 255u;
    const uint32_t pg = (g * a + 127u) / 255u;
    const uint32_t pb = (b * a + 127u) / 255u;
    const uint32_t inv_a = 255u - a;

    for (int32_t y = clipped.top; y < clipped.bottom; ++y) {
        uint8_t* px = dst_canvas.pixels + static_cast<size_t>(y) * dst_canvas.stride +
                      static_cast<size_t>(clipped.left) * 4u;
        for (int32_t x = 0; x < fill_w; ++x) {
            px[0] = static_cast<uint8_t>((std::min)(255u, pb + (px[0] * inv_a + 127u) / 255u));
            px[1] = static_cast<uint8_t>((std::min)(255u, pg + (px[1] * inv_a + 127u) / 255u));
            px[2] = static_cast<uint8_t>((std::min)(255u, pr + (px[2] * inv_a + 127u) / 255u));
            px[3] = 255u;
            px += 4u;
        }
    }
}

bool OffscreenD2DPatchRenderer::Initialize(core::RenderEngine* engine) noexcept {
    Reset();
    if (engine == nullptr || !engine->IsInitialized()) {
        return false;
    }

    auto dc_res = engine->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE);
    if (!dc_res || !dc_res.Value()) {
        return false;
    }

    render_engine = engine;
    dc = std::move(dc_res.Value());
    dc->SetDpi(96.0f, 96.0f);
    dc->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    return true;
}

void OffscreenD2DPatchRenderer::Reset() noexcept {
    if (dc) {
        dc->SetTarget(nullptr);
    }
    readback_bmp.Reset();
    target_bmp.Reset();
    dc.Reset();
    render_engine = nullptr;
    alloc_w = 0;
    alloc_h = 0;
}

bool OffscreenD2DPatchRenderer::EnsureTileBitmaps(uint32_t min_w, uint32_t min_h) noexcept {
    if (!dc || min_w == 0 || min_h == 0) {
        return false;
    }
    if (target_bmp && readback_bmp && alloc_w >= min_w && alloc_h >= min_h) {
        return true;
    }

    const uint32_t new_w = (std::max)(alloc_w, min_w);
    const uint32_t new_h = (std::max)(alloc_h, min_h);

    dc->SetTarget(nullptr);
    readback_bmp.Reset();
    target_bmp.Reset();
    alloc_w = 0;
    alloc_h = 0;

    const D2D1_PIXEL_FORMAT pfmt =
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const D2D1_BITMAP_PROPERTIES1 target_props =
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pfmt, 96.0f, 96.0f);
    const D2D1_BITMAP_PROPERTIES1 read_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        pfmt,
        96.0f,
        96.0f);

    if (FAILED(dc->CreateBitmap(D2D1::SizeU(new_w, new_h), nullptr, 0, &target_props, &target_bmp)) ||
        !target_bmp) {
        return false;
    }
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(new_w, new_h), nullptr, 0, &read_props, &readback_bmp)) ||
        !readback_bmp) {
        target_bmp.Reset();
        return false;
    }

    alloc_w = new_w;
    alloc_h = new_h;
    return true;
}

ComPtr<IDWriteTextFormat> CreateLocalUiTextFormat(
    core::RenderEngine* render_engine,
    const core::BrushAndFontCache* font_cache,
    float font_size_px,
    DWRITE_FONT_WEIGHT weight,
    DWRITE_TEXT_ALIGNMENT text_align,
    DWRITE_PARAGRAPH_ALIGNMENT para_align) noexcept {
    if (render_engine == nullptr) {
        return nullptr;
    }
    IDWriteFactory* dwrite = render_engine->GetDWriteFactoryBase();
    if (dwrite == nullptr) {
        return nullptr;
    }

    std::wstring family_name = L"Segoe UI";
    ComPtr<IDWriteFontFallback> cjk_fallback;
    if (font_cache != nullptr) {
        if (IDWriteTextFormat* body_fmt = font_cache->GetTextFormat(core::TextFormatRole::Body)) {
            const UINT32 name_len = body_fmt->GetFontFamilyNameLength();
            if (name_len > 0) {
                std::wstring buf(static_cast<size_t>(name_len) + 1u, L'\0');
                if (SUCCEEDED(body_fmt->GetFontFamilyName(buf.data(), name_len + 1u))) {
                    buf.resize(name_len);
                    if (!buf.empty()) {
                        family_name = std::move(buf);
                    }
                }
            }
            ComPtr<IDWriteTextFormat1> body_fmt1;
            if (SUCCEEDED(body_fmt->QueryInterface(IID_PPV_ARGS(&body_fmt1))) && body_fmt1) {
                (void)body_fmt1->GetFontFallback(&cjk_fallback);
            }
        }
    }

    const float clamped_size = std::isfinite(font_size_px)
                                   ? std::clamp(font_size_px, 6.0f, 128.0f)
                                   : 13.0f;
    const Language active_lang = I18n::GetLanguage();
    const wchar_t* locale_name =
        (active_lang == Language::EnUS)
            ? L"en-US"
            : ((active_lang == Language::ZhTW) ? L"zh-TW" : L"zh-CN");

    ComPtr<IDWriteTextFormat> fmt;
    HRESULT hr = dwrite->CreateTextFormat(
        family_name.c_str(),
        nullptr,
        weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        clamped_size,
        locale_name,
        &fmt);
    if (FAILED(hr) || !fmt) {
        hr = dwrite->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            weight,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            clamped_size,
            locale_name,
            &fmt);
        if (FAILED(hr) || !fmt) {
            return nullptr;
        }
    }

    if (cjk_fallback) {
        ComPtr<IDWriteTextFormat1> fmt1;
        if (SUCCEEDED(fmt.As(&fmt1)) && fmt1) {
            (void)fmt1->SetFontFallback(cjk_fallback.Get());
        }
    }

    (void)fmt->SetTextAlignment(text_align);
    (void)fmt->SetParagraphAlignment(para_align);
    (void)fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return fmt;
}

ComPtr<IDWriteTextFormat> CreateLocalIconTextFormat(
    core::RenderEngine* render_engine,
    const core::BrushAndFontCache* font_cache,
    float icon_size_px) noexcept {
    if (render_engine == nullptr) {
        return nullptr;
    }
    IDWriteFactory* dwrite = render_engine->GetDWriteFactoryBase();
    if (dwrite == nullptr) {
        return nullptr;
    }

    std::wstring icon_family =
        (font_cache != nullptr) ? font_cache->GetResolvedIconFontFamily() : std::wstring{};
    if (icon_family.empty()) {
        icon_family = L"Segoe Fluent Icons";
    }

    const float clamped_size = std::isfinite(icon_size_px)
                                   ? std::clamp(icon_size_px, 6.0f, 128.0f)
                                   : 12.0f;

    ComPtr<IDWriteTextFormat> fmt;
    HRESULT hr = dwrite->CreateTextFormat(
        icon_family.c_str(),
        nullptr,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        clamped_size,
        L"en-US",
        &fmt);
    if (FAILED(hr) || !fmt) {
        hr = dwrite->CreateTextFormat(
            L"Segoe MDL2 Assets",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            clamped_size,
            L"en-US",
            &fmt);
        if (FAILED(hr) || !fmt) {
            return nullptr;
        }
    }

    (void)fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    (void)fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    (void)fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return fmt;
}

void InitializeCaptureClipboardHost() noexcept {
    // Keep zero startup residency: only clear shutdown state here; HWND_MESSAGE is created lazily
    // upon first clipboard write.
    auto& state = GetClipboardHostState();
    std::lock_guard lock(state.mutex);
    state.shutting_down = false;
}

void ShutdownCaptureClipboardHost() noexcept {
    HWND target_hwnd = nullptr;
    {
        auto& state = GetClipboardHostState();
        std::lock_guard lock(state.mutex);
        state.shutting_down = true;
        target_hwnd = state.hwnd;
        state.hwnd = nullptr;
    }

    if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
        ::DestroyWindow(target_hwnd);
    }

    ClearDelayedClipboardPngBytes();
}

CpuDesktopSnapshot CaptureVirtualDesktopSnapshot(core::RenderEngine* /*render_engine*/) {
    int32_t vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    int32_t vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    int32_t vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int32_t vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);

    if (vw <= 0 || vh <= 0) {
        vx = 0;
        vy = 0;
        vw = ::GetSystemMetrics(SM_CXSCREEN);
        vh = ::GetSystemMetrics(SM_CYSCREEN);
    }
    if (vw <= 0 || vh <= 0 ||
        static_cast<uint32_t>(vw) > kMaxVirtualScreenDimensionPx ||
        static_cast<uint32_t>(vh) > kMaxVirtualScreenDimensionPx) {
        return {};
    }

    CpuDesktopSnapshot snap{};
    snap.virtual_bounds_px = RectI::FromXYWH(vx, vy, vw, vh);
    snap.width = static_cast<uint32_t>(vw);
    snap.height = static_cast<uint32_t>(vh);
    snap.stride = snap.width * 4u;

    const size_t total_pixels = static_cast<size_t>(snap.width) * snap.height;
    snap.pixels_pbgra.resize(total_pixels * 4u);
    std::fill_n(reinterpret_cast<uint32_t*>(snap.pixels_pbgra.data()), total_pixels, 0xFF000000u);

    (void)::EnumDisplayMonitors(
        nullptr,
        nullptr,
        &EnumMonitorsCollectProc,
        reinterpret_cast<LPARAM>(&snap.monitors));

    if (snap.monitors.empty()) {
        MonitorSnapshotInfo fallback{};
        fallback.handle = ::MonitorFromPoint(POINT{vx, vy}, MONITOR_DEFAULTTOPRIMARY);
        fallback.bounds_px = snap.virtual_bounds_px;
        fallback.dpi = os::Win32Window::GetDpiForMonitorSafe(fallback.handle);
        fallback.is_primary = true;
        snap.monitors.push_back(fallback);
    }

    HDC screen_dc = ::GetDC(nullptr);
    if (screen_dc == nullptr) {
        return {};
    }

    bool captured_any = false;
    for (const auto& mon : snap.monitors) {
        if (CaptureRectViaGdiIntoSnapshot(screen_dc, mon.bounds_px, snap)) {
            captured_any = true;
        }
    }
    if (!captured_any) {
        captured_any = CaptureRectViaGdiIntoSnapshot(screen_dc, snap.virtual_bounds_px, snap);
    }

    ::ReleaseDC(nullptr, screen_dc);
    if (!captured_any) {
        return {};
    }
    return snap;
}

std::vector<WindowHitInfo> EnumerateVisibleWindowsSnapshot(HWND exclude_hwnd) {
    int32_t vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    int32_t vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    int32_t vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int32_t vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) {
        vx = 0;
        vy = 0;
        vw = ::GetSystemMetrics(SM_CXSCREEN);
        vh = ::GetSystemMetrics(SM_CYSCREEN);
    }

    std::vector<WindowHitInfo> windows;
    if (vw <= 0 || vh <= 0) {
        return windows;
    }

    windows.reserve(32);
    EnumWindowsContext ctx{};
    ctx.exclude_hwnd = exclude_hwnd;
    ctx.virtual_bounds = RectI::FromXYWH(vx, vy, vw, vh);
    ctx.out_windows = &windows;

    (void)::EnumWindows(&EnumVisibleWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    return windows;
}

CpuDesktopSnapshot CropRectangleFromSnapshot(
    const CpuDesktopSnapshot& src,
    const RectI& screen_rect_px) {
    if (!src.IsValid() || screen_rect_px.IsEmpty()) {
        return {};
    }

    const RectI clipped = screen_rect_px.Intersect(src.virtual_bounds_px);
    if (clipped.IsEmpty()) {
        return {};
    }

    CpuDesktopSnapshot out{};
    out.virtual_bounds_px = clipped;
    out.width = static_cast<uint32_t>(clipped.Width());
    out.height = static_cast<uint32_t>(clipped.Height());
    out.stride = out.width * 4u;
    out.pixels_pbgra.resize(static_cast<size_t>(out.stride) * out.height);

    const int32_t src_x0 = clipped.left - src.virtual_bounds_px.left;
    const int32_t src_y0 = clipped.top - src.virtual_bounds_px.top;

    for (uint32_t row = 0; row < out.height; ++row) {
        const uint8_t* src_row =
            src.pixels_pbgra.data() +
            static_cast<size_t>(src_y0 + static_cast<int32_t>(row)) * src.stride +
            static_cast<size_t>(src_x0) * 4u;
        uint8_t* dst_row = out.pixels_pbgra.data() + static_cast<size_t>(row) * out.stride;
        std::memcpy(dst_row, src_row, out.stride);
    }

    for (const auto& mon : src.monitors) {
        if (mon.bounds_px.Intersects(clipped)) {
            out.monitors.push_back(mon);
        }
    }

    return out;
}

CpuDesktopSnapshot CropOrTakeRectangleFromSnapshot(
    CpuDesktopSnapshot&& src,
    const RectI& screen_rect_px) {
    auto release_src = [&src]() noexcept {
        src.pixels_pbgra.clear();
        src.pixels_pbgra.shrink_to_fit();
        src.monitors.clear();
        src.monitors.shrink_to_fit();
        src = {};
    };

    if (!src.IsValid() || screen_rect_px.IsEmpty()) {
        release_src();
        return {};
    }

    const RectI clipped = screen_rect_px.Intersect(src.virtual_bounds_px);
    if (clipped.IsEmpty()) {
        release_src();
        return {};
    }

    if (clipped == src.virtual_bounds_px && src.stride == src.width * 4u) {
        return std::move(src);
    }

    CpuDesktopSnapshot out = CropRectangleFromSnapshot(src, clipped);
    release_src();
    return out;
}

CpuDesktopSnapshot CropFreeformFromSnapshot(
    core::RenderEngine* render_engine,
    const CpuDesktopSnapshot& src,
    std::span<const PointI> screen_lasso_points_px) {
    if (render_engine == nullptr || !src.IsValid() || screen_lasso_points_px.size() < 3u) {
        return {};
    }

    int32_t min_x = screen_lasso_points_px[0].x;
    int32_t min_y = screen_lasso_points_px[0].y;
    int32_t max_x = screen_lasso_points_px[0].x;
    int32_t max_y = screen_lasso_points_px[0].y;

    for (const PointI& pt : screen_lasso_points_px) {
        min_x = (std::min)(min_x, pt.x);
        min_y = (std::min)(min_y, pt.y);
        max_x = (std::max)(max_x, pt.x);
        max_y = (std::max)(max_y, pt.y);
    }

    const RectI bbox =
        RectI{min_x, min_y, max_x + 1, max_y + 1}.Intersect(src.virtual_bounds_px);
    if (bbox.IsEmpty()) {
        return {};
    }

    CpuDesktopSnapshot cropped = CropRectangleFromSnapshot(src, bbox);
    if (!cropped.IsValid()) {
        return {};
    }

    ID2D1Factory* d2d_factory = render_engine->GetD2DFactory();
    if (d2d_factory == nullptr) {
        return cropped;
    }

    ComPtr<ID2D1PathGeometry> path_geom;
    HRESULT hr = d2d_factory->CreatePathGeometry(&path_geom);
    if (FAILED(hr) || !path_geom) {
        return cropped;
    }

    ComPtr<ID2D1GeometrySink> sink;
    hr = path_geom->Open(&sink);
    if (FAILED(hr) || !sink) {
        return cropped;
    }

    const float origin_x = static_cast<float>(cropped.virtual_bounds_px.left);
    const float origin_y = static_cast<float>(cropped.virtual_bounds_px.top);

    sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    sink->BeginFigure(
        D2D1::Point2F(
            static_cast<float>(screen_lasso_points_px[0].x) - origin_x,
            static_cast<float>(screen_lasso_points_px[0].y) - origin_y),
        D2D1_FIGURE_BEGIN_FILLED);
    for (size_t i = 1; i < screen_lasso_points_px.size(); ++i) {
        sink->AddLine(D2D1::Point2F(
            static_cast<float>(screen_lasso_points_px[i].x) - origin_x,
            static_cast<float>(screen_lasso_points_px[i].y) - origin_y));
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) {
        return cropped;
    }

    OffscreenD2DPatchRenderer patch_rt;
    if (!patch_rt.Initialize(render_engine)) {
        return cropped;
    }

    const D2D1_BITMAP_PROPERTIES bmp_props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    const std::vector<uint8_t> unmasked_src = cropped.pixels_pbgra;
    const RectI full_rc{
        0,
        0,
        static_cast<int32_t>(cropped.width),
        static_cast<int32_t>(cropped.height)};

    (void)patch_rt.DrawIntoPixelsRect(
        cropped.pixels_pbgra.data(),
        static_cast<int32_t>(cropped.width),
        static_cast<int32_t>(cropped.height),
        cropped.stride,
        full_rc,
        /*upload_existing_pixels=*/false,
        [&](ID2D1DeviceContext* dc, const RectI& tile_rc) {
            const uint8_t* tile_src =
                unmasked_src.data() +
                static_cast<size_t>(tile_rc.top) * cropped.stride +
                static_cast<size_t>(tile_rc.left) * 4u;
            ComPtr<ID2D1Bitmap> src_bmp;
            if (FAILED(dc->CreateBitmap(
                    D2D1::SizeU(
                        static_cast<UINT32>(tile_rc.Width()),
                        static_cast<UINT32>(tile_rc.Height())),
                    tile_src,
                    cropped.stride,
                    &bmp_props,
                    &src_bmp)) ||
                !src_bmp) {
                return;
            }
            ComPtr<ID2D1Layer> mask_layer;
            (void)dc->CreateLayer(nullptr, &mask_layer);

            const D2D1_RECT_F dst_rc = D2D1::RectF(
                static_cast<float>(tile_rc.left),
                static_cast<float>(tile_rc.top),
                static_cast<float>(tile_rc.right),
                static_cast<float>(tile_rc.bottom));
            dc->PushLayer(D2D1::LayerParameters(dst_rc, path_geom.Get()), mask_layer.Get());
            dc->DrawBitmap(
                src_bmp.Get(),
                &dst_rc,
                1.0f,
                D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            dc->PopLayer();
        });

    return cropped;
}

bool EncodeSnapshotToPngBytes(
    IWICImagingFactory* wic_factory,
    const CpuDesktopSnapshot& img,
    std::vector<uint8_t>& out_png,
    bool is_opaque) {
    out_png.clear();
    if (wic_factory == nullptr || !img.IsValid()) {
        return false;
    }

    const uint32_t tight_stride = img.width * 4u;
    const uint64_t total_bytes_64 = static_cast<uint64_t>(tight_stride) * img.height;
    if (total_bytes_64 == 0 ||
        total_bytes_64 > static_cast<uint64_t>((std::numeric_limits<UINT>::max)())) {
        return false;
    }
    const auto total_bytes = static_cast<UINT>(total_bytes_64);

    ComPtr<IStream> mem_stream;
    if (FAILED(::CreateStreamOnHGlobal(nullptr, TRUE, &mem_stream)) || !mem_stream) {
        return false;
    }

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic_factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
        !encoder) {
        return false;
    }
    if (FAILED(encoder->Initialize(mem_stream.Get(), WICBitmapEncoderNoCache))) {
        return false;
    }

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(&frame, &props)) || !frame) {
        return false;
    }
    if (FAILED(frame->Initialize(props.Get()))) {
        return false;
    }
    if (FAILED(frame->SetSize(img.width, img.height))) {
        return false;
    }

    WICPixelFormatGUID target_format = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&target_format))) {
        return false;
    }

    HRESULT write_hr = E_FAIL;
    const bool can_use_raw_opaque = is_opaque && (img.stride == tight_stride);

    if (can_use_raw_opaque) {
        BYTE* raw_pixels = const_cast<BYTE*>(img.pixels_pbgra.data());
        if (::IsEqualGUID(target_format, GUID_WICPixelFormat32bppBGRA)) {
            write_hr = frame->WritePixels(img.height, tight_stride, total_bytes, raw_pixels);
        } else {
            ComPtr<IWICBitmap> wic_bmp;
            if (SUCCEEDED(wic_factory->CreateBitmapFromMemory(
                    img.width,
                    img.height,
                    GUID_WICPixelFormat32bppBGRA,
                    tight_stride,
                    total_bytes,
                    raw_pixels,
                    &wic_bmp)) &&
                wic_bmp) {
                write_hr = frame->WriteSource(wic_bmp.Get(), nullptr);
            }
        }
    } else if (::IsEqualGUID(target_format, GUID_WICPixelFormat32bppBGRA)) {
        // Stream one unpremultiplied scanline at a time to avoid a full-frame straight_bgra buffer.
        std::vector<uint8_t> row_bgra(tight_stride);
        write_hr = S_OK;
        for (uint32_t y = 0; y < img.height; ++y) {
            const uint8_t* src_row = img.pixels_pbgra.data() + static_cast<size_t>(y) * img.stride;
            UnpremultiplyRowToStraightBgra(src_row, row_bgra.data(), img.width);
            write_hr = frame->WritePixels(1u, tight_stride, tight_stride, row_bgra.data());
            if (FAILED(write_hr)) {
                break;
            }
        }
    } else {
        std::vector<uint8_t> straight_bgra(static_cast<size_t>(total_bytes));
        for (uint32_t y = 0; y < img.height; ++y) {
            const uint8_t* src_row = img.pixels_pbgra.data() + static_cast<size_t>(y) * img.stride;
            uint8_t* dst_row = straight_bgra.data() + static_cast<size_t>(y) * tight_stride;
            UnpremultiplyRowToStraightBgra(src_row, dst_row, img.width);
        }
        ComPtr<IWICBitmap> wic_bmp;
        if (SUCCEEDED(wic_factory->CreateBitmapFromMemory(
                img.width,
                img.height,
                GUID_WICPixelFormat32bppBGRA,
                tight_stride,
                total_bytes,
                straight_bgra.data(),
                &wic_bmp)) &&
            wic_bmp) {
            write_hr = frame->WriteSource(wic_bmp.Get(), nullptr);
        }
    }

    if (FAILED(write_hr) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
        return false;
    }

    STATSTG stat{};
    if (FAILED(mem_stream->Stat(&stat, STATFLAG_NONAME)) || stat.cbSize.QuadPart == 0 ||
        stat.cbSize.QuadPart > 512ULL * 1024ULL * 1024ULL) {
        return false;
    }

    const auto png_size = static_cast<size_t>(stat.cbSize.QuadPart);
    HGLOBAL hglobal = nullptr;
    if (SUCCEEDED(::GetHGlobalFromStream(mem_stream.Get(), &hglobal)) && hglobal != nullptr) {
        os::ScopedGlobalLock lock(hglobal);
        if (!lock || lock.Size() < png_size) {
            return false;
        }
        out_png.resize(png_size);
        std::memcpy(out_png.data(), lock.Bytes(), png_size);
        return true;
    }

    const LARGE_INTEGER zero{};
    if (FAILED(mem_stream->Seek(zero, STREAM_SEEK_SET, nullptr))) {
        return false;
    }
    out_png.resize(png_size);
    ULONG bytes_read = 0;
    if (FAILED(mem_stream->Read(out_png.data(), static_cast<ULONG>(png_size), &bytes_read)) ||
        bytes_read != png_size) {
        out_png.clear();
        return false;
    }
    return true;
}

bool WritePngAndDelayedDibToClipboard(
    std::span<const uint8_t> png_bytes,
    uint32_t /*width*/,
    uint32_t /*height*/) {
    if (png_bytes.empty()) {
        return false;
    }

    const HWND clip_hwnd = EnsureCaptureClipboardHostHwnd();
    if (clip_hwnd == nullptr) {
        return false;
    }

    const UINT cf_png = ::RegisterClipboardFormatW(L"PNG");
    os::ScopedGlobalMem png_mem;
    if (cf_png != 0) {
        png_mem.Reset(os::CreateGlobalBuffer(png_bytes.data(), png_bytes.size(), false));
    }

    auto clip = os::ScopedClipboard::Open(clip_hwnd);
    if (!clip) {
        return false;
    }

    // EmptyClipboard synchronously sends WM_DESTROYCLIPBOARD to the previous owner (clearing any
    // previous delayed PNG buffer); store fallback bytes strictly AFTER EmptyClipboard succeeds.
    if (!::EmptyClipboard()) {
        return false;
    }

    bool png_ok = false;
    if (cf_png != 0 && png_mem) {
        png_ok = os::SetClipboardGlobalData(cf_png, png_mem);
    }

    ::SetLastError(ERROR_SUCCESS);
    const HANDLE delayed_handle = ::SetClipboardData(CF_DIBV5, nullptr);
    const bool dib_delayed_ok =
        (delayed_handle != nullptr) || (::GetLastError() == ERROR_SUCCESS);

    if (png_ok || !dib_delayed_ok) {
        // When "PNG" is already placed in the system clipboard, WM_RENDERFORMAT decodes CF_DIBV5
        // directly from GetClipboardData(cf_png) with zero duplicate std::vector residency.
        ClearDelayedClipboardPngBytes();
    } else {
        try {
            StoreDelayedClipboardPngBytes(
                std::vector<uint8_t>(png_bytes.begin(), png_bytes.end()));
        } catch (...) {
            ClearDelayedClipboardPngBytes();
        }
    }

    return png_ok || dib_delayed_ok;
}

bool WriteImageToClipboard(
    HWND /*owner_hwnd*/,
    IWICImagingFactory* wic_factory,
    const CpuDesktopSnapshot& img,
    bool is_opaque) {
    if (!img.IsValid()) {
        return false;
    }

    ComPtr<IWICImagingFactory> fallback_wic;
    IWICImagingFactory* effective_wic = wic_factory;
    if (effective_wic == nullptr) {
        if (auto wic_res = core::RenderEngine::CreateWorkerWicFactory()) {
            fallback_wic = std::move(wic_res.Value());
            effective_wic = fallback_wic.Get();
        }
    }
    if (effective_wic == nullptr) {
        return false;
    }

    std::vector<uint8_t> png_bytes;
    if (!EncodeSnapshotToPngBytes(effective_wic, img, png_bytes, is_opaque) || png_bytes.empty()) {
        return false;
    }
    return WritePngAndDelayedDibToClipboard(png_bytes, img.width, img.height);
}

bool WriteUnicodeTextToClipboard(
    HWND owner_hwnd,
    std::wstring_view text) {
    os::ScopedGlobalMem text_mem(os::CreateUnicodeTextGlobal(text));
    if (!text_mem) {
        return false;
    }

    const HWND effective_owner =
        (owner_hwnd != nullptr && ::IsWindow(owner_hwnd))
            ? owner_hwnd
            : EnsureCaptureClipboardHostHwnd();

    auto clip = os::ScopedClipboard::Open(effective_owner);
    if (!clip) {
        return false;
    }
    if (!::EmptyClipboard()) {
        return false;
    }
    return os::SetClipboardGlobalData(CF_UNICODETEXT, text_mem);
}

namespace {

[[nodiscard]] std::filesystem::path TryResolveCustomSaveDir(
    std::wstring_view custom_dir,
    bool ensure_exists) {
    while (!custom_dir.empty() &&
           (custom_dir.front() == L' ' || custom_dir.front() == L'\t' || custom_dir.front() == L'"')) {
        custom_dir.remove_prefix(1);
    }
    while (!custom_dir.empty() &&
           (custom_dir.back() == L' ' || custom_dir.back() == L'\t' || custom_dir.back() == L'"')) {
        custom_dir.remove_suffix(1);
    }
    if (custom_dir.empty()) {
        return {};
    }
    std::filesystem::path p(custom_dir);
    if (!ensure_exists) {
        return p;
    }
    if (os::FileSystemUtils::EnsureDirectoryExists(p)) {
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec) && !ec) {
            return p;
        }
    }
    return {};
}

} // namespace

std::filesystem::path ResolveScreenshotsSaveDir(
    std::wstring_view custom_dir,
    bool ensure_exists) {
    if (std::filesystem::path custom = TryResolveCustomSaveDir(custom_dir, ensure_exists);
        !custom.empty()) {
        return custom;
    }

    const DWORD kf_flags = ensure_exists ? KF_FLAG_CREATE : 0u;
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Screenshots, kf_flags, nullptr, &raw_path)) &&
        raw_path != nullptr && raw_path[0] != L'\0') {
        dir = raw_path;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
        raw_path = nullptr;
    }

    if (dir.empty()) {
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Pictures, kf_flags, nullptr, &raw_path)) &&
            raw_path != nullptr && raw_path[0] != L'\0') {
            dir = std::filesystem::path(raw_path) / L"Screenshots";
        }
        if (raw_path != nullptr) {
            ::CoTaskMemFree(raw_path);
            raw_path = nullptr;
        }
    }

    if (dir.empty()) {
        dir = os::FileSystemUtils::ResolveDataRootDirectory() / L"Screenshots";
    }

    if (ensure_exists) {
        (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
    }
    return dir;
}

std::filesystem::path ResolveScreenRecordingsSaveDir(
    std::wstring_view custom_dir,
    bool ensure_exists) {
    if (std::filesystem::path custom = TryResolveCustomSaveDir(custom_dir, ensure_exists);
        !custom.empty()) {
        return custom;
    }

    const DWORD kf_flags = ensure_exists ? KF_FLAG_CREATE : 0u;
    const std::wstring_view sub_dir = TrZhEn(L"屏幕录制", L"Screen Recordings");
    std::filesystem::path dir;
    PWSTR raw_path = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Videos, kf_flags, nullptr, &raw_path)) &&
        raw_path != nullptr && raw_path[0] != L'\0') {
        dir = std::filesystem::path(raw_path) / sub_dir;
    }
    if (raw_path != nullptr) {
        ::CoTaskMemFree(raw_path);
        raw_path = nullptr;
    }

    if (dir.empty()) {
        dir = os::FileSystemUtils::ResolveDataRootDirectory() / L"Videos" / sub_dir;
    }

    if (ensure_exists) {
        (void)os::FileSystemUtils::EnsureDirectoryExists(dir);
    }
    return dir;
}

std::filesystem::path BuildUniqueTimestampedFilePath(
    const std::filesystem::path& dir,
    std::wstring_view prefix,
    std::wstring_view extension_with_dot) {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);

    const std::wstring safe_prefix =
        prefix.empty() ? std::wstring(L"Capture") : std::wstring(prefix);
    std::wstring ext(extension_with_dot);
    if (!ext.empty() && ext.front() != L'.') {
        ext.insert(ext.begin(), L'.');
    }

    const std::wstring base_stem = std::format(
        L"{}_{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}",
        safe_prefix,
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond);

    std::error_code ec;
    std::filesystem::path candidate = dir / (base_stem + ext);
    if (!std::filesystem::exists(candidate, ec)) {
        return candidate;
    }

    for (uint32_t suffix = 2u; suffix < 10000u; ++suffix) {
        ec.clear();
        candidate = dir / std::format(L"{}_{}{}", base_stem, suffix, ext);
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }

    return dir / std::format(L"{}_{}{}", base_stem, ::GetTickCount64(), ext);
}

std::wstring SanitizeFileComponent(std::wstring_view raw_name) {
    std::wstring out;
    out.reserve((std::min)(raw_name.size(), kMaxSanitizedComponentChars));

    for (wchar_t ch : raw_name) {
        if (ch < 32 || ch == 127 || ch == L'<' || ch == L'>' || ch == L':' ||
            ch == L'"' || ch == L'/' || ch == L'\\' || ch == L'|' ||
            ch == L'?' || ch == L'*') {
            continue;
        }
        if (out.empty() && ch == L' ') {
            continue;
        }
        out.push_back(ch);
    }

    auto trim_trailing = [&out]() noexcept {
        while (!out.empty() && (out.back() == L' ' || out.back() == L'.')) {
            out.pop_back();
        }
    };

    trim_trailing();
    if (out.size() > kMaxSanitizedComponentChars) {
        out.resize(kMaxSanitizedComponentChars);
        if (!out.empty() && os::IsHighSurrogateChar(out.back())) {
            out.pop_back();
        }
        trim_trailing();
    }

    if (out.empty() || out == L"." || out == L".." || IsDosReservedDeviceStem(out)) {
        return L"Track";
    }
    return out;
}

void TrimTransientCaptureMemory(
    core::RenderEngine* render_engine,
    bool unload_delay_dlls) noexcept {
    try {
        if (render_engine != nullptr) {
            render_engine->TrimDxgiDevice();
        }
        winrt::clear_factory_cache();
        // COM's CoFreeUnusedLibrariesEx(0, 0) uses a two-pass state machine:
        // Pass 1 moves idle DLLs to the unload candidate list; Pass 2 calls FreeLibrary.
        ::CoFreeUnusedLibrariesEx(0, 0);
        ::CoFreeUnusedLibrariesEx(0, 0);

#if defined(_MSC_VER)
        if (unload_delay_dlls) {
            auto unload_delay_dll = [](const char* target_dll) noexcept {
                const auto* base = reinterpret_cast<const uint8_t*>(&__ImageBase);
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
                    return;
                }
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
                if (nt->Signature != IMAGE_NT_SIGNATURE) {
                    return;
                }
                const auto& dir =
                    nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
                if (dir.VirtualAddress == 0 || dir.Size < sizeof(ImgDelayDescr)) {
                    return;
                }
                for (const auto* descr =
                         reinterpret_cast<const ImgDelayDescr*>(base + dir.VirtualAddress);
                     descr->rvaDLLName != 0;
                     ++descr) {
                    const auto* dll_name =
                        reinterpret_cast<const char*>(base + descr->rvaDLLName);
                    if (::_stricmp(dll_name, target_dll) == 0) {
                        (void)::__FUnloadDelayLoadedDLL2(dll_name);
                        break;
                    }
                }
            };

            // Unload in reverse dependency order after MFShutdown & COM server unload.
            unload_delay_dll("mfreadwrite.dll");
            unload_delay_dll("mfplat.dll");
            unload_delay_dll("avrt.dll");
        }
#else
        (void)unload_delay_dlls;
#endif
    } catch (...) {
    }
}

} // namespace liteshell::plugins::screen_capture
