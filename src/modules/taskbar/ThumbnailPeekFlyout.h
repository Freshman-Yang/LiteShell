#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "ui/Widget.h"
#include "WindowTracker.h"

namespace liteshell::modules::taskbar {

enum class PreviewCardRenderMode : uint8_t {
    LiveDwmThumbnail = 0,
    CachedSnapshot = 1,
    FallbackIconCard = 2,
};

// ============================================================================
// 3.2.3 ThumbnailPeekFlyout: DWM Live Thumbnail Cards, Minimized Snapshot
// Fallback & 3-Step Lossless Desktop 1:1 Live Window Peek
// ============================================================================

class ThumbnailPeekFlyout : public os::Win32Window {
public:
    using HoverStateChangedCallback = std::function<void(bool hovered)>;
    using VisibilityChangedCallback = std::function<void(bool visible)>;
    using CursorOnHotSwitchSlotCallback = std::function<bool(PointI screen_pt)>;

    inline static constexpr float kCardWidthDip = 208.0f;
    inline static constexpr float kMinCardWidthDip = 96.0f;
    inline static constexpr float kMaxCardWidthDip = 320.0f;
    inline static constexpr float kPreviewHeightDip = 120.0f;
    inline static constexpr float kCardPreviewPadDip = 8.0f;
    inline static constexpr float kCardHeaderHeightDip = 32.0f;
    inline static constexpr float kCardHeightDip =
        kCardHeaderHeightDip + kPreviewHeightDip + kCardPreviewPadDip;
    inline static constexpr float kCardGapDip = 0.0f;
    inline static constexpr float kOuterPaddingDip = 8.0f;
    inline static constexpr float kCardCornerRadiusDip = 6.0f;
    inline static constexpr float kCloseBtnSizeDip = 22.0f;
    inline static constexpr float kThumbBarHeightDip = 36.0f;
    inline static constexpr float kThumbBtnSizeDip = 28.0f;
    inline static constexpr float kThumbBtnGapDip = 4.0f;
    inline static constexpr float kThumbBtnIconDip = 16.0f;
    inline static constexpr float kThumbBtnCornerRadiusDip = 4.0f;
    inline static constexpr float kFlyoutGapFromTaskbarDip = 8.0f;
    inline static constexpr float kDefaultPreviewAspect = 1.6f;
    inline static constexpr size_t kMaxDisplayedCards = 8;

    inline static constexpr float kListWidthDip = 280.0f;
    inline static constexpr float kListRowHeightDip = 36.0f;
    inline static constexpr float kListRowGapDip = 2.0f;
    inline static constexpr float kListMaxViewportHeightDip = 420.0f;
    inline static constexpr uint32_t kLivePeekHoverDelayMs = 150;
    inline static constexpr float kLivePeekMoveResetDip = 1.5f;

    ThumbnailPeekFlyout();
    ~ThumbnailPeekFlyout() noexcept override;

    bool Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker);

    void Shutdown() noexcept;

    // Shows or updates the thumbnail preview strip for a running TaskbarAppGroup.
    void ShowForGroup(
        const TaskbarAppGroup& group,
        const RectI& anchor_button_screen_rect,
        HMONITOR monitor,
        bool stick_open = false);

    // Schedules a short grace-period dismissal when mouse leaves the taskbar button,
    // allowing the user to move the cursor smoothly from the taskbar button into the preview card.
    void RequestGraceDismiss();
    void DismissImmediately() noexcept;

    [[nodiscard]] bool IsFlyoutOpen() const noexcept { return is_open_ && IsVisible(); }
    [[nodiscard]] bool IsGraceDismissArmed() const noexcept { return grace_dismiss_armed_; }
    [[nodiscard]] std::string_view GetCurrentGroupKey() const noexcept { return current_group_key_; }
    [[nodiscard]] HMONITOR GetAnchorMonitor() const noexcept { return anchor_monitor_; }

