#pragma once

#include "os/pch.h"
#include "os/protocol/TrayProtocolParser.h"
#include "os/services/AudioEndpointService.h"
#include "os/services/PrivacyAccessService.h"
#include "os/services/RadioNetworkService.h"
#include "os/system/PowerAndSession.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "ui/Widget.h"
#include "PinnedTrayStateStore.h"
#include "TaskbarTooltipPopup.h"
#include "TaskbarUiaProvider.h"
#include "WindowTracker.h"

namespace liteshell::modules::taskbar {

// ============================================================================
// 3.2.5 StatusAreaStripView: Right-Side Resident System Status Strip
// Layout: [Chevron ^] [Pinned Tray Icons] [Privacy?] [DND?] [TouchKbd?] [IME 中/英?]
//         [Wi-Fi + Volume + Battery Pill] [Clock HH:mm / yyyy-MM-dd] [Show Desktop Slice]
// ============================================================================

class StatusAreaStripView : public ui::Widget {
public:
    enum class StatusContextTarget : uint8_t {
        Network = 0,
        Volume,
        Battery,
        Clock,
        Dnd,
        Ime,
        PrivacyLocation,
        PrivacyMicrophone,
        PrivacyCamera,
    };

    using ToggleTrayOverflowCallback = std::function<void(const RectI& chevron_screen_rect)>;
    using PreferredWidthChangedCallback = std::function<void()>;
    using HoverTooltipCallback = std::function<void(const TaskbarHoverTooltipTarget& target)>;
    using PinnedTrayDragMoveCallback =
        std::function<void(const os::TrayIconEntry& entry, PointI screen_pt)>;
    using PinnedTrayDragEndCallback =
        std::function<void(const os::TrayIconEntry& entry, PointI screen_pt, bool unpin_requested)>;
    using StatusContextMenuCallback =
        std::function<void(StatusContextTarget target, const RectI& anchor_screen_rect, PointI screen_pt)>;
    using PinnedTrayInvokeCallback = std::function<void(
        const os::TrayIconEntry& entry,
        ui::MouseButton button,
        bool is_double_click,
        PointI screen_pt)>;
    using TrayPopupActiveQueryCallback = std::function<bool()>;
    using TrayPopupBeforeClickCallback = std::function<void(uint64_t click_tick_ms)>;

    enum class ImeSlotMode : uint8_t {
        Hidden = 0,
        ChineseIme,
        EnglishKeyboard,
    };

    struct ImeStateSnapshot {
        ImeSlotMode mode = ImeSlotMode::Hidden;
        bool is_chinese = false;

        [[nodiscard]] bool operator==(const ImeStateSnapshot&) const noexcept = default;
    };

    struct SystemStatusSnapshots {
        os::RadioNetworkSnapshot net{};
        os::AudioEndpointSnapshot audio{};
        os::BatteryStatusSnapshot battery{};
        ImeStateSnapshot ime{};
    };

    using ImeStateChangedCallback = std::function<void(const ImeStateSnapshot&)>;
    using BatteryStateChangedCallback = std::function<void(const os::BatteryStatusSnapshot&)>;
    using ImeProbeRequestedCallback =
        std::function<void(bool immediate, std::optional<ImeStateSnapshot> optimistic_snapshot)>;

    enum class ClockDateFormat : uint8_t {
        YyyyMmDdSlash = 0, // "yyyy/MM/dd"
        YyyyMmDdDash,      // "yyyy-MM-dd"
        YyyyMmDdDot,       // "yyyy.MM.dd"
        YyMmDdSlash,       // "yy/MM/dd"
        MmDdYyyySlash,     // "MM/dd/yyyy"
        MmDdSlash,         // "MM/dd"
        MmDdWeekday,       // "MM/dd_weekday"
    };

    struct ClockRefreshResult {
        bool text_changed = false;
        bool minute_changed = false;
        bool width_changed = false;
    };

    struct NotificationIndicatorUpdateResult {
        bool visual_changed = false;
        bool width_changed = false;
    };

