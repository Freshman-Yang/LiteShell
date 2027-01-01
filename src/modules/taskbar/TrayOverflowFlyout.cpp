#include "TrayOverflowFlyout.h"

#include "core/config/ThemeManager.h"
#include "os/services/DefenderSecurityService.h"
#include "os/system/UiAccessClient.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules::taskbar {

namespace {

inline constexpr wchar_t kTrayOverflowWindowClass[] = L"LiteShell_TrayOverflowFlyoutWnd";
inline constexpr UINT_PTR kTimerIdThrottleRefresh = 0x3101;
inline constexpr UINT_PTR kTimerIdOutsideWatch = 0x3102;
inline constexpr GUID kHotPlugTrayGuid = {
    0x7820AE78, 0x23E3, 0x4229, {0x82, 0xC1, 0xE4, 0x1C, 0xB6, 0x7D, 0x5B, 0x9C}};

[[nodiscard]] bool IsHotPlugTrayEntry(const os::TrayIconEntry& entry) noexcept {
    if (!entry.has_guid && !entry.key.use_guid) {
        return false;
    }
    const GUID& g = entry.has_guid ? entry.guid : entry.key.guid;
    return std::memcmp(&g, &kHotPlugTrayGuid, sizeof(GUID)) == 0;
}

[[nodiscard]] os::TrayIconEntry CloneOverflowEntrySnapshot(const os::TrayIconEntry& src) {
    os::TrayIconEntry copy{};
    copy.key = src.key;
    copy.hwnd = src.hwnd;
    copy.uid = src.uid;
    copy.callback_message = src.callback_message;
    copy.version = src.version;
    copy.state = src.state;
    copy.guid = src.guid;
    copy.has_guid = src.has_guid;
    copy.exe_path = src.exe_path;
    copy.tooltip = src.tooltip;
    copy.icon_bitmap = src.icon_bitmap;
    copy.last_update_tick_ms = src.last_update_tick_ms;
    return copy;
}

[[nodiscard]] std::wstring TrimOverflowTip(std::wstring_view raw) {
    while (!raw.empty() &&
           (raw.front() == L' ' || raw.front() == L'\t' ||
            raw.front() == L'\r' || raw.front() == L'\n')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() &&
           (raw.back() == L' ' || raw.back() == L'\t' ||
            raw.back() == L'\r' || raw.back() == L'\n')) {
        raw.remove_suffix(1);
    }
    return std::wstring(raw);
}

} // namespace

// ============================================================================
// Internal Grid Widget for TrayOverflowFlyout
// ============================================================================

class TrayOverflowFlyout::OverflowGridWidget final : public ui::Widget {
public:
    explicit OverflowGridWidget(TrayOverflowFlyout* owner) : owner_(owner) {
        SetId("tray.overflow_grid");
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || !owner_) {
            return;
        }

        const RectF local = GetLocalBounds();

