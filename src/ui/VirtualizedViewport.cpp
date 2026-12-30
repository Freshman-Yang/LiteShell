#include "os/pch.h"
#include "ui/VirtualizedViewport.h"

namespace liteshell::ui {

VirtualizedViewport::VirtualizedViewport() {
    clip_to_bounds_ = true;
    focusable_ = true;

    v_scrollbar_ = std::make_shared<ScrollBarControl>(ScrollOrientation::Vertical);
    v_scrollbar_->SetDelegateWheelToParent(true);
    v_scrollbar_->SetOnScrollOffsetChanged([this](float new_offset) {
        ScrollToOffset(new_offset, false);
    });
    AddChild(v_scrollbar_);

    marquee_box_.SetOnSelectionRectChanged(
        [this](const RectF& doc_rect, MarqueeCombineMode mode) {
            if (marquee_selection_cb_) {
                marquee_selection_cb_(doc_rect, mode);
            }
        });
}

void VirtualizedViewport::SetItemCount(size_t count) {
    if (item_count_ == count) {
        return;
    }
    item_count_ = count;
    if (hovered_item_index_.has_value() && *hovered_item_index_ >= item_count_) {
        hovered_item_index_.reset();
    }
    if (pressed_item_index_.has_value() && *pressed_item_index_ >= item_count_) {
        pressed_item_index_.reset();
    }
    if (middle_pressed_item_index_.has_value() && *middle_pressed_item_index_ >= item_count_) {
        middle_pressed_item_index_.reset();
    }

    const RectF content_rc = GetViewportContentLocalRect();
    cached_grid_metrics_ = LayoutEngine::ComputeGridMetrics(
        RectF::FromXYWH(0.0f, 0.0f, content_rc.Width(), content_rc.Height()),
        grid_cell_params_,
        item_count_);

    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, GetMaxScrollOffsetY());
    SyncScrollBarMetrics();
    SyncRecycledWidgets();
    Invalidate();
}

void VirtualizedViewport::SetViewMode(VirtualizedViewMode mode) {
    if (view_mode_ == mode) {
        return;
    }
    view_mode_ = mode;
    const RectF content_rc = GetViewportContentLocalRect();
    cached_grid_metrics_ = LayoutEngine::ComputeGridMetrics(
        RectF::FromXYWH(0.0f, 0.0f, content_rc.Width(), content_rc.Height()),
        grid_cell_params_,
        item_count_);
    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    smooth_scroll_.Cancel(GetHost(), scroll_offset_y_dip_);
    SyncScrollBarMetrics();
    SyncRecycledWidgets();
    Invalidate();
}

void VirtualizedViewport::SetListRowHeight(float row_height_dip, float row_gap_dip) {
    list_row_height_dip_ = (std::max)(8.0f, row_height_dip);
    list_row_gap_dip_ = (std::max)(0.0f, row_gap_dip);
    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    SyncScrollBarMetrics();
    SyncRecycledWidgets();
    Invalidate();
}

void VirtualizedViewport::SetGridCellParams(const GridParams& params) {
    grid_cell_params_ = params;
    const RectF content_rc = GetViewportContentLocalRect();
    cached_grid_metrics_ = LayoutEngine::ComputeGridMetrics(
        RectF::FromXYWH(0.0f, 0.0f, content_rc.Width(), content_rc.Height()),
        grid_cell_params_,
        item_count_);
    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    SyncScrollBarMetrics();
    SyncRecycledWidgets();
    Invalidate();
}

void VirtualizedViewport::SetHeaderHeight(float header_height_dip) {
    const float clamped = (std::max)(0.0f, header_height_dip);
    if (std::abs(header_height_dip_ - clamped) <= 0.01f) {
        return;
    }
    header_height_dip_ = clamped;
    const RectF content_rc = GetViewportContentLocalRect();
    cached_grid_metrics_ = LayoutEngine::ComputeGridMetrics(
        RectF::FromXYWH(0.0f, 0.0f, content_rc.Width(), content_rc.Height()),
        grid_cell_params_,
        item_count_);
    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, GetMaxScrollOffsetY());

    if (v_scrollbar_) {
        const RectF local_rc = GetLocalBounds();
        if (!local_rc.IsEmpty()) {
            const float sb_w = ScrollBarControl::kTrackSlotThicknessDip;
            v_scrollbar_->Arrange(RectF::FromXYWH(
                (std::max)(0.0f, local_rc.Width() - sb_w),
                content_rc.top,
                sb_w,
                content_rc.Height()));
        }
    }
    SyncScrollBarMetrics();
    SyncRecycledWidgets();
    Invalidate();
}

void VirtualizedViewport::SetMarqueeSelectionCallback(MarqueeSelectionCallback callback) {
    marquee_selection_cb_ = std::move(callback);
}

void VirtualizedViewport::SetRecycledWidgetPool(
    ItemWidgetFactory factory,
    ItemWidgetBinder binder) {
    widget_factory_ = std::move(factory);
    widget_binder_ = std::move(binder);
    SyncRecycledWidgets();
    Invalidate();
}

RectF VirtualizedViewport::GetItemVisualDirtyRectLocal(size_t item_index) const noexcept {
    if (item_index >= item_count_) {
        return {};
    }
    const RectF content_rc = GetViewportContentLocalRect();
    if (content_rc.IsEmpty()) {
        return {};
    }
    RectF rc = GetItemViewportLocalRect(item_index);
    if (rc.IsEmpty()) {
        return {};
    }
    if (view_mode_ == VirtualizedViewMode::Grid) {
        rc.left -= 4.0f;
        rc.top -= 4.0f;
        rc.right += 4.0f;
        rc.bottom += kGridExpandedLabelOverflowDip;
    } else {
        rc = rc.Inflate(2.0f, 2.0f);
    }
    return rc.Intersect(content_rc.Inflate(2.0f, 2.0f));
}

