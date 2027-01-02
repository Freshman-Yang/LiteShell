#include "os/pch.h"
#include "QuickSettingsWindow.h"
#include "QuickSettingsStyle.h"
#include "os/input/InputHookThread.h"
#include "os/services/SystemSettingsService.h"
#include "os/system/UiAccessClient.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/PopupMenuWindow.h"

namespace liteshell::modules {

namespace {

[[nodiscard]] bool IsPointInOwnedPopupMenu(HWND owner_hwnd, POINT pt) noexcept {
    if (owner_hwnd == nullptr) {
        return false;
    }
    auto& shared_popup = ui::PopupMenuWindow::Shared();
    if (!shared_popup.IsMenuOpen() || shared_popup.GetOwnerMenuHwnd() != owner_hwnd) {
        return false;
    }
    if (shared_popup.GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
        return true;
    }
    const HWND hit_hwnd = ::WindowFromPoint(pt);
    if (hit_hwnd == nullptr) {
        return false;
    }
    const HWND root_hit = ::GetAncestor(hit_hwnd, GA_ROOT);
    const HWND check_hwnd = (root_hit != nullptr) ? root_hit : hit_hwnd;
    if (check_hwnd == shared_popup.GetHwnd()) {
        return true;
    }
    DWORD pid = 0;
    ::GetWindowThreadProcessId(check_hwnd, &pid);
    if (pid == ::GetCurrentProcessId()) {
        wchar_t cls_name[64]{};
        if (::GetClassNameW(check_hwnd, cls_name, static_cast<int>(std::size(cls_name))) > 0) {
            const std::wstring_view cls_view(cls_name);
            if (cls_view == L"LiteShell_PopupMenuWnd" ||
                cls_view == L"LiteShell_PopupSubmenuWnd") {
                return true;
            }
        }
    }
    return false;
}

constexpr wchar_t kQuickSettingsWindowClassName[] = L"LiteShell_QuickSettingsFlyoutWnd";
constexpr UINT_PTR kTimerIdOutsideWatch = 0x5101;
constexpr UINT_PTR kTimerIdCrossPageHover = 0x5102;
constexpr UINT kOutsideWatchIntervalMs = 40;
constexpr uint64_t kWin11CrossPageHoverDelayMs = 350;
constexpr uint64_t kOpenDeactivateGraceMs = 250;
constexpr uint64_t kDeactivateToggleDebounceMs = 180;
constexpr uint64_t kUserSliderSuppressOsdWindowMs = 350;
constexpr uint64_t kSubViewAnimTag = 0x5153A0D1ULL;

// Dual-Style Quick Settings Main Card Geometry Tokens
// 1. Bento Style (384 DIP wide, refined modular cards, external labels, standalone elevated capsules)
constexpr float kBentoOuterPadDip = 18.0f;
constexpr float kBentoConnRowHeightDip = 60.0f;
constexpr float kBentoConnColGapDip = 12.0f;
constexpr float kBentoConnCardRadiusDip = 14.0f;
constexpr float kBentoConnBadgeSizeDip = 40.0f;
constexpr float kBentoSectionGapTopDip = 14.0f;
constexpr float kBentoTileColGapDip = 12.0f;
constexpr float kBentoTileBodyHeightDip = 52.0f;
constexpr float kBentoTileBodyRadiusDip = 12.0f;
constexpr float kBentoTileLabelGapDip = 5.0f;
constexpr float kBentoTileLabelHeightDip = 20.0f;
constexpr float kBentoTileCellHeightDip =
    kBentoTileBodyHeightDip + kBentoTileLabelGapDip + kBentoTileLabelHeightDip; // 77.0 DIP
constexpr float kBentoTileRowGapDip = 12.0f;
constexpr float kBentoSectionGapSlidersDip = 16.0f;
constexpr float kBentoSliderHeightDip = 38.0f;
constexpr float kBentoSliderGapDip = 10.0f;
constexpr float kBentoFooterTopGapDip = 14.0f;
constexpr float kBentoFooterHeightDip = 32.0f;
constexpr float kBentoBottomPadDip = 16.0f;

// 2. Win11 Classic Grid Style (360 DIP wide, 2x3/page 48 DIP split capsules + thin sliders + recessed footer)
constexpr float kWin11OuterPadDip = 18.0f;
constexpr int kWin11ColsPerPage = 3;
constexpr int kWin11RowsPerPage = 2;
constexpr int kWin11TilesPerPage = kWin11ColsPerPage * kWin11RowsPerPage;
constexpr float kWin11PageDotStripExtraDip = 16.0f;
constexpr float kWin11PageDotSpacingDip = 14.0f;
constexpr float kWin11TopEdgeFlipZoneDip = 16.0f;
constexpr float kWin11BottomEdgeFlipZoneDip = 18.0f;
constexpr float kWin11TileColGapDip = 10.0f;
constexpr float kWin11TileRowGapDip = 12.0f;
constexpr float kWin11PillHeightDip = 48.0f;
constexpr float kWin11PillRadiusDip = 8.0f;
constexpr float kWin11ChevronZoneWidthDip = 30.0f;
constexpr float kWin11TileCellHeightDip = 71.0f;
constexpr float kWin11TileLabelTopDip = 53.0f;
constexpr float kWin11TileLabelHeightDip = 18.0f;
constexpr float kWin11DividerGapTopDip = 14.0f;
constexpr float kWin11DividerGapBottomDip = 12.0f;
constexpr float kWin11SliderHeightDip = 36.0f;
constexpr float kWin11SliderGapDip = 8.0f;
constexpr float kWin11FooterTopGapDip = 14.0f;
constexpr float kWin11FooterTrayHeightDip = 48.0f;

constexpr float kEffectiveMainCardHeightDip = QuickSettingsWindow::kMainCardHeightDip;

constexpr std::array<QuickSettingsSubView, 10> kAllQuickSettingsViews = {
    QuickSettingsSubView::Main,
    QuickSettingsSubView::Wifi,
    QuickSettingsSubView::Bluetooth,
    QuickSettingsSubView::AudioOutput,
    QuickSettingsSubView::Projection,
    QuickSettingsSubView::Hotspot,
    QuickSettingsSubView::Cast,
    QuickSettingsSubView::NightLight,
    QuickSettingsSubView::KeepAwake,
    QuickSettingsSubView::Accessibility,
};

// Auto-rotation Win32 definitions (user32.dll / win32u.dll)
#ifndef AR_ENABLED
enum AcAutoRotationState : int {
    AR_ENABLED       = 0x0,
    AR_DISABLED      = 0x1,
    AR_SUPPRESSED    = 0x2,
    AR_REMOTESESSION = 0x4,
    AR_MULTIMON      = 0x8,
    AR_NOSENSOR      = 0x10,
    AR_NOT_SUPPORTED = 0x20,
    AR_DOCKED        = 0x40,
    AR_LAPTOP        = 0x80,
};
#endif

using PfnGetAutoRotationState = BOOL(WINAPI*)(int* pState);
using PfnSetAutoRotation = BOOL(WINAPI*)(BOOL bEnable);

[[nodiscard]] PfnGetAutoRotationState ResolveGetAutoRotationStateFn() noexcept {
    static const PfnGetAutoRotationState s_fn = []() noexcept -> PfnGetAutoRotationState {
        if (HMODULE user32 = ::GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<PfnGetAutoRotationState>(
                ::GetProcAddress(user32, "GetAutoRotationState"));
        }
        return nullptr;
    }();
    return s_fn;
}

[[nodiscard]] PfnSetAutoRotation ResolveSetAutoRotationFn() noexcept {
    static const PfnSetAutoRotation s_fn = []() noexcept -> PfnSetAutoRotation {
        if (HMODULE win32u = ::GetModuleHandleW(L"win32u.dll")) {
            if (auto fn = reinterpret_cast<PfnSetAutoRotation>(
                    ::GetProcAddress(win32u, "NtUserSetAutoRotation"))) {
                return fn;
            }
        }
        if (HMODULE user32 = ::GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<PfnSetAutoRotation>(
                ::GetProcAddress(user32, MAKEINTRESOURCEA(2507)));
        }
        return nullptr;
    }();
    return s_fn;
}

void QueryAutoRotationStatus(
    bool& out_hw_supported,
    bool& out_can_toggle,
    bool& out_locked) noexcept {
    out_hw_supported = false;
    out_can_toggle = false;
    out_locked = false;
    if (auto pfn_ar = ResolveGetAutoRotationStateFn()) {
        int ar_state = 0;
        if (pfn_ar(&ar_state)) {
            out_hw_supported = (ar_state & (AR_NOSENSOR | AR_NOT_SUPPORTED)) == 0;
            out_can_toggle = out_hw_supported &&
                ((ar_state & (AR_REMOTESESSION | AR_MULTIMON | AR_DOCKED | AR_LAPTOP)) == 0);
            out_locked = out_can_toggle && ((ar_state & AR_DISABLED) != 0);
        }
    }
}

[[nodiscard]] bool IsAnyMouseButtonDown() noexcept {
    return os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
}

[[nodiscard]] bool IsCursorOnTaskbarWindow(POINT pt) noexcept {
    return os::Win32Window::IsCursorOnTaskbarWindow(pt);
}

} // namespace

// ============================================================================
// BentoBoardWidget: Dual-Style Control Center Tile Board
// - Style A ("bento"):
//   * Top Row: Dynamic WLAN & Bluetooth Bento cards (R=14 card + 40x40 circular toggle badge)
//   * Lower Grid: 4-column minimalist Bento tiles (R=12 pure-icon tile + external label below)
// - Style B ("win11"):
//   * Unified 3-column Fluent Split-Capsule Grid (48 DIP pill w/ [Toggle | Chevron] + external label)
// - Shared Capabilities:
//   * Hardware/software unsupported items auto-hidden cleanly
//   * Drag-to-reorder small tiles with live preview & atomic config.toml persistence
//   * Keyboard directional focus & activation
//   * Strictly Fill-First (FillRoundedRectangle, minimal strokes)
// ============================================================================

class QuickSettingsWindow::BentoBoardWidget final : public Widget {
public:
    explicit BentoBoardWidget(QuickSettingsWindow* owner)
        : owner_(owner) {
        SetFocusable(true);
    }

    [[nodiscard]] bool WantsDirectTouchPointer(PointF /*local_pos_dip*/) const noexcept override {
        return true;
    }

    void Invalidate() override {
        if (is_dragging_tile_) {
            // Floating dragged tile may overhang board bounds by up to 6-8 DIP; match OnPaint's 10 DIP guard (+2 DIP in InvalidateLocalRect)
            InvalidateLocalRect(GetLocalBounds().Inflate(8.0f, 8.0f));
        } else {
            Widget::Invalidate();
        }
    }

    void ResetInteractionState(bool reset_page = false) noexcept {
        if (is_dragging_tile_ && owner_ != nullptr && !pre_drag_order_.empty()) {
            owner_->small_tile_order_ = pre_drag_order_;
        }
        ResetCrossPageHoverZone();
        hovered_hit_ = HitTarget{};
        pressed_left_hit_ = HitTarget{};
        pressed_right_hit_ = HitTarget{};
        is_dragging_tile_ = false;
        drag_tile_.reset();
        pre_drag_order_.clear();
        if (reset_page) {
            kb_focus_index_ = 0;
            ResetWin11Page();
        }
    }

    void ResetWin11Page() noexcept {
        ResetCrossPageHoverZone();
        if (GetHost() != nullptr && win11_page_anim_ != ui::kInvalidAnimationHandle) {
            GetHost()->GetAnimations().Cancel(win11_page_anim_);
        }
        win11_page_anim_ = ui::kInvalidAnimationHandle;
        win11_current_page_ = 0;
        win11_scroll_offset_y_ = 0.0f;
    }

    void ResetCrossPageHoverZone() noexcept {
        cross_page_hover_kind_ = CrossPageHoverKind::None;
        cross_page_hover_dot_target_ = 0;
        cross_page_hover_start_ms_ = 0;
        if (owner_ != nullptr) {
            owner_->ArmOneShotCrossPageTimer(0u);
        }
    }

    bool TickWin11CrossPageDragHover() {
        if (owner_ == nullptr || !is_dragging_tile_ || !drag_tile_.has_value() ||
            cross_page_hover_kind_ == CrossPageHoverKind::None) {
            ResetCrossPageHoverZone();
            return false;
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();
        if (metrics.style != QuickSettingsLayoutStyle::Win11) {
            ResetCrossPageHoverZone();
            return false;
        }
        const int page_count = GetWin11PageCount(metrics);
        if (page_count <= 1) {
            ResetCrossPageHoverZone();
            return false;
        }

        const uint64_t now_ms = ::GetTickCount64();
        if (now_ms < cross_page_hover_start_ms_ ||
            (now_ms - cross_page_hover_start_ms_) < kWin11CrossPageHoverDelayMs) {
            const uint32_t rem = static_cast<uint32_t>(
                kWin11CrossPageHoverDelayMs -
                (std::min)(kWin11CrossPageHoverDelayMs, now_ms - cross_page_hover_start_ms_));
            owner_->ArmOneShotCrossPageTimer((std::max)(16u, rem));
            return false;
        }

        const int cur_page = std::clamp(win11_current_page_, 0, page_count - 1);
        int next_page = cur_page;
        if (cross_page_hover_kind_ == CrossPageHoverKind::PrevPageEdge) {
            if (cur_page > 0) {
                next_page = cur_page - 1;
            }
        } else if (cross_page_hover_kind_ == CrossPageHoverKind::NextPageEdge) {
            if (cur_page + 1 < page_count) {
                next_page = cur_page + 1;
            }
        } else if (cross_page_hover_kind_ == CrossPageHoverKind::SpecificDot) {
            if (cross_page_hover_dot_target_ >= 0 && cross_page_hover_dot_target_ < page_count) {
                next_page = cross_page_hover_dot_target_;
            }
        }

        if (next_page == cur_page) {
            ResetCrossPageHoverZone();
            Invalidate();
            return false;
        }

        SetWin11Page(metrics, next_page, true);
        cross_page_hover_kind_ = CrossPageHoverKind::None;
        cross_page_hover_dot_target_ = 0;
        cross_page_hover_start_ms_ = 0;
        UpdateDraggedTileSlot(drag_cursor_pt_);
        Invalidate();
        return true;
    }

    [[nodiscard]] CursorType GetCursorAt(PointF /*local_pos_dip*/) const noexcept override {
        return CursorType::Arrow;
    }

    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override {
        if (owner_ == nullptr || is_dragging_tile_) {
            return {};
        }
        const HitTarget ht = HitTestPoint(local_pos_dip);
        switch (ht.kind) {
            case HitKind::WlanRow:
                return (wlan_sub_truncated_ && !wlan_live_tooltip_.empty())
                    ? wlan_live_tooltip_
                    : std::wstring{};
            case HitKind::BtRow:
                return (bt_sub_truncated_ && !bt_live_tooltip_.empty())
                    ? bt_live_tooltip_
                    : std::wstring{};
            case HitKind::TileIcon:
            case HitKind::TileLabel:
                switch (ht.tile_id) {
                    case SmallTileId::Cast:
                        if (cast_label_truncated_ &&
                            owner_->cast_snapshot_.session_state == os::CastSessionState::Connected &&
                            !owner_->cast_snapshot_.active_device_name.empty()) {
                            return owner_->cast_snapshot_.active_device_name;
                        }
                        return {};
                    case SmallTileId::RotationLock:
                        return owner_->rotation_can_toggle_
                            ? std::wstring{}
                            : std::wstring(TrZhEnC(L"当前模式不可用", L"Unavailable in current mode"));
                    default:
                        return {};
                }
            case HitKind::WlanCircle:
            case HitKind::BtCircle:
            case HitKind::Win11PageDot:
            case HitKind::None:
            default:
                break;
        }
        return {};
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }

        if (pressed_left_hit_.kind == HitKind::TileIcon || pressed_left_hit_.kind == HitKind::TileLabel) {
            const float dx = event.local_pos_dip.x - press_down_pt_.x;
            const float dy = event.local_pos_dip.y - press_down_pt_.y;
            const float dist_sq = dx * dx + dy * dy;
            if (!is_dragging_tile_ && dist_sq >= 81.0f) { // 9 DIP drag threshold (avoids touch tap jitter)
                const auto metrics = owner_->ComputeMainLayoutMetrics();
                const int slot = FindVisibleTileSlot(metrics, pressed_left_hit_.tile_id);
                if (slot >= 0) {
                    RectF cell = GetSmallTileCellRect(metrics, slot);
                    if (metrics.style == QuickSettingsLayoutStyle::Win11) {
                        cell.top -= win11_scroll_offset_y_;
                        cell.bottom -= win11_scroll_offset_y_;
                    }
                    is_dragging_tile_ = true;
                    drag_tile_ = pressed_left_hit_.tile_id;
                    drag_grab_offset_ = PointF{
                        press_down_pt_.x - cell.left,
                        press_down_pt_.y - cell.top,
                    };
                    drag_cursor_pt_ = event.local_pos_dip;
                    hovered_hit_ = HitTarget{};
                }
            }

            if (is_dragging_tile_ && drag_tile_.has_value()) {
                drag_cursor_pt_ = event.local_pos_dip;
                UpdateDraggedTileSlot(event.local_pos_dip);
                Invalidate();
                event.handled = true;
                return;
            }
        }

        const HitTarget next = HitTestPoint(event.local_pos_dip);
        if (next != hovered_hit_) {
            const HitTarget prev = hovered_hit_;
            hovered_hit_ = next;
            InvalidateHitTarget(prev);
            InvalidateHitTarget(next);
        }
    }

    void OnMouseLeave(MouseEvent& /*event*/) override {
        if (!is_dragging_tile_ && hovered_hit_.kind != HitKind::None) {
            const HitTarget prev = hovered_hit_;
            hovered_hit_ = HitTarget{};
            InvalidateHitTarget(prev);
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        const HitTarget ht = HitTestPoint(event.local_pos_dip);
        if (ht.kind == HitKind::None) {
            return;
        }

        // Allow left-press on any small tile (even dimmed rotation lock) so user can always drag-reorder it
        const bool is_small_tile = (ht.kind == HitKind::TileIcon || ht.kind == HitKind::TileLabel);
        if (!is_small_tile && !IsHitInteractive(ht)) {
            return;
        }

        if (event.button == MouseButton::Left) {
            pressed_left_hit_ = ht;
            pressed_right_hit_ = HitTarget{};
            press_down_pt_ = event.local_pos_dip;
            is_dragging_tile_ = false;
            drag_tile_.reset();
            if (is_small_tile) {
                pre_drag_order_ = owner_->small_tile_order_;
            } else {
                pre_drag_order_.clear();
            }
            CaptureMouse();
            InvalidateHitTarget(ht);
            event.handled = true;
        } else if (event.button == MouseButton::Right) {
            pressed_right_hit_ = ht;
            pressed_left_hit_ = HitTarget{};
            CaptureMouse();
            InvalidateHitTarget(ht);
            event.handled = true;
        }
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }

        if (event.button == MouseButton::Left && pressed_left_hit_.kind != HitKind::None) {
            const HitTarget pressed = pressed_left_hit_;
            const bool was_dragging = is_dragging_tile_;
            const bool order_changed = was_dragging && (owner_->small_tile_order_ != pre_drag_order_);

            pressed_left_hit_ = HitTarget{};
            is_dragging_tile_ = false;
            drag_tile_.reset();
            pre_drag_order_.clear();
            ResetCrossPageHoverZone();
            ReleaseMouseCapture();

            if (was_dragging) {
                hovered_hit_ = HitTestPoint(event.local_pos_dip);
                if (order_changed) {
                    owner_->PersistSmallTileOrder();
                }
                InvalidateLocalRect(GetLocalBounds().Inflate(8.0f, 8.0f));
                event.handled = true;
                return;
            }

            const HitTarget prev_hovered = hovered_hit_;
            const HitTarget released = HitTestPoint(event.local_pos_dip);
            hovered_hit_ = released;
            InvalidateHitTarget(pressed);
            if (prev_hovered != pressed) {
                InvalidateHitTarget(prev_hovered);
            }
            if (released != pressed && released != prev_hovered) {
                InvalidateHitTarget(released);
            }
            const bool is_win11 = (owner_->layout_style_ == QuickSettingsLayoutStyle::Win11);
            const bool same_non_split_small_tile =
                !is_win11 &&
                !HasSplitSubviewAction(pressed.tile_id) &&
                (pressed.kind == HitKind::TileIcon || pressed.kind == HitKind::TileLabel) &&
                (released.kind == HitKind::TileIcon || released.kind == HitKind::TileLabel) &&
                (pressed.tile_id == released.tile_id);
            if ((released == pressed || same_non_split_small_tile) && IsHitInteractive(pressed)) {
                InvokeLeftClick(pressed);
            }
            event.handled = true;
        } else if (event.button == MouseButton::Right && pressed_right_hit_.kind != HitKind::None) {
            const HitTarget pressed = pressed_right_hit_;
            pressed_right_hit_ = HitTarget{};
            ReleaseMouseCapture();

            const HitTarget released = HitTestPoint(event.local_pos_dip);
            InvalidateHitTarget(pressed);
            if (released != pressed) {
                InvalidateHitTarget(released);
            }
            const bool same_small_tile =
                (pressed.kind == HitKind::TileIcon || pressed.kind == HitKind::TileLabel) &&
                (released.kind == HitKind::TileIcon || released.kind == HitKind::TileLabel) &&
                (pressed.tile_id == released.tile_id);
            if (released == pressed || same_small_tile) {
                InvokeRightClick(pressed);
            }
            event.handled = true;
        }
    }

