#include "TaskbarContextMenus.h"
#include "WorkspaceManager.h"

#include "common/I18n.h"
#include "os/input/InputHookThread.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/InputSettingsService.h"
#include "os/system/PowerAndSession.h"
#include "os/system/ProcessLauncher.h"
#include "os/system/UiAccessClient.h"
#include "shell_view/AppCatalogBridge.h"
#include "shell_view/IconExtractionPipeline.h"
#include "shell_view/PinnedItemsManager.h"
#include "ui/LayoutEngine.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/PopupMenuWindow.h"

#include <propkey.h>

namespace liteshell::modules::taskbar {

namespace {

constexpr wchar_t kTaskbarContextMenuWindowClass[] = L"LiteShell_TaskbarContextMenuWnd";
constexpr wchar_t kTaskbarSubmenuWindowClass[] = L"LiteShell_TaskbarSubmenuWnd";
constexpr UINT_PTR kTimerIdOutsideWatch = 0x3301;

thread_local HHOOK g_taskbar_menu_keyboard_hook = nullptr;
thread_local HHOOK g_taskbar_menu_mouse_hook = nullptr;
thread_local TaskbarContextMenus* g_hooked_taskbar_menu = nullptr;

[[nodiscard]] bool IsModifierOnlyKey(uint32_t vk) noexcept {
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
            return true;
        default:
            return false;
    }
}

[[nodiscard]] constexpr int32_t ClampMenuIntSafe(int32_t val, int32_t lo, int32_t hi) noexcept {
    return (hi < lo) ? lo : std::clamp(val, lo, hi);
}

[[nodiscard]] std::wstring SelectZhEn(std::wstring_view zh, std::wstring_view en) {
    return std::wstring(TrZhEn(zh, en));
}

[[nodiscard]] bool EndsWithCaseInsensitiveMenu(
    std::wstring_view str,
    std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(str.substr(str.size() - suffix.size()), suffix);
}

[[nodiscard]] bool IsExplorerBinaryTargetMenu(std::wstring_view target) noexcept {
    return EndsWithCaseInsensitiveMenu(target, L"\\explorer.exe") ||
           EndsWithCaseInsensitiveMenu(target, L"/explorer.exe") ||
           EqualsCaseInsensitiveAsciiW(target, L"explorer.exe");
}

[[nodiscard]] bool IsHostBinaryTargetMenu(std::wstring_view target) noexcept {
    if (EqualsCaseInsensitiveAsciiW(target, kHostExecutableName)) {
        return true;
    }
    const size_t suffix_len = std::wstring_view(kHostExecutableName).size();
    return target.size() > suffix_len &&
           (target[target.size() - suffix_len - 1] == L'\\' ||
            target[target.size() - suffix_len - 1] == L'/') &&
           EndsWithCaseInsensitiveMenu(target, kHostExecutableName);
}

[[nodiscard]] bool IsControlPanelGroupMenu(const TaskbarAppGroup& group) noexcept {
    if (IsControlPanelAumid(group.aumid) ||
        IsControlPanelAumid(group.pinned_item.aumid) ||
        shell_view::IsControlPanelVirtualPath(group.pinned_item.target) ||
        shell_view::IsControlPanelVirtualPath(group.exe_or_target_path) ||
        (shell_view::IsControlPanelExecutablePath(group.pinned_item.target) &&
         group.pinned_item.args.empty()) ||
        (shell_view::IsControlPanelExecutablePath(group.exe_or_target_path) &&
         group.pinned_item.args.empty())) {
        return true;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (IsControlPanelAumid(primary->aumid)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool IsSettingsGroupMenu(const TaskbarAppGroup& group) noexcept {
    if (EqualsCaseInsensitiveAsciiW(group.aumid, kSettingsAumid) ||
        EqualsCaseInsensitiveAsciiW(group.pinned_item.aumid, kSettingsAumid) ||
        EqualsCaseInsensitiveAsciiW(group.pinned_item.target, kSettingsTargetUri) ||
        EqualsCaseInsensitiveAsciiW(group.exe_or_target_path, kSettingsTargetUri)) {
        return true;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (EqualsCaseInsensitiveAsciiW(primary->aumid, kSettingsAumid)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring ResolveGroupTargetOrAumid(const TaskbarAppGroup& group) {
    if (IsSettingsGroupMenu(group)) {
        return std::wstring(kSettingsTargetUri);
    }
    if (IsControlPanelGroupMenu(group)) {
        if (group.is_pinned && !group.pinned_item.target.empty() &&
            !IsExplorerBinaryTargetMenu(group.pinned_item.target)) {
            return group.pinned_item.target;
        }
        return std::wstring(shell_view::kVirtualPathControlPanel);
    }
    if (group.aumid == kFileManagerAumid ||
        group.pinned_item.aumid == kFileManagerAumid ||
        (group.is_pinned && IsHostBinaryTargetMenu(group.pinned_item.target))) {
        if (group.is_pinned && !group.pinned_item.target.empty() &&
            group.pinned_item.type == "folder" &&
            !IsHostBinaryTargetMenu(group.pinned_item.target) &&
            !IsExplorerBinaryTargetMenu(group.pinned_item.target)) {
            return group.pinned_item.target;
        }
        return std::wstring(shell_view::kVirtualPathThisPc);
    }
    if (group.is_pinned) {
        if (group.is_uwp && !group.pinned_item.aumid.empty()) {
            return group.pinned_item.aumid;
        }
        if (!group.pinned_item.target.empty()) {
            return group.pinned_item.target;
        }
        if (!group.pinned_item.aumid.empty()) {
            return group.pinned_item.aumid;
        }
    }
    if (group.is_uwp && !group.aumid.empty()) {
        return group.aumid;
    }
    if (!group.exe_or_target_path.empty()) {
        return group.exe_or_target_path;
    }
    if (!group.aumid.empty()) {
        return group.aumid;
    }
    if (const auto* primary = group.GetPrimaryInstance()) {
        if (group.is_uwp && !primary->aumid.empty()) {
            return primary->aumid;
        }
        if (!primary->exe_path.empty()) {
            return primary->exe_path;
        }
        if (!primary->aumid.empty()) {
            return primary->aumid;
        }
    }
    return {};
}

} // namespace

// ============================================================================
// TaskbarContextMenus::MenuListWidget
// ============================================================================

class TaskbarContextMenus::MenuListWidget : public ui::Widget {
public:
    explicit MenuListWidget(TaskbarContextMenus* owner) : owner_(owner) {
        SetId("taskbar.context_menu_list");
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!ctx.IsValid() || !owner_) {
            return;
        }

        const RectF local = GetLocalBounds();
        const float op = ctx.accumulated_opacity;

        {
            ColorRgba bg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BgElevated);
            float radius = 8.0f;
            if (owner_->ctx_.themeManager != nullptr) {
                const auto theme = owner_->ctx_.themeManager->GetResolvedTheme();
                radius = theme.corner_radius_dip;
                bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
                    theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, true);
            }
            bg_col.a *= op;
            if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
                const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
                    D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                    radius,
                    radius);
                ctx.dc->FillRoundedRectangle(bg_rr, bg_br);
            }
        }

        ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                D2D1::RectF(0.5f, 0.5f, local.Width() - 0.5f, local.Height() - 0.5f),
                8.0f,
                8.0f);
            ctx.dc->DrawRoundedRectangle(outer_rr, border_br, 1.0f);
        }

        const float scroll_y = owner_->scroll_y_dip_;
        const bool scrollable = (owner_->max_scroll_y_dip_ > 0.5f);
        if (scrollable) {
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(
                    kOuterPaddingDip,
                    kOuterPaddingDip,
                    local.Width() - kOuterPaddingDip,
                    local.Height() - kOuterPaddingDip),
                D2D1_ANTIALIAS_MODE_ALIASED);
        }

        for (size_t i = 0; i < owner_->items_.size(); ++i) {
            const auto& item = owner_->items_[i];
            const RectF rc = RectF::FromXYWH(
                item.item_rect_dip.left,
                item.item_rect_dip.top - scroll_y,
                item.item_rect_dip.Width() - (scrollable ? 6.0f : 0.0f),
                item.item_rect_dip.Height());
            if (rc.bottom < 0.0f || rc.top > local.Height()) {
                continue;
            }

            if (item.is_separator) {
                if (auto* sep_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                    const float y = std::floor(rc.Center().y) + 0.5f;
                    ctx.dc->DrawLine(
                        D2D1::Point2F(rc.left + 8.0f, y),
                        D2D1::Point2F(rc.right - 8.0f, y),
                        sep_br,
                        1.0f);
                }
                continue;
            }

            if (item.is_header) {
                const float text_left = rc.left + 10.0f;
                const float text_right = rc.right - 10.0f;
                if (text_right > text_left) {
                    if (auto layout = ctx.brushes->CreateTextLayout(
                            item.label,
                            core::TextFormatRole::Caption,
                            text_right - text_left,
                            rc.Height(),
                            true)) {
                        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        if (auto* sec_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(text_left, rc.top),
                                layout.Get(),
                                sec_br);
                        }
                    }
                }
                continue;
            }

            const bool has_submenu = !item.submenu_items.empty();
            const bool submenu_open_here =
                has_submenu && owner_->open_submenu_parent_index_.has_value() &&
                *owner_->open_submenu_parent_index_ == i;
            const bool hovered =
                (owner_->hovered_index_.has_value() && *owner_->hovered_index_ == i) ||
                submenu_open_here;
            const bool pressed =
                (owner_->pressed_index_.has_value() && *owner_->pressed_index_ == i);

            if (hovered || pressed) {
                auto* plate_br = ctx.brushes->GetBrush(
                    pressed ? core::ThemeBrushRole::PressedOverlay
                            : core::ThemeBrushRole::HoverOverlay);
                if (plate_br) {
                    const D2D1_ROUNDED_RECT item_rr = D2D1::RoundedRect(
                        D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                        kItemCornerRadiusDip,
                        kItemCornerRadiusDip);
                    ctx.dc->FillRoundedRectangle(item_rr, plate_br);
                }
            }

            const core::ThemeBrushRole fg_role =
                item.is_danger ? core::ThemeBrushRole::Danger
                               : core::ThemeBrushRole::TextPrimary;

            // Left icon or checkmark column (28 DIP wide)
            const RectF icon_col_rc{rc.left + 4.0f, rc.top, rc.left + 30.0f, rc.bottom};
            if (item.is_checked) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::CheckMark,
                    icon_col_rc,
                    core::ThemeBrushRole::AccentTextFill,
                    14.0f);
            } else if (item.bitmap_icon != nullptr) {
                constexpr float kTargetIconDip = 16.0f;
                const RectF icon_box_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                    RectF::FromXYWH(
                        icon_col_rc.Center().x - kTargetIconDip * 0.5f,
                        icon_col_rc.Center().y - kTargetIconDip * 0.5f,
                        kTargetIconDip,
                        kTargetIconDip),
                    ctx.dpi);
                const D2D1_SIZE_U bmp_px = item.bitmap_icon->GetPixelSize();
                const D2D1_SIZE_F bmp_sz = item.bitmap_icon->GetSize();
                const bool is_square_bmp = (bmp_px.width == bmp_px.height);
                const RectF draw_rc = is_square_bmp
                                          ? icon_box_rc
                                          : ui::LayoutEngine::FitBitmapRectInSlot(
                                                icon_box_rc,
                                                bmp_sz.width,
                                                bmp_sz.height,
                                                ui::AspectFitVerticalAlign::Center,
                                                ctx.dpi);
                const uint32_t dest_w_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Width(), ctx.dpi)));
                const uint32_t dest_h_px =
                    static_cast<uint32_t>((std::max)(1, DipToPhysical(draw_rc.Height(), ctx.dpi)));
                const bool exact_1to1 = (bmp_px.width == dest_w_px && bmp_px.height == dest_h_px);
                ctx.dc->DrawBitmap(
                    item.bitmap_icon.Get(),
                    D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom),
                    op,
                    exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                               : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else if (item.has_icon) {
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    item.icon,
                    icon_col_rc,
                    fg_role,
                    14.0f);
            }

            // Label text
            const float right_reserve = has_submenu
                                            ? 28.0f
                                            : (item.shortcut_hint.empty() ? 10.0f : 52.0f);
            const float text_left = rc.left + 34.0f;
            const float text_right = rc.right - right_reserve;
            if (text_right > text_left) {
                if (auto layout = ctx.brushes->CreateTextLayout(
                        item.label,
                        core::TextFormatRole::Body,
                        text_right - text_left,
                        rc.Height(),
                        true)) {
                    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (auto* fg_br = ctx.brushes->GetBrush(fg_role)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(text_left, rc.top),
                            layout.Get(),
                            fg_br);
                    }
                }
            }

            // Submenu indicator chevron or shortcut hint on the right
            if (has_submenu) {
                const RectF chev_rc{rc.right - 24.0f, rc.top, rc.right - 6.0f, rc.bottom};
                ctx.brushes->DrawIconGlyph(
                    ctx.dc,
                    core::FluentIconGlyph::ChevronRight,
                    chev_rc,
                    core::ThemeBrushRole::TextSecondary,
                    11.0f);
            } else if (!item.shortcut_hint.empty()) {
                const RectF hint_rc{rc.right - 50.0f, rc.top, rc.right - 10.0f, rc.bottom};
                if (auto hint_layout = ctx.brushes->CreateTextLayout(
                        item.shortcut_hint,
                        core::TextFormatRole::Caption,
                        hint_rc.Width(),
                        hint_rc.Height(),
                        false)) {
                    hint_layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                    hint_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (auto* sec_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextSecondary)) {
                        ctx.dc->DrawTextLayout(
                            D2D1::Point2F(hint_rc.left, hint_rc.top),
                            hint_layout.Get(),
                            sec_br);
                    }
                }
            }
        }

        if (scrollable) {
            ctx.dc->PopAxisAlignedClip();

            const float track_top = kOuterPaddingDip + 2.0f;
            const float track_h =
                (std::max)(20.0f, local.Height() - (kOuterPaddingDip + 2.0f) * 2.0f);
            const float total_content_h = local.Height() + owner_->max_scroll_y_dip_;
            const float thumb_h =
                (std::max)(22.0f, track_h * (local.Height() / total_content_h));
            const float ratio = owner_->scroll_y_dip_ / owner_->max_scroll_y_dip_;
            const float thumb_y = track_top + (track_h - thumb_h) * ratio;
            if (auto* sb_br = ctx.brushes->GetOrCreateSolidBrush(
                    ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextSecondary)
                        .WithAlpha(0.45f))) {
                const D2D1_ROUNDED_RECT sb_rr = D2D1::RoundedRect(
                    D2D1::RectF(
                        local.Width() - 6.0f, thumb_y, local.Width() - 2.5f, thumb_y + thumb_h),
                    1.75f,
                    1.75f);
                ctx.dc->FillRoundedRectangle(sb_rr, sb_br);
            }
        }
    }

    void OnMouseMove(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        const PointF content_pt{
            event.local_pos_dip.x,
            event.local_pos_dip.y + owner_->scroll_y_dip_,
        };
        std::optional<size_t> hit;
        for (size_t i = 0; i < owner_->items_.size(); ++i) {
            if (!owner_->items_[i].IsNonInteractive() &&
                owner_->items_[i].item_rect_dip.Contains(content_pt)) {
                hit = i;
                break;
            }
        }
        const bool needs_submenu_open =
            hit.has_value() && *hit < owner_->items_.size() &&
            !owner_->items_[*hit].submenu_items.empty() &&
            (!owner_->open_submenu_parent_index_.has_value() ||
             *owner_->open_submenu_parent_index_ != *hit);
        if (hit != owner_->hovered_index_ || needs_submenu_open) {
            owner_->hovered_index_ = hit;
            if (hit.has_value() && *hit < owner_->items_.size()) {
                if (!owner_->items_[*hit].submenu_items.empty()) {
                    owner_->OpenSubmenuForIndex(*hit);
                } else {
                    owner_->CloseSubmenu();
                }
            } else if (owner_->open_submenu_parent_index_.has_value()) {
                POINT cur_pt{};
                if (::GetCursorPos(&cur_pt) != FALSE) {
                    if (!owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(PointI{cur_pt.x, cur_pt.y})) {
                        owner_->CloseSubmenu();
                    } else {
                        owner_->hovered_index_ = owner_->open_submenu_parent_index_;
                    }
                } else {
                    owner_->CloseSubmenu();
                }
            }
            Invalidate();
        } else if (!hit.has_value() && owner_->open_submenu_parent_index_.has_value()) {
            POINT cur_pt{};
            if (::GetCursorPos(&cur_pt) != FALSE &&
                !owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(PointI{cur_pt.x, cur_pt.y})) {
                owner_->CloseSubmenu();
                Invalidate();
            }
        }
        event.handled = true;
    }

    void OnMouseLeave(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        owner_->pressed_index_.reset();
        POINT cur_pt{};
        const bool has_cursor = (::GetCursorPos(&cur_pt) != FALSE);
        const PointI screen_pt = has_cursor ? PointI{cur_pt.x, cur_pt.y} : PointI{-32000, -32000};

        if (owner_->open_submenu_parent_index_.has_value()) {
            if (has_cursor && owner_->IsScreenPointInOpenSubmenuKeepAliveRegion(screen_pt)) {
                owner_->hovered_index_ = owner_->open_submenu_parent_index_;
                Invalidate();
            } else {
                owner_->hovered_index_.reset();
                owner_->CloseSubmenu();
                Invalidate();
            }
        } else if (owner_->hovered_index_.has_value()) {
            owner_->hovered_index_.reset();
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        if (event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) {
            owner_->pressed_index_ = owner_->hovered_index_;
            Invalidate();
        }
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (!owner_) {
            return;
        }
        const auto down_idx = owner_->pressed_index_;
        owner_->pressed_index_.reset();
        Invalidate();

        if ((event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) &&
            owner_->hovered_index_.has_value() &&
            owner_->hovered_index_ == down_idx) {
            const size_t idx = *owner_->hovered_index_;
            if (idx < owner_->items_.size() && !owner_->items_[idx].IsNonInteractive()) {
                if (!owner_->items_[idx].submenu_items.empty()) {
                    owner_->OpenSubmenuForIndex(idx);
                } else {
                    auto action = owner_->items_[idx].on_invoke;
                    owner_->DismissMenu();
                    if (action) {
                        action();
                    }
                }
            }
        }
        event.handled = true;
    }

private:
    TaskbarContextMenus* owner_ = nullptr;
};

