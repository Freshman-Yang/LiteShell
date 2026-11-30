#include "os/pch.h"
#include "ui/LayoutEngine.h"
#include "ui/Widget.h"

namespace liteshell::ui {

float LayoutEngine::SnapDipToPixel(float dip, uint32_t dpi) noexcept {
    const float scale = GetDpiScaleFactor(dpi);
    if (scale <= 0.0f) {
        return dip;
    }
    return std::round(dip * scale) / scale;
}

RectF LayoutEngine::SnapRectToPixels(const RectF& rect_dip, uint32_t dpi) noexcept {
    const float safe_r = (std::max)(rect_dip.left, rect_dip.right);
    const float safe_b = (std::max)(rect_dip.top, rect_dip.bottom);
    const float scale = GetDpiScaleFactor(dpi);
    if (scale <= 0.0f) {
        return RectF{rect_dip.left, rect_dip.top, safe_r, safe_b};
    }
    const float l = std::round(rect_dip.left * scale) / scale;
    const float t = std::round(rect_dip.top * scale) / scale;
    const float r = std::round(safe_r * scale) / scale;
    const float b = std::round(safe_b * scale) / scale;
    return RectF{l, t, (std::max)(l, r), (std::max)(t, b)};
}

GridMetrics LayoutEngine::ComputeGridMetrics(
    const RectF& content_rect_dip,
    const GridParams& params,
    size_t total_item_count) noexcept {
    GridMetrics metrics{};
    metrics.content_origin_dip = content_rect_dip;

    const float avail_w = (std::max)(0.0f, content_rect_dip.Width());
    const float avail_h = (std::max)(0.0f, content_rect_dip.Height());
    const float base_cell_w = (std::max)(1.0f, (params.min_cell_width_dip > 0.0f) ? params.min_cell_width_dip : params.cell_width_dip);
    const float base_cell_h = (std::max)(1.0f, params.cell_height_dip);
    const float col_gap = (std::max)(0.0f, params.column_gap_dip);
    const float row_gap = (std::max)(0.0f, params.row_gap_dip);

    if (params.flow == GridFlowDirection::ColumnMajor) {
        // Column-major (e.g., Desktop Icon Grid): compute rows from available height first.
        if (params.fixed_rows > 0) {
            metrics.rows = params.fixed_rows;
        } else {
            const int32_t auto_rows = static_cast<int32_t>(
                std::floor((avail_h + row_gap) / (base_cell_h + row_gap)));
            metrics.rows = (std::max)(1, auto_rows);
        }

        if (params.fixed_columns > 0) {
            metrics.columns = params.fixed_columns;
        } else if (total_item_count > 0) {
            const int32_t needed_cols = static_cast<int32_t>(
                (total_item_count + static_cast<size_t>(metrics.rows) - 1) / static_cast<size_t>(metrics.rows));
            const int32_t avail_cols = (std::max)(
                1, static_cast<int32_t>(std::floor((avail_w + col_gap) / (base_cell_w + col_gap))));
            metrics.columns = (std::max)(needed_cols, avail_cols);
        } else {
            metrics.columns = (std::max)(
                1, static_cast<int32_t>(std::floor((avail_w + col_gap) / (base_cell_w + col_gap))));
        }

        metrics.actual_cell_width_dip = (std::max)(1.0f, params.cell_width_dip);
        metrics.actual_cell_height_dip = base_cell_h;
    } else {
        // Row-major (e.g., File Manager Grid, Start Menu Pinned, Quick Settings):
        if (params.fixed_columns > 0) {
            metrics.columns = params.fixed_columns;
        } else {
            const int32_t auto_cols = static_cast<int32_t>(
                std::floor((avail_w + col_gap) / (base_cell_w + col_gap)));
            metrics.columns = (std::max)(1, auto_cols);
        }

        if (params.fixed_rows > 0) {
            metrics.rows = params.fixed_rows;
        } else if (total_item_count > 0) {
            metrics.rows = static_cast<int32_t>(
                (total_item_count + static_cast<size_t>(metrics.columns) - 1) / static_cast<size_t>(metrics.columns));
        } else {
            metrics.rows = 1;
        }

        if (params.stretch_columns_to_fill && avail_w > 0.0f && metrics.columns > 0) {
            const float total_gaps = static_cast<float>(metrics.columns - 1) * col_gap;
            metrics.actual_cell_width_dip = (std::max)(base_cell_w, (avail_w - total_gaps) / static_cast<float>(metrics.columns));
        } else {
            metrics.actual_cell_width_dip = (std::max)(1.0f, params.cell_width_dip);
        }
        metrics.actual_cell_height_dip = base_cell_h;
    }

    metrics.column_step_dip = metrics.actual_cell_width_dip + col_gap;
    metrics.row_step_dip = metrics.actual_cell_height_dip + row_gap;

    const float total_w = (metrics.columns > 0)
                              ? (static_cast<float>(metrics.columns) * metrics.actual_cell_width_dip +
                                 static_cast<float>(metrics.columns - 1) * col_gap)
                              : 0.0f;
    const float total_h = (metrics.rows > 0 && total_item_count > 0)
                              ? (static_cast<float>(metrics.rows) * metrics.actual_cell_height_dip +
                                 static_cast<float>(metrics.rows - 1) * row_gap)
                              : 0.0f;
    metrics.total_content_size_dip = SizeF{total_w, total_h};
    return metrics;
}

RectF LayoutEngine::GetGridCellRect(
    const GridMetrics& metrics,
    int32_t column,
    int32_t row,
    int32_t column_span,
    int32_t row_span) noexcept {
    column_span = (std::max)(1, column_span);
    row_span = (std::max)(1, row_span);

    const float col_gap = metrics.column_step_dip - metrics.actual_cell_width_dip;
    const float row_gap = metrics.row_step_dip - metrics.actual_cell_height_dip;

    const float x = metrics.content_origin_dip.left + static_cast<float>(column) * metrics.column_step_dip;
    const float y = metrics.content_origin_dip.top + static_cast<float>(row) * metrics.row_step_dip;
    const float w = static_cast<float>(column_span) * metrics.actual_cell_width_dip +
                    static_cast<float>(column_span - 1) * col_gap;
    const float h = static_cast<float>(row_span) * metrics.actual_cell_height_dip +
                    static_cast<float>(row_span - 1) * row_gap;
    return RectF::FromXYWH(x, y, w, h);
}

RectF LayoutEngine::GetGridItemRectByIndex(
    const GridMetrics& metrics,
    const GridParams& params,
    size_t item_index) noexcept {
    int32_t col = 0;
    int32_t row = 0;
    if (params.flow == GridFlowDirection::ColumnMajor) {
        const int32_t r_count = (std::max)(1, metrics.rows);
        col = static_cast<int32_t>(item_index / static_cast<size_t>(r_count));
        row = static_cast<int32_t>(item_index % static_cast<size_t>(r_count));
    } else {
        const int32_t c_count = (std::max)(1, metrics.columns);
        row = static_cast<int32_t>(item_index / static_cast<size_t>(c_count));
        col = static_cast<int32_t>(item_index % static_cast<size_t>(c_count));
    }
    return GetGridCellRect(metrics, col, row);
}

PointI LayoutEngine::HitTestGridCellCoord(
    const GridMetrics& metrics,
    PointF point_dip,
    bool clamp_to_bounds) noexcept {
    const float rel_x = point_dip.x - metrics.content_origin_dip.left;
    const float rel_y = point_dip.y - metrics.content_origin_dip.top;

    int32_t col = (metrics.column_step_dip > 0.0f)
                      ? static_cast<int32_t>(std::floor(rel_x / metrics.column_step_dip))
                      : 0;
    int32_t row = (metrics.row_step_dip > 0.0f)
                      ? static_cast<int32_t>(std::floor(rel_y / metrics.row_step_dip))
                      : 0;

    if (clamp_to_bounds) {
        col = std::clamp(col, 0, (std::max)(0, metrics.columns - 1));
        row = std::clamp(row, 0, (std::max)(0, metrics.rows - 1));
    }
    return PointI{col, row};
}

std::optional<size_t> LayoutEngine::HitTestGridItemIndex(
    const GridMetrics& metrics,
    const GridParams& params,
    size_t total_item_count,
    PointF point_dip,
    bool require_inside_cell_body) noexcept {
    if (total_item_count == 0) {
        return std::nullopt;
    }

    const PointI coord = HitTestGridCellCoord(metrics, point_dip, false);
    if (coord.x < 0 || coord.y < 0) {
        return std::nullopt;
    }

    size_t index = 0;
    if (params.flow == GridFlowDirection::ColumnMajor) {
        if (coord.y >= metrics.rows) {
            return std::nullopt;
        }
        index = static_cast<size_t>(coord.x) * static_cast<size_t>(metrics.rows) + static_cast<size_t>(coord.y);
    } else {
        if (coord.x >= metrics.columns) {
            return std::nullopt;
        }
        index = static_cast<size_t>(coord.y) * static_cast<size_t>(metrics.columns) + static_cast<size_t>(coord.x);
    }

    if (index >= total_item_count) {
        return std::nullopt;
    }

    if (require_inside_cell_body) {
        const RectF cell_rect = GetGridCellRect(metrics, coord.x, coord.y);
        if (!cell_rect.Contains(point_dip)) {
            return std::nullopt;
        }
    }
    return index;
}

SizeF LayoutEngine::SolveFlexBox(
    std::span<LayoutItem> items,
    const RectF& content_rect_dip,
    const FlexBoxParams& params,
    uint32_t dpi) {
    const bool is_row = (params.direction == FlexDirection::Row ||
                         params.direction == FlexDirection::RowReverse);
    const bool is_reverse = (params.direction == FlexDirection::RowReverse ||
                             params.direction == FlexDirection::ColumnReverse);

    const float container_main = (std::max)(0.0f, is_row ? content_rect_dip.Width() : content_rect_dip.Height());
    const float container_cross = (std::max)(0.0f, is_row ? content_rect_dip.Height() : content_rect_dip.Width());
    const float main_gap = (std::max)(0.0f, params.main_gap_dip);
    const float cross_gap = (std::max)(0.0f, params.cross_gap_dip);

    auto safe_clamp_dim = [](float val, float min_v, float max_v) noexcept -> float {
        const float lo = (std::max)(0.0f, min_v);
        const float hi = (std::max)(lo, max_v);
        return std::clamp((std::max)(0.0f, val), lo, hi);
    };

    struct FlexLine {
        std::vector<size_t> item_indices;
        float sum_hypothetical_main = 0.0f;
        float sum_grow = 0.0f;
        float sum_shrink = 0.0f;
        float cross_size = 0.0f;
    };

    auto get_item_base_main = [&](const LayoutItem& item) -> float {
        const auto& c = item.constraint;
        float base = c.flex_basis_dip;
        if (base < 0.0f) {
            base = is_row ? c.preferred_width_dip : c.preferred_height_dip;
        }
        if (base < 0.0f) {
            base = is_row ? item.measured_size_dip.width : item.measured_size_dip.height;
        }
        const float min_m = is_row ? c.min_width_dip : c.min_height_dip;
        const float max_m = is_row ? c.max_width_dip : c.max_height_dip;
        return safe_clamp_dim(base, min_m, max_m);
    };

    auto get_item_base_cross = [&](const LayoutItem& item) -> float {
        const auto& c = item.constraint;
        float base = is_row ? c.preferred_height_dip : c.preferred_width_dip;
        if (base < 0.0f) {
            base = is_row ? item.measured_size_dip.height : item.measured_size_dip.width;
        }
        const float min_c = is_row ? c.min_height_dip : c.min_width_dip;
        const float max_c = is_row ? c.max_height_dip : c.max_width_dip;
        return safe_clamp_dim(base, min_c, max_c);
    };

    auto get_margin_main = [&](const LayoutItem& item) -> float {
        return is_row ? item.constraint.margin.Horizontal() : item.constraint.margin.Vertical();
    };

    auto get_margin_cross = [&](const LayoutItem& item) -> float {
        return is_row ? item.constraint.margin.Vertical() : item.constraint.margin.Horizontal();
    };

    std::vector<FlexLine> lines;
    FlexLine current_line{};

    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].visible) {
            items[i].arranged_bounds_dip = {};
            continue;
        }

        const float item_outer_main = (std::max)(0.0f, get_item_base_main(items[i]) + get_margin_main(items[i]));
        const float gap_if_added = current_line.item_indices.empty() ? 0.0f : main_gap;

        if (params.wrap == FlexWrap::Wrap &&
            !current_line.item_indices.empty() &&
            container_main > 0.0f &&
            (current_line.sum_hypothetical_main + gap_if_added + item_outer_main > container_main)) {
            lines.push_back(std::move(current_line));
            current_line = FlexLine{};
        }

        const float actual_gap = current_line.item_indices.empty() ? 0.0f : main_gap;
        current_line.item_indices.push_back(i);
        current_line.sum_hypothetical_main += actual_gap + item_outer_main;
        current_line.sum_grow += (std::max)(0.0f, items[i].constraint.flex_grow);
        current_line.sum_shrink += (std::max)(0.0f, items[i].constraint.flex_shrink);
        current_line.cross_size = (std::max)(
            current_line.cross_size,
            (std::max)(0.0f, get_item_base_cross(items[i]) + get_margin_cross(items[i])));
    }

    if (!current_line.item_indices.empty()) {
        lines.push_back(std::move(current_line));
    }

    if (lines.empty()) {
        return SizeF{0.0f, 0.0f};
    }

    float natural_cross_total = 0.0f;
    for (size_t idx = 0; idx < lines.size(); ++idx) {
        natural_cross_total += lines[idx].cross_size;
        if (idx + 1 < lines.size()) {
            natural_cross_total += cross_gap;
        }
    }

    float cross_cursor = 0.0f;
    if (lines.size() == 1 && container_cross > 0.0f) {
        // Single-line flex container stretches line cross box to container cross size for item alignment.
        lines[0].cross_size = (std::max)(lines[0].cross_size, container_cross);
    } else if (lines.size() > 1 && container_cross > natural_cross_total) {
        const float free_cross = container_cross - natural_cross_total;
        switch (params.align_content) {
            case FlexAlign::Center:
                cross_cursor = free_cross * 0.5f;
                break;
            case FlexAlign::End:
                cross_cursor = free_cross;
                break;
            case FlexAlign::Stretch: {
                const float extra_per_line = free_cross / static_cast<float>(lines.size());
                for (auto& ln : lines) {
                    ln.cross_size += extra_per_line;
                }
                break;
            }
            case FlexAlign::Auto:
            case FlexAlign::Start:
            default:
                break;
        }
    }

    float max_main_used = 0.0f;

    for (size_t line_idx = 0; line_idx < lines.size(); ++line_idx) {
        auto& line = lines[line_idx];
        const size_t n = line.item_indices.size();
        const float total_gaps = (n > 1) ? (static_cast<float>(n - 1) * main_gap) : 0.0f;

        std::vector<float> resolved_main(n, 0.0f);
        float used_outer_main = total_gaps;
        for (size_t k = 0; k < n; ++k) {
            const auto& item = items[line.item_indices[k]];
            resolved_main[k] = get_item_base_main(item);
            used_outer_main += resolved_main[k] + get_margin_main(item);
        }

        const float free_space = container_main - used_outer_main;
        if (free_space > 0.0f && line.sum_grow > 0.0f) {
            used_outer_main = total_gaps;
            for (size_t k = 0; k < n; ++k) {
                const auto& item = items[line.item_indices[k]];
                const float grow = (std::max)(0.0f, item.constraint.flex_grow);
                if (grow > 0.0f) {
                    const float min_m = is_row ? item.constraint.min_width_dip : item.constraint.min_height_dip;
                    const float max_m = is_row ? item.constraint.max_width_dip : item.constraint.max_height_dip;
                    resolved_main[k] = safe_clamp_dim(
                        resolved_main[k] + free_space * (grow / line.sum_grow), min_m, max_m);
                }
                used_outer_main += resolved_main[k] + get_margin_main(item);
            }
        } else if (free_space < 0.0f && line.sum_shrink > 0.0f && container_main >= 0.0f) {
            used_outer_main = total_gaps;
            for (size_t k = 0; k < n; ++k) {
                const auto& item = items[line.item_indices[k]];
                const float shrink = (std::max)(0.0f, item.constraint.flex_shrink);
                if (shrink > 0.0f) {
                    const float min_m = is_row ? item.constraint.min_width_dip : item.constraint.min_height_dip;
                    const float max_m = is_row ? item.constraint.max_width_dip : item.constraint.max_height_dip;
                    resolved_main[k] = safe_clamp_dim(
                        resolved_main[k] + free_space * (shrink / line.sum_shrink),
                        min_m,
                        max_m);
                }
                used_outer_main += resolved_main[k] + get_margin_main(item);
            }
        }

        max_main_used = (std::max)(max_main_used, (std::max)(0.0f, used_outer_main));

        const float remaining_space = (std::max)(0.0f, container_main - used_outer_main);
        float main_offset = 0.0f;
        float extra_gap = 0.0f;

        switch (params.justify_content) {
            case FlexJustify::Start:
                main_offset = 0.0f;
                break;
            case FlexJustify::Center:
                main_offset = remaining_space * 0.5f;
                break;
            case FlexJustify::End:
                main_offset = remaining_space;
                break;
            case FlexJustify::SpaceBetween:
                if (n > 1) {
                    extra_gap = remaining_space / static_cast<float>(n - 1);
                }
                break;
            case FlexJustify::SpaceAround:
                if (n > 0) {
                    extra_gap = remaining_space / static_cast<float>(n);
                    main_offset = extra_gap * 0.5f;
                }
                break;
            case FlexJustify::SpaceEvenly:
                if (n > 0) {
                    extra_gap = remaining_space / static_cast<float>(n + 1);
                    main_offset = extra_gap;
                }
                break;
        }

        float main_cursor = main_offset;
        for (size_t k = 0; k < n; ++k) {
            const size_t item_idx = is_reverse ? line.item_indices[n - 1 - k] : line.item_indices[k];
            const float item_main_size = (std::max)(0.0f, is_reverse ? resolved_main[n - 1 - k] : resolved_main[k]);
            auto& item = items[item_idx];
            const auto& c = item.constraint;

            FlexAlign align = (c.align_self != FlexAlign::Auto) ? c.align_self : params.align_items;
            if (align == FlexAlign::Auto) {
                align = FlexAlign::Start;
            }

            const float margin_main_lead = is_row ? c.margin.left : c.margin.top;
            const float margin_main_trail = is_row ? c.margin.right : c.margin.bottom;
            const float margin_cross_lead = is_row ? c.margin.top : c.margin.left;
            const float margin_cross_trail = is_row ? c.margin.bottom : c.margin.right;

            float item_cross_size = get_item_base_cross(item);
            const float avail_line_cross = (std::max)(
                0.0f, line.cross_size - margin_cross_lead - margin_cross_trail);

            float item_cross_pos = cross_cursor + margin_cross_lead;
            if (align == FlexAlign::Stretch) {
                const float min_c = is_row ? c.min_height_dip : c.min_width_dip;
                const float max_c = is_row ? c.max_height_dip : c.max_width_dip;
                item_cross_size = safe_clamp_dim(avail_line_cross, min_c, max_c);
            } else if (align == FlexAlign::Center) {
                item_cross_pos = cross_cursor + margin_cross_lead +
                                 (avail_line_cross - item_cross_size) * 0.5f;
            } else if (align == FlexAlign::End) {
                item_cross_pos = cross_cursor + line.cross_size - margin_cross_trail - item_cross_size;
            }

            const float item_main_pos = main_cursor + margin_main_lead;
            RectF raw_rect{};
            if (is_row) {
                raw_rect = RectF::FromXYWH(
                    content_rect_dip.left + item_main_pos,
                    content_rect_dip.top + item_cross_pos,
                    item_main_size,
                    (std::max)(0.0f, item_cross_size));
            } else {
                raw_rect = RectF::FromXYWH(
                    content_rect_dip.left + item_cross_pos,
                    content_rect_dip.top + item_main_pos,
                    (std::max)(0.0f, item_cross_size),
                    item_main_size);
            }

            item.arranged_bounds_dip = SnapRectToPixels(raw_rect, dpi);
            main_cursor += margin_main_lead + item_main_size + margin_main_trail + main_gap + extra_gap;
        }

        cross_cursor += line.cross_size + ((line_idx + 1 < lines.size()) ? cross_gap : 0.0f);
    }

    return is_row ? SizeF{max_main_used, natural_cross_total} : SizeF{natural_cross_total, max_main_used};
}