    inline static constexpr float kLeadingMarginDip = 6.0f;
    inline static constexpr float kCompactLeadingMarginDip = 6.0f;
    inline static constexpr float kTrailingMarginDip = 8.0f;
    inline static constexpr float kCompactTrailingMarginDip = 8.0f;
    // Full-height Show Desktop hit slice reuses kTrailingMarginDip without shifting existing items.
    inline static constexpr float kShowDesktopSliceWidthDip = kTrailingMarginDip;
    inline static constexpr float kChevronWidthDip = 24.0f;
    inline static constexpr float kPinnedTrayCellWidthDip = 24.0f;
    inline static constexpr float kPinnedTrayCellGapDip = 3.0f;
    inline static constexpr float kPinnedTrayIconSizeDip = 16.0f;
    inline static constexpr size_t kMinGuaranteedInlinePinnedSlots = 2u;
    inline static constexpr float kTouchKeyboardWidthDip = 24.0f;
    inline static constexpr float kCompactTouchKeyboardWidthDip = 22.0f;
    inline static constexpr float kDndIndicatorWidthDip = 24.0f;
    inline static constexpr float kCompactDndIndicatorWidthDip = 22.0f;
    inline static constexpr float kPrivacyIndicatorCellWidthDip = 24.0f;
    inline static constexpr float kCompactPrivacyIndicatorCellWidthDip = 22.0f;
    inline static constexpr float kPrivacyIndicatorCellGapDip = 3.0f;
    inline static constexpr float kCompactPrivacyIndicatorCellGapDip = 4.0f;
    inline static constexpr float kImeWidthDip = 24.0f;
    inline static constexpr float kCompactImeWidthDip = 22.0f;
    inline static constexpr float kImeLangCodeWidthDip = 32.0f;
    inline static constexpr float kCompactImeLangCodeWidthDip = 30.0f;
    inline static constexpr float kSystemPillPadXDip = 2.0f;
    inline static constexpr float kCompactSystemPillPadXDip = 2.0f;
    inline static constexpr float kSystemPillIconCellDip = 20.0f;
    inline static constexpr float kCompactSystemPillIconCellDip = 18.0f;
    inline static constexpr float kBatteryIconCellWidthDip = 21.0f;
    inline static constexpr float kCompactBatteryIconCellWidthDip = 20.0f;
    inline static constexpr float kSystemPillIconGapDip = 7.0f;
    inline static constexpr float kCompactSystemPillIconGapDip = 8.0f;
    inline static constexpr float kClockWidthPrimaryDip = 74.0f;
    inline static constexpr float kClockMinWidthFullDip = 44.0f;
    inline static constexpr float kClockMaxWidthFullDip = 116.0f;
    inline static constexpr float kClockHorizontalPadDip = 12.0f;
    inline static constexpr float kClockWidthCompactDip = 44.0f;
    inline static constexpr float kStatusIconFontSizeDip = 15.5f;
    inline static constexpr float kImeCharFontSizeDip = 15.0f;
    inline static constexpr float kImeLangCodeFontSizeDip = 12.5f;
    inline static constexpr float kNotificationUnreadDotRadiusDip = 2.0f;
    inline static constexpr float kCompactNotificationUnreadDotRadiusDip = 1.65f;
    inline static constexpr float kCompactClockFontSizeDip = 14.5f;
    inline static constexpr float kCompactClockOpticalOffsetYDip = -0.25f;
    inline static constexpr float kSlotGapDip = 3.0f;
    inline static constexpr float kCompactSlotGapDip = 4.0f;
    inline static constexpr float kButtonCornerRadiusDip = 5.0f;
    inline static constexpr float kButtonVerticalMarginDip = 4.0f;
    inline static constexpr float kVolumeWheelPopupDurationMs = 1200.0f;
    inline static constexpr float kTrayHoverPreviewDebounceMs = 160.0f;
    inline static constexpr float kHoverMovementResetThresholdDip = 1.0f;

    StatusAreaStripView();
    ~StatusAreaStripView() override = default;

    void Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker,
        HWND host_hwnd,
        HMONITOR monitor,
        bool is_primary_monitor);

    void SetPinnedTrayStateStore(PinnedTrayStateStore* store) noexcept {
        pinned_tray_store_ = store;
    }

