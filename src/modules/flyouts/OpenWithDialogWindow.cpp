#include "os/pch.h"
#include "OpenWithDialogWindow.h"
#include "ui/LayoutEngine.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

namespace {

constexpr wchar_t kOpenWithDialogWindowClassName[] = L"LiteShell_OpenWithDialogWnd";

constexpr UINT_PTR kActivityWatchTimerId = 0x3429;
constexpr UINT kActivityWatchIntervalMs = 80;

constexpr float kHorizontalPaddingDip = 20.0f;
constexpr float kHeaderHeightDip = 56.0f;
constexpr float kFooterHeightDip = 64.0f;
constexpr float kFooterButtonHeightDip = 34.0f;
constexpr float kFooterButtonGapDip = 12.0f;

constexpr float kListRowHorizontalInsetDip = 14.0f;
constexpr float kListContentVertPadDip = 6.0f;
constexpr float kSectionHeaderHeightDip = 26.0f;
constexpr float kAppRowHeightDip = 48.0f;
constexpr float kAppIconSizeDip = 28.0f;
constexpr float kRowCornerRadiusDip = 6.0f;

[[nodiscard]] std::wstring_view TrimWideWhitespace(std::wstring_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] std::wstring UnquoteFilePath(std::wstring_view sv) {
    sv = TrimWideWhitespace(sv);
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        return std::wstring(TrimWideWhitespace(sv.substr(1, sv.size() - 2)));
    }
    return std::wstring(sv);
}

[[nodiscard]] bool EqualsOrdinalIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] std::wstring ExtractDisplayFileName(std::wstring_view raw_path) {
    std::wstring_view trimmed = TrimWideWhitespace(raw_path);
    while (!trimmed.empty() && (trimmed.back() == L'\\' || trimmed.back() == L'/')) {
        trimmed.remove_suffix(1);
    }
    if (trimmed.empty()) {
        return {};
    }

    std::wstring name = std::filesystem::path(trimmed).filename().wstring();
    if (!name.empty()) {
        return name;
    }
    return std::wstring(trimmed);
}

[[nodiscard]] std::optional<std::wstring> RunModalFileOpenDialogForApp(
    HWND owner_hwnd,
    const std::wstring& initial_dir,
    const std::wstring& dialog_title,
    const std::wstring& app_filter_label,
    const std::wstring& all_filter_label) {
    std::optional<std::wstring> selected_file;
    Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(
            CLSID_FileOpenDialog,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&dlg))) ||
        dlg == nullptr) {
        return std::nullopt;
    }

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        (void)dlg->SetOptions(
            opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
    }

    if (!dialog_title.empty()) {
        (void)dlg->SetTitle(dialog_title.c_str());
    }

    const COMDLG_FILTERSPEC filters[2] = {
        {app_filter_label.c_str(), L"*.exe;*.bat;*.cmd"},
        {all_filter_label.c_str(), L"*.*"},
    };
    (void)dlg->SetFileTypes(2, filters);
    (void)dlg->SetFileTypeIndex(1);

    if (!initial_dir.empty()) {
        Microsoft::WRL::ComPtr<IShellItem> folder_item;
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                initial_dir.c_str(), nullptr, IID_PPV_ARGS(&folder_item))) &&
            folder_item != nullptr) {
            (void)dlg->SetDefaultFolder(folder_item.Get());
        }
    }

    ::AllowSetForegroundWindow(ASFW_ANY);
    const HWND modal_parent =
        (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    if (SUCCEEDED(dlg->Show(modal_parent))) {
        Microsoft::WRL::ComPtr<IShellItem> result_item;
        if (SUCCEEDED(dlg->GetResult(&result_item)) && result_item != nullptr) {
            PWSTR psz_path = nullptr;
            if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) &&
                psz_path != nullptr) {
                selected_file.emplace(psz_path);
                ::CoTaskMemFree(psz_path);
            }
        }
    }

    return selected_file;
}

} // namespace

// ============================================================================
// OpenWithCardWidget: Header + Scrollable App List + Bottom Action Bar
// ============================================================================

class OpenWithDialogWindow::OpenWithCardWidget final : public Widget {
public:
    enum class VisualRowKind : uint8_t {
        SectionHeader = 0,
        AppItem,
        BrowsePcItem,
    };

    struct VisualRow {
        VisualRowKind kind{VisualRowKind::AppItem};
        size_t selectable_index{0};
        float top_dip{0.0f};
        float height_dip{kAppRowHeightDip};
        bool is_suggested_header{false};
    };

    explicit OpenWithCardWidget(OpenWithDialogWindow* owner)
        : owner_(owner) {
        SetFocusable(false);
    }

    void ResetInteractionState(bool reset_scroll) noexcept {
        hovered_selectable_index_.reset();
        pressed_selectable_index_.reset();
        scrollbar_.Reset();
        if (reset_scroll) {
            scroll_y_dip_ = 0.0f;
            smooth_scroll_.Cancel(GetHost(), 0.0f);
        } else {
            smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
        }
    }

    void ClearVisualRows() noexcept {
        visual_rows_.clear();
        visual_rows_.shrink_to_fit();
        total_content_height_dip_ = 0.0f;
        scroll_y_dip_ = 0.0f;
        smooth_scroll_.Cancel(GetHost(), 0.0f);
    }

    void RebuildVisualRowsLayout() {
        visual_rows_.clear();
        total_content_height_dip_ = 0.0f;
        if (owner_ == nullptr) {
            return;
        }

        const auto& apps = owner_->apps_;
        bool has_recommended = false;
        bool has_other = false;
        for (const auto& entry : apps) {
            if (entry.is_recommended) {
                has_recommended = true;
            } else {
                has_other = true;
            }
        }
        const bool show_section_headers = has_recommended && has_other;

        visual_rows_.reserve(apps.size() + 3);
        float y = kListContentVertPadDip;

        bool emitted_recommended_hdr = false;
        bool emitted_other_hdr = false;

        for (size_t i = 0; i < apps.size(); ++i) {
            if (show_section_headers) {
                if (apps[i].is_recommended && !emitted_recommended_hdr) {
                    emitted_recommended_hdr = true;
                    visual_rows_.push_back(VisualRow{
                        VisualRowKind::SectionHeader,
                        0,
                        y,
                        kSectionHeaderHeightDip,
                        true,
                    });
                    y += kSectionHeaderHeightDip;
                } else if (!apps[i].is_recommended && !emitted_other_hdr) {
                    emitted_other_hdr = true;
                    if (i > 0) {
                        y += 4.0f;
                    }
                    visual_rows_.push_back(VisualRow{
                        VisualRowKind::SectionHeader,
                        0,
                        y,
                        kSectionHeaderHeightDip,
                        false,
                    });
                    y += kSectionHeaderHeightDip;
                }
            }

            visual_rows_.push_back(VisualRow{
                VisualRowKind::AppItem,
                i,
                y,
                kAppRowHeightDip,
                false,
            });
            y += kAppRowHeightDip;
        }

        if (!apps.empty()) {
            y += 4.0f;
        }

        // MUST BE THE LAST ITEM IN THE SCROLLABLE LIST:
        // "在电脑上选择应用" / "Choose an app on your PC"
        visual_rows_.push_back(VisualRow{
            VisualRowKind::BrowsePcItem,
            apps.size(),
            y,
            kAppRowHeightDip,
            false,
        });
        y += kAppRowHeightDip + kListContentVertPadDip;

        total_content_height_dip_ = y;
        ClampScrollOffset();
    }

    void ClampScrollOffset() noexcept {
        const float max_scroll = GetMaxScrollDip();
        scroll_y_dip_ = std::clamp(scroll_y_dip_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_y_dip_, max_scroll);
    }

    void ScrollSelectableIntoView(size_t selectable_idx) noexcept {
        const RectF viewport = GetListViewportLocal();
        if (viewport.IsEmpty()) {
            return;
        }

        for (size_t r = 0; r < visual_rows_.size(); ++r) {
            const VisualRow& row = visual_rows_[r];
            if (row.kind == VisualRowKind::SectionHeader ||
                row.selectable_index != selectable_idx) {
                continue;
            }

            float target_top = row.top_dip;
            // If immediately preceded by a section header at the top, reveal the header too
            if (r > 0 && visual_rows_[r - 1].kind == VisualRowKind::SectionHeader && r == 1) {
                target_top = 0.0f;
            }
            const float target_bottom = row.top_dip + row.height_dip;
            const float view_h = viewport.Height();

            if (target_top < scroll_y_dip_) {
                scroll_y_dip_ = target_top;
            } else if (target_bottom > scroll_y_dip_ + view_h) {
                scroll_y_dip_ = target_bottom - view_h;
            }
            ClampScrollOffset();
            smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
            InvalidateLocalRect(viewport);
            break;
        }
    }

