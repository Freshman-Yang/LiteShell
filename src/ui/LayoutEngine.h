#pragma once

#include "os/pch.h"

namespace liteshell::ui {

class Widget;

// ============================================================================
// 4.1.3 FlexBox & 2D Grid Layout Primitives (DPI-Aware DIP Coordinates)
// ============================================================================

enum class LayoutMode : uint8_t {
    None = 0,    // Manual / Absolute positioning relative to parent
    FlexBox = 1, // 1D / Multi-line Flow Flex layout (Taskbar, Start Menu, Flyouts)
    Grid = 2,    // 2D Fixed or Adaptive Grid layout (Desktop Icons, File Manager, Quick Settings)
};

enum class FlexDirection : uint8_t {
    Row = 0,
    Column = 1,
    RowReverse = 2,
    ColumnReverse = 3,
};

enum class FlexWrap : uint8_t {
    NoWrap = 0,
    Wrap = 1,
};

enum class FlexJustify : uint8_t {
    Start = 0,
    Center = 1,
    End = 2,
    SpaceBetween = 3,
    SpaceAround = 4,
    SpaceEvenly = 5,
};

enum class FlexAlign : uint8_t {
    Auto = 0,
    Start = 1,
    Center = 2,
    End = 3,
    Stretch = 4,
};

enum class GridFlowDirection : uint8_t {
    // Row-major: fills left-to-right, then wraps top-to-bottom (Start Menu Pinned, File Manager Grid).
    RowMajor = 0,

    // Column-major: fills top-to-bottom, then wraps left-to-right (Windows Desktop Icon Grid).
    ColumnMajor = 1,
};

enum class AspectFitVerticalAlign : uint8_t {
    Center = 0,
    Bottom = 1,
};

struct LayoutConstraint {
    // Preferred size in DIP (< 0 means Auto / Measure-driven)
    float preferred_width_dip = -1.0f;
    float preferred_height_dip = -1.0f;

    // Min / Max bounds in DIP
    float min_width_dip = 0.0f;
    float min_height_dip = 0.0f;
    float max_width_dip = std::numeric_limits<float>::infinity();
    float max_height_dip = std::numeric_limits<float>::infinity();

    // Outer margin and inner padding in DIP
    ThicknessF margin{};
    ThicknessF padding{};

    // FlexBox item properties
    float flex_grow = 0.0f;
    float flex_shrink = 1.0f;
    float flex_basis_dip = -1.0f; // < 0 uses preferred size or measured content size
    FlexAlign align_self = FlexAlign::Auto;

    // Optional explicit Grid placement (-1 means auto-flow placement)
    int32_t grid_column = -1;
    int32_t grid_row = -1;
    int32_t grid_column_span = 1;
    int32_t grid_row_span = 1;

    [[nodiscard]] constexpr SizeF ClampSize(const SizeF& raw_size) const noexcept {
        const float min_w = (std::max)(0.0f, min_width_dip);
        const float max_w = (std::max)(min_w, max_width_dip);
        const float min_h = (std::max)(0.0f, min_height_dip);
        const float max_h = (std::max)(min_h, max_height_dip);
        return SizeF{
            std::clamp((std::max)(0.0f, raw_size.width), min_w, max_w),
            std::clamp((std::max)(0.0f, raw_size.height), min_h, max_h),
        };
    }
};

struct FlexBoxParams {
    FlexDirection direction = FlexDirection::Row;
    FlexWrap wrap = FlexWrap::NoWrap;
    FlexJustify justify_content = FlexJustify::Start;
    FlexAlign align_items = FlexAlign::Center;
    FlexAlign align_content = FlexAlign::Start;
    float main_gap_dip = 0.0f;
    float cross_gap_dip = 0.0f;
};

struct GridParams {
    // If fixed_columns > 0, uses exact column count; otherwise auto-computes from available width.
    int32_t fixed_columns = 0;
    int32_t fixed_rows = 0;

    // Cell dimensions in DIP
    float cell_width_dip = 76.0f;
    float cell_height_dip = 84.0f;
    float min_cell_width_dip = 0.0f;

    // Spacing between grid cells
    float column_gap_dip = 4.0f;
    float row_gap_dip = 4.0f;

    // If true, stretches cell width to evenly distribute remaining horizontal space.
    bool stretch_columns_to_fill = false;

    // RowMajor (File Manager / Start Menu / Quick Settings) or ColumnMajor (Desktop Icons).
    GridFlowDirection flow = GridFlowDirection::RowMajor;
};

struct GridMetrics {
    RectF content_origin_dip{};
    int32_t columns = 1;
    int32_t rows = 1;
    float actual_cell_width_dip = 76.0f;
    float actual_cell_height_dip = 84.0f;
    float column_step_dip = 80.0f; // actual_cell_width_dip + column_gap_dip
    float row_step_dip = 88.0f;    // actual_cell_height_dip + row_gap_dip
    SizeF total_content_size_dip{};
};

// Lightweight standalone item descriptor for pure geometry calculation without Widget instantiation
struct LayoutItem {
    LayoutConstraint constraint{};
    SizeF measured_size_dip{};
    bool visible = true;
    RectF arranged_bounds_dip{};
};

// ============================================================================
// 4.1.3 LayoutEngine: FlexBox & 2D Grid Geometry Calculator
// ============================================================================

class LayoutEngine {
public:
    // Snap a DIP coordinate or rect to nearest physical pixel boundary for crisp D2D rendering.
    [[nodiscard]] static float SnapDipToPixel(float dip, uint32_t dpi = kDefaultSystemDpi) noexcept;
    [[nodiscard]] static RectF SnapRectToPixels(const RectF& rect_dip, uint32_t dpi = kDefaultSystemDpi) noexcept;

