#include "AltTabSwitcherWindow.h"

#include "ThumbnailPeekFlyout.h"
#include "os/system/UiAccessClient.h"
#include "os/window/ShellHooks.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "shell_view/IconExtractionPipeline.h"
#include "ui/LayoutEngine.h"

#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <limits>

namespace liteshell::modules::taskbar {

namespace {

constexpr wchar_t kAltTabWindowClass[] = L"LiteShell_AltTabSwitcherWnd";
constexpr UINT_PTR kTimerIdShowDelay = 0x7101;
constexpr UINT_PTR kTimerIdAltAliveGuard = 0x7102;
constexpr float kMouseHoverArmThresholdPx = 4.0f;
constexpr float kScrollbarGutterDip = 12.0f;

} // namespace

AltTabSwitcherWindow::AltTabSwitcherWindow()
    : alive_token_(std::make_shared<AsyncLifetime>()) {}

AltTabSwitcherWindow::~AltTabSwitcherWindow() noexcept {
    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
    }
    Shutdown();
}

bool AltTabSwitcherWindow::Initialize(
    const ShellHostContext& ctx,
    WindowTracker* window_tracker,
    ThumbnailPeekFlyout* thumbnail_peek_flyout,
    bool enabled) {
    ctx_ = ctx;
    window_tracker_ = window_tracker;
    thumbnail_peek_flyout_ = thumbnail_peek_flyout;
    enabled_ = enabled;

    if (!EnsureMessageWindow()) {
        return false;
    }

    if (ctx_.eventBus) {
        dismiss_flyouts_sub_ = ctx_.eventBus->SubscribeScoped<events::RequestDismissAllFlyoutsEvent>(
            [this](const events::RequestDismissAllFlyoutsEvent& ev) {
                if (ev.except != events::FlyoutKind::AltTabSwitcher && session_active_) {
                    CancelSession();
                }
            });
    }

    if (ctx_.inputHook) {
        ctx_.inputHook->SetAltTabTargetWindow(
            GetHwnd(), os::InputHookThread::kDefaultAltTabMessage);
        ctx_.inputHook->SetAltTabEnabled(enabled_);
    }

    return true;
}

void AltTabSwitcherWindow::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
    }
    dismiss_flyouts_sub_.Reset();

    if (ctx_.inputHook && GetHwnd() != nullptr) {
        ctx_.inputHook->ClearAltTabTargetWindow(GetHwnd());
    }

    CloseSessionAndCleanup();
    icon_cache_.Clear();
    surface_.Shutdown();

    if (IsValid()) {
        Destroy();
    }

    window_tracker_ = nullptr;
    thumbnail_peek_flyout_ = nullptr;
    ctx_ = {};
}

void AltTabSwitcherWindow::SetEnabled(bool enabled) noexcept {
    enabled_ = enabled;
    if (ctx_.inputHook) {
        ctx_.inputHook->SetAltTabEnabled(enabled_);
    }
    if (!enabled_ && session_active_) {
        CancelSession();
    }
}

void AltTabSwitcherWindow::DismissImmediately() noexcept {
    if (session_active_ || is_shown_) {
        CancelSession();
    }
}

void AltTabSwitcherWindow::TrimResources() noexcept {
    if (!is_shown_) {
        icon_cache_.Clear();
        surface_.SuspendSurfaceResources();
    }
}

bool AltTabSwitcherWindow::EnsureMessageWindow() {
    if (IsValid()) {
        return true;
    }

    os::WindowCreateParams params{};
    params.class_name = kAltTabWindowClass;
    params.window_name = L"LiteShell Alt+Tab Switcher";
    params.style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    params.bounds = RectI{0, 0, 368, 264};

    return Create(params);
}

bool AltTabSwitcherWindow::EnsureSurface() {
    if (!EnsureMessageWindow()) {
        return false;
    }

    if (!surface_.IsValid()) {
        const uint32_t dpi = (GetDpi() >= 96) ? GetDpi() : 96;
        if (!surface_.Initialize(ctx_.renderEngine, GetHwnd(), 368, 264, dpi)) {
            return false;
        }
        ApplyThemeAndMaterial();
    }
    return true;
}

void AltTabSwitcherWindow::ApplyThemeAndMaterial() {
    icon_cache_.ClearPersistentOnly();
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

    if (is_shown_) {
        PaintFrame();
    }
}

void AltTabSwitcherWindow::OnDeviceLostRecovered() {
    icon_cache_.Clear();
    if (surface_.IsValid()) {
        (void)surface_.RecreateSurfaceResources();
    }
    if (is_shown_) {
        ApplyThemeAndMaterial();
        SyncVisibleDwmThumbnails();
        PaintFrame();
    }
}

void AltTabSwitcherWindow::HandleHookCommand(os::AltTabHookCommand cmd) {
    if (!enabled_ || !window_tracker_) {
        if (session_active_) {
            CancelSession();
        }
        return;
    }

    switch (cmd) {
        case os::AltTabHookCommand::StepForward:
        case os::AltTabHookCommand::StepBackward:
        case os::AltTabHookCommand::StepForwardSticky:
        case os::AltTabHookCommand::StepBackwardSticky: {
            const bool forward = (cmd == os::AltTabHookCommand::StepForward ||
                                  cmd == os::AltTabHookCommand::StepForwardSticky);
            const bool sticky = (cmd == os::AltTabHookCommand::StepForwardSticky ||
                                 cmd == os::AltTabHookCommand::StepBackwardSticky);
            if (!session_active_) {
                BeginSession(forward, sticky);
            } else {
                if (sticky) {
                    sticky_session_ = true;
                }
                StepSelection(forward ? 1 : -1);
                if (!is_shown_) {
                    ShowSwitcherWindow();
                } else {
                    if (EnsureSelectedCardVisible()) {
                        RecalculateCardRects();
                        SyncVisibleDwmThumbnails();
                    }
                    PaintFrame();
                }
            }
            break;
        }

        case os::AltTabHookCommand::CloseSelected: {
            if (!session_active_ || cards_.empty() || selected_index_ >= cards_.size()) {
                return;
            }
            if (!is_shown_) {
                ShowSwitcherWindow();
            }
            CloseCardWindow(selected_index_);
            break;
        }

        case os::AltTabHookCommand::MoveLeft:
        case os::AltTabHookCommand::MoveRight:
        case os::AltTabHookCommand::MoveUp:
        case os::AltTabHookCommand::MoveDown:
        case os::AltTabHookCommand::MoveHome:
        case os::AltTabHookCommand::MoveEnd:
        case os::AltTabHookCommand::PageUp:
        case os::AltTabHookCommand::PageDown: {
            if (!session_active_ || cards_.empty()) {
                return;
            }
            if (!is_shown_) {
                ShowSwitcherWindow();
            }
            MoveSelectionGrid(cmd);
            if (EnsureSelectedCardVisible()) {
                RecalculateCardRects();
                SyncVisibleDwmThumbnails();
            }
            PaintFrame();
            break;
        }

        case os::AltTabHookCommand::Commit:
            CommitSelection();
            break;

        case os::AltTabHookCommand::Cancel:
            CancelSession();
            break;
    }
}