    [[nodiscard]] int32_t GetViewportPageStepCount() const noexcept {
        const RectF viewport = GetListViewportLocal();
        if (viewport.IsEmpty()) {
            return 5;
        }
        return (std::max)(1, static_cast<int32_t>(viewport.Height() / kAppRowHeightDip) - 1);
    }

    [[nodiscard]] RectF GetListViewportLocal() const noexcept {
        const RectF local = GetLocalBounds();
        const float top = kHeaderHeightDip;
        const float bottom = (std::max)(top, local.Height() - kFooterHeightDip);
        return RectF{
            1.0f,
            top,
            (std::max)(1.0f, local.Width() - 1.0f),
            bottom,
        };
    }

    void Arrange(const RectF& final_rect_dip) override {
        SetBounds(final_rect_dip);
        ArrangeControls();
        ClampScrollOffset();
    }

    void ArrangeControls() {
        if (owner_ == nullptr) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float w = local.Width();
        const float h = local.Height();

        // Bottom Action Bar: Left = "总是" ("Always"), Right = "仅一次" ("Just once")
        const float footer_top = h - kFooterHeightDip;
        const float btn_y = footer_top + (kFooterHeightDip - kFooterButtonHeightDip) * 0.5f;
        const float avail_w =
            (std::max)(120.0f, w - kHorizontalPaddingDip * 2.0f - kFooterButtonGapDip);
        const float btn_w = avail_w * 0.5f;

        const float always_x = kHorizontalPaddingDip;
        const float just_once_x = always_x + btn_w + kFooterButtonGapDip;

        if (owner_->always_btn_) {
            owner_->always_btn_->Arrange(
                RectF::FromXYWH(always_x, btn_y, btn_w, kFooterButtonHeightDip));
        }
        if (owner_->just_once_btn_) {
            owner_->just_once_btn_->Arrange(
                RectF::FromXYWH(just_once_x, btn_y, btn_w, kFooterButtonHeightDip));
        }
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        ctx.dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        const RectF local = GetLocalBounds();
        if (local.IsEmpty()) {
            return;
        }

        const float radius = owner_->corner_radius_dip_;
        const float op = ctx.accumulated_opacity;

        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        if (owner_->ctx_.themeManager != nullptr) {
            const ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
            bg_col = ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, false);
        }
        bg_col.a *= op;

        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left, local.top, local.right, local.bottom),
            radius,
            radius);
        if (ID2D1SolidColorBrush* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            ctx.dc->FillRoundedRectangle(card_rr, bg_brush);
        }

        ColorRgba border_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        ID2D1SolidColorBrush* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col);
        if (border_brush != nullptr) {
            const float stroke_r = (std::max)(0.0f, radius - 0.5f);
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(
                        local.left + 0.5f,
                        local.top + 0.5f,
                        local.right - 0.5f,
                        local.bottom - 0.5f),
                    stroke_r,
                    stroke_r),
                border_brush,
                1.0f);
        }

        core::PushPixelSnappedClip(
            ctx.dc,
            D2D1::RectF(local.left + 1.0f, local.top + 1.0f, local.right - 1.0f, local.bottom - 1.0f),
            ctx.scale_factor);

        // 1. Top Header Title
        PaintHeader(ctx, local, op, border_brush);

        // 2. Middle Scrollable App List
        PaintScrollableList(ctx, local, op);

        // 3. Bottom Action Bar Top Separator Line (1 DIP)
        const float footer_top = local.Height() - kFooterHeightDip;
        if (border_brush != nullptr && footer_top > kHeaderHeightDip) {
            ctx.dc->DrawLine(
                D2D1::Point2F(local.left + 1.0f, footer_top + 0.5f),
                D2D1::Point2F(local.right - 1.0f, footer_top + 0.5f),
                border_brush,
                1.0f);
        }

        ctx.dc->PopAxisAlignedClip();
    }

    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override {
        if (HasVerticalScrollbar() && GetScrollbarTrackRectLocal().Contains(local_pos_dip)) {
            return CursorType::Arrow;
        }
        if (HitTestSelectableRow(local_pos_dip).has_value()) {
            return CursorType::Hand;
        }
        return CursorType::Arrow;
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }

        const RectF viewport = GetListViewportLocal();
        const RectF track_rc = GetScrollbarTrackRectLocal();
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                track_rc,
                total_content_height_dip_,
                viewport.Height(),
                event.local_pos_dip,
                scroll_y_dip_,
                &sb_changed)) {
            if (sb_changed) {
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
                InvalidateLocalRect(viewport);
            }
            event.handled = true;
            return;
        }

        const bool sb_hov_changed =
            scrollbar_.UpdateHover(HasVerticalScrollbar(), track_rc, event.local_pos_dip);
        const std::optional<size_t> now_hovered_row =
            scrollbar_.hovered ? std::nullopt : HitTestSelectableRow(event.local_pos_dip);

        if (sb_hov_changed || now_hovered_row != hovered_selectable_index_) {
            hovered_selectable_index_ = now_hovered_row;
            InvalidateLocalRect(viewport);
        }
    }

    void OnMouseLeave(MouseEvent& /*event*/) override {
        if (hovered_selectable_index_.has_value() || scrollbar_.hovered) {
            hovered_selectable_index_.reset();
            scrollbar_.hovered = false;
            InvalidateLocalRect(GetListViewportLocal());
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }

        // 1. Scrollbar thumb drag or track click
        if (HasVerticalScrollbar()) {
            const RectF viewport = GetListViewportLocal();
            const RectF track_rc = GetScrollbarTrackRectLocal();
            if (scrollbar_.HandleMouseDown(
                    track_rc,
                    total_content_height_dip_,
                    viewport.Height(),
                    event.local_pos_dip,
                    scroll_y_dip_)) {
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), scroll_y_dip_);
                pressed_selectable_index_.reset();
                CaptureMouse();
                InvalidateLocalRect(viewport);
                event.handled = true;
                return;
            }
        }

        // 2. Selectable list row press
        if (const std::optional<size_t> hit_idx = HitTestSelectableRow(event.local_pos_dip)) {
            pressed_selectable_index_ = hit_idx;
            if (*hit_idx < owner_->apps_.size()) {
                owner_->SelectRowIndex(static_cast<int32_t>(*hit_idx), false);
            }
            CaptureMouse();
            InvalidateLocalRect(GetListViewportLocal());
            event.handled = true;
        }
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }

        if (scrollbar_.HandleMouseUp(HasVerticalScrollbar(), GetScrollbarTrackRectLocal(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            InvalidateLocalRect(GetListViewportLocal());
            event.handled = true;
            return;
        }

        if (!pressed_selectable_index_.has_value()) {
            return;
        }

        const size_t pressed_idx = *pressed_selectable_index_;
        pressed_selectable_index_.reset();
        ReleaseMouseCapture();

        const std::optional<size_t> released_idx = HitTestSelectableRow(event.local_pos_dip);
        InvalidateLocalRect(GetListViewportLocal());

        if (released_idx.has_value() && *released_idx == pressed_idx) {
            owner_->SelectRowIndex(static_cast<int32_t>(pressed_idx), false);
            if (pressed_idx == owner_->apps_.size()) {
                owner_->OnBrowsePcClicked();
            }
        }
        event.handled = true;
    }

    void OnMouseDoubleClick(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        if (HasVerticalScrollbar() && GetScrollbarTrackRectLocal().Contains(event.local_pos_dip)) {
            OnMouseDown(event);
            return;
        }

        const std::optional<size_t> hit_idx = HitTestSelectableRow(event.local_pos_dip);
        if (!hit_idx.has_value()) {
            return;
        }

        pressed_selectable_index_.reset();
        ReleaseMouseCapture();

        if (*hit_idx < owner_->apps_.size()) {
            owner_->SelectRowIndex(static_cast<int32_t>(*hit_idx), false);
            owner_->ExecuteSelectedApp(/*set_always=*/false);
        }
        event.handled = true;
    }

    void OnMouseCaptureLost() override {
        if (scrollbar_.dragging || pressed_selectable_index_.has_value()) {
            scrollbar_.dragging = false;
            pressed_selectable_index_.reset();
            InvalidateLocalRect(GetListViewportLocal());
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ == nullptr || !HasVerticalScrollbar() || std::abs(event.wheel_delta) <= 0.005f) {
            return;
        }

        const PointF cursor_pt = event.local_pos_dip;
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            24.0f, GetListViewportLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            scroll_y_dip_,
            GetMaxScrollDip(),
            event.wheel_delta,
            notch_dist,
            [this, cursor_pt](float new_y) {
                const float old_scroll = scroll_y_dip_;
                if (std::abs(new_y - old_scroll) > 0.05f) {
                    scroll_y_dip_ = new_y;
                    scrollbar_.UpdateHover(HasVerticalScrollbar(), GetScrollbarTrackRectLocal(), cursor_pt);
                    hovered_selectable_index_ =
                        scrollbar_.hovered ? std::nullopt : HitTestSelectableRow(cursor_pt);
                    InvalidateLocalRect(GetListViewportLocal());
                    if (scroll_y_dip_ <= 1.0f || old_scroll <= 1.0f) {
                        Invalidate();
                    }
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }

private:
    [[nodiscard]] float GetMaxScrollDip() const noexcept {
        const RectF viewport = GetListViewportLocal();
        if (viewport.IsEmpty()) {
            return 0.0f;
        }
        return (std::max)(0.0f, total_content_height_dip_ - viewport.Height());
    }

    [[nodiscard]] bool HasVerticalScrollbar() const noexcept {
        return GetMaxScrollDip() > 0.5f;
    }

    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept {
        const RectF viewport = GetListViewportLocal();
        const RectF local = GetLocalBounds();
        if (viewport.IsEmpty() || local.Width() < 24.0f) {
            return {};
        }
        return RectF{
            local.Width() - 13.0f,
            viewport.top + 4.0f,
            local.Width() - 3.0f,
            (std::max)(viewport.top + 4.0f, viewport.bottom - 4.0f),
        };
    }

    [[nodiscard]] float GetScrollbarThumbHeightDip(const RectF& track_rc) const noexcept {
        const RectF viewport = GetListViewportLocal();
        const float track_h = track_rc.Height();
        if (track_h <= 0.0f || total_content_height_dip_ <= 0.0f) {
            return 0.0f;
        }
        const float ratio = std::clamp(viewport.Height() / total_content_height_dip_, 0.05f, 1.0f);
        return std::clamp(ratio * track_h, (std::min)(24.0f, track_h), track_h);
    }

    [[nodiscard]] RectF GetScrollbarThumbRectLocal(const RectF& track_rc) const noexcept {
        const float thumb_h = GetScrollbarThumbHeightDip(track_rc);
        const float max_scroll = GetMaxScrollDip();
        const float travel = (std::max)(0.0f, track_rc.Height() - thumb_h);
        const float progress = (max_scroll > 0.0f)
                                   ? std::clamp(scroll_y_dip_ / max_scroll, 0.0f, 1.0f)
                                   : 0.0f;
        const float thumb_top = track_rc.top + progress * travel;
        return RectF{
            track_rc.left,
            thumb_top,
            track_rc.right,
            thumb_top + thumb_h,
        };
    }

    [[nodiscard]] RectF GetRowBoundsInViewport(
        const RectF& local,
        const RectF& viewport,
        const VisualRow& row) const noexcept {
        const float right_inset = HasVerticalScrollbar() ? 18.0f : kListRowHorizontalInsetDip;
        const float y = viewport.top + row.top_dip - scroll_y_dip_;
        return RectF::FromXYWH(
            kListRowHorizontalInsetDip,
            y,
            (std::max)(60.0f, local.Width() - kListRowHorizontalInsetDip - right_inset),
            row.height_dip);
    }

    [[nodiscard]] std::optional<size_t> HitTestSelectableRow(PointF local_pt) const noexcept {
        const RectF viewport = GetListViewportLocal();
        if (!viewport.Contains(local_pt)) {
            return std::nullopt;
        }
        if (HasVerticalScrollbar() && GetScrollbarTrackRectLocal().Contains(local_pt)) {
            return std::nullopt;
        }

        const RectF local = GetLocalBounds();
        for (const VisualRow& row : visual_rows_) {
            if (row.kind == VisualRowKind::SectionHeader) {
                continue;
            }
            const RectF row_rc = GetRowBoundsInViewport(local, viewport, row);
            const RectF pill_rc = row_rc.Deflate(ThicknessF{0.0f, 2.0f});
            if (pill_rc.Contains(local_pt)) {
                return row.selectable_index;
            }
        }
        return std::nullopt;
    }

    void PaintHeader(
        const PaintContext& ctx,
        const RectF& local,
        float op,
        ID2D1SolidColorBrush* border_brush) const {
        ColorRgba title_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        title_col.a *= op;
        ID2D1SolidColorBrush* title_brush = ctx.brushes->GetOrCreateSolidBrush(title_col);
        if (title_brush != nullptr && !owner_->header_title_text_.empty()) {
            IDWriteTextFormat* title_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"",
                15.5f,
                DWRITE_FONT_WEIGHT_SEMI_BOLD,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                DWRITE_WORD_WRAPPING_NO_WRAP);

            const float max_w =
                (std::max)(60.0f, local.Width() - kHorizontalPaddingDip * 2.0f);
            if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                    owner_->header_title_text_,
                    title_fmt,
                    max_w,
                    kHeaderHeightDip,
                    true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(kHorizontalPaddingDip, 0.0f),
                    layout.Get(),
                    title_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }

        if (border_brush != nullptr && scroll_y_dip_ > 1.0f) {
            ctx.dc->DrawLine(
                D2D1::Point2F(local.left + 1.0f, kHeaderHeightDip - 0.5f),
                D2D1::Point2F(local.right - 1.0f, kHeaderHeightDip - 0.5f),
                border_brush,
                1.0f);
        }
    }

    void PaintScrollableList(
        const PaintContext& ctx,
        const RectF& local,
        float op) const {
        const RectF viewport = GetListViewportLocal();
        if (viewport.IsEmpty()) {
            return;
        }

        core::PushPixelSnappedClip(ctx.dc, viewport, ctx.scale_factor);

        IDWriteTextFormat* section_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"",
            12.0f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        IDWriteTextFormat* name_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"",
            13.5f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        IDWriteTextFormat* sub_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"",
            11.5f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        ColorRgba primary_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        primary_col.a *= op;
        ID2D1SolidColorBrush* primary_brush = ctx.brushes->GetOrCreateSolidBrush(primary_col);

        ColorRgba secondary_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
        secondary_col.a *= op;
        ID2D1SolidColorBrush* secondary_brush = ctx.brushes->GetOrCreateSolidBrush(secondary_col);

        ColorRgba accent_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        accent_col.a *= op;
        ID2D1SolidColorBrush* accent_brush = ctx.brushes->GetOrCreateSolidBrush(accent_col);

        for (const VisualRow& row : visual_rows_) {
            const RectF row_rc = GetRowBoundsInViewport(local, viewport, row);
            if (row_rc.bottom <= viewport.top || row_rc.top >= viewport.bottom) {
                continue;
            }

            if (row.kind == VisualRowKind::SectionHeader) {
                if (secondary_brush != nullptr) {
                    const std::wstring_view hdr_text = row.is_suggested_header
                        ? TrZhEn(L"建议的应用", L"Suggested apps")
                        : TrZhEn(L"更多选项", L"More options");
                    const float hdr_x = kHorizontalPaddingDip;
                    const float hdr_w = (std::max)(40.0f, row_rc.right - hdr_x - 4.0f);
                    if (auto hdr_layout = ctx.brushes->GetOrCreateTextLayout(
                            hdr_text, section_fmt, hdr_w, row_rc.Height(), true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(hdr_x, row_rc.top),
                            hdr_layout.Get(),
                            secondary_brush);
                    }
                }
                continue;
            }

            const RectF pill_rc = row_rc.Deflate(ThicknessF{0.0f, 2.0f});
            const size_t sel_idx = row.selectable_index;
            const bool is_selected =
                (owner_->selected_index_ >= 0 &&
                 static_cast<size_t>(owner_->selected_index_) == sel_idx);
            const bool is_hovered =
                hovered_selectable_index_.has_value() && (*hovered_selectable_index_ == sel_idx);
            const bool is_pressed =
                pressed_selectable_index_.has_value() && (*pressed_selectable_index_ == sel_idx);

            // Row highlight background (6 DIP rounded)
            if (is_pressed || is_hovered || is_selected) {
                ColorRgba fill_col{};
                if (is_pressed) {
                    fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
                } else if (is_selected) {
                    fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::SelectionFill);
                    if (is_hovered) {
                        fill_col.a = std::clamp(fill_col.a * 1.25f, 0.0f, 1.0f);
                    }
                } else {
                    fill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
                }
                fill_col.a *= op;

                if (ID2D1SolidColorBrush* fill_b = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                            kRowCornerRadiusDip,
                            kRowCornerRadiusDip),
                        fill_b);
                }
            }

            // Win11 3 DIP vertical accent indicator bar on the left edge of the selected row
            if (is_selected && accent_brush != nullptr) {
                constexpr float kBarWidthDip = 3.0f;
                constexpr float kBarHeightDip = 18.0f;
                const float bar_x = pill_rc.left + 2.0f;
                const float bar_y = pill_rc.top + (pill_rc.Height() - kBarHeightDip) * 0.5f;
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(bar_x, bar_y, bar_x + kBarWidthDip, bar_y + kBarHeightDip),
                        1.5f,
                        1.5f),
                    accent_brush);
            }

            // 28x28 DIP icon slot
            const RectF icon_rc = RectF::FromXYWH(
                pill_rc.left + 12.0f,
                pill_rc.top + (pill_rc.Height() - kAppIconSizeDip) * 0.5f,
                kAppIconSizeDip,
                kAppIconSizeDip);
            const float text_x = icon_rc.right + 12.0f;
            const float text_w = (std::max)(36.0f, pill_rc.right - 12.0f - text_x);

            if (row.kind == VisualRowKind::AppItem && sel_idx < owner_->apps_.size()) {
                const shell_view::OpenWithAppEntry& app = owner_->apps_[sel_idx];

                if (app.bitmap_icon != nullptr) {
                    const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(icon_rc, ctx.dpi);
                    const D2D1_SIZE_U bmp_px = app.bitmap_icon->GetPixelSize();
                    const uint32_t dest_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(kAppIconSizeDip, ctx.dpi)));
                    const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                    ctx.dc->DrawBitmap(
                        app.bitmap_icon.Get(),
                        D2D1::RectF(icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom),
                        op,
                        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else if (secondary_brush != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::AppWindow,
                        icon_rc,
                        secondary_brush,
                        20.0f);
                }

                std::wstring_view app_title = app.ui_name;
                std::wstring fallback_name;
                if (app_title.empty()) {
                    fallback_name = ExtractDisplayFileName(app.exe_or_internal_name);
                    app_title = fallback_name;
                }

                if (app.is_current_default) {
                    if (primary_brush != nullptr && !app_title.empty()) {
                        if (auto name_layout = ctx.brushes->GetOrCreateTextLayout(
                                app_title, name_fmt, text_w, 20.0f, true)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(text_x, pill_rc.top + 4.0f),
                                name_layout.Get(),
                                primary_brush,
                                D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                        }
                    }
                    if (secondary_brush != nullptr) {
                        const std::wstring_view def_caption = TrZhEn(L"默认", L"Default");
                        if (auto sub_layout = ctx.brushes->GetOrCreateTextLayout(
                                def_caption, sub_fmt, text_w, 17.0f, true)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(text_x, pill_rc.top + 23.0f),
                                sub_layout.Get(),
                                secondary_brush);
                        }
                    }
                } else if (primary_brush != nullptr && !app_title.empty()) {
                    if (auto name_layout = ctx.brushes->GetOrCreateTextLayout(
                            app_title, name_fmt, text_w, pill_rc.Height(), true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_x, pill_rc.top),
                            name_layout.Get(),
                            primary_brush,
                            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    }
                }
            } else if (row.kind == VisualRowKind::BrowsePcItem) {
                ID2D1SolidColorBrush* folder_brush =
                    (accent_brush != nullptr) ? accent_brush : primary_brush;
                if (folder_brush != nullptr) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::FolderOpen,
                        icon_rc,
                        folder_brush,
                        19.0f);
                }

                if (primary_brush != nullptr) {
                    const std::wstring_view browse_text =
                        TrZhEn(L"在电脑上选择应用", L"Choose an app on your PC");
                    if (auto browse_layout = ctx.brushes->GetOrCreateTextLayout(
                            browse_text, name_fmt, text_w, pill_rc.Height(), true)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_x, pill_rc.top),
                            browse_layout.Get(),
                            primary_brush);
                    }
                }
            }
        }

        // Sleek vertical scrollbar thumb on the right when content exceeds viewport
        if (HasVerticalScrollbar()) {
            scrollbar_.Paint(
                ctx,
                GetScrollbarTrackRectLocal(),
                total_content_height_dip_,
                viewport.Height(),
                scroll_y_dip_,
                local.Width(),
                ui::ScrollbarStyle::kFlyoutRightInsetDip);
        }

        ctx.dc->PopAxisAlignedClip();
    }

    OpenWithDialogWindow* owner_ = nullptr;
    std::vector<VisualRow> visual_rows_;
    float total_content_height_dip_ = 0.0f;
    float scroll_y_dip_ = 0.0f;

    std::optional<size_t> hovered_selectable_index_;
    std::optional<size_t> pressed_selectable_index_;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
};