// ============================================================================
// TaskbarContextMenus::SubmenuPopupWindow (Secondary Cascading Submenu)
// ============================================================================

class TaskbarContextMenus::SubmenuPopupWindow : public os::Win32Window {
public:
    explicit SubmenuPopupWindow(TaskbarContextMenus* owner) : owner_(owner) {}
    ~SubmenuPopupWindow() noexcept override {
        Shutdown();
    }

    bool Initialize(const ShellHostContext& ctx) {
        ctx_ = ctx;

        os::WindowCreateParams params{};
        params.class_name = kTaskbarSubmenuWindowClass;
        params.window_name = L"LiteShell Taskbar Submenu";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        params.bounds = RectI{0, 0, 184, 140};

        if (!Create(params)) {
            return false;
        }
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 184, 140, GetDpi())) {
            Destroy();
            return false;
        }

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);
        widget_host_.SetDpi(GetDpi());
        widget_host_.SetInvalidateCallback([this](const RectF&) {
            if (is_open_) {
                PaintFrame();
            }
        });

        widget_ = std::make_shared<SubmenuListWidget>(this);
        widget_host_.SetRootWidget(widget_);
        ApplyMaterial();
        return true;
    }

    void Shutdown() noexcept {
        Close();
        widget_host_.SetRootWidget(nullptr);
        widget_.reset();
        items_.clear();
        surface_.Shutdown();
        Destroy();
        owner_ = nullptr;
        ctx_ = {};
    }

    void ApplyMaterial() {
        if (!IsValid()) {
            return;
        }
        if (ctx_.themeManager) {
            backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
                GetHwnd(), core::ShellSurfaceKind::Flyout, true);
        } else {
            backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
            SetCornerPreference(os::WindowCornerMode::Round);
        }
        if (is_open_) {
            widget_host_.InvalidateAll();
            PaintFrame();
        }
    }

    void OnDeviceLostRecovered() {
        if (surface_.RecreateSurfaceResources() && is_open_) {
            widget_host_.InvalidateAll();
            PaintFrame();
        }
    }

    void ShowSubmenu(
        std::vector<MenuItemEntry> items,
        const RectI& parent_menu_bounds,
        const RectI& parent_item_screen_rect,
        HMONITOR monitor,
        bool select_first_item = false) {
        if (!IsValid() || items.empty()) {
            return;
        }

        items_ = std::move(items);
        hovered_idx_.reset();
        pressed_idx_.reset();
        if (select_first_item) {
            for (size_t i = 0; i < items_.size(); ++i) {
                if (!items_[i].is_separator) {
                    hovered_idx_ = i;
                    break;
                }
            }
        }

        const HMONITOR mon =
            monitor ? monitor
                    : ::MonitorFromPoint(
                          POINT{parent_menu_bounds.left, parent_menu_bounds.top},
                          MONITOR_DEFAULTTOPRIMARY);
        const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(mon);
        widget_host_.SetDpi(dpi);

        float sub_width_dip = kMenuWidthSubmenuDip;
        for (const auto& item : items_) {
            if (item.is_separator) {
                continue;
            }
            const float label_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
                widget_host_.GetBrushes(), item.label, core::TextFormatRole::Body, 600.0f));
            const float row_needed = kOuterPaddingDip * 2.0f + 34.0f + label_w + 12.0f;
            sub_width_dip = (std::max)(sub_width_dip, row_needed);
        }
        sub_width_dip = std::clamp(sub_width_dip, kMenuWidthSubmenuDip, 260.0f);

        float y_dip = kOuterPaddingDip;
        for (auto& item : items_) {
            const float h_dip = item.is_separator ? kSeparatorHeightDip : kItemHeightDip;
            item.item_rect_dip = RectF::FromXYWH(
                kOuterPaddingDip,
                y_dip,
                sub_width_dip - kOuterPaddingDip * 2.0f,
                h_dip);
            y_dip += h_dip;
        }
        const float total_h_dip = y_dip + kOuterPaddingDip;
        float visible_h_dip = total_h_dip;
        scroll_y_dip_ = 0.0f;
        max_scroll_y_dip_ = 0.0f;

        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        const bool has_mon_info = (::GetMonitorInfoW(mon, &mi) != FALSE);
        const int32_t margin_px = DipToPhysical(6.0f, dpi);
        if (has_mon_info) {
            const float scale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
            const int32_t max_work_h_px = (std::max)(
                DipToPhysical(160.0f, dpi),
                static_cast<int32_t>(mi.rcWork.bottom - mi.rcMonitor.top) - margin_px * 2);
            const float max_h_dip = static_cast<float>(max_work_h_px) / scale;
            if (total_h_dip > max_h_dip) {
                visible_h_dip = max_h_dip;
                max_scroll_y_dip_ = (std::max)(0.0f, total_h_dip - visible_h_dip);
            }
        }
        smooth_scroll_.Cancel(&widget_host_, 0.0f);
        smooth_scroll_.UpdateBounds(&widget_host_, 0.0f, max_scroll_y_dip_);

        const int32_t w_px = (std::max)(112, DipToPhysical(sub_width_dip, dpi));
        const int32_t h_px = (std::max)(44, DipToPhysical(visible_h_dip, dpi));
        const int32_t gap_px = DipToPhysical(4.0f, dpi);

        int32_t x_px = parent_menu_bounds.right + gap_px;
        int32_t y_px = parent_item_screen_rect.bottom - h_px;

        if (has_mon_info) {
            if (x_px + w_px > mi.rcMonitor.right - margin_px) {
                x_px = parent_menu_bounds.left - w_px - gap_px;
            }
            x_px = ClampMenuIntSafe(
                x_px,
                static_cast<int32_t>(mi.rcMonitor.left) + margin_px,
                static_cast<int32_t>(mi.rcMonitor.right) - w_px - margin_px);
            y_px = ClampMenuIntSafe(
                y_px,
                static_cast<int32_t>(mi.rcMonitor.top) + margin_px,
                static_cast<int32_t>(mi.rcWork.bottom) - h_px - margin_px);
        }

        static constexpr uint64_t kSubmenuAnimTag = 0x5B4D0001ULL;
        widget_host_.GetAnimations().CancelByOwnerTag(kSubmenuAnimTag, false);

        const RectI target_bounds = RectI::FromXYWH(x_px, y_px, w_px, h_px);
        target_bounds_px_ = target_bounds;

        SetBounds(target_bounds, SWP_NOACTIVATE);
        surface_.Resize(w_px, h_px, dpi);
        const SizeF size_dip = surface_.GetSizeDip();
        if (widget_) {
            widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
            widget_->SetOpacity(1.0f);
        }
        widget_host_.UpdateLayout(size_dip);
        widget_host_.InvalidateAll();

        is_open_ = true;
        PaintFrame();
        surface_.WaitForPendingGpuWork();
        Show(SW_SHOWNOACTIVATE);
        SetZOrder(HWND_TOPMOST);
    }

    void Close() noexcept {
        if (!is_open_ && !IsVisible()) {
            return;
        }
        smooth_scroll_.Cancel(&widget_host_, 0.0f);
        scroll_y_dip_ = 0.0f;
        widget_host_.GetAnimations().CancelAll(false);
        if (widget_) {
            widget_->SetOpacity(1.0f);
        }
        is_open_ = false;
        is_mouse_inside_ = false;
        hovered_idx_.reset();
        pressed_idx_.reset();
        if (IsValid() && IsVisible()) {
            Hide();
        }
        surface_.SuspendSurfaceResources();
    }

    [[nodiscard]] bool IsOpen() const noexcept { return is_open_ && IsVisible(); }

    void MoveSelection(int delta, bool to_edge = false) {
        if (!is_open_ || items_.empty()) {
            return;
        }
        std::vector<size_t> selectable;
        selectable.reserve(items_.size());
        for (size_t i = 0; i < items_.size(); ++i) {
            if (!items_[i].is_separator) {
                selectable.push_back(i);
            }
        }
        if (selectable.empty()) {
            return;
        }
        if (to_edge) {
            hovered_idx_ = (delta < 0) ? selectable.front() : selectable.back();
        } else if (!hovered_idx_.has_value()) {
            hovered_idx_ = (delta < 0) ? selectable.back() : selectable.front();
        } else {
            size_t pos = 0;
            for (size_t i = 0; i < selectable.size(); ++i) {
                if (selectable[i] == *hovered_idx_) {
                    pos = i;
                    break;
                }
            }
            const size_t n = selectable.size();
            const size_t next_pos = (delta < 0) ? ((pos + n - 1) % n) : ((pos + 1) % n);
            hovered_idx_ = selectable[next_pos];
        }
        if (hovered_idx_.has_value() && max_scroll_y_dip_ > 0.5f) {
            const RectF& rc = items_[*hovered_idx_].item_rect_dip;
            const float view_h = surface_.GetSizeDip().height;
            float target_y = scroll_y_dip_;
            if (rc.top - kOuterPaddingDip < target_y) {
                target_y = (std::max)(0.0f, rc.top - kOuterPaddingDip);
            } else if (rc.bottom + kOuterPaddingDip > target_y + view_h) {
                target_y = std::clamp(rc.bottom + kOuterPaddingDip - view_h, 0.0f, max_scroll_y_dip_);
            }
            scroll_y_dip_ = target_y;
            smooth_scroll_.Cancel(&widget_host_, scroll_y_dip_);
        }
        if (widget_) {
            widget_->Invalidate();
        }
        PaintFrame();
    }

    [[nodiscard]] std::function<void()> TakeSelectedAction() {
        if (!is_open_ || !hovered_idx_.has_value() || *hovered_idx_ >= items_.size()) {
            return {};
        }
        const auto& item = items_[*hovered_idx_];
        if (item.is_separator || !item.on_invoke) {
            return {};
        }
        return item.on_invoke;
    }

    [[nodiscard]] std::function<void()> TakeMnemonicAction(wchar_t upper_ch) {
        if (!is_open_ || upper_ch == 0) {
            return {};
        }
        for (const auto& item : items_) {
            if (!item.is_separator && item.mnemonic_key == upper_ch && item.on_invoke) {
                return item.on_invoke;
            }
        }
        return {};
    }
    [[nodiscard]] RectI GetTargetOrWindowBounds() const noexcept {
        return !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
    }

    [[nodiscard]] bool IsScrollable() const noexcept {
        return max_scroll_y_dip_ > 0.5f && widget_ != nullptr;
    }

    void HandleWheelInput(int16_t raw_delta) {
        if (max_scroll_y_dip_ <= 0.5f || !widget_) {
            return;
        }
        const float wheel_delta = static_cast<float>(raw_delta) / static_cast<float>(WHEEL_DELTA);
        const float step = kItemHeightDip * 2.0f;
        smooth_scroll_.HandleWheel(
            widget_.get(),
            scroll_y_dip_,
            max_scroll_y_dip_,
            wheel_delta,
            step,
            [this](float new_y) {
                const float clamped = std::clamp(new_y, 0.0f, max_scroll_y_dip_);
                if (std::abs(clamped - scroll_y_dip_) > 0.05f) {
                    scroll_y_dip_ = clamped;
                    if (widget_) {
                        widget_->Invalidate();
                    }
                }
            },
            raw_delta);
        if (is_open_ && surface_.HasDirtyRegion()) {
            PaintFrame();
        }
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override {
        if (msg == WM_MOUSEACTIVATE) {
            return MA_NOACTIVATE;
        }
        if (msg == WM_MOUSEMOVE) {
            if (!is_mouse_inside_) {
                is_mouse_inside_ = true;
                if (owner_) {
                    owner_->is_submenu_hovered_ = true;
                    owner_->NotifyCombinedHoverState();
                }
            }
        } else if (msg == WM_MOUSELEAVE) {
            if (is_mouse_inside_) {
                is_mouse_inside_ = false;
                if (owner_) {
                    owner_->is_submenu_hovered_ = false;
                    owner_->NotifyCombinedHoverState();
                    POINT cur_pt{};
                    if (::GetCursorPos(&cur_pt) != FALSE) {
                        owner_->ReconcileSubmenuWithCursorScreenPoint(PointI{cur_pt.x, cur_pt.y});
                    }
                }
            }
        } else if (msg == WM_MOUSEWHEEL) {
            HandleWheelInput(GET_WHEEL_DELTA_WPARAM(wparam));
            return 0;
        } else if (msg == WM_MOUSEHWHEEL) {
            return 0;
        } else if (msg == WM_KEYDOWN) {
            if (wparam == VK_ESCAPE && owner_) {
                owner_->CloseSubmenu();
            }
            return 0;
        } else if (msg == WM_CHAR || msg == WM_SYSCHAR) {
            return 0;
        }

        if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
            ui_res.has_value()) {
            if (is_open_ && surface_.HasDirtyRegion()) {
                const bool defer_to_wm_paint =
                    ((msg == WM_MOUSEMOVE) &&
                     ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                    (msg == WM_TIMER);
                if (!defer_to_wm_paint) {
                    PaintFrame();
                }
            }
            return ui_res;
        }
        return os::Win32Window::HandleMessage(msg, wparam, lparam);
    }

    void OnPaint() override {
        PAINTSTRUCT ps{};
        ::BeginPaint(GetHwnd(), &ps);
        if (is_open_) {
            PaintFrame();
        }
        ::EndPaint(GetHwnd(), &ps);
    }

private:
    class SubmenuListWidget : public ui::Widget {
    public:
        explicit SubmenuListWidget(SubmenuPopupWindow* sub) : sub_(sub) {
            SetId("taskbar.context_submenu_list");
        }

        void OnPaint(const ui::PaintContext& ctx) override {
            if (!ctx.IsValid() || !sub_) {
                return;
            }
            const RectF local = GetLocalBounds();
            const float op = ctx.accumulated_opacity;
            {
                ColorRgba bg_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BgElevated);
                float radius = 8.0f;
                if (sub_->ctx_.themeManager != nullptr) {
                    const auto theme = sub_->ctx_.themeManager->GetResolvedTheme();
                    radius = theme.corner_radius_dip;
                    bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
                        theme, core::ShellSurfaceKind::Flyout, sub_->backdrop_active_, true);
                }
                bg_col.a *= op;
                if (auto* bg_br = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
                    const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
                        D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                        radius,
                        radius);
                    ctx.dc->FillRoundedRectangle(bg_rr, bg_br);
                }
            }
            ColorRgba border_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::BorderSubtle);
            border_col.a *= op;
            if (auto* border_br = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                    D2D1::RectF(0.5f, 0.5f, local.Width() - 0.5f, local.Height() - 0.5f),
                    8.0f,
                    8.0f);
                ctx.dc->DrawRoundedRectangle(outer_rr, border_br, 1.0f);
            }

            const float scroll_y = sub_->scroll_y_dip_;
            const bool scrollable = (sub_->max_scroll_y_dip_ > 0.5f);
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(
                    kOuterPaddingDip,
                    kOuterPaddingDip,
                    local.Width() - kOuterPaddingDip,
                    local.Height() - kOuterPaddingDip),
                D2D1_ANTIALIAS_MODE_ALIASED);

            for (size_t i = 0; i < sub_->items_.size(); ++i) {
                const auto& item = sub_->items_[i];
                const RectF rc = RectF::FromXYWH(
                    item.item_rect_dip.left,
                    item.item_rect_dip.top - scroll_y,
                    item.item_rect_dip.Width() - (scrollable ? 6.0f : 0.0f),
                    item.item_rect_dip.Height());
                if (rc.bottom < 0.0f || rc.top > local.Height()) {
                    continue;
                }
                if (item.is_separator) {
                    if (auto* sep_br = ctx.brushes->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                        const float y = std::floor(rc.Center().y) + 0.5f;
                        ctx.dc->DrawLine(
                            D2D1::Point2F(rc.left + 8.0f, y),
                            D2D1::Point2F(rc.right - 8.0f, y),
                            sep_br,
                            1.0f);
                    }
                    continue;
                }
                const bool hovered = (sub_->hovered_idx_.has_value() && *sub_->hovered_idx_ == i);
                const bool pressed = (sub_->pressed_idx_.has_value() && *sub_->pressed_idx_ == i);

                if (hovered || pressed) {
                    if (auto* plate_br = ctx.brushes->GetBrush(
                            pressed ? core::ThemeBrushRole::PressedOverlay
                                    : core::ThemeBrushRole::HoverOverlay)) {
                        const D2D1_ROUNDED_RECT item_rr = D2D1::RoundedRect(
                            D2D1::RectF(rc.left, rc.top, rc.right, rc.bottom),
                            kItemCornerRadiusDip,
                            kItemCornerRadiusDip);
                        ctx.dc->FillRoundedRectangle(item_rr, plate_br);
                    }
                }

                const RectF icon_col_rc{rc.left + 4.0f, rc.top, rc.left + 30.0f, rc.bottom};
                if (item.has_icon) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        item.icon,
                        icon_col_rc,
                        core::ThemeBrushRole::TextPrimary,
                        14.0f);
                }

                const float text_left = rc.left + 34.0f;
                const float text_right = rc.right - 10.0f;
                if (text_right > text_left) {
                    if (auto layout = ctx.brushes->CreateTextLayout(
                            item.label,
                            core::TextFormatRole::Body,
                            text_right - text_left,
                            rc.Height(),
                            true)) {
                        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        if (auto* fg_br = ctx.brushes->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                            ctx.dc->DrawTextLayout(
                                D2D1::Point2F(text_left, rc.top),
                                layout.Get(),
                                fg_br);
                        }
                    }
                }
            }

            ctx.dc->PopAxisAlignedClip();

            if (scrollable) {
                const float track_top = kOuterPaddingDip + 2.0f;
                const float track_h = (std::max)(20.0f, local.Height() - (kOuterPaddingDip + 2.0f) * 2.0f);
                const float total_content_h = local.Height() + sub_->max_scroll_y_dip_;
                const float thumb_h = (std::max)(22.0f, track_h * (local.Height() / total_content_h));
                const float ratio = sub_->scroll_y_dip_ / sub_->max_scroll_y_dip_;
                const float thumb_y = track_top + (track_h - thumb_h) * ratio;
                if (auto* sb_br = ctx.brushes->GetOrCreateSolidBrush(
                        ctx.brushes->GetBrushColor(core::ThemeBrushRole::TextSecondary).WithAlpha(0.45f))) {
                    const D2D1_ROUNDED_RECT sb_rr = D2D1::RoundedRect(
                        D2D1::RectF(local.Width() - 6.0f, thumb_y, local.Width() - 2.5f, thumb_y + thumb_h),
                        1.75f,
                        1.75f);
                    ctx.dc->FillRoundedRectangle(sb_rr, sb_br);
                }
            }
        }

        void OnMouseMove(ui::MouseEvent& event) override {
            if (!sub_) return;
            const PointF content_pt{event.local_pos_dip.x, event.local_pos_dip.y + sub_->scroll_y_dip_};
            std::optional<size_t> hit;
            for (size_t i = 0; i < sub_->items_.size(); ++i) {
                if (!sub_->items_[i].is_separator &&
                    sub_->items_[i].item_rect_dip.Contains(content_pt)) {
                    hit = i;
                    break;
                }
            }
            if (hit != sub_->hovered_idx_) {
                sub_->hovered_idx_ = hit;
                Invalidate();
            }
            event.handled = true;
        }

        void OnMouseLeave(ui::MouseEvent& event) override {
            if (!sub_) return;
            if (sub_->hovered_idx_.has_value() || sub_->pressed_idx_.has_value()) {
                sub_->hovered_idx_.reset();
                sub_->pressed_idx_.reset();
                Invalidate();
            }
            event.handled = true;
        }

        void OnMouseDown(ui::MouseEvent& event) override {
            if (!sub_) return;
            if (event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) {
                sub_->pressed_idx_ = sub_->hovered_idx_;
                Invalidate();
            }
            event.handled = true;
        }

        void OnMouseUp(ui::MouseEvent& event) override {
            if (!sub_ || !sub_->owner_) return;
            const auto down_idx = sub_->pressed_idx_;
            sub_->pressed_idx_.reset();
            Invalidate();

            if ((event.button == ui::MouseButton::Left || event.button == ui::MouseButton::Right) &&
                sub_->hovered_idx_.has_value() && sub_->hovered_idx_ == down_idx) {
                const size_t idx = *sub_->hovered_idx_;
                if (idx < sub_->items_.size() && !sub_->items_[idx].is_separator) {
                    auto action = sub_->items_[idx].on_invoke;
                    sub_->owner_->DismissMenu();
                    if (action) {
                        action();
                    }
                }
            }
            event.handled = true;
        }

    private:
        SubmenuPopupWindow* sub_ = nullptr;
    };

    void PaintFrame() {
        if (!IsValid() || !is_open_) {
            return;
        }
        (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
    }

    TaskbarContextMenus* owner_ = nullptr;
    ShellHostContext ctx_{};
    bool is_open_ = false;
    bool backdrop_active_ = false;
    bool is_mouse_inside_ = false;
    RectI target_bounds_px_{};
    std::vector<MenuItemEntry> items_;
    std::optional<size_t> hovered_idx_;
    std::optional<size_t> pressed_idx_;
    float scroll_y_dip_ = 0.0f;
    float max_scroll_y_dip_ = 0.0f;
    ui::SmoothScrollController smooth_scroll_;
    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<SubmenuListWidget> widget_;
};