    // Snap origin (left, top) to physical pixel boundaries while preserving exact DipToPhysical
    // width and height, preventing ±1px rounding drift across any display DPI (100%-500%+).
    [[nodiscard]] static inline RectF SnapRectSizePreservingToPixels(
        const RectF& rect_dip,
        uint32_t dpi = kDefaultSystemDpi) noexcept {
        if (rect_dip.Width() <= 0.0f || rect_dip.Height() <= 0.0f) {
            return SnapRectToPixels(rect_dip, dpi);
        }
        const float scale = GetDpiScaleFactor(dpi);
        if (scale <= 0.0f) {
            return rect_dip;
        }
        const float l_px = std::round(rect_dip.left * scale);
        const float t_px = std::round(rect_dip.top * scale);
        const float w_px = static_cast<float>((std::max)(1, DipToPhysical(rect_dip.Width(), dpi)));
        const float h_px = static_cast<float>((std::max)(1, DipToPhysical(rect_dip.Height(), dpi)));
        return RectF{l_px / scale, t_px / scale, (l_px + w_px) / scale, (t_px + h_px) / scale};
    }

    // Aspect-fits a bitmap of size (content_w, content_h) inside slot_dip without stretching.
    // Horizontally centered; vertically centered or bottom-aligned to slot_dip.bottom.
    [[nodiscard]] static inline RectF FitBitmapRectInSlot(
        const RectF& slot_dip,
        float content_w,
        float content_h,
        AspectFitVerticalAlign v_align = AspectFitVerticalAlign::Center,
        uint32_t snap_dpi = 0) noexcept {
        const float slot_w = slot_dip.Width();
        const float slot_h = slot_dip.Height();
        if (slot_w <= 0.0f || slot_h <= 0.0f || content_w <= 0.0f || content_h <= 0.0f) {
            return slot_dip;
        }
        const float scale = (std::min)(slot_w / content_w, slot_h / content_h);
        const float draw_w = (std::max)(1.0f, content_w * scale);
        const float draw_h = (std::max)(1.0f, content_h * scale);
        const float x = slot_dip.left + (slot_w - draw_w) * 0.5f;
        const float y = (v_align == AspectFitVerticalAlign::Bottom)
                            ? (slot_dip.bottom - draw_h)
                            : (slot_dip.top + (slot_h - draw_h) * 0.5f);
        RectF out = RectF::FromXYWH(x, y, draw_w, draw_h);
        if (snap_dpi > 0u) {
            out = SnapRectToPixels(out, snap_dpi);
            out.left = (std::max)(slot_dip.left, out.left);
            out.top = (std::max)(slot_dip.top, out.top);
            out.right = (std::min)(slot_dip.right, out.right);
            out.bottom = (std::min)(slot_dip.bottom, out.bottom);
            if (out.right <= out.left) {
                out.right = (std::min)(slot_dip.right, out.left + 1.0f);
            }
            if (out.bottom <= out.top) {
                out.bottom = (std::min)(slot_dip.bottom, out.top + 1.0f);
            }
        }
        return out;
    }

    // Measures and arranges a container Widget's children according to its LayoutMode.
    static SizeF MeasureWidgetChildren(Widget* container, const SizeF& available_content_size_dip);
    static void ArrangeWidgetChildren(
        Widget* container,
        const RectF& content_rect_dip,
        uint32_t dpi = kDefaultSystemDpi);

    // Standalone FlexBox geometry solver over a span of LayoutItems.
    // Populates each item's arranged_bounds_dip and returns the total bounding size used.
    static SizeF SolveFlexBox(
        std::span<LayoutItem> items,
        const RectF& content_rect_dip,
        const FlexBoxParams& params,
        uint32_t dpi = kDefaultSystemDpi);

    // Standalone 2D Grid geometry solver over a span of LayoutItems.
    static SizeF SolveGrid(
        std::span<LayoutItem> items,
        const RectF& content_rect_dip,
        const GridParams& params,
        uint32_t dpi = kDefaultSystemDpi);

    // O(1) Grid metric calculation for virtualized grids and desktop icon grids.
    [[nodiscard]] static GridMetrics ComputeGridMetrics(
        const RectF& content_rect_dip,
        const GridParams& params,
        size_t total_item_count) noexcept;

    // O(1) computation of the bounding rectangle of cell (col, row) or linear item index.
    [[nodiscard]] static RectF GetGridCellRect(
        const GridMetrics& metrics,
        int32_t column,
        int32_t row,
        int32_t column_span = 1,
        int32_t row_span = 1) noexcept;

    [[nodiscard]] static RectF GetGridItemRectByIndex(
        const GridMetrics& metrics,
        const GridParams& params,
        size_t item_index) noexcept;

    // O(1) inverse mapping from a point (in same coordinate space as metrics.content_origin_dip)
    // to grid (column, row) and linear item index.
    [[nodiscard]] static PointI HitTestGridCellCoord(
        const GridMetrics& metrics,
        PointF point_dip,
        bool clamp_to_bounds = false) noexcept;

    [[nodiscard]] static std::optional<size_t> HitTestGridItemIndex(
        const GridMetrics& metrics,
        const GridParams& params,
        size_t total_item_count,
        PointF point_dip,
        bool require_inside_cell_body = true) noexcept;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::FlexAlign;
using ui::FlexBoxParams;
using ui::FlexDirection;
using ui::FlexJustify;
using ui::FlexWrap;
using ui::GridFlowDirection;
using ui::GridMetrics;
using ui::GridParams;
using ui::LayoutConstraint;
using ui::LayoutEngine;
using ui::LayoutItem;
using ui::LayoutMode;
} // namespace liteshell
