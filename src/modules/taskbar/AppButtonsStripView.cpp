#include "AppButtonsStripView.h"

#include "common/Constants.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/ProcessLauncher.h"
#include "os/system/UiAccessClient.h"
#include "os/window/Win32Window.h"

namespace liteshell::modules::taskbar {

namespace {

[[nodiscard]] bool EndsWithCaseInsensitive(
    std::wstring_view str,
    std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(str.substr(str.size() - suffix.size()), suffix);
}

[[nodiscard]] bool IsExplorerBinaryTarget(std::wstring_view target) noexcept {
    return EndsWithCaseInsensitive(target, L"\\explorer.exe") ||
           EndsWithCaseInsensitive(target, L"/explorer.exe") ||
           EqualsCaseInsensitiveAsciiW(target, L"explorer.exe");
}

[[nodiscard]] bool IsHostBinaryTarget(std::wstring_view target) noexcept {
    if (EqualsCaseInsensitiveAsciiW(target, kHostExecutableName)) {
        return true;
    }
    const size_t suffix_len = std::wstring_view(kHostExecutableName).size();
    return target.size() > suffix_len &&
           (target[target.size() - suffix_len - 1] == L'\\' ||
            target[target.size() - suffix_len - 1] == L'/') &&
           EndsWithCaseInsensitive(target, kHostExecutableName);
}

[[nodiscard]] bool IsControlPanelGroup(const TaskbarAppGroup& group) noexcept {
    return IsControlPanelAumid(group.aumid) ||
           IsControlPanelAumid(group.pinned_item.aumid) ||
           shell_view::IsControlPanelVirtualPath(group.pinned_item.target) ||
           shell_view::IsControlPanelVirtualPath(group.exe_or_target_path) ||
           (shell_view::IsControlPanelExecutablePath(group.pinned_item.target) &&
            group.pinned_item.args.empty()) ||
           (shell_view::IsControlPanelExecutablePath(group.exe_or_target_path) &&
            group.pinned_item.args.empty());
}

[[nodiscard]] bool IsSettingsGroup(const TaskbarAppGroup& group) noexcept {
    return EqualsCaseInsensitiveAsciiW(group.aumid, kSettingsAumid) ||
           EqualsCaseInsensitiveAsciiW(group.pinned_item.aumid, kSettingsAumid) ||
           EqualsCaseInsensitiveAsciiW(group.pinned_item.target, kSettingsTargetUri) ||
           EqualsCaseInsensitiveAsciiW(group.exe_or_target_path, kSettingsTargetUri);
}

} // namespace

AppButtonsStripView::AppButtonsStripView() {
    SetId("taskbar.app_buttons_strip");
    SetClipToBounds(true);
}

void AppButtonsStripView::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker,
    HMONITOR monitor,
    bool is_primary_monitor) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    monitor_ = monitor;
    is_primary_monitor_ = is_primary_monitor;

    UINT sys_hover_ms = 0;
    if (::SystemParametersInfoW(SPI_GETMOUSEHOVERTIME, 0, &sys_hover_ms, 0) != FALSE &&
        sys_hover_ms > 0) {
        thumbnail_hover_delay_ms_ = static_cast<float>(
            std::clamp<UINT>(sys_hover_ms, 250u, 800u));
    } else {
        thumbnail_hover_delay_ms_ = kThumbnailHoverDelayMs;
    }
}

void AppButtonsStripView::SetCenterAligned(bool center_aligned) {
    if (center_aligned_ != center_aligned) {
        center_aligned_ = center_aligned;
        RecalculateButtonLayout();
        Invalidate();
    }
}

void AppButtonsStripView::SetShowTaskViewButton(bool show_task_view_button) {
    if (show_task_view_button_ != show_task_view_button) {
        show_task_view_button_ = show_task_view_button;
        if (!show_task_view_button_) {
            task_view_hovered_ = false;
            task_view_pressed_ = false;
        }
        RecalculateButtonLayout();
        Invalidate();
    }
}

void AppButtonsStripView::UpdateWindowTitleInPlace(
    HWND hwnd,
    std::wstring_view new_title) noexcept {
    if (hwnd == nullptr || new_title.empty()) {
        return;
    }
    // Taskbar buttons are icon-only; update cached metadata in-place with zero D2D repaints!
    for (auto& group : groups_) {
        for (auto& inst : group.instances) {
            if (inst.hwnd == hwnd) {
                inst.title.assign(new_title);
                if (!group.is_pinned && inst.is_active) {
                    group.display_name.assign(new_title);
                }
            }
        }
    }
}

void AppButtonsStripView::SetTaskbarLayoutMetrics(
    float total_taskbar_width_dip,
    float right_status_reserved_width_dip) {
    total_taskbar_width_dip_ = total_taskbar_width_dip;
    right_status_reserved_width_dip_ = right_status_reserved_width_dip;
    RecalculateButtonLayout();
    Invalidate();
}

void AppButtonsStripView::InvalidateSlotByIndex(size_t index) noexcept {
    if (index >= groups_.size()) {
        return;
    }
    const RectF btn_rc = GetSlotViewportLocalRect(index);
    if (btn_rc.IsEmpty()) {
        return;
    }
    if (!app_strip_clip_rect_dip_.IsEmpty()) {
        const RectF visible_rc = btn_rc.Intersect(app_strip_clip_rect_dip_);
        if (!visible_rc.IsEmpty()) {
            InvalidateLocalRect(visible_rc);
        }
        return;
    }
    InvalidateLocalRect(btn_rc);
}

void AppButtonsStripView::InvalidateSlotByKey(const std::string& group_key) noexcept {
    for (size_t i = 0; i < groups_.size(); ++i) {
        if (groups_[i].group_key == group_key) {
            InvalidateSlotByIndex(i);
            return;
        }
    }
}

void AppButtonsStripView::UpdateGroups(std::vector<TaskbarAppGroup> groups) {
    std::string prev_hovered_group_key;
    if (hovered_slot_index_.has_value() && *hovered_slot_index_ < groups_.size()) {
        prev_hovered_group_key = groups_[*hovered_slot_index_].group_key;
    }

    const std::vector<TaskbarAppGroup> prev_groups = std::move(groups_);
    const RectF prev_start_rect = start_button_rect_dip_;
    const RectF prev_tv_rect = task_view_button_rect_dip_;
    const RectF prev_clip_rect = app_strip_clip_rect_dip_;
    const float prev_slot_w = slot_width_dip_;
    const float prev_slot_gap = slot_gap_dip_;
    const float prev_scroll_x = scroll_offset_x_dip_;

    groups_ = std::move(groups);

    std::unordered_set<std::string> active_group_keys;
    active_group_keys.reserve(groups_.size());
    for (const auto& group : groups_) {
        active_group_keys.insert(group.group_key);
    }

    std::vector<SlotVisualState> retired_states;
    ui::WidgetHost* host_for_retire = GetHost();
    for (auto it = visual_states_.begin(); it != visual_states_.end();) {
        if (!active_group_keys.contains(it->first)) {
            if (host_for_retire != nullptr &&
                it->second.pill_anim_handle != ui::kInvalidAnimationHandle) {
                host_for_retire->GetAnimations().Cancel(it->second.pill_anim_handle, false);
                it->second.pill_anim_handle = ui::kInvalidAnimationHandle;
            }
            retired_states.push_back(it->second);
            it = visual_states_.erase(it);
        } else {
            ++it;
        }
    }

    if (!retired_states.empty() && ctx_.texturePool != nullptr) {
        for (const auto& retired : retired_states) {
            if (retired.cached_overlay_key != 0) {
                bool overlay_in_use = false;
                for (const auto& [k, st] : visual_states_) {
                    (void)k;
                    if (st.cached_overlay_key == retired.cached_overlay_key) {
                        overlay_in_use = true;
                        break;
                    }
                }
                if (!overlay_in_use) {
                    (void)ctx_.texturePool->EvictDynamic(retired.cached_overlay_key);
                }
            }
            if (retired.cached_icon_is_unpinned_app && retired.cached_icon_key != 0) {
                bool icon_in_use = false;
                for (const auto& [k, st] : visual_states_) {
                    (void)k;
                    if (st.cached_icon_key == retired.cached_icon_key) {
                        icon_in_use = true;
                        break;
                    }
                }
                if (!icon_in_use) {
                    (void)ctx_.texturePool->UnpinTexture(retired.cached_icon_key, false);
                }
            }
        }
    }

    // Synchronize pill indicator target widths (at most one active animation per slot so
    // rapid 6->16->0 transitions can never let an older track overwrite the converged target).
    for (const auto& group : groups_) {
        auto& vis = visual_states_[group.group_key];
        const float target_pill = group.has_active_window
                                      ? kPillActiveWidthDip
                                      : (group.IsRunning() ? kPillIdleWidthDip : 0.0f);
        const bool target_changed = (std::abs(vis.pill_target_dip - target_pill) > 0.1f);
        const bool needs_sync =
            target_changed ||
            (vis.pill_anim_handle == ui::kInvalidAnimationHandle &&
             std::abs(vis.pill_width_dip - target_pill) > 0.1f);
        if (needs_sync) {
            vis.pill_target_dip = target_pill;
            if (auto* host = GetHost()) {
                if (vis.pill_anim_handle != ui::kInvalidAnimationHandle) {
                    host->GetAnimations().Cancel(vis.pill_anim_handle, false);
                    vis.pill_anim_handle = ui::kInvalidAnimationHandle;
                }
                if (std::abs(vis.pill_width_dip - target_pill) <= 0.1f) {
                    vis.pill_width_dip = target_pill;
                } else {
                    const float from_val = vis.pill_width_dip;
                    const std::string key = group.group_key;
                    const float pill_step_dip = 1.0f / (std::max)(1.0f, host->GetScaleFactor());
                    vis.pill_anim_handle = host->GetAnimations().StartPacedFloat(
                        from_val,
                        target_pill,
                        160.0f,
                        ui::EasingType::EaseOutCubic,
                        pill_step_dip,
                        [this, key](float v) {
                            auto it = visual_states_.find(key);
                            if (it != visual_states_.end()) {
                                it->second.pill_width_dip = v;
                                InvalidateSlotByKey(key);
                            }
                        },
                        [this, key](bool completed_naturally) {
                            auto it = visual_states_.find(key);
                            if (it != visual_states_.end()) {
                                it->second.pill_anim_handle = ui::kInvalidAnimationHandle;
                                if (completed_naturally) {
                                    it->second.pill_width_dip = it->second.pill_target_dip;
                                    InvalidateSlotByKey(key);
                                }
                            }
                        },
                        0.0f,
                        reinterpret_cast<uint64_t>(this));
                }
            } else {
                vis.pill_width_dip = target_pill;
            }
        }
    }

    if (hovered_slot_index_.has_value()) {
        if (*hovered_slot_index_ >= groups_.size()) {
            hovered_slot_index_.reset();
            slot_hover_elapsed_ms_ = 0.0f;
            hover_preview_latched_for_slot_ = false;
        } else if (groups_[*hovered_slot_index_].group_key != prev_hovered_group_key) {
            slot_hover_elapsed_ms_ = 0.0f;
            hover_preview_latched_for_slot_ = true;
        }
    }
    bool cleared_press = false;
    if (pressed_slot_index_.has_value() && *pressed_slot_index_ >= groups_.size()) {
        pressed_slot_index_.reset();
        peek_was_open_for_pressed_slot_ = false;
        is_reordering_ = false;
        reorder_drag_offset_x_dip_ = 0.0f;
        cleared_press = true;
    }
    if (right_pressed_slot_index_.has_value() && *right_pressed_slot_index_ >= groups_.size()) {
        right_pressed_slot_index_.reset();
        cleared_press = true;
    }
    if (cleared_press && !start_pressed_ && !right_pressed_start_ && !task_view_pressed_ &&
        !pressed_slot_index_.has_value() && !right_pressed_slot_index_.has_value() && !is_reordering_) {
        ReleaseMouseCapture();
    }

    RecalculateButtonLayout();

    auto rect_nearly_eq = [](const RectF& a, const RectF& b) noexcept {
        return std::abs(a.left - b.left) < 0.05f &&
               std::abs(a.top - b.top) < 0.05f &&
               std::abs(a.right - b.right) < 0.05f &&
               std::abs(a.bottom - b.bottom) < 0.05f;
    };

    bool same_order_and_layout =
        !is_reordering_ &&
        prev_groups.size() == groups_.size() &&
        rect_nearly_eq(prev_start_rect, start_button_rect_dip_) &&
        rect_nearly_eq(prev_tv_rect, task_view_button_rect_dip_) &&
        rect_nearly_eq(prev_clip_rect, app_strip_clip_rect_dip_) &&
        std::abs(prev_slot_w - slot_width_dip_) < 0.05f &&
        std::abs(prev_slot_gap - slot_gap_dip_) < 0.05f &&
        std::abs(prev_scroll_x - scroll_offset_x_dip_) < 0.05f;

    if (same_order_and_layout) {
        for (size_t i = 0; i < groups_.size(); ++i) {
            if (prev_groups[i].group_key != groups_[i].group_key) {
                same_order_and_layout = false;
                break;
            }
        }
    }

    if (!same_order_and_layout) {
        Invalidate();
        return;
    }

    auto primary_icon_hash = [](const TaskbarAppGroup& g) noexcept -> uint64_t {
        if (const auto* p = g.GetPrimaryInstance()) {
            return p->runtime_icon_bitmap.IsValid() ? p->runtime_icon_bitmap.pixel_hash : 0u;
        }
        return 0u;
    };
    auto quantize_progress = [](float ratio) noexcept -> int32_t {
        return static_cast<int32_t>(std::lround(std::clamp(ratio, 0.0f, 1.0f) * 256.0f));
    };

    for (size_t i = 0; i < groups_.size(); ++i) {
        const auto& a = prev_groups[i];
        const auto& b = groups_[i];
        const bool slot_visual_changed =
            (a.is_pinned != b.is_pinned) ||
            (a.pinned_item.icon_cache != b.pinned_item.icon_cache) ||
            (a.pinned_item.type != b.pinned_item.type) ||
            (a.exe_or_target_path != b.exe_or_target_path) ||
            (a.aumid != b.aumid) ||
            (a.is_uwp != b.is_uwp) ||
            (a.IsRunning() != b.IsRunning()) ||
            ((a.GetInstanceCount() >= 2) != (b.GetInstanceCount() >= 2)) ||
            (a.has_active_window != b.has_active_window) ||
            (a.has_flashing_window != b.has_flashing_window) ||
            (a.has_dynamic_runtime_icon != b.has_dynamic_runtime_icon) ||
            (a.aggregate_progress_state != b.aggregate_progress_state) ||
            (quantize_progress(a.aggregate_progress_ratio) !=
             quantize_progress(b.aggregate_progress_ratio)) ||
            (a.active_overlay_bitmap.IsValid() != b.active_overlay_bitmap.IsValid()) ||
            (a.active_overlay_bitmap.pixel_hash != b.active_overlay_bitmap.pixel_hash) ||
            (primary_icon_hash(a) != primary_icon_hash(b));
        if (slot_visual_changed) {
            InvalidateSlotByIndex(i);
        }
    }
}