    void OnMouseCaptureLost() override {
        if (is_dragging_tile_ && owner_ != nullptr && !pre_drag_order_.empty()) {
            owner_->small_tile_order_ = pre_drag_order_;
        }
        ResetCrossPageHoverZone();
        if (pressed_left_hit_.kind != HitKind::None ||
            pressed_right_hit_.kind != HitKind::None ||
            is_dragging_tile_) {
            const bool was_dragging = is_dragging_tile_;
            const HitTarget prev_left = pressed_left_hit_;
            const HitTarget prev_right = pressed_right_hit_;
            pressed_left_hit_ = HitTarget{};
            pressed_right_hit_ = HitTarget{};
            is_dragging_tile_ = false;
            drag_tile_.reset();
            pre_drag_order_.clear();
            if (was_dragging) {
                InvalidateLocalRect(GetLocalBounds().Inflate(8.0f, 8.0f));
            } else {
                InvalidateHitTarget(prev_left);
                InvalidateHitTarget(prev_right);
            }
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ == nullptr || owner_->layout_style_ != QuickSettingsLayoutStyle::Win11) {
            return;
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();
        const int page_count = GetWin11PageCount(metrics);
        if (page_count <= 1 || std::abs(event.wheel_delta) <= 0.01f) {
            return;
        }
        int target_page = std::clamp(win11_current_page_, 0, page_count - 1);
        if (event.wheel_delta < 0.0f && target_page + 1 < page_count) {
            ++target_page;
        } else if (event.wheel_delta > 0.0f && target_page > 0) {
            --target_page;
        }
        if (target_page != win11_current_page_) {
            SetWin11Page(metrics, target_page, true);
            if (is_dragging_tile_) {
                ResetCrossPageHoverZone();
                UpdateDraggedTileSlot(drag_cursor_pt_);
            }
        }
        event.handled = true;
    }

    void OnKeyDown(KeyEvent& event) override {
        if (owner_ == nullptr) {
            return;
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();
        const bool is_win11 = (metrics.style == QuickSettingsLayoutStyle::Win11);
        const int conn_count = is_win11 ? 0 : ((metrics.show_wlan ? 1 : 0) + (metrics.show_bt ? 1 : 0));
        const int total_items = conn_count + static_cast<int>(metrics.visible_tiles.size());
        if (total_items <= 0) {
            return;
        }

        kb_focus_index_ = std::clamp(kb_focus_index_, 0, total_items - 1);
        auto mark_kb = [this]() {
            if (auto* host = GetHost()) {
                host->SetFocusFromKeyboard(true);
            }
        };

        if (event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
            mark_kb();
            const int next = (event.virtual_key == VK_HOME) ? 0 : (total_items - 1);
            kb_focus_index_ = next;
            if (is_win11) {
                SetWin11Page(metrics, kb_focus_index_ / kWin11TilesPerPage, true);
            }
            Invalidate();
            event.handled = true;
            return;
        }

        if (is_win11 && (event.virtual_key == VK_PRIOR || event.virtual_key == VK_NEXT)) {
            const int page_count = GetWin11PageCount(metrics);
            if (page_count > 1) {
                mark_kb();
                const int dir = (event.virtual_key == VK_NEXT) ? 1 : -1;
                const int next_page = std::clamp(win11_current_page_ + dir, 0, page_count - 1);
                if (next_page != win11_current_page_) {
                    SetWin11Page(metrics, next_page, true);
                    kb_focus_index_ = std::clamp(next_page * kWin11TilesPerPage, 0, total_items - 1);
                    if (is_dragging_tile_) {
                        ResetCrossPageHoverZone();
                        UpdateDraggedTileSlot(drag_cursor_pt_);
                    }
                    Invalidate();
                }
                event.handled = true;
            }
            return;
        }

        if (event.virtual_key == VK_LEFT) {
            mark_kb();
            if (kb_focus_index_ > 0) {
                --kb_focus_index_;
                if (is_win11) {
                    SetWin11Page(metrics, kb_focus_index_ / kWin11TilesPerPage, true);
                }
                Invalidate();
                event.handled = true;
            }
            return;
        }
        if (event.virtual_key == VK_RIGHT) {
            mark_kb();
            if (kb_focus_index_ + 1 < total_items) {
                ++kb_focus_index_;
                if (is_win11) {
                    SetWin11Page(metrics, kb_focus_index_ / kWin11TilesPerPage, true);
                }
                Invalidate();
                event.handled = true;
            }
            return;
        }
        if (event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            mark_kb();
            const int delta_dir = (event.virtual_key == VK_DOWN) ? 1 : -1;
            if (is_win11) {
                const int next = kb_focus_index_ + delta_dir * 3;
                if (next >= 0 && next < total_items) {
                    kb_focus_index_ = next;
                    SetWin11Page(metrics, kb_focus_index_ / kWin11TilesPerPage, true);
                    Invalidate();
                    event.handled = true;
                }
            } else {
                const int tile_count = static_cast<int>(metrics.visible_tiles.size());
                if (conn_count > 0 && kb_focus_index_ < conn_count) {
                    if (delta_dir > 0 && tile_count > 0) {
                        const int target_col = (kb_focus_index_ == 0) ? 0 : (std::min)(2, tile_count - 1);
                        kb_focus_index_ = conn_count + target_col;
                        Invalidate();
                        event.handled = true;
                    }
                } else {
                    const int tile_idx = kb_focus_index_ - conn_count;
                    const int next_tile = tile_idx + delta_dir * 4;
                    if (next_tile >= 0 && next_tile < tile_count) {
                        kb_focus_index_ = conn_count + next_tile;
                        Invalidate();
                        event.handled = true;
                    } else if (delta_dir < 0 && conn_count > 0) {
                        const int col = tile_idx % 4;
                        kb_focus_index_ = (conn_count > 1 && col >= 2) ? 1 : 0;
                        Invalidate();
                        event.handled = true;
                    }
                }
            }
            return;
        }

        const bool shift_held = HasKeyModifier(event.modifiers, KeyModifiers::Shift);
        const bool is_context_key =
            (event.virtual_key == VK_APPS) ||
            (event.virtual_key == VK_F10 && shift_held);
        const bool is_activate_key =
            (event.virtual_key == VK_SPACE || event.virtual_key == VK_RETURN);

        if (!is_activate_key && !is_context_key) {
            return;
        }
        mark_kb();

        HitTarget primary_ht{};
        HitTarget secondary_ht{};
        if (kb_focus_index_ < conn_count) {
            const bool is_wlan = metrics.show_wlan && (kb_focus_index_ == 0);
            primary_ht.kind = is_wlan ? HitKind::WlanCircle : HitKind::BtCircle;
            secondary_ht.kind = is_wlan ? HitKind::WlanRow : HitKind::BtRow;
        } else {
            const SmallTileId tid = metrics.visible_tiles[static_cast<size_t>(kb_focus_index_ - conn_count)];
            primary_ht = {HitKind::TileIcon, tid};
            secondary_ht = {HitKind::TileLabel, tid};
        }

        if (is_context_key) {
            InvokeRightClick(primary_ht);
            event.handled = true;
        } else if (event.virtual_key == VK_RETURN && shift_held) {
            if (IsHitInteractive(secondary_ht)) {
                InvokeLeftClick(secondary_ht);
            }
            event.handled = true;
        } else if (IsHitInteractive(primary_ht)) {
            InvokeLeftClick(primary_ht);
            event.handled = true;
        }
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }
        if (!ctx.clip_rect_dip.IsEmpty() &&
            !GetWindowBounds().Inflate(10.0f, 10.0f).Intersects(ctx.clip_rect_dip)) {
            return;
        }

        const auto metrics = owner_->ComputeMainLayoutMetrics();
        if (metrics.style == QuickSettingsLayoutStyle::Win11) {
            PaintWin11Board(ctx, metrics);
        } else {
            PaintBentoBoard(ctx, metrics);
        }
    }

private:
    enum class CrossPageHoverKind : uint8_t {
        None = 0,
        PrevPageEdge,
        NextPageEdge,
        SpecificDot,
    };

    enum class HitKind : uint8_t {
        None = 0,
        WlanCircle,
        WlanRow,
        BtCircle,
        BtRow,
        TileIcon,
        TileLabel,
        Win11PageDot,
    };

    struct HitTarget {
        HitKind kind = HitKind::None;
        SmallTileId tile_id = SmallTileId::Hotspot;
        int page_index = 0;
        bool operator==(const HitTarget&) const noexcept = default;
    };

    struct TileVisualInfo {
        FluentIconGlyph glyph = FluentIconGlyph::Settings;
        std::wstring label;
        bool is_active = false;
        bool is_enabled = true;
        bool has_subview = false;
        bool split_toggle_and_subview = false;
    };

    [[nodiscard]] static constexpr bool HasSplitSubviewAction(SmallTileId id) noexcept {
        return id == SmallTileId::Wlan ||
               id == SmallTileId::Bluetooth ||
               id == SmallTileId::Hotspot ||
               id == SmallTileId::NightLight ||
               id == SmallTileId::KeepAwake;
    }

    // ------------------------------------------------------------------------
    // Bento Geometry Helpers
    // ------------------------------------------------------------------------
    [[nodiscard]] float GetBentoSmallTileCellWidth() const noexcept {
        const float w = (std::max)(120.0f, GetLocalBounds().Width());
        return (w - kBentoTileColGapDip * 3.0f) * 0.25f;
    }

    [[nodiscard]] RectF GetWlanPillRect(const MainLayoutMetrics& m) const noexcept {
        const float w = (std::max)(120.0f, GetLocalBounds().Width());
        if (!m.show_wlan) {
            return {};
        }
        if (m.show_bt) {
            const float pw = (w - kBentoConnColGapDip) * 0.5f;
            return RectF::FromXYWH(0.0f, 0.0f, pw, kBentoConnRowHeightDip);
        }
        return RectF::FromXYWH(0.0f, 0.0f, w, kBentoConnRowHeightDip);
    }

    [[nodiscard]] RectF GetBtPillRect(const MainLayoutMetrics& m) const noexcept {
        const float w = (std::max)(120.0f, GetLocalBounds().Width());
        if (!m.show_bt) {
            return {};
        }
        if (m.show_wlan) {
            const float pw = (w - kBentoConnColGapDip) * 0.5f;
            return RectF::FromXYWH(pw + kBentoConnColGapDip, 0.0f, pw, kBentoConnRowHeightDip);
        }
        return RectF::FromXYWH(0.0f, 0.0f, w, kBentoConnRowHeightDip);
    }

    [[nodiscard]] static RectF GetConnBadgeRect(const RectF& pill_rc) noexcept {
        const float inset = (pill_rc.Height() - kBentoConnBadgeSizeDip) * 0.5f;
        return RectF::FromXYWH(
            pill_rc.left + inset,
            pill_rc.top + inset,
            kBentoConnBadgeSizeDip,
            kBentoConnBadgeSizeDip);
    }

    [[nodiscard]] static RectF GetConnRowRect(const RectF& pill_rc) noexcept {
        const float left_x = pill_rc.left + 52.0f;
        return RectF::FromXYWH(
            left_x,
            pill_rc.top,
            (std::max)(0.0f, pill_rc.right - left_x),
            pill_rc.Height());
    }

    // ------------------------------------------------------------------------
    // Win11 2x3 Paginated Grid Geometry Helpers
    // ------------------------------------------------------------------------
    [[nodiscard]] static float GetWin11GridWidth(const MainLayoutMetrics& m) noexcept {
        return (std::max)(120.0f, m.flyout_w - m.outer_pad * 2.0f);
    }

    [[nodiscard]] float GetWin11PillWidth(const MainLayoutMetrics& m) const noexcept {
        const float w = GetWin11GridWidth(m);
        return (w - kWin11TileColGapDip * 2.0f) / 3.0f;
    }

    [[nodiscard]] static int GetWin11TotalCapsuleCount(const MainLayoutMetrics& m) noexcept {
        return static_cast<int>(m.visible_tiles.size());
    }

    [[nodiscard]] static int GetWin11PageCount(const MainLayoutMetrics& m) noexcept {
        const int total = GetWin11TotalCapsuleCount(m);
        return (total > 0) ? ((total + kWin11TilesPerPage - 1) / kWin11TilesPerPage) : 0;
    }

    [[nodiscard]] static float GetWin11PageStrideDip(const MainLayoutMetrics& m) noexcept {
        return m.board_h + kWin11TileRowGapDip;
    }

    void EnsureValidWin11Page(const MainLayoutMetrics& m) noexcept {
        const int page_count = GetWin11PageCount(m);
        if (page_count <= 1) {
            win11_current_page_ = 0;
            if (win11_page_anim_ == ui::kInvalidAnimationHandle) {
                win11_scroll_offset_y_ = 0.0f;
            }
            return;
        }
        const int clamped = std::clamp(win11_current_page_, 0, page_count - 1);
        if (clamped != win11_current_page_) {
            win11_current_page_ = clamped;
            if (win11_page_anim_ == ui::kInvalidAnimationHandle) {
                win11_scroll_offset_y_ = static_cast<float>(win11_current_page_) * GetWin11PageStrideDip(m);
            }
        } else if (win11_page_anim_ == ui::kInvalidAnimationHandle) {
            win11_scroll_offset_y_ = static_cast<float>(win11_current_page_) * GetWin11PageStrideDip(m);
        }
    }

    void SetWin11Page(const MainLayoutMetrics& m, int page_index, bool animate) {
        const int page_count = GetWin11PageCount(m);
        if (page_count <= 1) {
            ResetWin11Page();
            Invalidate();
            return;
        }
        const int target_page = std::clamp(page_index, 0, page_count - 1);
        win11_current_page_ = target_page;
        const float target_scroll = static_cast<float>(target_page) * GetWin11PageStrideDip(m);

        if (GetHost() != nullptr && win11_page_anim_ != ui::kInvalidAnimationHandle) {
            GetHost()->GetAnimations().Cancel(win11_page_anim_);
            win11_page_anim_ = ui::kInvalidAnimationHandle;
        }

        if (!animate || GetHost() == nullptr ||
            std::abs(win11_scroll_offset_y_ - target_scroll) < 0.5f) {
            win11_scroll_offset_y_ = target_scroll;
            Invalidate();
            return;
        }

        std::weak_ptr<ui::Widget> weak_self = weak_from_this();
        const float page_step_dip = 1.0f / (std::max)(1.0f, GetHost()->GetScaleFactor());
        win11_page_anim_ = GetHost()->GetAnimations().StartPacedFloat(
            win11_scroll_offset_y_,
            target_scroll,
            200.0f,
            ui::EasingType::EaseOutCubic,
            page_step_dip,
            [weak_self](float val) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<BentoBoardWidget*>(locked.get());
                    self->win11_scroll_offset_y_ = val;
                    self->Invalidate();
                }
            },
            [weak_self, target_scroll](bool completed) {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<BentoBoardWidget*>(locked.get());
                    self->win11_page_anim_ = ui::kInvalidAnimationHandle;
                    if (completed && std::abs(self->win11_scroll_offset_y_ - target_scroll) > 0.01f) {
                        self->win11_scroll_offset_y_ = target_scroll;
                        self->Invalidate();
                    }
                }
            });
    }

    [[nodiscard]] std::optional<int> HitTestWin11PageDot(const MainLayoutMetrics& m, PointF pt) const noexcept {
        const int page_count = GetWin11PageCount(m);
        if (page_count <= 1) {
            return std::nullopt;
        }
        const float grid_w = GetWin11GridWidth(m);
        const float strip_right = (std::max)(grid_w + kWin11PageDotStripExtraDip, GetLocalBounds().Width());
        if (pt.x < grid_w || pt.x > strip_right || pt.y < 0.0f || pt.y > m.board_h) {
            return std::nullopt;
        }
        const float total_h = static_cast<float>(page_count) * kWin11PageDotSpacingDip;
        const float start_y = m.board_h * 0.5f - total_h * 0.5f;
        for (int i = 0; i < page_count; ++i) {
            const float cy = start_y + (static_cast<float>(i) + 0.5f) * kWin11PageDotSpacingDip;
            if (pt.y >= cy - kWin11PageDotSpacingDip * 0.5f &&
                pt.y <= cy + kWin11PageDotSpacingDip * 0.5f) {
                return i;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] RectF GetWin11GridCellRect(const MainLayoutMetrics& m, int grid_slot) const noexcept {
        const float pill_w = GetWin11PillWidth(m);
        const int page = grid_slot / kWin11TilesPerPage;
        const int local_slot = grid_slot % kWin11TilesPerPage;
        const int col = local_slot % kWin11ColsPerPage;
        const int row = local_slot / kWin11ColsPerPage;
        const float x = static_cast<float>(col) * (pill_w + kWin11TileColGapDip);
        const float y = static_cast<float>(page) * GetWin11PageStrideDip(m) +
                        static_cast<float>(row) * (kWin11TileCellHeightDip + kWin11TileRowGapDip);
        return RectF::FromXYWH(x, y, pill_w, kWin11TileCellHeightDip);
    }

    [[nodiscard]] RectF GetSmallTileCellRect(const MainLayoutMetrics& m, int small_slot_index) const noexcept {
        if (m.style == QuickSettingsLayoutStyle::Win11) {
            return GetWin11GridCellRect(m, small_slot_index);
        }
        const float cell_w = GetBentoSmallTileCellWidth();
        const int col = small_slot_index % 4;
        const int row = small_slot_index / 4;
        const float x = static_cast<float>(col) * (cell_w + kBentoTileColGapDip);
        const float y = m.tiles_top_in_board + static_cast<float>(row) * (kBentoTileCellHeightDip + kBentoTileRowGapDip);
        return RectF::FromXYWH(x, y, cell_w, kBentoTileCellHeightDip);
    }

    [[nodiscard]] static int FindVisibleTileSlot(const MainLayoutMetrics& m, SmallTileId id) noexcept {
        for (size_t i = 0; i < m.visible_tiles.size(); ++i) {
            if (m.visible_tiles[i] == id) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    void InvalidateHitTarget(const HitTarget& ht) {
        if (owner_ == nullptr || ht.kind == HitKind::None) {
            return;
        }
        const auto m = owner_->ComputeMainLayoutMetrics();
        RectF rc{};
        switch (ht.kind) {
            case HitKind::WlanCircle:
            case HitKind::WlanRow:
                rc = GetWlanPillRect(m);
                break;
            case HitKind::BtCircle:
            case HitKind::BtRow:
                rc = GetBtPillRect(m);
                break;
            case HitKind::TileIcon:
            case HitKind::TileLabel: {
                const int slot = FindVisibleTileSlot(m, ht.tile_id);
                if (slot >= 0) {
                    rc = GetSmallTileCellRect(m, slot);
                    if (m.style == QuickSettingsLayoutStyle::Win11) {
                        rc.top -= win11_scroll_offset_y_;
                        rc.bottom -= win11_scroll_offset_y_;
                    }
                }
                break;
            }
            case HitKind::Win11PageDot: {
                const float grid_w = GetWin11GridWidth(m);
                rc = RectF::FromXYWH(grid_w + 2.0f, 0.0f, 16.0f, m.board_h);
                break;
            }
            case HitKind::None:
                return;
        }
        if (!rc.IsEmpty()) {
            InvalidateLocalRect(rc.Inflate(2.0f, 2.0f));
        }
    }

    [[nodiscard]] std::optional<int> HitTestWin11PageDotForDrag(
        const MainLayoutMetrics& m,
        PointF pt) const noexcept {
        const int page_count = GetWin11PageCount(m);
        if (page_count <= 1) {
            return std::nullopt;
        }
        const float grid_w = GetWin11GridWidth(m);
        const float strip_right = (std::max)(grid_w + kWin11PageDotStripExtraDip, GetLocalBounds().Width());
        if (pt.x < grid_w - 4.0f || pt.x > strip_right + 14.0f || pt.y < 0.0f || pt.y > m.board_h) {
            return std::nullopt;
        }
        const float total_h = static_cast<float>(page_count) * kWin11PageDotSpacingDip;
        const float start_y = m.board_h * 0.5f - total_h * 0.5f;
        for (int i = 0; i < page_count; ++i) {
            const float cy = start_y + (static_cast<float>(i) + 0.5f) * kWin11PageDotSpacingDip;
            if (pt.y >= cy - kWin11PageDotSpacingDip * 0.5f &&
                pt.y <= cy + kWin11PageDotSpacingDip * 0.5f) {
                return i;
            }
        }
        return std::nullopt;
    }

    void EvaluateWin11CrossPageHoverZone(const MainLayoutMetrics& m, PointF local_pos) {
        if (owner_ == nullptr || !is_dragging_tile_ || m.style != QuickSettingsLayoutStyle::Win11) {
            ResetCrossPageHoverZone();
            return;
        }

        const int page_count = GetWin11PageCount(m);
        CrossPageHoverKind new_hover_kind = CrossPageHoverKind::None;
        int new_dot_target = 0;

        if (page_count > 1) {
            const int cur_page = std::clamp(win11_current_page_, 0, page_count - 1);
            if (const auto dot_hit = HitTestWin11PageDotForDrag(m, local_pos)) {
                if (*dot_hit != cur_page) {
                    new_hover_kind = CrossPageHoverKind::SpecificDot;
                    new_dot_target = *dot_hit;
                }
            } else if (local_pos.y < kWin11TopEdgeFlipZoneDip && cur_page > 0) {
                new_hover_kind = CrossPageHoverKind::PrevPageEdge;
            } else if (local_pos.y > m.board_h - kWin11BottomEdgeFlipZoneDip &&
                       cur_page + 1 < page_count) {
                new_hover_kind = CrossPageHoverKind::NextPageEdge;
            }
        }

        if (new_hover_kind != cross_page_hover_kind_ ||
            (new_hover_kind == CrossPageHoverKind::SpecificDot &&
             new_dot_target != cross_page_hover_dot_target_)) {
            cross_page_hover_kind_ = new_hover_kind;
            cross_page_hover_dot_target_ = new_dot_target;
            cross_page_hover_start_ms_ = ::GetTickCount64();
            owner_->ArmOneShotCrossPageTimer(
                (cross_page_hover_kind_ != CrossPageHoverKind::None)
                    ? static_cast<uint32_t>(kWin11CrossPageHoverDelayMs)
                    : 0u);
            Invalidate();
        }
    }

    void UpdateDraggedTileSlot(PointF local_pos) {
        if (owner_ == nullptr || !drag_tile_.has_value()) {
            return;
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();
        const int visible_count = static_cast<int>(metrics.visible_tiles.size());
        if (visible_count <= 1) {
            return;
        }
        const int cur_slot = FindVisibleTileSlot(metrics, *drag_tile_);
        if (cur_slot < 0) {
            return;
        }

        int target_slot = cur_slot;
        if (metrics.style == QuickSettingsLayoutStyle::Win11) {
            EvaluateWin11CrossPageHoverZone(metrics, local_pos);
            if (cross_page_hover_kind_ == CrossPageHoverKind::SpecificDot) {
                return;
            }
            const int page_count = GetWin11PageCount(metrics);
            const int cur_page = (page_count > 0) ? std::clamp(win11_current_page_, 0, page_count - 1) : 0;
            const int page_start = cur_page * kWin11TilesPerPage;
            const int items_on_page = (std::max)(1, (std::min)(kWin11TilesPerPage, visible_count - page_start));
            const int rows_on_page = (items_on_page + kWin11ColsPerPage - 1) / kWin11ColsPerPage;
            const float pill_w = GetWin11PillWidth(metrics);
            const float col_stride = pill_w + kWin11TileColGapDip;
            const float row_stride = kWin11TileCellHeightDip + kWin11TileRowGapDip;
            const int col = std::clamp(
                static_cast<int>(std::floor((local_pos.x + kWin11TileColGapDip * 0.5f) / col_stride)),
                0,
                kWin11ColsPerPage - 1);
            const int row = std::clamp(
                static_cast<int>(std::floor((local_pos.y + kWin11TileRowGapDip * 0.5f) / row_stride)),
                0,
                rows_on_page - 1);
            const int raw_grid_slot = page_start + row * kWin11ColsPerPage + col;
            target_slot = std::clamp(raw_grid_slot, 0, visible_count - 1);
        } else {
            const float cell_w = GetBentoSmallTileCellWidth();
            const float col_stride = cell_w + kBentoTileColGapDip;
            const float row_stride = kBentoTileCellHeightDip + kBentoTileRowGapDip;
            const int total_rows = (visible_count + 3) / 4;
            const float rel_x = local_pos.x;
            const float rel_y = local_pos.y - metrics.tiles_top_in_board;
            const int col = std::clamp(
                static_cast<int>(std::floor((rel_x + kBentoTileColGapDip * 0.5f) / col_stride)),
                0,
                3);
            const int row = std::clamp(
                static_cast<int>(std::floor((rel_y + kBentoTileRowGapDip * 0.5f) / row_stride)),
                0,
                total_rows - 1);
            target_slot = std::clamp(row * 4 + col, 0, visible_count - 1);
        }

        if (target_slot == cur_slot) {
            return;
        }

        std::vector<SmallTileId> reordered_visible = metrics.visible_tiles;
        const SmallTileId moving = reordered_visible[static_cast<size_t>(cur_slot)];
        reordered_visible.erase(reordered_visible.begin() + cur_slot);
        reordered_visible.insert(reordered_visible.begin() + target_slot, moving);

        size_t vis_cursor = 0;
        for (SmallTileId& slot_id : owner_->small_tile_order_) {
            if (std::find(reordered_visible.begin(), reordered_visible.end(), slot_id) != reordered_visible.end()) {
                slot_id = reordered_visible[vis_cursor++];
            }
        }
    }

    // ------------------------------------------------------------------------
    // Style A Painting: Modern Bento Soft Modules (Large-Radius + External Labels)
    // ------------------------------------------------------------------------
    void PaintBentoBoard(const PaintContext& ctx, const MainLayoutMetrics& metrics) {
        const float op = ctx.accumulated_opacity;
        const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const ColorRgba text_sec_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
        const ColorRgba text_dis_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextDisabled);
        const ColorRgba accent_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        const ColorRgba accent_txt_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
        const ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus).WithAlpha(op);
        const bool is_dark = (text_pri_raw.r > 0.5f);
        const bool show_kb_focus =
            IsFocused() && (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());
        const int conn_count = (metrics.show_wlan ? 1 : 0) + (metrics.show_bt ? 1 : 0);
        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        const RectF win_bounds = GetWindowBounds();
        const RectF local_clip = has_clip
            ? ctx.clip_rect_dip.Offset(-win_bounds.left, -win_bounds.top).Inflate(2.0f, 2.0f)
            : RectF{};
        if (!metrics.show_wlan) {
            wlan_sub_truncated_ = false;
            wlan_live_tooltip_.clear();
        }
        if (!metrics.show_bt) {
            bt_sub_truncated_ = false;
            bt_live_tooltip_.clear();
        }

        auto* fmt_conn_single = ctx.brushes->GetOrCreateTextFormat(
            L"", 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
        auto* fmt_conn_title = ctx.brushes->GetOrCreateTextFormat(
            L"", 13.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
        auto* fmt_conn_sub = ctx.brushes->GetOrCreateTextFormat(
            L"", 11.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
        auto* fmt_tile_label = ctx.brushes->GetOrCreateTextFormat(
            L"", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);
        auto* fmt_tile_label_left = ctx.brushes->GetOrCreateTextFormat(
            L"", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, DWRITE_WORD_WRAPPING_NO_WRAP);

        auto draw_text = [&](std::wstring_view text,
                             IDWriteTextFormat* fmt,
                             const RectF& rc,
                             const ColorRgba& col,
                             bool* out_trimmed = nullptr) {
            if (out_trimmed != nullptr) {
                *out_trimmed = false;
            }
            if (text.empty() || fmt == nullptr || rc.Width() <= 1.0f || rc.Height() <= 1.0f) {
                return;
            }
            if (auto layout = ctx.brushes->GetOrCreateTextLayout(text, fmt, rc.Width(), rc.Height(), true)) {
                if (out_trimmed != nullptr) {
                    DWRITE_LINE_METRICS lm{};
                    UINT32 line_count = 0;
                    if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &line_count)) && line_count > 0) {
                        *out_trimmed = (lm.isTrimmed != FALSE);
                    }
                }
                if (auto* br = ctx.brushes->GetOrCreateSolidBrush(col)) {
                    ctx.dc->DrawTextLayout(D2D1::Point2F(rc.left, rc.top), layout.Get(), br);
                }
            }
        };

        auto draw_conn_card = [&](const RectF& pill_rc,
                                  int focus_idx,
                                  HitKind badge_kind,
                                  HitKind row_kind,
                                  FluentIconGlyph icon,
                                  std::wstring_view title,
                                  std::wstring_view live_subtitle,
                                  bool is_on,
                                  bool* out_sub_trimmed) {
            const bool c_hov = !is_dragging_tile_ && (hovered_hit_.kind == badge_kind);
            const bool c_prs = !is_dragging_tile_ && (pressed_left_hit_.kind == badge_kind);
            const bool r_hov = !is_dragging_tile_ && (hovered_hit_.kind == row_kind);
            const bool r_prs = !is_dragging_tile_ && (pressed_left_hit_.kind == row_kind);

            // Softly elevate the entire card when hovering/pressing the right drill-in zone (zero boxy inner patches)
            const ColorRgba card_bg = qs_style::ResolveCardFill(is_dark, r_hov, r_prs, op);
            ctx.brushes->FillRoundedRectZeroCurve(
                ctx.dc,
                ctx.scale_factor,
                D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                kBentoConnCardRadiusDip,
                card_bg);

            // Left 40x40 circular toggle button
            const RectF badge_rc = GetConnBadgeRect(pill_rc);
            const ColorRgba c_bg = is_on
                ? qs_style::ResolveActiveFill(accent_raw, c_hov, c_prs, op)
                : qs_style::ResolveCircleOffFill(is_dark, c_hov, c_prs, op);
            ctx.brushes->FillRoundedRectZeroCurve(
                ctx.dc,
                ctx.scale_factor,
                D2D1::RectF(badge_rc.left, badge_rc.top, badge_rc.right, badge_rc.bottom),
                badge_rc.Width() * 0.5f,
                c_bg);
            const ColorRgba c_fg = is_on ? accent_txt_raw.WithAlpha(op) : text_pri_raw.WithAlpha(op);
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(c_fg)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, icon, badge_rc, br, 17.0f);
            }

            // Right info & drill-in area
            const float text_x = pill_rc.left + 58.0f;
            const float text_w = (std::max)(12.0f, pill_rc.right - 24.0f - text_x);
            if (!live_subtitle.empty()) {
                draw_text(title, fmt_conn_title, RectF::FromXYWH(text_x, pill_rc.top + 12.0f, text_w, 18.0f), text_pri_raw.WithAlpha(op));
                draw_text(live_subtitle, fmt_conn_sub, RectF::FromXYWH(text_x, pill_rc.top + 31.0f, text_w, 16.0f), text_sec_raw.WithAlpha(op), out_sub_trimmed);
            } else {
                draw_text(title, fmt_conn_single, RectF::FromXYWH(text_x, pill_rc.top, text_w, pill_rc.Height()), text_pri_raw.WithAlpha(op));
            }

            const RectF chev_rc = RectF::FromXYWH(pill_rc.right - 22.0f, pill_rc.Center().y - 7.0f, 10.0f, 14.0f);
            const float chev_a = (r_hov || r_prs) ? 0.88f : 0.54f;
            if (auto* chev_br = ctx.brushes->GetOrCreateSolidBrush(text_sec_raw.WithAlpha(chev_a * op))) {
                ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::ChevronRight, chev_rc, chev_br, 9.5f);
            }

            if (show_kb_focus && kb_focus_index_ == focus_idx) {
                if (auto* fb = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                    const float focus_r = (std::max)(0.0f, kBentoConnCardRadiusDip - 0.75f);
                    ctx.dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(pill_rc.left + 0.75f, pill_rc.top + 0.75f, pill_rc.right - 0.75f, pill_rc.bottom - 0.75f),
                            focus_r,
                            focus_r),
                        fb,
                        1.5f);
                }
            }
        };

        int next_conn_focus = 0;
        if (metrics.show_wlan) {
            const int wlan_focus = next_conn_focus++;
            const RectF wlan_rc = GetWlanPillRect(metrics);
            if (!has_clip || wlan_rc.Intersects(local_clip)) {
                wlan_sub_truncated_ = false;
                std::wstring wlan_live;
                if (owner_->radio_snapshot_.wlan_enabled &&
                    owner_->radio_snapshot_.wlan_connected &&
                    !owner_->radio_snapshot_.wlan_ssid.empty()) {
                    wlan_live = owner_->radio_snapshot_.wlan_ssid;
                }
                wlan_live_tooltip_ = wlan_live;
                const FluentIconGlyph wlan_glyph =
                    (owner_->radio_snapshot_.wlan_enabled && owner_->radio_snapshot_.wlan_connected)
                        ? core::ResolveWifiSignalGlyph(owner_->radio_snapshot_.wlan_signal_quality)
                        : FluentIconGlyph::Wifi;
                draw_conn_card(
                    wlan_rc,
                    wlan_focus,
                    HitKind::WlanCircle,
                    HitKind::WlanRow,
                    wlan_glyph,
                    L"WLAN",
                    wlan_live,
                    owner_->radio_snapshot_.wlan_enabled,
                    &wlan_sub_truncated_);
            }
        }

        if (metrics.show_bt) {
            const int bt_focus = next_conn_focus++;
            const RectF bt_rc = GetBtPillRect(metrics);
            if (!has_clip || bt_rc.Intersects(local_clip)) {
                bt_sub_truncated_ = false;
                std::wstring bt_live;
                if (owner_->bluetooth_snapshot_.enabled &&
                    !owner_->bluetooth_snapshot_.primary_connected_name.empty()) {
                    bt_live = owner_->bluetooth_snapshot_.primary_connected_name;
                    if (owner_->bluetooth_snapshot_.connected_count > 1) {
                        bt_live += std::format(L" (+{})", owner_->bluetooth_snapshot_.connected_count - 1);
                    }
                }
                bt_live_tooltip_ = bt_live;
                draw_conn_card(
                    bt_rc,
                    bt_focus,
                    HitKind::BtCircle,
                    HitKind::BtRow,
                    FluentIconGlyph::Bluetooth,
                    TrZhEnC(L"蓝牙", L"Bluetooth"),
                    bt_live,
                    owner_->bluetooth_snapshot_.enabled,
                    &bt_sub_truncated_);
            }
        }

        // 4-Column Minimalist Modular Tiles (78x52 R=12 pure-icon tile + external label below)
        auto paint_bento_mini_card = [&](SmallTileId id, const RectF& cell, bool floating_drag, int focus_idx) {
            const TileVisualInfo info = ResolveTileVisualInfo(id);

            const bool icon_hov = !is_dragging_tile_ && info.is_enabled &&
                (hovered_hit_.kind == HitKind::TileIcon && hovered_hit_.tile_id == id);
            const bool icon_prs = !is_dragging_tile_ && info.is_enabled &&
                (pressed_left_hit_.kind == HitKind::TileIcon && pressed_left_hit_.tile_id == id);
            const bool sub_hov = !is_dragging_tile_ && info.is_enabled &&
                (hovered_hit_.kind == HitKind::TileLabel && hovered_hit_.tile_id == id);
            const bool sub_prs = !is_dragging_tile_ && info.is_enabled &&
                (pressed_left_hit_.kind == HitKind::TileLabel && pressed_left_hit_.tile_id == id);

            const bool body_hov = icon_hov || (!info.split_toggle_and_subview && sub_hov) || floating_drag;
            const bool body_prs = icon_prs || (!info.split_toggle_and_subview && sub_prs);

            const RectF body_rc = RectF::FromXYWH(cell.left, cell.top, cell.Width(), kBentoTileBodyHeightDip);
            const float body_op = floating_drag ? (op * 0.96f) : op;
            const float active_bg_op = info.is_enabled ? body_op : (body_op * 0.50f);

            const ColorRgba body_bg = info.is_active
                ? qs_style::ResolveActiveFill(accent_raw, body_hov, body_prs, active_bg_op)
                : qs_style::ResolveCardFill(is_dark, body_hov, body_prs, body_op);
            ctx.brushes->FillRoundedRectZeroCurve(
                ctx.dc,
                ctx.scale_factor,
                D2D1::RectF(body_rc.left, body_rc.top, body_rc.right, body_rc.bottom),
                kBentoTileBodyRadiusDip,
                body_bg);

            // Pure centered icon inside the soft tile
            const ColorRgba glyph_col = info.is_active
                ? accent_txt_raw.WithAlpha(info.is_enabled ? op : (op * 0.55f))
                : (info.is_enabled ? text_pri_raw.WithAlpha(op) : text_dis_raw.WithAlpha(op));
            if (auto* br = ctx.brushes->GetOrCreateSolidBrush(glyph_col)) {
                ctx.brushes->DrawIconGlyph(ctx.dc, info.glyph, body_rc, br, 18.0f);
            }

            // External lightweight label below tile
            const RectF label_rc = RectF::FromXYWH(
                cell.left,
                cell.top + kBentoTileBodyHeightDip + kBentoTileLabelGapDip,
                cell.Width(),
                kBentoTileLabelHeightDip);

            // Subtle full-pill hover feedback on split-tile label zone (indicates subview entry cleanly)
            if (info.split_toggle_and_subview && (sub_hov || sub_prs)) {
                const ColorRgba sub_bg = qs_style::ResolveSubtleHoverFill(is_dark, sub_hov, sub_prs, op);
                const RectF lbl_pill = RectF::FromXYWH(
                    cell.left + 2.0f,
                    label_rc.top - 1.0f,
                    (std::max)(8.0f, cell.Width() - 4.0f),
                    label_rc.Height() + 2.0f);
                const float pill_r = lbl_pill.Height() * 0.5f;
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    D2D1::RectF(lbl_pill.left, lbl_pill.top, lbl_pill.right, lbl_pill.bottom),
                    pill_r,
                    sub_bg);
            }

            const float lbl_alpha = info.is_active
                ? 0.96f
                : ((body_hov || sub_hov) ? 0.94f : 0.76f);
            const ColorRgba lbl_col = info.is_enabled
                ? text_pri_raw.WithAlpha(lbl_alpha * op)
                : text_dis_raw.WithAlpha(op);

            if (info.split_toggle_and_subview && fmt_tile_label_left != nullptr) {
                const float chev_w = 8.5f;
                const float gap = 2.0f;
                const float max_text_w = (std::max)(12.0f, label_rc.Width() - chev_w - gap - 4.0f);
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(info.label, fmt_tile_label_left, max_text_w, label_rc.Height(), true)) {
                    DWRITE_TEXT_METRICS tm{};
                    layout->GetMetrics(&tm);
                    const float text_w = (std::min)(tm.widthIncludingTrailingWhitespace, max_text_w);
                    const float total_w = text_w + gap + chev_w;
                    const float start_x = label_rc.left + (std::max)(0.0f, (label_rc.Width() - total_w) * 0.5f);
                    if (auto* br = ctx.brushes->GetOrCreateSolidBrush(lbl_col)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(start_x, label_rc.top), layout.Get(), br);
                    }
                    const float chev_a = (sub_hov || sub_prs) ? 0.90f : 0.46f;
                    const ColorRgba chev_col = info.is_enabled
                        ? text_pri_raw.WithAlpha(chev_a * op)
                        : text_dis_raw.WithAlpha(op);
                    if (auto* chev_br = ctx.brushes->GetOrCreateSolidBrush(chev_col)) {
                        const RectF chev_rc = RectF::FromXYWH(
                            start_x + text_w + gap,
                            label_rc.top + (label_rc.Height() - 10.0f) * 0.5f + 0.5f,
                            chev_w,
                            10.0f);
                        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::ChevronRight, chev_rc, chev_br, 8.5f);
                    }
                }
            } else {
                bool* trim_out = (!floating_drag && id == SmallTileId::Cast) ? &cast_label_truncated_ : nullptr;
                draw_text(info.label, fmt_tile_label, label_rc, lbl_col, trim_out);
            }

            if (!floating_drag && show_kb_focus && kb_focus_index_ == focus_idx) {
                if (auto* fb = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                    const float focus_r = (std::max)(0.0f, kBentoTileBodyRadiusDip - 0.75f);
                    ctx.dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(body_rc.left + 0.75f, body_rc.top + 0.75f, body_rc.right - 0.75f, body_rc.bottom - 0.75f),
                            focus_r,
                            focus_r),
                        fb,
                        1.5f);
                }
            }
        };

        for (size_t i = 0; i < metrics.visible_tiles.size(); ++i) {
            const SmallTileId id = metrics.visible_tiles[i];
            const RectF cell = GetSmallTileCellRect(metrics, static_cast<int>(i));
            if (has_clip && !cell.Intersects(local_clip)) {
                continue;
            }
            if (is_dragging_tile_ && drag_tile_.has_value() && *drag_tile_ == id) {
                const ColorRgba slot_bg = ColorRgba{
                    accent_raw.r, accent_raw.g, accent_raw.b, (is_dark ? 0.18f : 0.14f) * op};
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    D2D1::RectF(cell.left, cell.top, cell.right, cell.top + kBentoTileBodyHeightDip),
                    kBentoTileBodyRadiusDip,
                    slot_bg);
                continue;
            }
            paint_bento_mini_card(id, cell, false, conn_count + static_cast<int>(i));
        }

        if (is_dragging_tile_ && drag_tile_.has_value()) {
            const RectF local = GetLocalBounds();
            const float cell_w = GetBentoSmallTileCellWidth();
            const float fx = std::clamp(drag_cursor_pt_.x - drag_grab_offset_.x, -6.0f, local.Width() - cell_w + 6.0f);
            const float fy = std::clamp(
                drag_cursor_pt_.y - drag_grab_offset_.y,
                metrics.tiles_top_in_board - 8.0f,
                local.Height() - kBentoTileCellHeightDip + 8.0f);
            paint_bento_mini_card(*drag_tile_, RectF::FromXYWH(fx, fy, cell_w, kBentoTileCellHeightDip), true, -1);
        }
    }

    // ------------------------------------------------------------------------
    // Style B Painting: Classic Win11 3-Column Split-Capsule Grid
    // ------------------------------------------------------------------------
    void PaintWin11Board(const PaintContext& ctx, const MainLayoutMetrics& metrics) {
        const float op = ctx.accumulated_opacity;
        const ColorRgba text_pri_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        const ColorRgba text_dis_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextDisabled);
        const ColorRgba accent_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
        const ColorRgba accent_txt_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::AccentText);
        const ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus).WithAlpha(op);
        const bool is_dark = (text_pri_raw.r > 0.5f);
        const bool show_kb_focus =
            IsFocused() && (GetHost() != nullptr && GetHost()->IsFocusFromKeyboard());

        auto* fmt_label = ctx.brushes->GetOrCreateTextFormat(
            L"", 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, DWRITE_WORD_WRAPPING_NO_WRAP);

        auto paint_win11_capsule = [&](const RectF& cell,
                                       FluentIconGlyph glyph,
                                       std::wstring_view label,
                                       bool is_active,
                                       bool is_enabled,
                                       bool has_chevron,
                                       bool split_zones,
                                       bool left_hov,
                                       bool left_prs,
                                       bool right_hov,
                                       bool right_prs,
                                       bool floating_drag,
                                       bool kb_focused) {
            const float eff_op = op * (is_enabled ? (floating_drag ? 0.96f : 1.0f) : 0.48f);
            const RectF body = RectF::FromXYWH(cell.left, cell.top, cell.Width(), kWin11PillHeightDip);
            const D2D1_RECT_F body_rect = D2D1::RectF(body.left, body.top, body.right, body.bottom);

            auto resolve_zone_bg = [&](bool hov, bool prs) noexcept -> ColorRgba {
                if (is_active) {
                    return qs_style::ResolveActiveFill(accent_raw, hov, prs, eff_op);
                }
                return qs_style::ResolveCardFill(is_dark, hov, prs, eff_op);
            };

            if (!split_zones || (!left_hov && !left_prs && !right_hov && !right_prs)) {
                const bool any_hov = left_hov || right_hov || floating_drag;
                const bool any_prs = left_prs || right_prs;
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    body_rect,
                    kWin11PillRadiusDip,
                    resolve_zone_bg(any_hov, any_prs));
            } else {
                const float chev_w = (std::min)(kWin11ChevronZoneWidthDip, body.Width() * 0.40f);
                const float split_x = body.right - chev_w;
                const ColorRgba left_bg = resolve_zone_bg(left_hov, left_prs);
                const ColorRgba right_bg = resolve_zone_bg(right_hov, right_prs);

                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(body.left, body.top, split_x, body.bottom),
                    ctx.scale_factor);
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    body_rect,
                    kWin11PillRadiusDip,
                    left_bg);
                ctx.dc->PopAxisAlignedClip();

                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(split_x, body.top, body.right, body.bottom),
                    ctx.scale_factor);
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    body_rect,
                    kWin11PillRadiusDip,
                    right_bg);
                ctx.dc->PopAxisAlignedClip();
            }

            const ColorRgba fg_col = is_active
                ? accent_txt_raw.WithAlpha(eff_op)
                : (is_enabled ? text_pri_raw.WithAlpha(eff_op) : text_dis_raw.WithAlpha(op));
            ID2D1SolidColorBrush* fg_br = ctx.brushes->GetOrCreateSolidBrush(fg_col);

            if (has_chevron) {
                const float chev_w = (std::min)(kWin11ChevronZoneWidthDip, body.Width() * 0.40f);
                const float split_x = body.right - chev_w;
                if (split_zones) {
                    const ColorRgba sep_col = is_active
                        ? accent_txt_raw.WithAlpha(0.24f * eff_op)
                        : (is_dark ? ColorRgba{1.0f, 1.0f, 1.0f, 0.10f * eff_op}
                                   : ColorRgba{0.0f, 0.0f, 0.0f, 0.08f * eff_op});
                    if (auto* sep_br = ctx.brushes->GetOrCreateSolidBrush(sep_col)) {
                        const float snapped_x = LayoutEngine::SnapDipToPixel(split_x, ctx.dpi);
                        ctx.dc->DrawLine(
                            D2D1::Point2F(snapped_x, body.top + 9.0f),
                            D2D1::Point2F(snapped_x, body.bottom - 9.0f),
                            sep_br,
                            1.0f);
                    }
                }
                if (fg_br != nullptr) {
                    const RectF icon_rc = RectF::FromXYWH(
                        body.left + 2.0f,
                        body.top,
                        (std::max)(16.0f, (split_x - body.left) - 2.0f),
                        body.Height());
                    ctx.brushes->DrawIconGlyph(ctx.dc, glyph, icon_rc, fg_br, 17.5f);

                    const RectF chev_rc = RectF::FromXYWH(split_x, body.top, chev_w, body.Height());
                    ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::ChevronRight, chev_rc, fg_br, 10.0f);
                }
            } else if (fg_br != nullptr) {
                ctx.brushes->DrawIconGlyph(ctx.dc, glyph, body, fg_br, 17.5f);
            }

            if (!floating_drag && kb_focused) {
                if (auto* fb = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                    ctx.dc->DrawRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(body.left + 0.75f, body.top + 0.75f, body.right - 0.75f, body.bottom - 0.75f),
                            kWin11PillRadiusDip - 0.5f,
                            kWin11PillRadiusDip - 0.5f),
                        fb,
                        1.5f);
                }
            }

            // External centered label below 48 DIP pill
            if (!label.empty() && fmt_label != nullptr) {
                const RectF lbl_rc = RectF::FromXYWH(
                    cell.left,
                    cell.top + kWin11TileLabelTopDip,
                    cell.Width(),
                    kWin11TileLabelHeightDip);
                if (auto layout = ctx.brushes->GetOrCreateTextLayout(label, fmt_label, lbl_rc.Width(), lbl_rc.Height(), true)) {
                    const ColorRgba lbl_col = is_enabled
                        ? text_pri_raw.WithAlpha(op)
                        : text_dis_raw.WithAlpha(op);
                    if (auto* lb = ctx.brushes->GetOrCreateSolidBrush(lbl_col)) {
                        ctx.dc->DrawTextLayout(D2D1::Point2F(lbl_rc.left, lbl_rc.top), layout.Get(), lb);
                    }
                }
            }
        };

        EnsureValidWin11Page(metrics);
        const float grid_w = GetWin11GridWidth(metrics);
        const float scroll_y = win11_scroll_offset_y_;
        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        const RectF win_bounds = GetWindowBounds();
        const RectF local_clip = has_clip
            ? ctx.clip_rect_dip.Offset(-win_bounds.left, -win_bounds.top).Inflate(2.0f, 2.0f)
            : RectF{};

        auto get_scrolled_cell = [&](int slot) noexcept -> RectF {
            RectF rc = GetWin11GridCellRect(metrics, slot);
            rc.top -= scroll_y;
            rc.bottom -= scroll_y;
            return rc;
        };

        core::PushPixelSnappedClip(
            ctx.dc,
            D2D1::RectF(0.0f, 0.0f, grid_w, metrics.board_h),
            ctx.scale_factor);

        int grid_slot = 0;
        for (size_t i = 0; i < metrics.visible_tiles.size(); ++i, ++grid_slot) {
            const SmallTileId id = metrics.visible_tiles[i];
            const RectF cell = get_scrolled_cell(grid_slot);
            if (cell.bottom < -2.0f || cell.top > metrics.board_h + 2.0f) {
                continue;
            }
            if (has_clip && !cell.Intersects(local_clip)) {
                continue;
            }
            if (is_dragging_tile_ && drag_tile_.has_value() && *drag_tile_ == id) {
                const ColorRgba slot_bg = ColorRgba{
                    accent_raw.r, accent_raw.g, accent_raw.b, (is_dark ? 0.18f : 0.14f) * op};
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    D2D1::RectF(cell.left, cell.top, cell.right, cell.top + kWin11PillHeightDip),
                    kWin11PillRadiusDip,
                    slot_bg);
                continue;
            }
            const TileVisualInfo info = ResolveTileVisualInfo(id);
            const bool l_hov = !is_dragging_tile_ && info.is_enabled &&
                (hovered_hit_.kind == HitKind::TileIcon && hovered_hit_.tile_id == id);
            const bool l_prs = !is_dragging_tile_ && info.is_enabled &&
                (pressed_left_hit_.kind == HitKind::TileIcon && pressed_left_hit_.tile_id == id);
            const bool r_hov = !is_dragging_tile_ && info.is_enabled &&
                (hovered_hit_.kind == HitKind::TileLabel && hovered_hit_.tile_id == id);
            const bool r_prs = !is_dragging_tile_ && info.is_enabled &&
                (pressed_left_hit_.kind == HitKind::TileLabel && pressed_left_hit_.tile_id == id);
            paint_win11_capsule(
                cell,
                info.glyph,
                info.label,
                info.is_active,
                info.is_enabled,
                info.has_subview,
                info.split_toggle_and_subview,
                l_hov,
                l_prs,
                r_hov,
                r_prs,
                false,
                show_kb_focus && kb_focus_index_ == grid_slot);
        }

        ctx.dc->PopAxisAlignedClip();

        // Right-side vertical pagination indicator dots (Win11 24H2 / StartPinnedGridView style)
        const int page_count = GetWin11PageCount(metrics);
        if (page_count > 1 && (!has_clip || local_clip.right >= grid_w + 2.0f)) {
            const float cx = grid_w + 9.0f;
            const float total_h = static_cast<float>(page_count) * kWin11PageDotSpacingDip;
            const float start_y = metrics.board_h * 0.5f - total_h * 0.5f;
            const ColorRgba text_sec_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
            for (int i = 0; i < page_count; ++i) {
                const float cy = start_y + (static_cast<float>(i) + 0.5f) * kWin11PageDotSpacingDip;
                const bool is_active = (i == win11_current_page_);
                const bool is_drag_target_dot =
                    is_dragging_tile_ &&
                    ((cross_page_hover_kind_ == CrossPageHoverKind::SpecificDot &&
                      cross_page_hover_dot_target_ == i) ||
                     (cross_page_hover_kind_ == CrossPageHoverKind::PrevPageEdge &&
                      i == win11_current_page_ - 1) ||
                     (cross_page_hover_kind_ == CrossPageHoverKind::NextPageEdge &&
                      i == win11_current_page_ + 1));
                const bool is_hov =
                    (hovered_hit_.kind == HitKind::Win11PageDot && hovered_hit_.page_index == i) ||
                    is_drag_target_dot;
                const float half_w = is_active ? 2.75f : (is_hov ? 2.75f : 2.1f);
                const float half_h = is_active ? 6.0f : (is_hov ? 3.25f : 2.1f);
                const ColorRgba dot_col = is_active
                    ? accent_raw.WithAlpha(op)
                    : (is_hov ? text_pri_raw.WithAlpha(op)
                              : text_sec_raw.WithAlpha(0.68f * op));
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    D2D1::RectF(cx - half_w, cy - half_h, cx + half_w, cy + half_h),
                    half_w,
                    dot_col);
            }
        }

        if (is_dragging_tile_ && drag_tile_.has_value()) {
            const float pill_w = GetWin11PillWidth(metrics);
            const float fx = std::clamp(drag_cursor_pt_.x - drag_grab_offset_.x, -6.0f, grid_w - pill_w + 6.0f);
            const float fy = std::clamp(
                drag_cursor_pt_.y - drag_grab_offset_.y,
                -6.0f,
                metrics.board_h - kWin11TileCellHeightDip + 6.0f);
            const TileVisualInfo info = ResolveTileVisualInfo(*drag_tile_);
            paint_win11_capsule(
                RectF::FromXYWH(fx, fy, pill_w, kWin11TileCellHeightDip),
                info.glyph,
                info.label,
                info.is_active,
                info.is_enabled,
                info.has_subview,
                info.split_toggle_and_subview,
                true,
                false,
                false,
                false,
                true,
                false);
        }
    }

    [[nodiscard]] TileVisualInfo ResolveTileVisualInfo(SmallTileId id) const {
        TileVisualInfo info{};
        switch (id) {
            case SmallTileId::Wlan: {
                info.glyph = (owner_->radio_snapshot_.wlan_enabled && owner_->radio_snapshot_.wlan_connected)
                    ? core::ResolveWifiSignalGlyph(owner_->radio_snapshot_.wlan_signal_quality)
                    : FluentIconGlyph::Wifi;
                info.is_active = owner_->radio_snapshot_.wlan_enabled;
                info.has_subview = true;
                info.split_toggle_and_subview = true;
                if (owner_->radio_snapshot_.wlan_enabled &&
                    owner_->radio_snapshot_.wlan_connected &&
                    !owner_->radio_snapshot_.wlan_ssid.empty()) {
                    info.label = owner_->radio_snapshot_.wlan_ssid;
                } else {
                    info.label = L"WLAN";
                }
                break;
            }
            case SmallTileId::Bluetooth: {
                info.glyph = FluentIconGlyph::Bluetooth;
                info.is_active = owner_->bluetooth_snapshot_.enabled;
                info.has_subview = true;
                info.split_toggle_and_subview = true;
                if (owner_->bluetooth_snapshot_.enabled &&
                    !owner_->bluetooth_snapshot_.primary_connected_name.empty()) {
                    info.label = owner_->bluetooth_snapshot_.primary_connected_name;
                } else {
                    info.label = TrZhEnC(L"蓝牙", L"Bluetooth");
                }
                break;
            }
            case SmallTileId::Hotspot: {
                info.glyph = FluentIconGlyph::MobileHotspot;
                info.is_active = owner_->radio_snapshot_.hotspot_enabled;
                info.has_subview = true;
                info.split_toggle_and_subview = true;
                if (info.is_active && owner_->radio_snapshot_.hotspot_client_count > 0) {
                    const uint32_t max_c = (owner_->radio_snapshot_.hotspot_max_client_count > 0)
                        ? owner_->radio_snapshot_.hotspot_max_client_count
                        : 8u;
                    info.label = (I18n::GetLanguage() == Language::EnUS)
                        ? std::format(L"{}/{}", owner_->radio_snapshot_.hotspot_client_count, max_c)
                        : std::format(L"已连{}台", owner_->radio_snapshot_.hotspot_client_count);
                } else {
                    info.label = TrZhEnC(L"移动热点", L"Hotspot");
                }
                break;
            }
            case SmallTileId::Airplane: {
                info.glyph = FluentIconGlyph::AirplaneMode;
                info.is_active = owner_->radio_snapshot_.airplane_mode_enabled;
                info.has_subview = false;
                info.split_toggle_and_subview = false;
                info.label = TrZhEnC(L"飞行模式", L"Airplane");
                break;
            }
            case SmallTileId::NightLight: {
                info.glyph = FluentIconGlyph::NightLight;
                info.is_active = owner_->night_light_snapshot_.enabled;
                info.has_subview = true;
                info.split_toggle_and_subview = true;
                if (info.is_active) {
                    const int32_t k = (owner_->night_light_snapshot_.temperature_kelvin > 0)
                        ? owner_->night_light_snapshot_.temperature_kelvin
                        : NightLightService::StrengthPercentToKelvin(owner_->night_light_snapshot_.strength_percent);
                    info.label = std::format(L"{}K", k);
                } else {
                    info.label = TrZhEnC(L"夜间模式", L"Night light");
                }
                break;
            }
            case SmallTileId::KeepAwake: {
                info.glyph = FluentIconGlyph::KeepAwake;
                info.is_active = owner_->keep_awake_snapshot_.IsActive();
                info.has_subview = true;
                info.split_toggle_and_subview = true;
                if (owner_->keep_awake_snapshot_.mode == os::KeepAwakeMode::Indefinite) {
                    info.label = TrZhEnC(L"一直唤醒", L"Always");
                } else if (owner_->keep_awake_snapshot_.mode == os::KeepAwakeMode::Interval) {
                    const uint32_t mins = (std::max)(1u, owner_->keep_awake_snapshot_.remaining_minutes);
                    info.label = (I18n::GetLanguage() == Language::EnUS)
                        ? std::format(L"{}m", mins)
                        : std::format(L"剩{}分", mins);
                } else {
                    info.label = TrZhEnC(L"保持唤醒", L"Keep awake");
                }
                break;
            }
            case SmallTileId::Project: {
                info.has_subview = true;
                info.split_toggle_and_subview = false;
                switch (owner_->current_projection_mode_) {
                    case ProjectionTopologyMode::Clone:
                        info.glyph = FluentIconGlyph::DuplicateScreen;
                        info.is_active = true;
                        info.label = TrZhEnC(L"复制", L"Duplicate");
                        break;
                    case ProjectionTopologyMode::Extend:
                        info.glyph = FluentIconGlyph::ProjectScreen;
                        info.is_active = true;
                        info.label = TrZhEnC(L"扩展", L"Extend");
                        break;
                    case ProjectionTopologyMode::External:
                        info.glyph = FluentIconGlyph::SecondScreen;
                        info.is_active = true;
                        info.label = TrZhEnC(L"仅第二屏", L"Second");
                        break;
                    case ProjectionTopologyMode::Internal:
                    default:
                        info.glyph = FluentIconGlyph::ProjectScreen;
                        info.is_active = false;
                        info.label = TrZhEnC(L"投影", L"Project");
                        break;
                }
                break;
            }
            case SmallTileId::Cast: {
                info.glyph = FluentIconGlyph::CastConnect;
                info.has_subview = true;
                info.split_toggle_and_subview = false;
                const bool connected = (owner_->cast_snapshot_.session_state == os::CastSessionState::Connected);
                const bool connecting = (owner_->cast_snapshot_.session_state == os::CastSessionState::Connecting);
                info.is_active = connected || connecting;
                if (connected && !owner_->cast_snapshot_.active_device_name.empty()) {
                    info.label = owner_->cast_snapshot_.active_device_name;
                } else if (connecting) {
                    info.label = TrZhEnC(L"连接中", L"Connecting");
                } else {
                    info.label = TrZhEnC(L"投放", L"Cast");
                }
                break;
            }
            case SmallTileId::EnergySaver: {
                info.glyph = FluentIconGlyph::BatterySaver;
                info.is_active = owner_->battery_saver_active_;
                info.has_subview = false;
                info.split_toggle_and_subview = false;
                info.label = TrZhEnC(L"节电模式", L"Energy saver");
                break;
            }
            case SmallTileId::RotationLock: {
                info.glyph = FluentIconGlyph::RotationLock;
                info.is_enabled = owner_->rotation_can_toggle_;
                info.is_active = owner_->rotation_can_toggle_ && owner_->rotation_locked_;
                info.has_subview = false;
                info.split_toggle_and_subview = false;
                info.label = TrZhEnC(L"旋转锁定", L"Rotation");
                break;
            }
            case SmallTileId::Accessibility: {
                info.glyph = FluentIconGlyph::Accessibility;
                info.is_active = false;
                info.has_subview = true;
                info.split_toggle_and_subview = false;
                info.label = TrZhEnC(L"辅助功能", L"Accessibility");
                break;
            }
        }
        return info;
    }

    [[nodiscard]] HitTarget HitTestPoint(PointF pt) const noexcept {
        if (owner_ == nullptr) {
            return {};
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();

        if (metrics.style == QuickSettingsLayoutStyle::Win11) {
            if (const auto dot_hit = HitTestWin11PageDot(metrics, pt)) {
                return HitTarget{HitKind::Win11PageDot, SmallTileId::Hotspot, *dot_hit};
            }
            const float grid_w = GetWin11GridWidth(metrics);
            if (pt.x < 0.0f || pt.x > grid_w || pt.y < 0.0f || pt.y > metrics.board_h) {
                return {};
            }
            auto get_scrolled_cell = [&](int slot) noexcept -> RectF {
                RectF rc = GetWin11GridCellRect(metrics, slot);
                rc.top -= win11_scroll_offset_y_;
                rc.bottom -= win11_scroll_offset_y_;
                return rc;
            };
            int grid_slot = 0;
            for (size_t i = 0; i < metrics.visible_tiles.size(); ++i, ++grid_slot) {
                const RectF cell = get_scrolled_cell(grid_slot);
                const RectF body = RectF::FromXYWH(cell.left, cell.top, cell.Width(), kWin11PillHeightDip);
                if (body.bottom > 0.0f && body.top < metrics.board_h && body.Contains(pt)) {
                    const SmallTileId id = metrics.visible_tiles[i];
                    if (HasSplitSubviewAction(id)) {
                        const float chev_w = (std::min)(kWin11ChevronZoneWidthDip, body.Width() * 0.40f);
                        if (pt.x >= body.right - chev_w) {
                            return {HitKind::TileLabel, id};
                        }
                    }
                    return {HitKind::TileIcon, id};
                }
            }
            return {};
        }

        // Bento hit-testing (zero dead zones inside WLAN/BT cards)
        auto hit_test_conn_card = [](const RectF& rc, PointF p, HitKind circle_kind, HitKind row_kind) noexcept -> HitTarget {
            const RectF badge_rc = GetConnBadgeRect(rc);
            const PointF ctr = badge_rc.Center();
            const float dx = p.x - ctr.x;
            const float dy = p.y - ctr.y;
            const float hit_r = badge_rc.Width() * 0.5f + 2.0f;
            if (dx * dx + dy * dy <= hit_r * hit_r) {
                return {circle_kind, SmallTileId::Hotspot};
            }
            return {row_kind, SmallTileId::Hotspot};
        };
        if (metrics.show_wlan) {
            const RectF rc = GetWlanPillRect(metrics);
            if (rc.Contains(pt)) {
                return hit_test_conn_card(rc, pt, HitKind::WlanCircle, HitKind::WlanRow);
            }
        }
        if (metrics.show_bt) {
            const RectF rc = GetBtPillRect(metrics);
            if (rc.Contains(pt)) {
                return hit_test_conn_card(rc, pt, HitKind::BtCircle, HitKind::BtRow);
            }
        }
        for (size_t i = 0; i < metrics.visible_tiles.size(); ++i) {
            const RectF cell = GetSmallTileCellRect(metrics, static_cast<int>(i));
            if (cell.Contains(pt)) {
                const SmallTileId id = metrics.visible_tiles[i];
                if (HasSplitSubviewAction(id) && pt.y >= cell.top + kBentoTileBodyHeightDip + 1.0f) {
                    return {HitKind::TileLabel, id};
                }
                return {HitKind::TileIcon, id};
            }
        }
        return {};
    }

    [[nodiscard]] bool IsHitInteractive(const HitTarget& ht) const noexcept {
        if (owner_ == nullptr || ht.kind == HitKind::None) {
            return false;
        }
        if ((ht.kind == HitKind::TileIcon || ht.kind == HitKind::TileLabel) &&
            ht.tile_id == SmallTileId::RotationLock) {
            return owner_->rotation_can_toggle_;
        }
        return true;
    }

    void InvokeLeftClick(const HitTarget& ht) {
        if (owner_ == nullptr) {
            return;
        }
        switch (ht.kind) {
            case HitKind::WlanCircle:
                if (owner_->ctx_.radioService != nullptr) {
                    owner_->ctx_.radioService->ToggleWlanAsync();
                }
                break;
            case HitKind::WlanRow:
                owner_->SwitchToSubView(QuickSettingsSubView::Wifi, true);
                break;
            case HitKind::BtCircle:
                if (owner_->ctx_.bluetoothService != nullptr) {
                    owner_->ctx_.bluetoothService->ToggleEnabledAsync();
                }
                break;
            case HitKind::BtRow:
                owner_->SwitchToSubView(QuickSettingsSubView::Bluetooth, true);
                break;
            case HitKind::TileIcon:
            case HitKind::TileLabel: {
                const bool clicked_subview_zone = (ht.kind == HitKind::TileLabel);
                switch (ht.tile_id) {
                    case SmallTileId::Wlan:
                        if (clicked_subview_zone) {
                            owner_->SwitchToSubView(QuickSettingsSubView::Wifi, true);
                        } else if (owner_->ctx_.radioService != nullptr) {
                            owner_->ctx_.radioService->ToggleWlanAsync();
                        }
                        break;
                    case SmallTileId::Bluetooth:
                        if (clicked_subview_zone) {
                            owner_->SwitchToSubView(QuickSettingsSubView::Bluetooth, true);
                        } else if (owner_->ctx_.bluetoothService != nullptr) {
                            owner_->ctx_.bluetoothService->ToggleEnabledAsync();
                        }
                        break;
                    case SmallTileId::Hotspot:
                        if (clicked_subview_zone) {
                            owner_->SwitchToSubView(QuickSettingsSubView::Hotspot, true);
                        } else if (owner_->ctx_.radioService != nullptr) {
                            owner_->ctx_.radioService->ToggleHotspotAsync();
                        }
                        break;
                    case SmallTileId::Airplane:
                        if (owner_->ctx_.radioService != nullptr) {
                            owner_->ctx_.radioService->ToggleAirplaneModeAsync();
                        }
                        break;
                    case SmallTileId::NightLight:
                        if (clicked_subview_zone) {
                            owner_->SwitchToSubView(QuickSettingsSubView::NightLight, true);
                        } else if (owner_->ctx_.nightLightService != nullptr) {
                            owner_->ctx_.nightLightService->ToggleEnabled(true);
                        }
                        break;
                    case SmallTileId::KeepAwake:
                        if (clicked_subview_zone) {
                            owner_->SwitchToSubView(QuickSettingsSubView::KeepAwake, true);
                        } else if (owner_->ctx_.keepAwakeService != nullptr) {
                            owner_->ctx_.keepAwakeService->ToggleIndefinite();
                        }
                        break;
                    case SmallTileId::Project:
                        owner_->SwitchToSubView(QuickSettingsSubView::Projection, true);
                        break;
                    case SmallTileId::Cast:
                        owner_->SwitchToSubView(QuickSettingsSubView::Cast, true);
                        break;
                    case SmallTileId::EnergySaver:
                        owner_->ToggleBatterySaverAsync();
                        break;
                    case SmallTileId::RotationLock:
                        if (owner_->rotation_can_toggle_) {
                            owner_->ToggleRotationLock();
                        }
                        break;
                    case SmallTileId::Accessibility:
                        owner_->SwitchToSubView(QuickSettingsSubView::Accessibility, true);
                        break;
                }
                break;
            }
            case HitKind::Win11PageDot:
                SetWin11Page(owner_->ComputeMainLayoutMetrics(), ht.page_index, true);
                break;
            case HitKind::None:
            default:
                break;
        }
    }

    void InvokeRightClick(const HitTarget& ht) {
        if (owner_ == nullptr) {
            return;
        }
        auto openSettingsTab = [owner = owner_](events::SettingsTargetTab tab) {
            const HMONITOR mon = owner->GetActiveMonitor();
            EventBus* bus = owner->ctx_.eventBus;
            owner->HideFlyout(true);
            if (bus != nullptr) {
                events::RequestToggleFlyoutEvent ev{};
                ev.target = events::FlyoutKind::SettingsDialog;
                ev.mode = events::FlyoutToggleMode::OpenOnly;
                ev.anchorMonitor = mon;
                ev.settingsTab = tab;
                bus->Publish(ev);
            }
        };
        switch (ht.kind) {
            case HitKind::WlanCircle:
            case HitKind::WlanRow:
                openSettingsTab(events::SettingsTargetTab::Network);
                break;
            case HitKind::BtCircle:
            case HitKind::BtRow:
                openSettingsTab(events::SettingsTargetTab::Devices);
                break;
            case HitKind::TileIcon:
            case HitKind::TileLabel:
                switch (ht.tile_id) {
                    case SmallTileId::Wlan:
                        openSettingsTab(events::SettingsTargetTab::Network);
                        break;
                    case SmallTileId::Bluetooth:
                        openSettingsTab(events::SettingsTargetTab::Devices);
                        break;
                    case SmallTileId::Hotspot:
                        owner_->SwitchToSubView(QuickSettingsSubView::Hotspot, true);
                        break;
                    case SmallTileId::NightLight:
                        owner_->SwitchToSubView(QuickSettingsSubView::NightLight, true);
                        break;
                    case SmallTileId::KeepAwake:
                        owner_->SwitchToSubView(QuickSettingsSubView::KeepAwake, true);
                        break;
                    case SmallTileId::Project:
                        owner_->SwitchToSubView(QuickSettingsSubView::Projection, true);
                        break;
                    case SmallTileId::Cast:
                        owner_->SwitchToSubView(QuickSettingsSubView::Cast, true);
                        break;
                    case SmallTileId::EnergySaver:
                        ProcessLauncher::OpenUriAsync(L"ms-settings:batterysaver");
                        owner_->HideFlyout(true);
                        break;
                    case SmallTileId::Accessibility:
                        owner_->SwitchToSubView(QuickSettingsSubView::Accessibility, true);
                        break;
                    default:
                        break;
                }
                break;
            default:
                break;
        }
    }

    QuickSettingsWindow* owner_ = nullptr;
    HitTarget hovered_hit_{};
    HitTarget pressed_left_hit_{};
    HitTarget pressed_right_hit_{};
    int kb_focus_index_ = 0;

    // Win11 2x3 vertical pagination state
    int win11_current_page_ = 0;
    float win11_scroll_offset_y_ = 0.0f;
    ui::AnimationHandle win11_page_anim_ = ui::kInvalidAnimationHandle;
    CrossPageHoverKind cross_page_hover_kind_ = CrossPageHoverKind::None;
    int cross_page_hover_dot_target_ = 0;
    uint64_t cross_page_hover_start_ms_ = 0;

    // Drag-to-reorder state for small tiles
    PointF press_down_pt_{0.0f, 0.0f};
    PointF drag_grab_offset_{0.0f, 0.0f};
    PointF drag_cursor_pt_{0.0f, 0.0f};
    bool is_dragging_tile_ = false;
    std::optional<SmallTileId> drag_tile_;
    std::vector<SmallTileId> pre_drag_order_;

    // Last-paint truncation flags so tooltips only appear when text is actually clipped
    mutable bool wlan_sub_truncated_ = false;
    mutable bool bt_sub_truncated_ = false;
    mutable bool cast_label_truncated_ = false;
    mutable std::wstring wlan_live_tooltip_;
    mutable std::wstring bt_live_tooltip_;
};

