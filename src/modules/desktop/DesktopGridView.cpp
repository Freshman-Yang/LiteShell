#include "os/pch.h"
#include "DesktopGridView.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "common/ImeCompat.h"
#include "core/bus/EventBus.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "ui/controls/ItemCheckboxPainter.h"
#include <cmath>
#include <cwctype>
#include <limits>

namespace liteshell::modules::desktop {

namespace {

constexpr float kDesktopOuterPadXDip = 6.0f;
constexpr float kDesktopOuterTopPadDip = 12.0f;
constexpr float kDesktopOuterBottomPadDip = 4.0f;
constexpr float kDesktopCellTopPadDip = 4.0f;
constexpr float kDesktopCellSidePadDip = 4.0f;
constexpr float kDesktopCellIconTextGapDip = 4.0f;
constexpr float kDesktopCellBottomPadDip = 4.0f;
constexpr float kDefaultTaskbarSafeHeightDip = 48.0f;
constexpr uint64_t kTypeAheadResetTimeoutMs = 1000;

[[nodiscard]] ColorRgba BlendRgb(const ColorRgba& a, const ColorRgba& b, float t) noexcept {
    const float k = std::clamp(t, 0.0f, 1.0f);
    return ColorRgba{
        a.r + (b.r - a.r) * k,
        a.g + (b.g - a.g) * k,
        a.b + (b.b - a.b) * k,
        a.a + (b.a - a.a) * k,
    };
}

void DrawDesktopLabelWithShadow(
    const ui::PaintContext& ctx,
    IDWriteTextLayout* layout,
    PointF origin_dip,
    float item_opacity) {
    if (!ctx.IsValid() || layout == nullptr || item_opacity <= 0.005f) {
        return;
    }

    const float scale = (std::max)(1.0f, GetDpiScaleFactor(ctx.dpi));
    const float px_dip = 1.0f / scale;
    const float sx_px = std::round(origin_dip.x * scale);
    const float sy_px = std::round(origin_dip.y * scale);
    const float sx = sx_px * px_dip;
    const float sy = sy_px * px_dip;

    // Direct2D snaps each DrawTextLayout pass's vertical baseline round(y_px + font_baseline_px)
    // independently to integer physical pixels. Using exact integer physical-pixel vertical steps
    // (-1px, 0px, +1px, +drop_px) guarantees identical pixel offsets across all font families
    // (e.g. Segoe UI Variable Text .898 vs Microsoft YaHei UI .375) and multi-line layouts.
    const float y_up_1px = (sy_px - 1.0f) * px_dip;
    const float y_dn_1px = (sy_px + 1.0f) * px_dip;
    const float drop_px = (std::max)(1.0f, std::round(1.0f * scale));
    const float y_drop = (sy_px + drop_px) * px_dip;

    // 1. Subtle -1px top edge guard so #FFFFFF glyphs remain crisp on pure #FFFFFF wallpapers
    //    without darkening the top edge enough to flatten top-lit 3D relief.
    const float top_halo_alpha = std::clamp(0.12f * item_opacity, 0.0f, 1.0f);
    if (top_halo_alpha > 0.005f) {
        if (auto* top_brush = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, top_halo_alpha})) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(sx, y_up_1px),
                layout,
                top_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }

    // 2. Tight left/right contour halo + +1px mid-shadow transition on HiDPI (drop_px >= 2px)
    const float contour_alpha = std::clamp(0.36f * item_opacity, 0.0f, 1.0f);
    if (contour_alpha > 0.005f) {
        if (auto* contour_brush = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, contour_alpha})) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F((sx_px - 0.75f) * px_dip, sy),
                layout,
                contour_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
            ctx.dc->DrawTextLayout(
                D2D1::Point2F((sx_px + 0.75f) * px_dip, sy),
                layout,
                contour_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
            if (drop_px >= 1.5f) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(sx, y_dn_1px),
                    layout,
                    contour_brush,
                    D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
    }

    // 3. Soft directional Win11 drop shadow beneath glyphs for consistent 3D depth
    const float diag_alpha = std::clamp(0.28f * item_opacity, 0.0f, 1.0f);
    if (diag_alpha > 0.005f) {
        if (auto* diag_brush = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, diag_alpha})) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F((sx_px - 0.85f) * px_dip, y_drop),
                layout,
                diag_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
            ctx.dc->DrawTextLayout(
                D2D1::Point2F((sx_px + 0.85f) * px_dip, y_drop),
                layout,
                diag_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }

    const float drop_alpha = std::clamp(0.62f * item_opacity, 0.0f, 1.0f);
    if (drop_alpha > 0.005f) {
        if (auto* drop_brush = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.0f, 0.0f, 0.0f, drop_alpha})) {
            ctx.dc->DrawTextLayout(
                D2D1::Point2F(sx, y_drop),
                layout,
                drop_brush,
                D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }

    // 4. Crisp always-white (#FFFFFF) foreground text pass
    const ColorRgba fg_col = DesktopGridView::ResolveDesktopIconLabelColor(true, item_opacity);
    if (auto* fg_brush = ctx.brushes->GetOrCreateSolidBrush(fg_col)) {
        ctx.dc->DrawTextLayout(
            D2D1::Point2F(sx, sy),
            layout,
            fg_brush,
            D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    }
}

[[nodiscard]] PointI FindNearestFreeGridSlot(
    const std::unordered_set<uint64_t>& occupied_cells,
    int32_t columns,
    int32_t rows,
    PointI desired) noexcept {
    const int32_t safe_cols = (std::max)(1, columns);
    const int32_t safe_rows = (std::max)(1, rows);
    const PointI clamped{
        std::clamp(desired.x, 0, safe_cols - 1),
        std::clamp(desired.y, 0, safe_rows - 1),
    };

    if (!occupied_cells.contains(DesktopStateStore::PackCellCoord(clamped.x, clamped.y))) {
        return clamped;
    }

    // Search free slots in visible grid minimizing squared distance (tie-breaking column-major forward)
    int64_t best_score = (std::numeric_limits<int64_t>::max)();
    PointI best_cell{-1, -1};
    for (int32_t col = 0; col < safe_cols; ++col) {
        for (int32_t row = 0; row < safe_rows; ++row) {
            if (occupied_cells.contains(DesktopStateStore::PackCellCoord(col, row))) {
                continue;
            }
            const int64_t dx = static_cast<int64_t>(col - clamped.x);
            const int64_t dy = static_cast<int64_t>(row - clamped.y);
            const int64_t dist2 = dx * dx + dy * dy;
            // Slight preference for staying in the same column downward, then向右 adjacent column
            const int64_t dir_bias = (col >= clamped.x ? 0 : 2) + (row >= clamped.y ? 0 : 1);
            const int64_t score = dist2 * 16 + dir_bias;
            if (score < best_score) {
                best_score = score;
                best_cell = PointI{col, row};
            }
        }
    }

    if (best_cell.x >= 0 && best_cell.y >= 0) {
        return best_cell;
    }

    return DesktopStateStore::FindFirstFreeColumnMajorSlot(
        occupied_cells,
        safe_cols,
        safe_rows,
        clamped);
}

[[nodiscard]] constexpr int64_t CellToLinearSlot(PointI cell, int32_t rows) noexcept {
    const int64_t safe_rows = (std::max)(1, rows);
    const int64_t safe_col = (std::max)(0, cell.x);
    const int64_t safe_row = std::clamp(cell.y, 0, static_cast<int32_t>(safe_rows - 1));
    return safe_col * safe_rows + safe_row;
}

[[nodiscard]] constexpr PointI LinearSlotToCell(int64_t slot, int32_t rows) noexcept {
    const int64_t safe_rows = (std::max)(1, rows);
    const int64_t safe_slot = (std::max<int64_t>)(0, slot);
    return PointI{
        static_cast<int32_t>(safe_slot / safe_rows),
        static_cast<int32_t>(safe_slot % safe_rows),
    };
}

// Frees `desired_slot` by shifting the contiguous chain of non-locked stationary items
// forward in column-major order. Returns true if `desired_slot` is now free to occupy.
bool MakeRoomAtSlotWithRippleShift(
    std::unordered_map<int64_t, size_t>& slot_to_stationary,
    const std::unordered_set<int64_t>& locked_slots,
    int32_t cols,
    int32_t rows,
    int64_t desired_slot) {
    if (locked_slots.contains(desired_slot)) {
        return false;
    }
    if (!slot_to_stationary.contains(desired_slot)) {
        return true;
    }

    const int64_t safe_cols = (std::max)(1, cols);
    const int64_t safe_rows = (std::max)(1, rows);
    const int64_t total_slots = safe_cols * safe_rows;
    const int64_t overflow_limit = total_slots + 64 * safe_rows;

    auto commit_shift = [&](const std::vector<int64_t>& chain, int64_t free_slot) {
        int64_t dst_slot = free_slot;
        for (size_t i = chain.size(); i > 0; --i) {
            const int64_t src_slot = chain[i - 1];
            const size_t item_idx = slot_to_stationary.at(src_slot);
            slot_to_stationary[dst_slot] = item_idx;
            dst_slot = src_slot;
        }
        slot_to_stationary.erase(desired_slot);
    };

    if (desired_slot < total_slots) {
        std::vector<int64_t> tail_chain;
        bool hit_locked_in_tail = false;

        // 1. Prefer shifting linearly forward within the visible grid [desired_slot .. total_slots - 1]
        for (int64_t s = desired_slot; s < total_slots; ++s) {
            if (locked_slots.contains(s)) {
                hit_locked_in_tail = true;
                break;
            }
            if (!slot_to_stationary.contains(s)) {
                commit_shift(tail_chain, s);
                return true;
            }
            tail_chain.push_back(s);
        }

        // 2. If the visible tail is full and unlocked, wrap around [0 .. desired_slot - 1]
        if (!hit_locked_in_tail) {
            std::vector<int64_t> wrap_chain = tail_chain;
            for (int64_t s = 0; s < desired_slot; ++s) {
                if (locked_slots.contains(s)) {
                    break;
                }
                if (!slot_to_stationary.contains(s)) {
                    commit_shift(wrap_chain, s);
                    return true;
                }
                wrap_chain.push_back(s);
            }

            // 3. Visible grid is completely full: spill linearly into overflow columns
            std::vector<int64_t> overflow_chain = std::move(tail_chain);
            for (int64_t s = total_slots; s < overflow_limit; ++s) {
                if (locked_slots.contains(s)) {
                    break;
                }
                if (!slot_to_stationary.contains(s)) {
                    commit_shift(overflow_chain, s);
                    return true;
                }
                overflow_chain.push_back(s);
            }
        }
        return false;
    }

    // Desired slot is already in overflow columns: shift linearly forward
    std::vector<int64_t> overflow_chain;
    const int64_t max_slot = (std::max)(overflow_limit, desired_slot + 64 * safe_rows);
    for (int64_t s = desired_slot; s < max_slot; ++s) {
        if (locked_slots.contains(s)) {
            break;
        }
        if (!slot_to_stationary.contains(s)) {
            commit_shift(overflow_chain, s);
            return true;
        }
        overflow_chain.push_back(s);
    }
    return false;
}

[[nodiscard]] core::FluentIconGlyph ResolveFallbackGlyphForItem(
    const shell_view::ShellNamespaceItem& item) noexcept {
    switch (item.kind) {
        case shell_view::ShellItemKind::Directory:
            return core::FluentIconGlyph::Folder;
        case shell_view::ShellItemKind::VirtualThisPc:
            return core::FluentIconGlyph::ThisPC;
        case shell_view::ShellItemKind::VirtualRecycleBin:
            return item.is_recycle_bin_empty
                ? core::FluentIconGlyph::RecycleBinEmpty
                : core::FluentIconGlyph::RecycleBinFull;
        case shell_view::ShellItemKind::VirtualUserFolder:
            return core::FluentIconGlyph::UserFolder;
        case shell_view::ShellItemKind::VirtualNetwork:
            return core::FluentIconGlyph::NetworkGlobe;
        default:
            if (item.is_executable) {
                return core::FluentIconGlyph::Terminal;
            }
            return core::FluentIconGlyph::Document;
    }
}

[[nodiscard]] bool HasExecutableExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view ext = path.substr(dot);
    auto eq_ext = [ext](std::wstring_view target) noexcept {
        return ext.size() == target.size() &&
               ::CompareStringOrdinal(
                   ext.data(),
                   static_cast<int>(ext.size()),
                   target.data(),
                   static_cast<int>(target.size()),
                   TRUE) == CSTR_EQUAL;
    };
    return eq_ext(L".exe") || eq_ext(L".bat") || eq_ext(L".cmd") ||
           eq_ext(L".com") || eq_ext(L".msi") || eq_ext(L".ps1");
}

[[nodiscard]] bool IsVirtualShellNodePath(std::wstring_view path) noexcept {
    return path.starts_with(L"shell:") || path.starts_with(L"::{");
}

} // namespace

DesktopGridView::DesktopGridView(
    const ShellHostContext& host_ctx,
    DesktopStateStore* state_store,
    WallpaperRenderer* wallpaper_renderer,
    shell_view::OleDragDropEngine* drag_drop_engine,
    HMONITOR monitor,
    std::wstring monitor_id)
    : ctx_(host_ctx),
      state_store_(state_store),
      wallpaper_renderer_(wallpaper_renderer),
      drag_drop_engine_(drag_drop_engine),
      monitor_(monitor),
      monitor_id_(std::move(monitor_id)) {
    SetId("desktop_grid_view");
    SetFocusable(true, 0);
    SetClipToBounds(true);

    if (state_store_ != nullptr) {
        view_state_ = state_store_->GetViewState();
    }
    grid_params_ = MakeGridParamsForTier(view_state_.icon_size_tier);

    show_item_checkboxes_ =
        (ctx_.configCenter != nullptr) ? ctx_.configCenter->GetConfig().file_manager.show_item_checkboxes : false;
    is_tablet_posture_ = ime_compat::IsTabletPosture();

    // Initialize shared F2 InlineRenameController
    rename_controller_ = std::make_unique<shell_view::InlineRenameController>();
    rename_controller_->BindServices(
        ctx_.fileOpEngine,
        ctx_.configCenter,
        ctx_.eventBus,
        hwnd_);

    if (const auto& edit_widget = rename_controller_->GetEditBoxWidget()) {
        AddChild(edit_widget);
    }

    rename_controller_->SetAdjacentTargetResolver(
        [this](const std::wstring& cur_path, int32_t delta) {
            return ResolveAdjacentRenameTarget(cur_path, delta);
        });

    rename_controller_->SetOnCommitRename(
        [this](const shell_view::InlineRenameTarget& target, const std::wstring& new_raw_name) -> bool {
            // Migrate coordinate key in DesktopStateStore immediately so the renamed icon
            // keeps its exact (col, row) cell without jumping to top-left!
            if (state_store_ != nullptr && ctx_.desktopModel != nullptr) {
                const bool is_pub = ctx_.desktopModel->IsPathUnderPublicDesktop(target.full_path_or_id);
                (void)state_store_->MigrateItemKeyOnRename(is_pub, target.raw_file_name, new_raw_name);
            }
            // Return false to let FileOperationEngine execute the actual IFileOperation rename
            return false;
        });

    rename_controller_->SetOnIllegalCharWarning(
        [this](const RectF& edit_bounds, std::wstring_view warning_msg) {
            (void)edit_bounds;
            if (ctx_.eventBus != nullptr) {
                events::ShowMiniOsdEvent osd{};
                osd.kind = events::MiniOsdKind::ToastWarning;
                osd.messageText = std::wstring(warning_msg);
                osd.durationMs = 2000;
                ctx_.eventBus->PostToMainThread(std::move(osd));
            }
        });

    marquee_box_.SetOnSelectionRectChanged(
        [this](const RectF& doc_rect, ui::MarqueeCombineMode mode) {
            UpdateMarqueeSelection(doc_rect, mode);
        });
}

DesktopGridView::~DesktopGridView() {
    CancelSlowRenameTimer();
    ReleaseAllPinnedIconTextures();
}

void DesktopGridView::AttachHostWindow(HWND hwnd) {
    if (hwnd_ != hwnd) {
        CancelSlowRenameTimer();
    }
    hwnd_ = hwnd;
    if (rename_controller_ != nullptr) {
        rename_controller_->BindServices(
            ctx_.fileOpEngine,
            ctx_.configCenter,
            ctx_.eventBus,
            hwnd_);
    }
}

void DesktopGridView::CancelSlowRenameTimer() noexcept {
    if (slow_rename_timer_running_ && hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE) {
        ::KillTimer(hwnd_, kSlowRenameTimerId);
    }
    slow_rename_timer_running_ = false;
    pending_slow_rename_hash_ = 0;
    pending_slow_rename_down_tick_ms_ = 0;
    armed_slow_rename_hash_ = 0;
}

void DesktopGridView::OnFocusGained() {
    last_focus_gain_msg_time_ = ::GetMessageTime();
}

void DesktopGridView::OnFocusLost() {
    CancelSlowRenameTimer();
}

bool DesktopGridView::IsPointOnItemLabel(
    const DesktopCellVisualItem& vis,
    PointF local_pt_dip) const {
    if (vis.cell_bounds_dip.IsEmpty() || vis.item.display_name.empty()) {
        return false;
    }

    const float icon_size_dip = shell_view::GetIconTierBaseDip(view_state_.icon_size_tier);
    const float cell_w = vis.cell_bounds_dip.Width();
    const RectF icon_rect = ui::LayoutEngine::SnapRectToPixels(
        RectF::FromXYWH(
            vis.cell_bounds_dip.left + (cell_w - icon_size_dip) * 0.5f,
            vis.cell_bounds_dip.top + kDesktopCellTopPadDip,
            icon_size_dip,
            icon_size_dip),
        dpi_);
    const float label_top_dip =
        ui::LayoutEngine::SnapDipToPixel(icon_rect.bottom + kDesktopCellIconTextGapDip, dpi_);
    const float hit_top = label_top_dip - 2.0f;
    if (local_pt_dip.y < hit_top) {
        return false;
    }

    const float text_max_w = (std::max)(16.0f, cell_w - kDesktopCellSidePadDip * 2.0f);
    const float text_origin_x = vis.cell_bounds_dip.left + kDesktopCellSidePadDip;

    float hit_left = text_origin_x;
    float hit_right = text_origin_x + text_max_w;
    float hit_bottom = (std::max)(label_top_dip + 18.0f, vis.drawn_bounds_dip.bottom - 2.0f);

    if (ctx_.brushFontCache != nullptr) {
        auto* label_format = ctx_.brushFontCache->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            12.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_WRAP);
        if (label_format != nullptr) {
            auto layout = ctx_.brushFontCache->GetOrCreateTextLayout(
                vis.item.display_name,
                label_format,
                text_max_w,
                176.0f,
                false);
            if (layout != nullptr) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    const float center_x = text_origin_x + tm.left + tm.width * 0.5f;
                    const float half_w = (std::max)(10.0f, tm.width * 0.5f + 4.0f);
                    hit_left = (std::max)(vis.cell_bounds_dip.left + 2.0f, center_x - half_w);
                    hit_right = (std::min)(vis.cell_bounds_dip.right - 2.0f, center_x + half_w);
                    hit_bottom = label_top_dip + (std::max)(16.5f, std::ceil(tm.height)) + 3.0f;
                }
            }
        }
    }

    return local_pt_dip.x >= hit_left &&
           local_pt_dip.x <= hit_right &&
           local_pt_dip.y >= hit_top &&
           local_pt_dip.y <= hit_bottom;
}

bool DesktopGridView::CanArmSlowRenameOnMouseDown(
    const ui::MouseEvent& event,
    uint64_t hit_hash,
    uint64_t now_tick_ms) const noexcept {
    if (event.button != ui::MouseButton::Left || event.click_count != 1) {
        return false;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return false;
    }
    if ((GetHost() != nullptr && !IsFocused()) ||
        (rename_controller_ != nullptr && rename_controller_->IsRenaming())) {
        return false;
    }
    const LONG msg_time = ::GetMessageTime();
    if (last_focus_gain_msg_time_.has_value() && msg_time == *last_focus_gain_msg_time_) {
        return false;
    }
    if (last_rename_end_msg_time_.has_value() && msg_time == *last_rename_end_msg_time_) {
        return false;
    }
    const uint64_t dbl_ms = static_cast<uint64_t>(std::clamp(::GetDoubleClickTime(), 100u, 5000u));
    if (last_selected_click_hash_ == hit_hash &&
        last_selected_click_tick_ms_ != 0 &&
        now_tick_ms >= last_selected_click_tick_ms_ &&
        (now_tick_ms - last_selected_click_tick_ms_) < dbl_ms) {
        return false;
    }
    return true;
}

void DesktopGridView::ArmOrTriggerSlowRenameOnMouseUp(uint64_t target_hash, uint64_t down_tick_ms) {
    if (target_hash == 0 || hwnd_ == nullptr || ::IsWindow(hwnd_) == FALSE) {
        return;
    }

    const uint64_t now_tick = ::GetTickCount64();
    const uint64_t dbl_ms = static_cast<uint64_t>(std::clamp(::GetDoubleClickTime(), 100u, 5000u));
    const uint64_t held_ms = (down_tick_ms != 0 && now_tick >= down_tick_ms)
        ? (now_tick - down_tick_ms)
        : 0;

    armed_slow_rename_hash_ = target_hash;
    if (held_ms >= dbl_ms) {
        HandleSlowRenameTimer();
        return;
    }

    const UINT remaining_ms = static_cast<UINT>((std::max)(uint64_t{10}, dbl_ms - held_ms));
    if (::SetTimer(hwnd_, kSlowRenameTimerId, remaining_ms, nullptr) != 0) {
        slow_rename_timer_running_ = true;
    } else {
        armed_slow_rename_hash_ = 0;
    }
}