void VirtualizedViewport::InvalidateItemIndex(size_t item_index) {
    const RectF rc = GetItemVisualDirtyRectLocal(item_index);
    if (!rc.IsEmpty()) {
        InvalidateLocalRect(rc);
    }
}

void VirtualizedViewport::InvalidateItemPair(
    std::optional<size_t> old_index,
    std::optional<size_t> new_index) {
    const RectF r1 = old_index.has_value() ? GetItemVisualDirtyRectLocal(*old_index) : RectF{};
    const RectF r2 = new_index.has_value() ? GetItemVisualDirtyRectLocal(*new_index) : RectF{};
    if (r1.IsEmpty() && r2.IsEmpty()) {
        return;
    }
    if (r1.IsEmpty()) {
        InvalidateLocalRect(r2);
        return;
    }
    if (r2.IsEmpty()) {
        InvalidateLocalRect(r1);
        return;
    }
    const RectF combined{
        (std::min)(r1.left, r2.left),
        (std::min)(r1.top, r2.top),
        (std::max)(r1.right, r2.right),
        (std::max)(r1.bottom, r2.bottom),
    };
    InvalidateLocalRect(combined);
}

void VirtualizedViewport::SetHoveredItemIndex(std::optional<size_t> index) {
    if (hovered_item_index_ != index) {
        const std::optional<size_t> prev = hovered_item_index_;
        hovered_item_index_ = index;
        InvalidateItemPair(prev, hovered_item_index_);
    }
}

RectF VirtualizedViewport::GetViewportContentLocalRect() const noexcept {
    RectF inner = GetContentLocalBounds();
    inner.top = (std::min)(inner.bottom, inner.top + header_height_dip_);
    return inner;
}

float VirtualizedViewport::GetTotalDocumentHeight() const noexcept {
    if (item_count_ == 0) {
        return 0.0f;
    }
    if (view_mode_ == VirtualizedViewMode::List) {
        const float step = GetListRowStep();
        return static_cast<float>(item_count_) * step - list_row_gap_dip_;
    }
    return cached_grid_metrics_.total_content_size_dip.height;
}

float VirtualizedViewport::GetMaxScrollOffsetY() const noexcept {
    const float view_h = GetViewportContentLocalRect().Height();
    return (std::max)(0.0f, GetTotalDocumentHeight() - view_h);
}

PointF VirtualizedViewport::ViewportLocalToDocument(PointF local_pt_dip) const noexcept {
    const RectF content_rc = GetViewportContentLocalRect();
    return PointF{
        local_pt_dip.x - content_rc.left,
        local_pt_dip.y - content_rc.top + scroll_offset_y_dip_,
    };
}

PointF VirtualizedViewport::DocumentToViewportLocal(PointF doc_pt_dip) const noexcept {
    const RectF content_rc = GetViewportContentLocalRect();
    return PointF{
        doc_pt_dip.x + content_rc.left,
        doc_pt_dip.y + content_rc.top - scroll_offset_y_dip_,
    };
}

VisibleIndexRange VirtualizedViewport::ComputeVisibleIndexRange() const noexcept {
    return ComputeVisibleIndexRangeAtOffset(scroll_offset_y_dip_, overscan_rows_, overscan_rows_);
}

VisibleIndexRange VirtualizedViewport::ComputeVisibleIndexRangeAtOffset(
    float offset_y_dip,
    uint32_t leading_overscan_rows,
    uint32_t trailing_overscan_rows) const noexcept {
    if (item_count_ == 0) {
        return VisibleIndexRange{0, 0};
    }

    const RectF content_rc = GetViewportContentLocalRect();
    const float view_h = (std::max)(1.0f, content_rc.Height());
    const float top_doc = std::clamp(offset_y_dip, 0.0f, GetMaxScrollOffsetY());
    const float bottom_doc = top_doc + view_h;

    if (view_mode_ == VirtualizedViewMode::List) {
        const float step = (std::max)(1.0f, GetListRowStep());
        const int64_t raw_first_row = static_cast<int64_t>(std::floor(top_doc / step)) -
                                      static_cast<int64_t>(leading_overscan_rows);
        const int64_t raw_end_row = static_cast<int64_t>(std::ceil(bottom_doc / step)) +
                                    static_cast<int64_t>(trailing_overscan_rows);

        const size_t first_idx = static_cast<size_t>((std::max)(int64_t{0}, raw_first_row));
        const size_t end_idx = (std::min)(
            item_count_, static_cast<size_t>((std::max)(int64_t{0}, raw_end_row)));
        return VisibleIndexRange{first_idx, (std::max)(first_idx, end_idx)};
    }

    // Grid mode (RowMajor virtualized grid)
    const int32_t cols = (std::max)(1, cached_grid_metrics_.columns);
    const float row_step = (std::max)(1.0f, cached_grid_metrics_.row_step_dip);

    const int64_t raw_first_row = static_cast<int64_t>(std::floor(top_doc / row_step)) -
                                  static_cast<int64_t>(leading_overscan_rows);
    const int64_t raw_end_row = static_cast<int64_t>(std::ceil(bottom_doc / row_step)) +
                                static_cast<int64_t>(trailing_overscan_rows);

    const size_t first_row = static_cast<size_t>((std::max)(int64_t{0}, raw_first_row));
    const size_t end_row = static_cast<size_t>((std::max)(int64_t{0}, raw_end_row));

    const size_t first_idx = (std::min)(item_count_, first_row * static_cast<size_t>(cols));
    const size_t end_idx = (std::min)(item_count_, end_row * static_cast<size_t>(cols));
    return VisibleIndexRange{first_idx, (std::max)(first_idx, end_idx)};
}