        // 1. Frosted rounded flyout background + subtle 1px border (or Accent glow on unpin-drop)
        float corner_radius = 8.0f;
        ColorRgba bg_color = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BgElevated);
        if (owner_->ctx_.themeManager) {
            const auto theme = owner_->ctx_.themeManager->GetResolvedTheme();
            corner_radius = theme.corner_radius_dip;
            bg_color = core::ThemeManager::ResolveWindowSurfaceTint(
                theme,
                core::ShellSurfaceKind::Flyout,
                owner_->backdrop_active_,
                /*elevated_flyout=*/false);
        } else {
            bg_color.a = owner_->backdrop_active_ ? 0.38f : 0.94f;
        }
        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_color)) {
            const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                corner_radius,
                corner_radius);
            ctx.dc->FillRoundedRectangle(outer_rr, bg_br);
        }

        const float px_half = 0.5f / ctx.scale_factor;
        const float px_stroke = 1.0f / ctx.scale_factor;
        const bool unpin_glow = owner_->external_unpin_highlight_;
        if (auto* border_br = ctx.brushes->GetBrush(
                unpin_glow ? core::ThemeBrushRole::Accent
                           : core::ThemeBrushRole::BorderSubtle)) {
            const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
                D2D1::RectF(
                    px_half,
                    px_half,
                    local.Width() - px_half,
                    local.Height() - px_half),
                corner_radius,
                corner_radius);
            ctx.dc->DrawRoundedRectangle(border_rr, border_br, unpin_glow ? 1.5f : px_stroke);
        }

        if (owner_->visible_entries_.empty()) {
            const std::wstring_view empty_hint = TrZhEn(L"拖放至此取消固定", L"Drop here to unpin");
            if (auto layout = ctx.brushes->CreateTextLayout(
                    empty_hint,
                    core::TextFormatRole::Caption,
                    local.Width() - 12.0f,
                    local.Height(),
                    false)) {
                layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (auto* br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(6.0f, 0.0f), layout.Get(), br);
                }
            }
            return;
        }

        // 2. Render each visible tray icon cell (clipped to inner viewport + crisp High-DPI cubic filtering)
        const RectF content_clip = GetContentClipRectDip();
        const bool has_clip = !content_clip.IsEmpty();
        if (has_clip) {
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(
                    content_clip.left,
                    content_clip.top,
                    content_clip.right,
                    content_clip.bottom),
                D2D1_ANTIALIAS_MODE_ALIASED);
        }

        for (size_t i = 0; i < owner_->visible_entries_.size(); ++i) {
            const RectF raw_cell = owner_->GetCellLocalRectDip(i);
            if (has_clip &&
                (raw_cell.bottom <= content_clip.top || raw_cell.top >= content_clip.bottom)) {
                continue;
            }
            const RectF cell_rc = ui::LayoutEngine::SnapRectToPixels(raw_cell, ctx.dpi);
            const bool is_hovered =
                (owner_->hovered_index_.has_value() && *owner_->hovered_index_ == i);
            const bool is_pressed =
                (owner_->pressed_index_.has_value() && *owner_->pressed_index_ == i);
            const bool being_dragged = (owner_->is_dragging_icon_ && is_pressed);

            if (being_dragged) {
                ColorRgba drag_fill = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                drag_fill.a = 0.16f;
                if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(drag_fill)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(cell_rc.left, cell_rc.top, cell_rc.right, cell_rc.bottom),
                            kCellCornerRadiusDip,
                            kCellCornerRadiusDip),
                        fill_br);
                }
                if (auto* acc_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                    ctx.dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(cell_rc.left + 1.0f, cell_rc.top + 1.0f, cell_rc.right - 1.0f, cell_rc.bottom - 1.0f),
                            kCellCornerRadiusDip,
                            kCellCornerRadiusDip),
                        acc_br,
                        1.0f);
                }
            } else if (is_hovered || is_pressed) {
                if (auto* plate_br = ctx.brushes->GetBrush(
                        is_pressed ? core::ThemeBrushRole::PressedOverlay
                                   : core::ThemeBrushRole::HoverOverlay)) {
                    const D2D1_ROUNDED_RECT cell_rr = D2D1::RoundedRect(
                        D2D1::RectF(cell_rc.left, cell_rc.top, cell_rc.right, cell_rc.bottom),
                        kCellCornerRadiusDip,
                        kCellCornerRadiusDip);
                    ctx.dc->FillRoundedRectangle(cell_rr, plate_br);
                }
            }

            const auto& entry = owner_->visible_entries_[i];
            const RectF icon_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                RectF::FromXYWH(
                    cell_rc.Center().x - kIconSizeDip * 0.5f,
                    cell_rc.Center().y - kIconSizeDip * 0.5f,
                    kIconSizeDip,
                    kIconSizeDip),
                ctx.dpi);
            const D2D1_RECT_F icon_dest = D2D1::RectF(
                icon_rc.left,
                icon_rc.top,
                icon_rc.right,
                icon_rc.bottom);
            const float icon_alpha = being_dragged ? 0.35f : 1.0f;

            if (ID2D1Bitmap1* bmp = owner_->ResolveTrayEntryBitmap(entry)) {
                const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
                const uint32_t dest_w_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Width(), ctx.dpi)));
                const uint32_t dest_h_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(icon_rc.Height(), ctx.dpi)));
                const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
                ctx.dc->DrawBitmap(
                    bmp,
                    icon_dest,
                    icon_alpha,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::AppWindow,
                    icon_rc,
                    core::ThemeBrushRole::TextSecondary,
                    16.0f);
            }
        }

        if (has_clip) {
            ctx.dc->PopAxisAlignedClip();
        }

        if (HasScrollbar()) {
            scrollbar_.Paint(
                ctx,
                GetScrollbarTrackRect(),
                owner_->content_height_dip_,
                owner_->viewport_height_dip_,
                owner_->scroll_offset_y_dip_,
                local.Width(),
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                20.0f);
        }
    }

    void ResetScrollbar() noexcept {
        scrollbar_.Reset();
        smooth_scroll_.Cancel(GetHost(), 0.0f);
        pointer_inside_ = false;
    }

    void UpdateScrollBounds() noexcept {
        if (owner_ != nullptr) {
            smooth_scroll_.UpdateBounds(
                GetHost(),
                owner_->scroll_offset_y_dip_,
                owner_->max_scroll_y_dip_);
        }
    }

    [[nodiscard]] bool IsDraggingScrollbar() const noexcept {
        return scrollbar_.dragging;
    }

    [[nodiscard]] bool HasScrollbar() const noexcept {
        return owner_ != nullptr && owner_->max_scroll_y_dip_ > 0.5f;
    }

    [[nodiscard]] RectF GetContentClipRectDip() const noexcept {
        const RectF local = GetLocalBounds();
        const float top = kViewportClipInsetDip;
        const float bottom = (std::max)(top, local.Height() - kViewportClipInsetDip);
        return RectF{0.0f, top, local.Width(), bottom};
    }

    [[nodiscard]] RectF GetScrollbarTrackRect() const noexcept {
        const RectF local = GetLocalBounds();
        return ui::InlineVerticalScrollbar::MakeRightTrackRect(
            local.Width(),
            kOuterPaddingDip,
            local.Height() - kOuterPaddingDip,
            kScrollbarHitTrackWidthDip);
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }

        const RectF sb_track = GetScrollbarTrackRect();
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                sb_track,
                owner_->content_height_dip_,
                owner_->viewport_height_dip_,
                event.local_pos_dip,
                owner_->scroll_offset_y_dip_,
                &sb_changed,
                20.0f)) {
            smooth_scroll_.Cancel(GetHost(), owner_->scroll_offset_y_dip_);
            if (sb_changed) {
                Invalidate();
            }
            event.handled = true;
            return;
        }

        pointer_inside_ = true;
        last_pointer_local_pos_dip_ = event.local_pos_dip;

        // Handle drag-to-pin onto TaskbarWindow!
        if (owner_->pressed_index_.has_value() &&
            *owner_->pressed_index_ < owner_->visible_entries_.size() &&
            ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::LeftButton)) {
            const float dx = event.local_pos_dip.x - owner_->press_down_pos_dip_.x;
            const float dy = event.local_pos_dip.y - owner_->press_down_pos_dip_.y;
            if (!owner_->is_dragging_icon_ && (std::abs(dx) >= 5.0f || std::abs(dy) >= 5.0f)) {
                owner_->is_dragging_icon_ = true;
                if (owner_->hover_tooltip_cb_) {
                    owner_->hover_tooltip_cb_({});
                }
                Invalidate();
            }

            if (owner_->is_dragging_icon_) {
                POINT cursor_pt{};
                ::GetCursorPos(&cursor_pt);
                if (owner_->drag_move_cb_) {
                    owner_->drag_move_cb_(
                        owner_->visible_entries_[*owner_->pressed_index_],
                        PointI{cursor_pt.x, cursor_pt.y});
                }
                event.handled = true;
                return;
            }
        }

        const bool sb_hov_changed =
            scrollbar_.UpdateHover(HasScrollbar(), sb_track, event.local_pos_dip);
        const auto hit = scrollbar_.hovered
                             ? std::optional<size_t>{}
                             : owner_->HitTestCellIndex(event.local_pos_dip);
        if (sb_hov_changed || hit != owner_->hovered_index_) {
            owner_->hovered_index_ = hit;
            Invalidate();
        }

        const uint64_t now_ms = ::GetTickCount64();
        const bool suppress_hover =
            (owner_->last_tray_click_tick_ms_ != 0 &&
             (now_ms - owner_->last_tray_click_tick_ms_) < 600) ||
            owner_->IsTrayPopupMenuActive();

        if (!suppress_hover && hit.has_value() && *hit < owner_->visible_entries_.size()) {
            POINT screen_pt{};
            ::GetCursorPos(&screen_pt);
            os::TrayProtocolParser::DispatchMouseCallback(
                owner_->visible_entries_[*hit],
                WM_MOUSEMOVE,
                PointI{screen_pt.x, screen_pt.y});

            if (owner_->hover_tooltip_cb_) {
                const auto& entry = owner_->visible_entries_[*hit];
                std::wstring tip = TrimOverflowTip(entry.tooltip);
                if (tip.empty() && !entry.exe_path.empty()) {
                    tip = std::filesystem::path(entry.exe_path).stem().wstring();
                }
                TaskbarHoverTooltipTarget target{};
                target.text = std::move(tip);
                target.monitor = owner_->anchor_monitor_;
                const RectF cell_dip = owner_->GetCellLocalRectDip(*hit);
                const uint32_t dpi = owner_->widget_host_.GetDpi();
                const RectI win_bounds = owner_->GetWindowBounds();
                target.anchor_screen_rect = RectI::FromXYWH(
                    win_bounds.left + DipToPhysical(cell_dip.left, dpi),
                    win_bounds.top + DipToPhysical(cell_dip.top, dpi),
                    DipToPhysical(cell_dip.Width(), dpi),
                    DipToPhysical(cell_dip.Height(), dpi));
                owner_->hover_tooltip_cb_(target);
            }
        } else if (owner_->hover_tooltip_cb_) {
            owner_->hover_tooltip_cb_({});
        }
        event.handled = true;
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        pointer_inside_ = false;
        if (!owner_->is_dragging_icon_ && !scrollbar_.dragging) {
            const bool sb_was_hovered = scrollbar_.hovered;
            scrollbar_.hovered = false;
            if (sb_was_hovered || owner_->hovered_index_.has_value() ||
                owner_->pressed_index_.has_value()) {
                owner_->hovered_index_.reset();
                owner_->pressed_index_.reset();
                Invalidate();
            }
            if (owner_->hover_tooltip_cb_) {
                owner_->hover_tooltip_cb_({});
            }
        }
        event.handled = true;
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (event.button == ui::MouseButton::Left && HasScrollbar()) {
            const RectF sb_track = GetScrollbarTrackRect();
            if (scrollbar_.HandleMouseDown(
                    sb_track,
                    owner_->content_height_dip_,
                    owner_->viewport_height_dip_,
                    event.local_pos_dip,
                    owner_->scroll_offset_y_dip_,
                    20.0f)) {
                smooth_scroll_.Cancel(GetHost(), owner_->scroll_offset_y_dip_);
                owner_->hovered_index_.reset();
                owner_->pressed_index_.reset();
                owner_->is_dragging_icon_ = false;
                if (owner_->hover_tooltip_cb_) {
                    owner_->hover_tooltip_cb_({});
                }
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }

        owner_->last_tray_click_tick_ms_ = ::GetTickCount64();
        if (owner_->session_tracker_ != nullptr && owner_->session_tracker_->IsActive()) {
            const bool menu_was_active =
                owner_->session_tracker_->IsYielding() &&
                owner_->session_tracker_->IsTrayMenuOrPopupActive();
            const HWND active_popup = menu_was_active
                ? owner_->session_tracker_->GetActiveForegroundPopupHwnd()
                : nullptr;
            owner_->session_tracker_->MarkSupersededByNewTrayClick(owner_->last_tray_click_tick_ms_);
            if (menu_was_active) {
                os::TrayProtocolParser::DismissActiveTrayMenuIfAny(active_popup);
            }
        }
        if (owner_->hover_tooltip_cb_) {
            owner_->hover_tooltip_cb_({});
        }
        owner_->press_down_pos_dip_ = event.local_pos_dip;
        const auto hit = owner_->HitTestCellIndex(event.local_pos_dip);
        owner_->pressed_index_ = hit;
        owner_->is_dragging_icon_ = false;
        if (hit.has_value() && event.button == ui::MouseButton::Left) {
            CaptureMouse();
        }
        Invalidate();
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (scrollbar_.HandleMouseUp(HasScrollbar(), GetScrollbarTrackRect(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            Invalidate();
            event.handled = true;
            return;
        }
        if (event.button == ui::MouseButton::Left) {
            ReleaseMouseCapture();
        }

        const auto down_idx = owner_->pressed_index_;
        const bool was_dragging = owner_->is_dragging_icon_;
        owner_->pressed_index_.reset();
        owner_->is_dragging_icon_ = false;
        Invalidate();

        POINT screen_pt{};
        ::GetCursorPos(&screen_pt);
        const PointI pt{screen_pt.x, screen_pt.y};

        if (was_dragging) {
            if (down_idx.has_value() && *down_idx < owner_->visible_entries_.size() &&
                owner_->drag_drop_cb_) {
                const os::TrayIconEntry dragged_copy =
                    CloneOverflowEntrySnapshot(owner_->visible_entries_[*down_idx]);
                (void)owner_->drag_drop_cb_(dragged_copy, pt);
            }
            event.handled = true;
            return;
        }

        const auto hit = owner_->HitTestCellIndex(event.local_pos_dip);
        if (hit.has_value() && down_idx == hit && *hit < owner_->visible_entries_.size()) {
            const os::TrayIconEntry clicked_entry =
                CloneOverflowEntrySnapshot(owner_->visible_entries_[*hit]);

            if ((event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) &&
                os::IsDefenderAvailable() &&
                os::IsDefenderSystrayWindow(clicked_entry.hwnd) &&
                !os::IsImmersiveShellRunning()) {
                if (owner_->hover_tooltip_cb_) {
                    owner_->hover_tooltip_cb_({});
                }
                owner_->HideFlyout();
                if (owner_->ctx_.eventBus) {
                    events::RequestToggleFlyoutEvent ev{};
                    ev.target = events::FlyoutKind::SettingsDialog;
                    ev.mode = events::FlyoutToggleMode::OpenOnly;
                    ev.settingsTab = events::SettingsTargetTab::Security;
                    ev.anchorMonitor = ::MonitorFromPoint(POINT{pt.x, pt.y}, MONITOR_DEFAULTTONEAREST);
                    owner_->ctx_.eventBus->Publish(ev);
                }
                event.handled = true;
                return;
            }

            // Cache icon screen rect before dismissing so async Shell_NotifyIconGetRect still hits exact cell!
            const RectF cell_dip = owner_->GetCellLocalRectDip(*hit);
            const uint32_t dpi = owner_->widget_host_.GetDpi();
            const RectI win_bounds = owner_->GetWindowBounds();
            owner_->last_clicked_key_ = clicked_entry.key;
            owner_->last_clicked_screen_rect_ = RectI::FromXYWH(
                win_bounds.left + DipToPhysical(cell_dip.left, dpi),
                win_bounds.top + DipToPhysical(cell_dip.top, dpi),
                DipToPhysical(cell_dip.Width(), dpi),
                DipToPhysical(cell_dip.Height(), dpi));
            const uint64_t now_ms = ::GetTickCount64();
            owner_->last_clicked_tick_ms_ = now_ms;
            owner_->last_tray_click_tick_ms_ = now_ms;
            owner_->outside_mouse_was_down_ = true;

            if (owner_->hover_tooltip_cb_) {
                owner_->hover_tooltip_cb_({});
            }

            if (owner_->tray_icon_invoke_cb_) {
                owner_->tray_icon_invoke_cb_(
                    clicked_entry, event.button, /*is_double_click=*/false, pt);
            } else {
                owner_->SetZOrder(HWND_NOTOPMOST);
                owner_->z_order_demoted_ = true;
                if (event.button == ui::MouseButton::Left) {
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_LBUTTONDOWN, pt);
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_LBUTTONUP, pt);
                } else if (event.button == ui::MouseButton::Right) {
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_RBUTTONDOWN, pt);
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_RBUTTONUP, pt);
                } else if (event.button == ui::MouseButton::Middle) {
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_MBUTTONDOWN, pt);
                    os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, WM_MBUTTONUP, pt);
                }
            }
        }
        event.handled = true;
    }

    void OnMouseDoubleClick(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        const auto hit = owner_->HitTestCellIndex(event.local_pos_dip);
        if (hit.has_value() && *hit < owner_->visible_entries_.size()) {
            POINT screen_pt{};
            ::GetCursorPos(&screen_pt);
            const os::TrayIconEntry clicked_entry =
                CloneOverflowEntrySnapshot(owner_->visible_entries_[*hit]);
            if (os::IsDefenderAvailable() &&
                os::IsDefenderSystrayWindow(clicked_entry.hwnd) &&
                !os::IsImmersiveShellRunning()) {
                if (owner_->hover_tooltip_cb_) {
                    owner_->hover_tooltip_cb_({});
                }
                owner_->HideFlyout();
                if (owner_->ctx_.eventBus) {
                    events::RequestToggleFlyoutEvent ev{};
                    ev.target = events::FlyoutKind::SettingsDialog;
                    ev.mode = events::FlyoutToggleMode::OpenOnly;
                    ev.settingsTab = events::SettingsTargetTab::Security;
                    ev.anchorMonitor = ::MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST);
                    owner_->ctx_.eventBus->Publish(ev);
                }
                event.handled = true;
                return;
            }
            const RectF cell_dip = owner_->GetCellLocalRectDip(*hit);
            const uint32_t dpi = owner_->widget_host_.GetDpi();
            const RectI win_bounds = owner_->GetWindowBounds();
            owner_->last_clicked_key_ = clicked_entry.key;
            owner_->last_clicked_screen_rect_ = RectI::FromXYWH(
                win_bounds.left + DipToPhysical(cell_dip.left, dpi),
                win_bounds.top + DipToPhysical(cell_dip.top, dpi),
                DipToPhysical(cell_dip.Width(), dpi),
                DipToPhysical(cell_dip.Height(), dpi));
            const uint64_t now_ms = ::GetTickCount64();
            owner_->last_clicked_tick_ms_ = now_ms;
            owner_->last_tray_click_tick_ms_ = now_ms;
            owner_->outside_mouse_was_down_ = true;
            if (owner_->hover_tooltip_cb_) {
                owner_->hover_tooltip_cb_({});
            }
            const PointI pt{screen_pt.x, screen_pt.y};
            if (owner_->tray_icon_invoke_cb_) {
                owner_->tray_icon_invoke_cb_(
                    clicked_entry, event.button, /*is_double_click=*/true, pt);
            } else {
                const UINT msg = (event.button == ui::MouseButton::Right)
                                     ? WM_RBUTTONDBLCLK
                                     : WM_LBUTTONDBLCLK;
                if (clicked_entry.hwnd != nullptr && ::IsWindow(clicked_entry.hwnd)) {
                    DWORD target_pid = 0;
                    ::GetWindowThreadProcessId(clicked_entry.hwnd, &target_pid);
                    if (target_pid != 0) {
                        (void)::AllowSetForegroundWindow(target_pid);
                    }
                }
                owner_->SetZOrder(HWND_NOTOPMOST);
                owner_->z_order_demoted_ = true;
                os::TrayProtocolParser::DispatchMouseCallback(clicked_entry, msg, pt);
            }
        }
        event.handled = true;
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        if (!owner_ || !HasScrollbar() || event.is_horizontal_wheel) {
            return;
        }
        pointer_inside_ = true;
        last_pointer_local_pos_dip_ = event.local_pos_dip;
        const float step = kCellSizeDip + kCellGapDip;
        smooth_scroll_.HandleWheel(
            this,
            owner_->scroll_offset_y_dip_,
            owner_->max_scroll_y_dip_,
            event.wheel_delta,
            step,
            [this](float new_y) {
                if (!owner_) {
                    return;
                }
                const float clamped = std::clamp(new_y, 0.0f, owner_->max_scroll_y_dip_);
                if (std::abs(clamped - owner_->scroll_offset_y_dip_) > 0.05f) {
                    owner_->scroll_offset_y_dip_ = clamped;
                    if (pointer_inside_ && !scrollbar_.dragging) {
                        const auto hit = owner_->HitTestCellIndex(last_pointer_local_pos_dip_);
                        if (hit != owner_->hovered_index_) {
                            owner_->hovered_index_ = hit;
                            if (owner_->hover_tooltip_cb_) {
                                owner_->hover_tooltip_cb_({});
                            }
                        }
                    }
                    Invalidate();
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }

    void OnMouseCaptureLost() override {
        if (scrollbar_.dragging) {
            scrollbar_.dragging = false;
            Invalidate();
        }
    }

private:
    TrayOverflowFlyout* owner_ = nullptr;
    ui::InlineVerticalScrollbar scrollbar_;
    bool pointer_inside_ = false;
    PointF last_pointer_local_pos_dip_{};
    ui::SmoothScrollController smooth_scroll_;
};

// ============================================================================
// TrayOverflowFlyout Lifecycle & Layout
// ============================================================================

TrayOverflowFlyout::TrayOverflowFlyout() = default;

TrayOverflowFlyout::~TrayOverflowFlyout() noexcept {
    Shutdown();
}

bool TrayOverflowFlyout::Initialize(
    const ShellHostContext& ctx,
    os::TrayProtocolParser* tray_parser,
    PinnedTrayStateStore* pinned_store,
    TrayPopupSessionTracker* session_tracker) {
    ctx_ = ctx;
    tray_parser_ = tray_parser;
    pinned_store_ = pinned_store;
    session_tracker_ = session_tracker;
    widget_host_.SetInternalTooltipEnabled(false);

    if (ctx_.eventBus) {
        dismiss_all_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != events::FlyoutKind::TrayOverflow && !is_dragging_icon_) {
                    HideFlyout();
                }
            });

        flyout_vis_sub_ = ctx_.eventBus->SubscribeScoped<events::FlyoutVisibilityChangedEvent>(
            [this](const events::FlyoutVisibilityChangedEvent& ev) {
                if (ev.isVisible && ev.source != events::FlyoutKind::TrayOverflow &&
                    !is_dragging_icon_) {
                    HideFlyout();
                }
            });
    }

    return true;
}