void AltTabSwitcherWindow::BeginSession(bool forward, bool sticky) {
    std::vector<TrackedWindowInstance> mru_windows = window_tracker_->GetTrackedWindowsSortedByMru();
    if (mru_windows.empty()) {
        if (ctx_.inputHook) {
            ctx_.inputHook->EndAltTabSessionFromUi();
        }
        return;
    }

    UnregisterAllDwmThumbnails();
    outside_watch_mouse_was_down_ = false;
    cards_.clear();
    rows_.clear();
    cards_.reserve(mru_windows.size());
    for (auto& inst : mru_windows) {
        SwitcherCard card{};
        card.instance = std::move(inst);
        cards_.push_back(std::move(card));
    }

    const HWND active_fg = window_tracker_->GetActiveWindow();
    const HWND raw_fg = ::GetForegroundWindow();
    const HWND effective_fg = (active_fg != nullptr) ? active_fg : raw_fg;

    const bool first_is_foreground =
        (cards_[0].instance.hwnd == effective_fg) && !cards_[0].instance.is_minimized;

    if (cards_.size() == 1) {
        selected_index_ = 0;
    } else if (first_is_foreground) {
        selected_index_ = forward ? 1u : (cards_.size() - 1u);
    } else {
        selected_index_ = forward ? 0u : (cards_.size() - 1u);
    }

    top_visible_row_ = 0;
    max_top_row_ = 0;
    scrollbar_.Reset();
    scrollbar_drag_offset_dip_ = 0.0f;
    hovered_card_index_.reset();
    hovered_close_button_ = false;
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    session_active_ = true;
    sticky_session_ = sticky;
    initial_foreground_hwnd_ = raw_fg;
    is_shown_ = false;

    if (sticky_session_) {
        ShowSwitcherWindow();
    } else if (IsValid()) {
        ::SetTimer(GetHwnd(), kTimerIdShowDelay, kShowDelayMs, nullptr);
    }
}

void AltTabSwitcherWindow::ShowSwitcherWindow() {
    if (!session_active_ || cards_.empty()) {
        return;
    }

    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdShowDelay);
    }

    if (thumbnail_peek_flyout_) {
        thumbnail_peek_flyout_->DismissImmediately();
    }
    if (ctx_.eventBus) {
        ctx_.eventBus->Publish(
            events::RequestDismissAllFlyoutsEvent{events::FlyoutKind::AltTabSwitcher});
    }

    if (!EnsureSurface()) {
        return;
    }

    target_monitor_ = ResolveTargetMonitor();
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (target_monitor_ != nullptr && ::GetMonitorInfoW(target_monitor_, &mi)) {
        target_work_area_px_ = RectI{
            mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
    } else {
        target_work_area_px_ = RectI{
            0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN)};
    }

    POINT cursor_pt{};
    if (::GetCursorPos(&cursor_pt)) {
        initial_cursor_screen_pt_ = PointI{cursor_pt.x, cursor_pt.y};
    } else {
        initial_cursor_screen_pt_ = PointI{-10000, -10000};
    }
    mouse_hover_armed_ = false;
    mouse_tracking_active_ = false;
    scrollbar_.Reset();
    scrollbar_drag_offset_dip_ = 0.0f;
    hovered_card_index_.reset();
    hovered_close_button_ = false;

    // Resolve aspect ratios & pack adaptive-width rows FIRST, then register DWM thumbnails
    // ONLY for cards in the visible viewport.
    for (auto& card : cards_) {
        card.aspect_ratio = ResolveCardAspectRatio(card);
    }
    ComputeAdaptiveRowLayout();
    (void)EnsureSelectedCardVisible();
    RecalculateCardRects();
    UpdatePlacementAndResize();
    SyncVisibleDwmThumbnails();

    const bool was_shown = is_shown_;
    is_shown_ = true;

    // Commit the first DComp frame before revealing the window to avoid a 1-frame empty glass flash.
    PaintFrame();
    Show(SW_SHOWNOACTIVATE);
    SetZOrder(HWND_TOPMOST);

    if (IsValid()) {
        outside_watch_mouse_was_down_ =
            os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
        ::SetTimer(GetHwnd(), kTimerIdAltAliveGuard, kAltAliveGuardMs, nullptr);
    }

    if (!was_shown && ctx_.eventBus) {
        ctx_.eventBus->Publish(
            events::FlyoutVisibilityChangedEvent{
                events::FlyoutKind::AltTabSwitcher, true, target_monitor_});
    }
}

void AltTabSwitcherWindow::CommitSelection() {
    HWND target_hwnd = nullptr;
    if (session_active_ && selected_index_ < cards_.size()) {
        target_hwnd = cards_[selected_index_].instance.hwnd;
    }

    CloseSessionAndCleanup();

    if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
        if (window_tracker_) {
            window_tracker_->ClearWindowFlash(target_hwnd);
        }
        os::ShellHooks::ActivateWindowWithModalFallback(
            target_hwnd, /*skip_restore_animation=*/false);
    }
}

void AltTabSwitcherWindow::CancelSession() noexcept {
    CloseSessionAndCleanup();
}

void AltTabSwitcherWindow::CloseSessionAndCleanup() noexcept {
    if (IsValid()) {
        ::KillTimer(GetHwnd(), kTimerIdShowDelay);
        ::KillTimer(GetHwnd(), kTimerIdAltAliveGuard);
        if (::GetCapture() == GetHwnd()) {
            ::ReleaseCapture();
        }
    }

    if (ctx_.inputHook) {
        ctx_.inputHook->EndAltTabSessionFromUi();
    }

    UnregisterAllDwmThumbnails();
    outside_watch_mouse_was_down_ = false;
    cards_.clear();
    rows_.clear();
    selected_index_ = 0;
    top_visible_row_ = 0;
    max_top_row_ = 0;
    scrollbar_.Reset();
    scrollbar_drag_offset_dip_ = 0.0f;
    hovered_card_index_.reset();
    hovered_close_button_ = false;
    pressed_card_index_.reset();
    pressed_close_button_ = false;
    mouse_hover_armed_ = false;
    mouse_tracking_active_ = false;

    const bool was_shown = is_shown_;
    session_active_ = false;
    sticky_session_ = false;
    initial_foreground_hwnd_ = nullptr;
    is_shown_ = false;

    if (was_shown) {
        if (IsValid()) {
            Hide();
        }
        icon_cache_.Clear();
        surface_.SuspendSurfaceResources();

        if (ctx_.eventBus) {
            ctx_.eventBus->Publish(
                events::FlyoutVisibilityChangedEvent{
                    events::FlyoutKind::AltTabSwitcher, false, target_monitor_});
        }
    }
}

void AltTabSwitcherWindow::StepSelection(int delta) {
    if (cards_.empty()) {
        return;
    }
    const ptrdiff_t n = static_cast<ptrdiff_t>(cards_.size());
    ptrdiff_t next = (static_cast<ptrdiff_t>(selected_index_) + delta) % n;
    if (next < 0) {
        next += n;
    }
    selected_index_ = static_cast<size_t>(next);
}

size_t AltTabSwitcherWindow::FindClosestCardInRow(
    size_t target_row,
    float ref_center_x_dip) const noexcept {
    if (rows_.empty() || target_row >= rows_.size()) {
        return selected_index_;
    }
    const RowSpan& span = rows_[target_row];
    if (span.count == 0) {
        return selected_index_;
    }

    size_t best_idx = span.start_index;
    float best_dist = (std::numeric_limits<float>::max)();
    const size_t end = (std::min)(cards_.size(), span.start_index + span.count);
    for (size_t i = span.start_index; i < end; ++i) {
        const float dist = std::fabs(cards_[i].card_rect_dip.Center().x - ref_center_x_dip);
        if (dist < best_dist) {
            best_dist = dist;
            best_idx = i;
        }
    }
    return best_idx;
}

