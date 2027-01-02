#include "ui/controls/PopupMenuWindow.h"
#include "os/system/UiAccessClient.h"
#include "ui/LayoutEngine.h"
#include "ui/controls/ScrollBarControl.h"

#include <imm.h>

namespace liteshell::ui {

namespace {

constexpr wchar_t kPopupMenuWindowClass[] = L"LiteShell_PopupMenuWnd";
constexpr wchar_t kPopupSubmenuWindowClass[] = L"LiteShell_PopupSubmenuWnd";
constexpr UINT_PTR kTimerIdOutsideWatch = 0x4D4E5501u; // 'MNU\x01'

thread_local PopupMenuWindow* g_hooked_root_menu = nullptr;
thread_local HHOOK g_thread_keyboard_hook = nullptr;
thread_local HHOOK g_thread_mouse_hook = nullptr;

std::unique_ptr<PopupMenuWindow>& GetSharedInstanceSlot() {
    static std::unique_ptr<PopupMenuWindow> s_shared;
    return s_shared;
}

[[nodiscard]] constexpr int32_t ClampPopupInt(int32_t val, int32_t lo, int32_t hi) noexcept {
    return (hi < lo) ? lo : std::clamp(val, lo, hi);
}

[[nodiscard]] bool IsModifierKey(uint32_t vk) noexcept {
    switch (vk) {
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_CAPITAL:
        case VK_NUMLOCK:
        case VK_SCROLL:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] bool IsNavigationKeyHandledByPopup(uint32_t vk) noexcept {
    switch (vk) {
        case VK_UP:
        case VK_DOWN:
        case VK_LEFT:
        case VK_RIGHT:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_RETURN:
        case VK_SPACE:
        case VK_ESCAPE:
            return true;
        default:
            return false;
    }
}

struct ParsedMenuShortcut {
    uint32_t vk = 0;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool valid = false;
};

[[nodiscard]] std::wstring ToUpperTrimmed(std::wstring_view s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == L' ' || s[start] == L'\t')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t')) {
        --end;
    }
    std::wstring out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        wchar_t ch = s[i];
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
        out.push_back(ch);
    }
    return out;
}

[[nodiscard]] ParsedMenuShortcut ParseShortcutHint(std::wstring_view hint) {
    ParsedMenuShortcut res{};
    if (hint.empty() || hint.front() == L'.') {
        return res;
    }

    size_t pos = 0;
    while (pos <= hint.size()) {
        const size_t plus = hint.find(L'+', pos);
        const std::wstring_view raw_tok =
            (plus == std::wstring_view::npos) ? hint.substr(pos) : hint.substr(pos, plus - pos);
        const std::wstring tok = ToUpperTrimmed(raw_tok);
        if (tok.empty()) {
            return {};
        }

        if (tok == L"CTRL" || tok == L"CONTROL") {
            res.ctrl = true;
        } else if (tok == L"ALT") {
            res.alt = true;
        } else if (tok == L"SHIFT") {
            res.shift = true;
        } else {
            if (res.vk != 0) {
                return {};
            }
            if (tok.size() == 1 && ((tok[0] >= L'A' && tok[0] <= L'Z') || (tok[0] >= L'0' && tok[0] <= L'9'))) {
                res.vk = static_cast<uint32_t>(tok[0]);
            } else if (tok == L"ENTER" || tok == L"RETURN") {
                res.vk = VK_RETURN;
            } else if (tok == L"DEL" || tok == L"DELETE") {
                res.vk = VK_DELETE;
            } else if (tok == L"INS" || tok == L"INSERT") {
                res.vk = VK_INSERT;
            } else if (tok == L"ESC" || tok == L"ESCAPE") {
                res.vk = VK_ESCAPE;
            } else if (tok == L"SPACE") {
                res.vk = VK_SPACE;
            } else if (tok == L"TAB") {
                res.vk = VK_TAB;
            } else if (tok == L"BACKSPACE" || tok == L"BKSP") {
                res.vk = VK_BACK;
            } else if (tok == L"HOME") {
                res.vk = VK_HOME;
            } else if (tok == L"END") {
                res.vk = VK_END;
            } else if (tok == L"PGUP" || tok == L"PAGEUP") {
                res.vk = VK_PRIOR;
            } else if (tok == L"PGDN" || tok == L"PAGEDOWN") {
                res.vk = VK_NEXT;
            } else if (tok.size() >= 2 && tok[0] == L'F') {
                int f_num = 0;
                bool all_digits = true;
                for (size_t i = 1; i < tok.size(); ++i) {
                    if (tok[i] < L'0' || tok[i] > L'9') {
                        all_digits = false;
                        break;
                    }
                    f_num = f_num * 10 + (tok[i] - L'0');
                }
                if (all_digits && f_num >= 1 && f_num <= 24) {
                    res.vk = static_cast<uint32_t>(VK_F1 + (f_num - 1));
                } else {
                    return {};
                }
            } else {
                return {};
            }
        }

        if (plus == std::wstring_view::npos) {
            break;
        }
        pos = plus + 1;
    }

    res.valid = (res.vk != 0);
    return res;
}

[[nodiscard]] bool ShortcutMatchesKey(
    const ParsedMenuShortcut& parsed,
    uint32_t vk,
    bool ctrl,
    bool alt,
    bool shift) noexcept {
    if (!parsed.valid || parsed.vk != vk || parsed.ctrl != ctrl || parsed.alt != alt) {
        return false;
    }
    if (parsed.shift == shift) {
        return true;
    }
    // Standard Windows Explorer behavior: Shift+Del invokes Delete permanently.
    if (parsed.vk == VK_DELETE && !parsed.ctrl && !parsed.alt && !parsed.shift && shift) {
        return true;
    }
    return false;
}

[[nodiscard]] std::function<void()> FindMatchingShortcutInSubtree(
    const std::vector<PopupMenuItem>& items,
    uint32_t vk,
    bool ctrl,
    bool alt,
    bool shift) {
    for (const auto& item : items) {
        if (item.is_separator || !item.is_enabled) {
            continue;
        }
        if (item.submenu_items.empty() && item.on_invoke && !item.shortcut_hint.empty()) {
            const ParsedMenuShortcut parsed = ParseShortcutHint(item.shortcut_hint);
            if (ShortcutMatchesKey(parsed, vk, ctrl, alt, shift)) {
                return item.on_invoke;
            }
        }
    }
    for (const auto& item : items) {
        if (item.is_separator || !item.is_enabled || item.submenu_items.empty()) {
            continue;
        }
        if (auto found = FindMatchingShortcutInSubtree(item.submenu_items, vk, ctrl, alt, shift)) {
            return found;
        }
    }
    return nullptr;
}

} // namespace

// ============================================================================
// PopupMenuWindow::MenuCanvasWidget
// ============================================================================