void DesktopGridView::HandleSlowRenameTimer() {
    const uint64_t target_hash = armed_slow_rename_hash_;
    CancelSlowRenameTimer();
    if (target_hash == 0 || !view_state_.show_icons || !IsEffectivelyVisible() ||
        selected_hashes_.size() != 1 || !selected_hashes_.contains(target_hash)) {
        return;
    }
    if (GetHost() != nullptr && !IsFocused()) {
        return;
    }
    if (hwnd_ != nullptr && (::IsWindow(hwnd_) == FALSE || ::GetForegroundWindow() != hwnd_)) {
        return;
    }
    if (ui::PopupMenuWindow::Shared().IsMenuOpen() || in_internal_drag_ || marquee_box_.IsArmed()) {
        return;
    }
    if (rename_controller_ != nullptr && rename_controller_->IsRenaming()) {
        return;
    }
    for (const auto& vis : items_) {
        if (vis.item.id_hash == target_hash && !vis.item.is_virtual_node) {
            (void)BeginInlineRenameForPath(vis.item.full_path);
            break;
        }
    }
}

ColorRgba DesktopGridView::ResolveDesktopIconLabelColor(
    bool /*system_uses_light_theme*/,
    float opacity) noexcept {
    // Windows 11 Desktop icon labels ALWAYS render crisp pure white (#FFFFFF) over a soft
    // dark drop-shadow halo regardless of SystemUsesLightTheme = 1 or 0.
    return ColorRgba{1.0f, 1.0f, 1.0f, std::clamp(opacity, 0.0f, 1.0f)};
}

ui::GridParams DesktopGridView::MakeGridParamsForTier(shell_view::IconSizeTier tier) noexcept {
    ui::GridParams p{};
    p.flow = ui::GridFlowDirection::ColumnMajor;
    p.stretch_columns_to_fill = false;

    switch (tier) {
        case shell_view::IconSizeTier::Small:
            p.cell_width_dip = 72.0f;
            p.cell_height_dip = 76.0f;
            p.column_gap_dip = 4.0f;
            p.row_gap_dip = 2.0f;
            break;
        case shell_view::IconSizeTier::Large:
            p.cell_width_dip = 116.0f;
            p.cell_height_dip = 134.0f;
            p.column_gap_dip = 6.0f;
            p.row_gap_dip = 3.0f;
            break;
        case shell_view::IconSizeTier::ExtraLarge:
            p.cell_width_dip = 272.0f;
            p.cell_height_dip = 296.0f;
            p.column_gap_dip = 8.0f;
            p.row_gap_dip = 4.0f;
            break;
        case shell_view::IconSizeTier::Medium:
        default:
            p.cell_width_dip = 82.0f;
            p.cell_height_dip = 88.0f;
            p.column_gap_dip = 4.0f;
            p.row_gap_dip = 2.0f;
            break;
    }
    return p;
}

void DesktopGridView::UpdateMonitorGeometry(
    HMONITOR monitor,
    ResolvedMonitorHardwareId hw_id,
    std::wstring gdi_device_name,
    const RectI& monitor_screen_rect_px,
    const RectI& work_area_screen_rect_px,
    uint32_t dpi,
    bool is_primary,
    bool is_portrait) {
    monitor_ = monitor;
    if (!hw_id.monitor_id.empty()) {
        monitor_id_ = std::move(hw_id.monitor_id);
    }
    if (!hw_id.hardware_instance_id.empty()) {
        hardware_instance_id_ = std::move(hw_id.hardware_instance_id);
    }
    if (!gdi_device_name.empty()) {
        gdi_device_name_ = std::move(gdi_device_name);
    }
    monitor_screen_rect_px_ = monitor_screen_rect_px;
    work_area_screen_rect_px_ = work_area_screen_rect_px.IsEmpty()
        ? monitor_screen_rect_px
        : work_area_screen_rect_px;
    dpi_ = dpi > 0 ? dpi : kDefaultSystemDpi;
    is_primary_ = is_primary;
    is_portrait_ = is_portrait;

    const float view_w_dip = PhysicalToDip(monitor_screen_rect_px_.Width(), dpi_);
    const float view_h_dip = PhysicalToDip(monitor_screen_rect_px_.Height(), dpi_);
    SetBounds(RectF{0.0f, 0.0f, view_w_dip, view_h_dip});

    const int32_t local_wa_left_px = work_area_screen_rect_px_.left - monitor_screen_rect_px_.left;
    const int32_t local_wa_top_px = work_area_screen_rect_px_.top - monitor_screen_rect_px_.top;
    const int32_t local_wa_right_px = work_area_screen_rect_px_.right - monitor_screen_rect_px_.left;
    const int32_t local_wa_bottom_px = work_area_screen_rect_px_.bottom - monitor_screen_rect_px_.top;

    work_area_local_dip_ = RectF{
        PhysicalToDip(local_wa_left_px, dpi_),
        PhysicalToDip(local_wa_top_px, dpi_),
        PhysicalToDip(local_wa_right_px, dpi_),
        PhysicalToDip(local_wa_bottom_px, dpi_),
    };

    RefreshCellGeometry();
}

void DesktopGridView::SyncViewMetricsForCapacity(const DesktopViewState& view_state) {
    if (view_state_.icon_size_tier != view_state.icon_size_tier ||
        view_state_.align_to_grid != view_state.align_to_grid ||
        view_state_.auto_arrange != view_state.auto_arrange ||
        view_state_.show_icons != view_state.show_icons ||
        grid_metrics_.columns <= 0 ||
        grid_metrics_.rows <= 0) {
        view_state_ = view_state;
        RefreshCellGeometry();
    } else {
        view_state_ = view_state;
    }
}

MonitorGridCapacity DesktopGridView::GetGridCapacity() const noexcept {
    return MonitorGridCapacity{
        .monitor = monitor_,
        .monitor_id = monitor_id_,
        .hardware_instance_id = hardware_instance_id_,
        .gdi_device_name = gdi_device_name_,
        .columns = (std::max)(1, grid_metrics_.columns),
        .rows = (std::max)(1, grid_metrics_.rows),
        .is_primary = is_primary_,
        .is_portrait = is_portrait_,
    };
}

RectF DesktopGridView::ComputeEffectiveWorkAreaLocalDip() const noexcept {
    const RectF local_bounds = GetLocalBounds();
    RectF effective = work_area_local_dip_.IsEmpty() ? local_bounds : work_area_local_dip_;
    if (effective.IsEmpty()) {
        return {};
    }

    // Always reserve full-height taskbar safe margin at the bottom so half-hidden / auto-hide
    // taskbar expansion never covers bottom-row labels and visibility mode changes never reflow icons.
    bool reserve_taskbar = true;
    float full_taskbar_h_dip = kDefaultTaskbarSafeHeightDip;
    if (ctx_.configCenter != nullptr) {
        const auto& tb_cfg = ctx_.configCenter->GetConfig().taskbar;
        reserve_taskbar = is_primary_ || tb_cfg.show_on_secondary_monitors;
        full_taskbar_h_dip = static_cast<float>(std::clamp(tb_cfg.height_dip, 24, 128));
    }
    if (reserve_taskbar && local_bounds.Height() > full_taskbar_h_dip) {
        const float safe_bottom = local_bounds.bottom - full_taskbar_h_dip;
        effective.bottom = (std::min)(effective.bottom, safe_bottom);
        if (effective.bottom < effective.top) {
            effective.bottom = effective.top;
        }
    }
    return effective;
}

void DesktopGridView::RefreshCellGeometry() {
    grid_params_ = MakeGridParamsForTier(view_state_.icon_size_tier);

    const ThicknessF outer_pad{
        kDesktopOuterPadXDip,
        kDesktopOuterTopPadDip,
        kDesktopOuterPadXDip,
        kDesktopOuterBottomPadDip,
    };
    RectF usable_dip = ComputeEffectiveWorkAreaLocalDip().Deflate(outer_pad);
    if (usable_dip.IsEmpty()) {
        usable_dip = GetLocalBounds().Deflate(outer_pad);
    }

    const float cell_w = (std::max)(1.0f, grid_params_.cell_width_dip);
    const float cell_h = (std::max)(1.0f, grid_params_.cell_height_dip);
    const float min_col_gap = (std::max)(0.0f, grid_params_.column_gap_dip);
    const float min_row_gap = (std::max)(0.0f, grid_params_.row_gap_dip);

    const float avail_w = (std::max)(cell_w, usable_dip.Width());
    const float avail_h = (std::max)(cell_h, usable_dip.Height());

    const int32_t cols = (std::max)(
        1,
        static_cast<int32_t>(std::floor((avail_w + min_col_gap) / (cell_w + min_col_gap))));
    const int32_t rows = (std::max)(
        1,
        static_cast<int32_t>(std::floor((avail_h + min_row_gap) / (cell_h + min_row_gap))));

    // Elastically distribute leftover remainder across inter-column & inter-row gaps so the
    // bottom/right edges don't accumulate a dead strip, with a restrained cap for sparse tiers.
    float actual_col_gap = min_col_gap;
    if (cols > 1) {
        const float leftover_w = (std::max)(0.0f, avail_w - static_cast<float>(cols) * cell_w);
        const float max_col_gap = min_col_gap + cell_w * 0.25f;
        actual_col_gap = std::clamp(leftover_w / static_cast<float>(cols - 1), min_col_gap, max_col_gap);
    }

    float actual_row_gap = min_row_gap;
    if (rows > 1) {
        const float leftover_h = (std::max)(0.0f, avail_h - static_cast<float>(rows) * cell_h);
        const float max_row_gap = min_row_gap + cell_h * 0.25f;
        actual_row_gap = std::clamp(leftover_h / static_cast<float>(rows - 1), min_row_gap, max_row_gap);
    }

    grid_metrics_.content_origin_dip = usable_dip;
    grid_metrics_.columns = cols;
    grid_metrics_.rows = rows;
    grid_metrics_.actual_cell_width_dip = cell_w;
    grid_metrics_.actual_cell_height_dip = cell_h;
    grid_metrics_.column_step_dip = cell_w + actual_col_gap;
    grid_metrics_.row_step_dip = cell_h + actual_row_gap;
    grid_metrics_.total_content_size_dip = SizeF{
        static_cast<float>(cols) * cell_w + static_cast<float>(cols - 1) * actual_col_gap,
        static_cast<float>(rows) * cell_h + static_cast<float>(rows - 1) * actual_row_gap,
    };

    for (auto& vis : items_) {
        vis.cell_bounds_dip = ComputeItemCellRectDip(
            vis.placement.grid_pos,
            vis.placement.free_offset_dip);
        vis.drawn_bounds_dip = vis.cell_bounds_dip;
    }

    ReconcilePinnedIconTextures();
    Invalidate();
}

RectF DesktopGridView::ClampFreeCellRectToWorkAreaDip(const RectF& rect_dip) const noexcept {
    const RectF effective_wa = ComputeEffectiveWorkAreaLocalDip();
    const RectF limit = !effective_wa.IsEmpty() ? effective_wa : GetLocalBounds();
    if (limit.IsEmpty() || rect_dip.IsEmpty()) {
        return rect_dip;
    }
    const float w = rect_dip.Width();
    const float h = rect_dip.Height();
    const float max_left = (std::max)(limit.left, limit.right - w);
    const float max_top = (std::max)(limit.top, limit.bottom - h);
    const float clamped_left = std::clamp(rect_dip.left, limit.left, max_left);
    const float clamped_top = std::clamp(rect_dip.top, limit.top, max_top);
    return RectF::FromXYWH(clamped_left, clamped_top, w, h);
}

RectF DesktopGridView::ComputeItemCellRectDip(
    PointI grid_pos,
    PointF free_offset_dip) const noexcept {
    RectF base = ui::LayoutEngine::GetGridCellRect(grid_metrics_, grid_pos.x, grid_pos.y);
    if (!view_state_.align_to_grid && !view_state_.auto_arrange) {
        base = ClampFreeCellRectToWorkAreaDip(base.Offset(free_offset_dip.x, free_offset_dip.y));
    }
    return ui::LayoutEngine::SnapRectToPixels(base, dpi_);
}

RectF DesktopGridView::ComputeVisualItemPaintEnvelopeDip(
    const DesktopCellVisualItem& visual_item,
    bool is_elevated) const noexcept {
    if (visual_item.cell_bounds_dip.IsEmpty()) {
        return {};
    }
    RectF env = visual_item.cell_bounds_dip;
    if (!visual_item.drawn_bounds_dip.IsEmpty()) {
        env.left = (std::min)(env.left, visual_item.drawn_bounds_dip.left);
        env.top = (std::min)(env.top, visual_item.drawn_bounds_dip.top);
        env.right = (std::max)(env.right, visual_item.drawn_bounds_dip.right);
        env.bottom = (std::max)(env.bottom, visual_item.drawn_bounds_dip.bottom);
    }
    if (is_elevated) {
        // Multi-line hover/selection label expansion allowance below the cell
        env.bottom = (std::max)(env.bottom, visual_item.cell_bounds_dip.bottom + 180.0f);
    }
    // 16 DIP safety margin on all sides for drop shadow, focus border, and bicubic sampling
    return env.Inflate(16.0f, 16.0f);
}

void DesktopGridView::InvalidateItemByHash(uint64_t item_hash) noexcept {
    if (item_hash == 0) {
        return;
    }
    for (const auto& vis : items_) {
        if (vis.item.id_hash == item_hash) {
            const RectF env = ComputeVisualItemPaintEnvelopeDip(vis, true);
            if (!env.IsEmpty()) {
                InvalidateLocalRect(env);
            }
            return;
        }
    }
}

void DesktopGridView::InvalidateItemsByHashes(std::span<const uint64_t> item_hashes) noexcept {
    for (uint64_t h : item_hashes) {
        InvalidateItemByHash(h);
    }
}

uint64_t DesktopGridView::ComputeItemPinnedIconKey(
    const shell_view::ShellNamespaceItem& item,
    shell_view::IconSizeTier tier,
    uint32_t dpi,
    bool show_shortcut_arrow) const noexcept {
    const uint32_t target_px = shell_view::ResolveTierPhysicalSizePx(tier, dpi);
    shell_view::IconExtractionRequest req{};
    req.path_or_aumid = item.full_path;
    req.item_kind = item.kind;
    req.target_size_px = (target_px > 0) ? target_px : 48u;
    req.file_attributes = item.is_virtual_node ? INVALID_FILE_ATTRIBUTES : item.file_attributes;
    if (!item.is_virtual_node && item.kind == shell_view::ShellItemKind::Directory) {
        req.folder_content_stamp = item.last_write_time_100ns;
    }
    req.is_recycle_bin_empty = item.is_recycle_bin_empty;

    if ((item.is_shortcut || item.is_reparse_link) && show_shortcut_arrow) {
        req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::ShortcutArrow;
    }
    if (!item.is_virtual_node && item.file_attributes != INVALID_FILE_ATTRIBUTES) {
        if (shell_view::IconExtractionPipeline::IsCloudPlaceholderAttributes(item.file_attributes)) {
            req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudPending;
        } else if ((item.file_attributes & FILE_ATTRIBUTE_PINNED) != 0) {
            req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudSynced;
        }
    }

    if (ctx_.iconPipeline != nullptr) {
        return ctx_.iconPipeline->ComputeRequestKey(req);
    }
    shell_view::IconExtractionPipeline key_helper;
    return key_helper.ComputeRequestKey(req);
}

void DesktopGridView::ReconcilePinnedIconTextures() {
    bool show_shortcut_arrow = true;
    if (ctx_.themeManager != nullptr) {
        show_shortcut_arrow = ctx_.themeManager->GetResolvedTheme().show_shortcut_arrow;
    }

    const uint32_t target_px = shell_view::ResolveTierPhysicalSizePx(view_state_.icon_size_tier, dpi_);

    std::unordered_set<uint64_t> desired_icon_keys;
    std::unordered_set<uint64_t> desired_type_keys;
    if (view_state_.show_icons) {
        desired_icon_keys.reserve(items_.size());
        desired_type_keys.reserve(items_.size());
        for (const auto& vis : items_) {
            const uint64_t key = ComputeItemPinnedIconKey(
                vis.item,
                view_state_.icon_size_tier,
                dpi_,
                show_shortcut_arrow);
            if (key != 0) {
                desired_icon_keys.insert(key);
            }

            // Also track shared type fallback key if applicable
            shell_view::IconExtractionRequest req{};
            req.path_or_aumid = vis.item.full_path;
            req.item_kind = vis.item.kind;
            req.target_size_px = (target_px > 0) ? target_px : 48u;
            req.file_attributes = vis.item.is_virtual_node ? INVALID_FILE_ATTRIBUTES : vis.item.file_attributes;
            req.is_recycle_bin_empty = vis.item.is_recycle_bin_empty;
            if ((vis.item.is_shortcut || vis.item.is_reparse_link) && show_shortcut_arrow) {
                req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::ShortcutArrow;
            }
            if (!vis.item.is_virtual_node && vis.item.file_attributes != INVALID_FILE_ATTRIBUTES) {
                if (shell_view::IconExtractionPipeline::IsCloudPlaceholderAttributes(vis.item.file_attributes)) {
                    req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudPending;
                } else if ((vis.item.file_attributes & FILE_ATTRIBUTE_PINNED) != 0) {
                    req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudSynced;
                }
            }
            const uint64_t type_key = shell_view::IconExtractionPipeline::ComputeSharedTypeIconKey(req);
            if (type_key != 0) {
                desired_type_keys.insert(type_key);
            }
        }
    }

    if (ctx_.texturePool != nullptr &&
        (!active_pinned_icon_keys_.empty() || !active_pinned_type_keys_.empty())) {
        std::vector<uint64_t> stale_keys;
        stale_keys.reserve(active_pinned_icon_keys_.size() + active_pinned_type_keys_.size());
        for (uint64_t old_key : active_pinned_icon_keys_) {
            if (!desired_icon_keys.contains(old_key) && !desired_type_keys.contains(old_key)) {
                stale_keys.push_back(old_key);
            }
        }
        for (uint64_t old_type_key : active_pinned_type_keys_) {
            if (!desired_type_keys.contains(old_type_key) && !desired_icon_keys.contains(old_type_key)) {
                stale_keys.push_back(old_type_key);
            }
        }
        if (!stale_keys.empty()) {
            ctx_.texturePool->UnpinTextures(stale_keys);
        }
    }

    active_pinned_icon_keys_ = std::move(desired_icon_keys);
    active_pinned_type_keys_ = std::move(desired_type_keys);
}

void DesktopGridView::ReleaseAllPinnedIconTextures() noexcept {
    if (ctx_.texturePool != nullptr &&
        (!active_pinned_icon_keys_.empty() || !active_pinned_type_keys_.empty())) {
        std::vector<uint64_t> keys;
        keys.reserve(active_pinned_icon_keys_.size() + active_pinned_type_keys_.size());
        keys.insert(keys.end(), active_pinned_icon_keys_.begin(), active_pinned_icon_keys_.end());
        keys.insert(keys.end(), active_pinned_type_keys_.begin(), active_pinned_type_keys_.end());
        ctx_.texturePool->UnpinTextures(keys);
    }
    active_pinned_icon_keys_.clear();
    active_pinned_type_keys_.clear();
}

bool DesktopGridView::HasForegroundContentInRect(const RectF& clip_rect_dip) const noexcept {
    if (clip_rect_dip.IsEmpty()) {
        return false;
    }

    if (marquee_box_.IsActive()) {
        const RectF marquee_rc = marquee_box_.GetDocumentRect().Inflate(4.0f, 4.0f);
        if (!marquee_rc.IsEmpty() && marquee_rc.Intersects(clip_rect_dip)) {
            return true;
        }
    }

    if (drag_insert_target_.has_value()) {
        const RectF indicator_rc = ComputeDragInsertIndicatorRectDip(*drag_insert_target_).Inflate(3.0f, 3.0f);
        if (!indicator_rc.IsEmpty() && indicator_rc.Intersects(clip_rect_dip)) {
            return true;
        }
    }

    if (in_internal_drag_ || drag_file_count_ > 0 || !drag_snap_cells_.empty() || drag_snap_cell_.has_value()) {
        return true;
    }

    if (rename_controller_ != nullptr && rename_controller_->IsRenaming()) {
        return true;
    }

    if (!view_state_.show_icons) {
        return false;
    }

    for (const auto& vis : items_) {
        const uint64_t hash = vis.item.id_hash;
        const bool is_elevated =
            (hash == hovered_hash_) ||
            (hash == drop_highlight_hash_) ||
            selected_hashes_.contains(hash);
        const RectF env = ComputeVisualItemPaintEnvelopeDip(vis, is_elevated);
        if (!env.IsEmpty() && env.Intersects(clip_rect_dip)) {
            return true;
        }
    }

    return false;
}

void DesktopGridView::SetMonitorItems(
    std::vector<DesktopCellVisualItem> items,
    const DesktopViewState& view_state) {
    view_state_ = view_state;
    items_ = std::move(items);
    RefreshCellGeometry();

    // Prune stale selection hashes
    std::unordered_set<uint64_t> valid_hashes;
    valid_hashes.reserve(items_.size());
    for (const auto& vis : items_) {
        valid_hashes.insert(vis.item.id_hash);
    }

    for (auto it = selected_hashes_.begin(); it != selected_hashes_.end();) {
        if (!valid_hashes.contains(*it)) {
            it = selected_hashes_.erase(it);
        } else {
            ++it;
        }
    }
    if (!valid_hashes.contains(focused_hash_)) {
        focused_hash_ = selected_hashes_.empty() ? 0 : *selected_hashes_.begin();
    }
    if (!valid_hashes.contains(hovered_hash_)) {
        hovered_hash_ = 0;
    }
    if (!valid_hashes.contains(hovered_checkbox_hash_)) {
        hovered_checkbox_hash_ = 0;
    }

    // Prune stale shortcut drop cache entries and asynchronously resolve new/modified .lnk drop targets
    for (auto it = shortcut_drop_cache_.begin(); it != shortcut_drop_cache_.end();) {
        if (!valid_hashes.contains(it->first)) {
            it = shortcut_drop_cache_.erase(it);
        } else {
            ++it;
        }
    }
    RefreshShortcutDropTargetsAsync();

    // If a new item was just created via "New -> Folder / File", automatically select & rename it!
    if (!pending_rename_created_path_.empty()) {
        for (const auto& vis : items_) {
            if (_wcsicmp(vis.item.full_path.c_str(), pending_rename_created_path_.c_str()) == 0) {
                const std::wstring target = pending_rename_created_path_;
                pending_rename_created_path_.clear();
                SelectItemByPath(target, true);
                break;
            }
        }
    }
}

