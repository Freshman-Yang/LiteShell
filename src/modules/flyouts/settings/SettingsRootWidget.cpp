#include "os/pch.h"
#include "settings/SettingsDialogInternal.h"

namespace liteshell::modules {

using namespace settings_detail;

SettingsDialogWindow::SettingsRootWidget::SettingsRootWidget(SettingsDialogWindow* owner)
 : owner_(owner) {
    SetId("flyouts.settings_root");
    SetFocusable(true);
    InitWifiConnectInputs();
    InitHotspotEditInputs();
    InitNetAdvEditInputs();
    InitVpnAddInputs();
    InitColorPickerInputs();
    smooth_scroll_.SetOnSettledCallback([this]() {
        if (owner_ == nullptr || owner_->active_modal_ != OverlayModalKind::None) {
            return;
        }
        bool need_content_repaint =
            (owner_->active_tab_ == NavTab::Personalization || owner_->active_tab_ == NavTab::About);
        if (const ui::WidgetHost* host = GetHost(); host != nullptr && host->GetHwnd() != nullptr) {
            POINT pt{};
            RECT client_rc{};
            if (::GetCursorPos(&pt) != FALSE &&
                ::ScreenToClient(host->GetHwnd(), &pt) != FALSE &&
                ::GetClientRect(host->GetHwnd(), &client_rc) != FALSE &&
                ::PtInRect(&client_rc, pt) != FALSE) {
                const uint32_t dpi = host->GetDpi();
                const PointF local_pt{
                    PhysicalToDip(pt.x, dpi),
                    PhysicalToDip(pt.y, dpi),
                };
                const HitTarget hit = HitTestAt(local_pt);
                if (hit != hovered_) {
                    const HitTarget prev_hovered = hovered_;
                    hovered_ = hit;
                    SetCursor(IsInteractiveZone(hit.zone) ? ui::CursorType::Hand : ui::CursorType::Arrow);
                    InvalidateHitTargetDiff(prev_hovered, hovered_);
                }
            }
        }
        if (need_content_repaint) {
            InvalidateContentViewport();
        }
    });
}

void SettingsDialogWindow::SettingsRootWidget::SetColorPickerInputsVisible(bool visible) {
    const std::array<ui::InlineEditBox*, 4> edits = {
        picker_hex_edit_.get(),
        picker_r_edit_.get(),
        picker_g_edit_.get(),
        picker_b_edit_.get(),
    };
    for (auto* edit : edits) {
        if (edit != nullptr) {
            edit->SetVisible(visible);
        }
    }
    if (!visible) {
        if (prompt_edit_ != nullptr) {
            prompt_edit_->SetVisible(false);
        }
        dragging_sv_ = false;
        dragging_hue_ = false;
    }
}

void SettingsDialogWindow::SettingsRootWidget::OpenTextPromptModal(
    OverlayModalKind kind,
    const std::wstring& initial_text,
    size_t max_len) {
    if (owner_ == nullptr) {
        return;
    }
    SetColorPickerInputsVisible(false);
    ReleaseColorPickerGradientCaches();
    owner_->prompt_modal_error_.clear();
    owner_->SetActiveModal(kind);
    ArrangeHotspotEditInputs();
    LayoutColorPickerInputs();
    if (prompt_edit_ != nullptr) {
        prompt_edit_->SetMaxLength(max_len);
        prompt_edit_->SetText(initial_text, false);
        prompt_edit_->SetVisible(true);
        prompt_edit_->RequestFocus();
    }
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::CommitTextPromptModal() {
    if (owner_ == nullptr) {
        return;
    }
    const std::wstring text = (prompt_edit_ != nullptr) ? prompt_edit_->GetText() : std::wstring{};
    if (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt) {
        owner_->CommitRenamePcFromModal(text);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt) {
        owner_->CommitProxyEditFromModal(text);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt) {
        owner_->CommitProxyBypassFromModal(text);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt) {
        owner_->CommitProxyPacFromModal(text);
    } else if (owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt) {
        owner_->CommitProductKeyFromModal(text);
    }
}

void SettingsDialogWindow::SettingsRootWidget::OpenColorPickerModal(ColorPickerTarget target, ColorRgba initial_color) {
    if (owner_ == nullptr) {
        return;
    }
    owner_->color_picker_target_ = target;
    owner_->SetActiveModal(OverlayModalKind::ColorPicker);
    ArrangeHotspotEditInputs();

    picker_initial_color_ = ColorRgba{initial_color.r, initial_color.g, initial_color.b, 1.0f};
    picker_current_color_ = picker_initial_color_;
    const HsvColor hsv = RgbToHsv(picker_current_color_);
    picker_h_ = hsv.h;
    picker_s_ = hsv.s;
    picker_v_ = hsv.v;
    dragging_sv_ = false;
    dragging_hue_ = false;

    LayoutColorPickerInputs();
    SyncColorPickerInputs(nullptr);
    SetColorPickerInputsVisible(true);
    RequestFocus();
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::ReleaseColorPickerGradientCaches() noexcept {
    picker_v_stops_.Reset();
    picker_hue_stops_.Reset();
}

void SettingsDialogWindow::SettingsRootWidget::CloseActiveModal() {
    if (owner_ == nullptr) {
        return;
    }
    SetColorPickerInputsVisible(false);
    ReleaseColorPickerGradientCaches();
    ah_dragging_col_ = -1;
    ah_start_drag_offset_dip_ = 0.0f;
    ah_end_drag_offset_dip_ = 0.0f;
    ah_wheel_accum_ = 0.0f;
    owner_->SetActiveModal(OverlayModalKind::None);
    owner_->ClearWifiSecretModalState();
    ArrangeHotspotEditInputs();
    RequestFocus();
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::OpenActiveHoursPickerModal(
    int32_t start_hour,
    int32_t end_hour,
    SettingsDialogWindow::TimeRangePickerTarget target) {
    if (owner_ == nullptr) {
        return;
    }
    SetColorPickerInputsVisible(false);
    ReleaseColorPickerGradientCaches();
    owner_->time_range_picker_target_ = target;
    ah_start_hour_ = ((start_hour % 24) + 24) % 24;
    ah_end_hour_ = ((end_hour % 24) + 24) % 24;
    ah_dragging_col_ = -1;
    ah_start_drag_offset_dip_ = 0.0f;
    ah_end_drag_offset_dip_ = 0.0f;
    ah_wheel_accum_ = 0.0f;
    ah_focused_col_ = 0;
    hovered_ = {};
    pressed_ = {};
    owner_->SetActiveModal(OverlayModalKind::WuActiveHoursPicker);
    ArrangeHotspotEditInputs();
    RequestFocus();
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::CommitActiveHoursPickerModal() {
    if (owner_ == nullptr || !IsActiveHoursSpanValid()) {
        return;
    }
    const int32_t s = ah_start_hour_;
    const int32_t e = ah_end_hour_;
    const auto target = owner_->time_range_picker_target_;
    CloseActiveModal();
    if (target == SettingsDialogWindow::TimeRangePickerTarget::DndSchedule) {
        if (owner_->ctx_.configCenter != nullptr) {
            auto cfg = owner_->ctx_.configCenter->GetConfig();
            cfg.flyouts.notification_dnd_schedule_start_hour = static_cast<uint32_t>(s);
            cfg.flyouts.notification_dnd_schedule_end_hour = static_cast<uint32_t>(e);
            (void)owner_->ctx_.configCenter->SaveConfig(cfg, true);
        }
        RebuildRows();
        return;
    }
    owner_->SetWindowsUpdateUxPrefAsync(L"active_hours", s, e);
}

void SettingsDialogWindow::SettingsRootWidget::CommitColorPickerModal() {
    if (owner_ == nullptr) {
        return;
    }
    const ColorPickerTarget target = owner_->color_picker_target_;
    const ColorRgba chosen = picker_current_color_;
    SetColorPickerInputsVisible(false);
    ReleaseColorPickerGradientCaches();
    owner_->SetActiveModal(OverlayModalKind::None);
    ArrangeHotspotEditInputs();
    RequestFocus();
    owner_->ApplyColorPickerResult(target, chosen);
}

void SettingsDialogWindow::SettingsRootWidget::ClearAllRows() noexcept {
    ReleaseColorPickerGradientCaches();
    ReleaseCornerSpriteCache();
    rows_.clear();
    rows_.shrink_to_fit();
    updates_section_row_index_.reset();
    notifications_section_row_index_.reset();
    content_height_dip_ = 0.0f;
    scroll_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
    hovered_ = {};
    pressed_ = {};
    dragging_sv_ = false;
    dragging_hue_ = false;
    scrollbar_.Reset();
    SetColorPickerInputsVisible(false);
    if (hotspot_edit_host_ != nullptr) {
        hotspot_edit_host_->SetVisible(false);
    }
    if (wifi_connect_host_ != nullptr) {
        wifi_connect_host_->SetVisible(false);
    }
    if (net_adv_edit_host_ != nullptr) {
        net_adv_edit_host_->SetVisible(false);
    }
    if (vpn_add_host_ != nullptr) {
        vpn_add_host_->SetVisible(false);
    }
}

void SettingsDialogWindow::SettingsRootWidget::ReleaseCornerSpriteCache() noexcept {
    corner_sprite_cache_.clear();
    corner_sprite_cache_.shrink_to_fit();
    corner_sprite_dc_ = nullptr;
    centered_format_cache_.fill({});
}

RectF SettingsDialogWindow::SettingsRootWidget::GetHitTargetBoundsLocal(const HitTarget& hit) const {
    switch (hit.zone) {
        case HitTarget::Zone::None:
        case HitTarget::Zone::ModalBackdrop:
        case HitTarget::Zone::ColorPickerSvArea:
        case HitTarget::Zone::ColorPickerHueBar:
            return {};

        case HitTarget::Zone::CloseButton:
            return GetCloseButtonRectLocal();

        case HitTarget::Zone::MinimizeButton:
            return GetMinimizeButtonRectLocal();

        case HitTarget::Zone::NavItem: {
            const auto visible_tabs = GetVisibleNavTabs();
            for (size_t vis_idx = 0; vis_idx < visible_tabs.size(); ++vis_idx) {
                if (static_cast<size_t>(visible_tabs[vis_idx]) == hit.primary_index) {
                    return GetNavItemRect(vis_idx);
                }
            }
            return {};
        }

        case HitTarget::Zone::ScrollbarThumb:
            return GetScrollbarTrackRect(GetContentViewportRect());

        case HitTarget::Zone::RowSegment:
        case HitTarget::Zone::RowToggle:
        case HitTarget::Zone::RowCheckbox:
        case HitTarget::Zone::RowButton:
        case HitTarget::Zone::RowBody:
        case HitTarget::Zone::SpecGridCell:
        case HitTarget::Zone::GridCellButton:
        case HitTarget::Zone::WallpaperGalleryItem: {
            if (hit.primary_index >= rows_.size()) {
                return {};
            }
            const RectF vp = GetContentViewportRect();
            const auto [card_col_left, card_col_right] = GetCardColumnBoundsDip(vp);
            const auto& row = rows_[hit.primary_index];
            const float row_top = vp.top - scroll_y_dip_ + row.top_dip;
            const RectF row_rc{
                vp.left + card_col_left,
                row_top,
                vp.left + card_col_right,
                row_top + row.height_dip,
            };
            return row_rc.Inflate(4.0f, 4.0f).Intersect(vp);
        }

        case HitTarget::Zone::ModalKeepConfigToggle:
        case HitTarget::Zone::ModalCancelBtn:
        case HitTarget::Zone::ModalConfirmBtn:
        case HitTarget::Zone::ColorPickerPreset:
        case HitTarget::Zone::ActiveHoursWheel: {
            const RectF local = GetLocalBounds();
            if (owner_ != nullptr && owner_->mode_ == DialogMode::StandaloneUninstall) {
                return local;
            }
            return GetModalCardRect(local).Inflate(4.0f, 4.0f);
        }
    }
    return {};
}

void SettingsDialogWindow::SettingsRootWidget::InvalidateHitTargetDiff(
    const HitTarget& a,
    const HitTarget& b,
    bool include_scrollbar) {
    RectF dirty = UnionRectF(GetHitTargetBoundsLocal(a), GetHitTargetBoundsLocal(b));
    if (include_scrollbar) {
        dirty = UnionRectF(dirty, GetScrollbarTrackRect(GetContentViewportRect()));
    }
    if (!dirty.IsEmpty()) {
        InvalidateLocalRect(dirty);
    }
}

bool SettingsDialogWindow::SettingsRootWidget::IsContentAreaZone(HitTarget::Zone zone) noexcept {
    return zone != HitTarget::Zone::CloseButton &&
           zone != HitTarget::Zone::MinimizeButton &&
           zone != HitTarget::Zone::NavItem;
}

void SettingsDialogWindow::SettingsRootWidget::InvalidateContentViewport() {
    if (owner_ == nullptr ||
        owner_->mode_ != DialogMode::FullSettings ||
        owner_->active_modal_ != OverlayModalKind::None ||
        owner_->inline_toast_kind_ != InlineToastKind::None) {
        Invalidate();
        return;
    }
    if (auto* host = GetHost()) {
        const RectF vp = GetContentViewportRect();
        if (!vp.IsEmpty()) {
            host->InvalidateRectDip(vp);
            return;
        }
    }
    Invalidate();
}

IDWriteTextFormat* SettingsDialogWindow::SettingsRootWidget::GetCenteredTextFormat(
    core::BrushAndFontCache* brushes,
    core::TextFormatRole role) const noexcept {
    if (brushes == nullptr) {
        return nullptr;
    }
    size_t slot = 0;
    if (role == core::TextFormatRole::Caption) {
        slot = 0;
    } else if (role == core::TextFormatRole::Subtitle) {
        slot = 1;
    } else if (role == core::TextFormatRole::Title) {
        slot = 2;
    } else {
        return brushes->GetTextFormat(role);
    }
    IDWriteTextFormat* base_fmt = brushes->GetTextFormat(role);
    if (base_fmt == nullptr) {
        return nullptr;
    }
    auto& entry = centered_format_cache_[slot];
    if (entry.base_fmt == base_fmt && entry.centered_fmt != nullptr) {
        return entry.centered_fmt;
    }
    const UINT32 name_len = base_fmt->GetFontFamilyNameLength();
    std::wstring family(name_len + 1u, L'\0');
    if (FAILED(base_fmt->GetFontFamilyName(family.data(), name_len + 1u))) {
        return base_fmt;
    }
    family.resize(name_len);
    IDWriteTextFormat* centered = brushes->GetOrCreateTextFormat(
        family,
        base_fmt->GetFontSize(),
        base_fmt->GetFontWeight(),
        base_fmt->GetFontStyle(),
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
        DWRITE_WORD_WRAPPING_NO_WRAP);
    if (centered != nullptr) {
        entry.base_fmt = base_fmt;
        entry.centered_fmt = centered;
        return centered;
    }
    return base_fmt;
}

void SettingsDialogWindow::SettingsRootWidget::ResetScroll() noexcept {
    scroll_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(GetHost(), 0.0f);
}

void SettingsDialogWindow::SettingsRootWidget::ScrollToBottom() noexcept {
    scroll_y_dip_ = GetMaxScrollDip();
    smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
    ArrangeHotspotEditInputs();
}

void SettingsDialogWindow::SettingsRootWidget::ScrollToUpdatesSection() noexcept {
    if (updates_section_row_index_.has_value() &&
        *updates_section_row_index_ < rows_.size()) {
        const float target_y =
            (std::max)(0.0f, rows_[*updates_section_row_index_].top_dip - kContentPadTopDip);
        scroll_y_dip_ = std::clamp(target_y, 0.0f, GetMaxScrollDip());
        smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
        ArrangeHotspotEditInputs();
        return;
    }
    ScrollToBottom();
}

void SettingsDialogWindow::SettingsRootWidget::ScrollToNotificationsSection() noexcept {
    if (notifications_section_row_index_.has_value() &&
        *notifications_section_row_index_ < rows_.size()) {
        const float target_y =
            (std::max)(0.0f, rows_[*notifications_section_row_index_].top_dip - kContentPadTopDip);
        scroll_y_dip_ = std::clamp(target_y, 0.0f, GetMaxScrollDip());
        smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
        ArrangeHotspotEditInputs();
        return;
    }
    ScrollToBottom();
}

void SettingsDialogWindow::SettingsRootWidget::NavigateToAnchorKey(const std::string& anchor_key) {
    if (anchor_key.empty() || !owner_) {
        return;
    }
    if (anchor_key == "accessibility") {
        accessibility_expanded_ = true;
        owner_->RefreshAccessibilityAndInputExtras();
        RebuildRows();
    }
    for (const auto& row : rows_) {
        if (row.anchor_key == anchor_key) {
            const float target_y = (std::max)(0.0f, row.top_dip - kContentPadTopDip);
            scroll_y_dip_ = std::clamp(target_y, 0.0f, GetMaxScrollDip());
            smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
            ArrangeHotspotEditInputs();
            Invalidate();
            return;
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::RebuildRows() {
    ScopedFlagGuard rebuild_guard(rebuilding_rows_);
    rows_.clear();
    updates_section_row_index_.reset();
    notifications_section_row_index_.reset();
    content_height_dip_ = 0.0f;
    if (owner_ == nullptr || owner_->mode_ == DialogMode::StandaloneUninstall) {
        Invalidate();
        return;
    }

    const core::AppConfig app_cfg =
        (owner_->ctx_.configCenter != nullptr)
            ? owner_->ctx_.configCenter->GetConfig()
            : core::AppConfig{};
    const core::ThemeConfig theme_cfg =
        (owner_->ctx_.configCenter != nullptr)
            ? owner_->ctx_.configCenter->GetThemeConfig()
            : core::ThemeConfig{};

    switch (owner_->active_tab_) {
        case NavTab::Personalization:
            BuildPersonalizationTab(app_cfg, theme_cfg);
            break;
        case NavTab::TaskbarAndPanels:
            BuildTaskbarAndPanelsTab(app_cfg);
            break;
        case NavTab::Display:
            BuildDisplayTab();
            break;
        case NavTab::Devices:
            BuildDevicesTab();
            break;
        case NavTab::Network:
            BuildNetworkTab();
            break;
        case NavTab::TimeAndLanguage:
            BuildTimeAndLanguageTab(app_cfg);
            break;
        case NavTab::Security:
            BuildSecurityTab();
            break;
        case NavTab::WindowsUpdate:
            BuildWindowsUpdateTab();
            break;
        case NavTab::About:
            BuildAboutTab();
            break;
        case NavTab::Launcher:
        case NavTab::LiteShell:
        default:
            BuildLiteShellTab(app_cfg);
            break;
    }

    LayoutRowCoordinates();
    ClampScroll();
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::Arrange(const RectF& final_rect_dip) {
    ui::Widget::Arrange(final_rect_dip);
    LayoutRowCoordinates();
    ClampScroll();
    LayoutColorPickerInputs();
}

void SettingsDialogWindow::SettingsRootWidget::SetWindowMaximizedState(bool maximized) noexcept {
    if (is_window_maximized_ != maximized) {
        is_window_maximized_ = maximized;
        Invalidate();
    }
}

void SettingsDialogWindow::SettingsRootWidget::SetMaximizeButtonNcState(bool hovered, bool pressed) noexcept {
    if (nc_max_btn_hovered_ != hovered || nc_max_btn_pressed_ != pressed) {
        nc_max_btn_hovered_ = hovered;
        nc_max_btn_pressed_ = pressed;
        const RectF max_rc = GetMaximizeButtonRectLocal();
        if (!max_rc.IsEmpty()) {
            InvalidateLocalRect(max_rc);
        }
    }
}

bool SettingsDialogWindow::SettingsRootWidget::IsResizableMode() const noexcept {
    return owner_ != nullptr && owner_->mode_ == DialogMode::FullSettings;
}

RectF SettingsDialogWindow::SettingsRootWidget::GetCloseButtonRectLocal() const noexcept {
    const RectF b = GetLocalBounds();
    if (IsResizableMode()) {
        return RectF::FromXYWH(
            b.right - kCaptionBtnWidthDip,
            0.0f,
            kCaptionBtnWidthDip,
            kCaptionBtnHeightDip);
    }
    const float top = (kHeaderHeightDip - kCloseBtnHeightDip) * 0.5f;
    return RectF::FromXYWH(
        b.right - 8.0f - kCloseBtnWidthDip,
        top,
        kCloseBtnWidthDip,
        kCloseBtnHeightDip);
}

RectF SettingsDialogWindow::SettingsRootWidget::GetMaximizeButtonRectLocal() const noexcept {
    if (!IsResizableMode()) {
        return {};
    }
    const RectF b = GetLocalBounds();
    return RectF::FromXYWH(
        b.right - kCaptionBtnWidthDip * 2.0f,
        0.0f,
        kCaptionBtnWidthDip,
        kCaptionBtnHeightDip);
}

RectF SettingsDialogWindow::SettingsRootWidget::GetMinimizeButtonRectLocal() const noexcept {
    if (!IsResizableMode()) {
        return {};
    }
    const RectF b = GetLocalBounds();
    return RectF::FromXYWH(
        b.right - kCaptionBtnWidthDip * 3.0f,
        0.0f,
        kCaptionBtnWidthDip,
        kCaptionBtnHeightDip);
}

LRESULT SettingsDialogWindow::SettingsRootWidget::HitTestHeaderNonClient(PointF pt_dip) const noexcept {
    if (!IsResizableMode() || owner_ == nullptr ||
        owner_->active_modal_ != OverlayModalKind::None) {
        return HTCLIENT;
    }
    if (pt_dip.y < 0.0f || pt_dip.y >= kHeaderHeightDip) {
        return HTCLIENT;
    }
    if (GetMaximizeButtonRectLocal().Contains(pt_dip)) {
        return HTMAXBUTTON;
    }
    if (GetMinimizeButtonRectLocal().Contains(pt_dip) ||
        GetCloseButtonRectLocal().Contains(pt_dip)) {
        return HTCLIENT;
    }
    return HTCAPTION;
}

bool SettingsDialogWindow::SettingsRootWidget::IsHeaderDragPoint(PointF pt_dip) const noexcept {
    if (pt_dip.y < 0.0f || pt_dip.y >= kHeaderHeightDip) {
        return false;
    }
    return !GetCloseButtonRectLocal().Contains(pt_dip) &&
           !GetMaximizeButtonRectLocal().Contains(pt_dip) &&
           !GetMinimizeButtonRectLocal().Contains(pt_dip);
}

void SettingsDialogWindow::SettingsRootWidget::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid() || owner_ == nullptr) {
        return;
    }

    const RectF local = GetLocalBounds();
    const float op = ctx.accumulated_opacity;
    const float radius = owner_->corner_radius_dip_;

    // 1. Window base tint over DWM Blur / Acrylic backdrop
    ColorRgba win_tint{0.12f, 0.12f, 0.14f, 0.92f};
    bool is_dark = true;
    if (owner_->ctx_.themeManager != nullptr) {
        const auto theme = owner_->ctx_.themeManager->GetResolvedTheme();
        is_dark = theme.is_dark_mode;
        win_tint = core::ThemeManager::ResolveWindowSurfaceTint(
            theme,
            core::ShellSurfaceKind::Flyout,
            owner_->backdrop_active_,
            true);
    }
    win_tint.a *= op;
    if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(win_tint)) {
        // DWM DWMWCP_ROUND clips outer window corners; FillRectangle avoids spending 1 curve primitive
        ctx.dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()), bg_br);
    }

    if (owner_->mode_ == DialogMode::StandaloneUninstall) {
        PaintHeaderBar(
            ctx,
            local,
            TrZhEn(L"卸载 LiteShell", L"Uninstall LiteShell"),
            core::FluentIconGlyph::Delete);
        PaintModalFooterBand(ctx, local, radius, is_dark);
        const RectF body_rc{24.0f, kHeaderHeightDip + 8.0f, local.Width() - 24.0f, local.Height()};
        PaintUninstallCardBody(ctx, body_rc, is_dark);
    } else {
        const RectF& dirty = ctx.clip_rect_dip;
        const bool full_dirty = dirty.IsEmpty() ||
            (dirty.Width() >= local.Width() - 1.0f && dirty.Height() >= local.Height() - 1.0f);
        // Header elements sit strictly above kHeaderHeightDip - 2.0f and Sidebar items sit
        // strictly left of GetSidebarWidthDip() - 2.0f, so content-viewport scroll frames skip both safely.
        if (full_dirty || dirty.top < kHeaderHeightDip - 2.0f) {
            PaintHeaderBar(
                ctx,
                local,
                TrZhEn(L"设置", L"Settings"),
                core::FluentIconGlyph::Settings);
        }
        if (full_dirty || dirty.left < GetSidebarWidthDip() - 2.0f) {
            PaintNavigationSidebar(ctx, local, is_dark);
        }
        if (full_dirty || dirty.Intersects(GetContentViewportRect())) {
            PaintContentViewport(ctx, local, is_dark);
        }

        if (owner_->active_modal_ != OverlayModalKind::None) {
            PaintModalOverlay(ctx, local, is_dark);
        }
    }

    PaintInlineToast(ctx, local, is_dark);

    // WS_OVERLAPPEDWINDOW uses Win11 DWM's native 1px rounded window border; only draw an
    // explicit inner border stroke for the WS_POPUP StandaloneUninstall modal.
    if (owner_->mode_ == DialogMode::StandaloneUninstall) {
        ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            const float stroke_r = (std::max)(0.0f, radius - 0.5f);
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(0.5f, 0.5f, local.Width() - 0.5f, local.Height() - 0.5f),
                    stroke_r,
                    stroke_r),
                border_br,
                1.0f);
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseMove(ui::MouseEvent& event) {
    if (owner_ == nullptr) {
        return;
    }

    if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker && ah_dragging_col_ >= 0) {
        constexpr float kWheelItemH = 28.0f;
        float dy = event.local_pos_dip.y - ah_drag_start_y_;
        if (std::abs(event.local_pos_dip.y - ah_drag_origin_y_) > 4.0f) {
            ah_drag_moved_ = true;
        }
        while (dy <= -kWheelItemH) {
            StepActiveHour(ah_dragging_col_, 1);
            ah_drag_start_y_ -= kWheelItemH;
            dy += kWheelItemH;
            ah_drag_moved_ = true;
        }
        while (dy >= kWheelItemH) {
            StepActiveHour(ah_dragging_col_, -1);
            ah_drag_start_y_ += kWheelItemH;
            dy -= kWheelItemH;
            ah_drag_moved_ = true;
        }
        if (ah_dragging_col_ == 0) {
            ah_start_drag_offset_dip_ = dy;
        } else {
            ah_end_drag_offset_dip_ = dy;
        }
        const RectF card_rc = ComputeActiveHoursPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
        if (!card_rc.IsEmpty()) {
            InvalidateLocalRect(card_rc);
        }
        event.handled = true;
        return;
    }

    if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
        if (dragging_sv_) {
            UpdateColorPickerFromSvPoint(event.local_pos_dip);
            event.handled = true;
            return;
        }
        if (dragging_hue_) {
            UpdateColorPickerFromHuePoint(event.local_pos_dip);
            event.handled = true;
            return;
        }
    }

    const RectF vp = GetContentViewportRect();
    const RectF sb_track = GetScrollbarTrackRect(vp);
    bool sb_changed = false;
    if (owner_->active_modal_ == OverlayModalKind::None &&
        scrollbar_.HandleMouseMove(
            sb_track, content_height_dip_, vp.Height(), event.local_pos_dip, scroll_y_dip_, &sb_changed, 28.0f)) {
        if (sb_changed) {
            ClampScroll();
            smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
            InvalidateContentViewport();
        }
        event.handled = true;
        return;
    }

    const bool sb_hov_changed =
        (owner_->active_modal_ == OverlayModalKind::None) &&
        scrollbar_.UpdateHover(HasScrollbar(), sb_track, event.local_pos_dip);
    const HitTarget hit = HitTestAt(event.local_pos_dip);
    if (hit != hovered_ || sb_hov_changed) {
        const HitTarget prev_hovered = hovered_;
        hovered_ = hit;
        SetCursor(IsInteractiveZone(hit.zone) ? ui::CursorType::Hand : ui::CursorType::Arrow);
        InvalidateHitTargetDiff(prev_hovered, hovered_, sb_hov_changed);
    }
    event.handled = true;
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseLeave(ui::MouseEvent& event) {
    if (hovered_.zone != HitTarget::Zone::None || scrollbar_.hovered) {
        const HitTarget prev_hovered = hovered_;
        const bool prev_sb_hovered = scrollbar_.hovered;
        hovered_ = {};
        scrollbar_.hovered = false;
        InvalidateHitTargetDiff(prev_hovered, hovered_, prev_sb_hovered);
    }
    event.handled = true;
}

bool SettingsDialogWindow::SettingsRootWidget::IsTextTruncatedDip(
    std::wstring_view text,
    core::TextFormatRole role,
    float avail_w_dip,
    float avail_h_dip) const noexcept {
    if (text.empty() || avail_w_dip <= 1.0f) {
        return false;
    }
    const ui::WidgetHost* host = GetHost();
    core::BrushAndFontCache* brushes = (host != nullptr) ? host->GetBrushes() : nullptr;
    if (brushes == nullptr && owner_ != nullptr) {
        brushes = owner_->ctx_.brushFontCache;
    }
    if (brushes != nullptr) {
        if (auto tl = brushes->CreateTextLayout(
                text, role, 8192.0f, (std::max)(16.0f, avail_h_dip), false)) {
            tl->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tl->GetMetrics(&tm))) {
                return tm.widthIncludingTrailingWhitespace > (avail_w_dip - 1.0f);
            }
        }
    }
    return EstimateTextWidthDip(text, 7.2f, role) > (avail_w_dip - 1.0f);
}

float SettingsDialogWindow::SettingsRootWidget::ComputeInlineButtonTextAvailWidthDip(
    const InlineActionBtn& btn,
    float btn_w_dip) noexcept {
    if (btn.has_color_preview) {
        return (std::max)(8.0f, btn_w_dip - (9.0f + 14.0f + 8.0f + 8.0f));
    }
    if (btn.icon == core::FluentIconGlyph::None) {
        if (btn.dropdown_chevron) {
            return (std::max)(8.0f, btn_w_dip - 30.0f);
        }
        return (std::max)(8.0f, btn_w_dip - 8.0f);
    }
    return (std::max)(8.0f, btn_w_dip - 32.0f);
}

std::wstring SettingsDialogWindow::SettingsRootWidget::GetTooltipTextAt(PointF local_pos_dip) const {
    if (owner_ == nullptr || owner_->active_modal_ != OverlayModalKind::None) {
        return {};
    }

    // Header caption button tooltips
    if (GetCloseButtonRectLocal().Contains(local_pos_dip)) {
        return std::wstring(TrZhEn(L"关闭", L"Close"));
    }
    if (IsResizableMode() && GetMinimizeButtonRectLocal().Contains(local_pos_dip)) {
        return std::wstring(TrZhEn(L"最小化", L"Minimize"));
    }

    if (owner_->mode_ != DialogMode::FullSettings) {
        return {};
    }

    const RectF vp = GetContentViewportRect();
    if (!vp.Contains(local_pos_dip)) {
        return {};
    }
    if (HasScrollbar() && GetScrollbarTrackRect(vp).Contains(local_pos_dip)) {
        return {};
    }

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const PointF content_pt{
        local_pos_dip.x - vp.left,
        local_pos_dip.y - vp.top + scroll_y_dip_,
    };
    if (content_pt.x < card_left || content_pt.x > card_right) {
        return {};
    }

    for (const auto& row : rows_) {
        if (content_pt.y < row.top_dip || content_pt.y > row.top_dip + row.height_dip) {
            continue;
        }

        if (row.kind == RowKind::SectionHeader) {
            float right_limit = card_right;
            for (const auto& btn : row.buttons) {
                if (!row.stack_header_buttons) {
                    right_limit = (std::min)(right_limit, btn.hit_rect_dip.left - 8.0f);
                }
                if (!btn.hidden && !btn.label.empty() && btn.hit_rect_dip.Contains(content_pt)) {
                    const float avail_w =
                        ComputeInlineButtonTextAvailWidthDip(btn, btn.hit_rect_dip.Width());
                    const auto role = btn.has_color_preview
                        ? core::TextFormatRole::Monospace
                        : core::TextFormatRole::Caption;
                    if (IsTextTruncatedDip(btn.label, role, avail_w, btn.hit_rect_dip.Height())) {
                        return btn.label;
                    }
                    return {};
                }
            }
            if (row.subtitle.empty()) {
                const float title_h =
                    row.stack_header_buttons ? kSectionHeaderHeightDip : row.height_dip;
                if (content_pt.y <= row.top_dip + title_h &&
                    IsTextTruncatedDip(
                        row.title,
                        core::TextFormatRole::BodyStrong,
                        (std::max)(40.0f, right_limit - card_left),
                        title_h)) {
                    return row.title;
                }
            } else {
                if (content_pt.y >= row.top_dip + 28.0f) {
                    if (IsTextTruncatedDip(
                            row.subtitle,
                            core::TextFormatRole::Caption,
                            (std::max)(40.0f, card_right - card_left - 4.0f),
                            18.0f)) {
                        return row.subtitle;
                    }
                } else if (IsTextTruncatedDip(
                               row.title,
                               core::TextFormatRole::BodyStrong,
                               (std::max)(40.0f, right_limit - card_left),
                               22.0f)) {
                    return row.title;
                }
            }
            return {};
        }

        if (row.kind == RowKind::EmptyHint) {
            const float hint_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
            if (IsTextTruncatedDip(
                    row.title,
                    core::TextFormatRole::Caption,
                    (std::max)(40.0f, (card_right - hint_left) - 14.0f),
                    row.height_dip)) {
                return row.title;
            }
            return {};
        }

        if (row.kind == RowKind::AboutSpecCards) {
            const ui::WidgetHost* host = GetHost();
            core::BrushAndFontCache* brushes = (host != nullptr) ? host->GetBrushes() : nullptr;
            if (brushes == nullptr && owner_ != nullptr) {
                brushes = owner_->ctx_.brushFontCache;
            }
            for (const auto& sf : row.spec_fields) {
                if (!sf.hit_rect_dip.Contains(content_pt)) {
                    continue;
                }
                const float inner_w = (std::max)(40.0f, sf.hit_rect_dip.Width() - 36.0f);
                bool val_trunc = false;
                if (!sf.value.empty() && brushes != nullptr) {
                    if (auto vl = brushes->CreateTextLayout(
                            sf.value, core::TextFormatRole::Subtitle, inner_w, 200.0f, false)) {
                        vl->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(vl->GetMetrics(&tm))) {
                            val_trunc = (tm.lineCount > 2u);
                        }
                    }
                }
                const bool sub_trunc = !sf.sub_value.empty() &&
                    IsTextTruncatedDip(sf.sub_value, core::TextFormatRole::Caption, inner_w, 18.0f);
                if (val_trunc && sub_trunc) {
                    return sf.value + L"\n" + sf.sub_value;
                }
                if (val_trunc) {
                    return sf.value;
                }
                if (sub_trunc) {
                    return sf.sub_value;
                }
                return {};
            }
            return {};
        }

        if (row.kind == RowKind::ButtonStrip) {
            for (const auto& btn : row.buttons) {
                if (!btn.hidden && !btn.label.empty() && btn.hit_rect_dip.Contains(content_pt)) {
                    const float avail_w =
                        ComputeInlineButtonTextAvailWidthDip(btn, btn.hit_rect_dip.Width());
                    if (IsTextTruncatedDip(
                            btn.label, core::TextFormatRole::Caption, avail_w, btn.hit_rect_dip.Height())) {
                        return btn.label;
                    }
                    return {};
                }
            }
            if (!row.title.empty() && content_pt.y <= row.top_dip + 28.0f &&
                IsTextTruncatedDip(
                    row.title,
                    core::TextFormatRole::Body,
                    (std::max)(40.0f, (card_right - card_left) - 28.0f),
                    24.0f)) {
                return row.title;
            }
            return {};
        }

        if (row.kind == RowKind::TagChips) {
            for (const auto& chip : row.buttons) {
                if (!chip.hidden && !chip.label.empty() && chip.hit_rect_dip.Contains(content_pt)) {
                    const float label_w = (std::max)(12.0f, chip.hit_rect_dip.Width() - 32.0f);
                    if (IsTextTruncatedDip(
                            chip.label, core::TextFormatRole::Caption, label_w, chip.hit_rect_dip.Height())) {
                        return chip.label;
                    }
                    return {};
                }
            }
            const float text_w = (std::max)(40.0f, (card_right - card_left) - 28.0f);
            if (content_pt.y <= row.top_dip + 30.0f) {
                if (IsTextTruncatedDip(row.title, core::TextFormatRole::Body, text_w, 20.0f)) {
                    return row.title;
                }
            } else if (row.buttons.empty() && !row.subtitle.empty()) {
                if (IsTextTruncatedDip(row.subtitle, core::TextFormatRole::Caption, text_w, 18.0f)) {
                    return row.subtitle;
                }
            }
            return {};
        }

        if (row.kind == RowKind::PowerTimeoutGrid) {
            const float pad_x = 14.0f;
            const float pad_y = 8.0f;
            const float inner_left = card_left + pad_x;
            const float inner_right = card_right - pad_x;
            const float inner_w = (std::max)(180.0f, inner_right - inner_left);
            if (row.grid_cells.size() >= 2u && (row.grid_cells.size() % 2u) == 0u) {
                const size_t grid_rows = row.grid_cells.size() / 2u;
                constexpr float kHeaderH = 30.0f;
                constexpr float kDataRowH = 44.0f;
                const PowerGridMetrics gm = ComputePowerGridMetrics(inner_w);
                for (const auto& cell : row.grid_cells) {
                    if (cell.btn_rect_dip.Contains(content_pt)) {
                        const float avail_w = (std::max)(8.0f, cell.btn_rect_dip.Width() - 30.0f);
                        if (IsTextTruncatedDip(
                                cell.value_label,
                                core::TextFormatRole::Caption,
                                avail_w,
                                cell.btn_rect_dip.Height())) {
                            return cell.value_label;
                        }
                        return {};
                    }
                }
                const float header_y = row.top_dip + pad_y;
                if (content_pt.x >= inner_left && content_pt.x < inner_left + gm.label_col_w) {
                    for (size_t r_idx = 0; r_idx < grid_rows; ++r_idx) {
                        const float r_y = header_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                        if (content_pt.y >= r_y && content_pt.y < r_y + kDataRowH) {
                            const auto& lbl = row.grid_cells[r_idx * 2u].label;
                            if (IsTextTruncatedDip(
                                    lbl,
                                    core::TextFormatRole::Body,
                                    (std::max)(40.0f, gm.label_col_w - 10.0f),
                                    kDataRowH)) {
                                return lbl;
                            }
                            break;
                        }
                    }
                }
            }
            return {};
        }

        // Standard card rows (Toggle, Segmented, ActionPair, Dropdown, Disclosure, WU/Defender/Path rows)
        float right_ctrl_left = card_right - 14.0f;
        if (row.kind == RowKind::Segmented && !row.segment_rects_dip.empty()) {
            right_ctrl_left = row.segment_rects_dip.front().left - 12.0f;
            for (size_t s = 0; s < row.segment_rects_dip.size(); ++s) {
                if (row.segment_rects_dip[s].Contains(content_pt)) {
                    const float seg_w = (std::max)(8.0f, row.segment_rects_dip[s].Width() - 4.0f);
                    if (IsTextTruncatedDip(
                            row.segments[s],
                            core::TextFormatRole::Caption,
                            seg_w,
                            row.segment_rects_dip[s].Height())) {
                        return row.segments[s];
                    }
                    return {};
                }
            }
        } else if (row.kind == RowKind::Toggle) {
            right_ctrl_left = row.toggle_rect_dip.left - 12.0f;
            for (const auto& btn : row.buttons) {
                if (btn.hidden) {
                    continue;
                }
                right_ctrl_left = (std::min)(right_ctrl_left, btn.hit_rect_dip.left - 10.0f);
                if ((!btn.label.empty() || !btn.tooltip.empty()) && btn.hit_rect_dip.Contains(content_pt)) {
                    if (!btn.tooltip.empty()) {
                        return btn.tooltip;
                    }
                    const float avail_w =
                        ComputeInlineButtonTextAvailWidthDip(btn, btn.hit_rect_dip.Width());
                    if (IsTextTruncatedDip(
                            btn.label, core::TextFormatRole::Caption, avail_w, btn.hit_rect_dip.Height())) {
                        return btn.label;
                    }
                    return {};
                }
            }
        } else if (row.kind == RowKind::Disclosure) {
            right_ctrl_left = card_right - 14.0f - 20.0f - 10.0f;
        } else if (!row.buttons.empty()) {
            const bool has_inline_detail =
                (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
            const size_t header_btn_cnt = has_inline_detail
                ? (std::min)(row.header_button_count, row.buttons.size())
                : row.buttons.size();
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                const auto& btn = row.buttons[b];
                if (btn.hidden) {
                    continue;
                }
                if (b < header_btn_cnt) {
                    right_ctrl_left = (std::min)(right_ctrl_left, btn.hit_rect_dip.left - 10.0f);
                }
                if ((!btn.label.empty() || !btn.tooltip.empty()) && btn.hit_rect_dip.Contains(content_pt)) {
                    if (!btn.tooltip.empty()) {
                        return btn.tooltip;
                    }
                    const float avail_w =
                        ComputeInlineButtonTextAvailWidthDip(btn, btn.hit_rect_dip.Width());
                    const auto role = btn.has_color_preview
                        ? core::TextFormatRole::Monospace
                        : core::TextFormatRole::Caption;
                    if (IsTextTruncatedDip(btn.label, role, avail_w, btn.hit_rect_dip.Height())) {
                        return btn.label;
                    }
                    return {};
                }
            }
        }

        if (row.requires_elevation) {
            right_ctrl_left -= 23.0f;
        }
        if (!row.right_meta_text.empty()) {
            right_ctrl_left -=
                EstimateTextWidthDip(row.right_meta_text, 7.2f, core::TextFormatRole::Body) +
                14.0f;
        }

        if (content_pt.x > right_ctrl_left) {
            return {};
        }

        const bool has_inline_detail =
            (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
        const float band_h = has_inline_detail ? row.header_height_dip : row.height_dip;
        if (content_pt.y > row.top_dip + band_h) {
            return {};
        }

        float text_x = card_left + (row.is_child_row ? 26.0f : 14.0f);
        if (row.checkable) {
            text_x = card_left + 42.0f;
        } else if (row.alert_tone != 0u) {
            text_x = card_left + 40.0f;
        } else {
            if (row.row_clickable || row.reserve_chevron_indent) {
                text_x += 20.0f;
            }
            if (row.leading_icon != core::FluentIconGlyph::None) {
                text_x += 34.0f;
            }
        }
        const float avail_text_w = (std::max)(40.0f, right_ctrl_left - text_x);

        constexpr float kBadgeGapDip = 8.0f;
        constexpr float kBadgePadXDip = 7.0f;
        constexpr float kBadgeHeightDip = 18.0f;
        constexpr float kMinTitleWithBadgeDip = 80.0f;
        bool show_badge = false;
        float badge_w = 0.0f;
        if (!row.badge_text.empty()) {
            float measured_badge_text_w =
                EstimateTextWidthDip(row.badge_text, 6.8f, core::TextFormatRole::Caption);
            const ui::WidgetHost* host = GetHost();
            core::BrushAndFontCache* brushes = (host != nullptr) ? host->GetBrushes() : nullptr;
            if (brushes == nullptr && owner_ != nullptr) {
                brushes = owner_->ctx_.brushFontCache;
            }
            if (brushes != nullptr) {
                if (auto mlayout = brushes->CreateTextLayout(
                        row.badge_text, core::TextFormatRole::Caption, 400.0f, kBadgeHeightDip, false)) {
                    DWRITE_TEXT_METRICS btm{};
                    if (SUCCEEDED(mlayout->GetMetrics(&btm))) {
                        measured_badge_text_w = std::ceil(btm.widthIncludingTrailingWhitespace);
                    }
                }
            }
            const float desired_badge_w = (std::max)(34.0f, measured_badge_text_w + kBadgePadXDip * 2.0f);
            const float max_badge_w = avail_text_w - kMinTitleWithBadgeDip - kBadgeGapDip;
            if (max_badge_w >= 34.0f) {
                badge_w = (std::min)(desired_badge_w, max_badge_w);
                show_badge = true;
            }
        }

        const float title_max_w = show_badge
            ? (std::max)(40.0f, avail_text_w - badge_w - kBadgeGapDip)
            : avail_text_w;
        const bool has_subtitle = !row.subtitle.empty();
        const float title_y = has_subtitle
            ? (row.top_dip + std::floor((band_h - 41.0f) * 0.5f))
            : row.top_dip;
        const float title_h = has_subtitle ? 22.0f : band_h;

        if (has_subtitle && content_pt.y >= title_y + 22.0f) {
            if (IsTextTruncatedDip(row.subtitle, core::TextFormatRole::Caption, avail_text_w, 18.0f)) {
                return row.subtitle;
            }
            return {};
        }

        if (show_badge) {
            float title_used_w = (std::min)(
                title_max_w, EstimateTextWidthDip(row.title, 7.2f, core::TextFormatRole::Body));
            const ui::WidgetHost* host = GetHost();
            core::BrushAndFontCache* brushes = (host != nullptr) ? host->GetBrushes() : nullptr;
            if (brushes == nullptr && owner_ != nullptr) {
                brushes = owner_->ctx_.brushFontCache;
            }
            if (brushes != nullptr) {
                if (auto tlayout = brushes->CreateTextLayout(
                        row.title, core::TextFormatRole::Body, title_max_w, title_h, true)) {
                    tlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tlayout->GetMetrics(&tm))) {
                        title_used_w =
                            (std::min)(title_max_w, std::ceil(tm.widthIncludingTrailingWhitespace));
                    }
                }
            }
            const float bx = text_x + title_used_w + kBadgeGapDip;
            const float clamped_bw = (std::min)(badge_w, right_ctrl_left - bx);
            const float badge_y = has_subtitle
                ? (title_y + (22.0f - kBadgeHeightDip) * 0.5f)
                : (row.top_dip + (band_h - kBadgeHeightDip) * 0.5f);
            if (clamped_bw >= 24.0f) {
                const RectF badge_rc = RectF::FromXYWH(bx, badge_y, clamped_bw, kBadgeHeightDip);
                if (badge_rc.Contains(content_pt)) {
                    const float inner_w = (std::max)(1.0f, clamped_bw - 8.0f);
                    if (IsTextTruncatedDip(
                            row.badge_text, core::TextFormatRole::Caption, inner_w, kBadgeHeightDip)) {
                        return row.badge_text;
                    }
                    return {};
                }
            }
        }