    // Checks whether a screen point lies within the connected keep-alive region of the flyout:
    // the thumbnail flyout window itself, the triggering taskbar anchor button, or the narrow
    // facing transition bridge strictly between the flyout and the anchor button.
    [[nodiscard]] static bool IsScreenPointInConnectedRegion(
        const RectI& flyout_bounds,
        const RectI& anchor_button_rect,
        PointI screen_pt) noexcept;

    // Captures a pre-minimize last-frame bitmap snapshot for an unminimized window
    // so minimized preview cards never show black or collapsed surfaces.
    void CapturePreMinimizeSnapshot(HWND hwnd, bool force_refresh = false);
    // Captures missing (and stale MRU) snapshots before WorkspaceManager parks windows with
    // SWP_HIDEWINDOW. Runs external PrintWindow probes in parallel off the UI thread under a
    // strict wall-clock budget so switching never stalls on hung apps and already-warmed windows
    // cost 0 ms.
    void CaptureSnapshotsBeforeHideSync(
        const std::vector<HWND>& hwnds,
        uint32_t max_budget_ms = 70u);
    void RemoveCachedSnapshot(HWND hwnd) noexcept;
    void TrimSnapshots() noexcept;
    [[nodiscard]] bool HasCachedSnapshot(HWND hwnd) const noexcept {
        return snapshot_cache_.find(hwnd) != snapshot_cache_.end();
    }
    [[nodiscard]] bool IsSnapshotMissingOrStale(HWND hwnd, uint64_t max_age_ms) const noexcept {
        const auto it = snapshot_cache_.find(hwnd);
        if (it == snapshot_cache_.end()) {
            return true;
        }
        const uint64_t now_ms = ::GetTickCount64();
        return now_ms < it->second.captured_tick_ms ||
               (now_ms - it->second.captured_tick_ms) >= max_age_ms;
    }
    // Read-only GPU bitmap lookup for already-captured pre-minimize snapshots (shared with AltTabSwitcher).
    [[nodiscard]] ID2D1Bitmap1* GetCachedSnapshotBitmap(HWND hwnd);

    // Validates whether DwmQueryThumbnailSourceSize represents a real live/iconic surface
    // rather than a collapsed classic minimized titlebar or DWM's 200x110 DIP synthetic
    // grey-gradient placeholder (emitted when DWM has evicted a minimized window's surface).
    [[nodiscard]] static bool IsDwmThumbnailSourceUsable(
        HWND src_hwnd,
        SIZE src_size,
        bool is_iconic,
        bool has_iconic_bmp,
        HMONITOR fallback_mon = nullptr) noexcept;

    [[nodiscard]] static constexpr PreviewCardRenderMode ResolvePreviewRenderMode(
        bool dwm_thumb_valid,
        bool has_cached_snapshot) noexcept {
        if (dwm_thumb_valid) {
            return PreviewCardRenderMode::LiveDwmThumbnail;
        }
        if (has_cached_snapshot) {
            return PreviewCardRenderMode::CachedSnapshot;
        }
        return PreviewCardRenderMode::FallbackIconCard;
    }

    // Pure geometry & card builder usable in headless tests without GPU SwapChain
    size_t BuildLayoutForGroupHeadless(
        const TaskbarAppGroup& group,
        SizeF avail_monitor_dip = SizeF{1920.0f, 1032.0f});
    [[nodiscard]] size_t GetCardCount() const noexcept { return cards_.size(); }
    [[nodiscard]] bool IsInListMode() const noexcept { return list_mode_; }
    [[nodiscard]] RectF GetCardRectDip(size_t index) const noexcept {
        return (index < cards_.size()) ? cards_[index].card_rect_dip : RectF{};
    }
    [[nodiscard]] RectF GetCardCloseButtonRectDip(size_t index) const noexcept {
        return (index < cards_.size()) ? cards_[index].close_btn_rect_dip : RectF{};
    }
    [[nodiscard]] bool IsLivePeekPending() const noexcept { return live_peek_pending_; }
    [[nodiscard]] HWND GetPendingLivePeekHwnd() const noexcept { return pending_peek_hwnd_; }
    [[nodiscard]] HWND GetActiveLivePeekHwnd() const noexcept { return active_peek_hwnd_; }
    void SimulateHoverCardForTesting(std::optional<size_t> card_index, PointF local_pos_dip = {});
    void FlushPendingLivePeekForTesting();
    void ActivateCardWindowForTesting(HWND hwnd) { ActivateCardWindow(hwnd); }
    void OnWindowTitleUpdated(HWND hwnd, std::wstring_view new_title);
    void OnTrackedWindowsChanged();

    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();