// ============================================================================
// OpenWithDialogWindow Implementation
// ============================================================================

OpenWithDialogWindow::OpenWithDialogWindow() = default;

OpenWithDialogWindow::~OpenWithDialogWindow() noexcept {
    Shutdown();
}

bool OpenWithDialogWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    alive_token_ = std::make_shared<AsyncLifetime>();
    return true;
}

void OpenWithDialogWindow::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
    }
    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;

    DisarmActivityWatchTimer();
    is_flyout_visible_ = false;
    is_opening_ = false;
    is_dragging_window_ = false;
    user_dragged_position_ = false;

    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    always_btn_.reset();
    just_once_btn_.reset();
    widget_host_.SetInvalidateCallback(nullptr);
    widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    apps_.clear();
    apps_.shrink_to_fit();
    file_path_.clear();
    file_path_.shrink_to_fit();
    ext_lower_.clear();
    ext_lower_.shrink_to_fit();
    header_title_text_.clear();
    header_title_text_.shrink_to_fit();

    surface_.Shutdown();
    if (!browse_modal_open_) {
        Destroy();
    }
    backdrop_active_ = false;
}

bool OpenWithDialogWindow::EnsureWindowAndSurface(
    const RectI& initial_bounds_px,
    uint32_t initial_dpi) {
    if (IsValid() && surface_.IsValid() && root_widget_ != nullptr) {
        return true;
    }

    const uint32_t fallback_dpi = (initial_dpi > 0) ? initial_dpi : kDefaultSystemDpi;

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kOpenWithDialogWindowClassName;
        params.window_name = TrZhEnC(L"打开方式", L"Open with");
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        params.bounds = !initial_bounds_px.IsEmpty()
                            ? initial_bounds_px
                            : RectI::FromXYWH(
                                  0,
                                  0,
                                  DipToPhysical(kDialogWidthDip, fallback_dpi),
                                  DipToPhysical(kDialogHeightDip, fallback_dpi));

        if (!Create(params)) {
            return false;
        }
        (void)SetCornerPreference(WindowCornerMode::Round);
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        const uint32_t surf_dpi = (initial_dpi > 0) ? initial_dpi : GetDpi();
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                surf_dpi)) {
            Destroy();
            return false;
        }
    }

    widget_host_.BindWindowAndSurface(
        GetHwnd(),
        &surface_,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    widget_host_.SetDpi(surface_.GetDpi());

    widget_host_.SetInvalidateCallback([this](const RectF&) {
        if (IsValid() && is_flyout_visible_) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });

    if (!root_widget_) {
        BuildWidgetTree();
    }
    RefreshThemeAndMaterial();

    return true;
}