bool TrayOverflowFlyout::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }
    if (!ctx_.renderEngine || !ctx_.brushFontCache) {
        return false;
    }

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kTrayOverflowWindowClass;
        params.window_name = L"";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
        params.bounds = RectI{0, 0, 120, 80};

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 120, 80, GetDpi())) {
            Destroy();
            return false;
        }

        if (!grid_widget_) {
            grid_widget_ = std::make_shared<OverflowGridWidget>(this);
        }
        widget_host_.SetInternalTooltipEnabled(false);
        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);
        widget_host_.SetDpi(GetDpi());
        widget_host_.SetRootWidget(grid_widget_);
        ApplyThemeAndMaterial();
    }

    return true;
}

void TrayOverflowFlyout::Shutdown() noexcept {
    HideFlyout();
    dismiss_all_sub_.Reset();
    flyout_vis_sub_.Reset();

    icon_bitmap_cache_.clear();
    visible_entries_.clear();
    grid_widget_.reset();
    widget_host_.SetRootWidget(nullptr);
    surface_.Shutdown();
    Destroy();
}

void TrayOverflowFlyout::Toggle(const RectI& chevron_screen_rect, HMONITOR monitor) {
    if (IsFlyoutOpen()) {
        HideFlyout();
    } else {
        ShowFlyout(chevron_screen_rect, monitor);
    }
}