RectF VirtualizedViewport::GetItemDocumentRect(size_t item_index) const noexcept {
    if (item_index >= item_count_) {
        return {};
    }
    const RectF content_rc = GetViewportContentLocalRect();
    if (view_mode_ == VirtualizedViewMode::List) {
        const float step = GetListRowStep();
        const float y = static_cast<float>(item_index) * step;
        const float sb_reserve =
            (v_scrollbar_ && v_scrollbar_->IsScrollable())
                ? (ScrollBarControl::kCollapsedThicknessDip + ScrollBarControl::kEdgeMarginDip + 2.0f)
                : 0.0f;
        const float w = (std::max)(0.0f, content_rc.Width() - sb_reserve);
        return RectF::FromXYWH(0.0f, y, w, list_row_height_dip_);
    }

    return LayoutEngine::GetGridItemRectByIndex(cached_grid_metrics_, grid_cell_params_, item_index);
}

RectF VirtualizedViewport::GetItemViewportLocalRect(size_t item_index) const noexcept {
    const RectF doc_rc = GetItemDocumentRect(item_index);
    if (doc_rc.IsEmpty()) {
        return {};
    }
    const RectF content_rc = GetViewportContentLocalRect();
    return doc_rc.Offset(content_rc.left, content_rc.top - scroll_offset_y_dip_);
}

std::optional<size_t> VirtualizedViewport::HitTestItemAtDocumentPoint(PointF doc_pt_dip) const noexcept {
    if (item_count_ == 0 || doc_pt_dip.x < 0.0f || doc_pt_dip.y < 0.0f) {
        return std::nullopt;
    }

    if (view_mode_ == VirtualizedViewMode::List) {
        const float step = (std::max)(1.0f, GetListRowStep());
        const size_t idx = static_cast<size_t>(std::floor(doc_pt_dip.y / step));
        if (idx >= item_count_) {
            return std::nullopt;
        }
        const RectF row_rc = GetItemDocumentRect(idx);
        if (doc_pt_dip.y >= row_rc.top && doc_pt_dip.y < row_rc.bottom &&
            doc_pt_dip.x >= row_rc.left && doc_pt_dip.x < row_rc.right) {
            return idx;
        }
        return std::nullopt;
    }

    return LayoutEngine::HitTestGridItemIndex(
        cached_grid_metrics_, grid_cell_params_, item_count_, doc_pt_dip, true);
}

std::optional<size_t> VirtualizedViewport::HitTestItemAtViewportLocalPoint(PointF local_pt_dip) const noexcept {
    const RectF content_rc = GetViewportContentLocalRect();
    if (!content_rc.Contains(local_pt_dip)) {
        return std::nullopt;
    }
    return HitTestItemAtDocumentPoint(ViewportLocalToDocument(local_pt_dip));
}

void VirtualizedViewport::QueryItemsIntersectingDocumentRect(
    const RectF& document_rect_dip,
    std::vector<size_t>& out_indices) const {
    out_indices.clear();
    if (item_count_ == 0 || document_rect_dip.IsEmpty() ||
        document_rect_dip.bottom <= 0.0f || document_rect_dip.right <= 0.0f) {
        return;
    }

    if (view_mode_ == VirtualizedViewMode::List) {
        const float step = (std::max)(1.0f, GetListRowStep());
        const int64_t r0 = (std::max)(int64_t{0}, static_cast<int64_t>(std::floor(document_rect_dip.top / step)));
        const int64_t r1 = (std::min)(
            static_cast<int64_t>(item_count_) - 1,
            static_cast<int64_t>(std::floor(document_rect_dip.bottom / step)));
        for (int64_t i = r0; i <= r1; ++i) {
            const size_t idx = static_cast<size_t>(i);
            if (GetItemDocumentRect(idx).Intersects(document_rect_dip)) {
                out_indices.push_back(idx);
            }
        }
        return;
    }

    const int32_t cols = (std::max)(1, cached_grid_metrics_.columns);
    const float row_step = (std::max)(1.0f, cached_grid_metrics_.row_step_dip);
    const int64_t r0 = (std::max)(int64_t{0}, static_cast<int64_t>(std::floor(document_rect_dip.top / row_step)));
    const int64_t r1 = static_cast<int64_t>(std::ceil(document_rect_dip.bottom / row_step));

    const size_t start_idx = (std::min)(item_count_, static_cast<size_t>(r0) * static_cast<size_t>(cols));
    const size_t end_idx = (std::min)(item_count_, static_cast<size_t>((std::max)(int64_t{0}, r1 + 1)) * static_cast<size_t>(cols));

    for (size_t idx = start_idx; idx < end_idx; ++idx) {
        if (GetItemDocumentRect(idx).Intersects(document_rect_dip)) {
            out_indices.push_back(idx);
        }
    }
}

void VirtualizedViewport::ApplyScrollOffsetImmediate(float scroll_y_dip) {
    const float clamped = std::clamp(scroll_y_dip, 0.0f, GetMaxScrollOffsetY());
    if (std::abs(scroll_offset_y_dip_ - clamped) > 0.05f) {
        scroll_offset_y_dip_ = clamped;
        SyncScrollBarMetrics();
        SyncRecycledWidgets();

        const bool dragging_scrollbar = v_scrollbar_ && v_scrollbar_->IsDraggingThumb();

        // If marquee selection is active, update its document-space endpoint as viewport scrolls!
        if (marquee_box_.IsArmed()) {
            marquee_box_.UpdateDocumentPoint(ViewportLocalToDocument(last_pointer_local_pos_dip_));
        } else if (dragging_scrollbar) {
            if (hovered_item_index_.has_value()) {
                hovered_item_index_.reset();
            }
        } else if (IsHovered() && !pressed_item_index_.has_value()) {
            const auto hit_idx = ShouldAllowItemHoverAtViewportPoint(last_pointer_local_pos_dip_)
                                     ? HitTestItemAtViewportLocalPoint(last_pointer_local_pos_dip_)
                                     : std::nullopt;
            if (hovered_item_index_ != hit_idx) {
                hovered_item_index_ = hit_idx;
            }
        }
        Invalidate();
    }
}

