#include "os/pch.h"
#include "plugins/screen_capture/common/SelectionOverlayWindow.h"

#include "common/I18n.h"
#include "plugins/screen_capture/common/CaptureCommon.h"

namespace liteshell::plugins::screen_capture {

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kOverlayWindowClassName[] = L"LiteShell_ScreenCaptureOverlayWnd";
constexpr int32_t kMaxLassoStripHeightPx = 256;

enum class ToolbarItemKind : uint8_t {
    ModeRectangle = 0,
    ModeWindow,
    ActionOrModeFullscreen,
    ModeLasso,
    ActionAudioOnly,
    PromptLabel,
    Divider,
    ActionCancel,
};

struct ToolbarItem {
    ToolbarItemKind kind{ToolbarItemKind::Divider};
    std::wstring label;
    RectF bounds_local{};
    bool interactive{false};
};

[[nodiscard]] D2D1_RECT_F ToD2DRectF(const RectF& rc) noexcept {
    return D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
}

[[nodiscard]] RectI MakeInclusiveDragRect(PointI a, PointI b, const RectI& clamp_bounds) noexcept {
    if (clamp_bounds.IsEmpty()) {
        return {};
    }
    const int32_t x0 = std::clamp((std::min)(a.x, b.x), clamp_bounds.left, clamp_bounds.right - 1);
    const int32_t y0 = std::clamp((std::min)(a.y, b.y), clamp_bounds.top, clamp_bounds.bottom - 1);
    const int32_t x1 = std::clamp((std::max)(a.x, b.x) + 1, x0 + 1, clamp_bounds.right);
    const int32_t y1 = std::clamp((std::max)(a.y, b.y) + 1, y0 + 1, clamp_bounds.bottom);
    return RectI{x0, y0, x1, y1}.Intersect(clamp_bounds);
}

[[nodiscard]] PointI ClampScreenPoint(PointI pt, const RectI& bounds) noexcept {
    if (bounds.IsEmpty()) {
        return pt;
    }
    return PointI{
        std::clamp(pt.x, bounds.left, bounds.right - 1),
        std::clamp(pt.y, bounds.top, bounds.bottom - 1),
    };
}

[[nodiscard]] RectI ComputePointsBoundingRect(
    std::span<const PointI> pts,
    const RectI& clamp_bounds) noexcept {
    if (pts.empty() || clamp_bounds.IsEmpty()) {
        return {};
    }
    int32_t min_x = pts[0].x;
    int32_t min_y = pts[0].y;
    int32_t max_x = pts[0].x;
    int32_t max_y = pts[0].y;
    for (const PointI& pt : pts) {
        min_x = (std::min)(min_x, pt.x);
        min_y = (std::min)(min_y, pt.y);
        max_x = (std::max)(max_x, pt.x);
        max_y = (std::max)(max_y, pt.y);
    }
    return RectI{min_x, min_y, max_x + 1, max_y + 1}.Intersect(clamp_bounds);
}

} // namespace

struct SelectionOverlayWindow::Impl {
    ShellHostContext ctx{};
    OverlayPurpose purpose{OverlayPurpose::Snip};
    std::shared_ptr<const CpuDesktopSnapshot> snapshot;
    std::vector<WindowHitInfo> windows;
    CompletionCallback on_complete;

    OffscreenDibCanvas canvas;
    OffscreenD2DPatchRenderer patch_rt;
    ComPtr<ID2D1SolidColorBrush> solid_brush;
    ComPtr<IDWriteTextFormat> label_format;
    ComPtr<IDWriteTextFormat> close_icon_format;
    float cached_format_scale{0.0f};
    Language cached_format_lang{Language::ZhCN};
    bool buffer_dirty{true};

    SelectionShape active_mode{SelectionShape::Rectangle};
    bool completed{false};
    bool is_dragging{false};
    bool canvas_click_armed{false};
    int32_t hovered_toolbar_idx{-1};
    int32_t pressed_toolbar_idx{-1};

    PointI cursor_screen_px{};
    PointI drag_start_screen_px{};
    PointI drag_curr_screen_px{};
    RectI active_rect_screen_px{};
    HWND hovered_window_hwnd{nullptr};
    HMONITOR hovered_monitor_handle{nullptr};

    std::vector<PointI> lasso_points_screen_px;
    ComPtr<ID2D1PathGeometry> lasso_path_local;

    MonitorSnapshotInfo toolbar_monitor{};
    float ui_scale{1.0f};
    RectF toolbar_pill_local{};
    std::vector<ToolbarItem> toolbar_items;

    [[nodiscard]] PointI LocalToScreen(PointI local_pt) const noexcept {
        if (!snapshot) {
            return local_pt;
        }
        return local_pt.Offset(
            snapshot->virtual_bounds_px.left,
            snapshot->virtual_bounds_px.top);
    }

    [[nodiscard]] RectI ScreenToLocalRectI(const RectI& screen_rc) const noexcept {
        if (!snapshot || screen_rc.IsEmpty()) {
            return {};
        }
        return screen_rc.Offset(
            -snapshot->virtual_bounds_px.left,
            -snapshot->virtual_bounds_px.top);
    }

    [[nodiscard]] RectF ScreenToLocalRectF(const RectI& screen_rc) const noexcept {
        if (!snapshot || screen_rc.IsEmpty()) {
            return {};
        }
        const int32_t dx = -snapshot->virtual_bounds_px.left;
        const int32_t dy = -snapshot->virtual_bounds_px.top;
        return RectF{
            static_cast<float>(screen_rc.left + dx),
            static_cast<float>(screen_rc.top + dy),
            static_cast<float>(screen_rc.right + dx),
            static_cast<float>(screen_rc.bottom + dy),
        };
    }

    [[nodiscard]] PointF ScreenToLocalPointF(PointI screen_pt) const noexcept {
        if (!snapshot) {
            return PointF{static_cast<float>(screen_pt.x), static_cast<float>(screen_pt.y)};
        }
        return PointF{
            static_cast<float>(screen_pt.x - snapshot->virtual_bounds_px.left),
            static_cast<float>(screen_pt.y - snapshot->virtual_bounds_px.top),
        };
    }

    [[nodiscard]] MonitorSnapshotInfo FindMonitorForScreenPoint(PointI pt) const noexcept {
        if (!snapshot || snapshot->monitors.empty()) {
            MonitorSnapshotInfo fallback{};
            if (snapshot) {
                fallback.bounds_px = snapshot->virtual_bounds_px;
            }
            fallback.dpi = kDefaultSystemDpi;
            fallback.is_primary = true;
            return fallback;
        }

        for (const auto& mon : snapshot->monitors) {
            if (mon.bounds_px.Contains(pt)) {
                return mon;
            }
        }
        for (const auto& mon : snapshot->monitors) {
            if (mon.is_primary) {
                return mon;
            }
        }
        return snapshot->monitors.front();
    }