// ============================================================================
// MainControlsContainerWidget: Paints style-specific Main View structural chrome
// - Bento: Pure whitespace separation (no slider wrapper card or footer hairline)
// - Win11: Grid-to-Slider hairline divider + Recessed 48 DIP Win11 Footer Tray
// ============================================================================

class QuickSettingsWindow::MainControlsContainerWidget final : public Widget {
public:
    explicit MainControlsContainerWidget(QuickSettingsWindow* owner)
        : owner_(owner) {}

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }
        const auto metrics = owner_->ComputeMainLayoutMetrics();
        const RectF local = GetLocalBounds();
        const float op = ctx.accumulated_opacity;
        const bool is_dark = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
        const ColorRgba border_raw = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);

        if (metrics.style == QuickSettingsLayoutStyle::Win11) {
            const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
            const RectF win_bounds = GetWindowBounds();
            const RectF local_clip = has_clip
                ? ctx.clip_rect_dip.Offset(-win_bounds.left, -win_bounds.top)
                : RectF{};

            // 1. Hairline divider between 3xN tile grid and thin-track sliders
            if (metrics.board_h > 0.5f) {
                const float div_y = LayoutEngine::SnapDipToPixel(metrics.divider_y, ctx.dpi);
                if (!has_clip || (local_clip.bottom >= div_y - 1.5f && local_clip.top <= div_y + 1.5f)) {
                    if (auto* div_b = ctx.brushes->GetOrCreateSolidBrush(border_raw.WithAlpha(border_raw.a * 0.55f * op))) {
                        ctx.dc->DrawLine(
                            D2D1::Point2F(metrics.outer_pad, div_y),
                            D2D1::Point2F(local.Width() - metrics.outer_pad, div_y),
                            div_b,
                            1.0f);
                    }
                }
            }

            // 2. Recessed 48 DIP Win11 Footer Tray clipped cleanly inside bottom rounded corners
            const float tray_y = LayoutEngine::SnapDipToPixel(metrics.footer_tray_top, ctx.dpi);
            if (tray_y < local.Height() - 1.0f &&
                (!has_clip || local_clip.bottom >= tray_y - 1.5f)) {
                const float r = owner_->corner_radius_dip_;
                const D2D1_ROUNDED_RECT outer_rr = D2D1::RoundedRect(
                    D2D1::RectF(0.0f, 0.0f, local.Width(), local.Height()),
                    r,
                    r);
                const ColorRgba tray_col = is_dark
                    ? ColorRgba{0.0f, 0.0f, 0.0f, 0.16f * op}
                    : ColorRgba{0.0f, 0.0f, 0.0f, 0.032f * op};

                core::PushPixelSnappedClip(
                    ctx.dc,
                    D2D1::RectF(1.0f, tray_y, (std::max)(2.0f, local.Width() - 1.0f), (std::max)(tray_y + 1.0f, local.Height() - 1.0f)),
                    ctx.scale_factor);
                ctx.brushes->FillRoundedRectZeroCurve(
                    ctx.dc,
                    ctx.scale_factor,
                    outer_rr.rect,
                    r,
                    tray_col);
                ctx.dc->PopAxisAlignedClip();

                if (auto* sep_b = ctx.brushes->GetOrCreateSolidBrush(border_raw.WithAlpha(border_raw.a * op))) {
                    ctx.dc->DrawLine(
                        D2D1::Point2F(1.0f, tray_y),
                        D2D1::Point2F((std::max)(2.0f, local.Width() - 1.0f), tray_y),
                        sep_b,
                        1.0f);
                }
            }
            return;
        }

        // Bento Style: Pure whitespace separation — standalone elevated sliders & floating footer (zero wrapper box / hairline)
    }