void DesktopGridView::RefreshShortcutDropTargetsAsync() {
    if (ctx_.threadPool == nullptr || !ctx_.threadPool->IsRunning() || ctx_.eventBus == nullptr) {
        return;
    }

    struct PendingLnk {
        uint64_t id_hash = 0;
        uint64_t write_time = 0;
        std::wstring full_path;
    };

    std::vector<PendingLnk> pending;
    for (const auto& vis : items_) {
        if (vis.item.kind != shell_view::ShellItemKind::ShortcutLnk) {
            continue;
        }
        auto it = shortcut_drop_cache_.find(vis.item.id_hash);
        if (it != shortcut_drop_cache_.end() &&
            it->second.last_write_time_100ns == vis.item.last_write_time_100ns) {
            continue;
        }
        pending.push_back(PendingLnk{
            .id_hash = vis.item.id_hash,
            .write_time = vis.item.last_write_time_100ns,
            .full_path = vis.item.full_path,
        });
    }

    if (pending.empty()) {
        return;
    }

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    core::EventBus* bus = ctx_.eventBus;

    ctx_.threadPool->SubmitMta([weak_self, bus, tasks = std::move(pending)]() {
        std::vector<std::pair<uint64_t, CachedShortcutDropInfo>> resolved_list;
        resolved_list.reserve(tasks.size());

        for (const auto& t : tasks) {
            CachedShortcutDropInfo info{};
            info.last_write_time_100ns = t.write_time;

            shell_view::ParsedBinaryLnk lnk{};
            if (shell_view::IconExtractionPipeline::ParseLnkBinaryInMemory(t.full_path, lnk) &&
                !lnk.target_path.empty()) {
                const bool attr_is_dir =
                    (lnk.file_attributes != INVALID_FILE_ATTRIBUTES) &&
                    ((lnk.file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
                bool disk_is_dir = attr_is_dir;
                if (!disk_is_dir && !lnk.target_is_remote) {
                    std::error_code ec;
                    disk_is_dir = std::filesystem::is_directory(
                        std::filesystem::path(os::FileSystemUtils::ToExtendedLengthPath(lnk.target_path)),
                        ec);
                }

                if (disk_is_dir) {
                    info.drop_kind = shell_view::DropEntityKind::SubFolderItem;
                    info.resolved_target = lnk.target_path;
                } else if (HasExecutableExtension(lnk.target_path)) {
                    info.drop_kind = shell_view::DropEntityKind::ExecutableOrShortcutItem;
                    info.resolved_target = lnk.target_path;
                }
            }

            resolved_list.emplace_back(t.id_hash, std::move(info));
        }

        if (bus != nullptr) {
            bus->PostCallbackToMainThread([weak_self, results = std::move(resolved_list)]() mutable {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<DesktopGridView*>(locked.get());
                    for (auto& [hash, entry] : results) {
                        self->shortcut_drop_cache_[hash] = std::move(entry);
                    }
                }
            });
        }
    });
}

void DesktopGridView::ClearSelection() {
    CancelSlowRenameTimer();
    last_selected_click_hash_ = 0;
    pending_ctrl_deselect_hash_ = 0;
    if (!selected_hashes_.empty() || focused_hash_ != 0) {
        std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
        if (focused_hash_ != 0) {
            dirty_hashes.push_back(focused_hash_);
        }
        selected_hashes_.clear();
        focused_hash_ = 0;
        InvalidateItemsByHashes(dirty_hashes);
    }
}

void DesktopGridView::SelectAll() {
    if (!view_state_.show_icons) {
        return;
    }
    pending_ctrl_deselect_hash_ = 0;
    selected_hashes_.clear();
    for (const auto& vis : items_) {
        selected_hashes_.insert(vis.item.id_hash);
    }
    if (!items_.empty() && focused_hash_ == 0) {
        focused_hash_ = items_.front().item.id_hash;
        selection_anchor_hash_ = focused_hash_;
    }
    Invalidate();
}

void DesktopGridView::SelectItemByPath(std::wstring_view full_path, bool start_rename) {
    pending_ctrl_deselect_hash_ = 0;
    for (const auto& vis : items_) {
        if (vis.item.full_path.size() == full_path.size() &&
            ::CompareStringOrdinal(
                vis.item.full_path.data(),
                static_cast<int>(vis.item.full_path.size()),
                full_path.data(),
                static_cast<int>(full_path.size()),
                TRUE) == CSTR_EQUAL) {
            std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
            if (focused_hash_ != 0) {
                dirty_hashes.push_back(focused_hash_);
            }
            selected_hashes_.clear();
            selected_hashes_.insert(vis.item.id_hash);
            focused_hash_ = vis.item.id_hash;
            selection_anchor_hash_ = vis.item.id_hash;
            dirty_hashes.push_back(vis.item.id_hash);
            InvalidateItemsByHashes(dirty_hashes);
            if (start_rename) {
                (void)BeginInlineRenameForPath(full_path);
            }
            return;
        }
    }
}

std::vector<std::wstring> DesktopGridView::GetSelectedPaths() const {
    std::vector<std::wstring> out;
    out.reserve(selected_hashes_.size());
    for (const auto& vis : items_) {
        if (selected_hashes_.contains(vis.item.id_hash)) {
            out.push_back(vis.item.full_path);
        }
    }
    return out;
}

std::vector<const DesktopCellVisualItem*> DesktopGridView::GetSelectedVisualItems() const {
    std::vector<const DesktopCellVisualItem*> out;
    out.reserve(selected_hashes_.size());
    for (const auto& vis : items_) {
        if (selected_hashes_.contains(vis.item.id_hash)) {
            out.push_back(&vis);
        }
    }
    return out;
}

int32_t DesktopGridView::HitTestItemAtLocalPoint(PointF local_pt_dip) const noexcept {
    if (!view_state_.show_icons) {
        return -1;
    }

    // Check hovered / selected items first since their expanded multi-line label plate may overlap below
    for (int32_t i = static_cast<int32_t>(items_.size()) - 1; i >= 0; --i) {
        const auto& vis = items_[static_cast<size_t>(i)];
        const bool is_expanded =
            vis.item.id_hash == hovered_hash_ ||
            selected_hashes_.contains(vis.item.id_hash);
        if (is_expanded && vis.drawn_bounds_dip.Contains(local_pt_dip)) {
            return i;
        }
    }

    for (int32_t i = static_cast<int32_t>(items_.size()) - 1; i >= 0; --i) {
        if (items_[static_cast<size_t>(i)].cell_bounds_dip.Contains(local_pt_dip)) {
            return i;
        }
    }
    return -1;
}

int32_t DesktopGridView::HitTestItemCellAtLocalPoint(PointF local_pt_dip) const noexcept {
    if (!view_state_.show_icons) {
        return -1;
    }
    for (int32_t i = static_cast<int32_t>(items_.size()) - 1; i >= 0; --i) {
        if (items_[static_cast<size_t>(i)].cell_bounds_dip.Contains(local_pt_dip)) {
            return i;
        }
    }
    return -1;
}

DesktopGridView::DragHoverResolution DesktopGridView::ResolveDragInteraction(
    PointF local_pt_dip,
    std::span<const std::wstring> dragged_files,
    const std::unordered_set<uint64_t>* moving_hashes,
    bool all_desktop_items,
    bool any_virtual_dragged) const {
    DragHoverResolution out{};
    if (!view_state_.show_icons) {
        return out;
    }

    const int32_t rows = (std::max)(1, grid_metrics_.rows);

    auto is_self_item = [&](const DesktopCellVisualItem& vis) -> bool {
        if (moving_hashes != nullptr) {
            return moving_hashes->contains(vis.item.id_hash);
        }
        if (!dragged_files.empty()) {
            for (const auto& p : dragged_files) {
                if (_wcsicmp(vis.item.full_path.c_str(), p.c_str()) == 0) {
                    return true;
                }
            }
            return false;
        }
        return all_desktop_items && selected_hashes_.contains(vis.item.id_hash);
    };

    const int32_t hit_idx = HitTestItemCellAtLocalPoint(local_pt_dip);
    if (hit_idx >= 0) {
        const auto& vis = items_[static_cast<size_t>(hit_idx)];
        if (is_self_item(vis)) {
            return out;
        }

        const auto& target_item = vis.item;
        const RectF rc = vis.cell_bounds_dip;
        const float cell_h = (std::max)(1.0f, rc.Height());
        const float rel_y = (local_pt_dip.y - rc.top) / cell_h;
        const int64_t slot = CellToLinearSlot(vis.placement.grid_pos, rows);

        constexpr float kContainerEdgeFraction = 0.24f;

        bool is_container = false;
        shell_view::DropEntityKind container_kind = shell_view::DropEntityKind::None;
        std::wstring container_path;

        if (!any_virtual_dragged) {
            if (target_item.kind == shell_view::ShellItemKind::VirtualRecycleBin) {
                is_container = true;
                container_kind = shell_view::DropEntityKind::RecycleBinItem;
                container_path = target_item.full_path;
            } else if (target_item.kind == shell_view::ShellItemKind::VirtualUserFolder &&
                       ctx_.desktopModel != nullptr) {
                is_container = true;
                container_kind = shell_view::DropEntityKind::SubFolderItem;
                container_path = ctx_.desktopModel->GetUserProfilePath().wstring();
            } else if (target_item.kind == shell_view::ShellItemKind::Directory) {
                is_container = true;
                container_kind = shell_view::DropEntityKind::SubFolderItem;
                container_path = target_item.full_path;
            } else if (target_item.is_executable &&
                       target_item.kind != shell_view::ShellItemKind::ShortcutLnk) {
                is_container = true;
                container_kind = shell_view::DropEntityKind::ExecutableOrShortcutItem;
                container_path = target_item.full_path;
            } else if (target_item.kind == shell_view::ShellItemKind::ShortcutLnk) {
                auto cache_it = shortcut_drop_cache_.find(target_item.id_hash);
                if (cache_it != shortcut_drop_cache_.end() &&
                    (cache_it->second.drop_kind == shell_view::DropEntityKind::SubFolderItem ||
                     cache_it->second.drop_kind == shell_view::DropEntityKind::ExecutableOrShortcutItem)) {
                    is_container = true;
                    container_kind = cache_it->second.drop_kind;
                    container_path = cache_it->second.resolved_target.empty()
                        ? target_item.full_path
                        : cache_it->second.resolved_target;
                }
            }
        }

        if (is_container) {
            if (rel_y < kContainerEdgeFraction) {
                out.insert_target = DragInsertTarget{
                    .insert_slot = slot,
                    .visual_cell = vis.placement.grid_pos,
                    .after_cell = false,
                };
            } else if (rel_y > (1.0f - kContainerEdgeFraction)) {
                out.insert_target = DragInsertTarget{
                    .insert_slot = slot + 1,
                    .visual_cell = vis.placement.grid_pos,
                    .after_cell = true,
                };
            } else {
                out.drop_into_item_idx = hit_idx;
                out.drop_into_kind = container_kind;
                out.drop_into_target_path = std::move(container_path);
                out.drop_into_display_name = target_item.display_name;
            }
            return out;
        }

        const bool is_virtual_non_container =
            (target_item.kind == shell_view::ShellItemKind::VirtualThisPc ||
             target_item.kind == shell_view::ShellItemKind::VirtualNetwork);
        if (is_virtual_non_container && !all_desktop_items) {
            if (rel_y < kContainerEdgeFraction) {
                out.insert_target = DragInsertTarget{
                    .insert_slot = slot,
                    .visual_cell = vis.placement.grid_pos,
                    .after_cell = false,
                };
            } else if (rel_y > (1.0f - kContainerEdgeFraction)) {
                out.insert_target = DragInsertTarget{
                    .insert_slot = slot + 1,
                    .visual_cell = vis.placement.grid_pos,
                    .after_cell = true,
                };
            } else {
                out.blocked_virtual_target = true;
            }
            return out;
        }

        if (rel_y < 0.5f) {
            out.insert_target = DragInsertTarget{
                .insert_slot = slot,
                .visual_cell = vis.placement.grid_pos,
                .after_cell = false,
            };
        } else {
            out.insert_target = DragInsertTarget{
                .insert_slot = slot + 1,
                .visual_cell = vis.placement.grid_pos,
                .after_cell = true,
            };
        }
        return out;
    }

    // Cursor is not inside an item cell body: check narrow vertical seam between two adjacent
    // stationary icons in the same column so moving between two folders stays flicker-free.
    const PointI grid_cell = ui::LayoutEngine::HitTestGridCellCoord(grid_metrics_, local_pt_dip, false);
    if (grid_cell.x >= 0 && grid_cell.y >= 0 && grid_cell.y + 1 < rows) {
        const RectF above_rc = ui::LayoutEngine::GetGridCellRect(grid_metrics_, grid_cell.x, grid_cell.y);
        const RectF below_rc = ui::LayoutEngine::GetGridCellRect(grid_metrics_, grid_cell.x, grid_cell.y + 1);
        if (local_pt_dip.x >= above_rc.left && local_pt_dip.x <= above_rc.right &&
            local_pt_dip.y >= above_rc.bottom && local_pt_dip.y <= below_rc.top) {
            bool has_above = false;
            bool has_below = false;
            const PointI below_cell{grid_cell.x, grid_cell.y + 1};
            for (const auto& vis : items_) {
                if (is_self_item(vis)) {
                    continue;
                }
                if (vis.placement.grid_pos == grid_cell) {
                    has_above = true;
                } else if (vis.placement.grid_pos == below_cell) {
                    has_below = true;
                }
            }
            if (has_above && has_below) {
                out.insert_target = DragInsertTarget{
                    .insert_slot = CellToLinearSlot(grid_cell, rows) + 1,
                    .visual_cell = grid_cell,
                    .after_cell = true,
                };
                return out;
            }
        }
    }

    // In auto_arrange mode, dragging onto blank space appends to the end of the compact queue.
    if (view_state_.auto_arrange) {
        int64_t max_stationary_slot = -1;
        PointI max_stationary_cell{0, 0};
        for (const auto& vis : items_) {
            if (is_self_item(vis)) {
                continue;
            }
            const int64_t s = CellToLinearSlot(vis.placement.grid_pos, rows);
            if (s > max_stationary_slot) {
                max_stationary_slot = s;
                max_stationary_cell = vis.placement.grid_pos;
            }
        }
        if (max_stationary_slot >= 0) {
            out.insert_target = DragInsertTarget{
                .insert_slot = max_stationary_slot + 1,
                .visual_cell = max_stationary_cell,
                .after_cell = true,
            };
        } else if (!all_desktop_items) {
            out.insert_target = DragInsertTarget{
                .insert_slot = 0,
                .visual_cell = PointI{0, 0},
                .after_cell = false,
            };
        }
    }

    return out;
}

RectF DesktopGridView::ComputeDragInsertIndicatorRectDip(
    const DragInsertTarget& target) const noexcept {
    const RectF cell_rc = ui::LayoutEngine::GetGridCellRect(
        grid_metrics_,
        target.visual_cell.x,
        target.visual_cell.y);
    if (cell_rc.IsEmpty()) {
        return RectF{};
    }

    const RectF work_rc = ComputeEffectiveWorkAreaLocalDip();
    const float row_gap = (std::max)(0.0f, grid_metrics_.row_step_dip - grid_metrics_.actual_cell_height_dip);
    float center_y = target.after_cell
        ? (cell_rc.bottom + row_gap * 0.5f)
        : (cell_rc.top - row_gap * 0.5f);
    if (!work_rc.IsEmpty()) {
        center_y = std::clamp(center_y, work_rc.top + 2.0f, work_rc.bottom - 2.0f);
    }

    const float horiz_inset = (cell_rc.Width() > 24.0f) ? 6.0f : 2.0f;
    constexpr float kHalfThicknessDip = 1.0f;
    return RectF{
        cell_rc.left + horiz_inset,
        center_y - kHalfThicknessDip,
        cell_rc.right - horiz_inset,
        center_y + kHalfThicknessDip,
    };
}

void DesktopGridView::ClearDragVisualState(bool invalidate_dirty_rects) noexcept {
    const uint64_t old_highlight = drop_highlight_hash_;
    const std::optional<DragInsertTarget> old_insert = drag_insert_target_;
    const bool had_fallback_visual =
        drag_snap_cell_.has_value() || !drag_snap_cells_.empty() || drag_file_count_ > 0;

    drop_highlight_hash_ = 0;
    drag_insert_target_.reset();
    drag_snap_cell_.reset();
    drag_snap_cells_.clear();
    drag_file_count_ = 0;
    drag_lead_item_hash_ = 0;
    drag_lead_label_.clear();

    if (!invalidate_dirty_rects) {
        return;
    }
    if (had_fallback_visual) {
        Invalidate();
        return;
    }
    if (old_highlight != 0) {
        InvalidateItemByHash(old_highlight);
    }
    if (old_insert.has_value()) {
        const RectF rc = ComputeDragInsertIndicatorRectDip(*old_insert).Inflate(3.0f, 3.0f);
        if (!rc.IsEmpty()) {
            InvalidateLocalRect(rc);
        }
    }
}

void DesktopGridView::OnPaint(const ui::PaintContext& ctx) {
    last_paint_drawn_item_count_ = 0;
    if (!ctx.IsValid()) {
        return;
    }

    struct PaintReentrancyGuard {
        bool& flag;
        explicit PaintReentrancyGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~PaintReentrancyGuard() noexcept { flag = false; }
    } paint_guard(in_paint_pass_);

    // 1. Paint static landscape/portrait wallpaper (or 3-tier fallback solid color)
    if (wallpaper_renderer_ != nullptr) {
        wallpaper_renderer_->PaintMonitorWallpaper(ctx, monitor_, GetLocalBounds());
    }

    if (!view_state_.show_icons) {
        return;
    }

    bool show_shortcut_arrow = true;
    if (ctx_.themeManager != nullptr) {
        show_shortcut_arrow = ctx_.themeManager->GetResolvedTheme().show_shortcut_arrow;
    }

    // 2. Pass 1: Paint normal (non-hovered, non-selected, non-drop-highlighted) desktop items
    for (auto& vis : items_) {
        const uint64_t hash = vis.item.id_hash;
        const bool is_elevated =
            (hash == hovered_hash_) ||
            (hash == drop_highlight_hash_) ||
            selected_hashes_.contains(hash);
        if (!is_elevated) {
            const RectF item_env = ComputeVisualItemPaintEnvelopeDip(vis, false);
            if (!ctx.clip_rect_dip.IsEmpty() && !ctx.clip_rect_dip.Intersects(item_env)) {
                continue;
            }
            PaintSingleDesktopItem(ctx, vis, show_shortcut_arrow);
        }
    }

    // 3. Pass 2: Paint selected, hovered, and drop-target highlighted items on top
    // so multi-line expanded filenames cleanly overlay any icon in the row below
    for (auto& vis : items_) {
        const uint64_t hash = vis.item.id_hash;
        const bool is_elevated =
            (hash == hovered_hash_) ||
            (hash == drop_highlight_hash_) ||
            selected_hashes_.contains(hash);
        if (is_elevated) {
            const RectF item_env = ComputeVisualItemPaintEnvelopeDip(vis, true);
            if (!ctx.clip_rect_dip.IsEmpty() && !ctx.clip_rect_dip.Intersects(item_env)) {
                continue;
            }
            PaintSingleDesktopItem(ctx, vis, show_shortcut_arrow);
        }
    }

    // 4. Pass 3: Paint minimal 2px horizontal insertion indicator during drag-reorder
    if (drag_insert_target_.has_value()) {
        PaintDragInsertIndicator(ctx);
    }

    // 5. Pass 4: Paint standalone fallback drag ghost preview when active (Win11 shows no drag grid)
    if (drag_file_count_ > 0) {
        PaintDragGhostPreview(ctx);
    }

    // 6. Pass 5: Paint crisp pixel-snapped Win11 rubber-band marquee selection box if active
    if (marquee_box_.IsActive()) {
        PaintMarqueeOverlay(ctx);
    }
}

void DesktopGridView::PaintDragInsertIndicator(const ui::PaintContext& ctx) const {
    if (!drag_insert_target_.has_value() || !ctx.IsValid()) {
        return;
    }

    const RectF raw_rc = ComputeDragInsertIndicatorRectDip(*drag_insert_target_);
    if (raw_rc.IsEmpty()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() && !ctx.clip_rect_dip.Intersects(raw_rc.Inflate(3.0f, 3.0f))) {
        return;
    }

    // Crisp 2.0f DIP endpoint-free rounded capsule insertion bar matching NavigationSidebarView
    ColorRgba acc_col = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
    acc_col.a *= ctx.accumulated_opacity;
    if (auto* accent = ctx.brushes->GetOrCreateSolidBrush(acc_col)) {
        const float center_y = (raw_rc.top + raw_rc.bottom) * 0.5f;
        const float pill_h = (std::max)(1.0f, ui::LayoutEngine::SnapDipToPixel(2.0f, ctx.dpi));
        const float pill_top = ui::LayoutEngine::SnapDipToPixel(center_y - pill_h * 0.5f, ctx.dpi);
        const float pill_bottom = pill_top + pill_h;
        const float pill_left = ui::LayoutEngine::SnapDipToPixel(raw_rc.left, ctx.dpi);
        const float pill_right = ui::LayoutEngine::SnapDipToPixel(raw_rc.right, ctx.dpi);
        if (pill_right > pill_left + 4.0f) {
            const float r = pill_h * 0.5f;
            ctx.dc->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(pill_left, pill_top, pill_right, pill_bottom),
                    r,
                    r),
                accent);
        }
    }
}