class PopupMenuWindow::MenuCanvasWidget final : public Widget {
public:
    explicit MenuCanvasWidget(PopupMenuWindow* owner) : owner_(owner) {
        SetId("ui.popup_menu_canvas");
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        const RectF local = GetLocalBounds();
        if (local.IsEmpty()) {
            return;
        }

        const float op = ctx.accumulated_opacity;

        // 0. Translucent frosted-glass card fill (with automatic solid fallback if Opaque)
        float window_corner_radius = kWindowCornerRadiusDip;
        {
            ColorRgba bg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BgElevated);
            if (owner_->services_.theme_manager != nullptr) {
                const auto theme = owner_->services_.theme_manager->GetResolvedTheme();
                window_corner_radius = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
                bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
                    theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, true);
            }
            bg_col.a *= op;
            if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
                const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
                    D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                    window_corner_radius,
                    window_corner_radius);
                ctx.dc->FillRoundedRectangle(bg_rr, bg_br);
            }
        }

        const float px_dip = 1.0f / (std::max)(1.0f, GetDpiScaleFactor(ctx.dpi));
        const float half_px = 0.5f * px_dip;

        const D2D1_RECT_F content_clip = D2D1::RectF(
            1.0f,
            kOuterPaddingDip,
            (std::max)(1.0f, local.Width() - 1.0f),
            (std::max)(kOuterPaddingDip, local.Height() - kOuterPaddingDip));
        core::PushPixelSnappedClip(ctx.dc, content_clip, ctx.scale_factor);

        float caption_size_dip = 12.0f;
        if (auto* cap_fmt = ctx.brushes->GetTextFormat(core::TextFormatRole::Caption)) {
            caption_size_dip = cap_fmt->GetFontSize();
        }
        IDWriteTextFormat* hint_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"",
            caption_size_dip,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_TRAILING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);

        for (size_t i = 0; i < owner_->slots_.size(); ++i) {
            const auto& slot = owner_->slots_[i];
            const PopupMenuItem& item = slot.data;
            const RectF rc = owner_->GetItemVisualRectDip(i);

            if (rc.bottom < kOuterPaddingDip - 2.0f || rc.top > local.Height() - kOuterPaddingDip + 2.0f) {
                continue;
            }

            if (item.is_separator) {
                ColorRgba sep_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
                sep_col.a *= op;
                if (auto* sep_br = ctx.brushes->GetOrCreateSolidBrush(sep_col)) {
                    const float y = LayoutEngine::SnapDipToPixel(rc.Center().y, ctx.dpi) + half_px;
                    const float sep_left = 10.0f;
                    const float sep_right = (std::max)(sep_left, local.Width() - 10.0f);
                    ctx.dc->DrawLine(
                        D2D1::Point2F(sep_left, y),
                        D2D1::Point2F(sep_right, y),
                        sep_br,
                        px_dip);
                }
                continue;
            }

            const bool enabled = item.is_enabled;
            const float alpha_mul = (enabled ? 1.0f : 0.38f) * op;
            const bool has_submenu = item.HasSubmenu();
            const bool submenu_open_here =
                has_submenu && owner_->open_submenu_index_.has_value() &&
                *owner_->open_submenu_index_ == i;
            const bool hovered =
                enabled &&
                ((owner_->hovered_index_.has_value() && *owner_->hovered_index_ == i) ||
                 submenu_open_here);
            const bool pressed =
                enabled && owner_->pressed_index_.has_value() && *owner_->pressed_index_ == i;

            if (hovered || pressed) {
                ColorRgba plate_col{};
                if (item.is_danger) {
                    plate_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Danger);
                    plate_col.a = (pressed ? 0.22f : 0.14f) * op;
                } else {
                    plate_col = ctx.brushes->GetBrushColor(
                        pressed ? core::ThemeBrushRole::PressedOverlay
                                : core::ThemeBrushRole::HoverOverlay);
                    plate_col.a *= op;
                }
                if (auto* plate_br = ctx.brushes->GetOrCreateSolidBrush(plate_col)) {
                    const D2D1_ROUNDED_RECT item_rr = D2D1::RoundedRect(
                        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                        kItemCornerRadiusDip,
                        kItemCornerRadiusDip);
                    ctx.dc->FillRoundedRectangle(item_rr, plate_br);
                }
            }

            const core::ThemeBrushRole base_fg_role =
                (item.is_danger && enabled) ? core::ThemeBrushRole::Danger
                                            : core::ThemeBrushRole::TextPrimary;
            const ColorRgba fg_color =
                ctx.brushes->GetBrushColor(base_fg_role).WithAlpha(
                    ctx.brushes->GetBrushColor(base_fg_role).a * alpha_mul);
            ID2D1Brush* fg_brush = ctx.brushes->GetOrCreateSolidBrush(fg_color);

            // 1. Crisp 16 DIP icon column (only when any item in this menu has an icon or check)
            if (owner_->has_leading_column_) {
                constexpr float kIconBoxDip = 16.0f;
                const RectF icon_col_rc{
                    rc.left + 8.0f,
                    rc.top,
                    rc.left + 8.0f + kIconBoxDip,
                    rc.bottom};
                const RectF glyph_draw_rc = icon_col_rc.Inflate(2.0f, 0.0f);
                ID2D1Bitmap1* bmp = item.bitmap_icon != nullptr ? item.bitmap_icon : item.owned_bitmap_icon.Get();

                if (item.is_checked) {
                    const ColorRgba accent_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentTextFill)
                                                     .WithAlpha(alpha_mul);
                    if (auto* accent_br = ctx.brushes->GetOrCreateSolidBrush(accent_col)) {
                        if (item.is_radio_check) {
                            const PointF center = icon_col_rc.Center();
                            ctx.dc->FillEllipse(
                                D2D1::Ellipse(D2D1::Point2F(center.x, center.y), 3.5f, 3.5f),
                                accent_br);
                        } else {
                            ctx.brushes->DrawIconGlyph(
                                ctx.dc,
                                core::FluentIconGlyph::CheckMark,
                                glyph_draw_rc,
                                accent_br,
                                13.5f);
                        }
                    }
                } else if (bmp != nullptr) {
                    const RectF icon_box_rc = LayoutEngine::SnapRectSizePreservingToPixels(
                        RectF::FromXYWH(
                            icon_col_rc.Center().x - kIconBoxDip * 0.5f,
                            icon_col_rc.Center().y - kIconBoxDip * 0.5f,
                            kIconBoxDip,
                            kIconBoxDip),
                        ctx.dpi);
                    const D2D1_SIZE_U bmp_px = bmp->GetPixelSize();
                    const D2D1_SIZE_F bmp_sz = bmp->GetSize();
                    const bool is_square_bmp = (bmp_px.width == bmp_px.height);
                    const RectF draw_rc = is_square_bmp
                                              ? icon_box_rc
                                              : LayoutEngine::FitBitmapRectInSlot(
                                                    icon_box_rc, bmp_sz.width, bmp_sz.height, AspectFitVerticalAlign::Center, ctx.dpi);
                    const uint32_t dest_w_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
                    const uint32_t dest_h_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
                    const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
                    const D2D1_RECT_F bmp_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
                    ctx.dc->DrawBitmap(
                        bmp,
                        &bmp_rc,
                        alpha_mul,
                        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else if (item.icon != core::FluentIconGlyph::None && fg_brush != nullptr) {
                    const ColorRgba icon_col =
                        item.is_danger
                            ? fg_color
                            : ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextSecondary)
                                  .WithAlpha(ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextSecondary).a * alpha_mul);
                    if (auto* icon_br = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
                        ctx.brushes->DrawIconGlyph(
                            ctx.dc,
                            item.icon,
                            glyph_draw_rc,
                            icon_br,
                            15.0f);
                    }
                }

                if (item.icon_badge_role.has_value() && !item.is_checked &&
                    (bmp != nullptr || item.icon != core::FluentIconGlyph::None)) {
                    const ColorRgba badge_base = ctx.brushes->GetBrushColor(*item.icon_badge_role);
                    const ColorRgba badge_col = badge_base.WithAlpha(badge_base.a * alpha_mul);
                    if (auto* badge_br = ctx.brushes->GetOrCreateSolidBrush(badge_col)) {
                        const D2D1_ELLIPSE dot = D2D1::Ellipse(
                            D2D1::Point2F(icon_col_rc.right - 0.5f, icon_col_rc.Center().y - 6.5f),
                            3.0f,
                            3.0f);
                        ctx.dc->FillEllipse(dot, badge_br);
                    }
                }
            }

            // 2. Right column measurement & draw: Submenu chevron OR subtle 12 DIP TextSecondary shortcut hint
            const ColorRgba sec_base = ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextSecondary);
            const ColorRgba sec_col = sec_base.WithAlpha(sec_base.a * alpha_mul);
            float right_reserve = 10.0f;

            if (has_submenu) {
                right_reserve = 28.0f;
                if (auto* chev_br = ctx.brushes->GetOrCreateSolidBrush(sec_col)) {
                    const RectF chev_rc{rc.right - 24.0f, rc.top, rc.right - 8.0f, rc.bottom};
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        core::FluentIconGlyph::ChevronRight,
                        chev_rc,
                        chev_br,
                        11.0f);
                }
            } else if (!item.shortcut_hint.empty()) {
                const float max_hint_w = (std::max)(48.0f, (std::min)(116.0f, rc.Width() * 0.48f));
                const RectF hint_rc{rc.right - 10.0f - max_hint_w, rc.top, rc.right - 10.0f, rc.bottom};
                if (hint_fmt != nullptr) {
                    if (auto hint_layout = ctx.brushes->GetOrCreateTextLayout(
                            item.shortcut_hint,
                            hint_fmt,
                            hint_rc.Width(),
                            hint_rc.Height(),
                            false)) {
                        DWRITE_TEXT_METRICS htm{};
                        if (SUCCEEDED(hint_layout->GetMetrics(&htm))) {
                            right_reserve = std::ceil(htm.widthIncludingTrailingWhitespace) + 22.0f;
                        } else {
                            right_reserve = 78.0f;
                        }
                        if (auto* sec_br = ctx.brushes->GetOrCreateSolidBrush(sec_col)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(hint_rc.left, hint_rc.top),
                                hint_layout.Get(),
                                sec_br);
                        }
                    } else {
                        right_reserve = 78.0f;
                    }
                } else {
                    right_reserve = 78.0f;
                }
            }

            // 3. Label column
            const float text_left = rc.left + (owner_->has_leading_column_ ? 32.0f : 10.0f);
            const float text_right = rc.right - right_reserve;
            if (text_right > text_left && fg_brush != nullptr && !item.label.empty()) {
                const core::TextFormatRole fmt_role =
                    item.is_default ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body;
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(
                        item.label,
                        fmt_role,
                        text_right - text_left,
                        rc.Height(),
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_left, rc.top),
                        layout.Get(),
                        fg_brush,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        ctx.dc->PopAxisAlignedClip();

        // Unified Modern Scrollbar when content exceeds monitor work-area height
        if (HasScrollbar()) {
            scrollbar_.Paint(
                ctx,
                GetScrollbarTrackRect(),
                owner_->total_content_height_dip_,
                owner_->viewport_height_dip_,
                owner_->scroll_offset_y_dip_,
                local.Width(),
                2.0f,
                18.0f);
        }

        // Outer subtle 1px rounded border (matches resolved theme corner radius)
        ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                D2D1::RectF(
                    half_px,
                    half_px,
                    (std::max)(half_px, local.Width() - half_px),
                    (std::max)(half_px, local.Height() - half_px)),
                window_corner_radius,
                window_corner_radius);
            ctx.dc->DrawRoundedRectangle(outer_rr, border_br, px_dip);
        }
    }

    void ResetScrollbar() noexcept {
        scrollbar_.Reset();
    }

    [[nodiscard]] bool HasScrollbar() const noexcept {
        return owner_ != nullptr && owner_->max_scroll_y_dip_ > 0.5f &&
               owner_->total_content_height_dip_ > 1.0f;
    }

    [[nodiscard]] RectF GetScrollbarTrackRect() const noexcept {
        const RectF local = GetLocalBounds();
        return InlineVerticalScrollbar::MakeRightTrackRect(
            local.Width(),
            kOuterPaddingDip + 2.0f,
            local.Height() - kOuterPaddingDip - 2.0f,
            10.0f);
    }

    [[nodiscard]] bool IsLocalPointOverScrollbar(PointF pt_dip) const noexcept {
        return HasScrollbar() && GetScrollbarTrackRect().Contains(pt_dip);
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        const RectF sb_track = GetScrollbarTrackRect();
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                sb_track,
                owner_->total_content_height_dip_,
                owner_->viewport_height_dip_,
                event.local_pos_dip,
                owner_->scroll_offset_y_dip_,
                &sb_changed,
                18.0f)) {
            owner_->scroll_offset_y_dip_ =
                std::clamp(owner_->scroll_offset_y_dip_, 0.0f, owner_->max_scroll_y_dip_);
            owner_->smooth_scroll_.Cancel(&owner_->widget_host_, owner_->scroll_offset_y_dip_);
            if (sb_changed) {
                owner_->CloseChildSubmenu();
                Invalidate();
            }
            event.handled = true;
            return;
        }

        const bool sb_hov_changed =
            scrollbar_.UpdateHover(HasScrollbar(), sb_track, event.local_pos_dip);
        const auto hit =
            scrollbar_.hovered ? std::nullopt : owner_->HitTestItemAtLocalDip(event.local_pos_dip);
        const bool needs_submenu_open =
            hit.has_value() && *hit < owner_->slots_.size() &&
            owner_->slots_[*hit].data.is_enabled &&
            owner_->slots_[*hit].data.HasSubmenu() &&
            (!owner_->open_submenu_index_.has_value() ||
             *owner_->open_submenu_index_ != *hit ||
             !owner_->child_submenu_ ||
             !owner_->child_submenu_->IsMenuOpen());
        if (sb_hov_changed || hit != owner_->hovered_index_ || needs_submenu_open) {
            owner_->hovered_index_ = hit;
            if (hit.has_value() && *hit < owner_->slots_.size()) {
                const auto& item = owner_->slots_[*hit].data;
                if (item.is_enabled && item.HasSubmenu()) {
                    owner_->OpenSubmenuForIndex(*hit, false);
                } else {
                    owner_->CloseChildSubmenu();
                }
            } else if (owner_->open_submenu_index_.has_value()) {
                POINT cur_pt{};
                if (::GetCursorPos(&cur_pt) != FALSE) {
                    if (!owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(PointI{cur_pt.x, cur_pt.y})) {
                        owner_->CloseChildSubmenu();
                    } else {
                        owner_->hovered_index_ = owner_->open_submenu_index_;
                    }
                } else {
                    owner_->CloseChildSubmenu();
                }
            }
            Invalidate();
        } else if (!hit.has_value() && owner_->open_submenu_index_.has_value()) {
            POINT cur_pt{};
            if (::GetCursorPos(&cur_pt) != FALSE &&
                !owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(PointI{cur_pt.x, cur_pt.y})) {
                owner_->CloseChildSubmenu();
                Invalidate();
            }
        }
        event.handled = true;
    }

    void OnMouseLeave(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        owner_->pressed_index_.reset();
        const bool was_sb_hov = scrollbar_.hovered;
        scrollbar_.hovered = false;
        POINT cur_pt{};
        const bool has_cursor = (::GetCursorPos(&cur_pt) != FALSE);
        const PointI screen_pt = has_cursor ? PointI{cur_pt.x, cur_pt.y} : PointI{-32000, -32000};

        if (owner_->open_submenu_index_.has_value() &&
            owner_->child_submenu_ &&
            owner_->child_submenu_->IsMenuOpen()) {
            if (has_cursor && owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(screen_pt)) {
                owner_->hovered_index_ = owner_->open_submenu_index_;
                Invalidate();
            } else {
                owner_->hovered_index_.reset();
                owner_->CloseChildSubmenu();
                Invalidate();
            }
        } else if (owner_->hovered_index_.has_value() || was_sb_hov) {
            owner_->hovered_index_.reset();
            Invalidate();
        }

        if (owner_->parent_menu_ != nullptr && has_cursor) {
            owner_->parent_menu_->ReconcileSubmenuWithCursorScreenPoint(screen_pt);
        }
        event.handled = true;
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        if (event.button == MouseButton::Left && HasScrollbar()) {
            if (scrollbar_.HandleMouseDown(
                    GetScrollbarTrackRect(),
                    owner_->total_content_height_dip_,
                    owner_->viewport_height_dip_,
                    event.local_pos_dip,
                    owner_->scroll_offset_y_dip_,
                    18.0f)) {
                owner_->scroll_offset_y_dip_ =
                    std::clamp(owner_->scroll_offset_y_dip_, 0.0f, owner_->max_scroll_y_dip_);
                owner_->smooth_scroll_.Cancel(&owner_->widget_host_, owner_->scroll_offset_y_dip_);
                owner_->pressed_index_.reset();
                owner_->hovered_index_.reset();
                owner_->CloseChildSubmenu();
                CaptureMouse();
                Invalidate();
                event.handled = true;
                return;
            }
        }
        if (event.button == MouseButton::Left || event.button == MouseButton::Right) {
            const auto hit = owner_->HitTestItemAtLocalDip(event.local_pos_dip);
            owner_->hovered_index_ = hit;
            if (hit.has_value() && *hit < owner_->slots_.size() && owner_->slots_[*hit].data.is_enabled) {
                owner_->pressed_index_ = hit;
            } else {
                owner_->pressed_index_.reset();
            }
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        if (event.button == MouseButton::Left &&
            scrollbar_.HandleMouseUp(HasScrollbar(), GetScrollbarTrackRect(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            Invalidate();
            event.handled = true;
            return;
        }
        const auto down_idx = owner_->pressed_index_;
        owner_->pressed_index_.reset();
        Invalidate();

        if (event.button == MouseButton::Left || event.button == MouseButton::Right) {
            const auto hit = owner_->HitTestItemAtLocalDip(event.local_pos_dip);
            owner_->hovered_index_ = hit;
            if (hit.has_value() && hit == down_idx) {
                owner_->InvokeItemAtIndex(*hit);
            }
        }
        event.handled = true;
    }

    void OnMouseCaptureLost() override {
        if (scrollbar_.dragging) {
            scrollbar_.dragging = false;
            Invalidate();
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ != nullptr && !event.is_horizontal_wheel && std::fabs(event.wheel_delta) > 1e-4f) {
            owner_->HandleWheelInput(event.wheel_delta, event.raw_wheel_delta);
        }
        event.handled = true;
    }

private:
    PopupMenuWindow* owner_ = nullptr;
    InlineVerticalScrollbar scrollbar_;
};

// ============================================================================
// PopupMenuWindow Static Shared Management & Lifecycle
// ============================================================================

PopupMenuWindow& PopupMenuWindow::Shared() {
    auto& slot = GetSharedInstanceSlot();
    if (!slot) {
        slot = std::make_unique<PopupMenuWindow>();
    }
    return *slot;
}

bool PopupMenuWindow::IsSharedMenuOpenForOwner(HWND owner_hwnd) noexcept {
    if (owner_hwnd == nullptr) {
        return false;
    }
    auto& slot = GetSharedInstanceSlot();
    return slot != nullptr && slot->IsMenuOpen() && slot->GetOwnerMenuHwnd() == owner_hwnd;
}

uint64_t PopupMenuWindow::GetSharedDismissInfoForOwner(
    HWND owner_hwnd,
    PointI& out_cursor_screen_pt) noexcept {
    if (owner_hwnd == nullptr) {
        return 0;
    }
    auto& slot = GetSharedInstanceSlot();
    if (slot == nullptr || slot->last_dismissed_owner_hwnd_ != owner_hwnd) {
        return 0;
    }
    out_cursor_screen_pt = slot->last_dismiss_cursor_screen_pt_;
    return slot->dismiss_seq_;
}

void PopupMenuWindow::InitializeShared(const PopupMenuServices& services) {
    Shared().Initialize(services);
}

void PopupMenuWindow::ShutdownShared() noexcept {
    auto& slot = GetSharedInstanceSlot();
    if (slot) {
        slot->Shutdown();
        slot.reset();
    }
}

PopupMenuWindow::PopupMenuWindow() : root_menu_(this), parent_menu_(nullptr), is_submenu_(false) {}

PopupMenuWindow::PopupMenuWindow(PopupMenuWindow* root_menu, PopupMenuWindow* parent_menu)
    : root_menu_(root_menu), parent_menu_(parent_menu), is_submenu_(true) {}

PopupMenuWindow::~PopupMenuWindow() noexcept {
    Shutdown();
}

bool PopupMenuWindow::Initialize(const PopupMenuServices& services) {
    services_ = services;

    theme_sub_.Reset();
    device_lost_sub_.Reset();
    dismiss_all_sub_.Reset();

    if (!is_submenu_ && services_.event_bus != nullptr) {
        theme_sub_ = services_.event_bus->SubscribeScoped<events::ThemeAndMaterialChangedEvent>(
            [this](const events::ThemeAndMaterialChangedEvent& ev) {
                if (!ev.materialChanged && !ev.uiPaletteChanged) {
                    return;
                }
                ApplyThemeAndMaterial();
            });

        device_lost_sub_ = services_.event_bus->SubscribeScoped<events::D2DDeviceLostRecoveredEvent>(
            [this](const events::D2DDeviceLostRecoveredEvent&) {
                OnDeviceLostRecovered();
            });

        dismiss_all_sub_ = services_.event_bus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent&) {
                if (is_open_ && !publishing_own_dismiss_) {
                    Dismiss();
                }
            });
    }

    // Pre-create the shared root popup HWND & SwapChain on initialization so the
    // very first right-click never pays cold CreateWindowExW + DComp surface creation.
    if (!is_submenu_ && services_.render_engine != nullptr && services_.brush_cache != nullptr) {
        (void)EnsureWindowAndSurface();
    }

    return true;
}