        if (IsTextTruncatedDip(row.title, core::TextFormatRole::Body, title_max_w, title_h)) {
            return row.title;
        }
        return {};
    }

    return {};
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseDown(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left || owner_ == nullptr) {
        return;
    }

    RequestFocus();

    if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
        const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
        for (int col = 0; col < 2; ++col) {
            if (ahl.wheel_rects[col].Contains(event.local_pos_dip)) {
                ah_focused_col_ = col;
                ah_dragging_col_ = col;
                ah_drag_start_y_ = event.local_pos_dip.y;
                ah_drag_origin_y_ = event.local_pos_dip.y;
                ah_drag_moved_ = false;
                ah_start_drag_offset_dip_ = 0.0f;
                ah_end_drag_offset_dip_ = 0.0f;
                pressed_ = {};
                CaptureMouse();
                const RectF card_rc = ahl.card_rc.Inflate(4.0f, 4.0f);
                if (!card_rc.IsEmpty()) {
                    InvalidateLocalRect(card_rc);
                }
                event.handled = true;
                return;
            }
        }
    }

    if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
        const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
        const RectF sv_hit = cp.sv_rect.Inflate(4.0f, 4.0f);
        const RectF hue_hit = cp.hue_rect.Inflate(4.0f, 6.0f);
        if (sv_hit.Contains(event.local_pos_dip)) {
            dragging_sv_ = true;
            dragging_hue_ = false;
            pressed_ = {};
            CaptureMouse();
            UpdateColorPickerFromSvPoint(event.local_pos_dip);
            event.handled = true;
            return;
        }
        if (hue_hit.Contains(event.local_pos_dip)) {
            dragging_hue_ = true;
            dragging_sv_ = false;
            pressed_ = {};
            CaptureMouse();
            UpdateColorPickerFromHuePoint(event.local_pos_dip);
            event.handled = true;
            return;
        }
    }

    if (owner_->inline_toast_kind_ != InlineToastKind::None &&
        !inline_toast_rc_dip_.IsEmpty() &&
        inline_toast_rc_dip_.Contains(event.local_pos_dip)) {
        owner_->DismissInlineToast();
        event.handled = true;
        return;
    }

    if (owner_->active_modal_ == OverlayModalKind::None) {
        const RectF vp = GetContentViewportRect();
        const RectF sb_track = GetScrollbarTrackRect(vp);
        if (HasScrollbar() &&
            scrollbar_.HandleMouseDown(
                sb_track, content_height_dip_, vp.Height(), event.local_pos_dip, scroll_y_dip_, 28.0f)) {
            ClampScroll();
            smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
            pressed_ = {};
            CaptureMouse();
            InvalidateContentViewport();
            event.handled = true;
            return;
        }
    }

    const HitTarget hit = HitTestAt(event.local_pos_dip);
    if (hit.zone != HitTarget::Zone::None) {
        const HitTarget prev_pressed = pressed_;
        pressed_ = hit;
        CaptureMouse();
        InvalidateHitTargetDiff(prev_pressed, pressed_);
        event.handled = true;
    }
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseUp(ui::MouseEvent& event) {
    if (event.button != ui::MouseButton::Left || owner_ == nullptr) {
        return;
    }

    if (ah_dragging_col_ >= 0) {
        const int col = ah_dragging_col_;
        const bool moved = ah_drag_moved_;
        ah_dragging_col_ = -1;
        ah_start_drag_offset_dip_ = 0.0f;
        ah_end_drag_offset_dip_ = 0.0f;
        ReleaseMouseCapture();
        if (!moved && owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
            const RectF& wrc = ahl.wheel_rects[col];
            if (wrc.Contains(event.local_pos_dip)) {
                constexpr float kWheelItemH = 28.0f;
                const float center_y = wrc.Center().y;
                const int slot = std::clamp(
                    static_cast<int>(std::lround((event.local_pos_dip.y - center_y) / kWheelItemH)),
                    -2,
                    2);
                if (slot != 0) {
                    StepActiveHour(col, slot);
                }
            }
        }
        const HitTarget prev_hovered = hovered_;
        hovered_ = HitTestAt(event.local_pos_dip);
        RectF dirty = ComputeActiveHoursPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
        dirty = UnionRectF(dirty, GetHitTargetBoundsLocal(prev_hovered));
        dirty = UnionRectF(dirty, GetHitTargetBoundsLocal(hovered_));
        if (!dirty.IsEmpty()) {
            InvalidateLocalRect(dirty);
        }
        event.handled = true;
        return;
    }

    if (dragging_sv_ || dragging_hue_) {
        dragging_sv_ = false;
        dragging_hue_ = false;
        ReleaseMouseCapture();
        const HitTarget prev_hovered = hovered_;
        hovered_ = HitTestAt(event.local_pos_dip);
        RectF dirty = ComputeColorPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
        dirty = UnionRectF(dirty, GetHitTargetBoundsLocal(prev_hovered));
        dirty = UnionRectF(dirty, GetHitTargetBoundsLocal(hovered_));
        if (!dirty.IsEmpty()) {
            InvalidateLocalRect(dirty);
        }
        event.handled = true;
        return;
    }

    const RectF vp = GetContentViewportRect();
    const RectF sb_track = GetScrollbarTrackRect(vp);
    if (scrollbar_.HandleMouseUp(HasScrollbar(), sb_track, event.local_pos_dip)) {
        ReleaseMouseCapture();
        if (!sb_track.IsEmpty()) {
            InvalidateLocalRect(sb_track);
        }
        event.handled = true;
        return;
    }

    const HitTarget down_hit = pressed_;
    const HitTarget prev_hovered = hovered_;
    pressed_ = {};
    ReleaseMouseCapture();

    const HitTarget up_hit = HitTestAt(event.local_pos_dip);
    hovered_ = up_hit;
    const RectF dirty = UnionRectF(
        GetHitTargetBoundsLocal(down_hit),
        UnionRectF(GetHitTargetBoundsLocal(prev_hovered), GetHitTargetBoundsLocal(up_hit)));
    if (!dirty.IsEmpty()) {
        InvalidateLocalRect(dirty);
    }

    if (down_hit.zone != HitTarget::Zone::None && down_hit == up_hit) {
        ActivateHitTarget(up_hit);
        event.handled = true;
    }
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseCaptureLost() {
    scrollbar_.dragging = false;
    dragging_sv_ = false;
    dragging_hue_ = false;
    ah_dragging_col_ = -1;
    ah_start_drag_offset_dip_ = 0.0f;
    ah_end_drag_offset_dip_ = 0.0f;
    pressed_ = {};
    Invalidate();
}

void SettingsDialogWindow::SettingsRootWidget::OnMouseWheel(ui::MouseEvent& event) {
    if (owner_ == nullptr || owner_->mode_ == DialogMode::StandaloneUninstall ||
        event.is_horizontal_wheel) {
        return;
    }
    if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
        const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(GetLocalBounds());
        int target_col = ah_focused_col_;
        if (ahl.wheel_rects[0].Contains(event.local_pos_dip)) {
            target_col = 0;
        } else if (ahl.wheel_rects[1].Contains(event.local_pos_dip)) {
            target_col = 1;
        }
        ah_focused_col_ = target_col;
        // Wheel down (negative delta) rolls the drum upward to the next hour (+1).
        ah_wheel_accum_ += -event.wheel_delta;
        int steps = 0;
        while (ah_wheel_accum_ >= 0.5f) {
            ++steps;
            ah_wheel_accum_ -= 1.0f;
        }
        while (ah_wheel_accum_ <= -0.5f) {
            --steps;
            ah_wheel_accum_ += 1.0f;
        }
        if (steps != 0) {
            StepActiveHour(target_col, steps);
            const RectF card_rc = ahl.card_rc.Inflate(4.0f, 4.0f);
            if (!card_rc.IsEmpty()) {
                InvalidateLocalRect(card_rc);
            }
        }
        event.handled = true;
        return;
    }
    if (owner_->active_modal_ != OverlayModalKind::None) {
        return;
    }
    const float max_scroll = GetMaxScrollDip();
    if (max_scroll <= 0.5f) {
        return;
    }
    const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
        32.0f, GetContentViewportRect().Height());
    smooth_scroll_.HandleWheel(
        this,
        scroll_y_dip_,
        max_scroll,
        event.wheel_delta,
        notch_dist,
        [this](float new_y) {
            if (owner_ == nullptr || owner_->active_modal_ != OverlayModalKind::None) {
                smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
                return;
            }
            const float clamped = std::clamp(new_y, 0.0f, GetMaxScrollDip());
            if (std::abs(clamped - scroll_y_dip_) > 0.05f) {
                scroll_y_dip_ = clamped;
                ArrangeHotspotEditInputs();
                InvalidateContentViewport();
            }
        },
        event.raw_wheel_delta);
    const HitTarget hit = HitTestAt(event.local_pos_dip);
    if (hit != hovered_) {
        const HitTarget prev_hovered = hovered_;
        hovered_ = hit;
        SetCursor(IsInteractiveZone(hit.zone) ? ui::CursorType::Hand : ui::CursorType::Arrow);
        InvalidateHitTargetDiff(prev_hovered, hovered_);
    }
    event.handled = true;
}

void SettingsDialogWindow::SettingsRootWidget::OnKeyDown(ui::KeyEvent& event) {
    if (owner_ == nullptr) {
        return;
    }
    if (owner_->mode_ == DialogMode::FullSettings &&
        owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
        if (event.virtual_key == VK_UP) {
            StepActiveHour(ah_focused_col_, -1);
            const RectF card_rc = ComputeActiveHoursPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
            if (!card_rc.IsEmpty()) {
                InvalidateLocalRect(card_rc);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            StepActiveHour(ah_focused_col_, 1);
            const RectF card_rc = ComputeActiveHoursPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
            if (!card_rc.IsEmpty()) {
                InvalidateLocalRect(card_rc);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT || event.virtual_key == VK_TAB) {
            ah_focused_col_ = (ah_focused_col_ == 0) ? 1 : 0;
            const RectF card_rc = ComputeActiveHoursPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
            if (!card_rc.IsEmpty()) {
                InvalidateLocalRect(card_rc);
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN) {
            if (IsActiveHoursSpanValid()) {
                CommitActiveHoursPickerModal();
            }
            event.handled = true;
            return;
        }
    }
    if (event.virtual_key == VK_RETURN &&
        owner_->mode_ == DialogMode::FullSettings &&
        owner_->active_modal_ == OverlayModalKind::ColorPicker) {
        CommitColorPickerModal();
        event.handled = true;
        return;
    }
    const bool is_standalone_uninstall = (owner_->mode_ == DialogMode::StandaloneUninstall);
    const bool is_confirm_overlay =
        (owner_->mode_ == DialogMode::FullSettings && IsConfirmModalKind(owner_->active_modal_));
    const bool alt_or_ctrl =
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    if ((is_standalone_uninstall || is_confirm_overlay) && !alt_or_ctrl) {
        const bool has_toggle = is_standalone_uninstall ||
            (owner_->active_modal_ == OverlayModalKind::UninstallConfirm);
        const int total_slots = has_toggle ? 3 : 2;
        auto repaint_modal = [&]() {
            if (is_standalone_uninstall) {
                Invalidate();
            } else {
                const RectF card_rc = GetModalCardRect(GetLocalBounds()).Inflate(6.0f, 6.0f);
                if (!card_rc.IsEmpty()) {
                    InvalidateLocalRect(card_rc);
                }
            }
        };

        if (event.virtual_key == VK_TAB) {
            const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
            modal_focus_slot_ = (modal_focus_slot_ + (shift ? -1 : 1) + total_slots) % total_slots;
            repaint_modal();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
            if (modal_focus_slot_ == 2) {
                modal_focus_slot_ = (event.virtual_key == VK_LEFT) ? 0 : 1;
            } else {
                modal_focus_slot_ = (modal_focus_slot_ == 0) ? 1 : 0;
            }
            repaint_modal();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            if (has_toggle) {
                if (modal_focus_slot_ == 2) {
                    modal_focus_slot_ = IsSafeDefaultCancelModal(owner_->active_modal_, owner_->mode_) ? 1 : 0;
                } else {
                    modal_focus_slot_ = 2;
                }
            } else {
                modal_focus_slot_ = (modal_focus_slot_ == 0) ? 1 : 0;
            }
            repaint_modal();
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_SPACE) {
            if (has_toggle && modal_focus_slot_ == 2) {
                ActivateHitTarget({HitTarget::Zone::ModalKeepConfigToggle, 0, 0});
            } else if (modal_focus_slot_ == 0) {
                ActivateHitTarget({HitTarget::Zone::ModalConfirmBtn, 0, 0});
            } else {
                ActivateHitTarget({HitTarget::Zone::ModalCancelBtn, 0, 0});
            }
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_RETURN) {
            if (modal_focus_slot_ == 0) {
                ActivateHitTarget({HitTarget::Zone::ModalConfirmBtn, 0, 0});
            } else if (modal_focus_slot_ == 1) {
                ActivateHitTarget({HitTarget::Zone::ModalCancelBtn, 0, 0});
            } else {
                const int def_slot = IsSafeDefaultCancelModal(owner_->active_modal_, owner_->mode_) ? 1 : 0;
                ActivateHitTarget({def_slot == 0 ? HitTarget::Zone::ModalConfirmBtn : HitTarget::Zone::ModalCancelBtn, 0, 0});
            }
            event.handled = true;
            return;
        }
    }
    if (event.virtual_key == VK_ESCAPE) {
        if (owner_->mode_ == DialogMode::FullSettings &&
            owner_->active_modal_ != OverlayModalKind::None) {
            if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                owner_->RevertPendingResolutionChange();
            } else {
                CloseActiveModal();
            }
        } else if (owner_->mode_ == DialogMode::FullSettings &&
                   owner_->active_tab_ == NavTab::Network &&
                   owner_->wifi_connect_mode_ != SettingsDialogWindow::WifiConnectMode::None) {
            ExitWifiConnectMode();
        } else if (owner_->mode_ == DialogMode::FullSettings &&
                   owner_->active_tab_ == NavTab::Network &&
                   owner_->hotspot_editing_) {
            ExitHotspotEditMode();
        } else if (owner_->mode_ == DialogMode::FullSettings &&
                   owner_->active_tab_ == NavTab::Network &&
                   owner_->net_edit_mode_ != SettingsDialogWindow::NetEditMode::None) {
            if (!owner_->net_edit_busy_) {
                ExitNetIpDnsEditMode();
            }
        } else if (owner_->mode_ == DialogMode::FullSettings &&
                   owner_->active_tab_ == NavTab::Network &&
                   owner_->vpn_adding_) {
            if (!owner_->vpn_create_busy_) {
                ExitVpnAddMode();
            }
        } else {
            owner_->RequestCloseWithUnsavedCheck();
        }
        event.handled = true;
    }
}

bool SettingsDialogWindow::SettingsRootWidget::IsConfirmModalKind(OverlayModalKind kind) noexcept {
    switch (kind) {
        case OverlayModalKind::UninstallConfirm:
        case OverlayModalKind::ResolutionRevertConfirm:
        case OverlayModalKind::ExitLiteShellConfirm:
        case OverlayModalKind::RestoreDefaultsConfirm:
        case OverlayModalKind::UpdateDeployConfirm:
        case OverlayModalKind::WuUninstallConfirm:
        case OverlayModalKind::WuRebootConfirm:
        case OverlayModalKind::WuShutdownConfirm:
        case OverlayModalKind::VpnDeleteConfirm:
        case OverlayModalKind::NetResetStackConfirm:
        case OverlayModalKind::NetResetFullConfirm:
        case OverlayModalKind::NetRebootConfirm:
            return true;
        default:
            return false;
    }
}

bool SettingsDialogWindow::SettingsRootWidget::IsSafeDefaultCancelModal(OverlayModalKind kind, DialogMode mode) noexcept {
    if (mode == DialogMode::StandaloneUninstall) {
        return true;
    }
    switch (kind) {
        case OverlayModalKind::UninstallConfirm:
        case OverlayModalKind::ResolutionRevertConfirm:
        case OverlayModalKind::ExitLiteShellConfirm:
        case OverlayModalKind::RestoreDefaultsConfirm:
        case OverlayModalKind::WuUninstallConfirm:
        case OverlayModalKind::VpnDeleteConfirm:
        case OverlayModalKind::NetResetFullConfirm:
            return true;
        default:
            return false;
    }
}

void SettingsDialogWindow::SettingsRootWidget::ResetModalFocus() noexcept {
    if (owner_ == nullptr) {
        modal_focus_slot_ = 1;
        return;
    }
    modal_focus_slot_ = IsSafeDefaultCancelModal(owner_->active_modal_, owner_->mode_) ? 1 : 0;
}

SettingsDialogWindow::SettingsRootWidget::ColorPickerLayout SettingsDialogWindow::SettingsRootWidget::ComputeColorPickerLayout(const RectF& local) const noexcept {
    ColorPickerLayout out{};
    const float card_w = (std::min)(380.0f, (std::max)(310.0f, local.Width() - 32.0f));
    const float card_h = (std::min)(386.0f, (std::max)(326.0f, local.Height() - 28.0f));
    out.card_rc = RectF::FromXYWH(
        std::round((local.Width() - card_w) * 0.5f),
        std::round((local.Height() - card_h) * 0.5f),
        card_w,
        card_h);

    const float pad_x = 18.0f;
    const float ix = out.card_rc.left + pad_x;
    const float ir = out.card_rc.right - pad_x;
    const float iw = (std::max)(120.0f, ir - ix);

    // Header
    out.preview_rc = RectF::FromXYWH(ir - 44.0f, out.card_rc.top + 15.0f, 44.0f, 24.0f);
    out.title_rc = RectF::FromXYWH(ix, out.card_rc.top + 14.0f, (std::max)(60.0f, iw - 54.0f), 26.0f);

    // SV square height adapts gracefully if window is compact
    const float sv_h = std::clamp(card_h - 234.0f, 92.0f, 152.0f);
    const float sv_y = out.card_rc.top + 50.0f;
    out.sv_rect = RectF::FromXYWH(ix, sv_y, iw, sv_h);

    // Hue spectrum bar
    const float hue_y = out.sv_rect.bottom + 12.0f;
    out.hue_rect = RectF::FromXYWH(ix, hue_y, iw, 14.0f);

    // Input row (HEX | R | G | B)
    const float lbl_y = out.hue_rect.bottom + 12.0f;
    const float lbl_h = 15.0f;
    const float edit_y = lbl_y + lbl_h + 3.0f;
    const float edit_h = 30.0f;
    const float col_gap = 8.0f;
    const float avail_cols = (std::max)(160.0f, iw - col_gap * 3.0f);
    const float rgb_w = std::floor(avail_cols * 0.21f);
    const float hex_w = (std::max)(84.0f, avail_cols - rgb_w * 3.0f);

    float cx = ix;
    out.hex_label_rc = RectF::FromXYWH(cx, lbl_y, hex_w, lbl_h);
    out.hex_edit_rc = RectF::FromXYWH(cx, edit_y, hex_w, edit_h);
    cx += hex_w + col_gap;

    out.r_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
    out.r_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);
    cx += rgb_w + col_gap;

    out.g_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
    out.g_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);
    cx += rgb_w + col_gap;

    out.b_label_rc = RectF::FromXYWH(cx, lbl_y, rgb_w, lbl_h);
    out.b_edit_rc = RectF::FromXYWH(cx, edit_y, rgb_w, edit_h);

    // Compact 8-preset strip
    const float preset_size = 24.0f;
    const float preset_y = out.hex_edit_rc.bottom + 14.0f;
    const float preset_gap = (kColorPickerPresetCount > 1)
        ? (std::max)(6.0f, (iw - preset_size * static_cast<float>(kColorPickerPresetCount)) /
                               static_cast<float>(kColorPickerPresetCount - 1))
        : 0.0f;
    for (size_t i = 0; i < kColorPickerPresetCount; ++i) {
        const float px = ix + static_cast<float>(i) * (preset_size + preset_gap);
        out.preset_rects[i] = RectF::FromXYWH(px, preset_y, preset_size, preset_size);
    }

    // Footer buttons
    const float btn_h = 32.0f;
    const float btn_y = out.card_rc.bottom - 14.0f - btn_h;
    const float apply_w = 104.0f;
    const float cancel_w = 88.0f;
    out.apply_btn_rc = RectF::FromXYWH(ir - apply_w, btn_y, apply_w, btn_h);
    out.cancel_btn_rc = RectF::FromXYWH(out.apply_btn_rc.left - 10.0f - cancel_w, btn_y, cancel_w, btn_h);
    return out;
}

void SettingsDialogWindow::SettingsRootWidget::InitColorPickerInputs() {
    auto configure_edit = [this](
                              const char* id,
                              size_t max_len,
                              DWRITE_TEXT_ALIGNMENT align) -> std::shared_ptr<ui::InlineEditBox> {
        auto box = std::make_shared<ui::InlineEditBox>();
        box->SetId(id);
        box->SetMaxLength(max_len);
        box->SetTextFormatRole(core::TextFormatRole::Monospace);
        box->SetTextAlignment(align);
        box->SetFillOnlyBorder(true);
        box->SetCancelOnFocusLost(false);
        box->SetCommitOnFocusLost(true);
        box->SetVisible(false);
        box->SetOnCancel([this](ui::InlineEditBox*) {
            CloseActiveModal();
        });
        AddChild(box);
        return box;
    };

    picker_hex_edit_ = configure_edit(
        "flyouts.settings_color_hex", 7, DWRITE_TEXT_ALIGNMENT_LEADING);
    picker_r_edit_ = configure_edit(
        "flyouts.settings_color_r", 3, DWRITE_TEXT_ALIGNMENT_CENTER);
    picker_g_edit_ = configure_edit(
        "flyouts.settings_color_g", 3, DWRITE_TEXT_ALIGNMENT_CENTER);
    picker_b_edit_ = configure_edit(
        "flyouts.settings_color_b", 3, DWRITE_TEXT_ALIGNMENT_CENTER);

    picker_hex_edit_->SetOnTextChanged([this](ui::InlineEditBox* sender, const std::wstring& text) {
        if (syncing_picker_inputs_) {
            return;
        }
        if (const auto parsed = ParseHexColorW(text); parsed.has_value()) {
            ApplyRgbFromPickerInput(*parsed, sender);
        }
    });
    picker_hex_edit_->SetOnCommit([this](ui::InlineEditBox* sender, const std::wstring& text) {
        if (syncing_picker_inputs_) {
            return;
        }
        if (const auto parsed = ParseHexColorW(text); parsed.has_value()) {
            ApplyRgbFromPickerInput(*parsed, nullptr);
        } else {
            SyncColorPickerInputs(nullptr);
        }
        if (sender != nullptr && sender->IsFocused()) {
            CommitColorPickerModal();
        }
    });

    auto bind_rgb_channel = [this](ui::InlineEditBox* box, int channel_idx) {
        box->SetOnTextChanged([this, channel_idx](ui::InlineEditBox* sender, const std::wstring& text) {
            if (syncing_picker_inputs_) {
                return;
            }
            const auto ch = ParseByteChannelW(text);
            if (!ch.has_value()) {
                return;
            }
            uint8_t r = FloatChannelToByte(picker_current_color_.r);
            uint8_t g = FloatChannelToByte(picker_current_color_.g);
            uint8_t b = FloatChannelToByte(picker_current_color_.b);
            if (channel_idx == 0) r = *ch;
            else if (channel_idx == 1) g = *ch;
            else b = *ch;
            ApplyRgbFromPickerInput(ColorRgba::FromBytes(r, g, b, 255), sender);
        });
        box->SetOnCommit([this, channel_idx](ui::InlineEditBox* sender, const std::wstring& text) {
            if (syncing_picker_inputs_) {
                return;
            }
            if (const auto ch = ParseByteChannelW(text); ch.has_value()) {
                uint8_t r = FloatChannelToByte(picker_current_color_.r);
                uint8_t g = FloatChannelToByte(picker_current_color_.g);
                uint8_t b = FloatChannelToByte(picker_current_color_.b);
                if (channel_idx == 0) r = *ch;
                else if (channel_idx == 1) g = *ch;
                else b = *ch;
                ApplyRgbFromPickerInput(ColorRgba::FromBytes(r, g, b, 255), nullptr);
            } else {
                SyncColorPickerInputs(nullptr);
            }
            if (sender != nullptr && sender->IsFocused()) {
                CommitColorPickerModal();
            }
        });
    };

    bind_rgb_channel(picker_r_edit_.get(), 0);
    bind_rgb_channel(picker_g_edit_.get(), 1);
    bind_rgb_channel(picker_b_edit_.get(), 2);

    prompt_edit_ = std::make_shared<ui::InlineEditBox>();
    prompt_edit_->SetId("flyouts.settings_text_prompt");
    prompt_edit_->SetMaxLength(128);
    prompt_edit_->SetTextFormatRole(core::TextFormatRole::Body);
    prompt_edit_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    prompt_edit_->SetFillOnlyBorder(true);
    prompt_edit_->SetCancelOnFocusLost(false);
    prompt_edit_->SetCommitOnFocusLost(false);
    prompt_edit_->SetVisible(false);
    prompt_edit_->SetOnCancel([this](ui::InlineEditBox*) {
        CloseActiveModal();
    });
    prompt_edit_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring&) {
        if (owner_ != nullptr && !owner_->prompt_modal_error_.empty()) {
            owner_->prompt_modal_error_.clear();
            const RectF card_rc = GetModalCardRect(GetLocalBounds()).Inflate(4.0f, 4.0f);
            if (!card_rc.IsEmpty()) {
                InvalidateLocalRect(card_rc);
            }
        }
    });
    prompt_edit_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        CommitTextPromptModal();
    });
    AddChild(prompt_edit_);
}

void SettingsDialogWindow::SettingsRootWidget::LayoutColorPickerInputs() {
    const RectF local = GetLocalBounds();
    if (local.IsEmpty()) {
        return;
    }
    const ColorPickerLayout cp = ComputeColorPickerLayout(local);
    if (picker_hex_edit_) picker_hex_edit_->SetBounds(cp.hex_edit_rc);
    if (picker_r_edit_) picker_r_edit_->SetBounds(cp.r_edit_rc);
    if (picker_g_edit_) picker_g_edit_->SetBounds(cp.g_edit_rc);
    if (picker_b_edit_) picker_b_edit_->SetBounds(cp.b_edit_rc);
    if (prompt_edit_ && owner_ &&
        (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt ||
         owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt ||
         owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt ||
         owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt ||
         owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt)) {
        const RectF card = GetModalCardRect(local);
        const RectF inner{card.left + 24.0f, card.top + 60.0f, card.right - 24.0f, card.bottom};
        prompt_edit_->SetBounds(RectF::FromXYWH(inner.left, inner.top + 48.0f, inner.Width(), 34.0f));
    }
}

void SettingsDialogWindow::SettingsRootWidget::SyncColorPickerInputs(const ui::InlineEditBox* skip_box) {
    ScopedFlagGuard sync_guard(syncing_picker_inputs_);
    const uint8_t r = FloatChannelToByte(picker_current_color_.r);
    const uint8_t g = FloatChannelToByte(picker_current_color_.g);
    const uint8_t b = FloatChannelToByte(picker_current_color_.b);

    if (picker_hex_edit_ && picker_hex_edit_.get() != skip_box) {
        picker_hex_edit_->SetText(FormatColorHexW(picker_current_color_), false);
    }
    if (picker_r_edit_ && picker_r_edit_.get() != skip_box) {
        picker_r_edit_->SetText(std::to_wstring(r), false);
    }
    if (picker_g_edit_ && picker_g_edit_.get() != skip_box) {
        picker_g_edit_->SetText(std::to_wstring(g), false);
    }
    if (picker_b_edit_ && picker_b_edit_.get() != skip_box) {
        picker_b_edit_->SetText(std::to_wstring(b), false);
    }
}

void SettingsDialogWindow::SettingsRootWidget::ApplyRgbFromPickerInput(ColorRgba color, const ui::InlineEditBox* skip_box) {
    picker_current_color_ = ColorRgba{color.r, color.g, color.b, 1.0f};
    const HsvColor hsv = RgbToHsv(picker_current_color_);
    if (hsv.s > 1e-4f) {
        picker_h_ = hsv.h;
    }
    picker_s_ = hsv.s;
    picker_v_ = hsv.v;
    SyncColorPickerInputs(skip_box);
    const RectF card_rc = ComputeColorPickerLayout(GetLocalBounds()).card_rc.Inflate(4.0f, 4.0f);
    if (!card_rc.IsEmpty()) {
        InvalidateLocalRect(card_rc);
    }
}

void SettingsDialogWindow::SettingsRootWidget::UpdateColorPickerFromSvPoint(PointF pt_dip) {
    const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
    if (cp.sv_rect.Width() <= 1.0f || cp.sv_rect.Height() <= 1.0f) {
        return;
    }
    picker_s_ = std::clamp((pt_dip.x - cp.sv_rect.left) / cp.sv_rect.Width(), 0.0f, 1.0f);
    picker_v_ = std::clamp(1.0f - (pt_dip.y - cp.sv_rect.top) / cp.sv_rect.Height(), 0.0f, 1.0f);
    picker_current_color_ = HsvToRgb(picker_h_, picker_s_, picker_v_);
    SyncColorPickerInputs(nullptr);
    const RectF card_rc = cp.card_rc.Inflate(4.0f, 4.0f);
    if (!card_rc.IsEmpty()) {
        InvalidateLocalRect(card_rc);
    }
}

void SettingsDialogWindow::SettingsRootWidget::UpdateColorPickerFromHuePoint(PointF pt_dip) {
    const ColorPickerLayout cp = ComputeColorPickerLayout(GetLocalBounds());
    if (cp.hue_rect.Width() <= 1.0f) {
        return;
    }
    const float t = std::clamp((pt_dip.x - cp.hue_rect.left) / cp.hue_rect.Width(), 0.0f, 1.0f);
    picker_h_ = t * 359.99f;
    picker_current_color_ = HsvToRgb(picker_h_, picker_s_, picker_v_);
    SyncColorPickerInputs(nullptr);
    const RectF card_rc = cp.card_rc.Inflate(4.0f, 4.0f);
    if (!card_rc.IsEmpty()) {
        InvalidateLocalRect(card_rc);
    }
}

