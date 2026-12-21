#include "os/pch.h"
#include "StartPinnedGridView.h"
#include "common/Constants.h"
#include "common/I18n.h"

#include <cwctype>

namespace liteshell::modules {

namespace {

[[nodiscard]] FluentIconGlyph ResolveFallbackGlyphForItem(const core::PinnedAppItem& item) noexcept {
    if (EqualsCaseInsensitiveAsciiW(item.aumid, kSettingsAumid) ||
        EqualsCaseInsensitiveAsciiW(item.target, kSettingsTargetUri)) {
        return FluentIconGlyph::Settings;
    }
    if (item.type == "folder") {
        return FluentIconGlyph::Folder;
    }
    if (item.type == "uri") {
        return FluentIconGlyph::NetworkGlobe;
    }
    if (item.type == "uwp_app") {
        return FluentIconGlyph::WindowsLogo;
    }
    return FluentIconGlyph::AppWindow;
}

[[nodiscard]] std::wstring TrimWhitespace(std::wstring_view str) {
    size_t first = 0;
    while (first < str.size() && std::iswspace(str[first]) != 0) {
        ++first;
    }
    size_t last = str.size();
    while (last > first && std::iswspace(str[last - 1]) != 0) {
        --last;
    }
    return std::wstring(str.substr(first, last - first));
}

struct CellContentLayout {
    float base_icon_size = StartPinnedGridView::kIconSizeDip;
    float icon_top_offset = 6.0f;
    float icon_label_gap = StartPinnedGridView::kIconLabelGapDip;
    float label_top = 0.0f;
    float label_h = 0.0f;
};

[[nodiscard]] CellContentLayout ComputeCellContentLayout(const RectF& cell_rect_dip) noexcept {
    CellContentLayout out{};
    const float cell_h = (std::max)(1.0f, cell_rect_dip.Height());
    const float inner_h = (std::max)(0.0f, cell_h - StartPinnedGridView::kCellInsetVerticalDip * 2.0f);
    out.icon_label_gap = (cell_h < 64.0f) ? 3.0f : StartPinnedGridView::kIconLabelGapDip;
    const float target_label_h = (cell_h >= 72.0f) ? 32.0f : 16.0f;
    out.base_icon_size = std::clamp(
        StartPinnedGridView::kIconSizeDip,
        18.0f,
        (std::max)(18.0f, inner_h - out.icon_label_gap - target_label_h));
    const float min_top_offset = StartPinnedGridView::kCellInsetVerticalDip + 1.0f;
    out.icon_top_offset = std::clamp(
        (cell_h - out.base_icon_size - out.icon_label_gap - target_label_h) * 0.5f + 2.0f,
        min_top_offset,
        14.0f);
    out.label_top = cell_rect_dip.top + out.icon_top_offset + out.base_icon_size + out.icon_label_gap;
    const float avail_label_h = (std::max)(
        0.0f,
        cell_rect_dip.bottom - StartPinnedGridView::kCellInsetVerticalDip - out.label_top);
    out.label_h = (std::min)(avail_label_h, 32.0f);
    return out;
}

struct PaginationDotWindow {
    size_t start_page = 0;
    size_t visible_count = 0;
    float start_y = 0.0f;
    float spacing = 14.0f;
    bool has_more_before = false;
    bool has_more_after = false;
};

[[nodiscard]] PaginationDotWindow ComputePaginationDotWindow(
    const RectF& strip,
    size_t page_count,
    size_t current_page) noexcept {
    PaginationDotWindow w{};
    if (page_count <= 1 || strip.IsEmpty()) {
        return w;
    }
    constexpr float kDotSpacingDip = 14.0f;
    constexpr float kStripPadYDip = 6.0f;
    const float avail_h = (std::max)(kDotSpacingDip, strip.Height() - kStripPadYDip * 2.0f);
    const size_t max_visible = (std::max)(
        size_t{1},
        static_cast<size_t>(std::floor(avail_h / kDotSpacingDip)));
    w.visible_count = (std::min)(page_count, max_visible);
    w.spacing = kDotSpacingDip;
    if (page_count > w.visible_count) {
        const size_t half = w.visible_count / 2;
        if (current_page > half) {
            w.start_page = (std::min)(current_page - half, page_count - w.visible_count);
        }
        w.has_more_before = (w.start_page > 0);
        w.has_more_after = (w.start_page + w.visible_count < page_count);
    }
    const float total_h = static_cast<float>(w.visible_count) * w.spacing;
    w.start_y = strip.Center().y - total_h * 0.5f;
    return w;
}

} // namespace

StartPinnedGridView::StartPinnedGridView() {
    SetId("start.pinned_grid");
    SetFocusable(true, 1);
    SetClipToBounds(true);

    inline_edit_ = std::make_shared<ui::InlineEditBox>();
    inline_edit_->SetId("start.inline_rename_edit");
    inline_edit_->SetVisible(false);
    inline_edit_->SetTextFormatRole(TextFormatRole::Caption);
    inline_edit_->SetCommitOnFocusLost(true);

    inline_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        if (!suppress_blur_commit_) {
            CommitInlineRename();
        }
    });

    inline_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        CancelInlineRename();
    });

    AddChild(inline_edit_);
}

void StartPinnedGridView::BindServices(
    shell_view::PinnedItemsManager* pinned_mgr,
    shell_view::IconExtractionPipeline* icon_pipeline,
    core::TextureResourcePool* texture_pool,
    core::EventBus* event_bus) {
    pinned_mgr_ = pinned_mgr;
    icon_pipeline_ = icon_pipeline;
    texture_pool_ = texture_pool;
    event_bus_ = event_bus;
}

void StartPinnedGridView::SetGridDimensions(int32_t columns, int32_t rows) {
    const int32_t clamped_cols = std::clamp(columns, 1, 12);
    const int32_t clamped_rows = std::clamp(rows, 1, 12);
    const float vp_h = GetGridViewportRectLocal().Height();
    const int32_t effective_rows = (vp_h > 1.0f)
        ? std::clamp(static_cast<int32_t>(std::floor(vp_h / kMinCellHeightDip)), 1, clamped_rows)
        : clamped_rows;
    if (columns_ == clamped_cols && configured_rows_ == clamped_rows && rows_ == effective_rows) {
        return;
    }
    columns_ = clamped_cols;
    configured_rows_ = clamped_rows;
    rows_ = effective_rows;
    SetCurrentPage(current_page_, false);
    Invalidate();
}

void StartPinnedGridView::RefreshItemsFromManager(bool request_textures_if_visible) {
    if (pinned_mgr_ == nullptr) {
        return;
    }
    requested_icon_keys_.clear();
    SetItems(pinned_mgr_->GetStartMenuItems());

    if (request_textures_if_visible) {
        const uint32_t dpi = (GetHost() != nullptr) ? GetHost()->GetDpi() : kDefaultSystemDpi;
        const uint32_t target_px = static_cast<uint32_t>(
            (std::max)(24, DipToPhysical(kIconSizeDip, dpi)));
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        pinned_mgr_->RequestStartMenuTexturesOnDemand(
            target_px,
            [weak_self](uint64_t, ID2D1Bitmap1*) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<StartPinnedGridView*>(locked.get());
                    if (!self->in_paint_pass_) {
                        self->Invalidate();
                    }
                }
            });
    }
}

void StartPinnedGridView::SetItems(std::vector<core::PinnedAppItem> items) {
    if (IsInlineRenaming()) {
        CancelInlineRename();
    }

    const bool has_same_id_sequence =
        !is_dragging_item_ &&
        !is_ole_reorder_dragging_ &&
        items.size() == items_.size() &&
        HasPendingSlotOffsetMotion() &&
        std::equal(
            items.begin(),
            items.end(),
            items_.begin(),
            [](const core::PinnedAppItem& a, const core::PinnedAppItem& b) {
                return a.id == b.id;
            });

    if (is_dragging_item_) {
        CancelActiveDrag(false);
    }

    items_ = std::move(items);
    if (!has_same_id_sequence) {
        StopSlotOffsetDriver();
        slot_visual_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
        slot_target_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
    }

    const size_t page_count = GetPageCount();
    if (current_page_ >= page_count) {
        current_page_ = (page_count > 0) ? (page_count - 1) : 0;
    }

    const float grid_h = GetGridViewportRectLocal().Height();
    page_scroll_offset_dip_ = static_cast<float>(current_page_) * grid_h;

    bool cleared_press = false;
    if (items_.empty()) {
        focused_index_.reset();
        hovered_index_.reset();
        if (pressed_index_.has_value() || right_pressed_index_.has_value() || drag_armed_) {
            cleared_press = true;
        }
        drag_armed_ = false;
        is_dragging_item_ = false;
        pressed_index_.reset();
        right_pressed_index_.reset();
    } else {
        if (focused_index_.has_value() && *focused_index_ >= items_.size()) {
            focused_index_ = items_.size() - 1;
        }
        if (pressed_index_.has_value() && *pressed_index_ >= items_.size()) {
            pressed_index_.reset();
            drag_armed_ = false;
            is_dragging_item_ = false;
            cleared_press = true;
        }
        if (right_pressed_index_.has_value() && *right_pressed_index_ >= items_.size()) {
            right_pressed_index_.reset();
            cleared_press = true;
        }
    }
    if (cleared_press && !drag_armed_ && !is_dragging_item_ &&
        !pressed_index_.has_value() && !right_pressed_index_.has_value()) {
        ReleaseMouseCapture();
    }

    Invalidate();
}

size_t StartPinnedGridView::GetPageCount() const noexcept {
    if (items_.empty()) {
        return 1;
    }
    const size_t per_page = GetItemsPerPage();
    return (items_.size() + per_page - 1) / per_page;
}

void StartPinnedGridView::SetCurrentPage(size_t page_index, bool animate) {
    const size_t max_page = GetPageCount() > 0 ? (GetPageCount() - 1) : 0;
    const size_t target_page = (std::min)(page_index, max_page);
    current_page_ = target_page;

    const float viewport_h = GetGridViewportRectLocal().Height();
    const float target_scroll = static_cast<float>(target_page) * viewport_h;

    if (GetHost() != nullptr && page_anim_handle_ != ui::kInvalidAnimationHandle) {
        GetHost()->GetAnimations().Cancel(page_anim_handle_);
        page_anim_handle_ = ui::kInvalidAnimationHandle;
    }

    if (!animate || GetHost() == nullptr || viewport_h <= 1.0f ||
        std::abs(page_scroll_offset_dip_ - target_scroll) < 0.5f) {
        page_scroll_offset_dip_ = target_scroll;
        if (IsInlineRenaming()) {
            UpdateInlineEditBounds();
        }
        Invalidate();
        return;
    }

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    const float page_step_dip = 1.0f / (std::max)(1.0f, GetHost()->GetScaleFactor());
    page_anim_handle_ = GetHost()->GetAnimations().StartPacedFloat(
        page_scroll_offset_dip_,
        target_scroll,
        200.0f,
        ui::EasingType::EaseOutCubic,
        page_step_dip,
        [weak_self](float val) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<StartPinnedGridView*>(locked.get());
                self->page_scroll_offset_dip_ = val;
                if (self->IsInlineRenaming()) {
                    self->UpdateInlineEditBounds();
                }
                self->Invalidate();
            }
        },
        [weak_self, target_scroll](bool completed) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<StartPinnedGridView*>(locked.get());
                self->page_anim_handle_ = ui::kInvalidAnimationHandle;
                if (completed && std::abs(self->page_scroll_offset_dip_ - target_scroll) > 0.01f) {
                    self->page_scroll_offset_dip_ = target_scroll;
                    if (self->IsInlineRenaming()) {
                        self->UpdateInlineEditBounds();
                    }
                    self->Invalidate();
                }
            }
        });
}