void OpenWithDialogWindow::ReleaseIdleWindowAndWidgets() noexcept {
    if (is_flyout_visible_ || is_opening_ || browse_modal_open_ ||
        is_dragging_window_ || in_paint_) {
        return;
    }

    DisarmActivityWatchTimer();
    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    always_btn_.reset();
    just_once_btn_.reset();
    widget_host_.SetInvalidateCallback(nullptr);
    widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    surface_.Shutdown();
    Destroy();
    backdrop_active_ = false;

    if (ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestIdleMemoryTrimEvent{});
    }
}

void OpenWithDialogWindow::BuildWidgetTree() {
    root_widget_ = std::make_shared<OpenWithCardWidget>(this);

    always_btn_ = std::make_shared<ui::ButtonControl>(
        TrZhEnC(L"总是", L"Always"),
        ui::ButtonVisualStyle::Accent);
    always_btn_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    always_btn_->SetTextFormatRole(TextFormatRole::Body);
    always_btn_->SetCornerRadius(6.0f);
    always_btn_->SetPadding(ThicknessF{12.0f, 4.0f});
    always_btn_->MutableLayoutConstraint().min_height_dip = kFooterButtonHeightDip;
    always_btn_->MutableLayoutConstraint().preferred_height_dip = kFooterButtonHeightDip;
    always_btn_->SetFocusable(true, 1);
    always_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent&) {
        ExecuteSelectedApp(/*set_always=*/true);
    });

    just_once_btn_ = std::make_shared<ui::ButtonControl>(
        TrZhEnC(L"仅一次", L"Just once"),
        ui::ButtonVisualStyle::Standard);
    just_once_btn_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    just_once_btn_->SetTextFormatRole(TextFormatRole::Body);
    just_once_btn_->SetCornerRadius(6.0f);
    just_once_btn_->SetPadding(ThicknessF{12.0f, 4.0f});
    just_once_btn_->MutableLayoutConstraint().min_height_dip = kFooterButtonHeightDip;
    just_once_btn_->MutableLayoutConstraint().preferred_height_dip = kFooterButtonHeightDip;
    just_once_btn_->SetFocusable(true, 2);
    just_once_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent&) {
        ExecuteSelectedApp(/*set_always=*/false);
    });

    root_widget_->AddChild(always_btn_);
    root_widget_->AddChild(just_once_btn_);

    widget_host_.SetRootWidget(root_widget_);
    widget_host_.UpdateLayout(surface_.GetSizeDip());
    UpdateLocalizedStrings();
    UpdateControlsState();
}