bool SettingsDialogWindow::SettingsRootWidget::IsInteractiveZone(HitTarget::Zone z) noexcept {
    return z != HitTarget::Zone::None && z != HitTarget::Zone::ModalBackdrop;
}

float SettingsDialogWindow::SettingsRootWidget::GetSidebarWidthDip() const noexcept {
    return sidebar_width_dip_;
}

std::pair<float, float> SettingsDialogWindow::SettingsRootWidget::GetCardColumnBoundsDip(const RectF& vp) const noexcept {
    const float avail_w = (std::max)(120.0f, vp.Width() - kContentPadHorzDip * 2.0f);
    const float col_w = (std::min)(avail_w, kMaxCardColumnWidthDip);
    const float left = std::floor((vp.Width() - col_w) * 0.5f);
    return {left, left + col_w};
}

RectF SettingsDialogWindow::SettingsRootWidget::GetContentViewportRect() const noexcept {
    const RectF b = GetLocalBounds();
    const float sidebar_w = GetSidebarWidthDip();
    return RectF{
        sidebar_w,
        kHeaderHeightDip,
        (std::max)(sidebar_w + 1.0f, b.right - 2.0f),
        (std::max)(kHeaderHeightDip + 1.0f, b.bottom - 2.0f),
    };
}

float SettingsDialogWindow::SettingsRootWidget::GetMaxScrollDip() const noexcept {
    const RectF vp = GetContentViewportRect();
    return (std::max)(0.0f, content_height_dip_ - vp.Height());
}

void SettingsDialogWindow::SettingsRootWidget::ClampScroll() {
    const float max_scroll = GetMaxScrollDip();
    scroll_y_dip_ = std::clamp(scroll_y_dip_, 0.0f, max_scroll);
    smooth_scroll_.UpdateBounds(GetHost(), scroll_y_dip_, max_scroll);
    ArrangeHotspotEditInputs();
}

bool SettingsDialogWindow::SettingsRootWidget::HasScrollbar() const noexcept {
    return GetMaxScrollDip() > 1.0f;
}

RectF SettingsDialogWindow::SettingsRootWidget::GetScrollbarTrackRect(const RectF& vp) const noexcept {
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(vp.right, vp.top + 6.0f, vp.bottom - 6.0f);
}

RectF SettingsDialogWindow::SettingsRootWidget::GetScrollbarThumbRect(const RectF& track) const noexcept {
    if (content_height_dip_ <= 1.0f || track.IsEmpty()) {
        return {};
    }
    const RectF vp = GetContentViewportRect();
    const float ratio = std::clamp(vp.Height() / content_height_dip_, 0.08f, 1.0f);
    const float thumb_h = (std::max)(28.0f, track.Height() * ratio);
    const float max_sc = GetMaxScrollDip();
    const float t = (max_sc > 0.5f) ? std::clamp(scroll_y_dip_ / max_sc, 0.0f, 1.0f) : 0.0f;
    const float top = track.top + (track.Height() - thumb_h) * t;
    return RectF{track.left, top, track.right, top + thumb_h};
}

RectF SettingsDialogWindow::SettingsRootWidget::GetNavItemRect(size_t nav_idx) const noexcept {
    const auto visible_tabs = GetVisibleNavTabs();
    float y = kHeaderHeightDip + 8.0f;
    for (size_t i = 0; i < visible_tabs.size(); ++i) {
        if (HasNavDividerBefore(visible_tabs[i])) {
            y += kNavDividerHeightDip;
        }
        if (i == nav_idx) {
            break;
        }
        y += kNavRowHeightDip + kNavRowGapDip;
    }
    return RectF::FromXYWH(
        kNavHorzInsetDip,
        y,
        GetSidebarWidthDip() - kNavHorzInsetDip * 2.0f,
        kNavRowHeightDip);
}

int32_t SettingsDialogWindow::SettingsRootWidget::GetActiveHoursSpan() const noexcept {
    return (ah_end_hour_ - ah_start_hour_ + 24) % 24;
}

bool SettingsDialogWindow::SettingsRootWidget::IsActiveHoursSpanValid() const noexcept {
    const int32_t span = GetActiveHoursSpan();
    if (owner_ != nullptr &&
        owner_->time_range_picker_target_ == SettingsDialogWindow::TimeRangePickerTarget::DndSchedule) {
        return span >= 1 && span <= 23;
    }
    return span >= 1 && span <= 18;
}

void SettingsDialogWindow::SettingsRootWidget::StepActiveHour(int col, int delta) noexcept {
    if (col == 0) {
        ah_start_hour_ = (((ah_start_hour_ + delta) % 24) + 24) % 24;
    } else {
        ah_end_hour_ = (((ah_end_hour_ + delta) % 24) + 24) % 24;
    }
}

SettingsDialogWindow::SettingsRootWidget::ActiveHoursPickerLayout SettingsDialogWindow::SettingsRootWidget::ComputeActiveHoursPickerLayout(const RectF& local) const noexcept {
    ActiveHoursPickerLayout out{};
    const float card_w = (std::min)(304.0f, (std::max)(268.0f, local.Width() - 32.0f));
    const float card_h = 286.0f;
    out.card_rc = RectF::FromXYWH(
        std::round((local.Width() - card_w) * 0.5f),
        std::round((local.Height() - card_h) * 0.5f),
        card_w,
        card_h);

    const float pad_x = 20.0f;
    const float ix = out.card_rc.left + pad_x;
    const float ir = out.card_rc.right - pad_x;
    const float iw = (std::max)(120.0f, ir - ix);

    out.title_rc = RectF::FromXYWH(ix, out.card_rc.top + 14.0f, iw, 24.0f);

    const float dash_w = 20.0f;
    const float col_w = std::floor((iw - dash_w) * 0.5f);
    const float col0_x = ix;
    const float col1_x = ix + col_w + dash_w;

    out.col_label_rects[0] = RectF::FromXYWH(col0_x, out.card_rc.top + 44.0f, col_w, 16.0f);
    out.col_label_rects[1] = RectF::FromXYWH(col1_x, out.card_rc.top + 44.0f, col_w, 16.0f);

    const float wheel_y = out.card_rc.top + 64.0f;
    const float wheel_h = 140.0f; // 5 visible slots * 28 DIP
    out.wheel_rects[0] = RectF::FromXYWH(col0_x, wheel_y, col_w, wheel_h);
    out.wheel_rects[1] = RectF::FromXYWH(col1_x, wheel_y, col_w, wheel_h);
    out.dash_rc = RectF::FromXYWH(col0_x + col_w, wheel_y, dash_w, wheel_h);

    out.status_rc = RectF::FromXYWH(ix, wheel_y + wheel_h + 8.0f, iw, 18.0f);

    const float btn_h = 32.0f;
    const float btn_y = out.card_rc.bottom - 16.0f - btn_h;
    const float confirm_w = 92.0f;
    const float cancel_w = 80.0f;
    out.confirm_btn_rc = RectF::FromXYWH(ir - confirm_w, btn_y, confirm_w, btn_h);
    out.cancel_btn_rc = RectF::FromXYWH(out.confirm_btn_rc.left - 10.0f - cancel_w, btn_y, cancel_w, btn_h);
    return out;
}

RectF SettingsDialogWindow::SettingsRootWidget::GetModalCardRect(const RectF& local) const noexcept {
    if (owner_ && owner_->active_modal_ == OverlayModalKind::ColorPicker) {
        return ComputeColorPickerLayout(local).card_rc;
    }
    if (owner_ && owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
        return ComputeActiveHoursPickerLayout(local).card_rc;
    }
    float w = (std::min)(432.0f, local.Width() - 32.0f);
    float h = 216.0f;
    if (owner_) {
        if (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr) {
            w = (std::min)(384.0f, local.Width() - 32.0f);
            h = (std::min)(392.0f, local.Height() - 28.0f);
        } else if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
            h = 248.0f;
        } else if (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt ||
                   owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt ||
                   owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt ||
                   owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt ||
                   owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt) {
            h = 268.0f;
        }
    }
    return RectF::FromXYWH(
        (local.Width() - w) * 0.5f,
        (local.Height() - h) * 0.5f,
        w,
        h);
}

SettingsDialogWindow::SettingsRootWidget::SimpleConfirmLayout SettingsDialogWindow::SettingsRootWidget::ComputeSimpleConfirmLayout(const RectF& body_rc) noexcept {
    SimpleConfirmLayout out{};
    constexpr float kBtnH = 32.0f;
    constexpr float kGap = 10.0f;
    const float footer_top = body_rc.bottom - kModalFooterHeightDip;
    const float btn_y = footer_top + (kModalFooterHeightDip - kBtnH) * 0.5f;
    const float each_w = std::floor((std::max)(80.0f, body_rc.Width() - kGap) * 0.5f);
    // Windows 11 ContentDialog left-to-right order: [Action (left), Cancel (right)]
    out.confirm_btn_rc = RectF::FromXYWH(body_rc.left, btn_y, each_w, kBtnH);
    out.cancel_btn_rc = RectF::FromXYWH(
        body_rc.left + each_w + kGap,
        btn_y,
        (std::max)(40.0f, body_rc.Width() - each_w - kGap),
        kBtnH);
    out.footer_top_y = footer_top;
    return out;
}

SettingsDialogWindow::SettingsRootWidget::WifiQrLayout SettingsDialogWindow::SettingsRootWidget::ComputeWifiQrLayout(const RectF& body_rc) noexcept {
    WifiQrLayout out{};
    constexpr float kBtnH = 32.0f;
    constexpr float kCloseW = 96.0f;
    const float btn_y = body_rc.bottom - kBtnH;
    out.close_btn_rc = RectF::FromXYWH(body_rc.right - kCloseW, btn_y, kCloseW, kBtnH);
    out.pwd_box_rc = RectF::FromXYWH(body_rc.left, btn_y - 48.0f, body_rc.Width(), 36.0f);
    return out;
}

SettingsDialogWindow::SettingsRootWidget::UninstallBodyLayout SettingsDialogWindow::SettingsRootWidget::ComputeUninstallBodyLayout(const RectF& body_rc) noexcept {
    UninstallBodyLayout out{};
    const auto btns = ComputeSimpleConfirmLayout(body_rc);
    out.confirm_btn_rc = btns.confirm_btn_rc;
    out.cancel_btn_rc = btns.cancel_btn_rc;
    out.footer_top_y = btns.footer_top_y;

    const float tog_h = 38.0f;
    const float tog_y = btns.footer_top_y - 16.0f - tog_h;
    out.toggle_row_rc = RectF::FromXYWH(body_rc.left, tog_y, body_rc.Width(), tog_h);
    out.toggle_pill_rc = RectF::FromXYWH(
        out.toggle_row_rc.right - 48.0f,
        out.toggle_row_rc.Center().y - 10.0f,
        40.0f,
        20.0f);
    return out;
}

RectI SettingsDialogWindow::SettingsRootWidget::LocalDipToScreenPx(const RectF& local_rc_dip) const noexcept {
    if (owner_ == nullptr || !owner_->IsValid()) {
        return {};
    }
    const uint32_t dpi = owner_->GetDpi();
    POINT tl{DipToPhysical(local_rc_dip.left, dpi), DipToPhysical(local_rc_dip.top, dpi)};
    POINT br{DipToPhysical(local_rc_dip.right, dpi), DipToPhysical(local_rc_dip.bottom, dpi)};
    ::ClientToScreen(owner_->GetHwnd(), &tl);
    ::ClientToScreen(owner_->GetHwnd(), &br);
    return RectI{tl.x, tl.y, br.x, br.y};
}

void SettingsDialogWindow::SettingsRootWidget::AddSectionHeader(
    std::wstring title,
    std::vector<InlineActionBtn> header_actions,
    std::wstring subtitle,
    bool stack_actions_below) {
    SettingRow hdr{};
    hdr.kind = RowKind::SectionHeader;
    hdr.title = std::move(title);
    hdr.subtitle = std::move(subtitle);
    hdr.height_dip = hdr.subtitle.empty() ? kSectionHeaderHeightDip : 54.0f;
    hdr.buttons = std::move(header_actions);
    hdr.stack_header_buttons = stack_actions_below;
    rows_.push_back(std::move(hdr));
}

void SettingsDialogWindow::SettingsRootWidget::EnsureSharedPopupReady() {
    if (!owner_) return;
    ui::PopupMenuWindow::Shared().Initialize(ui::PopupMenuServices{
        owner_->ctx_.renderEngine,
        owner_->ctx_.brushFontCache,
        owner_->ctx_.texturePool,
        owner_->ctx_.themeManager,
        owner_->ctx_.eventBus,
    });
}

float SettingsDialogWindow::SettingsRootWidget::ComputeDropdownMenuMinWidthDip(const RectI& anchor_px) const noexcept {
    const uint32_t dpi =
        (owner_ != nullptr && owner_->GetDpi() > 0) ? owner_->GetDpi() : kDefaultSystemDpi;
    const float anchor_w_dip = PhysicalToDip(anchor_px.Width(), dpi);
    return std::clamp(anchor_w_dip, 72.0f, 320.0f);
}

std::vector<SettingsDialogWindow::NavTab> SettingsDialogWindow::SettingsRootWidget::GetVisibleNavTabs() {
    std::vector<NavTab> tabs = {
        NavTab::Personalization,
        NavTab::TaskbarAndPanels,
        NavTab::Display,
        NavTab::Devices,
        NavTab::Network,
        NavTab::TimeAndLanguage,
        NavTab::Security,
        NavTab::WindowsUpdate,
        NavTab::About,
        NavTab::LiteShell,
    };
    return tabs;
}

float SettingsDialogWindow::SettingsRootWidget::EstimateTextWidthDip(
    std::wstring_view text,
    float per_ascii_dip,
    core::TextFormatRole role) const noexcept {
    if (owner_ && owner_->ctx_.brushFontCache) {
        if (auto layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                text, role, 600.0f, 32.0f, false)) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                return std::ceil(tm.widthIncludingTrailingWhitespace);
            }
        }
    }
    float w = 0.0f;
    for (wchar_t ch : text) {
        w += (ch >= 0x80) ? (per_ascii_dip * 1.85f) : per_ascii_dip;
    }
    return w;
}

float SettingsDialogWindow::SettingsRootWidget::ComputeSidebarWidthDip() const noexcept {
    float max_label_w = 0.0f;
    const auto visible_tabs = GetVisibleNavTabs();
    for (const NavTab tab_id : visible_tabs) {
        const auto& tab = kNavTabs[static_cast<size_t>(tab_id)];
        const std::wstring_view label = TrZhEn(tab.zh, tab.en);
        max_label_w = (std::max)(
            max_label_w,
            EstimateTextWidthDip(label, 8.0f, core::TextFormatRole::BodyStrong));
    }
    const float computed = kNavHorzInsetDip * 2.0f + 38.0f + max_label_w + 14.0f;
    return std::clamp(computed, kMinSidebarWidthDip, kMaxSidebarWidthDip);
}

SettingsDialogWindow::SettingsRootWidget::PowerGridMetrics SettingsDialogWindow::SettingsRootWidget::ComputePowerGridMetrics(float inner_w) noexcept {
    PowerGridMetrics m{};
    m.col_gap = (inner_w < 360.0f) ? 8.0f : 12.0f;
    m.label_col_w = std::clamp(inner_w * 0.40f, 128.0f, 200.0f);
    m.val_col_w = (std::max)(80.0f, (inner_w - m.label_col_w - m.col_gap) * 0.5f);
    m.btn_w = std::clamp(m.val_col_w - 8.0f, 76.0f, 136.0f);
    return m;
}

float SettingsDialogWindow::SettingsRootWidget::ComputeInlineButtonWidthDip(const InlineActionBtn& btn) const noexcept {
    float w = 0.0f;
    if (btn.has_color_preview) {
        const float text_w = EstimateTextWidthDip(btn.label, 7.6f, core::TextFormatRole::Monospace);
        w = (std::max)(104.0f, 10.0f + 14.0f + 8.0f + text_w + 12.0f);
    } else if (btn.label.empty()) {
        w = 32.0f;
    } else {
        const float icon_extra = (btn.icon != core::FluentIconGlyph::None) ? 20.0f : 0.0f;
        const float chevron_extra = btn.dropdown_chevron ? 18.0f : 0.0f;
        w = (std::max)(66.0f, EstimateTextWidthDip(btn.label) + 26.0f + icon_extra + chevron_extra);
    }
    return (std::max)(w, btn.min_width_dip);
}

void SettingsDialogWindow::SettingsRootWidget::LayoutRowCoordinates() {
    sidebar_width_dip_ = ComputeSidebarWidthDip();
    const RectF vp = GetContentViewportRect();
    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const float max_action_pair_btn_w = (std::max)(66.0f, (card_right - card_left) - 140.0f);
    float unified_action_pair_btn_w = 0.0f;
    for (const auto& row : rows_) {
        if (row.kind == RowKind::ActionPair && !row.exclude_from_unified_width &&
            row.buttons.size() == 1 && !row.buttons[0].label.empty()) {
            unified_action_pair_btn_w =
                (std::max)(unified_action_pair_btn_w, ComputeInlineButtonWidthDip(row.buttons[0]));
        }
    }
    unified_action_pair_btn_w = (std::min)(unified_action_pair_btn_w, max_action_pair_btn_w);

    float y = kContentPadTopDip + 38.0f; // Reserve space for Win11-style page title header

    for (size_t i = 0; i < rows_.size(); ++i) {
        auto& row = rows_[i];
        if (row.kind == RowKind::SectionHeader && i > 0) {
            const bool after_about_block =
                rows_[i - 1].kind == RowKind::AboutSpecCards ||
                rows_[i - 1].spec_frameless;
            y += after_about_block ? 18.0f : 10.0f;
        } else if (row.kind == RowKind::AboutSpecCards && i > 0) {
            y += 16.0f;
        } else if (i > 0 && rows_[i - 1].spec_frameless && !row.spec_frameless) {
            y += 10.0f;
        }
        row.top_dip = y;

        if (row.checkable) {
            const float cb_band_h = (!row.detail_text.empty() && row.header_height_dip > 0.0f)
                ? row.header_height_dip
                : row.height_dip;
            row.checkbox_rect_dip = RectF::FromXYWH(
                card_left + 14.0f,
                row.top_dip + std::round((cb_band_h - 16.0f) * 0.5f),
                16.0f,
                16.0f);
        }

        if (row.kind == RowKind::Segmented && !row.segments.empty()) {
            row.segment_rects_dip.clear();
            row.segment_rects_dip.reserve(row.segments.size());
            std::vector<float> seg_widths;
            seg_widths.reserve(row.segments.size());
            float total_w = 6.0f;
            for (const auto& s : row.segments) {
                const float sw = (std::max)(54.0f, EstimateTextWidthDip(s) + 22.0f);
                seg_widths.push_back(sw);
                total_w += sw + 2.0f;
            }
            total_w += 2.0f;
            const float seg_h = 28.0f;
            const float seg_top = row.top_dip + (row.height_dip - seg_h) * 0.5f;
            float sx = card_right - 12.0f - total_w + 4.0f;
            for (float sw : seg_widths) {
                row.segment_rects_dip.push_back(RectF::FromXYWH(sx, seg_top, sw, seg_h));
                sx += sw + 2.0f;
            }
        } else if (row.kind == RowKind::Toggle) {
            row.toggle_rect_dip = RectF::FromXYWH(
                card_right - 14.0f - 40.0f,
                row.top_dip + (row.height_dip - 20.0f) * 0.5f,
                40.0f,
                20.0f);
            if (!row.buttons.empty()) {
                float right_cursor = row.toggle_rect_dip.left - 12.0f;
                constexpr float kBtnH = 28.0f;
                const float btn_y = row.top_dip + (row.height_dip - kBtnH) * 0.5f;
                for (size_t b = row.buttons.size(); b > 0; --b) {
                    auto& btn = row.buttons[b - 1];
                    if (btn.hidden) {
                        continue;
                    }
                    const float bw = ComputeInlineButtonWidthDip(btn);
                    btn.hit_rect_dip = RectF::FromXYWH(right_cursor - bw, btn_y, bw, kBtnH);
                    right_cursor -= (bw + 8.0f);
                }
            }
        } else if (row.kind == RowKind::ButtonStrip && !row.buttons.empty()) {
            const float content_left = card_left + 14.0f;
            const float content_right = (std::max)(content_left + 80.0f, card_right - 14.0f);
            const float max_btn_w = content_right - content_left;
            const float btn_h = 28.0f;
            const float gap_x = 8.0f;
            const float gap_y = 8.0f;
            float bx = content_left;
            float by = row.top_dip + (row.title.empty() ? 10.0f : 32.0f);
            for (auto& btn : row.buttons) {
                const float icon_extra = (btn.icon != core::FluentIconGlyph::None) ? 20.0f : 0.0f;
                const float bw = std::clamp(
                    EstimateTextWidthDip(btn.label) + 24.0f + icon_extra,
                    74.0f,
                    max_btn_w);
                if (bx > content_left && bx + bw > content_right) {
                    bx = content_left;
                    by += btn_h + gap_y;
                }
                btn.hit_rect_dip = RectF::FromXYWH(bx, by, bw, btn_h);
                bx += bw + gap_x;
            }
            row.height_dip = (by + btn_h + 10.0f) - row.top_dip;
        } else if (row.kind == RowKind::TagChips) {
            if (row.buttons.empty()) {
                row.height_dip = kCardRowTallHeightDip;
            } else {
                const float content_left = card_left + 14.0f;
                const float content_right = (std::max)(content_left + 80.0f, card_right - 14.0f);
                const float max_chip_w = content_right - content_left;
                const float chip_h = 26.0f;
                const float gap_x = 8.0f;
                const float gap_y = 7.0f;

                float cx = content_left;
                float cy = row.top_dip + 34.0f;
                for (auto& chip : row.buttons) {
                    const float cw = std::clamp(
                        EstimateTextWidthDip(chip.label) + 34.0f,
                        52.0f,
                        max_chip_w);
                    if (cx > content_left && cx + cw > content_right) {
                        cx = content_left;
                        cy += chip_h + gap_y;
                    }
                    chip.hit_rect_dip = RectF::FromXYWH(cx, cy, cw, chip_h);
                    cx += cw + gap_x;
                }
                row.height_dip = (cy + chip_h + 12.0f) - row.top_dip;
            }
        } else if (row.kind == RowKind::WallpaperPreview) {
            const auto orient = core::QueryMonitorOrientationAspect(owner_ ? owner_->active_monitor_ : nullptr);
            float desired_btn_w = 104.0f;
            if (!row.buttons.empty()) {
                desired_btn_w = ComputeInlineButtonWidthDip(row.buttons[0]);
            }
            const WallpaperPreviewLayout pl = ComputeWallpaperPreviewLayout(
                card_left,
                card_right,
                orient.actual_aspect,
                row.wallpaper_preview_has_portrait,
                desired_btn_w);
            row.height_dip = pl.row_height_dip;
            float bx = pl.btn_x;
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                const float bw = (b == 0u) ? pl.btn_w : (std::max)(96.0f, ComputeInlineButtonWidthDip(row.buttons[b]));
                row.buttons[b].hit_rect_dip = RectF::FromXYWH(
                    bx, row.top_dip + pl.btn_y_rel, bw, pl.btn_h);
                bx -= bw + 8.0f;
            }
        } else if (row.kind == RowKind::WallpaperGallery) {
            const auto orient = core::QueryMonitorOrientationAspect(owner_ ? owner_->active_monitor_ : nullptr);
            const float inner_left = card_left + 14.0f;
            const float inner_w = (std::max)(180.0f, (card_right - 14.0f) - inner_left);
            const size_t n = row.gallery_tiles.size();
            if (n > 0u) {
                const size_t slots = std::max<size_t>(5u, n);
                const float gap = 8.0f;
                float tile_w = (inner_w - gap * static_cast<float>(slots - 1u)) / static_cast<float>(slots);
                float tile_h = std::round((std::max)(36.0f, tile_w / orient.actual_aspect));
                if (orient.is_portrait) {
                    constexpr float kMaxPortraitTileH = 126.0f;
                    if (tile_h > kMaxPortraitTileH) {
                        tile_h = kMaxPortraitTileH;
                        tile_w = std::round((std::max)(44.0f, tile_h * orient.actual_aspect));
                    }
                }
                const float tile_y = row.top_dip + 32.0f;
                for (size_t idx = 0; idx < n; ++idx) {
                    const float tx = inner_left + static_cast<float>(idx) * (tile_w + gap);
                    row.gallery_tiles[idx].hit_rect_dip = RectF::FromXYWH(tx, tile_y, tile_w, tile_h);
                }
                row.height_dip = 32.0f + tile_h + 14.0f;
            } else {
                row.height_dip = 96.0f;
            }
        } else if (row.kind == RowKind::AboutHero) {
            // Keep Rename & Copy specs consistently stacked in 2 equal-width rows at all window widths
            const float col_w = (std::max)(180.0f, card_right - card_left);
            const core::MonitorOrientationAspect hero_orient =
                core::QueryMonitorOrientationAspect(owner_ ? owner_->active_monitor_ : nullptr);
            const bool hero_show_thumb = (owner_ != nullptr && !owner_->about_wp_is_solid_);
            row.height_dip = (hero_show_thumb && hero_orient.is_portrait)
                ? ComputeAboutHeroThumbSizeDip(hero_orient).row_h
                : 72.0f;
            const float btn_h = 28.0f;
            const float stack_gap = 6.0f;
            if (!row.buttons.empty()) {
                const float total_h = static_cast<float>(row.buttons.size()) * btn_h +
                    static_cast<float>(row.buttons.size() - 1u) * stack_gap;
                float by = row.top_dip + std::round((row.height_dip - total_h) * 0.5f);
                float max_bw = 96.0f;
                for (const auto& b : row.buttons) {
                    max_bw = (std::max)(max_bw, ComputeInlineButtonWidthDip(b));
                }
                max_bw = (std::min)(max_bw, (std::max)(104.0f, col_w * 0.30f));
                const float bx = card_right - max_bw;
                for (auto& b : row.buttons) {
                    b.hit_rect_dip = RectF::FromXYWH(bx, by, max_bw, btn_h);
                    by += btn_h + stack_gap;
                }
            }
        } else if (row.kind == RowKind::AboutSpecCards) {
            const float total_w = (std::max)(180.0f, card_right - card_left);
            const size_t n = row.spec_fields.size();
            // Use 4-across only on wide canvases (>= 860 DIP); otherwise airy 2x2 Bento cards.
            const size_t cols = (total_w >= 860.0f && n >= 4u) ? 4u : 2u;
            const float gap = 14.0f;
            const float tile_w = (total_w - gap * static_cast<float>(cols - 1u)) / static_cast<float>(cols);
            const float tile_h = 118.0f;
            const size_t num_rows = (n + cols - 1u) / cols;
            for (size_t idx = 0; idx < n; ++idx) {
                const size_t r = idx / cols;
                const size_t c = idx % cols;
                const float tx = card_left + static_cast<float>(c) * (tile_w + gap);
                const float ty = row.top_dip + static_cast<float>(r) * (tile_h + gap);
                row.spec_fields[idx].hit_rect_dip = RectF::FromXYWH(tx, ty, tile_w, tile_h);
            }
            row.height_dip = (num_rows > 0)
                ? (static_cast<float>(num_rows) * tile_h + static_cast<float>(num_rows - 1u) * gap)
                : 0.0f;
        } else if (row.kind == RowKind::SpecGrid) {
            const float left_pad = row.spec_frameless ? 2.0f : (row.is_child_row ? 26.0f : 16.0f);
            const float right_pad = row.spec_frameless ? 2.0f : 16.0f;
            const float inner_left = card_left + left_pad;
            const float inner_w = (std::max)(180.0f, (card_right - inner_left) - right_pad);
            if (row.spec_inline_kv) {
                const float label_col_w = std::clamp(
                    I18n::IsEnglish() ? 132.0f : 120.0f,
                    88.0f,
                    inner_w * 0.36f);
                const float val_col_w = (std::max)(80.0f, inner_w - label_col_w - 14.0f - 28.0f);
                float total_h = row.spec_frameless ? 2.0f : 4.0f;
                for (size_t idx = 0; idx < row.spec_fields.size(); ++idx) {
                    auto& f = row.spec_fields[idx];
                    float vh = 20.0f;
                    if (owner_ && owner_->ctx_.brushFontCache && !f.value.empty()) {
                        if (auto vl = owner_->ctx_.brushFontCache->CreateTextLayout(
                                f.value, core::TextFormatRole::Body, val_col_w, 200.0f, false)) {
                            vl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            DWRITE_TEXT_METRICS tm{};
                            if (SUCCEEDED(vl->GetMetrics(&tm))) {
                                vh = (std::max)(20.0f, std::ceil(tm.height));
                            }
                        }
                    }
                    const float ch = row.spec_frameless
                        ? (std::max)(34.0f, vh + 14.0f)
                        : (std::max)(36.0f, vh + 16.0f);
                    f.hit_rect_dip = RectF::FromXYWH(
                        row.spec_frameless ? (card_left - 6.0f) : (inner_left - 8.0f),
                        row.top_dip + total_h + 1.0f,
                        row.spec_frameless ? (card_right - card_left + 12.0f) : (inner_w + 16.0f),
                        ch - 2.0f);
                    total_h += ch;
                }
                row.height_dip = (std::max)(36.0f, total_h + (row.spec_frameless ? 2.0f : 4.0f));
            } else {
            const bool two_col = !row.spec_single_column && (inner_w >= 340.0f);
            const float col_gap = 20.0f;
            const float col_w = two_col ? ((inner_w - col_gap) * 0.5f) : inner_w;
            const float text_right_reserve = row.spec_single_column ? 30.0f : 18.0f;
            float total_h = row.spec_single_column ? 6.0f : 10.0f;
            size_t idx = 0;
            while (idx < row.spec_fields.size()) {
                const bool span_full = !two_col || row.spec_fields[idx].full_width ||
                    (idx + 1u >= row.spec_fields.size()) || row.spec_fields[idx + 1u].full_width;
                auto measure_cell = [&](const SpecField& f, float w) -> float {
                    float vh = 20.0f;
                    if (owner_ && owner_->ctx_.brushFontCache && !f.value.empty()) {
                        if (auto vl = owner_->ctx_.brushFontCache->CreateTextLayout(
                                f.value, core::TextFormatRole::Body, (std::max)(60.0f, w - text_right_reserve), 80.0f, false)) {
                            vl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            DWRITE_TEXT_METRICS tm{};
                            if (SUCCEEDED(vl->GetMetrics(&tm))) {
                                vh = (std::max)(20.0f, std::ceil(tm.height));
                            }
                        }
                    }
                    return row.spec_single_column ? (6.0f + 16.0f + 2.0f + vh + 8.0f) : (18.0f + vh + 14.0f);
                };
                if (span_full) {
                    const float ch = measure_cell(row.spec_fields[idx], inner_w);
                    if (row.spec_single_column) {
                        row.spec_fields[idx].hit_rect_dip = RectF::FromXYWH(
                            inner_left - 8.0f,
                            row.top_dip + total_h,
                            inner_w + 16.0f,
                            ch - 2.0f);
                    } else {
                        row.spec_fields[idx].hit_rect_dip = RectF::FromXYWH(
                            inner_left - 6.0f,
                            row.top_dip + total_h - 4.0f,
                            inner_w + 12.0f,
                            ch - 4.0f);
                    }
                    total_h += ch;
                    ++idx;
                } else {
                    const float h_left = measure_cell(row.spec_fields[idx], col_w);
                    const float h_right = measure_cell(row.spec_fields[idx + 1u], col_w);
                    const float band_h = (std::max)(h_left, h_right);
                    row.spec_fields[idx].hit_rect_dip = RectF::FromXYWH(
                        inner_left - 6.0f,
                        row.top_dip + total_h - 4.0f,
                        col_w + 10.0f,
                        band_h - 4.0f);
                    row.spec_fields[idx + 1u].hit_rect_dip = RectF::FromXYWH(
                        inner_left + col_w + col_gap - 6.0f,
                        row.top_dip + total_h - 4.0f,
                        col_w + 10.0f,
                        band_h - 4.0f);
                    total_h += band_h;
                    idx += 2u;
                }
            }
            if (!row.buttons.empty()) {
                constexpr float kFooterBtnH = 28.0f;
                constexpr float kBtnGap = 8.0f;
                float bx = card_right - 14.0f;
                const float by = row.top_dip + total_h + (row.spec_single_column ? 6.0f : 2.0f);
                for (size_t b = row.buttons.size(); b-- > 0;) {
                    auto& btn = row.buttons[b];
                    if (btn.hidden) continue;
                    const float bw = ComputeInlineButtonWidthDip(btn);
                    bx -= bw;
                    btn.hit_rect_dip = RectF::FromXYWH(bx, by, bw, kFooterBtnH);
                    bx -= kBtnGap;
                }
                total_h += kFooterBtnH + (row.spec_single_column ? 14.0f : 10.0f);
            }
            row.height_dip = (std::max)(56.0f, total_h + 4.0f);
            }
        } else if (row.kind == RowKind::HotspotEditCard) {
            const float inner_left = card_left + 26.0f;
            const float inner_right = card_right - 16.0f;
            const float inner_w = (std::max)(120.0f, inner_right - inner_left);
            // buttons layout: [0..n-3]=Band pills, [n-2]=Cancel, [n-1]=Save
            const size_t total_btns = row.buttons.size();
            if (total_btns >= 2u) {
                const size_t band_count = (total_btns > 2u) ? (total_btns - 2u) : 0u;
                if (band_count > 0u) {
                    constexpr float kBandGap = 6.0f;
                    const float band_w = (inner_w - kBandGap * static_cast<float>(band_count - 1u)) /
                        static_cast<float>(band_count);
                    for (size_t k = 0; k < band_count; ++k) {
                        row.buttons[k].hit_rect_dip = RectF::FromXYWH(
                            inner_left + static_cast<float>(k) * (band_w + kBandGap),
                            row.top_dip + 146.0f,
                            band_w,
                            28.0f);
                    }
                }

                const bool has_err = (owner_ != nullptr && !owner_->hotspot_validation_error_.empty());
                const float action_y = row.top_dip + (has_err ? 204.0f : 186.0f);
                const float save_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 1u]));
                const float cancel_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 2u]));
                row.buttons[total_btns - 1u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - save_w, action_y, save_w, 28.0f);
                row.buttons[total_btns - 2u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - save_w - 8.0f - cancel_w, action_y, cancel_w, 28.0f);
                row.height_dip = (action_y - row.top_dip) + 28.0f + 12.0f;
            } else {
                row.height_dip = 220.0f;
            }
        } else if (row.kind == RowKind::AdapterIpDnsEditCard) {
            const float inner_left = card_left + 26.0f;
            const float inner_right = card_right - 16.0f;
            const float inner_w = (std::max)(120.0f, inner_right - inner_left);
            // buttons: [0]=DHCP, [1]=Manual, [2]=Cancel, [3]=Save
            if (row.buttons.size() >= 4u) {
                constexpr float kPillGap = 6.0f;
                const float pill_w = (inner_w - kPillGap) * 0.5f;
                row.buttons[0].hit_rect_dip = RectF::FromXYWH(inner_left, row.top_dip + 14.0f, pill_w, 28.0f);
                row.buttons[1].hit_rect_dip = RectF::FromXYWH(
                    inner_left + pill_w + kPillGap, row.top_dip + 14.0f, pill_w, 28.0f);

                const bool is_dhcp = (owner_ == nullptr || owner_->net_edit_dhcp_);
                const bool is_ip = (owner_ != nullptr &&
                                    owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::Ip);
                const bool has_err = (owner_ != nullptr && !owner_->net_edit_error_.empty());
                float body_bottom = 52.0f;
                if (!is_dhcp) {
                    body_bottom = is_ip ? 228.0f : 170.0f;
                }
                const float action_y = row.top_dip + body_bottom + (has_err ? 24.0f : 6.0f);
                const float save_w = (std::max)(74.0f, ComputeInlineButtonWidthDip(row.buttons[3]));
                const float cancel_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[2]));
                row.buttons[3].hit_rect_dip = RectF::FromXYWH(inner_right - save_w, action_y, save_w, 28.0f);
                row.buttons[2].hit_rect_dip = RectF::FromXYWH(
                    inner_right - save_w - 8.0f - cancel_w, action_y, cancel_w, 28.0f);
                row.height_dip = (action_y - row.top_dip) + 28.0f + 12.0f;
            } else {
                row.height_dip = 120.0f;
            }
        } else if (row.kind == RowKind::VpnAddCard) {
            const float inner_left = card_left + 16.0f;
            const float inner_right = card_right - 16.0f;
            const float inner_w = (std::max)(120.0f, inner_right - inner_left);
            // buttons: [0..4]=Tunnel type pills, [5]=Cancel, [6]=Save
            const size_t total_btns = row.buttons.size();
            if (total_btns >= 7u) {
                constexpr float kGap = 6.0f;
                constexpr size_t kTypeCount = 5u;
                const float pill_w = (inner_w - kGap * static_cast<float>(kTypeCount - 1u)) /
                    static_cast<float>(kTypeCount);
                for (size_t k = 0; k < kTypeCount; ++k) {
                    row.buttons[k].hit_rect_dip = RectF::FromXYWH(
                        inner_left + static_cast<float>(k) * (pill_w + kGap),
                        row.top_dip + 88.0f,
                        pill_w,
                        28.0f);
                }
                const bool show_psk = (owner_ != nullptr &&
                                       owner_->vpn_add_type_ == os::VpnTunnelType::L2tp);
                const bool has_err = (owner_ != nullptr && !owner_->vpn_add_error_.empty());
                const float base_y = show_psk ? 246.0f : 188.0f;
                const float action_y = row.top_dip + base_y + (has_err ? 24.0f : 6.0f);
                const float save_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 1u]));
                const float cancel_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 2u]));
                row.buttons[total_btns - 1u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - save_w, action_y, save_w, 28.0f);
                row.buttons[total_btns - 2u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - save_w - 8.0f - cancel_w, action_y, cancel_w, 28.0f);
                row.height_dip = (action_y - row.top_dip) + 28.0f + 12.0f;
            } else {
                row.height_dip = 230.0f;
            }
        } else if (row.kind == RowKind::WifiConnectCard) {
            const float inner_left = card_left + 60.0f;
            const float inner_right = card_right - 16.0f;
            const float inner_w = (std::max)(120.0f, inner_right - inner_left);
            const WifiConnectCardMetrics m = ComputeWifiConnectCardMetrics();
            // buttons layout: [0..n-3]=Hidden security pills (0 or 3), [n-2]=Cancel, [n-1]=Connect
            const size_t total_btns = row.buttons.size();
            if (total_btns >= 2u) {
                const size_t sec_count = (total_btns > 2u) ? (total_btns - 2u) : 0u;
                if (m.has_security_pills && sec_count > 0u) {
                    constexpr float kSecGap = 6.0f;
                    const float sec_w = (inner_w - kSecGap * static_cast<float>(sec_count - 1u)) /
                        static_cast<float>(sec_count);
                    for (size_t k = 0; k < sec_count; ++k) {
                        row.buttons[k].hit_rect_dip = RectF::FromXYWH(
                            inner_left + static_cast<float>(k) * (sec_w + kSecGap),
                            row.top_dip + m.sec_pills_y,
                            sec_w,
                            28.0f);
                    }
                }

                const float action_y = row.top_dip + m.action_y;
                const float conn_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 1u]));
                const float cancel_w = (std::max)(68.0f, ComputeInlineButtonWidthDip(row.buttons[total_btns - 2u]));
                row.buttons[total_btns - 1u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - conn_w, action_y, conn_w, 28.0f);
                row.buttons[total_btns - 2u].hit_rect_dip = RectF::FromXYWH(
                    inner_right - conn_w - 8.0f - cancel_w, action_y, cancel_w, 28.0f);

                const float cb_max_w = (std::max)(
                    40.0f,
                    (row.buttons[total_btns - 2u].hit_rect_dip.left - 12.0f) - inner_left);
                const float cb_w = (std::min)(cb_max_w, I18n::IsEnglish() ? 168.0f : 96.0f);
                row.checkbox_rect_dip = RectF::FromXYWH(inner_left, action_y, cb_w, 28.0f);
                row.height_dip = m.total_h;
            } else {
                row.height_dip = 112.0f;
            }
        } else if (row.kind == RowKind::PowerTimeoutGrid) {
            const float pad_x = 14.0f;
            const float pad_y = 8.0f;
            const float inner_left = card_left + pad_x;
            const float inner_right = card_right - pad_x;
            const float inner_w = (std::max)(180.0f, inner_right - inner_left);
            constexpr float kBtnH = 30.0f;

            if (row.grid_cells.size() >= 2u && (row.grid_cells.size() % 2u) == 0u) {
                const size_t grid_rows = row.grid_cells.size() / 2u;
                constexpr float kHeaderH = 30.0f;
                constexpr float kDataRowH = 44.0f;
                const PowerGridMetrics gm = ComputePowerGridMetrics(inner_w);

                for (size_t c = 0; c < row.grid_cells.size(); ++c) {
                    const size_t r_idx = c / 2u;
                    const size_t col_idx = c % 2u;
                    const float col_left =
                        inner_left + gm.label_col_w + static_cast<float>(col_idx) * (gm.val_col_w + gm.col_gap);
                    const float row_y = row.top_dip + pad_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                    const float btn_x = col_left + (gm.val_col_w - gm.btn_w) * 0.5f;
                    const float btn_y = row_y + (kDataRowH - kBtnH) * 0.5f;
                    auto& cell = row.grid_cells[c];
                    cell.btn_rect_dip = RectF::FromXYWH(btn_x, btn_y, gm.btn_w, kBtnH);
                    cell.card_rect_dip = cell.btn_rect_dip;
                }
                row.height_dip = pad_y * 2.0f + kHeaderH + kDataRowH * static_cast<float>(grid_rows);
            } else {
                row.height_dip = kCardRowHeightDip;
            }
        } else if (row.kind == RowKind::SectionHeader && row.stack_header_buttons && !row.buttons.empty()) {
            const float header_h = row.subtitle.empty() ? kSectionHeaderHeightDip : 54.0f;
            const float btn_h = 28.0f;
            const float gap_x = 8.0f;
            const float gap_y = 6.0f;
            const float max_btn_w = (std::max)(80.0f, card_right - card_left);
            float bx = card_left;
            float by = row.top_dip + header_h + 2.0f;
            for (auto& btn : row.buttons) {
                const float bw = (std::min)(ComputeInlineButtonWidthDip(btn), max_btn_w);
                if (bx > card_left && bx + bw > card_right) {
                    bx = card_left;
                    by += btn_h + gap_y;
                }
                btn.hit_rect_dip = RectF::FromXYWH(bx, by, bw, btn_h);
                bx += bw + gap_x;
            }
            row.height_dip = (by + btn_h + 2.0f) - row.top_dip;
        } else if (!row.buttons.empty() || !row.detail_text.empty()) {
            const bool has_inline_detail = !row.detail_text.empty();
            const size_t header_btn_cnt = has_inline_detail
                ? (std::min)(row.header_button_count, row.buttons.size())
                : row.buttons.size();
            const float header_h = (has_inline_detail && row.header_height_dip > 0.0f)
                ? row.header_height_dip
                : row.height_dip;
            if (has_inline_detail) {
                row.header_height_dip = header_h;
            }

            if (header_btn_cnt > 0u) {
                const float btn_h = (row.kind == RowKind::SectionHeader)
                    ? 26.0f
                    : (row.spec_frameless ? 28.0f : 30.0f);
                const float btn_y = (row.kind == RowKind::SectionHeader && !row.subtitle.empty())
                    ? (row.top_dip + 1.0f)
                    : (row.top_dip + (header_h - btn_h) * 0.5f);
                float right_cursor = (row.kind == RowKind::SectionHeader || row.spec_frameless)
                    ? card_right
                    : (card_right - 12.0f);

                const float card_w = card_right - card_left;
                const float max_dropdown_btn_w = (std::max)(110.0f, card_w * 0.52f);
                std::vector<float> btn_widths;
                btn_widths.reserve(header_btn_cnt);
                float total_btns_w = 0.0f;
                for (size_t b = 0; b < header_btn_cnt; ++b) {
                    float bw = ComputeInlineButtonWidthDip(row.buttons[b]);
                    if (row.kind == RowKind::ActionPair && !row.exclude_from_unified_width &&
                        header_btn_cnt == 1 && !row.buttons[b].label.empty()) {
                        bw = std::clamp(bw, unified_action_pair_btn_w, max_action_pair_btn_w);
                    } else if (row.kind == RowKind::Dropdown) {
                        bw = (std::min)(bw, max_dropdown_btn_w);
                    }
                    btn_widths.push_back(bw);
                    total_btns_w += bw;
                }
                if (row.kind != RowKind::SectionHeader && header_btn_cnt > 1u) {
                    const float gaps_w = 6.0f * static_cast<float>(header_btn_cnt - 1u);
                    const float left_reserve = (row.is_child_row ? 26.0f : 14.0f) + 120.0f + 22.0f;
                    const float max_total_w = (std::max)(110.0f, card_w - left_reserve - gaps_w);
                    if (total_btns_w > max_total_w && total_btns_w > 0.0f) {
                        const float scale = max_total_w / total_btns_w;
                        for (float& bw : btn_widths) {
                            bw = (std::max)(48.0f, std::floor(bw * scale));
                        }
                    }
                }

                for (size_t b = header_btn_cnt; b > 0; --b) {
                    auto& btn = row.buttons[b - 1];
                    const float bw = btn_widths[b - 1];
                    btn.hit_rect_dip = RectF::FromXYWH(right_cursor - bw, btn_y, bw, btn_h);
                    right_cursor -= (bw + 6.0f);
                }
            }

            if (has_inline_detail) {
                const float note_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
                const float note_w = (std::max)(80.0f, (card_right - note_left) - 14.0f);
                const size_t max_lines = (std::max)(static_cast<size_t>(1), row.detail_collapsed_lines);
                bool exceeds_collapsed = false;
                float text_h = 0.0f;
                row.detail_display_text = row.detail_text;

                if (owner_ && owner_->ctx_.brushFontCache) {
                    if (auto layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                            row.detail_text, core::TextFormatRole::Caption, note_w, 2000.0f, false)) {
                        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(layout->GetMetrics(&tm))) {
                            const UINT32 line_cnt = tm.lineCount;
                            exceeds_collapsed = (line_cnt > max_lines);
                            if (!row.detail_expanded && exceeds_collapsed && line_cnt > 0) {
                                std::vector<DWRITE_LINE_METRICS> lm(line_cnt);
                                UINT32 actual_cnt = 0;
                                if (SUCCEEDED(layout->GetLineMetrics(lm.data(), line_cnt, &actual_cnt)) &&
                                    actual_cnt >= max_lines) {
                                    size_t sum_len = 0;
                                    float sum_h = 0.0f;
                                    for (size_t li = 0; li < max_lines; ++li) {
                                        sum_len += lm[li].length;
                                        sum_h += lm[li].height;
                                    }
                                    std::wstring base = row.detail_text.substr(
                                        0, (std::min)(sum_len, row.detail_text.size()));
                                    while (!base.empty() &&
                                           (base.back() == L'\r' || base.back() == L'\n' ||
                                            base.back() == L' ' || base.back() == L'\t')) {
                                        base.pop_back();
                                    }
                                    auto pop_utf16_char = [](std::wstring& s) {
                                        if (s.empty()) return;
                                        const wchar_t last = s.back();
                                        s.pop_back();
                                        if (!s.empty() &&
                                            last >= 0xDC00 && last <= 0xDFFF &&
                                            s.back() >= 0xD800 && s.back() <= 0xDBFF) {
                                            s.pop_back();
                                        }
                                    };
                                    std::wstring clamped = base + L"\u2026";
                                    for (int attempt = 0; attempt < 8; ++attempt) {
                                        auto test_layout = owner_->ctx_.brushFontCache->CreateTextLayout(
                                            clamped, core::TextFormatRole::Caption, note_w, 2000.0f, false);
                                        if (!test_layout) break;
                                        test_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                                        DWRITE_TEXT_METRICS ttm{};
                                        if (FAILED(test_layout->GetMetrics(&ttm)) || ttm.lineCount <= max_lines) {
                                            sum_h = ttm.height;
                                            break;
                                        }
                                        if (base.empty()) break;
                                        pop_utf16_char(base);
                                        while (!base.empty() &&
                                               (base.back() == L' ' || base.back() == L'\t')) {
                                            base.pop_back();
                                        }
                                        clamped = base + L"\u2026";
                                    }
                                    row.detail_display_text = std::move(clamped);
                                    text_h = std::ceil(sum_h);
                                } else {
                                    text_h = std::ceil(tm.height);
                                }
                            } else {
                                text_h = std::ceil(tm.height);
                            }
                        }
                    }
                }
                if (text_h <= 0.0f) {
                    text_h = 48.0f;
                }

                row.detail_text_top_dip = header_h + 9.0f;
                row.detail_text_height_dip = text_h + 2.0f;
                float cur_y = row.top_dip + row.detail_text_top_dip + row.detail_text_height_dip;

                bool any_footer_btn = false;
                constexpr float footer_btn_h = 26.0f;
                const float footer_y = cur_y + 8.0f;
                float bx = note_left;
                for (size_t b = header_btn_cnt; b < row.buttons.size(); ++b) {
                    auto& btn = row.buttons[b];
                    if (btn.hide_when_detail_fits && !exceeds_collapsed && !row.detail_expanded) {
                        btn.hidden = true;
                        btn.hit_rect_dip = {};
                        continue;
                    }
                    btn.hidden = false;
                    const float bw = (std::min)(ComputeInlineButtonWidthDip(btn), note_w);
                    btn.hit_rect_dip = RectF::FromXYWH(bx, footer_y, bw, footer_btn_h);
                    bx += bw + 8.0f;
                    any_footer_btn = true;
                }
                if (any_footer_btn) {
                    cur_y = footer_y + footer_btn_h;
                }
                row.height_dip = (cur_y + 10.0f) - row.top_dip;
            }
        }

        const bool has_next_in_group =
            (i + 1 < rows_.size()) &&
            (row.kind != RowKind::SectionHeader) &&
            (rows_[i + 1].kind != RowKind::SectionHeader);
        y += row.height_dip +
             ((row.kind == RowKind::SectionHeader)
                  ? 4.0f
                  : (has_next_in_group ? 1.0f : kCardGapDip));
    }

    content_height_dip_ = y + kContentPadBottomDip;
}