void StartPinnedGridView::SetShowKeyboardFocusRing(bool show) noexcept {
    if (show_keyboard_focus_ring_ != show) {
        show_keyboard_focus_ring_ = show;
        Invalidate();
    }
}

void StartPinnedGridView::SetFocusedItemIndex(std::optional<size_t> index, bool ensure_page_visible) {
    if (index.has_value() && *index >= items_.size()) {
        if (items_.empty()) {
            index.reset();
        } else {
            index = items_.size() - 1;
        }
    }

    if (focused_index_ == index && !ensure_page_visible) {
        return;
    }

    focused_index_ = index;
    if (ensure_page_visible && focused_index_.has_value()) {
        const size_t target_page = *focused_index_ / GetItemsPerPage();
        if (target_page != current_page_) {
            SetCurrentPage(target_page, true);
        }
    }
    Invalidate();
}

void StartPinnedGridView::FocusFirstItemOnCurrentPage() {
    if (items_.empty()) {
        focused_index_.reset();
        Invalidate();
        return;
    }
    const size_t first_idx = (std::min)(current_page_ * GetItemsPerPage(), items_.size() - 1);
    SetFocusedItemIndex(first_idx, false);
}

void StartPinnedGridView::FocusLastItemOnCurrentPage() {
    if (items_.empty()) {
        focused_index_.reset();
        Invalidate();
        return;
    }
    const size_t page_end = (std::min)((current_page_ + 1) * GetItemsPerPage(), items_.size());
    const size_t last_idx = (page_end > 0) ? (page_end - 1) : 0;
    SetFocusedItemIndex(last_idx, false);
}

bool StartPinnedGridView::BeginInlineRename(size_t item_index) {
    if (item_index >= items_.size() || inline_edit_ == nullptr) {
        return false;
    }
    if (is_dragging_item_) {
        CancelActiveDrag();
    }

    const size_t item_page = item_index / GetItemsPerPage();
    if (item_page != current_page_) {
        SetCurrentPage(item_page, false);
    }

    renaming_index_ = item_index;
    focused_index_ = item_index;
    suppress_blur_commit_ = false;

    UpdateInlineEditBounds();
    inline_edit_->SetText(items_[item_index].name, false);
    inline_edit_->SetVisible(true);
    inline_edit_->SelectAll();
    inline_edit_->RequestFocus();
    Invalidate();
    return true;
}

void StartPinnedGridView::CommitInlineRename() {
    if (!renaming_index_.has_value()) {
        return;
    }
    const size_t idx = *renaming_index_;
    renaming_index_.reset();

    suppress_blur_commit_ = true;
    const std::wstring raw_text = inline_edit_ ? inline_edit_->GetText() : L"";
    if (inline_edit_) {
        inline_edit_->SetVisible(false);
    }
    suppress_blur_commit_ = false;

    const std::wstring trimmed = TrimWhitespace(raw_text);
    if (idx < items_.size() && !trimmed.empty() && trimmed != items_[idx].name) {
        const std::string item_id = items_[idx].id;
        items_[idx].name = trimmed;
        if (pinned_mgr_ != nullptr) {
            (void)pinned_mgr_->RenamePinnedItem(
                events::PinTargetArea::StartMenu, item_id, trimmed);
        }
    }

    RequestFocus();
    Invalidate();
}

void StartPinnedGridView::CancelInlineRename() {
    if (!renaming_index_.has_value()) {
        return;
    }
    renaming_index_.reset();

    suppress_blur_commit_ = true;
    if (inline_edit_) {
        inline_edit_->SetVisible(false);
    }
    suppress_blur_commit_ = false;

    RequestFocus();
    Invalidate();
}

bool StartPinnedGridView::TickCrossPageDragHover() {
    if ((!is_dragging_item_ && !is_external_dragging_ && !is_ole_reorder_dragging_) ||
        cross_page_hover_kind_ == CrossPageHoverKind::None) {
        return false;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms < cross_page_hover_start_ms_ ||
        (now_ms - cross_page_hover_start_ms_) < kCrossPageHoverDelayMs) {
        if (on_arm_cross_page_timer_) {
            const uint32_t rem = static_cast<uint32_t>(
                kCrossPageHoverDelayMs - (std::min)(kCrossPageHoverDelayMs, now_ms - cross_page_hover_start_ms_));
            on_arm_cross_page_timer_((std::max)(16u, rem));
        }
        return false;
    }

    const size_t page_count = GetPageCount();
    size_t next_page = current_page_;
    if (cross_page_hover_kind_ == CrossPageHoverKind::PrevPageEdge) {
        if (current_page_ > 0) {
            next_page = current_page_ - 1;
        }
    } else if (cross_page_hover_kind_ == CrossPageHoverKind::NextPageEdge) {
        if (current_page_ + 1 < page_count) {
            next_page = current_page_ + 1;
        }
    } else if (cross_page_hover_kind_ == CrossPageHoverKind::SpecificDot) {
        if (cross_page_hover_dot_target_ < page_count) {
            next_page = cross_page_hover_dot_target_;
        }
    }

    if (next_page == current_page_) {
        ResetCrossPageHoverZone();
        return false;
    }

    SetCurrentPage(next_page, true);
    if (is_dragging_item_ || is_ole_reorder_dragging_) {
        UpdateDragReorderState(drag_current_pos_dip_, is_dragging_item_);
        (void)AdvanceSlotOffsetsToNow();
    } else if (is_external_dragging_) {
        external_drop_slot_index_ = HitTestInsertionSlotOnPage(drag_current_pos_dip_);
        EvaluateCrossPageHoverZone(drag_current_pos_dip_);
    }

    // Re-arm another one-shot 350ms timer if still holding at an edge with more pages to flip
    if (cross_page_hover_kind_ != CrossPageHoverKind::None) {
        cross_page_hover_start_ms_ = ::GetTickCount64();
        if (on_arm_cross_page_timer_) {
            on_arm_cross_page_timer_(static_cast<uint32_t>(kCrossPageHoverDelayMs));
        }
    }
    return true;
}

void StartPinnedGridView::CancelActiveDrag(bool animate) {
    if (on_arm_touch_hold_timer_) {
        on_arm_touch_hold_timer_(0);
    }
    ResetCrossPageHoverZone();
    if (!drag_armed_ && !is_dragging_item_ && !is_external_dragging_ && !is_ole_reorder_dragging_) {
        if (!animate) {
            ResetSlotOffsets(false);
        }
        return;
    }

    const bool was_internal_drag = is_dragging_item_;
    const size_t prev_source_index = drag_source_index_;
    if (was_internal_drag && animate) {
        (void)AdvanceSlotOffsetsToNow();
    }

    drag_armed_ = false;
    is_dragging_item_ = false;
    is_external_dragging_ = false;
    is_ole_reorder_dragging_ = false;
    external_drop_slot_index_.reset();
    touch_swiped_page_ = false;
    touch_context_menu_fired_ = false;
    ReleaseMouseCapture();

    if (was_internal_drag && animate && prev_source_index < items_.size()) {
        const RectF grid_vp = GetGridViewportRectLocal();
        if (!grid_vp.IsEmpty() && grid_vp.Contains(drag_current_pos_dip_)) {
            if (slot_visual_offsets_dip_.size() != items_.size()) {
                slot_visual_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
            }
            const PointF base = ComputeSlotBasePosDip(prev_source_index);
            const float floating_left = drag_current_pos_dip_.x - drag_grab_offset_dip_.x;
            const float floating_top = drag_current_pos_dip_.y - drag_grab_offset_dip_.y;
            slot_visual_offsets_dip_[prev_source_index] = PointF{
                floating_left - (grid_vp.left + base.x),
                floating_top - (grid_vp.top + base.y - page_scroll_offset_dip_),
            };
        }
    }

    ResetSlotOffsets(animate);
    Invalidate();
}

void StartPinnedGridView::OnExternalDragOver(PointF local_pos_dip) {
    if (IsInlineRenaming()) {
        CommitInlineRename();
    }
    is_external_dragging_ = true;
    drag_current_pos_dip_ = local_pos_dip;

    EvaluateCrossPageHoverZone(local_pos_dip);
    const auto new_slot = HitTestInsertionSlotOnPage(local_pos_dip);
    if (new_slot != external_drop_slot_index_) {
        external_drop_slot_index_ = new_slot;
        Invalidate();
    }
}

void StartPinnedGridView::OnExternalDragLeave() {
    ResetCrossPageHoverZone();
    if (is_external_dragging_ || external_drop_slot_index_.has_value()) {
        is_external_dragging_ = false;
        external_drop_slot_index_.reset();
        Invalidate();
    }
}

std::optional<size_t> StartPinnedGridView::ConsumeExternalDropSlot(PointF local_pos_dip) {
    ResetCrossPageHoverZone();
    const auto slot = HitTestInsertionSlotOnPage(local_pos_dip);
    is_external_dragging_ = false;
    external_drop_slot_index_.reset();
    Invalidate();
    return slot;
}

void StartPinnedGridView::OnOutboundReorderDragOver(
    PointF local_pos_dip,
    std::string_view source_item_id) {
    if (source_item_id.empty() || items_.empty()) {
        return;
    }
    if (IsInlineRenaming()) {
        CommitInlineRename();
    }

    size_t src_idx = items_.size();
    if (is_ole_reorder_dragging_ &&
        drag_source_index_ < items_.size() &&
        items_[drag_source_index_].id == source_item_id) {
        src_idx = drag_source_index_;
    } else {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].id == source_item_id) {
                src_idx = i;
                break;
            }
        }
    }
    if (src_idx >= items_.size()) {
        return;
    }

    if (!is_ole_reorder_dragging_) {
        is_ole_reorder_dragging_ = true;
        is_external_dragging_ = false;
        external_drop_slot_index_.reset();
        drag_source_index_ = src_idx;
        drag_target_index_ = src_idx;
        hovered_index_.reset();
        pressed_index_.reset();
        right_pressed_index_.reset();
        RecomputeDragTargetOffsets();
    }

    drag_current_pos_dip_ = local_pos_dip;
    UpdateDragReorderState(local_pos_dip, false);
    (void)AdvanceSlotOffsetsToNow();
    Invalidate();
}

void StartPinnedGridView::OnOutboundReorderDragLeave() {
    ResetCrossPageHoverZone();
    if (is_ole_reorder_dragging_) {
        is_ole_reorder_dragging_ = false;
        ResetSlotOffsets(true);
        Invalidate();
    }
}