void PopupMenuWindow::BindServicesFromHostIfUnset(WidgetHost* host) noexcept {
    if (host == nullptr) {
        return;
    }
    if (services_.render_engine == nullptr) {
        services_.render_engine = host->GetRenderEngine();
    }
    if (services_.brush_cache == nullptr) {
        services_.brush_cache = host->GetBrushes();
    }
    if (services_.texture_pool == nullptr) {
        services_.texture_pool = host->GetTextures();
    }
}

void PopupMenuWindow::Shutdown() noexcept {
    Dismiss();

    theme_sub_.Reset();
    device_lost_sub_.Reset();
    dismiss_all_sub_.Reset();

    if (child_submenu_) {
        child_submenu_->Shutdown();
        child_submenu_.reset();
    }

    widget_host_.SetRootWidget(nullptr);
    canvas_widget_.reset();
    slots_.clear();
    surface_.Shutdown();
    if (IsValid()) {
        Destroy();
    }
    services_ = {};
}

bool PopupMenuWindow::EnsureWindowAndSurface() {
    if (services_.render_engine == nullptr || services_.brush_cache == nullptr) {
        return false;
    }
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = is_submenu_ ? kPopupSubmenuWindowClass : kPopupMenuWindowClass;
        params.window_name = is_submenu_ ? L"LiteShell Popup Submenu" : L"LiteShell Popup Menu";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        params.bounds = RectI{0, 0, 220, 160};

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(services_.render_engine, GetHwnd(), 220, 160, GetDpi())) {
            Destroy();
            return false;
        }

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            services_.render_engine,
            services_.brush_cache,
            services_.texture_pool);
        widget_host_.SetDpi(GetDpi());
        widget_host_.SetInvalidateCallback([this](const RectF&) {
            if (is_open_ && IsValid()) {
                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            }
        });

        if (!canvas_widget_) {
            canvas_widget_ = std::make_shared<MenuCanvasWidget>(this);
        }
        widget_host_.SetRootWidget(canvas_widget_);
        ApplyThemeAndMaterial();
    }

    return true;
}

bool PopupMenuWindow::EnsureChildSubmenuWindow() {
    if (child_submenu_ && child_submenu_->IsValid() && child_submenu_->surface_.IsValid()) {
        return true;
    }
    if (!child_submenu_) {
        child_submenu_ = std::unique_ptr<PopupMenuWindow>(
            new PopupMenuWindow(root_menu_, this));
        child_submenu_->Initialize(services_);
    } else {
        child_submenu_->services_ = services_;
    }
    return child_submenu_->EnsureWindowAndSurface();
}