SettingsDialogWindow::SettingsRootWidget::HitTarget SettingsDialogWindow::SettingsRootWidget::HitTestAt(PointF pt) const noexcept {
    if (!owner_) {
        return {};
    }

    const RectF local = GetLocalBounds();

    if (GetCloseButtonRectLocal().Contains(pt)) {
        return {HitTarget::Zone::CloseButton, 0, 0};
    }
    if (IsResizableMode() &&
        owner_->active_modal_ == OverlayModalKind::None &&
        GetMinimizeButtonRectLocal().Contains(pt)) {
        return {HitTarget::Zone::MinimizeButton, 0, 0};
    }

    if (owner_->mode_ == DialogMode::StandaloneUninstall) {
        const RectF body_rc{24.0f, kHeaderHeightDip + 8.0f, local.Width() - 24.0f, local.Height()};
        const auto ul = ComputeUninstallBodyLayout(body_rc);
        if (ul.confirm_btn_rc.Contains(pt)) {
            return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
        }
        if (ul.cancel_btn_rc.Contains(pt)) {
            return {HitTarget::Zone::ModalCancelBtn, 0, 0};
        }
        if (ul.toggle_row_rc.Contains(pt)) {
            return {HitTarget::Zone::ModalKeepConfigToggle, 0, 0};
        }
        return {};
    }

    if (owner_->active_modal_ != OverlayModalKind::None) {
        if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
            const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(local);
            if (!ahl.card_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalBackdrop, 0, 0};
            }
            if (ahl.confirm_btn_rc.Contains(pt)) {
                if (IsActiveHoursSpanValid()) {
                    return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
                }
                return {};
            }
            if (ahl.cancel_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
            for (size_t c = 0; c < 2; ++c) {
                if (ahl.wheel_rects[c].Contains(pt)) {
                    return {HitTarget::Zone::ActiveHoursWheel, c, 0};
                }
            }
            return {};
        }

        if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
            const ColorPickerLayout cp = ComputeColorPickerLayout(local);
            if (!cp.card_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalBackdrop, 0, 0};
            }
            if (cp.apply_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
            }
            if (cp.cancel_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
            if (cp.sv_rect.Inflate(4.0f, 4.0f).Contains(pt)) {
                return {HitTarget::Zone::ColorPickerSvArea, 0, 0};
            }
            if (cp.hue_rect.Inflate(4.0f, 6.0f).Contains(pt)) {
                return {HitTarget::Zone::ColorPickerHueBar, 0, 0};
            }
            for (size_t p = 0; p < cp.preset_rects.size(); ++p) {
                if (cp.preset_rects[p].Inflate(2.0f, 2.0f).Contains(pt)) {
                    return {HitTarget::Zone::ColorPickerPreset, p, 0};
                }
            }
            return {};
        }

        const RectF card_rc = GetModalCardRect(local);
        if (!card_rc.Contains(pt)) {
            return {HitTarget::Zone::ModalBackdrop, 0, 0};
        }
        if (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr) {
            const RectF inner{
                card_rc.left + 18.0f,
                card_rc.top + 44.0f,
                card_rc.right - 18.0f,
                card_rc.bottom - 16.0f};
            const auto ql = ComputeWifiQrLayout(inner);
            const bool can_copy = !owner_->wifi_secret_loading_ &&
                !owner_->wifi_secret_result_.password.empty();
            if (can_copy && ql.pwd_box_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
            }
            if (ql.close_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
        } else if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
            const RectF content_rc{card_rc.left + 24.0f, card_rc.top + 60.0f, card_rc.right - 24.0f, card_rc.bottom};
            const auto ul = ComputeUninstallBodyLayout(content_rc);
            if (ul.confirm_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
            }
            if (ul.cancel_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
            if (ul.toggle_row_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalKeepConfigToggle, 0, 0};
            }
        } else {
            const RectF content_rc{card_rc.left + 24.0f, card_rc.top + 60.0f, card_rc.right - 24.0f, card_rc.bottom};
            const auto sl = ComputeSimpleConfirmLayout(content_rc);
            if (sl.confirm_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalConfirmBtn, 0, 0};
            }
            if (sl.cancel_btn_rc.Contains(pt)) {
                return {HitTarget::Zone::ModalCancelBtn, 0, 0};
            }
        }
        return {};
    }

    // Left navigation rail
    if (pt.x < GetSidebarWidthDip() && pt.y >= kHeaderHeightDip) {
        const auto visible_tabs = GetVisibleNavTabs();
        for (size_t i = 0; i < visible_tabs.size(); ++i) {
            if (GetNavItemRect(i).Contains(pt)) {
                return {HitTarget::Zone::NavItem, static_cast<size_t>(visible_tabs[i]), 0};
            }
        }
        return {};
    }

    // Right content viewport
    const RectF vp = GetContentViewportRect();
    if (!vp.Contains(pt)) {
        return {};
    }

    if (HasScrollbar() && GetScrollbarTrackRect(vp).Contains(pt)) {
        return {HitTarget::Zone::ScrollbarThumb, 0, 0};
    }

    const auto [card_left, card_right] = GetCardColumnBoundsDip(vp);
    const PointF content_pt{pt.x - vp.left, pt.y - vp.top + scroll_y_dip_};
    for (size_t i = 0; i < rows_.size(); ++i) {
        const auto& row = rows_[i];
        if (content_pt.y < row.top_dip || content_pt.y > row.top_dip + row.height_dip) {
            continue;
        }

        if (row.kind == RowKind::Segmented) {
            if (!row.enabled) {
                continue;
            }
            for (size_t s = 0; s < row.segment_rects_dip.size(); ++s) {
                if (row.segment_rects_dip[s].Contains(content_pt)) {
                    return {HitTarget::Zone::RowSegment, i, s};
                }
            }
        } else if (row.kind == RowKind::Toggle) {
            if (row.enabled) {
                const RectF toggle_hit{
                    row.toggle_rect_dip.left - 6.0f,
                    row.toggle_rect_dip.top - 6.0f,
                    row.toggle_rect_dip.right + 6.0f,
                    row.toggle_rect_dip.bottom + 6.0f};
                if (toggle_hit.Contains(content_pt)) {
                    return {HitTarget::Zone::RowToggle, i, 0};
                }
            }
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                const auto& btn = row.buttons[b];
                if (!btn.hidden && btn.enabled && btn.hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::RowButton, i, b};
                }
            }
            if (row.row_clickable && row.on_row_click) {
                const RectF card_rc{
                    card_left,
                    row.top_dip,
                    card_right,
                    row.top_dip + row.height_dip};
                if (card_rc.Contains(content_pt)) {
                    return {HitTarget::Zone::RowBody, i, 0};
                }
            }
        } else if (row.kind == RowKind::Disclosure) {
            if (!row.enabled) {
                continue;
            }
            const RectF card_rc{
                card_left,
                row.top_dip,
                card_right,
                row.top_dip + row.height_dip};
            if (card_rc.Contains(content_pt)) {
                return {HitTarget::Zone::RowToggle, i, 0};
            }
        } else if (row.kind == RowKind::SpecGrid || row.kind == RowKind::AboutSpecCards) {
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (!row.buttons[b].hidden && row.buttons[b].enabled &&
                    row.buttons[b].hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::RowButton, i, b};
                }
            }
            for (size_t f = 0; f < row.spec_fields.size(); ++f) {
                const auto& sf = row.spec_fields[f];
                const bool can_copy = !sf.value.empty() &&
                    (!sf.copy_value.empty() || sf.value != L"\u2014");
                if (can_copy && sf.hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::SpecGridCell, i, f};
                }
            }
        } else if (row.kind == RowKind::WifiConnectCard) {
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (!row.buttons[b].hidden && row.buttons[b].enabled &&
                    row.buttons[b].hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::RowButton, i, b};
                }
            }
            if (row.checkable && row.enabled && row.checkbox_rect_dip.Contains(content_pt)) {
                return {HitTarget::Zone::RowCheckbox, i, 0};
            }
        } else if (row.kind == RowKind::WallpaperGallery) {
            for (size_t t = 0; t < row.gallery_tiles.size(); ++t) {
                if (row.gallery_tiles[t].hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::WallpaperGalleryItem, i, t};
                }
            }
        } else if (row.kind == RowKind::PowerTimeoutGrid) {
            for (size_t c = 0; c < row.grid_cells.size(); ++c) {
                if (row.grid_cells[c].card_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::GridCellButton, i, c};
                }
            }
        } else {
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (!row.buttons[b].hidden && row.buttons[b].enabled &&
                    row.buttons[b].hit_rect_dip.Contains(content_pt)) {
                    return {HitTarget::Zone::RowButton, i, b};
                }
            }
            if (row.checkable && row.enabled) {
                const RectF card_rc{
                    card_left,
                    row.top_dip,
                    card_right,
                    row.top_dip + row.height_dip};
                if (card_rc.Contains(content_pt)) {
                    return {HitTarget::Zone::RowCheckbox, i, 0};
                }
            } else if (row.row_clickable && row.enabled && row.on_row_click) {
                const RectF card_rc{
                    card_left,
                    row.top_dip,
                    card_right,
                    row.top_dip + row.height_dip};
                if (card_rc.Contains(content_pt)) {
                    return {HitTarget::Zone::RowBody, i, 0};
                }
            }
        }
    }

    return {};
}