    [[nodiscard]] MonitorSnapshotInfo FindBestOverlapMonitor(const RectI& rect) const noexcept {
        if (!snapshot || snapshot->monitors.empty()) {
            return FindMonitorForScreenPoint(rect.Center());
        }

        int64_t best_area = -1;
        size_t best_idx = 0;
        for (size_t i = 0; i < snapshot->monitors.size(); ++i) {
            const RectI inter = rect.Intersect(snapshot->monitors[i].bounds_px);
            const int64_t area = inter.IsEmpty()
                                     ? 0
                                     : static_cast<int64_t>(inter.Width()) * inter.Height();
            if (area > best_area) {
                best_area = area;
                best_idx = i;
            }
        }
        return snapshot->monitors[best_idx];
    }

    void RebuildToolbarLayout() {
        if (!snapshot) {
            return;
        }

        ui_scale = std::clamp(GetDpiScaleFactor(toolbar_monitor.dpi), 1.0f, 4.0f);
        toolbar_items.clear();

        auto add_item = [this](ToolbarItemKind kind, std::wstring_view text, bool interactive) {
            ToolbarItem item{};
            item.kind = kind;
            item.label = text;
            item.interactive = interactive;
            toolbar_items.push_back(std::move(item));
        };

        if (purpose == OverlayPurpose::Snip) {
            add_item(ToolbarItemKind::ModeRectangle, TrZhEn(L"矩形", L"Rectangle"), true);
            add_item(ToolbarItemKind::ModeWindow, TrZhEn(L"窗口", L"Window"), true);
            add_item(ToolbarItemKind::ActionOrModeFullscreen, TrZhEn(L"全屏", L"Fullscreen"), true);
            add_item(ToolbarItemKind::ModeLasso, TrZhEn(L"套索", L"Lasso"), true);
            add_item(ToolbarItemKind::Divider, L"|", false);
            add_item(ToolbarItemKind::ActionCancel, L"✕", true);
        } else if (purpose == OverlayPurpose::RecordSelect) {
            add_item(ToolbarItemKind::ModeRectangle, TrZhEn(L"矩形", L"Rectangle"), true);
            add_item(ToolbarItemKind::ModeWindow, TrZhEn(L"窗口", L"Window"), true);
            add_item(ToolbarItemKind::ActionOrModeFullscreen, TrZhEn(L"全屏", L"Fullscreen"), true);
            add_item(ToolbarItemKind::ActionAudioOnly, TrZhEn(L"仅音频", L"Audio only"), true);
            add_item(ToolbarItemKind::Divider, L"|", false);
            add_item(ToolbarItemKind::ActionCancel, L"✕", true);
        } else {
            add_item(
                ToolbarItemKind::PromptLabel,
                TrZhEn(L"拖拽框选要提取文字的区域", L"Drag to select area to extract text"),
                false);
            add_item(ToolbarItemKind::Divider, L"|", false);
            add_item(ToolbarItemKind::ActionCancel, L"✕", true);
        }

        EnsureTextFormats();

        auto measure_text_w = [this](std::wstring_view text) noexcept -> float {
            if (text.empty() || ctx.brushFontCache == nullptr || !label_format) {
                return 0.0f;
            }
            auto layout = ctx.brushFontCache->CreateTextLayout(
                text, label_format.Get(), 4096.0f, 256.0f, false);
            if (!layout) {
                return 0.0f;
            }
            DWRITE_TEXT_METRICS metrics{};
            if (FAILED(layout->GetMetrics(&metrics))) {
                return 0.0f;
            }
            return std::ceil(metrics.widthIncludingTrailingWhitespace);
        };

        const float pad_x = std::round(6.0f * ui_scale);
        const float pad_y = std::round(5.0f * ui_scale);
        const float item_h = std::round(30.0f * ui_scale);
        const float pill_h = item_h + pad_y * 2.0f;
        const float gap = std::round(4.0f * ui_scale);

        auto item_width = [this, &measure_text_w](const ToolbarItem& item) noexcept -> float {
            const bool is_en = I18n::IsEnglish();
            switch (item.kind) {
                case ToolbarItemKind::ModeRectangle:
                case ToolbarItemKind::ModeWindow:
                case ToolbarItemKind::ActionOrModeFullscreen:
                case ToolbarItemKind::ModeLasso: {
                    const float measured = measure_text_w(item.label);
                    if (measured > 0.0f) {
                        return (std::max)(
                            std::round(58.0f * ui_scale),
                            measured + std::round(24.0f * ui_scale));
                    }
                    return std::round((is_en ? 88.0f : 58.0f) * ui_scale);
                }
                case ToolbarItemKind::ActionAudioOnly: {
                    const float measured = measure_text_w(item.label);
                    if (measured > 0.0f) {
                        return (std::max)(
                            std::round(70.0f * ui_scale),
                            measured + std::round(24.0f * ui_scale));
                    }
                    return std::round((is_en ? 94.0f : 70.0f) * ui_scale);
                }
                case ToolbarItemKind::PromptLabel: {
                    const float measured = measure_text_w(item.label);
                    if (measured > 0.0f) {
                        return (std::max)(
                            std::round(186.0f * ui_scale),
                            measured + std::round(28.0f * ui_scale));
                    }
                    return std::round((is_en ? 236.0f : 186.0f) * ui_scale);
                }
                case ToolbarItemKind::Divider:
                    return std::round(9.0f * ui_scale);
                case ToolbarItemKind::ActionCancel:
                    return std::round(32.0f * ui_scale);
            }
            return std::round(48.0f * ui_scale);
        };

        std::vector<float> item_widths(toolbar_items.size(), 0.0f);
        float total_w = pad_x * 2.0f;
        for (size_t i = 0; i < toolbar_items.size(); ++i) {
            item_widths[i] = item_width(toolbar_items[i]);
            total_w += item_widths[i];
            if (i + 1 < toolbar_items.size()) {
                total_w += gap;
            }
        }

        const RectF mon_local = ScreenToLocalRectF(toolbar_monitor.bounds_px);
        const float margin = std::round(8.0f * ui_scale);
        const float ideal_left = std::round(mon_local.left + (mon_local.Width() - total_w) * 0.5f);
        const float max_left = (std::max)(mon_local.left + margin, mon_local.right - total_w - margin);
        const float pill_left = std::clamp(ideal_left, mon_local.left + margin, max_left);
        const float ideal_top = std::round(mon_local.top + 24.0f * ui_scale);
        const float max_top = (std::max)(mon_local.top + margin, mon_local.bottom - pill_h - margin);
        const float pill_top = std::clamp(ideal_top, mon_local.top + margin, max_top);

        toolbar_pill_local = RectF::FromXYWH(pill_left, pill_top, total_w, pill_h);

        float cursor_x = pill_left + pad_x;
        const float item_top = pill_top + pad_y;
        for (size_t i = 0; i < toolbar_items.size(); ++i) {
            const float w = item_widths[i];
            toolbar_items[i].bounds_local = RectF::FromXYWH(cursor_x, item_top, w, item_h);
            cursor_x += w + gap;
        }
    }

