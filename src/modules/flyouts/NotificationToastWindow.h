#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "os/window/WorkAreaManager.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"

#include <deque>

namespace liteshell::modules {

// ============================================================================
// Lightweight Stacked Notification Toast Overlay Window
// - Displays modern WinRT toasts (Chrome/Aria2/Electron/System) & legacy Win32
//   tray balloons (NIF_INFO) at bottom-right above the primary taskbar.
// - WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP (non-focus-
//   stealing, click-through in gaps between stacked cards).
// - Supports per-app one-click mute persisted to config.toml, hover pause,
//   click-to-activate/callback, and WpnUserService queue consumption on dismiss.
// ============================================================================

class NotificationToastWindow : public Win32Window {
public:
    inline static constexpr float kCardWidthDip = 356.0f;
    inline static constexpr float kCardMinHeightDip = 76.0f;
    inline static constexpr float kCardMaxHeightDip = 128.0f;
    inline static constexpr float kCardGapDip = 10.0f;
    inline static constexpr float kOuterPadDip = 12.0f;
    inline static constexpr float kScreenRightMarginDip = 16.0f;
    inline static constexpr float kScreenTopMarginDip = 12.0f;
    inline static constexpr float kAboveTaskbarGapDip = 12.0f;
    inline static constexpr size_t kMaxVisibleCards = 3;
    inline static constexpr size_t kMaxPendingQueue = 12;

    using ToastConsumedCallback = std::function<void(const ShowNotificationToastEvent& data, bool app_muted)>;

    NotificationToastWindow();
    ~NotificationToastWindow() noexcept override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void EnqueueNotification(const ShowNotificationToastEvent& event);
    void DismissByWinRtId(uint32_t winrt_id);
    void HideAllImmediate() noexcept;
    void HideAllWithoutConsuming() noexcept;

    void SetToastConsumedCallback(ToastConsumedCallback cb) {
        toast_consumed_cb_ = std::move(cb);
    }
    void SetRetainOnTimeout(bool retain) noexcept { retain_on_timeout_ = retain; }

    [[nodiscard]] bool IsVisibleAny() const noexcept { return is_window_visible_; }

    void ApplyConfig(const FlyoutsConfig& cfg);
    void RefreshThemeAndMaterial();
    void OnDeviceLostRecovered();
    void RepositionOnPrimaryMonitor();
    void TrimResources();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    enum class CardAnimState : uint8_t {
        Entering = 0,
        Idle = 1,
        Exiting = 2,
    };

    enum class CardHitPart : uint8_t {
        None = 0,
        Body = 1,
        MuteButton = 2,
        CloseButton = 3,
    };

    struct ToastCard {
        uint64_t instance_id = 0;
        ShowNotificationToastEvent data;
        float height_dip = kCardMinHeightDip;
        float current_y_dip = 0.0f;
        float target_y_dip = 0.0f;
        float slide_x_dip = 28.0f;
        float opacity = 0.0f;
        CardAnimState anim_state = CardAnimState::Entering;
        uint64_t anim_start_ms = 0;
        uint32_t remaining_ms = 5000;
        bool tray_notified_end = false;
        bool winrt_removed = false;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> icon_bitmap;

        // Cached button rects in window-local DIP coordinates (updated during layout/paint)
        RectF card_rect{};
        RectF mute_btn_rect{};
        RectF close_btn_rect{};
    };

    bool EnsureWindowAndSurface();
    bool PumpQueueIntoVisible();
    void RecomputeCardLayouts(bool snap_positions);
    void ResizeAndPositionWindow(uint32_t dpi_override = 0);
    void RenderFrame();
    void TickAnimationAndTimers();

    void BeginDismissCard(size_t index, bool user_clicked, bool consume_in_store = true);
    void FinalizeCardDismissal(ToastCard& card, bool user_clicked, bool consume_in_store = true) noexcept;
    void MuteAppFromCard(size_t index);
    void PlayNotificationSoundIfAllowed(const ShowNotificationToastEvent& ev) noexcept;

    void UpdateHoverFromClientPx(PointI client_px);
    [[nodiscard]] std::pair<int32_t, CardHitPart> HitTestDip(PointF dip_pt) const noexcept;
    [[nodiscard]] float MeasureCardHeightDip(const ShowNotificationToastEvent& ev) const noexcept;
    [[nodiscard]] bool IsAppMuted(std::wstring_view app_id, std::wstring_view app_name) const noexcept;
    [[nodiscard]] HMONITOR ResolvePrimaryMonitor() const noexcept;
    void ResolvePrimaryMonitorMetrics(
        RectI& out_mon_rect,
        int32_t& out_taskbar_top,
        uint32_t& out_dpi,
        uint32_t dpi_override = 0) const noexcept;
    [[nodiscard]] float ComputeMaxStackHeightDip(
        const RectI& mon_rect,
        int32_t taskbar_top,
        uint32_t dpi) const noexcept;
    void ArmFrameTimer() noexcept;
    void DisarmFrameTimer() noexcept;
    ID2D1Bitmap1* EnsureCardIconBitmap(ToastCard& card);

    ShellHostContext ctx_{};
    SwapChainSurface surface_;

    bool is_window_visible_ = false;
    bool is_applying_geometry_ = false;
    bool frame_timer_armed_ = false;
    bool tracking_mouse_leave_ = false;
    uint64_t last_tick_ms_ = 0;
    uint64_t next_instance_id_ = 1;
    float corner_radius_dip_ = 10.0f;

    bool notifications_enabled_ = true;
    bool notification_sound_enabled_ = true;
    bool retain_on_timeout_ = false;
    uint32_t notification_timeout_ms_ = 5000;
    uint64_t last_sound_tick_ms_ = 0;
    std::vector<std::wstring> muted_apps_lower_;
    ToastConsumedCallback toast_consumed_cb_;

    std::vector<ToastCard> visible_cards_;
    std::deque<ShowNotificationToastEvent> pending_queue_;

    int32_t hovered_card_index_ = -1;
    CardHitPart hovered_part_ = CardHitPart::None;
    int32_t pressed_card_index_ = -1;
    CardHitPart pressed_part_ = CardHitPart::None;
};

} // namespace liteshell::modules