void DesktopGridView::PaintMarqueeOverlay(const ui::PaintContext& ctx) const {
    if (!marquee_box_.IsActive() || !ctx.IsValid()) {
        return;
    }

    const RectF raw_rc = marquee_box_.GetDocumentRect();
    if (raw_rc.IsEmpty()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() && !ctx.clip_rect_dip.Intersects(raw_rc.Inflate(4.0f, 4.0f))) {
        return;
    }

    const float scale = (std::max)(1.0f, GetDpiScaleFactor(ctx.dpi));
    const float px_dip = 1.0f / scale;
    const float half_px = 0.5f * px_dip;

    RectF snapped = ui::LayoutEngine::SnapRectToPixels(raw_rc, ctx.dpi);
    if (snapped.right - snapped.left < px_dip) {
        snapped.right = snapped.left + px_dip;
    }
    if (snapped.bottom - snapped.top < px_dip) {
        snapped.bottom = snapped.top + px_dip;
    }

    const ColorRgba accent = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
    const ColorRgba accent_light = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentLight);
    const ColorRgba fill_col = accent.WithAlpha(0.24f * ctx.accumulated_opacity);
    const ColorRgba border_col =
        BlendRgb(accent, accent_light, 0.25f).WithAlpha(0.92f * ctx.accumulated_opacity);

    const D2D1_RECT_F fill_rc = D2D1::RectF(snapped.left, snapped.top, snapped.right, snapped.bottom);
    if (auto* fill_brush = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
        ctx.dc->FillRectangle(fill_rc, fill_brush);
    }

    // Inset stroke by 0.5 physical pixel so the 1px border aligns cleanly to physical pixel centers
    const D2D1_RECT_F stroke_rc = D2D1::RectF(
        snapped.left + half_px,
        snapped.top + half_px,
        (std::max)(snapped.left + half_px, snapped.right - half_px),
        (std::max)(snapped.top + half_px, snapped.bottom - half_px));
    if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
        ctx.dc->DrawRectangle(stroke_rc, border_brush, px_dip);
    }
}

void DesktopGridView::PaintDragGhostPreview(const ui::PaintContext& ctx) {
    const float icon_dip = shell_view::GetIconTierBaseDip(view_state_.icon_size_tier);
    const float ghost_w = (std::max)(72.0f, icon_dip + 24.0f);
    const float ghost_h = (std::max)(72.0f, icon_dip + 30.0f);
    const RectF ghost_rc = ui::LayoutEngine::SnapRectToPixels(
        RectF::FromXYWH(
            drag_cursor_local_dip_.x - ghost_w * 0.5f,
            drag_cursor_local_dip_.y - icon_dip * 0.5f - 8.0f,
            ghost_w,
            ghost_h),
        ctx.dpi);
    if (!ctx.clip_rect_dip.IsEmpty() && !ctx.clip_rect_dip.Intersects(ghost_rc.Inflate(24.0f, 24.0f))) {
        return;
    }

    // Draw stacked background cards when dragging a multi-selection group
    if (drag_file_count_ > 1) {
        const size_t stack_layers = (drag_file_count_ >= 3) ? 2u : 1u;
        for (size_t layer = stack_layers; layer >= 1; --layer) {
            const float off = static_cast<float>(layer) * 4.5f;
            const D2D1_ROUNDED_RECT back_plate = D2D1::RoundedRect(
                D2D1::RectF(
                    ghost_rc.left + off,
                    ghost_rc.top - off,
                    ghost_rc.right + off,
                    ghost_rc.bottom - off),
                8.0f,
                8.0f);
            if (auto* back_fill = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.12f, 0.13f, 0.16f, 0.42f})) {
                ctx.dc->FillRoundedRectangle(back_plate, back_fill);
            }
            if (auto* back_border = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.24f})) {
                ctx.dc->DrawRoundedRectangle(back_plate, back_border, 1.0f);
            }
        }
    }

    const D2D1_ROUNDED_RECT plate = D2D1::RoundedRect(
        D2D1::RectF(ghost_rc.left, ghost_rc.top, ghost_rc.right, ghost_rc.bottom),
        8.0f,
        8.0f);
    if (auto* fill_b = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.14f, 0.15f, 0.18f, 0.68f})) {
        ctx.dc->FillRoundedRectangle(plate, fill_b);
    }
    if (auto* border_b = ctx.brushes->GetOrCreateSolidBrush(
            BlendRgb(
                ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentLight),
                ColorRgba{1.0f, 1.0f, 1.0f, 1.0f},
                0.30f)
                .WithAlpha(0.65f))) {
        ctx.dc->DrawRoundedRectangle(plate, border_b, 1.0f);
    }

    ID2D1Bitmap1* ghost_bmp = nullptr;
    core::FluentIconGlyph ghost_glyph = core::FluentIconGlyph::Document;
    if (drag_lead_item_hash_ != 0) {
        for (const auto& vis : items_) {
            if (vis.item.id_hash == drag_lead_item_hash_) {
                ghost_glyph = ResolveFallbackGlyphForItem(vis.item);
                if (ctx_.iconPipeline != nullptr) {
                    const uint32_t target_px = shell_view::ResolveTierPhysicalSizePx(view_state_.icon_size_tier, dpi_);
                    ghost_bmp = ctx_.iconPipeline->RequestNamespaceItemIcon(
                        vis.item, target_px, core::TextureCacheTier::Pinned, nullptr);
                    if (ctx_.texturePool != nullptr && ghost_bmp == ctx_.texturePool->GetPlaceholderBitmap()) {
                        ghost_bmp = nullptr;
                    }
                }
                break;
            }
        }
    }

    const RectF icon_rc = ui::LayoutEngine::SnapRectToPixels(
        RectF::FromXYWH(
            ghost_rc.left + (ghost_w - icon_dip) * 0.5f,
            ghost_rc.top + 6.0f,
            icon_dip,
            icon_dip),
        ctx.dpi);
    if (ghost_bmp != nullptr) {
        const D2D1_SIZE_F bmp_sz = ghost_bmp->GetSize();
        const RectF draw_rc = ui::LayoutEngine::FitBitmapRectInSlot(
            icon_rc, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Bottom, ctx.dpi);
        const D2D1_RECT_F d2d_icon_rc = D2D1::RectF(draw_rc.left, draw_rc.top, draw_rc.right, draw_rc.bottom);
        ctx.dc->DrawBitmap(
            ghost_bmp,
            &d2d_icon_rc,
            0.82f,
            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
            nullptr);
    } else if (auto* fg_b = ctx.brushes->GetOrCreateSolidBrush(
                   ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentLight).WithAlpha(0.80f))) {
        ctx.brushes->DrawIconGlyph(ctx.dc, ghost_glyph, icon_rc, fg_b, icon_dip * 0.72f);
    }

    if (!drag_lead_label_.empty()) {
        auto* fmt = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            11.5f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        auto layout = ctx.brushes->CreateTextLayout(drag_lead_label_, fmt, ghost_w - 8.0f, 16.0f, true);
        if (layout != nullptr) {
            DrawDesktopLabelWithShadow(
                ctx,
                layout.Get(),
                PointF{ghost_rc.left + 4.0f, icon_rc.bottom + 3.0f},
                0.92f);
        }
    }

    if (drag_file_count_ > 1) {
        const std::wstring count_str = std::to_wstring(drag_file_count_);
        const float badge_w = (std::max)(24.0f, 14.0f + static_cast<float>(count_str.size()) * 7.0f);
        const RectF badge_rc = RectF::FromXYWH(
            ghost_rc.right - badge_w * 0.65f,
            ghost_rc.top - 7.0f,
            badge_w,
            20.0f);
        const D2D1_ROUNDED_RECT badge_rr = D2D1::RoundedRect(
            D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom), 10.0f, 10.0f);
        if (auto* b_fill = ctx.brushes->GetOrCreateSolidBrush(
                ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent).WithAlpha(0.96f))) {
            ctx.dc->FillRoundedRectangle(badge_rr, b_fill);
        }
        if (auto* b_ring = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.85f})) {
            ctx.dc->DrawRoundedRectangle(badge_rr, b_ring, 1.0f);
        }
        auto* b_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"Segoe UI Variable Text",
            11.5f,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        if (b_fmt != nullptr) {
            if (auto* b_txt = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 1.0f})) {
                ctx.dc->DrawText(
                    count_str.c_str(),
                    static_cast<UINT32>(count_str.size()),
                    b_fmt,
                    D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                    b_txt);
            }
        }
    }
}

void DesktopGridView::PaintSingleDesktopItem(
    const ui::PaintContext& ctx,
    DesktopCellVisualItem& vis,
    bool show_shortcut_arrow) {
    if (!ctx.IsValid() || vis.cell_bounds_dip.IsEmpty()) {
        return;
    }
    ++last_paint_drawn_item_count_;

    // If this item is currently being inline-renamed, hide its static label text while still drawing its icon
    const bool is_being_renamed =
        rename_controller_ != nullptr &&
        rename_controller_->IsRenaming() &&
        _wcsicmp(rename_controller_->GetActiveTarget().full_path_or_id.c_str(), vis.item.full_path.c_str()) == 0;

    const bool is_hovered =
        (vis.item.id_hash == hovered_hash_) || (vis.item.id_hash == drop_highlight_hash_);
    const bool is_selected =
        selected_hashes_.contains(vis.item.id_hash) || (vis.item.id_hash == drop_highlight_hash_);
    const bool is_focused = (vis.item.id_hash == focused_hash_) && IsFocused();
    const bool expand_full_label = (is_hovered || is_selected) && !is_being_renamed;

    // 50% translucent ghost state for hidden files or pending Ctrl+X cut files
    bool is_cut_ghost = vis.item.is_hidden;
    if (!is_cut_ghost && ctx_.fileOpEngine != nullptr && !vis.item.is_virtual_node) {
        is_cut_ghost = ctx_.fileOpEngine->IsPathInCutGhostState(vis.item.full_path);
    }
    const float item_opacity = ctx.accumulated_opacity * (is_cut_ghost ? 0.50f : 1.0f);

    const uint32_t target_px = shell_view::ResolveTierPhysicalSizePx(view_state_.icon_size_tier, dpi_);
    ID2D1Bitmap1* icon_bmp = nullptr;
    if (ctx_.iconPipeline != nullptr) {
        const HMONITOR mon = monitor_;
        const uint64_t item_hash = vis.item.id_hash;
        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        icon_bmp = ctx_.iconPipeline->RequestNamespaceItemIcon(
            vis.item,
            target_px,
            core::TextureCacheTier::Pinned,
            [weak_self, mon, item_hash](uint64_t tex_key, ID2D1Bitmap1* /*bmp*/) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<DesktopGridView*>(locked.get());
                    if (!self->active_pinned_icon_keys_.contains(tex_key) && self->ctx_.texturePool != nullptr) {
                        self->ctx_.texturePool->UnpinTexture(tex_key);
                        return;
                    }
                    if (self->monitor_ == mon && !self->in_paint_pass_) {
                        self->InvalidateItemByHash(item_hash);
                    }
                }
            });
        if (ctx_.texturePool != nullptr && icon_bmp == ctx_.texturePool->GetPlaceholderBitmap()) {
            icon_bmp = nullptr;
        }
    }

    const float icon_size_dip = shell_view::GetIconTierBaseDip(view_state_.icon_size_tier);
    const float cell_w = vis.cell_bounds_dip.Width();
    const float text_max_w = (std::max)(16.0f, cell_w - kDesktopCellSidePadDip * 2.0f);
    constexpr float kLineHeightAllowanceDip = 16.5f;
    const float collapsed_text_h = 2.0f * kLineHeightAllowanceDip;
    const RectF effective_wa = ComputeEffectiveWorkAreaLocalDip();
    const float bottom_limit_dip = !effective_wa.IsEmpty()
        ? effective_wa.bottom
        : GetLocalBounds().bottom;
    const float text_top_dip =
        vis.cell_bounds_dip.top + kDesktopCellTopPadDip + icon_size_dip + kDesktopCellIconTextGapDip;
    float max_text_h = expand_full_label ? 176.0f : collapsed_text_h;
    bool expanded_height_clamped = false;
    if (expand_full_label && bottom_limit_dip > text_top_dip) {
        const float avail_text_h = bottom_limit_dip - text_top_dip - kDesktopCellBottomPadDip;
        if (avail_text_h < max_text_h) {
            max_text_h = (std::max)(kLineHeightAllowanceDip, avail_text_h);
            expanded_height_clamped = true;
        }
    }

    const std::wstring_view label_view =
        is_being_renamed ? std::wstring_view{} : std::wstring_view{vis.item.display_name};

    auto* label_format = ctx.brushes->GetOrCreateTextFormat(
        L"Segoe UI Variable Text",
        12.0f,
        DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_TEXT_ALIGNMENT_CENTER,
        DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        DWRITE_WORD_WRAPPING_WRAP);

    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (!label_view.empty() && label_format != nullptr) {
        layout = ctx.brushes->GetOrCreateTextLayout(
            label_view,
            label_format,
            text_max_w,
            max_text_h,
            !expand_full_label || expanded_height_clamped);
    }

    float measured_text_h = kLineHeightAllowanceDip;
    bool label_needs_clip = false;
    if (layout != nullptr) {
        DWRITE_TEXT_METRICS tm{};
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            const float raw_h = (std::max)(kLineHeightAllowanceDip, std::ceil(tm.height));
            measured_text_h = raw_h;
            if (!expand_full_label) {
                measured_text_h = (std::min)(measured_text_h, collapsed_text_h);
            } else if (expanded_height_clamped && measured_text_h > max_text_h) {
                measured_text_h = max_text_h;
                label_needs_clip = true;
            }
        }
    }

    const float plate_h =
        kDesktopCellTopPadDip + icon_size_dip + kDesktopCellIconTextGapDip + measured_text_h + kDesktopCellBottomPadDip;
    float plate_bottom_dip = vis.cell_bounds_dip.top + plate_h;
    if (bottom_limit_dip > vis.cell_bounds_dip.top && plate_bottom_dip > bottom_limit_dip) {
        plate_bottom_dip = bottom_limit_dip;
        label_needs_clip = true;
    }

    const RectF plate_rect = ui::LayoutEngine::SnapRectToPixels(
        RectF{
            vis.cell_bounds_dip.left,
            vis.cell_bounds_dip.top,
            vis.cell_bounds_dip.left + cell_w,
            plate_bottom_dip,
        },
        ctx.dpi);
    vis.drawn_bounds_dip = RectF{
        vis.cell_bounds_dip.left,
        vis.cell_bounds_dip.top,
        vis.cell_bounds_dip.right,
        (std::max)(vis.cell_bounds_dip.bottom, plate_rect.bottom),
    };

    // 1. Clean Win11 rounded hover / selection / focus plate (wallpaper-legible in both Light & Dark OS themes)
    // Suppress the cell selection/hover plate while inline renaming so it does not stack a translucent
    // plate behind or around the rename InlineEditBox.
    if ((is_selected || is_hovered || is_focused) && !is_being_renamed) {
        const float scale = (std::max)(1.0f, GetDpiScaleFactor(ctx.dpi));
        const float px_dip = 1.0f / scale;
        const float half_px = 0.5f * px_dip;
        constexpr float kPlateRadiusDip = 6.0f;

        const D2D1_ROUNDED_RECT fill_rr = D2D1::RoundedRect(
            D2D1::RectF(plate_rect.left, plate_rect.top, plate_rect.right, plate_rect.bottom),
            kPlateRadiusDip,
            kPlateRadiusDip);
        const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
            D2D1::RectF(
                plate_rect.left + half_px,
                plate_rect.top + half_px,
                (std::max)(plate_rect.left + half_px, plate_rect.right - half_px),
                (std::max)(plate_rect.top + half_px, plate_rect.bottom - half_px)),
            kPlateRadiusDip,
            kPlateRadiusDip);

        const ColorRgba accent = ctx.brushes->GetBrushColor(core::ThemeBrushRole::Accent);
        const ColorRgba accent_light = ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentLight);
        const ColorRgba pure_white{1.0f, 1.0f, 1.0f, 1.0f};

        ColorRgba fill_col{0.0f, 0.0f, 0.0f, 0.0f};
        ColorRgba border_col{0.0f, 0.0f, 0.0f, 0.0f};

        if (is_selected && is_hovered) {
            fill_col = BlendRgb(accent, pure_white, 0.16f).WithAlpha(0.38f * item_opacity);
            border_col = BlendRgb(accent_light, pure_white, 0.28f).WithAlpha(0.80f * item_opacity);
        } else if (is_selected) {
            fill_col = BlendRgb(accent, pure_white, 0.08f).WithAlpha(0.32f * item_opacity);
            if (is_focused || selected_hashes_.size() <= 1) {
                border_col = BlendRgb(accent_light, pure_white, 0.20f).WithAlpha(0.68f * item_opacity);
            }
        } else if (is_hovered) {
            // Luminous frosted-white hover plate stays legible on both bright & dark wallpapers
            fill_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.14f * item_opacity};
            border_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.24f * item_opacity};
        } else if (is_focused) {
            border_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.48f * item_opacity};
        }

        if (fill_col.a > 0.005f) {
            if (auto* fill_brush = ctx.brushes->GetOrCreateSolidBrush(fill_col)) {
                ctx.dc->FillRoundedRectangle(fill_rr, fill_brush);
            }
        }
        if (border_col.a > 0.005f) {
            if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                ctx.dc->DrawRoundedRectangle(stroke_rr, border_brush, px_dip);
            }
        }
    }

    // 2. Crisp pixel-snapped bicubic icon rendering
    const RectF icon_rect = ui::LayoutEngine::SnapRectToPixels(
        RectF::FromXYWH(
            vis.cell_bounds_dip.left + (cell_w - icon_size_dip) * 0.5f,
            vis.cell_bounds_dip.top + kDesktopCellTopPadDip,
            icon_size_dip,
            icon_size_dip),
        ctx.dpi);

    if (icon_bmp != nullptr) {
        const D2D1_SIZE_F bmp_sz = icon_bmp->GetSize();
        const RectF draw_rc = ui::LayoutEngine::FitBitmapRectInSlot(
            icon_rect, bmp_sz.width, bmp_sz.height, ui::AspectFitVerticalAlign::Bottom, ctx.dpi);
        const D2D1_RECT_F d2d_icon_rc = D2D1::RectF(
            draw_rc.left,
            draw_rc.top,
            draw_rc.right,
            draw_rc.bottom);
        ctx.dc->DrawBitmap(
            icon_bmp,
            &d2d_icon_rc,
            item_opacity,
            D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC,
            nullptr);
    } else {
        const ColorRgba icon_col =
            ctx.brushes->GetBrushColor(core::ThemeBrushRole::AccentLight).WithAlpha(item_opacity);
        if (auto* icon_brush = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                ResolveFallbackGlyphForItem(vis.item),
                icon_rect,
                icon_brush,
                icon_size_dip * 0.75f);
        }
    }

    // Fallback vector shortcut badge when bitmap hasn't arrived yet
    if (show_shortcut_arrow && vis.item.is_shortcut && icon_bmp == nullptr) {
        const float badge_size = (std::max)(12.0f, icon_size_dip * 0.30f);
        const RectF badge_rect = RectF::FromXYWH(
            icon_rect.left,
            icon_rect.bottom - badge_size,
            badge_size,
            badge_size);
        const D2D1_ROUNDED_RECT badge_bg = D2D1::RoundedRect(
            D2D1::RectF(badge_rect.left, badge_rect.top, badge_rect.right, badge_rect.bottom),
            3.0f,
            3.0f);
        if (auto* bg_b = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{0.10f, 0.10f, 0.14f, 0.85f * item_opacity})) {
            ctx.dc->FillRoundedRectangle(badge_bg, bg_b);
        }
        if (auto* fg_b = ctx.brushes->GetOrCreateSolidBrush(ColorRgba{1.0f, 1.0f, 1.0f, 0.95f * item_opacity})) {
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                core::FluentIconGlyph::ShortcutArrow,
                badge_rect,
                fg_b,
                badge_size * 0.75f);
        }
    }

    // 3. Crisp always-white (#FFFFFF) label with smooth dark drop-shadow halo
    if (layout != nullptr) {
        const PointF text_origin{
            vis.cell_bounds_dip.left + kDesktopCellSidePadDip,
            icon_rect.bottom + kDesktopCellIconTextGapDip,
        };
        if (label_needs_clip) {
            const float clip_bottom = (std::max)(
                text_origin.y + 1.0f,
                (std::min)(plate_rect.bottom, bottom_limit_dip));
            ctx.dc->PushAxisAlignedClip(
                D2D1::RectF(plate_rect.left, text_origin.y - 2.0f, plate_rect.right, clip_bottom),
                D2D1_ANTIALIAS_MODE_ALIASED);
        }
        DrawDesktopLabelWithShadow(ctx, layout.Get(), text_origin, item_opacity);
        if (label_needs_clip) {
            ctx.dc->PopAxisAlignedClip();
        }
    }

    // 4. Extra highlight border when an inbound file drag hovers over a Folder / Exe / RecycleBin
    if (vis.item.id_hash == drop_highlight_hash_) {
        if (ID2D1Brush* accent_brush = ctx.brushes->GetBrush(core::ThemeBrushRole::Accent)) {
            const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
                D2D1::RectF(
                    plate_rect.left,
                    plate_rect.top,
                    plate_rect.right,
                    plate_rect.bottom),
                6.0f,
                6.0f);
            ctx.dc->DrawRoundedRectangle(rrect, accent_brush, 2.0f);
        }
    }

    // 5. Optional item check box (consistent with File Manager icon grid views)
    if (show_item_checkboxes_ && !is_being_renamed) {
        const bool is_item_selected = selected_hashes_.contains(vis.item.id_hash);
        if (is_item_selected || vis.item.id_hash == hovered_hash_ || is_tablet_posture_) {
            const bool cb_hov = (hovered_checkbox_hash_ == vis.item.id_hash);
            ui::DrawItemCheckBox(
                ctx,
                GetItemCheckboxVisualRectDip(vis.cell_bounds_dip),
                is_item_selected ? ui::ItemCheckBoxState::Checked : ui::ItemCheckBoxState::Unchecked,
                cb_hov,
                item_opacity);
        }
    }
}