private:
    QuickSettingsWindow* owner_ = nullptr;
};

// ============================================================================
// QuickSettingsRootWidget: Main Card Container (Main Controls + 8 Inline Sub-Views)
// ============================================================================

class QuickSettingsWindow::QuickSettingsRootWidget : public Widget {
public:
    explicit QuickSettingsRootWidget(QuickSettingsWindow* owner)
        : owner_(owner) {
        SetFocusable(false);
    }

    [[nodiscard]] float GetMaxScrollY() const noexcept {
        if (owner_ != nullptr && owner_->active_subview_ != QuickSettingsSubView::Main) {
            return 0.0f;
        }
        const RectF local = GetLocalBounds();
        const float content_h = (owner_ != nullptr)
            ? owner_->ComputeMainLayoutMetrics().main_content_h
            : kEffectiveMainCardHeightDip;
        return (std::max)(0.0f, content_h - local.Height());
    }

    void ResetScroll() noexcept {
        scroll_offset_y_ = 0.0f;
        smooth_scroll_.Cancel(GetHost(), 0.0f);
    }

    void Arrange(const RectF& final_rect_dip) override {
        SetBounds(final_rect_dip);
        const float max_scroll = GetMaxScrollY();
        scroll_offset_y_ = std::clamp(scroll_offset_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), scroll_offset_y_, max_scroll);