void TrayOverflowFlyout::ShowFlyout(const RectI& chevron_screen_rect, HMONITOR monitor) {
    if (!EnsureWindowAndSurface()) {
        return;
    }

    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(
            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::TrayOverflow});
    }
    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }

    anchor_chevron_rect_ = chevron_screen_rect;
    anchor_monitor_ = (monitor != nullptr)
                          ? monitor
                          : ::MonitorFromPoint(
                                POINT{chevron_screen_rect.left, chevron_screen_rect.top},
                                MONITOR_DEFAULTTOPRIMARY);
    scroll_offset_y_dip_ = 0.0f;
    if (grid_widget_) {
        grid_widget_->ResetScrollbar();
    }

    RebuildVisibleItemsAndResize();
    if (visible_entries_.empty() && !external_unpin_highlight_) {
        HideFlyout();
        return;
    }

    ApplyThemeAndMaterial();

    is_open_ = true;
    outside_mouse_was_down_ = os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
    PaintFlyoutFrame();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    z_order_demoted_ = false;
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, 60, nullptr);

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true);
    }
}

void TrayOverflowFlyout::HideFlyout() noexcept {
    const bool was_open = is_open_;
    is_open_ = false;
    is_dragging_icon_ = false;
    external_unpin_highlight_ = false;
    hovered_index_.reset();
    pressed_index_.reset();
    scroll_offset_y_dip_ = 0.0f;
    max_scroll_y_dip_ = 0.0f;
    if (grid_widget_) {
        grid_widget_->ResetScrollbar();
    }

    if (hover_tooltip_cb_) {
        hover_tooltip_cb_({});
    }

    if (is_mouse_inside_) {
        is_mouse_inside_ = false;
        if (hover_changed_cb_) {
            hover_changed_cb_(false);
        }
    }

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdThrottleRefresh);
        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
        if (IsVisible()) {
            Hide();
        }
    }
    z_order_demoted_ = false;
    if (session_tracker_ != nullptr && session_tracker_->IsPostMenuLaunchWatch()) {
        session_tracker_->Reset();
    }
    surface_.SuspendSurfaceResources();
    pending_throttled_refresh_ = false;

    if (was_open && visibility_changed_cb_) {
        visibility_changed_cb_(false);
    }
}