bool StartPinnedGridView::CommitOutboundReorderDrop(
    PointF local_pos_dip,
    std::string_view source_item_id) {
    ResetCrossPageHoverZone();

    size_t src_idx = items_.size();
    if (is_ole_reorder_dragging_ &&
        drag_source_index_ < items_.size() &&
        items_[drag_source_index_].id == source_item_id) {
        src_idx = drag_source_index_;
    } else if (!source_item_id.empty()) {
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].id == source_item_id) {
                src_idx = i;
                break;
            }
        }
    }

    const bool was_ole_reordering = is_ole_reorder_dragging_;
    const size_t fallback_dst = was_ole_reordering ? drag_target_index_ : src_idx;
    if (was_ole_reordering) {
        (void)AdvanceSlotOffsetsToNow();
    }
    is_ole_reorder_dragging_ = false;

    if (src_idx >= items_.size()) {
        ResetSlotOffsets(false);
        Invalidate();
        return false;
    }

    const auto resolved_slot = was_ole_reordering
        ? ResolveDragTargetSlot(local_pos_dip, false)
        : HitTestItemAtLocalPoint(local_pos_dip, true);
    const size_t dst_idx = (std::min)(resolved_slot.value_or(fallback_dst), items_.size() - 1);

    std::vector<PointF> settle_offsets(items_.size(), PointF{0.0f, 0.0f});
    const size_t item_count = items_.size();
    for (size_t old_i = 0; old_i < item_count; ++old_i) {
        if (old_i == src_idx) {
            continue;
        }
        size_t new_i = old_i;
        if (src_idx < dst_idx && old_i > src_idx && old_i <= dst_idx) {
            new_i = old_i - 1;
        } else if (src_idx > dst_idx && old_i >= dst_idx && old_i < src_idx) {
            new_i = old_i + 1;
        }
        const PointF old_base = ComputeSlotBasePosDip(old_i);
        const PointF old_shift = (old_i < slot_visual_offsets_dip_.size())
            ? slot_visual_offsets_dip_[old_i]
            : PointF{0.0f, 0.0f};
        const PointF new_base = ComputeSlotBasePosDip(new_i);
        settle_offsets[new_i] = PointF{
            old_base.x + old_shift.x - new_base.x,
            old_base.y + old_shift.y - new_base.y,
        };
    }

    if (dst_idx < items_.size() && src_idx != dst_idx) {
        core::PinnedAppItem moved = std::move(items_[src_idx]);
        items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(src_idx));
        items_.insert(items_.begin() + static_cast<std::ptrdiff_t>(dst_idx), std::move(moved));
        focused_index_ = dst_idx;

        if (pinned_mgr_ != nullptr) {
            (void)pinned_mgr_->ReorderPinnedItem(
                events::PinTargetArea::StartMenu, src_idx, dst_idx);
        }
    }

    if (items_.size() == settle_offsets.size()) {
        slot_visual_offsets_dip_ = std::move(settle_offsets);
        slot_target_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
        EnsureSlotOffsetDriverRunning();
    } else {
        ResetSlotOffsets(false);
    }
    Invalidate();
    return true;
}

size_t StartPinnedGridView::PinDroppedPaths(
    std::span<const std::wstring> dropped_paths,
    std::optional<size_t> insert_at_slot) {
    if (pinned_mgr_ == nullptr || dropped_paths.empty()) {
        return 0;
    }

    size_t pinned_or_moved_count = 0;
    std::string last_affected_id;
    size_t next_slot = insert_at_slot.value_or((std::numeric_limits<size_t>::max)());

    for (const auto& path : dropped_paths) {
        if (path.empty()) {
            continue;
        }
        const auto unpacked = shell_view::PinnedItemsManager::UnpackAndDecoupleTarget(path);
        const bool was_newly_pinned = pinned_mgr_->PinItem(events::PinTargetArea::StartMenu, path);
        if (!was_newly_pinned && !insert_at_slot.has_value()) {
            continue;
        }

        if (!unpacked.id.empty()) {
            last_affected_id = unpacked.id;
            if (insert_at_slot.has_value()) {
                const auto cur_list = pinned_mgr_->GetStartMenuItems();
                for (size_t idx = 0; idx < cur_list.size(); ++idx) {
                    if (cur_list[idx].id == unpacked.id) {
                        const size_t clamped_dst = (std::min)(next_slot, cur_list.size() - 1);
                        if (idx != clamped_dst) {
                            (void)pinned_mgr_->ReorderPinnedItem(
                                events::PinTargetArea::StartMenu, idx, clamped_dst);
                        }
                        next_slot = clamped_dst + 1;
                        break;
                    }
                }
            }
        }
        ++pinned_or_moved_count;
    }

    if (pinned_or_moved_count > 0) {
        RefreshItemsFromManager(true);
        if (!last_affected_id.empty()) {
            for (size_t i = 0; i < items_.size(); ++i) {
                if (items_[i].id == last_affected_id) {
                    show_keyboard_focus_ring_ = true;
                    SetFocusedItemIndex(i, true);
                    break;
                }
            }
        }
    }
    return pinned_or_moved_count;
}

bool StartPinnedGridView::OnTouchLongPressTimerFired() {
    if (!active_pointer_is_touch_ || !drag_armed_ || is_dragging_item_ ||
        touch_swiped_page_ || touch_context_menu_fired_ || !pressed_index_.has_value()) {
        return false;
    }
    const size_t idx = *pressed_index_;
    if (idx >= items_.size()) {
        return false;
    }

    touch_context_menu_fired_ = true;
    drag_armed_ = false;
    pressed_index_.reset();
    focused_index_ = idx;
    ReleaseMouseCapture();
    Invalidate();

    if (on_context_menu_) {
        on_context_menu_(idx, items_[idx], GetItemCellScreenCenter(idx));
    }
    return true;
}

bool StartPinnedGridView::HandleContextMenuKeyOrGesture(PointI screen_pt, bool from_keyboard) {
    if (items_.empty() || !on_context_menu_) {
        return false;
    }
    if (from_keyboard || (screen_pt.x == -1 && screen_pt.y == -1)) {
        const size_t idx = focused_index_.value_or(0);
        if (idx < items_.size()) {
            show_keyboard_focus_ring_ = true;
            SetFocusedItemIndex(idx, true);
            on_context_menu_(idx, items_[idx], GetItemCellScreenCenter(idx));
            return true;
        }
        return false;
    }

    if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
        POINT client_pt{screen_pt.x, screen_pt.y};
        ::ScreenToClient(GetHost()->GetHwnd(), &client_pt);
        const uint32_t dpi = GetHost()->GetDpi();
        const PointF win_dip{PhysicalToDip(client_pt.x, dpi), PhysicalToDip(client_pt.y, dpi)};
        const PointF local_dip = WindowToLocal(win_dip);
        const auto hit = HitTestItemAtLocalPoint(local_dip, false);
        if (hit.has_value() && *hit < items_.size()) {
            focused_index_ = hit;
            Invalidate();
            on_context_menu_(*hit, items_[*hit], screen_pt);
            return true;
        }
    }
    return false;
}

bool StartPinnedGridView::WantsDirectTouchPointer(PointF local_pos_dip) const noexcept {
    if (IsInlineRenaming() && inline_edit_ != nullptr && inline_edit_->GetBounds().Contains(local_pos_dip)) {
        return false;
    }
    return true;
}

RectF StartPinnedGridView::GetHeaderRectLocal() const noexcept {
    return {0.0f, 0.0f, 0.0f, 0.0f};
}

RectF StartPinnedGridView::GetGridViewportRectLocal() const noexcept {
    const RectF content = GetContentLocalBounds();
    const float top = (std::min)(content.bottom, content.top + kHeaderHeightDip);
    return RectF{content.left, top, content.right, content.bottom};
}

RectF StartPinnedGridView::GetPaginationStripRectLocal() const noexcept {
    const RectF local = GetLocalBounds();
    const RectF content = GetContentLocalBounds();
    const float top = (std::min)(content.bottom, content.top + kHeaderHeightDip);
    const float right_margin = (std::max)(0.0f, local.right - content.right);
    if (right_margin >= 8.0f) {
        const float strip_w = (std::min)(kPaginationStripWidthDip, right_margin);
        const float left = content.right + (right_margin - strip_w) * 0.5f;
        return RectF{left, top, left + strip_w, content.bottom};
    }
    const float left = (std::max)(local.left, local.right - kPaginationStripWidthDip);
    return RectF{left, top, local.right, content.bottom};
}

PointF StartPinnedGridView::ComputeSlotBasePosDip(size_t item_index) const noexcept {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0) {
        return PointF{0.0f, 0.0f};
    }

    const size_t per_page = GetItemsPerPage();
    const size_t page = item_index / per_page;
    const size_t index_in_page = item_index % per_page;
    const int32_t col = static_cast<int32_t>(index_in_page % static_cast<size_t>(columns_));
    const int32_t row = static_cast<int32_t>(index_in_page / static_cast<size_t>(columns_));

    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);

    return PointF{
        static_cast<float>(col) * cell_w,
        static_cast<float>(page) * grid_vp.Height() + static_cast<float>(row) * cell_h,
    };
}

RectF StartPinnedGridView::GetSlotBaseRectLocal(size_t item_index) const noexcept {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0) {
        return {};
    }

    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);
    const PointF base = ComputeSlotBasePosDip(item_index);

    const float left = grid_vp.left + base.x;
    const float top = grid_vp.top + base.y - page_scroll_offset_dip_;
    return RectF::FromXYWH(left, top, cell_w, cell_h);
}

RectF StartPinnedGridView::GetItemCellRectLocal(size_t item_index) const noexcept {
    RectF base_rc = GetSlotBaseRectLocal(item_index);
    if (base_rc.IsEmpty()) {
        return {};
    }

    if (item_index < slot_visual_offsets_dip_.size()) {
        const PointF shift = slot_visual_offsets_dip_[item_index];
        base_rc.left += shift.x;
        base_rc.right += shift.x;
        base_rc.top += shift.y;
        base_rc.bottom += shift.y;
    }
    return base_rc;
}

PointI StartPinnedGridView::GetItemCellScreenCenter(size_t item_index) const noexcept {
    const RectF cell_local = GetItemCellRectLocal(item_index);
    const PointF win_pt = LocalToWindow(cell_local.Center());
    if (GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return PointI{static_cast<int32_t>(win_pt.x), static_cast<int32_t>(win_pt.y)};
    }
    const uint32_t dpi = GetHost()->GetDpi();
    POINT pt{
        DipToPhysical(win_pt.x, dpi),
        DipToPhysical(win_pt.y, dpi),
    };
    ::ClientToScreen(GetHost()->GetHwnd(), &pt);
    return PointI{pt.x, pt.y};
}

void StartPinnedGridView::Arrange(const RectF& final_rect_dip) {
    SetBounds(final_rect_dip);
    const float viewport_h = GetGridViewportRectLocal().Height();
    const int32_t effective_rows = (viewport_h > 1.0f)
        ? std::clamp(static_cast<int32_t>(std::floor(viewport_h / kMinCellHeightDip)), 1, configured_rows_)
        : configured_rows_;
    if (rows_ != effective_rows) {
        rows_ = effective_rows;
        const size_t max_page = (GetPageCount() > 0) ? (GetPageCount() - 1) : 0;
        if (current_page_ > max_page) {
            current_page_ = max_page;
        }
        if (GetHost() != nullptr && page_anim_handle_ != ui::kInvalidAnimationHandle) {
            GetHost()->GetAnimations().Cancel(page_anim_handle_, false);
            page_anim_handle_ = ui::kInvalidAnimationHandle;
        }
        page_scroll_offset_dip_ = static_cast<float>(current_page_) * viewport_h;
    } else if (page_anim_handle_ == ui::kInvalidAnimationHandle) {
        page_scroll_offset_dip_ = static_cast<float>(current_page_) * viewport_h;
    }
    if (IsInlineRenaming()) {
        UpdateInlineEditBounds();
    }
    if (is_dragging_item_ || is_ole_reorder_dragging_) {
        RecomputeDragTargetOffsets();
    }
}

std::wstring StartPinnedGridView::GetTooltipTextAt(PointF local_pos_dip) const {
    if (is_dragging_item_ || is_ole_reorder_dragging_ || IsInlineRenaming()) {
        return {};
    }
    const auto hit = HitTestItemAtLocalPoint(local_pos_dip, false);
    if (hit.has_value() && *hit < items_.size()) {
        return items_[*hit].name;
    }
    return {};
}