// ============================================================================
// TaskbarContextMenus Implementation
// ============================================================================

TaskbarContextMenus::TaskbarContextMenus() = default;

TaskbarContextMenus::~TaskbarContextMenus() noexcept {
    Shutdown();
}

bool TaskbarContextMenus::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;

    // Defer HWND, SwapChainSurface, MenuListWidget, and SubmenuPopupWindow creation
    // until a context menu or Win+X menu is first opened!
    if (ctx_.eventBus) {
        dismiss_all_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (is_open_ && ev.except != events::FlyoutKind::WinXMenu) {
                    DismissMenu();
                }
            });

        toggle_flyout_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestToggleFlyoutEvent>(
            [this](const events::RequestToggleFlyoutEvent& ev) {
                if (ev.target != events::FlyoutKind::WinXMenu) {
                    if (is_open_) {
                        DismissMenu();
                    }
                    return;
                }

                if (ev.mode == events::FlyoutToggleMode::CloseOnly) {
                    DismissMenu();
                    return;
                }

                RectI btn_rc = os::Win32Window::FromWin32Rect(ev.anchorButtonRect);
                HMONITOR mon = ev.anchorMonitor;
                if (btn_rc.IsEmpty() && start_anchor_provider_cb_) {
                    btn_rc = start_anchor_provider_cb_(&mon);
                }
                const PointI pt{btn_rc.left, btn_rc.top};
                ShowStartWinXMenu(
                    btn_rc,
                    pt,
                    mon,
                    ev.mode == events::FlyoutToggleMode::Toggle);
            });
    }

    return true;
}

bool TaskbarContextMenus::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        os::WindowCreateParams params{};
        params.class_name = kTaskbarContextMenuWindowClass;
        params.window_name = L"LiteShell Taskbar Context Menu";
        params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        params.ex_style =
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        params.bounds = RectI{0, 0, 240, 200};

        if (!Create(params)) {
            return false;
        }
    }

    if (!surface_.IsValid()) {
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 240, 200, GetDpi())) {
            Destroy();
            return false;
        }

        widget_host_.BindWindowAndSurface(
            GetHwnd(),
            &surface_,
            ctx_.renderEngine,
            ctx_.brushFontCache,
            ctx_.texturePool);
        widget_host_.SetDpi(GetDpi());
        widget_host_.SetInvalidateCallback([this](const RectF&) {
            if (is_open_ && surface_.IsValid()) {
                PaintMenuFrame();
            }
        });

        if (!list_widget_) {
            list_widget_ = std::make_shared<MenuListWidget>(this);
        }
        widget_host_.SetRootWidget(list_widget_);
        ApplyThemeAndMaterial();
    }

    return true;
}

bool TaskbarContextMenus::EnsureSubmenuWindow() {
    if (submenu_window_ && submenu_window_->IsValid()) {
        return true;
    }
    submenu_window_ = std::make_unique<SubmenuPopupWindow>(this);
    if (!submenu_window_->Initialize(ctx_)) {
        submenu_window_.reset();
        return false;
    }
    submenu_window_->ApplyMaterial();
    return true;
}

void TaskbarContextMenus::Shutdown() noexcept {
    vis_mode_changed_cb_ = nullptr;
    visibility_changed_cb_ = nullptr;
    hover_changed_cb_ = nullptr;
    start_anchor_provider_cb_ = nullptr;

    DismissMenu();
    dismiss_all_sub_.Reset();
    toggle_flyout_sub_.Reset();

    if (submenu_window_) {
        submenu_window_->Shutdown();
        submenu_window_.reset();
    }

    widget_host_.SetRootWidget(nullptr);
    list_widget_.reset();
    items_.clear();
    surface_.Shutdown();
    Destroy();
    window_tracker_ = nullptr;
    workspace_manager_ = nullptr;
    ctx_ = {};
}

// ============================================================================
// 1. Start Button Right-Click / Win+X Super Menu
// ============================================================================

void TaskbarContextMenus::ShowStartWinXMenu(
    const RectI& start_button_screen_rect,
    PointI screen_pt,
    HMONITOR monitor,
    bool toggle_if_open) {
    if (toggle_if_open && is_open_ && active_kind_ == ActiveMenuKind::WinXMenu) {
        DismissMenu();
        return;
    }

    items_.clear();

    auto add_item = [&](std::wstring label,
                        wchar_t mnemonic_key,
                        core::FluentIconGlyph icon,
                        std::function<void()> action) {
        MenuItemEntry entry{};
        entry.label = std::move(label);
        entry.mnemonic_key = mnemonic_key;
        entry.icon = icon;
        entry.has_icon = true;
        entry.shortcut_hint.clear();
        entry.on_invoke = std::move(action);
        items_.push_back(std::move(entry));
    };

    auto add_separator = [&]() {
        MenuItemEntry sep{};
        sep.is_separator = true;
        items_.push_back(std::move(sep));
    };

    // Group 1: System Management & Terminal (系统管理与终端)
    add_item(
        SelectZhEn(L"程序和功能", L"Programs and Features"),
        L'F',
        core::FluentIconGlyph::ViewGrid,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"appwiz.cpl";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"电源选项", L"Power Options"),
        L'O',
        core::FluentIconGlyph::PowerButton,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"powercfg.cpl";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"事件查看器", L"Event Viewer"),
        L'V',
        core::FluentIconGlyph::EventLog,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"eventvwr.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"系统属性", L"System Properties"),
        L'Y',
        core::FluentIconGlyph::Info,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"sysdm.cpl";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"设备管理器", L"Device Manager"),
        L'M',
        core::FluentIconGlyph::Devices,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"devmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"网络连接", L"Network Connections"),
        L'W',
        core::FluentIconGlyph::NetworkEthernet,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"ncpa.cpl";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"磁盘管理", L"Disk Management"),
        L'K',
        core::FluentIconGlyph::HardDrive,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"diskmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"计算机管理", L"Computer Management"),
        L'G',
        core::FluentIconGlyph::ComputerManage,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"compmgmt.msc";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"终端", L"Terminal"),
        L'I',
        core::FluentIconGlyph::Terminal,
        [this, monitor]() { LaunchPreferredTerminal(false, monitor); });

    add_item(
        SelectZhEn(L"终端 (管理员)", L"Terminal (Admin)"),
        L'A',
        core::FluentIconGlyph::ShieldAdmin,
        [this, monitor]() { LaunchPreferredTerminal(true, monitor); });

    add_separator();

    // Group 2: System Tools & Quick Entry (高频工具)
    add_item(
        std::wstring(Tr(StringId::TaskbarManager)),
        L'T',
        core::FluentIconGlyph::TaskManager,
        [monitor]() {
            os::LaunchRequest req{};
            req.target = L"Taskmgr.exe";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        });

    add_item(
        SelectZhEn(L"设置", L"Settings"),
        L'N',
        core::FluentIconGlyph::Settings,
        [this, monitor]() {
            if (ctx_.eventBus) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = monitor;
                ev.fromKeyboard = true;
                ctx_.eventBus->Publish(ev);
            }
        });

    add_item(
        SelectZhEn(L"文件资源管理器", L"File Explorer"),
        L'E',
        core::FluentIconGlyph::FolderOpen,
        [this, monitor]() {
            if (ctx_.eventBus) {
                events::RequestNavigateAndSelectEvent nav_ev{};
                nav_ev.folderOrVirtualPath.clear(); // Routes to FileManager default_start_page
                nav_ev.forceNewWindow = false;
                nav_ev.openInNewTab = false;
                nav_ev.preferredMonitor = monitor;
                ctx_.eventBus->Publish(nav_ev);
            }
        });

    add_item(
        SelectZhEn(L"搜索", L"Search"),
        L'S',
        core::FluentIconGlyph::Search,
        [this, monitor]() {
            if (ctx_.eventBus) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::Launcher;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = monitor;
                ctx_.eventBus->Publish(ev);
            }
        });

    add_item(
        SelectZhEn(L"运行", L"Run"),
        L'R',
        core::FluentIconGlyph::MediaPlay,
        [this, monitor]() {
            if (ctx_.eventBus) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::RunDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = monitor;
                ctx_.eventBus->Publish(ev);
            }
        });

    add_separator();

    // Group 3: Session & Desktop — cascading secondary submenu "关机或注销 ▸" + "桌面"
    {
        MenuItemEntry power_group{};
        power_group.label = SelectZhEn(L"关机或注销", L"Shut down or sign out");
        power_group.mnemonic_key = L'U';
        power_group.icon = core::FluentIconGlyph::PowerButton;
        power_group.has_icon = true;

        auto make_sub = [](std::wstring lbl, wchar_t mnemonic_key, core::FluentIconGlyph ic, std::function<void()> fn) {
            MenuItemEntry sub{};
            sub.label = std::move(lbl);
            sub.mnemonic_key = mnemonic_key;
            sub.icon = ic;
            sub.has_icon = true;
            sub.on_invoke = std::move(fn);
            return sub;
        };

        power_group.submenu_items.push_back(make_sub(
            std::wstring(Tr(StringId::StartMenuSignOut)),
            L'I',
            core::FluentIconGlyph::SignOut,
            []() { (void)os::PowerAndSession::SignOutSession(); }));

        power_group.submenu_items.push_back(make_sub(
            std::wstring(Tr(StringId::StartMenuSleep)),
            L'S',
            core::FluentIconGlyph::Sleep,
            []() { (void)os::PowerAndSession::EnterSleep(); }));

        if (os::PowerAndSession::IsHibernateSupported()) {
            power_group.submenu_items.push_back(make_sub(
                std::wstring(Tr(StringId::StartMenuHibernate)),
                L'H',
                core::FluentIconGlyph::Sleep,
                []() { (void)os::PowerAndSession::EnterHibernate(); }));
        }

        power_group.submenu_items.push_back(make_sub(
            std::wstring(Tr(StringId::StartMenuShutdown)),
            L'U',
            core::FluentIconGlyph::PowerButton,
            []() {
                (void)os::PowerAndSession::ShutdownSystem(
                    os::PowerAndSession::IsShiftKeyPressed());
            }));

        power_group.submenu_items.push_back(make_sub(
            std::wstring(Tr(StringId::StartMenuRestart)),
            L'R',
            core::FluentIconGlyph::Restart,
            []() {
                (void)os::PowerAndSession::RestartSystem(
                    os::PowerAndSession::IsShiftKeyPressed());
            }));

        items_.push_back(std::move(power_group));
    }

    add_item(
        SelectZhEn(L"桌面", L"Desktop"),
        L'D',
        core::FluentIconGlyph::DesktopMonitor,
        [this]() {
            if (ctx_.eventBus) {
                events::RequestShowDesktopToggleEvent ev{};
                ev.mode = events::WindowBatchArrangeMode::ToggleShowDesktop;
                ctx_.eventBus->Publish(ev);
            }
        });

    OpenMenuInternal(
        ActiveMenuKind::WinXMenu,
        kMenuWidthWinXDip,
        screen_pt,
        start_button_screen_rect,
        monitor);
}

// ============================================================================
// 2. Application Icon Right-Click Menu
// ============================================================================