void DesktopGridView::OnMouseMove(ui::MouseEvent& event) {
    if (marquee_box_.IsArmed()) {
        ui::MarqueeCombineMode effective_mode = marquee_box_.GetCombineMode();
        if (effective_mode == ui::MarqueeCombineMode::Replace &&
            (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
             ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift))) {
            effective_mode = ui::MarqueeSelectionBox::ResolveCombineMode(event.modifiers);
        }

        const RectF old_marquee_rc = marquee_box_.IsActive() ? marquee_box_.GetDocumentRect() : RectF{};
        const bool rect_changed = marquee_box_.UpdateDocumentPoint(event.local_pos_dip);
        if (marquee_box_.IsActive()) {
            const RectF new_marquee_rc = marquee_box_.GetDocumentRect();
            UpdateMarqueeSelection(new_marquee_rc, effective_mode);
            if (rect_changed) {
                if (!old_marquee_rc.IsEmpty()) {
                    InvalidateLocalRect(old_marquee_rc.Inflate(4.0f, 4.0f));
                }
                if (!new_marquee_rc.IsEmpty()) {
                    InvalidateLocalRect(new_marquee_rc.Inflate(4.0f, 4.0f));
                }
            }
        }
        event.handled = true;
        return;
    }

    if (in_internal_drag_) {
        drag_cursor_local_dip_ = event.local_pos_dip;
        bool any_virtual_selected = false;
        for (const auto& vis : items_) {
            if (selected_hashes_.contains(vis.item.id_hash) &&
                IsVirtualShellNodePath(vis.item.full_path)) {
                any_virtual_selected = true;
                break;
            }
        }

        const DragHoverResolution resolved = ResolveDragInteraction(
            event.local_pos_dip,
            {},
            &selected_hashes_,
            /*all_desktop_items=*/true,
            any_virtual_selected);

        drop_highlight_hash_ = (resolved.drop_into_item_idx >= 0)
            ? items_[static_cast<size_t>(resolved.drop_into_item_idx)].item.id_hash
            : 0;
        drag_insert_target_ = resolved.insert_target;
        drag_snap_cell_.reset();
        drag_snap_cells_.clear();
        Invalidate();
        event.handled = true;
        return;
    }

    if (drag_armed_) {
        const float dx = event.local_pos_dip.x - drag_start_local_dip_.x;
        const float dy = event.local_pos_dip.y - drag_start_local_dip_.y;
        const float sys_drag_dip =
            PhysicalToDip((std::max)(4, ::GetSystemMetrics(SM_CXDRAG)), dpi_);
        const float threshold_dip =
            (std::max)(ui::MarqueeSelectionBox::kDragDebounceThresholdDip, sys_drag_dip);

        if ((dx * dx + dy * dy) >= (threshold_dip * threshold_dip)) {
            drag_armed_ = false;
            left_click_on_already_selected_ = false;
            pending_single_select_hash_ = 0;
            pending_ctrl_deselect_hash_ = 0;
            CancelSlowRenameTimer();

            if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE && drag_drop_engine_ != nullptr) {
                ReleaseMouseCapture();
                StartOutboundDragDrop();
            } else if (!selected_hashes_.empty()) {
                // Headless / standalone widget drag mode (used when no OS HWND drop target is bound)
                in_internal_drag_ = true;
                drag_cursor_local_dip_ = event.local_pos_dip;
                drag_file_count_ = selected_hashes_.size();
                drag_lead_item_hash_ = (drag_anchor_hash_ != 0)
                    ? drag_anchor_hash_
                    : *selected_hashes_.begin();
                drag_lead_label_.clear();

                for (const auto& vis : items_) {
                    if (vis.item.id_hash == drag_lead_item_hash_) {
                        drag_lead_label_ = vis.item.display_name;
                        break;
                    }
                }
                drag_snap_cell_.reset();
                drag_snap_cells_.clear();
                Invalidate();
            }
            event.handled = true;
            return;
        }
    }

    const int32_t hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
    const uint64_t new_hover = (hit_idx >= 0) ? items_[static_cast<size_t>(hit_idx)].item.id_hash : 0;
    if (new_hover != hovered_hash_) {
        const uint64_t old_hover = hovered_hash_;
        hovered_hash_ = new_hover;
        InvalidateItemByHash(old_hover);
        InvalidateItemByHash(new_hover);
    }

    const int32_t cb_idx = HitTestItemCheckboxAtLocalPoint(event.local_pos_dip);
    const uint64_t new_cb_hover = (cb_idx >= 0) ? items_[static_cast<size_t>(cb_idx)].item.id_hash : 0;
    if (new_cb_hover != hovered_checkbox_hash_) {
        const uint64_t old_cb_hover = hovered_checkbox_hash_;
        hovered_checkbox_hash_ = new_cb_hover;
        InvalidateItemByHash(old_cb_hover);
        InvalidateItemByHash(new_cb_hover);
    }
}

void DesktopGridView::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_hash_ != 0) {
        const uint64_t old_hover = hovered_hash_;
        hovered_hash_ = 0;
        InvalidateItemByHash(old_hover);
    }
    if (hovered_checkbox_hash_ != 0) {
        const uint64_t old_cb_hover = hovered_checkbox_hash_;
        hovered_checkbox_hash_ = 0;
        InvalidateItemByHash(old_cb_hover);
    }
}

void DesktopGridView::OnMouseCaptureLost() {
    bool needs_repaint = false;
    if (marquee_box_.IsArmed()) {
        marquee_box_.End();
        marquee_base_selection_.clear();
        needs_repaint = true;
    }
    if (in_internal_drag_ || drop_highlight_hash_ != 0 || drag_insert_target_.has_value() ||
        drag_snap_cell_.has_value() || !drag_snap_cells_.empty() || drag_file_count_ > 0) {
        in_internal_drag_ = false;
        ClearDragVisualState(false);
        needs_repaint = true;
    }
    drag_armed_ = false;
    left_click_on_already_selected_ = false;
    pending_single_select_hash_ = 0;
    pending_ctrl_deselect_hash_ = 0;
    CancelSlowRenameTimer();
    if (needs_repaint) {
        Invalidate();
    }
}

void DesktopGridView::OnMouseDown(ui::MouseEvent& event) {
    // Clicking anywhere on the desktop dismisses all open transient flyouts
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{});
    }

    const bool was_renaming = (rename_controller_ != nullptr && rename_controller_->IsRenaming());
    if (was_renaming) {
        last_rename_end_msg_time_ = ::GetMessageTime();
        (void)rename_controller_->CommitCurrentRename();
    }

    CancelSlowRenameTimer();
    if (rename_controller_ == nullptr || !rename_controller_->IsRenaming()) {
        RequestFocus();
    }

    const int32_t hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
    const bool has_ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);

    if (event.button == ui::MouseButton::Left && show_item_checkboxes_) {
        const int32_t cb_idx = HitTestItemCheckboxAtLocalPoint(event.local_pos_dip);
        if (cb_idx >= 0) {
            HandleItemCheckboxClick(cb_idx, event);
            event.handled = true;
            return;
        }
    }

    if (!has_ctrl && on_exclusive_activate_) {
        on_exclusive_activate_(monitor_);
    }

    if (event.button == ui::MouseButton::Left) {
        left_click_on_already_selected_ = false;
        pending_single_select_hash_ = 0;
        pending_ctrl_deselect_hash_ = 0;
        pending_slow_rename_hash_ = 0;
        pending_slow_rename_down_tick_ms_ = 0;
        in_internal_drag_ = false;

        if (hit_idx >= 0) {
            std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
            if (focused_hash_ != 0) {
                dirty_hashes.push_back(focused_hash_);
            }
            const auto& hit_vis = items_[static_cast<size_t>(hit_idx)];
            const uint64_t hit_hash = hit_vis.item.id_hash;
            const uint64_t now_tick = ::GetTickCount64();
            focused_hash_ = hit_hash;

            if (has_shift && selection_anchor_hash_ != 0) {
                // Range selection between anchor and hit item
                int32_t anchor_idx = -1;
                for (size_t i = 0; i < items_.size(); ++i) {
                    if (items_[i].item.id_hash == selection_anchor_hash_) {
                        anchor_idx = static_cast<int32_t>(i);
                        break;
                    }
                }
                if (!has_ctrl) {
                    selected_hashes_.clear();
                }
                if (anchor_idx >= 0) {
                    const int32_t lo = (std::min)(anchor_idx, hit_idx);
                    const int32_t hi = (std::max)(anchor_idx, hit_idx);
                    for (int32_t k = lo; k <= hi; ++k) {
                        selected_hashes_.insert(items_[static_cast<size_t>(k)].item.id_hash);
                    }
                } else {
                    selected_hashes_.insert(hit_hash);
                }
            } else if (has_ctrl) {
                if (selected_hashes_.contains(hit_hash)) {
                    // Defer deselection until MouseUp so Ctrl+Drag copies the whole selection
                    // (including this item) instead of dropping it or disarming single-item drag.
                    pending_ctrl_deselect_hash_ = hit_hash;
                } else {
                    selected_hashes_.insert(hit_hash);
                }
                selection_anchor_hash_ = hit_hash;
            } else {
                if (!selected_hashes_.contains(hit_hash)) {
                    selected_hashes_.clear();
                    selected_hashes_.insert(hit_hash);
                    last_selected_click_hash_ = hit_hash;
                    last_selected_click_tick_ms_ = now_tick;
                } else if (selected_hashes_.size() > 1) {
                    // Preserve all selected items on MouseDown so dragging any item in a
                    // multi-selection drags the entire group; collapse only on MouseUp if not dragged.
                    left_click_on_already_selected_ = true;
                    pending_single_select_hash_ = hit_hash;
                    pending_slow_rename_down_tick_ms_ = now_tick;
                } else {
                    if (!was_renaming &&
                        !hit_vis.item.is_virtual_node &&
                        CanArmSlowRenameOnMouseDown(event, hit_hash, now_tick) &&
                        IsPointOnItemLabel(hit_vis, event.local_pos_dip)) {
                        pending_slow_rename_hash_ = hit_hash;
                        pending_slow_rename_down_tick_ms_ = now_tick;
                    }
                    last_selected_click_hash_ = hit_hash;
                    last_selected_click_tick_ms_ = now_tick;
                }
                selection_anchor_hash_ = hit_hash;
            }

            drag_anchor_hash_ = hit_hash;
            drag_armed_ = !selected_hashes_.empty();
            drag_start_local_dip_ = event.local_pos_dip;
            drag_item_grab_offset_dip_ = PointF{
                event.local_pos_dip.x - hit_vis.cell_bounds_dip.left,
                event.local_pos_dip.y - hit_vis.cell_bounds_dip.top,
            };
            CaptureMouse();
            dirty_hashes.insert(dirty_hashes.end(), selected_hashes_.begin(), selected_hashes_.end());
            dirty_hashes.push_back(hit_hash);
            InvalidateItemsByHashes(dirty_hashes);
        } else {
            // Clicked on blank desktop area -> arm rubber-band marquee selection
            drag_armed_ = false;
            drag_anchor_hash_ = 0;
            last_selected_click_hash_ = 0;
            std::vector<uint64_t> dirty_hashes;
            if (!has_ctrl && !has_shift) {
                dirty_hashes.assign(selected_hashes_.begin(), selected_hashes_.end());
                if (focused_hash_ != 0) {
                    dirty_hashes.push_back(focused_hash_);
                }
                selected_hashes_.clear();
                focused_hash_ = 0;
                selection_anchor_hash_ = 0;
            }
            marquee_base_selection_ = selected_hashes_;
            marquee_box_.ArmAtDocumentPoint(event.local_pos_dip, event.modifiers);
            CaptureMouse();
            InvalidateItemsByHashes(dirty_hashes);
        }
        event.handled = true;
    } else if (event.button == ui::MouseButton::Right) {
        right_button_down_ = true;
        right_down_local_dip_ = event.local_pos_dip;

        if (hit_idx >= 0) {
            std::vector<uint64_t> dirty_hashes;
            if (focused_hash_ != 0) {
                dirty_hashes.push_back(focused_hash_);
            }
            const uint64_t hit_hash = items_[static_cast<size_t>(hit_idx)].item.id_hash;
            focused_hash_ = hit_hash;
            dirty_hashes.push_back(hit_hash);
            if (!selected_hashes_.contains(hit_hash)) {
                dirty_hashes.insert(dirty_hashes.end(), selected_hashes_.begin(), selected_hashes_.end());
                selected_hashes_.clear();
                selected_hashes_.insert(hit_hash);
                selection_anchor_hash_ = hit_hash;
            }
            InvalidateItemsByHashes(dirty_hashes);
        } else if (!has_ctrl && !has_shift) {
            std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
            if (focused_hash_ != 0) {
                dirty_hashes.push_back(focused_hash_);
            }
            selected_hashes_.clear();
            focused_hash_ = 0;
            InvalidateItemsByHashes(dirty_hashes);
        }
        event.handled = true;
    }
}

void DesktopGridView::OnMouseUp(ui::MouseEvent& event) {
    if (event.button == ui::MouseButton::Left) {
        const uint64_t pending_ctrl_deselect = pending_ctrl_deselect_hash_;
        pending_ctrl_deselect_hash_ = 0;
        drag_armed_ = false;
        if (marquee_box_.IsArmed()) {
            const RectF last_marquee_rc = marquee_box_.IsActive() ? marquee_box_.GetDocumentRect() : RectF{};
            marquee_box_.End();
            marquee_base_selection_.clear();
            ReleaseMouseCapture();
            if (!last_marquee_rc.IsEmpty()) {
                InvalidateLocalRect(last_marquee_rc.Inflate(4.0f, 4.0f));
            }
        } else if (in_internal_drag_) {
            in_internal_drag_ = false;
            const uint64_t anchor_hash = drag_anchor_hash_;
            ClearDragVisualState(false);
            ReleaseMouseCapture();

            std::vector<shell_view::ShellNamespaceItem> moving_items;
            moving_items.reserve(selected_hashes_.size());
            if (anchor_hash != 0) {
                for (const auto& vis : items_) {
                    if (vis.item.id_hash == anchor_hash && selected_hashes_.contains(anchor_hash)) {
                        moving_items.push_back(vis.item);
                        break;
                    }
                }
            }
            for (const auto& vis : items_) {
                if (selected_hashes_.contains(vis.item.id_hash) && vis.item.id_hash != anchor_hash) {
                    moving_items.push_back(vis.item);
                }
            }

            if (!moving_items.empty()) {
                const PointI anchor_cell =
                    ui::LayoutEngine::HitTestGridCellCoord(grid_metrics_, event.local_pos_dip, true);
                RelocateDesktopItemsToAnchorCell(
                    moving_items,
                    anchor_hash,
                    anchor_cell,
                    event.local_pos_dip);
            }
            Invalidate();
        } else {
            ReleaseMouseCapture();
            if (pending_ctrl_deselect != 0) {
                left_click_on_already_selected_ = false;
                pending_single_select_hash_ = 0;
                pending_slow_rename_hash_ = 0;
                pending_slow_rename_down_tick_ms_ = 0;

                const float dx = event.local_pos_dip.x - drag_start_local_dip_.x;
                const float dy = event.local_pos_dip.y - drag_start_local_dip_.y;
                const float sys_drag_dip =
                    PhysicalToDip((std::max)(4, ::GetSystemMetrics(SM_CXDRAG)), dpi_);
                const float threshold_dip =
                    (std::max)(ui::MarqueeSelectionBox::kDragDebounceThresholdDip, sys_drag_dip);
                const bool within_slop = (dx * dx + dy * dy) < (threshold_dip * threshold_dip);
                const int32_t up_hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
                const bool still_on_item =
                    (up_hit_idx >= 0 &&
                     items_[static_cast<size_t>(up_hit_idx)].item.id_hash == pending_ctrl_deselect);
                if ((within_slop || still_on_item) &&
                    selected_hashes_.erase(pending_ctrl_deselect) > 0) {
                    if (last_selected_click_hash_ == pending_ctrl_deselect) {
                        last_selected_click_hash_ = 0;
                    }
                    InvalidateItemByHash(pending_ctrl_deselect);
                }
            } else if (pending_slow_rename_hash_ != 0 &&
                hwnd_ != nullptr &&
                ::IsWindow(hwnd_) != FALSE) {
                const uint64_t target_hash = pending_slow_rename_hash_;
                const uint64_t down_tick = pending_slow_rename_down_tick_ms_;
                left_click_on_already_selected_ = false;
                pending_single_select_hash_ = 0;
                pending_slow_rename_hash_ = 0;
                pending_slow_rename_down_tick_ms_ = 0;

                const float dx = std::abs(event.local_pos_dip.x - drag_start_local_dip_.x);
                const float dy = std::abs(event.local_pos_dip.y - drag_start_local_dip_.y);
                const int32_t up_hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
                const bool within_slop =
                    (dx < ui::MarqueeSelectionBox::kDragDebounceThresholdDip &&
                     dy < ui::MarqueeSelectionBox::kDragDebounceThresholdDip);
                const bool still_on_label =
                    (up_hit_idx >= 0 &&
                     items_[static_cast<size_t>(up_hit_idx)].item.id_hash == target_hash &&
                     IsPointOnItemLabel(items_[static_cast<size_t>(up_hit_idx)], event.local_pos_dip));
                if (within_slop || still_on_label) {
                    ArmOrTriggerSlowRenameOnMouseUp(target_hash, down_tick);
                }
            } else if (left_click_on_already_selected_ && pending_single_select_hash_ != 0) {
                const uint64_t collapsed_hash = pending_single_select_hash_;
                const uint64_t down_tick = pending_slow_rename_down_tick_ms_;
                std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
                if (focused_hash_ != 0) {
                    dirty_hashes.push_back(focused_hash_);
                }
                selected_hashes_.clear();
                selected_hashes_.insert(collapsed_hash);
                focused_hash_ = collapsed_hash;
                selection_anchor_hash_ = collapsed_hash;
                left_click_on_already_selected_ = false;
                pending_single_select_hash_ = 0;
                pending_slow_rename_down_tick_ms_ = 0;
                last_selected_click_hash_ = collapsed_hash;
                last_selected_click_tick_ms_ = (down_tick != 0) ? down_tick : ::GetTickCount64();
                dirty_hashes.push_back(collapsed_hash);
                InvalidateItemsByHashes(dirty_hashes);
            }
        }
        event.handled = true;
    } else if (event.button == ui::MouseButton::Right && right_button_down_) {
        right_button_down_ = false;
        const int32_t hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
        const PointI screen_pt = LocalDipToScreenPx(event.local_pos_dip);
        if (hit_idx >= 0) {
            ShowContextMenuForSelectionOrBackground(screen_pt, std::nullopt);
        } else {
            const PointI clicked_cell = ui::LayoutEngine::HitTestGridCellCoord(
                grid_metrics_,
                event.local_pos_dip,
                true);
            ShowContextMenuForSelectionOrBackground(screen_pt, clicked_cell);
        }
        event.handled = true;
    }
}

void DesktopGridView::OnMouseDoubleClick(ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    last_selected_click_hash_ = 0;
    pending_ctrl_deselect_hash_ = 0;
    if (event.button != ui::MouseButton::Left || !view_state_.show_icons) {
        return;
    }

    if (show_item_checkboxes_) {
        const int32_t cb_idx = HitTestItemCheckboxAtLocalPoint(event.local_pos_dip);
        if (cb_idx >= 0) {
            HandleItemCheckboxClick(cb_idx, event);
            event.handled = true;
            return;
        }
    }

    const int32_t hit_idx = HitTestItemAtLocalPoint(event.local_pos_dip);
    if (hit_idx < 0) {
        return;
    }

    const auto& hit_vis = items_[static_cast<size_t>(hit_idx)];
    std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
    if (focused_hash_ != 0) {
        dirty_hashes.push_back(focused_hash_);
    }
    selected_hashes_.clear();
    selected_hashes_.insert(hit_vis.item.id_hash);
    focused_hash_ = hit_vis.item.id_hash;
    dirty_hashes.push_back(hit_vis.item.id_hash);
    InvalidateItemsByHashes(dirty_hashes);

    // Alt + DoubleClick directly opens native Windows Properties dialog
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        ShowPropertiesForSelected();
    } else {
        OpenSelectedItems();
    }
    event.handled = true;
}

void DesktopGridView::OnMouseWheel(ui::MouseEvent& event) {
    // Ctrl + Mouse Wheel dynamically zooms icon size tier
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) &&
        std::abs(event.wheel_delta) > 0.01f) {
        const int32_t dir = (event.wheel_delta > 0.0f) ? 1 : -1;
        if (on_zoom_tier_step_) {
            on_zoom_tier_step_(dir);
        } else if (state_store_ != nullptr && state_store_->StepIconSizeTier(dir)) {
            if (on_view_mutation_) {
                on_view_mutation_();
            }
        }
        event.handled = true;
    }
}

void DesktopGridView::UpdateMarqueeSelection(
    const RectF& marquee_rect_dip,
    ui::MarqueeCombineMode mode) {
    if (!view_state_.show_icons) {
        return;
    }

    std::unordered_set<uint64_t> next_selection;
    if (mode == ui::MarqueeCombineMode::Append || mode == ui::MarqueeCombineMode::Invert) {
        next_selection = marquee_base_selection_;
    }

    uint64_t latest_selected_in_box = 0;
    for (const auto& vis : items_) {
        if (vis.cell_bounds_dip.Intersects(marquee_rect_dip)) {
            const uint64_t h = vis.item.id_hash;
            if (mode == ui::MarqueeCombineMode::Invert) {
                if (next_selection.contains(h)) {
                    next_selection.erase(h);
                } else {
                    next_selection.insert(h);
                    latest_selected_in_box = h;
                }
            } else {
                next_selection.insert(h);
                latest_selected_in_box = h;
            }
        }
    }

    uint64_t next_focus = focused_hash_;
    if (latest_selected_in_box != 0) {
        next_focus = latest_selected_in_box;
    } else if (next_selection.empty()) {
        next_focus = 0;
    } else if (!next_selection.contains(next_focus)) {
        next_focus = *next_selection.begin();
    }

    if (next_selection != selected_hashes_ || next_focus != focused_hash_) {
        std::vector<uint64_t> changed_hashes;
        for (const auto& vis : items_) {
            const uint64_t h = vis.item.id_hash;
            const bool sel_changed = (next_selection.contains(h) != selected_hashes_.contains(h));
            const bool foc_changed = ((h == next_focus) != (h == focused_hash_));
            if (sel_changed || foc_changed) {
                changed_hashes.push_back(h);
            }
        }
        selected_hashes_ = std::move(next_selection);
        focused_hash_ = next_focus;
        for (uint64_t h : changed_hashes) {
            InvalidateItemByHash(h);
        }
    }
}