void SettingsDialogWindow::SettingsRootWidget::ActivateHitTarget(const HitTarget& hit) {
    if (!owner_) return;

    switch (hit.zone) {
        case HitTarget::Zone::MinimizeButton:
            if (owner_->IsValid()) {
                core::SwapChainSurface::NotifyWindowBeforeMinimize(owner_->GetHwnd());
                ::ShowWindow(owner_->GetHwnd(), SW_MINIMIZE);
            }
            return;

        case HitTarget::Zone::CloseButton:
            owner_->RequestCloseWithUnsavedCheck();
            return;

        case HitTarget::Zone::NavItem: {
            const auto next_tab = static_cast<NavTab>(hit.primary_index);
            owner_->RequestSwitchNavTab(next_tab);
            return;
        }

        case HitTarget::Zone::RowSegment:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (hit.secondary_index < row.segments.size() &&
                    hit.secondary_index != row.active_segment &&
                    row.on_segment_selected) {
                    auto cb = row.on_segment_selected;
                    cb(hit.secondary_index);
                }
            }
            return;

        case HitTarget::Zone::RowToggle:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (row.enabled && row.on_toggle) {
                    const bool next_val = !row.toggle_on;
                    auto cb = row.on_toggle;
                    cb(next_val);
                }
            }
            return;

        case HitTarget::Zone::RowCheckbox:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (row.checkable && row.enabled && row.on_check) {
                    const bool next_val = !row.checked;
                    auto cb = row.on_check;
                    cb(next_val);
                }
            }
            return;

        case HitTarget::Zone::WallpaperGalleryItem:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (hit.secondary_index < row.gallery_tiles.size()) {
                    const std::wstring chosen_path = row.gallery_tiles[hit.secondary_index].path;
                    if (owner_ && !chosen_path.empty()) {
                        if (row.gallery_is_lock_screen) {
                            if (!owner_->lock_screen_busy_) {
                                owner_->ApplyLockScreenWallpaperPath(
                                    chosen_path, row.gallery_targets_portrait);
                            }
                        } else if (row.gallery_targets_portrait) {
                            owner_->ApplyPortraitWallpaperPath(chosen_path);
                        } else {
                            owner_->ApplyLandscapeWallpaperPath(chosen_path);
                        }
                    }
                }
            }
            return;

        case HitTarget::Zone::GridCellButton:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (hit.secondary_index < row.grid_cells.size()) {
                    const auto& cell = row.grid_cells[hit.secondary_index];
                    if (cell.on_click) {
                        const RectF vp = GetContentViewportRect();
                        const RectF local_btn_rc = cell.btn_rect_dip.Offset(
                            vp.left, vp.top - scroll_y_dip_);
                        const RectI screen_rc = LocalDipToScreenPx(local_btn_rc);
                        auto cb = cell.on_click;
                        cb(screen_rc);
                    }
                }
            }
            return;

        case HitTarget::Zone::RowBody:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (row.row_clickable && row.on_row_click &&
                    (row.enabled || row.kind == RowKind::Toggle)) {
                    auto cb = row.on_row_click;
                    cb();
                }
            }
            return;

        case HitTarget::Zone::SpecGridCell:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (hit.secondary_index < row.spec_fields.size()) {
                    const auto& f = row.spec_fields[hit.secondary_index];
                    const std::wstring& to_copy = !f.copy_value.empty() ? f.copy_value : f.value;
                    if (!to_copy.empty()) {
                        owner_->CopyTextToClipboardWithToast(to_copy, f.label);
                    }
                }
            }
            return;

        case HitTarget::Zone::RowButton:
            if (hit.primary_index < rows_.size()) {
                const auto& row = rows_[hit.primary_index];
                if (hit.secondary_index < row.buttons.size()) {
                    const auto& btn = row.buttons[hit.secondary_index];
                    if (btn.enabled && btn.on_click) {
                        const RectF vp = GetContentViewportRect();
                        const RectF local_btn_rc = btn.hit_rect_dip.Offset(
                            vp.left, vp.top - scroll_y_dip_);
                        const RectI screen_rc = LocalDipToScreenPx(local_btn_rc);
                        auto cb = btn.on_click;
                        cb(screen_rc);
                    }
                }
            }
            return;

        case HitTarget::Zone::ColorPickerPreset: {
            const auto& presets = (owner_->color_picker_target_ == ColorPickerTarget::AccentColor)
                ? GetAccentColorPresets()
                : GetSolidWallpaperPresets();
            if (hit.primary_index < presets.size()) {
                ApplyRgbFromPickerInput(presets[hit.primary_index], nullptr);
            }
            return;
        }

        case HitTarget::Zone::ModalKeepConfigToggle:
            owner_->keep_user_config_ = !owner_->keep_user_config_;
            modal_focus_slot_ = 2;
            if (owner_->mode_ == DialogMode::StandaloneUninstall) {
                Invalidate();
            } else {
                const RectF card_rc = GetModalCardRect(GetLocalBounds()).Inflate(6.0f, 6.0f);
                if (!card_rc.IsEmpty()) {
                    InvalidateLocalRect(card_rc);
                }
            }
            return;

        case HitTarget::Zone::ModalCancelBtn:
        case HitTarget::Zone::ModalBackdrop:
            if (owner_->mode_ == DialogMode::StandaloneUninstall) {
                owner_->HideDialog(true);
            } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                owner_->RevertPendingResolutionChange();
            } else {
                CloseActiveModal();
            }
            return;

        case HitTarget::Zone::ModalConfirmBtn:
            if (owner_->mode_ == DialogMode::StandaloneUninstall ||
                owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
                owner_->ExecuteConfirmedUninstall();
            } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
                owner_->ConfirmPendingResolutionChange();
            } else if (owner_->active_modal_ == OverlayModalKind::ExitLiteShellConfirm) {
                owner_->ExecuteConfirmedExitLiteShell();
            } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
                owner_->ExecuteConfirmedRestoreDefaults();
            } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
                owner_->ExecuteConfirmedUpdateDeploy();
            } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
                owner_->ExecuteConfirmedWuUninstall();
            } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
                owner_->ExecuteConfirmedWuPowerAction(true);
            } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
                owner_->ExecuteConfirmedWuPowerAction(false);
            } else if (owner_->active_modal_ == OverlayModalKind::VpnDeleteConfirm) {
                owner_->ExecuteConfirmedVpnDelete();
            } else if (owner_->active_modal_ == OverlayModalKind::NetResetStackConfirm) {
                owner_->ExecuteConfirmedNetResetStack();
            } else if (owner_->active_modal_ == OverlayModalKind::NetResetFullConfirm) {
                owner_->ExecuteConfirmedNetResetFull();
            } else if (owner_->active_modal_ == OverlayModalKind::NetRebootConfirm) {
                owner_->ExecuteConfirmedNetReboot();
            } else if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
                CommitActiveHoursPickerModal();
            } else if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
                CommitColorPickerModal();
            } else if (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt ||
                       owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt ||
                       owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt ||
                       owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt ||
                       owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt) {
                CommitTextPromptModal();
            } else if (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr) {
                if (!owner_->wifi_secret_loading_ &&
                    !owner_->wifi_secret_result_.password.empty()) {
                    owner_->CopyTextToClipboardWithToast(
                        owner_->wifi_secret_result_.password,
                        std::wstring(TrZhEn(L"Wi-Fi 密码", L"Wi-Fi password")));
                }
            }
            return;

        default:
            return;
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintHeaderBar(
    const ui::PaintContext& ctx,
    const RectF& local,
    std::wstring_view title_text,
    core::FluentIconGlyph icon_glyph) const {
    const RectF icon_rc{18.0f, 0.0f, 38.0f, kHeaderHeightDip};
    ctx.brushes->DrawIconGlyph(
        ctx.dc, icon_glyph, icon_rc, core::ThemeBrushRole::AccentTextFill, 16.0f);

    const float title_right_reserve = IsResizableMode() ? 190.0f : 100.0f;
    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
            title_text,
            core::TextFormatRole::BodyStrong,
            (std::max)(40.0f, local.Width() - title_right_reserve),
            kHeaderHeightDip,
            true)) {
        if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(44.0f, 0.0f), layout.Get(), fg);
        }
    }

    if (IsResizableMode()) {
        auto draw_win11_caption_btn = [&](const RectF& rc,
                                          core::FluentIconGlyph glyph,
                                          bool is_close,
                                          bool hov,
                                          bool prs) {
            if (hov || prs) {
                ID2D1Brush* bg_brush = nullptr;
                if (is_close) {
                    const ColorRgba close_red = prs
                        ? ColorRgba::FromBytes(178, 38, 26, 240)
                        : ColorRgba::FromBytes(196, 43, 28, 255);
                    bg_brush = ctx.brushes->GetOrCreateSolidBrush(close_red);
                } else {
                    bg_brush = ctx.brushes->GetBrush(
                        prs ? core::ThemeBrushRole::PressedOverlay
                            : core::ThemeBrushRole::HoverOverlay);
                }
                if (bg_brush != nullptr) {
                    ctx.dc->FillRectangle(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), bg_brush);
                }
            }
            const core::ThemeBrushRole fg_role = (is_close && (hov || prs))
                ? core::ThemeBrushRole::White
                : core::ThemeBrushRole::TextPrimary;
            ctx.brushes->DrawIconGlyph(ctx.dc, glyph, rc, fg_role, 10.0f);
        };

        draw_win11_caption_btn(
            GetMinimizeButtonRectLocal(),
            core::FluentIconGlyph::ChromeMinimize,
            false,
            hovered_.zone == HitTarget::Zone::MinimizeButton,
            pressed_.zone == HitTarget::Zone::MinimizeButton);
        draw_win11_caption_btn(
            GetMaximizeButtonRectLocal(),
            is_window_maximized_ ? core::FluentIconGlyph::ChromeRestore : core::FluentIconGlyph::ChromeMaximize,
            false,
            nc_max_btn_hovered_,
            nc_max_btn_pressed_);
        draw_win11_caption_btn(
            GetCloseButtonRectLocal(),
            core::FluentIconGlyph::ChromeClose,
            true,
            hovered_.zone == HitTarget::Zone::CloseButton,
            pressed_.zone == HitTarget::Zone::CloseButton);
    } else {
        // Top-right close button (compact modal dialog mode)
        const RectF close_rc = GetCloseButtonRectLocal();
        const bool close_hov = (hovered_.zone == HitTarget::Zone::CloseButton);
        const bool close_prs = (pressed_.zone == HitTarget::Zone::CloseButton);
        if (close_hov || close_prs) {
            const ColorRgba danger_fill = close_prs
                ? ColorRgba::FromBytes(178, 38, 26, 240)
                : ColorRgba::FromBytes(196, 43, 28, 255);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(danger_fill)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(close_rc.left, close_rc.top, close_rc.right, close_rc.bottom),
                        6.0f,
                        6.0f),
                    br);
            }
        }
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            core::FluentIconGlyph::ChromeClose,
            close_rc,
            (close_hov || close_prs) ? core::ThemeBrushRole::White : core::ThemeBrushRole::TextPrimary,
            11.0f);
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintNavigationSidebar(
    const ui::PaintContext& ctx,
    const RectF& /*local*/,
    bool is_dark) const {
    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    const auto visible_tabs = GetVisibleNavTabs();
    for (size_t vis_idx = 0; vis_idx < visible_tabs.size(); ++vis_idx) {
        const NavTab tab_id = visible_tabs[vis_idx];
        const size_t tab_raw = static_cast<size_t>(tab_id);
        const RectF rc = GetNavItemRect(vis_idx);
        if (has_clip && !rc.Inflate(2.0f, kNavDividerHeightDip + 2.0f).Intersects(ctx.clip_rect_dip)) {
            continue;
        }
        if (HasNavDividerBefore(tab_id)) {
            const float div_y = rc.top - (kNavDividerHeightDip + kNavRowGapDip) * 0.5f;
            const ColorRgba div_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.09f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.09f};
            if (auto* div_br = ctx.brushes->GetOrCreateSolidBrush(div_col)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(rc.left + 8.0f, div_y, rc.right - 8.0f, div_y + 1.0f),
                    div_br);
            }
        }
        const bool selected = (owner_->active_tab_ == tab_id);
        const bool hovered =
            (hovered_.zone == HitTarget::Zone::NavItem && hovered_.primary_index == tab_raw);
        const bool pressed =
            (pressed_.zone == HitTarget::Zone::NavItem && pressed_.primary_index == tab_raw);

        if (selected || hovered || pressed) {
            ColorRgba fill = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, selected ? 0.09f : (pressed ? 0.05f : 0.06f)}
                : ColorRgba{0.0f, 0.0f, 0.0f, selected ? 0.065f : (pressed ? 0.035f : 0.045f)};
            FillRoundedRectZeroCurve(
                ctx, D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 6.0f, fill);
        }

        if (selected) {
            if (auto* acc_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
                const float ind_h = 16.0f;
                const float ind_top = rc.Center().y - ind_h * 0.5f;
                ctx.dc->FillRectangle(
                    D2D1::RectF(rc.left + 2.0f, ind_top, rc.left + 5.0f, ind_top + ind_h),
                    acc_br);
            }
        }

        const RectF ic_rc{rc.left + 10.0f, rc.top, rc.left + 34.0f, rc.bottom};
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            kNavTabs[tab_raw].icon,
            ic_rc,
            selected ? core::ThemeBrushRole::AccentTextFill : core::ThemeBrushRole::TextPrimary,
            15.0f);

        const std::wstring_view label = TrZhEn(kNavTabs[tab_raw].zh, kNavTabs[tab_raw].en);
        if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                label,
                core::TextFormatRole::Body,
                rc.Width() - 42.0f,
                rc.Height(),
                true)) {
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 38.0f, rc.top), layout.Get(), fg);
            }
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintToggleSwitch(
    const ui::PaintContext& ctx,
    const RectF& rc,
    bool is_on,
    bool is_hovered,
    bool is_dark,
    bool flat_rect,
    bool is_enabled) const {
    // Track uses zero-curve 9-slice rounded fill (0 D2D curve primitives -> immune to Adreno
    // ~20-curve dynamic VB cliff); circular thumb uses Segoe Fluent Icons CircleFill (0xEA3B).
    const D2D1_RECT_F track_rc = D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
    const float track_r = rc.Height() * 0.5f;

    if (!is_enabled) {
        const ColorRgba track_fill = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.045f};
        if (flat_rect) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(track_fill)) {
                ctx.dc->FillRectangle(track_rc, br);
            }
        } else {
            FillRoundedRectZeroCurve(ctx, track_rc, track_r, track_fill);
        }
        const ColorRgba knob_col = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.28f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.24f};
        const RectF krc = is_on
            ? RectF{rc.right - 20.0f, rc.top, rc.right, rc.bottom}
            : RectF{rc.left, rc.top, rc.left + 20.0f, rc.bottom};
        if (auto* kbr = ctx.brushes->GetOrCreateSolidBrush(knob_col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 10.5f);
        }
        return;
    }

    if (is_on) {
        ColorRgba fill = ctx.brushes->GetBrushColor(
            is_hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
        if (flat_rect) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                ctx.dc->FillRectangle(track_rc, br);
            }
        } else {
            FillRoundedRectZeroCurve(ctx, track_rc, track_r, fill);
        }
        const RectF krc{rc.right - 20.0f, rc.top, rc.right, rc.bottom};
        if (auto* kbr = ctx.brushes->GetBrush(core::ThemeBrushRole::AccentText)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 11.5f);
        }
    } else {
        const ColorRgba track_fill = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, is_hovered ? 0.17f : 0.12f}
            : ColorRgba{0.0f, 0.0f, 0.0f, is_hovered ? 0.145f : 0.10f};
        if (flat_rect) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(track_fill)) {
                ctx.dc->FillRectangle(track_rc, br);
            }
        } else {
            FillRoundedRectZeroCurve(ctx, track_rc, track_r, track_fill);
        }
        const ColorRgba knob_col = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, is_hovered ? 0.92f : 0.80f}
            : ColorRgba{1.0f, 1.0f, 1.0f, 0.98f};
        const RectF krc{rc.left, rc.top, rc.left + 20.0f, rc.bottom};
        if (auto* kbr = ctx.brushes->GetOrCreateSolidBrush(knob_col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, krc, kbr, 10.5f);
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintInlineButton(
    const ui::PaintContext& ctx,
    const InlineActionBtn& btn,
    const RectF& rc,
    bool hovered,
    bool pressed,
    bool is_dark,
    bool flat_rect) const {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 5.0f, 5.0f);

    ColorRgba fill{};
    ColorRgba fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);

    if (!btn.enabled) {
        fill = is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.04f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.035f};
        fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextDisabled);
    } else if (btn.danger && (hovered || pressed || !btn.label.empty())) {
        if (btn.label.empty()) {
            fill = hovered
                ? ColorRgba{0.85f, 0.21f, 0.24f, pressed ? 0.28f : 0.18f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
            fg = ctx.brushes->GetBrushColor(
                hovered ? core::ThemeBrushRole::Danger : core::ThemeBrushRole::TextSecondary);
        } else {
            fill = hovered
                ? ColorRgba{0.85f, 0.21f, 0.24f, pressed ? 0.90f : 1.0f}
                : ColorRgba{0.85f, 0.21f, 0.24f, is_dark ? 0.22f : 0.14f};
            fg = hovered
                ? ColorRgba{1.0f, 1.0f, 1.0f, 1.0f}
                : ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
        }
    } else if (btn.accent) {
        fill = ctx.brushes->GetBrushColor(
            hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
        if (pressed) fill.a *= 0.85f;
        fg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentText);
    } else if (btn.text_link) {
        // Zero curved primitives at rest (Adreno <=18 curve budget); subtle pill on hover/press only.
        fill = (hovered || pressed)
            ? (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, pressed ? 0.06f : 0.10f}
                       : ColorRgba{0.0f, 0.0f, 0.0f, pressed ? 0.08f : 0.055f})
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.0f};
        fg = ctx.brushes->GetBrushColor(
            hovered ? core::ThemeBrushRole::AccentLight : core::ThemeBrushRole::Accent);
    } else {
        fill = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, pressed ? 0.06f : (hovered ? 0.145f : 0.095f)}
            : ColorRgba{0.0f, 0.0f, 0.0f, pressed ? 0.105f : (hovered ? 0.082f : 0.056f)};
    }

    if (fill.a > 0.005f) {
        const D2D1_RECT_F btn_rect = D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom);
        if (flat_rect) {
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                ctx.dc->FillRectangle(btn_rect, br);
            }
        } else {
            FillRoundedRectZeroCurve(ctx, btn_rect, 5.0f, fill);
        }
    }

    auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg);
    if (!fg_br) return;

    if (btn.has_color_preview) {
        constexpr float kSwatchSizeDip = 14.0f;
        constexpr float kSwatchGapDip = 8.0f;
        const float sw_x = rc.left + 9.0f;
        const float sw_y = rc.top + (rc.Height() - kSwatchSizeDip) * 0.5f;
        // Crisp square swatch via FillRectangle (zero curved primitives)
        const ColorRgba sw_bd = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.28f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.22f};
        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(sw_bd)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(sw_x - 1.0f, sw_y - 1.0f, sw_x + kSwatchSizeDip + 1.0f, sw_y + kSwatchSizeDip + 1.0f),
                bbr);
        }
        const ColorRgba sw_col{btn.preview_color.r, btn.preview_color.g, btn.preview_color.b, 1.0f};
        if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(sw_col)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(sw_x, sw_y, sw_x + kSwatchSizeDip, sw_y + kSwatchSizeDip),
                sbr);
        }
        const float text_x = sw_x + kSwatchSizeDip + kSwatchGapDip;
        const float text_w = (std::max)(8.0f, rc.right - text_x - 8.0f);
        if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                btn.label, core::TextFormatRole::Monospace, text_w, rc.Height(), true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, rc.top), layout.Get(), fg_br);
        }
        return;
    }

    if (btn.label.empty()) {
        if (btn.icon != core::FluentIconGlyph::None) {
            ctx.brushes->DrawIconGlyph(ctx.dc, btn.icon, rc, fg_br, 14.0f);
        }
        return;
    }

    if (btn.icon == core::FluentIconGlyph::None) {
        if (btn.dropdown_chevron) {
            constexpr float kChevronRightPad = 6.0f;
            constexpr float kChevronBoxW = 14.0f;
            constexpr float kChevronReserve = 22.0f;
            const RectF chev_rc{
                rc.right - kChevronRightPad - kChevronBoxW,
                rc.top,
                rc.right - kChevronRightPad,
                rc.bottom};
            auto* chev_br = btn.enabled
                ? ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)
                : fg_br;
            if (chev_br) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc, core::FluentIconGlyph::ChevronDown, chev_rc, chev_br, 9.5f);
            }

            const float avail_w = (std::max)(8.0f, rc.Width() - 8.0f - kChevronReserve);
            const float sym_w = rc.Width() - kChevronReserve * 2.0f;
            float draw_left = rc.left + 8.0f;
            IDWriteTextFormat* cap_center =
                GetCenteredTextFormat(ctx.brushes, core::TextFormatRole::Caption);

            if (auto measure = ctx.brushes->GetOrCreateTextLayout(
                    btn.label, cap_center, avail_w, rc.Height(), true)) {
                IDWriteTextLayout* draw_layout = measure.Get();
                Microsoft::WRL::ComPtr<IDWriteTextLayout> sym_layout;
                DWRITE_TEXT_METRICS tm{};
                if (sym_w >= 8.0f && SUCCEEDED(measure->GetMetrics(&tm)) && (tm.width + 1.0f) <= sym_w) {
                    if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                            btn.label, cap_center, sym_w, rc.Height(), true)) {
                        draw_left = rc.left + kChevronReserve;
                        sym_layout = std::move(sl);
                        draw_layout = sym_layout.Get();
                    }
                }
                ctx.dc->DrawTextLayout(D2D1::Point2F(draw_left, rc.top), draw_layout, fg_br);
            }
            return;
        }

        const float text_w = (std::max)(8.0f, rc.Width() - 8.0f);
        IDWriteTextFormat* cap_center =
            GetCenteredTextFormat(ctx.brushes, core::TextFormatRole::Caption);
        if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                btn.label, cap_center, text_w, rc.Height(), true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 4.0f, rc.top), layout.Get(), fg_br);
        }
        return;
    }

    constexpr float kIconBoxWidthDip = 16.0f;
    constexpr float kIconTextGapDip = 4.0f;
    const float max_text_w =
        (std::max)(8.0f, rc.Width() - 12.0f - kIconBoxWidthDip - kIconTextGapDip);
    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
            btn.label, core::TextFormatRole::Caption, max_text_w, rc.Height(), true)) {
        DWRITE_TEXT_METRICS tm{};
        float measured_w = max_text_w;
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            measured_w = std::clamp(
                std::ceil(tm.widthIncludingTrailingWhitespace), 0.0f, max_text_w);
        }
        const float group_w = kIconBoxWidthDip + kIconTextGapDip + measured_w;
        const float start_x =
            rc.left + (std::max)(6.0f, std::round((rc.Width() - group_w) * 0.5f));
        const RectF ic_rc{start_x, rc.top, start_x + kIconBoxWidthDip, rc.bottom};
        ctx.brushes->DrawIconGlyph(ctx.dc, btn.icon, ic_rc, fg_br, 13.0f);
        ctx.dc->DrawTextLayout(
            D2D1::Point2F(ic_rc.right + kIconTextGapDip, rc.top), layout.Get(), fg_br);
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintContentViewport(
    const ui::PaintContext& ctx,
    const RectF& /*local*/,
    bool is_dark) const {
    const RectF vp = GetContentViewportRect();
    // Pixel-snapped hardware scissor clip via core::PushPixelSnappedClip (keeps D2D on
    // RSSetScissorRects and avoids unreclaimable CPU Private Commit retention from repeated
    // fractional-pixel PER_PRIMITIVE clips; Design.md §4.2).
    core::PushPixelSnappedClip(ctx.dc, vp, ctx.scale_factor);

    const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
    const float vis_top = has_clip ? (std::max)(vp.top, ctx.clip_rect_dip.top) : vp.top;
    const float vis_bot = has_clip ? (std::min)(vp.bottom, ctx.clip_rect_dip.bottom) : vp.bottom;

    const float ox = vp.left;
    const float oy = vp.top - scroll_y_dip_;
    const auto [card_col_left, card_col_right] = GetCardColumnBoundsDip(vp);
    const float card_left = ox + card_col_left;
    const float card_right = ox + card_col_right;

    // Win11-style bold Page Title Header aligned cleanly with the card column
    if (owner_ != nullptr) {
        const size_t tab_idx = static_cast<size_t>(owner_->active_tab_);
        if (tab_idx < kNavTabs.size()) {
            const std::wstring_view page_title =
                TrZhEn(kNavTabs[tab_idx].zh, kNavTabs[tab_idx].en);
            const float title_y = oy + kContentPadTopDip;
            if (title_y + 36.0f >= vis_top - 2.0f && title_y <= vis_bot + 2.0f) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        page_title,
                        core::TextFormatRole::Header,
                        (std::max)(60.0f, card_right - card_left),
                        34.0f,
                        true)) {
                    if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(card_left + 2.0f, title_y),
                            layout.Get(),
                            fg);
                    }
                }
            }
        }
    }

    const bool glass = owner_->backdrop_active_;
    const ColorRgba card_fill = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, glass ? 0.062f : 0.052f}
        : (glass ? ColorRgba{1.0f, 1.0f, 1.0f, 0.72f}
                 : ColorRgba{0.0f, 0.0f, 0.0f, 0.036f});
    ID2D1SolidColorBrush* card_br = ctx.brushes->GetOrCreateSolidBrush(card_fill);
    ID2D1SolidColorBrush* text_pri = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
    ID2D1SolidColorBrush* text_sec = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);

    const bool under_modal = (owner_ != nullptr && owner_->active_modal_ != OverlayModalKind::None);

    // Render 1 grouped rounded card per contiguous section block via zero-curve 9-slice sprites
    // so all cards keep consistent rounded corners without consuming Adreno's dynamic curve VB.
    auto breaks_card_group = [](const SettingRow& r) noexcept {
        return r.kind == RowKind::SectionHeader ||
               r.kind == RowKind::AboutHero ||
               r.kind == RowKind::AboutSpecCards ||
               r.spec_frameless;
    };
    {
        size_t idx = 0;
        while (idx < rows_.size()) {
            if (breaks_card_group(rows_[idx])) {
                ++idx;
                continue;
            }
            size_t end_idx = idx;
            while (end_idx + 1 < rows_.size() && !breaks_card_group(rows_[end_idx + 1])) {
                ++end_idx;
            }
            const float g_top = oy + rows_[idx].top_dip;
            const float g_bot = oy + rows_[end_idx].top_dip + rows_[end_idx].height_dip;
            if (g_bot > vis_top - 2.0f && g_top < vis_bot + 2.0f) {
                const D2D1_RECT_F group_rc = D2D1::RectF(card_left, g_top, card_right, g_bot);
                if (under_modal) {
                    if (card_br) ctx.dc->FillRectangle(group_rc, card_br);
                } else {
                    FillRoundedRectZeroCurve(ctx, group_rc, kCardRadiusDip, card_fill);
                }
            }
            idx = end_idx + 1;
        }
    }

    const ColorRgba sep_col = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
        : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
    ID2D1SolidColorBrush* row_sep_br = ctx.brushes->GetOrCreateSolidBrush(sep_col);

    for (size_t i = 0; i < rows_.size(); ++i) {
        const auto& row = rows_[i];
        const float row_top = oy + row.top_dip;
        const float row_bot = row_top + row.height_dip;
        if (row_bot <= vis_top - 2.0f || row_top >= vis_bot + 2.0f) {
            continue;
        }

        if (row.kind == RowKind::SectionHeader) {
            float right_limit = card_right;
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                if (!row.stack_header_buttons) {
                    right_limit = (std::min)(right_limit, brc.left - 8.0f);
                }
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }

            if (row.subtitle.empty()) {
                const float title_h = row.stack_header_buttons ? kSectionHeaderHeightDip : row.height_dip;
                if (text_pri) {
                    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                            row.title,
                            core::TextFormatRole::BodyStrong,
                            (std::max)(40.0f, right_limit - card_left),
                            title_h,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top), layout.Get(), text_pri);
                    }
                }
            } else {
                if (text_pri) {
                    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                            row.title,
                            core::TextFormatRole::BodyStrong,
                            (std::max)(40.0f, right_limit - card_left),
                            22.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top + 2.0f), layout.Get(), text_pri);
                    }
                }
                if (text_sec) {
                    if (auto slayout = ctx.brushes->GetOrCreateTextLayout(
                            row.subtitle,
                            core::TextFormatRole::Caption,
                            (std::max)(40.0f, card_right - card_left - 4.0f),
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 2.0f, row_top + 33.0f), slayout.Get(), text_sec);
                    }
                }
            }
            continue;
        }

        if (row.is_child_row) {
            const ColorRgba child_bg = is_dark
                ? ColorRgba{0.0f, 0.0f, 0.0f, 0.14f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.024f};
            if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(child_bg)) {
                ctx.dc->FillRectangle(D2D1::RectF(card_left, row_top, card_right, row_bot), cbr);
            }
        }

        if (i > 0 && !breaks_card_group(rows_[i - 1]) &&
            !breaks_card_group(row) && row_sep_br) {
            const float sep_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
            ctx.dc->FillRectangle(
                D2D1::RectF(sep_left, row_top - 1.0f, card_right - 14.0f, row_top),
                row_sep_br);
        }

        if (row.kind == RowKind::EmptyHint) {
            const float hint_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
            if (text_sec) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        row.title,
                        core::TextFormatRole::Caption,
                        (std::max)(40.0f, (card_right - hint_left) - 14.0f),
                        row.height_dip,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(hint_left, row_top), layout.Get(), text_sec);
                }
            }
            continue;
        }

        if (row.kind == RowKind::ButtonStrip) {
            if (text_pri && !row.title.empty()) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        row.title,
                        core::TextFormatRole::Body,
                        (std::max)(40.0f, (card_right - card_left) - 28.0f),
                        24.0f,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 14.0f, row_top + 4.0f), layout.Get(), text_pri);
                }
            }
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::TagChips) {
            const float text_w = (std::max)(40.0f, (card_right - card_left) - 28.0f);
            if (text_pri) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        row.title, core::TextFormatRole::Body, text_w, 20.0f, true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(card_left + 14.0f, row_top + 10.0f),
                        layout.Get(),
                        text_pri);
                }
            }
            if (row.buttons.empty()) {
                if (text_sec && !row.subtitle.empty()) {
                    if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                            row.subtitle, core::TextFormatRole::Caption, text_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(card_left + 14.0f, row_top + 32.0f),
                            layout.Get(),
                            text_sec);
                    }
                }
            } else {
                for (size_t b = 0; b < row.buttons.size(); ++b) {
                    const auto& chip = row.buttons[b];
                    const RectF crc = chip.hit_rect_dip.Offset(ox, oy);
                    const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                      hovered_.primary_index == i && hovered_.secondary_index == b);
                    const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                      pressed_.primary_index == i && pressed_.secondary_index == b);

                    const float r_pill = crc.Height() * 0.5f;
                    const D2D1_RECT_F chip_rect = D2D1::RectF(crc.left, crc.top, crc.right, crc.bottom);

                    ColorRgba chip_bg = is_dark
                        ? (prs ? ColorRgba{1.0f, 1.0f, 1.0f, 0.16f}
                               : (hov ? ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                                      : ColorRgba{1.0f, 1.0f, 1.0f, 0.07f}))
                        : (prs ? ColorRgba{0.0f, 0.0f, 0.0f, 0.12f}
                               : (hov ? ColorRgba{0.0f, 0.0f, 0.0f, 0.08f}
                                      : ColorRgba{0.0f, 0.0f, 0.0f, 0.045f}));
                    if (under_modal) {
                        if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(chip_bg)) {
                            ctx.dc->FillRectangle(chip_rect, bg_br);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, chip_rect, r_pill, chip_bg);
                    }

                    const float close_w = 18.0f;
                    const float label_x = crc.left + 10.0f;
                    const float label_w = (std::max)(12.0f, crc.Width() - 10.0f - close_w - 4.0f);
                    if (text_pri) {
                        if (auto layout = ctx.brushes->CreateTextLayout(
                                chip.label, core::TextFormatRole::Caption, label_w, crc.Height(), true)) {
                            layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(label_x, crc.top),
                                layout.Get(),
                                text_pri);
                        }
                    }

                    const RectF x_rc = RectF::FromXYWH(
                        crc.right - close_w - 4.0f,
                        crc.top,
                        close_w,
                        crc.Height());
                    ID2D1SolidColorBrush* x_br = hov
                        ? ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)
                        : text_sec;
                    if (x_br) {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            core::FluentIconGlyph::Cancel,
                            x_rc,
                            x_br,
                            9.5f);
                    }
                }
            }
            continue;
        }

        if (row.kind == RowKind::ActionPair && row.spec_frameless) {
            const float inner_left = card_left + 2.0f;
            const float inner_w = (std::max)(180.0f, (card_right - inner_left) - 2.0f);
            const float label_col_w = std::clamp(
                I18n::IsEnglish() ? 132.0f : 120.0f,
                88.0f,
                inner_w * 0.36f);
            const float val_x = inner_left + label_col_w + 14.0f;

            float right_limit = card_right;
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                right_limit = (std::min)(right_limit, brc.left - 12.0f);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }

            if (text_sec && !row.title.empty()) {
                if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                        row.title, core::TextFormatRole::Body, label_col_w, row.height_dip, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top), ll.Get(), text_sec);
                }
            }

            float cur_x = val_x;
            if (!row.badge_text.empty() && cur_x < right_limit) {
                constexpr float kBadgeH = 20.0f;
                const float badge_w = std::clamp(EstimateTextWidthDip(row.badge_text) + 14.0f, 44.0f, 124.0f);
                const float clamped_bw = (std::min)(badge_w, right_limit - cur_x);
                if (clamped_bw >= 24.0f) {
                    const float by = row_top + std::round((row.height_dip - kBadgeH) * 0.5f);
                    ColorRgba badge_bg{};
                    core::ThemeBrushRole badge_fg_role = core::ThemeBrushRole::TextPrimary;
                    switch (row.badge_tone) {
                        case 1:
                            badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Success);
                            badge_bg.a = is_dark ? 0.22f : 0.16f;
                            badge_fg_role = core::ThemeBrushRole::Success;
                            break;
                        case 2:
                            badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Warning);
                            badge_bg.a = is_dark ? 0.24f : 0.18f;
                            badge_fg_role = core::ThemeBrushRole::Warning;
                            break;
                        case 3:
                            badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
                            badge_bg.a = is_dark ? 0.24f : 0.16f;
                            badge_fg_role = core::ThemeBrushRole::Danger;
                            break;
                        case 4:
                            badge_bg = is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f}
                                               : ColorRgba{0.0f, 0.0f, 0.0f, 0.07f};
                            badge_fg_role = core::ThemeBrushRole::TextSecondary;
                            break;
                        case 0:
                        default:
                            badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                            badge_bg.a = is_dark ? 0.20f : 0.14f;
                            badge_fg_role = core::ThemeBrushRole::TextPrimary;
                            break;
                    }
                    const D2D1_RECT_F badge_d2d = D2D1::RectF(cur_x, by, cur_x + clamped_bw, by + kBadgeH);
                    if (under_modal) {
                        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(badge_bg)) {
                            ctx.dc->FillRectangle(badge_d2d, bbr);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, badge_d2d, 4.0f, badge_bg);
                    }
                    if (auto bl = ctx.brushes->CreateTextLayout(
                            row.badge_text, core::TextFormatRole::Caption,
                            (std::max)(1.0f, clamped_bw - 8.0f), kBadgeH, true)) {
                        bl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        bl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        if (auto* afg = ctx.brushes->GetBrush(badge_fg_role)) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(cur_x + 4.0f, by), bl.Get(), afg);
                        }
                    }
                    cur_x += clamped_bw + 10.0f;
                }
            }

            if (text_pri && !row.subtitle.empty() && right_limit - cur_x > 24.0f) {
                if (auto vl = ctx.brushes->GetOrCreateTextLayout(
                        row.subtitle, core::TextFormatRole::Body, right_limit - cur_x, row.height_dip, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(cur_x, row_top), vl.Get(), text_pri);
                }
            }
            continue;
        }

        if (row.kind == RowKind::WallpaperPreview) {
            const auto orient = core::QueryMonitorOrientationAspect(owner_ ? owner_->active_monitor_ : nullptr);
            float desired_btn_w = 104.0f;
            if (!row.buttons.empty()) {
                desired_btn_w = ComputeInlineButtonWidthDip(row.buttons[0]);
            }
            const WallpaperPreviewLayout pl = ComputeWallpaperPreviewLayout(
                card_left,
                card_right,
                orient.actual_aspect,
                row.wallpaper_preview_has_portrait,
                desired_btn_w);

            const float main_x = pl.main_x;
            const float main_y = row_top + pl.main_y_rel;
            const float main_w = pl.main_w;
            const float main_h = pl.main_h;
            const D2D1_RECT_F main_rc = D2D1::RectF(main_x, main_y, main_x + main_w, main_y + main_h);

            auto draw_thumb_entry = [&](WallpaperThumbEntry& entry, const D2D1_RECT_F& dest_rc) -> bool {
                if ((entry.pixels.empty() && !entry.bitmap) || entry.px_w == 0u || entry.px_h == 0u) {
                    return false;
                }
                if (entry.bitmap_dc != ctx.dc) {
                    entry.bitmap.Reset();
                    entry.bitmap_dc = ctx.dc;
                }
                if (!entry.bitmap && !entry.pixels.empty()) {
                    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                        D2D1_BITMAP_OPTIONS_NONE,
                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                        96.0f,
                        96.0f);
                    if (SUCCEEDED(ctx.dc->CreateBitmap(
                            D2D1::SizeU(entry.px_w, entry.px_h),
                            entry.pixels.data(),
                            entry.px_w * 4u,
                            &props,
                            &entry.bitmap)) && entry.bitmap) {
                        entry.pixels.clear();
                        entry.pixels.shrink_to_fit();
                    }
                }
                if (entry.bitmap) {
                    ctx.dc->DrawBitmap(
                        entry.bitmap.Get(),
                        dest_rc,
                        1.0f,
                        smooth_scroll_.IsAnimating()
                            ? D2D1_INTERPOLATION_MODE_LINEAR
                            : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    return true;
                }
                return false;
            };

            if (row.wallpaper_preview_is_solid && !row.wallpaper_preview_is_lock_screen) {
                if (under_modal) {
                    if (auto* sb = ctx.brushes->GetOrCreateSolidBrush(row.wallpaper_preview_solid_color)) {
                        ctx.dc->FillRectangle(main_rc, sb);
                    }
                } else {
                    FillRoundedRectZeroCurve(ctx, main_rc, 6.0f, row.wallpaper_preview_solid_color);
                }
            } else {
                bool drew_main = (owner_ != nullptr) &&
                    draw_thumb_entry(
                        row.wallpaper_preview_is_lock_screen ? owner_->pers_lock_main_ : owner_->pers_wp_main_,
                        main_rc);
                if (!drew_main) {
                    const ColorRgba ph_col = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                        : ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
                    if (under_modal) {
                        if (auto* pb = ctx.brushes->GetOrCreateSolidBrush(ph_col)) {
                            ctx.dc->FillRectangle(main_rc, pb);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, main_rc, 6.0f, ph_col);
                    }
                }
            }

            // Miniature Win11 preview overlay (adapts cleanly to both landscape and portrait preview rects)
            const ColorRgba accent_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
            const ColorRgba win_bg = is_dark
                ? ColorRgba{0.13f, 0.13f, 0.15f, 0.92f}
                : ColorRgba{0.97f, 0.97f, 0.98f, 0.94f};
            const ColorRgba win_line = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.22f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.16f};
            const ColorRgba tb_bg = is_dark
                ? ColorRgba{0.10f, 0.10f, 0.12f, 0.86f}
                : ColorRgba{0.95f, 0.96f, 0.98f, 0.88f};

            auto draw_lock_clock_overlay = [&](const D2D1_RECT_F& rc, bool compact) {
                const float rw = rc.right - rc.left;
                const float rh = rc.bottom - rc.top;
                SYSTEMTIME st{};
                ::GetLocalTime(&st);
                const std::wstring clock_text = std::format(L"{:02d}:{:02d}", st.wHour, st.wMinute);
                const core::TextFormatRole role =
                    (compact || rw < 96.0f) ? core::TextFormatRole::Subtitle : core::TextFormatRole::Title;
                const float text_h = (role == core::TextFormatRole::Subtitle) ? 22.0f : 30.0f;
                IDWriteTextFormat* clock_fmt = GetCenteredTextFormat(ctx.brushes, role);
                if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                        clock_text, clock_fmt, (std::max)(24.0f, rw - 10.0f), text_h, true)) {
                    const float clock_y = rc.top + std::round(rh * 0.20f);
                    if (auto* shb = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.42f})) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 5.0f, clock_y + 1.0f), tl.Get(), shb);
                    }
                    if (auto* wtb = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left + 5.0f, clock_y), tl.Get(), wtb);
                    }
                    const float bar_w = std::round((std::min)(54.0f, rw * 0.36f));
                    const float bar_x = rc.left + (rw - bar_w) * 0.5f;
                    const float bar_y = clock_y + text_h + 1.0f;
                    if (auto* shb = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.30f})) {
                        ctx.dc->FillRectangle(D2D1::RectF(bar_x, bar_y + 1.0f, bar_x + bar_w, bar_y + 4.0f), shb);
                    }
                    if (auto* dbb = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.82f})) {
                        ctx.dc->FillRectangle(D2D1::RectF(bar_x, bar_y, bar_x + bar_w, bar_y + 3.0f), dbb);
                    }
                }
            };

            auto draw_desktop_overlay = [&](const D2D1_RECT_F& rc, bool draw_mini_window) {
                const float rw = rc.right - rc.left;
                const float rh = rc.bottom - rc.top;
                const bool is_tall = (rh > rw);
                if (draw_mini_window) {
                    const float mw = std::round(rw * (is_tall ? 0.62f : 0.36f));
                    const float mh = std::round(rh * (is_tall ? 0.34f : 0.42f));
                    const float pad_x = is_tall ? 9.0f : 12.0f;
                    const float pad_y = is_tall ? 12.0f : 12.0f;
                    const D2D1_RECT_F mini_win = D2D1::RectF(
                        rc.left + pad_x, rc.top + pad_y, rc.left + pad_x + mw, rc.top + pad_y + mh);
                    if (auto* wb = ctx.brushes->GetOrCreateSolidBrush(win_bg)) {
                        ctx.dc->FillRectangle(mini_win, wb);
                    }
                    if (auto* lb = ctx.brushes->GetOrCreateSolidBrush(win_line)) {
                        ctx.dc->DrawRectangle(mini_win, lb, 1.0f);
                        ctx.dc->FillRectangle(
                            D2D1::RectF(mini_win.left + 6.0f, mini_win.top + 8.0f, mini_win.left + mw * 0.56f, mini_win.top + 12.0f),
                            lb);
                        ctx.dc->FillRectangle(
                            D2D1::RectF(mini_win.left + 6.0f, mini_win.top + 16.0f, mini_win.right - 7.0f, mini_win.top + 20.0f),
                            lb);
                    }
                    if (auto* ab = ctx.brushes->GetOrCreateSolidBrush(accent_col)) {
                        const float accent_r = (std::min)(mini_win.right - 6.0f, mini_win.left + 26.0f);
                        ctx.dc->FillRectangle(
                            D2D1::RectF(mini_win.left + 6.0f, mini_win.bottom - 12.0f, accent_r, mini_win.bottom - 6.0f),
                            ab);
                    }
                }
                const float tb_pad = is_tall ? 4.0f : 6.0f;
                const D2D1_RECT_F tb_rc = D2D1::RectF(
                    rc.left + tb_pad, rc.bottom - 13.0f, rc.right - tb_pad, rc.bottom - 4.0f);
                if (auto* tbb = ctx.brushes->GetOrCreateSolidBrush(tb_bg)) {
                    ctx.dc->FillRectangle(tb_rc, tbb);
                }
                const float cx = rc.left + rw * 0.5f;
                const float iy = tb_rc.top + 2.5f;
                if (is_tall) {
                    if (auto* ab = ctx.brushes->GetOrCreateSolidBrush(accent_col)) {
                        ctx.dc->FillRectangle(D2D1::RectF(cx - 9.0f, iy, cx - 5.0f, iy + 4.0f), ab);
                    }
                    if (auto* lb = ctx.brushes->GetOrCreateSolidBrush(win_line)) {
                        ctx.dc->FillRectangle(D2D1::RectF(cx - 2.0f, iy, cx + 2.0f, iy + 4.0f), lb);
                        ctx.dc->FillRectangle(D2D1::RectF(cx + 5.0f, iy, cx + 9.0f, iy + 4.0f), lb);
                    }
                } else {
                    if (auto* ab = ctx.brushes->GetOrCreateSolidBrush(accent_col)) {
                        ctx.dc->FillRectangle(D2D1::RectF(cx - 15.0f, iy, cx - 10.0f, iy + 5.0f), ab);
                    }
                    if (auto* lb = ctx.brushes->GetOrCreateSolidBrush(win_line)) {
                        ctx.dc->FillRectangle(D2D1::RectF(cx - 6.5f, iy, cx - 1.5f, iy + 5.0f), lb);
                        ctx.dc->FillRectangle(D2D1::RectF(cx + 1.5f, iy, cx + 6.5f, iy + 5.0f), lb);
                        ctx.dc->FillRectangle(D2D1::RectF(cx + 10.0f, iy, cx + 15.0f, iy + 5.0f), lb);
                    }
                }
            };

            if (row.wallpaper_preview_is_lock_screen) {
                draw_lock_clock_overlay(main_rc, false);
            } else {
                draw_desktop_overlay(main_rc, true);
            }

            // Side-by-side paired orientation preview at exact inverted monitor aspect ratio
            if (pl.show_portrait && owner_ != nullptr) {
                const D2D1_RECT_F sec_rc = D2D1::RectF(
                    pl.port_x, main_y, pl.port_x + pl.port_w, main_y + pl.port_h);
                WallpaperThumbEntry& sec_entry = row.wallpaper_preview_is_lock_screen
                    ? owner_->pers_lock_secondary_
                    : owner_->pers_wp_portrait_;
                if (!draw_thumb_entry(sec_entry, sec_rc)) {
                    const ColorRgba ph_col = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                        : ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
                    if (under_modal) {
                        if (auto* pb = ctx.brushes->GetOrCreateSolidBrush(ph_col)) {
                            ctx.dc->FillRectangle(sec_rc, pb);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, sec_rc, 6.0f, ph_col);
                    }
                }
                if (row.wallpaper_preview_is_lock_screen) {
                    draw_lock_clock_overlay(sec_rc, true);
                } else {
                    draw_desktop_overlay(sec_rc, false);
                }
            }

            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::WallpaperGallery) {
            if (text_sec && !row.title.empty()) {
                if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                        row.title,
                        core::TextFormatRole::Caption,
                        (std::max)(80.0f, (card_right - card_left) - 28.0f),
                        20.0f,
                        true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(card_left + 14.0f, row_top + 8.0f), tl.Get(), text_sec);
                }
            }

            const ColorRgba accent_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
            const ColorRgba ph_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
            const ColorRgba card_base = is_dark
                ? ColorRgba{0.14f, 0.15f, 0.17f, 1.0f}
                : ColorRgba{0.94f, 0.95f, 0.97f, 1.0f};
            const ColorRgba hov_border = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.55f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.38f};
            for (size_t t = 0; t < row.gallery_tiles.size(); ++t) {
                const auto& tile = row.gallery_tiles[t];
                const RectF trc = tile.hit_rect_dip.Offset(ox, oy);
                const D2D1_RECT_F drc = D2D1::RectF(trc.left, trc.top, trc.right, trc.bottom);
                const bool hov = (hovered_.zone == HitTarget::Zone::WallpaperGalleryItem &&
                                  hovered_.primary_index == i && hovered_.secondary_index == t);
                const bool prs = (pressed_.zone == HitTarget::Zone::WallpaperGalleryItem &&
                                  pressed_.primary_index == i && pressed_.secondary_index == t);

                const float border_dip = tile.is_active ? 2.0f : (hov ? 1.5f : 0.0f);
                const float thumb_inset = border_dip + (prs ? 1.0f : 0.0f);
                const D2D1_RECT_F thumb_rc = D2D1::RectF(
                    drc.left + thumb_inset,
                    drc.top + thumb_inset,
                    drc.right - thumb_inset,
                    drc.bottom - thumb_inset);
                const float inner_w = (std::max)(1.0f, thumb_rc.right - thumb_rc.left);
                const float ref_px_w = (thumb_rc.bottom - thumb_rc.top > inner_w) ? 160.0f : 288.0f;
                const float inner_r_dip = std::clamp(kRecentThumbRadiusPx * (inner_w / ref_px_w), 3.0f, 8.0f);
                const float outer_r_dip = inner_r_dip + border_dip;

                // Draw concentric zero-curve rounded selection/hover backing frame BEFORE the
                // rounded thumbnail so active & hovered tiles preserve crisp matching R-corners
                // with zero D2D DrawRoundedRectangle curve VB overhead on Adreno.
                if (tile.is_active) {
                    FillRoundedRectZeroCurve(ctx, drc, outer_r_dip, accent_col);
                } else if (hov) {
                    FillRoundedRectZeroCurve(ctx, drc, outer_r_dip, hov_border);
                }

                bool drew_tile = false;
                if (owner_ != nullptr) {
                    auto& gallery_entries = row.gallery_is_lock_screen
                        ? owner_->pers_lock_recent_
                        : owner_->pers_wp_recent_;
                    if (tile.recent_index < gallery_entries.size()) {
                        auto& entry = gallery_entries[tile.recent_index];
                        if ((!entry.pixels.empty() || entry.bitmap) && entry.px_w > 0u && entry.px_h > 0u) {
                            if (entry.bitmap_dc != ctx.dc) {
                                entry.bitmap.Reset();
                                entry.bitmap_dc = ctx.dc;
                            }
                            if (!entry.bitmap && !entry.pixels.empty()) {
                                D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                                    D2D1_BITMAP_OPTIONS_NONE,
                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                    96.0f,
                                    96.0f);
                                if (SUCCEEDED(ctx.dc->CreateBitmap(
                                        D2D1::SizeU(entry.px_w, entry.px_h),
                                        entry.pixels.data(),
                                        entry.px_w * 4u,
                                        &props,
                                        &entry.bitmap)) && entry.bitmap) {
                                    entry.pixels.clear();
                                    entry.pixels.shrink_to_fit();
                                }
                            }
                            if (entry.bitmap) {
                                ctx.dc->DrawBitmap(
                                    entry.bitmap.Get(),
                                    thumb_rc,
                                    prs ? 0.88f : 1.0f,
                                    smooth_scroll_.IsAnimating()
                                        ? D2D1_INTERPOLATION_MODE_LINEAR
                                        : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                                drew_tile = true;
                            }
                        }
                    }
                }
                if (!drew_tile) {
                    if (border_dip > 0.0f) {
                        FillRoundedRectZeroCurve(ctx, thumb_rc, inner_r_dip, card_base);
                    }
                    if (under_modal) {
                        if (auto* pb = ctx.brushes->GetOrCreateSolidBrush(ph_col)) {
                            ctx.dc->FillRectangle(thumb_rc, pb);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, thumb_rc, inner_r_dip, ph_col);
                    }
                }

                // Compact rounded active check badge in top-right corner
                if (tile.is_active) {
                    const D2D1_RECT_F badge_rc = D2D1::RectF(
                        drc.right - 18.0f, drc.top + 5.0f, drc.right - 5.0f, drc.top + 18.0f);
                    FillRoundedRectZeroCurve(ctx, badge_rc, 3.0f, accent_col);
                    if (auto* check_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            core::FluentIconGlyph::CheckMark,
                            RectF{badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom},
                            check_br,
                            9.5f);
                    }
                }
            }
            continue;
        }

        if (row.kind == RowKind::AboutHero) {
            // Frameless hero banner: show desktop wallpaper thumbnail ONLY in Image mode;
            // in Solid color mode omit thumbnail completely so device name aligns flush left.
            const bool show_thumb = (owner_ != nullptr && !owner_->about_wp_is_solid_);
            float text_x = card_left + 2.0f;

            if (show_thumb) {
                const auto orient = core::QueryMonitorOrientationAspect(owner_->active_monitor_);
                const auto thumb_sz = ComputeAboutHeroThumbSizeDip(orient);
                const float thumb_h = thumb_sz.thumb_h;
                const float thumb_w = thumb_sz.thumb_w;
                const float thumb_x = card_left;
                const float thumb_y = row_top + std::round((row.height_dip - thumb_h) * 0.5f);
                const D2D1_RECT_F thumb_rc = D2D1::RectF(
                    thumb_x, thumb_y, thumb_x + thumb_w, thumb_y + thumb_h);

                bool drew_wp_bitmap = false;
                if ((!owner_->about_wp_pixels_.empty() || owner_->about_wp_bitmap_) &&
                    owner_->about_wp_px_w_ > 0u && owner_->about_wp_px_h_ > 0u) {
                    if (owner_->about_wp_bitmap_dc_ != ctx.dc) {
                        owner_->about_wp_bitmap_.Reset();
                        owner_->about_wp_bitmap_dc_ = ctx.dc;
                    }
                    if (!owner_->about_wp_bitmap_ && !owner_->about_wp_pixels_.empty()) {
                        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                            D2D1_BITMAP_OPTIONS_NONE,
                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                            96.0f,
                            96.0f);
                        if (SUCCEEDED(ctx.dc->CreateBitmap(
                                D2D1::SizeU(owner_->about_wp_px_w_, owner_->about_wp_px_h_),
                                owner_->about_wp_pixels_.data(),
                                owner_->about_wp_px_w_ * 4u,
                                &props,
                                &owner_->about_wp_bitmap_)) && owner_->about_wp_bitmap_) {
                            owner_->about_wp_pixels_.clear();
                            owner_->about_wp_pixels_.shrink_to_fit();
                        }
                    }
                    if (owner_->about_wp_bitmap_) {
                        ctx.dc->DrawBitmap(
                            owner_->about_wp_bitmap_.Get(),
                            thumb_rc,
                            1.0f,
                            smooth_scroll_.IsAnimating()
                                ? D2D1_INTERPOLATION_MODE_LINEAR
                                : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                        drew_wp_bitmap = true;
                    }
                }
                if (!drew_wp_bitmap) {
                    // Subtle rounded surface placeholder while image wallpaper decodes asynchronously
                    const ColorRgba ph_col = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                        : ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
                    if (under_modal) {
                        if (auto* pb = ctx.brushes->GetOrCreateSolidBrush(ph_col)) {
                            ctx.dc->FillRectangle(thumb_rc, pb);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, thumb_rc, 6.0f, ph_col);
                    }
                }
                text_x = thumb_x + thumb_w + 18.0f;
            }

            float right_limit = card_right;
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                right_limit = (std::min)(right_limit, brc.left - 14.0f);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }

            const float text_w = (std::max)(80.0f, right_limit - text_x);
            const bool has_sub = !row.subtitle.empty();
            const float block_h = has_sub ? 50.0f : 26.0f;
            const float title_y = row_top + std::round((row.height_dip - block_h) * 0.5f);
            float title_used_w = 0.0f;
            const bool show_hero_badge = !row.badge_text.empty();
            const float badge_w = show_hero_badge
                ? std::clamp(EstimateTextWidthDip(row.badge_text) + 14.0f, 48.0f, 118.0f)
                : 0.0f;
            const float title_max_w = show_hero_badge
                ? (std::max)(60.0f, text_w - badge_w - 8.0f)
                : text_w;
            if (text_pri) {
                if (auto tl = ctx.brushes->GetOrCreateTextLayout(
                        row.title, core::TextFormatRole::Title, title_max_w, 26.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, title_y), tl.Get(), text_pri);
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tl->GetMetrics(&tm))) {
                        title_used_w = (std::min)(title_max_w, std::ceil(tm.widthIncludingTrailingWhitespace));
                    }
                }
            }
            if (show_hero_badge) {
                const float bx = text_x + title_used_w + 8.0f;
                const float by = title_y + 3.0f;
                const float bh = 20.0f;
                ColorRgba bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Warning);
                bg.a = is_dark ? 0.24f : 0.18f;
                if (!under_modal) {
                    FillRoundedRectZeroCurve(ctx, D2D1::RectF(bx, by, bx + badge_w, by + bh), 4.0f, bg);
                }
                if (auto bl = ctx.brushes->CreateTextLayout(
                        row.badge_text, core::TextFormatRole::Caption, badge_w - 8.0f, bh, true)) {
                    bl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    bl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::Warning)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(bx + 4.0f, by), bl.Get(), fg);
                    }
                }
            }
            if (text_sec && has_sub) {
                if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                        row.subtitle, core::TextFormatRole::Body, text_w, 20.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, title_y + 30.0f), sl.Get(), text_sec);
                }
            }
            continue;
        }

        if (row.kind == RowKind::AboutSpecCards) {
            for (size_t f = 0; f < row.spec_fields.size(); ++f) {
                const auto& sf = row.spec_fields[f];
                const RectF trc = sf.hit_rect_dip.Offset(ox, oy);
                const bool can_copy = !sf.value.empty() &&
                    (!sf.copy_value.empty() || sf.value != L"\u2014");
                const bool hov = can_copy &&
                    hovered_.zone == HitTarget::Zone::SpecGridCell &&
                    hovered_.primary_index == i && hovered_.secondary_index == f;
                const bool prs = can_copy &&
                    pressed_.zone == HitTarget::Zone::SpecGridCell &&
                    pressed_.primary_index == i && pressed_.secondary_index == f;

                ColorRgba tile_fill = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, glass ? 0.068f : 0.056f}
                    : (glass ? ColorRgba{1.0f, 1.0f, 1.0f, 0.78f}
                             : ColorRgba{0.0f, 0.0f, 0.0f, 0.042f});
                if (prs) {
                    tile_fill = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.115f}
                        : ColorRgba{1.0f, 1.0f, 1.0f, glass ? 0.92f : 0.085f};
                } else if (hov) {
                    tile_fill = is_dark
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.095f}
                        : ColorRgba{1.0f, 1.0f, 1.0f, glass ? 0.86f : 0.065f};
                }
                const D2D1_RECT_F d2d_rc = D2D1::RectF(trc.left, trc.top, trc.right, trc.bottom);
                if (under_modal) {
                    if (auto* tb = ctx.brushes->GetOrCreateSolidBrush(tile_fill)) {
                        ctx.dc->FillRectangle(d2d_rc, tb);
                    }
                } else {
                    FillRoundedRectZeroCurve(ctx, d2d_rc, 10.0f, tile_fill);
                }

                const float pad_x = 18.0f;
                const float pad_y = 14.0f;
                const float inner_w = (std::max)(40.0f, trc.Width() - pad_x * 2.0f);
                const float lbl_y = trc.top + pad_y;
                const bool has_sub = !sf.sub_value.empty();
                const float val_y = lbl_y + 22.0f;
                const float sub_y = trc.bottom - pad_y - 18.0f;
                const float max_val_h = 46.0f;

                if (text_sec && !sf.label.empty()) {
                    const float lbl_w = hov ? (std::max)(30.0f, inner_w - 18.0f) : inner_w;
                    if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                            sf.label, core::TextFormatRole::Caption, lbl_w, 16.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(trc.left + pad_x, lbl_y), ll.Get(), text_sec);
                    }
                }
                if (hov && text_sec) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        core::FluentIconGlyph::Copy,
                        RectF::FromXYWH(trc.right - pad_x - 14.0f, lbl_y, 14.0f, 14.0f),
                        text_sec,
                        11.5f);
                }
                if (text_pri && !sf.value.empty()) {
                    if (auto vl = ctx.brushes->CreateTextLayout(
                            sf.value, core::TextFormatRole::Subtitle, inner_w, 200.0f, false)) {
                        vl->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
                        vl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(vl->GetMetrics(&tm)) && tm.lineCount > 2u) {
                            std::array<DWRITE_LINE_METRICS, 2> lm{};
                            UINT32 actual_lines = 0u;
                            (void)vl->GetLineMetrics(lm.data(), 2u, &actual_lines);
                            if (actual_lines >= 1u && lm[0].length < sf.value.size()) {
                                const size_t split = lm[0].length;
                                const float l1_h = (std::max)(20.0f, std::ceil(lm[0].height));
                                const float l2_h = (actual_lines >= 2u)
                                    ? (std::max)(20.0f, std::ceil(lm[1].height))
                                    : l1_h;
                                const std::wstring_view line1(sf.value.data(), split);
                                const std::wstring_view line2(sf.value.data() + split, sf.value.size() - split);
                                if (auto tl1 = ctx.brushes->CreateTextLayout(
                                        line1, core::TextFormatRole::Subtitle, inner_w, l1_h, false)) {
                                    tl1->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                                    tl1->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                                    ctx.dc->DrawTextLayout(
                                        D2D1::Point2F(trc.left + pad_x, val_y), tl1.Get(), text_pri);
                                }
                                if (auto tl2 = ctx.brushes->CreateTextLayout(
                                        line2, core::TextFormatRole::Subtitle, inner_w, l2_h, true)) {
                                    tl2->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                                    tl2->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                                    ctx.dc->DrawTextLayout(
                                        D2D1::Point2F(trc.left + pad_x, val_y + l1_h), tl2.Get(), text_pri);
                                }
                            } else {
                                vl->SetMaxHeight(max_val_h);
                                core::PushPixelSnappedClip(
                                    ctx.dc,
                                    RectF::FromXYWH(trc.left + pad_x, val_y, inner_w, max_val_h),
                                    ctx.scale_factor);
                                ctx.dc->DrawTextLayout(
                                    D2D1::Point2F(trc.left + pad_x, val_y),
                                    vl.Get(),
                                    text_pri);
                                ctx.dc->PopAxisAlignedClip();
                            }
                        } else {
                            const float val_h = (tm.height > 0.0f)
                                ? (std::min)(max_val_h, std::ceil(tm.height) + 1.0f)
                                : 23.0f;
                            vl->SetMaxHeight(val_h);
                            const bool needs_clip =
                                (tm.height > max_val_h + 0.5f) || (tm.width > inner_w + 0.5f);
                            if (needs_clip) {
                                core::PushPixelSnappedClip(
                                    ctx.dc,
                                    RectF::FromXYWH(trc.left + pad_x, val_y, inner_w, val_h),
                                    ctx.scale_factor);
                            }
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(trc.left + pad_x, val_y),
                                vl.Get(),
                                text_pri);
                            if (needs_clip) {
                                ctx.dc->PopAxisAlignedClip();
                            }
                        }
                    }
                }
                if (text_sec && has_sub) {
                    if (auto sl = ctx.brushes->GetOrCreateTextLayout(
                            sf.sub_value, core::TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(trc.left + pad_x, sub_y), sl.Get(), text_sec);
                    }
                }
            }
            continue;
        }

        if (row.kind == RowKind::SpecGrid) {
            const float left_pad = row.spec_frameless ? 2.0f : (row.is_child_row ? 26.0f : 16.0f);
            const float right_pad = row.spec_frameless ? 2.0f : 16.0f;
            const float inner_left = card_left + left_pad;
            const float inner_w = (std::max)(180.0f, (card_right - inner_left) - right_pad);
            if (row.spec_inline_kv) {
                const float label_col_w = std::clamp(
                    I18n::IsEnglish() ? 132.0f : 120.0f,
                    88.0f,
                    inner_w * 0.36f);
                const float val_x = inner_left + label_col_w + 14.0f;
                const float val_col_w = (std::max)(80.0f, inner_w - label_col_w - 14.0f - 28.0f);
                for (size_t idx = 0; idx < row.spec_fields.size(); ++idx) {
                    const auto& f = row.spec_fields[idx];
                    const RectF hrc = f.hit_rect_dip.Offset(ox, oy);
                    if (!row.spec_frameless && idx > 0u && row_sep_br) {
                        ctx.dc->FillRectangle(
                            D2D1::RectF(inner_left, hrc.top - 1.0f, card_right - 16.0f, hrc.top),
                            row_sep_br);
                    }
                    const bool can_copy = !f.value.empty() &&
                        (!f.copy_value.empty() || f.value != L"\u2014");
                    const bool hov = can_copy &&
                        hovered_.zone == HitTarget::Zone::SpecGridCell &&
                        hovered_.primary_index == i && hovered_.secondary_index == idx;
                    const bool prs = can_copy &&
                        pressed_.zone == HitTarget::Zone::SpecGridCell &&
                        pressed_.primary_index == i && pressed_.secondary_index == idx;
                    if (hov || prs) {
                        const ColorRgba wash = is_dark
                            ? ColorRgba{1.0f, 1.0f, 1.0f, prs ? 0.08f : 0.048f}
                            : ColorRgba{0.0f, 0.0f, 0.0f, prs ? 0.06f : 0.032f};
                        if (!under_modal) {
                            FillRoundedRectZeroCurve(
                                ctx,
                                D2D1::RectF(hrc.left, hrc.top, hrc.right, hrc.bottom),
                                6.0f,
                                wash);
                        }
                    }
                    const float row_h = hrc.Height();
                    const bool single_line_row = (row_h <= 40.0f);
                    const float lbl_y = single_line_row ? hrc.top : (hrc.top + 7.0f);
                    const float lbl_h = single_line_row ? row_h : 20.0f;
                    if (text_sec && !f.label.empty()) {
                        if (auto ll = ctx.brushes->CreateTextLayout(
                                f.label, core::TextFormatRole::Body, label_col_w, lbl_h, true)) {
                            ll->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                            ll->SetParagraphAlignment(single_line_row
                                ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
                                : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, lbl_y), ll.Get(), text_sec);
                        }
                    }
                    if (text_pri && !f.value.empty()) {
                        if (auto vl = ctx.brushes->CreateTextLayout(
                                f.value, core::TextFormatRole::Body, val_col_w,
                                single_line_row ? row_h : (row_h - 10.0f), false)) {
                            vl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            vl->SetParagraphAlignment(single_line_row
                                ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
                                : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(val_x, single_line_row ? hrc.top : (hrc.top + 7.0f)),
                                vl.Get(),
                                text_pri);
                        }
                    }
                    if (can_copy && hov) {
                        ID2D1SolidColorBrush* icon_br = prs ? text_pri : text_sec;
                        if (icon_br != nullptr) {
                            const RectF copy_rc = RectF::FromXYWH(
                                hrc.right - 24.0f,
                                hrc.top + (row_h - 16.0f) * 0.5f,
                                16.0f,
                                16.0f);
                            ctx.brushes->DrawIconGlyph(
                                ctx.dc,
                                core::FluentIconGlyph::Copy,
                                copy_rc,
                                icon_br,
                                12.0f);
                        }
                    }
                }
                continue;
            }
            const bool two_col = !row.spec_single_column && (inner_w >= 340.0f);
            const float col_gap = 20.0f;
            const float col_w = two_col ? ((inner_w - col_gap) * 0.5f) : inner_w;
            const float text_right_reserve = row.spec_single_column ? 30.0f : 18.0f;
            float cy = row_top + (row.spec_single_column ? 6.0f : 10.0f);
            size_t idx = 0;
            bool first_band = true;
            while (idx < row.spec_fields.size()) {
                const bool span_full = !two_col || row.spec_fields[idx].full_width ||
                    (idx + 1u >= row.spec_fields.size()) || row.spec_fields[idx + 1u].full_width;
                if (!first_band && row_sep_br && !row.spec_single_column) {
                    ctx.dc->FillRectangle(
                        D2D1::RectF(inner_left, cy - 4.0f, card_right - 16.0f, cy - 3.0f),
                        row_sep_br);
                }
                first_band = false;
                auto paint_cell = [&](size_t field_idx, float x, float w) -> float {
                    const auto& f = row.spec_fields[field_idx];
                    const bool can_copy = !f.value.empty() &&
                        (f.copy_value.empty() ? (f.value != L"\u2014") : true);
                    const bool hov = can_copy &&
                        hovered_.zone == HitTarget::Zone::SpecGridCell &&
                        hovered_.primary_index == i && hovered_.secondary_index == field_idx;
                    const bool prs = can_copy &&
                        pressed_.zone == HitTarget::Zone::SpecGridCell &&
                        pressed_.primary_index == i && pressed_.secondary_index == field_idx;
                    const RectF hrc = f.hit_rect_dip.Offset(ox, oy);
                    if (hov || prs) {
                        const ColorRgba wash = is_dark
                            ? ColorRgba{1.0f, 1.0f, 1.0f, prs ? 0.08f : 0.05f}
                            : ColorRgba{0.0f, 0.0f, 0.0f, prs ? 0.06f : 0.035f};
                        if (!under_modal) {
                            FillRoundedRectZeroCurve(
                                ctx,
                                D2D1::RectF(hrc.left, hrc.top, hrc.right, hrc.bottom),
                                row.spec_single_column ? 6.0f : 5.0f,
                                wash);
                        }
                    }
                    const float lbl_y = row.spec_single_column ? (cy + 6.0f) : cy;
                    if (text_sec && !f.label.empty()) {
                        if (auto ll = ctx.brushes->CreateTextLayout(
                                f.label,
                                core::TextFormatRole::Caption,
                                (std::max)(40.0f, w - text_right_reserve),
                                row.spec_single_column ? 16.0f : 18.0f,
                                true)) {
                            ll->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                            ctx.dc->DrawTextLayout(D2D1::Point2F(x, lbl_y), ll.Get(), text_sec);
                        }
                    }
                    float vh = 20.0f;
                    const float val_y = row.spec_single_column ? (cy + 24.0f) : (cy + 18.0f);
                    if (text_pri && !f.value.empty()) {
                        if (auto vl = ctx.brushes->CreateTextLayout(
                                f.value,
                                core::TextFormatRole::Body,
                                (std::max)(60.0f, w - text_right_reserve),
                                80.0f,
                                false)) {
                            vl->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                            vl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                            DWRITE_TEXT_METRICS tm{};
                            if (SUCCEEDED(vl->GetMetrics(&tm))) {
                                vh = (std::max)(20.0f, std::ceil(tm.height));
                            }
                            ctx.dc->DrawTextLayout(D2D1::Point2F(x, val_y), vl.Get(), text_pri);
                        }
                    }
                    if (row.spec_single_column) {
                        if (can_copy) {
                            ID2D1SolidColorBrush* icon_br = (hov || prs) ? text_pri : text_sec;
                            if (icon_br != nullptr) {
                                const RectF copy_rc = RectF::FromXYWH(
                                    hrc.right - 26.0f,
                                    hrc.top + (hrc.Height() - 18.0f) * 0.5f,
                                    18.0f,
                                    18.0f);
                                ctx.brushes->DrawIconGlyph(
                                    ctx.dc,
                                    core::FluentIconGlyph::Copy,
                                    copy_rc,
                                    icon_br,
                                    13.0f);
                            }
                        }
                        return 6.0f + 16.0f + 2.0f + vh + 8.0f;
                    }
                    if (hov && text_sec) {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            core::FluentIconGlyph::Copy,
                            RectF::FromXYWH(x + w - 16.0f, cy, 16.0f, 16.0f),
                            text_sec,
                            11.0f);
                    }
                    return 18.0f + vh + 14.0f;
                };
                if (span_full) {
                    cy += paint_cell(idx, inner_left, inner_w);
                    ++idx;
                } else {
                    const float hl = paint_cell(idx, inner_left, col_w);
                    const float hr = paint_cell(idx + 1u, inner_left + col_w + col_gap, col_w);
                    const float band_h = (std::max)(hl, hr);
                    if (row_sep_br) {
                        const float mid_x = std::round(inner_left + col_w + col_gap * 0.5f);
                        ctx.dc->FillRectangle(
                            D2D1::RectF(mid_x, cy + 2.0f, mid_x + 1.0f, cy + band_h - 10.0f),
                            row_sep_br);
                    }
                    cy += band_h;
                    idx += 2u;
                }
            }
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::HotspotEditCard) {
            const float inner_left = card_left + 26.0f;
            const float inner_w = (std::max)(120.0f, (card_right - 16.0f) - inner_left);
            auto draw_lbl = [&](float y_off, std::wstring_view lbl) {
                if (text_sec) {
                    if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                            lbl, core::TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + y_off), ll.Get(), text_sec);
                    }
                }
            };
            draw_lbl(10.0f, TrZhEn(L"网络名称 (SSID)", L"Network name (SSID)"));
            draw_lbl(68.0f, TrZhEn(L"网络密码 (至少 8 位)", L"Password (8+ characters)"));
            draw_lbl(126.0f, TrZhEn(L"网络频段", L"Network band"));

            if (owner_ != nullptr && !owner_->hotspot_validation_error_.empty()) {
                if (auto* err_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)) {
                    if (auto el = ctx.brushes->CreateTextLayout(
                            owner_->hotspot_validation_error_,
                            core::TextFormatRole::Caption,
                            inner_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + 180.0f), el.Get(), err_br);
                    }
                }
            }

            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::AdapterIpDnsEditCard) {
            const float inner_left = card_left + 26.0f;
            const float inner_w = (std::max)(120.0f, (card_right - 16.0f) - inner_left);
            const bool is_dhcp = (owner_ == nullptr || owner_->net_edit_dhcp_);
            const bool is_ip = (owner_ != nullptr &&
                                owner_->net_edit_mode_ == SettingsDialogWindow::NetEditMode::Ip);

            auto draw_lbl = [&](float y_off, std::wstring_view lbl) {
                if (text_sec) {
                    if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                            lbl, core::TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + y_off), ll.Get(), text_sec);
                    }
                }
            };
            if (!is_dhcp) {
                if (is_ip) {
                    draw_lbl(50.0f, TrZhEn(L"IPv4 地址", L"IPv4 address"));
                    draw_lbl(108.0f, TrZhEn(L"子网掩码", L"Subnet mask"));
                    draw_lbl(166.0f, TrZhEn(L"默认网关（可选）", L"Default gateway (optional)"));
                } else {
                    draw_lbl(50.0f, TrZhEn(L"首选 DNS", L"Preferred DNS"));
                    draw_lbl(108.0f, TrZhEn(L"备用 DNS（可选）", L"Alternate DNS (optional)"));
                }
            }
            if (owner_ != nullptr && !owner_->net_edit_error_.empty()) {
                const float err_y = is_dhcp ? 50.0f : (is_ip ? 226.0f : 168.0f);
                if (auto* err_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)) {
                    if (auto el = ctx.brushes->CreateTextLayout(
                            owner_->net_edit_error_,
                            core::TextFormatRole::Caption,
                            inner_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + err_y), el.Get(), err_br);
                    }
                }
            }
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::VpnAddCard) {
            const float inner_left = card_left + 16.0f;
            const float inner_w = (std::max)(120.0f, (card_right - 16.0f) - inner_left);
            const float half_gap = 8.0f;
            const float half_w = (std::max)(80.0f, (inner_w - half_gap) * 0.5f);
            auto draw_lbl = [&](float x_pos, float y_off, float w, std::wstring_view lbl) {
                if (text_sec) {
                    if (auto ll = ctx.brushes->CreateTextLayout(
                            lbl, core::TextFormatRole::Caption, w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(x_pos, row_top + y_off), ll.Get(), text_sec);
                    }
                }
            };
            draw_lbl(inner_left, 10.0f, half_w, TrZhEn(L"连接名称", L"Connection name"));
            draw_lbl(inner_left + half_w + half_gap, 10.0f, half_w, TrZhEn(L"服务器地址", L"Server address"));
            draw_lbl(inner_left, 68.0f, inner_w, TrZhEn(L"VPN 类型", L"VPN type"));
            draw_lbl(inner_left, 126.0f, half_w, TrZhEn(L"用户名（可选）", L"Username (optional)"));
            draw_lbl(inner_left + half_w + half_gap, 126.0f, half_w, TrZhEn(L"密码（可选）", L"Password (optional)"));
            const bool show_psk = (owner_ != nullptr &&
                                   owner_->vpn_add_type_ == os::VpnTunnelType::L2tp);
            if (show_psk) {
                draw_lbl(inner_left, 184.0f, inner_w, TrZhEn(L"预共享密钥（可选）", L"Pre-shared key (optional)"));
            }
            if (owner_ != nullptr && !owner_->vpn_add_error_.empty()) {
                const float err_y = show_psk ? 244.0f : 186.0f;
                if (auto* err_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)) {
                    if (auto el = ctx.brushes->CreateTextLayout(
                            owner_->vpn_add_error_,
                            core::TextFormatRole::Caption,
                            inner_w,
                            18.0f,
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + err_y), el.Get(), err_br);
                    }
                }
            }
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::WifiConnectCard) {
            const float inner_left = card_left + 60.0f;
            const float inner_w = (std::max)(120.0f, (card_right - 16.0f) - inner_left);
            const WifiConnectCardMetrics m = ComputeWifiConnectCardMetrics();
            const auto mode = owner_
                ? owner_->wifi_connect_mode_
                : SettingsDialogWindow::WifiConnectMode::None;

            auto draw_lbl = [&](float y_off, std::wstring_view lbl) {
                if (text_sec) {
                    if (auto ll = ctx.brushes->GetOrCreateTextLayout(
                            lbl, core::TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + y_off), ll.Get(), text_sec);
                    }
                }
            };
            if (m.has_primary) {
                draw_lbl(
                    m.primary_label_y,
                    (mode == SettingsDialogWindow::WifiConnectMode::Hidden)
                        ? TrZhEn(L"网络名称 (SSID)", L"Network name (SSID)")
                        : TrZhEn(L"用户名", L"Username"));
            }
            if (m.has_security_pills) {
                draw_lbl(m.sec_label_y, TrZhEn(L"安全类型", L"Security type"));
            }
            if (m.has_password) {
                draw_lbl(
                    m.pwd_label_y,
                    (mode == SettingsDialogWindow::WifiConnectMode::Enterprise)
                        ? TrZhEn(L"密码", L"Password")
                        : ((mode == SettingsDialogWindow::WifiConnectMode::Hidden)
                               ? TrZhEn(L"网络密码 (至少 8 位)", L"Password (8+ characters)")
                               : TrZhEn(L"网络安全密钥", L"Network security key")));
            }

            const std::wstring err_text = ResolveActiveWifiConnectError();
            if (!err_text.empty()) {
                if (auto* err_br = ctx.brushes->GetBrush(core::ThemeBrushRole::Danger)) {
                    if (auto el = ctx.brushes->GetOrCreateTextLayout(
                            err_text, core::TextFormatRole::Caption, inner_w, 18.0f, true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, row_top + m.error_y), el.Get(), err_br);
                    }
                }
            }

            if (row.checkable && !row.checkbox_rect_dip.IsEmpty()) {
                const RectF hit_rc = row.checkbox_rect_dip.Offset(ox, oy);
                const bool hov_cb = (hovered_.zone == HitTarget::Zone::RowCheckbox && hovered_.primary_index == i);
                const RectF box_rc = RectF::FromXYWH(
                    hit_rc.left,
                    hit_rc.top + (hit_rc.Height() - ui::kItemCheckBoxSizeDip) * 0.5f,
                    ui::kItemCheckBoxSizeDip,
                    ui::kItemCheckBoxSizeDip);
                ui::DrawItemCheckBox(
                    ctx,
                    box_rc,
                    row.checked ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                    hov_cb,
                    row.enabled ? 1.0f : 0.45f);
                const float lbl_x = box_rc.right + 8.0f;
                const float lbl_w = (std::max)(24.0f, hit_rc.right - lbl_x);
                if (auto* cb_br = row.enabled ? text_pri : text_sec) {
                    if (auto cl = ctx.brushes->GetOrCreateTextLayout(
                            TrZhEn(L"自动连接", L"Connect automatically"),
                            core::TextFormatRole::Caption,
                            lbl_w,
                            hit_rc.Height(),
                            true)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_x, hit_rc.top), cl.Get(), cb_br);
                    }
                }
            }

            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) continue;
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
            continue;
        }

        if (row.kind == RowKind::PowerTimeoutGrid) {
            const float pad_x = 14.0f;
            const float pad_y = 8.0f;
            const float inner_left = card_left + pad_x;
            const float inner_right = card_right - pad_x;
            const float inner_w = (std::max)(180.0f, inner_right - inner_left);

            if (row.grid_cells.size() >= 2u && (row.grid_cells.size() % 2u) == 0u) {
                const size_t grid_rows = row.grid_cells.size() / 2u;
                constexpr float kHeaderH = 30.0f;
                constexpr float kDataRowH = 44.0f;
                const PowerGridMetrics gm = ComputePowerGridMetrics(inner_w);
                const float header_y = row_top + pad_y;

                // Column headers: "使用电池" | "接通电源"
                if (text_sec) {
                    constexpr float kIconBoxW = 18.0f;
                    constexpr float kIconGap = 4.0f;
                    for (size_t col_idx = 0; col_idx < 2u; ++col_idx) {
                        const auto& hdr_cell = row.grid_cells[col_idx];
                        const float col_left =
                            inner_left + gm.label_col_w + static_cast<float>(col_idx) * (gm.val_col_w + gm.col_gap);
                        const float text_est = EstimateTextWidthDip(hdr_cell.group_label);
                        const bool has_icon = (hdr_cell.group_icon != core::FluentIconGlyph::None);
                        const float icon_stride = has_icon ? (kIconBoxW + kIconGap) : 0.0f;
                        const float group_w = (std::min)(gm.val_col_w, icon_stride + text_est);
                        float cur_x = col_left + (std::max)(0.0f, (gm.val_col_w - group_w) * 0.5f);
                        if (has_icon) {
                            ctx.brushes->DrawIconGlyph(
                                ctx.dc,
                                hdr_cell.group_icon,
                                RectF::FromXYWH(cur_x, header_y, kIconBoxW, kHeaderH),
                                text_sec,
                                13.0f);
                            cur_x += icon_stride;
                        }
                        const float lbl_w = (std::max)(24.0f, col_left + gm.val_col_w - cur_x);
                        if (auto glayout = ctx.brushes->GetOrCreateTextLayout(
                                hdr_cell.group_label, core::TextFormatRole::Caption, lbl_w, kHeaderH, true)) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(cur_x, header_y), glayout.Get(), text_sec);
                        }
                    }
                }

                // Hairline dividers between header and each data row (FillRectangle: zero stroke tessellation)
                if (row_sep_br) {
                    for (size_t r_idx = 0; r_idx < grid_rows; ++r_idx) {
                        const float div_y = header_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                        ctx.dc->FillRectangle(D2D1::RectF(inner_left, div_y, inner_right, div_y + 1.0f), row_sep_br);
                    }
                }

                // Left row headers ("电源模式" / "在以下时间后关闭屏幕" / "在以下时间后进入睡眠") + aligned dropdown buttons
                for (size_t r_idx = 0; r_idx < grid_rows; ++r_idx) {
                    const float r_y = header_y + kHeaderH + static_cast<float>(r_idx) * kDataRowH;
                    const auto& row_hdr_cell = row.grid_cells[r_idx * 2u];
                    if (text_pri) {
                        if (auto rlayout = ctx.brushes->GetOrCreateTextLayout(
                                row_hdr_cell.label,
                                core::TextFormatRole::Body,
                                (std::max)(40.0f, gm.label_col_w - 10.0f),
                                kDataRowH,
                                true)) {
                            ctx.dc->DrawTextLayout(D2D1::Point2F(inner_left, r_y), rlayout.Get(), text_pri);
                        }
                    }
                    for (size_t col_idx = 0; col_idx < 2u; ++col_idx) {
                        const size_t c = r_idx * 2u + col_idx;
                        const auto& cell = row.grid_cells[c];
                        const RectF brc = cell.btn_rect_dip.Offset(ox, oy);
                        const bool hov = (hovered_.zone == HitTarget::Zone::GridCellButton &&
                                          hovered_.primary_index == i && hovered_.secondary_index == c);
                        const bool prs = (pressed_.zone == HitTarget::Zone::GridCellButton &&
                                          pressed_.primary_index == i && pressed_.secondary_index == c);
                        InlineActionBtn combo_visual{};
                        combo_visual.label = cell.value_label;
                        combo_visual.dropdown_chevron = true;
                        PaintInlineButton(ctx, combo_visual, brc, hov, prs, is_dark, under_modal);
                    }
                }
            }
            continue;
        }

        // Optional row-body hover wash for clickable rows (e.g. expandable Bluetooth device / Hotspot)
        if (row.row_clickable && (row.enabled || row.kind == RowKind::Toggle)) {
            const bool hov_body = (hovered_.zone == HitTarget::Zone::RowBody && hovered_.primary_index == i);
            const bool prs_body = (pressed_.zone == HitTarget::Zone::RowBody && pressed_.primary_index == i);
            if (hov_body || prs_body) {
                const ColorRgba row_wash = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, prs_body ? 0.055f : 0.032f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, prs_body ? 0.048f : 0.026f};
                if (auto* wbr = ctx.brushes->GetOrCreateSolidBrush(row_wash)) {
                    ctx.dc->FillRectangle(D2D1::RectF(card_left, row_top, card_right, row_bot), wbr);
                }
            }
        }

        // Compute right-hand control left boundary so title/subtitle never overlap controls
        float right_ctrl_left = card_right - 14.0f;
        float right_ctrl_edge = card_right - 14.0f;
        if (row.kind == RowKind::Segmented && !row.segment_rects_dip.empty()) {
            const RectF first_seg = row.segment_rects_dip.front().Offset(ox, oy);
            const RectF last_seg = row.segment_rects_dip.back().Offset(ox, oy);
            right_ctrl_edge = first_seg.left - 3.0f;
            right_ctrl_left = first_seg.left - 12.0f;

            const D2D1_RECT_F track_rc = D2D1::RectF(
                first_seg.left - 3.0f,
                first_seg.top - 2.0f,
                last_seg.right + 3.0f,
                last_seg.bottom + 2.0f);
            const ColorRgba track_col = is_dark
                ? ColorRgba{0.0f, 0.0f, 0.0f, 0.26f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
            if (under_modal) {
                if (auto* tbr = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
                    ctx.dc->FillRectangle(track_rc, tbr);
                }
            } else {
                FillRoundedRectZeroCurve(ctx, track_rc, 6.0f, track_col);
            }

            for (size_t s = 0; s < row.segment_rects_dip.size(); ++s) {
                const RectF src = row.segment_rects_dip[s].Offset(ox, oy);
                const bool active = (s == row.active_segment);
                const bool hov = (hovered_.zone == HitTarget::Zone::RowSegment &&
                                  hovered_.primary_index == i && hovered_.secondary_index == s);
                if (active || (hov && row.enabled)) {
                    ColorRgba seg_fill = active
                        ? ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent)
                        : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.08f}
                                   : ColorRgba{0.0f, 0.0f, 0.0f, 0.06f});
                    if (active && !row.enabled) {
                        seg_fill.a *= 0.42f;
                    }
                    const D2D1_RECT_F seg_rc = D2D1::RectF(src.left, src.top, src.right, src.bottom);
                    if (under_modal) {
                        if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(seg_fill)) {
                            ctx.dc->FillRectangle(seg_rc, sbr);
                        }
                    } else {
                        FillRoundedRectZeroCurve(ctx, seg_rc, 5.0f, seg_fill);
                    }
                }

                IDWriteTextFormat* seg_fmt =
                    GetCenteredTextFormat(ctx.brushes, core::TextFormatRole::Caption);
                if (auto slayout = ctx.brushes->GetOrCreateTextLayout(
                        row.segments[s],
                        seg_fmt,
                        src.Width(),
                        src.Height(),
                        true)) {
                    const core::ThemeBrushRole seg_fg_role = !row.enabled
                        ? core::ThemeBrushRole::TextDisabled
                        : (active ? core::ThemeBrushRole::AccentText : core::ThemeBrushRole::TextPrimary);
                    auto* sfg = ctx.brushes->GetBrush(seg_fg_role);
                    if (sfg) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(src.left, src.top), slayout.Get(), sfg);
                    }
                }
            }
        } else if (row.kind == RowKind::Toggle) {
            const RectF trc = row.toggle_rect_dip.Offset(ox, oy);
            right_ctrl_edge = trc.left;
            right_ctrl_left = trc.left - 12.0f;
            const bool hov = row.enabled &&
                (hovered_.zone == HitTarget::Zone::RowToggle && hovered_.primary_index == i);
            PaintToggleSwitch(ctx, trc, row.toggle_on, hov, is_dark, under_modal, row.enabled);
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) {
                    continue;
                }
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                right_ctrl_edge = (std::min)(right_ctrl_edge, brc.left);
                right_ctrl_left = (std::min)(right_ctrl_left, brc.left - 10.0f);
                const bool bhov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                   hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool bprs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                   pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, bhov, bprs, is_dark, under_modal);
            }
        } else if (row.kind == RowKind::Disclosure) {
            const bool hov = row.enabled &&
                (hovered_.zone == HitTarget::Zone::RowToggle && hovered_.primary_index == i);
            const bool prs = row.enabled &&
                (pressed_.zone == HitTarget::Zone::RowToggle && pressed_.primary_index == i);
            if (hov || prs) {
                const ColorRgba row_wash = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, prs ? 0.06f : 0.04f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, prs ? 0.055f : 0.032f};
                const D2D1_RECT_F wash_rc = D2D1::RectF(card_left, row_top, card_right, row_bot);
                if (under_modal) {
                    if (auto* wbr = ctx.brushes->GetOrCreateSolidBrush(row_wash)) {
                        ctx.dc->FillRectangle(wash_rc, wbr);
                    }
                } else {
                    FillRoundedRectZeroCurve(ctx, wash_rc, kCardRadiusDip, row_wash);
                }
            }
            constexpr float kChevronBoxW = 20.0f;
            const RectF chev_rc{
                card_right - 14.0f - kChevronBoxW,
                row_top,
                card_right - 14.0f,
                row_bot};
            right_ctrl_left = chev_rc.left - 10.0f;
            if (auto* chev_br = hov ? text_pri : text_sec) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    row.toggle_on ? core::FluentIconGlyph::ChevronUp : core::FluentIconGlyph::ChevronDown,
                    chev_rc,
                    chev_br,
                    11.5f);
            }
        } else if (!row.buttons.empty()) {
            const bool has_inline_detail =
                (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
            const size_t header_btn_cnt = has_inline_detail
                ? (std::min)(row.header_button_count, row.buttons.size())
                : row.buttons.size();
            for (size_t b = 0; b < row.buttons.size(); ++b) {
                if (row.buttons[b].hidden) {
                    continue;
                }
                const RectF brc = row.buttons[b].hit_rect_dip.Offset(ox, oy);
                if (b < header_btn_cnt) {
                    right_ctrl_edge = (std::min)(right_ctrl_edge, brc.left);
                    right_ctrl_left = (std::min)(right_ctrl_left, brc.left - 10.0f);
                }
                const bool hov = (hovered_.zone == HitTarget::Zone::RowButton &&
                                  hovered_.primary_index == i && hovered_.secondary_index == b);
                const bool prs = (pressed_.zone == HitTarget::Zone::RowButton &&
                                  pressed_.primary_index == i && pressed_.secondary_index == b);
                PaintInlineButton(ctx, row.buttons[b], brc, hov, prs, is_dark, under_modal);
            }
        }

        // Admin elevation shield right before the right-hand control
        if (row.requires_elevation) {
            const RectF sh_rc = RectF::FromXYWH(
                right_ctrl_edge - 8.0f - 15.0f,
                row_top,
                15.0f,
                row.height_dip);
            if (auto* sh_br = text_sec) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::ShieldAdmin,
                    sh_rc,
                    sh_br,
                    12.5f);
            }
            right_ctrl_left = (std::min)(right_ctrl_left, sh_rc.left - 8.0f);
        }

        // Optional right-aligned secondary metadata (e.g. privacy recent activity timestamp)
        if (!row.right_meta_text.empty() && text_sec) {
            if (auto mlayout = ctx.brushes->GetOrCreateTextLayout(
                    row.right_meta_text,
                    core::TextFormatRole::Body,
                    180.0f,
                    row.height_dip,
                    true)) {
                DWRITE_TEXT_METRICS mtm{};
                if (SUCCEEDED(mlayout->GetMetrics(&mtm))) {
                    const float meta_w =
                        (std::min)(180.0f, std::ceil(mtm.widthIncludingTrailingWhitespace));
                    const float meta_x = right_ctrl_edge - meta_w;
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(meta_x, row_top), mlayout.Get(), text_sec);
                    right_ctrl_left = (std::min)(right_ctrl_left, meta_x - 12.0f);
                }
            }
        }

        // Left title + optional checkbox + optional badge + optional subtitle
        float text_x = card_left + (row.is_child_row ? 26.0f : 14.0f);
        if (row.checkable) {
            const bool hov_cb = row.enabled &&
                (hovered_.zone == HitTarget::Zone::RowCheckbox && hovered_.primary_index == i);
            const bool prs_cb = row.enabled &&
                (pressed_.zone == HitTarget::Zone::RowCheckbox && pressed_.primary_index == i);
            if (hov_cb || prs_cb) {
                const ColorRgba row_wash = is_dark
                    ? ColorRgba{1.0f, 1.0f, 1.0f, prs_cb ? 0.055f : 0.032f}
                    : ColorRgba{0.0f, 0.0f, 0.0f, prs_cb ? 0.048f : 0.026f};
                if (auto* wbr = ctx.brushes->GetOrCreateSolidBrush(row_wash)) {
                    const D2D1_RECT_F wash_rc = D2D1::RectF(card_left, row_top, card_right, row_bot);
                    ctx.dc->FillRectangle(wash_rc, wbr);
                }
            }
            const RectF cb_rc = row.checkbox_rect_dip.Offset(ox, oy);
            ui::DrawItemCheckBox(
                ctx,
                cb_rc,
                row.checked ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                hov_cb,
                row.enabled ? 1.0f : 0.45f);
            text_x = card_left + 42.0f;
        } else if (row.alert_tone != 0u) {
            const RectF icon_rc = RectF::FromXYWH(card_left + 14.0f, row_top, 18.0f, row.height_dip);
            const core::ThemeBrushRole icon_role =
                (row.alert_tone == 2u) ? core::ThemeBrushRole::Danger : core::ThemeBrushRole::Warning;
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::Warning, icon_rc, icon_role, 15.0f);
            text_x = card_left + 40.0f;
        } else {
            if (row.row_clickable) {
                const RectF chev_rc = RectF::FromXYWH(text_x, row_top, 14.0f, row.height_dip);
                if (auto* chev_br = text_sec) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        row.row_expanded ? core::FluentIconGlyph::ChevronUp : core::FluentIconGlyph::ChevronDown,
                        chev_rc,
                        chev_br,
                        10.0f);
                }
                text_x += 20.0f;
            } else if (row.reserve_chevron_indent) {
                text_x += 20.0f;
            }
            if (row.leading_icon != core::FluentIconGlyph::None) {
                const RectF icon_rc = RectF::FromXYWH(
                    text_x,
                    row_top + (row.height_dip - 32.0f) * 0.5f,
                    28.0f,
                    32.0f);
                ID2D1SolidColorBrush* icon_br = row.leading_icon_accent
                    ? ctx.brushes->GetBrush(core::ThemeBrushRole::AccentTextFill)
                    : ((row.leading_icon == core::FluentIconGlyph::Add) ? text_sec : text_pri);
                if (icon_br != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        row.leading_icon,
                        icon_rc,
                        icon_br,
                        (row.leading_icon == core::FluentIconGlyph::Add) ? 17.0f : 18.0f);
                }
                if (row.leading_icon_lock_badge && text_sec != nullptr) {
                    const RectF lock_rc = RectF::FromXYWH(
                        icon_rc.right - 10.5f, icon_rc.bottom - 12.5f, 12.0f, 12.0f);
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc, core::FluentIconGlyph::Lock, lock_rc, text_sec, 10.0f);
                }
                text_x += 34.0f;
            }
        }
        const float avail_text_w = (std::max)(40.0f, right_ctrl_left - text_x);
        auto* text_dis = row.enabled ? nullptr : ctx.brushes->GetBrush(core::ThemeBrushRole::TextDisabled);
        auto* row_title_br = row.secondary_title
            ? text_sec
            : (row.enabled ? text_pri : (text_dis ? text_dis : text_sec));
        auto* row_sub_br = row.enabled ? text_sec : (text_dis ? text_dis : text_sec);

        constexpr float kBadgeGapDip = 8.0f;
        constexpr float kBadgePadXDip = 7.0f;
        constexpr float kBadgeHeightDip = 18.0f;
        constexpr float kMinTitleWithBadgeDip = 80.0f;
        bool show_badge = false;
        float badge_w = 0.0f;
        if (!row.badge_text.empty()) {
            float measured_badge_text_w =
                EstimateTextWidthDip(row.badge_text, 6.8f, core::TextFormatRole::Caption);
            if (auto mlayout = ctx.brushes->GetOrCreateTextLayout(
                    row.badge_text, core::TextFormatRole::Caption, 400.0f, kBadgeHeightDip, false)) {
                DWRITE_TEXT_METRICS btm{};
                if (SUCCEEDED(mlayout->GetMetrics(&btm))) {
                    measured_badge_text_w = std::ceil(btm.widthIncludingTrailingWhitespace);
                }
            }
            const float desired_badge_w = (std::max)(34.0f, measured_badge_text_w + kBadgePadXDip * 2.0f);
            const float max_badge_w = avail_text_w - kMinTitleWithBadgeDip - kBadgeGapDip;
            if (max_badge_w >= 34.0f) {
                badge_w = (std::min)(desired_badge_w, max_badge_w);
                show_badge = true;
            }
        }

        const bool has_inline_detail =
            (row.header_height_dip > 0.0f && !row.detail_display_text.empty());
        const float band_h = has_inline_detail ? row.header_height_dip : row.height_dip;
        const float title_max_w = show_badge
            ? (std::max)(40.0f, avail_text_w - badge_w - kBadgeGapDip)
            : avail_text_w;
        const bool has_subtitle = !row.subtitle.empty();
        const float title_y = has_subtitle
            ? (row_top + std::floor((band_h - 41.0f) * 0.5f))
            : row_top;
        const float title_h = has_subtitle ? 22.0f : band_h;
        const float badge_y = has_subtitle
            ? (title_y + (22.0f - kBadgeHeightDip) * 0.5f)
            : (row_top + (band_h - kBadgeHeightDip) * 0.5f);

        float title_used_w = 0.0f;
        if (row_title_br) {
            if (auto tlayout = ctx.brushes->GetOrCreateTextLayout(
                    row.title,
                    core::TextFormatRole::Body,
                    title_max_w,
                    title_h,
                    true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, title_y), tlayout.Get(), row_title_br);
                if (show_badge) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tlayout->GetMetrics(&tm))) {
                        title_used_w = (std::min)(title_max_w, std::ceil(tm.widthIncludingTrailingWhitespace));
                    }
                }
            }
        }

        if (show_badge) {
            const float bx = text_x + title_used_w + kBadgeGapDip;
            const float clamped_bw = (std::min)(badge_w, right_ctrl_left - bx);
            if (clamped_bw >= 24.0f) {
                const RectF badge_rc = RectF::FromXYWH(bx, badge_y, clamped_bw, kBadgeHeightDip);
                ColorRgba badge_bg{};
                core::ThemeBrushRole badge_fg_role = core::ThemeBrushRole::TextPrimary;
                switch (row.badge_tone) {
                    case 1: // Success
                        badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Success);
                        badge_bg.a = is_dark ? 0.22f : 0.16f;
                        badge_fg_role = core::ThemeBrushRole::Success;
                        break;
                    case 2: // Warning
                        badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Warning);
                        badge_bg.a = is_dark ? 0.24f : 0.18f;
                        badge_fg_role = core::ThemeBrushRole::Warning;
                        break;
                    case 3: // Danger
                        badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
                        badge_bg.a = is_dark ? 0.24f : 0.16f;
                        badge_fg_role = core::ThemeBrushRole::Danger;
                        break;
                    case 4: // Neutral
                        badge_bg = is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f}
                                           : ColorRgba{0.0f, 0.0f, 0.0f, 0.07f};
                        badge_fg_role = core::ThemeBrushRole::TextSecondary;
                        break;
                    case 0:
                    default:
                        badge_bg = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
                        badge_bg.a = is_dark ? 0.20f : 0.14f;
                        badge_fg_role = core::ThemeBrushRole::TextPrimary;
                        break;
                }
                const D2D1_RECT_F badge_d2d = D2D1::RectF(
                    badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom);
                if (under_modal) {
                    if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(badge_bg)) {
                        ctx.dc->FillRectangle(badge_d2d, bbr);
                    }
                } else {
                    FillRoundedRectZeroCurve(ctx, badge_d2d, 4.0f, badge_bg);
                }
                constexpr float kInnerPadDip = 4.0f;
                const float inner_w = (std::max)(1.0f, clamped_bw - kInnerPadDip * 2.0f);
                IDWriteTextFormat* badge_fmt =
                    GetCenteredTextFormat(ctx.brushes, core::TextFormatRole::Caption);
                if (auto blayout = ctx.brushes->GetOrCreateTextLayout(
                        row.badge_text, badge_fmt, inner_w, kBadgeHeightDip, true)) {
                    if (auto* afg = ctx.brushes->GetBrush(badge_fg_role)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(badge_rc.left + kInnerPadDip, badge_rc.top), blayout.Get(), afg);
                    }
                }
            }
        }

        if (has_subtitle && row_sub_br) {
            const float sub_y = title_y + 23.0f;
            if (auto slayout = ctx.brushes->GetOrCreateTextLayout(
                    row.subtitle, core::TextFormatRole::Caption, avail_text_w, 18.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, sub_y), slayout.Get(), row_sub_br);
            }
        }

        if (row.progress_ratio >= 0.0f) {
            const float bar_left = card_left + 14.0f;
            const float bar_right = card_right - 14.0f;
            const float bar_w = (std::max)(0.0f, bar_right - bar_left);
            const float bar_top = (row_top + band_h) - 7.0f;
            const float bar_bot = (row_top + band_h) - 4.0f;
            const ColorRgba track_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.12f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.09f};
            // Thin 3 DIP progress bar uses FillRectangle (0 curved primitives per Design.md §4.2)
            if (auto* tbr = ctx.brushes->GetOrCreateSolidBrush(track_col)) {
                ctx.dc->FillRectangle(D2D1::RectF(bar_left, bar_top, bar_right, bar_bot), tbr);
            }
            const float fill_w = bar_w * std::clamp(row.progress_ratio, 0.0f, 1.0f);
            if (fill_w > 1.0f) {
                core::ThemeBrushRole bar_role = core::ThemeBrushRole::Accent;
                if (row.progress_tone == 2u) {
                    bar_role = core::ThemeBrushRole::Warning;
                } else if (row.progress_tone == 3u) {
                    bar_role = core::ThemeBrushRole::Danger;
                }
                if (auto* abr = ctx.brushes->GetBrush(bar_role)) {
                    ctx.dc->FillRectangle(D2D1::RectF(bar_left, bar_top, bar_left + fill_w, bar_bot), abr);
                }
            }
        }

        if (has_inline_detail) {
            const float note_left = card_left + (row.is_child_row ? 26.0f : 14.0f);
            const float note_w = (std::max)(80.0f, (card_right - note_left) - 14.0f);
            const ColorRgba inner_sep = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.055f};
            if (auto* sbr = ctx.brushes->GetOrCreateSolidBrush(inner_sep)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(note_left, row_top + band_h, card_right - 14.0f, row_top + band_h + 1.0f),
                    sbr);
            }
            if (text_sec) {
                if (auto dlayout = ctx.brushes->CreateTextLayout(
                        row.detail_display_text,
                        core::TextFormatRole::Caption,
                        note_w,
                        row.detail_text_height_dip + 4.0f,
                        false)) {
                    dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(note_left, row_top + row.detail_text_top_dip),
                        dlayout.Get(),
                        text_sec);
                }
            }
        }
    }

    // Right scrollbar thumb
    if (HasScrollbar()) {
        const RectF sb_track = GetScrollbarTrackRect(vp);
        if (!has_clip || ctx.clip_rect_dip.Intersects(sb_track.Inflate(2.0f, 2.0f))) {
            scrollbar_.Paint(
                ctx,
                sb_track,
                content_height_dip_,
                vp.Height(),
                scroll_y_dip_,
                vp.right,
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                28.0f);
        }
    }

    ctx.dc->PopAxisAlignedClip();
}