void AppButtonsStripView::NotifyFlyoutVisibilityChanged(
    events::FlyoutKind kind,
    bool is_visible,
    uint64_t timestamp_ms) noexcept {
    if (kind == events::FlyoutKind::StartMenu) {
        if (start_menu_visible_ && !is_visible) {
            last_start_menu_dismiss_tick_ms_ =
                (timestamp_ms != 0) ? timestamp_ms : ::GetTickCount64();
        }
        if (start_menu_visible_ != is_visible) {
            start_menu_visible_ = is_visible;
            if (!start_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(start_button_rect_dip_);
            } else {
                Invalidate();
            }
        }
    } else if (kind == events::FlyoutKind::TaskView) {
        if (task_view_visible_ != is_visible) {
            task_view_visible_ = is_visible;
            if (!task_view_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(task_view_button_rect_dip_);
            } else {
                Invalidate();
            }
        }
    } else if (kind == events::FlyoutKind::WinXMenu) {
        SetContextMenuOpenState(is_visible);
    }
}

bool AppButtonsStripView::IsHoverSuppressedByContextMenu() const noexcept {
    if (context_menu_open_) {
        return true;
    }
    if (os::uiaccess::IsAsyncKeyDownWithFallback(VK_RBUTTON)) {
        return true;
    }
    const uint64_t now_ms = ::GetTickCount64();
    if (last_context_menu_dismiss_tick_ms_ != 0 &&
        (now_ms - last_context_menu_dismiss_tick_ms_) < 300) {
        return true;
    }
    if (last_right_click_tick_ms_ != 0 &&
        (now_ms - last_right_click_tick_ms_) < 300) {
        return true;
    }
    return false;
}

void AppButtonsStripView::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);
    RecalculateButtonLayout();
}

float AppButtonsStripView::GetDesiredStandardWidthDip() const noexcept {
    const size_t n = groups_.size();
    const float system_buttons_w_dip = show_task_view_button_
        ? (kStandardButtonWidthDip * 2.0f + kStandardButtonGapDip)
        : kStandardButtonWidthDip;
    const float app_width_dip = (n > 0)
        ? (static_cast<float>(n) * kStandardButtonWidthDip +
           static_cast<float>(n - 1) * kStandardButtonGapDip)
        : 0.0f;
    const float cluster_w_dip =
        system_buttons_w_dip + ((n > 0) ? (kStandardButtonGapDip + app_width_dip) : 0.0f);
    return cluster_w_dip + kHorizontalMarginDip * 2.0f;
}

void AppButtonsStripView::RecalculateButtonLayout() {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }

    const float button_top_dip = (local.Height() - kButtonHeightDip) * 0.5f;
    const float available_width_dip = (std::max)(0.0f, local.Width() - kHorizontalMarginDip * 2.0f);

    const size_t n = groups_.size();

    // First try standard button width (40 DIP)
    slot_width_dip_ = kStandardButtonWidthDip;
    slot_gap_dip_ = kStandardButtonGapDip;

    auto compute_total_app_width = [&](float w, float gap) -> float {
        if (n == 0) {
            return 0.0f;
        }
        return static_cast<float>(n) * w + static_cast<float>(n - 1) * gap;
    };

    const float system_buttons_w_dip = show_task_view_button_
        ? (kStandardButtonWidthDip * 2.0f + kStandardButtonGapDip)
        : kStandardButtonWidthDip;
    const float system_prefix_dip =
        system_buttons_w_dip + ((n > 0) ? kStandardButtonGapDip : 0.0f);
    float app_width_dip = compute_total_app_width(slot_width_dip_, slot_gap_dip_);

    // When too many windows are open or on narrow portrait display,
    // first compact button spacing/width before activating horizontal wheel overflow paging.
    if (system_prefix_dip + app_width_dip > available_width_dip && n > 0) {
        slot_width_dip_ = kCompactButtonWidthDip;
        slot_gap_dip_ = kCompactButtonGapDip;
        app_width_dip = compute_total_app_width(slot_width_dip_, slot_gap_dip_);
    }

    total_slots_content_width_dip_ = app_width_dip;
    const float total_cluster_width_dip =
        system_buttons_w_dip + ((n > 0) ? (slot_gap_dip_ + app_width_dip) : 0.0f);

    float cluster_start_x_dip = kHorizontalMarginDip;
    if (center_aligned_) {
        const float reference_width =
            (total_taskbar_width_dip_ > 0.0f) ? total_taskbar_width_dip_ : local.Width();
        const float ideal_center_x = (reference_width - total_cluster_width_dip) * 0.5f;
        // Clamp so cluster never overlaps left margin or right status safety boundary
        const float max_cluster_right = local.Width() - kHorizontalMarginDip;
        cluster_start_x_dip = std::clamp(
            ideal_center_x,
            kHorizontalMarginDip,
            (std::max)(kHorizontalMarginDip, max_cluster_right - total_cluster_width_dip));
    }

    start_button_rect_dip_ = RectF::FromXYWH(
        cluster_start_x_dip,
        button_top_dip,
        kStandardButtonWidthDip,
        kButtonHeightDip);

    float last_system_btn_right = start_button_rect_dip_.right;
    if (show_task_view_button_) {
        task_view_button_rect_dip_ = RectF::FromXYWH(
            start_button_rect_dip_.right + kStandardButtonGapDip,
            button_top_dip,
            kStandardButtonWidthDip,
            kButtonHeightDip);
        last_system_btn_right = task_view_button_rect_dip_.right;
    } else {
        task_view_button_rect_dip_ = {};
    }

    const float app_strip_left = last_system_btn_right + slot_gap_dip_;
    const float app_strip_right = (std::max)(app_strip_left, local.Width() - kHorizontalMarginDip);
    app_strip_clip_rect_dip_ = RectF{
        app_strip_left,
        0.0f,
        app_strip_right,
        local.Height(),
    };

    const float visible_app_strip_width = app_strip_clip_rect_dip_.Width();
    max_scroll_offset_x_dip_ =
        (std::max)(0.0f, total_slots_content_width_dip_ - visible_app_strip_width);
    scroll_offset_x_dip_ = std::clamp(scroll_offset_x_dip_, 0.0f, max_scroll_offset_x_dip_);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_x_dip_, max_scroll_offset_x_dip_);
}

RectF AppButtonsStripView::GetSlotViewportLocalRect(size_t index) const noexcept {
    if (index >= groups_.size()) {
        return {};
    }

    const float step = slot_width_dip_ + slot_gap_dip_;
    float x = app_strip_clip_rect_dip_.left + static_cast<float>(index) * step - scroll_offset_x_dip_;

    if (is_reordering_ && index == reorder_current_index_) {
        x += reorder_drag_offset_x_dip_;
    }

    const float y = (GetLocalBounds().Height() - kButtonHeightDip) * 0.5f;
    return RectF::FromXYWH(x, y, slot_width_dip_, kButtonHeightDip);
}

bool AppButtonsStripView::HitTestStartButton(PointF local_pos_dip) const noexcept {
    if (start_button_rect_dip_.IsEmpty()) {
        return false;
    }
    const RectF local = GetLocalBounds();
    if (local_pos_dip.y < 0.0f || local_pos_dip.y > local.Height()) {
        return false;
    }
    const float min_x = center_aligned_ ? start_button_rect_dip_.left : 0.0f;
    return local_pos_dip.x >= min_x && local_pos_dip.x <= start_button_rect_dip_.right;
}

bool AppButtonsStripView::HitTestTaskViewButton(PointF local_pos_dip) const noexcept {
    if (!show_task_view_button_ || task_view_button_rect_dip_.IsEmpty()) {
        return false;
    }
    const RectF local = GetLocalBounds();
    if (local_pos_dip.y < 0.0f || local_pos_dip.y > local.Height()) {
        return false;
    }
    return local_pos_dip.x >= task_view_button_rect_dip_.left &&
           local_pos_dip.x <= task_view_button_rect_dip_.right;
}

std::optional<size_t> AppButtonsStripView::HitTestAppSlot(PointF local_pos_dip) const noexcept {
    if (!app_strip_clip_rect_dip_.Contains(local_pos_dip) || groups_.empty()) {
        return std::nullopt;
    }

    for (size_t i = 0; i < groups_.size(); ++i) {
        const RectF slot_rc = GetSlotViewportLocalRect(i);
        if (local_pos_dip.x >= slot_rc.left && local_pos_dip.x <= slot_rc.right) {
            return i;
        }
    }
    return std::nullopt;
}