        const RectF main_card_rect = RectF{
            0.0f,
            0.0f,
            final_rect_dip.Width(),
            (std::max)(100.0f, final_rect_dip.Height()),
        };

        if (owner_->main_controls_container_) {
            const auto metrics = owner_->ComputeMainLayoutMetrics();
            const float virtual_h = (std::max)(main_card_rect.Height(), metrics.main_content_h);
            owner_->main_controls_container_->Arrange(RectF::FromXYWH(
                0.0f,
                -scroll_offset_y_,
                main_card_rect.Width(),
                virtual_h));
            ArrangeMainControlsInside(
                RectF::FromXYWH(0.0f, 0.0f, main_card_rect.Width(), virtual_h),
                metrics);
        }

        if (owner_->wifi_subview_) {
            owner_->wifi_subview_->Arrange(main_card_rect);
        }
        if (owner_->bluetooth_subview_) {
            owner_->bluetooth_subview_->Arrange(main_card_rect);
        }
        if (owner_->hotspot_subview_) {
            owner_->hotspot_subview_->Arrange(main_card_rect);
        }
        if (owner_->audio_subview_) {
            owner_->audio_subview_->Arrange(main_card_rect);
        }
        if (owner_->projection_subview_) {
            owner_->projection_subview_->Arrange(main_card_rect);
        }
        if (owner_->cast_subview_) {
            owner_->cast_subview_->Arrange(main_card_rect);
        }
        if (owner_->night_light_subview_) {
            owner_->night_light_subview_->Arrange(main_card_rect);
        }
        if (owner_->keep_awake_subview_) {
            owner_->keep_awake_subview_->Arrange(main_card_rect);
        }
        if (owner_->accessibility_subview_) {
            owner_->accessibility_subview_->Arrange(main_card_rect);
        }
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        const RectF main_rc = GetLocalBounds();
        const float radius = owner_->corner_radius_dip_;
        const D2D1_ROUNDED_RECT main_rr = D2D1::RoundedRect(
            D2D1::RectF(main_rc.left, main_rc.top, main_rc.right, main_rc.bottom),
            radius,
            radius);

        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        bool translucent_glass = false;
        if (owner_->ctx_.themeManager != nullptr) {
            const ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
            bg_col = ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, false);
            translucent_glass = (bg_col.a < 0.94f);
        } else {
            translucent_glass = (bg_col.a < 0.94f);
        }
        bg_col.a *= ctx.accumulated_opacity;
        const bool has_clip = !ctx.clip_rect_dip.IsEmpty();
        const bool clip_avoids_corners =
            has_clip &&
            ((ctx.clip_rect_dip.top >= main_rc.top + radius + 1.0f &&
              ctx.clip_rect_dip.bottom <= main_rc.bottom - radius - 1.0f) ||
             (ctx.clip_rect_dip.left >= main_rc.left + radius + 1.0f &&
              ctx.clip_rect_dip.right <= main_rc.right - radius - 1.0f));
        if (ID2D1SolidColorBrush* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            if (clip_avoids_corners) {
                // Hardware scissor already constrains pixels to the dirty rect; FillRectangle avoids corner tessellation
                ctx.dc->FillRectangle(
                    D2D1::RectF(main_rc.left, main_rc.top, main_rc.right, main_rc.bottom),
                    bg_brush);
            } else {
                ctx.dc->FillRoundedRectangle(main_rr, bg_brush);
            }
        }

        const bool clip_strictly_interior =
            clip_avoids_corners &&
            ctx.clip_rect_dip.left >= main_rc.left + 2.5f &&
            ctx.clip_rect_dip.top >= main_rc.top + 2.5f &&
            ctx.clip_rect_dip.right <= main_rc.right - 2.5f &&
            ctx.clip_rect_dip.bottom <= main_rc.bottom - 2.5f;
        if (!clip_strictly_interior) {
            // ONLY the outermost flyout card gets a 1px DrawRoundedRectangle border.
            // When DWM hardware chrome/rounding is unavailable (radius <= 0.5, e.g. Basic Display Driver),
            // fall back to BorderSubtle instead of the bright white glass inner rim so there is no stark
            // white outer box without DWM's drop shadow.
            const bool is_dark = (ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary).r > 0.5f);
            const ColorRgba raw_border = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
            const ColorRgba border_col = qs_style::ResolveGlassInnerRimColor(
                is_dark,
                translucent_glass && radius > 0.5f,
                raw_border,
                ctx.accumulated_opacity);
            if (ID2D1SolidColorBrush* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                ctx.dc->DrawRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(main_rc.left + 0.5f, main_rc.top + 0.5f, main_rc.right - 0.5f, main_rc.bottom - 0.5f),
                        (std::max)(0.0f, radius - 0.5f),
                        (std::max)(0.0f, radius - 0.5f)),
                    border_brush,
                    1.0f);
            }
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        const float max_scroll = GetMaxScrollY();
        if (max_scroll > 0.5f && std::abs(event.wheel_delta) > 0.01f) {
            const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
                20.0f, GetLocalBounds().Height());
            smooth_scroll_.HandleWheel(
                this,
                scroll_offset_y_,
                max_scroll,
                event.wheel_delta,
                notch_dist,
                [this](float new_y) {
                    if (std::abs(new_y - scroll_offset_y_) > 0.05f) {
                        scroll_offset_y_ = new_y;
                        Arrange(GetBounds());
                        Invalidate();
                    }
                },
                event.raw_wheel_delta);
            event.handled = true;
        }
    }

    void OnKeyDown(KeyEvent& event) override {
        Widget* focused = owner_->widget_host_.GetFocusedWidget();
        const bool focus_at_root = (focused == nullptr || focused == this);
        if (owner_->IsModalInteractionLocked() && owner_->bluetooth_subview_) {
            if (focus_at_root) {
                owner_->bluetooth_subview_->OnKeyDown(event);
            }
            event.handled = true;
            return;
        }
        if (owner_->active_subview_ != QuickSettingsSubView::Main) {
            if (focus_at_root) {
                if (Widget* active_sv = owner_->GetSubViewWidget(owner_->active_subview_)) {
                    active_sv->OnKeyDown(event);
                    if (event.handled) {
                        return;
                    }
                }
            }
            if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_BACK) {
                owner_->SwitchToSubView(QuickSettingsSubView::Main, true);
                event.handled = true;
            }
            return;
        }
        if (event.virtual_key == VK_ESCAPE) {
            owner_->HideFlyout(true);
            event.handled = true;
            return;
        }
        if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT ||
            event.virtual_key == VK_UP || event.virtual_key == VK_DOWN) {
            if (focus_at_root || focused == owner_->main_controls_container_.get()) {
                if (owner_->bento_board_ && owner_->bento_board_->IsEffectivelyEnabled()) {
                    owner_->widget_host_.SetFocusedWidget(owner_->bento_board_.get(), true);
                    event.handled = true;
                    return;
                }
            }
            if (owner_->widget_host_.MoveFocusByDirection(event.virtual_key)) {
                event.handled = true;
            }
        }
    }

private:
    void ArrangeMainControlsInside(
        const RectF& card_local_rect,
        const QuickSettingsWindow::MainLayoutMetrics& metrics) {
        const float outer_pad = metrics.outer_pad;
        const float inner_w = (std::max)(120.0f, card_local_rect.Width() - outer_pad * 2.0f);
        const bool is_win11 = (metrics.style == QuickSettingsLayoutStyle::Win11);

        // 1. Tile Board (Bento Modular Cards / Win11 2x3 Paginated Split Capsules)
        if (owner_->bento_board_) {
            const int win11_capsules = static_cast<int>(metrics.visible_tiles.size());
            const bool has_win11_pages = is_win11 && (win11_capsules > kWin11TilesPerPage);
            const float board_w = has_win11_pages ? (inner_w + kWin11PageDotStripExtraDip) : inner_w;
            owner_->bento_board_->SetVisible(metrics.board_h > 0.5f);
            owner_->bento_board_->Arrange(RectF::FromXYWH(
                outer_pad,
                outer_pad,
                board_w,
                (std::max)(0.0f, metrics.board_h)));
        }

        // 2. Brightness & Volume Sliders
        const float slider_x = outer_pad;
        const float slider_w = inner_w;
        const float slider_h = is_win11 ? kWin11SliderHeightDip : kBentoSliderHeightDip;
        const float slider_gap = is_win11 ? kWin11SliderGapDip : kBentoSliderGapDip;

        float slider_y = metrics.sliders_top;
        if (owner_->brightness_slider_) {
            owner_->brightness_slider_->SetVisible(metrics.show_brightness);
            if (metrics.show_brightness) {
                owner_->brightness_slider_->Arrange(RectF::FromXYWH(
                    slider_x,
                    slider_y,
                    slider_w,
                    slider_h));
                slider_y += slider_h + slider_gap;
            }
        }
        if (owner_->volume_slider_) {
            owner_->volume_slider_->Arrange(RectF::FromXYWH(
                slider_x,
                slider_y,
                slider_w,
                slider_h));
        }

        // 3. Bottom Utility Footer
        const float btn_y = metrics.footer_top;
        const float footer_side_inset = is_win11 ? (outer_pad - 4.0f) : outer_pad;

        if (owner_->battery_footer_btn_) {
            const SizeF measured = owner_->battery_footer_btn_->Measure(SizeF{112.0f, 32.0f});
            const float bat_w = std::clamp(std::ceil(measured.width), 62.0f, 108.0f);
            owner_->battery_footer_btn_->Arrange(RectF::FromXYWH(
                footer_side_inset,
                btn_y,
                bat_w,
                32.0f));
        }

        float right_cursor = card_local_rect.Width() - footer_side_inset;
        const float btn_stride = is_win11 ? 36.0f : 38.0f;
        if (owner_->settings_btn_) {
            owner_->settings_btn_->Arrange(RectF::FromXYWH(right_cursor - 32.0f, btn_y, 32.0f, 32.0f));
            right_cursor -= btn_stride;
        }
        if (owner_->theme_toggle_btn_) {
            owner_->theme_toggle_btn_->Arrange(RectF::FromXYWH(right_cursor - 32.0f, btn_y, 32.0f, 32.0f));
            right_cursor -= btn_stride;
        }
        if (owner_->mic_mute_btn_) {
            owner_->mic_mute_btn_->Arrange(RectF::FromXYWH(right_cursor - 32.0f, btn_y, 32.0f, 32.0f));
            if (owner_->mic_mute_btn_->IsVisible()) {
                right_cursor -= btn_stride;
            }
        }
        if (owner_->audio_output_btn_) {
            owner_->audio_output_btn_->Arrange(RectF::FromXYWH(right_cursor - 32.0f, btn_y, 32.0f, 32.0f));
        }
    }

    QuickSettingsWindow* owner_ = nullptr;
    ui::SmoothScrollController smooth_scroll_;
    float scroll_offset_y_ = 0.0f;
};

// ============================================================================
// QuickSettingsWindow Implementation
// ============================================================================

QuickSettingsWindow::QuickSettingsWindow() = default;

QuickSettingsWindow::~QuickSettingsWindow() noexcept {
    Shutdown();
}

bool QuickSettingsWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    alive_token_ = std::make_shared<std::atomic<bool>>(true);
    LoadSmallTileOrderFromConfig();
    ApplyLayoutStyleToControls();

    const std::filesystem::path state_dir =
        (ctx_.configCenter != nullptr) ? ctx_.configCenter->GetStateDir() : std::filesystem::path{};
    if (os::PowerAndSession::InitializeCustomPowerSaverState(state_dir)) {
        battery_saver_active_ = true;
        if (ctx_.eventBus != nullptr) {
            ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
        }
        auto reapply_task = []() {
            os::PowerAndSession::ReapplyPersistedPowerSaverOnWorker();
        };
        if (ctx_.threadPool != nullptr) {
            ctx_.threadPool->SubmitMta(std::move(reapply_task));
        } else {
            std::thread(std::move(reapply_task)).detach();
        }
    }
    return true;
}

void QuickSettingsWindow::EnsureWidgetTreeBuilt() {
    if (!root_widget_) {
        BuildWidgetTree();
        UpdateTileLabelsAndStates(false);
    }
}

bool QuickSettingsWindow::EnsureWindowAndSurface() {
    if (IsValid() && surface_.IsValid()) {
        return true;
    }

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kQuickSettingsWindowClassName;
        params.window_name = L"LiteShell Quick Settings Flyout";
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE;
        params.bounds = RectI::FromXYWH(
            0,
            0,
            DipToPhysical(GetEffectiveFlyoutWidthDip(), kDefaultSystemDpi),
            DipToPhysical(kEffectiveMainCardHeightDip, kDefaultSystemDpi));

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
            if (IsValid() && is_flyout_visible_) {
                ::InvalidateRect(GetHwnd(), nullptr, FALSE);
            }
        });
        widget_host_.SetTextInputFocusCallback([this](bool wants_text_input) {
            SetTextInputActive(wants_text_input);
        });

        EnsureWidgetTreeBuilt();
        widget_host_.SetRootWidget(root_widget_);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        RefreshThemeAndMaterial();

        OnRadioNetworkStateChanged(radio_snapshot_);
        OnBluetoothStateChanged(bluetooth_snapshot_);
        OnAudioStateChanged(audio_snapshot_);
        OnBrightnessStateChanged(brightness_snapshot_);
        OnNightLightStateChanged(night_light_snapshot_);
        OnKeepAwakeStateChanged(keep_awake_snapshot_);
        OnCastStateChanged(cast_snapshot_);
        RefreshPowerAndRotationStates();
    }

    return true;
}

void QuickSettingsWindow::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (ctx_.audioService != nullptr) {
        ctx_.audioService->SetPeakMeteringActive(false);
    }
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
    }
    StopOutsideWatchTimer();
    ArmOneShotCrossPageTimer(0u);
    is_flyout_visible_ = false;
    is_opening_ = false;
    if (holding_radio_full_mode_) {
        holding_radio_full_mode_ = false;
        if (ctx_.radioService != nullptr) {
            ctx_.radioService->ReleaseFullModeHold();
        }
    }
    text_input_active_ = false;
    in_focus_mode_transition_ = false;
    pending_restore_foreground_ = false;
    previous_foreground_hwnd_ = nullptr;
    observed_foreground_hwnd_ = nullptr;
    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.GetAnimations().CancelByOwnerTag(kSubViewAnimTag, false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    main_controls_container_.reset();
    wifi_subview_.reset();
    bluetooth_subview_.reset();
    hotspot_subview_.reset();
    audio_subview_.reset();
    projection_subview_.reset();
    cast_subview_.reset();
    night_light_subview_.reset();
    keep_awake_subview_.reset();
    accessibility_subview_.reset();
    bento_board_.reset();
    brightness_slider_.reset();
    volume_slider_.reset();
    battery_footer_btn_.reset();
    audio_output_btn_.reset();
    mic_mute_btn_.reset();
    theme_toggle_btn_.reset();
    settings_btn_.reset();
    backdrop_active_ = false;
    surface_.Shutdown();
    Destroy();
}

void QuickSettingsWindow::BuildWidgetTree() {
    root_widget_ = std::make_shared<QuickSettingsRootWidget>(this);

    // 1. Main Controls Container (paints Win11 dividers & recessed tray; pure whitespace in Bento)
    main_controls_container_ = std::make_shared<MainControlsContainerWidget>(this);

    // Dual-Style Board (Bento Modular Cards / Win11 3-Column Split Capsules)
    bento_board_ = std::make_shared<BentoBoardWidget>(this);
    main_controls_container_->AddChild(bento_board_);

    // Slider 1: Display Brightness (LCD IOCTL + WMI + DDC/CI)
    const float initial_brightness = brightness_snapshot_.is_supported
        ? static_cast<float>(std::clamp(brightness_snapshot_.brightness_percent, 0, 100))
        : 100.0f;
    brightness_slider_ = std::make_shared<SliderControl>(0.0f, 100.0f, initial_brightness);
    brightness_slider_->SetCursor(CursorType::Arrow);
    brightness_slider_->SetLeadingIcon(FluentIconGlyph::Brightness, false);
    brightness_slider_->SetWheelStep(5.0f);
    brightness_slider_->SetOnValueChanged([this](SliderControl*, float val, bool from_user) {
        if (from_user && ctx_.brightnessService != nullptr) {
            last_user_brightness_tick_ms_ = ::GetTickCount64();
            ctx_.brightnessService->SetBrightnessPercent(
                static_cast<int32_t>(std::lround(val)),
                /*suppressOsd=*/true,
                active_monitor_);
        }
    });

    // Slider 2: Master Volume + Audio Output / Volume Mixer Sub-View Trigger
    volume_slider_ = std::make_shared<SliderControl>(0.0f, 100.0f, 50.0f);
    volume_slider_->SetCursor(CursorType::Arrow);
    volume_slider_->SetLeadingIcon(FluentIconGlyph::Volume3, true);
    volume_slider_->SetLeadingIconTooltip(TrZhEnC(L"静音", L"Mute"));
    volume_slider_->SetWheelStep(2.0f);
    volume_slider_->SetTrailingIconTooltip(TrZhEnC(L"音频输出", L"Audio output"));
    volume_slider_->SetOnTrailingIconClicked([this](SliderControl*) {
        SwitchToSubView(QuickSettingsSubView::AudioOutput, true);
    });
    volume_slider_->SetOnLeadingIconClicked([this](SliderControl*) {
        if (ctx_.audioService != nullptr) {
            last_user_volume_tick_ms_ = ::GetTickCount64();
            ctx_.audioService->ToggleMute(/*suppressOsd=*/true);
            OnAudioStateChanged(ctx_.audioService->GetSnapshot());
        }
    });
    volume_slider_->SetOnValueChanged([this](SliderControl*, float val, bool from_user) {
        if (from_user && ctx_.audioService != nullptr) {
            last_user_volume_tick_ms_ = ::GetTickCount64();
            const int32_t pct = static_cast<int32_t>(std::lround(val));
            ctx_.audioService->SetVolumePercent(pct, /*suppressOsd=*/true);
            if (pct > 0 && audio_snapshot_.is_muted) {
                ctx_.audioService->SetMuted(false, /*suppressOsd=*/true);
            }
            volume_slider_->SetMutedAppearance(pct <= 0 || !audio_snapshot_.has_available_endpoint);
            volume_slider_->SetLeadingIcon(
                SelectVolumeGlyph(pct, false, audio_snapshot_.has_available_endpoint),
                true);
        }
    });

    main_controls_container_->AddChild(brightness_slider_);
    main_controls_container_->AddChild(volume_slider_);

    // Bottom Utility Footer Controls
    battery_footer_btn_ = std::make_shared<ButtonControl>(L"100%", ButtonVisualStyle::Subtle);
    battery_footer_btn_->SetCursor(CursorType::Arrow);
    battery_footer_btn_->SetContentLayout(ButtonContentLayout::IconAndTextHorizontal);
    battery_footer_btn_->SetBatteryIcon(battery_snapshot_);
    battery_footer_btn_->SetIconTextGap(6.0f);
    battery_footer_btn_->SetPadding(ThicknessF{10.0f, 6.0f, 10.0f, 6.0f});
    battery_footer_btn_->SetTextFormatRole(TextFormatRole::Caption);
    battery_footer_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        ProcessLauncher::OpenUriAsync(L"ms-settings:batterysaver");
        HideFlyout(true);
    });

    audio_output_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    audio_output_btn_->SetCursor(CursorType::Arrow);
    audio_output_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    audio_output_btn_->SetIconGlyph(FluentIconGlyph::VolumeMixer, 15.0f);
    audio_output_btn_->SetVisible(false);
    audio_output_btn_->SetTooltipText(TrZhEnC(L"音频输出", L"Audio output"));
    audio_output_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        SwitchToSubView(QuickSettingsSubView::AudioOutput, true);
    });

    mic_mute_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    mic_mute_btn_->SetCursor(CursorType::Arrow);
    mic_mute_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    mic_mute_btn_->SetIconGlyph(FluentIconGlyph::Microphone, 15.0f);
    mic_mute_btn_->SetVisible(false);
    mic_mute_btn_->SetTooltipText(TrZhEnC(L"麦克风静音", L"Mute microphone"));
    mic_mute_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        if (ctx_.audioService != nullptr) {
            ctx_.audioService->ToggleMicMute();
            OnAudioStateChanged(ctx_.audioService->GetSnapshot());
        }
    });

    theme_toggle_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    theme_toggle_btn_->SetCursor(CursorType::Arrow);
    theme_toggle_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    theme_toggle_btn_->SetIconGlyph(FluentIconGlyph::ThemeSun, 15.0f);
    theme_toggle_btn_->SetTooltipText(TrZhEnC(L"浅色模式", L"Light mode"));
    theme_toggle_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        ToggleSystemDarkLightTheme();
    });

    settings_btn_ = std::make_shared<ButtonControl>(L"", ButtonVisualStyle::Subtle);
    settings_btn_->SetCursor(CursorType::Arrow);
    settings_btn_->SetContentLayout(ButtonContentLayout::IconOnly);
    settings_btn_->SetIconGlyph(FluentIconGlyph::Settings, 15.0f);
    settings_btn_->SetTooltipText(TrZhEnC(L"设置", L"Settings"));
    settings_btn_->SetOnClick([this](ButtonControl*, const MouseEvent&) {
        const HMONITOR mon = active_monitor_;
        EventBus* bus = ctx_.eventBus;
        HideFlyout(true);
        if (bus != nullptr) {
            events::RequestToggleFlyoutEvent ev{};
            ev.target = events::FlyoutKind::SettingsDialog;
            ev.mode = events::FlyoutToggleMode::OpenOnly;
            ev.anchorMonitor = mon;
            ev.settingsTab = events::SettingsTargetTab::Personalization;
            bus->Publish(ev);
        }
    });
    settings_btn_->SetOnRightClick([this](ButtonControl*, const MouseEvent&) {
        os::LaunchRequest req{};
        req.target = L"control.exe";
        req.kind = os::LaunchTargetKind::Win32App;
        ProcessLauncher::LaunchAsync(std::move(req));
        HideFlyout(true);
    });

    main_controls_container_->AddChild(battery_footer_btn_);
    main_controls_container_->AddChild(audio_output_btn_);
    main_controls_container_->AddChild(mic_mute_btn_);
    main_controls_container_->AddChild(theme_toggle_btn_);
    main_controls_container_->AddChild(settings_btn_);

    // 2. Inline Sub-Views (Wifi, Bluetooth, Hotspot, AudioOutput, Projection, Cast, NightLight, KeepAwake)
    wifi_subview_ = std::make_shared<WifiSubView>();
    wifi_subview_->Initialize(ctx_);
    wifi_subview_->SetVisible(false);
    wifi_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });
    wifi_subview_->SetOnExternalSettingsOpened([this]() {
        HideFlyout(true);
    });

    bluetooth_subview_ = std::make_shared<BluetoothSubView>();
    bluetooth_subview_->Initialize(ctx_);
    bluetooth_subview_->SetVisible(false);
    bluetooth_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });
    bluetooth_subview_->SetOnExternalSettingsOpened([this]() {
        HideFlyout(true);
    });

    hotspot_subview_ = std::make_shared<HotspotSubView>();
    hotspot_subview_->Initialize(ctx_);
    hotspot_subview_->SetVisible(false);
    hotspot_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });

    audio_subview_ = std::make_shared<AudioOutputSubView>();
    audio_subview_->Initialize(ctx_);
    audio_subview_->SetVisible(false);
    audio_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });
    audio_subview_->SetOnDeviceSelected([this](const AudioDeviceInfo&) {
        if (ctx_.audioService != nullptr) {
            OnAudioStateChanged(ctx_.audioService->GetSnapshot());
        }
    });
    audio_subview_->SetOnContentHeightChanged([this]() {
        if (active_subview_ == QuickSettingsSubView::AudioOutput) {
            SyncDynamicLayoutAndHeight(is_flyout_visible_);
        }
    });

    projection_subview_ = std::make_shared<ProjectionSubView>();
    projection_subview_->Initialize(ctx_);
    projection_subview_->SetVisible(false);
    projection_subview_->SetOnBackRequested([this]() {
        current_projection_mode_ = projection_subview_->GetActiveTopologyMode();
        UpdateTileLabelsAndStates(false);
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });
    projection_subview_->SetOnTopologyChanged([this](ProjectionTopologyMode mode) {
        current_projection_mode_ = mode;
        UpdateTileLabelsAndStates(false);
    });

    cast_subview_ = std::make_shared<CastSubView>();
    cast_subview_->Initialize(ctx_);
    cast_subview_->SetVisible(false);
    cast_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });
    cast_subview_->SetOnTextInputActiveChanged([this](bool active) {
        SetTextInputActive(active);
    });
    cast_subview_->SetOnProjectionModeClicked([this]() {
        current_projection_mode_ = ProjectionSubView::QuerySystemTopologyMode();
        UpdateTileLabelsAndStates(false);
    });

    night_light_subview_ = std::make_shared<NightLightSubView>();
    night_light_subview_->Initialize(ctx_);
    night_light_subview_->SetVisible(false);
    night_light_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });

    keep_awake_subview_ = std::make_shared<KeepAwakeSubView>();
    keep_awake_subview_->Initialize(ctx_);
    keep_awake_subview_->SetVisible(false);
    keep_awake_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });

    accessibility_subview_ = std::make_shared<AccessibilitySubView>();
    accessibility_subview_->Initialize(ctx_);
    accessibility_subview_->SetVisible(false);
    accessibility_subview_->SetOnBackRequested([this]() {
        SwitchToSubView(QuickSettingsSubView::Main, true);
    });

    root_widget_->AddChild(main_controls_container_);
    root_widget_->AddChild(wifi_subview_);
    root_widget_->AddChild(bluetooth_subview_);
    root_widget_->AddChild(hotspot_subview_);
    root_widget_->AddChild(audio_subview_);
    root_widget_->AddChild(projection_subview_);
    root_widget_->AddChild(cast_subview_);
    root_widget_->AddChild(night_light_subview_);
    root_widget_->AddChild(keep_awake_subview_);
    root_widget_->AddChild(accessibility_subview_);

    ApplyLayoutStyleToControls();
    root_widget_->Arrange(RectF::FromXYWH(0.0f, 0.0f, GetEffectiveFlyoutWidthDip(), kMainCardHeightDip));
}