    [[nodiscard]] int32_t HitTestToolbarButton(PointF local_pt) const noexcept {
        if (is_dragging || !toolbar_pill_local.Contains(local_pt)) {
            return -1;
        }
        for (size_t i = 0; i < toolbar_items.size(); ++i) {
            if (toolbar_items[i].interactive && toolbar_items[i].bounds_local.Contains(local_pt)) {
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }

    [[nodiscard]] bool IsPointInsideToolbarPill(PointF local_pt) const noexcept {
        return !is_dragging && toolbar_pill_local.Contains(local_pt);
    }

    void RebuildLassoGeometry() {
        lasso_path_local.Reset();
        if (ctx.renderEngine == nullptr || lasso_points_screen_px.size() < 3u) {
            return;
        }
        ID2D1Factory* factory = ctx.renderEngine->GetD2DFactory();
        if (factory == nullptr) {
            return;
        }

        ComPtr<ID2D1PathGeometry> geom;
        if (FAILED(factory->CreatePathGeometry(&geom)) || !geom) {
            return;
        }

        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geom->Open(&sink)) || !sink) {
            return;
        }

        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        const PointF p0 = ScreenToLocalPointF(lasso_points_screen_px[0]);
        sink->BeginFigure(D2D1::Point2F(p0.x, p0.y), D2D1_FIGURE_BEGIN_FILLED);
        for (size_t i = 1; i < lasso_points_screen_px.size(); ++i) {
            const PointF pt = ScreenToLocalPointF(lasso_points_screen_px[i]);
            sink->AddLine(D2D1::Point2F(pt.x, pt.y));
        }
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        if (SUCCEEDED(sink->Close())) {
            lasso_path_local = std::move(geom);
        }
    }

    bool UpdateHoverTargetAtCursor() {
        const RectI prev_rect = active_rect_screen_px;
        const HWND prev_hwnd = hovered_window_hwnd;
        const HMONITOR prev_mon = hovered_monitor_handle;

        const PointF local_pt = ScreenToLocalPointF(cursor_screen_px);
        if (IsPointInsideToolbarPill(local_pt)) {
            if (active_mode == SelectionShape::Window || active_mode == SelectionShape::Fullscreen) {
                active_rect_screen_px = {};
                hovered_window_hwnd = nullptr;
                hovered_monitor_handle = nullptr;
            }
            return prev_rect != active_rect_screen_px ||
                   prev_hwnd != hovered_window_hwnd ||
                   prev_mon != hovered_monitor_handle;
        }

        if (active_mode == SelectionShape::Window) {
            hovered_window_hwnd = nullptr;
            hovered_monitor_handle = nullptr;
            active_rect_screen_px = {};

            for (const auto& win : windows) {
                if (win.hwnd != nullptr && ::IsWindow(win.hwnd) &&
                    win.bounds_px.Contains(cursor_screen_px)) {
                    hovered_window_hwnd = win.hwnd;
                    active_rect_screen_px = win.bounds_px;
                    break;
                }
            }

            // In Snip window mode, highlight hovered monitor when cursor is over empty desktop.
            if (hovered_window_hwnd == nullptr && purpose == OverlayPurpose::Snip) {
                const MonitorSnapshotInfo mon = FindMonitorForScreenPoint(cursor_screen_px);
                hovered_monitor_handle = mon.handle;
                active_rect_screen_px = mon.bounds_px;
            }
        } else if (active_mode == SelectionShape::Fullscreen) {
            hovered_window_hwnd = nullptr;
            const MonitorSnapshotInfo mon = FindMonitorForScreenPoint(cursor_screen_px);
            hovered_monitor_handle = mon.handle;
            active_rect_screen_px = mon.bounds_px;
        }

        return prev_rect != active_rect_screen_px ||
               prev_hwnd != hovered_window_hwnd ||
               prev_mon != hovered_monitor_handle;
    }

    [[nodiscard]] LPCWSTR ResolveDesiredCursorId() const noexcept {
        const PointF local_pt = ScreenToLocalPointF(cursor_screen_px);
        if (HitTestToolbarButton(local_pt) >= 0 || IsPointInsideToolbarPill(local_pt)) {
            return IDC_ARROW;
        }

        if (active_mode == SelectionShape::Rectangle ||
            active_mode == SelectionShape::FreeformLasso) {
            return IDC_CROSS;
        }
        return IDC_ARROW;
    }

    void ApplyCursorNow() const noexcept {
        HCURSOR cur = ::LoadCursorW(nullptr, ResolveDesiredCursorId());
        if (cur != nullptr) {
            ::SetCursor(cur);
        }
    }

    bool InitializeSoftwareCanvas() {
        if (ctx.renderEngine == nullptr || !snapshot || !snapshot->IsValid()) {
            return false;
        }

        if (!canvas.Initialize(
                static_cast<int32_t>(snapshot->width),
                static_cast<int32_t>(snapshot->height))) {
            return false;
        }

        if (!patch_rt.Initialize(ctx.renderEngine)) {
            canvas.Reset();
            return false;
        }

        solid_brush.Reset();
        if (FAILED(patch_rt.dc->CreateSolidColorBrush(
                D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
                &solid_brush)) ||
            !solid_brush) {
            patch_rt.Reset();
            canvas.Reset();
            return false;
        }

        buffer_dirty = true;
        return true;
    }