RectI AppButtonsStripView::GetStartButtonScreenRect() const noexcept {
    if (!GetHost() || !GetHost()->GetHwnd()) {
        return {};
    }
    const HWND hwnd = GetHost()->GetHwnd();
    const uint32_t dpi = GetHost()->GetDpi();
    const PointF win_tl = LocalToWindow(start_button_rect_dip_.TopLeft());
    const PointF win_br = LocalToWindow(PointF{start_button_rect_dip_.right, start_button_rect_dip_.bottom});

    POINT pt_tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT pt_br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(hwnd, &pt_tl);
    ::ClientToScreen(hwnd, &pt_br);
    return RectI{pt_tl.x, pt_tl.y, pt_br.x, pt_br.y};
}

RectI AppButtonsStripView::GetTaskViewButtonScreenRect() const noexcept {
    if (!show_task_view_button_ || task_view_button_rect_dip_.IsEmpty() ||
        !GetHost() || !GetHost()->GetHwnd()) {
        return {};
    }
    const HWND hwnd = GetHost()->GetHwnd();
    const uint32_t dpi = GetHost()->GetDpi();
    const PointF win_tl = LocalToWindow(task_view_button_rect_dip_.TopLeft());
    const PointF win_br = LocalToWindow(PointF{task_view_button_rect_dip_.right, task_view_button_rect_dip_.bottom});

    POINT pt_tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT pt_br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(hwnd, &pt_tl);
    ::ClientToScreen(hwnd, &pt_br);
    return RectI{pt_tl.x, pt_tl.y, pt_br.x, pt_br.y};
}

RectI AppButtonsStripView::GetAppButtonScreenRect(size_t index) const noexcept {
    if (!GetHost() || !GetHost()->GetHwnd() || index >= groups_.size()) {
        return {};
    }
    const HWND hwnd = GetHost()->GetHwnd();
    const uint32_t dpi = GetHost()->GetDpi();
    const RectF slot_rc = GetSlotViewportLocalRect(index);
    const PointF win_tl = LocalToWindow(slot_rc.TopLeft());
    const PointF win_br = LocalToWindow(PointF{slot_rc.right, slot_rc.bottom});

    POINT pt_tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT pt_br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(hwnd, &pt_tl);
    ::ClientToScreen(hwnd, &pt_br);
    return RectI{pt_tl.x, pt_tl.y, pt_br.x, pt_br.y};
}

void AppButtonsStripView::CollectUiaControls(
    std::vector<TaskbarUiaControlInfo>& out,
    uint32_t id_base) const {
    if (!IsVisible() || !GetHost() || !GetHost()->GetHwnd()) {
        return;
    }
    const HWND hwnd = GetHost()->GetHwnd();
    if (!::IsWindowVisible(hwnd)) {
        return;
    }

    auto append_item = [&](uint32_t offset,
                           std::wstring name,
                           std::wstring automation_id,
                           const RectI& rc) {
        if (rc.IsEmpty()) {
            return;
        }
        TaskbarUiaControlInfo info{};
        info.runtime_id = id_base + offset;
        info.name = std::move(name);
        info.automation_id = std::move(automation_id);
        info.screen_rect_px = rc;
        out.push_back(std::move(info));
    };

    if (!start_button_rect_dip_.IsEmpty()) {
        append_item(0u, L"Start", L"StartButton", GetStartButtonScreenRect());
    }
    if (show_task_view_button_ && !task_view_button_rect_dip_.IsEmpty()) {
        append_item(1u, L"Task View", L"TaskViewButton", GetTaskViewButtonScreenRect());
    }

    if (groups_.empty() || app_strip_clip_rect_dip_.IsEmpty()) {
        return;
    }

    const uint32_t dpi = GetHost()->GetDpi();
    const PointF clip_tl = LocalToWindow(app_strip_clip_rect_dip_.TopLeft());
    const PointF clip_br = LocalToWindow(
        PointF{app_strip_clip_rect_dip_.right, app_strip_clip_rect_dip_.bottom});
    POINT pt_clip_tl{DipToPhysical(clip_tl.x, dpi), DipToPhysical(clip_tl.y, dpi)};
    POINT pt_clip_br{DipToPhysical(clip_br.x, dpi), DipToPhysical(clip_br.y, dpi)};
    ::ClientToScreen(hwnd, &pt_clip_tl);
    ::ClientToScreen(hwnd, &pt_clip_br);
    const RectI clip_screen{pt_clip_tl.x, pt_clip_tl.y, pt_clip_br.x, pt_clip_br.y};

    for (size_t i = 0; i < groups_.size(); ++i) {
        const RectI slot_rc = GetAppButtonScreenRect(i);
        const RectI visible_rc{
            (std::max)(slot_rc.left, clip_screen.left),
            (std::max)(slot_rc.top, clip_screen.top),
            (std::min)(slot_rc.right, clip_screen.right),
            (std::min)(slot_rc.bottom, clip_screen.bottom),
        };
        if (visible_rc.IsEmpty()) {
            continue;
        }
        std::wstring label = groups_[i].display_name;
        if (label.empty()) {
            label = L"Application";
        }
        append_item(
            2u + static_cast<uint32_t>(i),
            std::move(label),
            L"AppButton_" + std::to_wstring(i),
            visible_rc);
    }
}