void StartPinnedGridView::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    struct PaintReentrancyGuard {
        bool& flag;
        explicit PaintReentrancyGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~PaintReentrancyGuard() noexcept { flag = false; }
    } paint_guard(in_paint_pass_);

    PaintHeader(ctx);

    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty()) {
        return;
    }

    if (items_.empty() && !is_external_dragging_) {
        PaintEmptyState(ctx, grid_vp);
        return;
    }

    // Clip cells strictly to the 6x6 grid viewport
    core::PushPixelSnappedClip(ctx.dc, grid_vp, ctx.scale_factor);

    if ((is_dragging_item_ || is_ole_reorder_dragging_) && drag_target_index_ < items_.size()) {
        const RectF target_slot = GetSlotBaseRectLocal(drag_target_index_)
                                      .Inflate(-kCellInsetHorizontalDip, -kCellInsetVerticalDip);
        if (!target_slot.IsEmpty() && target_slot.bottom >= grid_vp.top && target_slot.top <= grid_vp.bottom) {
            const D2D1_ROUNDED_RECT slot_rr = D2D1::RoundedRect(
                D2D1::RectF(target_slot.left, target_slot.top, target_slot.right, target_slot.bottom),
                6.0f,
                6.0f);
            const ColorRgba accent = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
            if (auto* fill_b = ctx.brushes->GetOrCreateSolidBrush(
                    accent.WithAlpha(0.08f * ctx.accumulated_opacity))) {
                ctx.dc->FillRoundedRectangle(slot_rr, fill_b);
            }
            if (auto* border_b = ctx.brushes->GetOrCreateSolidBrush(
                    accent.WithAlpha(0.32f * ctx.accumulated_opacity))) {
                ctx.dc->DrawRoundedRectangle(slot_rr, border_b, 1.0f);
            }
        }
    }

    for (size_t i = 0; i < items_.size(); ++i) {
        if ((is_dragging_item_ || is_ole_reorder_dragging_) && i == drag_source_index_) {
            continue; // Rendered as floating overlay on top or OLE drag image
        }
        const RectF cell_rect = GetItemCellRectLocal(i);
        if (cell_rect.bottom < grid_vp.top - 4.0f || cell_rect.top > grid_vp.bottom + 4.0f) {
            continue;
        }
        PaintGridCell(ctx, i, cell_rect, false);
    }

    if (is_external_dragging_ && external_drop_slot_index_.has_value()) {
        const RectF snap_cell = GetItemCellRectLocal(*external_drop_slot_index_)
                                    .Inflate(-kCellInsetHorizontalDip, -kCellInsetVerticalDip);
        if (!snap_cell.IsEmpty() && snap_cell.bottom >= grid_vp.top && snap_cell.top <= grid_vp.bottom) {
            const D2D1_ROUNDED_RECT snap_rr = D2D1::RoundedRect(
                D2D1::RectF(snap_cell.left, snap_cell.top, snap_cell.right, snap_cell.bottom),
                6.0f,
                6.0f);
            if (auto* fill_b = ctx.brushes->GetBrush(ThemeBrushRole::SelectionFill)) {
                ctx.dc->FillRoundedRectangle(snap_rr, fill_b);
            }
            if (auto* border_b = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                ctx.dc->DrawRoundedRectangle(snap_rr, border_b, 1.5f);
            }
        }
    }

    ctx.dc->PopAxisAlignedClip();

    if (GetPageCount() > 1) {
        PaintPaginationDots(ctx);
    }
}

void StartPinnedGridView::OnPaintOverlay(const PaintContext& ctx) {
    if (!ctx.IsValid() || !is_dragging_item_ || drag_source_index_ >= items_.size()) {
        return;
    }

    struct PaintReentrancyGuard {
        bool& flag;
        explicit PaintReentrancyGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~PaintReentrancyGuard() noexcept { flag = false; }
    } paint_guard(in_paint_pass_);

    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0) {
        return;
    }

    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);
    const RectF floating_rect = RectF::FromXYWH(
        drag_current_pos_dip_.x - drag_grab_offset_dip_.x,
        drag_current_pos_dip_.y - drag_grab_offset_dip_.y,
        cell_w,
        cell_h);

    PaintGridCell(ctx, drag_source_index_, floating_rect, true);
}

void StartPinnedGridView::OnMouseMove(ui::MouseEvent& event) {
    if (active_pointer_is_touch_ && touch_swiped_page_) {
        event.handled = true;
        return;
    }

    if (drag_armed_ && !is_dragging_item_) {
        const float dx = event.local_pos_dip.x - drag_press_pos_dip_.x;
        const float dy = event.local_pos_dip.y - drag_press_pos_dip_.y;
        const float dist_sq = dx * dx + dy * dy;

        if (active_pointer_is_touch_) {
            const uint64_t elapsed_ms = ::GetTickCount64() - touch_down_tick_ms_;
            // Fast vertical touch swipe flips pages smoothly
            if (elapsed_ms < kTouchDragHoldMinMs &&
                GetPageCount() > 1 &&
                std::abs(dy) >= 22.0f &&
                std::abs(dy) > std::abs(dx) * 1.15f) {
                if (on_arm_touch_hold_timer_) {
                    on_arm_touch_hold_timer_(0);
                }
                drag_armed_ = false;
                pressed_index_.reset();
                touch_swiped_page_ = true;
                if (dy < 0.0f && current_page_ + 1 < GetPageCount()) {
                    SetCurrentPage(current_page_ + 1, true);
                } else if (dy > 0.0f && current_page_ > 0) {
                    SetCurrentPage(current_page_ - 1, true);
                }
                Invalidate();
                event.handled = true;
                return;
            }

            // Touch long-press + move enters drag-and-drop reorder mode
            if (elapsed_ms >= kTouchDragHoldMinMs && dist_sq >= 64.0f &&
                pressed_index_.has_value() && drag_source_index_ < items_.size()) {
                if (on_arm_touch_hold_timer_) {
                    on_arm_touch_hold_timer_(0);
                }
                if (IsInlineRenaming()) {
                    CommitInlineRename();
                }
                is_dragging_item_ = true;
                drag_target_index_ = drag_source_index_;
                hovered_index_.reset();
                pressed_index_.reset();
                RecomputeDragTargetOffsets();
            } else if (dist_sq >= 100.0f) {
                // Moved too far horizontally before hold threshold -> cancel stationary long-press menu
                if (on_arm_touch_hold_timer_) {
                    on_arm_touch_hold_timer_(0);
                }
            }
        } else if (dist_sq >= (kDragThresholdDip * kDragThresholdDip) &&
                   pressed_index_.has_value() &&
                   drag_source_index_ < items_.size()) {
            if (IsInlineRenaming()) {
                CommitInlineRename();
            }
            is_dragging_item_ = true;
            drag_target_index_ = drag_source_index_;
            hovered_index_.reset();
            pressed_index_.reset();
            RecomputeDragTargetOffsets();
        }
    }

    if (is_dragging_item_) {
        if (on_start_external_drag_out_ &&
            drag_source_index_ < items_.size() &&
            GetHost() != nullptr &&
            GetHost()->GetHwnd() != nullptr) {
            RECT win_rc{};
            POINT cursor_pt{};
            if (::GetWindowRect(GetHost()->GetHwnd(), &win_rc) != FALSE &&
                ::GetCursorPos(&cursor_pt) != FALSE) {
                const int32_t margin_px = DipToPhysical(10.0f, GetHost()->GetDpi());
                ::InflateRect(&win_rc, margin_px, margin_px);
                if (::PtInRect(&win_rc, cursor_pt) == FALSE) {
                    const core::PinnedAppItem dragged_item = items_[drag_source_index_];
                    CancelActiveDrag(true);
                    on_start_external_drag_out_(dragged_item);
                    event.handled = true;
                    return;
                }
            }
        }
        drag_current_pos_dip_ = event.local_pos_dip;
        UpdateDragReorderState(event.local_pos_dip, true);
        (void)AdvanceSlotOffsetsToNow();
        Invalidate();
        event.handled = true;
        return;
    }

    const auto dot_hit = HitTestPaginationDotAtLocalPoint(event.local_pos_dip);
    const auto item_hit = dot_hit.has_value()
                              ? std::nullopt
                              : HitTestItemAtLocalPoint(event.local_pos_dip, false);

    if (hovered_dot_page_ != dot_hit || hovered_index_ != item_hit) {
        hovered_dot_page_ = dot_hit;
        hovered_index_ = item_hit;
        SetCursor((dot_hit.has_value() || item_hit.has_value())
                      ? ui::CursorType::Hand
                      : ui::CursorType::Arrow);
        Invalidate();
    }
}

void StartPinnedGridView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_index_.has_value() || hovered_dot_page_.has_value()) {
        hovered_index_.reset();
        hovered_dot_page_.reset();
        Invalidate();
    }
}