    void EnsureTextFormats() noexcept {
        const Language cur_lang = I18n::GetLanguage();
        if (std::fabs(cached_format_scale - ui_scale) <= 0.001f &&
            cached_format_lang == cur_lang &&
            label_format && close_icon_format) {
            return;
        }
        label_format = CreateLocalUiTextFormat(
            ctx.renderEngine,
            ctx.brushFontCache,
            13.0f * ui_scale,
            DWRITE_FONT_WEIGHT_MEDIUM,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        close_icon_format = CreateLocalIconTextFormat(
            ctx.renderEngine,
            ctx.brushFontCache,
            11.5f * ui_scale);
        cached_format_scale = ui_scale;
        cached_format_lang = cur_lang;
    }

    [[nodiscard]] ID2D1SolidColorBrush* UseBrush(const ColorRgba& color) noexcept {
        if (!solid_brush) {
            return nullptr;
        }
        solid_brush->SetColor(D2D1::ColorF(color.r, color.g, color.b, color.a));
        return solid_brush.Get();
    }

    void RenderToOffscreenBuffer() {
        if (!snapshot || !snapshot->IsValid() || !canvas.IsValid() ||
            !patch_rt.IsValid() || !solid_brush || ctx.brushFontCache == nullptr) {
            return;
        }

        const RectI canvas_rc{0, 0, canvas.width, canvas.height};
        const ColorRgba accent_color = ctx.brushFontCache->GetBrushColor(core::ThemeBrushRole::Accent);
        const ColorRgba danger_color = ctx.brushFontCache->GetBrushColor(core::ThemeBrushRole::Danger);
        const ColorRgba white_color = ctx.brushFontCache->GetBrushColor(core::ThemeBrushRole::White);

        if (active_mode == SelectionShape::FreeformLasso &&
            lasso_points_screen_px.size() >= 2u) {
            CompositeDarkenedSnapshotToCanvas(*snapshot, RectI{}, 115u, canvas);

            const RectI bbox_screen = ComputePointsBoundingRect(
                lasso_points_screen_px,
                snapshot->virtual_bounds_px);
            const RectI bbox_local = ScreenToLocalRectI(bbox_screen).Intersect(canvas_rc);
            const float stroke_w = (std::max)(1.5f, std::round(2.0f * ui_scale));
            const int32_t stroke_pad = static_cast<int32_t>(std::ceil(stroke_w)) + 4;
            const RectI draw_bounds = bbox_local.Inflate(stroke_pad, stroke_pad).Intersect(canvas_rc);

            if (!draw_bounds.IsEmpty()) {
                const D2D1_BITMAP_PROPERTIES bmp_props = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                    96.0f,
                    96.0f);

                for (int32_t strip_top = draw_bounds.top;
                     strip_top < draw_bounds.bottom;
                     strip_top += kMaxLassoStripHeightPx) {
                    const int32_t strip_bot =
                        (std::min)(draw_bounds.bottom, strip_top + kMaxLassoStripHeightPx);
                    const RectI strip_rc{draw_bounds.left, strip_top, draw_bounds.right, strip_bot};

                    if (!patch_rt.DrawIntoCanvas(
                            canvas,
                            strip_rc,
                            /*upload_existing_pixels=*/true,
                            [&](ID2D1DeviceContext* d2d, const RectI& tile_rc) {
                                ComPtr<ID2D1Bitmap> strip_bmp;
                                ComPtr<ID2D1Layer> mask_layer;
                                RectI bright_strip{};

                                if (lasso_points_screen_px.size() >= 3u && lasso_path_local &&
                                    !bbox_local.IsEmpty()) {
                                    bright_strip = bbox_local.Intersect(tile_rc);
                                    if (!bright_strip.IsEmpty()) {
                                        const uint8_t* src_ptr =
                                            snapshot->pixels_pbgra.data() +
                                            static_cast<size_t>(bright_strip.top) * snapshot->stride +
                                            static_cast<size_t>(bright_strip.left) * 4u;
                                        (void)d2d->CreateBitmap(
                                            D2D1::SizeU(
                                                static_cast<UINT32>(bright_strip.Width()),
                                                static_cast<UINT32>(bright_strip.Height())),
                                            src_ptr,
                                            snapshot->stride,
                                            &bmp_props,
                                            &strip_bmp);
                                        (void)d2d->CreateLayer(nullptr, &mask_layer);
                                    }
                                }

                                if (lasso_points_screen_px.size() >= 3u && lasso_path_local) {
                                    if (strip_bmp && mask_layer) {
                                        const D2D1_RECT_F dst_rc = D2D1::RectF(
                                            static_cast<float>(bright_strip.left),
                                            static_cast<float>(bright_strip.top),
                                            static_cast<float>(bright_strip.right),
                                            static_cast<float>(bright_strip.bottom));
                                        d2d->PushLayer(
                                            D2D1::LayerParameters(dst_rc, lasso_path_local.Get()),
                                            mask_layer.Get());
                                        d2d->DrawBitmap(
                                            strip_bmp.Get(),
                                            &dst_rc,
                                            1.0f,
                                            D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                                        d2d->PopLayer();
                                    }
                                    if (ID2D1SolidColorBrush* br = UseBrush(accent_color)) {
                                        d2d->DrawGeometry(lasso_path_local.Get(), br, stroke_w);
                                    }
                                } else if (ID2D1SolidColorBrush* br = UseBrush(accent_color)) {
                                    const PointF p0 = ScreenToLocalPointF(lasso_points_screen_px[0]);
                                    const PointF p1 = ScreenToLocalPointF(lasso_points_screen_px[1]);
                                    d2d->DrawLine(
                                        D2D1::Point2F(p0.x, p0.y),
                                        D2D1::Point2F(p1.x, p1.y),
                                        br,
                                        stroke_w);
                                }
                            })) {
                        break;
                    }
                }
            }
        } else {
            const RectI sel_px = ScreenToLocalRectI(active_rect_screen_px).Intersect(canvas_rc);
            CompositeDarkenedSnapshotToCanvas(*snapshot, sel_px, 115u, canvas);

            if (!sel_px.IsEmpty()) {
                const int32_t t = (std::max)(2, static_cast<int32_t>(std::lround(2.0f * ui_scale)));
                const int32_t x_left = std::clamp(sel_px.left - t, 0, (std::max)(0, canvas.width - t));
                const int32_t x_right =
                    std::clamp(sel_px.right + t, (std::min)(canvas.width, t), canvas.width);
                const int32_t y_top = std::clamp(sel_px.top - t, 0, (std::max)(0, canvas.height - t));
                const int32_t y_bot =
                    std::clamp(sel_px.bottom + t, (std::min)(canvas.height, t), canvas.height);

                FillCanvasRect(
                    canvas,
                    RectI{x_left, y_top, x_right, (std::min)(canvas.height, y_top + t)},
                    accent_color);
                FillCanvasRect(
                    canvas,
                    RectI{x_left, (std::max)(0, y_bot - t), x_right, y_bot},
                    accent_color);
                FillCanvasRect(
                    canvas,
                    RectI{x_left, y_top, (std::min)(canvas.width, x_left + t), y_bot},
                    accent_color);
                FillCanvasRect(
                    canvas,
                    RectI{(std::max)(0, x_right - t), y_top, x_right, y_bot},
                    accent_color);
            }
        }

        // Draw floating Win11 rounded toolbar pill when not actively dragging a selection.
        if (!is_dragging && !toolbar_pill_local.IsEmpty()) {
            const float scale = ui_scale;
            const int32_t pad_px = static_cast<int32_t>(std::ceil(6.0f * scale)) + 4;
            const RectI pill_bind = RectI{
                static_cast<int32_t>(std::floor(toolbar_pill_local.left)) - pad_px,
                static_cast<int32_t>(std::floor(toolbar_pill_local.top)) - pad_px,
                static_cast<int32_t>(std::ceil(toolbar_pill_local.right)) + pad_px,
                static_cast<int32_t>(std::ceil(toolbar_pill_local.bottom)) + pad_px,
            }.Intersect(canvas_rc);

            if (!pill_bind.IsEmpty()) {
                EnsureTextFormats();
                (void)patch_rt.DrawIntoCanvas(
                    canvas,
                    pill_bind,
                    /*upload_existing_pixels=*/true,
                    [&](ID2D1DeviceContext* d2d, const RectI&) {
                        const float pill_radius = std::round(8.0f * scale);
                        const float item_radius = std::round(6.0f * scale);

                        if (ID2D1SolidColorBrush* br = UseBrush(ColorRgba::FromBytes(0, 0, 0, 72))) {
                            const RectF shadow_rc = toolbar_pill_local.Offset(0.0f, 2.0f * scale)
                                                        .Inflate(1.0f * scale, 1.0f * scale);
                            d2d->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    ToD2DRectF(shadow_rc),
                                    pill_radius + 1.0f,
                                    pill_radius + 1.0f),
                                br);
                        }

                        if (ID2D1SolidColorBrush* br = UseBrush(ColorRgba::FromBytes(32, 33, 37, 242))) {
                            d2d->FillRoundedRectangle(
                                D2D1::RoundedRect(ToD2DRectF(toolbar_pill_local), pill_radius, pill_radius),
                                br);
                        }

                        if (ID2D1SolidColorBrush* br = UseBrush(ColorRgba::FromBytes(255, 255, 255, 34))) {
                            d2d->DrawRoundedRectangle(
                                D2D1::RoundedRect(ToD2DRectF(toolbar_pill_local), pill_radius, pill_radius),
                                br,
                                1.0f);
                        }

                        const ColorRgba active_bg = ColorRgba::FromBytes(255, 255, 255, 30);
                        const ColorRgba hover_bg = ColorRgba::FromBytes(255, 255, 255, 20);
                        const ColorRgba press_bg = ColorRgba::FromBytes(255, 255, 255, 12);
                        const ColorRgba divider_col = ColorRgba::FromBytes(255, 255, 255, 42);
                        const ColorRgba muted_text = ColorRgba::FromBytes(226, 228, 234, 235);

                        for (size_t i = 0; i < toolbar_items.size(); ++i) {
                            const ToolbarItem& item = toolbar_items[i];
                            const RectF& rc = item.bounds_local;

                            if (item.kind == ToolbarItemKind::Divider) {
                                if (ID2D1SolidColorBrush* br = UseBrush(divider_col)) {
                                    const float cx = std::round(rc.Center().x) + 0.5f;
                                    const float vpad = std::round(6.0f * scale);
                                    d2d->DrawLine(
                                        D2D1::Point2F(cx, rc.top + vpad),
                                        D2D1::Point2F(cx, rc.bottom - vpad),
                                        br,
                                        1.0f);
                                }
                                continue;
                            }

                            bool is_active_mode = false;
                            if (item.kind == ToolbarItemKind::ModeRectangle) {
                                is_active_mode = (active_mode == SelectionShape::Rectangle);
                            } else if (item.kind == ToolbarItemKind::ModeWindow) {
                                is_active_mode = (active_mode == SelectionShape::Window);
                            } else if (item.kind == ToolbarItemKind::ModeLasso) {
                                is_active_mode = (active_mode == SelectionShape::FreeformLasso);
                            } else if (item.kind == ToolbarItemKind::ActionOrModeFullscreen &&
                                       purpose == OverlayPurpose::RecordSelect &&
                                       snapshot->monitors.size() > 1u) {
                                is_active_mode = (active_mode == SelectionShape::Fullscreen);
                            }

                            const bool is_hovered = (static_cast<int32_t>(i) == hovered_toolbar_idx);
                            const bool is_pressed = (static_cast<int32_t>(i) == pressed_toolbar_idx);

                            if (item.interactive) {
                                bool has_fill = false;
                                ColorRgba fill_col{};
                                if (item.kind == ToolbarItemKind::ActionCancel &&
                                    (is_hovered || is_pressed)) {
                                    fill_col = danger_color;
                                    has_fill = true;
                                } else if (is_pressed && is_hovered) {
                                    fill_col = press_bg;
                                    has_fill = true;
                                } else if (is_active_mode) {
                                    fill_col = active_bg;
                                    has_fill = true;
                                } else if (is_hovered) {
                                    fill_col = hover_bg;
                                    has_fill = true;
                                }

                                if (has_fill) {
                                    if (ID2D1SolidColorBrush* br = UseBrush(fill_col)) {
                                        d2d->FillRoundedRectangle(
                                            D2D1::RoundedRect(ToD2DRectF(rc), item_radius, item_radius),
                                            br);
                                    }
                                }

                                if (is_active_mode) {
                                    if (ID2D1SolidColorBrush* br = UseBrush(accent_color)) {
                                        const float bar_w = std::round(16.0f * scale);
                                        const float bar_h = (std::max)(2.0f, std::round(2.5f * scale));
                                        const float bar_x = rc.Center().x - bar_w * 0.5f;
                                        const float bar_y = rc.bottom - bar_h - 1.0f;
                                        d2d->FillRoundedRectangle(
                                            D2D1::RoundedRect(
                                                D2D1::RectF(bar_x, bar_y, bar_x + bar_w, bar_y + bar_h),
                                                bar_h * 0.5f,
                                                bar_h * 0.5f),
                                            br);
                                    }
                                }
                            }

                            if (item.kind == ToolbarItemKind::ActionCancel) {
                                if (close_icon_format) {
                                    if (ID2D1SolidColorBrush* br = UseBrush(white_color)) {
                                        const wchar_t close_glyph[2] = {
                                            static_cast<wchar_t>(core::FluentIconGlyph::ChromeClose),
                                            L'\0',
                                        };
                                        d2d->DrawText(
                                            close_glyph,
                                            1u,
                                            close_icon_format.Get(),
                                            ToD2DRectF(rc),
                                            br,
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
                                    }
                                }
                            } else if (label_format && !item.label.empty()) {
                                const ColorRgba txt_col = item.interactive ? white_color : muted_text;
                                if (ID2D1SolidColorBrush* br = UseBrush(txt_col)) {
                                    d2d->DrawText(
                                        item.label.data(),
                                        static_cast<UINT32>(item.label.size()),
                                        label_format.Get(),
                                        ToD2DRectF(rc),
                                        br,
                                        D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                                }
                            }
                        }
                    });
            }
        }
    }
};

SelectionOverlayWindow::SelectionOverlayWindow()
    : impl_(std::make_unique<Impl>()) {}

SelectionOverlayWindow::~SelectionOverlayWindow() noexcept {
    CloseOverlay();
}

bool SelectionOverlayWindow::Start(
    const ShellHostContext& ctx,
    OverlayPurpose purpose,
    std::shared_ptr<const CpuDesktopSnapshot> frozen_snapshot,
    std::vector<WindowHitInfo> window_list,
    CompletionCallback on_complete) {
    CloseOverlay();

    if (ctx.renderEngine == nullptr || ctx.brushFontCache == nullptr ||
        !frozen_snapshot || !frozen_snapshot->IsValid()) {
        return false;
    }

    impl_->ctx = ctx;
    impl_->purpose = purpose;
    impl_->snapshot = std::move(frozen_snapshot);
    impl_->windows = std::move(window_list);
    impl_->on_complete = std::move(on_complete);
    impl_->completed = false;
    impl_->is_dragging = false;
    impl_->canvas_click_armed = false;
    impl_->hovered_toolbar_idx = -1;
    impl_->pressed_toolbar_idx = -1;
    impl_->active_mode = SelectionShape::Rectangle;
    impl_->active_rect_screen_px = {};
    impl_->hovered_window_hwnd = nullptr;
    impl_->hovered_monitor_handle = nullptr;
    impl_->lasso_points_screen_px.clear();
    impl_->lasso_path_local.Reset();

    POINT cursor_pt{};
    if (!::GetCursorPos(&cursor_pt)) {
        const PointI center = impl_->snapshot->virtual_bounds_px.Center();
        cursor_pt = POINT{center.x, center.y};
    }
    impl_->cursor_screen_px =
        ClampScreenPoint(PointI{cursor_pt.x, cursor_pt.y}, impl_->snapshot->virtual_bounds_px);
    impl_->toolbar_monitor = impl_->FindMonitorForScreenPoint(impl_->cursor_screen_px);
    impl_->RebuildToolbarLayout();
    impl_->hovered_toolbar_idx =
        impl_->HitTestToolbarButton(impl_->ScreenToLocalPointF(impl_->cursor_screen_px));

    if (!impl_->InitializeSoftwareCanvas()) {
        CloseOverlay();
        return false;
    }

    os::WindowCreateParams create_params{};
    create_params.class_name = kOverlayWindowClassName;
    create_params.window_name = L"";
    create_params.style = WS_POPUP;
    create_params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
    create_params.bounds = impl_->snapshot->virtual_bounds_px;
    create_params.cursor = ::LoadCursorW(nullptr, IDC_CROSS);

    if (!Create(create_params)) {
        CloseOverlay();
        return false;
    }

    (void)SetCornerPreference(os::WindowCornerMode::DoNotRound);

    // Pre-render the initial frozen desktop frame into the offscreen DIB before showing HWND.
    impl_->RenderToOffscreenBuffer();
    impl_->buffer_dirty = false;

    Show(SW_SHOW);
    ::UpdateWindow(GetHwnd());
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE);
    (void)ForceActivateWindow();
    impl_->ApplyCursorNow();
    return true;
}