void TaskbarContextMenus::ShowAppGroupMenu(
    const TaskbarAppGroup& group,
    const RectI& button_screen_rect,
    PointI screen_pt,
    HMONITOR monitor) {
    items_.clear();

    const std::wstring target_or_aumid = ResolveGroupTargetOrAumid(group);
    const bool pinned_to_start =
        ctx_.pinnedMgr &&
        ((!target_or_aumid.empty() &&
          ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, target_or_aumid)) ||
         (!group.aumid.empty() &&
          ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, group.aumid)));
    const bool pinned_to_taskbar =
        group.is_pinned ||
        (ctx_.pinnedMgr &&
         ((!target_or_aumid.empty() &&
           ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, target_or_aumid)) ||
          (!group.aumid.empty() &&
           ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, group.aumid))));

    const bool is_inproc_file_manager = (group.aumid == kFileManagerAumid);
    const bool is_inproc_settings = IsSettingsGroupMenu(group);
    const bool is_control_panel_group = IsControlPanelGroupMenu(group);
    const std::wstring raw_file_target =
        !group.exe_or_target_path.empty()
            ? group.exe_or_target_path
            : (group.is_pinned ? group.pinned_item.target : std::wstring{});
    const bool is_shell_virtual_uri =
        is_control_panel_group ||
        is_inproc_settings ||
        raw_file_target.starts_with(L"shell:") ||
        raw_file_target.starts_with(L"::{") ||
        raw_file_target.starts_with(L"ms-");
    const bool has_file_location =
        !is_inproc_file_manager && !is_inproc_settings && !group.is_uwp &&
        !raw_file_target.empty() && !is_shell_virtual_uri;

    auto add_item = [&](std::wstring label,
                        core::FluentIconGlyph icon,
                        std::function<void()> action,
                        bool is_danger = false) {
        MenuItemEntry entry{};
        entry.label = std::move(label);
        entry.icon = icon;
        entry.has_icon = true;
        entry.is_danger = is_danger;
        entry.on_invoke = std::move(action);
        items_.push_back(std::move(entry));
    };

    auto add_separator = [&]() {
        MenuItemEntry sep{};
        sep.is_separator = true;
        items_.push_back(std::move(sep));
    };

    auto add_header = [&](std::wstring title) {
        MenuItemEntry hdr{};
        hdr.is_header = true;
        hdr.label = std::move(title);
        items_.push_back(std::move(hdr));
    };

    const HMONITOR resolved_mon =
        (monitor != nullptr)
            ? monitor
            : ::MonitorFromPoint(POINT{screen_pt.x, screen_pt.y}, MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(resolved_mon);
    const uint32_t icon_px =
        static_cast<uint32_t>((std::max)(16, DipToPhysical(16.0f, dpi)));

    auto add_app_launch_item = [&](core::FluentIconGlyph fallback_glyph) {
        MenuItemEntry entry{};
        entry.label = ResolveGroupAppDisplayName(group);
        entry.bitmap_icon = ResolveGroupAppIconBitmap(group, icon_px);
        if (entry.bitmap_icon == nullptr) {
            entry.has_icon = true;
            entry.icon = fallback_glyph;
        }
        entry.on_invoke = [this, group]() { LaunchGroupInstance(group, false); };
        items_.push_back(std::move(entry));
    };

    // ------------------------------------------------------------------------
    // Top Group: Application-Registered Jump List (CustomDestinations Protocol)
    // ------------------------------------------------------------------------
    {
        bool prefer_dark = true;
        if (ctx_.themeManager != nullptr) {
            prefer_dark = ctx_.themeManager->GetResolvedTheme().is_dark_mode;
        }

        const AppJumpList jump_list =
            JumpListReader::QueryForAppGroup(group, ctx_.appCatalog, icon_px, prefer_dark);
        if (!jump_list.Empty()) {
            bool has_custom_category = false;
            for (const auto& cat : jump_list.categories) {
                if (!cat.is_tasks) {
                    has_custom_category = true;
                    break;
                }
            }

            for (const auto& cat : jump_list.categories) {
                if (cat.items.empty()) {
                    continue;
                }
                if (!items_.empty() && !items_.back().is_separator) {
                    add_separator();
                }
                if (!cat.is_tasks && !cat.title.empty()) {
                    add_header(cat.title);
                } else if (cat.is_tasks && has_custom_category) {
                    add_header(SelectZhEn(L"任务", L"Tasks"));
                }

                for (const auto& jl_item : cat.items) {
                    if (jl_item.is_separator) {
                        if (!items_.empty() && !items_.back().IsNonInteractive()) {
                            add_separator();
                        }
                        continue;
                    }

                    MenuItemEntry entry{};
                    entry.label = jl_item.label;
                    entry.bitmap_icon = ResolveJumpListIconBitmap(jl_item, icon_px);
                    if (entry.bitmap_icon == nullptr) {
                        entry.has_icon = true;
                        entry.icon = cat.is_tasks ? core::FluentIconGlyph::ArrowRight
                                                  : core::FluentIconGlyph::Document;
                    }
                    entry.on_invoke = [jl_item, resolved_mon]() {
                        InvokeJumpListEntry(jl_item, resolved_mon);
                    };
                    items_.push_back(std::move(entry));
                }
            }

            if (!items_.empty() && !items_.back().is_separator) {
                add_separator();
            }
        }
    }

    if (!group.IsRunning()) {
        // --------------------------------------------------------------------
        // Case A: No running instances (Pinned, unlaunched app)
        // --------------------------------------------------------------------
        add_app_launch_item(
            group.pinned_item.type == "folder" ? core::FluentIconGlyph::Folder
                                               : core::FluentIconGlyph::ArrowRight);

        if (!group.is_uwp && !is_inproc_file_manager && !is_inproc_settings &&
            group.pinned_item.type != "folder") {
            add_item(
                SelectZhEn(L"以管理员身份运行", L"Run as administrator"),
                core::FluentIconGlyph::ShieldAdmin,
                [this, group]() { LaunchGroupInstance(group, true); });
        }

        if (has_file_location) {
            add_item(
                SelectZhEn(L"打开文件所在的位置", L"Open file location"),
                core::FluentIconGlyph::FolderOpen,
                [this, group]() { OpenGroupFileLocation(group); });
        }

        add_separator();

        add_item(
            pinned_to_start ? SelectZhEn(L"从开始菜单取消固定", L"Unpin from Start")
                            : SelectZhEn(L"固定到开始菜单", L"Pin to Start"),
            pinned_to_start ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
            [this, group]() { TogglePinGroupToStartMenu(group); });

        add_item(
            SelectZhEn(L"从任务栏取消固定", L"Unpin from taskbar"),
            core::FluentIconGlyph::Unpin,
            [this, group]() { TogglePinGroupToTaskbar(group); });
    } else {
        // --------------------------------------------------------------------
        // Case B: Has running instance(s) (Single or multi-instance active app)
        // --------------------------------------------------------------------
        auto append_workspace_menu_items = [&]() {
            if (workspace_manager_ == nullptr || group.instances.empty()) {
                return;
            }
            std::vector<HWND> group_hwnds;
            group_hwnds.reserve(group.instances.size());
            bool all_pinned = true;
            for (const auto& inst : group.instances) {
                if (inst.hwnd != nullptr && ::IsWindow(inst.hwnd)) {
                    group_hwnds.push_back(inst.hwnd);
                    if (!workspace_manager_->IsWindowPinnedAllWorkspaces(inst.hwnd)) {
                        all_pinned = false;
                    }
                }
            }
            if (group_hwnds.empty()) {
                return;
            }

            add_separator();

            // Submenu: Move to workspace -> [Other workspaces..., New desktop]
            MenuItemEntry move_entry{};
            move_entry.label = std::wstring(Tr(StringId::WorkspaceMoveTo));
            move_entry.icon = core::FluentIconGlyph::TaskView;
            move_entry.has_icon = true;

            const uint32_t active_ws_id = workspace_manager_->GetActiveWorkspaceId();
            for (const auto& ws : workspace_manager_->GetWorkspaces()) {
                if (ws.id == active_ws_id) {
                    continue;
                }
                MenuItemEntry sub{};
                sub.label = ws.name;
                sub.icon = core::FluentIconGlyph::TaskView;
                sub.has_icon = true;
                const uint32_t target_id = ws.id;
                sub.on_invoke = [this, group_hwnds, target_id]() {
                    if (workspace_manager_ == nullptr) {
                        return;
                    }
                    for (HWND h : group_hwnds) {
                        (void)workspace_manager_->MoveWindowToWorkspace(h, target_id);
                    }
                };
                move_entry.submenu_items.push_back(std::move(sub));
            }
            if (!move_entry.submenu_items.empty()) {
                MenuItemEntry sep{};
                sep.is_separator = true;
                move_entry.submenu_items.push_back(std::move(sep));
            }
            if (workspace_manager_->GetWorkspaceCount() < WorkspaceManager::kMaxWorkspaces) {
                MenuItemEntry new_sub{};
                new_sub.label = std::wstring(Tr(StringId::WorkspaceMoveToNew));
                new_sub.icon = core::FluentIconGlyph::Add;
                new_sub.has_icon = true;
                new_sub.on_invoke = [this, group_hwnds]() {
                    if (workspace_manager_ == nullptr) {
                        return;
                    }
                    const uint32_t new_id = workspace_manager_->CreateWorkspace(false, false);
                    if (new_id != 0) {
                        for (HWND h : group_hwnds) {
                            (void)workspace_manager_->MoveWindowToWorkspace(h, new_id);
                        }
                    }
                };
                move_entry.submenu_items.push_back(std::move(new_sub));
            }
            if (!move_entry.submenu_items.empty()) {
                items_.push_back(std::move(move_entry));
            }

            MenuItemEntry pin_all{};
            pin_all.label = std::wstring(Tr(StringId::WorkspacePinAllDesktops));
            pin_all.icon = core::FluentIconGlyph::Pin;
            pin_all.has_icon = true;
            pin_all.is_checked = all_pinned;
            pin_all.on_invoke = [this, group_hwnds, target_pin = !all_pinned]() {
                if (workspace_manager_ == nullptr) {
                    return;
                }
                for (HWND h : group_hwnds) {
                    (void)workspace_manager_->SetWindowPinnedAllWorkspaces(h, target_pin);
                }
            };
            items_.push_back(std::move(pin_all));
        };

        if (is_inproc_settings) {
            add_item(
                pinned_to_start ? SelectZhEn(L"从开始菜单取消固定", L"Unpin from Start")
                                : SelectZhEn(L"固定到开始菜单", L"Pin to Start"),
                pinned_to_start ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                [this, group]() { TogglePinGroupToStartMenu(group); });

            add_item(
                pinned_to_taskbar ? SelectZhEn(L"从任务栏取消固定", L"Unpin from taskbar")
                                  : SelectZhEn(L"固定到任务栏", L"Pin to taskbar"),
                pinned_to_taskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                [this, group]() { TogglePinGroupToTaskbar(group); });

            append_workspace_menu_items();

            add_separator();

            add_item(
                SelectZhEn(L"关闭窗口", L"Close window"),
                core::FluentIconGlyph::Cancel,
                [group]() { CloseAllGroupWindowsGracefully(group); });
        } else {
            add_app_launch_item(core::FluentIconGlyph::Add);

            if (!group.is_uwp && !is_inproc_file_manager) {
                add_item(
                    SelectZhEn(L"以管理员身份运行", L"Run as administrator"),
                    core::FluentIconGlyph::ShieldAdmin,
                    [this, group]() { LaunchGroupInstance(group, true); });
            }

            if (has_file_location) {
                add_item(
                    SelectZhEn(L"打开文件所在的位置", L"Open file location"),
                    core::FluentIconGlyph::FolderOpen,
                    [this, group]() { OpenGroupFileLocation(group); });
            }

            add_separator();

            add_item(
                pinned_to_start ? SelectZhEn(L"从开始菜单取消固定", L"Unpin from Start")
                                : SelectZhEn(L"固定到开始菜单", L"Pin to Start"),
                pinned_to_start ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                [this, group]() { TogglePinGroupToStartMenu(group); });

            add_item(
                pinned_to_taskbar ? SelectZhEn(L"从任务栏取消固定", L"Unpin from taskbar")
                                  : SelectZhEn(L"固定到任务栏", L"Pin to taskbar"),
                pinned_to_taskbar ? core::FluentIconGlyph::Unpin : core::FluentIconGlyph::Pin,
                [this, group]() { TogglePinGroupToTaskbar(group); });

            append_workspace_menu_items();

            add_separator();

            const bool multi_instances = (group.GetInstanceCount() > 1);
            add_item(
                multi_instances ? SelectZhEn(L"关闭所有窗口", L"Close all windows")
                                : SelectZhEn(L"关闭窗口", L"Close window"),
                core::FluentIconGlyph::Cancel,
                [group]() { CloseAllGroupWindowsGracefully(group); });

            if (!is_inproc_file_manager) {
                add_item(
                    SelectZhEn(L"结束任务", L"End task"),
                    core::FluentIconGlyph::EndTask,
                    [group]() { ForceTerminateGroupProcesses(group); },
                    false /* is_danger */);
            }
        }
    }

    OpenMenuInternal(
        ActiveMenuKind::AppGroupMenu,
        kMenuWidthAppDip,
        screen_pt,
        button_screen_rect,
        monitor);
}

// ============================================================================
// 3. Taskbar Blank Area Right-Click Menu
// ============================================================================

void TaskbarContextMenus::ShowBlankAreaMenu(
    PointI screen_pt,
    HMONITOR monitor,
    [[maybe_unused]] events::TaskbarVisibilityMode current_mode) {
    items_.clear();

    // Item 1: Task Manager (任务管理器)
    {
        MenuItemEntry tm_entry{};
        tm_entry.label = std::wstring(Tr(StringId::TaskbarManager));
        tm_entry.icon = core::FluentIconGlyph::TaskManager;
        tm_entry.has_icon = true;
        tm_entry.on_invoke = [monitor]() {
            os::LaunchRequest req{};
            req.target = L"Taskmgr.exe";
            req.kind = os::LaunchTargetKind::Win32App;
            req.target_monitor = monitor;
            os::ProcessLauncher::LaunchAsync(std::move(req));
        };
        items_.push_back(std::move(tm_entry));
    }

    {
        MenuItemEntry sep{};
        sep.is_separator = true;
        items_.push_back(std::move(sep));
    }

    // Item 2: Taskbar Settings (任务栏设置 -> LiteShell 设置: 任务栏与面板)
    {
        MenuItemEntry settings_entry{};
        settings_entry.label = std::wstring(Tr(StringId::TaskbarSettings));
        settings_entry.icon = core::FluentIconGlyph::Settings;
        settings_entry.has_icon = true;
        settings_entry.on_invoke = [this, monitor]() {
            if (ctx_.eventBus != nullptr) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = monitor;
                ev.settingsTab = events::SettingsTargetTab::TaskbarAndPanels;
                ctx_.eventBus->Publish(ev);
            }
        };
        items_.push_back(std::move(settings_entry));
    }

    const RectI anchor_rect = RectI::FromXYWH(screen_pt.x, screen_pt.y, 1, 1);
    OpenMenuInternal(
        ActiveMenuKind::BlankAreaMenu,
        kMenuWidthBlankDip,
        screen_pt,
        anchor_rect,
        monitor);
}

// ============================================================================
// 4. Status Area Right-Click Menu (Network / Volume / Battery / Clock)
// ============================================================================

