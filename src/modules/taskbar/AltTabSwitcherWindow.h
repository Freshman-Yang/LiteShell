#pragma once

#include "os/pch.h"
#include "os/input/InputHookThread.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "WindowCardHelpers.h"
#include "WindowTracker.h"
#include "ui/controls/ScrollBarControl.h"

#include <atomic>
#include <memory>

namespace liteshell::modules::taskbar {

class ThumbnailPeekFlyout;

// ============================================================================
// Lightweight Win11-style Custom Alt+Tab Window Switcher
// - Fast-path (<140ms quick flip): zero GPU wake, zero flicker, instant switch
// - Held Alt+Tab / 2nd Tab: Win11-style fixed-height, aspect-ratio-adaptive
//   variable-width flow rows with viewport-virtualized live DWM thumbnails
//   (O(visible_cards) handles even with 100+ open windows), whole-row snapped
//   scrolling, pre-minimize snapshot fallback, and high-res icon fallback
// - Idle GPU footprint: zero (SwapChainSurface suspended when hidden)
// ============================================================================

class AltTabSwitcherWindow : public os::Win32Window {
public:
    inline static constexpr uint32_t kShowDelayMs = 140;
    inline static constexpr uint32_t kAltAliveGuardMs = 250;

    inline static constexpr float kOuterPaddingDip = 24.0f;
    inline static constexpr float kCardGapDip = 16.0f;
    inline static constexpr float kCardCornerRadiusDip = 8.0f;
    inline static constexpr float kCardPreviewPadDip = 10.0f;
    inline static constexpr float kCloseBtnSizeDip = 24.0f;
    inline static constexpr float kDefaultPreviewAspect = 1.6f;

    // 3-tier fixed-row-height, adaptive-width bounds (matching native Win11 Alt+Tab)
    inline static constexpr float kNormalPreviewHeightDip = 170.0f;
    inline static constexpr float kNormalHeaderHeightDip = 36.0f;
    inline static constexpr float kNormalMinCardWidthDip = 156.0f;
    inline static constexpr float kNormalMaxCardWidthDip = 380.0f;

    inline static constexpr float kCompactPreviewHeightDip = 136.0f;
    inline static constexpr float kCompactHeaderHeightDip = 34.0f;
    inline static constexpr float kCompactMinCardWidthDip = 136.0f;
    inline static constexpr float kCompactMaxCardWidthDip = 308.0f;

    inline static constexpr float kDensePreviewHeightDip = 110.0f;
    inline static constexpr float kDenseHeaderHeightDip = 32.0f;
    inline static constexpr float kDenseMinCardWidthDip = 120.0f;
    inline static constexpr float kDenseMaxCardWidthDip = 252.0f;

    inline static constexpr float kMaxContainerWidthDip = 1680.0f;
    inline static constexpr size_t kMaxIconCacheEntries = 256;

    AltTabSwitcherWindow();
    ~AltTabSwitcherWindow() noexcept override;

    AltTabSwitcherWindow(const AltTabSwitcherWindow&) = delete;
    AltTabSwitcherWindow& operator=(const AltTabSwitcherWindow&) = delete;

    bool Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker,
        ThumbnailPeekFlyout* thumbnail_peek_flyout,
        bool enabled);

    void Shutdown() noexcept;

    void SetEnabled(bool enabled) noexcept;
    [[nodiscard]] bool IsSessionActive() const noexcept { return session_active_; }
    [[nodiscard]] bool IsSwitcherVisible() const noexcept { return is_shown_ && IsVisible(); }