std::optional<PointI> DesktopGridView::LookupCurrentOrRememberedGridPos(
    const shell_view::ShellNamespaceItem& item) const {
    for (const auto& vis : items_) {
        if (vis.item.id_hash == item.id_hash) {
            return vis.placement.grid_pos;
        }
    }
    if (state_store_ != nullptr) {
        if (const auto remembered = state_store_->GetRememberedGridPos(item, is_portrait_)) {
            return PointI{remembered->first, remembered->second};
        }
    }
    return std::nullopt;
}

std::vector<PointI> DesktopGridView::ComputeRelativeTargetCells(
    std::span<const shell_view::ShellNamespaceItem> moving_items,
    uint64_t anchor_hash,
    PointI anchor_target_cell) const {
    std::vector<PointI> resolved;
    if (moving_items.empty()) {
        return resolved;
    }

    const int32_t cols = (std::max)(1, grid_metrics_.columns);
    const int32_t rows = (std::max)(1, grid_metrics_.rows);

    std::unordered_set<uint64_t> moving_hashes;
    moving_hashes.reserve(moving_items.size());
    for (const auto& item : moving_items) {
        moving_hashes.insert(item.id_hash);
    }

    std::unordered_set<uint64_t> occupied;
    for (const auto& vis : items_) {
        if (!moving_hashes.contains(vis.item.id_hash)) {
            occupied.insert(DesktopStateStore::PackCellCoord(
                vis.placement.grid_pos.x,
                vis.placement.grid_pos.y));
        }
    }

    PointI anchor_old_pos = anchor_target_cell;
    bool found_anchor_old = false;
    if (anchor_hash != 0) {
        for (const auto& item : moving_items) {
            if (item.id_hash == anchor_hash) {
                if (const auto pos = LookupCurrentOrRememberedGridPos(item)) {
                    anchor_old_pos = *pos;
                    found_anchor_old = true;
                }
                break;
            }
        }
    }
    if (!found_anchor_old) {
        if (const auto pos = LookupCurrentOrRememberedGridPos(moving_items.front())) {
            anchor_old_pos = *pos;
        }
    }

    std::vector<PointI> old_positions(moving_items.size(), anchor_old_pos);
    int32_t min_dx = 0;
    int32_t max_dx = 0;
    int32_t min_dy = 0;
    int32_t max_dy = 0;

    for (size_t i = 0; i < moving_items.size(); ++i) {
        if (const auto pos = LookupCurrentOrRememberedGridPos(moving_items[i])) {
            old_positions[i] = *pos;
        }
        const int32_t dx = old_positions[i].x - anchor_old_pos.x;
        const int32_t dy = old_positions[i].y - anchor_old_pos.y;
        if (i == 0) {
            min_dx = max_dx = dx;
            min_dy = max_dy = dy;
        } else {
            min_dx = (std::min)(min_dx, dx);
            max_dx = (std::max)(max_dx, dx);
            min_dy = (std::min)(min_dy, dy);
            max_dy = (std::max)(max_dy, dy);
        }
    }

    // Clamp anchor so the entire multi-item formation stays cohesive when dropped near screen edges
    PointI effective_anchor = anchor_target_cell;
    if (max_dx - min_dx < cols) {
        const int32_t lo_x = -min_dx;
        const int32_t hi_x = (cols - 1) - max_dx;
        if (lo_x <= hi_x) {
            effective_anchor.x = std::clamp(effective_anchor.x, lo_x, hi_x);
        }
    }
    if (max_dy - min_dy < rows) {
        const int32_t lo_y = -min_dy;
        const int32_t hi_y = (rows - 1) - max_dy;
        if (lo_y <= hi_y) {
            effective_anchor.y = std::clamp(effective_anchor.y, lo_y, hi_y);
        }
    }

    resolved.resize(moving_items.size());
    for (size_t i = 0; i < moving_items.size(); ++i) {
        const PointI desired{
            std::clamp(effective_anchor.x + (old_positions[i].x - anchor_old_pos.x), 0, cols - 1),
            std::clamp(effective_anchor.y + (old_positions[i].y - anchor_old_pos.y), 0, rows - 1),
        };
        const PointI final_cell = FindNearestFreeGridSlot(occupied, cols, rows, desired);
        occupied.insert(DesktopStateStore::PackCellCoord(final_cell.x, final_cell.y));
        resolved[i] = final_cell;
    }

    return resolved;
}

void DesktopGridView::RelocateDesktopItemsToAnchorCell(
    std::span<const shell_view::ShellNamespaceItem> moving_items,
    uint64_t anchor_hash,
    PointI anchor_target_cell,
    PointF drop_local_dip) {
    if (moving_items.empty()) {
        return;
    }

    const int32_t cols = (std::max)(1, grid_metrics_.columns);
    const int32_t rows = (std::max)(1, grid_metrics_.rows);
    const int64_t total_slots = static_cast<int64_t>(cols) * static_cast<int64_t>(rows);

    std::unordered_set<uint64_t> moving_hashes;
    moving_hashes.reserve(moving_items.size());
    bool any_virtual_moving = false;
    for (const auto& item : moving_items) {
        moving_hashes.insert(item.id_hash);
        if (IsVirtualShellNodePath(item.full_path)) {
            any_virtual_moving = true;
        }
    }

    std::unordered_set<uint64_t> hashes_already_on_this_monitor;
    std::unordered_map<uint64_t, size_t> stationary_by_cell;
    hashes_already_on_this_monitor.reserve(items_.size());
    stationary_by_cell.reserve(items_.size());
    for (size_t i = 0; i < items_.size(); ++i) {
        const uint64_t hash = items_[i].item.id_hash;
        hashes_already_on_this_monitor.insert(hash);
        if (!moving_hashes.contains(hash)) {
            stationary_by_cell.emplace(
                DesktopStateStore::PackCellCoord(
                    items_[i].placement.grid_pos.x,
                    items_[i].placement.grid_pos.y),
                i);
        }
    }

    std::vector<PointI> old_positions(moving_items.size(), anchor_target_cell);
    for (size_t i = 0; i < moving_items.size(); ++i) {
        if (const auto pos = LookupCurrentOrRememberedGridPos(moving_items[i])) {
            old_positions[i] = *pos;
        }
    }

    const DragHoverResolution resolved_hover = ResolveDragInteraction(
        drop_local_dip,
        {},
        &moving_hashes,
        /*all_desktop_items=*/true,
        any_virtual_moving);

    // Helper: preserve original column-major order when inserting multiple items
    auto build_column_major_order = [&]() -> std::vector<size_t> {
        std::vector<size_t> order(moving_items.size());
        for (size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
        }
        std::stable_sort(
            order.begin(),
            order.end(),
            [&](size_t a, size_t b) noexcept {
                if (old_positions[a].x != old_positions[b].x) {
                    return old_positions[a].x < old_positions[b].x;
                }
                return old_positions[a].y < old_positions[b].y;
            });
        return order;
    };

    std::vector<PointI> target_cells(moving_items.size(), anchor_target_cell);
    std::vector<std::pair<size_t, PointI>> shifted_stationary_items;
    bool used_insert_reorder = false;

    if (view_state_.auto_arrange) {
        // Auto-arrange mode: compact in-queue drag-reordering with no empty gaps
        if (!resolved_hover.insert_target.has_value()) {
            return;
        }
        used_insert_reorder = true;
        const int64_t insert_slot = resolved_hover.insert_target->insert_slot;

        std::vector<std::pair<int64_t, size_t>> stationary_ordered;
        stationary_ordered.reserve(stationary_by_cell.size());
        for (const auto& [packed, item_idx] : stationary_by_cell) {
            (void)packed;
            const int64_t s = CellToLinearSlot(items_[item_idx].placement.grid_pos, rows);
            stationary_ordered.emplace_back(s, item_idx);
        }
        std::stable_sort(
            stationary_ordered.begin(),
            stationary_ordered.end(),
            [](const auto& a, const auto& b) noexcept { return a.first < b.first; });

        const std::vector<size_t> insert_order = build_column_major_order();

        int64_t next_compact_slot = 0;
        size_t stat_cursor = 0;
        while (stat_cursor < stationary_ordered.size() &&
               stationary_ordered[stat_cursor].first < insert_slot) {
            const size_t item_idx = stationary_ordered[stat_cursor].second;
            const PointI new_pos = LinearSlotToCell(next_compact_slot++, rows);
            if (new_pos != items_[item_idx].placement.grid_pos) {
                shifted_stationary_items.emplace_back(item_idx, new_pos);
            }
            ++stat_cursor;
        }

        for (size_t moving_idx : insert_order) {
            target_cells[moving_idx] = LinearSlotToCell(next_compact_slot++, rows);
        }

        while (stat_cursor < stationary_ordered.size()) {
            const size_t item_idx = stationary_ordered[stat_cursor].second;
            const PointI new_pos = LinearSlotToCell(next_compact_slot++, rows);
            if (new_pos != items_[item_idx].placement.grid_pos) {
                shifted_stationary_items.emplace_back(item_idx, new_pos);
            }
            ++stat_cursor;
        }
    } else {
        // Free-grid mode: if dropped on an insertion edge/seam (or an occupied grid cell),
        // insert in column-major order and ripple-shift only the contiguous occupied chain
        // (stopping at the first empty cell so other icon groups remain undisturbed).
        std::optional<DragInsertTarget> insert_target = resolved_hover.insert_target;
        if (!insert_target.has_value() && view_state_.align_to_grid) {
            const uint64_t packed_anchor =
                DesktopStateStore::PackCellCoord(anchor_target_cell.x, anchor_target_cell.y);
            if (stationary_by_cell.contains(packed_anchor)) {
                insert_target = DragInsertTarget{
                    .insert_slot = CellToLinearSlot(anchor_target_cell, rows) + 1,
                    .visual_cell = anchor_target_cell,
                    .after_cell = true,
                };
            }
        }

        if (insert_target.has_value()) {
            used_insert_reorder = true;

            std::unordered_map<int64_t, size_t> slot_to_stationary;
            slot_to_stationary.reserve(stationary_by_cell.size());
            for (const auto& [packed, item_idx] : stationary_by_cell) {
                (void)packed;
                const PointI pos = items_[item_idx].placement.grid_pos;
                slot_to_stationary.emplace(CellToLinearSlot(pos, rows), item_idx);
            }

            const std::vector<size_t> insert_order = build_column_major_order();
            const PointI anchor_visual_cell = insert_target->visual_cell;
            const int64_t anchor_visual_slot = CellToLinearSlot(anchor_visual_cell, rows);

            // When inserting BEFORE an icon whose directly-above cell in the same column is
            // already empty (or was just vacated by the dragged item itself), start at that
            // empty cell above so we avoid leaving a hole or needlessly pushing the icon down.
            int64_t base_insert_slot = insert_target->insert_slot;
            if (!insert_target->after_cell &&
                anchor_visual_cell.y > 0 &&
                base_insert_slot > 0 &&
                !slot_to_stationary.contains(base_insert_slot - 1)) {
                base_insert_slot -= 1;
            }

            const bool start_in_visible_grid = (anchor_visual_slot < total_slots);

            std::unordered_set<int64_t> locked_slots;
            locked_slots.reserve(moving_items.size() + 1u);
            if (insert_target->after_cell) {
                locked_slots.insert(anchor_visual_slot);
            }

            int64_t next_overflow_slot = total_slots;
            for (size_t k = 0; k < insert_order.size(); ++k) {
                const size_t moving_idx = insert_order[k];
                const int64_t offset = static_cast<int64_t>(k);
                int64_t desired_slot = base_insert_slot + offset;

                if (start_in_visible_grid && desired_slot >= total_slots) {
                    const int64_t span_step = offset + (insert_target->after_cell ? 1 : 0);
                    if (span_step < total_slots) {
                        const int64_t wrapped = desired_slot % total_slots;
                        if (!locked_slots.contains(wrapped)) {
                            desired_slot = wrapped;
                        } else {
                            desired_slot = next_overflow_slot++;
                        }
                    } else {
                        desired_slot = next_overflow_slot++;
                    }
                }

                if (!MakeRoomAtSlotWithRippleShift(
                        slot_to_stationary, locked_slots, cols, rows, desired_slot)) {
                    int64_t fallback_slot = (std::max)(total_slots, next_overflow_slot);
                    while (locked_slots.contains(fallback_slot) ||
                           slot_to_stationary.contains(fallback_slot)) {
                        ++fallback_slot;
                    }
                    desired_slot = fallback_slot;
                    next_overflow_slot = fallback_slot + 1;
                }

                locked_slots.insert(desired_slot);
                target_cells[moving_idx] = LinearSlotToCell(desired_slot, rows);
            }

            shifted_stationary_items.reserve(slot_to_stationary.size());
            for (const auto& [final_slot, item_idx] : slot_to_stationary) {
                const PointI new_pos = LinearSlotToCell(final_slot, rows);
                if (new_pos != items_[item_idx].placement.grid_pos) {
                    shifted_stationary_items.emplace_back(item_idx, new_pos);
                }
            }
        } else {
            target_cells = ComputeRelativeTargetCells(
                moving_items,
                anchor_hash,
                anchor_target_cell);
        }
    }

    PointF anchor_free_offset{0.0f, 0.0f};
    if (!view_state_.align_to_grid && !view_state_.auto_arrange && !used_insert_reorder) {
        for (size_t i = 0; i < moving_items.size(); ++i) {
            if (moving_items[i].id_hash == anchor_hash || (anchor_hash == 0 && i == 0)) {
                const RectF cell_rc = ui::LayoutEngine::GetGridCellRect(
                    grid_metrics_,
                    target_cells[i].x,
                    target_cells[i].y);
                anchor_free_offset = PointF{
                    (drop_local_dip.x - drag_item_grab_offset_dip_.x) - cell_rc.left,
                    (drop_local_dip.y - drag_item_grab_offset_dip_.y) - cell_rc.top,
                };
                break;
            }
        }
    }

    std::vector<shell_view::DesktopGridCoordDelta> undo_deltas;
    undo_deltas.reserve(moving_items.size() + shifted_stationary_items.size());

    // Commit shifted stationary items first
    for (const auto& [item_idx, final_cell] : shifted_stationary_items) {
        auto& vis = items_[item_idx];
        const PointI old_pos = vis.placement.grid_pos;

        if (state_store_ != nullptr) {
            state_store_->SetItemGridPosition(
                vis.item,
                monitor_id_,
                final_cell,
                is_portrait_,
                PointF{0.0f, 0.0f});
        }

        vis.placement.grid_pos = final_cell;
        vis.placement.free_offset_dip = PointF{0.0f, 0.0f};

        undo_deltas.push_back(shell_view::DesktopGridCoordDelta{
            .item_id_hash = vis.item.id_hash,
            .item_path = vis.item.full_path,
            .old_col = old_pos.x,
            .old_row = old_pos.y,
            .new_col = final_cell.x,
            .new_row = final_cell.y,
        });
    }

    // Commit moving items
    const bool free_placement_mode =
        (!view_state_.align_to_grid && !view_state_.auto_arrange && !used_insert_reorder);
    for (size_t i = 0; i < moving_items.size() && i < target_cells.size(); ++i) {
        const auto& item = moving_items[i];
        const PointI old_pos = old_positions[i];
        const PointI final_cell = target_cells[i];

        PointF item_free_offset{0.0f, 0.0f};
        if (free_placement_mode) {
            const RectF cell_rc = ui::LayoutEngine::GetGridCellRect(
                grid_metrics_,
                final_cell.x,
                final_cell.y);
            const RectF clamped_rc = ClampFreeCellRectToWorkAreaDip(
                cell_rc.Offset(anchor_free_offset.x, anchor_free_offset.y));
            item_free_offset = PointF{
                clamped_rc.left - cell_rc.left,
                clamped_rc.top - cell_rc.top,
            };
        }

        if (state_store_ != nullptr) {
            state_store_->SetItemGridPosition(
                item,
                monitor_id_,
                final_cell,
                is_portrait_,
                item_free_offset);
        }

        // Update local visual placement immediately so standalone/headless views stay in sync
        for (auto& vis : items_) {
            if (vis.item.id_hash == item.id_hash) {
                vis.placement.grid_pos = final_cell;
                vis.placement.free_offset_dip = item_free_offset;
                break;
            }
        }

        const bool moved_across_monitors = !hashes_already_on_this_monitor.contains(item.id_hash);
        if (old_pos != final_cell || moved_across_monitors) {
            undo_deltas.push_back(shell_view::DesktopGridCoordDelta{
                .item_id_hash = item.id_hash,
                .item_path = item.full_path,
                .old_col = old_pos.x,
                .old_row = old_pos.y,
                .new_col = final_cell.x,
                .new_row = final_cell.y,
            });
        }
    }

    RefreshCellGeometry();

    if (!undo_deltas.empty() && ctx_.fileOpEngine != nullptr) {
        ctx_.fileOpEngine->PushDesktopLayoutUndo(std::move(undo_deltas));
    }
    if (on_view_mutation_) {
        on_view_mutation_();
    }
}

void DesktopGridView::StartOutboundDragDrop() {
    if (selected_hashes_.empty()) {
        return;
    }

    // Place the grabbed anchor item FIRST in CF_HDROP so lead ghost preview & relative anchor match the cursor!
    std::vector<const DesktopCellVisualItem*> ordered_items;
    ordered_items.reserve(selected_hashes_.size());
    const DesktopCellVisualItem* anchor_vis = nullptr;
    for (const auto& vis : items_) {
        if (selected_hashes_.contains(vis.item.id_hash)) {
            if (vis.item.id_hash == drag_anchor_hash_) {
                anchor_vis = &vis;
            } else {
                ordered_items.push_back(&vis);
            }
        }
    }
    std::sort(
        ordered_items.begin(),
        ordered_items.end(),
        [](const DesktopCellVisualItem* a, const DesktopCellVisualItem* b) noexcept {
            if (a->placement.grid_pos.x != b->placement.grid_pos.x) {
                return a->placement.grid_pos.x < b->placement.grid_pos.x;
            }
            return a->placement.grid_pos.y < b->placement.grid_pos.y;
        });

    std::vector<std::wstring> drag_paths;
    drag_paths.reserve(ordered_items.size() + (anchor_vis != nullptr ? 1u : 0u));
    if (anchor_vis != nullptr) {
        drag_paths.push_back(anchor_vis->item.full_path);
    }
    for (const auto* vis : ordered_items) {
        drag_paths.push_back(vis->item.full_path);
    }
    if (drag_paths.empty()) {
        return;
    }

    bool any_virtual_selected = false;
    for (const auto& p : drag_paths) {
        if (IsVirtualShellNodePath(p)) {
            any_virtual_selected = true;
            break;
        }
    }
    const DWORD allowed_effects = any_virtual_selected
        ? (DROPEFFECT_MOVE | DROPEFFECT_LINK)
        : (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK);

    (void)shell_view::OleDragDropEngine::PerformFileDragDrop(drag_paths, allowed_effects);

    ClearDragVisualState(false);
    Invalidate();
}