bool AppButtonsStripView::IsScreenPointOnPreviewableAppSlot(PointI screen_pt) const noexcept {
    if (!IsVisible() || !GetHost() || !GetHost()->GetHwnd() || groups_.empty()) {
        return false;
    }
    const HWND hwnd = GetHost()->GetHwnd();
    if (!::IsWindowVisible(hwnd)) {
        return false;
    }
    RECT wrc{};
    if (!::GetWindowRect(hwnd, &wrc) ||
        !os::Win32Window::FromWin32Rect(wrc).Contains(screen_pt)) {
        return false;
    }
    POINT client_pt{screen_pt.x, screen_pt.y};
    if (!::ScreenToClient(hwnd, &client_pt)) {
        return false;
    }
    const uint32_t dpi = GetHost()->GetDpi();
    const PointF win_dip{
        PhysicalToDip(client_pt.x, dpi),
        PhysicalToDip(client_pt.y, dpi),
    };
    const PointF local_dip = WindowToLocal(win_dip);
    if (!app_strip_clip_rect_dip_.Contains(local_dip)) {
        return false;
    }
    const float half_gap = slot_gap_dip_ * 0.5f;
    for (size_t i = 0; i < groups_.size(); ++i) {
        if (!groups_[i].ShouldShowHoverPreview()) {
            continue;
        }
        const RectF slot_rc = GetSlotViewportLocalRect(i);
        if (local_dip.x >= slot_rc.left - half_gap &&
            local_dip.x <= slot_rc.right + half_gap) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Timers & External OLE Drag-Hover Wake (400ms Start Menu / 500ms App Window)
// ============================================================================

bool AppButtonsStripView::TickTimers(float delta_ms) {
    bool needs_repaint = false;

    // 1. Advance indeterminate progress bar animation if any group has Indeterminate state
    if (IsVisible()) {
        bool has_indeterminate = false;
        for (const auto& group : groups_) {
            if (group.aggregate_progress_state == os::TaskbarProgressState::Indeterminate) {
                has_indeterminate = true;
                break;
            }
        }
        if (has_indeterminate) {
            indeterminate_phase_ += delta_ms * 0.0008f;
            if (indeterminate_phase_ >= 1.0f) {
                indeterminate_phase_ -= std::floor(indeterminate_phase_);
            }
            const float scale = (GetHost() != nullptr) ? (std::max)(1.0f, GetHost()->GetScaleFactor()) : 1.0f;
            const float travel_dip = (std::max)(1.0f, (slot_width_dip_ - 8.0f) * 0.60f);
            const int32_t seg_px = static_cast<int32_t>(
                std::lround(travel_dip * indeterminate_phase_ * scale));
            if (seg_px != last_indeterminate_seg_px_) {
                last_indeterminate_seg_px_ = seg_px;
                for (size_t i = 0; i < groups_.size(); ++i) {
                    if (groups_[i].aggregate_progress_state == os::TaskbarProgressState::Indeterminate) {
                        const RectF btn_rc = GetSlotViewportLocalRect(i);
                        if (app_strip_clip_rect_dip_.IsEmpty() ||
                            (btn_rc.right >= app_strip_clip_rect_dip_.left &&
                             btn_rc.left <= app_strip_clip_rect_dip_.right)) {
                            InvalidateLocalRect(btn_rc);
                            needs_repaint = true;
                        }
                    }
                }
            }
        } else {
            last_indeterminate_seg_px_ = -1;
        }
    }

    // 2. Advance hover thumbnail peek timer (only for intentionally entered preview-eligible slots, never when latched or suppressed)
    if (IsHoverSuppressedByContextMenu()) {
        slot_hover_elapsed_ms_ = 0.0f;
    } else if (hovered_slot_index_.has_value() && !pressed_slot_index_.has_value() &&
               !is_reordering_ && !external_drag_active_ &&
               *hovered_slot_index_ < groups_.size()) {
        const auto& group = groups_[*hovered_slot_index_];
        if (group.ShouldShowHoverPreview() && !hover_preview_latched_for_slot_) {
            slot_hover_elapsed_ms_ += delta_ms;
            const float target_delay = peek_flyout_open_
                                           ? kThumbnailHotSwitchDelayMs
                                           : thumbnail_hover_delay_ms_;
            if (slot_hover_elapsed_ms_ >= target_delay) {
                bool cursor_still_on_slot = true;
                if (GetHost() && GetHost()->GetHwnd() && ::IsWindowVisible(GetHost()->GetHwnd())) {
                    POINT cursor_pt{};
                    if (::GetCursorPos(&cursor_pt)) {
                        const RectI slot_screen_rc = GetAppButtonScreenRect(*hovered_slot_index_);
                        if (!slot_screen_rc.IsEmpty() &&
                            !slot_screen_rc.Contains(PointI{cursor_pt.x, cursor_pt.y})) {
                            cursor_still_on_slot = false;
                        }
                    }
                }

                if (!cursor_still_on_slot) {
                    slot_hover_elapsed_ms_ = 0.0f;
                } else {
                    hover_preview_latched_for_slot_ = true;
                    if (hover_tooltip_cb_) {
                        hover_tooltip_cb_({});
                    }
                    if (thumbnail_peek_cb_) {
                        thumbnail_peek_cb_(
                            group,
                            GetAppButtonScreenRect(*hovered_slot_index_),
                            false);
                    }
                }
            }
        }
    }

    // 3. Advance external OLE drag-hover timers:
    // - 400ms on Start Button -> Open Start Menu
    // - 500ms on Running App Button -> Restore & activate window to foreground
    if (external_drag_active_ && !external_drag_triggered_) {
        external_drag_hover_ms_ += delta_ms;

        if (external_drag_on_start_ && external_drag_hover_ms_ >= kStartDragHoverOpenMs) {
            external_drag_triggered_ = true;
            if (ctx_.eventBus) {
                const RectI start_rc = GetStartButtonScreenRect();
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::StartMenu;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = monitor_;
                ev.anchorButtonRect = os::Win32Window::ToWin32Rect(start_rc);
                ev.fromKeyboard = false;
                ctx_.eventBus->Publish(ev);
            }
        } else if (external_drag_slot_index_.has_value() &&
                   *external_drag_slot_index_ < groups_.size() &&
                   external_drag_hover_ms_ >= kAppDragHoverWakeMs) {
            external_drag_triggered_ = true;
            const auto& group = groups_[*external_drag_slot_index_];
            if (const auto* primary = group.GetPrimaryInstance()) {
                os::ShellHooks::ActivateWindowWithModalFallback(primary->hwnd);
            }
        }
    }

    return needs_repaint;
}

void AppButtonsStripView::OnExternalDragOver(PointF window_pos_dip) {
    external_drag_active_ = true;
    const PointF local_pos = WindowToLocal(window_pos_dip);

    const bool on_start = HitTestStartButton(local_pos);
    const std::optional<size_t> on_slot = HitTestAppSlot(local_pos);

    if (on_start != external_drag_on_start_ || on_slot != external_drag_slot_index_) {
        const bool prev_start = external_drag_on_start_;
        const auto prev_slot = external_drag_slot_index_;
        external_drag_on_start_ = on_start;
        external_drag_slot_index_ = on_slot;
        external_drag_hover_ms_ = 0.0f;
        external_drag_triggered_ = false;
        if (prev_start != on_start && !start_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(start_button_rect_dip_);
        }
        if (prev_slot != on_slot) {
            if (prev_slot.has_value()) {
                InvalidateSlotByIndex(*prev_slot);
            }
            if (on_slot.has_value()) {
                InvalidateSlotByIndex(*on_slot);
            }
        }
    }
}

void AppButtonsStripView::OnExternalDragLeave() noexcept {
    if (external_drag_active_) {
        const bool prev_start = external_drag_on_start_;
        const auto prev_slot = external_drag_slot_index_;
        external_drag_active_ = false;
        external_drag_on_start_ = false;
        external_drag_slot_index_.reset();
        external_drag_hover_ms_ = 0.0f;
        external_drag_triggered_ = false;
        if (prev_start && !start_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(start_button_rect_dip_);
        }
        if (prev_slot.has_value()) {
            InvalidateSlotByIndex(*prev_slot);
        }
    }
}

bool AppButtonsStripView::NeedsInteractiveFrameTick() const noexcept {
    if (!IsVisible()) {
        return external_drag_active_ && !external_drag_triggered_;
    }

    if (external_drag_active_ && !external_drag_triggered_) {
        return true;
    }

    if (!IsHoverSuppressedByContextMenu() &&
        hovered_slot_index_.has_value() && !pressed_slot_index_.has_value() &&
        !is_reordering_ && !hover_preview_latched_for_slot_ &&
        *hovered_slot_index_ < groups_.size() &&
        groups_[*hovered_slot_index_].ShouldShowHoverPreview()) {
        return true;
    }

    return false;
}

bool AppButtonsStripView::HasIndeterminateProgress() const noexcept {
    if (!IsVisible()) {
        return false;
    }

    for (const auto& group : groups_) {
        if (group.aggregate_progress_state == os::TaskbarProgressState::Indeterminate) {
            return true;
        }
    }

    return false;
}

bool AppButtonsStripView::NeedsFrameTick() const noexcept {
    return NeedsInteractiveFrameTick() || HasIndeterminateProgress();
}

// ============================================================================
// Left-Click Toggle State Machine & Win+1~0 Slot Action
// ============================================================================

void AppButtonsStripView::InvokeStartButtonLeftClick() {
    if (!ctx_.eventBus) {
        return;
    }

    const RectI start_rc = GetStartButtonScreenRect();
    events::RequestToggleFlyoutEvent ev{};
    ev.target = events::FlyoutKind::StartMenu;
    ev.mode = events::FlyoutToggleMode::Toggle;
    ev.anchorMonitor = monitor_;
    ev.anchorButtonRect = os::Win32Window::ToWin32Rect(start_rc);
    ev.fromKeyboard = false;
    ctx_.eventBus->Publish(ev);
}

void AppButtonsStripView::InvokeTaskViewButtonLeftClick() {
    if (!ctx_.eventBus) {
        return;
    }
    events::RequestWorkspaceActionEvent ev{};
    ev.action = events::WorkspaceActionKind::ToggleOverview;
    ev.anchorMonitor = monitor_;
    ev.fromKeyboard = false;
    ctx_.eventBus->Publish(ev);
}

void AppButtonsStripView::InvokeStartButtonRightClick(PointI screen_pt) {
    slot_hover_elapsed_ms_ = 0.0f;
    hover_preview_latched_for_slot_ = true;
    last_right_click_tick_ms_ = ::GetTickCount64();
    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }
    if (dismiss_peek_cb_) {
        dismiss_peek_cb_();
    }
    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(
            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
    }
    const RectI start_rc = GetStartButtonScreenRect();
    if (start_context_menu_cb_) {
        start_context_menu_cb_(start_rc, screen_pt);
    }
}

void AppButtonsStripView::InvokeAppSlotLeftClick(
    size_t index,
    ui::KeyModifiers modifiers,
    bool was_peek_open_for_slot) {
    if (index >= groups_.size()) {
        return;
    }

    // Copy the target group and slot rect before ClearGroupFlash: clearing an active flash
    // synchronously triggers WindowTracker::NotifyGroupsChanged() -> UpdateGroups(), which
    // replaces groups_ and invalidates any reference into it.
    TaskbarAppGroup group = groups_[index];
    const RectI slot_screen_rc = GetAppButtonScreenRect(index);
    if (window_tracker_) {
        window_tracker_->ClearGroupFlash(group.group_key);
    }
    group.has_flashing_window = false;
    for (auto& inst : group.instances) {
        inst.is_flashing = false;
    }

    const bool shift_held = ui::HasKeyModifier(modifiers, ui::KeyModifiers::Shift);
    const bool ctrl_held = ui::HasKeyModifier(modifiers, ui::KeyModifiers::Ctrl);

    // Shift + Left-Click always launches a new instance
    if (shift_held) {
        LaunchGroupNewInstance(group);
        return;
    }

    // State 1: Not running (Pinned only) -> Asynchronous launch + pulse transition
    if (!group.IsRunning()) {
        LaunchGroupNewInstance(group);
        return;
    }

    // Dismiss any open transient flyout before switching windows
    if (ctx_.eventBus) {
        events::RequestDismissAllFlyoutsEvent dismiss_ev{};
        ctx_.eventBus->Publish(dismiss_ev);
    }

    // State 2: Single running instance -> Restore/Activate (with modal popup handoff) or Minimize if foreground
    if (group.GetInstanceCount() == 1) {
        if (dismiss_peek_cb_) {
            dismiss_peek_cb_();
        }
        const HWND single_hwnd = group.instances.front().hwnd;
        if (window_tracker_ && single_hwnd != nullptr && !::IsIconic(single_hwnd)) {
            window_tracker_->NotifyPreMinimizeWindow(single_hwnd);
        }
        os::ShellHooks::ActivateOrToggleWindow(single_hwnd);
        return;
    }

    // State 3: Multiple running instances merged
    if (ctrl_held) {
        // Ctrl + Left-Click: fast cycle through instances in MRU order
        const HWND next_hwnd = group.GetNextMruWindow(::GetForegroundWindow());
        if (next_hwnd != nullptr) {
            os::ShellHooks::ActivateWindowWithModalFallback(next_hwnd);
        }
        return;
    }

    if (was_peek_open_for_slot) {
        // Second click on an already-open multi-instance preview toggles it closed.
        return;
    }

    // Left-Click on multi-instance group: immediately pop up / pin open the Thumbnail Peek Flyout
    if (thumbnail_peek_cb_) {
        thumbnail_peek_cb_(group, slot_screen_rc, true);
    } else {
        // Fallback when ThumbnailPeekFlyout (Part B) is not yet bound: cycle MRU
        const HWND next_hwnd = group.GetNextMruWindow(::GetForegroundWindow());
        if (next_hwnd != nullptr) {
            os::ShellHooks::ActivateWindowWithModalFallback(next_hwnd);
        }
    }
}

void AppButtonsStripView::InvokeAppSlotRightClick(size_t index, PointI screen_pt) {
    slot_hover_elapsed_ms_ = 0.0f;
    hover_preview_latched_for_slot_ = true;
    last_right_click_tick_ms_ = ::GetTickCount64();
    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }
    if (dismiss_peek_cb_) {
        dismiss_peek_cb_();
    }
    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(
            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
    }
    if (index >= groups_.size()) {
        return;
    }
    if (app_context_menu_cb_) {
        app_context_menu_cb_(groups_[index], GetAppButtonScreenRect(index), screen_pt);
    }
}