Widget* QuickSettingsWindow::GetSubViewWidget(QuickSettingsSubView view) const noexcept {
    switch (view) {
        case QuickSettingsSubView::Main:
            return main_controls_container_.get();
        case QuickSettingsSubView::Wifi:
            return wifi_subview_.get();
        case QuickSettingsSubView::Bluetooth:
            return bluetooth_subview_.get();
        case QuickSettingsSubView::Hotspot:
            return hotspot_subview_.get();
        case QuickSettingsSubView::AudioOutput:
            return audio_subview_.get();
        case QuickSettingsSubView::Projection:
            return projection_subview_.get();
        case QuickSettingsSubView::Cast:
            return cast_subview_.get();
        case QuickSettingsSubView::NightLight:
            return night_light_subview_.get();
        case QuickSettingsSubView::KeepAwake:
            return keep_awake_subview_.get();
        case QuickSettingsSubView::Accessibility:
            return accessibility_subview_.get();
    }
    return main_controls_container_.get();
}

void QuickSettingsWindow::NotifySubViewShown(QuickSettingsSubView view) {
    switch (view) {
        case QuickSettingsSubView::Wifi:
            if (wifi_subview_) {
                wifi_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Bluetooth:
            if (bluetooth_subview_) {
                bluetooth_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Hotspot:
            if (hotspot_subview_) {
                hotspot_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::AudioOutput:
            if (audio_subview_) {
                audio_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Projection:
            if (projection_subview_) {
                projection_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Cast:
            if (ctx_.castService != nullptr && !ctx_.castService->IsRunning()) {
                (void)ctx_.castService->Start();
            }
            if (cast_subview_) {
                cast_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::NightLight:
            if (night_light_subview_) {
                night_light_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::KeepAwake:
            if (keep_awake_subview_) {
                keep_awake_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Accessibility:
            if (accessibility_subview_) {
                accessibility_subview_->OnSubViewShown();
            }
            break;
        case QuickSettingsSubView::Main:
            current_projection_mode_ = ProjectionSubView::QuerySystemTopologyMode();
            UpdateTileLabelsAndStates(false);
            break;
    }
}

void QuickSettingsWindow::NotifySubViewHidden(QuickSettingsSubView view) {
    switch (view) {
        case QuickSettingsSubView::Bluetooth:
            if (bluetooth_subview_) {
                bluetooth_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::Hotspot:
            if (hotspot_subview_) {
                hotspot_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::AudioOutput:
            if (ctx_.audioService != nullptr) {
                ctx_.audioService->SetPeakMeteringActive(false);
            }
            if (audio_subview_) {
                audio_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::Cast:
            if (cast_subview_) {
                cast_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::NightLight:
            if (night_light_subview_) {
                night_light_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::KeepAwake:
            if (keep_awake_subview_) {
                keep_awake_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::Accessibility:
            if (accessibility_subview_) {
                accessibility_subview_->OnSubViewHidden();
            }
            break;
        case QuickSettingsSubView::Projection:
            if (projection_subview_) {
                projection_subview_->OnSubViewHidden();
            }
            break;
        default:
            break;
    }
}

void QuickSettingsWindow::SyncAudioPeakMeteringState() noexcept {
    const bool should_meter =
        is_flyout_visible_ && (active_subview_ == QuickSettingsSubView::AudioOutput);
    if (ctx_.audioService != nullptr) {
        ctx_.audioService->SetPeakMeteringActive(should_meter);
    }
}

void QuickSettingsWindow::ShowFlyout(
    HMONITOR target_monitor,
    bool from_keyboard,
    QuickSettingsSubView initial_view) {
    if (!EnsureWindowAndSurface()) {
        return;
    }

    const HWND cur_fg = ::GetForegroundWindow();
    if (cur_fg != nullptr && cur_fg != GetHwnd() &&
        !os::Win32Window::IsTaskbarWindowHandle(cur_fg) &&
        ::IsWindow(cur_fg) && ::IsWindowVisible(cur_fg)) {
        previous_foreground_hwnd_ = cur_fg;
    }
    observed_foreground_hwnd_ = (cur_fg != GetHwnd()) ? cur_fg : previous_foreground_hwnd_;
    EnsureNoActivateStyleRestored();

    if (target_monitor == nullptr) {
        POINT pt{};
        ::GetCursorPos(&pt);
        target_monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    active_monitor_ = target_monitor;

    if (root_widget_) {
        root_widget_->ResetScroll();
    }
    if (bento_board_) {
        bento_board_->ResetInteractionState(true);
    }
    LoadSmallTileOrderFromConfig();
    ApplyLayoutStyleToControls();

    if (ctx_.brightnessService != nullptr) {
        if (!ctx_.brightnessService->IsRunning()) {
            (void)ctx_.brightnessService->Start();
        }
        ctx_.brightnessService->SetTargetMonitor(active_monitor_);
        ctx_.brightnessService->RefreshStateAsync();
        OnBrightnessStateChanged(ctx_.brightnessService->GetSnapshot());
    }
    if (ctx_.audioService != nullptr) {
        OnAudioStateChanged(ctx_.audioService->GetSnapshot());
    }
    if (ctx_.radioService != nullptr) {
        if (!holding_radio_full_mode_) {
            holding_radio_full_mode_ = true;
            ctx_.radioService->AcquireFullModeHold();
        }
        if (!ctx_.radioService->IsRunning()) {
            (void)ctx_.radioService->Start();
        } else {
            ctx_.radioService->RequestRefreshAsync();
        }
        OnRadioNetworkStateChanged(ctx_.radioService->GetSnapshot());
    }
    if (ctx_.bluetoothService != nullptr) {
        if (!ctx_.bluetoothService->IsRunning()) {
            (void)ctx_.bluetoothService->Start();
        } else {
            ctx_.bluetoothService->RequestRefreshAsync();
        }
        OnBluetoothStateChanged(ctx_.bluetoothService->GetSnapshot());
    }
    if (ctx_.nightLightService != nullptr) {
        if (!ctx_.nightLightService->IsRunning()) {
            (void)ctx_.nightLightService->Start();
        }
        OnNightLightStateChanged(ctx_.nightLightService->GetSnapshot());
    }
    if (ctx_.keepAwakeService != nullptr) {
        if (!ctx_.keepAwakeService->IsRunning()) {
            (void)ctx_.keepAwakeService->Start();
        }
        ctx_.keepAwakeService->RefreshRemainingTime();
        OnKeepAwakeStateChanged(ctx_.keepAwakeService->GetSnapshot());
    }
    if (ctx_.castService != nullptr) {
        OnCastStateChanged(ctx_.castService->GetSnapshot());
    }
    RefreshPowerAndRotationStates();

    // Activate initial_view cleanly BEFORE first render so zero flicker
    if (active_subview_ != initial_view) {
        SwitchToSubView(initial_view, false);
    } else {
        for (QuickSettingsSubView v : kAllQuickSettingsViews) {
            if (Widget* w = GetSubViewWidget(v)) {
                w->SetRenderOffsetDip(PointF{0.0f, 0.0f});
                w->SetVisible(v == initial_view);
                w->SetOpacity(1.0f);
            }
        }
        NotifySubViewShown(initial_view);
    }

    uint32_t target_dpi = GetDpi();
    const RectI main_bounds_px = ComputeMainCardBoundsPx(active_monitor_, target_dpi);
    target_main_bounds_px_ = main_bounds_px;
    last_window_width_dip_ = GetEffectiveFlyoutWidthDip();
    last_window_height_dip_ = ComputeDesiredCardHeightDip();

    is_opening_ = true;
    last_open_tick_ms_ = ::GetTickCount64();
    last_deactivate_tick_ms_ = 0;

    {
        struct ScopedRepositionGuard {
            bool& flag;
            explicit ScopedRepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedRepositionGuard() noexcept { flag = false; }
        } reposition_guard(is_repositioning_);

        SetBounds(main_bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (GetWindowBounds() != main_bounds_px) {
            SetBounds(main_bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    if (surface_.GetSizePx() != main_bounds_px.Size() || surface_.GetDpi() != target_dpi) {
        surface_.Resize(main_bounds_px.Width(), main_bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
    }
    widget_host_.UpdateLayout(surface_.GetSizeDip());

    if (root_widget_) {
        root_widget_->SetOpacity(1.0f);
    }

    RefreshThemeAndMaterial();
    surface_.Invalidate();
    widget_host_.RenderToSurface();

    is_flyout_visible_ = true;
    SyncAudioPeakMeteringState();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->SetTransientNavigationWindow(GetHwnd());
    }
    is_opening_ = false;
    StartOutsideWatchTimer();

    if (from_keyboard) {
        if (Widget* active_w = GetSubViewWidget(active_subview_); active_w != nullptr && active_subview_ != QuickSettingsSubView::Main) {
            active_w->RequestFocus(true);
        } else if (bento_board_ && bento_board_->IsEffectivelyEnabled()) {
            widget_host_.SetFocusedWidget(bento_board_.get(), true);
        } else {
            (void)widget_host_.MoveFocusByTab(true);
        }
    } else {
        if (Widget* active_w = GetSubViewWidget(active_subview_); active_w != nullptr && active_subview_ != QuickSettingsSubView::Main) {
            active_w->RequestFocus(false);
        } else {
            widget_host_.SetFocusedWidget(nullptr, false);
        }
    }
    if (surface_.HasDirtyRegion()) {
        widget_host_.RenderToSurface();
    }

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true, active_monitor_);
    }
}

void QuickSettingsWindow::HideFlyout(bool notify_bus, bool hide_without_activate) {
    if (ctx_.inputHook != nullptr && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearTransientNavigationWindow(GetHwnd());
    }
    const bool owned_foreground = (GetHwnd() != nullptr && ::GetForegroundWindow() == GetHwnd());
    StopOutsideWatchTimer();
    ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
    widget_host_.DismissTooltipWithInvalidate();
    if (bluetooth_subview_) {
        bluetooth_subview_->OnSubViewHidden();
    }
    if (hotspot_subview_) {
        hotspot_subview_->OnSubViewHidden();
    }
    if (ctx_.audioService != nullptr) {
        ctx_.audioService->SetPeakMeteringActive(false);
    }
    if (audio_subview_) {
        audio_subview_->OnSubViewHidden();
    }
    if (cast_subview_) {
        cast_subview_->OnSubViewHidden();
    }
    if (night_light_subview_) {
        night_light_subview_->OnSubViewHidden();
    }
    if (accessibility_subview_) {
        accessibility_subview_->OnSubViewHidden();
    }
    if (bento_board_) {
        bento_board_->ResetInteractionState(true);
    }
    widget_host_.SetFocusedWidget(nullptr);
    EnsureNoActivateStyleRestored();
    widget_host_.GetAnimations().CancelByOwnerTag(kSubViewAnimTag, false);
    for (QuickSettingsSubView v : kAllQuickSettingsViews) {
        if (Widget* w = GetSubViewWidget(v)) {
            w->SetOpacity(1.0f);
            w->SetRenderOffsetDip(PointF{0.0f, 0.0f});
        }
    }
    if (!is_flyout_visible_) {
        widget_host_.ResetPointerState(true);
        return;
    }

    is_opening_ = false;
    is_flyout_visible_ = false;

    if (root_widget_) {
        root_widget_->SetOpacity(1.0f);
    }
    if (hide_without_activate) {
        HideNoActivate();
    } else {
        Show(SW_HIDE);
    }
    widget_host_.ResetPointerState(true);
    if (!hide_without_activate && owned_foreground &&
        previous_foreground_hwnd_ != nullptr &&
        previous_foreground_hwnd_ != GetHwnd() &&
        ::IsWindow(previous_foreground_hwnd_) != FALSE &&
        ::IsWindowVisible(previous_foreground_hwnd_) != FALSE &&
        !::IsIconic(previous_foreground_hwnd_)) {
        (void)::SetForegroundWindow(previous_foreground_hwnd_);
    }
    previous_foreground_hwnd_ = nullptr;
    observed_foreground_hwnd_ = nullptr;
    pending_restore_foreground_ = false;
    surface_.SuspendSurfaceResources();
    if (ctx_.radioService != nullptr) {
        if (holding_radio_full_mode_) {
            holding_radio_full_mode_ = false;
            ctx_.radioService->ReleaseFullModeHold();
        }
        (void)ctx_.radioService->DowngradeToLightweightIfIdle();
    }
    if (ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }

    if (notify_bus && visibility_changed_cb_) {
        visibility_changed_cb_(false, active_monitor_);
    }
}

void QuickSettingsWindow::StartOutsideWatchTimer() noexcept {
    if (!IsValid() || !is_flyout_visible_) {
        return;
    }
    outside_watch_mouse_was_down_ = IsAnyMouseButtonDown();
    ::SetTimer(GetHwnd(), kTimerIdOutsideWatch, kOutsideWatchIntervalMs, nullptr);
    outside_watch_timer_active_ = true;
}

void QuickSettingsWindow::StopOutsideWatchTimer() noexcept {
    if (outside_watch_timer_active_ && IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdOutsideWatch);
    }
    outside_watch_timer_active_ = false;
    outside_watch_mouse_was_down_ = false;
}

void QuickSettingsWindow::ArmOneShotCrossPageTimer(uint32_t delay_ms) noexcept {
    if (cross_page_timer_active_ && IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdCrossPageHover);
    }
    cross_page_timer_active_ = false;
    if (delay_ms > 0u && is_flyout_visible_ && IsValid()) {
        ::SetTimer(GetHwnd(), kTimerIdCrossPageHover, delay_ms, nullptr);
        cross_page_timer_active_ = true;
    }
}

void QuickSettingsWindow::SetTextInputActive(bool active) noexcept {
    HWND hwnd = GetHwnd();
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        text_input_active_ = false;
        return;
    }
    if (active) {
        pending_restore_foreground_ = false;
        const HWND cur_fg = ::GetForegroundWindow();
        if (cur_fg != nullptr && cur_fg != hwnd &&
            !os::Win32Window::IsTaskbarWindowHandle(cur_fg) &&
            ::IsWindow(cur_fg) && ::IsWindowVisible(cur_fg)) {
            previous_foreground_hwnd_ = cur_fg;
        }
        text_input_active_ = true;
        in_focus_mode_transition_ = true;
        const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex_style & WS_EX_NOACTIVATE) != 0) {
            ::SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style & ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE));
        }
        (void)ForceActivateWindow(hwnd);
        in_focus_mode_transition_ = false;
        return;
    }

    EnsureNoActivateStyleRestored();
    if (!is_flyout_visible_ || ::GetForegroundWindow() != hwnd) {
        pending_restore_foreground_ = false;
        return;
    }
    if (IsAnyMouseButtonDown()) {
        pending_restore_foreground_ = true;
        return;
    }
    pending_restore_foreground_ = true;
    if (ctx_.eventBus != nullptr && alive_token_) {
        const auto token = alive_token_;
        ctx_.eventBus->PostCallbackToMainThread([this, token]() noexcept {
            if (token->load(std::memory_order_acquire) &&
                pending_restore_foreground_ && !text_input_active_) {
                if (!IsAnyMouseButtonDown()) {
                    RestorePreviousForegroundIfOwned();
                }
            }
        });
    } else {
        RestorePreviousForegroundIfOwned();
    }
}

void QuickSettingsWindow::EnsureNoActivateStyleRestored() noexcept {
    text_input_active_ = false;
    HWND hwnd = GetHwnd();
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((ex_style & WS_EX_NOACTIVATE) == 0) {
            ::SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex_style | WS_EX_NOACTIVATE);
        }
    }
}

void QuickSettingsWindow::RestorePreviousForegroundIfOwned() noexcept {
    pending_restore_foreground_ = false;
    HWND hwnd = GetHwnd();
    if (hwnd == nullptr || text_input_active_ || ::GetForegroundWindow() != hwnd) {
        return;
    }
    in_focus_mode_transition_ = true;
    if (previous_foreground_hwnd_ != nullptr &&
        previous_foreground_hwnd_ != hwnd &&
        ::IsWindow(previous_foreground_hwnd_) != FALSE &&
        ::IsWindowVisible(previous_foreground_hwnd_) != FALSE) {
        (void)::SetForegroundWindow(previous_foreground_hwnd_);
    }
    const HWND after_fg = ::GetForegroundWindow();
    if (after_fg != hwnd) {
        observed_foreground_hwnd_ = after_fg;
    }
    in_focus_mode_transition_ = false;
}

bool QuickSettingsWindow::IsModalInteractionLocked() const noexcept {
    return active_subview_ == QuickSettingsSubView::Bluetooth &&
           bluetooth_subview_ != nullptr &&
           bluetooth_subview_->IsPairingInteractionLocked();
}

void QuickSettingsWindow::ToggleFlyout(
    HMONITOR target_monitor,
    const RECT& anchor_btn_rect,
    bool from_keyboard,
    QuickSettingsSubView target_view) {
    if (!::IsRectEmpty(&anchor_btn_rect)) {
        last_anchor_button_rect_ = anchor_btn_rect;
    }
    if (target_monitor == nullptr) {
        POINT pt{};
        ::GetCursorPos(&pt);
        target_monitor = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }
    if (is_flyout_visible_) {
        if (target_view != QuickSettingsSubView::Main && active_subview_ != target_view) {
            SwitchToSubView(target_view, true);
            return;
        }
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
    ShowFlyout(target_monitor, from_keyboard, target_view);
}

bool QuickSettingsWindow::IsUserDraggingVolumeSlider() const noexcept {
    if (!is_flyout_visible_) {
        return false;
    }
    if (audio_subview_ && audio_subview_->IsDraggingOutputVolumeSlider()) {
        return true;
    }
    if (volume_slider_ == nullptr) {
        return false;
    }
    if (volume_slider_->IsDraggingThumb()) {
        return true;
    }
    const uint64_t now_ms = ::GetTickCount64();
    return last_user_volume_tick_ms_ != 0 && now_ms >= last_user_volume_tick_ms_ &&
           (now_ms - last_user_volume_tick_ms_) <= kUserSliderSuppressOsdWindowMs;
}

bool QuickSettingsWindow::IsUserDraggingBrightnessSlider() const noexcept {
    if (!is_flyout_visible_ || brightness_slider_ == nullptr) {
        return false;
    }
    if (brightness_slider_->IsDraggingThumb()) {
        return true;
    }
    const uint64_t now_ms = ::GetTickCount64();
    return last_user_brightness_tick_ms_ != 0 && now_ms >= last_user_brightness_tick_ms_ &&
           (now_ms - last_user_brightness_tick_ms_) <= kUserSliderSuppressOsdWindowMs;
}

void QuickSettingsWindow::OnRadioNetworkStateChanged(const RadioNetworkSnapshot& snapshot) {
    radio_snapshot_ = snapshot;
    UpdateTileLabelsAndStates(is_flyout_visible_);
    if (wifi_subview_) {
        wifi_subview_->UpdateSnapshot(snapshot);
    }
    if (hotspot_subview_) {
        hotspot_subview_->UpdateSnapshot(snapshot);
    }
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::OnBluetoothStateChanged(const BluetoothSnapshot& snapshot) {
    bluetooth_snapshot_ = snapshot;
    UpdateTileLabelsAndStates(is_flyout_visible_);
    if (snapshot.pairing_prompt.IsActive() &&
        IsValid() &&
        ::IsWindowVisible(GetHwnd()) != FALSE) {
        if (active_subview_ != QuickSettingsSubView::Bluetooth) {
            SwitchToSubView(QuickSettingsSubView::Bluetooth, false);
        }
    }
    if (bluetooth_subview_) {
        bluetooth_subview_->UpdateSnapshot(snapshot);
    }
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::OnAudioStateChanged(const AudioEndpointSnapshot& snapshot) {
    audio_snapshot_ = snapshot;

    if (volume_slider_) {
        volume_slider_->SetEnabled(true);
        volume_slider_->SetTrackEnabled(snapshot.has_available_endpoint);
        if (!volume_slider_->IsDraggingThumb()) {
            volume_slider_->SetValue(
                snapshot.has_available_endpoint ? static_cast<float>(snapshot.volume_percent) : 0.0f,
                false,
                false);
        }
        volume_slider_->SetMutedAppearance(snapshot.is_muted || !snapshot.has_available_endpoint);
        volume_slider_->SetLeadingIcon(
            SelectVolumeGlyph(snapshot.volume_percent, snapshot.is_muted, snapshot.has_available_endpoint),
            snapshot.has_available_endpoint);
        volume_slider_->SetLeadingIconTooltip(
            snapshot.is_muted ? TrZhEnC(L"取消静音", L"Unmute") : TrZhEnC(L"静音", L"Mute"));
    }

    if (mic_mute_btn_) {
        mic_mute_btn_->SetVisible(snapshot.has_capture_endpoint);
        mic_mute_btn_->SetIconGlyph(
            snapshot.is_mic_muted ? FluentIconGlyph::MicOff : FluentIconGlyph::Microphone,
            15.0f);
        mic_mute_btn_->SetVisualStyle(
            snapshot.is_mic_muted ? ButtonVisualStyle::Accent : ButtonVisualStyle::Subtle);
        mic_mute_btn_->SetTooltipText(
            snapshot.is_mic_muted
                ? TrZhEnC(L"取消麦克风静音", L"Unmute microphone")
                : TrZhEnC(L"麦克风静音", L"Mute microphone"));
    }

    if (audio_subview_) {
        audio_subview_->SetOutputState(
            snapshot.has_available_endpoint ? snapshot.output_devices : std::vector<AudioDeviceInfo>{},
            snapshot.has_available_endpoint,
            snapshot.is_muted,
            snapshot.volume_percent);
        audio_subview_->SetCaptureState(
            snapshot.input_devices,
            snapshot.has_capture_endpoint,
            snapshot.is_mic_muted,
            snapshot.mic_volume_percent);
    }

    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnAudioDevicesChanged(const std::vector<AudioDeviceInfo>& devices) {
    if (audio_subview_) {
        audio_subview_->SetDevices(devices);
    }
    if (ctx_.audioService != nullptr) {
        OnAudioStateChanged(ctx_.audioService->GetSnapshot());
    }
}

void QuickSettingsWindow::OnAudioAppSessionsChanged(const std::vector<AudioAppSessionInfo>& sessions) {
    if (audio_subview_) {
        audio_subview_->SetAppSessions(sessions);
    }
    if (is_flyout_visible_ && active_subview_ == QuickSettingsSubView::AudioOutput) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnAudioPeakMetersChanged(const AudioPeakMeterSnapshot& peaks) {
    if (!is_flyout_visible_ || active_subview_ != QuickSettingsSubView::AudioOutput || !audio_subview_) {
        return;
    }
    audio_subview_->UpdatePeakMeters(peaks);
    if (surface_.IsValid() && surface_.HasDirtyRegion()) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnBrightnessStateChanged(const DisplayBrightnessSnapshot& snapshot) {
    if (is_flyout_visible_ && active_monitor_ != nullptr &&
        snapshot.active_monitor != nullptr &&
        snapshot.active_monitor != active_monitor_) {
        return;
    }
    const bool visibility_changed =
        !brightness_slider_ || (brightness_slider_->IsVisible() != snapshot.is_supported);
    brightness_snapshot_ = snapshot;

    if (brightness_slider_) {
        brightness_slider_->SetEnabled(snapshot.is_supported);
        brightness_slider_->SetVisible(snapshot.is_supported);
        if (!brightness_slider_->IsDraggingThumb()) {
            brightness_slider_->SetValue(
                static_cast<float>(std::clamp(snapshot.brightness_percent, 0, 100)),
                false,
                false);
        }
    }

    if (visibility_changed) {
        SyncDynamicLayoutAndHeight(is_flyout_visible_);
    } else if (is_flyout_visible_ && surface_.IsValid() && surface_.HasDirtyRegion()) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnNightLightStateChanged(const NightLightSnapshot& snapshot) {
    night_light_snapshot_ = snapshot;
    if (night_light_subview_) {
        night_light_subview_->OnNightLightStateChanged(snapshot);
    }
    if (bento_board_) {
        bento_board_->Invalidate();
    }
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::OnKeepAwakeStateChanged(const KeepAwakeSnapshot& snapshot) {
    keep_awake_snapshot_ = snapshot;
    if (keep_awake_subview_) {
        keep_awake_subview_->OnKeepAwakeStateChanged(snapshot);
    }
    if (bento_board_) {
        bento_board_->Invalidate();
    }
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnCastStateChanged(const CastSnapshot& snapshot) {
    cast_snapshot_ = snapshot;
    if (cast_subview_) {
        cast_subview_->OnCastStateChanged(snapshot);
    }
    if (bento_board_) {
        bento_board_->Invalidate();
    }
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::RefreshPowerAndRotationStates() {
    battery_snapshot_ = os::PowerAndSession::QueryBatteryStatus();
    has_battery_ = battery_snapshot_.has_battery;
    is_on_dc_battery_ =
        battery_snapshot_.has_battery &&
        !battery_snapshot_.ac_online &&
        !battery_snapshot_.is_charging;
    is_charging_ = battery_snapshot_.is_charging;
    battery_percent_ = static_cast<int32_t>(battery_snapshot_.percent);
    battery_saver_active_ = os::PowerAndSession::IsCustomPowerSaverActive();

    QueryAutoRotationStatus(rotation_hw_supported_, rotation_can_toggle_, rotation_locked_);
    accessibility_any_available_ = os::HasAnyQuickAccessibilityFeature();

    current_projection_mode_ = ProjectionSubView::QuerySystemTopologyMode();
    if (projection_subview_) {
        projection_subview_->RefreshCurrentTopology();
    }

    UpdateTileLabelsAndStates(is_flyout_visible_);
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::UpdateTileLabelsAndStates(bool /*animate*/) {
    if (bento_board_) {
        bento_board_->Invalidate();
    }

    if (volume_slider_) {
        volume_slider_->SetLeadingIconTooltip(
            audio_snapshot_.is_muted ? TrZhEnC(L"取消静音", L"Unmute") : TrZhEnC(L"静音", L"Mute"));
        volume_slider_->SetTrailingIconTooltip(TrZhEnC(L"音频输出", L"Audio output"));
    }

    if (battery_footer_btn_) {
        battery_footer_btn_->SetVisible(has_battery_);
        if (has_battery_) {
            battery_footer_btn_->SetBatteryIcon(battery_snapshot_);
            battery_footer_btn_->SetText(std::format(L"{}%", battery_percent_));
            battery_footer_btn_->SetTooltipText(
                os::PowerAndSession::FormatBatteryStatusTooltip(
                    battery_snapshot_,
                    I18n::GetLanguage()));
            const RectF cur_rc = battery_footer_btn_->GetBounds();
            if (!cur_rc.IsEmpty()) {
                const SizeF measured = battery_footer_btn_->Measure(SizeF{112.0f, cur_rc.Height()});
                const float bat_w = std::clamp(std::ceil(measured.width), 62.0f, 108.0f);
                if (std::abs(cur_rc.Width() - bat_w) > 0.5f) {
                    battery_footer_btn_->Arrange(RectF::FromXYWH(cur_rc.left, cur_rc.top, bat_w, cur_rc.Height()));
                }
            }
        }
    }

    if (mic_mute_btn_) {
        mic_mute_btn_->SetVisible(audio_snapshot_.has_capture_endpoint);
        mic_mute_btn_->SetIconGlyph(
            audio_snapshot_.is_mic_muted ? FluentIconGlyph::MicOff : FluentIconGlyph::Microphone,
            15.0f);
        mic_mute_btn_->SetVisualStyle(
            audio_snapshot_.is_mic_muted ? ButtonVisualStyle::Accent : ButtonVisualStyle::Subtle);
        mic_mute_btn_->SetTooltipText(
            audio_snapshot_.is_mic_muted
                ? TrZhEnC(L"取消麦克风静音", L"Unmute microphone")
                : TrZhEnC(L"麦克风静音", L"Mute microphone"));
    }

    if (audio_output_btn_) {
        audio_output_btn_->SetTooltipText(TrZhEnC(L"音频输出", L"Audio output"));
    }

    if (theme_toggle_btn_) {
        const bool is_dark = (ctx_.themeManager != nullptr)
            ? ctx_.themeManager->IsDarkMode()
            : ThemeManager::QuerySystemDarkMode();
        // Action-oriented Sun/Moon icon: Dark -> Sun (switch to Light), Light -> Moon (switch to Dark)
        theme_toggle_btn_->SetIconGlyph(
            is_dark ? FluentIconGlyph::ThemeSun : FluentIconGlyph::ThemeMoon,
            15.0f);
        theme_toggle_btn_->SetTooltipText(
            is_dark
                ? TrZhEnC(L"浅色模式", L"Light mode")
                : TrZhEnC(L"深色模式", L"Dark mode"));
    }

    if (settings_btn_) {
        settings_btn_->SetTooltipText(TrZhEnC(L"设置", L"Settings"));
    }
}

void QuickSettingsWindow::OnExternalPowerSaverStateChanged() {
    const bool now_active = os::PowerAndSession::IsCustomPowerSaverActive();
    const bool saver_changed = (now_active != battery_saver_active_);
    if (saver_changed) {
        battery_saver_active_ = now_active;
        power_saver_display_switch_until_ms_.store(
            ::GetTickCount64() + 1200ULL, std::memory_order_release);
    }

    // When hidden, ShowFlyoutAtAnchor() refreshes full power & battery state on open;
    // skip background battery queries and layout work to stay zero-overhead.
    if (!is_flyout_visible_) {
        return;
    }

    const os::BatteryStatusSnapshot prev_bat = battery_snapshot_;
    const os::BatteryStatusSnapshot new_bat = os::PowerAndSession::QueryBatteryStatus();
    const bool bat_changed = (new_bat != prev_bat);
    if (!saver_changed && !bat_changed) {
        return;
    }

    battery_snapshot_ = new_bat;
    const bool has_battery_changed = (has_battery_ != new_bat.has_battery);
    has_battery_ = new_bat.has_battery;
    is_on_dc_battery_ =
        new_bat.has_battery &&
        !new_bat.ac_online &&
        !new_bat.is_charging;
    is_charging_ = new_bat.is_charging;
    battery_percent_ = static_cast<int32_t>(new_bat.percent);

    UpdateTileLabelsAndStates(true);
    if (has_battery_changed) {
        SyncDynamicLayoutAndHeight(true);
    }
    widget_host_.RenderToSurface();
}

void QuickSettingsWindow::ToggleBatterySaverAsync() {
    const bool target_enable = !battery_saver_active_;
    battery_saver_active_ = target_enable;
    battery_snapshot_ = os::PowerAndSession::QueryBatteryStatus();
    os::PowerAndSession::NotifyManualCustomPowerSaverToggle(
        target_enable,
        battery_snapshot_,
        os::QueryEnergySaverBatteryThresholdPercent());
    os::PowerAndSession::SetCustomPowerSaverDesired(target_enable);

    battery_snapshot_ = os::PowerAndSession::QueryBatteryStatus();
    UpdateTileLabelsAndStates(true);
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::SystemStatusChangedEvent{});
    }

    power_saver_display_switch_until_ms_.store(::GetTickCount64() + 1200ULL, std::memory_order_release);

    const std::shared_ptr<std::atomic<bool>> token = alive_token_;
    EventBus* bus = ctx_.eventBus;
    os::DisplayBrightnessService* brightness_svc = ctx_.brightnessService;
    const HMONITOR target_mon = active_monitor_;

    auto task = [this, token, bus, brightness_svc, target_mon]() {
        if (!token || !token->load(std::memory_order_acquire)) {
            return;
        }

        auto query_brightness = [brightness_svc]() -> std::optional<int32_t> {
            if (brightness_svc == nullptr) {
                return std::nullopt;
            }
            for (int i = 0; i < 10 && !brightness_svc->IsSupported(); ++i) {
                if (!brightness_svc->IsRunning()) {
                    break;
                }
                ::Sleep(10);
            }
            if (!brightness_svc->IsSupported()) {
                return std::nullopt;
            }
            return std::clamp(brightness_svc->GetBrightnessPercent(), 0, 100);
        };

        auto apply_brightness = [brightness_svc, target_mon](int32_t pct) {
            if (brightness_svc != nullptr && brightness_svc->IsSupported()) {
                brightness_svc->SetBrightnessPercent(pct, /*suppressOsd=*/true, target_mon);
            }
        };

        os::PowerAndSession::SyncCustomPowerSaverOnWorker(query_brightness, apply_brightness);

        if (bus != nullptr && token->load(std::memory_order_acquire)) {
            bus->PostCallbackToMainThread([this, token, bus, brightness_svc]() {
                if (!token || !token->load(std::memory_order_acquire)) {
                    return;
                }
                RefreshPowerAndRotationStates();
                if (brightness_svc != nullptr) {
                    OnBrightnessStateChanged(brightness_svc->GetSnapshot());
                }
                if (is_flyout_visible_) {
                    widget_host_.RenderToSurface();
                }
                bus->Publish(events::SystemStatusChangedEvent{});
            });
        }
    };

    if (ctx_.threadPool != nullptr) {
        ctx_.threadPool->SubmitMta(std::move(task));
    } else {
        std::thread(std::move(task)).detach();
    }
}

void QuickSettingsWindow::ToggleRotationLock() {
    if (!rotation_can_toggle_) {
        return;
    }

    const bool target_lock = !rotation_locked_;
    bool applied = false;
    if (auto pfn_set_ar = ResolveSetAutoRotationFn()) {
        applied = (pfn_set_ar(target_lock ? FALSE : TRUE) != FALSE);
    }

    QueryAutoRotationStatus(rotation_hw_supported_, rotation_can_toggle_, rotation_locked_);
    UpdateTileLabelsAndStates(applied && (rotation_locked_ == target_lock));
    if (is_flyout_visible_) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::ToggleSystemDarkLightTheme() {
    const bool currently_dark = (ctx_.themeManager != nullptr)
        ? ctx_.themeManager->IsDarkMode()
        : ThemeManager::QuerySystemDarkMode();
    const DWORD new_light_val = currently_dark ? 1u : 0u;

    HKEY key = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE,
            nullptr,
            &key,
            nullptr) == ERROR_SUCCESS && key != nullptr) {
        (void)::RegSetValueExW(
            key,
            L"AppsUseLightTheme",
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&new_light_val),
            sizeof(new_light_val));
        (void)::RegSetValueExW(
            key,
            L"SystemUsesLightTheme",
            0,
            REG_DWORD,
            reinterpret_cast<const BYTE*>(&new_light_val),
            sizeof(new_light_val));
        ::RegCloseKey(key);
    }

    (void)::SendNotifyMessageW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"ImmersiveColorSet"));

    if (ctx_.configCenter != nullptr) {
        ThemeConfig theme_cfg = ctx_.configCenter->GetThemeConfig();
        if (theme_cfg.mode.GetColorModeEnum() != ThemeColorMode::System) {
            theme_cfg.mode.color_mode = currently_dark ? "light" : "dark";
            (void)ctx_.configCenter->SaveThemeConfig(theme_cfg, /*notify_listeners=*/true);
        }
    }

    if (ctx_.themeManager != nullptr) {
        (void)ctx_.themeManager->RefreshTheme(/*force_broadcast=*/true);
    } else {
        RefreshThemeAndMaterial();
    }
}

void QuickSettingsWindow::SwitchToAudioOutputSubView(bool show_subview, bool animate) {
    SwitchToSubView(show_subview ? QuickSettingsSubView::AudioOutput : QuickSettingsSubView::Main, animate);
}

void QuickSettingsWindow::SwitchToSubView(QuickSettingsSubView target_view, bool animate) {
    EnsureWidgetTreeBuilt();
    if (active_subview_ == target_view) {
        return;
    }
    const bool preserve_kb_focus = widget_host_.IsFocusFromKeyboard();
    ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
    widget_host_.DismissTooltipWithInvalidate();
    widget_host_.ResetPointerState(true);

    const QuickSettingsSubView prev_view = active_subview_;
    NotifySubViewHidden(prev_view);
    active_subview_ = target_view;

    NotifySubViewShown(target_view);
    SyncAudioPeakMeteringState();

    widget_host_.GetAnimations().CancelByOwnerTag(kSubViewAnimTag);

    for (QuickSettingsSubView v : kAllQuickSettingsViews) {
        if (Widget* w = GetSubViewWidget(v)) {
            w->SetRenderOffsetDip(PointF{0.0f, 0.0f});
            w->SetVisible(v == target_view);
            w->SetOpacity(1.0f);
        }
    }

    SyncDynamicLayoutAndHeight(false);

    Widget* incoming = GetSubViewWidget(target_view);
    (void)animate;
    (void)prev_view;

    if (is_flyout_visible_) {
        if (target_view == QuickSettingsSubView::Main) {
            if (bento_board_ && bento_board_->IsEffectivelyEnabled()) {
                widget_host_.SetFocusedWidget(bento_board_.get(), preserve_kb_focus);
            } else {
                widget_host_.SetFocusedWidget(nullptr, false);
            }
        } else if (incoming != nullptr) {
            incoming->RequestFocus(preserve_kb_focus);
        }
    }
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnConfigReloaded() {
    LoadSmallTileOrderFromConfig();
    ApplyLayoutStyleToControls();
    RefreshThemeAndMaterial();
    SyncDynamicLayoutAndHeight(is_flyout_visible_);
}

void QuickSettingsWindow::RefreshThemeAndMaterial() {
    if (IsValid() && ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        // Match DWM DWMWCP_ROUND (8 DIP) cleanly so zero backdrop corner bleed occurs
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(GetHwnd(), core::ShellSurfaceKind::Flyout, true);
    }

    UpdateTileLabelsAndStates(false);
    if (wifi_subview_) {
        wifi_subview_->UpdateSnapshot(radio_snapshot_);
    }
    if (bluetooth_subview_) {
        bluetooth_subview_->UpdateSnapshot(bluetooth_snapshot_);
    }
    if (hotspot_subview_) {
        hotspot_subview_->UpdateSnapshot(radio_snapshot_);
    }
    if (projection_subview_) {
        projection_subview_->RefreshCurrentTopology();
    }
    if (audio_subview_) {
        audio_subview_->Invalidate();
    }
    if (cast_subview_) {
        cast_subview_->OnCastStateChanged(cast_snapshot_);
    }
    if (night_light_subview_) {
        night_light_subview_->OnNightLightStateChanged(night_light_snapshot_);
    }
    if (keep_awake_subview_) {
        keep_awake_subview_->OnKeepAwakeStateChanged(keep_awake_snapshot_);
    }
    if (accessibility_subview_) {
        if (active_subview_ == QuickSettingsSubView::Accessibility) {
            accessibility_subview_->RefreshStateNow();
        } else {
            accessibility_subview_->Invalidate();
        }
    }
    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::OnDeviceLostRecovered() {
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void QuickSettingsWindow::RepositionOnActiveMonitor() {
    RepositionOnActiveMonitorImpl(true);
}

void QuickSettingsWindow::RepositionOnActiveMonitorImpl(bool render_if_visible, uint32_t dpi_override) {
    if (!is_flyout_visible_ || !IsValid()) {
        return;
    }
    uint32_t target_dpi = (dpi_override > 0) ? dpi_override : GetDpi();
    const RectI main_bounds_px = ComputeMainCardBoundsPx(active_monitor_, target_dpi, dpi_override);
    target_main_bounds_px_ = main_bounds_px;
    last_window_width_dip_ = GetEffectiveFlyoutWidthDip();
    last_window_height_dip_ = ComputeDesiredCardHeightDip(active_monitor_);

    suppress_sync_paint_ = true;
    {
        struct ScopedRepositionGuard {
            bool& flag;
            explicit ScopedRepositionGuard(bool& f) noexcept : flag(f) { flag = true; }
            ~ScopedRepositionGuard() noexcept { flag = false; }
        } reposition_guard(is_repositioning_);

        SetBounds(main_bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        if (GetWindowBounds() != main_bounds_px) {
            SetBounds(main_bounds_px, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
    }
    if (surface_.GetSizePx() != main_bounds_px.Size() || surface_.GetDpi() != target_dpi) {
        surface_.Resize(main_bounds_px.Width(), main_bounds_px.Height(), target_dpi);
        widget_host_.SetDpi(target_dpi);
    }
    widget_host_.UpdateLayout(surface_.GetSizeDip());
    surface_.Invalidate();
    suppress_sync_paint_ = false;
    if (render_if_visible) {
        widget_host_.RenderToSurface();
    }
}

void QuickSettingsWindow::TrimResources() {
    if (!is_flyout_visible_ && !is_opening_) {
        StopOutsideWatchTimer();
        surface_.SuspendSurfaceResources();
        if (ctx_.radioService != nullptr) {
            (void)ctx_.radioService->DowngradeToLightweightIfIdle();
        }
    }
}

RectI QuickSettingsWindow::ComputeMainCardBoundsPx(
    HMONITOR target_monitor,
    uint32_t& out_dpi,
    uint32_t dpi_override) const noexcept {
    out_dpi = (dpi_override > 0) ? dpi_override : GetDpiForMonitorSafe(target_monitor);

    RectI mon_rect{};
    RectI work_rect{};
    int32_t expanded_taskbar_top = 0;

    if (ctx_.workAreaMgr != nullptr && target_monitor != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            mon_rect = mon->monitor_rect;
            work_rect = mon->work_area_rect;
            if (dpi_override == 0) {
                out_dpi = mon->dpi;
            }
            if (mon->taskbar_full_rect.IsEmpty()) {
                expanded_taskbar_top = mon->work_area_rect.bottom;
            } else if (dpi_override == 0 || mon->dpi == out_dpi) {
                expanded_taskbar_top = mon->taskbar_full_rect.top;
            } else {
                expanded_taskbar_top = (std::min)(
                    work_rect.bottom,
                    mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi));
            }
        }
    }
    if (mon_rect.IsEmpty() && target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            mon_rect = FromWin32Rect(mi.rcMonitor);
            work_rect = FromWin32Rect(mi.rcWork);
            expanded_taskbar_top = (std::min)(
                work_rect.bottom,
                mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi));
        }
    }
    if (mon_rect.IsEmpty()) {
        mon_rect = RectI{0, 0, 1920, 1080};
        work_rect = RectI{0, 0, 1920, 1032};
        expanded_taskbar_top =
            mon_rect.bottom - DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, out_dpi);
    }

    const int32_t margin_px = DipToPhysical(kScreenEdgeMarginDip, out_dpi);
    const int32_t width_px = DipToPhysical(GetEffectiveFlyoutWidthDip(), out_dpi);
    const int32_t max_avail_h = (std::max)(220, expanded_taskbar_top - mon_rect.top - margin_px * 2);
    const int32_t desired_main_h = DipToPhysical(ComputeDesiredCardHeightDip(target_monitor), out_dpi);

    const int32_t right_px = mon_rect.right - margin_px;
    const int32_t bottom_px = expanded_taskbar_top - margin_px;
    const int32_t main_h = (std::min)(desired_main_h, max_avail_h);

    return RectI{right_px - width_px, bottom_px - main_h, right_px, bottom_px};
}

FluentIconGlyph QuickSettingsWindow::SelectVolumeGlyph(
    int32_t volume_percent,
    bool is_muted,
    bool has_endpoint) noexcept {
    if (!has_endpoint || is_muted || volume_percent <= 0) {
        return FluentIconGlyph::VolumeMute;
    }
    if (volume_percent < 33) {
        return FluentIconGlyph::Volume1;
    }
    if (volume_percent < 66) {
        return FluentIconGlyph::Volume2;
    }
    return FluentIconGlyph::Volume3;
}

void QuickSettingsWindow::LoadSmallTileOrderFromConfig() {
    static constexpr std::array<std::pair<std::string_view, SmallTileId>, 11> kNameMap = {{
        {"wlan", SmallTileId::Wlan},
        {"bluetooth", SmallTileId::Bluetooth},
        {"hotspot", SmallTileId::Hotspot},
        {"airplane", SmallTileId::Airplane},
        {"night_light", SmallTileId::NightLight},
        {"keep_awake", SmallTileId::KeepAwake},
        {"project", SmallTileId::Project},
        {"cast", SmallTileId::Cast},
        {"energy_saver", SmallTileId::EnergySaver},
        {"rotation_lock", SmallTileId::RotationLock},
        {"accessibility", SmallTileId::Accessibility},
    }};
    std::vector<SmallTileId> order;
    order.reserve(kNameMap.size());
    if (ctx_.configCenter != nullptr) {
        const AppConfig cfg = ctx_.configCenter->GetConfig();
        layout_style_ = cfg.flyouts.GetQuickSettingsStyleEnum();
        for (const auto& name : cfg.flyouts.quick_settings_tile_order) {
            for (const auto& [k, id] : kNameMap) {
                if (k == name && std::find(order.begin(), order.end(), id) == order.end()) {
                    order.push_back(id);
                    break;
                }
            }
        }
    }
    size_t front_insert = 0;
    for (SmallTileId conn_id : {SmallTileId::Wlan, SmallTileId::Bluetooth}) {
        if (std::find(order.begin(), order.end(), conn_id) == order.end()) {
            order.insert(order.begin() + static_cast<std::ptrdiff_t>(front_insert), conn_id);
            ++front_insert;
        }
    }
    for (const auto& [_, id] : kNameMap) {
        if (std::find(order.begin(), order.end(), id) == order.end()) {
            order.push_back(id);
        }
    }
    small_tile_order_ = std::move(order);
}

float QuickSettingsWindow::GetEffectiveFlyoutWidthDip() const noexcept {
    return (layout_style_ == QuickSettingsLayoutStyle::Win11)
        ? kWin11FlyoutWidthDip
        : kBentoFlyoutWidthDip;
}

void QuickSettingsWindow::ApplyLayoutStyleToControls() {
    const bool is_win11 = (layout_style_ == QuickSettingsLayoutStyle::Win11);
    if (!is_win11 && bento_board_) {
        bento_board_->ResetCrossPageHoverZone();
    }

    if (brightness_slider_) {
        brightness_slider_->SetVisualStyle(
            is_win11 ? ui::SliderVisualStyle::Standard : ui::SliderVisualStyle::Capsule);
        brightness_slider_->SetCapsuleSurfaceElevated(!is_win11);
        brightness_slider_->SetShowInlineValueText(!is_win11);
        brightness_slider_->SetInlineValueOnlyOnInteract(true);
        brightness_slider_->SetShowValueBubble(is_win11);
    }

    if (volume_slider_) {
        volume_slider_->SetVisualStyle(
            is_win11 ? ui::SliderVisualStyle::Standard : ui::SliderVisualStyle::Capsule);
        volume_slider_->SetCapsuleSurfaceElevated(!is_win11);
        volume_slider_->SetShowInlineValueText(!is_win11);
        volume_slider_->SetInlineValueOnlyOnInteract(true);
        volume_slider_->SetShowValueBubble(is_win11);
        if (is_win11) {
            // Keep Brightness & Volume tracks 100% equal-length in Win11 style; AudioOutput sits in footer
            volume_slider_->ClearTrailingIcon();
        } else {
            volume_slider_->SetTrailingIcon(FluentIconGlyph::VolumeMixer);
        }
    }

    const ui::SliderVisualStyle subview_slider_style =
        is_win11 ? ui::SliderVisualStyle::Standard : ui::SliderVisualStyle::Capsule;
    if (audio_subview_) {
        audio_subview_->SetSliderStyle(subview_slider_style);
    }
    if (night_light_subview_) {
        night_light_subview_->SetSliderStyle(subview_slider_style);
    }

    const float footer_btn_r = is_win11 ? 6.0f : 16.0f;
    if (battery_footer_btn_) {
        battery_footer_btn_->SetCornerRadius(footer_btn_r);
    }
    if (audio_output_btn_) {
        audio_output_btn_->SetCornerRadius(footer_btn_r);
        audio_output_btn_->SetVisible(is_win11);
    }
    if (mic_mute_btn_) {
        mic_mute_btn_->SetCornerRadius(footer_btn_r);
    }
    if (theme_toggle_btn_) {
        theme_toggle_btn_->SetCornerRadius(footer_btn_r);
    }
    if (settings_btn_) {
        settings_btn_->SetCornerRadius(footer_btn_r);
    }
}

void QuickSettingsWindow::PersistSmallTileOrder() {
    if (ctx_.configCenter == nullptr) {
        return;
    }
    auto tile_to_key = [](SmallTileId id) noexcept -> std::string_view {
        switch (id) {
            case SmallTileId::Wlan:         return "wlan";
            case SmallTileId::Bluetooth:    return "bluetooth";
            case SmallTileId::Hotspot:      return "hotspot";
            case SmallTileId::Airplane:     return "airplane";
            case SmallTileId::NightLight:   return "night_light";
            case SmallTileId::KeepAwake:    return "keep_awake";
            case SmallTileId::Project:      return "project";
            case SmallTileId::Cast:         return "cast";
            case SmallTileId::EnergySaver:  return "energy_saver";
            case SmallTileId::RotationLock: return "rotation_lock";
            case SmallTileId::Accessibility: return "accessibility";
        }
        return "wlan";
    };
    std::vector<std::string> keys;
    keys.reserve(small_tile_order_.size());
    for (SmallTileId id : small_tile_order_) {
        keys.emplace_back(tile_to_key(id));
    }
    (void)ctx_.configCenter->UpdateQuickSettingsTileOrder(std::move(keys));
}

QuickSettingsWindow::MainLayoutMetrics QuickSettingsWindow::ComputeMainLayoutMetrics() const {
    MainLayoutMetrics m{};
    m.style = layout_style_;
    m.flyout_w = GetEffectiveFlyoutWidthDip();
    m.show_wlan = radio_snapshot_.wlan_supported;
    m.show_bt = bluetooth_snapshot_.supported;
    m.show_brightness = brightness_snapshot_.is_supported;

    auto is_tile_supported = [this](SmallTileId id) noexcept -> bool {
        switch (id) {
            case SmallTileId::Wlan:         return radio_snapshot_.wlan_supported;
            case SmallTileId::Bluetooth:    return bluetooth_snapshot_.supported;
            case SmallTileId::Hotspot:      return radio_snapshot_.hotspot_supported;
            case SmallTileId::Airplane:     return radio_snapshot_.airplane_mode_supported;
            case SmallTileId::NightLight:   return night_light_snapshot_.is_supported;
            case SmallTileId::KeepAwake:    return true;
            case SmallTileId::Project:      return true;
            case SmallTileId::Cast:         return cast_snapshot_.is_supported;
            case SmallTileId::EnergySaver:  return true;
            case SmallTileId::RotationLock: return rotation_hw_supported_;
            case SmallTileId::Accessibility: return accessibility_any_available_;
        }
        return false;
    };

    const bool include_conn_in_grid = (m.style == QuickSettingsLayoutStyle::Win11);
    m.visible_tiles.reserve(small_tile_order_.size());
    for (SmallTileId id : small_tile_order_) {
        if (!include_conn_in_grid && (id == SmallTileId::Wlan || id == SmallTileId::Bluetooth)) {
            continue;
        }
        if (is_tile_supported(id)) {
            m.visible_tiles.push_back(id);
        }
    }

    if (m.style == QuickSettingsLayoutStyle::Win11) {
        m.outer_pad = kWin11OuterPadDip;
        const int total_capsules = static_cast<int>(m.visible_tiles.size());
        const int page_count = (total_capsules > 0)
            ? ((total_capsules + kWin11TilesPerPage - 1) / kWin11TilesPerPage)
            : 0;
        const int rows = (page_count > 1)
            ? kWin11RowsPerPage
            : ((total_capsules > 0) ? ((total_capsules + kWin11ColsPerPage - 1) / kWin11ColsPerPage) : 0);

        m.board_h = (rows > 0)
            ? (static_cast<float>(rows) * kWin11TileCellHeightDip +
               static_cast<float>(rows - 1) * kWin11TileRowGapDip)
            : 0.0f;

        if (rows > 0) {
            m.divider_y = m.outer_pad + m.board_h + kWin11DividerGapTopDip;
            m.sliders_top = m.divider_y + kWin11DividerGapBottomDip;
        } else {
            m.divider_y = m.outer_pad;
            m.sliders_top = m.outer_pad;
        }

        m.sliders_h = m.show_brightness
            ? (kWin11SliderHeightDip * 2.0f + kWin11SliderGapDip)
            : kWin11SliderHeightDip;
        m.sliders_card_top = m.sliders_top;
        m.sliders_card_h = m.sliders_h;

        m.footer_tray_top = m.sliders_top + m.sliders_h + kWin11FooterTopGapDip;
        m.footer_top = m.footer_tray_top + (kWin11FooterTrayHeightDip - 32.0f) * 0.5f;
        m.main_content_h = m.footer_tray_top + kWin11FooterTrayHeightDip;
        return m;
    }

    // Modern Bento Soft Modular Layout (Connectivity -> 4xN Soft Tiles -> Standalone Capsules -> Floating Footer)
    m.outer_pad = kBentoOuterPadDip;
    const bool has_conn = m.show_wlan || m.show_bt;
    m.conn_row_h = has_conn ? kBentoConnRowHeightDip : 0.0f;

    const int tile_rows = m.visible_tiles.empty()
        ? 0
        : static_cast<int>((m.visible_tiles.size() + 3u) / 4u);
    m.tiles_top_in_board = (has_conn && tile_rows > 0)
        ? (m.conn_row_h + kBentoSectionGapTopDip)
        : m.conn_row_h;
    m.tiles_grid_h = (tile_rows > 0)
        ? (static_cast<float>(tile_rows) * kBentoTileCellHeightDip +
           static_cast<float>(tile_rows - 1) * kBentoTileRowGapDip)
        : 0.0f;
    m.board_h = (tile_rows > 0)
        ? (m.tiles_top_in_board + m.tiles_grid_h)
        : m.conn_row_h;

    m.sliders_top = m.outer_pad + m.board_h + ((m.board_h > 0.5f) ? kBentoSectionGapSlidersDip : 0.0f);
    m.sliders_h = m.show_brightness
        ? (kBentoSliderHeightDip * 2.0f + kBentoSliderGapDip)
        : kBentoSliderHeightDip;
    m.sliders_card_top = m.sliders_top;
    m.sliders_card_h = 0.0f;

    m.footer_tray_top = m.sliders_top + m.sliders_h + kBentoFooterTopGapDip;
    m.footer_top = m.footer_tray_top;
    m.main_content_h = m.footer_top + kBentoFooterHeightDip + kBentoBottomPadDip;
    return m;
}

float QuickSettingsWindow::ComputeDesiredCardHeightDip(HMONITOR monitor_override) const {
    const float main_h = ComputeMainLayoutMetrics().main_content_h;
    if (active_subview_ == QuickSettingsSubView::Main) {
        return main_h;
    }
    const float min_subview_h = (std::max)(main_h, qs_style::kSubViewMinHeightDip);
    if (active_subview_ == QuickSettingsSubView::AudioOutput && audio_subview_) {
        HMONITOR mon = (monitor_override != nullptr) ? monitor_override : active_monitor_;
        uint32_t dpi = GetDpiForMonitorSafe(mon);
        int32_t avail_h_px = 0;
        if (ctx_.workAreaMgr != nullptr) {
            if (const MonitorInfo* info = ctx_.workAreaMgr->FindMonitor(mon)) {
                dpi = info->dpi;
                const int32_t taskbar_top = info->taskbar_full_rect.IsEmpty()
                    ? info->work_area_rect.bottom
                    : info->taskbar_full_rect.top;
                const int32_t margin_px = DipToPhysical(kScreenEdgeMarginDip, dpi);
                avail_h_px = taskbar_top - info->monitor_rect.top - margin_px * 2;
            }
        }
        if (avail_h_px <= 0 && mon != nullptr) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(mon, &mi)) {
                const int32_t taskbar_top = (std::min)(
                    static_cast<int32_t>(mi.rcWork.bottom),
                    static_cast<int32_t>(mi.rcMonitor.bottom) -
                        DipToPhysical(WorkAreaManager::kDefaultFullTaskbarHeightDip, dpi));
                const int32_t margin_px = DipToPhysical(kScreenEdgeMarginDip, dpi);
                avail_h_px = taskbar_top - static_cast<int32_t>(mi.rcMonitor.top) - margin_px * 2;
            }
        }
        const float avail_h_dip = (avail_h_px > 0) ? PhysicalToDip(avail_h_px, dpi) : 960.0f;
        const float max_audio_h = (std::max)(
            min_subview_h,
            (std::min)(680.0f, std::floor(avail_h_dip * 0.70f)));
        const float desired_audio_h = std::ceil(audio_subview_->GetDesiredHeightDip());
        return std::clamp(desired_audio_h, min_subview_h, max_audio_h);
    }
    return min_subview_h;
}

void QuickSettingsWindow::SyncDynamicLayoutAndHeight(bool render_if_visible) {
    if (!root_widget_) {
        return;
    }
    const float desired_w = GetEffectiveFlyoutWidthDip();
    const float desired_h = ComputeDesiredCardHeightDip();
    if (is_flyout_visible_ && IsValid() &&
        (std::abs(desired_w - last_window_width_dip_) > 0.5f ||
         std::abs(desired_h - last_window_height_dip_) > 0.5f)) {
        RepositionOnActiveMonitorImpl(render_if_visible);
        return;
    }
    if (surface_.IsValid()) {
        widget_host_.UpdateLayout(surface_.GetSizeDip());
    }
    root_widget_->Invalidate();
    if (render_if_visible && is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
}

std::optional<LRESULT> QuickSettingsWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_MOUSEACTIVATE: {
            return text_input_active_ ? MA_ACTIVATE : MA_NOACTIVATE;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_CONTEXTMENU:
        case WM_IME_STARTCOMPOSITION:
        case WM_IME_COMPOSITION:
        case WM_IME_ENDCOMPOSITION: {
            if (is_flyout_visible_) {
                auto& shared_popup = ui::PopupMenuWindow::Shared();
                if (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd() &&
                    shared_popup.HandleOwnerWindowKeyboardMessage(msg, wparam, lparam)) {
                    return 0;
                }
            }
            break;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wparam) == WA_INACTIVE && is_flyout_visible_) {
                if (is_opening_ || in_focus_mode_transition_ || !text_input_active_ || IsModalInteractionLocked()) {
                    return 0;
                }
                const HWND activated_hwnd = reinterpret_cast<HWND>(lparam);
                auto& shared_popup = ui::PopupMenuWindow::Shared();
                if ((activated_hwnd != nullptr && activated_hwnd == shared_popup.GetHwnd()) ||
                    (shared_popup.IsMenuOpen() && shared_popup.GetOwnerMenuHwnd() == GetHwnd())) {
                    return 0;
                }
                if (os::Win32Window::IsTaskbarWindowHandle(activated_hwnd)) {
                    return 0;
                }
                POINT pt{};
                ::GetCursorPos(&pt);
                const uint32_t input_mask = os::uiaccess::QueryAsyncInputMaskWithFallback();
                const uint32_t primary_bit = (::GetSystemMetrics(SM_SWAPBUTTON) != 0)
                    ? liteshell::uiaccess::AsyncInputBit::kRButton
                    : liteshell::uiaccess::AsyncInputBit::kLButton;
                const bool primary_btn_down = (input_mask & primary_bit) != 0;
                const bool any_mouse_down =
                    (input_mask & liteshell::uiaccess::AsyncInputBit::kPrimaryMouseMask) != 0;
                const bool on_taskbar = IsCursorOnTaskbarWindow(pt);
                const bool in_anchor_btn =
                    !::IsRectEmpty(&last_anchor_button_rect_) &&
                    ::PtInRect(&last_anchor_button_rect_, pt) != FALSE;
                if (in_anchor_btn || (primary_btn_down && on_taskbar)) {
                    return 0;
                }
                const uint64_t now_ms = ::GetTickCount64();
                const bool in_open_grace =
                    (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                     (now_ms - last_open_tick_ms_) < kOpenDeactivateGraceMs);
                const bool in_saver_switch_grace =
                    (now_ms < power_saver_display_switch_until_ms_.load(std::memory_order_acquire));
                const PointI pt_i{pt.x, pt.y};
                const bool in_flyout = GetWindowBounds().Contains(pt_i);
                if ((in_open_grace || in_saver_switch_grace) &&
                    (!any_mouse_down || in_flyout || on_taskbar)) {
                    return 0;
                }
                last_deactivate_tick_ms_ = now_ms;
                last_deactivate_cursor_pt_ = pt_i;
                last_deactivate_monitor_ = active_monitor_;
                HideFlyout(true, true);
                return 0;
            }
            break;
        }

        case WM_TIMER: {
            if (wparam == kTimerIdCrossPageHover) {
                if (IsValid()) {
                    ::KillTimer(GetHwnd(), kTimerIdCrossPageHover);
                }
                cross_page_timer_active_ = false;
                if (is_flyout_visible_ && bento_board_ && bento_board_->TickWin11CrossPageDragHover()) {
                    if (surface_.HasDirtyRegion() && IsValid()) {
                        ::InvalidateRect(GetHwnd(), nullptr, FALSE);
                    }
                }
                return 0;
            }
            if (wparam == kTimerIdOutsideWatch) {
                if (!is_flyout_visible_ || !IsValid()) {
                    StopOutsideWatchTimer();
                    return 0;
                }
                if (IsModalInteractionLocked()) {
                    const bool mouse_down = IsAnyMouseButtonDown();
                    const bool new_press_edge = mouse_down && !outside_watch_mouse_was_down_;
                    outside_watch_mouse_was_down_ = mouse_down;
                    if (pending_restore_foreground_ && !mouse_down && !text_input_active_) {
                        RestorePreviousForegroundIfOwned();
                    }
                    if (new_press_edge && text_input_active_) {
                        POINT pt{0, 0};
                        ::GetCursorPos(&pt);
                        if (GetWindowBounds().Contains(PointI{pt.x, pt.y}) && ::GetFocus() != GetHwnd()) {
                            ::SetFocus(GetHwnd());
                        }
                    }
                    return 0;
                }
                const bool mouse_down = IsAnyMouseButtonDown();
                const bool new_press_edge = mouse_down && !outside_watch_mouse_was_down_;
                outside_watch_mouse_was_down_ = mouse_down;

                if (pending_restore_foreground_ && !mouse_down && !text_input_active_) {
                    RestorePreviousForegroundIfOwned();
                }

                if (new_press_edge && !is_opening_) {
                    POINT pt{0, 0};
                    ::GetCursorPos(&pt);
                    const PointI pt_i{pt.x, pt.y};
                    const bool in_main = GetWindowBounds().Contains(pt_i);
                    const bool in_owned_popup = IsPointInOwnedPopupMenu(GetHwnd(), pt);
                    const bool on_taskbar = IsCursorOnTaskbarWindow(pt);
                    const bool in_anchor_btn =
                        !::IsRectEmpty(&last_anchor_button_rect_) &&
                        ::PtInRect(&last_anchor_button_rect_, pt) != FALSE;

                    if (!in_main && !in_owned_popup && !on_taskbar && !in_anchor_btn) {
                        ui::PopupMenuWindow::Shared().DismissIfOwnedBy(GetHwnd());
                        widget_host_.DismissTooltipWithInvalidate();
                        last_deactivate_tick_ms_ = ::GetTickCount64();
                        last_deactivate_cursor_pt_ = pt_i;
                        last_deactivate_monitor_ = active_monitor_;
                        HideFlyout(true);
                        return 0;
                    } else if (in_main && !in_owned_popup && text_input_active_ &&
                               ::GetFocus() != GetHwnd()) {
                        ::SetFocus(GetHwnd());
                    }
                }

                if (!is_opening_ && !text_input_active_ && !pending_restore_foreground_) {
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < kOpenDeactivateGraceMs);
                    const bool in_saver_switch_grace =
                        (now_ms < power_saver_display_switch_until_ms_.load(std::memory_order_acquire));
                    const HWND cur_fg = ::GetForegroundWindow();
                    if (in_open_grace || in_saver_switch_grace) {
                        if (cur_fg != GetHwnd()) {
                            observed_foreground_hwnd_ = cur_fg;
                        }
                    } else if (cur_fg != nullptr &&
                               cur_fg != observed_foreground_hwnd_ &&
                               cur_fg != GetHwnd() &&
                               !os::Win32Window::IsTaskbarWindowHandle(cur_fg)) {
                        auto& shared_popup = ui::PopupMenuWindow::Shared();
                        const bool is_own_popup =
                            shared_popup.IsMenuOpen() &&
                            (cur_fg == shared_popup.GetHwnd() ||
                             shared_popup.GetOwnerMenuHwnd() == GetHwnd());
                        if (!is_own_popup) {
                            HideFlyout(true);
                        }
                    }
                }
                return 0;
            }
            break;
        }

        case WM_POWERBROADCAST: {
            if (wparam == PBT_APMRESUMEAUTOMATIC ||
                wparam == PBT_APMRESUMESUSPEND) {
                if (ctx_.brightnessService != nullptr) {
                    ctx_.brightnessService->OnDisplayChange();
                }
                if (ctx_.nightLightService != nullptr) {
                    ctx_.nightLightService->OnDisplayChange();
                }
                if (is_flyout_visible_) {
                    RefreshPowerAndRotationStates();
                    widget_host_.RenderToSurface();
                }
            }
            break;
        }

        case WM_SETTINGCHANGE: {
            if (is_flyout_visible_) {
                RefreshPowerAndRotationStates();
                widget_host_.RenderToSurface();
            }
            break;
        }

        case WM_DISPLAYCHANGE: {
            RefreshPowerAndRotationStates();
            const bool in_saver_switch =
                (::GetTickCount64() < power_saver_display_switch_until_ms_.load(std::memory_order_acquire));
            if (!in_saver_switch && ctx_.brightnessService != nullptr) {
                ctx_.brightnessService->OnDisplayChange();
            }
            if (ctx_.nightLightService != nullptr) {
                ctx_.nightLightService->OnDisplayChange();
            }
            if (is_flyout_visible_) {
                RepositionOnActiveMonitor();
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

void QuickSettingsWindow::OnDpiChanged(uint32_t new_dpi, const RectI& /*suggested_rect*/) {
    if (is_repositioning_) {
        // Suppress Win32Window::OnDpiChanged's suggested_rect override while
        // ShowFlyout / RepositionOnActiveMonitorImpl is placing the window on a
        // target monitor with a different DPI.
        widget_host_.SetDpi(new_dpi);
        return;
    }

    if (is_flyout_visible_) {
        RepositionOnActiveMonitorImpl(true, new_dpi);
    } else {
        widget_host_.SetDpi(new_dpi);
    }
}

void QuickSettingsWindow::OnPaint() {
    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (!suppress_sync_paint_ && is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