    void UpdatePinnedTrayEntries(std::vector<os::TrayIconEntry> entries);
    [[nodiscard]] const std::vector<os::TrayIconEntry>& GetPinnedTrayEntries() const noexcept {
        return pinned_tray_entries_;
    }

    // Queries screen RECT for an inline pinned tray icon (used by Shell_NotifyIconGetRect).
    [[nodiscard]] std::optional<RectI> QueryPinnedTrayIconScreenRect(
        const os::TrayIconEntry& entry) const noexcept;

    // External drag-to-pin from TrayOverflowFlyout onto StatusAreaStripView
    [[nodiscard]] bool OnExternalTrayDragOver(
        const os::TrayIconEntry& entry,
        PointI screen_pt);
    [[nodiscard]] std::optional<size_t> OnExternalTrayDragDrop(
        const os::TrayIconEntry& entry,
        PointI screen_pt);
    void OnExternalTrayDragLeave() noexcept;
    [[nodiscard]] bool IsDraggingPinnedTray() const noexcept { return is_dragging_pinned_tray_; }

    void SetMonitor(HMONITOR monitor, bool is_primary_monitor) noexcept {
        monitor_ = monitor;
        if (is_primary_monitor_ != is_primary_monitor) {
            is_primary_monitor_ = is_primary_monitor;
            if (!is_primary_monitor_) {
                show_touch_keyboard_button_ = false;
                pinned_tray_entries_.clear();
                pinned_tray_rects_dip_.clear();
                external_tray_drag_active_ = false;
                chevron_expanded_ = false;
                if (hovered_zone_ == HitZone::Chevron ||
                    hovered_zone_ == HitZone::PinnedTrayIcon ||
                    hovered_zone_ == HitZone::TouchKeyboard) {
                    hovered_zone_ = HitZone::None;
                    hovered_tray_index_.reset();
                }
            }
        }
        RecalculateSlotRects();
    }

    void SetCompactMode(bool compact) noexcept;

    void SetClockDisplayOptions(
        bool show_seconds,
        std::string_view date_format,
        bool date_pad_zero = true,
        bool notify_width_change = true);
    NotificationIndicatorUpdateResult SetNotificationState(
        bool do_not_disturb,
        uint32_t unread_count,
        uint32_t total_count,
        bool notify_width_change = true) noexcept;
    bool SetPrivacyUsageSnapshot(
        const os::PrivacyUsageSnapshot& snapshot,
        bool notify_width_change = true) noexcept;
    bool SetShowUnreadNotificationDot(bool show) noexcept;
    [[nodiscard]] bool IsClockShowingSecondsEffective() const noexcept {
        return show_clock_seconds_ && !is_half_hidden_mode_;
    }
    [[nodiscard]] bool GetShowClockSeconds() const noexcept { return show_clock_seconds_; }
    [[nodiscard]] ClockDateFormat GetClockDateFormat() const noexcept { return clock_date_format_; }
    [[nodiscard]] float GetFullClockWidthDip() const noexcept { return full_clock_width_dip_; }
    [[nodiscard]] RectF GetClockLocalRectDip() const noexcept { return clock_rect_dip_; }
    void InvalidateClockRect() noexcept;

    [[nodiscard]] static constexpr float ComputePinnedTrayWidthForSlotsDip(
        size_t slot_count) noexcept {
        if (slot_count == 0u) {
            return 0.0f;
        }
        return static_cast<float>(slot_count) * kPinnedTrayCellWidthDip +
               static_cast<float>(slot_count - 1u) * kPinnedTrayCellGapDip +
               kSlotGapDip;
    }

    [[nodiscard]] float GetPreferredWidthDip() const noexcept;
    [[nodiscard]] float GetBaseWidthWithoutPinnedTrayDip() const noexcept;
    void SetMaxWidthBudgetDip(float max_width_dip) noexcept;
    [[nodiscard]] size_t GetVisibleInlinePinnedCount() const noexcept {
        return pinned_tray_rects_dip_.size();
    }
    [[nodiscard]] bool IsEntryDisplayedInline(const os::TrayIconEntry& entry) const noexcept;

    void SetPreferredWidthChangedCallback(PreferredWidthChangedCallback cb) {
        preferred_width_changed_cb_ = std::move(cb);
    }

