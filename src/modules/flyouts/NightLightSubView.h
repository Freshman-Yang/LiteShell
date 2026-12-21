#pragma once

#include "os/pch.h"
#include "os/services/NightLightService.h"
#include "core/bus/IShellModule.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/SliderControl.h"

#include <array>

namespace liteshell::modules {

// ============================================================================
// Inline "<- 夜间模式" Sub-View inside Quick Settings (Apple Bento Fill-First)
// - Header (48 DIP): Back button + Title + Master Pill Toggle
// - Strength Slider Section: Caption + Kelvin Badge + Capsule SliderControl
// - Quick Preset Pills Row: 3 equal-width 34 DIP Bento pills (Mild/Warm/Deep)
// - Schedule Row: Monochrome Icon + Label + Inline Time Pill + Pill Toggle
// ============================================================================

class NightLightSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kSectionGapDip = 12.0f;
    inline static constexpr float kSliderCardHeightDip = 82.0f;
    inline static constexpr float kPresetPillHeightDip = 34.0f;
    inline static constexpr float kPresetPillGapDip = 8.0f;
    inline static constexpr float kPresetRadiusDip = 10.0f;
    inline static constexpr float kScheduleRowHeightDip = 44.0f;

    NightLightSubView();
    ~NightLightSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void SetSliderStyle(ui::SliderVisualStyle style);
    void OnSubViewShown();
    void OnSubViewHidden();
    void OnNightLightStateChanged(const NightLightSnapshot& snapshot);

    void SetOnBackRequested(SimpleCallback cb) {
        on_back_requested_ = std::move(cb);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    Widget* HitTest(PointF window_pos_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnPaintOverlay(const PaintContext& ctx) override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class HitZone : uint8_t {
        None = 0,
        HeaderToggleSwitch,
        Preset0,
        Preset1,
        Preset2,
        ScheduleToggleSwitch,
        ScheduleTimeButton,
        PickerBackdrop,
        PickerWheel0,
        PickerWheel1,
        PickerCancelBtn,
        PickerConfirmBtn,
    };

    struct PickerLayout {
        RectF card_rc{};
        RectF title_rc{};
        std::array<RectF, 2> col_label_rects{};
        std::array<RectF, 2> wheel_rects{};
        RectF dash_rc{};
        RectF status_rc{};
        RectF cancel_btn_rc{};
        RectF confirm_btn_rc{};
    };

    [[nodiscard]] RectF GetHeaderToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetSliderCardRectLocal() const noexcept;
    [[nodiscard]] RectF GetPresetPillRectLocal(size_t index) const noexcept;
    [[nodiscard]] RectF GetScheduleRowRectLocal() const noexcept;
    [[nodiscard]] RectF GetScheduleToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetScheduleTimeButtonRectLocal() const noexcept;
    [[nodiscard]] PickerLayout ComputePickerLayout(const RectF& local) const noexcept;
    [[nodiscard]] HitZone HitTestLocal(PointF local_pt) const noexcept;
    [[nodiscard]] int32_t GetPickerSpan() const noexcept;
    [[nodiscard]] bool IsPickerSpanValid() const noexcept;

    void ApplyToggle();
    void ApplyPreset(size_t index);
    void ToggleSchedule();
    void OpenSchedulePicker();
    void CloseSchedulePicker();
    void CommitSchedulePicker();
    void StepPickerHour(int col, int delta) noexcept;
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void EnsureValidKbFocus() noexcept;
    void FocusZone(HitZone zone, bool from_kb = true);

    ShellHostContext ctx_{};
    NightLightSnapshot snapshot_{};

    HitZone hovered_zone_ = HitZone::None;
    HitZone pressed_zone_ = HitZone::None;
    HitZone kb_focus_zone_ = HitZone::HeaderToggleSwitch;
    HitZone picker_kb_focus_zone_ = HitZone::PickerWheel0;

    // Inline dual scroll-wheel time picker overlay state
    bool picker_open_ = false;
    int32_t picker_start_hour_ = NightLightService::kDefaultScheduleStartHour;
    int32_t picker_end_hour_ = NightLightService::kDefaultScheduleEndHour;
    int picker_focused_col_ = 0;
    int picker_dragging_col_ = -1;
    float picker_drag_start_y_ = 0.0f;
    float picker_drag_origin_y_ = 0.0f;
    bool picker_drag_moved_ = false;
    float picker_start_drag_offset_dip_ = 0.0f;
    float picker_end_drag_offset_dip_ = 0.0f;
    float picker_wheel_accum_ = 0.0f;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<SliderControl> strength_slider_;
    ui::SliderVisualStyle slider_style_ = ui::SliderVisualStyle::Capsule;

    SimpleCallback on_back_requested_;
};

} // namespace liteshell::modules
