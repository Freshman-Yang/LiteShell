#include "os/pch.h"
#include "CalendarFlyoutWindow.h"
#include "os/input/InputHookThread.h"

namespace liteshell::modules {

namespace {

constexpr wchar_t kCalendarWindowClassName[] = L"LiteShell_CalendarFlyoutWnd";
constexpr UINT_PTR kClockSecondTimerId = 0x3401;
constexpr UINT_PTR kTimerIdOutsideWatch = 0x3403;
constexpr UINT kOutsideWatchIntervalMs = 40;
constexpr uint64_t kOpenDeactivateGraceMs = 250;
constexpr uint64_t kDeactivateToggleDebounceMs = 180;

constexpr uint64_t kAnimTagOpenClose = 0xCA1E0001ULL;
constexpr uint64_t kAnimTagCollapse  = 0xCA1E0002ULL;
constexpr uint64_t kAnimTagMonthSlide = 0xCA1E0003ULL;
constexpr uint64_t kAnimTagDragSnap  = 0xCA1E0004ULL;

constexpr float kHeaderHeightDip = CalendarFlyoutWindow::kCollapsedHeightDip; // 88 DIP
constexpr float kNavBarTopDip = 92.0f;
constexpr float kNavBarHeightDip = 38.0f; // y = 92 .. 130 DIP
constexpr float kWeekdayTopDip = 132.0f;
constexpr float kWeekdayBarHeightDip = 26.0f; // y = 132 .. 158 DIP
constexpr float kGridTopDip = 160.0f;
constexpr float kGridBottomDip = 426.0f; // y = 160 .. 426 DIP
constexpr float kHorizontalPaddingDip = 20.0f;
constexpr float kGridHorizPaddingDip = 14.0f; // x = 14 .. 346 DIP
constexpr float kCellPillWidthDip = 42.0f;
constexpr float kCellPillHeightDip = 38.0f;
constexpr float kCellPillCornerRadiusDip = 8.0f;

[[nodiscard]] const wchar_t* GetChineseWeekdayFull(int32_t day_of_week) noexcept {
    static constexpr const wchar_t* kNames[7] = {
        L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"
    };
    return kNames[(day_of_week >= 0 && day_of_week < 7) ? day_of_week : 0];
}

[[nodiscard]] const wchar_t* GetEnglishWeekdayFull(int32_t day_of_week) noexcept {
    static constexpr const wchar_t* kNames[7] = {
        L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"
    };
    return kNames[(day_of_week >= 0 && day_of_week < 7) ? day_of_week : 0];
}

[[nodiscard]] const wchar_t* GetEnglishMonthFull(int32_t month) noexcept {
    static constexpr const wchar_t* kMonths[12] = {
        L"January", L"February", L"March", L"April", L"May", L"June",
        L"July", L"August", L"September", L"October", L"November", L"December"
    };
    return kMonths[(month >= 1 && month <= 12) ? (month - 1) : 0];
}

[[nodiscard]] const wchar_t* GetEnglishMonthShort(int32_t month) noexcept {
    static constexpr const wchar_t* kMonths[12] = {
        L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
        L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"
    };
    return kMonths[(month >= 1 && month <= 12) ? (month - 1) : 0];
}

[[nodiscard]] bool IsAnyMouseButtonDown() noexcept {
    return ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
           ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
           ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
}

[[nodiscard]] bool IsCursorOnTaskbarWindow(POINT pt) noexcept {
    return os::Win32Window::IsCursorOnTaskbarWindow(pt);
}

} // namespace

// ============================================================================
// CalendarGridWidget: Sleek Win11 Header, Collapse Body & Dual-Grid Month Slide
// ============================================================================

class CalendarFlyoutWindow::CalendarGridWidget : public Widget {
public:
    explicit CalendarGridWidget(CalendarFlyoutWindow* owner)
        : owner_(owner) {
        SetFocusable(true);
    }

    void ResetInteractionState() noexcept {
        hovered_cell_index_.reset();
        pressed_cell_index_.reset();
        nav_title_hovered_ = false;
        nav_title_pressed_ = false;
        dragging_grid_ = false;
        drag_offset_y_ = 0.0f;
        wheel_accum_ = 0.0f;
    }

    [[nodiscard]] float GetDragOffsetY() const noexcept { return drag_offset_y_; }
    void SetDragOffsetY(float val) noexcept {
        drag_offset_y_ = val;
        Invalidate();
    }

    [[nodiscard]] RectF GetNavTitleButtonRectLocal() const noexcept {
        const float body_y_shift = (owner_ != nullptr) ? (-10.0f * owner_->collapse_progress_) : 0.0f;
        const float y = 96.0f + body_y_shift;
        return RectF::FromXYWH(14.0f, y, 226.0f, 30.0f);
    }

    [[nodiscard]] RectF GetGridClipRectLocal() const noexcept {
        const RectF local = GetLocalBounds();
        const float right = (std::max)(kGridHorizPaddingDip + 70.0f, local.Width() - kGridHorizPaddingDip);
        return RectF{
            kGridHorizPaddingDip,
            kGridTopDip,
            right,
            kGridBottomDip,
        };
    }

    [[nodiscard]] RectF GetActiveGridRectLocal() const noexcept {
        if (owner_ == nullptr || owner_->view_mode_ == CalendarViewMode::MonthDays) {
            return GetGridClipRectLocal();
        }
        const RectF local = GetLocalBounds();
        const float top = kWeekdayTopDip + 4.0f;
        const float right = (std::max)(kGridHorizPaddingDip + 70.0f, local.Width() - kGridHorizPaddingDip);
        return RectF{
            kGridHorizPaddingDip,
            top,
            right,
            kGridBottomDip,
        };
    }

    [[nodiscard]] RectF GetCellBoundsInGrid(const RectF& grid_rc, size_t index, float y_shift_dip) const noexcept {
        if (index >= 42) {
            return {};
        }
        const float col_w = grid_rc.Width() / 7.0f;
        const float row_h = grid_rc.Height() / 6.0f;
        const size_t col = index % 7;
        const size_t row = index / 7;
        const float x = grid_rc.left + static_cast<float>(col) * col_w;
        const float y = grid_rc.top + static_cast<float>(row) * row_h + y_shift_dip;
        return RectF::FromXYWH(x, y, col_w, row_h);
    }

    [[nodiscard]] RectF GetActiveCellRectLocal(size_t index) const noexcept {
        const RectF grid = GetActiveGridRectLocal();
        if (owner_ == nullptr || owner_->view_mode_ == CalendarViewMode::MonthDays) {
            return GetCellBoundsInGrid(grid, index, 0.0f);
        }
        const size_t cols = 4;
        const size_t rows = (owner_->view_mode_ == CalendarViewMode::YearMonths) ? 3 : 4;
        if (index >= cols * rows) {
            return {};
        }
        const float col_w = grid.Width() / static_cast<float>(cols);
        const float row_h = grid.Height() / static_cast<float>(rows);
        const size_t col = index % cols;
        const size_t row = index / cols;
        return RectF::FromXYWH(
            grid.left + static_cast<float>(col) * col_w,
            grid.top + static_cast<float>(row) * row_h,
            col_w,
            row_h);
    }

    void InvalidateCellLocalRect(std::optional<size_t> index) {
        if (!index.has_value()) {
            return;
        }
        const RectF rc = GetActiveCellRectLocal(*index);
        if (!rc.IsEmpty()) {
            InvalidateLocalRect(rc.Inflate(2.0f, 2.0f));
        }
    }

    [[nodiscard]] RectF GetCellPillRectInGrid(const RectF& grid_rc, size_t index, float y_shift_dip) const noexcept {
        if (index >= 42) {
            return {};
        }
        const float col_w = grid_rc.Width() / 7.0f;
        const float row_h = grid_rc.Height() / 6.0f;
        const size_t col = index % 7;
        const size_t row = index / 7;

        const float slot_cx = grid_rc.left + (static_cast<float>(col) + 0.5f) * col_w;
        const float slot_cy = grid_rc.top + (static_cast<float>(row) + 0.5f) * row_h + y_shift_dip;
        const float pill_w = (std::min)(kCellPillWidthDip, col_w - 2.0f);
        const float pill_h = (std::min)(kCellPillHeightDip, row_h - 2.0f);
        return RectF::FromXYWH(slot_cx - pill_w * 0.5f, slot_cy - pill_h * 0.5f, pill_w, pill_h);
    }

    [[nodiscard]] std::optional<size_t> HitTestCellIndex(PointF local_pt) const noexcept {
        if (owner_ != nullptr && owner_->collapse_progress_ > 0.35f) {
            return std::nullopt;
        }
        const RectF grid = GetActiveGridRectLocal();
        if (!grid.Contains(local_pt)) {
            return std::nullopt;
        }
        if (owner_ != nullptr && owner_->view_mode_ == CalendarViewMode::YearMonths) {
            const int32_t col = std::clamp(
                static_cast<int32_t>((local_pt.x - grid.left) / (grid.Width() / 4.0f)), 0, 3);
            const int32_t row = std::clamp(
                static_cast<int32_t>((local_pt.y - grid.top) / (grid.Height() / 3.0f)), 0, 2);
            return static_cast<size_t>(row * 4 + col);
        }
        if (owner_ != nullptr && owner_->view_mode_ == CalendarViewMode::DecadeYears) {
            const int32_t col = std::clamp(
                static_cast<int32_t>((local_pt.x - grid.left) / (grid.Width() / 4.0f)), 0, 3);
            const int32_t row = std::clamp(
                static_cast<int32_t>((local_pt.y - grid.top) / (grid.Height() / 4.0f)), 0, 3);
            return static_cast<size_t>(row * 4 + col);
        }
        const int32_t col = std::clamp(
            static_cast<int32_t>((local_pt.x - grid.left) / (grid.Width() / 7.0f)), 0, 6);
        const int32_t row = std::clamp(
            static_cast<int32_t>((local_pt.y - grid.top) / (grid.Height() / 6.0f)), 0, 5);
        return static_cast<size_t>(row * 7 + col);
    }

    void Arrange(const RectF& final_rect_dip) override {
        SetBounds(final_rect_dip);
        ArrangeButtons();
    }

    void ArrangeButtons() {
        if (owner_ == nullptr) {
            return;
        }
        if (owner_->collapse_btn_) {
            owner_->collapse_btn_->SetVisible(false);
        }
        if (owner_->today_jump_btn_) {
            owner_->today_jump_btn_->Arrange(RectF::FromXYWH(310.0f, 18.0f, 28.0f, 28.0f));
        }

        const bool body_interactive = (owner_->collapse_progress_ < 0.25f);
        const float body_y_shift = -10.0f * owner_->collapse_progress_;
        const float nav_btn_y = 96.0f + body_y_shift;

        if (owner_->prev_month_btn_) {
            owner_->prev_month_btn_->SetVisible(body_interactive);
            owner_->prev_month_btn_->Arrange(RectF::FromXYWH(276.0f, nav_btn_y, 30.0f, 30.0f));
        }
        if (owner_->next_month_btn_) {
            owner_->next_month_btn_->SetVisible(body_interactive);
            owner_->next_month_btn_->Arrange(RectF::FromXYWH(312.0f, nav_btn_y, 30.0f, 30.0f));
        }
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float radius = owner_->corner_radius_dip_;
        const float op = ctx.accumulated_opacity;

        // 0. Card frosted-glass surface & crisp outer border
        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left, local.top, local.right, local.bottom),
            radius,
            radius);