void AltTabSwitcherWindow::MoveSelectionGrid(os::AltTabHookCommand cmd) {
    if (cards_.empty() || rows_.empty()) {
        return;
    }
    const size_t n = cards_.size();
    const size_t cur_row = cards_[selected_index_].row_index;
    const float cur_center_x = cards_[selected_index_].card_rect_dip.Center().x;

    switch (cmd) {
        case os::AltTabHookCommand::MoveLeft:
            StepSelection(-1);
            break;
        case os::AltTabHookCommand::MoveRight:
            StepSelection(1);
            break;
        case os::AltTabHookCommand::MoveDown: {
            const size_t target_row = (cur_row + 1 < rows_.size()) ? (cur_row + 1) : 0;
            selected_index_ = FindClosestCardInRow(target_row, cur_center_x);
            break;
        }
        case os::AltTabHookCommand::MoveUp: {
            const size_t target_row = (cur_row > 0) ? (cur_row - 1) : (rows_.size() - 1);
            selected_index_ = FindClosestCardInRow(target_row, cur_center_x);
            break;
        }
        case os::AltTabHookCommand::PageDown: {
            const size_t step = (std::max)(size_t{1}, visible_rows_);
            const size_t target_row = (std::min)(rows_.size() - 1, cur_row + step);
            selected_index_ = FindClosestCardInRow(target_row, cur_center_x);
            break;
        }
        case os::AltTabHookCommand::PageUp: {
            const size_t step = (std::max)(size_t{1}, visible_rows_);
            const size_t target_row = (cur_row > step) ? (cur_row - step) : 0;
            selected_index_ = FindClosestCardInRow(target_row, cur_center_x);
            break;
        }
        case os::AltTabHookCommand::MoveHome:
            selected_index_ = 0;
            break;
        case os::AltTabHookCommand::MoveEnd:
            selected_index_ = n - 1;
            break;
        default:
            break;
    }
}

void AltTabSwitcherWindow::CloseCardWindow(size_t card_index) {
    if (card_index >= cards_.size()) {
        return;
    }
    const HWND target_hwnd = cards_[card_index].instance.hwnd;
    if (target_hwnd != nullptr && ::IsWindow(target_hwnd)) {
        SendCloseToWindowSafe(target_hwnd);
    }
}

void AltTabSwitcherWindow::OnTrackedWindowsChanged() {
    if (!session_active_ || !window_tracker_) {
        return;
    }

    const HWND prev_selected_hwnd =
        (selected_index_ < cards_.size()) ? cards_[selected_index_].instance.hwnd : nullptr;

    bool any_removed = false;
    for (auto it = cards_.begin(); it != cards_.end();) {
        const HWND hwnd = it->instance.hwnd;
        const TrackedWindowInstance* live = window_tracker_->FindWindow(hwnd);
        if (!live || !::IsWindow(hwnd) || os::ShellHooks::IsWindowCloaked(hwnd)) {
            if (it->dwm_thumbnail != nullptr) {
                ::DwmUnregisterThumbnail(it->dwm_thumbnail);
                it->dwm_thumbnail = nullptr;
            }
            it = cards_.erase(it);
            any_removed = true;
        } else {
            it->instance.title = live->title;
            it->instance.is_minimized = live->is_minimized;
            it->instance.thumbnail_tooltip = live->thumbnail_tooltip;
            it->instance.thumbnail_clip = live->thumbnail_clip;
            ++it;
        }
    }

    if (!any_removed) {
        return;
    }

    if (cards_.empty()) {
        CancelSession();
        return;
    }

    bool found_prev = false;
    if (prev_selected_hwnd != nullptr) {
        for (size_t i = 0; i < cards_.size(); ++i) {
            if (cards_[i].instance.hwnd == prev_selected_hwnd) {
                selected_index_ = i;
                found_prev = true;
                break;
            }
        }
    }
    if (!found_prev && selected_index_ >= cards_.size()) {
        selected_index_ = cards_.size() - 1;
    }

    hovered_card_index_.reset();
    hovered_close_button_ = false;
    pressed_card_index_.reset();
    pressed_close_button_ = false;

    if (is_shown_) {
        ComputeAdaptiveRowLayout();
        (void)EnsureSelectedCardVisible();
        RecalculateCardRects();
        UpdatePlacementAndResize();
        SyncVisibleDwmThumbnails();
        PaintFrame();
    }
}

void AltTabSwitcherWindow::OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title) {
    if (!session_active_ || hwnd == nullptr) {
        return;
    }
    bool updated = false;
    for (auto& card : cards_) {
        if (card.instance.hwnd == hwnd) {
            card.instance.title.assign(new_title);
            updated = true;
            break;
        }
    }
    if (updated && is_shown_) {
        PaintFrame();
    }
}

HMONITOR AltTabSwitcherWindow::ResolveTargetMonitor() const noexcept {
    if (window_tracker_) {
        const HWND active_hwnd = window_tracker_->GetActiveWindow();
        if (active_hwnd != nullptr && ::IsWindow(active_hwnd) && !::IsIconic(active_hwnd)) {
            if (HMONITOR mon = ::MonitorFromWindow(active_hwnd, MONITOR_DEFAULTTONEAREST)) {
                return mon;
            }
        }
    }
    POINT pt{};
    if (::GetCursorPos(&pt)) {
        if (HMONITOR mon = ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
            return mon;
        }
    }
    return ::MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
}

void AltTabSwitcherWindow::UnregisterAllDwmThumbnails() noexcept {
    for (auto& card : cards_) {
        if (card.dwm_thumbnail != nullptr) {
            ::DwmUnregisterThumbnail(card.dwm_thumbnail);
            card.dwm_thumbnail = nullptr;
            card.dwm_thumb_valid = false;
        }
        card.dwm_known_invalid = false;
    }
}

float AltTabSwitcherWindow::ResolveCardAspectRatio(const SwitcherCard& card) const noexcept {
    int32_t src_w = 0;
    int32_t src_h = 0;

    if (card.instance.thumbnail_clip.has_value() &&
        !card.instance.thumbnail_clip->IsEmpty()) {
        src_w = card.instance.thumbnail_clip->Width();
        src_h = card.instance.thumbnail_clip->Height();
    } else if (card.dwm_thumb_valid &&
               card.source_size_px.width > 0 &&
               card.source_size_px.height > 0) {
        src_w = card.source_size_px.width;
        src_h = card.source_size_px.height;
    } else if (card.instance.hwnd != nullptr) {
        const RectI win_rc = QueryWindowNormalRectNonBlocking(card.instance.hwnd, target_monitor_);
        if (!win_rc.IsEmpty()) {
            src_w = win_rc.Width();
            src_h = win_rc.Height();
        }
    }

    if (src_w > 0 && src_h > 0) {
        return std::clamp(
            static_cast<float>(src_w) / static_cast<float>(src_h),
            0.55f,
            2.40f);
    }
    return kDefaultPreviewAspect;
}

bool AltTabSwitcherWindow::IsCardInVisibleViewport(size_t card_index) const noexcept {
    if (card_index >= cards_.size()) {
        return false;
    }
    const size_t row = cards_[card_index].row_index;
    return row >= top_visible_row_ && row < (top_visible_row_ + visible_rows_);
}

std::pair<size_t, size_t> AltTabSwitcherWindow::GetVisibleCardIndexRange() const noexcept {
    if (cards_.empty() || rows_.empty() || top_visible_row_ >= rows_.size()) {
        return {0, 0};
    }
    const size_t first_row = top_visible_row_;
    const size_t last_row = (std::min)(rows_.size(), top_visible_row_ + visible_rows_) - 1;
    const size_t start_idx = rows_[first_row].start_index;
    const size_t end_idx = (std::min)(
        cards_.size(),
        rows_[last_row].start_index + rows_[last_row].count);
    return {start_idx, end_idx};
}