void StartPinnedGridView::OnMouseDown(ui::MouseEvent& event) {
    if (IsInlineRenaming()) {
        const RectF edit_bounds = inline_edit_->GetBounds();
        if (!edit_bounds.Contains(event.local_pos_dip)) {
            CommitInlineRename();
        }
    }

    show_keyboard_focus_ring_ = false;
    RequestFocus();

    if (event.button == ui::MouseButton::Left) {
        touch_swiped_page_ = false;
        touch_context_menu_fired_ = false;
        touch_down_tick_ms_ = ::GetTickCount64();

        // Check pagination dots
        const auto dot_hit = HitTestPaginationDotAtLocalPoint(event.local_pos_dip);
        if (dot_hit.has_value()) {
            SetCurrentPage(*dot_hit, true);
            event.handled = true;
            return;
        }

        const auto item_hit = HitTestItemAtLocalPoint(event.local_pos_dip, false);
        pressed_index_ = item_hit;
        drag_press_pos_dip_ = event.local_pos_dip;
        drag_current_pos_dip_ = event.local_pos_dip;

        if (item_hit.has_value()) {
            focused_index_ = item_hit;
            drag_armed_ = true;
            is_dragging_item_ = false;
            drag_source_index_ = *item_hit;
            drag_target_index_ = *item_hit;
            const RectF cell_rc = GetItemCellRectLocal(*item_hit);
            drag_grab_offset_dip_ = PointF{
                event.local_pos_dip.x - cell_rc.left,
                event.local_pos_dip.y - cell_rc.top,
            };
            CaptureMouse();
            if (active_pointer_is_touch_ && on_arm_touch_hold_timer_) {
                on_arm_touch_hold_timer_(static_cast<uint32_t>(kTouchLongPressDelayMs));
            }
        } else if (active_pointer_is_touch_ && GetPageCount() > 1) {
            // Allow vertical touch swipe starting on empty grid space too
            drag_armed_ = true;
            is_dragging_item_ = false;
            CaptureMouse();
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        if (drag_armed_ || is_dragging_item_) {
            event.handled = true;
            return;
        }
        const auto item_hit = HitTestItemAtLocalPoint(event.local_pos_dip, false);
        right_pressed_index_.reset();
        if (item_hit.has_value() && *item_hit < items_.size()) {
            focused_index_ = item_hit;
            right_pressed_index_ = item_hit;
            CaptureMouse();
            Invalidate();
        }
        event.handled = true;
    }
}

void StartPinnedGridView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button == ui::MouseButton::Left) {
        if (on_arm_touch_hold_timer_) {
            on_arm_touch_hold_timer_(0);
        }
        ResetCrossPageHoverZone();

        const bool was_dragging = is_dragging_item_;
        const bool was_touch_consumed = touch_swiped_page_ || touch_context_menu_fired_;
        const size_t src_idx = drag_source_index_;
        const size_t dst_idx = drag_target_index_;
        const auto prev_pressed = pressed_index_;

        drag_armed_ = false;
        is_dragging_item_ = false;
        touch_swiped_page_ = false;
        touch_context_menu_fired_ = false;
        pressed_index_.reset();
        if (!right_pressed_index_.has_value()) {
            ReleaseMouseCapture();
        }

        if (was_touch_consumed) {
            Invalidate();
            event.handled = true;
            return;
        }

        if (was_dragging) {
            (void)AdvanceSlotOffsetsToNow();
            const RectF grid_vp = GetGridViewportRectLocal();
            const size_t item_count = items_.size();
            const size_t safe_dst = (item_count > 0) ? (std::min)(dst_idx, item_count - 1) : 0;

            std::vector<PointF> settle_offsets(item_count, PointF{0.0f, 0.0f});
            if (src_idx < item_count && !grid_vp.IsEmpty()) {
                for (size_t old_i = 0; old_i < item_count; ++old_i) {
                    if (old_i == src_idx) {
                        continue;
                    }
                    size_t new_i = old_i;
                    if (src_idx < safe_dst && old_i > src_idx && old_i <= safe_dst) {
                        new_i = old_i - 1;
                    } else if (src_idx > safe_dst && old_i >= safe_dst && old_i < src_idx) {
                        new_i = old_i + 1;
                    }
                    const PointF old_base = ComputeSlotBasePosDip(old_i);
                    const PointF old_shift = (old_i < slot_visual_offsets_dip_.size())
                        ? slot_visual_offsets_dip_[old_i]
                        : PointF{0.0f, 0.0f};
                    const PointF new_base = ComputeSlotBasePosDip(new_i);
                    settle_offsets[new_i] = PointF{
                        old_base.x + old_shift.x - new_base.x,
                        old_base.y + old_shift.y - new_base.y,
                    };
                }

                const PointF dst_base = ComputeSlotBasePosDip(safe_dst);
                const float floating_left = drag_current_pos_dip_.x - drag_grab_offset_dip_.x;
                const float floating_top = drag_current_pos_dip_.y - drag_grab_offset_dip_.y;
                settle_offsets[safe_dst] = PointF{
                    floating_left - (grid_vp.left + dst_base.x),
                    floating_top - (grid_vp.top + dst_base.y - page_scroll_offset_dip_),
                };
            }

            if (src_idx < item_count && safe_dst < item_count && src_idx != safe_dst) {
                core::PinnedAppItem moved = std::move(items_[src_idx]);
                items_.erase(items_.begin() + static_cast<std::ptrdiff_t>(src_idx));
                items_.insert(items_.begin() + static_cast<std::ptrdiff_t>(safe_dst), std::move(moved));
                focused_index_ = safe_dst;

                if (pinned_mgr_ != nullptr) {
                    (void)pinned_mgr_->ReorderPinnedItem(
                        events::PinTargetArea::StartMenu, src_idx, safe_dst);
                }
            }

            if (items_.size() == settle_offsets.size()) {
                slot_visual_offsets_dip_ = std::move(settle_offsets);
                slot_target_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
                EnsureSlotOffsetDriverRunning();
            } else {
                ResetSlotOffsets(false);
            }
            Invalidate();
            event.handled = true;
            return;
        }

        const auto hit_up = HitTestItemAtLocalPoint(event.local_pos_dip, false);
        if (prev_pressed.has_value() && hit_up == prev_pressed && *hit_up < items_.size()) {
            const bool force_admin =
                ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
            if (on_activate_item_) {
                on_activate_item_(items_[*hit_up], force_admin);
            }
        }
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.button == ui::MouseButton::Right) {
        const auto prev_right = right_pressed_index_;
        right_pressed_index_.reset();
        if (!prev_right.has_value()) {
            return;
        }
        if (!drag_armed_ && !is_dragging_item_ && !pressed_index_.has_value()) {
            ReleaseMouseCapture();
        }
        Invalidate();

        const auto item_hit = HitTestItemAtLocalPoint(event.local_pos_dip, false);
        if (item_hit.has_value() && item_hit == prev_right && *item_hit < items_.size() && on_context_menu_) {
            focused_index_ = item_hit;
            Invalidate();

            PointI screen_pt = GetItemCellScreenCenter(*item_hit);
            if (GetHost() != nullptr && GetHost()->GetHwnd() != nullptr) {
                const uint32_t dpi = GetHost()->GetDpi();
                POINT pt{
                    DipToPhysical(event.window_pos_dip.x, dpi),
                    DipToPhysical(event.window_pos_dip.y, dpi),
                };
                ::ClientToScreen(GetHost()->GetHwnd(), &pt);
                screen_pt = PointI{pt.x, pt.y};
            }
            on_context_menu_(*item_hit, items_[*item_hit], screen_pt);
        }
        event.handled = true;
    }
}

void StartPinnedGridView::OnMouseCaptureLost() {
    const bool had_state =
        drag_armed_ || is_dragging_item_ || pressed_index_.has_value() ||
        right_pressed_index_.has_value() || touch_swiped_page_;
    pressed_index_.reset();
    right_pressed_index_.reset();
    if (drag_armed_ || is_dragging_item_) {
        CancelActiveDrag(true);
    } else if (had_state) {
        touch_swiped_page_ = false;
        touch_context_menu_fired_ = false;
        Invalidate();
    }
}

void StartPinnedGridView::OnMouseWheel(ui::MouseEvent& event) {
    if (GetPageCount() <= 1) {
        return;
    }
    if (event.wheel_delta <= -0.25f) {
        if (current_page_ + 1 < GetPageCount()) {
            SetCurrentPage(current_page_ + 1, true);
        }
        event.handled = true;
    } else if (event.wheel_delta >= 0.25f) {
        if (current_page_ > 0) {
            SetCurrentPage(current_page_ - 1, true);
        }
        event.handled = true;
    }
}

void StartPinnedGridView::OnKeyDown(ui::KeyEvent& event) {
    if (IsInlineRenaming()) {
        return;
    }

    // Tab / Shift+Tab switches focus domain between 6x6 Grid and Bottom Bar
    if (event.virtual_key == VK_TAB) {
        const bool forward = !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
        if (on_tab_navigate_out_) {
            on_tab_navigate_out_(forward);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_ESCAPE) {
        if (is_dragging_item_) {
            CancelActiveDrag();
            event.handled = true;
        }
        return;
    }

    if (items_.empty()) {
        if (event.virtual_key == VK_UP && on_navigate_up_) {
            on_navigate_up_();
            event.handled = true;
        }
        return;
    }

    show_keyboard_focus_ring_ = true;

    const size_t per_page = GetItemsPerPage();
    const size_t cols = static_cast<size_t>((std::max)(1, columns_));

    // PageUp / PageDown
    if (event.virtual_key == VK_PRIOR) {
        if (current_page_ > 0) {
            SetCurrentPage(current_page_ - 1, true);
            FocusFirstItemOnCurrentPage();
        } else {
            SetFocusedItemIndex(0, true);
        }
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_NEXT) {
        if (current_page_ + 1 < GetPageCount()) {
            SetCurrentPage(current_page_ + 1, true);
            FocusFirstItemOnCurrentPage();
        } else {
            SetFocusedItemIndex(items_.size() - 1, true);
        }
        event.handled = true;
        return;
    }

    // Home / End
    if (event.virtual_key == VK_HOME) {
        if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
            SetFocusedItemIndex(0, true);
        } else {
            FocusFirstItemOnCurrentPage();
        }
        event.handled = true;
        return;
    }
    if (event.virtual_key == VK_END) {
        if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl)) {
            SetFocusedItemIndex(items_.size() - 1, true);
        } else {
            FocusLastItemOnCurrentPage();
        }
        event.handled = true;
        return;
    }

    // Ensure an item is focused before processing directional or action keys
    if (!focused_index_.has_value()) {
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
            event.virtual_key == VK_UP || event.virtual_key == VK_DOWN ||
            event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
            FocusFirstItemOnCurrentPage();
            event.handled = true;
        }
        return;
    }

    const size_t cur = *focused_index_;

    switch (event.virtual_key) {
        case VK_LEFT: {
            if (cur > 0) {
                SetFocusedItemIndex(cur - 1, true);
            }
            event.handled = true;
            break;
        }
        case VK_RIGHT: {
            if (cur + 1 < items_.size()) {
                SetFocusedItemIndex(cur + 1, true);
            }
            event.handled = true;
            break;
        }
        case VK_UP: {
            const size_t page = cur / per_page;
            const size_t in_page = cur % per_page;
            const size_t row = in_page / cols;
            const size_t col = in_page % cols;

            if (row > 0) {
                SetFocusedItemIndex(cur - cols, true);
            } else if (page > 0) {
                // Cross-page upward transition to bottom row of previous page
                const size_t prev_page_last_row = static_cast<size_t>((std::max)(1, rows_) - 1);
                const size_t candidate = (page - 1) * per_page + prev_page_last_row * cols + col;
                SetFocusedItemIndex((std::min)(candidate, items_.size() - 1), true);
            } else if (on_navigate_up_) {
                on_navigate_up_();
            }
            event.handled = true;
            break;
        }
        case VK_DOWN: {
            const size_t page = cur / per_page;
            const size_t in_page = cur % per_page;
            const size_t row = in_page / cols;
            const size_t col = in_page % cols;
            const size_t max_rows = static_cast<size_t>((std::max)(1, rows_));

            if (row + 1 < max_rows) {
                const size_t next_in_page = cur + cols;
                const size_t page_limit = (std::min)((page + 1) * per_page, items_.size());
                if (next_in_page < page_limit) {
                    SetFocusedItemIndex(next_in_page, true);
                } else if (cur < page_limit - 1) {
                    SetFocusedItemIndex(page_limit - 1, true);
                } else if (page + 1 < GetPageCount()) {
                    const size_t next_page_candidate = (page + 1) * per_page + col;
                    SetFocusedItemIndex((std::min)(next_page_candidate, items_.size() - 1), true);
                }
            } else if (page + 1 < GetPageCount()) {
                // Cross-page downward transition to top row of next page
                const size_t next_page_candidate = (page + 1) * per_page + col;
                SetFocusedItemIndex((std::min)(next_page_candidate, items_.size() - 1), true);
            }
            event.handled = true;
            break;
        }
        case VK_RETURN:
        case VK_SPACE: {
            if (cur < items_.size() && on_activate_item_) {
                const bool force_admin =
                    (event.virtual_key == VK_RETURN) &&
                    ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                    ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
                on_activate_item_(items_[cur], force_admin);
            }
            event.handled = true;
            break;
        }
        case VK_F2: {
            if (!ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
                !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt) &&
                !ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift)) {
                (void)BeginInlineRename(cur);
                event.handled = true;
            }
            break;
        }
        case VK_APPS: {
            if (cur < items_.size() && on_context_menu_) {
                on_context_menu_(cur, items_[cur], GetItemCellScreenCenter(cur));
            }
            event.handled = true;
            break;
        }
        case VK_F10: {
            if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) &&
                cur < items_.size() && on_context_menu_) {
                on_context_menu_(cur, items_[cur], GetItemCellScreenCenter(cur));
                event.handled = true;
            }
            break;
        }
        default:
            break;
    }
}

void StartPinnedGridView::OnChar(ui::CharEvent& event) {
    // Pure arrow/function key navigation; never intercept letter/digit input.
    (void)event;
}

void StartPinnedGridView::OnFocusGained() {
    if (show_keyboard_focus_ring_ && !focused_index_.has_value() && !items_.empty()) {
        FocusFirstItemOnCurrentPage();
    }
    Invalidate();
}

void StartPinnedGridView::OnFocusLost() {
    Invalidate();
}