        bool is_dark_theme = true;
        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        if (owner_->ctx_.themeManager != nullptr) {
            const ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
            is_dark_theme = theme.is_dark_mode;
            bg_col = ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, false);
        }
        bg_col.a *= op;
        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        const bool clip_avoids_corners =
            has_clip &&
            ((ctx.clip_rect_dip.top >= local.top + radius + 1.0f &&
              ctx.clip_rect_dip.bottom <= local.bottom - radius - 1.0f) ||
             (ctx.clip_rect_dip.left >= local.left + radius + 1.0f &&
              ctx.clip_rect_dip.right <= local.right - radius - 1.0f));
        if (ID2D1SolidColorBrush* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            if (clip_avoids_corners) {
                // Hardware scissor constrains pixels to dirty rect; FillRectangle avoids corner tessellation
                ctx.dc->FillRectangle(
                    D2D1::RectF(local.left, local.top, local.right, local.bottom),
                    bg_brush);
            } else {
                ctx.dc->FillRoundedRectangle(card_rr, bg_brush);
            }
        }

        const bool clip_strictly_interior =
            clip_avoids_corners &&
            ctx.clip_rect_dip.left >= local.left + 2.5f &&
            ctx.clip_rect_dip.top >= local.top + 2.5f &&
            ctx.clip_rect_dip.right <= local.right - 2.5f &&
            ctx.clip_rect_dip.bottom <= local.bottom - 2.5f;
        if (!clip_strictly_interior) {
            ColorRgba border_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
            border_col.a *= op;
            if (ID2D1SolidColorBrush* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                ctx.dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(local.left + 0.5f, local.top + 0.5f, local.right - 0.5f, local.bottom - 0.5f),
                        radius,
                        radius),
                    border_brush,
                    1.0f);
            }
        }

        core::PushPixelSnappedClip(
            ctx.dc,
            D2D1::RectF(local.left + 1.0f, local.top + 1.0f, local.right - 1.0f, local.bottom - 1.0f),
            ctx.scale_factor);

        const float body_alpha = std::clamp(1.0f - owner_->collapse_progress_, 0.0f, 1.0f);

        auto make_brush = [&](ThemeBrushRole role, float extra_alpha = 1.0f) -> ID2D1SolidColorBrush* {
            ColorRgba c = ctx.brushes->GetBrushColor(role);
            c.a *= (op * extra_alpha);
            return ctx.brushes->GetOrCreateSolidBrush(c);
        };

        // 1. Top Header Banner: Hero Clock + Return-to-Today Pill + Date & Lunar Subtitle
        if (!has_clip || ctx.clip_rect_dip.top <= kHeaderHeightDip + 1.5f) {
            PaintTopHeaderBanner(ctx, local, op, body_alpha, is_dark_theme);
        }

        // 2. Collapsible Body (Month Nav Bar + Weekday Strip + 6x7 Month Grid)
        if (body_alpha > 0.01f && local.Height() > kHeaderHeightDip + 4.0f &&
            (!has_clip || ctx.clip_rect_dip.bottom >= kHeaderHeightDip - 1.5f)) {
            const float body_y_shift = -10.0f * owner_->collapse_progress_;

            if (!has_clip ||
                (ctx.clip_rect_dip.bottom >= kHeaderHeightDip - 1.5f &&
                 ctx.clip_rect_dip.top <= kHeaderHeightDip + 1.5f)) {
                if (ID2D1SolidColorBrush* div_br = make_brush(ThemeBrushRole::BorderSubtle, body_alpha * 0.5f)) {
                    const float y_px = LayoutEngine::SnapDipToPixel(kHeaderHeightDip, ctx.dpi);
                    ctx.dc->DrawLine(
                        D2D1::Point2F(16.0f, y_px),
                        D2D1::Point2F(local.right - 16.0f, y_px),
                        div_br,
                        1.0f);
                }
            }

            if (!has_clip || ctx.clip_rect_dip.bottom >= kHeaderHeightDip + 0.5f) {
                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(local.left + 1.0f, kHeaderHeightDip + 1.0f, local.right - 1.0f, local.bottom - 1.0f),
                    ctx.scale_factor);

                ID2D1SolidColorBrush* body_primary = make_brush(ThemeBrushRole::TextPrimary, body_alpha);
                ID2D1SolidColorBrush* body_secondary = make_brush(ThemeBrushRole::TextSecondary, body_alpha);

                // 2A. Interactive Month/Year/Decade Navigation Title Pill Button (y = 92 .. 130 DIP, x = 20 .. 240 DIP)
                const float nav_top = kNavBarTopDip + body_y_shift;
                if (!has_clip ||
                    (ctx.clip_rect_dip.bottom >= nav_top - 2.0f &&
                     ctx.clip_rect_dip.top <= nav_top + kNavBarHeightDip + 2.0f)) {
                    const RectF nav_btn_rc = GetNavTitleButtonRectLocal();
                    const bool can_step_up = (owner_->view_mode_ != CalendarViewMode::DecadeYears);
                    if (can_step_up && (nav_title_hovered_ || nav_title_pressed_)) {
                        ColorRgba pill_col = ctx.brushes->GetBrushColor(
                            nav_title_pressed_ ? ThemeBrushRole::PressedOverlay : ThemeBrushRole::HoverOverlay);
                        pill_col.a *= (op * body_alpha);
                        if (auto* pill_br = ctx.brushes->GetOrCreateSolidBrush(pill_col)) {
                            ctx.dc->FillRoundedRectangle(
                                D2D1::RoundedRect(
                                    D2D1::RectF(nav_btn_rc.left, nav_btn_rc.top, nav_btn_rc.right, nav_btn_rc.bottom),
                                    6.0f,
                                    6.0f),
                                pill_br);
                        }
                    }

                    if (body_primary != nullptr && !owner_->month_nav_title_text_.empty()) {
                        IDWriteTextFormat* nav_fmt = ctx.brushes->GetOrCreateTextFormat(
                            L"", 15.5f,
                            DWRITE_FONT_WEIGHT_SEMI_BOLD,
                            DWRITE_FONT_STYLE_NORMAL,
                            DWRITE_TEXT_ALIGNMENT_LEADING,
                            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        if (auto nav_layout = ctx.brushes->CreateTextLayout(
                                owner_->month_nav_title_text_,
                                nav_fmt,
                                220.0f,
                                kNavBarHeightDip,
                                true)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(20.0f, nav_top),
                                nav_layout.Get(),
                                body_primary);

                            if (can_step_up && body_secondary != nullptr) {
                                DWRITE_TEXT_METRICS tm{};
                                if (SUCCEEDED(nav_layout->GetMetrics(&tm))) {
                                    const float caret_x = 20.0f + tm.widthIncludingTrailingWhitespace + 6.0f;
                                    const float caret_y = nav_top + (kNavBarHeightDip - 16.0f) * 0.5f + 1.0f;
                                    ctx.brushes->DrawIconGlyph(
                                        ctx.dc,
                                        FluentIconGlyph::ChevronDown,
                                        RectF::FromXYWH(caret_x, caret_y, 14.0f, 16.0f),
                                        body_secondary,
                                        9.5f);
                                }
                            }
                        }
                    }
                }

                if (owner_->view_mode_ == CalendarViewMode::MonthDays) {
                    const RectF base_grid = GetGridClipRectLocal();
                    const RectF shifted_grid = base_grid.Offset(0.0f, body_y_shift);
                    const float weekday_top = kWeekdayTopDip + body_y_shift;

                    // 2B. Weekday Header Row (y = 132 .. 158 DIP, 7 columns)
                    if (!has_clip ||
                        (ctx.clip_rect_dip.bottom >= weekday_top - 2.0f &&
                         ctx.clip_rect_dip.top <= weekday_top + kWeekdayBarHeightDip + 2.0f)) {
                        static constexpr const wchar_t* kWeekdaysMonZh[7] = {L"一", L"二", L"三", L"四", L"五", L"六", L"日"};
                        static constexpr const wchar_t* kWeekdaysSunZh[7] = {L"日", L"一", L"二", L"三", L"四", L"五", L"六"};
                        static constexpr const wchar_t* kWeekdaysMonEn[7] = {L"Mo", L"Tu", L"We", L"Th", L"Fr", L"Sa", L"Su"};
                        static constexpr const wchar_t* kWeekdaysSunEn[7] = {L"Su", L"Mo", L"Tu", L"We", L"Th", L"Fr", L"Sa"};

                        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
                        const wchar_t* const* weekday_labels = owner_->monday_first_
                            ? (is_en ? kWeekdaysMonEn : kWeekdaysMonZh)
                            : (is_en ? kWeekdaysSunEn : kWeekdaysSunZh);

                        const float col_w = shifted_grid.Width() / 7.0f;

                        ID2D1SolidColorBrush* wd_weekday_br = make_brush(ThemeBrushRole::TextPrimary, body_alpha * 0.78f);
                        ID2D1SolidColorBrush* wd_weekend_br = make_brush(ThemeBrushRole::TextSecondary, body_alpha * 0.85f);
                        IDWriteTextFormat* wd_fmt = ctx.brushes->GetOrCreateTextFormat(
                            L"", 12.5f,
                            DWRITE_FONT_WEIGHT_MEDIUM,
                            DWRITE_FONT_STYLE_NORMAL,
                            DWRITE_TEXT_ALIGNMENT_CENTER,
                            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        for (int32_t col = 0; col < 7; ++col) {
                            const bool is_weekend = owner_->monday_first_
                                ? (col == 5 || col == 6)
                                : (col == 0 || col == 6);
                            ID2D1SolidColorBrush* wd_br = is_weekend ? wd_weekend_br : wd_weekday_br;
                            if (wd_br != nullptr) {
                                const float col_x = shifted_grid.left + static_cast<float>(col) * col_w;
                                if (auto wd_layout = ctx.brushes->GetOrCreateTextLayout(
                                        weekday_labels[col], wd_fmt, col_w, kWeekdayBarHeightDip, false)) {
                                    ctx.dc->DrawTextLayout(D2D1::Point2F(col_x, weekday_top), wd_layout.Get(), wd_br);
                                }
                            }
                        }
                    }

                    // 2C. Axis-Aligned Clipped Month Grid Viewport (y = 160 .. 426 DIP, x = 14 .. 346 DIP)
                    if (!has_clip || ctx.clip_rect_dip.Intersects(shifted_grid.Inflate(2.0f, 2.0f))) {
                        core::PushPixelSnappedClip(ctx.dc, shifted_grid, ctx.scale_factor);

                        PaintMonthGridLayer(
                            ctx, shifted_grid, owner_->cells_, 0.0f,
                            body_alpha, is_dark_theme, true);

                        ctx.dc->PopAxisAlignedClip(); // Grid viewport clip
                    }
                } else {
                    const RectF active_grid = GetActiveGridRectLocal().Offset(0.0f, body_y_shift);
                    if (!has_clip || ctx.clip_rect_dip.Intersects(active_grid.Inflate(2.0f, 2.0f))) {
                        core::PushPixelSnappedClip(ctx.dc, active_grid, ctx.scale_factor);

                        if (owner_->view_mode_ == CalendarViewMode::YearMonths) {
                            PaintYearMonthsGrid(ctx, active_grid, body_alpha, is_dark_theme);
                        } else {
                            PaintDecadeYearsGrid(ctx, active_grid, body_alpha, is_dark_theme);
                        }

                        ctx.dc->PopAxisAlignedClip();
                    }
                }

                ctx.dc->PopAxisAlignedClip(); // Body clip
            }
        }

        ctx.dc->PopAxisAlignedClip(); // Outer card clip
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr || owner_->collapse_progress_ > 0.35f) {
            return;
        }

        const bool over_nav = (owner_->view_mode_ != CalendarViewMode::DecadeYears) &&
                              GetNavTitleButtonRectLocal().Contains(event.local_pos_dip);
        if (over_nav != nav_title_hovered_) {
            nav_title_hovered_ = over_nav;
            InvalidateLocalRect(GetNavTitleButtonRectLocal().Inflate(2.0f, 2.0f));
        }

        if (pointer_down_ && owner_->view_mode_ == CalendarViewMode::MonthDays) {
            const float dy = event.local_pos_dip.y - drag_start_y_;
            if (!dragging_grid_ && std::abs(dy) >= 7.0f) {
                dragging_grid_ = true;
                pressed_cell_index_.reset();
                if (auto* host = GetHost()) {
                    host->GetAnimations().CancelByOwnerTag(kAnimTagMonthSlide, false);
                    host->GetAnimations().CancelByOwnerTag(kAnimTagDragSnap, false);
                }
                owner_->month_anim_active_ = false;
            }
            if (dragging_grid_) {
                const float max_drag = GetGridClipRectLocal().Height() * 0.92f;
                drag_offset_y_ = std::clamp(dy, -max_drag, max_drag);
                Invalidate();
                event.handled = true;
                return;
            }
        }

        const auto hit = HitTestCellIndex(event.local_pos_dip);
        if (hit != hovered_cell_index_) {
            const auto prev = hovered_cell_index_;
            hovered_cell_index_ = hit;
            InvalidateCellLocalRect(prev);
            InvalidateCellLocalRect(hit);
        }
    }

    void OnMouseLeave(MouseEvent& event) override {
        (void)event;
        if (!pointer_down_ &&
            (hovered_cell_index_.has_value() || pressed_cell_index_.has_value() || nav_title_hovered_)) {
            const auto prev_hovered = hovered_cell_index_;
            const auto prev_pressed = pressed_cell_index_;
            const bool prev_nav = nav_title_hovered_;
            hovered_cell_index_.reset();
            pressed_cell_index_.reset();
            nav_title_hovered_ = false;
            InvalidateCellLocalRect(prev_hovered);
            if (prev_pressed != prev_hovered) {
                InvalidateCellLocalRect(prev_pressed);
            }
            if (prev_nav) {
                InvalidateLocalRect(GetNavTitleButtonRectLocal().Inflate(2.0f, 2.0f));
            }
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        if (event.button == MouseButton::Left) {
            RequestFocus();
            if (owner_->collapse_progress_ > 0.35f) {
                return;
            }
            if (owner_->view_mode_ != CalendarViewMode::DecadeYears &&
                GetNavTitleButtonRectLocal().Contains(event.local_pos_dip)) {
                nav_title_pressed_ = true;
                CaptureMouse();
                InvalidateLocalRect(GetNavTitleButtonRectLocal().Inflate(2.0f, 2.0f));
                event.handled = true;
                return;
            }
            const RectF grid = GetActiveGridRectLocal();
            if (grid.Contains(event.local_pos_dip)) {
                pointer_down_ = true;
                dragging_grid_ = false;
                drag_start_y_ = event.local_pos_dip.y;
                pressed_cell_index_ = HitTestCellIndex(event.local_pos_dip);
                CaptureMouse();
                InvalidateCellLocalRect(pressed_cell_index_);
                event.handled = true;
            }
        }
    }

    void OnMouseUp(MouseEvent& event) override {
        if (event.button == MouseButton::Left && nav_title_pressed_) {
            nav_title_pressed_ = false;
            ReleaseMouseCapture();
            if (owner_ != nullptr && GetNavTitleButtonRectLocal().Contains(event.local_pos_dip)) {
                owner_->StepUpViewLevel();
            } else {
                InvalidateLocalRect(GetNavTitleButtonRectLocal().Inflate(2.0f, 2.0f));
            }
            event.handled = true;
            return;
        }
        if (event.button == MouseButton::Left && pointer_down_) {
            pointer_down_ = false;
            ReleaseMouseCapture();

            const bool was_dragging = dragging_grid_;
            const float final_drag = drag_offset_y_;
            const std::optional<size_t> pressed = pressed_cell_index_;
            dragging_grid_ = false;
            pressed_cell_index_.reset();

            if (was_dragging) {
                if (std::abs(final_drag) >= 42.0f) {
                    const int32_t delta = (final_drag < 0.0f) ? +1 : -1;
                    drag_offset_y_ = 0.0f;
                    owner_->StepBrowsedMonth(delta, true, final_drag);
                } else {
                    SnapDragBackToZero();
                }
            } else if (pressed.has_value()) {
                const auto released = HitTestCellIndex(event.local_pos_dip);
                if (released.has_value() && *released == *pressed) {
                    owner_->SelectCellAtIndex(*pressed);
                } else {
                    InvalidateCellLocalRect(pressed);
                }
            } else {
                Invalidate();
            }
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        pointer_down_ = false;
        nav_title_pressed_ = false;
        if (dragging_grid_) {
            dragging_grid_ = false;
            SnapDragBackToZero();
        }
        pressed_cell_index_.reset();
        Invalidate();
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ == nullptr || owner_->is_collapsed_ || std::abs(event.wheel_delta) <= 0.005f) {
            return;
        }

        const uint64_t now_ms = ::GetTickCount64();
        if (now_ms - last_wheel_tick_ms_ > 320) {
            wheel_accum_ = 0.0f;
        }
        last_wheel_tick_ms_ = now_ms;

        wheel_accum_ += event.wheel_delta;
        constexpr float kThreshold = 0.85f;
        if (std::abs(wheel_accum_) >= kThreshold) {
            const int32_t dir = (wheel_accum_ > 0.0f) ? -1 : +1;
            wheel_accum_ = 0.0f;
            // Smooth rate-limit for high-frequency touchpad momentum bursts while keeping discrete notches instant
            if (now_ms - last_month_step_tick_ms_ >= 85 || std::abs(event.wheel_delta) >= 0.95f) {
                last_month_step_tick_ms_ = now_ms;
                owner_->StepBrowsedView(dir, true);
            }
        }
        event.handled = true;
    }

    void OnKeyDown(KeyEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        switch (event.virtual_key) {
            case VK_ESCAPE:
                owner_->HideFlyout(true);
                event.handled = true;
                break;
            case VK_LEFT:
                if (!owner_->is_collapsed_) {
                    owner_->MoveSelectionByDays(-1);
                    event.handled = true;
                }
                break;
            case VK_RIGHT:
                if (!owner_->is_collapsed_) {
                    owner_->MoveSelectionByDays(+1);
                    event.handled = true;
                }
                break;
            case VK_UP:
                if (!owner_->is_collapsed_) {
                    owner_->MoveSelectionByDays(-7);
                    event.handled = true;
                }
                break;
            case VK_DOWN:
                if (!owner_->is_collapsed_) {
                    owner_->MoveSelectionByDays(+7);
                    event.handled = true;
                }
                break;
            case VK_PRIOR:
                if (!owner_->is_collapsed_) {
                    owner_->StepBrowsedView(-1, true);
                    event.handled = true;
                }
                break;
            case VK_NEXT:
                if (!owner_->is_collapsed_) {
                    owner_->StepBrowsedView(+1, true);
                    event.handled = true;
                }
                break;
            case VK_HOME:
                owner_->JumpToToday(true);
                event.handled = true;
                break;
            case VK_BACK:
                if (!owner_->is_collapsed_ && owner_->view_mode_ != CalendarViewMode::DecadeYears) {
                    owner_->StepUpViewLevel();
                    event.handled = true;
                }
                break;
            default:
                break;
        }
    }

private:
    void SnapDragBackToZero() {
        drag_offset_y_ = 0.0f;
        Invalidate();
    }

    void PaintTopHeaderBanner(
        const PaintContext& ctx,
        const RectF& local,
        float op,
        float body_alpha,
        bool is_dark_theme) const {
        if (owner_ == nullptr) {
            return;
        }

        // Subtle elevated header tint strip
        if (body_alpha > 0.02f) {
            ColorRgba hdr_tint = is_dark_theme
                ? ColorRgba{1.0f, 1.0f, 1.0f, 0.028f * body_alpha * op}
                : ColorRgba{0.0f, 0.0f, 0.0f, 0.018f * body_alpha * op};
            if (auto* hdr_br = ctx.brushes->GetOrCreateSolidBrush(hdr_tint)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(local.left, local.top, local.right, kHeaderHeightDip),
                    hdr_br);
            }
        }

        ColorRgba col_primary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        col_primary.a *= op;
        ColorRgba col_secondary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
        col_secondary.a *= op;
        ColorRgba col_accent = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
        col_accent.a *= op;

        ID2D1SolidColorBrush* hdr_text_primary = ctx.brushes->GetOrCreateSolidBrush(col_primary);
        ID2D1SolidColorBrush* hdr_text_secondary = ctx.brushes->GetOrCreateSolidBrush(col_secondary);
        ID2D1SolidColorBrush* hdr_accent = ctx.brushes->GetOrCreateSolidBrush(col_accent);

        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();

        // Circular "今" button (x = 310..338, y = 18..46, 28x28, radius 14.0)
        if (owner_->today_jump_btn_ && owner_->today_jump_btn_->IsVisible() &&
            (!has_clip || ctx.clip_rect_dip.Intersects(RectF{308.0f, 16.0f, 340.0f, 48.0f}))) {
            const D2D1_ROUNDED_RECT today_circle_rr = D2D1::RoundedRect(
                D2D1::RectF(310.0f, 18.0f, 338.0f, 46.0f),
                14.0f,
                14.0f);
            ColorRgba chip_fill = col_accent;
            chip_fill.a = 0.15f * op;
            if (auto* chip_fill_br = ctx.brushes->GetOrCreateSolidBrush(chip_fill)) {
                ctx.dc->FillRoundedRectangle(today_circle_rr, chip_fill_br);
            }
            ColorRgba chip_border = col_accent;
            chip_border.a = 0.45f * op;
            if (auto* chip_border_br = ctx.brushes->GetOrCreateSolidBrush(chip_border)) {
                ctx.dc->DrawRoundedRectangle(today_circle_rr, chip_border_br, 1.0f);
            }
            if (hdr_accent != nullptr) {
                if (I18n::IsEnglish()) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::Calendar,
                        RectF::FromXYWH(310.0f, 18.0f, 28.0f, 28.0f),
                        hdr_accent,
                        14.0f);
                } else {
                    IDWriteTextFormat* today_fmt = ctx.brushes->GetOrCreateTextFormat(
                        L"",
                        13.0f,
                        DWRITE_FONT_WEIGHT_SEMI_BOLD,
                        DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_TEXT_ALIGNMENT_CENTER,
                        DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (auto today_layout = ctx.brushes->CreateTextLayout(
                            L"今", today_fmt, 28.0f, 28.0f, false)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(310.0f, 18.0f), today_layout.Get(), hdr_accent);
                    }
                }
            }
        }

        // Line 1: Unified HH:mm:ss Hero Clock (y = 14 .. 50 DIP, x = 20 DIP)
        if (hdr_text_primary != nullptr &&
            (!has_clip || ctx.clip_rect_dip.Intersects(RectF{18.0f, 12.0f, 302.0f, 52.0f}))) {
            const std::wstring hms_str = std::format(
                L"{:02d}:{:02d}:{:02d}",
                owner_->current_local_time_.wHour,
                owner_->current_local_time_.wMinute,
                owner_->current_local_time_.wSecond);

            IDWriteTextFormat* clock_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"Segoe UI Variable Display",
                28.0f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto clock_layout = ctx.brushes->CreateTextLayout(hms_str, clock_fmt, 280.0f, 36.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(20.0f, 14.0f), clock_layout.Get(), hdr_text_primary);
            }
        }

        // Line 2: Single-Line Date + Lunar Subtitle (y = 56 .. 78 DIP, x = 20 .. 340 DIP)
        const float hdr_text_w = 320.0f;
        if (hdr_text_secondary != nullptr && !owner_->header_secondary_text_.empty() &&
            (!has_clip || ctx.clip_rect_dip.Intersects(RectF{18.0f, 54.0f, 342.0f, 80.0f}))) {
            IDWriteTextFormat* sub_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"",
                13.5f,
                DWRITE_FONT_WEIGHT_MEDIUM,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            if (auto l2 = ctx.brushes->CreateTextLayout(
                    owner_->header_secondary_text_, sub_fmt, hdr_text_w, 22.0f, true)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(20.0f, 56.0f), l2.Get(), hdr_text_secondary);

                if (!owner_->header_badge_text_.empty() && hdr_accent != nullptr) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(l2->GetMetrics(&tm))) {
                        const float badge_x = 20.0f + tm.widthIncludingTrailingWhitespace;
                        const float avail_w = 340.0f - badge_x;
                        if (avail_w > 18.0f) {
                            const std::wstring fest_suffix = L" · " + owner_->header_badge_text_;
                            if (auto bl = ctx.brushes->CreateTextLayout(
                                    fest_suffix, sub_fmt, avail_w, 22.0f, true)) {
                                ctx.dc->DrawTextLayout(D2D1::Point2F(badge_x, 56.0f), bl.Get(), hdr_accent);
                            }
                        }
                    }
                }
            }
        }
    }

    void PaintMonthGridLayer(
        const PaintContext& ctx,
        const RectF& grid_rc,
        const MonthGridArray& grid_cells,
        float y_shift_dip,
        float layer_alpha,
        bool is_dark_theme,
        bool allow_hover_highlight) const {
        if (layer_alpha <= 0.01f) {
            return;
        }

        const float base_op = ctx.accumulated_opacity * layer_alpha;
        const ColorRgba col_text_primary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const ColorRgba col_text_secondary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
        const ColorRgba col_accent = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        const ColorRgba col_accent_text = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
        const ColorRgba col_accent_text_fill = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentTextFill);
        const ColorRgba col_hover = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.08f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.05f};
        const ColorRgba col_pressed = is_dark_theme
            ? ColorRgba{1.0f, 1.0f, 1.0f, 0.04f}
            : ColorRgba{0.0f, 0.0f, 0.0f, 0.08f};

        IDWriteTextFormat* day_fmt_norm = ctx.brushes->GetOrCreateTextFormat(
            L"", 14.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteTextFormat* day_fmt_semi = ctx.brushes->GetOrCreateTextFormat(
            L"", 14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteTextFormat* sub_fmt_norm = ctx.brushes->GetOrCreateTextFormat(
            L"", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteTextFormat* sub_fmt_accent = ctx.brushes->GetOrCreateTextFormat(
            L"", 10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        for (size_t idx = 0; idx < 42; ++idx) {
            const CalendarCellData& cell = grid_cells[idx];
            const RectF cell_rc = GetCellBoundsInGrid(grid_rc, idx, y_shift_dip);
            const RectF pill_rc = GetCellPillRectInGrid(grid_rc, idx, y_shift_dip);
            if (cell_rc.bottom < grid_rc.top - 2.0f || cell_rc.top > grid_rc.bottom + 2.0f) {
                continue;
            }
            if (has_clip && !ctx.clip_rect_dip.Intersects(cell_rc.Inflate(2.0f, 2.0f))) {
                continue;
            }

            const float pill_r = kCellPillCornerRadiusDip;
            const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                pill_r,
                pill_r);

            const bool is_hovered = allow_hover_highlight &&
                hovered_cell_index_.has_value() && *hovered_cell_index_ == idx;
            const bool is_pressed = allow_hover_highlight &&
                pressed_cell_index_.has_value() && *pressed_cell_index_ == idx;

            if (cell.is_today) {
                ColorRgba fill = col_accent;
                if (is_pressed) {
                    fill = LerpColor(fill, ColorRgba{0.0f, 0.0f, 0.0f, 1.0f}, 0.12f);
                } else if (is_hovered) {
                    fill = LerpColor(fill, ColorRgba{1.0f, 1.0f, 1.0f, 1.0f}, 0.10f);
                }
                fill.a *= base_op;
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                    ctx.dc->FillRoundedRectangle(pill_rr, br);
                }
            } else {
                if (cell.is_selected) {
                    ColorRgba sel_fill = is_dark_theme
                        ? ColorRgba{1.0f, 1.0f, 1.0f, 0.06f * base_op}
                        : ColorRgba{0.0f, 0.0f, 0.0f, 0.04f * base_op};
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(sel_fill)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
                if (is_pressed) {
                    ColorRgba pr = col_pressed;
                    pr.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(pr)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                } else if (is_hovered) {
                    ColorRgba hv = col_hover;
                    hv.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hv)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }

                if (cell.is_selected) {
                    ColorRgba ring_col = col_accent;
                    ring_col.a *= base_op;
                    if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ring_col)) {
                        ctx.dc->DrawRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(
                                    pill_rc.left + 0.75f,
                                    pill_rc.top + 0.75f,
                                    pill_rc.right - 0.75f,
                                    pill_rc.bottom - 0.75f),
                                pill_r - 0.5f,
                                pill_r - 0.5f),
                            ring_br,
                            1.5f);
                    }
                }
            }

            const float month_fade = cell.is_current_month ? 1.0f : 0.36f;

            // Solar day number (1..31): 14.5f DIP, SemiBold for today/selected (Medium for normal days);
            // vertically centered inside pill when sub_label_text is empty (Western en-US mode).
            ColorRgba day_col = cell.is_today
                ? col_accent_text.WithAlpha(base_op)
                : col_text_primary.WithAlpha(col_text_primary.a * base_op * month_fade);
            if (auto* day_br = ctx.brushes->GetOrCreateSolidBrush(day_col)) {
                const bool has_sub = !cell.sub_label_text.empty();
                const float day_y = has_sub ? (cell_rc.top + 3.0f) : pill_rc.top;
                const float day_h = has_sub ? 19.0f : pill_rc.Height();
                if (auto day_layout = ctx.brushes->GetOrCreateTextLayout(
                        cell.day_number_text,
                        (cell.is_today || cell.is_selected) ? day_fmt_semi : day_fmt_norm,
                        cell_rc.Width(),
                        day_h,
                        false)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(cell_rc.left, day_y),
                        day_layout.Get(),
                        day_br);
                }
            }

            // Lunar subtitle / solar term / festival below: 10.5f DIP, y = cell.top + 21.0f .. cell.bottom - 3.0f
            if (!cell.sub_label_text.empty()) {
                ColorRgba sub_col = col_text_secondary;
                if (cell.is_today) {
                    sub_col = col_accent_text.WithAlpha(0.92f * base_op);
                } else {
                    if (cell.highlight_sub_label) {
                        sub_col = col_accent_text_fill;
                    }
                    sub_col.a *= (base_op * month_fade);
                }

                if (auto* sub_br = ctx.brushes->GetOrCreateSolidBrush(sub_col)) {
                    const float sub_h = (std::max)(14.0f, (cell_rc.bottom - 3.0f) - (cell_rc.top + 21.0f));
                    if (auto sub_layout = ctx.brushes->GetOrCreateTextLayout(
                            cell.sub_label_text,
                            (cell.highlight_sub_label || cell.is_today) ? sub_fmt_accent : sub_fmt_norm,
                            cell_rc.Width(),
                            sub_h,
                            false)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(cell_rc.left, cell_rc.top + 21.0f),
                            sub_layout.Get(),
                            sub_br);
                    }
                }
            }
        }
    }

    void PaintYearMonthsGrid(
        const PaintContext& ctx,
        const RectF& grid_rc,
        float layer_alpha,
        bool is_dark_theme) const {
        if (layer_alpha <= 0.01f || owner_ == nullptr) {
            return;
        }
        const float base_op = ctx.accumulated_opacity * layer_alpha;
        const ColorRgba col_text_primary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const ColorRgba col_accent = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        const ColorRgba col_accent_pill = is_dark_theme
            ? ctx.brushes->GetBrushColor(ThemeBrushRole::AccentDark)
            : col_accent;
        const ColorRgba col_hover = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
        const ColorRgba col_pressed = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);

        IDWriteTextFormat* fmt_norm = ctx.brushes->GetOrCreateTextFormat(
            L"", 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteTextFormat* fmt_bold = ctx.brushes->GetOrCreateTextFormat(
            L"", 14.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const bool is_en = (I18n::GetLanguage() == Language::EnUS);
        const float col_w = grid_rc.Width() / 4.0f;
        const float row_h = grid_rc.Height() / 3.0f;

        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        for (size_t idx = 0; idx < 12; ++idx) {
            const int32_t m = static_cast<int32_t>(idx) + 1;
            const size_t col = idx % 4;
            const size_t row = idx / 4;
            const float cx = grid_rc.left + (static_cast<float>(col) + 0.5f) * col_w;
            const float cy = grid_rc.top + (static_cast<float>(row) + 0.5f) * row_h;
            const float pill_w = (std::min)(72.0f, col_w - 8.0f);
            const float pill_h = (std::min)(54.0f, row_h - 10.0f);
            const RectF pill_rc = RectF::FromXYWH(cx - pill_w * 0.5f, cy - pill_h * 0.5f, pill_w, pill_h);
            if (has_clip && !ctx.clip_rect_dip.Intersects(pill_rc.Inflate(2.0f, 2.0f))) {
                continue;
            }
            const float pill_r = 10.0f;
            const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                pill_r, pill_r);

            const bool is_current_month = (owner_->browsed_year_ == owner_->today_year_ && m == owner_->today_month_);
            const bool is_browsed_month = (m == owner_->browsed_month_);
            const bool is_hovered = hovered_cell_index_.has_value() && *hovered_cell_index_ == idx;
            const bool is_pressed = pressed_cell_index_.has_value() && *pressed_cell_index_ == idx;

            if (is_current_month) {
                ColorRgba fill = col_accent_pill;
                fill.a *= base_op;
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                    ctx.dc->FillRoundedRectangle(pill_rr, br);
                }
                if (is_hovered) {
                    ColorRgba hi{1.0f, 1.0f, 1.0f, 0.12f * base_op};
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hi)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
            } else {
                if (is_browsed_month) {
                    ColorRgba sel_fill = col_accent;
                    sel_fill.a *= (0.12f * base_op);
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(sel_fill)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
                if (is_pressed) {
                    ColorRgba pr = col_pressed;
                    pr.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(pr)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                } else if (is_hovered) {
                    ColorRgba hv = col_hover;
                    hv.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hv)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
                if (is_browsed_month) {
                    ColorRgba ring_col = col_accent;
                    ring_col.a *= base_op;
                    if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ring_col)) {
                        ctx.dc->DrawRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(pill_rc.left + 0.75f, pill_rc.top + 0.75f, pill_rc.right - 0.75f, pill_rc.bottom - 0.75f),
                                pill_r - 0.75f, pill_r - 0.75f),
                            ring_br, 1.5f);
                    }
                }
            }

            const std::wstring label = is_en ? GetEnglishMonthShort(m) : std::format(L"{}月", m);
            ColorRgba fg = is_current_month
                ? ColorRgba{1.0f, 1.0f, 1.0f, base_op}
                : col_text_primary.WithAlpha(col_text_primary.a * base_op);
            if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg)) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        label, is_current_month ? fmt_bold : fmt_norm, pill_rc.Width(), pill_rc.Height(), false)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(pill_rc.left, pill_rc.top), layout.Get(), fg_br);
                }
            }
        }
    }

    void PaintDecadeYearsGrid(
        const PaintContext& ctx,
        const RectF& grid_rc,
        float layer_alpha,
        bool is_dark_theme) const {
        if (layer_alpha <= 0.01f || owner_ == nullptr) {
            return;
        }
        const float base_op = ctx.accumulated_opacity * layer_alpha;
        const ColorRgba col_text_primary = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const ColorRgba col_accent = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        const ColorRgba col_accent_pill = is_dark_theme
            ? ctx.brushes->GetBrushColor(ThemeBrushRole::AccentDark)
            : col_accent;
        const ColorRgba col_hover = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
        const ColorRgba col_pressed = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);

        IDWriteTextFormat* fmt_norm = ctx.brushes->GetOrCreateTextFormat(
            L"", 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteTextFormat* fmt_bold = ctx.brushes->GetOrCreateTextFormat(
            L"", 13.5f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const int32_t decade_start = (owner_->browsed_year_ / 10) * 10;
        const float col_w = grid_rc.Width() / 4.0f;
        const float row_h = grid_rc.Height() / 4.0f;

        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        for (size_t idx = 0; idx < 16; ++idx) {
            const int32_t y_val = decade_start - 1 + static_cast<int32_t>(idx);
            const bool in_decade = (y_val >= decade_start && y_val <= decade_start + 9);
            const bool in_valid_range = (y_val >= 1901 && y_val <= 2099);

            const size_t col = idx % 4;
            const size_t row = idx / 4;
            const float cx = grid_rc.left + (static_cast<float>(col) + 0.5f) * col_w;
            const float cy = grid_rc.top + (static_cast<float>(row) + 0.5f) * row_h;
            const float pill_w = (std::min)(72.0f, col_w - 8.0f);
            const float pill_h = (std::min)(46.0f, row_h - 8.0f);
            const RectF pill_rc = RectF::FromXYWH(cx - pill_w * 0.5f, cy - pill_h * 0.5f, pill_w, pill_h);
            if (has_clip && !ctx.clip_rect_dip.Intersects(pill_rc.Inflate(2.0f, 2.0f))) {
                continue;
            }
            const float pill_r = 10.0f;
            const D2D1_ROUNDED_RECT pill_rr = D2D1::RoundedRect(
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                pill_r, pill_r);

            const bool is_current_year = (y_val == owner_->today_year_);
            const bool is_browsed_year = (y_val == owner_->browsed_year_);
            const bool is_hovered = in_valid_range && hovered_cell_index_.has_value() && *hovered_cell_index_ == idx;
            const bool is_pressed = in_valid_range && pressed_cell_index_.has_value() && *pressed_cell_index_ == idx;

            if (is_current_year) {
                ColorRgba fill = col_accent_pill;
                fill.a *= base_op;
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(fill)) {
                    ctx.dc->FillRoundedRectangle(pill_rr, br);
                }
                if (is_hovered) {
                    ColorRgba hi{1.0f, 1.0f, 1.0f, 0.12f * base_op};
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hi)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
            } else {
                if (is_browsed_year) {
                    ColorRgba sel_fill = col_accent;
                    sel_fill.a *= (0.12f * base_op);
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(sel_fill)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
                if (is_pressed) {
                    ColorRgba pr = col_pressed;
                    pr.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(pr)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                } else if (is_hovered) {
                    ColorRgba hv = col_hover;
                    hv.a *= base_op;
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(hv)) {
                        ctx.dc->FillRoundedRectangle(pill_rr, br);
                    }
                }
                if (is_browsed_year) {
                    ColorRgba ring_col = col_accent;
                    ring_col.a *= base_op;
                    if (auto* ring_br = ctx.brushes->GetOrCreateSolidBrush(ring_col)) {
                        ctx.dc->DrawRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(pill_rc.left + 0.75f, pill_rc.top + 0.75f, pill_rc.right - 0.75f, pill_rc.bottom - 0.75f),
                                pill_r - 0.75f, pill_r - 0.75f),
                            ring_br, 1.5f);
                    }
                }
            }

            const float fade = !in_valid_range ? 0.22f : (in_decade ? 1.0f : 0.42f);
            const std::wstring label = std::format(L"{}", y_val);
            ColorRgba fg = is_current_year
                ? ColorRgba{1.0f, 1.0f, 1.0f, base_op}
                : col_text_primary.WithAlpha(col_text_primary.a * base_op * fade);
            if (auto* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg)) {
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        label, is_current_year ? fmt_bold : fmt_norm, pill_rc.Width(), pill_rc.Height(), false)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(pill_rc.left, pill_rc.top), layout.Get(), fg_br);
                }
            }
        }
    }

    CalendarFlyoutWindow* owner_ = nullptr;
    std::optional<size_t> hovered_cell_index_;
    std::optional<size_t> pressed_cell_index_;
    bool nav_title_hovered_ = false;
    bool nav_title_pressed_ = false;
    bool pointer_down_ = false;
    bool dragging_grid_ = false;
    float drag_start_y_ = 0.0f;
    float drag_offset_y_ = 0.0f;
    float wheel_accum_ = 0.0f;
    uint64_t last_wheel_tick_ms_ = 0;
    uint64_t last_month_step_tick_ms_ = 0;
};