// ============================================================================
// Showing, Layout, Submenu Cascading & Dismissal
// ============================================================================

bool PopupMenuWindow::ShowAtScreenPoint(
    HWND owner_hwnd,
    PointI screen_pt,
    std::vector<PopupMenuItem> items,
    ClosedCallback on_closed) {
    PopupMenuPlacement placement{};
    placement.anchor_pt = screen_pt;
    placement.monitor = ::MonitorFromPoint(POINT{screen_pt.x, screen_pt.y}, MONITOR_DEFAULTTONEAREST);
    placement.h_align = PopupMenuAlignHorizontal::LeftAlign;
    placement.v_align = PopupMenuAlignVertical::TopAlign;
    placement.dismiss_other_flyouts = true;
    return ShowWithPlacement(owner_hwnd, placement, std::move(items), std::move(on_closed));
}

bool PopupMenuWindow::ShowWithPlacement(
    HWND owner_hwnd,
    const PopupMenuPlacement& placement,
    std::vector<PopupMenuItem> items,
    ClosedCallback on_closed) {
    // Strip redundant leading, trailing, or consecutive separators cleanly
    std::vector<PopupMenuItem> cleaned;
    cleaned.reserve(items.size());
    for (auto& it : items) {
        if (it.is_separator) {
            if (cleaned.empty() || cleaned.back().is_separator) {
                continue;
            }
        }
        cleaned.push_back(std::move(it));
    }
    while (!cleaned.empty() && cleaned.back().is_separator) {
        cleaned.pop_back();
    }

    if (cleaned.empty()) {
        if (on_closed) {
            on_closed();
        }
        return false;
    }

    // Close any previously open session first so its on_closed fires deterministically
    if (is_open_) {
        Dismiss();
    }

    // Dismiss other open flyouts BEFORE allocating our SwapChain so simultaneous VRAM never spikes.
    if (placement.dismiss_other_flyouts && services_.event_bus != nullptr &&
        services_.event_bus->IsMainThread()) {
        publishing_own_dismiss_ = true;
        services_.event_bus->Publish(events::RequestDismissAllFlyoutsEvent{});
        publishing_own_dismiss_ = false;
    }

    if (!EnsureWindowAndSurface()) {
        if (on_closed) {
            on_closed();
        }
        return false;
    }

    owner_hwnd_ = (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
    if (!is_submenu_ && owner_hwnd_ != nullptr) {
        if (HIMC himc = ::ImmGetContext(owner_hwnd_)) {
            ::ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(owner_hwnd_, himc);
        }
    }
    initial_foreground_hwnd_ = ::GetForegroundWindow();
    active_placement_ = placement;
    active_monitor_ =
        (placement.monitor != nullptr)
            ? placement.monitor
            : ::MonitorFromPoint(
                  POINT{placement.anchor_pt.x, placement.anchor_pt.y},
                  MONITOR_DEFAULTTONEAREST);
    on_closed_cb_ = std::move(on_closed);

    slots_.clear();
    slots_.reserve(cleaned.size());
    for (auto& it : cleaned) {
        slots_.push_back(LayoutItemSlot{std::move(it), RectF{}});
    }
    has_leading_column_ = ComputeHasLeadingColumn();

    hovered_index_.reset();
    pressed_index_.reset();
    open_submenu_index_.reset();
    scroll_offset_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(&widget_host_, 0.0f);

    static constexpr uint64_t kPopupEntranceTag = 0x90900001ULL;
    widget_host_.GetAnimations().CancelByOwnerTag(kPopupEntranceTag, false);

    LayoutAndPositionRoot(placement);

    if (canvas_widget_) {
        canvas_widget_->SetOpacity(1.0f);
    }

    prev_mouse_mask_ = QueryPhysicalMouseMask();
    is_open_ = true;

    PaintMenuFrame();
    surface_.WaitForPendingGpuWork();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);

    InstallThreadInputHooks();
    if (!is_submenu_) {
        // Clear any residual hover/tooltip state on same-thread underlying windows when
        // opening a root context menu so pre-menu hover does not stay frozen behind it.
        const DWORD cur_tid = ::GetCurrentThreadId();
        auto clear_hover_if_same_thread = [this, cur_tid](HWND target) noexcept {
            if (target != nullptr &&
                ::IsWindow(target) != FALSE &&
                !ContainsHwndInHierarchy(target) &&
                ::GetWindowThreadProcessId(target, nullptr) == cur_tid) {
                ::PostMessageW(target, WM_MOUSELEAVE, 0, 0);
            }
        };
        clear_hover_if_same_thread(owner_hwnd_);
        POINT cur_pt{};
        if (::GetCursorPos(&cur_pt) != FALSE) {
            HWND under_cursor = ::WindowFromPoint(cur_pt);
            if (under_cursor != owner_hwnd_) {
                clear_hover_if_same_thread(under_cursor);
            }
        }
    }
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, 50, nullptr);
    return true;
}

bool PopupMenuWindow::ShowAsSubmenu(
    std::vector<PopupMenuItem> items,
    const RectI& parent_window_bounds,
    const RectI& parent_item_screen_rect,
    HMONITOR monitor) {
    std::vector<PopupMenuItem> cleaned;
    cleaned.reserve(items.size());
    for (auto& it : items) {
        if (it.is_separator) {
            if (cleaned.empty() || cleaned.back().is_separator) {
                continue;
            }
        }
        cleaned.push_back(std::move(it));
    }
    while (!cleaned.empty() && cleaned.back().is_separator) {
        cleaned.pop_back();
    }
    if (cleaned.empty() || !EnsureWindowAndSurface()) {
        return false;
    }

    CloseChildSubmenu();

    active_monitor_ =
        (monitor != nullptr)
            ? monitor
            : ::MonitorFromPoint(
                  POINT{parent_window_bounds.left, parent_window_bounds.top},
                  MONITOR_DEFAULTTONEAREST);

    slots_.clear();
    slots_.reserve(cleaned.size());
    for (auto& it : cleaned) {
        slots_.push_back(LayoutItemSlot{std::move(it), RectF{}});
    }
    has_leading_column_ = ComputeHasLeadingColumn();

    hovered_index_.reset();
    pressed_index_.reset();
    open_submenu_index_.reset();
    scroll_offset_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(&widget_host_, 0.0f);

    static constexpr uint64_t kPopupSubEntranceTag = 0x90900002ULL;
    widget_host_.GetAnimations().CancelByOwnerTag(kPopupSubEntranceTag, false);

    LayoutAndPositionSubmenu(parent_window_bounds, parent_item_screen_rect, active_monitor_);

    if (canvas_widget_) {
        canvas_widget_->SetOpacity(1.0f);
    }

    is_open_ = true;
    PaintMenuFrame();
    surface_.WaitForPendingGpuWork();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return true;
}

void PopupMenuWindow::Dismiss() noexcept {
    CloseChildSubmenu();
    smooth_scroll_.Cancel(&widget_host_, 0.0f);
    widget_host_.GetAnimations().CancelAll(false);
    if (canvas_widget_) {
        canvas_widget_->SetOpacity(1.0f);
    }

    const bool was_open = is_open_ || IsVisible();
    const HWND prev_owner_hwnd = owner_hwnd_;
    auto closed_cb = std::move(on_closed_cb_);
    on_closed_cb_ = nullptr;

    is_open_ = false;
    owner_hwnd_ = nullptr;
    if (was_open && !is_submenu_ && prev_owner_hwnd != nullptr) {
        POINT cur_pt{};
        if (::GetCursorPos(&cur_pt) != FALSE) {
            last_dismiss_cursor_screen_pt_ = PointI{cur_pt.x, cur_pt.y};
        } else {
            last_dismiss_cursor_screen_pt_ = PointI{-32000, -32000};
        }
        last_dismissed_owner_hwnd_ = prev_owner_hwnd;
        ++dismiss_seq_;
    }
    hovered_index_.reset();
    pressed_index_.reset();
    open_submenu_index_.reset();
    scroll_offset_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(&widget_host_, 0.0f);
    max_scroll_y_dip_ = 0.0f;
    if (canvas_widget_) {
        canvas_widget_->ResetScrollbar();
    }
    slots_.clear();
    slots_.shrink_to_fit();

    if (!is_submenu_) {
        RemoveThreadInputHooks();
    }

    if (IsValid()) {
        if (!is_submenu_) {
            ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
        }
        if (IsVisible()) {
            Hide();
        }
    }

    // Keep the small reusable SwapChainSurface warm across right-clicks (only transient
    // per-menu slots_/bitmaps above are reclaimed on dismiss; full surface release happens in Shutdown).
    (void)was_open;

    if (closed_cb) {
        closed_cb();
    }
}

void PopupMenuWindow::DismissIfOwnedBy(HWND owner_hwnd) noexcept {
    if (is_open_ && owner_hwnd != nullptr && owner_hwnd_ == owner_hwnd) {
        Dismiss();
    }
}

bool PopupMenuWindow::ComputeHasLeadingColumn() const noexcept {
    for (const auto& slot : slots_) {
        if (slot.data.is_separator) {
            continue;
        }
        if (slot.data.is_checked ||
            slot.data.bitmap_icon != nullptr ||
            slot.data.owned_bitmap_icon != nullptr ||
            slot.data.icon != core::FluentIconGlyph::None) {
            return true;
        }
    }
    return false;
}

float PopupMenuWindow::MeasureIdealMenuWidthDip(
    uint32_t /*dpi*/,
    float min_w_dip,
    float max_w_dip) const {
    float max_row_w = min_w_dip;
    for (const auto& slot : slots_) {
        if (slot.data.is_separator) {
            continue;
        }
        const core::TextFormatRole label_role =
            slot.data.is_default ? core::TextFormatRole::BodyStrong : core::TextFormatRole::Body;
        const float label_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
            services_.brush_cache, slot.data.label, label_role, 600.0f));

        float trailing_w = 14.0f;
        if (slot.data.HasSubmenu()) {
            trailing_w = 10.0f + 28.0f;
        } else if (!slot.data.shortcut_hint.empty()) {
            const float hint_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
                services_.brush_cache,
                slot.data.shortcut_hint,
                core::TextFormatRole::Caption,
                600.0f));
            trailing_w = 14.0f + (hint_w + 22.0f);
        }

        const float leading_w = has_leading_column_ ? 32.0f : 10.0f;
        const float row_needed =
            kItemHorzMarginDip * 2.0f + leading_w + label_w + trailing_w;
        max_row_w = (std::max)(max_row_w, row_needed);
    }
    return std::clamp(max_row_w, min_w_dip, (std::max)(min_w_dip, max_w_dip));
}