bool OpenWithDialogWindow::IsEnglishUi() const noexcept {
    return I18n::IsEnglish();
}

std::wstring OpenWithDialogWindow::BuildHeaderTitleText() const {
    const bool is_en = IsEnglishUi();
    if (!ext_lower_.empty()) {
        if (is_en) {
            return L"Select an app to open this " + ext_lower_ + L" file";
        }
        return std::wstring(ZhUi(L"选择一个应用以打开此 ")) + ext_lower_ + std::wstring(ZhUi(L" 文件"));
    }

    std::wstring filename = ExtractDisplayFileName(file_path_);
    if (filename.empty()) {
        filename = TrZhEnC(L"文件", L"file");
    }
    if (is_en) {
        return L"Select an app to open \"" + filename + L"\"";
    }
    return std::wstring(ZhUi(L"选择一个应用以打开此\u201C")) + filename + std::wstring(ZhUi(L"\u201D文件"));
}

void OpenWithDialogWindow::UpdateLocalizedStrings() {
    header_title_text_ = BuildHeaderTitleText();

    if (IsValid()) {
        ::SetWindowTextW(GetHwnd(), TrZhEnC(L"打开方式", L"Open with"));
    }
    if (always_btn_) {
        always_btn_->SetText(TrZhEnC(L"总是", L"Always"));
    }
    if (just_once_btn_) {
        just_once_btn_->SetText(TrZhEnC(L"仅一次", L"Just once"));
    }
}

void OpenWithDialogWindow::UpdateControlsState() {
    const bool valid_app_selected =
        (selected_index_ >= 0) && (static_cast<size_t>(selected_index_) < apps_.size());
    const bool has_extension = !ext_lower_.empty();

    const bool can_always = valid_app_selected && has_extension;
    const bool can_just_once = valid_app_selected;

    if (always_btn_) {
        always_btn_->SetVisualStyle(
            can_always ? ui::ButtonVisualStyle::Accent : ui::ButtonVisualStyle::Standard);
        always_btn_->SetEnabled(can_always);
        always_btn_->SetOpacity(can_always ? 1.0f : 0.45f);
    }
    if (just_once_btn_) {
        just_once_btn_->SetVisualStyle(
            (!has_extension && can_just_once)
                ? ui::ButtonVisualStyle::Accent
                : ui::ButtonVisualStyle::Standard);
        just_once_btn_->SetEnabled(can_just_once);
        just_once_btn_->SetOpacity(can_just_once ? 1.0f : 0.45f);
    }
}

uint32_t OpenWithDialogWindow::ComputeIconPixelSize(uint32_t dpi) noexcept {
    const uint32_t safe_dpi = (dpi >= 96) ? dpi : kDefaultSystemDpi;
    return static_cast<uint32_t>(std::clamp(DipToPhysical(kAppIconSizeDip, safe_dpi), 16, 256));
}

void OpenWithDialogWindow::RebuildAppIconsForCurrentDpi() {
    if (apps_.empty()) {
        return;
    }
    const uint32_t icon_px = ComputeIconPixelSize(GetDpi());
    for (auto& entry : apps_) {
        entry.bitmap_icon.Reset();
        if (ctx_.renderEngine != nullptr) {
            entry.bitmap_icon = shell_view::OpenWithManager::ExtractAppBitmapIcon(
                ctx_.renderEngine,
                entry,
                icon_px);
        }
    }
}

HMONITOR OpenWithDialogWindow::ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept {
    if (preferred_monitor != nullptr) {
        if (ctx_.workAreaMgr != nullptr && ctx_.workAreaMgr->FindMonitor(preferred_monitor) != nullptr) {
            return preferred_monitor;
        }
        MONITORINFO mi{sizeof(mi)};
        if (::GetMonitorInfoW(preferred_monitor, &mi) != FALSE) {
            return preferred_monitor;
        }
    }

    POINT pt{};
    if (::GetCursorPos(&pt) != FALSE) {
        if (ctx_.workAreaMgr != nullptr) {
            if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitorFromPoint(PointI{pt.x, pt.y})) {
                if (mon->handle != nullptr) {
                    return mon->handle;
                }
            }
        }
        const HMONITOR cursor_mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        if (cursor_mon != nullptr) {
            return cursor_mon;
        }
    }

    if (ctx_.workAreaMgr != nullptr) {
        if (const MonitorInfo* primary = ctx_.workAreaMgr->GetPrimaryMonitor()) {
            if (primary->handle != nullptr) {
                return primary->handle;
            }
        }
    }

    const POINT origin{0, 0};
    return ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

RectI OpenWithDialogWindow::ComputeCenteredDialogBounds(
    HMONITOR target_monitor,
    uint32_t& out_dpi) const noexcept {
    out_dpi = GetDpiForMonitorSafe(target_monitor);

    RectI work_rect{};
    bool have_work_rect = false;

    if (ctx_.workAreaMgr != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            work_rect = mon->work_area_rect;
            out_dpi = mon->dpi;
            have_work_rect = !work_rect.IsEmpty();
        }
    }
    if (!have_work_rect && target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            work_rect = FromWin32Rect(mi.rcWork);
            have_work_rect = !work_rect.IsEmpty();
        }
    }
    if (!have_work_rect) {
        RECT spi_rc{};
        if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &spi_rc, 0) != FALSE) {
            work_rect = FromWin32Rect(spi_rc);
        } else {
            work_rect = RectI{0, 0, 1920, 1032};
        }
    }

    const int32_t margin_px = DipToPhysical(kWorkAreaMarginDip, out_dpi);
    const int32_t desired_w_px = DipToPhysical(kDialogWidthDip, out_dpi);
    const int32_t desired_h_px = DipToPhysical(kDialogHeightDip, out_dpi);
    const int32_t min_w_px = DipToPhysical(kMinDialogWidthDip, out_dpi);
    const int32_t min_h_px = DipToPhysical(kMinDialogHeightDip, out_dpi);

    const int32_t avail_w = (std::max)(min_w_px, work_rect.Width() - margin_px * 2);
    const int32_t avail_h = (std::max)(min_h_px, work_rect.Height() - margin_px * 2);

    const int32_t width_px =
        (std::min)(work_rect.Width(), std::clamp(desired_w_px, min_w_px, avail_w));
    const int32_t height_px =
        (std::min)(work_rect.Height(), std::clamp(desired_h_px, min_h_px, avail_h));

    const int32_t left_px = work_rect.left + (work_rect.Width() - width_px) / 2;
    const int32_t top_px = work_rect.top + (work_rect.Height() - height_px) / 2;

    return RectI::FromXYWH(left_px, top_px, width_px, height_px);
}