// ============================================================================
// CalendarFlyoutWindow Implementation
// ============================================================================

CalendarFlyoutWindow::CalendarFlyoutWindow() = default;

CalendarFlyoutWindow::~CalendarFlyoutWindow() noexcept {
    Shutdown();
}

bool CalendarFlyoutWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;

    if (ctx_.configCenter != nullptr) {
        const AppConfig app_cfg = ctx_.configCenter->GetConfig();
        monday_first_ = (app_cfg.flyouts.calendar_first_day_of_week != "sunday");
    }
    return true;
}

bool CalendarFlyoutWindow::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kCalendarWindowClassName;
        params.window_name = L"LiteShell Calendar Flyout";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
        params.bounds = RectI::FromXYWH(
            0,
            0,
            DipToPhysical(kFlyoutWidthDip, kDefaultSystemDpi),
            DipToPhysical(kExpandedHeightDip, kDefaultSystemDpi));

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        surface_.SetDirtyRectEnabled(true);
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                GetDpi())) {
            Destroy();
            return false;
        }

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);

        widget_host_.SetInvalidateCallback([this](const RectF&) {
            ArmVSyncTimerIfNeeded();
            if (IsValid() && (is_flyout_visible_ || is_closing_anim_)) {
                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            }
        });

        BuildWidgetTree();
        RefreshThemeAndMaterial();

        SyncClockAndCheckMidnightRollover();
        JumpToToday(false);
    }

    return true;
}