std::optional<size_t> StartPinnedGridView::HitTestItemAtLocalPoint(
    PointF local_pos_dip,
    bool allow_clamped_for_drag) const noexcept {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0 || items_.empty()) {
        return std::nullopt;
    }

    if (!allow_clamped_for_drag && !grid_vp.Contains(local_pos_dip)) {
        return std::nullopt;
    }

    const float rel_x = std::clamp(local_pos_dip.x - grid_vp.left, 0.0f, grid_vp.Width() - 0.01f);
    const float rel_y = std::clamp(local_pos_dip.y - grid_vp.top, 0.0f, grid_vp.Height() - 0.01f);

    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);

    const int32_t col = std::clamp(static_cast<int32_t>(rel_x / cell_w), 0, columns_ - 1);
    const int32_t row = std::clamp(static_cast<int32_t>(rel_y / cell_h), 0, rows_ - 1);

    const size_t slot_in_page = static_cast<size_t>(row * columns_ + col);
    const size_t candidate = current_page_ * GetItemsPerPage() + slot_in_page;

    if (allow_clamped_for_drag) {
        return (std::min)(candidate, items_.size() - 1);
    }

    if (candidate >= items_.size()) {
        return std::nullopt;
    }
    return candidate;
}

std::optional<size_t> StartPinnedGridView::HitTestPaginationDotAtLocalPoint(
    PointF local_pos_dip) const noexcept {
    const size_t page_count = GetPageCount();
    if (page_count <= 1) {
        return std::nullopt;
    }

    const RectF strip = GetPaginationStripRectLocal();
    if (!strip.Contains(local_pos_dip)) {
        return std::nullopt;
    }

    const PaginationDotWindow win = ComputePaginationDotWindow(strip, page_count, current_page_);
    for (size_t k = 0; k < win.visible_count; ++k) {
        const size_t page_idx = win.start_page + k;
        const float dot_cy = win.start_y + (static_cast<float>(k) + 0.5f) * win.spacing;
        const RectF dot_hit_box{
            strip.left,
            dot_cy - win.spacing * 0.5f,
            strip.right,
            dot_cy + win.spacing * 0.5f,
        };
        if (dot_hit_box.Contains(local_pos_dip)) {
            return page_idx;
        }
    }
    return std::nullopt;
}

std::optional<size_t> StartPinnedGridView::HitTestInsertionSlotOnPage(PointF local_pos_dip) const noexcept {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0) {
        return std::nullopt;
    }
    if (!grid_vp.Contains(local_pos_dip)) {
        return items_.size();
    }

    const float rel_x = std::clamp(local_pos_dip.x - grid_vp.left, 0.0f, grid_vp.Width() - 0.01f);
    const float rel_y = std::clamp(local_pos_dip.y - grid_vp.top, 0.0f, grid_vp.Height() - 0.01f);
    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);

    const int32_t col = std::clamp(static_cast<int32_t>(rel_x / cell_w), 0, columns_ - 1);
    const int32_t row = std::clamp(static_cast<int32_t>(rel_y / cell_h), 0, rows_ - 1);
    const size_t slot_in_page = static_cast<size_t>(row * columns_ + col);
    const size_t candidate = current_page_ * GetItemsPerPage() + slot_in_page;
    return (std::min)(candidate, items_.size());
}

void StartPinnedGridView::SetRecycleBinEmpty(bool is_empty) {
    if (recycle_bin_empty_ == is_empty) {
        return;
    }
    recycle_bin_empty_ = is_empty;
    requested_icon_keys_.clear();
    if (!in_paint_pass_) {
        Invalidate();
    }
}

ID2D1Bitmap1* StartPinnedGridView::ResolveOrRequestItemIcon(
    const PaintContext& ctx,
    const core::PinnedAppItem& item) {
    if (texture_pool_ == nullptr || item.id.empty()) {
        return nullptr;
    }

    const uint32_t target_px = static_cast<uint32_t>(
        (std::max)(24, DipToPhysical(kIconSizeDip, ctx.dpi)));

    // Recycle Bin must always reflect live empty/full state instead of a statically baked PNG.
    if (shell_view::IsRecycleBinVirtualPath(item.target)) {
        if (icon_pipeline_ == nullptr) {
            return nullptr;
        }
        shell_view::IconExtractionRequest rb_req{};
        rb_req.path_or_aumid = shell_view::kVirtualPathRecycleBin;
        rb_req.item_kind = shell_view::ShellItemKind::VirtualRecycleBin;
        rb_req.target_size_px = target_px;
        rb_req.is_recycle_bin_empty = recycle_bin_empty_;
        rb_req.overlay_flags = shell_view::IconOverlayFlags::None;

        const uint64_t rb_key = icon_pipeline_->ComputeRequestKey(rb_req);
        if (ID2D1Bitmap1* rb_bmp = texture_pool_->FindTexture(rb_key)) {
            return rb_bmp;
        }
        if (!requested_icon_keys_.insert(rb_key).second) {
            return nullptr;
        }
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        return icon_pipeline_->RequestIconAsync(
            rb_req,
            core::TextureCacheTier::DynamicLru,
            [weak_self](uint64_t, ID2D1Bitmap1*) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<StartPinnedGridView*>(locked.get());
                    if (!self->in_paint_pass_) {
                        self->Invalidate();
                    }
                }
            });
    }

    const std::wstring id_wide = os::FileSystemUtils::Utf8ToWide(item.id);
    const uint64_t key_with_size = core::TextureResourcePool::ComputeTextureKey(id_wide, target_px);
    const uint64_t key_default_64 = core::TextureResourcePool::ComputeTextureKey(id_wide, 64);
    const uint64_t key_unscaled = core::TextureResourcePool::ComputeTextureKey(id_wide, 0);

    if (ID2D1Bitmap1* bmp = texture_pool_->FindTexture(key_with_size)) {
        return bmp;
    }
    if (ID2D1Bitmap1* bmp = texture_pool_->FindTexture(key_default_64)) {
        return bmp;
    }
    if (ID2D1Bitmap1* bmp = texture_pool_->FindTexture(key_unscaled)) {
        return bmp;
    }

    shell_view::IconExtractionRequest fallback_req{};
    const bool has_fallback = (icon_pipeline_ != nullptr && !item.target.empty());
    if (has_fallback) {
        fallback_req.path_or_aumid = (item.type == "uwp_app" && !item.aumid.empty()) ? item.aumid : item.target;
        fallback_req.target_size_px = target_px;
        fallback_req.is_uwp_aumid = (item.type == "uwp_app");
        fallback_req.item_kind = (item.type == "folder")
                                     ? shell_view::ShellItemKind::Directory
                                     : shell_view::ShellItemKind::File;
        fallback_req.overlay_flags = shell_view::IconOverlayFlags::None; // Never draw shortcut arrow in Start Menu

        const uint64_t fallback_key = icon_pipeline_->ComputeRequestKey(fallback_req);
        if (ID2D1Bitmap1* fb_bmp = texture_pool_->FindTexture(fallback_key)) {
            return fb_bmp;
        }
    }

    // Deduplicate async icon requests per session/refresh so OnPaint performs zero disk syscalls
    if (!requested_icon_keys_.insert(key_with_size).second) {
        return nullptr;
    }

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    if (pinned_mgr_ != nullptr) {
        const std::filesystem::path cached_png = pinned_mgr_->ResolveCachedIconFullPath(item);
        if (!cached_png.empty()) {
            return texture_pool_->RequestFileTextureAsync(
                key_with_size,
                cached_png,
                target_px,
                target_px,
                core::TextureCacheTier::DynamicLru,
                [weak_self, has_fallback, fallback_req](uint64_t, ID2D1Bitmap1* loaded_bmp) {
                    auto locked = weak_self.lock();
                    if (!locked) {
                        return;
                    }
                    auto* self = static_cast<StartPinnedGridView*>(locked.get());
                    if (loaded_bmp != nullptr &&
                        self->texture_pool_ != nullptr &&
                        loaded_bmp != self->texture_pool_->GetPlaceholderBitmap()) {
                        if (!self->in_paint_pass_) {
                            self->Invalidate();
                        }
                        return;
                    }
                    // Pre-baked PNG not ready on disk yet -> asynchronously extract via IconExtractionPipeline
                    if (has_fallback && self->icon_pipeline_ != nullptr) {
                        ID2D1Bitmap1* fallback_bmp = self->icon_pipeline_->RequestIconAsync(
                            fallback_req,
                            core::TextureCacheTier::DynamicLru,
                            [weak_self](uint64_t, ID2D1Bitmap1*) {
                                if (auto inner = weak_self.lock()) {
                                    auto* s = static_cast<StartPinnedGridView*>(inner.get());
                                    if (!s->in_paint_pass_) {
                                        s->Invalidate();
                                    }
                                }
                            });
                        if (fallback_bmp != nullptr &&
                            (self->texture_pool_ == nullptr ||
                             fallback_bmp != self->texture_pool_->GetPlaceholderBitmap()) &&
                            !self->in_paint_pass_) {
                            self->Invalidate();
                        }
                    }
                });
        }
    }

    if (has_fallback) {
        return icon_pipeline_->RequestIconAsync(
            fallback_req,
            core::TextureCacheTier::DynamicLru,
            [weak_self](uint64_t, ID2D1Bitmap1*) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<StartPinnedGridView*>(locked.get());
                    if (!self->in_paint_pass_) {
                        self->Invalidate();
                    }
                }
            });
    }

    return nullptr;
}

void StartPinnedGridView::UpdateInlineEditBounds() {
    if (!renaming_index_.has_value() || *renaming_index_ >= items_.size() || inline_edit_ == nullptr) {
        return;
    }
    const RectF cell_rc = GetItemCellRectLocal(*renaming_index_);
    const CellContentLayout cell_layout = ComputeCellContentLayout(cell_rc);
    const float edit_h = (std::min)(24.0f, (std::max)(18.0f, cell_rc.Height() - kCellInsetVerticalDip * 2.0f));
    const float edit_top = (std::max)(
        cell_rc.top + kCellInsetVerticalDip,
        (std::min)(cell_layout.label_top, cell_rc.bottom - edit_h - kCellInsetVerticalDip));
    const RectF edit_rc{
        cell_rc.left + kCellInsetHorizontalDip,
        edit_top,
        cell_rc.right - kCellInsetHorizontalDip,
        edit_top + edit_h,
    };
    inline_edit_->Arrange(edit_rc);
}

void StartPinnedGridView::EvaluateCrossPageHoverZone(PointF local_pos_dip) {
    const RectF grid_vp = GetGridViewportRectLocal();
    const size_t page_count = GetPageCount();

    CrossPageHoverKind new_hover_kind = CrossPageHoverKind::None;
    size_t new_dot_target = 0;

    if (page_count > 1) {
        const auto dot_hit = HitTestPaginationDotAtLocalPoint(local_pos_dip);
        if (dot_hit.has_value() && *dot_hit != current_page_) {
            new_hover_kind = CrossPageHoverKind::SpecificDot;
            new_dot_target = *dot_hit;
        } else if (local_pos_dip.y < grid_vp.top + kEdgeFlipHotZoneDip && current_page_ > 0) {
            new_hover_kind = CrossPageHoverKind::PrevPageEdge;
        } else if (local_pos_dip.y > grid_vp.bottom - kEdgeFlipHotZoneDip &&
                   current_page_ + 1 < page_count) {
            new_hover_kind = CrossPageHoverKind::NextPageEdge;
        }
    }

    if (new_hover_kind != cross_page_hover_kind_ ||
        (new_hover_kind == CrossPageHoverKind::SpecificDot &&
         new_dot_target != cross_page_hover_dot_target_)) {
        cross_page_hover_kind_ = new_hover_kind;
        cross_page_hover_dot_target_ = new_dot_target;
        cross_page_hover_start_ms_ = ::GetTickCount64();

        if (on_arm_cross_page_timer_) {
            on_arm_cross_page_timer_(
                (cross_page_hover_kind_ != CrossPageHoverKind::None)
                    ? static_cast<uint32_t>(kCrossPageHoverDelayMs)
                    : 0u);
        }
    }
}