void PopupMenuWindow::LayoutAndPositionRoot(const PopupMenuPlacement& placement) {
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(active_monitor_);
    widget_host_.SetDpi(dpi);

    const float width_dip = MeasureIdealMenuWidthDip(dpi, placement.min_width_dip, placement.max_width_dip);

    float y_cursor_dip = kOuterPaddingDip;
    for (auto& slot : slots_) {
        const float h_dip = slot.data.is_separator ? kSeparatorHeightDip : kItemHeightDip;
        slot.logical_rect_dip = RectF::FromXYWH(
            kItemHorzMarginDip,
            y_cursor_dip,
            width_dip - kItemHorzMarginDip * 2.0f,
            h_dip);
        y_cursor_dip += h_dip;
    }
    total_content_height_dip_ = y_cursor_dip + kOuterPaddingDip;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work_rc{0, 0, 1920, 1040};
    RECT mon_rc{0, 0, 1920, 1080};
    if (active_monitor_ != nullptr && ::GetMonitorInfoW(active_monitor_, &mi) != FALSE) {
        mon_rc = mi.rcMonitor;
        work_rc = (mi.rcWork.right > mi.rcWork.left && mi.rcWork.bottom > mi.rcWork.top)
                      ? mi.rcWork
                      : mi.rcMonitor;
    }

    const int32_t margin_px = DipToPhysical(6.0f, dpi);
    const int32_t max_h_px = (std::max)(
        96,
        static_cast<int32_t>(work_rc.bottom - work_rc.top) - margin_px * 2);

    const int32_t w_px = (std::max)(DipToPhysical(72.0f, dpi), DipToPhysical(width_dip, dpi));
    const int32_t natural_h_px = (std::max)(40, DipToPhysical(total_content_height_dip_, dpi));
    const int32_t h_px = (std::min)(natural_h_px, max_h_px);

    viewport_height_dip_ = PhysicalToDip(h_px, dpi);
    max_scroll_y_dip_ = (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
    scroll_offset_y_dip_ = 0.0f;

    int32_t x_px = placement.anchor_pt.x;
    if (placement.h_align == PopupMenuAlignHorizontal::CenterAlign) {
        x_px = placement.anchor_pt.x - w_px / 2;
    } else if (placement.h_align == PopupMenuAlignHorizontal::RightAlign) {
        x_px = placement.anchor_pt.x - w_px;
    } else {
        // LeftAlign: flip to left of cursor if overflowing right work-area edge
        if (x_px + w_px > static_cast<int32_t>(work_rc.right) - margin_px &&
            placement.anchor_pt.x - w_px >= static_cast<int32_t>(work_rc.left) + margin_px) {
            x_px = placement.anchor_pt.x - w_px;
        }
    }

    int32_t y_px = placement.anchor_pt.y;
    if (placement.v_align == PopupMenuAlignVertical::BottomAlign) {
        y_px = placement.anchor_pt.y - h_px;
    } else {
        // TopAlign: flip upward above cursor if overflowing bottom work-area edge
        if (y_px + h_px > static_cast<int32_t>(work_rc.bottom) - margin_px &&
            placement.anchor_pt.y - h_px >= static_cast<int32_t>(work_rc.top) + margin_px) {
            y_px = placement.anchor_pt.y - h_px;
        }
    }

    x_px = ClampPopupInt(
        x_px,
        static_cast<int32_t>(work_rc.left) + margin_px,
        static_cast<int32_t>(work_rc.right) - w_px - margin_px);
    const int32_t bottom_bound =
        (placement.v_align == PopupMenuAlignVertical::BottomAlign)
            ? static_cast<int32_t>(mon_rc.bottom) - h_px - margin_px
            : static_cast<int32_t>(work_rc.bottom) - h_px - margin_px;
    y_px = ClampPopupInt(
        y_px,
        static_cast<int32_t>(work_rc.top) + margin_px,
        bottom_bound);

    target_bounds_px_ = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    is_applying_geometry_ = true;
    SetBounds(target_bounds_px_, SWP_NOACTIVATE);
    is_applying_geometry_ = false;
    (void)surface_.Resize(w_px, h_px, dpi);
    const SizeF size_dip = surface_.GetSizeDip();
    viewport_height_dip_ = size_dip.height;
    max_scroll_y_dip_ = (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
    smooth_scroll_.UpdateBounds(&widget_host_, scroll_offset_y_dip_, max_scroll_y_dip_);

    if (canvas_widget_) {
        canvas_widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
    }
    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();
}

void PopupMenuWindow::LayoutAndPositionSubmenu(
    const RectI& parent_window_bounds,
    const RectI& parent_item_screen_rect,
    HMONITOR monitor) {
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(monitor);
    widget_host_.SetDpi(dpi);

    const float width_dip = MeasureIdealMenuWidthDip(dpi, 96.0f, 320.0f);

    float y_cursor_dip = kOuterPaddingDip;
    for (auto& slot : slots_) {
        const float h_dip = slot.data.is_separator ? kSeparatorHeightDip : kItemHeightDip;
        slot.logical_rect_dip = RectF::FromXYWH(
            kItemHorzMarginDip,
            y_cursor_dip,
            width_dip - kItemHorzMarginDip * 2.0f,
            h_dip);
        y_cursor_dip += h_dip;
    }
    total_content_height_dip_ = y_cursor_dip + kOuterPaddingDip;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT work_rc{0, 0, 1920, 1040};
    if (monitor != nullptr && ::GetMonitorInfoW(monitor, &mi) != FALSE) {
        work_rc = (mi.rcWork.right > mi.rcWork.left && mi.rcWork.bottom > mi.rcWork.top)
                      ? mi.rcWork
                      : mi.rcMonitor;
    }

    const int32_t margin_px = DipToPhysical(6.0f, dpi);
    const int32_t gap_px = DipToPhysical(kSubmenuOverlapGapDip, dpi);
    const int32_t outer_pad_px = DipToPhysical(kOuterPaddingDip, dpi);
    const int32_t max_h_px = (std::max)(
        96,
        static_cast<int32_t>(work_rc.bottom - work_rc.top) - margin_px * 2);

    const int32_t w_px = (std::max)(DipToPhysical(72.0f, dpi), DipToPhysical(width_dip, dpi));
    const int32_t natural_h_px = (std::max)(40, DipToPhysical(total_content_height_dip_, dpi));
    const int32_t h_px = (std::min)(natural_h_px, max_h_px);

    int32_t x_px = parent_window_bounds.right + gap_px;
    if (x_px + w_px > static_cast<int32_t>(work_rc.right) - margin_px) {
        x_px = parent_window_bounds.left - w_px - gap_px;
    }
    x_px = ClampPopupInt(
        x_px,
        static_cast<int32_t>(work_rc.left) + margin_px,
        static_cast<int32_t>(work_rc.right) - w_px - margin_px);

    int32_t y_px = parent_item_screen_rect.top - outer_pad_px;
    y_px = ClampPopupInt(
        y_px,
        static_cast<int32_t>(work_rc.top) + margin_px,
        static_cast<int32_t>(work_rc.bottom) - h_px - margin_px);

    target_bounds_px_ = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    is_applying_geometry_ = true;
    SetBounds(target_bounds_px_, SWP_NOACTIVATE);
    is_applying_geometry_ = false;
    (void)surface_.Resize(w_px, h_px, dpi);
    const SizeF size_dip = surface_.GetSizeDip();
    viewport_height_dip_ = size_dip.height;
    max_scroll_y_dip_ = (std::max)(0.0f, total_content_height_dip_ - viewport_height_dip_);
    scroll_offset_y_dip_ = 0.0f;
    smooth_scroll_.Cancel(&widget_host_, 0.0f);
    smooth_scroll_.UpdateBounds(&widget_host_, scroll_offset_y_dip_, max_scroll_y_dip_);

    if (canvas_widget_) {
        canvas_widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
    }
    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();
}

void PopupMenuWindow::OpenSubmenuForIndex(size_t index, bool select_first_item) {
    if (!is_open_ || index >= slots_.size() || slots_[index].data.is_separator ||
        !slots_[index].data.is_enabled || !slots_[index].data.HasSubmenu()) {
        CloseChildSubmenu();
        return;
    }

    if (slots_[index].data.submenu_items.empty() && slots_[index].data.submenu_builder) {
        auto builder = std::move(slots_[index].data.submenu_builder);
        slots_[index].data.submenu_builder = nullptr;
        try {
            slots_[index].data.submenu_items = builder();
        } catch (...) {
            slots_[index].data.submenu_items.clear();
        }
        if (slots_[index].data.submenu_items.empty()) {
            CloseChildSubmenu();
            return;
        }
    }

    const bool has_non_separator = std::any_of(
        slots_[index].data.submenu_items.begin(),
        slots_[index].data.submenu_items.end(),
        [](const PopupMenuItem& sub) noexcept { return !sub.is_separator; });
    if (!has_non_separator) {
        slots_[index].data.submenu_items.clear();
        CloseChildSubmenu();
        return;
    }

    if (open_submenu_index_.has_value() && *open_submenu_index_ == index &&
        child_submenu_ && child_submenu_->IsMenuOpen()) {
        if (select_first_item && !child_submenu_->hovered_index_.has_value()) {
            child_submenu_->MoveKeyboardHighlightToEdge(true);
        }
        return;
    }

    open_submenu_index_ = index;
    POINT cur_pt{};
    if (::GetCursorPos(&cur_pt) != FALSE) {
        last_observed_cursor_pt_ = PointI{cur_pt.x, cur_pt.y};
        if (root_menu_ != nullptr) {
            root_menu_->last_observed_cursor_pt_ = last_observed_cursor_pt_;
        }
    }
    if (EnsureChildSubmenuWindow() && child_submenu_) {
        const RectI parent_bounds =
            !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
        const RectI item_px = GetItemScreenRectPx(index);
        if (child_submenu_->ShowAsSubmenu(
                slots_[index].data.submenu_items,
                parent_bounds,
                item_px,
                active_monitor_)) {
            if (select_first_item) {
                child_submenu_->MoveKeyboardHighlightToEdge(true);
            }
        } else {
            CloseChildSubmenu();
        }
    } else {
        CloseChildSubmenu();
    }

    if (canvas_widget_) {
        canvas_widget_->Invalidate();
    }
}

void PopupMenuWindow::CloseChildSubmenu() noexcept {
    open_submenu_index_.reset();
    if (child_submenu_ && (child_submenu_->is_open_ || child_submenu_->IsVisible())) {
        child_submenu_->Dismiss();
    }
    if (canvas_widget_) {
        canvas_widget_->Invalidate();
    }
}

void PopupMenuWindow::PaintMenuFrame() {
    if (!IsValid() || !is_open_ || !surface_.IsValid()) {
        return;
    }
    (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
}

void PopupMenuWindow::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (services_.theme_manager != nullptr) {
        backdrop_active_ = services_.theme_manager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            true);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (child_submenu_) {
        child_submenu_->ApplyThemeAndMaterial();
    }

    if (is_open_) {
        widget_host_.InvalidateAll();
        PaintMenuFrame();
    }
}

void PopupMenuWindow::OnDeviceLostRecovered() {
    if (child_submenu_) {
        child_submenu_->OnDeviceLostRecovered();
    }
    if (surface_.IsValid() && surface_.RecreateSurfaceResources() && is_open_) {
        widget_host_.InvalidateAll();
        PaintMenuFrame();
    }
}

// ============================================================================
// Scrolling, Hit-Testing & Keyboard Navigation
// ============================================================================

RectF PopupMenuWindow::GetItemVisualRectDip(size_t index) const noexcept {
    if (index >= slots_.size()) {
        return RectF{};
    }
    RectF rc = slots_[index].logical_rect_dip;
    rc.top -= scroll_offset_y_dip_;
    rc.bottom -= scroll_offset_y_dip_;
    return rc;
}

RectI PopupMenuWindow::GetItemScreenRectPx(size_t index) const noexcept {
    if (index >= slots_.size()) {
        return RectI{};
    }
    const RectI parent_bounds =
        !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
    const RectF item_vis_dip = GetItemVisualRectDip(index);
    return DipToPxRect(item_vis_dip).Offset(parent_bounds.left, parent_bounds.top);
}

bool PopupMenuWindow::IsScreenPointInSubmenuConnectedRegion(
    const RectI& parent_window_bounds,
    const RectI& parent_item_screen_rect,
    const RectI& child_submenu_bounds,
    PointI screen_pt) noexcept {
    if (child_submenu_bounds.IsEmpty()) {
        return false;
    }

    // 1. Inside the open child submenu window itself
    if (child_submenu_bounds.Contains(screen_pt)) {
        return true;
    }

    // 2. Inside the triggering parent item's row within the parent menu window bounds
    if (!parent_window_bounds.IsEmpty() && !parent_item_screen_rect.IsEmpty()) {
        const RectI parent_item_row_rect{
            parent_window_bounds.left,
            parent_item_screen_rect.top - 2,
            parent_window_bounds.right,
            parent_item_screen_rect.bottom + 2,
        };
        if (parent_item_row_rect.Contains(screen_pt)) {
            return true;
        }

        // 3. Inside the narrow transition bridge ONLY on the side facing the open child submenu
        const bool submenu_on_right =
            (child_submenu_bounds.Center().x >= parent_window_bounds.Center().x);
        const int32_t bridge_left = submenu_on_right
            ? (std::min)(parent_item_screen_rect.right, child_submenu_bounds.left)
            : (std::min)(child_submenu_bounds.right, parent_window_bounds.left) - 2;
        const int32_t bridge_right = submenu_on_right
            ? (std::max)(parent_window_bounds.right, child_submenu_bounds.left) + 2
            : (std::max)(child_submenu_bounds.right, parent_item_screen_rect.left);
        const int32_t bridge_top = (std::min)(parent_item_row_rect.top, child_submenu_bounds.top);
        const int32_t bridge_bottom = (std::max)(parent_item_row_rect.bottom, child_submenu_bounds.bottom);

        if (bridge_right > bridge_left && bridge_bottom > bridge_top) {
            const RectI bridge_rect{bridge_left, bridge_top, bridge_right, bridge_bottom};
            if (bridge_rect.Contains(screen_pt)) {
                return true;
            }
        }
    }

    return false;
}

bool PopupMenuWindow::IsScreenPointInOpenSubmenuKeepAliveRegion(PointI screen_pt) const noexcept {
    if (!open_submenu_index_.has_value() || !child_submenu_ || !child_submenu_->IsMenuOpen()) {
        return false;
    }
    const RectI parent_bounds =
        !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
    const RectI item_px = GetItemScreenRectPx(*open_submenu_index_);
    const RectI child_bounds =
        !child_submenu_->target_bounds_px_.IsEmpty()
            ? child_submenu_->target_bounds_px_
            : child_submenu_->GetWindowBounds();

    if (IsScreenPointInSubmenuConnectedRegion(parent_bounds, item_px, child_bounds, screen_pt)) {
        return true;
    }
    if (child_submenu_->ContainsScreenPointInHierarchy(screen_pt)) {
        return true;
    }
    if (child_submenu_->IsScreenPointInOpenSubmenuKeepAliveRegion(screen_pt)) {
        return true;
    }
    return false;
}

void PopupMenuWindow::ReconcileSubmenuWithCursorScreenPoint(PointI screen_pt) {
    if (!IsMenuOpen() || reconciling_submenu_) {
        return;
    }
    struct ReconcileGuard {
        bool& flag;
        explicit ReconcileGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ReconcileGuard() noexcept { flag = false; }
    } guard{reconciling_submenu_};

    if (child_submenu_ && child_submenu_->IsMenuOpen()) {
        child_submenu_->ReconcileSubmenuWithCursorScreenPoint(screen_pt);
    }
    if (open_submenu_index_.has_value() && child_submenu_ && child_submenu_->IsMenuOpen()) {
        if (!IsScreenPointInOpenSubmenuKeepAliveRegion(screen_pt)) {
            const RectI bounds = !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
            std::optional<size_t> hit;
            if (bounds.Contains(screen_pt)) {
                const uint32_t dpi = GetDpi() > 0 ? GetDpi() : kDefaultSystemDpi;
                const PointF local_dip{
                    PhysicalToDip(screen_pt.x - bounds.left, dpi),
                    PhysicalToDip(screen_pt.y - bounds.top, dpi),
                };
                const bool over_scrollbar =
                    canvas_widget_ && canvas_widget_->IsLocalPointOverScrollbar(local_dip);
                if (!over_scrollbar) {
                    hit = HitTestItemAtLocalDip(local_dip);
                }
            }

            hovered_index_ = hit;
            if (hit.has_value() && *hit < slots_.size() &&
                slots_[*hit].data.is_enabled && slots_[*hit].data.HasSubmenu()) {
                OpenSubmenuForIndex(*hit, false);
            } else {
                CloseChildSubmenu();
            }

            if (canvas_widget_) {
                canvas_widget_->Invalidate();
            }
            PaintMenuFrame();
        }
    }
}

std::optional<size_t> PopupMenuWindow::HitTestItemAtLocalDip(PointF pt_dip) const noexcept {
    if (pt_dip.y < kOuterPaddingDip || pt_dip.y > viewport_height_dip_ - kOuterPaddingDip) {
        return std::nullopt;
    }
    for (size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].data.is_separator) {
            continue;
        }
        if (GetItemVisualRectDip(i).Contains(pt_dip)) {
            return i;
        }
    }
    return std::nullopt;
}