void CalendarFlyoutWindow::Shutdown() noexcept {
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
    }
    StopOutsideWatchTimer();
    DisarmClockTimer();
    DisarmVSyncTimer();
    is_flyout_visible_ = false;
    is_closing_anim_ = false;
    observed_foreground_hwnd_ = nullptr;
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    today_jump_btn_.reset();
    collapse_btn_.reset();
    prev_month_btn_.reset();
    next_month_btn_.reset();
    surface_.Shutdown();
    Destroy();
}

void CalendarFlyoutWindow::BuildWidgetTree() {
    root_widget_ = std::make_shared<CalendarGridWidget>(this);

    today_jump_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    today_jump_btn_->SetContentLayout(ButtonContentLayout::TextOnly);
    today_jump_btn_->SetTextFormatRole(TextFormatRole::Caption);
    today_jump_btn_->SetCornerRadius(14.0f);
    today_jump_btn_->SetTooltipText(TrZhEnC(L"回到今天", L"Jump to today"));
    today_jump_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (is_collapsed_) {
            SetCollapsed(false, false);
        }
        JumpToToday(false);
    });

    collapse_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Standard);
    collapse_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    collapse_btn_->SetIconGlyph(FluentIconGlyph::ChevronDown, 11.0f);
    collapse_btn_->SetCornerRadius(6.0f);
    collapse_btn_->SetTooltipText(TrZhEnC(L"折叠日历", L"Collapse calendar"));
    collapse_btn_->SetVisible(false);
    collapse_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        ToggleCollapsed(false);
    });

    prev_month_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    prev_month_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    prev_month_btn_->SetIconGlyph(FluentIconGlyph::ChevronUp, 12.0f);
    prev_month_btn_->SetCornerRadius(6.0f);
    prev_month_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        StepBrowsedView(-1, false);
    });

    next_month_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    next_month_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    next_month_btn_->SetIconGlyph(FluentIconGlyph::ChevronDown, 12.0f);
    next_month_btn_->SetCornerRadius(6.0f);
    next_month_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        StepBrowsedView(+1, false);
    });

    root_widget_->AddChild(today_jump_btn_);
    root_widget_->AddChild(prev_month_btn_);
    root_widget_->AddChild(next_month_btn_);

    widget_host_.SetRootWidget(root_widget_);
    widget_host_.UpdateLayout(surface_.GetSizeDip());
}