ColorRgba SettingsDialogWindow::SettingsRootWidget::AdjustModalColorBrightness(const ColorRgba& c, float delta) noexcept {
    return ColorRgba{
        std::clamp(c.r + delta, 0.0f, 1.0f),
        std::clamp(c.g + delta, 0.0f, 1.0f),
        std::clamp(c.b + delta, 0.0f, 1.0f),
        c.a,
    };
}

ColorRgba SettingsDialogWindow::SettingsRootWidget::ResolveModalHighContrastFg(const ColorRgba& bg) noexcept {
    const float lum = 0.2126f * bg.r + 0.7152f * bg.g + 0.0722f * bg.b;
    return (lum > 0.60f) ? ColorRgba{0.08f, 0.08f, 0.08f, 1.0f}
                         : ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
}

void SettingsDialogWindow::SettingsRootWidget::DrawModalFocusRing(
    const ui::PaintContext& ctx,
    const RectF& target_rc,
    float target_radius_dip,
    bool is_dark) {
    if (!ctx.IsValid() || target_rc.IsEmpty()) {
        return;
    }
    const ColorRgba outer_col = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.94f}
        : ColorRgba{0.08f, 0.08f, 0.08f, 0.88f};
    const ColorRgba inner_col = is_dark
        ? ColorRgba{0.0f, 0.0f, 0.0f, 0.78f}
        : ColorRgba{1.0f, 1.0f, 1.0f, 0.94f};
    constexpr float kInnerOutset = 1.25f;
    constexpr float kOuterOutset = 2.75f;

    if (auto* inner_b = ctx.brushes->GetOrCreateSolidBrush(inner_col)) {
        const float r = target_radius_dip + kInnerOutset;
        ctx.dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(
                    target_rc.left - kInnerOutset,
                    target_rc.top - kInnerOutset,
                    target_rc.right + kInnerOutset,
                    target_rc.bottom + kInnerOutset),
                r,
                r),
            inner_b,
            1.25f);
    }
    if (auto* outer_b = ctx.brushes->GetOrCreateSolidBrush(outer_col)) {
        const float r = target_radius_dip + kOuterOutset;
        ctx.dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(
                    target_rc.left - kOuterOutset,
                    target_rc.top - kOuterOutset,
                    target_rc.right + kOuterOutset,
                    target_rc.bottom + kOuterOutset),
                r,
                r),
            outer_b,
            2.0f);
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintModalFooterBand(
    const ui::PaintContext& ctx,
    const RectF& card_rc,
    float corner_radius_dip,
    bool is_dark) {
    if (!ctx.IsValid() || card_rc.Height() <= kModalFooterHeightDip + 8.0f) {
        return;
    }
    const float footer_top = card_rc.bottom - kModalFooterHeightDip;
    const D2D1_RECT_F band_rc = D2D1::RectF(
        card_rc.left + 1.0f,
        footer_top,
        card_rc.right - 1.0f,
        card_rc.bottom - 1.0f);
    const ColorRgba footer_bg = is_dark
        ? ColorRgba{0.0f, 0.0f, 0.0f, 0.22f}
        : ColorRgba{0.0f, 0.0f, 0.0f, 0.036f};

    if (auto* fbr = ctx.brushes->GetOrCreateSolidBrush(footer_bg)) {
        const float r = std::clamp(corner_radius_dip - 1.0f, 0.0f, kModalFooterHeightDip * 0.5f);
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        ctx.dc->GetFactory(&factory);
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (r > 0.5f && factory && SUCCEEDED(factory->CreatePathGeometry(&geo)) && geo &&
            SUCCEEDED(geo->Open(&sink)) && sink) {
            sink->BeginFigure(D2D1::Point2F(band_rc.left, band_rc.top), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(band_rc.right, band_rc.top));
            sink->AddLine(D2D1::Point2F(band_rc.right, band_rc.bottom - r));
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(band_rc.right - r, band_rc.bottom),
                D2D1::SizeF(r, r),
                0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                D2D1_ARC_SIZE_SMALL));
            sink->AddLine(D2D1::Point2F(band_rc.left + r, band_rc.bottom));
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(band_rc.left, band_rc.bottom - r),
                D2D1::SizeF(r, r),
                0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE,
                D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                ctx.dc->FillGeometry(geo.Get(), fbr);
            }
        } else {
            ctx.dc->FillRectangle(band_rc, fbr);
        }
    }

    if (auto* sep_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        ctx.dc->DrawLine(
            D2D1::Point2F(band_rc.left, footer_top + 0.5f),
            D2D1::Point2F(band_rc.right, footer_top + 0.5f),
            sep_br,
            1.0f);
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintModalActionButton(
    const ui::PaintContext& ctx,
    std::wstring_view label,
    ModalBtnStyle style,
    const RectF& rc,
    bool hovered,
    bool pressed,
    bool focused,
    bool is_dark) const {
    constexpr float kBtnRadius = 4.0f;
    const ColorRgba accent_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
    const ColorRgba danger_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
    const ColorRgba txt_primary = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);

    ColorRgba fill_col{};
    ColorRgba text_col = txt_primary;
    std::optional<ColorRgba> stroke_col;
    std::optional<ColorRgba> bevel_line_col;

    if (style == ModalBtnStyle::Primary) {
        fill_col = accent_col;
        if (pressed) {
            fill_col = AdjustModalColorBrightness(fill_col, is_dark ? -0.10f : -0.09f);
        } else if (hovered) {
            fill_col = AdjustModalColorBrightness(fill_col, is_dark ? -0.04f : 0.04f);
        }
        text_col = ResolveModalHighContrastFg(fill_col);
        if (pressed) {
            text_col = text_col.WithAlpha(0.78f);
        }
        stroke_col = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.08f};
        bevel_line_col = ColorRgba{0.0f, 0.0f, 0.0f, is_dark ? 0.24f : 0.22f};
    } else if (style == ModalBtnStyle::Danger) {
        if (hovered || pressed) {
            fill_col = pressed ? AdjustModalColorBrightness(danger_col, -0.11f) : danger_col;
            text_col = pressed ? ColorRgba{1.0f, 1.0f, 1.0f, 0.82f}
                               : ColorRgba{1.0f, 1.0f, 1.0f, 1.0f};
            stroke_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.10f};
        } else {
            if (is_dark) {
                fill_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.062f};
                stroke_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.095f};
                bevel_line_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.12f};
            } else {
                fill_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.72f};
                stroke_col = ColorRgba{0.0f, 0.0f, 0.0f, 0.09f};
                bevel_line_col = ColorRgba{0.0f, 0.0f, 0.0f, 0.14f};
            }
            text_col = is_dark ? AdjustModalColorBrightness(danger_col, 0.14f) : danger_col;
        }
    } else {
        if (is_dark) {
            const float alpha = pressed ? 0.036f : (hovered ? 0.092f : 0.062f);
            fill_col = ColorRgba{1.0f, 1.0f, 1.0f, alpha};
            stroke_col = ColorRgba{1.0f, 1.0f, 1.0f, hovered ? 0.15f : 0.095f};
            if (!pressed) {
                bevel_line_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.12f};
            }
        } else {
            const float alpha = pressed ? 0.44f : (hovered ? 0.90f : 0.72f);
            fill_col = ColorRgba{1.0f, 1.0f, 1.0f, alpha};
            stroke_col = ColorRgba{0.0f, 0.0f, 0.0f, hovered ? 0.14f : 0.09f};
            if (!pressed) {
                bevel_line_col = ColorRgba{0.0f, 0.0f, 0.0f, 0.14f};
            }
        }
        text_col = pressed ? txt_primary.WithAlpha(0.75f) : txt_primary;
    }

    FillRoundedRectZeroCurve(ctx, D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), kBtnRadius, fill_col);
    if (stroke_col.has_value()) {
        if (auto* st_b = ctx.brushes->GetOrCreateSolidBrush(*stroke_col)) {
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(rc.left + 0.5f, rc.top + 0.5f, rc.right - 0.5f, rc.bottom - 0.5f),
                    kBtnRadius - 0.5f,
                    kBtnRadius - 0.5f),
                st_b,
                1.0f);
        }
    }
    if (bevel_line_col.has_value()) {
        if (auto* bv_b = ctx.brushes->GetOrCreateSolidBrush(*bevel_line_col)) {
            const bool is_neutral_dark_bevel = is_dark && (style != ModalBtnStyle::Primary);
            const float edge_y = is_neutral_dark_bevel
                ? (rc.top + 0.5f)
                : (rc.bottom - 0.5f);
            ctx.dc->DrawLine(
                D2D1::Point2F(rc.left + kBtnRadius, edge_y),
                D2D1::Point2F(rc.right - kBtnRadius, edge_y),
                bv_b,
                1.0f);
        }
    }
    if (focused) {
        DrawModalFocusRing(ctx, rc, kBtnRadius, is_dark);
    }

    const bool is_strong = (style != ModalBtnStyle::Secondary);
    if (auto layout = ctx.brushes->CreateTextLayout(
            label,
            is_strong ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body,
            (std::max)(24.0f, rc.Width() - 12.0f),
            rc.Height(),
            true)) {
        (void)layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        (void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        (void)layout->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        if (auto* fg_b = ctx.brushes->GetOrCreateSolidBrush(text_col)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(rc.left + 6.0f, rc.top + (pressed ? 0.5f : 0.0f)),
                layout.Get(),
                fg_b,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::ApplyModalBodyLineSpacing(IDWriteTextLayout* layout) const noexcept {
    if (layout == nullptr) {
        return;
    }
    float base_size = 14.0f;
    if (owner_ != nullptr && owner_->ctx_.themeManager != nullptr) {
        base_size = std::clamp(owner_->ctx_.themeManager->GetResolvedTheme().base_font_size_dip, 10.0f, 32.0f);
    }
    const float line_h = std::round(base_size * 1.43f);
    const float baseline = std::round(line_h * 0.78f);
    (void)layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line_h, baseline);
}

void SettingsDialogWindow::SettingsRootWidget::PaintUninstallCardBody(
    const ui::PaintContext& ctx,
    const RectF& body_rc,
    bool is_dark) const {
    const auto ul = ComputeUninstallBodyLayout(body_rc);

    const std::wstring_view desc = TrZhEn(
        L"即将停止 LiteShell 并恢复 Windows 默认桌面与任务栏。继续执行需要管理员权限。",
        L"This will stop LiteShell and restore the default Windows desktop and taskbar. Administrator permission is required.");
    if (auto dlayout = ctx.brushes->CreateTextLayout(
            desc,
            core::TextFormatRole::Body,
            body_rc.Width(),
            (std::max)(36.0f, ul.toggle_row_rc.top - body_rc.top - 8.0f),
            false)) {
        (void)dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        ApplyModalBodyLineSpacing(dlayout.Get());
        const ColorRgba body_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary)
            .WithAlpha(is_dark ? 0.90f : 0.86f);
        if (auto* fg = ctx.brushes->GetOrCreateSolidBrush(body_col)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(body_rc.left, body_rc.top), dlayout.Get(), fg);
        }
    }

    // Keep user config row
    const ColorRgba row_bg = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.055f}
        : ColorRgba{0.0f, 0.0f, 0.0f, 0.04f};
    FillRoundedRectZeroCurve(
        ctx,
        D2D1::RectF(
            ul.toggle_row_rc.left,
            ul.toggle_row_rc.top,
            ul.toggle_row_rc.right,
            ul.toggle_row_rc.bottom),
        6.0f,
        row_bg);
    if (modal_focus_slot_ == 2) {
        DrawModalFocusRing(ctx, ul.toggle_row_rc, 6.0f, is_dark);
    }

    const std::wstring_view keep_lbl = TrZhEn(
        L"保留个人配置与固定项",
        L"Keep personal settings and pinned items");
    if (auto klayout = ctx.brushes->CreateTextLayout(
            keep_lbl,
            core::TextFormatRole::Body,
            (std::max)(40.0f, ul.toggle_pill_rc.left - ul.toggle_row_rc.left - 18.0f),
            ul.toggle_row_rc.Height(),
            true)) {
        klayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(ul.toggle_row_rc.left + 12.0f, ul.toggle_row_rc.top),
                klayout.Get(),
                fg);
        }
    }

    PaintToggleSwitch(
        ctx,
        ul.toggle_pill_rc,
        owner_->keep_user_config_,
        hovered_.zone == HitTarget::Zone::ModalKeepConfigToggle,
        is_dark);

    PaintModalActionButton(
        ctx,
        TrZhEn(L"确认卸载", L"Uninstall"),
        ModalBtnStyle::Danger,
        ul.confirm_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
        pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
        modal_focus_slot_ == 0,
        is_dark);

    PaintModalActionButton(
        ctx,
        Tr(StringId::RunDialogCancel),
        ModalBtnStyle::Primary,
        ul.cancel_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalCancelBtn,
        pressed_.zone == HitTarget::Zone::ModalCancelBtn,
        modal_focus_slot_ == 1,
        is_dark);
}