void SelectionOverlayWindow::CloseOverlay() noexcept {
    if (!impl_) {
        return;
    }
    impl_->completed = true;
    impl_->on_complete = nullptr;
    impl_->is_dragging = false;
    impl_->canvas_click_armed = false;
    impl_->pressed_toolbar_idx = -1;

    if (GetHwnd() != nullptr && ::GetCapture() == GetHwnd()) {
        ::ReleaseCapture();
    }

    impl_->lasso_path_local.Reset();
    impl_->solid_brush.Reset();
    impl_->label_format.Reset();
    impl_->close_icon_format.Reset();
    impl_->cached_format_scale = 0.0f;
    impl_->patch_rt.Reset();
    impl_->canvas.Reset();
    impl_->snapshot.reset();

    impl_->windows.clear();
    impl_->windows.shrink_to_fit();
    impl_->lasso_points_screen_px.clear();
    impl_->lasso_points_screen_px.shrink_to_fit();
    impl_->toolbar_items.clear();
    impl_->toolbar_items.shrink_to_fit();

    Destroy();
}

void SelectionOverlayWindow::OnDeviceLostRecovered() {
    if (!impl_ || impl_->completed || !IsValid()) {
        return;
    }
    impl_->solid_brush.Reset();
    if (impl_->patch_rt.Initialize(impl_->ctx.renderEngine)) {
        (void)impl_->patch_rt.dc->CreateSolidColorBrush(
            D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
            &impl_->solid_brush);
    }
    impl_->label_format.Reset();
    impl_->close_icon_format.Reset();
    impl_->cached_format_scale = 0.0f;
    impl_->buffer_dirty = true;
    ::InvalidateRect(GetHwnd(), nullptr, FALSE);
}