void CalendarFlyoutWindow::ShowFlyout(HMONITOR target_monitor, bool from_keyboard) {
    (void)from_keyboard;
    if (!EnsureWindowAndSurface()) {
        return;
    }

    if (target_monitor == nullptr) {
        POINT pt{};
        ::GetCursorPos(&pt);
        target_monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    active_monitor_ = target_monitor;

    widget_host_.GetAnimations().CancelAll(false);
    is_closing_anim_ = false;
    month_anim_active_ = false;
    month_anim_progress_ = 1.0f;

    // On short logical-height displays (e.g. 1080p@200% = 540 DIP), auto-collapse
    // the calendar on open so the docked Notification Center stays reachable, matching
    // native Win11 behavior. Automatically restore expanded state on taller displays.
    {
        RectI mon_rect{};
        RectI work_rect{};
        int32_t expanded_taskbar_top = 0;
        uint32_t check_dpi = GetDpi();
        ResolveMonitorGeometry(active_monitor_, mon_rect, work_rect, expanded_taskbar_top, check_dpi);
        const float check_scale = static_cast<float>(check_dpi) / 96.0f;
        const int32_t margin_px = DipToPhysical(kScreenEdgeMarginDip, check_dpi);
        const int32_t exp_h_px = DipToPhysical(kExpandedHeightDip, check_dpi);
        const int32_t exp_top_px = (expanded_taskbar_top - margin_px) - exp_h_px;
        // Reserve 10 DIP gap to Notification Center + 12 DIP top screen margin
        const float avail_above_expanded_dip =
            static_cast<float>(exp_top_px - mon_rect.top) / (check_scale > 0.0f ? check_scale : 1.0f) - 22.0f;
        constexpr float kMinExpandedCompanionSpaceDip = 60.0f;

        bool collapsed_changed = false;
        if (!is_collapsed_ && avail_above_expanded_dip < kMinExpandedCompanionSpaceDip) {
            is_collapsed_ = true;
            auto_collapsed_for_height_ = true;
            collapsed_changed = true;
        } else if (is_collapsed_ && auto_collapsed_for_height_ &&
                   avail_above_expanded_dip >= kMinExpandedCompanionSpaceDip) {
            is_collapsed_ = false;
            auto_collapsed_for_height_ = false;
            collapsed_changed = true;
        }

        if (collapsed_changed) {
            UpdateNavigationButtonsState();
            if (collapse_btn_) {
                collapse_btn_->SetIconGlyph(
                    is_collapsed_ ? FluentIconGlyph::ChevronUp : FluentIconGlyph::ChevronDown,
                    11.0f);
                collapse_btn_->SetTooltipText(
                    is_collapsed_
                        ? TrZhEnC(L"展开日历", L"Expand calendar")
                        : TrZhEnC(L"折叠日历", L"Collapse calendar"));
            }
        }
    }

    collapse_progress_ = is_collapsed_ ? 1.0f : 0.0f;

    if (root_widget_) {
        root_widget_->ResetInteractionState();
        root_widget_->SetOpacity(1.0f);
    }
    SyncClockAndCheckMidnightRollover();
    JumpToToday(false);

    uint32_t target_dpi = GetDpi();
    const RectI bounds_px = ComputeFlyoutBoundsForHeightDip(
        active_monitor_, GetTargetFlyoutHeightDip(), target_dpi);
    target_bounds_px_ = bounds_px;

    is_opening_ = true;
    last_open_tick_ms_ = ::GetTickCount64();
    last_deactivate_tick_ms_ = 0;

    {
        struct ScopedRepositionGuard {
            bool& flag;
            explicit ScopedRepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedRepositionGuard() noexcept { flag = false; }
        } reposition_guard(is_repositioning_);

        SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        if (GetWindowBounds() != bounds_px) {
            SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        }
    }
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    if (surface_.GetSizePx() != bounds_px.Size() || surface_.GetDpi() != target_dpi) {
        surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
    }
    widget_host_.UpdateLayout(surface_.GetSizeDip());

    RefreshThemeAndMaterial();
    surface_.Invalidate();
    widget_host_.RenderToSurface();

    const HWND cur_fg = ::GetForegroundWindow();
    observed_foreground_hwnd_ = (cur_fg != GetHwnd()) ? cur_fg : nullptr;

    is_flyout_visible_ = true;
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->SetTransientNavigationWindow(GetHwnd());
    }
    is_opening_ = false;
    StartOutsideWatchTimer();
    if (root_widget_) {
        root_widget_->RequestFocus();
    }

    ArmSecondAlignedClockTimer();

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true, active_monitor_);
    }
    if (bounds_changed_cb_) {
        bounds_changed_cb_(target_bounds_px_, active_monitor_, target_dpi);
    }
}