void SettingsDialogWindow::SettingsRootWidget::PaintTextPromptBody(
    const ui::PaintContext& ctx,
    const RectF& body_rc,
    std::wstring_view desc_text,
    std::wstring_view cancel_label,
    std::wstring_view confirm_label,
    core::FluentIconGlyph /*confirm_icon*/,
    bool is_dark) const {
    const auto sl = ComputeSimpleConfirmLayout(body_rc);

    if (auto dlayout = ctx.brushes->CreateTextLayout(
            desc_text,
            core::TextFormatRole::Caption,
            body_rc.Width(),
            44.0f,
            false)) {
        dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        dlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(body_rc.left, body_rc.top), dlayout.Get(), fg);
        }
    }

    if (owner_ != nullptr && !owner_->prompt_modal_error_.empty()) {
        if (auto err_layout = ctx.brushes->CreateTextLayout(
                owner_->prompt_modal_error_,
                core::TextFormatRole::Caption,
                body_rc.Width(),
                34.0f,
                false)) {
            err_layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            err_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            if (auto* err_br = ctx.brushes->GetOrCreateSolidBrush(
                    is_dark ? ColorRgba::FromBytes(255, 138, 128, 255)
                            : ColorRgba::FromBytes(196, 43, 28, 255))) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(body_rc.left + 2.0f, body_rc.top + 88.0f),
                    err_layout.Get(),
                    err_br);
            }
        }
    }

    PaintModalActionButton(
        ctx,
        confirm_label,
        ModalBtnStyle::Primary,
        sl.confirm_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
        pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
        false,
        is_dark);

    PaintModalActionButton(
        ctx,
        cancel_label,
        ModalBtnStyle::Secondary,
        sl.cancel_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalCancelBtn,
        pressed_.zone == HitTarget::Zone::ModalCancelBtn,
        false,
        is_dark);
}

void SettingsDialogWindow::SettingsRootWidget::PaintSimpleConfirmBody(
    const ui::PaintContext& ctx,
    const RectF& body_rc,
    std::wstring_view desc_text,
    std::wstring_view cancel_label,
    std::wstring_view confirm_label,
    ModalBtnStyle confirm_style,
    ModalBtnStyle cancel_style,
    bool is_dark) const {
    const auto sl = ComputeSimpleConfirmLayout(body_rc);

    if (auto dlayout = ctx.brushes->CreateTextLayout(
            desc_text,
            core::TextFormatRole::Body,
            body_rc.Width(),
            (std::max)(36.0f, sl.footer_top_y - body_rc.top - 12.0f),
            false)) {
        (void)dlayout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        ApplyModalBodyLineSpacing(dlayout.Get());
        const ColorRgba body_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary)
            .WithAlpha(is_dark ? 0.90f : 0.86f);
        if (auto* fg = ctx.brushes->GetOrCreateSolidBrush(body_col)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(body_rc.left, body_rc.top), dlayout.Get(), fg);
        }
    }

    PaintModalActionButton(
        ctx,
        confirm_label,
        confirm_style,
        sl.confirm_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
        pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
        modal_focus_slot_ == 0,
        is_dark);

    PaintModalActionButton(
        ctx,
        cancel_label,
        cancel_style,
        sl.cancel_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalCancelBtn,
        pressed_.zone == HitTarget::Zone::ModalCancelBtn,
        modal_focus_slot_ == 1,
        is_dark);
}

void SettingsDialogWindow::SettingsRootWidget::PaintColorPickerModal(
    const ui::PaintContext& ctx,
    const RectF& local,
    bool is_dark) const {
    const ColorPickerLayout cp = ComputeColorPickerLayout(local);
    const RectF& card = cp.card_rc;

    // 12 DIP rounded Fluent modal card (single FillRoundedRectangle; zero extra outer rim curve)
    const ColorRgba card_bg = is_dark
        ? ColorRgba{0.15f, 0.15f, 0.17f, 0.99f}
        : ColorRgba{0.985f, 0.985f, 0.992f, 0.99f};
    if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(card.left, card.top, card.right, card.bottom),
                12.0f,
                12.0f),
            cbr);
    }

    // 1. Header title + live color preview swatch
    const std::wstring_view title =
        (owner_->color_picker_target_ == ColorPickerTarget::SolidWallpaper)
            ? TrZhEn(L"选择背景纯色", L"Choose background color")
            : TrZhEn(L"选择主题色", L"Choose accent color");
    if (auto hlayout = ctx.brushes->CreateTextLayout(
            title, core::TextFormatRole::Subtitle, cp.title_rc.Width(), cp.title_rc.Height(), true)) {
        hlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(cp.title_rc.left, cp.title_rc.top), hlayout.Get(), fg);
        }
    }

    const ColorRgba cur_opaque{picker_current_color_.r, picker_current_color_.g, picker_current_color_.b, 1.0f};
    const ColorRgba frame_bd = is_dark
        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.22f}
        : ColorRgba{0.0f, 0.0f, 0.0f, 0.16f};
    // Crisp FillRectangle preview swatch (zero curved primitives)
    if (auto* pbbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(
                cp.preview_rc.left - 1.0f,
                cp.preview_rc.top - 1.0f,
                cp.preview_rc.right + 1.0f,
                cp.preview_rc.bottom + 1.0f),
            pbbr);
    }
    if (auto* pbr = ctx.brushes->GetOrCreateSolidBrush(cur_opaque)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(cp.preview_rc.left, cp.preview_rc.top, cp.preview_rc.right, cp.preview_rc.bottom),
            pbr);
    }

    // 2. 2D Saturation x Value (SV) Gradient Square via pure FillRectangle GPU quad path
    const D2D1_RECT_F sv_rc = D2D1::RectF(cp.sv_rect.left, cp.sv_rect.top, cp.sv_rect.right, cp.sv_rect.bottom);
    {
        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(sv_rc.left - 1.0f, sv_rc.top - 1.0f, sv_rc.right + 1.0f, sv_rc.bottom + 1.0f),
                bbr);
        }

        const ColorRgba pure_hue = HsvToRgb(picker_h_, 1.0f, 1.0f);
        const D2D1_GRADIENT_STOP h_stops[2] = {
            {0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)},
            {1.0f, D2D1::ColorF(pure_hue.r, pure_hue.g, pure_hue.b, 1.0f)},
        };
        Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> h_col;
        if (SUCCEEDED(ctx.dc->CreateGradientStopCollection(
                h_stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &h_col))) {
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> h_br;
            if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(sv_rc.left, sv_rc.top),
                        D2D1::Point2F(sv_rc.right, sv_rc.top)),
                    h_col.Get(),
                    &h_br))) {
                ctx.dc->FillRectangle(sv_rc, h_br.Get());
            }
        }

        if (!picker_v_stops_) {
            const D2D1_GRADIENT_STOP v_stops[2] = {
                {0.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f)},
                {1.0f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f)},
            };
            ctx.dc->CreateGradientStopCollection(
                v_stops, 2, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &picker_v_stops_);
        }
        if (picker_v_stops_) {
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> v_br;
            if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(sv_rc.left, sv_rc.top),
                        D2D1::Point2F(sv_rc.left, sv_rc.bottom)),
                    picker_v_stops_.Get(),
                    &v_br))) {
                ctx.dc->FillRectangle(sv_rc, v_br.Get());
            }
        }

        // SV circular thumb via Segoe Fluent Icons CircleFill (0xEA3B) glyph atlas (0 curved primitives)
        const float tx = cp.sv_rect.left + std::clamp(picker_s_, 0.0f, 1.0f) * cp.sv_rect.Width();
        const float ty = cp.sv_rect.top + (1.0f - std::clamp(picker_v_, 0.0f, 1.0f)) * cp.sv_rect.Height();
        const RectF thumb_box = RectF::FromXYWH(tx - 12.0f, ty - 12.0f, 24.0f, 24.0f);
        if (auto* sh_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.42f})) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, sh_br, 18.0f);
        }
        if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, ring_br, 15.5f);
        }
        if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(cur_opaque)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, thumb_box, fill_br, 11.0f);
        }
    }

    // 3. Hue Spectrum Bar (cached 7-stop rainbow gradient via FillRectangle GPU quad path)
    {
        const D2D1_RECT_F hue_rc = D2D1::RectF(
            cp.hue_rect.left, cp.hue_rect.top, cp.hue_rect.right, cp.hue_rect.bottom);
        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(frame_bd)) {
            ctx.dc->FillRectangle(
                D2D1::RectF(hue_rc.left - 1.0f, hue_rc.top - 1.0f, hue_rc.right + 1.0f, hue_rc.bottom + 1.0f),
                bbr);
        }
        if (!picker_hue_stops_) {
            const D2D1_GRADIENT_STOP hue_stops[7] = {
                {0.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f)},
                {1.0f / 6.0f, D2D1::ColorF(1.0f, 1.0f, 0.0f, 1.0f)},
                {2.0f / 6.0f, D2D1::ColorF(0.0f, 1.0f, 0.0f, 1.0f)},
                {3.0f / 6.0f, D2D1::ColorF(0.0f, 1.0f, 1.0f, 1.0f)},
                {4.0f / 6.0f, D2D1::ColorF(0.0f, 0.0f, 1.0f, 1.0f)},
                {5.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 1.0f, 1.0f)},
                {6.0f / 6.0f, D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f)},
            };
            ctx.dc->CreateGradientStopCollection(
                hue_stops, 7, D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &picker_hue_stops_);
        }
        if (picker_hue_stops_) {
            Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> hue_br;
            if (SUCCEEDED(ctx.dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(
                        D2D1::Point2F(hue_rc.left, hue_rc.top),
                        D2D1::Point2F(hue_rc.right, hue_rc.top)),
                    picker_hue_stops_.Get(),
                    &hue_br))) {
                ctx.dc->FillRectangle(hue_rc, hue_br.Get());
            }
        }

        // Hue draggable thumb via CircleFill (0xEA3B) glyph atlas (0 curved primitives)
        const float hx = cp.hue_rect.left + std::clamp(picker_h_ / 360.0f, 0.0f, 1.0f) * cp.hue_rect.Width();
        const float hy = cp.hue_rect.Center().y;
        const RectF hbox = RectF::FromXYWH(hx - 12.0f, hy - 12.0f, 24.0f, 24.0f);
        const ColorRgba pure_hue = HsvToRgb(picker_h_, 1.0f, 1.0f);
        if (auto* sh_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.40f})) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, sh_br, 17.5f);
        }
        if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.96f})) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, ring_br, 15.0f);
        }
        if (auto* fill_br = ctx.brushes->GetOrCreateSolidBrush(pure_hue)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, hbox, fill_br, 10.5f);
        }
    }

    // 4. Input labels above the 4 child InlineEditBox widgets (HEX | R | G | B)
    if (auto* lbl_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
        auto draw_lbl = [&](const RectF& lrc, std::wstring_view text, DWRITE_TEXT_ALIGNMENT align) {
            if (auto layout = ctx.brushes->CreateTextLayout(
                    text, core::TextFormatRole::Caption, lrc.Width(), lrc.Height(), false)) {
                layout->SetTextAlignment(align);
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(D2D1::Point2F(lrc.left, lrc.top), layout.Get(), lbl_br);
            }
        };
        draw_lbl(cp.hex_label_rc, L"HEX", DWRITE_TEXT_ALIGNMENT_LEADING);
        draw_lbl(cp.r_label_rc, L"R", DWRITE_TEXT_ALIGNMENT_CENTER);
        draw_lbl(cp.g_label_rc, L"G", DWRITE_TEXT_ALIGNMENT_CENTER);
        draw_lbl(cp.b_label_rc, L"B", DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    // 5. Compact 8-preset strip via CircleFill (0xEA3B) glyph atlas (0 curved primitives)
    const auto& presets = (owner_->color_picker_target_ == ColorPickerTarget::AccentColor)
        ? GetAccentColorPresets()
        : GetSolidWallpaperPresets();
    for (size_t p = 0; p < presets.size(); ++p) {
        const RectF prc = cp.preset_rects[p];
        const ColorRgba sw = presets[p];
        const bool active = SameRgbBytes(sw, picker_current_color_);
        const bool hov = (hovered_.zone == HitTarget::Zone::ColorPickerPreset &&
                          hovered_.primary_index == p);
        const RectF pbox = RectF::FromXYWH(
            prc.left - 4.0f, prc.top - 4.0f, prc.Width() + 8.0f, prc.Height() + 8.0f);
        const float d_base = prc.Height();

        if (active) {
            const ColorRgba outer_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.92f}
                : ColorRgba{0.10f, 0.10f, 0.10f, 0.88f};
            if (auto* obr = ctx.brushes->GetOrCreateSolidBrush(outer_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, obr, d_base + 5.5f);
            }
            if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, cbr, d_base + 2.5f);
            }
        } else if (hov) {
            const ColorRgba hov_col = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.45f}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.32f};
            if (auto* hbr = ctx.brushes->GetOrCreateSolidBrush(hov_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, hbr, d_base + 3.0f);
            }
        }
        if (auto* fbr = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{sw.r, sw.g, sw.b, 1.0f})) {
            ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::CircleFill, pbox, fbr, d_base);
        }
    }

    // 6. Footer buttons (Cancel / Apply)
    InlineActionBtn cancel_b{};
    cancel_b.label = std::wstring(Tr(StringId::RunDialogCancel));
    PaintInlineButton(
        ctx,
        cancel_b,
        cp.cancel_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalCancelBtn,
        pressed_.zone == HitTarget::Zone::ModalCancelBtn,
        is_dark);

    InlineActionBtn apply_b{};
    apply_b.label = std::wstring(TrZhEn(L"应用", L"Apply"));
    apply_b.icon = core::FluentIconGlyph::CheckMark;
    apply_b.accent = true;
    PaintInlineButton(
        ctx,
        apply_b,
        cp.apply_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
        pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
        is_dark);
}

