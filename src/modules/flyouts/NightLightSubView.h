#pragma once

#include "os/pch.h"
#include "os/services/NightLightService.h"
#include "core/bus/IShellModule.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/SliderControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 夜间模式" Sub-View inside Quick Settings (Apple Bento Fill-First)
// - Header (48 DIP): Back button + Title
// - Main Switch Bento Card (52 DIP, radius 12 DIP): Icon + Status + Pill Toggle
// - Strength Slider Card: Caption + Kelvin Badge + Capsule SliderControl
// - Quick Preset Pills Row: 3 equal-width 34 DIP Bento pills (Mild/Warm/Deep)
// ============================================================================

class NightLightSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kSectionGapDip = 12.0f;
    inline static constexpr float kMainCardHeightDip = 52.0f;
    inline static constexpr float kSliderCardHeightDip = 82.0f;
    inline static constexpr float kPresetPillHeightDip = 34.0f;
    inline static constexpr float kPresetPillGapDip = 8.0f;
    inline static constexpr float kPresetRadiusDip = 10.0f;

    NightLightSubView();
    ~NightLightSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void SetSliderStyle(ui::SliderVisualStyle style);
    void OnSubViewShown();
    void OnNightLightStateChanged(const NightLightSnapshot& snapshot);

    void SetOnBackRequested(SimpleCallback cb) {
        on_back_requested_ = std::move(cb);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;

private:
    enum class HitZone : uint8_t {
        None = 0,
        MainToggleCard,
        Preset0,
        Preset1,
        Preset2,
    };

    [[nodiscard]] RectF GetMainCardRectLocal() const noexcept;
    [[nodiscard]] RectF GetSliderCardRectLocal() const noexcept;
    [[nodiscard]] RectF GetPresetPillRectLocal(size_t index) const noexcept;
    [[nodiscard]] HitZone HitTestLocal(PointF local_pt) const noexcept;

    void ApplyToggle();
    void ApplyPreset(size_t index);

    ShellHostContext ctx_{};
    NightLightSnapshot snapshot_{};

    HitZone hovered_zone_ = HitZone::None;
    HitZone pressed_zone_ = HitZone::None;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<SliderControl> strength_slider_;
    ui::SliderVisualStyle slider_style_ = ui::SliderVisualStyle::Capsule;

    SimpleCallback on_back_requested_;
};

} // namespace liteshell::modules