void CalendarFlyoutWindow::HideFlyout(bool notify_bus) {
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
    }
    observed_foreground_hwnd_ = nullptr;
    StopOutsideWatchTimer();
    DisarmClockTimer();
    DisarmVSyncTimer();

    if (!is_flyout_visible_ && !is_closing_anim_) {
        return;
    }

    is_flyout_visible_ = false;
    is_closing_anim_ = false;
    is_opening_ = false;

    widget_host_.GetAnimations().CancelAll(false);
    month_anim_active_ = false;
    month_anim_progress_ = 1.0f;

    if (root_widget_) {
        root_widget_->SetOpacity(1.0f);
    }
    if (IsValid()) {
        Hide();
    }
    surface_.SuspendSurfaceResources();
    if (ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }

    if (notify_bus && visibility_changed_cb_) {
        visibility_changed_cb_(false, active_monitor_);
    }
}

void CalendarFlyoutWindow::StartOutsideWatchTimer() noexcept {
    if (!IsValid() || !is_flyout_visible_) {
        return;
    }
    outside_watch_mouse_was_down_ = IsAnyMouseButtonDown();
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, kOutsideWatchIntervalMs, nullptr);
    outside_watch_timer_active_ = true;
}

void CalendarFlyoutWindow::StopOutsideWatchTimer() noexcept {
    if (outside_watch_timer_active_ && IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
    }
    outside_watch_timer_active_ = false;
    outside_watch_mouse_was_down_ = false;
}

void CalendarFlyoutWindow::ToggleFlyout(
    HMONITOR target_monitor,
    const RECT& anchor_btn_rect,
    bool from_keyboard) {
    if (!::IsRectEmpty(&anchor_btn_rect)) {
        last_anchor_button_rect_ = anchor_btn_rect;
    }
    if (target_monitor == nullptr) {
        POINT pt{};
        ::GetCursorPos(&pt);
        target_monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    if (is_flyout_visible_) {
        HideFlyout(true);
        last_deactivate_tick_ms_ = 0;
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (!from_keyboard && last_deactivate_tick_ms_ != 0 &&
        now_ms >= last_deactivate_tick_ms_ &&
        (now_ms - last_deactivate_tick_ms_) < kDeactivateToggleDebounceMs &&
        (last_deactivate_monitor_ == nullptr || last_deactivate_monitor_ == target_monitor)) {
        const POINT deact_pt{last_deactivate_cursor_pt_.x, last_deactivate_cursor_pt_.y};
        const bool deactivated_on_button =
            (!::IsRectEmpty(&last_anchor_button_rect_) &&
             ::PtInRect(&last_anchor_button_rect_, deact_pt) != FALSE) ||
            IsCursorOnTaskbarWindow(deact_pt);
        last_deactivate_tick_ms_ = 0;
        if (deactivated_on_button) {
            return;
        }
    }

    last_deactivate_tick_ms_ = 0;
    ShowFlyout(target_monitor, from_keyboard);
}

void CalendarFlyoutWindow::SetCollapsed(bool collapsed, bool animate) {
    (void)animate;
    if (is_collapsed_ == collapsed &&
        std::abs(collapse_progress_ - (collapsed ? 1.0f : 0.0f)) < 0.005f) {
        return;
    }

    is_collapsed_ = collapsed;
    auto_collapsed_for_height_ = false;
    const float target_progress = collapsed ? 1.0f : 0.0f;
    UpdateNavigationButtonsState();

    if (collapse_btn_) {
        collapse_btn_->SetIconGlyph(
            collapsed ? FluentIconGlyph::ChevronUp : FluentIconGlyph::ChevronDown,
            11.0f);
        collapse_btn_->SetTooltipText(
            collapsed
                ? TrZhEnC(L"展开日历", L"Expand calendar")
                : TrZhEnC(L"折叠日历", L"Collapse calendar"));
    }

    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagCollapse, false);
    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagOpenClose, false);
    if (root_widget_) {
        root_widget_->SetOpacity(1.0f);
        root_widget_->ResetInteractionState();
    }

    ApplyCollapseFrameGeometry(target_progress);
}

void CalendarFlyoutWindow::ToggleCollapsed(bool animate) {
    SetCollapsed(!is_collapsed_, animate);
}

void CalendarFlyoutWindow::SetViewMode(CalendarViewMode mode) {
    if (view_mode_ == mode) {
        return;
    }
    view_mode_ = mode;
    month_anim_active_ = false;
    month_anim_progress_ = 1.0f;
    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagMonthSlide, false);
    if (root_widget_) {
        root_widget_->ResetInteractionState();
    }
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::StepUpViewLevel() {
    if (view_mode_ == CalendarViewMode::MonthDays) {
        SetViewMode(CalendarViewMode::YearMonths);
    } else if (view_mode_ == CalendarViewMode::YearMonths) {
        SetViewMode(CalendarViewMode::DecadeYears);
    }
}