void VirtualizedViewport::ScrollToOffset(float scroll_y_dip, bool animate) {
    const float prev_offset = scroll_offset_y_dip_;
    const float clamped = std::clamp(scroll_y_dip, 0.0f, GetMaxScrollOffsetY());
    if (animate) {
        smooth_scroll_.ScrollTo(
            this,
            scroll_offset_y_dip_,
            GetMaxScrollOffsetY(),
            clamped,
            true,
            [this](float val) { ApplyScrollOffsetImmediate(val); });
        if (on_scroll_target_changed_cb_ && std::abs(clamped - prev_offset) >= 1.0f) {
            on_scroll_target_changed_cb_(clamped, (clamped >= prev_offset) ? 1.0f : -1.0f);
        }
        return;
    }

    smooth_scroll_.Cancel(GetHost(), clamped);
    ApplyScrollOffsetImmediate(clamped);
    if (on_scroll_target_changed_cb_ &&
        (!v_scrollbar_ || !v_scrollbar_->IsDraggingThumb()) &&
        std::abs(clamped - prev_offset) >= 1.0f) {
        on_scroll_target_changed_cb_(clamped, (clamped >= prev_offset) ? 1.0f : -1.0f);
    }
}

void VirtualizedViewport::ScrollByDelta(float delta_y_dip, bool animate) {
    if (animate) {
        const float prev_target = smooth_scroll_.IsAnimating()
            ? smooth_scroll_.GetTargetOffset()
            : scroll_offset_y_dip_;
        smooth_scroll_.ScrollByDelta(
            this,
            scroll_offset_y_dip_,
            GetMaxScrollOffsetY(),
            delta_y_dip,
            true,
            [this](float val) { ApplyScrollOffsetImmediate(val); });
        if (on_scroll_target_changed_cb_) {
            const float new_target = smooth_scroll_.IsAnimating()
                ? smooth_scroll_.GetTargetOffset()
                : scroll_offset_y_dip_;
            if (std::abs(new_target - prev_target) >= 1.0f) {
                on_scroll_target_changed_cb_(new_target, (delta_y_dip >= 0.0f) ? 1.0f : -1.0f);
            }
        }
        return;
    }
    ScrollToOffset(scroll_offset_y_dip_ + delta_y_dip, false);
}

void VirtualizedViewport::EnsureItemVisible(size_t item_index, bool animate) {
    if (item_index >= item_count_) {
        return;
    }
    const RectF item_doc = GetItemDocumentRect(item_index);
    const float view_h = GetViewportContentLocalRect().Height();
    if (view_h <= 0.0f) {
        return;
    }

    if (item_doc.top < scroll_offset_y_dip_) {
        ScrollToOffset(item_doc.top, animate);
    } else if (item_doc.bottom > scroll_offset_y_dip_ + view_h) {
        ScrollToOffset(item_doc.bottom - view_h, animate);
    }
}

float VirtualizedViewport::ComputeEdgeAutoScrollVelocityDipPerSec(float pointer_local_y_dip) const noexcept {
    const RectF content_rc = GetViewportContentLocalRect();
    if (content_rc.Height() <= kEdgeAutoScrollZoneDip * 2.0f) {
        return 0.0f;
    }

    const float top_zone_limit = content_rc.top + kEdgeAutoScrollZoneDip;
    const float bottom_zone_start = content_rc.bottom - kEdgeAutoScrollZoneDip;

    if (pointer_local_y_dip < top_zone_limit && scroll_offset_y_dip_ > 0.0f) {
        // Distance into/beyond the 32 DIP top zone (linear acceleration up to 2x zone outside window)
        const float penetration = top_zone_limit - pointer_local_y_dip;
        const float factor = std::clamp(penetration / (kEdgeAutoScrollZoneDip * 1.5f), 0.05f, 1.0f);
        return -kMaxAutoScrollSpeedDipPerSec * factor;
    }

    if (pointer_local_y_dip > bottom_zone_start && scroll_offset_y_dip_ < GetMaxScrollOffsetY()) {
        const float penetration = pointer_local_y_dip - bottom_zone_start;
        const float factor = std::clamp(penetration / (kEdgeAutoScrollZoneDip * 1.5f), 0.05f, 1.0f);
        return kMaxAutoScrollSpeedDipPerSec * factor;
    }

    return 0.0f;
}

void VirtualizedViewport::UpdateExternalDragPointer(PointF local_pos_dip) noexcept {
    last_pointer_local_pos_dip_ = local_pos_dip;
    edge_auto_scroll_velocity_dip_per_sec_ = ComputeEdgeAutoScrollVelocityDipPerSec(local_pos_dip.y);
    StartOrStopEdgeAutoScrollLoop();
}

void VirtualizedViewport::StopEdgeAutoScroll() noexcept {
    edge_auto_scroll_velocity_dip_per_sec_ = 0.0f;
    edge_auto_scroll_accum_dip_ = 0.0f;
    if (auto_scroll_anim_handle_ != kInvalidAnimationHandle) {
        const AnimationHandle handle = auto_scroll_anim_handle_;
        auto_scroll_anim_handle_ = kInvalidAnimationHandle;
        if (auto* host = GetHost()) {
            host->GetAnimations().Cancel(handle);
        }
    }
}