void SettingsDialogWindow::SettingsRootWidget::PaintActiveHoursPickerModal(
    const ui::PaintContext& ctx,
    const RectF& local,
    bool is_dark) const {
    const ActiveHoursPickerLayout ahl = ComputeActiveHoursPickerLayout(local);
    const ColorRgba card_bg = is_dark
        ? ColorRgba{0.155f, 0.155f, 0.175f, 0.985f}
        : ColorRgba{0.985f, 0.985f, 0.992f, 0.985f};
    const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
        D2D1::RectF(ahl.card_rc.left, ahl.card_rc.top, ahl.card_rc.right, ahl.card_rc.bottom),
        8.0f,
        8.0f);
    if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
        ctx.dc->FillRoundedRectangle(crr, cbr);
    }

    auto* text_pri = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
    auto* text_sec = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);
    const ColorRgba accent = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);

    // Title
    const bool is_dnd_picker =
        (owner_ != nullptr &&
         owner_->time_range_picker_target_ == SettingsDialogWindow::TimeRangePickerTarget::DndSchedule);
    if (text_pri) {
        if (auto layout = ctx.brushes->CreateTextLayout(
                is_dnd_picker ? TrZhEn(L"勿扰时间", L"Quiet hours")
                              : TrZhEn(L"活跃时间", L"Active hours"),
                core::TextFormatRole::Subtitle,
                ahl.title_rc.Width(),
                ahl.title_rc.Height(),
                true)) {
            ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.title_rc.left, ahl.title_rc.top), layout.Get(), text_pri);
        }
    }

    const std::array<std::wstring_view, 2> col_labels = {
        TrZhEn(L"开始", L"Start"),
        TrZhEn(L"结束", L"End"),
    };
    const std::array<int32_t, 2> col_hours = {ah_start_hour_, ah_end_hour_};
    const std::array<float, 2> col_offsets = {ah_start_drag_offset_dip_, ah_end_drag_offset_dip_};

    constexpr float kWheelItemH = 28.0f;
    const ColorRgba pri_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);

    for (int col = 0; col < 2; ++col) {
        // Column header
        if (text_sec) {
            if (auto lbl = ctx.brushes->CreateTextLayout(
                    col_labels[col],
                    core::TextFormatRole::Caption,
                    ahl.col_label_rects[col].Width(),
                    ahl.col_label_rects[col].Height(),
                    true)) {
                lbl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                lbl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(ahl.col_label_rects[col].left, ahl.col_label_rects[col].top),
                    lbl.Get(),
                    text_sec);
            }
        }

        const RectF& wrc = ahl.wheel_rects[col];
        const bool is_col_hov =
            (hovered_.zone == HitTarget::Zone::ActiveHoursWheel &&
             hovered_.primary_index == static_cast<size_t>(col)) ||
            (ah_dragging_col_ == col);
        const bool is_col_focus = (ah_focused_col_ == col);

        // Subtle drum surface
        const ColorRgba drum_bg = is_dark
            ? ColorRgba{1.0f, 1.0f, 1.0f, is_col_hov ? 0.055f : 0.036f}
            : ColorRgba{0.0f, 0.0f, 0.0f, is_col_hov ? 0.048f : 0.030f};
        if (auto* dbr = ctx.brushes->GetOrCreateSolidBrush(drum_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(wrc.left, wrc.top, wrc.right, wrc.bottom), 6.0f, 6.0f),
                dbr);
        }

        // Center selection band
        const float band_top = wrc.Center().y - kWheelItemH * 0.5f;
        const RectF band_rc = RectF::FromXYWH(wrc.left + 6.0f, band_top, wrc.Width() - 12.0f, kWheelItemH);
        ColorRgba band_bg = is_col_focus
            ? accent.WithAlpha(is_dark ? 0.22f : 0.14f)
            : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.09f} : ColorRgba{0.0f, 0.0f, 0.0f, 0.065f});
        if (auto* bbr = ctx.brushes->GetOrCreateSolidBrush(band_bg)) {
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(band_rc.left, band_rc.top, band_rc.right, band_rc.bottom), 5.0f, 5.0f),
                bbr);
        }

        // Wheel numbers (-3..+3 clipped strictly inside drum via hardware pixel-snapped scissor)
        core::PushPixelSnappedClip(ctx.dc, wrc, ctx.scale_factor);

        const float center_y = wrc.Center().y;
        for (int off = -3; off <= 3; ++off) {
            const int32_t h = (((col_hours[col] + off) % 24) + 24) % 24;
            const float item_center_y = center_y + static_cast<float>(off) * kWheelItemH + col_offsets[col];
            const float dist = std::abs((item_center_y - center_y) / kWheelItemH);
            if (dist >= 2.55f) {
                continue;
            }
            float alpha = 1.0f;
            if (dist < 0.35f) {
                alpha = 1.0f;
            } else if (dist < 1.35f) {
                alpha = 0.56f - (dist - 0.35f) * 0.14f;
            } else {
                alpha = (std::max)(0.0f, 0.28f * (1.0f - (dist - 1.35f) / 1.2f));
            }
            const bool is_center = (dist < 0.45f);
            const ColorRgba col_fg = pri_col.WithAlpha(alpha);
            if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(col_fg)) {
                const std::wstring label = std::format(L"{:02d}:00", h);
                if (auto tlayout = ctx.brushes->CreateTextLayout(
                        label,
                        is_center ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body,
                        wrc.Width(),
                        kWheelItemH,
                        true)) {
                    tlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    tlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(wrc.left, item_center_y - kWheelItemH * 0.5f),
                        tlayout.Get(),
                        fg_br);
                }
            }
        }

        ctx.dc->PopAxisAlignedClip();
    }

    // Center dash separator
    if (text_sec) {
        if (auto dlayout = ctx.brushes->CreateTextLayout(
                L"–", core::TextFormatRole::Subtitle, ahl.dash_rc.Width(), ahl.dash_rc.Height(), true)) {
            dlayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dlayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.dash_rc.left, ahl.dash_rc.top), dlayout.Get(), text_sec);
        }
    }

    // Live duration line
    const int32_t span = GetActiveHoursSpan();
    const bool valid = IsActiveHoursSpanValid();
    std::wstring status_text;
    if (!valid) {
        status_text = std::wstring(
            is_dnd_picker ? TrZhEn(L"开始与结束时间不能相同", L"Start and end times can't be the same")
                          : TrZhEn(L"时长需为 1–18 小时", L"Must be 1–18 hours"));
    } else {
        const bool overnight = (ah_end_hour_ < ah_start_hour_);
        if (I18n::IsEnglish()) {
            status_text = overnight
                ? std::format(L"{}h · overnight", span)
                : std::format(L"{} hours", span);
        } else {
            status_text = overnight
                ? ZhUiStr(std::format(L"{} 小时 · 跨午夜", span))
                : ZhUiStr(std::format(L"{} 小时", span));
        }
    }
    auto* status_br = valid
        ? text_sec
        : ctx.brushes->GetBrush(core::ThemeBrushRole::Warning);
    if (status_br) {
        if (auto slayout = ctx.brushes->CreateTextLayout(
                status_text,
                core::TextFormatRole::Caption,
                ahl.status_rc.Width(),
                ahl.status_rc.Height(),
                true)) {
            slayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            slayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ctx.dc->DrawTextLayout(D2D1::Point2F(ahl.status_rc.left, ahl.status_rc.top), slayout.Get(), status_br);
        }
    }

    // Footer buttons
    InlineActionBtn cancel_b{};
    cancel_b.label = std::wstring(Tr(StringId::RunDialogCancel));
    PaintInlineButton(
        ctx,
        cancel_b,
        ahl.cancel_btn_rc,
        hovered_.zone == HitTarget::Zone::ModalCancelBtn,
        pressed_.zone == HitTarget::Zone::ModalCancelBtn,
        is_dark);

    InlineActionBtn confirm_b{};
    confirm_b.label = std::wstring(TrZhEn(L"确定", L"Save"));
    confirm_b.icon = core::FluentIconGlyph::CheckMark;
    confirm_b.accent = true;
    confirm_b.enabled = valid;
    PaintInlineButton(
        ctx,
        confirm_b,
        ahl.confirm_btn_rc,
        valid && hovered_.zone == HitTarget::Zone::ModalConfirmBtn,
        valid && pressed_.zone == HitTarget::Zone::ModalConfirmBtn,
        is_dark);
}

void SettingsDialogWindow::SettingsRootWidget::PaintModalOverlay(
    const ui::PaintContext& ctx,
    const RectF& local,
    bool is_dark) const {
    // FillRectangle scrim (DWM clips outer window corners; zero extra curve primitive)
    if (auto* scrim = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 0.46f})) {
        ctx.dc->FillRectangle(D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()), scrim);
    }

    if (owner_->active_modal_ == OverlayModalKind::ColorPicker) {
        PaintColorPickerModal(ctx, local, is_dark);
        return;
    }
    if (owner_->active_modal_ == OverlayModalKind::WuActiveHoursPicker) {
        PaintActiveHoursPickerModal(ctx, local, is_dark);
        return;
    }

    const RectF card = GetModalCardRect(local);
    const bool is_wifi_qr = (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr);
    const ColorRgba card_bg = is_dark
        ? ColorRgba{0.155f, 0.158f, 0.175f, 0.99f}
        : ColorRgba{0.985f, 0.985f, 0.992f, 0.99f};
    const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(
        D2D1::RectF(card.left, card.top, card.right, card.bottom), 8.0f, 8.0f);
    if (auto* cbr = ctx.brushes->GetOrCreateSolidBrush(card_bg)) {
        ctx.dc->FillRoundedRectangle(crr, cbr);
    }
    if (!is_wifi_qr) {
        PaintModalFooterBand(ctx, card, 8.0f, is_dark);
    }
    if (auto* bdr = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        ctx.dc->DrawRoundedRectangle(
            D2D1::RoundedRect(
                D2D1::RectF(card.left + 0.5f, card.top + 0.5f, card.right - 0.5f, card.bottom - 0.5f),
                7.5f,
                7.5f),
            bdr,
            1.0f);
    }

    std::wstring_view hdr_text;
    core::FluentIconGlyph hdr_glyph = core::FluentIconGlyph::None;
    core::ThemeBrushRole hdr_glyph_role = is_dark
        ? core::ThemeBrushRole::AccentTextFill
        : core::ThemeBrushRole::Accent;

    if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        hdr_text = TrZhEn(L"保留这些显示设置吗？", L"Keep these display settings?");
        hdr_glyph = core::FluentIconGlyph::Warning;
        hdr_glyph_role = core::ThemeBrushRole::Warning;
    } else if (owner_->active_modal_ == OverlayModalKind::ExitLiteShellConfirm) {
        hdr_text = TrZhEn(L"确认退出 LiteShell？", L"Exit LiteShell?");
        hdr_glyph = core::FluentIconGlyph::SignOut;
        hdr_glyph_role = core::ThemeBrushRole::Warning;
    } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
        hdr_text = TrZhEn(L"确认恢复默认配置？", L"Restore default settings?");
        hdr_glyph = core::FluentIconGlyph::Warning;
        hdr_glyph_role = core::ThemeBrushRole::Warning;
    } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
        hdr_text = TrZhEn(L"确认更新 LiteShell？", L"Install LiteShell update?");
        hdr_glyph = core::FluentIconGlyph::WindowsUpdate;
    } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
        hdr_text = TrZhEn(L"确认卸载此 Windows 更新？", L"Uninstall this Windows update?");
        hdr_glyph = core::FluentIconGlyph::Delete;
        hdr_glyph_role = core::ThemeBrushRole::Danger;
    } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
        hdr_text = TrZhEn(L"立即更新并重启电脑？", L"Update and restart now?");
        hdr_glyph = core::FluentIconGlyph::Restart;
    } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
        hdr_text = TrZhEn(L"立即更新并关闭电脑？", L"Update and shut down now?");
        hdr_glyph = core::FluentIconGlyph::PowerButton;
    } else if (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt) {
        hdr_text = TrZhEn(L"重命名此电脑", L"Rename your PC");
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt) {
        hdr_text = TrZhEn(L"编辑系统代理服务器", L"Edit proxy server");
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt) {
        hdr_text = TrZhEn(L"编辑代理绕过列表", L"Edit proxy bypass list");
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt) {
        hdr_text = TrZhEn(L"设置自动配置脚本 (PAC)", L"Set up PAC script");
    } else if (owner_->active_modal_ == OverlayModalKind::VpnDeleteConfirm) {
        hdr_text = TrZhEn(L"删除 VPN 连接？", L"Delete VPN connection?");
        hdr_glyph = core::FluentIconGlyph::Delete;
        hdr_glyph_role = core::ThemeBrushRole::Danger;
    } else if (owner_->active_modal_ == OverlayModalKind::NetResetStackConfirm) {
        hdr_text = TrZhEn(L"重置网络协议栈？", L"Reset network stack?");
        hdr_glyph = core::FluentIconGlyph::Warning;
        hdr_glyph_role = core::ThemeBrushRole::Warning;
    } else if (owner_->active_modal_ == OverlayModalKind::NetResetFullConfirm) {
        hdr_text = TrZhEn(L"确认重置网络？", L"Reset network settings?");
        hdr_glyph = core::FluentIconGlyph::Warning;
        hdr_glyph_role = core::ThemeBrushRole::Danger;
    } else if (owner_->active_modal_ == OverlayModalKind::NetRebootConfirm) {
        hdr_text = TrZhEn(L"网络重置已完成", L"Network reset complete");
        hdr_glyph = core::FluentIconGlyph::Restart;
    } else if (owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt) {
        hdr_text = TrZhEn(L"更改 Windows 产品密钥", L"Change Windows product key");
    } else if (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr) {
        hdr_text = !owner_->wifi_secret_result_.ssid.empty()
            ? std::wstring_view(owner_->wifi_secret_result_.ssid)
            : (!owner_->wifi_secret_busy_profile_.empty()
                   ? std::wstring_view(owner_->wifi_secret_busy_profile_)
                   : TrZhEn(L"WLAN 密码与二维码", L"WLAN password & QR code"));
    } else {
        hdr_text = TrZhEn(L"确认卸载 LiteShell？", L"Uninstall LiteShell?");
        hdr_glyph = core::FluentIconGlyph::Delete;
        hdr_glyph_role = core::ThemeBrushRole::Danger;
    }

    if (is_wifi_qr) {
        if (auto hlayout = ctx.brushes->CreateTextLayout(
                hdr_text, core::TextFormatRole::Subtitle, card.Width() - 36.0f, 26.0f, true)) {
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(card.left + 18.0f, card.top + 14.0f), hlayout.Get(), fg);
            }
        }
    } else {
        const float hdr_top = card.top + 22.0f;
        float title_x = card.left + 24.0f;
        if (hdr_glyph != core::FluentIconGlyph::None) {
            const RectF icon_rc = RectF::FromXYWH(title_x, hdr_top + 3.0f, 22.0f, 22.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, hdr_glyph, icon_rc, hdr_glyph_role, 20.0f);
            title_x += 32.0f;
        }
        const float title_w = (std::max)(80.0f, card.right - 24.0f - title_x);
        if (auto hlayout = ctx.brushes->CreateTextLayout(
                hdr_text, core::TextFormatRole::Title, title_w, 30.0f, true)) {
            if (auto* fg = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(title_x, hdr_top), hlayout.Get(), fg);
            }
        }
    }

    const RectF inner{card.left + 18.0f, card.top + 44.0f, card.right - 18.0f, card.bottom - 16.0f};
    const RectF content_rc{card.left + 24.0f, card.top + 60.0f, card.right - 24.0f, card.bottom};
    if (owner_->active_modal_ == OverlayModalKind::UninstallConfirm) {
        PaintUninstallCardBody(ctx, content_rc, is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::ResolutionRevertConfirm) {
        const int32_t sec = (std::max)(1, owner_->resolution_revert_seconds_);
        const std::wstring desc = I18n::IsEnglish()
            ? std::format(
                  L"Display settings have been updated. Click 'Keep changes' if the screen looks right, or they will automatically revert in {} seconds.",
                  sec)
            : ZhUiStr(std::format(
                  L"显示设置已更新。如果画面显示正常请点击“保留更改”，否则将在 {} 秒后自动还原为原设置。",
                  sec));
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            TrZhEn(L"还原设置", L"Revert"),
            TrZhEn(L"保留更改", L"Keep changes"),
            ModalBtnStyle::Secondary,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::RenamePcPrompt) {
        const std::wstring_view desc = TrZhEn(
            L"输入新的设备名称（最多 15 个字符，仅支持英文字母、数字和连字符 -），重启后生效。",
            L"Enter a new name (up to 15 characters: letters, numbers, and hyphens). Takes effect after restart.");
        PaintTextPromptBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"确定", L"Rename"),
            core::FluentIconGlyph::CheckMark,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyEditPrompt) {
        const std::wstring_view desc = TrZhEn(
            L"输入代理服务器地址与端口（例如 127.0.0.1:7890）。",
            L"Enter proxy host and port (e.g. 127.0.0.1:7890).");
        PaintTextPromptBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"保存", L"Save"),
            core::FluentIconGlyph::CheckMark,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyBypassPrompt) {
        const std::wstring_view desc = TrZhEn(
            L"输入不使用代理的地址，多个条目用分号 ; 分隔（例如 *.local;10.*）。",
            L"Enter addresses to bypass, separated by semicolons (e.g. *.local;10.*).");
        PaintTextPromptBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"保存", L"Save"),
            core::FluentIconGlyph::CheckMark,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::ProxyPacPrompt) {
        const std::wstring_view desc = TrZhEn(
            L"输入 PAC 脚本地址（http://、https:// 或 file://），留空则清除。",
            L"Enter a PAC script URL (http://, https://, or file://). Leave empty to clear.");
        PaintTextPromptBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"保存", L"Save"),
            core::FluentIconGlyph::CheckMark,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::ProductKeyPrompt) {
        const std::wstring_view desc = TrZhEn(
            L"输入 25 位 Windows 产品密钥（XXXXX-XXXXX-XXXXX-XXXXX-XXXXX），点击安装后将通过管理员权限应用。",
            L"Enter a 25-character Windows product key (XXXXX-XXXXX-XXXXX-XXXXX-XXXXX). Requires administrator permission.");
        PaintTextPromptBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"安装密钥", L"Install"),
            core::FluentIconGlyph::ShieldAdmin,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::WifiPasswordQr) {
        const auto ql = ComputeWifiQrLayout(inner);
        auto* text_pri = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary);
        auto* text_sec = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary);
        const auto& sec = owner_->wifi_secret_result_;
        const bool can_copy = !owner_->wifi_secret_loading_ && !sec.password.empty();

        if (owner_->wifi_secret_loading_) {
            if (text_sec) {
                if (auto ll = ctx.brushes->CreateTextLayout(
                        TrZhEn(L"正在通过管理员权限获取网络密码...", L"Retrieving network password..."),
                        core::TextFormatRole::Body,
                        inner.Width(),
                        60.0f,
                        false)) {
                    ll->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    ll->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(inner.left, inner.top + 80.0f), ll.Get(), text_sec);
                }
            }
        } else {
            // Security subtitle at top of body
            if (text_sec && !sec.auth_display.empty()) {
                std::wstring meta = sec.auth_display;
                if (sec.is_hidden) {
                    meta += TrZhEn(L" · 隐藏网络", L" · Hidden");
                }
                if (auto ml = ctx.brushes->CreateTextLayout(
                        meta, core::TextFormatRole::Caption, inner.Width(), 18.0f, true)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(inner.left, inner.top), ml.Get(), text_sec);
                }
            }

            // Crisp vector QR Code (white quiet zone + pure black modules)
            const auto& qr = owner_->wifi_qr_matrix_;
            if (qr.IsValid()) {
                constexpr float kQrBoxSize = 188.0f;
                const float box_x = std::floor(inner.left + (inner.Width() - kQrBoxSize) * 0.5f);
                const float box_y = std::floor(inner.top + 24.0f);
                const D2D1_RECT_F qr_bg = D2D1::RectF(box_x, box_y, box_x + kQrBoxSize, box_y + kQrBoxSize);
                FillRoundedRectZeroCurve(ctx, qr_bg, 8.0f, ColorRgba{1.0f, 1.0f, 1.0f, 1.0f});

                const int quiet_modules = 2;
                const int total_mods = qr.size + quiet_modules * 2;
                const float pad = 8.0f;
                const float avail = kQrBoxSize - pad * 2.0f;
                const float mod_sz = std::floor(avail / static_cast<float>(total_mods));
                const float grid_px = mod_sz * static_cast<float>(qr.size);
                const float gx0 = std::floor(box_x + (kQrBoxSize - grid_px) * 0.5f);
                const float gy0 = std::floor(box_y + (kQrBoxSize - grid_px) * 0.5f);

                if (auto* black_br = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, 1.0f})) {
                    for (int y = 0; y < qr.size; ++y) {
                        int x = 0;
                        while (x < qr.size) {
                            if (!qr.Get(x, y)) {
                                ++x;
                                continue;
                            }
                            int run_end = x + 1;
                            while (run_end < qr.size && qr.Get(run_end, y)) {
                                ++run_end;
                            }
                            ctx.dc->FillRectangle(
                                D2D1::RectF(
                                    gx0 + static_cast<float>(x) * mod_sz,
                                    gy0 + static_cast<float>(y) * mod_sz,
                                    gx0 + static_cast<float>(run_end) * mod_sz,
                                    gy0 + static_cast<float>(y + 1) * mod_sz),
                                black_br);
                            x = run_end;
                        }
                    }
                }

                if (text_sec) {
                    if (auto hint = ctx.brushes->CreateTextLayout(
                            TrZhEn(L"使用手机扫码连接此网络", L"Scan with your phone to join this network"),
                            core::TextFormatRole::Caption,
                            inner.Width(),
                            18.0f,
                            true)) {
                        hint->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(inner.left, box_y + kQrBoxSize + 6.0f), hint.Get(), text_sec);
                    }
                }
            }

            // Password display box (clickable to copy + right-aligned copy icon)
            const bool pwd_hov = can_copy && hovered_.zone == HitTarget::Zone::ModalConfirmBtn;
            const bool pwd_prs = can_copy && pressed_.zone == HitTarget::Zone::ModalConfirmBtn;
            const D2D1_RECT_F pwd_rc = D2D1::RectF(
                ql.pwd_box_rc.left, ql.pwd_box_rc.top, ql.pwd_box_rc.right, ql.pwd_box_rc.bottom);
            const ColorRgba pwd_bg = is_dark
                ? ColorRgba{1.0f, 1.0f, 1.0f, pwd_prs ? 0.12f : (pwd_hov ? 0.095f : 0.06f)}
                : ColorRgba{0.0f, 0.0f, 0.0f, pwd_prs ? 0.09f : (pwd_hov ? 0.07f : 0.045f)};
            FillRoundedRectZeroCurve(ctx, pwd_rc, 6.0f, pwd_bg);

            std::wstring pwd_text;
            if (sec.is_open) {
                pwd_text = std::wstring(TrZhEn(L"开放网络（无需密码）", L"Open network (no password)"));
            } else if (sec.is_enterprise) {
                pwd_text = std::wstring(TrZhEn(
                    L"企业认证网络不支持导出明文密码",
                    L"Enterprise networks do not store a shared password"));
            } else if (!sec.password.empty()) {
                pwd_text = sec.password;
            } else {
                pwd_text = std::wstring(TrZhEn(L"未找到已保存的明文密码", L"No saved password available"));
            }
            const float side_pad = can_copy ? 34.0f : 12.0f;
            if (auto pl = ctx.brushes->CreateTextLayout(
                    pwd_text,
                    !sec.password.empty() ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Caption,
                    (std::max)(40.0f, ql.pwd_box_rc.Width() - side_pad * 2.0f),
                    ql.pwd_box_rc.Height(),
                    true)) {
                pl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                pl->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (auto* fg = !sec.password.empty() ? text_pri : text_sec) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(ql.pwd_box_rc.left + side_pad, ql.pwd_box_rc.top), pl.Get(), fg);
                }
            }
            if (can_copy) {
                ID2D1SolidColorBrush* icon_br = (pwd_hov || pwd_prs) ? text_pri : text_sec;
                if (icon_br != nullptr) {
                    const RectF copy_rc = RectF::FromXYWH(
                        ql.pwd_box_rc.right - 28.0f,
                        ql.pwd_box_rc.top + (ql.pwd_box_rc.Height() - 18.0f) * 0.5f,
                        18.0f,
                        18.0f);
                    ctx.brushes->DrawIconGlyph(ctx.dc, core::FluentIconGlyph::Copy, copy_rc, icon_br, 13.0f);
                }
            }
        }

        // Bottom-right Close button
        InlineActionBtn close_btn{};
        close_btn.label = std::wstring(TrZhEn(L"关闭", L"Close"));
        PaintInlineButton(
            ctx,
            close_btn,
            ql.close_btn_rc,
            hovered_.zone == HitTarget::Zone::ModalCancelBtn,
            pressed_.zone == HitTarget::Zone::ModalCancelBtn,
            is_dark,
            false);
    } else if (owner_->active_modal_ == OverlayModalKind::ExitLiteShellConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将退出 LiteShell 并恢复 Windows 默认桌面与任务栏，不会卸载程序或清除配置；桌面将保留切回快捷方式。",
            L"Exit LiteShell and restore the default Windows desktop and taskbar. Your installation and settings stay intact, with a shortcut on the desktop to switch back.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"确认退出", L"Exit"),
            ModalBtnStyle::Secondary,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::RestoreDefaultsConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将常规与外观配置重置为初始默认值，同时保留当前壁纸与固定项，是否继续？",
            L"Reset general and appearance settings to defaults while keeping your wallpaper and pinned items?");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"确认恢复", L"Restore"),
            ModalBtnStyle::Danger,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::UpdateDeployConfirm) {
        const std::wstring tgt_w = os::FileSystemUtils::Utf8ToWide(
            owner_->update_snapshot_.latest_version);
        const std::wstring desc = I18n::IsEnglish()
            ? std::format(
                  L"Update LiteShell to v{}. This requires administrator permission and will briefly restart the desktop without closing open apps.",
                  tgt_w)
            : ZhUiStr(std::format(
                  L"即将更新到 v{}。过程需要管理员权限，并会短暂重启桌面，不影响已打开的软件。",
                  tgt_w));
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"立即更新", L"Install now"),
            ModalBtnStyle::Primary,
            ModalBtnStyle::Secondary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::WuUninstallConfirm) {
        const auto& kb = owner_->wu_pending_uninstall_item_;
        const std::wstring target_lbl = !kb.kb_digits.empty()
            ? std::format(L"KB{} ({})", kb.kb_digits, kb.title)
            : kb.title;
        const std::wstring desc = I18n::IsEnglish()
            ? std::format(
                  L"Uninstall {}? Administrator confirmation is required, and the device will not restart automatically.",
                  target_lbl)
            : ZhUiStr(std::format(
                  L"将卸载 {}，需要管理员权限确认，卸载完成后不会自动重启。",
                  target_lbl));
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"确认卸载", L"Uninstall"),
            ModalBtnStyle::Danger,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::WuRebootConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将应用待处理的更新并重启电脑，请先保存当前工作。",
            L"Windows will apply pending updates and restart. Please save your work first.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"更新并重启", L"Update & restart"),
            ModalBtnStyle::Primary,
            ModalBtnStyle::Secondary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::WuShutdownConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将应用待处理的更新并关闭电脑，请先保存当前工作。",
            L"Windows will apply pending updates and shut down. Please save your work first.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"更新并关机", L"Update & shut down"),
            ModalBtnStyle::Primary,
            ModalBtnStyle::Secondary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::VpnDeleteConfirm) {
        const std::wstring desc = I18n::IsEnglish()
            ? std::format(L"Remove VPN connection \"{}\"?", owner_->vpn_pending_delete_name_)
            : ZhUiStr(std::format(L"确认删除 VPN 连接“{}”？", owner_->vpn_pending_delete_name_));
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"删除", L"Delete"),
            ModalBtnStyle::Danger,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::NetResetStackConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将重置 Winsock 目录与 TCP/IP 协议栈，不删除网络适配器与已保存的 WLAN，部分更改重启后完全生效。",
            L"Resets Winsock and TCP/IP stack without removing adapters or saved Wi-Fi. A restart is recommended.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"立即重置", L"Reset now"),
            ModalBtnStyle::Primary,
            ModalBtnStyle::Secondary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::NetResetFullConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"将清理并重建所有网络适配器，同时还原自定义 IP、DNS 与协议栈配置。执行后必须重启电脑生效。",
            L"Cleans up and reinstalls all network adapters and resets custom IP/DNS settings. A restart is required.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            Tr(StringId::RunDialogCancel),
            TrZhEn(L"立即重置", L"Reset now"),
            ModalBtnStyle::Danger,
            ModalBtnStyle::Primary,
            is_dark);
    } else if (owner_->active_modal_ == OverlayModalKind::NetRebootConfirm) {
        const std::wstring_view desc = TrZhEn(
            L"网络重置已提交，请保存当前工作并重启电脑以完成适配器重建。",
            L"Network reset has been queued. Save your work and restart your PC to finish reinstalling adapters.");
        PaintSimpleConfirmBody(
            ctx,
            content_rc,
            desc,
            TrZhEn(L"稍后重启", L"Restart later"),
            TrZhEn(L"立即重启", L"Restart now"),
            ModalBtnStyle::Primary,
            ModalBtnStyle::Secondary,
            is_dark);
    }
}

void SettingsDialogWindow::SettingsRootWidget::PaintInlineToast(
    const ui::PaintContext& ctx,
    const RectF& local,
    bool is_dark) const {
    if (owner_ == nullptr ||
        owner_->inline_toast_kind_ == InlineToastKind::None ||
        owner_->inline_toast_message_.empty()) {
        inline_toast_rc_dip_ = {};
        return;
    }

    const float area_left = (owner_->mode_ == DialogMode::FullSettings)
        ? GetSidebarWidthDip()
        : 0.0f;
    const float area_w = (std::max)(120.0f, local.Width() - area_left);

    constexpr float kToastH = 36.0f;
    constexpr float kBottomMargin = 14.0f;
    constexpr float kPadX = 14.0f;
    constexpr float kIconW = 18.0f;
    constexpr float kIconGap = 7.0f;

    const float max_pill_w = (std::max)(140.0f, area_w - 36.0f);
    const float max_text_w = (std::max)(48.0f, max_pill_w - kPadX * 2.0f - kIconW - kIconGap);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> msg_layout = ctx.brushes->CreateTextLayout(
        owner_->inline_toast_message_,
        core::TextFormatRole::Body,
        max_text_w,
        kToastH,
        true);
    float text_w = 0.0f;
    if (msg_layout) {
        msg_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(msg_layout->GetMetrics(&metrics))) {
            text_w = (std::min)(max_text_w, metrics.widthIncludingTrailingWhitespace);
        }
    }

    const float pill_w = std::clamp(
        kPadX * 2.0f + kIconW + kIconGap + std::ceil(text_w),
        120.0f,
        max_pill_w);
    const float pill_x = std::floor(area_left + (area_w - pill_w) * 0.5f);
    const float pill_y = std::floor(local.Height() - kBottomMargin - kToastH);
    const RectF rc = RectF::FromXYWH(pill_x, pill_y, pill_w, kToastH);
    inline_toast_rc_dip_ = rc;

    const float op = ctx.accumulated_opacity;

    // Elevated toast surface pill (single FillRoundedRectangle; zero extra shadow/stroke curves
    // to stay strictly within Adreno's <=18 curved primitive budget and 1-DrawRoundedRect rule).
    ColorRgba bg_col = is_dark
        ? ColorRgba{0.17f, 0.17f, 0.19f, 0.96f * op}
        : ColorRgba{0.98f, 0.98f, 0.99f, 0.97f * op};
    if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
        ctx.dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom), 8.0f, 8.0f),
            bg_br);
    }

    const bool is_warn = (owner_->inline_toast_kind_ == InlineToastKind::Warning);
    const core::ThemeBrushRole icon_role =
        is_warn ? core::ThemeBrushRole::Warning : core::ThemeBrushRole::Success;
    const core::FluentIconGlyph icon_glyph =
        is_warn ? core::FluentIconGlyph::Warning : core::FluentIconGlyph::CheckMark;
    ColorRgba icon_col = ctx.brushes->GetBrushColor(icon_role);
    icon_col.a *= op;
    if (auto* icon_br = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
        const RectF icon_rc = RectF::FromXYWH(rc.left + kPadX, rc.top, kIconW, kToastH);
        ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rc, icon_br, 15.0f);
    }

    if (msg_layout) {
        ColorRgba fg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextPrimary);
        fg_col.a *= op;
        if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg_col)) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(rc.left + kPadX + kIconW + kIconGap, rc.top),
                msg_layout.Get(),
                fg_br);
        }
    }
}

void SettingsDialogWindow::SettingsRootWidget::FillRoundedRectZeroCurve(
    const ui::PaintContext& ctx,
    const D2D1_RECT_F& rect_dip,
    float radius_dip,
    ColorRgba color) const noexcept {
    if (!ctx.IsValid() || color.a <= 0.002f ||
        rect_dip.right <= rect_dip.left || rect_dip.bottom <= rect_dip.top) {
        return;
    }
    const float scale = (std::max)(0.5f, ctx.scale_factor);
    D2D1_MATRIX_3X2_F tf{};
    ctx.dc->GetTransform(&tf);
    const int px_l = static_cast<int>(std::lround((rect_dip.left + tf.dx) * scale));
    const int px_t = static_cast<int>(std::lround((rect_dip.top + tf.dy) * scale));
    const int px_r = static_cast<int>(std::lround((rect_dip.right + tf.dx) * scale));
    const int px_b = static_cast<int>(std::lround((rect_dip.bottom + tf.dy) * scale));
    const int px_w = px_r - px_l;
    const int px_h = px_b - px_t;
    if (px_w <= 0 || px_h <= 0) {
        return;
    }

    const float inv_s = 1.0f / scale;
    const float x0 = static_cast<float>(px_l) * inv_s - tf.dx;
    const float y0 = static_cast<float>(px_t) * inv_s - tf.dy;
    const float x1 = static_cast<float>(px_r) * inv_s - tf.dx;
    const float y1 = static_cast<float>(px_b) * inv_s - tf.dy;

    const int max_r_px = (std::min)(px_w, px_h) / 2;
    const int r_px = std::clamp(static_cast<int>(std::lround(radius_dip * scale)), 0, max_r_px);
    if (r_px <= 0) {
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(color)) {
            const auto prev_aa = ctx.dc->GetAntialiasMode();
            ctx.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            ctx.dc->FillRectangle(D2D1::RectF(x0, y0, x1, y1), br);
            ctx.dc->SetAntialiasMode(prev_aa);
        }
        return;
    }

    if (corner_sprite_dc_ != ctx.dc) {
        corner_sprite_cache_.clear();
        corner_sprite_dc_ = ctx.dc;
    }

    const float cr = std::clamp(color.r, 0.0f, 1.0f);
    const float cg = std::clamp(color.g, 0.0f, 1.0f);
    const float cb = std::clamp(color.b, 0.0f, 1.0f);
    const float ca = std::clamp(color.a, 0.0f, 1.0f);
    const uint32_t ab = static_cast<uint32_t>(std::lround(ca * 255.0f));
    const uint32_t rb = static_cast<uint32_t>(std::lround(cr * ca * 255.0f));
    const uint32_t gb = static_cast<uint32_t>(std::lround(cg * ca * 255.0f));
    const uint32_t bb = static_cast<uint32_t>(std::lround(cb * ca * 255.0f));
    const uint32_t premul_key = (ab << 24) | (rb << 16) | (gb << 8) | bb;

    ID2D1Bitmap1* bmp = nullptr;
    for (const auto& e : corner_sprite_cache_) {
        if (e.r_px == static_cast<uint32_t>(r_px) && e.premul_bgra == premul_key) {
            bmp = e.bitmap.Get();
            break;
        }
    }
    if (bmp == nullptr) {
        const int dim = r_px * 2;
        std::vector<uint32_t> pixels(static_cast<size_t>(dim) * static_cast<size_t>(dim), 0u);
        const float rf = static_cast<float>(r_px);
        const float r2 = rf * rf;
        for (int py = 0; py < dim; ++py) {
            for (int px = 0; px < dim; ++px) {
                int hits = 0;
                for (int sy = 0; sy < 4; ++sy) {
                    const float dy =
                        (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) * 0.25f) - rf;
                    for (int sx = 0; sx < 4; ++sx) {
                        const float dx =
                            (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) * 0.25f) - rf;
                        if (dx * dx + dy * dy <= r2) {
                            ++hits;
                        }
                    }
                }
                if (hits > 0) {
                    const float cov = static_cast<float>(hits) * (1.0f / 16.0f);
                    const float a = std::clamp(ca * cov, 0.0f, 1.0f);
                    const uint32_t pab = static_cast<uint32_t>(std::lround(a * 255.0f));
                    const uint32_t prb = static_cast<uint32_t>(std::lround(cr * a * 255.0f));
                    const uint32_t pgb = static_cast<uint32_t>(std::lround(cg * a * 255.0f));
                    const uint32_t pbb = static_cast<uint32_t>(std::lround(cb * a * 255.0f));
                    pixels[static_cast<size_t>(py) * static_cast<size_t>(dim) +
                           static_cast<size_t>(px)] =
                        (pab << 24) | (prb << 16) | (pgb << 8) | pbb;
                }
            }
        }

        D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f,
            96.0f);
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> created;
        if (SUCCEEDED(ctx.dc->CreateBitmap(
                D2D1::SizeU(static_cast<UINT32>(dim), static_cast<UINT32>(dim)),
                pixels.data(),
                static_cast<UINT32>(dim * 4),
                &props,
                &created)) &&
            created != nullptr) {
            if (corner_sprite_cache_.size() >= 32u) {
                corner_sprite_cache_.erase(corner_sprite_cache_.begin());
            }
            bmp = created.Get();
            corner_sprite_cache_.push_back(
                CornerDiskCacheEntry{static_cast<uint32_t>(r_px), premul_key, std::move(created)});
        }
    }

    if (bmp == nullptr) {
        if (auto* br = ctx.brushes->GetOrCreateSolidBrush(color)) {
            ctx.dc->FillRectangle(D2D1::RectF(x0, y0, x1, y1), br);
        }
        return;
    }

    const float r_dip = static_cast<float>(r_px) * inv_s;
    const float r_src = static_cast<float>(r_px);
    const float d_src = static_cast<float>(r_px * 2);

    const D2D1_RECT_F s_tl = D2D1::RectF(0.0f, 0.0f, r_src, r_src);
    const D2D1_RECT_F s_tr = D2D1::RectF(r_src, 0.0f, d_src, r_src);
    const D2D1_RECT_F s_bl = D2D1::RectF(0.0f, r_src, r_src, d_src);
    const D2D1_RECT_F s_br = D2D1::RectF(r_src, r_src, d_src, d_src);

    const D2D1_RECT_F d_tl = D2D1::RectF(x0, y0, x0 + r_dip, y0 + r_dip);
    const D2D1_RECT_F d_tr = D2D1::RectF(x1 - r_dip, y0, x1, y0 + r_dip);
    const D2D1_RECT_F d_bl = D2D1::RectF(x0, y1 - r_dip, x0 + r_dip, y1);
    const D2D1_RECT_F d_br = D2D1::RectF(x1 - r_dip, y1 - r_dip, x1, y1);

    ctx.dc->DrawBitmap(bmp, &d_tl, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_tl);
    ctx.dc->DrawBitmap(bmp, &d_tr, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_tr);
    ctx.dc->DrawBitmap(bmp, &d_bl, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_bl);
    ctx.dc->DrawBitmap(bmp, &d_br, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &s_br);

    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(color)) {
        const auto prev_aa = ctx.dc->GetAntialiasMode();
        ctx.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        if (px_w > r_px * 2) {
            ctx.dc->FillRectangle(D2D1::RectF(x0 + r_dip, y0, x1 - r_dip, y0 + r_dip), br);
            ctx.dc->FillRectangle(D2D1::RectF(x0 + r_dip, y1 - r_dip, x1 - r_dip, y1), br);
        }
        if (px_h > r_px * 2) {
            ctx.dc->FillRectangle(D2D1::RectF(x0, y0 + r_dip, x1, y1 - r_dip), br);
        }
        ctx.dc->SetAntialiasMode(prev_aa);
    }
}

} // namespace liteshell::modules