void CalendarFlyoutWindow::StepBrowsedView(int32_t dir, bool animate) {
    if (dir == 0) {
        return;
    }
    if (view_mode_ == CalendarViewMode::MonthDays) {
        StepBrowsedMonth(dir, animate);
        return;
    }
    const int32_t step_years = (view_mode_ == CalendarViewMode::YearMonths) ? dir : (dir * 10);
    const int32_t next_year = std::clamp(browsed_year_ + step_years, 1901, 2099);
    if (next_year == browsed_year_) {
        return;
    }
    browsed_year_ = next_year;
    RebuildAllGrids();
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::ApplyCollapseFrameGeometry(float progress, uint32_t dpi_override) {
    collapse_progress_ = std::clamp(progress, 0.0f, 1.0f);
    if (!IsValid() || !surface_.IsValid()) {
        return;
    }

    const float desired_h_dip = LerpFloat(kExpandedHeightDip, kCollapsedHeightDip, collapse_progress_);
    uint32_t target_dpi = (dpi_override > 0) ? dpi_override : GetDpi();
    const RectI frame_bounds = ComputeFlyoutBoundsForHeightDip(
        active_monitor_, desired_h_dip, target_dpi, dpi_override);
    target_bounds_px_ = frame_bounds;

    const bool expanding = (frame_bounds.Height() > GetWindowBounds().Height());
    auto apply_window_bounds = [&]() {
        struct ScopedRepositionGuard {
            bool& flag;
            explicit ScopedRepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedRepositionGuard() noexcept { flag = false; }
        } reposition_guard(is_repositioning_);

        SetBounds(frame_bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        if (GetWindowBounds() != frame_bounds) {
            SetBounds(frame_bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        }
    };
    auto resize_and_paint = [&]() {
        if (surface_.GetSizePx() != frame_bounds.Size() || surface_.GetDpi() != target_dpi) {
            surface_.Resize(frame_bounds.Width(), frame_bounds.Height(), target_dpi);
            widget_host_.SetDpi(target_dpi);
        }
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->ArrangeButtons();
            root_widget_->Invalidate();
        }
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    };

    if (expanding) {
        resize_and_paint();
        apply_window_bounds();
    } else {
        apply_window_bounds();
        resize_and_paint();
    }

    if (is_flyout_visible_ && bounds_changed_cb_) {
        bounds_changed_cb_(frame_bounds, active_monitor_, target_dpi);
    }
}

void CalendarFlyoutWindow::SetFirstDayOfWeekMonday(bool monday_first) {
    if (monday_first_ != monday_first) {
        monday_first_ = monday_first;
        if (IsValid() && surface_.IsValid()) {
            RebuildAllGrids();
            if (root_widget_) {
                root_widget_->Invalidate();
            }
        }
    }
}

void CalendarFlyoutWindow::RefreshThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }
    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(GetHwnd(), core::ShellSurfaceKind::Flyout, true);
    }

    if (today_jump_btn_) {
        today_jump_btn_->SetText(L"");
        today_jump_btn_->SetTooltipText(TrZhEnC(L"回到今天", L"Jump to today"));
    }
    if (collapse_btn_) {
        collapse_btn_->SetTooltipText(
            is_collapsed_
                ? TrZhEnC(L"展开日历", L"Expand calendar")
                : TrZhEnC(L"折叠日历", L"Collapse calendar"));
    }
    today_lunar_info_ = LunarCalendar::QueryDate(today_year_, today_month_, today_day_);
    selected_lunar_info_ = LunarCalendar::QueryDate(selected_year_, selected_month_, selected_day_);
    RebuildAllGrids();
    UpdateHeaderLabels();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::OnDeviceLostRecovered() {
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void CalendarFlyoutWindow::RepositionOnActiveMonitor() {
    if (!is_flyout_visible_ || !IsValid()) {
        return;
    }
    ApplyCollapseFrameGeometry(collapse_progress_);
}

void CalendarFlyoutWindow::TrimResources() {
    if (!is_flyout_visible_) {
        DisarmClockTimer();
        DisarmVSyncTimer();
        surface_.SuspendSurfaceResources();
    }
}

void CalendarFlyoutWindow::StepBrowsedMonth(
    int32_t delta_months,
    bool animate,
    float initial_offset_dip) {
    (void)animate;
    (void)initial_offset_dip;
    if (delta_months == 0) {
        return;
    }

    const int32_t old_y = browsed_year_;
    const int32_t old_m = browsed_month_;
    AddMonths(browsed_year_, browsed_month_, delta_months);
    if (browsed_year_ == old_y && browsed_month_ == old_m) {
        return;
    }

    outgoing_cells_ = cells_;
    RebuildAllGrids();
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();

    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagMonthSlide, false);
    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagDragSnap, false);
    if (root_widget_) {
        root_widget_->SetDragOffsetY(0.0f);
    }

    month_anim_active_ = false;
    month_anim_progress_ = 1.0f;
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::JumpToToday(bool animate) {
    (void)animate;
    SyncClockAndCheckMidnightRollover();
    view_mode_ = CalendarViewMode::MonthDays;

    selected_year_ = today_year_;
    selected_month_ = today_month_;
    selected_day_ = today_day_;
    selected_lunar_info_ = today_lunar_info_;

    browsed_year_ = today_year_;
    browsed_month_ = today_month_;
    month_anim_active_ = false;
    month_anim_progress_ = 1.0f;

    widget_host_.GetAnimations().CancelByOwnerTag(kAnimTagMonthSlide, false);

    RebuildAllGrids();
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::SelectCellAtIndex(size_t cell_index) {
    if (view_mode_ == CalendarViewMode::YearMonths) {
        if (cell_index >= 12) {
            return;
        }
        browsed_month_ = static_cast<int32_t>(cell_index) + 1;
        view_mode_ = CalendarViewMode::MonthDays;
        RebuildAllGrids();
        UpdateHeaderLabels();
        UpdateNavigationButtonsState();
        if (root_widget_) {
            root_widget_->ResetInteractionState();
            root_widget_->Invalidate();
        }
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
        return;
    }
    if (view_mode_ == CalendarViewMode::DecadeYears) {
        if (cell_index >= 16) {
            return;
        }
        const int32_t decade_start = (browsed_year_ / 10) * 10;
        const int32_t y_val = decade_start - 1 + static_cast<int32_t>(cell_index);
        if (y_val < 1901 || y_val > 2099) {
            return;
        }
        browsed_year_ = y_val;
        view_mode_ = CalendarViewMode::YearMonths;
        RebuildAllGrids();
        UpdateHeaderLabels();
        UpdateNavigationButtonsState();
        if (root_widget_) {
            root_widget_->ResetInteractionState();
            root_widget_->Invalidate();
        }
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
        return;
    }

    if (cell_index >= cells_.size()) {
        return;
    }
    const CalendarCellData chosen = cells_[cell_index];
    if (chosen.year < 1901) {
        selected_year_ = 1901;
        selected_month_ = 1;
        selected_day_ = 1;
        selected_lunar_info_ = LunarCalendar::QueryDate(1901, 1, 1);
    } else if (chosen.year > 2099) {
        selected_year_ = 2099;
        selected_month_ = 12;
        selected_day_ = 31;
        selected_lunar_info_ = LunarCalendar::QueryDate(2099, 12, 31);
    } else {
        selected_year_ = chosen.year;
        selected_month_ = chosen.month;
        selected_day_ = chosen.day;
        selected_lunar_info_ = chosen.lunar_info;
    }

    if (!chosen.is_current_month) {
        const int32_t old_idx = browsed_year_ * 12 + (browsed_month_ - 1);
        const int32_t new_idx = selected_year_ * 12 + (selected_month_ - 1);
        if (new_idx != old_idx) {
            StepBrowsedMonth(new_idx - old_idx, true);
            return;
        }
    }

    RebuildAllGrids();
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void CalendarFlyoutWindow::MoveSelectionByDays(int32_t delta_days) {
    if (delta_days == 0) {
        return;
    }
    AddDays(selected_year_, selected_month_, selected_day_, delta_days);
    selected_lunar_info_ = LunarCalendar::QueryDate(selected_year_, selected_month_, selected_day_);

    const int32_t old_idx = browsed_year_ * 12 + (browsed_month_ - 1);
    const int32_t new_idx = selected_year_ * 12 + (selected_month_ - 1);
    if (new_idx != old_idx) {
        StepBrowsedMonth(new_idx - old_idx, true);
        return;
    }

    RebuildAllGrids();
    UpdateHeaderLabels();
    UpdateNavigationButtonsState();
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

bool CalendarFlyoutWindow::SyncClockAndCheckMidnightRollover() {
    ::GetLocalTime(&current_local_time_);

    const int32_t new_y = static_cast<int32_t>(current_local_time_.wYear);
    const int32_t new_m = static_cast<int32_t>(current_local_time_.wMonth);
    const int32_t new_d = static_cast<int32_t>(current_local_time_.wDay);

    const bool date_changed =
        (new_y != today_year_ || new_m != today_month_ || new_d != today_day_) ||
        (today_lunar_info_.gregorian_day != new_d);
    if (date_changed) {
        const bool was_selecting_old_today =
            (selected_year_ == today_year_ && selected_month_ == today_month_ && selected_day_ == today_day_);
        const bool was_browsing_old_today_month =
            (browsed_year_ == today_year_ && browsed_month_ == today_month_);

        today_year_ = new_y;
        today_month_ = new_m;
        today_day_ = new_d;
        today_lunar_info_ = LunarCalendar::QueryDate(today_year_, today_month_, today_day_);

        if (was_selecting_old_today) {
            selected_year_ = today_year_;
            selected_month_ = today_month_;
            selected_day_ = today_day_;
            selected_lunar_info_ = today_lunar_info_;
        }
        if (was_browsing_old_today_month) {
            browsed_year_ = today_year_;
            browsed_month_ = today_month_;
        }
        RebuildAllGrids();
        UpdateNavigationButtonsState();
    }

    UpdateHeaderLabels();
    return date_changed;
}

void CalendarFlyoutWindow::BuildGridForMonth(
    int32_t year,
    int32_t month,
    MonthGridArray& out_cells) const {
    const int32_t first_dow = LunarCalendar::GetDayOfWeek(year, month, 1);
    const int32_t leading_days = monday_first_ ? ((first_dow + 6) % 7) : first_dow;

    int32_t iter_year = year;
    int32_t iter_month = month;
    int32_t iter_day = 1;
    StepGregorianDaysUnclamped(iter_year, iter_month, iter_day, -leading_days);

    for (size_t i = 0; i < 42; ++i) {
        CalendarCellData& cell = out_cells[i];
        cell.year = iter_year;
        cell.month = iter_month;
        cell.day = iter_day;
        cell.is_current_month = (iter_year == year && iter_month == month);
        cell.is_today = (iter_year == today_year_ && iter_month == today_month_ && iter_day == today_day_);
        cell.is_selected = (iter_year == selected_year_ && iter_month == selected_month_ && iter_day == selected_day_);

        cell.day_number_text = std::format(L"{}", iter_day);
        cell.lunar_info = LunarCalendar::QueryDate(iter_year, iter_month, iter_day);
        if (I18n::IsEnglish()) {
            cell.sub_label_text.clear();
            cell.highlight_sub_label = false;
        } else {
            cell.sub_label_text = cell.lunar_info.cell_sub_label;
            cell.highlight_sub_label = cell.lunar_info.highlight_sub_label;
        }

        StepGregorianDaysUnclamped(iter_year, iter_month, iter_day, +1);
    }
}

void CalendarFlyoutWindow::RebuildAllGrids() {
    BuildGridForMonth(browsed_year_, browsed_month_, cells_);

    int32_t py = browsed_year_;
    int32_t pm = browsed_month_;
    AddMonths(py, pm, -1);
    BuildGridForMonth(py, pm, prev_preview_cells_);

    int32_t ny = browsed_year_;
    int32_t nm = browsed_month_;
    AddMonths(ny, nm, +1);
    BuildGridForMonth(ny, nm, next_preview_cells_);
}

void CalendarFlyoutWindow::UpdateHeaderLabels() {
    const bool has_valid_selected = (selected_year_ >= 1901 && selected_month_ >= 1 && selected_day_ >= 1);
    const int32_t disp_y = has_valid_selected ? selected_year_ : today_year_;
    const int32_t disp_m = has_valid_selected ? selected_month_ : today_month_;
    const int32_t disp_d = has_valid_selected ? selected_day_ : today_day_;
    const int32_t disp_dow = LunarCalendar::GetDayOfWeek(disp_y, disp_m, disp_d);

    const LunarCalendarDate& active_lunar =
        (selected_lunar_info_.gregorian_year != 0) ? selected_lunar_info_ : today_lunar_info_;

    header_badge_text_.clear();
    if (!I18n::IsEnglish()) {
        if (!active_lunar.lunar_holiday.empty()) {
            header_badge_text_ = active_lunar.lunar_holiday;
        } else if (!active_lunar.gregorian_holiday.empty()) {
            header_badge_text_ = active_lunar.gregorian_holiday;
        }
        if (!active_lunar.solar_term.empty() && active_lunar.solar_term != header_badge_text_) {
            if (!header_badge_text_.empty()) {
                header_badge_text_ += L" · ";
            }
            header_badge_text_ += active_lunar.solar_term;
        }
    }

    header_primary_text_ = std::format(
        L"{:02d}:{:02d}:{:02d}",
        current_local_time_.wHour,
        current_local_time_.wMinute,
        current_local_time_.wSecond);

    const int32_t decade_start = (browsed_year_ / 10) * 10;
    if (I18n::IsEnglish()) {
        if (disp_y != today_year_) {
            header_secondary_text_ = std::format(
                L"{}, {} {}, {}",
                GetEnglishWeekdayFull(disp_dow),
                GetEnglishMonthFull(disp_m),
                disp_d,
                disp_y);
        } else {
            header_secondary_text_ = std::format(
                L"{}, {} {}",
                GetEnglishWeekdayFull(disp_dow),
                GetEnglishMonthFull(disp_m),
                disp_d);
        }
        almanac_primary_text_.clear();
        almanac_secondary_text_.clear();
        if (view_mode_ == CalendarViewMode::MonthDays) {
            month_nav_title_text_ = std::format(
                L"{} {}",
                GetEnglishMonthFull(browsed_month_),
                browsed_year_);
        } else if (view_mode_ == CalendarViewMode::YearMonths) {
            month_nav_title_text_ = std::format(L"{}", browsed_year_);
        } else {
            month_nav_title_text_ = std::format(L"{} - {}", decade_start, decade_start + 9);
        }
    } else {
        if (disp_y != today_year_) {
            header_secondary_text_ = ZhUiStr(std::format(
                L"{}年{}月{}日 {} · 农历{}{}",
                disp_y,
                disp_m,
                disp_d,
                GetChineseWeekdayFull(disp_dow),
                active_lunar.lunar_month_text,
                active_lunar.lunar_day_text));
        } else {
            header_secondary_text_ = ZhUiStr(std::format(
                L"{}月{}日 {} · 农历{}{}",
                disp_m,
                disp_d,
                GetChineseWeekdayFull(disp_dow),
                active_lunar.lunar_month_text,
                active_lunar.lunar_day_text));
        }
        almanac_primary_text_.clear();
        almanac_secondary_text_.clear();
        if (view_mode_ == CalendarViewMode::MonthDays) {
            month_nav_title_text_ = std::format(
                L"{}年 {}月",
                browsed_year_,
                browsed_month_);
        } else if (view_mode_ == CalendarViewMode::YearMonths) {
            month_nav_title_text_ = std::format(L"{}年", browsed_year_);
        } else {
            month_nav_title_text_ = std::format(L"{}年 - {}年", decade_start, decade_start + 9);
        }
    }
}

void CalendarFlyoutWindow::UpdateNavigationButtonsState() {
    if (!today_jump_btn_) {
        return;
    }
    const bool deviated_from_today =
        (view_mode_ != CalendarViewMode::MonthDays) ||
        (browsed_year_ != today_year_) ||
        (browsed_month_ != today_month_) ||
        (selected_year_ != today_year_) ||
        (selected_month_ != today_month_) ||
        (selected_day_ != today_day_);
    today_jump_btn_->SetVisible(deviated_from_today);
    if (root_widget_) {
        root_widget_->ArrangeButtons();
    }
}

void CalendarFlyoutWindow::ArmSecondAlignedClockTimer() noexcept {
    if (!IsValid()) {
        return;
    }
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    const UINT delay_ms = static_cast<UINT>(
        std::clamp<int32_t>(1000 - static_cast<int32_t>(st.wMilliseconds) + 5, 25, 1005));
    ::SetTimer(GetHwnd(), kClockSecondTimerId, delay_ms, nullptr);
    clock_timer_armed_ = true;
}

void CalendarFlyoutWindow::DisarmClockTimer() noexcept {
    if (clock_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kClockSecondTimerId);
    }
    clock_timer_armed_ = false;
}

void CalendarFlyoutWindow::ArmVSyncTimerIfNeeded() noexcept {
    vsync_timer_armed_ = false;
}

void CalendarFlyoutWindow::DisarmVSyncTimer() noexcept {
    vsync_timer_armed_ = false;
}

void CalendarFlyoutWindow::ResolveMonitorGeometry(
    HMONITOR target_monitor,
    RectI& out_mon_rect,
    RectI& out_work_rect,
    int32_t& out_expanded_taskbar_top,
    uint32_t& out_dpi,
    uint32_t dpi_override) const noexcept {
    out_dpi = (dpi_override > 0) ? dpi_override : GetDpiForMonitorSafe(target_monitor);
    out_mon_rect = {};
    out_work_rect = {};
    out_expanded_taskbar_top = 0;

    if (ctx_.workAreaMgr != nullptr && target_monitor != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            out_mon_rect = mon->monitor_rect;
            out_work_rect = mon->work_area_rect;
            if (dpi_override == 0) {
                out_dpi = mon->dpi;
            }
            if (mon->taskbar_full_rect.IsEmpty()) {
                out_expanded_taskbar_top = mon->work_area_rect.bottom;
            } else if (dpi_override == 0 || mon->dpi == out_dpi) {
                out_expanded_taskbar_top = mon->taskbar_full_rect.top;
            } else {
                out_expanded_taskbar_top = (std::min)(
                    out_work_rect.bottom,
                    out_mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi));
            }
        }
    }
    if (out_mon_rect.IsEmpty() && target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            out_mon_rect = FromWin32Rect(mi.rcMonitor);
            out_work_rect = FromWin32Rect(mi.rcWork);
            out_expanded_taskbar_top = (std::min)(
                out_work_rect.bottom,
                out_mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi));
        }
    }
    if (out_mon_rect.IsEmpty()) {
        out_mon_rect = RectI{0, 0, 1920, 1080};
        out_work_rect = RectI{0, 0, 1920, 1032};
        out_expanded_taskbar_top =
            out_mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi);
    }
}