void TaskbarContextMenus::ShowStatusAreaMenu(
    StatusAreaMenuTarget target,
    const RectI& anchor_screen_rect,
    PointI screen_pt,
    HMONITOR monitor) {
    items_.clear();

    auto launch_cpl = [monitor](const wchar_t* cpl_target) {
        os::LaunchRequest req{};
        req.target = cpl_target;
        req.kind = os::LaunchTargetKind::Win32App;
        req.target_monitor = monitor;
        os::ProcessLauncher::LaunchAsync(std::move(req));
    };

    auto add_item = [&](std::wstring label, core::FluentIconGlyph icon, std::function<void()> action) {
        MenuItemEntry entry{};
        entry.label = std::move(label);
        entry.icon = icon;
        entry.has_icon = true;
        entry.on_invoke = std::move(action);
        items_.push_back(std::move(entry));
    };

    auto open_settings_tab = [this, monitor](
                                 events::SettingsTargetTab tab,
                                 events::SettingsTargetSection section = events::SettingsTargetSection::None) {
        if (ctx_.eventBus != nullptr) {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = monitor;
            ev.settingsTab = tab;
            ev.settingsSection = section;
            ctx_.eventBus->Publish(ev);
        }
    };

    const RectI resolved_anchor =
        !anchor_screen_rect.IsEmpty()
            ? anchor_screen_rect
            : RectI::FromXYWH(screen_pt.x, screen_pt.y, 1, 1);

    switch (target) {
        case StatusAreaMenuTarget::Network:
            add_item(
                SelectZhEn(L"网络和 Internet 设置", L"Network & Internet settings"),
                core::FluentIconGlyph::NetworkEthernet,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::Network); });
            break;

        case StatusAreaMenuTarget::Volume:
            add_item(
                SelectZhEn(L"声音设置", L"Sound settings"),
                core::FluentIconGlyph::Volume2,
                [launch_cpl]() { launch_cpl(L"mmsys.cpl"); });
            add_item(
                SelectZhEn(L"打开音量合成器", L"Open volume mixer"),
                core::FluentIconGlyph::VolumeMixer,
                [this, monitor, resolved_anchor]() {
                    if (ctx_.eventBus != nullptr) {
                        events::RequestToggleFlyoutEvent ev{};
                        ev.target = events::FlyoutKind::QuickSettings;
                        ev.mode = events::FlyoutToggleMode::OpenOnly;
                        ev.anchorMonitor = monitor;
                        ev.anchorButtonRect = os::Win32Window::ToWin32Rect(resolved_anchor);
                        ev.fromKeyboard = false;
                        ev.quickSettingsPage = events::QuickSettingsTargetPage::AudioOutput;
                        ctx_.eventBus->Publish(ev);
                    }
                });
            break;

        case StatusAreaMenuTarget::Battery:
            add_item(
                SelectZhEn(L"电源选项", L"Power Options"),
                core::FluentIconGlyph::PowerButton,
                [launch_cpl]() { launch_cpl(L"powercfg.cpl"); });
            break;

        case StatusAreaMenuTarget::Clock:
            add_item(
                SelectZhEn(L"调整日期和时间", L"Adjust date and time"),
                core::FluentIconGlyph::Clock,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::TimeAndLanguage); });
            break;

        case StatusAreaMenuTarget::Dnd:
            add_item(
                SelectZhEn(L"通知设置", L"Notification settings"),
                core::FluentIconGlyph::Ringer,
                [open_settings_tab]() {
                    open_settings_tab(
                        events::SettingsTargetTab::TaskbarAndPanels,
                        events::SettingsTargetSection::Notifications);
                });
            break;

        case StatusAreaMenuTarget::Ime: {
            HWND target_hwnd = ::GetForegroundWindow();
            if (target_hwnd != nullptr) {
                DWORD fg_pid = 0;
                ::GetWindowThreadProcessId(target_hwnd, &fg_pid);
                if (fg_pid == ::GetCurrentProcessId()) {
                    target_hwnd = nullptr;
                }
            }
            if ((target_hwnd == nullptr || !::IsWindow(target_hwnd)) && window_tracker_ != nullptr) {
                target_hwnd = window_tracker_->GetActiveWindow();
            }

            const os::ForegroundImeStatus ime_status = os::QueryForegroundImeStatus(target_hwnd);
            const os::InputSettingsSnapshot input_snap = os::QueryInputSettingsSnapshot();

            auto notify_ime_refresh = []() noexcept {
                if (HWND tray = ::FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
                    ::PostMessageW(tray, os::InputHookThread::kDefaultImeToggleCandidateMessage, 0, 0);
                }
            };

            auto add_check_item = [&](std::wstring label, bool checked, std::function<void()> action) {
                MenuItemEntry entry{};
                entry.label = std::move(label);
                entry.is_checked = checked;
                entry.on_invoke = std::move(action);
                items_.push_back(std::move(entry));
            };

            auto add_sep = [&]() {
                if (!items_.empty() && !items_.back().is_separator) {
                    MenuItemEntry sep{};
                    sep.is_separator = true;
                    items_.push_back(std::move(sep));
                }
            };

            if (ime_status.is_chinese_ime) {
                const bool cur_zh = ime_status.is_chinese_mode;
                const bool cur_full = ime_status.is_full_width;
                const bool cur_zh_punct = ime_status.is_chinese_punctuation;
                add_check_item(
                    SelectZhEn(L"中文输入模式", L"Chinese input mode"),
                    cur_zh,
                    [target_hwnd, cur_zh, notify_ime_refresh]() {
                        (void)os::SetForegroundImeChineseMode(target_hwnd, !cur_zh);
                        notify_ime_refresh();
                    });
                add_check_item(
                    SelectZhEn(L"全角字符", L"Full-width characters"),
                    cur_full,
                    [target_hwnd, cur_full, notify_ime_refresh]() {
                        (void)os::SetForegroundImeFullWidth(target_hwnd, !cur_full);
                        notify_ime_refresh();
                    });
                add_check_item(
                    SelectZhEn(L"中文标点", L"Chinese punctuation"),
                    cur_zh_punct,
                    [target_hwnd, cur_zh_punct, notify_ime_refresh]() {
                        (void)os::SetForegroundImeChinesePunctuation(target_hwnd, !cur_zh_punct);
                        notify_ime_refresh();
                    });
            }

            if (input_snap.enabled_profiles.size() >= 2u) {
                add_sep();
                const LANGID cur_lang = (ime_status.current_hkl != nullptr)
                    ? LOWORD(reinterpret_cast<ULONG_PTR>(ime_status.current_hkl))
                    : 0u;
                const WORD cur_dev = (ime_status.current_hkl != nullptr)
                    ? HIWORD(reinterpret_cast<ULONG_PTR>(ime_status.current_hkl))
                    : 0u;
                for (const auto& prof : input_snap.enabled_profiles) {
                    bool is_active_prof = false;
                    if (ime_status.has_active_tip && !ime_status.active_profile_id.empty()) {
                        is_active_prof = prof.is_ime &&
                            (::_wcsicmp(prof.id.c_str(), ime_status.active_profile_id.c_str()) == 0);
                    } else if (!prof.is_ime && cur_lang != 0u && prof.lang_id == cur_lang) {
                        const size_t colon = prof.id.find(L':');
                        if (colon != std::wstring::npos && prof.id.size() >= colon + 9u) {
                            const WORD klid_low16 = static_cast<WORD>(
                                std::wcstoul(prof.id.c_str() + colon + 1u, nullptr, 16) & 0xFFFFu);
                            is_active_prof = (cur_dev == klid_low16) || (cur_dev == 0u);
                        } else {
                            is_active_prof = true;
                        }
                    } else if (!ime_status.has_active_tip && ime_status.is_chinese_ime &&
                               prof.is_ime && cur_lang != 0u && prof.lang_id == cur_lang) {
                        // Fallback when per-app input prevented TSF session TIP query
                        is_active_prof = true;
                    }
                    add_check_item(
                        prof.display_name,
                        is_active_prof,
                        [target_hwnd, prof, notify_ime_refresh]() {
                            (void)os::SwitchForegroundToInputProfile(target_hwnd, prof);
                            notify_ime_refresh();
                        });
                }
            }

            add_sep();
            add_item(
                SelectZhEn(L"语言与输入设置", L"Language & input settings"),
                core::FluentIconGlyph::Settings,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::TimeAndLanguage); });
            add_item(
                SelectZhEn(L"切换快捷键", L"Input hotkeys"),
                core::FluentIconGlyph::Keyboard,
                []() { os::LaunchAdvancedKeySettings(); });
            break;
        }

        case StatusAreaMenuTarget::PrivacyMicrophone: {
            if (ctx_.audioService != nullptr && ctx_.audioService->HasCaptureEndpoint()) {
                const bool muted = ctx_.audioService->IsMicMuted();
                add_item(
                    muted ? SelectZhEn(L"取消静音麦克风", L"Unmute microphone")
                          : SelectZhEn(L"静音麦克风", L"Mute microphone"),
                    muted ? core::FluentIconGlyph::Microphone : core::FluentIconGlyph::MicOff,
                    [this]() {
                        if (ctx_.audioService != nullptr) {
                            (void)ctx_.audioService->ToggleMicMute();
                            if (ctx_.eventBus != nullptr) {
                                ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
                            }
                        }
                    });
                MenuItemEntry sep{};
                sep.is_separator = true;
                items_.push_back(std::move(sep));
            }
            add_item(
                SelectZhEn(L"麦克风隐私设置", L"Microphone privacy settings"),
                core::FluentIconGlyph::ShieldAdmin,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::Security); });
            break;
        }

        case StatusAreaMenuTarget::PrivacyCamera:
            add_item(
                SelectZhEn(L"摄像头隐私设置", L"Camera privacy settings"),
                core::FluentIconGlyph::ShieldAdmin,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::Security); });
            break;

        case StatusAreaMenuTarget::PrivacyLocation:
            add_item(
                SelectZhEn(L"位置隐私设置", L"Location privacy settings"),
                core::FluentIconGlyph::ShieldAdmin,
                [open_settings_tab]() { open_settings_tab(events::SettingsTargetTab::Security); });
            break;
    }

    if (items_.empty()) {
        return;
    }

    OpenMenuInternal(
        ActiveMenuKind::StatusAreaMenu,
        kMenuWidthBlankDip,
        screen_pt,
        resolved_anchor,
        monitor);
}

// ============================================================================
// Menu Placement, Rendering & Dismissal
// ============================================================================

void TaskbarContextMenus::OpenSubmenuForIndex(size_t parent_index, bool select_first_item) {
    if (!is_open_ || parent_index >= items_.size() || items_[parent_index].submenu_items.empty()) {
        CloseSubmenu();
        return;
    }
    if (open_submenu_parent_index_.has_value() && *open_submenu_parent_index_ == parent_index &&
        submenu_window_ && submenu_window_->IsOpen()) {
        if (select_first_item) {
            submenu_window_->MoveSelection(-1, true);
        }
        return;
    }

    open_submenu_parent_index_ = parent_index;
    POINT cur_pt{};
    if (::GetCursorPos(&cur_pt) != FALSE) {
        last_observed_cursor_pt_ = PointI{cur_pt.x, cur_pt.y};
    }
    if (EnsureSubmenuWindow() && submenu_window_) {
        const RectI parent_bounds =
            !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
        const RectF visual_item_dip =
            items_[parent_index].item_rect_dip.Offset(0.0f, -scroll_y_dip_);
        const RectI item_px =
            DipToPxRect(visual_item_dip).Offset(parent_bounds.left, parent_bounds.top);
        submenu_window_->ShowSubmenu(
            items_[parent_index].submenu_items,
            parent_bounds,
            item_px,
            active_monitor_,
            select_first_item);
    }
    if (list_widget_) {
        list_widget_->Invalidate();
    }
    PaintMenuFrame();
}

void TaskbarContextMenus::CloseSubmenu() noexcept {
    open_submenu_parent_index_.reset();
    is_submenu_hovered_ = false;
    if (submenu_window_) {
        submenu_window_->Close();
    }
    if (list_widget_) {
        list_widget_->Invalidate();
    }
}

bool TaskbarContextMenus::IsScreenPointInOpenSubmenuKeepAliveRegion(PointI screen_pt) const noexcept {
    if (!open_submenu_parent_index_.has_value() ||
        *open_submenu_parent_index_ >= items_.size() ||
        !submenu_window_ ||
        !submenu_window_->IsOpen()) {
        return false;
    }
    const RectI parent_bounds =
        !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
    const RectF visual_item_dip =
        items_[*open_submenu_parent_index_].item_rect_dip.Offset(0.0f, -scroll_y_dip_);
    const RectI item_px =
        DipToPxRect(visual_item_dip).Offset(parent_bounds.left, parent_bounds.top);
    const RectI sub_bounds = submenu_window_->GetTargetOrWindowBounds();
    if (ui::PopupMenuWindow::IsScreenPointInSubmenuConnectedRegion(
            parent_bounds, item_px, sub_bounds, screen_pt)) {
        return true;
    }
    return submenu_window_->GetWindowBounds().Contains(screen_pt);
}

void TaskbarContextMenus::ReconcileSubmenuWithCursorScreenPoint(PointI screen_pt) {
    if (!is_open_ || !open_submenu_parent_index_.has_value() ||
        !submenu_window_ || !submenu_window_->IsOpen()) {
        return;
    }
    if (!IsScreenPointInOpenSubmenuKeepAliveRegion(screen_pt)) {
        const RectI bounds = !target_bounds_px_.IsEmpty() ? target_bounds_px_ : GetWindowBounds();
        std::optional<size_t> hit;
        if (bounds.Contains(screen_pt)) {
            const uint32_t dpi = GetDpi() > 0 ? GetDpi() : kDefaultSystemDpi;
            const PointF local_dip{
                PhysicalToDip(screen_pt.x - bounds.left, dpi),
                PhysicalToDip(screen_pt.y - bounds.top, dpi) + scroll_y_dip_,
            };
            for (size_t i = 0; i < items_.size(); ++i) {
                if (!items_[i].IsNonInteractive() && items_[i].item_rect_dip.Contains(local_dip)) {
                    hit = i;
                    break;
                }
            }
        }

        hovered_index_ = hit;
        if (hit.has_value() && *hit < items_.size() && !items_[*hit].submenu_items.empty()) {
            OpenSubmenuForIndex(*hit);
        } else {
            CloseSubmenu();
        }

        if (list_widget_) {
            list_widget_->Invalidate();
        }
        PaintMenuFrame();
    }
}

void TaskbarContextMenus::NotifyCombinedHoverState() {
    if (hover_changed_cb_) {
        hover_changed_cb_(is_mouse_inside_ || is_submenu_hovered_);
    }
}

void TaskbarContextMenus::OpenMenuInternal(
    ActiveMenuKind kind,
    float menu_width_dip,
    PointI anchor_pt,
    const RectI& anchor_rect,
    HMONITOR monitor) {
    if (items_.empty() || !EnsureWindowAndSurface()) {
        return;
    }

    CloseSubmenu();

    if (ctx_.eventBus) {
        events::RequestDismissAllFlyoutsEvent dismiss_ev{};
        dismiss_ev.except = events::FlyoutKind::WinXMenu;
        ctx_.eventBus->Publish(dismiss_ev);
    }

    const HMONITOR resolved_monitor =
        (monitor != nullptr)
            ? monitor
            : ::MonitorFromPoint(POINT{anchor_pt.x, anchor_pt.y}, MONITOR_DEFAULTTOPRIMARY);

    active_kind_ = kind;
    active_monitor_ = resolved_monitor;
    active_anchor_rect_ = anchor_rect;
    hovered_index_.reset();
    pressed_index_.reset();

    static constexpr uint64_t kContextMenuAnimTag = 0x7BC70001ULL;
    widget_host_.GetAnimations().CancelByOwnerTag(kContextMenuAnimTag, false);

    LayoutItemsAndPositionWindow(menu_width_dip, anchor_pt, anchor_rect, resolved_monitor);

    SetBounds(target_bounds_px_, SWP_NOACTIVATE);
    if (list_widget_) {
        list_widget_->SetOpacity(1.0f);
    }

    is_open_ = true;
    PaintMenuFrame();
    surface_.WaitForPendingGpuWork();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST);

    if (ctx_.inputHook != nullptr) {
        ctx_.inputHook->SetTransientNavigationWindow(
            GetHwnd(), kind == ActiveMenuKind::WinXMenu);
    }

    InstallThreadInputHooks();
    outside_watch_mouse_was_down_ =
        os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, 50, nullptr);

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true);
    }

    if (ctx_.eventBus) {
        events::FlyoutVisibilityChangedEvent vis_ev{};
        vis_ev.source = events::FlyoutKind::WinXMenu;
        vis_ev.isVisible = true;
        vis_ev.monitor = resolved_monitor;
        vis_ev.timestampMs = ::GetTickCount64();
        ctx_.eventBus->Publish(vis_ev);
    }
}

void TaskbarContextMenus::DismissMenu() noexcept {
    CloseSubmenu();
    smooth_scroll_.Cancel(&widget_host_, 0.0f);
    scroll_y_dip_ = 0.0f;
    max_scroll_y_dip_ = 0.0f;
    widget_host_.GetAnimations().CancelAll(false);
    if (list_widget_) {
        list_widget_->SetOpacity(1.0f);
    }

    if (ctx_.inputHook != nullptr && IsValid()) {
        ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
    }

    RemoveThreadInputHooks();

    if (!is_open_ && !IsVisible()) {
        return;
    }

    const HMONITOR prev_monitor = active_monitor_;
    is_open_ = false;
    is_mouse_inside_ = false;
    is_submenu_hovered_ = false;
    outside_watch_mouse_was_down_ = false;
    active_kind_ = ActiveMenuKind::None;
    hovered_index_.reset();
    pressed_index_.reset();

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
        Hide();
    }
    surface_.SuspendSurfaceResources();

    if (hover_changed_cb_) {
        hover_changed_cb_(false);
    }
    if (visibility_changed_cb_) {
        visibility_changed_cb_(false);
    }

    if (ctx_.eventBus) {
        events::FlyoutVisibilityChangedEvent vis_ev{};
        vis_ev.source = events::FlyoutKind::WinXMenu;
        vis_ev.isVisible = false;
        vis_ev.monitor = prev_monitor;
        vis_ev.timestampMs = ::GetTickCount64();
        ctx_.eventBus->Publish(vis_ev);
    }
}