SizeF LayoutEngine::SolveGrid(
    std::span<LayoutItem> items,
    const RectF& content_rect_dip,
    const GridParams& params,
    uint32_t dpi) {
    size_t visible_count = 0;
    for (const auto& item : items) {
        if (item.visible) {
            ++visible_count;
        }
    }

    const GridMetrics metrics = ComputeGridMetrics(content_rect_dip, params, visible_count);
    size_t auto_index = 0;

    for (auto& item : items) {
        if (!item.visible) {
            item.arranged_bounds_dip = {};
            continue;
        }

        RectF cell_rect{};
        if (item.constraint.grid_column >= 0 && item.constraint.grid_row >= 0) {
            cell_rect = GetGridCellRect(
                metrics,
                item.constraint.grid_column,
                item.constraint.grid_row,
                item.constraint.grid_column_span,
                item.constraint.grid_row_span);
        } else {
            cell_rect = GetGridItemRectByIndex(metrics, params, auto_index++);
        }

        const float def_l = (std::min)(cell_rect.right, cell_rect.left + item.constraint.margin.left);
        const float def_t = (std::min)(cell_rect.bottom, cell_rect.top + item.constraint.margin.top);
        const float def_r = (std::max)(def_l, cell_rect.right - item.constraint.margin.right);
        const float def_b = (std::max)(def_t, cell_rect.bottom - item.constraint.margin.bottom);
        item.arranged_bounds_dip = SnapRectToPixels(RectF{def_l, def_t, def_r, def_b}, dpi);
    }

    return metrics.total_content_size_dip;
}