RectI CalendarFlyoutWindow::ComputeFlyoutBoundsForHeightDip(
    HMONITOR target_monitor,
    float desired_height_dip,
    uint32_t& out_dpi,
    uint32_t dpi_override) const noexcept {
    RectI mon_rect{};
    RectI work_rect{};
    int32_t expanded_taskbar_top = 0;
    ResolveMonitorGeometry(
        target_monitor,
        mon_rect,
        work_rect,
        expanded_taskbar_top,
        out_dpi,
        dpi_override);

    const int32_t margin_px = DipToPhysical(kScreenEdgeMarginDip, out_dpi);
    const int32_t width_px = DipToPhysical(kFlyoutWidthDip, out_dpi);
    const int32_t min_collapsed_px = DipToPhysical(kCollapsedHeightDip, out_dpi);
    const int32_t max_avail_h = (std::max)(min_collapsed_px, expanded_taskbar_top - mon_rect.top - margin_px * 2);
    const int32_t height_px = std::clamp(
        DipToPhysical(desired_height_dip, out_dpi),
        min_collapsed_px,
        max_avail_h);

    const int32_t right_px = mon_rect.right - margin_px;
    const int32_t bottom_px = expanded_taskbar_top - margin_px;
    return RectI{right_px - width_px, bottom_px - height_px, right_px, bottom_px};
}

void CalendarFlyoutWindow::AddMonths(int32_t& year, int32_t& month, int32_t delta_months) noexcept {
    constexpr int32_t kMinTotalMonths = 1901 * 12;      // 1901-01
    constexpr int32_t kMaxTotalMonths = 2099 * 12 + 11; // 2099-12
    const int32_t total_months = std::clamp(
        (year * 12 + (month - 1)) + delta_months,
        kMinTotalMonths,
        kMaxTotalMonths);
    year = total_months / 12;
    month = (total_months % 12) + 1;
}

void CalendarFlyoutWindow::StepGregorianDaysUnclamped(
    int32_t& year,
    int32_t& month,
    int32_t& day,
    int32_t delta_days) noexcept {
    while (delta_days > 0) {
        const int32_t dim = LunarCalendar::GetDaysInGregorianMonth(year, month);
        if (day + delta_days <= dim) {
            day += delta_days;
            break;
        }
        delta_days -= (dim - day + 1);
        day = 1;
        if (++month > 12) {
            month = 1;
            ++year;
        }
    }
    while (delta_days < 0) {
        if (day + delta_days >= 1) {
            day += delta_days;
            break;
        }
        delta_days += day;
        if (--month < 1) {
            month = 12;
            --year;
        }
        day = LunarCalendar::GetDaysInGregorianMonth(year, month);
    }
}

void CalendarFlyoutWindow::AddDays(
    int32_t& year,
    int32_t& month,
    int32_t& day,
    int32_t delta_days) noexcept {
    StepGregorianDaysUnclamped(year, month, day, delta_days);
    if (year < 1901) {
        year = 1901;
        month = 1;
        day = 1;
    } else if (year > 2099) {
        year = 2099;
        month = 12;
        day = 31;
    }
}

std::optional<LRESULT> CalendarFlyoutWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: {
            return MA_NOACTIVATE;
        }

        case WM_ACTIVATE: {
            return 0;
        }

        case WM_TIMER: {
            if (wparam == kTimerIdOutsideWatch) {
                if (!is_flyout_visible_ || !IsValid()) {
                    StopOutsideWatchTimer();
                    return 0;
                }
                const bool mouse_down = IsAnyMouseButtonDown();
                const bool new_press_edge = mouse_down && !outside_watch_mouse_was_down_;
                outside_watch_mouse_was_down_ = mouse_down;

                if (new_press_edge && !is_opening_) {
                    POINT pt{0, 0};
                    ::GetCursorPos(&pt);
                    const PointI pt_i{pt.x, pt.y};
                    const bool in_flyout = GetWindowBounds().Contains(pt_i);
                    const bool in_companion =
                        companion_contains_pt_cb_ && companion_contains_pt_cb_(pt_i);
                    const bool on_taskbar = IsCursorOnTaskbarWindow(pt);
                    const bool in_anchor_btn =
                        !::IsRectEmpty(&last_anchor_button_rect_) &&
                        ::PtInRect(&last_anchor_button_rect_, pt) != FALSE;

                    if (!in_flyout && !in_companion && !on_taskbar && !in_anchor_btn) {
                        last_deactivate_tick_ms_ = ::GetTickCount64();
                        last_deactivate_cursor_pt_ = pt_i;
                        last_deactivate_monitor_ = active_monitor_;
                        HideFlyout(true);
                        return 0;
                    }
                }

                if (!is_opening_) {
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < kOpenDeactivateGraceMs);
                    const HWND cur_fg = ::GetForegroundWindow();
                    if (in_open_grace) {
                        if (cur_fg != GetHwnd()) {
                            observed_foreground_hwnd_ = cur_fg;
                        }
                    } else if (cur_fg != nullptr &&
                               cur_fg != observed_foreground_hwnd_ &&
                               cur_fg != GetHwnd() &&
                               !os::Win32Window::IsTaskbarWindowHandle(cur_fg)) {
                        HideFlyout(true);
                    }
                }
                return 0;
            }
            if (wparam == kClockSecondTimerId) {
                if (is_flyout_visible_) {
                    const bool date_changed = SyncClockAndCheckMidnightRollover();
                    ArmSecondAlignedClockTimer();
                    if (root_widget_) {
                        if (date_changed) {
                            root_widget_->Invalidate();
                        } else {
                            // Only HH:mm:ss changes on normal second ticks; stays well below the 60% partial-redraw
                            // cutoff even in collapsed mode (360x88) and clears divider / Line 2 / today chip.
                            root_widget_->InvalidateLocalRect(
                                RectF::FromXYWH(18.0f, 12.0f, 284.0f, 40.0f));
                        }
                    }
                } else {
                    DisarmClockTimer();
                }
                return 0;
            }
            break;
        }

        case WM_TIMECHANGE: {
            SyncClockAndCheckMidnightRollover();
            if (is_flyout_visible_) {
                ArmSecondAlignedClockTimer();
                if (root_widget_) {
                    root_widget_->Invalidate();
                }
                widget_host_.RenderToSurface();
            }
            return 0;
        }

        case WM_POWERBROADCAST: {
            if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
                SyncClockAndCheckMidnightRollover();
                if (is_flyout_visible_) {
                    ArmSecondAlignedClockTimer();
                    if (root_widget_) {
                        root_widget_->Invalidate();
                    }
                    widget_host_.RenderToSurface();
                }
            }
            break;
        }

        case WM_CLOSE: {
            HideFlyout(true);
            return 0;
        }

        default:
            break;
    }

    if (is_flyout_visible_ || msg == WM_TIMER || msg == WM_SHOWWINDOW || msg == WM_DESTROY) {
        if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
            ArmVSyncTimerIfNeeded();
            if ((is_flyout_visible_ || is_closing_anim_) && surface_.HasDirtyRegion()) {
                const bool defer_to_wm_paint =
                    ((msg == WM_MOUSEMOVE) &&
                     ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                    (msg == WM_MOUSEWHEEL) ||
                    (msg == WM_MOUSEHWHEEL) ||
                    (msg == WM_TIMER);
                if (!defer_to_wm_paint) {
                    (void)widget_host_.RenderToSurface();
                }
            }
            return ui_res;
        }
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void CalendarFlyoutWindow::OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) {
    if (is_repositioning_) {
        // Suppress Win32Window::OnDpiChanged's suggested_rect override while
        // ShowFlyout / ApplyCollapseFrameGeometry is explicitly placing the window
        // on a monitor with a different DPI.
        widget_host_.SetDpi(new_dpi);
        return;
    }

    if (is_flyout_visible_ || is_closing_anim_) {
        ApplyCollapseFrameGeometry(collapse_progress_, new_dpi);
    } else {
        widget_host_.SetDpi(new_dpi);
    }
}

void CalendarFlyoutWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if ((is_flyout_visible_ || is_closing_anim_) && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