void PopupMenuWindow::ScrollByDip(float delta_y_dip) {
    if (max_scroll_y_dip_ <= 0.0f) {
        return;
    }
    const float next_scroll = std::clamp(scroll_offset_y_dip_ + delta_y_dip, 0.0f, max_scroll_y_dip_);
    smooth_scroll_.Cancel(&widget_host_, next_scroll);
    if (std::fabs(next_scroll - scroll_offset_y_dip_) > 0.25f) {
        scroll_offset_y_dip_ = next_scroll;
        CloseChildSubmenu();
        if (canvas_widget_) {
            canvas_widget_->Invalidate();
        }
        PaintMenuFrame();
    }
}

void PopupMenuWindow::HandleWheelInput(float wheel_delta, int16_t raw_wheel_delta) {
    if (max_scroll_y_dip_ <= 0.5f || !canvas_widget_) {
        return;
    }
    smooth_scroll_.HandleWheel(
        canvas_widget_.get(),
        scroll_offset_y_dip_,
        max_scroll_y_dip_,
        wheel_delta,
        48.0f,
        [this](float new_y) {
            const float clamped = std::clamp(new_y, 0.0f, max_scroll_y_dip_);
            if (std::fabs(clamped - scroll_offset_y_dip_) > 0.05f) {
                scroll_offset_y_dip_ = clamped;
                CloseChildSubmenu();
                if (canvas_widget_) {
                    canvas_widget_->Invalidate();
                }
            }
        },
        raw_wheel_delta);
}

void PopupMenuWindow::EnsureItemVisible(size_t index) {
    if (index >= slots_.size() || max_scroll_y_dip_ <= 0.0f) {
        return;
    }
    const RectF logical = slots_[index].logical_rect_dip;
    const float min_vis_y = scroll_offset_y_dip_ + kOuterPaddingDip;
    const float max_vis_y = scroll_offset_y_dip_ + viewport_height_dip_ - kOuterPaddingDip;

    float next_scroll = scroll_offset_y_dip_;
    if (logical.top < min_vis_y) {
        next_scroll = logical.top - kOuterPaddingDip;
    } else if (logical.bottom > max_vis_y) {
        next_scroll = logical.bottom - (viewport_height_dip_ - kOuterPaddingDip);
    }
    next_scroll = std::clamp(next_scroll, 0.0f, max_scroll_y_dip_);
    if (std::fabs(next_scroll - scroll_offset_y_dip_) > 0.25f) {
        scroll_offset_y_dip_ = next_scroll;
        smooth_scroll_.Cancel(&widget_host_, scroll_offset_y_dip_);
    }
}

bool PopupMenuWindow::ContainsScreenPointInHierarchy(PointI screen_pt) const noexcept {
    if (IsMenuOpen() && GetWindowBounds().Contains(screen_pt)) {
        return true;
    }
    if (child_submenu_ && child_submenu_->ContainsScreenPointInHierarchy(screen_pt)) {
        return true;
    }
    return false;
}

bool PopupMenuWindow::ContainsHwndInHierarchy(HWND hwnd) const noexcept {
    if (hwnd == nullptr) {
        return false;
    }
    if (IsMenuOpen() && hwnd == GetHwnd()) {
        return true;
    }
    if (child_submenu_ && child_submenu_->ContainsHwndInHierarchy(hwnd)) {
        return true;
    }
    return false;
}