void OpenWithDialogWindow::ApplyWindowGeometryForCurrentState() {
    if (!IsValid() || !surface_.IsValid()) {
        return;
    }

    uint32_t target_dpi = GetDpi();
    const RectI bounds_px = ComputeCenteredDialogBounds(active_monitor_, target_dpi);
    target_bounds_px_ = bounds_px;

    is_applying_geometry_ = true;
    SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
    is_applying_geometry_ = false;
    if (surface_.IsSuspended() ||
        surface_.GetSizePx() != bounds_px.Size() ||
        surface_.GetDpi() != target_dpi) {
        const uint32_t old_dpi = surface_.GetDpi();
        surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
        if (old_dpi != target_dpi && is_flyout_visible_) {
            RebuildAppIconsForCurrentDpi();
        }
    }

    widget_host_.UpdateLayout(surface_.GetSizeDip());
    if (root_widget_) {
        root_widget_->ClampScrollOffset();
        root_widget_->ArrangeControls();
        root_widget_->Invalidate();
    }
    surface_.Invalidate();
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void OpenWithDialogWindow::ArmActivityWatchTimer() noexcept {
    if (!watch_timer_armed_ && IsValid() && is_flyout_visible_) {
        if (::SetTimer(GetHwnd(), kActivityWatchTimerId, kActivityWatchIntervalMs, nullptr) != 0) {
            watch_timer_armed_ = true;
        }
    }
}

void OpenWithDialogWindow::DisarmActivityWatchTimer() noexcept {
    if (watch_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kActivityWatchTimerId);
    }
    watch_timer_armed_ = false;
}

void OpenWithDialogWindow::ShowForFile(
    const std::wstring& file_path,
    HMONITOR preferred_monitor) {
    const std::wstring cleaned_path = UnquoteFilePath(file_path);
    if (cleaned_path.empty()) {
        return;
    }

    if (browse_modal_open_) {
        (void)ForceActivateWindow();
        return;
    }

    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    is_dragging_window_ = false;
    user_dragged_position_ = false;

    active_monitor_ = ResolveTargetMonitor(preferred_monitor);
    uint32_t target_dpi = kDefaultSystemDpi;
    const RectI bounds_px = ComputeCenteredDialogBounds(active_monitor_, target_dpi);
    target_bounds_px_ = bounds_px;

    if (!EnsureWindowAndSurface(bounds_px, target_dpi)) {
        return;
    }

    file_path_ = cleaned_path;
    ext_lower_ = shell_view::OpenWithManager::ExtractLowerExtension(file_path_);

    const uint32_t icon_px = ComputeIconPixelSize(target_dpi);
    apps_ = shell_view::OpenWithManager::EnumerateAppsForFile(
        file_path_,
        ctx_.renderEngine,
        icon_px);

    // Pre-select index 0 (current default or top recommended app) when apps exist;
    // otherwise select the "Choose an app on your PC" row (index 0 when apps_ is empty).
    selected_index_ = 0;

    UpdateLocalizedStrings();
    UpdateControlsState();

    is_applying_geometry_ = true;
    SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    is_applying_geometry_ = false;

    if (surface_.IsSuspended() ||
        surface_.GetSizePx() != bounds_px.Size() ||
        surface_.GetDpi() != target_dpi) {
        if (!surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi)) {
            return;
        }
    }
    widget_host_.SetDpi(target_dpi);
    widget_host_.UpdateLayout(surface_.GetSizeDip());

    if (root_widget_) {
        root_widget_->ResetInteractionState(true);
        root_widget_->RebuildVisualRowsLayout();
        root_widget_->ArrangeControls();
        root_widget_->Invalidate();
    }

    RefreshThemeAndMaterial();

    struct ScopedOpeningGuard {
        bool& flag;
        explicit ScopedOpeningGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedOpeningGuard() noexcept { flag = false; }
    } opening_guard(is_opening_);

    last_open_tick_ms_ = ::GetTickCount64();
    outside_mouse_was_down_ =
        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
    is_flyout_visible_ = true;
    widget_host_.SetFocusedWidget(nullptr);

    Show(SW_SHOW);
    (void)ForceActivateWindow();

    surface_.Invalidate();
    widget_host_.RenderToSurface();
    ArmActivityWatchTimer();

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true, active_monitor_);
    }
}

void OpenWithDialogWindow::HideFlyout(
    bool notify_bus,
    bool preserve_foreground_for_launch,
    bool hide_without_activate) {
    DisarmActivityWatchTimer();

    if (!is_flyout_visible_) {
        TrimResources();
        return;
    }

    const bool owned_foreground = IsValid() && (::GetForegroundWindow() == GetHwnd());

    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    is_flyout_visible_ = false;
    is_dragging_window_ = false;
    user_dragged_position_ = false;
    outside_mouse_was_down_ = false;

    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    if (root_widget_) {
        root_widget_->ResetInteractionState(true);
    }

    if (IsValid()) {
        if (preserve_foreground_for_launch && owned_foreground) {
            const HWND shell_wnd = ::GetShellWindow();
            if (shell_wnd != nullptr && shell_wnd != GetHwnd() &&
                ::IsWindow(shell_wnd) != FALSE && ::IsWindowVisible(shell_wnd) != FALSE) {
                DWORD shell_pid = 0;
                (void)::GetWindowThreadProcessId(shell_wnd, &shell_pid);
                if (shell_pid == ::GetCurrentProcessId()) {
                    (void)::SetForegroundWindow(shell_wnd);
                }
            }
        }
        if (hide_without_activate) {
            HideNoActivate();
        } else {
            Hide();
        }
        if (preserve_foreground_for_launch) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
        }
    }
    TrimResources();

    if (notify_bus && visibility_changed_cb_) {
        visibility_changed_cb_(false, active_monitor_);
    }
}