std::optional<LRESULT> SelectionOverlayWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (!impl_) {
        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    auto finish_session = [this](SelectionResult result) {
        if (!impl_ || impl_->completed) {
            return;
        }
        impl_->completed = true;
        auto cb = std::move(impl_->on_complete);
        CloseOverlay();
        if (cb) {
            cb(std::move(result));
        }
    };

    auto request_repaint = [this]() noexcept {
        if (impl_ && IsValid()) {
            impl_->buffer_dirty = true;
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    };

    switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_DPICHANGED:
            // Keep overlay spanning the entire physical virtual desktop at 1:1 96-DPI pixel coordinates.
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                impl_->ApplyCursorNow();
                return TRUE;
            }
            break;

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (wparam == VK_ESCAPE) {
                finish_session(SelectionResult{});
                return 0;
            }
            break;

        case WM_RBUTTONDOWN:
            return 0;

        case WM_RBUTTONUP:
            finish_session(SelectionResult{});
            return 0;

        case WM_CLOSE:
            finish_session(SelectionResult{});
            return 0;

        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(lparam) != GetHwnd() && !impl_->completed) {
                if (impl_->is_dragging || impl_->canvas_click_armed || impl_->pressed_toolbar_idx >= 0) {
                    impl_->is_dragging = false;
                    impl_->canvas_click_armed = false;
                    impl_->pressed_toolbar_idx = -1;
                    request_repaint();
                }
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!impl_->snapshot || impl_->completed) {
                return 0;
            }

            const PointI local_pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            impl_->cursor_screen_px = ClampScreenPoint(
                impl_->LocalToScreen(local_pt),
                impl_->snapshot->virtual_bounds_px);

            bool dirty = false;

            if (impl_->pressed_toolbar_idx >= 0) {
                const int32_t hit = impl_->HitTestToolbarButton(
                    PointF{static_cast<float>(local_pt.x), static_cast<float>(local_pt.y)});
                if (hit != impl_->hovered_toolbar_idx) {
                    impl_->hovered_toolbar_idx = hit;
                    dirty = true;
                }
                impl_->ApplyCursorNow();
                if (dirty) {
                    request_repaint();
                }
                return 0;
            }

            if (impl_->is_dragging) {
                impl_->drag_curr_screen_px = impl_->cursor_screen_px;
                if (impl_->active_mode == SelectionShape::Rectangle) {
                    RectI dragged = MakeInclusiveDragRect(
                        impl_->drag_start_screen_px,
                        impl_->drag_curr_screen_px,
                        impl_->snapshot->virtual_bounds_px);
                    if (impl_->purpose == OverlayPurpose::RecordSelect && !dragged.IsEmpty()) {
                        const MonitorSnapshotInfo best_mon =
                            impl_->FindBestOverlapMonitor(dragged);
                        dragged = dragged.Intersect(best_mon.bounds_px);
                    }
                    if (dragged != impl_->active_rect_screen_px) {
                        impl_->active_rect_screen_px = dragged;
                        dirty = true;
                    }
                } else if (impl_->active_mode == SelectionShape::FreeformLasso) {
                    if (impl_->lasso_points_screen_px.empty()) {
                        impl_->lasso_points_screen_px.push_back(impl_->cursor_screen_px);
                        dirty = true;
                    } else {
                        const PointI prev = impl_->lasso_points_screen_px.back();
                        const int64_t dx = static_cast<int64_t>(impl_->cursor_screen_px.x) - prev.x;
                        const int64_t dy = static_cast<int64_t>(impl_->cursor_screen_px.y) - prev.y;
                        if (dx * dx + dy * dy >= 4) {
                            impl_->lasso_points_screen_px.push_back(impl_->cursor_screen_px);
                            impl_->RebuildLassoGeometry();
                            dirty = true;
                        }
                    }
                }
                impl_->ApplyCursorNow();
                if (dirty) {
                    request_repaint();
                }
                return 0;
            }

            // Idle / hover movement: relocate toolbar if cursor crossed onto another monitor.
            const MonitorSnapshotInfo cur_mon =
                impl_->FindMonitorForScreenPoint(impl_->cursor_screen_px);
            if (cur_mon.bounds_px != impl_->toolbar_monitor.bounds_px) {
                impl_->toolbar_monitor = cur_mon;
                impl_->RebuildToolbarLayout();
                dirty = true;
            }

            const int32_t hit_btn = impl_->HitTestToolbarButton(
                impl_->ScreenToLocalPointF(impl_->cursor_screen_px));
            if (hit_btn != impl_->hovered_toolbar_idx) {
                impl_->hovered_toolbar_idx = hit_btn;
                dirty = true;
            }

            if (impl_->UpdateHoverTargetAtCursor()) {
                dirty = true;
            }

            impl_->ApplyCursorNow();
            if (dirty) {
                request_repaint();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (!impl_->snapshot || impl_->completed) {
                return 0;
            }

            const PointI local_pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            impl_->cursor_screen_px = ClampScreenPoint(
                impl_->LocalToScreen(local_pt),
                impl_->snapshot->virtual_bounds_px);
            const PointF local_pt_f = impl_->ScreenToLocalPointF(impl_->cursor_screen_px);

            const int32_t hit_btn = impl_->HitTestToolbarButton(local_pt_f);
            if (hit_btn >= 0) {
                impl_->pressed_toolbar_idx = hit_btn;
                impl_->hovered_toolbar_idx = hit_btn;
                ::SetCapture(GetHwnd());
                request_repaint();
                return 0;
            }

            if (impl_->IsPointInsideToolbarPill(local_pt_f)) {
                return 0;
            }

            if (impl_->active_mode == SelectionShape::Rectangle) {
                impl_->is_dragging = true;
                impl_->drag_start_screen_px = impl_->cursor_screen_px;
                impl_->drag_curr_screen_px = impl_->cursor_screen_px;
                impl_->active_rect_screen_px = {};
                ::SetCapture(GetHwnd());
                impl_->ApplyCursorNow();
                request_repaint();
            } else if (impl_->active_mode == SelectionShape::FreeformLasso) {
                impl_->is_dragging = true;
                impl_->lasso_points_screen_px.clear();
                impl_->lasso_points_screen_px.push_back(impl_->cursor_screen_px);
                impl_->lasso_path_local.Reset();
                ::SetCapture(GetHwnd());
                impl_->ApplyCursorNow();
                request_repaint();
            } else if (impl_->active_mode == SelectionShape::Window ||
                       impl_->active_mode == SelectionShape::Fullscreen) {
                (void)impl_->UpdateHoverTargetAtCursor();
                impl_->canvas_click_armed = true;
                ::SetCapture(GetHwnd());
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (!impl_->snapshot || impl_->completed) {
                return 0;
            }

            const PointI local_pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            impl_->cursor_screen_px = ClampScreenPoint(
                impl_->LocalToScreen(local_pt),
                impl_->snapshot->virtual_bounds_px);
            const PointF local_pt_f = impl_->ScreenToLocalPointF(impl_->cursor_screen_px);

            // Snapshot & clear mouse-down state BEFORE ReleaseCapture() synchronously sends WM_CAPTURECHANGED.
            const int32_t pressed_idx = impl_->pressed_toolbar_idx;
            const bool was_dragging = impl_->is_dragging;
            const bool was_click_armed = impl_->canvas_click_armed;
            impl_->pressed_toolbar_idx = -1;
            impl_->is_dragging = false;
            impl_->canvas_click_armed = false;

            if (::GetCapture() == GetHwnd()) {
                ::ReleaseCapture();
            }

            if (pressed_idx >= 0) {
                const int32_t release_hit = impl_->HitTestToolbarButton(local_pt_f);
                impl_->hovered_toolbar_idx = release_hit;

                if (release_hit == pressed_idx &&
                    static_cast<size_t>(release_hit) < impl_->toolbar_items.size()) {
                    const ToolbarItemKind kind =
                        impl_->toolbar_items[static_cast<size_t>(release_hit)].kind;

                    switch (kind) {
                        case ToolbarItemKind::ActionCancel:
                            finish_session(SelectionResult{});
                            return 0;

                        case ToolbarItemKind::ActionAudioOnly: {
                            SelectionResult res{};
                            res.accepted = true;
                            res.shape = SelectionShape::AudioOnly;
                            finish_session(std::move(res));
                            return 0;
                        }

                        case ToolbarItemKind::ActionOrModeFullscreen: {
                            if (impl_->purpose == OverlayPurpose::Snip) {
                                SelectionResult res{};
                                res.accepted = true;
                                res.shape = SelectionShape::Fullscreen;
                                res.rect_px = impl_->snapshot->virtual_bounds_px;
                                finish_session(std::move(res));
                                return 0;
                            }
                            if (impl_->purpose == OverlayPurpose::RecordSelect) {
                                if (impl_->snapshot->monitors.size() <= 1u) {
                                    const MonitorSnapshotInfo mon =
                                        impl_->FindMonitorForScreenPoint(impl_->cursor_screen_px);
                                    SelectionResult res{};
                                    res.accepted = true;
                                    res.shape = SelectionShape::Fullscreen;
                                    res.rect_px = mon.bounds_px;
                                    res.target_monitor = mon.handle;
                                    finish_session(std::move(res));
                                    return 0;
                                }
                                impl_->active_mode = SelectionShape::Fullscreen;
                                impl_->active_rect_screen_px = {};
                                impl_->lasso_points_screen_px.clear();
                                impl_->lasso_path_local.Reset();
                                (void)impl_->UpdateHoverTargetAtCursor();
                            }
                            break;
                        }

                        case ToolbarItemKind::ModeRectangle:
                            impl_->active_mode = SelectionShape::Rectangle;
                            impl_->active_rect_screen_px = {};
                            impl_->hovered_window_hwnd = nullptr;
                            impl_->hovered_monitor_handle = nullptr;
                            impl_->lasso_points_screen_px.clear();
                            impl_->lasso_path_local.Reset();
                            break;

                        case ToolbarItemKind::ModeWindow:
                            impl_->active_mode = SelectionShape::Window;
                            impl_->active_rect_screen_px = {};
                            impl_->lasso_points_screen_px.clear();
                            impl_->lasso_path_local.Reset();
                            (void)impl_->UpdateHoverTargetAtCursor();
                            break;

                        case ToolbarItemKind::ModeLasso:
                            impl_->active_mode = SelectionShape::FreeformLasso;
                            impl_->active_rect_screen_px = {};
                            impl_->hovered_window_hwnd = nullptr;
                            impl_->hovered_monitor_handle = nullptr;
                            impl_->lasso_points_screen_px.clear();
                            impl_->lasso_path_local.Reset();
                            break;

                        default:
                            break;
                    }
                }

                impl_->ApplyCursorNow();
                request_repaint();
                return 0;
            }

            if (was_dragging) {
                impl_->drag_curr_screen_px = impl_->cursor_screen_px;

                if (impl_->active_mode == SelectionShape::Rectangle) {
                    RectI rect = MakeInclusiveDragRect(
                        impl_->drag_start_screen_px,
                        impl_->drag_curr_screen_px,
                        impl_->snapshot->virtual_bounds_px);
                    HMONITOR target_mon = nullptr;

                    int32_t min_dim = 4;
                    if (impl_->purpose == OverlayPurpose::RecordSelect) {
                        min_dim = 16;
                        if (!rect.IsEmpty()) {
                            const MonitorSnapshotInfo best_mon =
                                impl_->FindBestOverlapMonitor(rect);
                            target_mon = best_mon.handle;
                            rect = rect.Intersect(best_mon.bounds_px);
                        }
                    } else if (impl_->purpose == OverlayPurpose::TextExtractSelect) {
                        min_dim = 8;
                    }

                    if (rect.Width() >= min_dim && rect.Height() >= min_dim) {
                        SelectionResult res{};
                        res.accepted = true;
                        res.shape = SelectionShape::Rectangle;
                        res.rect_px = rect;
                        res.target_monitor = target_mon;
                        finish_session(std::move(res));
                        return 0;
                    }

                    impl_->active_rect_screen_px = {};
                    impl_->ApplyCursorNow();
                    request_repaint();
                    return 0;
                }

                if (impl_->active_mode == SelectionShape::FreeformLasso) {
                    const RectI bbox = ComputePointsBoundingRect(
                        impl_->lasso_points_screen_px,
                        impl_->snapshot->virtual_bounds_px);

                    if (impl_->lasso_points_screen_px.size() >= 3u &&
                        bbox.Width() >= 4 && bbox.Height() >= 4) {
                        SelectionResult res{};
                        res.accepted = true;
                        res.shape = SelectionShape::FreeformLasso;
                        res.rect_px = bbox;
                        res.lasso_points_px = std::move(impl_->lasso_points_screen_px);
                        finish_session(std::move(res));
                        return 0;
                    }

                    impl_->lasso_points_screen_px.clear();
                    impl_->lasso_path_local.Reset();
                    impl_->ApplyCursorNow();
                    request_repaint();
                    return 0;
                }
            }

            if (was_click_armed) {
                if (!impl_->IsPointInsideToolbarPill(local_pt_f)) {
                    (void)impl_->UpdateHoverTargetAtCursor();
                    if (impl_->active_mode == SelectionShape::Window) {
                        const bool valid_hit =
                            (impl_->purpose == OverlayPurpose::RecordSelect)
                                ? (impl_->hovered_window_hwnd != nullptr &&
                                   ::IsWindow(impl_->hovered_window_hwnd) &&
                                   !impl_->active_rect_screen_px.IsEmpty())
                                : !impl_->active_rect_screen_px.IsEmpty();

                        if (valid_hit) {
                            SelectionResult res{};
                            res.accepted = true;
                            res.shape = SelectionShape::Window;
                            res.rect_px = impl_->active_rect_screen_px;
                            res.target_window = impl_->hovered_window_hwnd;
                            res.target_monitor =
                                (impl_->hovered_window_hwnd != nullptr)
                                    ? ::MonitorFromWindow(
                                          impl_->hovered_window_hwnd,
                                          MONITOR_DEFAULTTONEAREST)
                                    : impl_->hovered_monitor_handle;
                            finish_session(std::move(res));
                            return 0;
                        }
                    } else if (impl_->active_mode == SelectionShape::Fullscreen &&
                               !impl_->active_rect_screen_px.IsEmpty()) {
                        SelectionResult res{};
                        res.accepted = true;
                        res.shape = SelectionShape::Fullscreen;
                        res.rect_px = impl_->active_rect_screen_px;
                        res.target_monitor = impl_->hovered_monitor_handle;
                        finish_session(std::move(res));
                        return 0;
                    }
                }
            }
            return 0;
        }

        default:
            break;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

void SelectionOverlayWindow::OnPaint() {
    const HWND hwnd = GetHwnd();
    if (hwnd == nullptr) {
        return;
    }

    PAINTSTRUCT ps{};
    const HDC paint_dc = ::BeginPaint(hwnd, &ps);
    if (paint_dc != nullptr && impl_ && !impl_->completed && impl_->canvas.IsValid()) {
        if (impl_->buffer_dirty) {
            impl_->RenderToOffscreenBuffer();
            impl_->buffer_dirty = false;
        }
        const int32_t rc_x = ps.rcPaint.left;
        const int32_t rc_y = ps.rcPaint.top;
        const int32_t rc_w = ps.rcPaint.right - ps.rcPaint.left;
        const int32_t rc_h = ps.rcPaint.bottom - ps.rcPaint.top;
        if (rc_w > 0 && rc_h > 0) {
            (void)::BitBlt(
                paint_dc,
                rc_x,
                rc_y,
                rc_w,
                rc_h,
                impl_->canvas.mem_dc,
                rc_x,
                rc_y,
                SRCCOPY);
        }
    }
    ::EndPaint(hwnd, &ps);
}

} // namespace liteshell::plugins::screen_capture