void AltTabSwitcherWindow::ComputeAdaptiveRowLayout() {
    const uint32_t target_dpi =
        (target_monitor_ != nullptr)
            ? os::Win32Window::GetDpiForMonitorSafe(target_monitor_)
            : ((GetDpi() >= 96) ? GetDpi() : 96);
    const float scale = GetDpiScaleFactor(target_dpi);

    const float work_w_dip = static_cast<float>(target_work_area_px_.Width()) / scale;
    const float work_h_dip = static_cast<float>(target_work_area_px_.Height()) / scale;

    const float max_container_w = (std::min)(kMaxContainerWidthDip, (std::max)(260.0f, work_w_dip * 0.88f));
    const float max_container_h = (std::max)(220.0f, work_h_dip * 0.80f);

    rows_.clear();
    if (cards_.empty()) {
        visible_rows_ = 1;
        top_visible_row_ = 0;
        max_top_row_ = 0;
        content_width_dip_ = 320.0f;
        window_width_dip_ = 368.0f;
        window_height_dip_ = 264.0f;
        return;
    }

    struct TierSpec {
        float preview_h;
        float header_h;
        float icon_dip;
        float min_card_w;
        float max_card_w;
    };

    constexpr std::array<TierSpec, 3> kTiers = {{
        {kNormalPreviewHeightDip, kNormalHeaderHeightDip, 20.0f, kNormalMinCardWidthDip, kNormalMaxCardWidthDip},
        {kCompactPreviewHeightDip, kCompactHeaderHeightDip, 18.0f, kCompactMinCardWidthDip, kCompactMaxCardWidthDip},
        {kDensePreviewHeightDip, kDenseHeaderHeightDip, 16.0f, kDenseMinCardWidthDip, kDenseMaxCardWidthDip},
    }};

    auto pack_rows = [&](const TierSpec& tier, float max_row_w, std::vector<RowSpan>& out_rows, std::vector<float>& out_widths) -> size_t {
        out_rows.clear();
        out_widths.resize(cards_.size());

        const float clamped_max_w = (std::max)(120.0f, (std::min)(tier.max_card_w, max_row_w));
        const float clamped_min_w = (std::min)(tier.min_card_w, clamped_max_w);

        RowSpan current{};
        current.start_index = 0;
        current.count = 0;
        current.total_width_dip = 0.0f;

        for (size_t i = 0; i < cards_.size(); ++i) {
            const float ideal_w =
                std::round(tier.preview_h * cards_[i].aspect_ratio) + kCardPreviewPadDip * 2.0f;
            const float w = std::clamp(ideal_w, clamped_min_w, clamped_max_w);
            out_widths[i] = w;

            const float next_w =
                (current.count == 0) ? w : (current.total_width_dip + kCardGapDip + w);
            if (current.count > 0 && next_w > max_row_w + 0.5f) {
                out_rows.push_back(current);
                current.start_index = i;
                current.count = 1;
                current.total_width_dip = w;
            } else {
                current.count += 1;
                current.total_width_dip = next_w;
            }
        }
        if (current.count > 0) {
            out_rows.push_back(current);
        }

        const float card_h = tier.header_h + tier.preview_h + kCardPreviewPadDip;
        const float usable_h = (std::max)(card_h, max_container_h - kOuterPaddingDip * 2.0f);
        const int32_t fit_rows = static_cast<int32_t>(
            std::floor((usable_h + kCardGapDip) / (card_h + kCardGapDip)));
        return static_cast<size_t>((std::max)(1, fit_rows));
    };

    const float base_max_row_w = (std::max)(140.0f, max_container_w - kOuterPaddingDip * 2.0f);

    std::vector<RowSpan> best_rows;
    std::vector<float> best_widths;
    size_t best_max_rows = 1;
    TierSpec chosen_tier = kTiers[0];

    for (size_t t = 0; t < kTiers.size(); ++t) {
        chosen_tier = kTiers[t];
        best_max_rows = pack_rows(chosen_tier, base_max_row_w, best_rows, best_widths);
        if (best_rows.size() <= best_max_rows) {
            break;
        }
    }

    // If still scrollable even in dense tier, re-pack with scrollbar gutter reserved so
    // the scrollbar never overlaps the rightmost card.
    const bool needs_scroll = (best_rows.size() > best_max_rows);
    if (needs_scroll) {
        const float scroll_max_row_w =
            (std::max)(140.0f, max_container_w - kOuterPaddingDip * 2.0f - kScrollbarGutterDip);
        best_max_rows = pack_rows(chosen_tier, scroll_max_row_w, best_rows, best_widths);
    }

    preview_height_dip_ = chosen_tier.preview_h;
    header_height_dip_ = chosen_tier.header_h;
    header_icon_dip_ = chosen_tier.icon_dip;
    card_height_dip_ = header_height_dip_ + preview_height_dip_ + kCardPreviewPadDip;

    rows_ = std::move(best_rows);
    float widest_row = 0.0f;
    for (size_t r = 0; r < rows_.size(); ++r) {
        widest_row = (std::max)(widest_row, rows_[r].total_width_dip);
        const size_t end = (std::min)(cards_.size(), rows_[r].start_index + rows_[r].count);
        for (size_t i = rows_[r].start_index; i < end; ++i) {
            cards_[i].width_dip = best_widths[i];
            cards_[i].row_index = r;
        }
    }

    visible_rows_ = (std::min)(rows_.size(), best_max_rows);
    max_top_row_ = (rows_.size() > visible_rows_) ? (rows_.size() - visible_rows_) : 0;
    top_visible_row_ = (std::min)(top_visible_row_, max_top_row_);

    const bool was_sb_dragging = scrollbar_.dragging;
    if (!HasScrollbar()) {
        scrollbar_.Reset();
        scrollbar_drag_offset_dip_ = 0.0f;
    } else if (scrollbar_.dragging) {
        const float max_scroll = static_cast<float>(max_top_row_) * GetRowStrideDip();
        scrollbar_drag_offset_dip_ = std::clamp(scrollbar_drag_offset_dip_, 0.0f, max_scroll);
    }
    if (was_sb_dragging && !scrollbar_.dragging && IsValid() && ::GetCapture() == GetHwnd()) {
        ::ReleaseCapture();
    }

    const float scrollbar_reserve = (max_top_row_ > 0) ? kScrollbarGutterDip : 0.0f;
    content_width_dip_ = widest_row;
    window_width_dip_ = kOuterPaddingDip * 2.0f + content_width_dip_ + scrollbar_reserve;
    window_height_dip_ =
        kOuterPaddingDip * 2.0f +
        static_cast<float>(visible_rows_) * card_height_dip_ +
        static_cast<float>(visible_rows_ > 0 ? visible_rows_ - 1 : 0) * kCardGapDip;
}

void AltTabSwitcherWindow::RecalculateCardRects() noexcept {
    const float scroll_px_dip =
        static_cast<float>(top_visible_row_) * (card_height_dip_ + kCardGapDip);

    for (size_t r = 0; r < rows_.size(); ++r) {
        const RowSpan& span = rows_[r];
        // Center each variable-width row horizontally (authentic Win11 Alt+Tab symmetry)
        float cursor_x = kOuterPaddingDip + (content_width_dip_ - span.total_width_dip) * 0.5f;
        const float y = kOuterPaddingDip + static_cast<float>(r) * (card_height_dip_ + kCardGapDip) -
                        scroll_px_dip;

        const size_t end = (std::min)(cards_.size(), span.start_index + span.count);
        for (size_t i = span.start_index; i < end; ++i) {
            const float w = cards_[i].width_dip;
            cards_[i].card_rect_dip = RectF::FromXYWH(cursor_x, y, w, card_height_dip_);
            cards_[i].close_btn_rect_dip = RectF::FromXYWH(
                cursor_x + w - kCloseBtnSizeDip - 6.0f,
                y + (header_height_dip_ - kCloseBtnSizeDip) * 0.5f,
                kCloseBtnSizeDip,
                kCloseBtnSizeDip);
            cards_[i].preview_box_rect_dip = RectF::FromXYWH(
                cursor_x + kCardPreviewPadDip,
                y + header_height_dip_,
                (std::max)(16.0f, w - kCardPreviewPadDip * 2.0f),
                (std::max)(16.0f, card_height_dip_ - header_height_dip_ - kCardPreviewPadDip));

            cursor_x += w + kCardGapDip;
        }
    }
}