SizeF LayoutEngine::MeasureWidgetChildren(Widget* container, const SizeF& available_content_size_dip) {
    if (container == nullptr) {
        return {};
    }

    const auto& children = container->GetChildren();
    if (children.empty()) {
        return {};
    }

    const SizeF safe_avail{
        (std::max)(0.0f, available_content_size_dip.width),
        (std::max)(0.0f, available_content_size_dip.height),
    };
    const uint32_t dpi = (container->GetHost() != nullptr) ? container->GetHost()->GetDpi() : kDefaultSystemDpi;

    const LayoutMode mode = container->GetLayoutMode();
    if (mode == LayoutMode::None) {
        float max_r = 0.0f;
        float max_b = 0.0f;
        for (const auto& child : children) {
            if (!child || !child->IsVisible()) {
                continue;
            }
            const SizeF child_size = child->Measure(safe_avail);
            const auto& bounds = child->GetBounds();
            max_r = (std::max)(max_r, bounds.left + (std::max)(bounds.Width(), child_size.width));
            max_b = (std::max)(max_b, bounds.top + (std::max)(bounds.Height(), child_size.height));
        }
        return SizeF{max_r, max_b};
    }

    std::vector<LayoutItem> items;
    items.reserve(children.size());

    for (const auto& child : children) {
        LayoutItem item{};
        if (!child || !child->IsVisible()) {
            item.visible = false;
            items.push_back(item);
            continue;
        }
        item.visible = true;
        item.constraint = child->GetLayoutConstraint();
        item.measured_size_dip = child->Measure(safe_avail);
        items.push_back(item);
    }

    const RectF dummy_rect{0.0f, 0.0f, safe_avail.width, safe_avail.height};
    if (mode == LayoutMode::FlexBox) {
        return SolveFlexBox(items, dummy_rect, container->GetFlexBoxParams(), dpi);
    }
    if (mode == LayoutMode::Grid) {
        return SolveGrid(items, dummy_rect, container->GetGridParams(), dpi);
    }
    return {};
}