void TrayOverflowFlyout::RefreshPinnedFilterAndLayout(const RectI& updated_chevron_rect) {
    if (!updated_chevron_rect.IsEmpty()) {
        anchor_chevron_rect_ = updated_chevron_rect;
    }
    if (!is_open_ || !IsValid()) {
        return;
    }
    RebuildVisibleItemsAndResize();
    if (visible_entries_.empty() && !external_unpin_highlight_ && !is_dragging_icon_) {
        HideFlyout();
        return;
    }
    PaintFlyoutFrame();
}

void TrayOverflowFlyout::SetExternalUnpinDropHighlight(bool active) {
    if (external_unpin_highlight_ != active) {
        external_unpin_highlight_ = active;
        if (is_open_ && IsValid()) {
            if (grid_widget_) {
                grid_widget_->Invalidate();
            }
            PaintFlyoutFrame();
        }
    }
}

bool TrayOverflowFlyout::ContainsScreenPoint(PointI screen_pt) const noexcept {
    if (!is_open_ || !IsValid() || !IsVisible()) {
        return false;
    }
    return GetWindowBounds().Inflate(6, 6).Contains(screen_pt);
}

void TrayOverflowFlyout::OnTrayEntryChanged(
    os::TrayChangeType /*change_type*/,
    const os::TrayIconEntry& /*entry*/) {
    if (!is_open_ || !IsValid() || is_dragging_icon_) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (now_ms - last_refresh_tick_ms_ >= kMinRedrawThrottleMs) {
        last_refresh_tick_ms_ = now_ms;
        pending_throttled_refresh_ = false;
        ::KillTimer(GetHwnd(), kTimerIdThrottleRefresh);

        RebuildVisibleItemsAndResize();
        if (visible_entries_.empty() && !external_unpin_highlight_) {
            HideFlyout();
        } else {
            PaintFlyoutFrame();
        }
    } else if (!pending_throttled_refresh_) {
        pending_throttled_refresh_ = true;
        const uint32_t remain_ms = static_cast<uint32_t>(
            kMinRedrawThrottleMs - (now_ms - last_refresh_tick_ms_));
        ::SetTimer(GetHwnd(), kTimerIdThrottleRefresh, (std::max)(16u, remain_ms), nullptr);
    }
}

void TrayOverflowFlyout::RebuildVisibleItemsAndResize() {
    visible_entries_.clear();
    if (tray_parser_) {
        tray_parser_->ReapZombieIcons();
        std::vector<os::TrayIconEntry> trailing_system_entries;
        for (const auto& item : tray_parser_->GetEntries()) {
            if (item.IsHidden()) {
                continue;
            }
            const bool is_pinned = (pinned_store_ && pinned_store_->IsEntryPinned(item));
            const bool is_inline = is_pinned && (!is_entry_inline_cb_ || is_entry_inline_cb_(item));
            if (is_inline) {
                continue;
            }
            if (IsHotPlugTrayEntry(item)) {
                trailing_system_entries.push_back(CloneOverflowEntrySnapshot(item));
            } else {
                visible_entries_.push_back(CloneOverflowEntrySnapshot(item));
            }
        }
        for (auto& sys_item : trailing_system_entries) {
            visible_entries_.push_back(std::move(sys_item));
        }
    }

    if (hovered_index_.has_value() && *hovered_index_ >= visible_entries_.size()) {
        hovered_index_.reset();
    }
    if (!is_dragging_icon_ && pressed_index_.has_value() &&
        *pressed_index_ >= visible_entries_.size()) {
        pressed_index_.reset();
    }

    if (visible_entries_.empty() && !external_unpin_highlight_) {
        return;
    }

    const int32_t count = (std::max)(1, static_cast<int32_t>(visible_entries_.size()));
    grid_cols_ = (std::min)(kMaxGridColumns, (std::max)(count, external_unpin_highlight_ ? 3 : 1));
    grid_rows_ = (std::max)(1, (count + grid_cols_ - 1) / grid_cols_);

    UpdateFlyoutWindowPlacement();
    if (grid_widget_) {
        grid_widget_->Invalidate();
    }
}