PopupMenuWindow* PopupMenuWindow::FindMenuContainingScreenPoint(PointI screen_pt) noexcept {
    if (child_submenu_) {
        if (auto* sub_hit = child_submenu_->FindMenuContainingScreenPoint(screen_pt)) {
            return sub_hit;
        }
    }
    if (IsMenuOpen() && GetWindowBounds().Contains(screen_pt)) {
        return this;
    }
    return nullptr;
}

PopupMenuWindow* PopupMenuWindow::FindDeepestOpenMenu() noexcept {
    if (child_submenu_ && child_submenu_->IsMenuOpen()) {
        return child_submenu_->FindDeepestOpenMenu();
    }
    return this;
}

void PopupMenuWindow::MoveKeyboardHighlight(int32_t step) {
    if (slots_.empty() || step == 0) {
        return;
    }

    const size_t n = slots_.size();
    size_t start_idx = hovered_index_.has_value()
                           ? *hovered_index_
                           : (step > 0 ? n - 1 : 0);

    for (size_t attempt = 0; attempt < n; ++attempt) {
        const ptrdiff_t next =
            (static_cast<ptrdiff_t>(start_idx) + step + static_cast<ptrdiff_t>(n)) %
            static_cast<ptrdiff_t>(n);
        start_idx = static_cast<size_t>(next);
        const auto& cand = slots_[start_idx].data;
        if (!cand.is_separator && cand.is_enabled) {
            hovered_index_ = start_idx;
            CloseChildSubmenu();
            EnsureItemVisible(start_idx);
            if (canvas_widget_) {
                canvas_widget_->Invalidate();
            }
            PaintMenuFrame();
            return;
        }
    }
}

void PopupMenuWindow::MoveKeyboardHighlightToEdge(bool first) {
    if (slots_.empty()) {
        return;
    }
    const size_t n = slots_.size();
    for (size_t k = 0; k < n; ++k) {
        const size_t idx = first ? k : (n - 1 - k);
        const auto& cand = slots_[idx].data;
        if (!cand.is_separator && cand.is_enabled) {
            hovered_index_ = idx;
            CloseChildSubmenu();
            EnsureItemVisible(idx);
            if (canvas_widget_) {
                canvas_widget_->Invalidate();
            }
            PaintMenuFrame();
            return;
        }
    }
}

void PopupMenuWindow::InvokeItemAtIndex(size_t index) {
    if (index >= slots_.size()) {
        return;
    }
    const auto& item = slots_[index].data;
    if (item.is_separator || !item.is_enabled) {
        return;
    }
    if (item.HasSubmenu()) {
        OpenSubmenuForIndex(index, true);
        return;
    }

    auto action = item.on_invoke;
    PopupMenuWindow* root = root_menu_ != nullptr ? root_menu_ : this;
    root->Dismiss();
    if (action) {
        try {
            action();
        } catch (...) {
        }
    }
}

bool PopupMenuWindow::TryInvokeDefaultItem() {
    for (size_t i = 0; i < slots_.size(); ++i) {
        const auto& item = slots_[i].data;
        if (!item.is_separator && item.is_enabled && item.is_default) {
            InvokeItemAtIndex(i);
            return true;
        }
    }
    for (size_t i = 0; i < slots_.size(); ++i) {
        const auto& item = slots_[i].data;
        if (!item.is_separator && item.is_enabled && !item.HasSubmenu() && !item.shortcut_hint.empty()) {
            const ParsedMenuShortcut parsed = ParseShortcutHint(item.shortcut_hint);
            if (ShortcutMatchesKey(parsed, VK_RETURN, false, false, false)) {
                InvokeItemAtIndex(i);
                return true;
            }
        }
    }
    return false;
}

bool PopupMenuWindow::TryInvokeShortcut(uint32_t vk, bool ctrl, bool alt, bool shift) {
    if (!is_open_) {
        return false;
    }

    PopupMenuWindow* root = root_menu_ != nullptr ? root_menu_ : this;
    PopupMenuWindow* active = root->FindDeepestOpenMenu();

    auto find_in_menu = [&](PopupMenuWindow* menu) -> std::function<void()> {
        if (menu == nullptr) {
            return nullptr;
        }
        for (const auto& slot : menu->slots_) {
            const auto& item = slot.data;
            if (item.is_separator || !item.is_enabled || item.HasSubmenu() ||
                !item.on_invoke || item.shortcut_hint.empty()) {
                continue;
            }
            const ParsedMenuShortcut parsed = ParseShortcutHint(item.shortcut_hint);
            if (ShortcutMatchesKey(parsed, vk, ctrl, alt, shift)) {
                return item.on_invoke;
            }
        }
        return nullptr;
    };

    std::function<void()> action = find_in_menu(active);
    if (!action && active != root) {
        action = find_in_menu(root);
    }
    if (!action) {
        for (const auto& slot : root->slots_) {
            const auto& item = slot.data;
            if (item.is_separator || !item.is_enabled || item.submenu_items.empty()) {
                continue;
            }
            action = FindMatchingShortcutInSubtree(item.submenu_items, vk, ctrl, alt, shift);
            if (action) {
                break;
            }
        }
    }

    if (!action) {
        return false;
    }

    root->Dismiss();
    try {
        action();
    } catch (...) {
    }
    return true;
}

bool PopupMenuWindow::HandleKeyboardNavigation(uint32_t vk) {
    if (!is_open_) {
        return false;
    }

    PopupMenuWindow* active = FindDeepestOpenMenu();
    if (active == nullptr) {
        return false;
    }

    switch (vk) {
        case VK_DOWN:
            active->MoveKeyboardHighlight(+1);
            return true;
        case VK_UP:
            active->MoveKeyboardHighlight(-1);
            return true;
        case VK_HOME:
        case VK_PRIOR:
            active->MoveKeyboardHighlightToEdge(true);
            return true;
        case VK_END:
        case VK_NEXT:
            active->MoveKeyboardHighlightToEdge(false);
            return true;
        case VK_RIGHT:
            if (active->hovered_index_.has_value()) {
                const size_t idx = *active->hovered_index_;
                if (idx < active->slots_.size() &&
                    active->slots_[idx].data.is_enabled &&
                    active->slots_[idx].data.HasSubmenu()) {
                    active->OpenSubmenuForIndex(idx, true);
                }
            }
            return true;
        case VK_LEFT:
            if (active->is_submenu_ && active->parent_menu_ != nullptr) {
                active->parent_menu_->CloseChildSubmenu();
                active->parent_menu_->PaintMenuFrame();
            }
            return true;
        case VK_RETURN:
            if (active->hovered_index_.has_value()) {
                active->InvokeItemAtIndex(*active->hovered_index_);
            } else {
                (void)active->TryInvokeDefaultItem();
            }
            return true;
        case VK_SPACE:
            if (active->hovered_index_.has_value()) {
                active->InvokeItemAtIndex(*active->hovered_index_);
            }
            return true;
        case VK_ESCAPE:
            if (active->is_submenu_ && active->parent_menu_ != nullptr) {
                active->parent_menu_->CloseChildSubmenu();
                active->parent_menu_->PaintMenuFrame();
            } else {
                Dismiss();
            }
            return true;
        default:
            return false;
    }
}

bool PopupMenuWindow::HandleKeyboardInput(
    uint32_t vk,
    bool ctrl,
    bool alt,
    bool shift,
    bool is_repeat) {
    if (!is_open_) {
        return false;
    }

    if (!ctrl && !alt && !shift && IsNavigationKeyHandledByPopup(vk)) {
        if (is_repeat && (vk == VK_RETURN || vk == VK_SPACE || vk == VK_ESCAPE ||
                          vk == VK_LEFT || vk == VK_RIGHT)) {
            return true;
        }
        return HandleKeyboardNavigation(vk);
    }

    if (!is_repeat && TryInvokeShortcut(vk, ctrl, alt, shift)) {
        return true;
    }

    // Swallow unmatched non-modifier keys while the menu is open so they never
    // leak behind the menu to trigger unintended background actions.
    return true;
}

bool PopupMenuWindow::HandleOwnerWindowKeyboardMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (!IsMenuOpen()) {
        return false;
    }

    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            const uint32_t vk = static_cast<uint32_t>(wparam);
            if (IsModifierKey(vk)) {
                return false;
            }
            const KeyModifiers mods = QueryCurrentKeyModifiers();
            const bool ctrl = HasKeyModifier(mods, KeyModifiers::Ctrl);
            const bool alt =
                ((static_cast<uint32_t>(lparam) & 0x20000000u) != 0) ||
                HasKeyModifier(mods, KeyModifiers::Alt);
            const bool shift = HasKeyModifier(mods, KeyModifiers::Shift);
            const bool is_repeat = ((static_cast<uint32_t>(lparam) & 0x40000000u) != 0);

            // Allow system window switching / closing and auto-dismiss the popup menu.
            if (alt && (vk == VK_TAB || vk == VK_F4)) {
                Dismiss();
                return false;
            }

            (void)HandleKeyboardInput(vk, ctrl, alt, shift, is_repeat);
            return true;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP: {
            const uint32_t vk = static_cast<uint32_t>(wparam);
            return !IsModifierKey(vk);
        }
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_CONTEXTMENU:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION:
            return true;
        default:
            return false;
    }
}

// ============================================================================
// Thread-Local Input Hooks & Win32 Window Messages
// ============================================================================

uint32_t PopupMenuWindow::QueryPhysicalMouseMask() noexcept {
    return os::uiaccess::QueryAsyncInputMaskWithFallback() &
           liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask;
}

void PopupMenuWindow::InstallThreadInputHooks() noexcept {
    RemoveThreadInputHooks();
    g_hooked_root_menu = this;
    const DWORD tid = ::GetCurrentThreadId();
    g_thread_keyboard_hook = ::SetWindowsHookExW(WH_KEYBOARD, &PopupMenuWindow::ThreadKeyboardHookProc, nullptr, tid);
    g_thread_mouse_hook = ::SetWindowsHookExW(WH_MOUSE, &PopupMenuWindow::ThreadMouseHookProc, nullptr, tid);
}