void AppButtonsStripView::LaunchGroupNewInstance(const TaskbarAppGroup& group) {
    auto& vis = visual_states_[group.group_key];
    const uint64_t now_ms = ::GetTickCount64();

    // Cold-start anti-double-click guard when launching an unstarted pinned item
    if (!group.IsRunning() && vis.last_launch_tick_ms > 0 &&
        (now_ms - vis.last_launch_tick_ms) < kLaunchDebounceWindowMs) {
        return;
    }
    vis.last_launch_tick_ms = now_ms;

    // Trigger smooth launch pulse animation
    if (GetHost()) {
        vis.launch_pulse_progress = 1.0f;
        const std::string key = group.group_key;
        InvalidateSlotByKey(key);
        GetHost()->GetAnimations().StartPacedFloat(
            1.0f,
            0.0f,
            650.0f,
            ui::EasingType::EaseOutCubic,
            1.0f / 255.0f,
            [this, key](float v) {
                visual_states_[key].launch_pulse_progress = v;
                InvalidateSlotByKey(key);
            });
    }

    if (ctx_.eventBus) {
        events::RequestDismissAllFlyoutsEvent dismiss_ev{};
        ctx_.eventBus->Publish(dismiss_ev);
    }

    const bool is_control_panel_group = IsControlPanelGroup(group);
    const bool is_settings_group = IsSettingsGroup(group);

    if (is_settings_group && ctx_.eventBus) {
        events::RequestToggleFlyoutEvent ev{};
        ev.target = events::FlyoutKind::SettingsDialog;
        ev.mode = events::FlyoutToggleMode::OpenOnly;
        ev.anchorMonitor = monitor_;
        ctx_.eventBus->Publish(ev);
        return;
    }

    const bool is_file_manager_group =
        (group.aumid == kFileManagerAumid) ||
        (group.pinned_item.aumid == kFileManagerAumid) ||
        (group.is_pinned && IsHostBinaryTarget(group.pinned_item.target));

    if (is_file_manager_group && ctx_.eventBus) {
        events::RequestNavigateAndSelectEvent nav_ev{};
        if (group.is_pinned && !group.pinned_item.target.empty() &&
            group.pinned_item.type == "folder" &&
            !IsHostBinaryTarget(group.pinned_item.target) &&
            !IsExplorerBinaryTarget(group.pinned_item.target)) {
            if (group.pinned_item.target == shell_view::kVirtualPathUserFiles ||
                group.pinned_item.target == shell_view::kClsidUserFiles) {
                nav_ev.folderOrVirtualPath = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
            } else {
                nav_ev.folderOrVirtualPath = group.pinned_item.target;
            }
        }
        nav_ev.forceNewWindow = true;
        nav_ev.openInNewTab = false;
        nav_ev.preferredMonitor = monitor_;
        ctx_.eventBus->Publish(nav_ev);
        return;
    }

    if (group.is_pinned && ctx_.pinnedMgr) {
        if (is_control_panel_group && IsExplorerBinaryTarget(group.pinned_item.target) &&
            group.pinned_item.args.empty()) {
            os::LaunchRequest req{};
            if (group.pinned_item.run_as_admin) {
                req.target = L"control.exe";
                req.kind = os::LaunchTargetKind::Win32App;
                req.run_as_admin = true;
            } else {
                req.target = std::wstring(shell_view::kVirtualPathControlPanel);
            }
            req.target_monitor = monitor_;
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        ctx_.pinnedMgr->LaunchPinnedItemWithSelfHealing(
            events::PinTargetArea::Taskbar,
            group.pinned_item,
            false,
            monitor_);
        return;
    }

    if (is_control_panel_group &&
        (group.exe_or_target_path.empty() ||
         IsExplorerBinaryTarget(group.exe_or_target_path) ||
         shell_view::IsControlPanelVirtualPath(group.exe_or_target_path) ||
         shell_view::IsControlPanelExecutablePath(group.exe_or_target_path))) {
        os::LaunchRequest req{};
        if (group.pinned_item.run_as_admin) {
            req.target = L"control.exe";
            req.kind = os::LaunchTargetKind::Win32App;
            req.run_as_admin = true;
        } else {
            req.target = std::wstring(shell_view::kVirtualPathControlPanel);
        }
        req.target_monitor = monitor_;
        os::ProcessLauncher::LaunchAsync(std::move(req));
        return;
    }

    if (!group.aumid.empty() && group.is_uwp) {
        os::ProcessLauncher::LaunchUwpByAumidAsync(group.aumid, {}, nullptr, monitor_);
        return;
    }

    if (!group.exe_or_target_path.empty()) {
        os::LaunchRequest req{};
        req.target = group.exe_or_target_path;
        req.arguments = group.pinned_item.args;
        req.working_dir = group.pinned_item.working_dir;
        req.run_as_admin = group.pinned_item.run_as_admin;
        req.target_monitor = monitor_;
        os::ProcessLauncher::LaunchAsync(std::move(req));
    }
}

void AppButtonsStripView::ExecuteSlotAction(uint8_t slot_index, events::SlotModifier modifier) {
    if (slot_index >= groups_.size()) {
        return;
    }

    switch (modifier) {
        case events::SlotModifier::None:
            InvokeAppSlotLeftClick(slot_index, ui::KeyModifiers::None);
            break;
        case events::SlotModifier::Shift:
            InvokeAppSlotLeftClick(slot_index, ui::KeyModifiers::Shift);
            break;
        case events::SlotModifier::Ctrl:
            InvokeAppSlotLeftClick(slot_index, ui::KeyModifiers::Ctrl);
            break;
        case events::SlotModifier::Alt: {
            const RectI rc = GetAppButtonScreenRect(slot_index);
            InvokeAppSlotRightClick(slot_index, rc.Center());
            break;
        }
    }
}

// ============================================================================
// Mouse Input & Drag-to-Reorder Handling
// ============================================================================

void AppButtonsStripView::OnMouseMove(ui::MouseEvent& event) {
    const PointF pos = event.local_pos_dip;

    // Handle active drag-to-reorder
    if (pressed_slot_index_.has_value() &&
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::LeftButton)) {
        const float dx = pos.x - press_down_pos_dip_.x;
        if (!is_reordering_ && std::abs(dx) >= 6.0f && groups_.size() > 1) {
            is_reordering_ = true;
            reorder_source_index_ = *pressed_slot_index_;
            reorder_current_index_ = *pressed_slot_index_;
            if (dismiss_peek_cb_) {
                dismiss_peek_cb_();
            }
        }

        if (is_reordering_) {
            reorder_drag_offset_x_dip_ = dx;
            const float step = slot_width_dip_ + slot_gap_dip_;
            const int32_t slot_delta = static_cast<int32_t>(std::lround(dx / step));
            const int32_t target_idx = std::clamp(
                static_cast<int32_t>(reorder_current_index_) + slot_delta,
                0,
                static_cast<int32_t>(groups_.size()) - 1);

            if (static_cast<size_t>(target_idx) != reorder_current_index_) {
                // Only swap within pinned range or within unpinned range
                if (groups_[reorder_current_index_].is_pinned ==
                    groups_[static_cast<size_t>(target_idx)].is_pinned) {
                    std::swap(
                        groups_[reorder_current_index_],
                        groups_[static_cast<size_t>(target_idx)]);
                    press_down_pos_dip_.x +=
                        static_cast<float>(target_idx - static_cast<int32_t>(reorder_current_index_)) *
                        step;
                    reorder_drag_offset_x_dip_ = pos.x - press_down_pos_dip_.x;
                    reorder_current_index_ = static_cast<size_t>(target_idx);
                    pressed_slot_index_ = reorder_current_index_;
                }
            }
            Invalidate();
            event.handled = true;
            return;
        }
    }

    const bool new_start_hover = HitTestStartButton(pos);
    const bool new_task_view_hover = HitTestTaskViewButton(pos);
    const std::optional<size_t> new_slot_hover = HitTestAppSlot(pos);

    if (new_start_hover != start_hovered_ ||
        new_task_view_hover != task_view_hovered_ ||
        new_slot_hover != hovered_slot_index_) {
        const bool prev_start = start_hovered_;
        const bool prev_tv = task_view_hovered_;
        const auto prev_slot = hovered_slot_index_;
        start_hovered_ = new_start_hover;
        task_view_hovered_ = new_task_view_hover;
        hovered_slot_index_ = new_slot_hover;
        slot_hover_elapsed_ms_ = 0.0f;
        last_hover_move_pos_dip_ = pos;

        const bool has_valid_slot =
            hovered_slot_index_.has_value() && *hovered_slot_index_ < groups_.size();
        const bool hovered_has_preview =
            !IsHoverSuppressedByContextMenu() &&
            has_valid_slot &&
            groups_[*hovered_slot_index_].ShouldShowHoverPreview();
        const bool already_showing_this_group =
            has_valid_slot && peek_flyout_open_ && !active_peek_group_key_.empty() &&
            active_peek_group_key_ == groups_[*hovered_slot_index_].group_key;

        // Only arm hover preview when the pointer intentionally enters a preview-eligible
        // slot that is not already open; keep non-eligible/pressed slots latched so passive
        // focus or minimize changes under a stationary cursor never pop up a preview.
        hover_preview_latched_for_slot_ =
            !hovered_has_preview ||
            pressed_slot_index_.has_value() ||
            already_showing_this_group;

        if (!hovered_has_preview && dismiss_peek_cb_) {
            dismiss_peek_cb_();
        }
        if (hover_tooltip_cb_) {
            if (IsHoverSuppressedByContextMenu()) {
                hover_tooltip_cb_({});
            } else {
                hover_tooltip_cb_(QueryHoverTooltipTargetAt(pos));
            }
        }
        if (prev_start != new_start_hover && !start_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(start_button_rect_dip_);
        }
        if (prev_tv != new_task_view_hover && !task_view_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(task_view_button_rect_dip_);
        }
        if (prev_slot != new_slot_hover) {
            if (prev_slot.has_value()) {
                InvalidateSlotByIndex(*prev_slot);
            }
            if (new_slot_hover.has_value()) {
                InvalidateSlotByIndex(*new_slot_hover);
            }
        }
    } else {
        const float move_dist =
            std::abs(pos.x - last_hover_move_pos_dip_.x) +
            std::abs(pos.y - last_hover_move_pos_dip_.y);
        if (move_dist >= kHoverMovementResetThresholdDip) {
            last_hover_move_pos_dip_ = pos;
            if (!hover_preview_latched_for_slot_) {
                // Debounce hover preview timer while the cursor is actively sliding across the button
                // so sweeping the cursor across the taskbar toward the desktop never pops up the preview.
                slot_hover_elapsed_ms_ = 0.0f;
                if (hover_tooltip_cb_ && !IsHoverSuppressedByContextMenu()) {
                    hover_tooltip_cb_(QueryHoverTooltipTargetAt(pos));
                }
            }
        }
    }

    event.handled = true;
}

void AppButtonsStripView::OnMouseLeave(ui::MouseEvent& event) {
    last_hover_move_pos_dip_ = PointF{-10000.0f, -10000.0f};
    if (start_hovered_ || task_view_hovered_ || hovered_slot_index_.has_value()) {
        const bool prev_start = start_hovered_;
        const bool prev_tv = task_view_hovered_;
        const auto prev_slot = hovered_slot_index_;
        start_hovered_ = false;
        task_view_hovered_ = false;
        hovered_slot_index_.reset();
        slot_hover_elapsed_ms_ = 0.0f;
        hover_preview_latched_for_slot_ = false;
        if (prev_start && !start_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(start_button_rect_dip_);
        }
        if (prev_tv && !task_view_button_rect_dip_.IsEmpty()) {
            InvalidateLocalRect(task_view_button_rect_dip_);
        }
        if (prev_slot.has_value()) {
            InvalidateSlotByIndex(*prev_slot);
        }
    }
    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }
    if (dismiss_peek_cb_) {
        dismiss_peek_cb_();
    }
    event.handled = true;
}

void AppButtonsStripView::OnMouseDown(ui::MouseEvent& event) {
    const PointF pos = event.local_pos_dip;
    press_down_pos_dip_ = pos;
    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }

    if (event.button == ui::MouseButton::Left) {
        if (HitTestStartButton(pos)) {
            if (ctx_.eventBus) {
                ctx_.eventBus->Publish(
                    events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::StartMenu});
            }
            start_pressed_ = true;
            CaptureMouse();
            if (!start_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(start_button_rect_dip_);
            } else {
                Invalidate();
            }
            event.handled = true;
            return;
        }

        if (HitTestTaskViewButton(pos)) {
            if (ctx_.eventBus) {
                ctx_.eventBus->Publish(
                    events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::TaskView});
            }
            task_view_pressed_ = true;
            CaptureMouse();
            if (!task_view_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(task_view_button_rect_dip_);
            } else {
                Invalidate();
            }
            event.handled = true;
            return;
        }

        const std::optional<size_t> hit_slot = HitTestAppSlot(pos);
        peek_was_open_for_pressed_slot_ = false;
        if (hit_slot.has_value() && *hit_slot < groups_.size()) {
            peek_was_open_for_pressed_slot_ =
                peek_flyout_open_ && !active_peek_group_key_.empty() &&
                active_peek_group_key_ == groups_[*hit_slot].group_key;
            hover_preview_latched_for_slot_ = true;
            slot_hover_elapsed_ms_ = 0.0f;
        }

        if (ctx_.eventBus) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
        }
        if (hit_slot.has_value()) {
            pressed_slot_index_ = *hit_slot;
            is_reordering_ = false;
            reorder_drag_offset_x_dip_ = 0.0f;
            CaptureMouse();
            InvalidateSlotByIndex(*hit_slot);
            event.handled = true;
            return;
        }
    } else if (event.button == ui::MouseButton::Right) {
        slot_hover_elapsed_ms_ = 0.0f;
        hover_preview_latched_for_slot_ = true;
        last_right_click_tick_ms_ = ::GetTickCount64();
        if (dismiss_peek_cb_) {
            dismiss_peek_cb_();
        }
        if (ctx_.eventBus) {
            ctx_.eventBus->Publish(
                events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::None});
        }
        right_pressed_start_ = false;
        right_pressed_slot_index_.reset();
        if (HitTestStartButton(pos)) {
            right_pressed_start_ = true;
            CaptureMouse();
            event.handled = true;
        } else if (auto slot = HitTestAppSlot(pos)) {
            right_pressed_slot_index_ = *slot;
            CaptureMouse();
            event.handled = true;
        }
    } else if (event.button == ui::MouseButton::Middle) {
        // Middle-click on an app icon launches a new instance
        if (auto slot = HitTestAppSlot(pos)) {
            hover_preview_latched_for_slot_ = true;
            slot_hover_elapsed_ms_ = 0.0f;
            if (dismiss_peek_cb_) {
                dismiss_peek_cb_();
            }
            LaunchGroupNewInstance(groups_[*slot]);
            event.handled = true;
        }
    }
}