void TrayOverflowFlyout::UpdateFlyoutWindowPlacement() {
    if (!IsValid()) {
        return;
    }

    const HMONITOR mon = anchor_monitor_
                             ? anchor_monitor_
                             : ::MonitorFromPoint(
                                   POINT{anchor_chevron_rect_.Center().x, anchor_chevron_rect_.top},
                                   MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);
    widget_host_.SetDpi(dpi);

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const bool has_mon_info = (::GetMonitorInfoW(mon, &mi) != FALSE);
    const int32_t margin_px = DipToPhysical(8.0f, dpi);
    const int32_t gap_px = DipToPhysical(kFlyoutGapFromTaskbarDip, dpi);

    content_height_dip_ =
        kOuterPaddingDip * 2.0f +
        static_cast<float>(grid_rows_) * kCellSizeDip +
        static_cast<float>((std::max)(0, grid_rows_ - 1)) * kCellGapDip;

    float max_flyout_h_dip = kMaxFlyoutHeightDip;
    if (has_mon_info) {
        const int32_t mon_h_px = static_cast<int32_t>(mi.rcMonitor.bottom - mi.rcMonitor.top);
        const int32_t mon_max_px = (std::max)(40, mon_h_px - margin_px * 2);
        const int32_t avail_above_px =
            (anchor_chevron_rect_.top - gap_px) - (static_cast<int32_t>(mi.rcMonitor.top) + margin_px);
        const int32_t min_one_row_px =
            (std::max)(40, DipToPhysical(kOuterPaddingDip * 2.0f + kCellSizeDip, dpi));
        const int32_t effective_avail_px =
            (avail_above_px >= min_one_row_px) ? (std::min)(avail_above_px, mon_max_px) : mon_max_px;
        const float avail_h_dip = PhysicalToDip(effective_avail_px, dpi);
        max_flyout_h_dip = (std::min)(max_flyout_h_dip, avail_h_dip);
    }

    const float flyout_h_dip = (std::min)(content_height_dip_, (std::max)(40.0f, max_flyout_h_dip));
    viewport_height_dip_ = flyout_h_dip;
    max_scroll_y_dip_ = (std::max)(0.0f, content_height_dip_ - viewport_height_dip_);
    scroll_offset_y_dip_ = std::clamp(scroll_offset_y_dip_, 0.0f, max_scroll_y_dip_);
    if (grid_widget_) {
        grid_widget_->UpdateScrollBounds();
    }

    const float extra_right_dip = (max_scroll_y_dip_ > 0.5f) ? kScrollbarExtraRightPadDip : 0.0f;
    const float flyout_w_dip =
        kOuterPaddingDip * 2.0f +
        static_cast<float>(grid_cols_) * kCellSizeDip +
        static_cast<float>((std::max)(0, grid_cols_ - 1)) * kCellGapDip +
        extra_right_dip;

    const int32_t w_px = (std::max)(40, DipToPhysical(flyout_w_dip, dpi));
    const int32_t h_px = (std::max)(40, DipToPhysical(flyout_h_dip, dpi));

    int32_t x_px = anchor_chevron_rect_.Center().x - w_px / 2;
    int32_t y_px = anchor_chevron_rect_.top - gap_px - h_px;

    if (has_mon_info) {
        const int32_t lo_x = static_cast<int32_t>(mi.rcMonitor.left) + margin_px;
        const int32_t hi_x = static_cast<int32_t>(mi.rcMonitor.right) - w_px - margin_px;
        x_px = (hi_x >= lo_x) ? std::clamp(x_px, lo_x, hi_x) : lo_x;

        const int32_t lo_y = static_cast<int32_t>(mi.rcMonitor.top) + margin_px;
        const int32_t hi_y = static_cast<int32_t>(mi.rcMonitor.bottom) - h_px - margin_px;
        y_px = (hi_y >= lo_y) ? std::clamp(y_px, lo_y, hi_y) : lo_y;
    }

    target_bounds_px_ = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    {
        struct PlacementGuard {
            bool& flag;
            explicit PlacementGuard(bool& f) : flag(f) { flag = true; }
            ~PlacementGuard() { flag = false; }
        } guard{in_placement_update_};
        SetBounds(
            target_bounds_px_,
            SWP_NOZORDER | SWP_NOACTIVATE | (is_open_ ? SWP_SHOWWINDOW : 0));
    }
    surface_.Resize(w_px, h_px, dpi);
    widget_host_.SetDpi(dpi);

    if (grid_widget_) {
        const SizeF size_dip = surface_.GetSizeDip();
        grid_widget_->Arrange(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
        grid_widget_->Invalidate();
    }
}

RectF TrayOverflowFlyout::GetCellLocalRectDip(size_t index) const noexcept {
    const int32_t idx = static_cast<int32_t>(index);
    const int32_t col = idx % (std::max)(1, grid_cols_);
    const int32_t row = idx / (std::max)(1, grid_cols_);
    const float stride = kCellSizeDip + kCellGapDip;
    const float x = kOuterPaddingDip + static_cast<float>(col) * stride;
    const float y = kOuterPaddingDip + static_cast<float>(row) * stride - scroll_offset_y_dip_;
    return RectF::FromXYWH(x, y, kCellSizeDip, kCellSizeDip);
}

std::optional<size_t> TrayOverflowFlyout::HitTestCellIndex(PointF local_pos_dip) const noexcept {
    const SizeF vp_size = surface_.GetSizeDip();
    if (local_pos_dip.y < kViewportClipInsetDip ||
        local_pos_dip.y > vp_size.height - kViewportClipInsetDip) {
        return std::nullopt;
    }
    if (max_scroll_y_dip_ > 0.5f &&
        local_pos_dip.x >= vp_size.width - kScrollbarHitTrackWidthDip) {
        return std::nullopt;
    }

    const float rel_x = local_pos_dip.x - kOuterPaddingDip;
    const float rel_y = local_pos_dip.y + scroll_offset_y_dip_ - kOuterPaddingDip;
    if (rel_x < 0.0f || rel_y < 0.0f) {
        return std::nullopt;
    }

    const float stride = kCellSizeDip + kCellGapDip;
    const int32_t col = static_cast<int32_t>(rel_x / stride);
    const int32_t row = static_cast<int32_t>(rel_y / stride);
    if (col < 0 || col >= grid_cols_ || row < 0 || row >= grid_rows_) {
        return std::nullopt;
    }

    const float in_cell_x = rel_x - static_cast<float>(col) * stride;
    const float in_cell_y = rel_y - static_cast<float>(row) * stride;
    if (in_cell_x > kCellSizeDip || in_cell_y > kCellSizeDip) {
        return std::nullopt;
    }

    const size_t idx = static_cast<size_t>(row * grid_cols_ + col);
    if (idx >= visible_entries_.size()) {
        return std::nullopt;
    }
    return idx;
}

RectI TrayOverflowFlyout::QueryTrayIconScreenRect(
    const os::TrayIconEntry& entry,
    const RectI& chevron_screen_rect) const noexcept {
    const uint64_t now_ms = ::GetTickCount64();
    if (!last_clicked_screen_rect_.IsEmpty() &&
        (now_ms - last_clicked_tick_ms_ <= 1200) &&
        (last_clicked_key_.Matches(entry.key) || last_clicked_key_.MatchesHwndUid(entry.key))) {
        return last_clicked_screen_rect_;
    }

    if (!IsFlyoutOpen()) {
        return chevron_screen_rect;
    }

    const SizeF vp_size = surface_.GetSizeDip();
    for (size_t i = 0; i < visible_entries_.size(); ++i) {
        if (visible_entries_[i].key.Matches(entry.key) ||
            visible_entries_[i].key.MatchesHwndUid(entry.key)) {
            const RectF cell_dip = GetCellLocalRectDip(i);
            if (cell_dip.bottom <= 0.0f || cell_dip.top >= vp_size.height) {
                return chevron_screen_rect;
            }
            const uint32_t dpi = widget_host_.GetDpi();
            const RectI win_bounds = GetWindowBounds();
            return RectI::FromXYWH(
                win_bounds.left + DipToPhysical(cell_dip.left, dpi),
                win_bounds.top + DipToPhysical(cell_dip.top, dpi),
                DipToPhysical(cell_dip.Width(), dpi),
                DipToPhysical(cell_dip.Height(), dpi));
        }
    }
    return chevron_screen_rect;
}

ID2D1Bitmap1* TrayOverflowFlyout::ResolveTrayEntryBitmap(const os::TrayIconEntry& entry) {
    if (!entry.icon_bitmap.IsValid() || !ctx_.renderEngine) {
        return nullptr;
    }

    const uint64_t hash = entry.icon_bitmap.pixel_hash;
    if (hash != 0) {
        auto it = icon_bitmap_cache_.find(hash);
        if (it != icon_bitmap_cache_.end() && it->second != nullptr) {
            return it->second.Get();
        }
    }

    auto bmp_res = ctx_.renderEngine->CreateBitmapFromMemory(
        static_cast<uint32_t>(entry.icon_bitmap.width),
        static_cast<uint32_t>(entry.icon_bitmap.height),
        static_cast<uint32_t>(entry.icon_bitmap.width) * 4u,
        entry.icon_bitmap.premultiplied_bgra.data());
    if (!bmp_res.IsOk() || !bmp_res.Value()) {
        return nullptr;
    }

    ID2D1Bitmap1* raw_ptr = bmp_res.Value().Get();
    if (hash != 0) {
        if (icon_bitmap_cache_.size() > 96) {
            icon_bitmap_cache_.clear();
        }
        icon_bitmap_cache_[hash] = std::move(bmp_res.Value());
    }
    return raw_ptr;
}

void TrayOverflowFlyout::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            true /* rounded_corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (grid_widget_) {
        grid_widget_->Invalidate();
    }
    if (IsFlyoutOpen()) {
        PaintFlyoutFrame();
    }
}

void TrayOverflowFlyout::OnDeviceLostRecovered() {
    icon_bitmap_cache_.clear();
    if (surface_.IsValid() && surface_.RecreateSurfaceResources()) {
        ApplyThemeAndMaterial();
    }
}

void TrayOverflowFlyout::TrimIcons() noexcept {
    if (!IsFlyoutOpen()) {
        icon_bitmap_cache_.clear();
        if (!is_dragging_icon_ && IsValid()) {
            widget_host_.SetRootWidget(nullptr);
            surface_.Shutdown();
            Destroy();
        }
    }
}

void TrayOverflowFlyout::OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) {
    widget_host_.SetDpi(new_dpi);
    if (in_placement_update_) {
        return;
    }
    if (IsFlyoutOpen()) {
        UpdateFlyoutWindowPlacement();
        ApplyThemeAndMaterial();
    }
}

void TrayOverflowFlyout::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    PaintFlyoutFrame();
    ::EndPaint(GetHwnd(), &ps);
}

void TrayOverflowFlyout::PaintFlyoutFrame() {
    if (!IsValid() || !is_open_ || !surface_.IsValid()) {
        return;
    }
    (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
}

bool TrayOverflowFlyout::IsOverflowInvocationActive() const noexcept {
    return session_tracker_ != nullptr &&
           session_tracker_->IsActive() &&
           session_tracker_->GetOrigin() == TrayInvocationOrigin::OverflowFlyout;
}

void TrayOverflowFlyout::DemoteBehindActiveTrayPopups() noexcept {
    // In Band 1 (Medium IL), native WS_EX_TOPMOST menus naturally render above
    // TrayOverflowFlyout. Only demote to HWND_NOTOPMOST if the active tray popup
    // itself is non-topmost (e.g. custom Electron/WPF/Qt/WinUI tray panel) so it
    // is never occluded behind the topmost overflow flyout.
    if (!IsValid() || !is_open_ || z_order_demoted_ || session_tracker_ == nullptr) {
        return;
    }
    const HWND popup = session_tracker_->GetActiveForegroundPopupHwnd();
    if (popup != nullptr && ::IsWindow(popup) &&
        (::GetWindowLongPtrW(popup, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
        SetZOrder(HWND_NOTOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        z_order_demoted_ = true;
    }
}

void TrayOverflowFlyout::RestoreTopmostAfterTraySession() noexcept {
    if (!z_order_demoted_) {
        return;
    }
    z_order_demoted_ = false;
    if (IsValid() && is_open_) {
        SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void TrayOverflowFlyout::OnShellWindowEvent(const os::ShellWindowEvent& ev) {
    if (!is_open_ || !IsOverflowInvocationActive() || is_dragging_icon_ || external_unpin_highlight_) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (session_tracker_->IsPostMenuLaunchWatchExpired(now_ms)) {
        session_tracker_->Reset();
        return;
    }

    const bool yielding = session_tracker_->IsYielding();
    const bool menu_active = IsTrayPopupMenuActive();
    if (yielding && !menu_active &&
        session_tracker_->GetLastActivityMs() != 0 &&
        (now_ms - session_tracker_->GetLastActivityMs() >
         TrayPopupSessionTracker::kIdleActivityTimeoutMs)) {
        return;
    }

    switch (ev.type) {
        case os::ShellWindowEventType::WindowCreated:
        case os::ShellWindowEventType::WindowShown:
        case os::ShellWindowEventType::WindowUncloaked:
        case os::ShellWindowEventType::WindowMinimizeEnd:
            if (yielding && ev.hwnd != nullptr &&
                session_tracker_->IsActiveInvocationPopupWindow(ev.hwnd)) {
                session_tracker_->MarkPopupOrMenuSeen(now_ms);
                DemoteBehindActiveTrayPopups();
                return;
            }
            if (!menu_active &&
                session_tracker_->ShouldTreatAsOpenedAppWindow(
                    ev.hwnd, /*from_activation=*/false, GetHwnd())) {
                HideFlyout();
            }
            break;

        case os::ShellWindowEventType::WindowActivated:
            if (yielding && ev.hwnd != nullptr &&
                session_tracker_->IsActiveInvocationPopupWindow(ev.hwnd)) {
                session_tracker_->MarkPopupOrMenuSeen(now_ms);
                DemoteBehindActiveTrayPopups();
                return;
            }
            if (!menu_active &&
                session_tracker_->ShouldTreatAsOpenedAppWindow(
                    ev.hwnd, /*from_activation=*/true, GetHwnd())) {
                HideFlyout();
            }
            break;

        default:
            break;
    }
}