void TaskbarContextMenus::LayoutItemsAndPositionWindow(
    float menu_width_dip,
    PointI anchor_pt,
    const RectI& anchor_rect,
    HMONITOR monitor) {
    const HMONITOR target_mon =
        (monitor != nullptr)
            ? monitor
            : ::MonitorFromPoint(POINT{anchor_pt.x, anchor_pt.y}, MONITOR_DEFAULTTOPRIMARY);
    const uint32_t dpi = os::Win32Window::GetDpiForMonitorSafe(target_mon);
    widget_host_.SetDpi(dpi);

    float effective_width_dip = menu_width_dip;
    const float max_width_dip =
        (active_kind_ == ActiveMenuKind::AppGroupMenu) ? 320.0f : 300.0f;
    for (const auto& item : items_) {
        if (item.is_separator) {
            continue;
        }
        if (item.is_header) {
            const float hdr_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
                ctx_.brushFontCache, item.label, core::TextFormatRole::Caption, 600.0f));
            const float row_needed = kOuterPaddingDip * 2.0f + 22.0f + hdr_w;
            effective_width_dip = (std::max)(effective_width_dip, row_needed);
            continue;
        }
        const float label_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
            ctx_.brushFontCache, item.label, core::TextFormatRole::Body, 600.0f));
        const float right_reserve = !item.submenu_items.empty()
                                        ? 28.0f
                                        : (item.shortcut_hint.empty() ? 10.0f : 52.0f);
        const float row_needed =
            kOuterPaddingDip * 2.0f + 34.0f + label_w + right_reserve + 2.0f;
        effective_width_dip = (std::max)(effective_width_dip, row_needed);
    }
    effective_width_dip = std::clamp(effective_width_dip, menu_width_dip, max_width_dip);

    float y_cursor_dip = kOuterPaddingDip;
    for (auto& item : items_) {
        const float h_dip = item.is_separator
                                ? kSeparatorHeightDip
                                : (item.is_header ? kHeaderHeightDip : kItemHeightDip);
        item.item_rect_dip = RectF::FromXYWH(
            kOuterPaddingDip,
            y_cursor_dip,
            effective_width_dip - kOuterPaddingDip * 2.0f,
            h_dip);
        y_cursor_dip += h_dip;
    }
    const float total_h_dip = y_cursor_dip + kOuterPaddingDip;
    float visible_h_dip = total_h_dip;
    scroll_y_dip_ = 0.0f;
    max_scroll_y_dip_ = 0.0f;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    const bool has_mon_info = (::GetMonitorInfoW(target_mon, &mi) != FALSE);
    const int32_t margin_px = DipToPhysical(6.0f, dpi);
    if (has_mon_info) {
        const float scale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
        const RECT work_or_mon =
            (mi.rcWork.right > mi.rcWork.left && mi.rcWork.bottom > mi.rcWork.top)
                ? mi.rcWork
                : mi.rcMonitor;
        const int32_t work_h_px = static_cast<int32_t>(work_or_mon.bottom - work_or_mon.top);
        const int32_t max_h_px = (std::max)(
            DipToPhysical(200.0f, dpi),
            static_cast<int32_t>(std::floor(static_cast<float>(work_h_px) * 0.80f)) - margin_px * 2);
        const float max_h_dip = static_cast<float>(max_h_px) / scale;
        if (total_h_dip > max_h_dip) {
            visible_h_dip = max_h_dip;
            max_scroll_y_dip_ = (std::max)(0.0f, total_h_dip - visible_h_dip);
        }
    }
    smooth_scroll_.Cancel(&widget_host_, 0.0f);
    smooth_scroll_.UpdateBounds(&widget_host_, 0.0f, max_scroll_y_dip_);

    const int32_t w_px = (std::max)(DipToPhysical(84.0f, dpi), DipToPhysical(effective_width_dip, dpi));
    const int32_t h_px = (std::max)(48, DipToPhysical(visible_h_dip, dpi));
    const int32_t gap_px = DipToPhysical(kFlyoutGapFromTaskbarDip, dpi);

    int32_t x_px = anchor_pt.x;
    int32_t y_px = anchor_pt.y - h_px - gap_px;

    if (!anchor_rect.IsEmpty() && anchor_rect.Height() > 4) {
        // Center horizontally over the anchor button (both AppGroupMenu and Start/Win+X Menu)
        x_px = anchor_rect.Center().x - w_px / 2;
        y_px = anchor_rect.top - h_px - gap_px;
    }

    if (has_mon_info) {
        const RECT work_or_mon =
            (mi.rcWork.right > mi.rcWork.left && mi.rcWork.bottom > mi.rcWork.top)
                ? mi.rcWork
                : mi.rcMonitor;
        x_px = ClampMenuIntSafe(
            x_px,
            static_cast<int32_t>(work_or_mon.left) + margin_px,
            static_cast<int32_t>(work_or_mon.right) - w_px - margin_px);
        y_px = ClampMenuIntSafe(
            y_px,
            static_cast<int32_t>(work_or_mon.top) + margin_px,
            static_cast<int32_t>(mi.rcMonitor.bottom) - h_px - margin_px);
    }

    const RectI bounds = RectI::FromXYWH(x_px, y_px, w_px, h_px);
    target_bounds_px_ = bounds;
    SetBounds(bounds, SWP_NOACTIVATE);

    surface_.Resize(w_px, h_px, dpi);
    const SizeF size_dip = surface_.GetSizeDip();
    if (list_widget_) {
        list_widget_->SetBounds(RectF{0.0f, 0.0f, size_dip.width, size_dip.height});
    }
    widget_host_.UpdateLayout(size_dip);
    widget_host_.InvalidateAll();
}

void TaskbarContextMenus::PaintMenuFrame() {
    if (!IsValid() || !is_open_ || !surface_.IsValid()) {
        return;
    }
    (void)widget_host_.RenderToSurface(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f}, false);
}

void TaskbarContextMenus::ApplyThemeAndMaterial() {
    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager) {
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(
            GetHwnd(),
            core::ShellSurfaceKind::Flyout,
            true /* Rounded corners */);
    } else {
        backdrop_active_ = ApplyBackdropMaterial(os::WindowBackdropMode::Blur);
        SetCornerPreference(os::WindowCornerMode::Round);
    }

    if (submenu_window_) {
        submenu_window_->ApplyMaterial();
    }

    if (is_open_) {
        widget_host_.InvalidateAll();
        PaintMenuFrame();
    }
}

void TaskbarContextMenus::OnDeviceLostRecovered() {
    for (auto& item : items_) {
        item.bitmap_icon.Reset();
    }
    if (submenu_window_) {
        submenu_window_->OnDeviceLostRecovered();
    }
    if (surface_.IsValid() && surface_.RecreateSurfaceResources() && is_open_) {
        widget_host_.InvalidateAll();
        PaintMenuFrame();
    }
}

void TaskbarContextMenus::HandleRootWheelInput(int16_t raw_delta) {
    if (max_scroll_y_dip_ <= 0.5f || !list_widget_) {
        return;
    }
    const float wheel_delta = static_cast<float>(raw_delta) / static_cast<float>(WHEEL_DELTA);
    const float step = kItemHeightDip * 2.0f;
    smooth_scroll_.HandleWheel(
        list_widget_.get(),
        scroll_y_dip_,
        max_scroll_y_dip_,
        wheel_delta,
        step,
        [this](float new_y) {
            const float clamped = std::clamp(new_y, 0.0f, max_scroll_y_dip_);
            if (std::abs(clamped - scroll_y_dip_) > 0.05f) {
                scroll_y_dip_ = clamped;
                if (list_widget_) {
                    list_widget_->Invalidate();
                }
            }
        },
        raw_delta);
    if (is_open_ && surface_.HasDirtyRegion()) {
        PaintMenuFrame();
    }
}

void TaskbarContextMenus::EnsureRootItemVisible(size_t index) noexcept {
    if (max_scroll_y_dip_ <= 0.5f || index >= items_.size()) {
        return;
    }
    const RectF& rc = items_[index].item_rect_dip;
    const float view_h = surface_.GetSizeDip().height;
    float target_y = scroll_y_dip_;
    if (rc.top - kOuterPaddingDip < target_y) {
        target_y = (std::max)(0.0f, rc.top - kOuterPaddingDip);
    } else if (rc.bottom + kOuterPaddingDip > target_y + view_h) {
        target_y = std::clamp(rc.bottom + kOuterPaddingDip - view_h, 0.0f, max_scroll_y_dip_);
    }
    if (std::abs(target_y - scroll_y_dip_) > 0.05f) {
        scroll_y_dip_ = target_y;
        smooth_scroll_.Cancel(&widget_host_, scroll_y_dip_);
    }
}

namespace {

#pragma pack(push, 2)
struct PeGrpIconDir {
    uint16_t reserved;
    uint16_t type;
    uint16_t count;
};

struct PeGrpIconDirEntry {
    uint8_t width;
    uint8_t height;
    uint8_t color_count;
    uint8_t reserved;
    uint16_t planes;
    uint16_t bit_count;
    uint32_t bytes_in_res;
    uint16_t id;
};
#pragma pack(pop)

// Extracts a PE module icon at exact target_px without GDI upscaling a smaller frame (e.g. 16->20px
// at 125% DPI). Selects the smallest embedded frame >= target_px (SIIGBF_BIGGERSIZEOK semantics),
// decodes PNG frames directly via WIC, or instantiates DIB frames at their native size before
// WIC HighQualityCubic downscaling to target_px.
[[nodiscard]] std::optional<core::CpuBitmapData> TryExtractCrispModuleIconPixels(
    const std::wstring& module_path,
    int icon_index,
    uint32_t target_px) {
    if (module_path.empty() || target_px == 0) {
        return std::nullopt;
    }

    HMODULE hmod = ::LoadLibraryExW(
        module_path.c_str(),
        nullptr,
        LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (hmod == nullptr) {
        return std::nullopt;
    }
    struct ModuleGuard {
        HMODULE mod = nullptr;
        ~ModuleGuard() noexcept {
            if (mod != nullptr) {
                ::FreeLibrary(mod);
            }
        }
    } guard{hmod};

    HRSRC grp_res = nullptr;
    if (icon_index < 0) {
        const uint32_t res_id = static_cast<uint32_t>(-static_cast<int64_t>(icon_index));
        if (res_id > 0 && res_id <= 0xFFFFu) {
            grp_res = ::FindResourceW(
                hmod,
                MAKEINTRESOURCEW(static_cast<WORD>(res_id)),
                RT_GROUP_ICON);
        }
    } else {
        struct EnumCtx {
            int target_ordinal = 0;
            int current_ordinal = 0;
            bool found = false;
            bool is_int_res = false;
            WORD int_id = 0;
            std::wstring str_name;
        } ectx{icon_index, 0, false, false, 0, {}};

        auto enum_proc = [](HMODULE, LPCWSTR, LPWSTR lp_name, LONG_PTR lparam) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lparam);
            if (c->current_ordinal == c->target_ordinal) {
                c->found = true;
                if (IS_INTRESOURCE(lp_name)) {
                    c->is_int_res = true;
                    c->int_id = static_cast<WORD>(reinterpret_cast<ULONG_PTR>(lp_name));
                } else {
                    c->is_int_res = false;
                    c->str_name.assign(lp_name);
                }
                return FALSE;
            }
            ++c->current_ordinal;
            return TRUE;
        };

        (void)::EnumResourceNamesW(
            hmod, RT_GROUP_ICON, enum_proc, reinterpret_cast<LONG_PTR>(&ectx));
        if (ectx.found) {
            grp_res = ::FindResourceW(
                hmod,
                ectx.is_int_res ? MAKEINTRESOURCEW(ectx.int_id) : ectx.str_name.c_str(),
                RT_GROUP_ICON);
        }
    }

    if (grp_res == nullptr) {
        return std::nullopt;
    }

    const DWORD grp_size = ::SizeofResource(hmod, grp_res);
    HGLOBAL grp_loaded = ::LoadResource(hmod, grp_res);
    const auto* grp_bytes =
        (grp_loaded != nullptr) ? static_cast<const uint8_t*>(::LockResource(grp_loaded)) : nullptr;
    if (grp_bytes == nullptr || grp_size < sizeof(PeGrpIconDir)) {
        return std::nullopt;
    }

    PeGrpIconDir dir{};
    std::memcpy(&dir, grp_bytes, sizeof(dir));
    if (dir.type != 1 || dir.count == 0) {
        return std::nullopt;
    }
    const size_t max_entries = (grp_size - sizeof(PeGrpIconDir)) / sizeof(PeGrpIconDirEntry);
    const size_t count = (std::min)(static_cast<size_t>(dir.count), max_entries);
    if (count == 0) {
        return std::nullopt;
    }

    bool have_best = false;
    bool best_is_ge = false;
    uint32_t best_diff = (std::numeric_limits<uint32_t>::max)();
    uint32_t best_dim = 0;
    uint16_t best_bpp = 0;
    uint32_t best_bytes = 0;
    uint16_t best_id = 0;
    uint32_t best_w = 0;
    uint32_t best_h = 0;

    for (size_t i = 0; i < count; ++i) {
        PeGrpIconDirEntry e{};
        std::memcpy(
            &e,
            grp_bytes + sizeof(PeGrpIconDir) + i * sizeof(PeGrpIconDirEntry),
            sizeof(e));
        const uint32_t w = (e.width == 0) ? 256u : static_cast<uint32_t>(e.width);
        const uint32_t h = (e.height == 0) ? 256u : static_cast<uint32_t>(e.height);
        const uint32_t dim = (std::max)(w, h);
        const bool is_ge = (dim >= target_px);
        const uint32_t diff = is_ge ? (dim - target_px) : (target_px - dim);

        bool better = false;
        if (!have_best) {
            better = true;
        } else if (is_ge != best_is_ge) {
            better = is_ge;
        } else if (is_ge) {
            if (diff != best_diff) {
                better = (diff < best_diff);
            } else if (e.bit_count != best_bpp) {
                better = (e.bit_count > best_bpp);
            } else {
                better = (e.bytes_in_res > best_bytes);
            }
        } else {
            if (dim != best_dim) {
                better = (dim > best_dim);
            } else if (e.bit_count != best_bpp) {
                better = (e.bit_count > best_bpp);
            } else {
                better = (e.bytes_in_res > best_bytes);
            }
        }

        if (better) {
            have_best = true;
            best_is_ge = is_ge;
            best_diff = diff;
            best_dim = dim;
            best_bpp = e.bit_count;
            best_bytes = e.bytes_in_res;
            best_id = e.id;
            best_w = w;
            best_h = h;
        }
    }

    if (!have_best || best_w == 0 || best_h == 0) {
        return std::nullopt;
    }

    HRSRC icon_res = ::FindResourceW(hmod, MAKEINTRESOURCEW(best_id), RT_ICON);
    if (icon_res == nullptr) {
        return std::nullopt;
    }
    const DWORD icon_size = ::SizeofResource(hmod, icon_res);
    HGLOBAL icon_loaded = ::LoadResource(hmod, icon_res);
    const auto* icon_bytes =
        (icon_loaded != nullptr) ? static_cast<const uint8_t*>(::LockResource(icon_loaded)) : nullptr;
    if (icon_bytes == nullptr || icon_size < 16) {
        return std::nullopt;
    }

    // PNG-compressed icon resource (standard for 256px Vista+ icons)
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (icon_size >= sizeof(kPngMagic) &&
        std::memcmp(icon_bytes, kPngMagic, sizeof(kPngMagic)) == 0) {
        auto decoded = core::TextureResourcePool::DecodeWicMemoryToCpuPixels(
            icon_bytes, icon_size, target_px, target_px);
        if (decoded.IsOk() && decoded.Value().IsValid()) {
            return std::move(decoded.Value());
        }
        return std::nullopt;
    }

    // Uncompressed DIB icon resource: instantiate at its native dimensions (zero GDI scaling),
    // then downscale cleanly to exact target_px via WIC HighQualityCubic.
    HICON hicon = ::CreateIconFromResourceEx(
        const_cast<PBYTE>(icon_bytes),
        icon_size,
        TRUE,
        0x00030000,
        static_cast<int>(best_w),
        static_cast<int>(best_h),
        LR_DEFAULTCOLOR);
    if (hicon == nullptr) {
        return std::nullopt;
    }
    auto conv = core::TextureResourcePool::ConvertHIconToCpuPixels(hicon, target_px);
    ::DestroyIcon(hicon);
    if (conv.IsOk() && conv.Value().IsValid()) {
        return std::move(conv.Value());
    }
    return std::nullopt;
}

[[nodiscard]] std::wstring TrimMenuWhitespace(std::wstring_view sv) {
    size_t start = 0;
    while (start < sv.size() && (sv[start] == L' ' || sv[start] == L'\t' ||
                                 sv[start] == L'\r' || sv[start] == L'\n')) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && (sv[end - 1] == L' ' || sv[end - 1] == L'\t' ||
                           sv[end - 1] == L'\r' || sv[end - 1] == L'\n')) {
        --end;
    }
    return std::wstring(sv.substr(start, end - start));
}

} // namespace