void StartPinnedGridView::ResetCrossPageHoverZone() noexcept {
    if (cross_page_hover_kind_ != CrossPageHoverKind::None) {
        cross_page_hover_kind_ = CrossPageHoverKind::None;
        cross_page_hover_dot_target_ = 0;
        cross_page_hover_start_ms_ = 0;
        if (on_arm_cross_page_timer_) {
            on_arm_cross_page_timer_(0u);
        }
    }
}

std::optional<size_t> StartPinnedGridView::ResolveDragTargetSlot(
    PointF local_pos_dip,
    bool use_dragged_card_center) const noexcept {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0 || items_.empty()) {
        return std::nullopt;
    }

    const float cell_w = grid_vp.Width() / static_cast<float>(columns_);
    const float cell_h = grid_vp.Height() / static_cast<float>(rows_);

    PointF probe_pt = local_pos_dip;
    if (use_dragged_card_center && is_dragging_item_) {
        probe_pt = PointF{
            local_pos_dip.x - drag_grab_offset_dip_.x + cell_w * 0.5f,
            local_pos_dip.y - drag_grab_offset_dip_.y + cell_h * 0.5f,
        };
    }

    // Clamp probe point strictly into the active grid viewport
    probe_pt.x = std::clamp(probe_pt.x, grid_vp.left, grid_vp.right - 0.01f);
    probe_pt.y = std::clamp(probe_pt.y, grid_vp.top, grid_vp.bottom - 0.01f);

    // Apply boundary hysteresis around the current target slot (when on the same page)
    // to eliminate border flicker and accidental sweeps during diagonal drags.
    const size_t per_page = GetItemsPerPage();
    if (drag_target_index_ < items_.size() && (drag_target_index_ / per_page) == current_page_) {
        const RectF cur_slot = GetSlotBaseRectLocal(drag_target_index_);
        const RectF sticky_rect = cur_slot.Inflate(
            cell_w * kDragSlotHysteresisFraction,
            cell_h * kDragSlotHysteresisFraction);
        if (sticky_rect.Contains(probe_pt)) {
            return drag_target_index_;
        }
    }

    return HitTestItemAtLocalPoint(probe_pt, true);
}

void StartPinnedGridView::UpdateDragReorderState(PointF local_pos_dip, bool use_dragged_card_center) {
    // 1. Evaluate 350ms cross-page hover hot zones (top/bottom edges or pagination dots)
    EvaluateCrossPageHoverZone(local_pos_dip);

    // 2. Compute new target slot index (with card-center & hysteresis) and update targets in-place
    const auto hit_slot = ResolveDragTargetSlot(local_pos_dip, use_dragged_card_center);
    if (hit_slot.has_value() && *hit_slot != drag_target_index_) {
        drag_target_index_ = *hit_slot;
        RecomputeDragTargetOffsets();
    }
}

void StartPinnedGridView::RecomputeDragTargetOffsets() {
    const RectF grid_vp = GetGridViewportRectLocal();
    if (grid_vp.IsEmpty() || columns_ <= 0 || rows_ <= 0 || items_.empty()) {
        return;
    }

    const size_t n = items_.size();
    if (slot_visual_offsets_dip_.size() != n) {
        slot_visual_offsets_dip_.assign(n, PointF{0.0f, 0.0f});
    }
    if (slot_target_offsets_dip_.size() != n) {
        slot_target_offsets_dip_.assign(n, PointF{0.0f, 0.0f});
    } else {
        std::fill(slot_target_offsets_dip_.begin(), slot_target_offsets_dip_.end(), PointF{0.0f, 0.0f});
    }

    if (is_dragging_item_ || is_ole_reorder_dragging_) {
        for (size_t i = 0; i < n; ++i) {
            if (i == drag_source_index_) {
                continue;
            }
            size_t displaced_slot = i;
            if (drag_source_index_ < drag_target_index_ &&
                i > drag_source_index_ && i <= drag_target_index_) {
                displaced_slot = i - 1;
            } else if (drag_source_index_ > drag_target_index_ &&
                       i >= drag_target_index_ && i < drag_source_index_) {
                displaced_slot = i + 1;
            }

            if (displaced_slot != i) {
                const PointF orig = ComputeSlotBasePosDip(i);
                const PointF dest = ComputeSlotBasePosDip(displaced_slot);
                slot_target_offsets_dip_[i] = PointF{dest.x - orig.x, dest.y - orig.y};
            }
        }
    }

    EnsureSlotOffsetDriverRunning();
}

bool StartPinnedGridView::HasPendingSlotOffsetMotion() const noexcept {
    const size_t n = (std::min)(slot_visual_offsets_dip_.size(), slot_target_offsets_dip_.size());
    for (size_t i = 0; i < n; ++i) {
        if ((is_dragging_item_ || is_ole_reorder_dragging_) && i == drag_source_index_) {
            continue;
        }
        if (std::abs(slot_target_offsets_dip_[i].x - slot_visual_offsets_dip_[i].x) > kSlotOffsetSnapEpsilonDip ||
            std::abs(slot_target_offsets_dip_[i].y - slot_visual_offsets_dip_[i].y) > kSlotOffsetSnapEpsilonDip) {
            return true;
        }
    }
    return false;
}

bool StartPinnedGridView::AdvanceSlotOffsetsToNow() {
    const size_t n = (std::min)(slot_visual_offsets_dip_.size(), slot_target_offsets_dip_.size());
    if (n == 0) {
        slot_anim_clock_valid_ = false;
        return false;
    }

    if (!ui::AnimationScheduler::AreUiAnimationsEnabled()) {
        for (size_t i = 0; i < n; ++i) {
            slot_visual_offsets_dip_[i] = slot_target_offsets_dip_[i];
        }
        slot_anim_clock_valid_ = false;
        return false;
    }

    const auto now = std::chrono::steady_clock::now();
    float dt_sec = 0.0f;
    if (slot_anim_clock_valid_) {
        const std::chrono::duration<float> elapsed = now - slot_anim_last_tick_;
        dt_sec = std::clamp(elapsed.count(), 0.0f, 0.05f);
    }
    slot_anim_last_tick_ = now;
    slot_anim_clock_valid_ = true;

    const float alpha = (dt_sec > 0.0f)
        ? (1.0f - std::exp(-kSlotSpringDecayRate * dt_sec))
        : 0.0f;

    bool still_moving = false;
    for (size_t i = 0; i < n; ++i) {
        if ((is_dragging_item_ || is_ole_reorder_dragging_) && i == drag_source_index_) {
            slot_visual_offsets_dip_[i] = PointF{0.0f, 0.0f};
            continue;
        }
        PointF& cur = slot_visual_offsets_dip_[i];
        const PointF& target = slot_target_offsets_dip_[i];
        const float dx = target.x - cur.x;
        const float dy = target.y - cur.y;
        if (std::abs(dx) <= kSlotOffsetSnapEpsilonDip &&
            std::abs(dy) <= kSlotOffsetSnapEpsilonDip) {
            cur = target;
            continue;
        }
        if (alpha > 0.0f) {
            cur.x += dx * alpha;
            cur.y += dy * alpha;
        }
        if (std::abs(target.x - cur.x) <= kSlotOffsetSnapEpsilonDip &&
            std::abs(target.y - cur.y) <= kSlotOffsetSnapEpsilonDip) {
            cur = target;
        } else {
            still_moving = true;
        }
    }

    if (!still_moving) {
        slot_anim_clock_valid_ = false;
    }
    return still_moving;
}

void StartPinnedGridView::EnsureSlotOffsetDriverRunning() {
    if (!HasPendingSlotOffsetMotion()) {
        // Snap any sub-epsilon residual directly to exact target and stop driver
        const size_t n = (std::min)(slot_visual_offsets_dip_.size(), slot_target_offsets_dip_.size());
        for (size_t i = 0; i < n; ++i) {
            slot_visual_offsets_dip_[i] = slot_target_offsets_dip_[i];
        }
        StopSlotOffsetDriver();
        return;
    }

    if (GetHost() == nullptr || !IsEffectivelyVisible() ||
        !ui::AnimationScheduler::AreUiAnimationsEnabled()) {
        slot_visual_offsets_dip_ = slot_target_offsets_dip_;
        StopSlotOffsetDriver();
        Invalidate();
        return;
    }

    if (!slot_anim_clock_valid_) {
        slot_anim_last_tick_ = std::chrono::steady_clock::now();
        slot_anim_clock_valid_ = true;
    }

    // Keep a SINGLE persistent tick driver alive without artificial timeout or recursive restart
    if (slot_shift_anim_handle_ != ui::kInvalidAnimationHandle) {
        return;
    }

    slot_last_painted_px_.clear();
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    slot_shift_anim_handle_ = GetHost()->GetAnimations().StartPacedTick(
        [weak_self](float) -> ui::AnimationScheduler::TickResult {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<StartPinnedGridView*>(locked.get());
                const bool still_moving = self->AdvanceSlotOffsetsToNow();
                const float scale = (self->GetHost() != nullptr)
                    ? (std::max)(1.0f, self->GetHost()->GetScaleFactor())
                    : 1.0f;
                const size_t n = self->slot_visual_offsets_dip_.size();
                bool pixels_changed = (self->slot_last_painted_px_.size() != n);
                if (pixels_changed) {
                    self->slot_last_painted_px_.resize(n);
                }
                for (size_t i = 0; i < n; ++i) {
                    const PointI px{
                        static_cast<int32_t>(std::lround(self->slot_visual_offsets_dip_[i].x * scale)),
                        static_cast<int32_t>(std::lround(self->slot_visual_offsets_dip_[i].y * scale)),
                    };
                    if (pixels_changed ||
                        self->slot_last_painted_px_[i].x != px.x ||
                        self->slot_last_painted_px_[i].y != px.y) {
                        self->slot_last_painted_px_[i] = px;
                        pixels_changed = true;
                    }
                }
                if (pixels_changed) {
                    self->Invalidate();
                }
                if (still_moving) {
                    return pixels_changed
                               ? ui::AnimationScheduler::TickResult::ContinueAndRender
                               : ui::AnimationScheduler::TickResult::ContinueSkipRender;
                }
                return pixels_changed
                           ? ui::AnimationScheduler::TickResult::StopAndRender
                           : ui::AnimationScheduler::TickResult::StopNoRender;
            }
            return ui::AnimationScheduler::TickResult::StopNoRender;
        },
        [weak_self](bool) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<StartPinnedGridView*>(locked.get());
                self->slot_shift_anim_handle_ = ui::kInvalidAnimationHandle;
                self->slot_anim_clock_valid_ = false;
                self->slot_last_painted_px_.clear();
            }
        });
}

void StartPinnedGridView::StopSlotOffsetDriver() noexcept {
    if (GetHost() != nullptr && slot_shift_anim_handle_ != ui::kInvalidAnimationHandle) {
        GetHost()->GetAnimations().Cancel(slot_shift_anim_handle_, false);
    }
    slot_shift_anim_handle_ = ui::kInvalidAnimationHandle;
    slot_last_painted_px_.clear();
    slot_anim_clock_valid_ = false;
}

void StartPinnedGridView::ResetSlotOffsets(bool animate) {
    if (!animate || GetHost() == nullptr || !IsEffectivelyVisible() ||
        !ui::AnimationScheduler::AreUiAnimationsEnabled()) {
        StopSlotOffsetDriver();
        slot_visual_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
        slot_target_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
        return;
    }

    if (slot_visual_offsets_dip_.size() != items_.size()) {
        slot_visual_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
    }
    slot_target_offsets_dip_.assign(items_.size(), PointF{0.0f, 0.0f});
    EnsureSlotOffsetDriverRunning();
}