bool AltTabSwitcherWindow::EnsureSelectedCardVisible() noexcept {
    if (max_top_row_ == 0 || cards_.empty() || selected_index_ >= cards_.size()) {
        return false;
    }

    const size_t sel_row = cards_[selected_index_].row_index;
    size_t next_top = top_visible_row_;

    if (sel_row < next_top) {
        next_top = sel_row;
    } else if (sel_row >= next_top + visible_rows_) {
        next_top = sel_row + 1 - visible_rows_;
    }
    next_top = (std::min)(next_top, max_top_row_);

    if (next_top != top_visible_row_) {
        top_visible_row_ = next_top;
        return true;
    }
    return false;
}

void AltTabSwitcherWindow::UpdatePlacementAndResize() {
    if (!IsValid() || cards_.empty()) {
        return;
    }

    const uint32_t target_dpi =
        (target_monitor_ != nullptr)
            ? os::Win32Window::GetDpiForMonitorSafe(target_monitor_)
            : ((GetDpi() >= 96) ? GetDpi() : 96);

    const int32_t w_px = (std::max)(160, DipToPhysical(window_width_dip_, target_dpi));
    const int32_t h_px = (std::max)(120, DipToPhysical(window_height_dip_, target_dpi));

    const int32_t x_px = target_work_area_px_.left + (target_work_area_px_.Width() - w_px) / 2;
    const int32_t y_px = target_work_area_px_.top + (target_work_area_px_.Height() - h_px) / 2;

    is_applying_geometry_ = true;
    SetBounds(
        RectI::FromXYWH(x_px, y_px, w_px, h_px),
        SWP_NOACTIVATE | (is_shown_ ? SWP_SHOWWINDOW : 0));
    is_applying_geometry_ = false;

    surface_.Resize(w_px, h_px, target_dpi);
}

void AltTabSwitcherWindow::SyncVisibleDwmThumbnails() {
    if (!IsValid()) {
        return;
    }

    for (size_t i = 0; i < cards_.size(); ++i) {
        auto& card = cards_[i];
        const bool in_view = IsCardInVisibleViewport(i);

        // Viewport virtualization: immediately release DWM handles for off-screen scrolled rows
        // so active HTHUMBNAIL count stays strictly O(visible_cards) even with 100+ open windows.
        if (!in_view) {
            if (card.dwm_thumbnail != nullptr) {
                ::DwmUnregisterThumbnail(card.dwm_thumbnail);
                card.dwm_thumbnail = nullptr;
                card.dwm_thumb_valid = false;
            }
            continue;
        }

        if (card.dwm_thumbnail == nullptr && !card.dwm_known_invalid) {
            const HWND src_hwnd = card.instance.hwnd;
            if (src_hwnd != nullptr && ::IsWindow(src_hwnd)) {
                const bool is_iconic = (::IsIconic(src_hwnd) != FALSE);
                BOOL has_iconic_bmp = FALSE;
                if (SUCCEEDED(::DwmGetWindowAttribute(
                        src_hwnd,
                        DWMWA_HAS_ICONIC_BITMAP,
                        &has_iconic_bmp,
                        sizeof(has_iconic_bmp))) &&
                    has_iconic_bmp) {
                    (void)::DwmInvalidateIconicBitmaps(src_hwnd);
                }

                HTHUMBNAIL thumb = nullptr;
                if (SUCCEEDED(::DwmRegisterThumbnail(GetHwnd(), src_hwnd, &thumb)) &&
                    thumb != nullptr) {
                    SIZE src_size{};
                    if (SUCCEEDED(::DwmQueryThumbnailSourceSize(thumb, &src_size)) &&
                        ThumbnailPeekFlyout::IsDwmThumbnailSourceUsable(
                            src_hwnd, src_size, is_iconic, has_iconic_bmp != FALSE, target_monitor_)) {
                        card.dwm_thumbnail = thumb;
                        card.source_size_px = SizeI{src_size.cx, src_size.cy};
                        card.dwm_thumb_valid = true;
                    } else {
                        (void)::DwmUnregisterThumbnail(thumb);
                        card.dwm_thumbnail = nullptr;
                        card.dwm_thumb_valid = false;
                        card.dwm_known_invalid = true;
                    }
                } else {
                    card.dwm_known_invalid = true;
                }
            } else {
                card.dwm_known_invalid = true;
            }
        }

        if (card.dwm_thumbnail == nullptr || !card.dwm_thumb_valid) {
            continue;
        }

        const uint32_t eff_dpi = GetEffectiveDpi();
        const RectI box_px{
            DipToPhysical(card.preview_box_rect_dip.left, eff_dpi),
            DipToPhysical(card.preview_box_rect_dip.top, eff_dpi),
            DipToPhysical(card.preview_box_rect_dip.right, eff_dpi),
            DipToPhysical(card.preview_box_rect_dip.bottom, eff_dpi)};
        int32_t src_w = card.source_size_px.width;
        int32_t src_h = card.source_size_px.height;
        if (card.instance.thumbnail_clip.has_value() &&
            !card.instance.thumbnail_clip->IsEmpty()) {
            src_w = card.instance.thumbnail_clip->Width();
            src_h = card.instance.thumbnail_clip->Height();
        }

        const RectI dest_px = FitAspectRatioBox(box_px, src_w, src_h);

        DWM_THUMBNAIL_PROPERTIES props{};
        props.dwFlags =
            DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        props.rcDestination = os::Win32Window::ToWin32Rect(dest_px);
        props.fVisible = TRUE;
        props.opacity = 255;
        props.fSourceClientAreaOnly = FALSE;

        if (card.instance.thumbnail_clip.has_value() &&
            !card.instance.thumbnail_clip->IsEmpty()) {
            props.dwFlags |= DWM_TNP_RECTSOURCE;
            props.rcSource = os::Win32Window::ToWin32Rect(*card.instance.thumbnail_clip);
        }

        (void)::DwmUpdateThumbnailProperties(card.dwm_thumbnail, &props);
    }
}