std::wstring TaskbarContextMenus::ResolveGroupAppDisplayName(const TaskbarAppGroup& group) const {
    const bool is_inproc_file_manager =
        (group.aumid == kFileManagerAumid) ||
        (group.pinned_item.aumid == kFileManagerAumid) ||
        (group.pinned_item.id == "builtin-filemgr");
    const bool is_inproc_settings = IsSettingsGroupMenu(group);
    const bool is_control_panel_group = IsControlPanelGroupMenu(group);

    if (group.is_pinned && !group.pinned_item.name.empty()) {
        return group.pinned_item.name;
    }
    if (is_inproc_file_manager) {
        return SelectZhEn(L"文件资源管理器", L"File Explorer");
    }
    if (is_control_panel_group) {
        return SelectZhEn(L"控制面板", L"Control Panel");
    }
    if (is_inproc_settings) {
        return SelectZhEn(L"设置", L"Settings");
    }

    // For unpinned running apps, resolve the canonical app name rather than the active window title.
    if (ctx_.appCatalog != nullptr) {
        std::vector<shell_view::CatalogAppEntry> entries;
        bool indexing = false;
        if (ctx_.appCatalog->QueryInstalledApps(entries, indexing)) {
            for (const auto& entry : entries) {
                if (entry.name.empty()) {
                    continue;
                }
                if (!group.aumid.empty() &&
                    EqualsCaseInsensitiveAsciiW(entry.action_path, group.aumid)) {
                    return entry.name;
                }
                if (!group.exe_or_target_path.empty() &&
                    (EqualsCaseInsensitiveAsciiW(entry.target_exe_path, group.exe_or_target_path) ||
                     EqualsCaseInsensitiveAsciiW(entry.action_path, group.exe_or_target_path))) {
                    return entry.name;
                }
            }
        }
    }

    if (group.is_uwp && !group.aumid.empty()) {
        const std::wstring apps_path = L"shell:AppsFolder\\" + group.aumid;
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (SUCCEEDED(::SHCreateItemFromParsingName(
                apps_path.c_str(), nullptr, IID_PPV_ARGS(&item))) &&
            item) {
            PWSTR raw_name = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &raw_name)) &&
                raw_name != nullptr) {
                std::wstring resolved = TrimMenuWhitespace(raw_name);
                ::CoTaskMemFree(raw_name);
                if (!resolved.empty()) {
                    return resolved;
                }
            }
        }
    }

    if (!group.exe_or_target_path.empty()) {
        const auto remote =
            shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(
                group.exe_or_target_path);
        if (!remote.is_remote) {
            Microsoft::WRL::ComPtr<IShellItem2> item2;
            if (SUCCEEDED(::SHCreateItemFromParsingName(
                    group.exe_or_target_path.c_str(), nullptr, IID_PPV_ARGS(&item2))) &&
                item2) {
                PWSTR desc = nullptr;
                if (SUCCEEDED(item2->GetString(PKEY_FileDescription, &desc)) && desc != nullptr) {
                    std::wstring resolved = TrimMenuWhitespace(desc);
                    ::CoTaskMemFree(desc);
                    if (!resolved.empty()) {
                        return resolved;
                    }
                }
            }
        }
        std::wstring stem = std::filesystem::path(group.exe_or_target_path).stem().wstring();
        if (!stem.empty()) {
            return stem;
        }
    }

    if (!group.display_name.empty()) {
        return group.display_name;
    }
    return SelectZhEn(L"打开", L"Open");
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> TaskbarContextMenus::ResolveGroupAppIconBitmap(
    const TaskbarAppGroup& group,
    uint32_t icon_px) {
    if (ctx_.texturePool == nullptr) {
        return nullptr;
    }

    auto make_comptr = [](ID2D1Bitmap1* raw) -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> ptr;
        if (raw != nullptr) {
            ptr = raw;
        }
        return ptr;
    };

    auto resolve_runtime_fallback = [&]() -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
        if (const auto* primary = group.GetPrimaryInstance();
            primary != nullptr && primary->runtime_icon_bitmap.IsValid()) {
            const uint64_t key = primary->runtime_icon_bitmap.pixel_hash ^ 0x544249434F4EULL;
            if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
                return make_comptr(existing);
            }
            core::CpuBitmapData cpu{};
            cpu.width = static_cast<uint32_t>(primary->runtime_icon_bitmap.width);
            cpu.height = static_cast<uint32_t>(primary->runtime_icon_bitmap.height);
            cpu.stride = cpu.width * 4u;
            cpu.shared_pixels_pbgra = primary->runtime_icon_bitmap.premultiplied_bgra.SharedPtr();
            return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                key, cpu, core::TextureCacheTier::DynamicLru, false));
        }
        return nullptr;
    };

    if (group.has_dynamic_runtime_icon) {
        if (auto dyn_bmp = resolve_runtime_fallback()) {
            return dyn_bmp;
        }
    }

    const bool is_file_manager_group =
        (group.aumid == kFileManagerAumid) ||
        (group.pinned_item.aumid == kFileManagerAumid) ||
        (group.pinned_item.id == "builtin-filemgr");
    const bool is_control_panel_group = IsControlPanelGroupMenu(group);
    const bool is_settings_group = IsSettingsGroupMenu(group);
    const bool skip_stale_control_panel_cache =
        is_control_panel_group && IsExplorerBinaryTargetMenu(group.pinned_item.target);

    // 1. Pinned 256px PNG cache decoded directly to exact icon_px
    if (!is_file_manager_group && !skip_stale_control_panel_cache &&
        group.is_pinned && ctx_.pinnedMgr != nullptr && !group.pinned_item.icon_cache.empty()) {
        const std::filesystem::path cached_png =
            ctx_.pinnedMgr->ResolveCachedIconFullPath(group.pinned_item);
        if (!cached_png.empty()) {
            const uint64_t key =
                core::TextureResourcePool::ComputeTextureKey(cached_png.wstring(), icon_px);
            if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(key)) {
                return make_comptr(existing);
            }
            auto decoded = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                cached_png, icon_px, icon_px);
            if (decoded.IsOk() && decoded.Value().IsValid()) {
                return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                    key, decoded.Value(), core::TextureCacheTier::DynamicLru));
            }
        }
    }

    // 2. High-DPI IconExtractionPipeline (exact icon_px, SIIGBF_BIGGERSIZEOK, unplated UWP MRT)
    if (ctx_.iconPipeline != nullptr) {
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
            req.path_or_aumid =
                (!group.aumid.empty() && group.is_uwp)
                    ? group.aumid
                    : (!group.exe_or_target_path.empty() ? group.exe_or_target_path
                                                         : group.pinned_item.target);
            req.is_uwp_aumid = group.is_uwp && !group.aumid.empty();
            if (group.pinned_item.type == "folder") {
                req.item_kind = shell_view::ShellItemKind::Directory;
            }
        }
        req.target_size_px = icon_px;
        req.allow_content_thumbnail = false;
        req.suppress_auto_overlays = true;

        if (!req.path_or_aumid.empty()) {
            const bool is_remote =
                !req.is_uwp_aumid &&
                shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(
                    req.path_or_aumid)
                    .is_remote;
            if (!is_remote) {
                const uint64_t pipe_key = ctx_.iconPipeline->ComputeRequestKey(req);
                if (ID2D1Bitmap1* existing = ctx_.texturePool->FindTexture(pipe_key)) {
                    return make_comptr(existing);
                }
                auto cpu_res = shell_view::IconExtractionPipeline::ExtractIconCpuBitmapSync(req);
                if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
                    return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                        pipe_key, cpu_res.Value(), core::TextureCacheTier::DynamicLru));
                }
            }
        }
    }

    // 3. Fallback to runtime window HICON bitmap
    return resolve_runtime_fallback();
}

Microsoft::WRL::ComPtr<ID2D1Bitmap1> TaskbarContextMenus::ResolveJumpListIconBitmap(
    const JumpListEntry& entry,
    uint32_t icon_px) {
    if (ctx_.texturePool == nullptr) {
        return nullptr;
    }

    auto make_comptr = [](ID2D1Bitmap1* raw) -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> ptr;
        if (raw != nullptr) {
            ptr = raw;
        }
        return ptr;
    };

    if (!entry.icon_location.empty()) {
        const auto remote =
            shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(entry.icon_location);
        if (remote.is_remote) {
            return nullptr;
        }

        const std::wstring key_str =
            L"jl|" + entry.icon_location + L"|" + std::to_wstring(entry.icon_index);
        const uint64_t key = core::TextureResourcePool::ComputeTextureKey(key_str, icon_px);
        if (auto* cached = ctx_.texturePool->FindTexture(key)) {
            return make_comptr(cached);
        }

        const std::wstring ext = std::filesystem::path(entry.icon_location).extension().wstring();
        const bool is_raster_image =
            EqualsCaseInsensitiveAsciiW(ext, L".png") ||
            EqualsCaseInsensitiveAsciiW(ext, L".jpg") ||
            EqualsCaseInsensitiveAsciiW(ext, L".jpeg") ||
            EqualsCaseInsensitiveAsciiW(ext, L".bmp") ||
            EqualsCaseInsensitiveAsciiW(ext, L".webp");
        const bool is_ico_file =
            EqualsCaseInsensitiveAsciiW(ext, L".ico") && entry.icon_index == 0;

        if (is_raster_image || is_ico_file) {
            auto decoded = core::TextureResourcePool::DecodeWicFileToCpuPixels(
                std::filesystem::path(entry.icon_location), icon_px, icon_px);
            if (decoded.IsOk() && decoded.Value().IsValid()) {
                return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                    key, decoded.Value(), core::TextureCacheTier::DynamicLru));
            }
            if (is_raster_image) {
                return nullptr;
            }
        }

        std::wstring resolved_module = entry.icon_location;
        if (resolved_module.find(L'\\') == std::wstring::npos &&
            resolved_module.find(L'/') == std::wstring::npos) {
            wchar_t found_buf[MAX_PATH * 2]{};
            if (::SearchPathW(
                    nullptr,
                    resolved_module.c_str(),
                    nullptr,
                    static_cast<DWORD>(std::size(found_buf)),
                    found_buf,
                    nullptr) > 0) {
                resolved_module.assign(found_buf);
            }
        }

        if (auto crisp = TryExtractCrispModuleIconPixels(resolved_module, entry.icon_index, icon_px);
            crisp.has_value() && crisp->IsValid()) {
            return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                key, *crisp, core::TextureCacheTier::DynamicLru));
        }

        HICON hicon = nullptr;
        if (FAILED(::SHDefExtractIconW(
                resolved_module.c_str(),
                entry.icon_index,
                0,
                &hicon,
                nullptr,
                icon_px)) ||
            hicon == nullptr) {
            hicon = nullptr;
            const UINT extracted = ::PrivateExtractIconsW(
                resolved_module.c_str(),
                entry.icon_index,
                static_cast<int>(icon_px),
                static_cast<int>(icon_px),
                &hicon,
                nullptr,
                1,
                LR_DEFAULTCOLOR);
            if ((extracted == 0 || extracted == static_cast<UINT>(-1) || hicon == nullptr) &&
                entry.icon_index >= 0) {
                hicon = nullptr;
                (void)::ExtractIconExW(resolved_module.c_str(), entry.icon_index, nullptr, &hicon, 1);
            }
        }
        if (hicon != nullptr) {
            auto* bmp = ctx_.texturePool->PutTextureFromHIcon(
                key, hicon, icon_px, core::TextureCacheTier::DynamicLru);
            ::DestroyIcon(hicon);
            return make_comptr(bmp);
        }
        return nullptr;
    }

    if (!entry.target_path.empty() && entry.uwp_aumid.empty()) {
        const auto remote =
            shell_view::IconExtractionPipeline::AnalyzePathRemoteCharacteristics(entry.target_path);
        if (remote.is_remote) {
            return nullptr;
        }
        shell_view::IconExtractionRequest req{};
        req.path_or_aumid = entry.target_path;
        req.target_size_px = icon_px;
        req.allow_content_thumbnail = false;
        req.suppress_auto_overlays = true;

        const uint64_t key =
            (ctx_.iconPipeline != nullptr)
                ? ctx_.iconPipeline->ComputeRequestKey(req)
                : core::TextureResourcePool::ComputeTextureKey(L"jlt|" + entry.target_path, icon_px);
        if (auto* cached = ctx_.texturePool->FindTexture(key)) {
            return make_comptr(cached);
        }
        auto cpu_res = shell_view::IconExtractionPipeline::ExtractIconCpuBitmapSync(req);
        if (cpu_res.IsOk() && cpu_res.Value().IsValid()) {
            return make_comptr(ctx_.texturePool->PutTextureFromPixels(
                key, cpu_res.Value(), core::TextureCacheTier::DynamicLru));
        }
    }

    return nullptr;
}

void TaskbarContextMenus::InvokeJumpListEntry(
    const JumpListEntry& entry,
    HMONITOR target_monitor) {
    if (!entry.uwp_aumid.empty()) {
        os::ProcessLauncher::LaunchUwpByAumidAsync(
            entry.uwp_aumid,
            entry.arguments,
            nullptr,
            target_monitor);
        return;
    }
    if (entry.target_path.empty()) {
        return;
    }

    os::LaunchRequest req{};
    req.target = entry.target_path;
    req.arguments = entry.arguments;
    req.working_dir = entry.working_dir;
    req.kind = os::LaunchTargetKind::AutoDetect;
    req.run_as_admin = entry.run_as_admin;
    req.show_cmd = (entry.show_cmd > 0) ? entry.show_cmd : SW_SHOWNORMAL;
    req.target_monitor = target_monitor;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

// ============================================================================
// Action Executors (Win+X, App Group, Process Termination)
// ============================================================================

void TaskbarContextMenus::LaunchPreferredTerminal(bool as_admin, HMONITOR target_monitor) {
    const HMONITOR resolved_mon = (target_monitor != nullptr) ? target_monitor : active_monitor_;
    // Prefer Windows Terminal (wt.exe) if available in LocalAppData\Microsoft\WindowsApps, else PowerShell
    std::wstring wt_path = os::ProcessLauncher::ExpandEnvStrings(
        L"%LOCALAPPDATA%\\Microsoft\\WindowsApps\\wt.exe");
    const bool has_wt = os::ProcessLauncher::TargetExists(wt_path, os::LaunchTargetKind::Win32App);
    const std::wstring default_wd = os::ProcessLauncher::ExpandEnvStrings(
        as_admin ? L"%SystemRoot%\\System32" : L"%USERPROFILE%");

    os::LaunchRequest req{};
    req.target = has_wt ? std::move(wt_path) : L"powershell.exe";
    req.working_dir = default_wd;
    req.kind = os::LaunchTargetKind::Win32App;
    req.run_as_admin = as_admin;
    req.target_monitor = resolved_mon;
    req.relocate_to_target_monitor = true;

    if (has_wt) {
        os::ProcessLauncher::LaunchAsync(
            std::move(req),
            [as_admin, default_wd, resolved_mon](const Result<os::LaunchOutcome>& res) {
                if (res.IsError() && res.Code() != ErrorCode::Cancelled) {
                    os::LaunchRequest fallback{};
                    fallback.target = L"powershell.exe";
                    fallback.working_dir = default_wd;
                    fallback.kind = os::LaunchTargetKind::Win32App;
                    fallback.run_as_admin = as_admin;
                    fallback.target_monitor = resolved_mon;
                    fallback.relocate_to_target_monitor = true;
                    os::ProcessLauncher::LaunchAsync(std::move(fallback));
                }
            });
    } else {
        os::ProcessLauncher::LaunchAsync(std::move(req));
    }
}

void TaskbarContextMenus::LaunchGroupInstance(const TaskbarAppGroup& group, bool as_admin) {
    const HMONITOR launch_mon = active_monitor_;
    if (IsSettingsGroupMenu(group) && ctx_.eventBus) {
        HMONITOR mon = launch_mon;
        if (mon == nullptr) {
            POINT pt{};
            ::GetCursorPos(&pt);
            mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        }
        events::RequestToggleFlyoutEvent ev{};
        ev.target = events::FlyoutKind::SettingsDialog;
        ev.mode = events::FlyoutToggleMode::OpenOnly;
        ev.anchorMonitor = mon;
        ctx_.eventBus->Publish(ev);
        return;
    }

    const bool is_file_manager_group =
        (group.aumid == kFileManagerAumid) ||
        (group.pinned_item.aumid == kFileManagerAumid) ||
        (group.is_pinned && IsHostBinaryTargetMenu(group.pinned_item.target));
    if (is_file_manager_group && ctx_.eventBus && !as_admin) {
        std::wstring start_folder = shell_view::kVirtualPathThisPc;
        if (ctx_.configCenter) {
            const auto fm_cfg = ctx_.configCenter->GetConfig().file_manager;
            if (fm_cfg.default_start_page == "desktop") {
                start_folder = shell_view::kVirtualPathDesktop;
            } else if (fm_cfg.default_start_page == "custom_path" &&
                       !fm_cfg.custom_start_path.empty()) {
                start_folder = os::ProcessLauncher::ExpandEnvStrings(fm_cfg.custom_start_path);
            }
        }
        events::RequestNavigateAndSelectEvent nav{};
        nav.folderOrVirtualPath = std::move(start_folder);
        nav.forceNewWindow = true;
        nav.preferredMonitor = launch_mon;
        ctx_.eventBus->Publish(nav);
        return;
    }

    if (group.is_pinned && ctx_.pinnedMgr) {
        if (IsControlPanelGroupMenu(group) &&
            IsExplorerBinaryTargetMenu(group.pinned_item.target) &&
            group.pinned_item.args.empty()) {
            os::LaunchRequest req{};
            if (as_admin || group.pinned_item.run_as_admin) {
                req.target = L"control.exe";
                req.kind = os::LaunchTargetKind::Win32App;
                req.run_as_admin = true;
            } else {
                req.target = std::wstring(shell_view::kVirtualPathControlPanel);
            }
            req.target_monitor = launch_mon;
            os::ProcessLauncher::LaunchAsync(std::move(req));
            return;
        }
        ctx_.pinnedMgr->LaunchPinnedItemWithSelfHealing(
            events::PinTargetArea::Taskbar,
            group.pinned_item,
            as_admin,
            launch_mon);
        return;
    }

    if (group.is_uwp && !group.aumid.empty() && !as_admin) {
        os::ProcessLauncher::LaunchUwpByAumidAsync(group.aumid, {}, nullptr, launch_mon);
        return;
    }

    const std::wstring target = ResolveGroupTargetOrAumid(group);
    if (target.empty()) {
        return;
    }

    os::LaunchRequest req{};
    if (as_admin && shell_view::IsControlPanelVirtualPath(target)) {
        req.target = L"control.exe";
        req.kind = os::LaunchTargetKind::Win32App;
    } else {
        req.target = target;
        req.kind = group.is_uwp ? os::LaunchTargetKind::UwpApp : os::LaunchTargetKind::AutoDetect;
    }
    req.run_as_admin = as_admin;
    req.target_monitor = launch_mon;
    os::ProcessLauncher::LaunchAsync(std::move(req));
}

void TaskbarContextMenus::OpenGroupFileLocation(const TaskbarAppGroup& group) {
    std::wstring target_path = group.exe_or_target_path;
    if (target_path.empty() && group.is_pinned) {
        target_path = group.pinned_item.target;
    }
    if (target_path.empty()) {
        if (const auto* primary = group.GetPrimaryInstance()) {
            target_path = primary->exe_path;
        }
    }
    if (target_path.empty()) {
        return;
    }

    const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(target_path);
    const std::filesystem::path fs_path(expanded);
    const std::wstring parent_dir = fs_path.parent_path().wstring();

    // Publish RequestNavigateAndSelectEvent to wake LiteShell File Manager
    // and scroll/highlight the target executable in the center of the viewport!
    if (ctx_.eventBus && !parent_dir.empty()) {
        events::RequestNavigateAndSelectEvent nav_ev{};
        nav_ev.folderOrVirtualPath = parent_dir;
        nav_ev.selectItemPaths.push_back(expanded);
        nav_ev.forceNewWindow = false;
        nav_ev.openInNewTab = true;
        nav_ev.preferredMonitor = active_monitor_;
        ctx_.eventBus->Publish(nav_ev);
        return;
    }

    os::ProcessLauncher::OpenFileLocationAsync(expanded);
}

void TaskbarContextMenus::TogglePinGroupToStartMenu(const TaskbarAppGroup& group) {
    if (!ctx_.pinnedMgr) {
        return;
    }

    const std::wstring target = ResolveGroupTargetOrAumid(group);
    if (!target.empty() &&
        ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, target)) {
        (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::StartMenu, target);
        return;
    }
    if (!group.aumid.empty() &&
        ctx_.pinnedMgr->IsPinned(events::PinTargetArea::StartMenu, group.aumid)) {
        (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::StartMenu, group.aumid);
        return;
    }

    // Support pinning running portable apps or UWP apps directly from HWND
    if (const auto* primary = group.GetPrimaryInstance();
        primary != nullptr && primary->hwnd != nullptr) {
        (void)ctx_.pinnedMgr->PinRunningWindow(
            events::PinTargetArea::StartMenu,
            primary->hwnd,
            group.display_name);
        return;
    }

    if (!target.empty()) {
        (void)ctx_.pinnedMgr->PinItem(
            events::PinTargetArea::StartMenu,
            target,
            group.display_name);
    }
}