void OpenWithDialogWindow::RefreshThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ =
            ctx_.themeManager->ApplyWindowMaterial(GetHwnd(), core::ShellSurfaceKind::Flyout, true);
    } else {
        (void)SetCornerPreference(WindowCornerMode::Round);
    }

    UpdateLocalizedStrings();
    UpdateControlsState();

    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void OpenWithDialogWindow::OnDeviceLostRecovered() {
    for (auto& app : apps_) {
        app.bitmap_icon.Reset();
    }

    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        if (is_flyout_visible_) {
            RebuildAppIconsForCurrentDpi();
        }
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void OpenWithDialogWindow::RepositionOnActiveMonitor() {
    if (!is_flyout_visible_ || !IsValid() || is_dragging_window_) {
        return;
    }

    if (user_dragged_position_) {
        const RectI cur_bounds = GetWindowBounds();
        const RECT win_rc = ToWin32Rect(cur_bounds);
        const HMONITOR drag_mon = ::MonitorFromRect(&win_rc, MONITOR_DEFAULTTONULL);
        if (drag_mon != nullptr) {
            RectI work_rect{};
            uint32_t mon_dpi = GetDpiForMonitorSafe(drag_mon);
            if (ctx_.workAreaMgr != nullptr) {
                if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(drag_mon)) {
                    work_rect = mon->work_area_rect;
                    mon_dpi = mon->dpi;
                }
            }
            if (work_rect.IsEmpty()) {
                MONITORINFO mi{sizeof(mi)};
                if (::GetMonitorInfoW(drag_mon, &mi) != FALSE) {
                    work_rect = FromWin32Rect(mi.rcWork);
                }
            }

            if (!work_rect.IsEmpty() && mon_dpi == GetDpi()) {
                const int32_t w = cur_bounds.Width();
                const int32_t h = cur_bounds.Height();
                const int32_t header_px = DipToPx(kHeaderHeightDip);
                const int32_t min_visible_x = DipToPx(64.0f);
                const int32_t clamped_left = std::clamp(
                    cur_bounds.left,
                    work_rect.left - w + min_visible_x,
                    (std::max)(work_rect.left - w + min_visible_x, work_rect.right - min_visible_x));
                const int32_t clamped_top = std::clamp(
                    cur_bounds.top,
                    work_rect.top,
                    (std::max)(work_rect.top, work_rect.bottom - header_px));

                active_monitor_ = drag_mon;
                const RectI adjusted = RectI::FromXYWH(clamped_left, clamped_top, w, h);
                target_bounds_px_ = adjusted;
                if (adjusted != cur_bounds) {
                    SetBounds(
                        adjusted,
                        SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
                }
                return;
            }
        }
        user_dragged_position_ = false;
    }

    active_monitor_ = ResolveTargetMonitor(active_monitor_);
    ApplyWindowGeometryForCurrentState();
}

void OpenWithDialogWindow::TrimResources() {
    if (!is_flyout_visible_ && !is_opening_ && !browse_modal_open_) {
        DisarmActivityWatchTimer();
        widget_host_.SuspendAnimationTimer();
        apps_.clear();
        apps_.shrink_to_fit();
        file_path_.clear();
        file_path_.shrink_to_fit();
        ext_lower_.clear();
        ext_lower_.shrink_to_fit();
        header_title_text_.clear();
        header_title_text_.shrink_to_fit();
        selected_index_ = -1;
        if (root_widget_) {
            root_widget_->ResetInteractionState(true);
            root_widget_->ClearVisualRows();
        }
        if (!in_paint_) {
            surface_.SuspendSurfaceResources();
            if (ctx_.renderEngine != nullptr) {
                ctx_.renderEngine->TrimDxgiDevice();
            }
        }

        if ((IsValid() || root_widget_ != nullptr || surface_.IsValid()) &&
            ctx_.eventBus != nullptr && alive_token_) {
            if (lifecycle_seq_ == 0) {
                ++lifecycle_seq_;
            }
            if (pending_teardown_seq_ != lifecycle_seq_) {
                const uint64_t expected_seq = lifecycle_seq_;
                pending_teardown_seq_ = expected_seq;
                ctx_.eventBus->PostCallbackToMainThread(
                    [this, alive = alive_token_, expected_seq]() noexcept {
                        if (alive && alive->alive.load(std::memory_order_acquire) &&
                            expected_seq == lifecycle_seq_) {
                            ReleaseIdleWindowAndWidgets();
                        }
                    });
            }
        }
    }
}

void OpenWithDialogWindow::SelectRowIndex(int32_t index, bool ensure_visible) {
    const int32_t max_selectable = static_cast<int32_t>(apps_.size());
    const int32_t clamped = std::clamp(index, 0, max_selectable);

    if (selected_index_ != clamped) {
        selected_index_ = clamped;
        UpdateControlsState();
        if (root_widget_) {
            root_widget_->InvalidateLocalRect(root_widget_->GetListViewportLocal());
        }
    }

    if (ensure_visible && root_widget_) {
        root_widget_->ScrollSelectableIntoView(static_cast<size_t>(clamped));
    }

    if (is_flyout_visible_ && surface_.HasDirtyRegion()) {
        widget_host_.RenderToSurface();
    }
}

void OpenWithDialogWindow::NavigateSelectionByDelta(int32_t delta) {
    if (delta == 0) {
        return;
    }
    const int32_t max_selectable = static_cast<int32_t>(apps_.size());
    int32_t base = selected_index_;
    if (base < 0) {
        base = (delta > 0) ? 0 : max_selectable;
    } else {
        base = std::clamp(base + delta, 0, max_selectable);
    }
    widget_host_.SetFocusedWidget(nullptr);
    SelectRowIndex(base, true);
}

void OpenWithDialogWindow::ExecuteSelectedApp(bool set_always) {
    if (browse_modal_open_ || file_path_.empty()) {
        return;
    }
    if (selected_index_ < 0 || static_cast<size_t>(selected_index_) >= apps_.size()) {
        return;
    }
    if (set_always && ext_lower_.empty()) {
        return;
    }

    // Copy target file and chosen app entry BEFORE HideFlyout() trims state.
    const std::wstring target_file = file_path_;
    const shell_view::OpenWithAppEntry chosen_entry = apps_[static_cast<size_t>(selected_index_)];

    HideFlyout(true, true);

    shell_view::OpenWithManager::InvokeAppForFile(
        target_file,
        chosen_entry,
        set_always,
        ctx_.threadPool,
        ctx_.eventBus,
        ctx_.iconPipeline);
}

void OpenWithDialogWindow::ApplyBrowsedExecutablePath(const std::wstring& chosen_path) {
    const std::wstring clean_exe = UnquoteFilePath(chosen_path);
    if (clean_exe.empty()) {
        return;
    }

    const uint32_t icon_px = ComputeIconPixelSize(GetDpi());
    std::optional<shell_view::OpenWithAppEntry> created =
        shell_view::OpenWithManager::CreateEntryFromExecutablePath(
            clean_exe,
            ctx_.renderEngine,
            icon_px);
    if (!created.has_value()) {
        return;
    }

    // Check if an existing entry in apps_ already matches by id_key or executable path
    std::optional<size_t> matched_idx;
    for (size_t i = 0; i < apps_.size(); ++i) {
        if ((!created->id_key.empty() && EqualsOrdinalIgnoreCase(apps_[i].id_key, created->id_key)) ||
            (!created->exe_or_internal_name.empty() &&
             EqualsOrdinalIgnoreCase(apps_[i].exe_or_internal_name, created->exe_or_internal_name))) {
            matched_idx = i;
            break;
        }
    }

    size_t target_idx = 0;
    if (matched_idx.has_value()) {
        target_idx = *matched_idx;
        if (apps_[target_idx].bitmap_icon == nullptr && created->bitmap_icon != nullptr) {
            apps_[target_idx].bitmap_icon = std::move(created->bitmap_icon);
        }
    } else {
        created->is_recommended = true;
        size_t insert_pos = 0;
        while (insert_pos < apps_.size() && apps_[insert_pos].is_recommended) {
            ++insert_pos;
        }
        apps_.insert(
            apps_.begin() + static_cast<std::ptrdiff_t>(insert_pos),
            std::move(*created));
        target_idx = insert_pos;
    }

    selected_index_ = static_cast<int32_t>(target_idx);
    UpdateControlsState();

    if (root_widget_) {
        root_widget_->RebuildVisualRowsLayout();
        root_widget_->ScrollSelectableIntoView(target_idx);
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void OpenWithDialogWindow::OnBrowsePcClicked() {
    if (browse_modal_open_ || !IsValid()) {
        return;
    }

    browse_modal_open_ = true;

    std::wstring initial_dir = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles%");
    std::wstring dlg_title = TrZhEnC(L"在电脑上选择应用", L"Choose an app on your PC");
    std::wstring app_filter =
        TrZhEnC(L"应用程序 (*.exe;*.bat;*.cmd)", L"Applications (*.exe;*.bat;*.cmd)");
    std::wstring all_filter =
        TrZhEnC(L"所有文件 (*.*)", L"All Files (*.*)");
    const HWND owner_hwnd = GetHwnd();

    if (ctx_.threadPool != nullptr && ctx_.threadPool->IsRunning() && ctx_.eventBus != nullptr) {
        ctx_.threadPool->SubmitSta([this,
                                    alive = alive_token_,
                                    bus = ctx_.eventBus,
                                    owner_hwnd,
                                    initial_dir = std::move(initial_dir),
                                    dlg_title = std::move(dlg_title),
                                    app_filter = std::move(app_filter),
                                    all_filter = std::move(all_filter)]() {
            if (!alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }

            std::optional<std::wstring> selected_file = RunModalFileOpenDialogForApp(
                owner_hwnd,
                initial_dir,
                dlg_title,
                app_filter,
                all_filter);

            bus->PostCallbackToMainThread(
                [this, alive, selected_file = std::move(selected_file)]() mutable {
                    if (!alive->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    browse_modal_open_ = false;
                    if (!is_flyout_visible_ || !IsValid()) {
                        TrimResources();
                        return;
                    }

                    last_open_tick_ms_ = ::GetTickCount64();
                    outside_mouse_was_down_ =
                        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    (void)ForceActivateWindow();
                    ::SetForegroundWindow(GetHwnd());
                    ArmActivityWatchTimer();

                    if (selected_file.has_value() && !selected_file->empty()) {
                        ApplyBrowsedExecutablePath(*selected_file);
                    } else {
                        surface_.Invalidate();
                        widget_host_.RenderToSurface();
                    }
                });
        });
        return;
    }

    // Synchronous STA fallback when ThreadPool/EventBus is unavailable
    const HRESULT hr_co = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::optional<std::wstring> selected_file = RunModalFileOpenDialogForApp(
        owner_hwnd,
        initial_dir,
        dlg_title,
        app_filter,
        all_filter);
    if (SUCCEEDED(hr_co)) {
        ::CoUninitialize();
    }

    browse_modal_open_ = false;
    if (!is_flyout_visible_ || !IsValid()) {
        TrimResources();
        return;
    }

    last_open_tick_ms_ = ::GetTickCount64();
    outside_mouse_was_down_ =
        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    (void)ForceActivateWindow();
    ::SetForegroundWindow(GetHwnd());
    ArmActivityWatchTimer();

    if (selected_file.has_value() && !selected_file->empty()) {
        ApplyBrowsedExecutablePath(*selected_file);
    } else {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

// ============================================================================
// Win32 Message Handling & DPI / Paint Overrides
// ============================================================================

std::optional<LRESULT> OpenWithDialogWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (is_flyout_visible_ && !browse_modal_open_ &&
                widget_host_.GetCapturedWidget() == nullptr && IsValid()) {
                POINT pt_client{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                if (::ScreenToClient(GetHwnd(), &pt_client) != FALSE) {
                    const SizeI client_px = GetClientSizePx();
                    const uint32_t hit_dpi = surface_.IsValid() ? surface_.GetDpi() : GetDpi();
                    const int32_t header_px = DipToPhysical(kHeaderHeightDip, hit_dpi);
                    if (pt_client.x >= 0 && pt_client.x < client_px.width &&
                        pt_client.y >= 0 && pt_client.y < header_px) {
                        return HTCAPTION;
                    }
                }
            }
            break;
        }

        case WM_NCLBUTTONDOWN: {
            if (wparam == HTCAPTION) {
                outside_mouse_was_down_ = true;
            }
            break;
        }

        case WM_NCLBUTTONDBLCLK:
        case WM_NCRBUTTONDOWN:
        case WM_NCRBUTTONUP: {
            if (wparam == HTCAPTION) {
                return 0;
            }
            break;
        }

        case WM_ENTERSIZEMOVE: {
            is_dragging_window_ = true;
            outside_mouse_was_down_ = true;
            return 0;
        }

        case WM_EXITSIZEMOVE: {
            is_dragging_window_ = false;
            outside_mouse_was_down_ =
                ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
            if (IsValid()) {
                user_dragged_position_ = true;
                target_bounds_px_ = GetWindowBounds();
                active_monitor_ = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
                if (is_flyout_visible_ && !browse_modal_open_ &&
                    ::GetForegroundWindow() != GetHwnd()) {
                    HideFlyout(true);
                }
            }
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wparam) == WA_INACTIVE) {
                if (is_opening_ || browse_modal_open_ || is_dragging_window_) {
                    return 0;
                }
                if (is_flyout_visible_) {
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < 160ULL);
                    const bool any_btn_down =
                        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                    POINT pt{};
                    ::GetCursorPos(&pt);
                    const bool in_self = GetWindowBounds().Contains(PointI{pt.x, pt.y});
                    if (in_open_grace && (!any_btn_down || in_self)) {
                        return 0;
                    }
                    HideFlyout(true, false, true);
                    return 0;
                }
            } else if (is_flyout_visible_) {
                ArmActivityWatchTimer();
                if (surface_.HasDirtyRegion()) {
                    widget_host_.RenderToSurface();
                }
            }
            break;
        }

        case WM_TIMER: {
            if (wparam == kActivityWatchTimerId) {
                if (!is_flyout_visible_ || !IsValid()) {
                    DisarmActivityWatchTimer();
                    return 0;
                }
                if (!is_opening_ && !browse_modal_open_ && !is_dragging_window_) {
                    const bool mouse_down =
                        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                    const bool new_press_edge = mouse_down && !outside_mouse_was_down_;
                    outside_mouse_was_down_ = mouse_down;

                    if (new_press_edge) {
                        POINT pt{};
                        ::GetCursorPos(&pt);
                        if (!GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
                            HideFlyout(true);
                            return 0;
                        }
                    }

                    const uint64_t now_ms = ::GetTickCount64();
                    if (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                        (now_ms - last_open_tick_ms_) >= 250ULL &&
                        ::GetForegroundWindow() != GetHwnd()) {
                        HideFlyout(true);
                        return 0;
                    }
                }
                return 0;
            }
            break;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            if (!is_flyout_visible_ || browse_modal_open_ || wparam == VK_PROCESSKEY) {
                break;
            }

            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;

            if (wparam == VK_ESCAPE) {
                HideFlyout(true);
                return 0;
            }

            if (wparam == VK_RETURN && !alt) {
                Widget* focused = widget_host_.GetFocusedWidget();
                if (focused == always_btn_.get()) {
                    if (always_btn_ && always_btn_->IsEnabled()) {
                        ExecuteSelectedApp(/*set_always=*/true);
                    }
                    return 0;
                }

                if (selected_index_ >= 0 && static_cast<size_t>(selected_index_) < apps_.size()) {
                    ExecuteSelectedApp(/*set_always=*/false);
                } else if (selected_index_ == static_cast<int32_t>(apps_.size())) {
                    OnBrowsePcClicked();
                }
                return 0;
            }

            if (!ctrl && !shift && !alt) {
                if (wparam == VK_UP) {
                    NavigateSelectionByDelta(-1);
                    return 0;
                }
                if (wparam == VK_DOWN) {
                    NavigateSelectionByDelta(+1);
                    return 0;
                }
                if (wparam == VK_HOME) {
                    widget_host_.SetFocusedWidget(nullptr);
                    SelectRowIndex(0, true);
                    return 0;
                }
                if (wparam == VK_END) {
                    widget_host_.SetFocusedWidget(nullptr);
                    SelectRowIndex(static_cast<int32_t>(apps_.size()), true);
                    return 0;
                }
                if (wparam == VK_PRIOR && root_widget_) {
                    NavigateSelectionByDelta(-root_widget_->GetViewportPageStepCount());
                    return 0;
                }
                if (wparam == VK_NEXT && root_widget_) {
                    NavigateSelectionByDelta(+root_widget_->GetViewportPageStepCount());
                    return 0;
                }
            }
            break;
        }

        case WM_CLOSE: {
            if (!browse_modal_open_) {
                HideFlyout(true);
            }
            return 0;
        }

        default:
            break;
    }

    if (is_flyout_visible_ || msg == WM_TIMER || msg == WM_SHOWWINDOW ||
        msg == WM_WINDOWPOSCHANGED || msg == WM_DESTROY) {
        if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
            if (is_flyout_visible_ && surface_.HasDirtyRegion()) {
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

void OpenWithDialogWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    if (is_applying_geometry_) {
        widget_host_.SetDpi(new_dpi);
        return;
    }
    Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    target_bounds_px_ = suggested_rect;
    if (surface_.IsValid()) {
        surface_.Resize(suggested_rect.Width(), suggested_rect.Height(), new_dpi);
        widget_host_.SetDpi(new_dpi);
        if (is_flyout_visible_) {
            RebuildAppIconsForCurrentDpi();
        }
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void OpenWithDialogWindow::OnPaint() {
    struct ScopedPaintGuard {
        bool& flag;
        explicit ScopedPaintGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedPaintGuard() noexcept { flag = false; }
    } paint_guard(in_paint_);

    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