    void SetChevronExpanded(bool expanded);
    [[nodiscard]] bool IsChevronExpanded() const noexcept { return chevron_expanded_; }
    void NotifyFlyoutVisibilityChanged(events::FlyoutKind kind, bool is_visible) noexcept;
    [[nodiscard]] uint64_t GetLastTrayClickTickMs() const noexcept { return last_tray_click_tick_ms_; }

    void SetToggleTrayOverflowCallback(ToggleTrayOverflowCallback cb) {
        toggle_overflow_cb_ = std::move(cb);
    }

    void SetHoverTooltipCallback(HoverTooltipCallback cb) {
        hover_tooltip_cb_ = std::move(cb);
    }

    void SetPinnedTrayDragCallbacks(
        PinnedTrayDragMoveCallback move_cb,
        PinnedTrayDragEndCallback end_cb) {
        pinned_tray_drag_move_cb_ = std::move(move_cb);
        pinned_tray_drag_end_cb_ = std::move(end_cb);
    }

    void SetStatusContextMenuCallback(StatusContextMenuCallback cb) {
        status_context_menu_cb_ = std::move(cb);
    }

    void SetPinnedTrayInvokeCallback(PinnedTrayInvokeCallback cb) {
        pinned_tray_invoke_cb_ = std::move(cb);
    }

    void SetTrayPopupActiveQueryCallback(TrayPopupActiveQueryCallback cb) {
        tray_popup_active_query_cb_ = std::move(cb);
    }

    void SetTrayPopupBeforeClickCallback(TrayPopupBeforeClickCallback cb) {
        tray_popup_before_click_cb_ = std::move(cb);
    }

    void SetImeStateChangedCallback(ImeStateChangedCallback cb) {
        ime_state_changed_cb_ = std::move(cb);
    }

    void SetBatteryStateChangedCallback(BatteryStateChangedCallback cb) {
        battery_state_changed_cb_ = std::move(cb);
    }

    void SetImeProbeRequestedCallback(ImeProbeRequestedCallback cb) {
        ime_probe_requested_cb_ = std::move(cb);
    }

    void RequestImeProbe(bool immediate = false) const {
        if (ime_probe_requested_cb_) {
            ime_probe_requested_cb_(immediate, std::nullopt);
        }
    }

    [[nodiscard]] ImeStateSnapshot GetImeSnapshot() const noexcept {
        return ImeStateSnapshot{ime_slot_mode_, ime_is_chinese_};
    }

    void ApplySystemStatusSnapshots(
        const os::RadioNetworkSnapshot& net,
        const os::AudioEndpointSnapshot& audio,
        const os::BatteryStatusSnapshot* battery = nullptr,
        bool notify_width_change = true);
    void ApplyAudioSnapshot(const os::AudioEndpointSnapshot& audio);
    bool ApplyBatterySnapshot(
        const os::BatteryStatusSnapshot& battery,
        bool notify_width_change = true) noexcept;
    bool ApplyImeSnapshot(
        const ImeStateSnapshot& snapshot,
        bool notify_width_change = true) noexcept;

    [[nodiscard]] RectI GetChevronScreenRect() const noexcept;
    [[nodiscard]] RectI GetSystemPillScreenRect() const noexcept;
    [[nodiscard]] RectI GetClockScreenRect() const noexcept;
    void CollectUiaControls(
        std::vector<TaskbarUiaControlInfo>& out,
        uint32_t id_base) const;

    void RefreshStatusSnapshots();
    bool RefreshImeState(bool notify_width_change = true) noexcept;
    void SetShowTouchKeyboardButton(bool show) noexcept;
    bool RefreshBatteryState() noexcept;
    ClockRefreshResult RefreshClockText(bool notify_width_change = false) noexcept;
    bool RefreshClockMetrics(bool notify_width_change = false) noexcept;

    // Testable snapshot overrides & rich hover summary formatters
    void SetSnapshotsForTesting(
        const os::RadioNetworkSnapshot& net,
        const os::AudioEndpointSnapshot& audio,
        bool has_battery,
        uint8_t battery_percent,
        bool battery_charging,
        bool ime_is_chinese);