void PopupMenuWindow::RemoveThreadInputHooks() noexcept {
    if (g_thread_keyboard_hook != nullptr) {
        ::UnhookWindowsHookEx(g_thread_keyboard_hook);
        g_thread_keyboard_hook = nullptr;
    }
    if (g_thread_mouse_hook != nullptr) {
        ::UnhookWindowsHookEx(g_thread_mouse_hook);
        g_thread_mouse_hook = nullptr;
    }
    if (g_hooked_root_menu == this) {
        g_hooked_root_menu = nullptr;
    }
}

LRESULT CALLBACK PopupMenuWindow::ThreadKeyboardHookProc(
    int code,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    const HHOOK cur_hook = g_thread_keyboard_hook;
    if (code == HC_ACTION && g_hooked_root_menu != nullptr && g_hooked_root_menu->IsMenuOpen()) {
        const uint32_t vk = static_cast<uint32_t>(wparam);
        if (IsModifierKey(vk)) {
            return ::CallNextHookEx(cur_hook, code, wparam, lparam);
        }

        const uint32_t flags = static_cast<uint32_t>(lparam);
        const bool is_key_up = (flags & 0x80000000u) != 0;
        const bool is_repeat = (flags & 0x40000000u) != 0;
        const bool alt = ((flags & 0x20000000u) != 0) || ((::GetKeyState(VK_MENU) & 0x8000) != 0);
        const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;

        // Allow system window switching / closing and auto-dismiss the popup menu.
        if (alt && (vk == VK_TAB || vk == VK_F4)) {
            if (!is_key_up) {
                g_hooked_root_menu->Dismiss();
            }
            return ::CallNextHookEx(cur_hook, code, wparam, lparam);
        }

        if (!is_key_up) {
            (void)g_hooked_root_menu->HandleKeyboardInput(vk, ctrl, alt, shift, is_repeat);
        }
        return 1;
    }
    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
}

LRESULT CALLBACK PopupMenuWindow::ThreadMouseHookProc(
    int code,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    const HHOOK cur_hook = g_thread_mouse_hook;
    if (code == HC_ACTION && lparam != 0 && g_hooked_root_menu != nullptr &&
        g_hooked_root_menu->IsMenuOpen()) {
        const auto* mhs = reinterpret_cast<const MOUSEHOOKSTRUCT*>(lparam);
        const PointI pt{mhs->pt.x, mhs->pt.y};

        const bool is_left_down = (wparam == WM_LBUTTONDOWN || wparam == WM_LBUTTONDBLCLK);
        const bool is_right_down = (wparam == WM_RBUTTONDOWN || wparam == WM_RBUTTONDBLCLK);
        const bool is_any_button_down =
            is_left_down ||
            is_right_down ||
            wparam == WM_MBUTTONDOWN || wparam == WM_MBUTTONDBLCLK ||
            wparam == WM_XBUTTONDOWN || wparam == WM_XBUTTONDBLCLK ||
            wparam == WM_NCLBUTTONDOWN || wparam == WM_NCLBUTTONDBLCLK ||
            wparam == WM_NCRBUTTONDOWN || wparam == WM_NCRBUTTONDBLCLK ||
            wparam == WM_NCMBUTTONDOWN || wparam == WM_NCMBUTTONDBLCLK;

        if (is_any_button_down) {
            if (!g_hooked_root_menu->ContainsScreenPointInHierarchy(pt)) {
                const RectI exclude_rc = g_hooked_root_menu->active_placement_.exclude_rect;
                const bool toggle_on_right = g_hooked_root_menu->active_placement_.toggle_on_right_click;
                const bool clicked_toggle_anchor = !exclude_rc.IsEmpty() && exclude_rc.Contains(pt);
                bool clicked_sibling_passthrough = false;
                if (is_left_down && !clicked_toggle_anchor) {
                    for (const RectI& rc : g_hooked_root_menu->active_placement_.sibling_passthrough_rects) {
                        if (!rc.IsEmpty() && rc.Contains(pt)) {
                            clicked_sibling_passthrough = true;
                            break;
                        }
                    }
                }
                g_hooked_root_menu->Dismiss();
                // Align with native Win11 modal menu semantics: consume outside
                // left/middle/X/non-client clicks on dismiss so closing the menu never
                // clicks through to launch an item or toggle a control underneath.
                // Exceptions:
                // 1) Client right-clicks pass through (unless toggling an anchor) so users
                //    can directly open another item's context menu in one click.
                // 2) Left-clicks on declared sibling menu-anchor buttons pass through so
                //    users can switch directly between sibling dropdown menus in one click.
                const bool allow_passthrough =
                    (is_right_down && !(clicked_toggle_anchor && toggle_on_right)) ||
                    clicked_sibling_passthrough;
                if (!allow_passthrough) {
                    return 1;
                }
            }
        } else if (wparam == WM_MOUSEMOVE || wparam == WM_NCMOUSEMOVE) {
            g_hooked_root_menu->last_observed_cursor_pt_ = pt;
            g_hooked_root_menu->ReconcileSubmenuWithCursorScreenPoint(pt);
            // Align with native Win11 modal context-menu semantics: suppress mouse-move
            // hover/tooltip updates on underlying windows while a menu is open, while
            // letting messages targeted at any open menu/submenu HWND (including captured
            // scrollbar drags) flow normally.
            if (!g_hooked_root_menu->ContainsHwndInHierarchy(mhs->hwnd)) {
                return 1;
            }
        } else if (wparam == WM_MOUSEWHEEL || wparam == WM_MOUSEHWHEEL) {
            if (wparam == WM_MOUSEWHEEL) {
                if (auto* target_menu = g_hooked_root_menu->FindMenuContainingScreenPoint(pt)) {
                    if (target_menu->max_scroll_y_dip_ > 0.5f) {
                        if (mhs->hwnd == target_menu->GetHwnd()) {
                            return ::CallNextHookEx(cur_hook, code, wparam, lparam);
                        }
                        const auto* mhs_ex = reinterpret_cast<const MOUSEHOOKSTRUCTEX*>(lparam);
                        const int16_t wheel_raw = static_cast<int16_t>(HIWORD(mhs_ex->mouseData));
                        const float notches =
                            static_cast<float>(wheel_raw) / static_cast<float>(WHEEL_DELTA);
                        target_menu->HandleWheelInput(notches, wheel_raw);
                        return 1;
                    }
                }
            }
            // Align with native Win11 modal context-menu semantics: block vertical and
            // horizontal wheel scrolling anywhere outside an open menu (and prevent
            // scroll-chaining out of non-scrollable menus onto underlying windows).
            return 1;
        }
    }
    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
}

void PopupMenuWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    widget_host_.SetDpi(new_dpi);
    if (is_applying_geometry_) {
        return;
    }
    if (is_open_) {
        if (!is_submenu_) {
            LayoutAndPositionRoot(active_placement_);
        } else {
            is_applying_geometry_ = true;
            SetBounds(suggested_rect, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
            is_applying_geometry_ = false;
            target_bounds_px_ = suggested_rect;
            (void)surface_.Resize(suggested_rect.Width(), suggested_rect.Height(), new_dpi);
            const SizeF size_dip = surface_.GetSizeDip();
            if (canvas_widget_) {
                canvas_widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
            }
            widget_host_.UpdateLayout(size_dip);
        }
        PaintMenuFrame();
    }
}

void PopupMenuWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_open_) {
        PaintMenuFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

std::optional<LRESULT> PopupMenuWindow::HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }

    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        if (root_menu_ != nullptr) {
            const uint32_t vk = static_cast<uint32_t>(wparam);
            if (!IsModifierKey(vk)) {
                const uint32_t flags = static_cast<uint32_t>(lparam);
                const bool is_repeat = (flags & 0x40000000u) != 0;
                const bool alt = ((flags & 0x20000000u) != 0) || ((::GetKeyState(VK_MENU) & 0x8000) != 0);
                const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
                const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (root_menu_->HandleKeyboardInput(vk, ctrl, alt, shift, is_repeat)) {
                    return 0;
                }
            }
        }
    }

    if (msg == WM_SYSCHAR) {
        return 0;
    }

    if (!is_submenu_ && msg == WM_TIMER && wparam == kTimerIdOutsideWatch && is_open_) {
        const HWND cur_fg = ::GetForegroundWindow();
        if (cur_fg != initial_foreground_hwnd_ &&
            cur_fg != owner_hwnd_ &&
            cur_fg != GetHwnd() &&
            (!child_submenu_ || cur_fg != child_submenu_->GetHwnd())) {
            Dismiss();
            return 0;
        }

        const uint32_t cur_mask = QueryPhysicalMouseMask();
        const uint32_t newly_pressed = cur_mask & ~prev_mouse_mask_;
        prev_mouse_mask_ = cur_mask;

        POINT pt{};
        const bool has_cursor = (::GetCursorPos(&pt) != FALSE);
        const PointI cursor_pt{pt.x, pt.y};

        if (newly_pressed != 0 && has_cursor) {
            if (!ContainsScreenPointInHierarchy(cursor_pt)) {
                bool handled_by_own_thread_hook = false;
                if (HWND under_pt = ::WindowFromPoint(pt); under_pt != nullptr) {
                    const DWORD cur_tid = ::GetCurrentThreadId();
                    if (::GetWindowThreadProcessId(under_pt, nullptr) == cur_tid) {
                        bool foreign_capture = false;
                        if (cur_fg != nullptr) {
                            const DWORD fg_tid = ::GetWindowThreadProcessId(cur_fg, nullptr);
                            if (fg_tid != 0 && fg_tid != cur_tid) {
                                GUITHREADINFO gti{};
                                gti.cbSize = sizeof(gti);
                                foreign_capture =
                                    (::GetGUIThreadInfo(fg_tid, &gti) != FALSE) &&
                                    (gti.hwndCapture != nullptr);
                            }
                        }
                        handled_by_own_thread_hook = !foreign_capture;
                    }
                }
                if (!handled_by_own_thread_hook) {
                    Dismiss();
                    return 0;
                }
            }
        }

        if (has_cursor && cursor_pt != last_observed_cursor_pt_) {
            last_observed_cursor_pt_ = cursor_pt;
            ReconcileSubmenuWithCursorScreenPoint(cursor_pt);
        }
        return 0;
    }

    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        if (is_open_ && surface_.HasDirtyRegion()) {
            const bool defer_to_wm_paint =
                ((msg == WM_MOUSEMOVE) &&
                 ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                (msg == WM_MOUSEWHEEL) ||
                (msg == WM_MOUSEHWHEEL) ||
                (msg == WM_TIMER);
            if (!defer_to_wm_paint) {
                PaintMenuFrame();
            }
        }
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

} // namespace liteshell::ui