void VirtualizedViewport::StartOrStopEdgeAutoScrollLoop() {
    if (!IsEdgeAutoScrolling()) {
        StopEdgeAutoScroll();
        return;
    }
    if (auto_scroll_anim_handle_ != kInvalidAnimationHandle) {
        return;
    }
    if (auto* host = GetHost()) {
        // Refresh-rate-independent VSync ticker while edge auto-scrolling is active
        // (functional drag-scroll pump via StartPacedTick so it remains active in Power Saver
        // while skipping Present when clamped at bounds or moving < 1 physical pixel).
        std::weak_ptr<Widget> weak_self = weak_from_this();
        auto_scroll_anim_handle_ = host->GetAnimations().StartPacedTick(
            [this, weak_self](float delta_ms) -> AnimationScheduler::TickResult {
                auto locked = weak_self.lock();
                if (!locked) {
                    return AnimationScheduler::TickResult::StopNoRender;
                }
                const float step_ms = std::clamp(delta_ms, 0.1f, 100.0f);
                const bool moved = TickEdgeAutoScroll(step_ms);
                const bool keep_running = IsEdgeAutoScrolling();
                if (keep_running) {
                    return moved
                               ? AnimationScheduler::TickResult::ContinueAndRender
                               : AnimationScheduler::TickResult::ContinueSkipRender;
                }
                return moved
                           ? AnimationScheduler::TickResult::StopAndRender
                           : AnimationScheduler::TickResult::StopNoRender;
            },
            [this, weak_self](bool) {
                if (auto locked = weak_self.lock()) {
                    auto_scroll_anim_handle_ = kInvalidAnimationHandle;
                }
            },
            reinterpret_cast<uint64_t>(this));
    }
}

bool VirtualizedViewport::TickEdgeAutoScroll(float delta_ms) {
    edge_auto_scroll_velocity_dip_per_sec_ =
        ComputeEdgeAutoScrollVelocityDipPerSec(last_pointer_local_pos_dip_.y);
    if (!IsEdgeAutoScrolling()) {
        StopEdgeAutoScroll();
        return false;
    }

    const float delta_scroll = edge_auto_scroll_velocity_dip_per_sec_ * (delta_ms / 1000.0f);
    if ((edge_auto_scroll_accum_dip_ * delta_scroll) < 0.0f) {
        edge_auto_scroll_accum_dip_ = 0.0f;
    }
    edge_auto_scroll_accum_dip_ += delta_scroll;

    const float scale = (GetHost() != nullptr) ? (std::max)(1.0f, GetHost()->GetScaleFactor()) : 1.0f;
    const int64_t step_px = static_cast<int64_t>(
        std::trunc(static_cast<double>(edge_auto_scroll_accum_dip_) * static_cast<double>(scale)));
    if (step_px == 0) {
        return false;
    }

    const float applied_dip = static_cast<float>(static_cast<double>(step_px) / static_cast<double>(scale));
    edge_auto_scroll_accum_dip_ -= applied_dip;

    const float prev_offset = scroll_offset_y_dip_;
    ScrollByDelta(applied_dip, false);
    const bool moved = std::abs(scroll_offset_y_dip_ - prev_offset) > 0.01f;
    if (!moved) {
        edge_auto_scroll_accum_dip_ = 0.0f;
    }
    return moved;
}

void VirtualizedViewport::SyncScrollBarMetrics() {
    if (!v_scrollbar_) {
        return;
    }
    const RectF content_rc = GetViewportContentLocalRect();
    v_scrollbar_->SetMetrics(GetTotalDocumentHeight(), content_rc.Height(), scroll_offset_y_dip_);
    v_scrollbar_->SetVisible(v_scrollbar_->IsScrollable());
}

void VirtualizedViewport::SyncRecycledWidgets() {
    if (!widget_factory_ || !widget_binder_) {
        return;
    }

    const VisibleIndexRange range = ComputeVisibleIndexRange();
    const size_t needed_slots = range.Count();

    while (recycled_pool_.size() < needed_slots) {
        auto slot_widget = widget_factory_();
        if (!slot_widget) {
            break;
        }
        recycled_pool_.push_back(slot_widget);
        // Insert before scrollbar so scrollbar always renders on top
        InsertChild(children_.size() > 0 ? children_.size() - 1 : 0, slot_widget);
    }

    for (size_t i = 0; i < recycled_pool_.size(); ++i) {
        auto& w = recycled_pool_[i];
        if (!w) {
            continue;
        }
        if (i < needed_slots) {
            const size_t item_index = range.first_index + i;
            WidgetStateFlags item_state = item_state_cb_ ? item_state_cb_(item_index) : WidgetStateFlags::None;
            if (hovered_item_index_.has_value() && *hovered_item_index_ == item_index) {
                item_state = item_state | WidgetStateFlags::Hovered;
            }
            if (pressed_item_index_.has_value() && *pressed_item_index_ == item_index) {
                item_state = item_state | WidgetStateFlags::Pressed;
            }

            w->SetVisible(true);
            w->SetStateFlags(item_state);
            w->Arrange(GetItemViewportLocalRect(item_index));
            widget_binder_(w.get(), item_index, item_state);
        } else {
            w->SetVisible(false);
        }
    }
}

void VirtualizedViewport::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);

    const RectF content_rc = GetViewportContentLocalRect();
    cached_grid_metrics_ = LayoutEngine::ComputeGridMetrics(
        RectF::FromXYWH(0.0f, 0.0f, content_rc.Width(), content_rc.Height()),
        grid_cell_params_,
        item_count_);

    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, GetMaxScrollOffsetY());
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_dip_, GetMaxScrollOffsetY());

    if (v_scrollbar_) {
        const RectF local_rc = GetLocalBounds();
        const float sb_w = ScrollBarControl::kTrackSlotThicknessDip;
        v_scrollbar_->Arrange(RectF::FromXYWH(
            (std::max)(0.0f, local_rc.Width() - sb_w),
            content_rc.top,
            sb_w,
            content_rc.Height()));
        SyncScrollBarMetrics();
    }

    SyncRecycledWidgets();
}