void AppButtonsStripView::OnMouseUp(ui::MouseEvent& event) {
    const PointF pos = event.local_pos_dip;

    auto release_capture_if_idle = [this]() {
        if (!start_pressed_ && !right_pressed_start_ && !task_view_pressed_ &&
            !pressed_slot_index_.has_value() && !right_pressed_slot_index_.has_value() &&
            !is_reordering_) {
            ReleaseMouseCapture();
        }
    };

    if (event.button == ui::MouseButton::Left) {
        if (start_pressed_) {
            start_pressed_ = false;
            release_capture_if_idle();
            if (!start_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(start_button_rect_dip_);
            } else {
                Invalidate();
            }
            if (HitTestStartButton(pos)) {
                InvokeStartButtonLeftClick();
            }
            event.handled = true;
            return;
        }

        if (task_view_pressed_) {
            task_view_pressed_ = false;
            release_capture_if_idle();
            if (!task_view_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(task_view_button_rect_dip_);
            } else {
                Invalidate();
            }
            if (HitTestTaskViewButton(pos)) {
                InvokeTaskViewButtonLeftClick();
            }
            event.handled = true;
            return;
        }

        if (pressed_slot_index_.has_value()) {
            const size_t slot_idx = *pressed_slot_index_;
            const bool was_reordering = is_reordering_;
            const bool was_peek_open = peek_was_open_for_pressed_slot_;
            pressed_slot_index_.reset();
            peek_was_open_for_pressed_slot_ = false;
            is_reordering_ = false;
            reorder_drag_offset_x_dip_ = 0.0f;
            release_capture_if_idle();
            if (was_reordering) {
                Invalidate();
            } else {
                InvalidateSlotByIndex(slot_idx);
            }

            if (was_reordering) {
                hover_preview_latched_for_slot_ = true;
                slot_hover_elapsed_ms_ = 0.0f;
                // Persist pinned item reorder to pinned.toml or keep unpinned order
                if (reorder_source_index_ != reorder_current_index_ &&
                    reorder_current_index_ < groups_.size()) {
                    if (groups_[reorder_current_index_].is_pinned && ctx_.pinnedMgr) {
                        ctx_.pinnedMgr->ReorderPinnedItem(
                            events::PinTargetArea::Taskbar,
                            reorder_source_index_,
                            reorder_current_index_);
                    } else if (!groups_[reorder_current_index_].is_pinned && window_tracker_) {
                        std::vector<std::string> unpinned_keys;
                        unpinned_keys.reserve(groups_.size());
                        for (const auto& g : groups_) {
                            if (!g.is_pinned && !g.group_key.empty()) {
                                unpinned_keys.push_back(g.group_key);
                            }
                        }
                        window_tracker_->UpdateUnpinnedGroupOrder(unpinned_keys);
                    }
                }
            } else if (auto hit_slot = HitTestAppSlot(pos);
                       hit_slot.has_value() && *hit_slot == slot_idx) {
                // Keep hover preview latched for this slot until the pointer leaves and re-enters
                // so clicking to minimize/restore/toggle never pops up the preview in place.
                hover_preview_latched_for_slot_ = true;
                slot_hover_elapsed_ms_ = 0.0f;
                InvokeAppSlotLeftClick(slot_idx, event.modifiers, was_peek_open);
            }
            event.handled = true;
            return;
        }
    } else if (event.button == ui::MouseButton::Right) {
        const bool was_right_start = right_pressed_start_;
        const auto was_right_slot = right_pressed_slot_index_;
        right_pressed_start_ = false;
        right_pressed_slot_index_.reset();
        if (!was_right_start && !was_right_slot.has_value()) {
            return;
        }
        release_capture_if_idle();

        POINT cursor_pt{};
        ::GetCursorPos(&cursor_pt);
        const PointI screen_pt{cursor_pt.x, cursor_pt.y};

        if (was_right_start && HitTestStartButton(pos)) {
            InvokeStartButtonRightClick(screen_pt);
        } else if (was_right_slot.has_value()) {
            const auto up_slot = HitTestAppSlot(pos);
            if (up_slot == was_right_slot && *up_slot < groups_.size()) {
                InvokeAppSlotRightClick(*up_slot, screen_pt);
            }
        }
        event.handled = true;
        return;
    }
}

void AppButtonsStripView::OnMouseCaptureLost() {
    if (start_pressed_ || right_pressed_start_ || task_view_pressed_ ||
        pressed_slot_index_.has_value() || right_pressed_slot_index_.has_value() || is_reordering_) {
        const bool prev_start = start_pressed_;
        const bool prev_tv = task_view_pressed_;
        const auto prev_slot = pressed_slot_index_;
        const bool was_reordering = is_reordering_;
        start_pressed_ = false;
        right_pressed_start_ = false;
        task_view_pressed_ = false;
        pressed_slot_index_.reset();
        right_pressed_slot_index_.reset();
        peek_was_open_for_pressed_slot_ = false;
        is_reordering_ = false;
        reorder_drag_offset_x_dip_ = 0.0f;
        if (was_reordering) {
            Invalidate();
        } else {
            if (prev_start && !start_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(start_button_rect_dip_);
            }
            if (prev_tv && !task_view_button_rect_dip_.IsEmpty()) {
                InvalidateLocalRect(task_view_button_rect_dip_);
            }
            if (prev_slot.has_value()) {
                InvalidateSlotByIndex(*prev_slot);
            }
        }
    }
}

void AppButtonsStripView::OnMouseWheel(ui::MouseEvent& event) {
    // Horizontal wheel overflow paging when app icons exceed available width
    if (max_scroll_offset_x_dip_ <= 0.5f) {
        return;
    }

    const float page_step_dip = (slot_width_dip_ + slot_gap_dip_) * 2.0f;
    smooth_scroll_.HandleWheel(
        this,
        scroll_offset_x_dip_,
        max_scroll_offset_x_dip_,
        event.wheel_delta,
        page_step_dip,
        [this](float val) {
            const float clamped = std::clamp(val, 0.0f, max_scroll_offset_x_dip_);
            if (std::abs(clamped - scroll_offset_x_dip_) > 0.05f) {
                scroll_offset_x_dip_ = clamped;
                Invalidate();
            }
        },
        event.raw_wheel_delta);

    event.handled = true;
}

TaskbarHoverTooltipTarget AppButtonsStripView::QueryHoverTooltipTargetAt(PointF local_pos_dip) const {
    if (IsHoverSuppressedByContextMenu()) {
        return {};
    }
    TaskbarHoverTooltipTarget out{};
    out.monitor = monitor_;
    if (HitTestStartButton(local_pos_dip)) {
        if (start_menu_visible_) {
            return {};
        }
        out.text = std::wstring(Tr(StringId::TaskbarStartTooltip));
        out.anchor_screen_rect = GetStartButtonScreenRect();
        return out;
    }
    if (HitTestTaskViewButton(local_pos_dip)) {
        if (task_view_visible_) {
            return {};
        }
        out.text = std::wstring(Tr(StringId::TaskbarTaskViewTooltip));
        out.anchor_screen_rect = GetTaskViewButtonScreenRect();
        return out;
    }
    if (auto slot = HitTestAppSlot(local_pos_dip); slot.has_value() && *slot < groups_.size()) {
        const auto& group = groups_[*slot];
        if (!group.ShouldShowHoverPreview()) {
            out.text = group.display_name;
            out.anchor_screen_rect = GetAppButtonScreenRect(*slot);
            return out;
        }
    }
    return {};
}

std::wstring AppButtonsStripView::GetTooltipTextAt(PointF local_pos_dip) const {
    return QueryHoverTooltipTargetAt(local_pos_dip).text;
}

// ============================================================================
// High-DPI Icon & Overlay Resolution
// ============================================================================

ID2D1Bitmap1* AppButtonsStripView::ResolveGroupIconBitmap(
    const TaskbarAppGroup& group,
    SlotVisualState& vis_state,
    uint32_t dpi) {
    if (!ctx_.texturePool) {
        return nullptr;
    }

    const uint32_t target_px = static_cast<uint32_t>((std::max)(16, DipToPhysical(kAppIconSizeDip, dpi)));

    auto bind_tracked_icon_key = [&](uint64_t new_key, bool is_unpinned_or_runtime) noexcept {
        if (vis_state.cached_icon_key != 0 &&
            vis_state.cached_icon_key != new_key &&
            vis_state.cached_icon_is_unpinned_app &&
            ctx_.texturePool != nullptr) {
            const uint64_t old_key = vis_state.cached_icon_key;
            vis_state.cached_icon_key = 0;
            bool old_still_used = false;
            for (const auto& [k, st] : visual_states_) {
                (void)k;
                if (st.cached_icon_key == old_key) {
                    old_still_used = true;
                    break;
                }
            }
            if (!old_still_used) {
                (void)ctx_.texturePool->UnpinTexture(old_key, false);
            }
        }
        vis_state.cached_icon_key = new_key;
        vis_state.cached_icon_is_unpinned_app = is_unpinned_or_runtime;
    };

    auto resolve_runtime_fallback = [&]() -> ID2D1Bitmap1* {
        if (const auto* primary = group.GetPrimaryInstance();
            primary && primary->runtime_icon_bitmap.IsValid()) {
            const uint64_t key = primary->runtime_icon_bitmap.pixel_hash ^ 0x544249434F4EULL;
            bind_tracked_icon_key(key, true);
            if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
                return existing;
            }
            core::CpuBitmapData cpu{};
            cpu.width = static_cast<uint32_t>(primary->runtime_icon_bitmap.width);
            cpu.height = static_cast<uint32_t>(primary->runtime_icon_bitmap.height);
            cpu.stride = cpu.width * 4u;
            cpu.shared_pixels_pbgra = primary->runtime_icon_bitmap.premultiplied_bgra.SharedPtr();
            return ctx_.texturePool->PutTextureFromPixels(
                key, cpu, core::TextureCacheTier::Pinned, false);
        }
        return nullptr;
    };

    // Respond immediately if a running app dynamically updated its window icon
    if (group.has_dynamic_runtime_icon) {
        if (ID2D1Bitmap1* dyn_bmp = resolve_runtime_fallback()) {
            return dyn_bmp;
        }
    }

    const bool is_file_manager_group =
        (group.aumid == kFileManagerAumid) ||
        (group.pinned_item.aumid == kFileManagerAumid) ||
        (group.pinned_item.id == "builtin-filemgr");
    const bool is_control_panel_group = IsControlPanelGroup(group);
    const bool is_settings_group = IsSettingsGroup(group);
    const bool skip_stale_control_panel_cache =
        is_control_panel_group && IsExplorerBinaryTarget(group.pinned_item.target);

    // 1. Pinned item pre-baked PNG icon cache (cache/icons/{id}.png)
    if (!is_file_manager_group && !skip_stale_control_panel_cache &&
        group.is_pinned && ctx_.pinnedMgr && !group.pinned_item.icon_cache.empty()) {
        const std::filesystem::path cached_png =
            ctx_.pinnedMgr->ResolveCachedIconFullPath(group.pinned_item);
        if (!cached_png.empty()) {
            const uint64_t key = core::TextureResourcePool::ComputeTextureKey(
                cached_png.wstring(), target_px);
            bind_tracked_icon_key(key, false);
            if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
                return existing;
            }
            const std::string key_copy = group.group_key;
            if (ID2D1Bitmap1* loaded = ctx_.texturePool->RequestFileTextureAsync(
                    key,
                    cached_png,
                    target_px,
                    target_px,
                    core::TextureCacheTier::Pinned,
                    [this, key_copy](uint64_t, ID2D1Bitmap1*) { InvalidateSlotByKey(key_copy); })) {
                return loaded;
            }
            if (ID2D1Bitmap1* rt_fallback = resolve_runtime_fallback()) {
                return rt_fallback;
            }
        }
    }

    // 2. High-DPI IconExtractionPipeline (EXE / .lnk / UWP AUMID) into Pinned Pool
    if (ctx_.iconPipeline &&
        (!group.exe_or_target_path.empty() || !group.aumid.empty() ||
         is_file_manager_group || is_control_panel_group || is_settings_group)) {
        shell_view::IconExtractionRequest req{};
        if (is_file_manager_group) {
            wchar_t win_dir[MAX_PATH]{};
            const UINT len = ::GetWindowsDirectoryW(win_dir, MAX_PATH);
            req.path_or_aumid = (len > 0 && len < MAX_PATH)
                                    ? (std::wstring(win_dir, len) + L"\\explorer.exe")
                                    : L"C:\\Windows\\explorer.exe";
            req.is_uwp_aumid = false;
        } else if (is_control_panel_group) {
            req.path_or_aumid = std::wstring(shell_view::kVirtualPathControlPanel);
            req.is_uwp_aumid = false;
        } else if (is_settings_group) {
            req.path_or_aumid = kSettingsAumid;
            req.is_uwp_aumid = false;
        } else {
            req.path_or_aumid = !group.aumid.empty() && group.is_uwp
                                    ? group.aumid
                                    : group.exe_or_target_path;
            req.is_uwp_aumid = group.is_uwp && !group.aumid.empty();
        }
        req.target_size_px = target_px;
        req.allow_content_thumbnail = false;

        if (!req.path_or_aumid.empty()) {
            const uint64_t pipe_key = ctx_.iconPipeline->ComputeRequestKey(req);
            bind_tracked_icon_key(pipe_key, !group.is_pinned);
            const std::string key_copy = group.group_key;
            if (ID2D1Bitmap1* loaded = ctx_.iconPipeline->RequestIconAsync(
                    req,
                    core::TextureCacheTier::Pinned,
                    [this, key_copy](uint64_t, ID2D1Bitmap1*) { InvalidateSlotByKey(key_copy); })) {
                return loaded;
            }
        }
    }

    // 3. Fallback to runtime window HICON bitmap while async extraction completes or if unavailable
    return resolve_runtime_fallback();
}