bool TrayOverflowFlyout::IsTrayPopupMenuActive() const noexcept {
    if (session_tracker_ != nullptr) {
        return session_tracker_->IsTrayMenuOrPopupActive();
    }
    return TrayPopupSessionTracker::IsNativePopupMenuVisible();
}

bool TrayOverflowFlyout::IsPointInsideActiveTrayMenu(PointI screen_pt) const noexcept {
    if (session_tracker_ != nullptr) {
        return session_tracker_->IsPointInsideActiveTrayMenu(screen_pt);
    }
    return false;
}

std::optional<LRESULT> TrayOverflowFlyout::HandleMessage(
    UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }

    if (msg == WM_ACTIVATE && LOWORD(wparam) == WA_INACTIVE) {
        // Do NOT auto-hide when focus shifts to a third-party tray app's hidden window / popup menu!
        return 0;
    }

    if (msg == WM_MOUSEMOVE && !is_mouse_inside_) {
        is_mouse_inside_ = true;
        if (hover_changed_cb_) {
            hover_changed_cb_(true);
        }
    } else if (msg == WM_MOUSELEAVE && is_mouse_inside_) {
        is_mouse_inside_ = false;
        if (hover_changed_cb_ && !is_dragging_icon_) {
            hover_changed_cb_(false);
        }
    }

    if (msg == WM_TIMER) {
        if (wparam == kTimerIdThrottleRefresh) {
            ::KillTimer(GetHwnd(), kTimerIdThrottleRefresh);
            pending_throttled_refresh_ = false;
            last_refresh_tick_ms_ = ::GetTickCount64();
            if (is_open_ && !is_dragging_icon_) {
                RebuildVisibleItemsAndResize();
                if (visible_entries_.empty() && !external_unpin_highlight_) {
                    HideFlyout();
                } else {
                    PaintFlyoutFrame();
                }
            }
            return 0;
        }
        if (wparam == kTimerIdOutsideWatch) {
            if (!is_open_) {
                ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
                return 0;
            }
            // Never auto-dismiss while dragging an icon or the scrollbar!
            if (is_dragging_icon_ || external_unpin_highlight_ ||
                (grid_widget_ && grid_widget_->IsDraggingScrollbar())) {
                return 0;
            }

            POINT pt{};
            ::GetCursorPos(&pt);
            const PointI spt{pt.x, pt.y};
            const uint64_t now_ms = ::GetTickCount64();
            const uint64_t invoked_tick =
                (session_tracker_ != nullptr && session_tracker_->IsActive())
                    ? session_tracker_->GetInvokedTickMs()
                    : last_tray_click_tick_ms_;
            const bool within_invoke_grace =
                (invoked_tick != 0 && (now_ms - invoked_tick < 600));
            if (session_tracker_ != nullptr &&
                session_tracker_->IsPostMenuLaunchWatchExpired(now_ms)) {
                session_tracker_->Reset();
            }

            const bool overflow_invocation_active = IsOverflowInvocationActive();
            const bool menu_active = IsTrayPopupMenuActive();
            const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
            const bool esc_down = (input_mask & liteshell::uiaccess::AsyncInputBit::kEscape) != 0;

            if (esc_down && menu_active && session_tracker_ != nullptr) {
                session_tracker_->MarkMenuCancelled();
            }

            if (overflow_invocation_active) {
                if (menu_active && session_tracker_->IsYielding()) {
                    session_tracker_->MarkPopupOrMenuSeen(now_ms);
                }

                const HWND fg_hwnd = ::GetForegroundWindow();
                if (!menu_active && fg_hwnd != nullptr &&
                    session_tracker_->ShouldTreatAsOpenedAppWindow(
                        fg_hwnd, /*from_activation=*/true, GetHwnd())) {
                    HideFlyout();
                    return 0;
                }

                if (!menu_active) {
                    struct NewAppWndCtx {
                        const TrayPopupSessionTracker* tracker = nullptr;
                        HWND self_hwnd = nullptr;
                        bool should_dismiss = false;
                    } app_ctx{session_tracker_, GetHwnd(), false};

                    ::EnumWindows(
                        [](HWND hwnd, LPARAM lp) -> BOOL {
                            auto* c = reinterpret_cast<NewAppWndCtx*>(lp);
                            if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd) ||
                                c->tracker->WasVisibleUnminimizedBeforeInvoke(hwnd)) {
                                return TRUE;
                            }
                            if (c->tracker->ShouldTreatAsOpenedAppWindow(
                                    hwnd, /*from_activation=*/false, c->self_hwnd)) {
                                c->should_dismiss = true;
                                return FALSE;
                            }
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&app_ctx));

                    if (app_ctx.should_dismiss) {
                        HideFlyout();
                        return 0;
                    }
                }
            }

            if (menu_active && session_tracker_ != nullptr && session_tracker_->IsYielding()) {
                DemoteBehindActiveTrayPopups();
            } else if (session_tracker_ == nullptr || !session_tracker_->IsYielding()) {
                RestoreTopmostAfterTraySession();
            }

            if (esc_down && !menu_active) {
                HideFlyout();
                return 0;
            }

            const bool mouse_down =
                (input_mask & liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask) != 0;
            const bool just_pressed = mouse_down && !outside_mouse_was_down_;
            outside_mouse_was_down_ = mouse_down;

            if (just_pressed) {
                if (menu_active && !IsPointInsideActiveTrayMenu(spt) &&
                    !GetWindowBounds().Contains(spt) && session_tracker_ != nullptr) {
                    session_tracker_->MarkMenuCancelled();
                }
                if (!menu_active &&
                    !within_invoke_grace &&
                    !GetWindowBounds().Contains(spt) &&
                    !anchor_chevron_rect_.Inflate(4, 4).Contains(spt) &&
                    !IsPointInsideActiveTrayMenu(spt)) {
                    HideFlyout();
                }
            }
            return 0;
        }
    }

    if (msg == WM_KEYDOWN && wparam == VK_ESCAPE) {
        HideFlyout();
        return 0;
    }

    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        if (surface_.HasDirtyRegion()) {
            const bool defer_to_wm_paint =
                ((msg == WM_MOUSEMOVE) &&
                 ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                (msg == WM_MOUSEWHEEL) ||
                (msg == WM_MOUSEHWHEEL) ||
                (msg == WM_TIMER);
            if (!defer_to_wm_paint) {
                PaintFlyoutFrame();
            }
        }
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

} // namespace liteshell::modules::taskbar