void VirtualizedViewport::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid() || item_count_ == 0 || !item_paint_cb_) {
        return;
    }

    const RectF content_rc = GetViewportContentLocalRect();
    if (content_rc.IsEmpty()) {
        return;
    }

    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    RectF local_clip{};
    if (has_clip) {
        const RectF win_bounds = GetWindowBounds();
        local_clip = ctx.clip_rect_dip.Offset(-win_bounds.left, -win_bounds.top);
        if (!content_rc.Inflate(2.0f, 2.0f).Intersects(local_clip)) {
            return;
        }
    }

    core::PushPixelSnappedClip(ctx.dc, content_rc, ctx.scale_factor);

    const VisibleIndexRange range = ComputeVisibleIndexRange();
    std::optional<size_t> deferred_expanded_index;

    for (size_t idx = range.first_index; idx < range.end_index; ++idx) {
        WidgetStateFlags state = item_state_cb_ ? item_state_cb_(idx) : WidgetStateFlags::None;
        if (hovered_item_index_.has_value() && *hovered_item_index_ == idx) {
            state = state | WidgetStateFlags::Hovered;
        }
        if (pressed_item_index_.has_value() && *pressed_item_index_ == idx) {
            state = state | WidgetStateFlags::Pressed;
        }

        // In Grid mode, defer hovered/selected item to draw last so its expanded multi-line label
        // renders cleanly above adjacent lower cells.
        if (view_mode_ == VirtualizedViewMode::Grid &&
            hovered_item_index_.has_value() && *hovered_item_index_ == idx) {
            deferred_expanded_index = idx;
            continue;
        }

        const RectF item_rc = GetItemViewportLocalRect(idx);
        if (has_clip) {
            RectF visual_rc = item_rc.Inflate(2.0f, 2.0f);
            if (view_mode_ == VirtualizedViewMode::Grid &&
                (HasWidgetState(state, WidgetStateFlags::Selected) ||
                 HasWidgetState(state, WidgetStateFlags::Hovered) ||
                 HasWidgetState(state, WidgetStateFlags::Focused))) {
                visual_rc.left -= 2.0f;
                visual_rc.top -= 2.0f;
                visual_rc.right += 2.0f;
                visual_rc.bottom += (kGridExpandedLabelOverflowDip - 2.0f);
            }
            if (!visual_rc.Intersects(local_clip)) {
                continue;
            }
        }
        item_paint_cb_(ctx, idx, item_rc, state);
    }

    if (deferred_expanded_index.has_value()) {
        const size_t idx = *deferred_expanded_index;
        WidgetStateFlags state = item_state_cb_ ? item_state_cb_(idx) : WidgetStateFlags::None;
        state = state | WidgetStateFlags::Hovered;
        if (pressed_item_index_.has_value() && *pressed_item_index_ == idx) {
            state = state | WidgetStateFlags::Pressed;
        }
        const RectF item_rc = GetItemViewportLocalRect(idx);
        bool should_paint = true;
        if (has_clip) {
            RectF visual_rc = item_rc;
            visual_rc.left -= 4.0f;
            visual_rc.top -= 4.0f;
            visual_rc.right += 4.0f;
            visual_rc.bottom += kGridExpandedLabelOverflowDip;
            should_paint = visual_rc.Intersects(local_clip);
        }
        if (should_paint) {
            item_paint_cb_(ctx, idx, item_rc, state);
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

void VirtualizedViewport::OnPaintOverlay(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    if (marquee_box_.IsActive()) {
        const RectF content_rc = GetViewportContentLocalRect();
        core::PushPixelSnappedClip(ctx.dc, content_rc, ctx.scale_factor);

        marquee_box_.Paint(
            ctx,
            PointF{0.0f, scroll_offset_y_dip_},
            content_rc.TopLeft());

        ctx.dc->PopAxisAlignedClip();
    }
}

void VirtualizedViewport::OnMouseEnter(MouseEvent& event) {
    last_pointer_local_pos_dip_ = event.local_pos_dip;
    if (marquee_box_.IsArmed()) {
        return;
    }
    const bool dragging_scrollbar = v_scrollbar_ && v_scrollbar_->IsDraggingThumb();
    const auto hit_idx = (!dragging_scrollbar && ShouldAllowItemHoverAtViewportPoint(event.local_pos_dip))
                             ? HitTestItemAtViewportLocalPoint(event.local_pos_dip)
                             : std::nullopt;
    SetHoveredItemIndex(hit_idx);
}

void VirtualizedViewport::OnMouseMove(MouseEvent& event) {
    last_pointer_local_pos_dip_ = event.local_pos_dip;

    // Handle active or armed Marquee Selection / OLE Drag initiation
    if (pending_ole_drag_ && pressed_item_index_.has_value()) {
        const float dx = std::abs(event.local_pos_dip.x - press_down_local_pos_dip_.x);
        const float dy = std::abs(event.local_pos_dip.y - press_down_local_pos_dip_.y);
        if (dx >= MarqueeSelectionBox::kDragDebounceThresholdDip ||
            dy >= MarqueeSelectionBox::kDragDebounceThresholdDip) {
            auto self_guard = weak_from_this().lock();
            const size_t drag_idx = *pressed_item_index_;
            pending_ole_drag_ = false;
            clicked_on_mouse_down_ = false;
            pressed_item_index_.reset();
            ReleaseMouseCapture();
            if (ole_drag_start_cb_) {
                auto cb = ole_drag_start_cb_;
                cb(drag_idx, event);
            }
            event.handled = true;
            return;
        }
    }

    if (marquee_box_.IsArmed()) {
        const PointF doc_pt = ViewportLocalToDocument(event.local_pos_dip);
        marquee_box_.UpdateDocumentPoint(doc_pt);
        if (marquee_box_.IsActive()) {
            pressed_item_index_.reset();
            clicked_on_mouse_down_ = false;
        }
        edge_auto_scroll_velocity_dip_per_sec_ =
            ComputeEdgeAutoScrollVelocityDipPerSec(event.local_pos_dip.y);
        StartOrStopEdgeAutoScrollLoop();
        Invalidate();
        event.handled = true;
        return;
    }

    const bool dragging_scrollbar = v_scrollbar_ && v_scrollbar_->IsDraggingThumb();
    const auto hit_idx = (!dragging_scrollbar && ShouldAllowItemHoverAtViewportPoint(event.local_pos_dip))
                             ? HitTestItemAtViewportLocalPoint(event.local_pos_dip)
                             : std::nullopt;
    SetHoveredItemIndex(hit_idx);
}

void VirtualizedViewport::OnMouseLeave(MouseEvent& event) {
    (void)event;
    if (!marquee_box_.IsArmed()) {
        SetHoveredItemIndex(std::nullopt);
    }
}

void VirtualizedViewport::OnMouseDown(MouseEvent& event) {
    last_pointer_local_pos_dip_ = event.local_pos_dip;
    press_down_local_pos_dip_ = event.local_pos_dip;

    if (event.local_pos_dip.y < header_height_dip_) {
        return;
    }

    const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);

    if (event.button == MouseButton::Right) {
        if (item_context_menu_cb_) {
            auto self_guard = weak_from_this().lock();
            auto cb = item_context_menu_cb_;
            cb(hit_idx, event);
            event.handled = true;
        }
        return;
    }

    if (event.button == MouseButton::Middle) {
        if (hit_idx.has_value()) {
            middle_pressed_item_index_ = hit_idx;
            CaptureMouse();
            event.handled = true;
        }
        return;
    }

    if (event.button != MouseButton::Left) {
        return;
    }

    if (click_on_mouse_up_only_) {
        clicked_on_mouse_down_ = false;
        pending_ole_drag_ = false;
        marquee_box_.End();
        const auto prev_pressed = pressed_item_index_;
        if (hit_idx.has_value()) {
            pressed_item_index_ = hit_idx;
            CaptureMouse();
        } else {
            pressed_item_index_.reset();
        }
        InvalidateItemPair(prev_pressed, pressed_item_index_);
        event.handled = true;
        return;
    }

    // Determine whether pressing at this point arms OLE Drag or Marquee Selection Box,
    // while ALWAYS preserving full-row click selection when released without dragging >= 4 DIP!
    bool start_ole_drag_zone = false;
    if (hit_idx.has_value()) {
        const RectF item_rc = GetItemViewportLocalRect(*hit_idx);
        const PointF local_item_pt{
            event.local_pos_dip.x - item_rc.left,
            event.local_pos_dip.y - item_rc.top,
        };
        if (item_drag_hittest_cb_) {
            start_ole_drag_zone = item_drag_hittest_cb_(*hit_idx, local_item_pt);
        } else {
            // Default: in Grid mode, hitting inside cell body is item drag zone;
            // in List mode, leftmost 8 DIP is marquee zone.
            start_ole_drag_zone = (view_mode_ == VirtualizedViewMode::Grid) ||
                                  (local_item_pt.x >= MarqueeSelectionBox::kDetailsLeftMarqueeMarginDip);
        }
    }

    clicked_on_mouse_down_ = false;

    if (hit_idx.has_value()) {
        const auto prev_pressed = pressed_item_index_;
        pressed_item_index_ = hit_idx;
        if (start_ole_drag_zone) {
            pending_ole_drag_ = true;
            marquee_box_.End();
            CaptureMouse();

            // Select an unselected item immediately on plain Left-MouseDown for instant visual feedback,
            // while deferring collapse of an existing multi-selection to MouseUp so multi-file drag works!
            const bool has_mod = HasKeyModifier(event.modifiers, KeyModifiers::Ctrl) ||
                                 HasKeyModifier(event.modifiers, KeyModifiers::Shift);
            if (!has_mod && item_click_cb_) {
                const WidgetStateFlags cur_state =
                    item_state_cb_ ? item_state_cb_(*hit_idx) : WidgetStateFlags::None;
                if (!HasWidgetState(cur_state, WidgetStateFlags::Selected)) {
                    clicked_on_mouse_down_ = true;
                    auto self_guard = weak_from_this().lock();
                    auto cb = item_click_cb_;
                    cb(*hit_idx, event);
                }
            }
            InvalidateItemPair(prev_pressed, pressed_item_index_);
        } else {
            // Empty space right of filename, Date/Type/Size columns, or leftmost 8 DIP margin of a row:
            // keep pressed_item_index_ so a click (< 4 DIP movement) selects the row, while dragging >= 4 DIP
            // activates the rubber-band Marquee Selection Box!
            pending_ole_drag_ = false;
            marquee_box_.ArmAtDocumentPoint(
                ViewportLocalToDocument(event.local_pos_dip),
                event.modifiers,
                false);
            CaptureMouse();
            InvalidateItemPair(prev_pressed, pressed_item_index_);
        }
    } else {
        // Blank area below all items -> Arm Marquee Selection Box
        pressed_item_index_.reset();
        pending_ole_drag_ = false;
        marquee_box_.ArmAtDocumentPoint(
            ViewportLocalToDocument(event.local_pos_dip),
            event.modifiers,
            false);
        CaptureMouse();
    }

    event.handled = true;
}

void VirtualizedViewport::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Middle) {
        if (!middle_pressed_item_index_.has_value()) {
            return;
        }
        auto self_guard = weak_from_this().lock();
        const size_t pressed_mid = *middle_pressed_item_index_;
        middle_pressed_item_index_.reset();
        ReleaseMouseCapture();
        const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);
        if (hit_idx.has_value() && *hit_idx == pressed_mid && *hit_idx < item_count_ && item_click_cb_) {
            auto cb = item_click_cb_;
            cb(*hit_idx, event);
        }
        event.handled = true;
        return;
    }

    if (event.button != MouseButton::Left) {
        return;
    }

    auto self_guard = weak_from_this().lock();
    StopEdgeAutoScroll();

    const bool was_marquee_active = marquee_box_.IsActive();
    const bool was_clicked_on_down = clicked_on_mouse_down_;
    marquee_box_.End();
    pending_ole_drag_ = false;
    clicked_on_mouse_down_ = false;
    ReleaseMouseCapture();

    if (was_marquee_active) {
        pressed_item_index_.reset();
        Invalidate();
        event.handled = true;
        return;
    }

    if (click_on_mouse_up_only_) {
        const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);
        const auto pressed_idx = pressed_item_index_;
        pressed_item_index_.reset();
        InvalidateItemPair(pressed_idx, std::nullopt);
        if (pressed_idx.has_value() && *pressed_idx < item_count_ &&
            hit_idx == pressed_idx && item_click_cb_) {
            auto cb = item_click_cb_;
            cb(*pressed_idx, event);
        }
        event.handled = true;
        return;
    }

    const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);
    const float dx = std::abs(event.local_pos_dip.x - press_down_local_pos_dip_.x);
    const float dy = std::abs(event.local_pos_dip.y - press_down_local_pos_dip_.y);
    const bool within_click_slop =
        (dx < MarqueeSelectionBox::kDragDebounceThresholdDip &&
         dy < MarqueeSelectionBox::kDragDebounceThresholdDip);

    if (pressed_item_index_.has_value() && *pressed_item_index_ < item_count_ &&
        (hit_idx == pressed_item_index_ || within_click_slop)) {
        const size_t clicked_idx = *pressed_item_index_;
        pressed_item_index_.reset();
        InvalidateItemIndex(clicked_idx);
        if (!was_clicked_on_down && item_click_cb_) {
            auto cb = item_click_cb_;
            cb(clicked_idx, event);
        }
    } else {
        const auto prev_pressed = pressed_item_index_;
        pressed_item_index_.reset();
        InvalidateItemPair(prev_pressed, std::nullopt);
        // Clicking empty space without dragging clears selection if Replace mode
        if (!hit_idx.has_value() && marquee_selection_cb_ &&
            !HasKeyModifier(event.modifiers, KeyModifiers::Ctrl) &&
            !HasKeyModifier(event.modifiers, KeyModifiers::Shift)) {
            auto cb = marquee_selection_cb_;
            cb(RectF{}, MarqueeCombineMode::Replace);
        }
    }

    event.handled = true;
}