void StartPinnedGridView::PaintHeader(const PaintContext& ctx) {
    (void)ctx;
    return;
}

void StartPinnedGridView::PaintEmptyState(const PaintContext& ctx, const RectF& grid_rect) {
    if (ctx.dc == nullptr || ctx.brushes == nullptr || grid_rect.IsEmpty()) {
        return;
    }

    auto* text_brush = ctx.brushes->GetBrush(ThemeBrushRole::TextSecondary);
    if (text_brush == nullptr) {
        return;
    }

    // Initial zero preset -> render lightweight guide hint when grid is empty
    const PointF center = grid_rect.Center();
    const RectF icon_rc{
        center.x - 24.0f,
        center.y - 36.0f,
        center.x + 24.0f,
        center.y + 4.0f,
    };
    ctx.brushes->DrawIconGlyph(
        ctx.dc,
        FluentIconGlyph::Pin,
        icon_rc,
        text_brush,
        28.0f);

    const std::wstring_view empty_hint = TrZhEn(L"暂无固定应用", L"No pinned apps");

    const float max_w = (std::max)(120.0f, grid_rect.Width() - 64.0f);
    if (auto format = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            13.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_WRAP)) {
        if (auto layout = ctx.brushes->GetOrCreateTextLayout(empty_hint, format, max_w, 32.0f, false)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(center.x - max_w * 0.5f, center.y + 10.0f),
                layout.Get(),
                text_brush,
                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }
}

void StartPinnedGridView::PaintGridCell(
    const PaintContext& ctx,
    size_t item_index,
    const RectF& cell_rect_dip,
    bool is_dragged_ghost) {
    if (item_index >= items_.size() || cell_rect_dip.IsEmpty()) {
        return;
    }

    const core::PinnedAppItem& item = items_[item_index];
    const RectF visual_rc = cell_rect_dip.Inflate(-kCellInsetHorizontalDip, -kCellInsetVerticalDip);
    const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
        D2D1::RectF(visual_rc.left, visual_rc.top, visual_rc.right, visual_rc.bottom),
        6.0f,
        6.0f);

    const bool is_any_drag = is_dragging_item_ || is_external_dragging_ || is_ole_reorder_dragging_;
    const bool is_hovered = !is_any_drag && (hovered_index_ == item_index);
    const bool is_pressed = !is_any_drag &&
                            (pressed_index_ == item_index || right_pressed_index_ == item_index);
    const bool is_focused = show_keyboard_focus_ring_ && IsFocused() &&
                            !is_any_drag &&
                            (focused_index_ == item_index);

    if (is_dragged_ghost) {
        ColorRgba bg = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        bg.a *= ctx.accumulated_opacity;
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(bg)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
        ColorRgba bd = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        bd.a *= ctx.accumulated_opacity;
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(bd)) {
            ctx.dc->DrawRoundedRectangle(rrect, br, 1.0f);
        }
    } else if (is_pressed) {
        ColorRgba pr = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
        pr.a *= ctx.accumulated_opacity;
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(pr)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    } else if (is_hovered) {
        ColorRgba hv = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
        hv.a *= ctx.accumulated_opacity;
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hv)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    }

    if (is_focused) {
        ColorRgba fc = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
        fc.a *= ctx.accumulated_opacity;
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fc)) {
            ctx.dc->DrawRoundedRectangle(rrect, br, 1.5f);
        }
    }

    // 1. Render 36 DIP Crisp Icon (balanced for 6x6 Start Menu grid, strictly without shortcut arrow)
    const CellContentLayout cell_layout = ComputeCellContentLayout(cell_rect_dip);
    const float base_icon_size = cell_layout.base_icon_size;
    const float icon_scale = is_pressed ? 0.92f : 1.0f;
    const float draw_icon_size = base_icon_size * icon_scale;
    const float icon_cx = cell_rect_dip.Center().x;
    const float icon_cy = cell_rect_dip.top + cell_layout.icon_top_offset + base_icon_size * 0.5f;
    const RectF icon_rc{
        icon_cx - draw_icon_size * 0.5f,
        icon_cy - draw_icon_size * 0.5f,
        icon_cx + draw_icon_size * 0.5f,
        icon_cy + draw_icon_size * 0.5f,
    };

    ID2D1Bitmap1* icon_bmp = ResolveOrRequestItemIcon(ctx, item);
    RectF badge_anchor_rc = icon_rc;
    if (icon_bmp != nullptr && (texture_pool_ == nullptr || icon_bmp != texture_pool_->GetPlaceholderBitmap())) {
        const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
        const D2D1_SIZE_F bmp_sz = icon_bmp->GetSize();
        const bool is_square_bmp = (bmp_px.width == bmp_px.height);
        const RectF draw_rc = (!is_pressed && is_square_bmp)
                                  ? ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi)
                                  : ui::LayoutEngine::FitBitmapRectInSlot(
                                        icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Center, ctx.dpi);
        const uint32_t dest_w_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
        const uint32_t dest_h_px =
            static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
        const bool exact_1to1 = !is_pressed && (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
        badge_anchor_rc = draw_rc;
        ctx.dc->DrawBitmap(
            icon_bmp,
            D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom),
            (is_dragged_ghost ? 0.88f : 1.0f) * ctx.accumulated_opacity,
            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else {
        ColorRgba ic = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
        ic.a *= ctx.accumulated_opacity;
        if (auto* ic_br = ctx.brushes->GetOrCreateSolidBrush(ic)) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                ResolveFallbackGlyphForItem(item),
                icon_rc,
                ic_br,
                draw_icon_size * 0.72f);
        }
    }

    // Render mini UAC shield badge at bottom-right ONLY when run_as_admin == true
    if (item.run_as_admin) {
        constexpr float kBadgeSizeDip = 13.0f;
        const RectF badge_rc{
            badge_anchor_rc.right - kBadgeSizeDip + 2.0f,
            badge_anchor_rc.bottom - kBadgeSizeDip + 2.0f,
            badge_anchor_rc.right + 2.0f,
            badge_anchor_rc.bottom + 2.0f,
        };
        const D2D1_ELLIPSE badge_bg = D2D1::Ellipse(
            D2D1::Point2F(badge_rc.Center().x, badge_rc.Center().y),
            kBadgeSizeDip * 0.52f,
            kBadgeSizeDip * 0.52f);
        ctx.dc->FillEllipse(badge_bg, ctx.brushes->GetBrush(ThemeBrushRole::BgElevated));
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            FluentIconGlyph::ShieldAdmin,
            badge_rc,
            ThemeBrushRole::Warning,
            10.0f);
    }

    // 2. Render centered 1-2 line display name with '...' ellipsis truncation
    if (renaming_index_ == item_index && !is_dragged_ghost) {
        return; // InlineEditBox renders the editable label
    }

    const float label_max_w = (std::max)(24.0f, cell_rect_dip.Width() - 12.0f);
    const float label_top = cell_layout.label_top;
    const float label_h = cell_layout.label_h;
    if (label_h < 10.0f) {
        return;
    }

    const uint32_t max_lines = (label_h >= 28.0f) ? 2u : 1u;
    const DWRITE_WORD_WRAPPING wrapping = (max_lines == 1u)
        ? DWRITE_WORD_WRAPPING_NO_WRAP
        : DWRITE_WORD_WRAPPING_EMERGENCY_BREAK;

    if (auto* wrap_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            12.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            wrapping)) {
        auto layout = ctx.brushes->GetOrCreateTextLayout(
            item.name,
            wrap_fmt,
            label_max_w,
            label_h,
            true);
        if (layout && max_lines == 2u) {
            DWRITE_LINE_METRICS line_metrics[4]{};
            UINT32 line_count = 0;
            const HRESULT lm_hr = layout->GetLineMetrics(line_metrics, 4, &line_count);
            if ((SUCCEEDED(lm_hr) || lm_hr == E_NOT_SUFFICIENT_BUFFER) && line_count > 2u) {
                size_t keep = static_cast<size_t>(line_metrics[0].length) +
                              static_cast<size_t>(line_metrics[1].length);
                keep = (std::min)(keep, item.name.size());
                while (keep > 0 && std::iswspace(item.name[keep - 1]) != 0) {
                    --keep;
                }
                while (keep > 0) {
                    // Avoid splitting a UTF-16 surrogate pair
                    if (keep < item.name.size() &&
                        item.name[keep - 1] >= 0xD800 && item.name[keep - 1] <= 0xDBFF) {
                        --keep;
                    }
                    std::wstring truncated;
                    truncated.reserve(keep + 1);
                    truncated.append(item.name.data(), keep);
                    truncated.push_back(L'\x2026');
                    auto candidate = ctx.brushes->GetOrCreateTextLayout(
                        truncated,
                        wrap_fmt,
                        label_max_w,
                        label_h,
                        true);
                    if (!candidate) {
                        break;
                    }
                    DWRITE_LINE_METRICS cand_metrics[4]{};
                    UINT32 cand_lines = 0;
                    const HRESULT cand_hr = candidate->GetLineMetrics(cand_metrics, 4, &cand_lines);
                    if (SUCCEEDED(cand_hr) && cand_lines <= 2u) {
                        layout = std::move(candidate);
                        break;
                    }
                    --keep;
                    while (keep > 0 && std::iswspace(item.name[keep - 1]) != 0) {
                        --keep;
                    }
                }
            }
        }
        if (layout) {
            ColorRgba txt_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
            txt_col.a *= ctx.accumulated_opacity;
            if (auto* txt_br = ctx.brushes->GetOrCreateSolidBrush(txt_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(cell_rect_dip.left + 6.0f, label_top),
                    layout.Get(),
                    txt_br,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
    }
}

void StartPinnedGridView::PaintPaginationDots(const PaintContext& ctx) {
    const size_t page_count = GetPageCount();
    if (page_count <= 1) {
        return;
    }

    const RectF strip = GetPaginationStripRectLocal();
    if (strip.IsEmpty()) {
        return;
    }

    const PaginationDotWindow win = ComputePaginationDotWindow(strip, page_count, current_page_);
    const float cx = strip.Center().x;

    core::PushPixelSnappedClip(ctx.dc, strip, ctx.scale_factor);
    for (size_t k = 0; k < win.visible_count; ++k) {
        const size_t i = win.start_page + k;
        const float cy = win.start_y + (static_cast<float>(k) + 0.5f) * win.spacing;
        const bool is_active = (i == current_page_);
        const bool is_hovered = (hovered_dot_page_ == i) ||
                                ((is_dragging_item_ || is_external_dragging_ || is_ole_reorder_dragging_) &&
                                 cross_page_hover_kind_ == CrossPageHoverKind::SpecificDot &&
                                 cross_page_hover_dot_target_ == i);
        const bool is_overflow_edge =
            !is_active && !is_hovered &&
            ((k == 0 && win.has_more_before) || (k + 1 == win.visible_count && win.has_more_after));

        const float half_w = is_active ? 3.0f : (is_hovered ? 3.0f : (is_overflow_edge ? 1.5f : 2.2f));
        const float half_h = is_active ? 6.0f : (is_hovered ? 3.5f : (is_overflow_edge ? 1.5f : 2.2f));
        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
            D2D1::RectF(cx - half_w, cy - half_h, cx + half_w, cy + half_h),
            half_w,
            half_w);

        ID2D1Brush* brush = is_active
                                ? ctx.brushes->GetBrush(ThemeBrushRole::Accent)
                                : ctx.brushes->GetBrush(
                                      is_hovered ? ThemeBrushRole::TextPrimary
                                                 : ThemeBrushRole::TextSecondary);
        ctx.dc->FillRoundedRectangle(pill, brush);
    }
    ctx.dc->PopAxisAlignedClip();
}

} // namespace liteshell::modules