    [[nodiscard]] static std::wstring FormatNetworkTooltip(
        const os::RadioNetworkSnapshot& net,
        Language lang = I18n::GetLanguage());
    [[nodiscard]] static std::wstring FormatVolumeTooltip(
        const os::AudioEndpointSnapshot& audio,
        Language lang = I18n::GetLanguage());
    [[nodiscard]] static std::wstring FormatBatteryTooltip(
        const os::BatteryStatusSnapshot& bat,
        Language lang = I18n::GetLanguage());
    [[nodiscard]] static std::wstring FormatBatteryTooltip(
        bool has_battery,
        uint8_t battery_percent,
        bool battery_charging,
        Language lang = I18n::GetLanguage());
    [[nodiscard]] static std::wstring FormatClockTooltip(
        const SYSTEMTIME& st,
        Language lang = I18n::GetLanguage());
    [[nodiscard]] static std::wstring FormatImeTooltip(
        bool ime_is_chinese,
        Language lang = I18n::GetLanguage());

    [[nodiscard]] TaskbarHoverTooltipTarget QueryHoverTooltipTargetAt(PointF local_pos_dip) const;

    [[nodiscard]] bool NeedsFrameTick() const noexcept {
        return volume_wheel_overlay_timer_ms_ > 0.0f ||
               (hovered_zone_ == HitZone::PinnedTrayIcon &&
                hovered_tray_index_.has_value() &&
                !tray_hover_dispatched_);
    }

    bool TickTimers(float delta_ms);
    void ClearIconCache() noexcept { tray_icon_cache_.clear(); }
    void PruneStaleIconCache() noexcept;
    [[nodiscard]] bool HasAnyActivePress() const noexcept {
        return pressed_zone_ != HitZone::None ||
               middle_pressed_zone_ != HitZone::None ||
               right_pressed_zone_ != HitZone::None ||
               is_dragging_pinned_tray_;
    }
    void ReleaseCaptureIfNoActivePress() {
        if (!HasAnyActivePress()) {
            ReleaseMouseCapture();
        }
    }