ID2D1Bitmap1* AppButtonsStripView::ResolveGroupOverlayBitmap(
    const TaskbarAppGroup& group,
    SlotVisualState& vis_state) {
    if (!ctx_.texturePool || !group.active_overlay_bitmap.IsValid()) {
        return nullptr;
    }

    const uint64_t key = group.active_overlay_bitmap.pixel_hash ^ 0x4F56524C4159ULL;
    vis_state.cached_overlay_key = key;
    if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
        return existing;
    }

    core::CpuBitmapData cpu{};
    cpu.width = static_cast<uint32_t>(group.active_overlay_bitmap.width);
    cpu.height = static_cast<uint32_t>(group.active_overlay_bitmap.height);
    cpu.stride = cpu.width * 4u;
    cpu.shared_pixels_pbgra = group.active_overlay_bitmap.premultiplied_bgra.SharedPtr();
    return ctx_.texturePool->PutTextureFromPixels(
        key, cpu, core::TextureCacheTier::DynamicLru, false);
}

// ============================================================================
// Rendering (Start Button, Multi-Instance Indicator, Progress Bar, Overlay & Pill)
// ============================================================================

void AppButtonsStripView::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    RectF local_clip{};
    if (has_clip) {
        const PointF tl = WindowToLocal(ctx.clip_rect_dip.TopLeft());
        const PointF br = WindowToLocal(PointF{ctx.clip_rect_dip.right, ctx.clip_rect_dip.bottom});
        local_clip = RectF{tl.x, tl.y, br.x, br.y};
    }

    if (!has_clip || start_button_rect_dip_.Intersects(local_clip)) {
        DrawStartButton(ctx);
    }

    if (show_task_view_button_ && !task_view_button_rect_dip_.IsEmpty() &&
        (!has_clip || task_view_button_rect_dip_.Intersects(local_clip))) {
        DrawTaskViewButton(ctx);
    }

    if (groups_.empty() || app_strip_clip_rect_dip_.IsEmpty()) {
        return;
    }

    if (!has_clip || app_strip_clip_rect_dip_.Intersects(local_clip)) {
        core::PushPixelSnappedClip(ctx.dc, app_strip_clip_rect_dip_, ctx.scale_factor);

        for (size_t i = 0; i < groups_.size(); ++i) {
            if (is_reordering_ && i == reorder_current_index_) {
                continue; // Draw dragged button on top after the loop
            }
            const RectF btn_rc = GetSlotViewportLocalRect(i);
            if (btn_rc.right < app_strip_clip_rect_dip_.left ||
                btn_rc.left > app_strip_clip_rect_dip_.right) {
                continue;
            }
            if (has_clip && !btn_rc.Intersects(local_clip)) {
                continue;
            }
            DrawAppSlotButton(ctx, i, groups_[i], btn_rc);
        }

        if (is_reordering_ && reorder_current_index_ < groups_.size()) {
            const RectF dragged_rc = GetSlotViewportLocalRect(reorder_current_index_);
            if (!has_clip || dragged_rc.Intersects(local_clip)) {
                DrawAppSlotButton(
                    ctx, reorder_current_index_, groups_[reorder_current_index_], dragged_rc);
            }
        }

        ctx.dc->PopAxisAlignedClip();
    }

    if (max_scroll_offset_x_dip_ > 0.5f) {
        DrawOverflowIndicators(ctx);
    }
}

ID2D1PathGeometry* AppButtonsStripView::ResolveBookPageBorderGeometry(
    ID2D1Factory* d2d_factory,
    float width_dip,
    float height_dip,
    float step_dip,
    float stroke_dip) {
    if (d2d_factory == nullptr || width_dip <= step_dip + stroke_dip * 2.0f ||
        height_dip <= stroke_dip * 2.0f) {
        return nullptr;
    }

    auto approx_eq = [](float a, float b) noexcept {
        return std::abs(a - b) < 0.005f;
    };

    for (const auto& entry : book_page_geometries_) {
        if (entry.border_geometry &&
            approx_eq(entry.width_dip, width_dip) &&
            approx_eq(entry.height_dip, height_dip) &&
            approx_eq(entry.step_dip, step_dip) &&
            approx_eq(entry.stroke_dip, stroke_dip)) {
            return entry.border_geometry.Get();
        }
    }

    constexpr float kOuterRadiusDip = 6.0f;
    const float inner_radius_dip = (std::max)(0.0f, kOuterRadiusDip - stroke_dip);

    auto make_border_ring = [&](float right_dip) -> Microsoft::WRL::ComPtr<ID2D1PathGeometry> {
        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> outer_rr;
        if (FAILED(d2d_factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(
                    D2D1::RectF(0.0f, 0.0f, right_dip, height_dip),
                    kOuterRadiusDip,
                    kOuterRadiusDip),
                &outer_rr)) ||
            !outer_rr) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> inner_rr;
        if (FAILED(d2d_factory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        stroke_dip,
                        stroke_dip,
                        right_dip - stroke_dip,
                        height_dip - stroke_dip),
                    inner_radius_dip,
                    inner_radius_dip),
                &inner_rr)) ||
            !inner_rr) {
            return nullptr;
        }

        Microsoft::WRL::ComPtr<ID2D1PathGeometry> ring;
        if (FAILED(d2d_factory->CreatePathGeometry(&ring)) || !ring) {
            return nullptr;
        }
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(ring->Open(&sink)) || !sink) {
            return nullptr;
        }
        sink->SetFillMode(D2D1_FILL_MODE_WINDING);
        const HRESULT hr = outer_rr->CombineWithGeometry(
            inner_rr.Get(),
            D2D1_COMBINE_MODE_EXCLUDE,
            nullptr,
            sink.Get());
        if (FAILED(sink->Close()) || FAILED(hr)) {
            return nullptr;
        }
        return ring;
    };

    const auto outer_ring = make_border_ring(width_dip);
    const auto front_ring = make_border_ring(width_dip - step_dip);
    if (!outer_ring || !front_ring) {
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> combined;
    if (FAILED(d2d_factory->CreatePathGeometry(&combined)) || !combined) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> union_sink;
    if (FAILED(combined->Open(&union_sink)) || !union_sink) {
        return nullptr;
    }
    union_sink->SetFillMode(D2D1_FILL_MODE_WINDING);
    const HRESULT uhr = outer_ring->CombineWithGeometry(
        front_ring.Get(),
        D2D1_COMBINE_MODE_UNION,
        nullptr,
        union_sink.Get());
    if (FAILED(union_sink->Close()) || FAILED(uhr)) {
        return nullptr;
    }

    auto& slot = book_page_geometries_[next_book_geom_slot_ % book_page_geometries_.size()];
    ++next_book_geom_slot_;
    slot.width_dip = width_dip;
    slot.height_dip = height_dip;
    slot.step_dip = step_dip;
    slot.stroke_dip = stroke_dip;
    slot.border_geometry = std::move(combined);
    return slot.border_geometry.Get();
}

void AppButtonsStripView::DrawStartButton(const ui::PaintContext& ctx) {
    const RectF rc = ui::LayoutEngine::SnapRectToPixels(start_button_rect_dip_, ctx.dpi);
    const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f);

    if (start_pressed_) {
        if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::PressedOverlay)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    } else if (start_hovered_ || start_menu_visible_ || external_drag_on_start_) {
        if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    }

    const float press_scale = start_pressed_ ? 0.90f : 1.0f;
    const float icon_size = kStartIconSizeDip * press_scale;
    const bool brighten = start_hovered_ || start_menu_visible_ || external_drag_on_start_;

    ctx.brushes->DrawWindowsStartLogoShaded(ctx.dc, rc, icon_size, brighten);
}

void AppButtonsStripView::DrawTaskViewButton(const ui::PaintContext& ctx) {
    if (!show_task_view_button_ || task_view_button_rect_dip_.IsEmpty()) {
        return;
    }
    const RectF rc = ui::LayoutEngine::SnapRectToPixels(task_view_button_rect_dip_, ctx.dpi);
    const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f);

    if (task_view_pressed_) {
        if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::PressedOverlay)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    } else if (task_view_hovered_ || task_view_visible_) {
        if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
            ctx.dc->FillRoundedRectangle(rrect, br);
        }
    }

    const float press_scale = task_view_pressed_ ? 0.90f : 1.0f;
    const float icon_size = kStartIconSizeDip * press_scale;
    const bool active_or_hovered = task_view_hovered_ || task_view_visible_;

    ctx.brushes->DrawWin11TaskViewIcon(ctx.dc, rc, icon_size, active_or_hovered);
}