void VirtualizedViewport::OnMouseDoubleClick(MouseEvent& event) {
    if (event.button != MouseButton::Left || event.local_pos_dip.y < header_height_dip_) {
        return;
    }

    const auto hit_idx = HitTestItemAtViewportLocalPoint(event.local_pos_dip);
    if (hit_idx.has_value() && item_dblclick_cb_) {
        auto self_guard = weak_from_this().lock();
        marquee_box_.End();
        pending_ole_drag_ = false;
        clicked_on_mouse_down_ = false;
        pressed_item_index_.reset();
        ReleaseMouseCapture();
        auto cb = item_dblclick_cb_;
        cb(*hit_idx, event);
        event.handled = true;
    }
}

void VirtualizedViewport::OnMouseWheel(MouseEvent& event) {
    if (event.is_horizontal_wheel ||
        HasKeyModifier(event.modifiers, KeyModifiers::Ctrl) ||
        HasKeyModifier(event.modifiers, KeyModifiers::Shift)) {
        return;
    }
    last_pointer_local_pos_dip_ = event.local_pos_dip;
    const float row_step = (view_mode_ == VirtualizedViewMode::List)
                               ? (std::max)(28.0f, GetListRowStep())
                               : (std::max)(48.0f, cached_grid_metrics_.row_step_dip * 0.5f);
    const float notch_dist = SmoothScrollController::ComputeWheelNotchDistanceDip(
        row_step, GetViewportContentLocalRect().Height());
    const bool wheel_handled = smooth_scroll_.HandleWheel(
        this,
        scroll_offset_y_dip_,
        GetMaxScrollOffsetY(),
        event.wheel_delta,
        notch_dist,
        [this](float val) { ApplyScrollOffsetImmediate(val); },
        event.raw_wheel_delta);
    if (on_scroll_target_changed_cb_) {
        const float target_y = (wheel_handled || smooth_scroll_.IsAnimating())
            ? smooth_scroll_.GetTargetOffset()
            : scroll_offset_y_dip_;
        const float dir_sign = (event.wheel_delta < 0.0f) ? 1.0f : -1.0f;
        on_scroll_target_changed_cb_(target_y, dir_sign);
    }
    event.handled = true;
}

void VirtualizedViewport::OnMouseCaptureLost() {
    StopEdgeAutoScroll();
    const bool was_marquee_active = marquee_box_.IsActive();
    marquee_box_.End();
    pending_ole_drag_ = false;
    clicked_on_mouse_down_ = false;
    middle_pressed_item_index_.reset();
    if (pressed_item_index_.has_value() || was_marquee_active) {
        const auto prev_pressed = pressed_item_index_;
        pressed_item_index_.reset();
        if (was_marquee_active) {
            Invalidate();
        } else {
            InvalidateItemPair(prev_pressed, std::nullopt);
        }
    }
}

} // namespace liteshell::ui