    [[nodiscard]] static uint32_t ComputeMsUntilNextMinuteBoundary() noexcept;
    [[nodiscard]] static uint32_t ComputeMsUntilNextClockTick(bool per_second) noexcept;
    [[nodiscard]] static ClockDateFormat ParseClockDateFormat(std::string_view raw) noexcept;
    [[nodiscard]] static std::wstring FormatClockDate(
        const SYSTEMTIME& st,
        ClockDateFormat fmt,
        bool pad_zero,
        Language lang);
    static void SuppressSystemFloatingLanguageBar() noexcept;
    static void DrawVolumeIconWithWaves(
        const ui::PaintContext& ctx,
        const RectF& bounds_dip,
        int32_t volume_percent,
        bool is_muted,
        bool has_endpoint = true,
        float icon_font_size = kStatusIconFontSizeDip);

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseDoubleClick(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;

private:
    enum class HitZone : uint8_t {
        None = 0,
        Chevron,
        PinnedTrayIcon,
        PrivacyLocation,
        PrivacyMicrophone,
        PrivacyCamera,
        TouchKeyboard,
        DndIndicator,
        ImeIndicator,
        SystemPill,
        ClockBox,
        ShowDesktopSlice,
    };

    enum class PillSubZone : uint8_t {
        None = 0,
        Network,
        Volume,
        Battery,
    };

    [[nodiscard]] float GetImeSlotWidthDip(bool is_compact) const noexcept;
    [[nodiscard]] float GetDndSlotWidthDip(bool is_compact) const noexcept;
    [[nodiscard]] float GetPrivacyClusterWidthDip(bool is_compact) const noexcept;
    [[nodiscard]] static size_t ComputeMaxInlinePinnedSlots(float avail_width_dip) noexcept;
    [[nodiscard]] size_t ComputeAvailableInlineSlotBudget() const noexcept;
    void RecalculateSlotRects() noexcept;
    [[nodiscard]] RectF GetHitZoneLocalRectDip(
        HitZone zone,
        std::optional<size_t> tray_idx = std::nullopt) const noexcept;
    void InvalidateZone(
        HitZone zone,
        std::optional<size_t> tray_idx = std::nullopt) noexcept;
    [[nodiscard]] RectF GetUnreadDotLocalRectDip(bool is_compact) const noexcept;
    [[nodiscard]] HitZone HitTestZone(
        PointF local_pos_dip,
        std::optional<size_t>* out_tray_index = nullptr,
        PillSubZone* out_pill_sub = nullptr) const noexcept;
    [[nodiscard]] RectI LocalDipToScreenPx(const RectF& local_rc_dip) const noexcept;
    [[nodiscard]] size_t ComputeTrayPinInsertIndex(float local_x_dip) const noexcept;
    ID2D1Bitmap1* ResolvePinnedTrayBitmap(const os::TrayIconEntry& entry);

    void ToggleForegroundImeMode() noexcept;
    void InvokeTouchKeyboardToggle() noexcept;
    void InvokePrivacySettings();
    void InvokeQuickSettingsFlyout();
    void InvokeCalendarFlyout();
    void AdjustVolumeByWheel(float wheel_delta);

    [[nodiscard]] core::FluentIconGlyph ResolveNetworkGlyph() const noexcept;
    [[nodiscard]] core::FluentIconGlyph ResolveVolumeGlyph() const noexcept;
    [[nodiscard]] core::FluentIconGlyph ResolveBatteryGlyph() const noexcept;
    [[nodiscard]] core::ThemeBrushRole ResolveBatteryColorRole() const noexcept;
    void EnsureClockTextLayouts(core::BrushAndFontCache* brushes, bool is_compact);
    [[nodiscard]] bool ShouldShowUnreadNotificationDot() const noexcept;
    void PaintTaskbarUnreadIndicator(
        const ui::PaintContext& ctx,
        const RectF& local_bounds_dip,
        bool is_compact) const;
    [[nodiscard]] std::wstring FormatClockHoverTooltip() const;
    [[nodiscard]] std::wstring FormatDndTooltip() const;
    [[nodiscard]] std::wstring FormatPrivacyTooltip(os::PrivacyCapability cap) const;
    static void ApplyClockColonSpacing(IDWriteTextLayout* layout, std::wstring_view text, float colon_spacing_dip);
    void RecomputeClockWidthDip() noexcept;

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    PinnedTrayStateStore* pinned_tray_store_ = nullptr;
    HWND host_hwnd_ = nullptr;
    HMONITOR monitor_ = nullptr;
    bool is_primary_monitor_ = true;
    bool is_half_hidden_mode_ = false;
    float max_width_budget_dip_ = 0.0f;

    // Sub-slot rectangles in local DIP coordinates
    RectF chevron_rect_dip_{};
    RectF chevron_anchor_rect_dip_{};
    RectF pinned_tray_strip_rect_dip_{};
    std::vector<RectF> pinned_tray_rects_dip_;
    std::array<RectF, os::PrivacyUsageSnapshot::kCapCount> privacy_rects_dip_{};
    RectF touch_kbd_rect_dip_{};
    RectF dnd_rect_dip_{};
    RectF ime_rect_dip_{};
    RectF system_pill_rect_dip_{};
    RectF net_icon_rect_dip_{};
    RectF vol_icon_rect_dip_{};
    RectF bat_icon_rect_dip_{};
    RectF clock_rect_dip_{};
    RectF show_desktop_rect_dip_{};

    std::vector<os::TrayIconEntry> pinned_tray_entries_;
    std::unordered_map<uint64_t, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> tray_icon_cache_;

    HitZone hovered_zone_ = HitZone::None;
    PillSubZone hovered_pill_sub_ = PillSubZone::None;
    std::optional<size_t> hovered_tray_index_;
    float tray_hover_elapsed_ms_ = 0.0f;
    bool tray_hover_dispatched_ = false;
    PointF last_hover_move_pos_dip_{-10000.0f, -10000.0f};
    HitZone pressed_zone_ = HitZone::None;
    HitZone middle_pressed_zone_ = HitZone::None;
    HitZone right_pressed_zone_ = HitZone::None;
    std::optional<size_t> pressed_tray_index_;
    std::optional<size_t> middle_pressed_tray_index_;
    std::optional<size_t> right_pressed_tray_index_;
    PointF press_down_pos_dip_{};
    bool chevron_expanded_ = false;
    bool quick_settings_open_ = false;
    bool calendar_open_ = false;

    // Pinned tray drag / external pin drop state
    bool is_dragging_pinned_tray_ = false;
    size_t drag_source_tray_index_ = 0;
    size_t drag_current_tray_index_ = 0;
    bool drag_outside_to_unpin_ = false;
    bool external_tray_drag_active_ = false;
    size_t external_drop_insert_index_ = 0;

    // Win11-aligned Chinese / English input indicator state
    ImeSlotMode ime_slot_mode_ = ImeSlotMode::Hidden;
    bool ime_is_chinese_ = false;
    bool show_touch_keyboard_button_ = false;

    // Hardware status snapshots
    os::RadioNetworkSnapshot net_snapshot_{};
    os::AudioEndpointSnapshot audio_snapshot_{};
    os::BatteryStatusSnapshot battery_snapshot_{};
    os::PrivacyUsageSnapshot privacy_usage_snapshot_{};

    // Inline volume wheel feedback state
    float volume_wheel_overlay_timer_ms_ = 0.0f;
    int32_t last_wheel_volume_percent_ = 0;
    uint64_t last_tray_click_tick_ms_ = 0;

    // Cached clock strings & DirectWrite text layouts
    bool show_clock_seconds_ = false;
    ClockDateFormat clock_date_format_ = ClockDateFormat::YyyyMmDdSlash;
    bool clock_date_pad_zero_ = true;
    bool notification_dnd_active_ = false;
    bool show_unread_notification_dot_ = true;
    uint32_t notification_unread_count_ = 0;
    uint32_t notification_total_count_ = 0;
    float full_clock_width_dip_ = kClockWidthPrimaryDip;
    float seconds_slot_width_dip_ = 15.0f;
    uint16_t cached_year_ = 0xFFFF;
    uint16_t cached_month_ = 0xFFFF;
    uint16_t cached_day_ = 0xFFFF;
    uint16_t cached_hour_ = 0xFFFF;
    uint16_t cached_minute_ = 0xFFFF;
    uint16_t cached_second_ = 0xFFFF;
    bool cached_show_seconds_ = false;
    ClockDateFormat cached_date_format_ = ClockDateFormat::YyyyMmDdSlash;
    bool cached_date_pad_zero_ = true;
    Language cached_clock_lang_ = Language::ZhCN;
    std::wstring time_text_;
    std::wstring time_seconds_text_;
    std::wstring date_text_;
    std::wstring full_clock_tooltip_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> cached_time_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> cached_seconds_layout_;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> cached_date_layout_;
    std::wstring layout_time_key_;
    std::wstring layout_seconds_key_;
    std::wstring layout_date_key_;
    IDWriteTextFormat* layout_time_fmt_ = nullptr;
    IDWriteTextFormat* layout_seconds_fmt_ = nullptr;
    IDWriteTextFormat* layout_date_fmt_ = nullptr;
    float layout_clock_w_ = 0.0f;
    float layout_clock_h_ = 0.0f;
    float layout_seconds_slot_w_ = 0.0f;
    bool layout_is_compact_ = false;

    ToggleTrayOverflowCallback toggle_overflow_cb_;
    PreferredWidthChangedCallback preferred_width_changed_cb_;
    HoverTooltipCallback hover_tooltip_cb_;
    PinnedTrayDragMoveCallback pinned_tray_drag_move_cb_;
    PinnedTrayDragEndCallback pinned_tray_drag_end_cb_;
    StatusContextMenuCallback status_context_menu_cb_;
    PinnedTrayInvokeCallback pinned_tray_invoke_cb_;
    TrayPopupActiveQueryCallback tray_popup_active_query_cb_;
    TrayPopupBeforeClickCallback tray_popup_before_click_cb_;
    ImeStateChangedCallback ime_state_changed_cb_;
    BatteryStateChangedCallback battery_state_changed_cb_;
    ImeProbeRequestedCallback ime_probe_requested_cb_;
};

} // namespace liteshell::modules::taskbar