void AltTabSwitcherWindow::PaintFrame() {
    if (!IsValid() || !is_shown_ || !surface_.IsValid() || !ctx_.brushFontCache) {
        return;
    }

    surface_.Invalidate();
    if (!surface_.BeginDraw(ColorRgba{0.0f, 0.0f, 0.0f, 0.0f})) {
        return;
    }
    ID2D1DeviceContext* dc = surface_.GetDeviceContext();
    if (!dc) {
        (void)surface_.EndDrawAndPresent(false);
        return;
    }

    const SizeF size_dip = surface_.GetSizeDip();
    const uint32_t dpi = GetEffectiveDpi();

    float outer_radius = 12.0f;
    ColorRgba bg_col = ctx_.brushFontCache->GetBrushColor(core::ThemeBrushRole::BgElevated);
    if (ctx_.themeManager) {
        const auto theme = ctx_.themeManager->GetResolvedTheme();
        outer_radius = (std::max)(12.0f, theme.corner_radius_dip + 4.0f);
        bg_col = core::ThemeManager::ResolveWindowSurfaceTint(
            theme, core::ShellSurfaceKind::Flyout, backdrop_active_, true);
    }

    // 1. Frosted container surface & subtle border
    if (auto* bg_br = ctx_.brushFontCache->GetOrCreateSolidBrush(bg_col)) {
        const D2D1_ROUNDED_RECT bg_rr = D2D1::RoundedRect(
            D2D1::RectF(0.0f, 0.0f, size_dip.width, size_dip.height),
            outer_radius,
            outer_radius);
        dc->FillRoundedRectangle(bg_rr, bg_br);
    }
    if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
        const D2D1_ROUNDED_RECT border_rr = D2D1::RoundedRect(
            D2D1::RectF(0.5f, 0.5f, size_dip.width - 0.5f, size_dip.height - 0.5f),
            outer_radius,
            outer_radius);
        dc->DrawRoundedRectangle(border_rr, border_br, 1.0f);
    }

    const core::TextFormatRole title_role =
        (preview_height_dip_ >= kCompactPreviewHeightDip)
            ? core::TextFormatRole::Body
            : core::TextFormatRole::Caption;

    // 2. Render only cards in the visible rows (whole-row snapped, zero half-cut rows)
    const auto [first_visible_idx, end_visible_idx] = GetVisibleCardIndexRange();

    for (size_t i = first_visible_idx; i < end_visible_idx; ++i) {
        const auto& card = cards_[i];
        const bool is_selected = (i == selected_index_);
        const bool is_hovered =
            (hovered_card_index_.has_value() && *hovered_card_index_ == i);
        const bool close_hovered = is_hovered && hovered_close_button_;

        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
            D2D1::RectF(
                card.card_rect_dip.left,
                card.card_rect_dip.top,
                card.card_rect_dip.right,
                card.card_rect_dip.bottom),
            kCardCornerRadiusDip,
            kCardCornerRadiusDip);

        // Frameless idle cards matching ThumbnailPeekFlyout; only selected/hovered cards receive a plate
        if (is_selected || is_hovered) {
            if (auto* plate_br = ctx_.brushFontCache->GetBrush(
                    is_selected
                        ? core::ThemeBrushRole::PressedOverlay
                        : core::ThemeBrushRole::HoverOverlay)) {
                dc->FillRoundedRectangle(card_rr, plate_br);
            }
            if (is_selected) {
                if (auto* border_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::BorderSubtle)) {
                    const D2D1_ROUNDED_RECT outline_rr = D2D1::RoundedRect(
                        D2D1::RectF(
                            card.card_rect_dip.left + 0.5f,
                            card.card_rect_dip.top + 0.5f,
                            card.card_rect_dip.right - 0.5f,
                            card.card_rect_dip.bottom - 0.5f),
                        kCardCornerRadiusDip,
                        kCardCornerRadiusDip);
                    dc->DrawRoundedRectangle(outline_rr, border_br, 1.0f);
                }
            }
        }

        // Header: App icon + ellipsized title + hover/selected close button
        const float icon_left = card.card_rect_dip.left + 10.0f;
        const float icon_top = card.card_rect_dip.top + (header_height_dip_ - header_icon_dip_) * 0.5f;
        const RectF icon_snap = ui::LayoutEngine::SnapRectSizePreservingToPixels(
            RectF::FromXYWH(icon_left, icon_top, header_icon_dip_, header_icon_dip_), dpi);
        const D2D1_RECT_F icon_rc = D2D1::RectF(
            icon_snap.left, icon_snap.top, icon_snap.right, icon_snap.bottom);

        if (ID2D1Bitmap1* icon_bmp = ResolveCardIconBitmap(card.instance, dpi, header_icon_dip_)) {
            const D2D1_SIZE_U bmp_px = icon_bmp->GetPixelSize();
            const uint32_t dest_px =
                static_cast<uint32_t>((std::max)(1, DipToPhysical(header_icon_dip_, dpi)));
            const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
            dc->DrawBitmap(
                icon_bmp,
                icon_rc,
                1.0f,
                exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                           : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
        } else {
            ctx_.brushFontCache->DrawIconGlyph(
                dc,
                core::FluentIconGlyph::AppWindow,
                RectF{icon_rc.left, icon_rc.top, icon_rc.right, icon_rc.bottom},
                core::ThemeBrushRole::TextSecondary,
                14.0f);
        }

        const bool show_close = is_hovered || is_selected;
        const float title_left = icon_left + header_icon_dip_ + 8.0f;
        const float title_right =
            show_close ? (card.close_btn_rect_dip.left - 4.0f) : (card.card_rect_dip.right - 10.0f);

        if (title_right > title_left) {
            const std::wstring fallback_title = DeriveWindowFallbackTitle(card.instance);
            if (auto title_layout = ctx_.brushFontCache->CreateTextLayout(
                    fallback_title,
                    title_role,
                    title_right - title_left,
                    header_height_dip_,
                    true /* ellipsis */)) {
                title_layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (auto* txt_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::TextPrimary)) {
                    dc->DrawTextLayout(
                        D2D1::Point2F(title_left, card.card_rect_dip.top),
                        title_layout.Get(),
                        txt_br);
                }
            }
        }

        if (show_close) {
            if (close_hovered) {
                if (auto* danger_br = ctx_.brushFontCache->GetBrush(core::ThemeBrushRole::Danger)) {
                    const D2D1_ROUNDED_RECT close_rr = D2D1::RoundedRect(
                        D2D1::RectF(
                            card.close_btn_rect_dip.left,
                            card.close_btn_rect_dip.top,
                            card.close_btn_rect_dip.right,
                            card.close_btn_rect_dip.bottom),
                        4.0f,
                        4.0f);
                    dc->FillRoundedRectangle(close_rr, danger_br);
                }
            }
            ctx_.brushFontCache->DrawIconGlyph(
                dc,
                core::FluentIconGlyph::ChromeClose,
                card.close_btn_rect_dip,
                close_hovered ? core::ThemeBrushRole::White
                              : core::ThemeBrushRole::TextSecondary,
                11.0f);
        }

        // Preview body: Tier 1 live DWM thumbnail composites natively when dwm_thumb_valid == true.
        // Fall back to Tier 2 (cached pre-minimize snapshot) or Tier 3 (centered high-res icon).
        if (!card.dwm_thumb_valid) {
            const RectF& pbox = card.preview_box_rect_dip;
            ID2D1Bitmap1* snap_bmp =
                thumbnail_peek_flyout_
                    ? thumbnail_peek_flyout_->GetCachedSnapshotBitmap(card.instance.hwnd)
                    : nullptr;
            if (snap_bmp != nullptr) {
                const D2D1_SIZE_U snap_sz = snap_bmp->GetPixelSize();
                const RectI box_px{
                    DipToPhysical(pbox.left, dpi),
                    DipToPhysical(pbox.top, dpi),
                    DipToPhysical(pbox.right, dpi),
                    DipToPhysical(pbox.bottom, dpi)};
                const RectI fit_px = FitAspectRatioBox(
                    box_px,
                    static_cast<int32_t>(snap_sz.width),
                    static_cast<int32_t>(snap_sz.height));
                const RectF fit_dip{
                    PhysicalToDip(fit_px.left, dpi),
                    PhysicalToDip(fit_px.top, dpi),
                    PhysicalToDip(fit_px.right, dpi),
                    PhysicalToDip(fit_px.bottom, dpi)};
                dc->DrawBitmap(
                    snap_bmp,
                    D2D1::RectF(fit_dip.left, fit_dip.top, fit_dip.right, fit_dip.bottom),
                    1.0f,
                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
            } else {
                const float fallback_icon_dip =
                    (preview_height_dip_ >= kCompactPreviewHeightDip) ? 56.0f : 44.0f;
                const PointF center = pbox.Center();
                const RectF fb_rc = ui::LayoutEngine::SnapRectSizePreservingToPixels(
                    RectF::FromXYWH(
                        center.x - fallback_icon_dip * 0.5f,
                        center.y - fallback_icon_dip * 0.5f,
                        fallback_icon_dip,
                        fallback_icon_dip),
                    dpi);
                if (ID2D1Bitmap1* hi_icon = ResolveCardIconBitmap(card.instance, dpi, fallback_icon_dip)) {
                    const D2D1_SIZE_U bmp_px = hi_icon->GetPixelSize();
                    const uint32_t dest_px =
                        static_cast<uint32_t>((std::max)(1, DipToPhysical(fallback_icon_dip, dpi)));
                    const bool exact_1to1 = (bmp_px.width == dest_px && bmp_px.height == dest_px);
                    dc->DrawBitmap(
                        hi_icon,
                        D2D1::RectF(fb_rc.left, fb_rc.top, fb_rc.right, fb_rc.bottom),
                        0.96f,
                        exact_1to1 ? D2D1_INTERPOLATION_MODE_LINEAR
                                   : D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else {
                    ctx_.brushFontCache->DrawIconGlyph(
                        dc,
                        core::FluentIconGlyph::AppWindow,
                        fb_rc,
                        core::ThemeBrushRole::TextSecondary,
                        36.0f);
                }
            }
        }
    }

    // 3. Unified Modern Interactive Vertical Scrollbar when multiple pages of rows exist
    if (HasScrollbar()) {
        ui::PaintContext sb_ctx{};
        sb_ctx.dc = dc;
        sb_ctx.brushes = ctx_.brushFontCache;
        sb_ctx.engine = ctx_.renderEngine;
        sb_ctx.dpi = dpi;
        sb_ctx.scale_factor = surface_.GetScaleFactor();
        sb_ctx.accumulated_opacity = 1.0f;

        const RectF sb_track = GetScrollbarTrackRect();
        const float stride = GetRowStrideDip();
        const float content_h = static_cast<float>(rows_.size()) * stride;
        const float viewport_h = static_cast<float>(visible_rows_) * stride;
        const float scroll_dip = scrollbar_.dragging
            ? scrollbar_drag_offset_dip_
            : (static_cast<float>(top_visible_row_) * stride);
        scrollbar_.Paint(
            sb_ctx,
            sb_track,
            content_h,
            viewport_h,
            scroll_dip,
            size_dip.width,
            ui::ScrollbarStyle::kFlyoutRightInsetDip,
            28.0f);
    }

    (void)surface_.EndDrawAndPresent(false);
    icon_cache_.ClearTransient();
}

RectF AltTabSwitcherWindow::GetScrollbarTrackRect() const noexcept {
    if (!HasScrollbar()) {
        return {};
    }
    const SizeF size_dip = surface_.IsValid()
        ? surface_.GetSizeDip()
        : SizeF{window_width_dip_, window_height_dip_};
    return ui::InlineVerticalScrollbar::MakeRightTrackRect(
        size_dip.width,
        kOuterPaddingDip,
        size_dip.height - kOuterPaddingDip,
        ui::ScrollbarStyle::kHitTrackWidthDip);
}

std::optional<size_t> AltTabSwitcherWindow::HitTestCard(
    PointF local_dip,
    bool* out_on_close_btn) const noexcept {
    if (out_on_close_btn) {
        *out_on_close_btn = false;
    }

    const auto [first_visible_idx, end_visible_idx] = GetVisibleCardIndexRange();
    for (size_t i = first_visible_idx; i < end_visible_idx; ++i) {
        if (cards_[i].card_rect_dip.Contains(local_dip)) {
            if (out_on_close_btn) {
                *out_on_close_btn = cards_[i].close_btn_rect_dip.Contains(local_dip);
            }
            return i;
        }
    }
    return std::nullopt;
}

ID2D1Bitmap1* AltTabSwitcherWindow::ResolveCardIconBitmap(
    const TrackedWindowInstance& inst,
    uint32_t dpi,
    float desired_dip) {
    if (!alive_token_) {
        alive_token_ = std::make_shared<AsyncLifetime>();
    }
    std::weak_ptr<AsyncLifetime> weak_alive = alive_token_;
    return icon_cache_.ResolveCardIconBitmap(
        ctx_,
        inst,
        dpi,
        desired_dip,
        [this, weak_alive]() {
            auto token = weak_alive.lock();
            if (!token || !token->alive.load(std::memory_order_acquire)) {
                return;
            }
            if (is_shown_ && IsValid()) {
                PaintFrame();
            }
        },
        kMaxIconCacheEntries);
}

void AltTabSwitcherWindow::OnDpiChanged(uint32_t /*new_dpi*/, const RectI& /*suggested_rect*/) {
    if (is_applying_geometry_) {
        return;
    }
    if (is_shown_) {
        ComputeAdaptiveRowLayout();
        (void)EnsureSelectedCardVisible();
        RecalculateCardRects();
        UpdatePlacementAndResize();
        SyncVisibleDwmThumbnails();
        PaintFrame();
    }
}

void AltTabSwitcherWindow::OnPaint() {
    PaintFrame();
}

std::optional<LRESULT> AltTabSwitcherWindow::HandleMessage(
    UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == os::InputHookThread::kDefaultAltTabMessage) {
        HandleHookCommand(static_cast<os::AltTabHookCommand>(wparam));
        return 0;
    }

    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;

        case WM_TIMER: {
            if (wparam == kTimerIdShowDelay) {
                ::KillTimer(GetHwnd(), kTimerIdShowDelay);
                if (session_active_ && !is_shown_) {
                    // Drain any already-queued Alt+Tab hook command (e.g. Commit from a fast
                    // <140ms Alt release) before revealing the switcher to avoid a 1-frame flash.
                    MSG queued{};
                    while (::PeekMessageW(
                        &queued,
                        GetHwnd(),
                        os::InputHookThread::kDefaultAltTabMessage,
                        os::InputHookThread::kDefaultAltTabMessage,
                        PM_REMOVE)) {
                        HandleHookCommand(static_cast<os::AltTabHookCommand>(queued.wParam));
                    }
                    if (!session_active_ || is_shown_) {
                        return 0;
                    }
                    // Medium-IL GetAsyncKeyState(VK_MENU) returns 0 due to UIPI whenever an
                    // elevated window has foreground focus, which would falsely commit on the
                    // first Tab press. When LiteShell.UIAccess.exe is connected, its UIAccess
                    // WH_KEYBOARD_LL hook and Alt-alive guard timer are authoritative.
                    if (!sticky_session_ &&
                        !os::uiaccess::IsHelperConnected() &&
                        (::GetAsyncKeyState(VK_MENU) & 0x8000) == 0) {
                        CommitSelection();
                    } else {
                        ShowSwitcherWindow();
                    }
                }
                return 0;
            }
            if (wparam == kTimerIdAltAliveGuard) {
                if (session_active_) {
                    if (!sticky_session_) {
                        if (!os::uiaccess::IsHelperConnected() &&
                            (::GetAsyncKeyState(VK_MENU) & 0x8000) == 0) {
                            CommitSelection();
                        }
                    } else if (is_shown_) {
                        const HWND cur_fg = ::GetForegroundWindow();
                        bool fg_changed = false;
                        if (cur_fg != nullptr && cur_fg != GetHwnd() &&
                            cur_fg != initial_foreground_hwnd_) {
                            if (initial_foreground_hwnd_ != nullptr &&
                                ::IsWindow(initial_foreground_hwnd_) != FALSE &&
                                ::IsWindowVisible(initial_foreground_hwnd_) != FALSE &&
                                ::IsIconic(initial_foreground_hwnd_) == FALSE) {
                                fg_changed = true;
                            } else {
                                // Previous foreground window was closed/minimized (e.g. via Delete/W);
                                // re-anchor without cancelling sticky mode.
                                initial_foreground_hwnd_ = cur_fg;
                            }
                        }
                        bool clicked_outside = false;
                        const bool any_mouse_down =
                            os::uiaccess::IsAnyPrimaryMouseButtonDownWithFallback();
                        const bool mouse_newly_pressed =
                            any_mouse_down && !outside_watch_mouse_was_down_;
                        outside_watch_mouse_was_down_ = any_mouse_down;
                        if (mouse_newly_pressed) {
                            POINT pt{};
                            if (::GetCursorPos(&pt) != FALSE) {
                                clicked_outside = !GetWindowBounds().Contains(PointI{pt.x, pt.y});
                            }
                        }
                        if (fg_changed || clicked_outside) {
                            CancelSession();
                        }
                    }
                }
                return 0;
            }
            break;
        }

        case WM_MOUSEMOVE: {
            if (!is_shown_) {
                return 0;
            }
            if (!mouse_tracking_active_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = GetHwnd();
                if (::TrackMouseEvent(&tme)) {
                    mouse_tracking_active_ = true;
                }
            }

            const uint32_t eff_dpi = GetEffectiveDpi();
            const PointF local_dip{
                PhysicalToDip(GET_X_LPARAM(lparam), eff_dpi),
                PhysicalToDip(GET_Y_LPARAM(lparam), eff_dpi)};

            if (scrollbar_.dragging) {
                if (!HasScrollbar()) {
                    scrollbar_.Reset();
                    scrollbar_drag_offset_dip_ = 0.0f;
                    if (::GetCapture() == GetHwnd()) {
                        ::ReleaseCapture();
                    }
                    PaintFrame();
                    return 0;
                }
                const RectF sb_track = GetScrollbarTrackRect();
                const float stride = GetRowStrideDip();
                const float content_h = static_cast<float>(rows_.size()) * stride;
                const float viewport_h = static_cast<float>(visible_rows_) * stride;
                bool sb_changed = false;
                if (scrollbar_.HandleMouseMove(
                        sb_track,
                        content_h,
                        viewport_h,
                        local_dip,
                        scrollbar_drag_offset_dip_,
                        &sb_changed,
                        28.0f)) {
                    if (sb_changed) {
                        const int64_t rounded_row = static_cast<int64_t>(
                            std::llround(scrollbar_drag_offset_dip_ / stride));
                        const size_t next_top = static_cast<size_t>(
                            std::clamp<int64_t>(rounded_row, 0, static_cast<int64_t>(max_top_row_)));
                        if (next_top != top_visible_row_) {
                            top_visible_row_ = next_top;
                            RecalculateCardRects();
                            SyncVisibleDwmThumbnails();
                        }
                        PaintFrame();
                    }
                    return 0;
                }
            }

            if (!mouse_hover_armed_) {
                POINT cur_pt{};
                if (::GetCursorPos(&cur_pt)) {
                    const float dx = static_cast<float>(cur_pt.x - initial_cursor_screen_pt_.x);
                    const float dy = static_cast<float>(cur_pt.y - initial_cursor_screen_pt_.y);
                    if ((dx * dx + dy * dy) >= (kMouseHoverArmThresholdPx * kMouseHoverArmThresholdPx)) {
                        mouse_hover_armed_ = true;
                    }
                }
            }

            if (!mouse_hover_armed_) {
                return 0;
            }

            const bool sb_hov_changed =
                scrollbar_.UpdateHover(HasScrollbar(), GetScrollbarTrackRect(), local_dip);
            bool on_close = false;
            std::optional<size_t> hit;
            if (!scrollbar_.hovered) {
                hit = HitTestCard(local_dip, &on_close);
            }
            if (sb_hov_changed || hit != hovered_card_index_ || on_close != hovered_close_button_) {
                hovered_card_index_ = hit;
                hovered_close_button_ = on_close;
                PaintFrame();
            }
            return 0;
        }

        case WM_MOUSELEAVE: {
            mouse_tracking_active_ = false;
            if (!scrollbar_.dragging &&
                (scrollbar_.hovered || hovered_card_index_.has_value() || hovered_close_button_)) {
                scrollbar_.hovered = false;
                hovered_card_index_.reset();
                hovered_close_button_ = false;
                if (is_shown_) {
                    PaintFrame();
                }
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (is_shown_ && max_top_row_ > 0 && !scrollbar_.dragging) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
                size_t next_top = top_visible_row_;
                if (delta < 0 && next_top < max_top_row_) {
                    ++next_top;
                } else if (delta > 0 && next_top > 0) {
                    --next_top;
                }
                if (next_top != top_visible_row_) {
                    top_visible_row_ = next_top;
                    hovered_card_index_.reset();
                    hovered_close_button_ = false;
                    RecalculateCardRects();
                    SyncVisibleDwmThumbnails();
                    PaintFrame();
                }
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            if (!is_shown_) {
                return 0;
            }
            mouse_hover_armed_ = true;
            const uint32_t eff_dpi = GetEffectiveDpi();
            const PointF local_dip{
                PhysicalToDip(GET_X_LPARAM(lparam), eff_dpi),
                PhysicalToDip(GET_Y_LPARAM(lparam), eff_dpi)};
            if (HasScrollbar()) {
                const RectF sb_track = GetScrollbarTrackRect();
                const float stride = GetRowStrideDip();
                const float content_h = static_cast<float>(rows_.size()) * stride;
                const float viewport_h = static_cast<float>(visible_rows_) * stride;
                float scroll_dip = static_cast<float>(top_visible_row_) * stride;
                if (scrollbar_.HandleMouseDown(
                        sb_track, content_h, viewport_h, local_dip, scroll_dip, 28.0f)) {
                    scrollbar_drag_offset_dip_ = scroll_dip;
                    hovered_card_index_.reset();
                    hovered_close_button_ = false;
                    pressed_card_index_.reset();
                    pressed_close_button_ = false;
                    const int64_t rounded_row = static_cast<int64_t>(std::llround(scroll_dip / stride));
                    const size_t next_top = static_cast<size_t>(
                        std::clamp<int64_t>(rounded_row, 0, static_cast<int64_t>(max_top_row_)));
                    if (next_top != top_visible_row_) {
                        top_visible_row_ = next_top;
                        RecalculateCardRects();
                        SyncVisibleDwmThumbnails();
                    }
                    ::SetCapture(GetHwnd());
                    PaintFrame();
                    return 0;
                }
            }
            bool on_close = false;
            pressed_card_index_ = HitTestCard(local_dip, &on_close);
            pressed_close_button_ = on_close;
            return 0;
        }

        case WM_LBUTTONUP: {
            if (!is_shown_) {
                return 0;
            }
            const uint32_t eff_dpi = GetEffectiveDpi();
            const PointF local_dip{
                PhysicalToDip(GET_X_LPARAM(lparam), eff_dpi),
                PhysicalToDip(GET_Y_LPARAM(lparam), eff_dpi)};
            if (scrollbar_.dragging) {
                (void)scrollbar_.HandleMouseUp(HasScrollbar(), GetScrollbarTrackRect(), local_dip);
                scrollbar_drag_offset_dip_ = static_cast<float>(top_visible_row_) * GetRowStrideDip();
                if (::GetCapture() == GetHwnd()) {
                    ::ReleaseCapture();
                }
                if (!scrollbar_.hovered) {
                    bool on_close = false;
                    hovered_card_index_ = HitTestCard(local_dip, &on_close);
                    hovered_close_button_ = on_close;
                }
                PaintFrame();
                return 0;
            }
            bool on_close = false;
            const auto hit = HitTestCard(local_dip, &on_close);
            const auto pressed = pressed_card_index_;
            const bool pressed_close = pressed_close_button_;
            pressed_card_index_.reset();
            pressed_close_button_ = false;

            if (hit.has_value() && pressed.has_value() && *hit == *pressed) {
                if (pressed_close && on_close) {
                    CloseCardWindow(*hit);
                } else if (!pressed_close) {
                    selected_index_ = *hit;
                    CommitSelection();
                }
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (scrollbar_.dragging) {
                scrollbar_.dragging = false;
                scrollbar_drag_offset_dip_ = static_cast<float>(top_visible_row_) * GetRowStrideDip();
                if (is_shown_) {
                    PaintFrame();
                }
            }
            return 0;
        }

        default:
            break;
    }

    return std::nullopt;
}

} // namespace liteshell::modules::taskbar