    void DismissImmediately() noexcept;
    void OnTrackedWindowsChanged();
    void OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title);
    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();
    void TrimResources() noexcept;

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    struct SwitcherCard {
        TrackedWindowInstance instance;
        HTHUMBNAIL dwm_thumbnail = nullptr;
        bool dwm_thumb_valid = false;
        bool dwm_known_invalid = false;
        SizeI source_size_px{0, 0};
        float aspect_ratio = kDefaultPreviewAspect;
        float width_dip = 280.0f;
        size_t row_index = 0;
        RectF card_rect_dip{};
        RectF close_btn_rect_dip{};
        RectF preview_box_rect_dip{};
    };

    struct RowSpan {
        size_t start_index = 0;
        size_t count = 0;
        float total_width_dip = 0.0f;
    };

    bool EnsureMessageWindow();
    bool EnsureSurface();
    void HandleHookCommand(os::AltTabHookCommand cmd);
    void BeginSession(bool forward, bool sticky = false);
    void ShowSwitcherWindow();
    void CommitSelection();
    void CancelSession() noexcept;
    void CloseSessionAndCleanup() noexcept;

    void StepSelection(int delta);
    void MoveSelectionGrid(os::AltTabHookCommand cmd);
    void CloseCardWindow(size_t card_index);

    void UnregisterAllDwmThumbnails() noexcept;
    [[nodiscard]] float ResolveCardAspectRatio(const SwitcherCard& card) const noexcept;
    void ComputeAdaptiveRowLayout();
    void RecalculateCardRects() noexcept;
    bool EnsureSelectedCardVisible() noexcept;
    void UpdatePlacementAndResize();
    void SyncVisibleDwmThumbnails();
    void PaintFrame();

    [[nodiscard]] uint32_t GetEffectiveDpi() const noexcept {
        if (surface_.IsValid() && surface_.GetDpi() >= 96) {
            return surface_.GetDpi();
        }
        return (GetDpi() >= 96) ? GetDpi() : 96u;
    }
    [[nodiscard]] bool HasScrollbar() const noexcept {
        return max_top_row_ > 0 && !rows_.empty();
    }
    [[nodiscard]] float GetRowStrideDip() const noexcept {
        return (std::max)(1.0f, card_height_dip_ + kCardGapDip);
    }
    [[nodiscard]] RectF GetScrollbarTrackRect() const noexcept;
    [[nodiscard]] bool IsCardInVisibleViewport(size_t card_index) const noexcept;
    [[nodiscard]] std::pair<size_t, size_t> GetVisibleCardIndexRange() const noexcept;
    [[nodiscard]] size_t FindClosestCardInRow(size_t target_row, float ref_center_x_dip) const noexcept;
    [[nodiscard]] HMONITOR ResolveTargetMonitor() const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestCard(PointF local_dip, bool* out_on_close_btn) const noexcept;
    [[nodiscard]] ID2D1Bitmap1* ResolveCardIconBitmap(
        const TrackedWindowInstance& inst,
        uint32_t dpi,
        float desired_dip);

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    ThumbnailPeekFlyout* thumbnail_peek_flyout_ = nullptr;
    EventBus::ScopedSubscription dismiss_flyouts_sub_;

    core::SwapChainSurface surface_;
    struct AsyncLifetime {
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<AsyncLifetime> alive_token_;
    WindowCardIconCache icon_cache_;

    bool enabled_ = true;
    bool session_active_ = false;
    bool sticky_session_ = false;
    bool is_shown_ = false;
    bool is_applying_geometry_ = false;
    bool backdrop_active_ = false;
    bool outside_watch_mouse_was_down_ = false;
    HWND initial_foreground_hwnd_ = nullptr;

    HMONITOR target_monitor_ = nullptr;
    RectI target_work_area_px_{};

    std::vector<SwitcherCard> cards_;
    std::vector<RowSpan> rows_;
    size_t selected_index_ = 0;
    size_t visible_rows_ = 1;
    size_t top_visible_row_ = 0;
    size_t max_top_row_ = 0;
    ui::InlineVerticalScrollbar scrollbar_;
    float scrollbar_drag_offset_dip_ = 0.0f;

    float preview_height_dip_ = kNormalPreviewHeightDip;
    float card_height_dip_ = kNormalHeaderHeightDip + kNormalPreviewHeightDip + kCardPreviewPadDip;
    float header_height_dip_ = kNormalHeaderHeightDip;
    float header_icon_dip_ = 20.0f;
    float content_width_dip_ = 320.0f;
    float window_width_dip_ = 368.0f;
    float window_height_dip_ = 264.0f;

    PointI initial_cursor_screen_pt_{0, 0};
    bool mouse_hover_armed_ = false;
    bool mouse_tracking_active_ = false;
    std::optional<size_t> hovered_card_index_;
    bool hovered_close_button_ = false;
    std::optional<size_t> pressed_card_index_;
    bool pressed_close_button_ = false;
};

} // namespace liteshell::modules::taskbar