void TaskbarContextMenus::TogglePinGroupToTaskbar(const TaskbarAppGroup& group) {
    if (!ctx_.pinnedMgr) {
        return;
    }

    const std::wstring target = ResolveGroupTargetOrAumid(group);
    if (group.is_pinned && !group.pinned_item.id.empty()) {
        (void)ctx_.pinnedMgr->UnpinItem(
            events::PinTargetArea::Taskbar,
            os::FileSystemUtils::Utf8ToWide(group.pinned_item.id));
        return;
    }
    if (!target.empty() &&
        ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, target)) {
        (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, target);
        return;
    }
    if (!group.aumid.empty() &&
        ctx_.pinnedMgr->IsPinned(events::PinTargetArea::Taskbar, group.aumid)) {
        (void)ctx_.pinnedMgr->UnpinItem(events::PinTargetArea::Taskbar, group.aumid);
        return;
    }

    if (const auto* primary = group.GetPrimaryInstance();
        primary != nullptr && primary->hwnd != nullptr) {
        (void)ctx_.pinnedMgr->PinRunningWindow(
            events::PinTargetArea::Taskbar,
            primary->hwnd,
            group.display_name);
        return;
    }

    if (!target.empty()) {
        (void)ctx_.pinnedMgr->PinItem(
            events::PinTargetArea::Taskbar,
            target,
            group.display_name);
    }
}

void TaskbarContextMenus::CloseAllGroupWindowsGracefully(const TaskbarAppGroup& group) noexcept {
    for (const auto& inst : group.instances) {
        if (inst.hwnd && ::IsWindow(inst.hwnd)) {
            DWORD_PTR res = 0;
            if (::SendMessageTimeoutW(
                    inst.hwnd,
                    WM_SYSCOMMAND,
                    SC_CLOSE,
                    0,
                    SMTO_ABORTIFHUNG | SMTO_NORMAL,
                    120,
                    &res) == 0) {
                if (!os::uiaccess::PostMessageWithFallback(inst.hwnd, WM_SYSCOMMAND, SC_CLOSE, 0)) {
                    (void)os::uiaccess::PostMessageWithFallback(inst.hwnd, WM_CLOSE, 0, 0);
                }
            }
        }
    }
}

void TaskbarContextMenus::ForceTerminateGroupProcesses(const TaskbarAppGroup& group) noexcept {
    // Force end task for unresponsive / hung processes.
    // Penetrate ApplicationFrameHost.exe to the hosted UWP child CoreWindow PID so shared UWP host
    // is never killed!
    std::unordered_set<DWORD> terminated_pids;
    for (const auto& inst : group.instances) {
        const DWORD pid = WindowTracker::QueryEffectiveTargetProcessId(inst.hwnd, inst.process_id);
        if (pid == 0 || pid == ::GetCurrentProcessId() || terminated_pids.contains(pid)) {
            continue;
        }

        // Guard against killing ApplicationFrameHost.exe if a UWP child CoreWindow already exited
        const std::wstring img_path = WindowTracker::QueryProcessImagePath(pid, nullptr);
        if (img_path.ends_with(L"ApplicationFrameHost.exe") ||
            img_path.ends_with(L"applicationframehost.exe")) {
            if (inst.hwnd && ::IsWindow(inst.hwnd)) {
                (void)os::uiaccess::PostMessageWithFallback(inst.hwnd, WM_CLOSE, 0, 0);
            }
            continue;
        }

        terminated_pids.insert(pid);

        HANDLE h_proc = ::OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (h_proc != nullptr) {
            (void)::TerminateProcess(h_proc, 1);
            ::CloseHandle(h_proc);
        }
    }
}

// ============================================================================
// Win32 Message Handling
// ============================================================================

void TaskbarContextMenus::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    os::Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    widget_host_.SetDpi(new_dpi);
    if (is_open_) {
        PaintMenuFrame();
    }
}

void TaskbarContextMenus::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_open_) {
        PaintMenuFrame();
    }
    ::EndPaint(GetHwnd(), &ps);
}

bool TaskbarContextMenus::HandleKeyDown(WPARAM vk) {
    if (!is_open_) {
        return false;
    }

    const bool submenu_open = (submenu_window_ && submenu_window_->IsOpen());

    if (vk == VK_ESCAPE) {
        if (submenu_open) {
            const auto parent_idx = open_submenu_parent_index_;
            CloseSubmenu();
            if (parent_idx.has_value()) {
                hovered_index_ = parent_idx;
            }
            if (list_widget_) {
                list_widget_->Invalidate();
            }
            PaintMenuFrame();
        } else {
            DismissMenu();
        }
        return true;
    }

    if (submenu_open) {
        if (vk == VK_LEFT) {
            const auto parent_idx = open_submenu_parent_index_;
            CloseSubmenu();
            if (parent_idx.has_value()) {
                hovered_index_ = parent_idx;
            }
            if (list_widget_) {
                list_widget_->Invalidate();
            }
            PaintMenuFrame();
            return true;
        }
        if (vk == VK_UP) {
            submenu_window_->MoveSelection(-1, false);
            return true;
        }
        if (vk == VK_DOWN) {
            submenu_window_->MoveSelection(+1, false);
            return true;
        }
        if (vk == VK_HOME || vk == VK_PRIOR) {
            submenu_window_->MoveSelection(-1, true);
            return true;
        }
        if (vk == VK_END || vk == VK_NEXT) {
            submenu_window_->MoveSelection(+1, true);
            return true;
        }
        if (vk == VK_RETURN || vk == VK_SPACE) {
            auto action = submenu_window_->TakeSelectedAction();
            if (action) {
                DismissMenu();
                action();
            }
            return true;
        }
        if (active_kind_ == ActiveMenuKind::WinXMenu && vk >= 'A' && vk <= 'Z') {
            auto action = submenu_window_->TakeMnemonicAction(static_cast<wchar_t>(vk));
            if (action) {
                DismissMenu();
                action();
            }
            return true;
        }
        return true;
    }

    auto move_root_selection = [&](int delta, bool to_edge) {
        std::vector<size_t> selectable;
        selectable.reserve(items_.size());
        for (size_t i = 0; i < items_.size(); ++i) {
            if (!items_[i].IsNonInteractive()) {
                selectable.push_back(i);
            }
        }
        if (selectable.empty()) {
            return;
        }
        if (to_edge) {
            hovered_index_ = (delta < 0) ? selectable.front() : selectable.back();
        } else if (!hovered_index_.has_value()) {
            hovered_index_ = (delta < 0) ? selectable.back() : selectable.front();
        } else {
            size_t pos = 0;
            for (size_t i = 0; i < selectable.size(); ++i) {
                if (selectable[i] == *hovered_index_) {
                    pos = i;
                    break;
                }
            }
            const size_t n = selectable.size();
            const size_t next_pos = (delta < 0) ? ((pos + n - 1) % n) : ((pos + 1) % n);
            hovered_index_ = selectable[next_pos];
        }
        if (hovered_index_.has_value()) {
            EnsureRootItemVisible(*hovered_index_);
        }
        if (list_widget_) {
            list_widget_->Invalidate();
        }
        PaintMenuFrame();
    };

    if (vk == VK_UP) {
        move_root_selection(-1, false);
        return true;
    }
    if (vk == VK_DOWN) {
        move_root_selection(+1, false);
        return true;
    }
    if (vk == VK_HOME || vk == VK_PRIOR) {
        move_root_selection(-1, true);
        return true;
    }
    if (vk == VK_END || vk == VK_NEXT) {
        move_root_selection(+1, true);
        return true;
    }
    if (vk == VK_RIGHT) {
        if (hovered_index_.has_value() && *hovered_index_ < items_.size() &&
            !items_[*hovered_index_].submenu_items.empty()) {
            OpenSubmenuForIndex(*hovered_index_, /*select_first_item=*/true);
        }
        return true;
    }
    if (vk == VK_RETURN || vk == VK_SPACE) {
        if (hovered_index_.has_value() && *hovered_index_ < items_.size()) {
            const auto& item = items_[*hovered_index_];
            if (!item.submenu_items.empty()) {
                OpenSubmenuForIndex(*hovered_index_, /*select_first_item=*/true);
            } else if (item.on_invoke) {
                auto action = item.on_invoke;
                DismissMenu();
                action();
            }
        }
        return true;
    }
    if (active_kind_ == ActiveMenuKind::WinXMenu && vk >= 'A' && vk <= 'Z') {
        const wchar_t target_ch = static_cast<wchar_t>(vk);
        for (size_t i = 0; i < items_.size(); ++i) {
            const auto& item = items_[i];
            if (item.IsNonInteractive() || item.mnemonic_key != target_ch) {
                continue;
            }
            if (!item.submenu_items.empty()) {
                hovered_index_ = i;
                OpenSubmenuForIndex(i, /*select_first_item=*/true);
            } else if (item.on_invoke) {
                auto action = item.on_invoke;
                DismissMenu();
                action();
            }
            return true;
        }
        return true;
    }
    return false;
}

std::optional<LRESULT> TaskbarContextMenus::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }

    if (msg == WM_MOUSEMOVE) {
        if (!is_mouse_inside_) {
            is_mouse_inside_ = true;
            NotifyCombinedHoverState();
        }
    } else if (msg == WM_MOUSELEAVE) {
        if (is_mouse_inside_) {
            is_mouse_inside_ = false;
            NotifyCombinedHoverState();
        }
    } else if (msg == WM_MOUSEWHEEL) {
        if (IsRootScrollable()) {
            HandleRootWheelInput(GET_WHEEL_DELTA_WPARAM(wparam));
        }
        return 0;
    } else if (msg == WM_MOUSEHWHEEL) {
        return 0;
    } else if (msg == WM_KEYDOWN) {
        (void)HandleKeyDown(wparam);
        return 0;
    } else if (msg == WM_CHAR || msg == WM_SYSCHAR) {
        return 0;
    } else if (msg == WM_TIMER && wparam == kTimerIdOutsideWatch && is_open_) {
        const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
        const bool any_mouse_down =
            (input_mask & liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask) != 0;
        const bool mouse_newly_pressed = any_mouse_down && !outside_watch_mouse_was_down_;
        outside_watch_mouse_was_down_ = any_mouse_down;
        POINT pt{};
        const bool has_cursor = (::GetCursorPos(&pt) != FALSE);
        const PointI screen_pt{pt.x, pt.y};

        if (mouse_newly_pressed && has_cursor) {
            const bool in_parent = GetWindowBounds().Contains(screen_pt);
            const bool in_sub =
                (submenu_window_ && submenu_window_->IsOpen() &&
                 submenu_window_->GetWindowBounds().Contains(screen_pt));
            const bool in_winx_anchor =
                (active_kind_ == ActiveMenuKind::WinXMenu &&
                 active_anchor_rect_.Height() > 4 &&
                 active_anchor_rect_.Contains(screen_pt));
            if (!in_parent && !in_sub && !in_winx_anchor) {
                DismissMenu();
                return 0;
            }
        }

        if (has_cursor && screen_pt != last_observed_cursor_pt_) {
            last_observed_cursor_pt_ = screen_pt;
            ReconcileSubmenuWithCursorScreenPoint(screen_pt);
        }
        return 0;
    }

    if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam);
        ui_res.has_value()) {
        if (is_open_ && surface_.HasDirtyRegion()) {
            PaintMenuFrame();
        }
        return ui_res;
    }

    return os::Win32Window::HandleMessage(msg, wparam, lparam);
}

void TaskbarContextMenus::InstallThreadInputHooks() noexcept {
    RemoveThreadInputHooks();
    const DWORD tid = ::GetCurrentThreadId();
    g_hooked_taskbar_menu = this;
    g_taskbar_menu_keyboard_hook = ::SetWindowsHookExW(
        WH_KEYBOARD,
        &TaskbarContextMenus::ThreadKeyboardHookProc,
        nullptr,
        tid);
    g_taskbar_menu_mouse_hook = ::SetWindowsHookExW(
        WH_MOUSE,
        &TaskbarContextMenus::ThreadMouseHookProc,
        nullptr,
        tid);
    if (g_taskbar_menu_keyboard_hook == nullptr && g_taskbar_menu_mouse_hook == nullptr) {
        g_hooked_taskbar_menu = nullptr;
    }
}

void TaskbarContextMenus::RemoveThreadInputHooks() noexcept {
    if (g_taskbar_menu_keyboard_hook != nullptr) {
        ::UnhookWindowsHookEx(g_taskbar_menu_keyboard_hook);
        g_taskbar_menu_keyboard_hook = nullptr;
    }
    if (g_taskbar_menu_mouse_hook != nullptr) {
        ::UnhookWindowsHookEx(g_taskbar_menu_mouse_hook);
        g_taskbar_menu_mouse_hook = nullptr;
    }
    if (g_hooked_taskbar_menu == this) {
        g_hooked_taskbar_menu = nullptr;
    }
}

LRESULT CALLBACK TaskbarContextMenus::ThreadKeyboardHookProc(
    int code,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    const HHOOK cur_hook = g_taskbar_menu_keyboard_hook;
    if (code == HC_ACTION && g_hooked_taskbar_menu != nullptr &&
        g_hooked_taskbar_menu->IsMenuOpen()) {
        const uint32_t vk = static_cast<uint32_t>(wparam);
        if (IsModifierOnlyKey(vk)) {
            return ::CallNextHookEx(cur_hook, code, wparam, lparam);
        }

        const uint32_t flags = static_cast<uint32_t>(lparam);
        const bool is_key_up = (flags & 0x80000000u) != 0;
        const bool alt =
            ((flags & 0x20000000u) != 0) || ((::GetKeyState(VK_MENU) & 0x8000) != 0);

        // Allow system window switching / closing and auto-dismiss the taskbar menu.
        if (alt && (vk == VK_TAB || vk == VK_F4)) {
            if (!is_key_up) {
                g_hooked_taskbar_menu->DismissMenu();
            }
            return ::CallNextHookEx(cur_hook, code, wparam, lparam);
        }

        if (!is_key_up) {
            (void)g_hooked_taskbar_menu->HandleKeyDown(wparam);
        }
        return 1;
    }
    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
}

LRESULT CALLBACK TaskbarContextMenus::ThreadMouseHookProc(
    int code,
    WPARAM wparam,
    LPARAM lparam) noexcept {
    const HHOOK cur_hook = g_taskbar_menu_mouse_hook;
    if (code == HC_ACTION && lparam != 0 &&
        g_hooked_taskbar_menu != nullptr && g_hooked_taskbar_menu->IsMenuOpen() &&
        (wparam == WM_MOUSEWHEEL || wparam == WM_MOUSEHWHEEL)) {
        if (wparam == WM_MOUSEWHEEL) {
            const auto* mhs = reinterpret_cast<const MOUSEHOOKSTRUCT*>(lparam);
            const PointI pt{mhs->pt.x, mhs->pt.y};
            if (g_hooked_taskbar_menu->submenu_window_ &&
                g_hooked_taskbar_menu->submenu_window_->IsOpen() &&
                g_hooked_taskbar_menu->submenu_window_->IsScrollable() &&
                g_hooked_taskbar_menu->submenu_window_->GetWindowBounds().Contains(pt)) {
                if (mhs->hwnd == g_hooked_taskbar_menu->submenu_window_->GetHwnd()) {
                    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
                }
                const auto* mhs_ex = reinterpret_cast<const MOUSEHOOKSTRUCTEX*>(lparam);
                const int16_t wheel_raw = static_cast<int16_t>(HIWORD(mhs_ex->mouseData));
                g_hooked_taskbar_menu->submenu_window_->HandleWheelInput(wheel_raw);
                return 1;
            }
            if (g_hooked_taskbar_menu->IsRootScrollable() &&
                g_hooked_taskbar_menu->GetWindowBounds().Contains(pt)) {
                if (mhs->hwnd == g_hooked_taskbar_menu->GetHwnd()) {
                    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
                }
                const auto* mhs_ex = reinterpret_cast<const MOUSEHOOKSTRUCTEX*>(lparam);
                const int16_t wheel_raw = static_cast<int16_t>(HIWORD(mhs_ex->mouseData));
                g_hooked_taskbar_menu->HandleRootWheelInput(wheel_raw);
                return 1;
            }
        }
        return 1;
    }
    return ::CallNextHookEx(cur_hook, code, wparam, lparam);
}

} // namespace liteshell::modules::taskbar