    void SetHoverStateChangedCallback(HoverStateChangedCallback cb) {
        hover_changed_cb_ = std::move(cb);
    }
    void SetVisibilityChangedCallback(VisibilityChangedCallback cb) {
        visibility_changed_cb_ = std::move(cb);
    }
    void SetCursorOnHotSwitchSlotCallback(CursorOnHotSwitchSlotCallback cb) {
        cursor_on_hot_switch_slot_cb_ = std::move(cb);
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    struct CardEntry {
        TrackedWindowInstance instance;
        HTHUMBNAIL dwm_thumbnail = nullptr;
        HWND dwm_thumb_source_hwnd = nullptr;
        bool dwm_thumb_valid = false;
        bool dwm_thumb_is_proxy = false;
        bool dwm_proxy_awaiting_iconic_bitmap = false;
        uint64_t dwm_proxy_registered_tick_ms = 0;
        SizeI source_size_px{0, 0};
        RectF card_rect_dip{};
        RectF close_btn_rect_dip{};
        RectF preview_box_rect_dip{};
        std::vector<RectF> thumb_btn_rects_dip;
    };

    struct CachedWindowSnapshot {
        uint32_t width = 0;
        uint32_t height = 0;
        std::vector<uint8_t> pixels_pbgra;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> gpu_bitmap;
        RectI normal_screen_rect{};
        uint64_t captured_tick_ms = 0;
    };

    class CardsStripWidget;
    class LivePeekOverlayWindow;
    struct AsyncSnapshotWorker;

    static std::optional<CachedWindowSnapshot> CaptureExternalWindowSnapshotRaw(
        HWND target_hwnd,
        uint32_t probe_timeout_ms = 25u) noexcept;
    void ApplyCapturedSnapshotOnMainThread(HWND hwnd, CachedWindowSnapshot&& snap);

    bool EnsureWindowAndSurface();
    bool EnsureOverlayWindow();
    void RebuildCardsAndThumbnails();
    [[nodiscard]] float ResolveCardAspectRatio(
        const CardEntry& card,
        HMONITOR monitor) const noexcept;
    void LayoutAdaptiveCardStrip(float avail_mon_w_dip, HMONITOR monitor);
    void RecalculateListCardRects() noexcept;
    [[nodiscard]] static HWND ResolveThumbnailProxyHwnd(
        const TrackedWindowInstance& inst) noexcept;
    [[nodiscard]] static bool IsDwmPlaceholderSize(
        HWND src_hwnd,
        SIZE src_size,
        HMONITOR fallback_mon,
        int32_t tolerance_px = 3) noexcept;
    void TryRegisterMainWindowThumbnail(CardEntry& card, HMONITOR monitor) noexcept;
    void PollProxyThumbnails();
    void RelayoutCardsAndSyncThumbnails();
    void UnregisterAllDwmThumbnails() noexcept;
    void SyncDwmThumbnailProperties();
    void UpdateFlyoutPlacement();
    void PaintFlyoutFrame();

    // 3.2.3 Step 2: 1:1 Desktop Lossless Live Window Peek (without ShowWindow / WS_ICONIC mutation)
    void RequestLiveWindowPeekDebounced(const TrackedWindowInstance& instance);
    void CancelPendingLiveWindowPeek() noexcept;
    void TriggerPendingLiveWindowPeek();
    void StartLiveWindowPeek(const TrackedWindowInstance& instance);
    void StopLiveWindowPeek() noexcept;
    [[nodiscard]] bool IsCursorOnHotSwitchableTaskbarSlot(PointI screen_pt) const noexcept;
    void ClearCardHoverAndStopLivePeek(bool repaint_if_open) noexcept;
    void ReconcileHoverWithCursorScreenPoint(PointI screen_pt);

    // 3.2.3 Step 3: Click to restore/activate, close window, or invoke ITaskbarList3 ThumbBar button
    void ActivateCardWindow(HWND hwnd);
    void CloseCardWindow(size_t card_index);
    void InvokeThumbBarButton(size_t card_index, size_t btn_index);
    static void SendCloseToWindowSafe(HWND hwnd) noexcept;

    ID2D1Bitmap1* ResolveDecodedIconBitmap(const os::DecodedIconBitmap& bmp);
    ID2D1Bitmap1* ResolveThumbBarIconBitmap(
        const os::DecodedIconBitmap& bmp,
        bool is_dark_mode);
    ID2D1Bitmap1* ResolveCardIconBitmap(const TrackedWindowInstance& inst);
    ID2D1Bitmap1* ResolveCardHighResIconBitmap(
        const TrackedWindowInstance& inst,
        uint32_t dpi,
        float desired_dip = 48.0f);
    ID2D1Bitmap1* ResolveOrCaptureSnapshotBitmap(HWND hwnd);

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;

    bool is_open_ = false;
    bool is_applying_geometry_ = false;
    bool backdrop_active_ = false;
    bool is_mouse_inside_ = false;
    bool stick_open_ = false;
    bool grace_dismiss_armed_ = false;
    bool outside_watch_mouse_was_down_ = false;

    std::string current_group_key_;
    TaskbarAppGroup current_group_{};
    RectI anchor_button_rect_{};
    HMONITOR anchor_monitor_ = nullptr;

    std::vector<CardEntry> cards_;
    bool list_mode_ = false;
    float active_card_width_dip_ = kCardWidthDip;
    float active_card_height_dip_ = kCardHeightDip;
    float flyout_width_dip_ = 220.0f;
    float flyout_height_dip_ = 168.0f;
    float list_scroll_offset_dip_ = 0.0f;
    float list_max_scroll_dip_ = 0.0f;
    std::optional<size_t> hovered_card_index_;
    bool hovered_close_button_ = false;
    std::optional<size_t> hovered_thumb_btn_index_;
    std::optional<size_t> pressed_card_index_;
    bool pressed_close_button_ = false;
    std::optional<size_t> pressed_thumb_btn_index_;

    HWND active_peek_hwnd_ = nullptr;
    HWND pending_peek_hwnd_ = nullptr;
    bool live_peek_pending_ = false;
    PointF last_card_mouse_pos_dip_{-10000.0f, -10000.0f};
    bool dwm_live_preview_active_ = false;
    std::unique_ptr<LivePeekOverlayWindow> peek_overlay_window_;

    std::unordered_map<HWND, CachedWindowSnapshot> snapshot_cache_;
    std::shared_ptr<AsyncSnapshotWorker> snapshot_worker_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> icon_cache_;

    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<CardsStripWidget> strip_widget_;

    EventBus::ScopedSubscription dismiss_all_sub_;
    EventBus::ScopedSubscription flyout_vis_sub_;
    HoverStateChangedCallback hover_changed_cb_;
    VisibilityChangedCallback visibility_changed_cb_;
    CursorOnHotSwitchSlotCallback cursor_on_hot_switch_slot_cb_;
};

} // namespace liteshell::modules::taskbar