void LayoutEngine::ArrangeWidgetChildren(
    Widget* container,
    const RectF& content_rect_dip,
    uint32_t dpi) {
    if (container == nullptr) {
        return;
    }

    const auto& children = container->GetChildren();
    if (children.empty()) {
        return;
    }

    const RectF safe_content_rect{
        content_rect_dip.left,
        content_rect_dip.top,
        (std::max)(content_rect_dip.left, content_rect_dip.right),
        (std::max)(content_rect_dip.top, content_rect_dip.bottom),
    };

    const LayoutMode mode = container->GetLayoutMode();
    if (mode == LayoutMode::None) {
        for (const auto& child : children) {
            if (!child || !child->IsVisible()) {
                continue;
            }
            child->Arrange(SnapRectToPixels(child->GetBounds(), dpi));
        }
        return;
    }

    std::vector<LayoutItem> items;
    items.reserve(children.size());
    for (const auto& child : children) {
        LayoutItem item{};
        if (!child || !child->IsVisible()) {
            item.visible = false;
        } else {
            item.visible = true;
            item.constraint = child->GetLayoutConstraint();
            item.measured_size_dip = child->GetDesiredSize();
        }
        items.push_back(item);
    }

    if (mode == LayoutMode::FlexBox) {
        SolveFlexBox(items, safe_content_rect, container->GetFlexBoxParams(), dpi);
    } else if (mode == LayoutMode::Grid) {
        SolveGrid(items, safe_content_rect, container->GetGridParams(), dpi);
    }

    for (size_t i = 0; i < children.size(); ++i) {
        if (children[i] && children[i]->IsVisible()) {
            children[i]->Arrange(items[i].arranged_bounds_dip);
        }
    }
}

} // namespace liteshell::ui