shell_view::WindowDropTargetCallbacks DesktopGridView::BuildDropTargetCallbacks() {
    shell_view::WindowDropTargetCallbacks cbs{};

    auto classify_dragged_files = [this](std::span<const std::wstring> dragged_files) {
        struct DraggedFileClassification {
            bool any_virtual = false;
            bool all_desktop = false;
        };
        DraggedFileClassification info{};
        info.all_desktop = !dragged_files.empty();
        for (const auto& p : dragged_files) {
            if (IsVirtualShellNodePath(p)) {
                info.any_virtual = true;
            }
            if (info.all_desktop) {
                bool matched = false;
                for (const auto& vis : items_) {
                    if (_wcsicmp(vis.item.full_path.c_str(), p.c_str()) == 0) {
                        matched = true;
                        break;
                    }
                }
                if (!matched && ctx_.desktopModel != nullptr &&
                    ctx_.desktopModel->FindItemByPath(p).has_value()) {
                    matched = true;
                }
                if (!matched) {
                    info.all_desktop = false;
                }
            }
        }
        return info;
    };

    cbs.on_hit_test = [this, classify_dragged_files](
                          PointI screen_pt,
                          std::span<const std::wstring> dragged_files) -> shell_view::DropTargetHitResult {
        shell_view::DropTargetHitResult res{};
        const PointF local_dip = ScreenPxToLocalDip(screen_pt);
        const auto cls = classify_dragged_files(dragged_files);

        const DragHoverResolution resolved = ResolveDragInteraction(
            local_dip,
            dragged_files,
            nullptr,
            cls.all_desktop,
            cls.any_virtual);

        if (resolved.drop_into_item_idx >= 0) {
            res.kind = resolved.drop_into_kind;
            res.target_path = resolved.drop_into_target_path;
            res.target_display_name = resolved.drop_into_display_name;
            return res;
        }
        if (resolved.blocked_virtual_target) {
            res.kind = shell_view::DropEntityKind::None;
            return res;
        }

        res.kind = shell_view::DropEntityKind::FolderOrBlankBackground;
        res.is_desktop_in_place_rearrange = cls.all_desktop;
        res.target_display_name = TrZhEn(L"桌面", L"Desktop");
        if (ctx_.desktopModel != nullptr) {
            res.target_path = ctx_.desktopModel->GetPersonalDesktopPath().wstring();
        }
        return res;
    };

    auto update_drag_visual = [this, classify_dragged_files](
                                  PointI screen_pt,
                                  std::span<const std::wstring> dragged_files,
                                  const shell_view::DropTargetHitResult& hit,
                                  bool is_enter) {
        const PointF local_dip = ScreenPxToLocalDip(screen_pt);
        drag_cursor_local_dip_ = local_dip;

        // OS CLSID_DragDropHelper renders the cursor-following thumbnail & DROPDESCRIPTION pill;
        // draw only container icon highlight OR a minimal 2px insertion line (no grid overlay).
        if (is_enter || drag_lead_item_hash_ == 0) {
            drag_file_count_ = 0;
            drag_lead_item_hash_ = 0;
            drag_lead_label_.clear();
            if (!dragged_files.empty() && ctx_.desktopModel != nullptr) {
                if (auto found = ctx_.desktopModel->FindItemByPath(dragged_files.front())) {
                    drag_lead_item_hash_ = found->id_hash;
                }
            }
        }

        const auto cls = classify_dragged_files(dragged_files);
        const DragHoverResolution resolved = ResolveDragInteraction(
            local_dip,
            dragged_files,
            nullptr,
            cls.all_desktop,
            cls.any_virtual);

        uint64_t new_highlight = 0;
        std::optional<DragInsertTarget> new_insert_target;

        if ((hit.kind == shell_view::DropEntityKind::SubFolderItem ||
             hit.kind == shell_view::DropEntityKind::ExecutableOrShortcutItem ||
             hit.kind == shell_view::DropEntityKind::RecycleBinItem) &&
            resolved.drop_into_item_idx >= 0) {
            new_highlight = items_[static_cast<size_t>(resolved.drop_into_item_idx)].item.id_hash;
        } else if (hit.kind == shell_view::DropEntityKind::FolderOrBlankBackground) {
            new_insert_target = resolved.insert_target;
        }

        if (new_highlight != drop_highlight_hash_ ||
            new_insert_target != drag_insert_target_ ||
            drag_snap_cell_.has_value() ||
            !drag_snap_cells_.empty()) {
            const uint64_t old_highlight = drop_highlight_hash_;
            const std::optional<DragInsertTarget> old_insert = drag_insert_target_;
            drop_highlight_hash_ = new_highlight;
            drag_insert_target_ = new_insert_target;
            drag_snap_cell_.reset();
            drag_snap_cells_.clear();

            if (old_highlight != 0 && old_highlight != new_highlight) {
                InvalidateItemByHash(old_highlight);
            }
            if (new_highlight != 0 && new_highlight != old_highlight) {
                InvalidateItemByHash(new_highlight);
            }
            if (old_insert != new_insert_target) {
                if (old_insert.has_value()) {
                    const RectF old_rc = ComputeDragInsertIndicatorRectDip(*old_insert).Inflate(3.0f, 3.0f);
                    if (!old_rc.IsEmpty()) {
                        InvalidateLocalRect(old_rc);
                    }
                }
                if (new_insert_target.has_value()) {
                    const RectF new_rc = ComputeDragInsertIndicatorRectDip(*new_insert_target).Inflate(3.0f, 3.0f);
                    if (!new_rc.IsEmpty()) {
                        InvalidateLocalRect(new_rc);
                    }
                }
            }
            if (hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE && !in_paint_pass_) {
                ::UpdateWindow(hwnd_);
            }
        }
    };

    cbs.on_drag_enter = [update_drag_visual](
                            PointI screen_pt,
                            std::span<const std::wstring> dragged_files,
                            const shell_view::DropTargetHitResult& hit) {
        update_drag_visual(screen_pt, dragged_files, hit, true);
    };
    cbs.on_drag_over = [update_drag_visual](
                           PointI screen_pt,
                           std::span<const std::wstring> dragged_files,
                           const shell_view::DropTargetHitResult& hit) {
        update_drag_visual(screen_pt, dragged_files, hit, false);
    };

    cbs.on_drag_leave = [this]() {
        const bool had_visual =
            drop_highlight_hash_ != 0 || drag_insert_target_.has_value() ||
            drag_snap_cell_.has_value() || !drag_snap_cells_.empty() || drag_file_count_ > 0;
        ClearDragVisualState(had_visual);
        if (had_visual && hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE && !in_paint_pass_) {
            ::UpdateWindow(hwnd_);
        }
    };

    cbs.on_custom_drop = [this](
                             PointI screen_pt,
                             std::span<const std::wstring> dropped_files,
                             const shell_view::DropTargetHitResult& hit,
                             DWORD key_state,
                             DWORD* inout_effect) -> bool {
        const uint64_t lead_hash_snapshot = drag_lead_item_hash_;
        ClearDragVisualState(false);
        Invalidate();

        if (hit.kind != shell_view::DropEntityKind::FolderOrBlankBackground ||
            dropped_files.empty()) {
            return false; // Let OleDragDropEngine handle Folder / Exe / RecycleBin delivery
        }

        const PointF drop_local_dip = ScreenPxToLocalDip(screen_pt);
        const PointI anchor_cell = ui::LayoutEngine::HitTestGridCellCoord(
            grid_metrics_,
            drop_local_dip,
            true);

        bool any_virtual_dropped = false;
        for (const auto& p : dropped_files) {
            if (IsVirtualShellNodePath(p)) {
                any_virtual_dropped = true;
                break;
            }
        }

        // Check if all dropped files are already items in the Desktop namespace (internal grid move)
        const bool ctrl = (key_state & MK_CONTROL) != 0;
        const bool shift = (key_state & MK_SHIFT) != 0;
        const bool alt = (key_state & MK_ALT) != 0;
        const bool is_link_drop = (inout_effect != nullptr && (*inout_effect & DROPEFFECT_LINK) != 0);
        const bool force_copy_or_link =
            is_link_drop || (!any_virtual_dropped && ((ctrl && !shift) || alt || (ctrl && shift)));
        bool all_are_desktop_items = !force_copy_or_link;
        std::vector<shell_view::ShellNamespaceItem> matched_desktop_items;
        matched_desktop_items.reserve(dropped_files.size());

        if (all_are_desktop_items) {
            for (const auto& path : dropped_files) {
                bool found_match = false;
                for (const auto& vis : items_) {
                    if (_wcsicmp(vis.item.full_path.c_str(), path.c_str()) == 0) {
                        matched_desktop_items.push_back(vis.item);
                        found_match = true;
                        break;
                    }
                }
                if (!found_match && ctx_.desktopModel != nullptr) {
                    if (auto found = ctx_.desktopModel->FindItemByPath(path)) {
                        matched_desktop_items.push_back(std::move(*found));
                        found_match = true;
                    }
                }
                if (!found_match) {
                    all_are_desktop_items = false;
                    break;
                }
            }
        }

        if (all_are_desktop_items && !matched_desktop_items.empty()) {
            const uint64_t anchor_hash = (lead_hash_snapshot != 0)
                ? lead_hash_snapshot
                : ((drag_anchor_hash_ != 0) ? drag_anchor_hash_ : matched_desktop_items.front().id_hash);
            RelocateDesktopItemsToAnchorCell(
                matched_desktop_items,
                anchor_hash,
                anchor_cell,
                drop_local_dip);

            if (inout_effect != nullptr) {
                *inout_effect = DROPEFFECT_MOVE;
            }
            return true;
        }

        if (any_virtual_dropped && !is_link_drop) {
            if (inout_effect != nullptr) {
                *inout_effect = DROPEFFECT_NONE;
            }
            return true;
        }

        // External file (or Ctrl+drag copy) dropped onto desktop: honor exact insertion target
        // (both in auto-arrange and free-grid modes) so newly arriving files land at the bar.
        if (state_store_ != nullptr) {
            PointI hint_cell = anchor_cell;
            bool shift_if_occupied = false;

            const int32_t cols = (std::max)(1, grid_metrics_.columns);
            const int32_t rows = (std::max)(1, grid_metrics_.rows);
            const int64_t total_slots = static_cast<int64_t>(cols) * static_cast<int64_t>(rows);

            const DragHoverResolution resolved_ext = ResolveDragInteraction(
                drop_local_dip,
                dropped_files,
                nullptr,
                /*all_desktop_items=*/false,
                any_virtual_dropped);

            std::optional<DragInsertTarget> ext_insert = resolved_ext.insert_target;
            if (!ext_insert.has_value() && !view_state_.auto_arrange && view_state_.align_to_grid) {
                for (const auto& vis : items_) {
                    if (vis.placement.grid_pos == anchor_cell) {
                        ext_insert = DragInsertTarget{
                            .insert_slot = CellToLinearSlot(anchor_cell, rows) + 1,
                            .visual_cell = anchor_cell,
                            .after_cell = true,
                        };
                        break;
                    }
                }
            }

            if (ext_insert.has_value()) {
                int64_t target_slot = ext_insert->insert_slot;
                if (!view_state_.auto_arrange &&
                    !ext_insert->after_cell &&
                    ext_insert->visual_cell.y > 0 &&
                    target_slot > 0) {
                    const PointI above_cell = LinearSlotToCell(target_slot - 1, rows);
                    bool above_occupied = false;
                    for (const auto& vis : items_) {
                        if (vis.placement.grid_pos == above_cell) {
                            above_occupied = true;
                            break;
                        }
                    }
                    if (!above_occupied) {
                        target_slot -= 1;
                    }
                }
                if (!view_state_.auto_arrange &&
                    target_slot >= total_slots &&
                    CellToLinearSlot(ext_insert->visual_cell, rows) < total_slots) {
                    target_slot = 0;
                }
                hint_cell = LinearSlotToCell(target_slot, rows);
                shift_if_occupied = true;
            }

            state_store_->SetNextNewItemPlacementHint(
                monitor_id_, hint_cell, is_portrait_, shift_if_occupied);
        }
        return false; // Let OleDragDropEngine execute the file Copy/Move into PersonalDesktopPath
    };

    return cbs;
}

void DesktopGridView::OnKeyDown(ui::KeyEvent& event) {
    CancelSlowRenameTimer();
    if (rename_controller_ != nullptr && rename_controller_->IsRenaming()) {
        if (rename_controller_->HandleKeyDown(event)) {
            return;
        }
    }

    const bool has_ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    const bool has_alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);

    switch (event.virtual_key) {
        case VK_F2:
            if (!has_ctrl && !has_alt && BeginInlineRenameForSelected()) {
                event.handled = true;
            }
            return;

        case VK_F5:
            RefreshDesktopAndIconsAsync();
            event.handled = true;
            return;

        case VK_RETURN:
            if (has_alt) {
                ShowPropertiesForSelected();
            } else {
                OpenSelectedItems();
            }
            event.handled = true;
            return;

        case VK_DELETE:
            DeleteSelectedItems(has_shift);
            event.handled = true;
            return;

        case VK_APPS:
            (void)HandleContextMenuMessage(PointI{0, 0}, true);
            event.handled = true;
            return;

        case VK_F10:
            if (has_shift) {
                (void)HandleContextMenuMessage(PointI{0, 0}, true);
                event.handled = true;
            }
            return;

        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
            NavigateFocusByArrow(event.virtual_key, has_shift);
            event.handled = true;
            return;

        case VK_HOME:
            NavigateFocusHomeOrEnd(false, has_shift);
            event.handled = true;
            return;

        case VK_END:
            NavigateFocusHomeOrEnd(true, has_shift);
            event.handled = true;
            return;

        case VK_ESCAPE:
            ClearSelection();
            event.handled = true;
            return;

        case VK_SPACE:
            if (!has_alt && !items_.empty()) {
                uint64_t target_hash = focused_hash_;
                if (target_hash == 0) {
                    target_hash = items_.front().item.id_hash;
                }
                bool found = false;
                for (const auto& vis : items_) {
                    if (vis.item.id_hash == target_hash) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    target_hash = items_.front().item.id_hash;
                }
                if (selected_hashes_.contains(target_hash)) {
                    selected_hashes_.erase(target_hash);
                } else {
                    selected_hashes_.insert(target_hash);
                }
                focused_hash_ = target_hash;
                selection_anchor_hash_ = target_hash;
                InvalidateItemByHash(target_hash);
                event.handled = true;
            }
            return;

        default:
            break;
    }

    if (has_ctrl && !has_alt) {
        switch (event.virtual_key) {
            case 'A':
                SelectAll();
                event.handled = true;
                return;
            case 'C':
                if (has_shift) {
                    const auto paths = GetSelectedPaths();
                    if (!paths.empty()) {
                        (void)shell_view::FileOperationEngine::CopyQuotedPathsToClipboard(paths, hwnd_);
                    }
                } else {
                    CopyOrCutSelectedToClipboard(false);
                }
                event.handled = true;
                return;
            case 'X':
                CopyOrCutSelectedToClipboard(true);
                event.handled = true;
                return;
            case 'V':
                PasteFromClipboardAt(std::nullopt);
                event.handled = true;
                return;
            case 'Z':
                if (!has_shift && ctx_.fileOpEngine != nullptr) {
                    ctx_.fileOpEngine->UndoLastAsync(hwnd_);
                    event.handled = true;
                }
                return;
            case 'Y':
                if (!has_shift && ctx_.fileOpEngine != nullptr) {
                    ctx_.fileOpEngine->RedoLastAsync(hwnd_);
                    event.handled = true;
                }
                return;
            case 'N':
                if (has_shift) {
                    CreateNewFolderOnDesktop(std::nullopt);
                    event.handled = true;
                }
                return;
            default:
                break;
        }
    }
}

void DesktopGridView::OnChar(ui::CharEvent& event) {
    if (rename_controller_ != nullptr && rename_controller_->IsRenaming()) {
        return;
    }
    if (ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt)) {
        return;
    }
    if (event.ch <= 0x20) {
        return;
    }

    PerformTypeAheadMatch(event.ch);
    event.handled = true;
}

void DesktopGridView::NavigateFocusByArrow(uint32_t virtual_key, bool extend_selection) {
    if (!view_state_.show_icons || items_.empty()) {
        return;
    }

    int32_t cur_idx = -1;
    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].item.id_hash == focused_hash_) {
            cur_idx = static_cast<int32_t>(i);
            break;
        }
    }

    if (cur_idx < 0) {
        std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
        const uint64_t first_hash = items_.front().item.id_hash;
        focused_hash_ = first_hash;
        selection_anchor_hash_ = first_hash;
        selected_hashes_.clear();
        selected_hashes_.insert(first_hash);
        dirty_hashes.push_back(first_hash);
        InvalidateItemsByHashes(dirty_hashes);
        return;
    }

    const PointI cur_pos = items_[static_cast<size_t>(cur_idx)].placement.grid_pos;
    int32_t best_idx = -1;
    int64_t best_score = (std::numeric_limits<int64_t>::max)();

    // Spatial nearest-neighbor search in the 2D grid (handles both dense and sparse layouts)
    for (size_t i = 0; i < items_.size(); ++i) {
        if (static_cast<int32_t>(i) == cur_idx) {
            continue;
        }
        const PointI cand = items_[i].placement.grid_pos;
        const int32_t dcol = cand.x - cur_pos.x;
        const int32_t drow = cand.y - cur_pos.y;

        int32_t primary_dist = 0;
        int32_t secondary_dist = 0;
        switch (virtual_key) {
            case VK_LEFT:
                if (dcol >= 0) continue;
                primary_dist = -dcol;
                secondary_dist = std::abs(drow);
                break;
            case VK_RIGHT:
                if (dcol <= 0) continue;
                primary_dist = dcol;
                secondary_dist = std::abs(drow);
                break;
            case VK_UP:
                if (drow >= 0) continue;
                primary_dist = -drow;
                secondary_dist = std::abs(dcol);
                break;
            case VK_DOWN:
                if (drow <= 0) continue;
                primary_dist = drow;
                secondary_dist = std::abs(dcol);
                break;
            default:
                continue;
        }

        // Strongly prefer items in the same row/column (secondary_dist == 0)
        const int64_t score =
            static_cast<int64_t>(secondary_dist) * 1000LL +
            static_cast<int64_t>(primary_dist);
        if (score < best_score) {
            best_score = score;
            best_idx = static_cast<int32_t>(i);
        }
    }

    if (best_idx < 0) {
        return;
    }

    const uint64_t next_hash = items_[static_cast<size_t>(best_idx)].item.id_hash;
    std::vector<uint64_t> dirty_hashes;
    if (focused_hash_ != 0) {
        dirty_hashes.push_back(focused_hash_);
    }
    focused_hash_ = next_hash;
    if (!extend_selection) {
        dirty_hashes.insert(dirty_hashes.end(), selected_hashes_.begin(), selected_hashes_.end());
        selected_hashes_.clear();
        selection_anchor_hash_ = next_hash;
    }
    selected_hashes_.insert(next_hash);
    dirty_hashes.push_back(next_hash);
    InvalidateItemsByHashes(dirty_hashes);
}

void DesktopGridView::NavigateFocusHomeOrEnd(bool to_end, bool extend_selection) {
    if (!view_state_.show_icons || items_.empty()) {
        return;
    }

    // Find top-left-most (Home) or bottom-right-most (End) item in column-major order
    size_t target_idx = 0;
    for (size_t i = 1; i < items_.size(); ++i) {
        const PointI a = items_[i].placement.grid_pos;
        const PointI b = items_[target_idx].placement.grid_pos;
        const bool comes_before = (a.x < b.x) || (a.x == b.x && a.y < b.y);
        if (to_end ? !comes_before : comes_before) {
            target_idx = i;
        }
    }

    const uint64_t target_hash = items_[target_idx].item.id_hash;
    std::vector<uint64_t> dirty_hashes;
    if (focused_hash_ != 0) {
        dirty_hashes.push_back(focused_hash_);
    }
    focused_hash_ = target_hash;
    if (!extend_selection) {
        dirty_hashes.insert(dirty_hashes.end(), selected_hashes_.begin(), selected_hashes_.end());
        selected_hashes_.clear();
        selection_anchor_hash_ = target_hash;
    }
    selected_hashes_.insert(target_hash);
    dirty_hashes.push_back(target_hash);
    InvalidateItemsByHashes(dirty_hashes);
}

void DesktopGridView::PerformTypeAheadMatch(wchar_t ch) {
    if (!view_state_.show_icons || items_.empty()) {
        return;
    }

    const uint64_t now_tick = ::GetTickCount64();
    if (now_tick - last_type_ahead_tick_ms_ > kTypeAheadResetTimeoutMs) {
        type_ahead_buffer_.clear();
    }
    last_type_ahead_tick_ms_ = now_tick;
    type_ahead_buffer_.push_back(ch);

    // If user repeatedly presses the same single letter (e.g. "c", "c"), cycle through matches!
    const bool is_repeating_single_char =
        type_ahead_buffer_.size() >= 2 &&
        std::all_of(
            type_ahead_buffer_.begin(),
            type_ahead_buffer_.end(),
            [first = type_ahead_buffer_.front()](wchar_t c) {
                return std::towlower(c) == std::towlower(first);
            });

    const std::wstring_view query = is_repeating_single_char
        ? std::wstring_view{type_ahead_buffer_}.substr(0, 1)
        : std::wstring_view{type_ahead_buffer_};

    size_t start_idx = 0;
    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].item.id_hash == focused_hash_) {
            start_idx = is_repeating_single_char ? ((i + 1) % items_.size()) : i;
            break;
        }
    }

    auto try_match = [&](bool prefix_only) -> int32_t {
        for (size_t step = 0; step < items_.size(); ++step) {
            const size_t idx = (start_idx + step) % items_.size();
            const std::wstring_view name = items_[idx].item.display_name;
            const bool matched = prefix_only
                ? core::PinyinMatcher::MatchInitialsPrefix(name, query)
                : core::PinyinMatcher::MatchInitials(name, query);
            if (matched) {
                return static_cast<int32_t>(idx);
            }
        }
        return -1;
    };

    int32_t matched_idx = try_match(true);
    if (matched_idx < 0) {
        matched_idx = try_match(false);
    }

    if (matched_idx >= 0) {
        std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
        if (focused_hash_ != 0) {
            dirty_hashes.push_back(focused_hash_);
        }
        const uint64_t hash = items_[static_cast<size_t>(matched_idx)].item.id_hash;
        selected_hashes_.clear();
        selected_hashes_.insert(hash);
        focused_hash_ = hash;
        selection_anchor_hash_ = hash;
        dirty_hashes.push_back(hash);
        InvalidateItemsByHashes(dirty_hashes);
    }
}

void DesktopGridView::OpenSelectedItems() {
    if (ctx_.desktopModel == nullptr) {
        return;
    }
    const auto selected = GetSelectedVisualItems();
    for (const auto* vis : selected) {
        (void)ctx_.desktopModel->OpenItem(vis->item, false);
    }
}

void DesktopGridView::DeleteSelectedItems(bool permanent) {
    if (ctx_.fileOpEngine == nullptr || state_store_ == nullptr) {
        return;
    }

    std::vector<std::wstring> paths_to_delete;
    std::vector<std::optional<std::pair<int32_t, int32_t>>> saved_coords;

    for (const auto* vis : GetSelectedVisualItems()) {
        // Strictly shield Recycle Bin and system virtual nodes from Delete
        if (vis->item.is_virtual_node) {
            continue;
        }
        paths_to_delete.push_back(vis->item.full_path);
        saved_coords.push_back(std::make_pair(vis->placement.grid_pos.x, vis->placement.grid_pos.y));
    }

    if (paths_to_delete.empty()) {
        return;
    }

    ctx_.fileOpEngine->DeleteItemsAsync(
        std::move(paths_to_delete),
        permanent,
        hwnd_,
        nullptr,
        true,
        std::move(saved_coords));
}

void DesktopGridView::ShowPropertiesForSelected() {
    if (ctx_.fileOpEngine == nullptr) {
        return;
    }
    auto paths = GetSelectedPaths();
    if (!paths.empty()) {
        ctx_.fileOpEngine->ShowNativePropertiesDialogAsync(std::move(paths), hwnd_);
    }
}