void AppButtonsStripView::DrawAppSlotButton(
    const ui::PaintContext& ctx,
    size_t index,
    const TaskbarAppGroup& group,
    const RectF& btn_rect_dip) {
    auto& vis = visual_states_[group.group_key];
    const RectF rc = ui::LayoutEngine::SnapRectToPixels(btn_rect_dip, ctx.dpi);

    const bool is_hovered =
        (hovered_slot_index_.has_value() && *hovered_slot_index_ == index) ||
        (external_drag_slot_index_.has_value() && *external_drag_slot_index_ == index);
    const bool is_pressed =
        (pressed_slot_index_.has_value() && *pressed_slot_index_ == index);
    const bool is_multi_instance = (group.GetInstanceCount() >= 2);
    const bool show_multi_indicator =
        is_multi_instance && (is_hovered || group.has_active_window);

    const float scale = (ctx.scale_factor > 0.0f) ? ctx.scale_factor : 1.0f;
    const float px = 1.0f / scale;
    const int32_t stroke_px = (std::max)(1, static_cast<int32_t>(std::lround(0.85f * scale)));
    const int32_t gap_px = (std::max)(2, static_cast<int32_t>(std::lround(2.0f * scale)));
    const float stroke_dip = static_cast<float>(stroke_px) * px;
    const float step_dip = static_cast<float>(stroke_px + gap_px) * px;
    const bool can_draw_book_page =
        show_multi_indicator && (rc.Width() - step_dip) >= kAppIconSizeDip;

    // 1. Primary button plate (outer bounds `rc` kept 100% unchanged; when multi-instance is
    //    hovered/focused, split fill into front page + recessed right under-page crescent)
    const D2D1_ROUNDED_RECT main_rrect = D2D1::RoundedRect(
        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, 6.0f);

    auto fill_plate_with_optional_page = [&](const ColorRgba& base_col) {
        if (base_col.a <= 0.001f) {
            return;
        }
        if (!can_draw_book_page) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(base_col)) {
                ctx.dc->FillRoundedRectangle(main_rrect, br);
            }
            return;
        }

        // Under-page crescent receives 45% alpha; front page adds exact Porter-Duff delta
        // so [rc.left .. rc.right - step_dip] blends to exact `base_col.a` with zero left/top/bottom seam.
        ColorRgba under_col = base_col;
        under_col.a = base_col.a * 0.45f;
        ColorRgba front_delta_col = base_col;
        front_delta_col.a =
            (base_col.a - under_col.a) / (std::max)(0.001f, 1.0f - under_col.a);

        if (auto* under_br = ctx.brushes->GetOrCreateSolidBrush(under_col)) {
            ctx.dc->FillRoundedRectangle(main_rrect, under_br);
        }
        const D2D1_ROUNDED_RECT front_rrect = D2D1::RoundedRect(
            D2D1::RectF(rc.left, rc.top, rc.right - step_dip, rc.bottom), 6.0f, 6.0f);
        if (auto* front_br = ctx.brushes->GetOrCreateSolidBrush(front_delta_col)) {
            ctx.dc->FillRoundedRectangle(front_rrect, front_br);
        }
    };

    if (group.has_flashing_window) {
        ColorRgba flash_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Warning);
        flash_col.a = 0.42f;
        fill_plate_with_optional_page(flash_col);
    } else if (is_pressed) {
        if (can_draw_book_page) {
            fill_plate_with_optional_page(
                ctx.brushes->GetBrushColor(core::ThemeBrushRole::PressedOverlay));
        } else if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::PressedOverlay)) {
            ctx.dc->FillRoundedRectangle(main_rrect, br);
        }
    } else if (is_hovered || group.has_active_window) {
        if (can_draw_book_page) {
            fill_plate_with_optional_page(
                ctx.brushes->GetBrushColor(core::ThemeBrushRole::HoverOverlay));
        } else if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::HoverOverlay)) {
            ctx.dc->FillRoundedRectangle(main_rrect, br);
        }
    }

    // 2. Crisp inner border & Win11 book-page right-side layered edge (cached union ring geometry)
    if (can_draw_book_page) {
        ID2D1Factory* d2d_factory =
            ctx_.renderEngine ? ctx_.renderEngine->GetD2DFactory() : nullptr;
        if (d2d_factory == nullptr && ctx.dc != nullptr) {
            ctx.dc->GetFactory(&d2d_factory);
            if (d2d_factory != nullptr) {
                d2d_factory->Release(); // ctx.dc retains the factory lifetime
            }
        }
        if (ID2D1PathGeometry* book_geom = ResolveBookPageBorderGeometry(
                d2d_factory, rc.Width(), rc.Height(), step_dip, stroke_dip)) {
            ID2D1SolidColorBrush* border_br = nullptr;
            if (!is_pressed && group.has_active_window) {
                border_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle);
            } else {
                ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
                border_col.a *= is_pressed ? 0.65f : 0.85f;
                border_br = ctx.brushes->GetOrCreateSolidBrush(border_col);
            }
            if (border_br != nullptr) {
                D2D1_MATRIX_3X2_F saved_transform{};
                ctx.dc->GetTransform(&saved_transform);
                ctx.dc->SetTransform(
                    D2D1::Matrix3x2F::Translation(rc.left, rc.top) * saved_transform);
                ctx.dc->FillGeometry(book_geom, border_br);
                ctx.dc->SetTransform(saved_transform);
            }
        }
    } else if (!is_pressed && !group.has_flashing_window && group.has_active_window &&
               rc.Width() > 2.0f && rc.Height() > 2.0f) {
        if (auto* border_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
            const float half_stroke = 0.5f * stroke_dip;
            const D2D1_ROUNDED_RECT border_rrect = D2D1::RoundedRect(
                D2D1::RectF(
                    rc.left + half_stroke,
                    rc.top + half_stroke,
                    rc.right - half_stroke,
                    rc.bottom - half_stroke),
                (std::max)(0.0f, 6.0f - half_stroke),
                (std::max)(0.0f, 6.0f - half_stroke));
            ctx.dc->DrawRoundedRectangle(border_rrect, border_br, stroke_dip);
        }
    }

    if (vis.launch_pulse_progress > 0.01f) {
        ColorRgba pulse_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
        pulse_col.a = 0.30f * vis.launch_pulse_progress;
        if (auto* pulse_br = ctx.brushes->GetOrCreateSolidBrush(pulse_col)) {
            ctx.dc->FillRoundedRectangle(main_rrect, pulse_br);
        }
    }

    // 3. Application Icon (pixel-snapped 24 DIP Fluent icon with subtle press/pulse bounce)
    const float icon_scale = is_pressed ? 0.88f : (1.0f - 0.08f * vis.launch_pulse_progress);
    const bool icon_animating = is_pressed || (vis.launch_pulse_progress > 0.01f);
    const float draw_icon_size = kAppIconSizeDip * icon_scale;
    const PointF center = rc.Center();
    RectF icon_rc = RectF::FromXYWH(
        center.x - draw_icon_size * 0.5f,
        center.y - draw_icon_size * 0.5f - 1.0f,
        draw_icon_size,
        draw_icon_size);
    const int32_t exact_icon_px = (std::max)(16, DipToPhysical(kAppIconSizeDip, ctx.dpi));
    if (!icon_animating) {
        icon_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi);
    }

    ID2D1Bitmap1* icon_bmp = ResolveGroupIconBitmap(group, vis, ctx.dpi);
    if (icon_bmp != nullptr) {
        const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
        const bool exact_1to1 =
            !icon_animating &&
            bmp_px.width == static_cast<uint32_t>(exact_icon_px) &&
            bmp_px.height == static_cast<uint32_t>(exact_icon_px);
        ctx.dc->DrawBitmap(
            icon_bmp,
            D2D1::RectF(icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom),
            1.0f,
            exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                       : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    } else {
        const bool is_folder_like =
            (group.pinned_item.type == "folder" || group.aumid == kFileManagerAumid);
        const bool is_settings_like = IsSettingsGroup(group);
        const core::FluentIconGlyph fallback =
            is_settings_like
                ? core::FluentIconGlyph::Settings
                : (is_folder_like ? core::FluentIconGlyph::Folder : core::FluentIconGlyph::AppWindow);
        const core::ThemeBrushRole fallback_role =
            is_folder_like ? core::ThemeBrushRole::Warning : core::ThemeBrushRole::TextPrimary;
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            fallback,
            icon_rc,
            fallback_role,
            draw_icon_size * 0.85f);
    }

    // 4. ITaskbarList3 Overlay Icon Badge at bottom-right of app icon
    if (ID2D1Bitmap1* overlay_bmp = ResolveGroupOverlayBitmap(group, vis)) {
        constexpr float kOverlaySizeDip = 12.0f;
        const RectF overlay_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
            RectF::FromXYWH(
                icon_rc.right - kOverlaySizeDip + 2.0f,
                icon_rc.bottom - kOverlaySizeDip + 2.0f,
                kOverlaySizeDip,
                kOverlaySizeDip),
            ctx.dpi);
        const D2D1_SIZE_U overlay_px = overlay_bmp->GetPixelSize();
        const uint32_t dest_w_px = static_cast<uint32_t>((std::max)(1, DipToPhysical(overlay_rc.Width(), ctx.dpi)));
        const uint32_t dest_h_px = static_cast<uint32_t>((std::max)(1, DipToPhysical(overlay_rc.Height(), ctx.dpi)));
        const bool overlay_1to1 = (overlay_px.width == dest_w_px && overlay_px.height == dest_h_px);
        ctx.dc->DrawBitmap(
            overlay_bmp,
            D2D1::RectF(overlay_rc.left, overlay_rc.top, overlay_rc.right, overlay_rc.bottom),
            1.0f,
            overlay_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                         : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    }

    // 5. ITaskbarList3 Progress Bar
    if (group.aggregate_progress_state != os::TaskbarProgressState::NoProgress) {
        const float track_left = rc.left + 4.0f;
        const float track_right = rc.right - 4.0f;
        const float track_width = (std::max)(0.0f, track_right - track_left);
        const float track_top = rc.bottom - 5.0f;
        const float track_bottom = rc.bottom - 2.0f;

        core::ThemeBrushRole progress_role = core::ThemeBrushRole::Success;
        if (group.aggregate_progress_state == os::TaskbarProgressState::Paused) {
            progress_role = core::ThemeBrushRole::Warning;
        } else if (group.aggregate_progress_state == os::TaskbarProgressState::Error) {
            progress_role = core::ThemeBrushRole::Danger;
        } else if (group.aggregate_progress_state == os::TaskbarProgressState::Indeterminate) {
            progress_role = core::ThemeBrushRole::Accent;
        }

        if (group.aggregate_progress_state == os::TaskbarProgressState::Indeterminate) {
            const float seg_w = track_width * 0.40f;
            const float seg_x = track_left + (track_width - seg_w) * indeterminate_phase_;
            const D2D1_ROUNDED_RECT seg_rr = D2D1::RoundedRect(
                D2D1::RectF(seg_x, track_top, seg_x + seg_w, track_bottom), 1.5f, 1.5f);
            if (auto* br = ctx.brushes->GetBrush(progress_role)) {
                ctx.dc->FillRoundedRectangle(seg_rr, br);
            }
        } else {
            const float fill_w = track_width * std::clamp(group.aggregate_progress_ratio, 0.05f, 1.0f);
            const D2D1_ROUNDED_RECT fill_rr = D2D1::RoundedRect(
                D2D1::RectF(track_left, track_top, track_left + fill_w, track_bottom), 1.5f, 1.5f);
            if (auto* br = ctx.brushes->GetBrush(progress_role)) {
                ctx.dc->FillRoundedRectangle(fill_rr, br);
            }
        }
        return;
    }

    // 6. Bottom Pill Indicator Bar (6 DIP background running -> 16 DIP foreground active)
    const float pill_w = vis.pill_width_dip > 0.1f
                             ? vis.pill_width_dip
                             : (group.has_active_window
                                    ? kPillActiveWidthDip
                                    : (group.IsRunning() ? kPillIdleWidthDip : 0.0f));
    if (pill_w > 0.5f) {
        const float pill_x = center.x - pill_w * 0.5f;
        const float pill_y = ui::LayoutEngine::SnapDipToPixel(
            rc.bottom - kPillHeightDip - 1.0f, ctx.dpi);
        const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
            D2D1::RectF(pill_x, pill_y, pill_x + pill_w, pill_y + kPillHeightDip),
            kPillHeightDip * 0.5f,
            kPillHeightDip * 0.5f);

        const core::ThemeBrushRole pill_role =
            group.has_flashing_window
                ? core::ThemeBrushRole::Warning
                : (group.has_active_window
                       ? core::ThemeBrushRole::Accent
                       : core::ThemeBrushRole::TextSecondary);
        if (auto* pill_br = ctx.brushes->GetBrush(pill_role)) {
            ctx.dc->FillRoundedRectangle(pill_rr, pill_br);
        }
    }
}

void AppButtonsStripView::DrawOverflowIndicators(const ui::PaintContext& ctx) {
    if (max_scroll_offset_x_dip_ <= 0.5f) {
        return;
    }

    // Subtle chevron hints when horizontal wheel paging is active
    if (scroll_offset_x_dip_ > 1.0f) {
        const RectF left_hint_rc{
            app_strip_clip_rect_dip_.left,
            0.0f,
            app_strip_clip_rect_dip_.left + 14.0f,
            app_strip_clip_rect_dip_.Height(),
        };
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::ChevronLeft,
            left_hint_rc,
            core::ThemeBrushRole::TextSecondary,
            10.0f);
    }

    if (scroll_offset_x_dip_ + 1.0f < max_scroll_offset_x_dip_) {
        const RectF right_hint_rc{
            app_strip_clip_rect_dip_.right - 14.0f,
            0.0f,
            app_strip_clip_rect_dip_.right,
            app_strip_clip_rect_dip_.Height(),
        };
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::ChevronRight,
            right_hint_rc,
            core::ThemeBrushRole::TextSecondary,
            10.0f);
    }
}

} // namespace liteshell::modules::taskbar