void DesktopGridView::CopyOrCutSelectedToClipboard(bool is_cut) {
    if (ctx_.fileOpEngine == nullptr) {
        return;
    }
    std::vector<std::wstring> physical_paths;
    for (const auto* vis : GetSelectedVisualItems()) {
        if (!vis->item.is_virtual_node) {
            physical_paths.push_back(vis->item.full_path);
        }
    }
    if (!physical_paths.empty()) {
        (void)ctx_.fileOpEngine->WriteFilesToClipboard(physical_paths, is_cut, hwnd_);
        Invalidate();
    }
}

void DesktopGridView::PasteFromClipboardAt(std::optional<PointI> target_grid_cell) {
    if (ctx_.fileOpEngine == nullptr || ctx_.desktopModel == nullptr) {
        return;
    }
    if (target_grid_cell.has_value() && state_store_ != nullptr) {
        state_store_->SetNextNewItemPlacementHint(monitor_id_, *target_grid_cell, is_portrait_);
    }
    (void)ctx_.fileOpEngine->PasteFilesFromClipboardAsync(
        ctx_.desktopModel->GetPersonalDesktopPath().wstring(),
        hwnd_);
}

void DesktopGridView::CreateNewFolderOnDesktop(std::optional<PointI> target_grid_cell) {
    if (ctx_.fileOpEngine == nullptr || ctx_.desktopModel == nullptr) {
        return;
    }
    if (target_grid_cell.has_value() && state_store_ != nullptr) {
        state_store_->SetNextNewItemPlacementHint(monitor_id_, *target_grid_cell, is_portrait_);
    }

    const std::wstring default_folder_name(TrZhEn(L"新建文件夹", L"New folder"));

    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    ctx_.fileOpEngine->CreateNewItemAsync(
        ctx_.desktopModel->GetPersonalDesktopPath().wstring(),
        default_folder_name,
        true,
        hwnd_,
        [weak_self](const Result<shell_view::FileOperationOutcome>& res) {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<DesktopGridView*>(locked.get());
                if (res.IsOk() && !res.Value().created_or_affected_paths.empty()) {
                    self->pending_rename_created_path_ = res.Value().created_or_affected_paths.front();
                    if (self->ctx_.desktopModel != nullptr) {
                        self->ctx_.desktopModel->RequestRefreshAsync();
                    }
                }
            }
        });
}

std::optional<shell_view::InlineRenameTarget> DesktopGridView::BuildRenameTarget(
    const DesktopCellVisualItem& vis) const {
    if (vis.item.is_virtual_node) {
        return std::nullopt;
    }

    constexpr float kMinEditHeightDip = 22.0f;
    constexpr float kMaxEditHeightDip = 118.0f;
    constexpr float kBottomMarginDip = 4.0f;

    const float icon_size_dip = shell_view::GetIconTierBaseDip(view_state_.icon_size_tier);
    const float label_top_dip =
        vis.cell_bounds_dip.top + kDesktopCellTopPadDip + icon_size_dip + kDesktopCellIconTextGapDip;
    const RectF effective_wa = ComputeEffectiveWorkAreaLocalDip();
    const RectF clamp_area = !effective_wa.IsEmpty() ? effective_wa : GetLocalBounds();

    float edit_left_dip = vis.cell_bounds_dip.left;
    float edit_w_dip = vis.cell_bounds_dip.Width();
    float edit_top_dip = label_top_dip - 3.0f;
    if (!clamp_area.IsEmpty()) {
        edit_w_dip = (std::min)(edit_w_dip, (std::max)(24.0f, clamp_area.Width()));
        const float max_left = (std::max)(clamp_area.left, clamp_area.right - edit_w_dip);
        edit_left_dip = std::clamp(edit_left_dip, clamp_area.left, max_left);

        const float max_top =
            (std::max)(clamp_area.top, clamp_area.bottom - kMinEditHeightDip - kBottomMarginDip);
        edit_top_dip = std::clamp(edit_top_dip, clamp_area.top, max_top);
    }

    const RectF edit_rect{
        edit_left_dip,
        edit_top_dip,
        edit_left_dip + edit_w_dip,
        edit_top_dip + kMinEditHeightDip,
    };

    const float bottom_limit_dip = clamp_area.bottom;
    const float avail_h_dip = (bottom_limit_dip > edit_top_dip + kBottomMarginDip)
        ? (bottom_limit_dip - edit_top_dip - kBottomMarginDip)
        : kMinEditHeightDip;

    return shell_view::InlineRenameTarget{
        .full_path_or_id = vis.item.full_path,
        .raw_file_name = vis.item.raw_name,
        .edit_bounds_dip = edit_rect,
        .max_edit_height_dip = std::clamp(avail_h_dip, kMinEditHeightDip, kMaxEditHeightDip),
        .is_directory = (vis.item.kind == shell_view::ShellItemKind::Directory),
        .is_pinned_item_only = false,
        .multiline_icon_mode = true,
    };
}

std::optional<shell_view::InlineRenameTarget> DesktopGridView::ResolveAdjacentRenameTarget(
    const std::wstring& current_path,
    int32_t direction_delta) const {
    std::vector<size_t> renamable_indices;
    renamable_indices.reserve(items_.size());
    int32_t current_pos = -1;

    for (size_t i = 0; i < items_.size(); ++i) {
        if (items_[i].item.is_virtual_node) {
            continue;
        }
        if (_wcsicmp(items_[i].item.full_path.c_str(), current_path.c_str()) == 0) {
            current_pos = static_cast<int32_t>(renamable_indices.size());
        }
        renamable_indices.push_back(i);
    }

    if (renamable_indices.empty() || current_pos < 0) {
        return std::nullopt;
    }

    const int32_t count = static_cast<int32_t>(renamable_indices.size());
    const int32_t next_pos = ((current_pos + direction_delta) % count + count) % count;
    return BuildRenameTarget(items_[renamable_indices[static_cast<size_t>(next_pos)]]);
}

bool DesktopGridView::BeginInlineRenameForPath(std::wstring_view target_path) {
    if (rename_controller_ == nullptr || !view_state_.show_icons) {
        return false;
    }

    for (const auto& vis : items_) {
        if (vis.item.full_path.size() == target_path.size() &&
            ::CompareStringOrdinal(
                vis.item.full_path.data(),
                static_cast<int>(vis.item.full_path.size()),
                target_path.data(),
                static_cast<int>(target_path.size()),
                TRUE) == CSTR_EQUAL) {
            auto target = BuildRenameTarget(vis);
            if (!target.has_value()) {
                return false;
            }
            selected_hashes_.clear();
            selected_hashes_.insert(vis.item.id_hash);
            focused_hash_ = vis.item.id_hash;
            const bool started = rename_controller_->BeginRename(*target, this);
            if (started) {
                InvalidateItemByHash(vis.item.id_hash);
            }
            return started;
        }
    }
    return false;
}

bool DesktopGridView::BeginInlineRenameForSelected() {
    if (rename_controller_ == nullptr || !view_state_.show_icons) {
        return false;
    }

    for (const auto& vis : items_) {
        if (vis.item.id_hash == focused_hash_ && selected_hashes_.contains(vis.item.id_hash)) {
            if (auto target = BuildRenameTarget(vis)) {
                const bool started = rename_controller_->BeginRename(*target, this);
                if (started) {
                    InvalidateItemByHash(vis.item.id_hash);
                }
                return started;
            }
        }
    }
    for (const auto& vis : items_) {
        if (selected_hashes_.contains(vis.item.id_hash)) {
            if (auto target = BuildRenameTarget(vis)) {
                const bool started = rename_controller_->BeginRename(*target, this);
                if (started) {
                    InvalidateItemByHash(vis.item.id_hash);
                }
                return started;
            }
        }
    }
    return false;
}

void DesktopGridView::CancelInlineRenameIfActive() {
    if (rename_controller_ != nullptr && rename_controller_->IsRenaming()) {
        rename_controller_->CancelRename();
    }
}

void DesktopGridView::ClearTransientInteractionStates() {
    CancelSlowRenameTimer();
    CancelInlineRenameIfActive();
    if (marquee_box_.IsArmed()) {
        marquee_box_.End();
        marquee_base_selection_.clear();
        ReleaseMouseCapture();
    }
    if (in_internal_drag_) {
        in_internal_drag_ = false;
        ReleaseMouseCapture();
    }
    drag_armed_ = false;
    left_click_on_already_selected_ = false;
    pending_single_select_hash_ = 0;
    pending_ctrl_deselect_hash_ = 0;
    right_button_down_ = false;
    hovered_hash_ = 0;
    hovered_checkbox_hash_ = 0;
    ClearDragVisualState(false);
}

void DesktopGridView::SetShowItemCheckboxes(bool show) {
    if (show_item_checkboxes_ == show) {
        return;
    }
    show_item_checkboxes_ = show;
    hovered_checkbox_hash_ = 0;
    Invalidate();
}

void DesktopGridView::SetTabletPosture(bool is_tablet) {
    if (is_tablet_posture_ == is_tablet) {
        return;
    }
    is_tablet_posture_ = is_tablet;
    if (show_item_checkboxes_) {
        Invalidate();
    }
}

RectF DesktopGridView::GetItemCheckboxVisualRectDip(const RectF& cell_bounds_dip) noexcept {
    return RectF::FromXYWH(
        cell_bounds_dip.left + 4.0f,
        cell_bounds_dip.top + 4.0f,
        ui::kItemCheckBoxSizeDip,
        ui::kItemCheckBoxSizeDip);
}

RectF DesktopGridView::GetItemCheckboxHitRectDip(const RectF& cell_bounds_dip) noexcept {
    return RectF::FromXYWH(
        cell_bounds_dip.left + 1.0f,
        cell_bounds_dip.top + 1.0f,
        ui::kItemCheckBoxSizeDip + 6.0f,
        ui::kItemCheckBoxSizeDip + 6.0f);
}

int32_t DesktopGridView::HitTestItemCheckboxAtLocalPoint(PointF local_pt_dip) const noexcept {
    if (!show_item_checkboxes_ || !view_state_.show_icons) {
        return -1;
    }
    const int32_t hit_idx = HitTestItemAtLocalPoint(local_pt_dip);
    if (hit_idx < 0 || static_cast<size_t>(hit_idx) >= items_.size()) {
        return -1;
    }
    const auto& vis = items_[static_cast<size_t>(hit_idx)];
    if (rename_controller_ != nullptr &&
        rename_controller_->IsRenaming() &&
        _wcsicmp(rename_controller_->GetActiveTarget().full_path_or_id.c_str(), vis.item.full_path.c_str()) == 0) {
        return -1;
    }
    return GetItemCheckboxHitRectDip(vis.cell_bounds_dip).Contains(local_pt_dip) ? hit_idx : -1;
}

void DesktopGridView::HandleItemCheckboxClick(int32_t hit_idx, const ui::MouseEvent& event) {
    CancelSlowRenameTimer();
    left_click_on_already_selected_ = false;
    pending_single_select_hash_ = 0;
    pending_ctrl_deselect_hash_ = 0;
    pending_slow_rename_hash_ = 0;
    pending_slow_rename_down_tick_ms_ = 0;
    drag_armed_ = false;
    drag_anchor_hash_ = 0;
    in_internal_drag_ = false;

    if (hit_idx < 0 || static_cast<size_t>(hit_idx) >= items_.size()) {
        return;
    }

    const uint64_t hit_hash = items_[static_cast<size_t>(hit_idx)].item.id_hash;
    const bool has_shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);

    std::vector<uint64_t> dirty_hashes;
    if (focused_hash_ != 0) {
        dirty_hashes.push_back(focused_hash_);
    }

    if (has_shift && selection_anchor_hash_ != 0) {
        int32_t anchor_idx = -1;
        for (size_t i = 0; i < items_.size(); ++i) {
            if (items_[i].item.id_hash == selection_anchor_hash_) {
                anchor_idx = static_cast<int32_t>(i);
                break;
            }
        }
        if (anchor_idx >= 0) {
            const int32_t lo = (std::min)(anchor_idx, hit_idx);
            const int32_t hi = (std::max)(anchor_idx, hit_idx);
            for (int32_t k = lo; k <= hi; ++k) {
                const uint64_t h = items_[static_cast<size_t>(k)].item.id_hash;
                selected_hashes_.insert(h);
                dirty_hashes.push_back(h);
            }
        } else {
            selected_hashes_.insert(hit_hash);
            dirty_hashes.push_back(hit_hash);
        }
        focused_hash_ = hit_hash;
    } else {
        if (selected_hashes_.contains(hit_hash)) {
            selected_hashes_.erase(hit_hash);
        } else {
            selected_hashes_.insert(hit_hash);
        }
        focused_hash_ = hit_hash;
        selection_anchor_hash_ = hit_hash;
        dirty_hashes.push_back(hit_hash);
    }

    InvalidateItemsByHashes(dirty_hashes);
}

void DesktopGridView::RefreshDesktopAndIconsAsync() {
    if (ctx_.iconPipeline != nullptr && ctx_.texturePool != nullptr) {
        const uint32_t target_px = shell_view::ResolveTierPhysicalSizePx(view_state_.icon_size_tier, dpi_);
        const bool show_arrow = (ctx_.themeManager == nullptr) ||
                                ctx_.themeManager->GetResolvedTheme().show_shortcut_arrow;
        for (const auto& vis : items_) {
            shell_view::IconExtractionRequest req{};
            req.path_or_aumid = vis.item.full_path;
            req.item_kind = vis.item.kind;
            req.target_size_px = target_px;
            req.file_attributes = vis.item.is_virtual_node ? INVALID_FILE_ATTRIBUTES : vis.item.file_attributes;
            if (!vis.item.is_virtual_node && vis.item.kind == shell_view::ShellItemKind::Directory) {
                req.folder_content_stamp = vis.item.last_write_time_100ns;
            }
            req.is_recycle_bin_empty = vis.item.is_recycle_bin_empty;
            if ((vis.item.is_shortcut || vis.item.is_reparse_link) && show_arrow) {
                req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::ShortcutArrow;
            }
            if (!vis.item.is_virtual_node && vis.item.file_attributes != INVALID_FILE_ATTRIBUTES) {
                if (shell_view::IconExtractionPipeline::IsCloudPlaceholderAttributes(vis.item.file_attributes)) {
                    req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudPending;
                } else if ((vis.item.file_attributes & FILE_ATTRIBUTE_PINNED) != 0) {
                    req.overlay_flags = req.overlay_flags | shell_view::IconOverlayFlags::CloudSynced;
                }
            }
            const uint64_t key = ctx_.iconPipeline->ComputeRequestKey(req);
            if (!vis.item.is_virtual_node) {
                ctx_.iconPipeline->InvalidatePath(vis.item.full_path);
            }
            ctx_.texturePool->InvalidateKey(key);
        }
    }
    shortcut_drop_cache_.clear();
    if (ctx_.desktopModel != nullptr) {
        ctx_.desktopModel->RequestRefreshAsync();
    }
}

bool DesktopGridView::HandleContextMenuMessage(PointI screen_pt, bool from_keyboard) {
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestDismissAllFlyoutsEvent{});
    }
    if (on_exclusive_activate_) {
        on_exclusive_activate_(monitor_);
    }
    if (from_keyboard || (screen_pt.x == -1 && screen_pt.y == -1)) {
        // Compute anchor point from focused/selected item or monitor center
        for (const auto& vis : items_) {
            if (vis.item.id_hash == focused_hash_ && selected_hashes_.contains(vis.item.id_hash)) {
                screen_pt = LocalDipToScreenPx(vis.cell_bounds_dip.Center());
                ShowContextMenuForSelectionOrBackground(screen_pt, std::nullopt);
                return true;
            }
        }
        screen_pt = monitor_screen_rect_px_.Center();
        ShowContextMenuForSelectionOrBackground(screen_pt, PointI{0, 0});
        return true;
    }

    const PointF local_dip = ScreenPxToLocalDip(screen_pt);
    const int32_t hit_idx = HitTestItemAtLocalPoint(local_dip);
    if (hit_idx >= 0) {
        const uint64_t hit_hash = items_[static_cast<size_t>(hit_idx)].item.id_hash;
        if (!selected_hashes_.contains(hit_hash)) {
            std::vector<uint64_t> dirty_hashes(selected_hashes_.begin(), selected_hashes_.end());
            if (focused_hash_ != 0) {
                dirty_hashes.push_back(focused_hash_);
            }
            selected_hashes_.clear();
            selected_hashes_.insert(hit_hash);
            focused_hash_ = hit_hash;
            dirty_hashes.push_back(hit_hash);
            InvalidateItemsByHashes(dirty_hashes);
        }
        ShowContextMenuForSelectionOrBackground(screen_pt, std::nullopt);
    } else {
        const PointI clicked_cell = ui::LayoutEngine::HitTestGridCellCoord(
            grid_metrics_,
            local_dip,
            true);
        ShowContextMenuForSelectionOrBackground(screen_pt, clicked_cell);
    }
    return true;
}

shell_view::ContextMenuCallbacks DesktopGridView::BuildContextMenuCallbacks(
    std::optional<PointI> target_cell) {
    shell_view::ContextMenuCallbacks cbs{};
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    cbs.on_request_inline_rename = [weak_self](const std::wstring& path) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            (void)self->BeginInlineRenameForPath(path);
        }
    };

    cbs.on_change_icon_size_tier = [weak_self](shell_view::IconSizeTier new_tier) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (self->state_store_ != nullptr) {
                self->state_store_->SetIconSizeTier(new_tier);
            }
            if (self->on_view_mutation_) {
                self->on_view_mutation_();
            }
        }
    };

    cbs.on_toggle_auto_arrange = [weak_self](bool auto_arrange) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (self->state_store_ != nullptr) {
                self->state_store_->SetAutoArrange(auto_arrange);
            }
            if (self->on_view_mutation_) {
                self->on_view_mutation_();
            }
        }
    };

    cbs.on_toggle_align_to_grid = [weak_self](bool align_to_grid) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (self->state_store_ != nullptr) {
                self->state_store_->SetAlignToGrid(align_to_grid);
            }
            if (self->on_view_mutation_) {
                self->on_view_mutation_();
            }
        }
    };

    cbs.on_toggle_show_desktop_icons = [weak_self](bool show_icons) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (self->state_store_ != nullptr) {
                self->state_store_->SetShowIcons(show_icons);
            }
            if (self->on_view_mutation_) {
                self->on_view_mutation_();
            }
        }
    };

    cbs.on_change_sort = [weak_self](shell_view::ShellSortField field, bool ascending) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (self->state_store_ != nullptr) {
                self->state_store_->SetSortOrder(field, ascending);
            }
            if (self->on_sort_reassign_) {
                self->on_sort_reassign_(field, ascending);
            } else if (self->on_view_mutation_) {
                self->on_view_mutation_();
            }
        }
    };

    cbs.on_refresh = [weak_self]() {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            self->RefreshDesktopAndIconsAsync();
        }
    };

    cbs.on_new_item_created = [weak_self, target_cell](const std::wstring& created_path) {
        if (auto locked = weak_self.lock()) {
            auto* self = static_cast<DesktopGridView*>(locked.get());
            if (target_cell.has_value() && self->state_store_ != nullptr) {
                self->state_store_->SetNextNewItemPlacementHint(self->monitor_id_, *target_cell, self->is_portrait_);
            }
            self->pending_rename_created_path_ = created_path;
            if (self->ctx_.desktopModel != nullptr) {
                self->ctx_.desktopModel->RequestRefreshAsync();
            }
        }
    };

    return cbs;
}

void DesktopGridView::ShowContextMenuForSelectionOrBackground(
    PointI screen_pt,
    std::optional<PointI> clicked_cell) {
    if (ctx_.contextMenuHost == nullptr) {
        return;
    }

    if (clicked_cell.has_value() && state_store_ != nullptr) {
        state_store_->SetNextNewItemPlacementHint(monitor_id_, *clicked_cell, is_portrait_);
    }

    const auto callbacks = BuildContextMenuCallbacks(clicked_cell);
    const auto selected_paths = GetSelectedPaths();

    if (!selected_paths.empty() && !clicked_cell.has_value()) {
        (void)ctx_.contextMenuHost->ShowItemContextMenu(
            hwnd_,
            screen_pt,
            selected_paths,
            callbacks);
    } else {
        shell_view::BackgroundViewMenuState bg_state{};
        bg_state.is_desktop_background = true;
        bg_state.icon_size_tier = view_state_.icon_size_tier;
        bg_state.auto_arrange_icons = view_state_.auto_arrange;
        bg_state.align_icons_to_grid = view_state_.align_to_grid;
        bg_state.show_desktop_icons = view_state_.show_icons;
        bg_state.sort_field = view_state_.sort_by;
        bg_state.sort_ascending = view_state_.sort_ascending;

        std::wstring desktop_folder;
        if (ctx_.desktopModel != nullptr) {
            desktop_folder = ctx_.desktopModel->GetPersonalDesktopPath().wstring();
        }
        (void)ctx_.contextMenuHost->ShowBackgroundContextMenu(
            hwnd_,
            screen_pt,
            desktop_folder,
            bg_state,
            callbacks);
    }
}

PointF DesktopGridView::ScreenPxToLocalDip(PointI screen_pt) const noexcept {
    const int32_t local_x_px = screen_pt.x - monitor_screen_rect_px_.left;
    const int32_t local_y_px = screen_pt.y - monitor_screen_rect_px_.top;
    return PointF{
        PhysicalToDip(local_x_px, dpi_),
        PhysicalToDip(local_y_px, dpi_),
    };
}

PointI DesktopGridView::LocalDipToScreenPx(PointF local_pt_dip) const noexcept {
    return PointI{
        monitor_screen_rect_px_.left + DipToPhysical(local_pt_dip.x, dpi_),
        monitor_screen_rect_px_.top + DipToPhysical(local_pt_dip.y, dpi_),
    };
}

} // namespace liteshell::modules::desktop
