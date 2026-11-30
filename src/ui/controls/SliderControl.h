#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// 4.1.3 SliderControl: Horizontal Smooth Slider with Wheel, Drag & Value Bubble
// ============================================================================

enum class SliderVisualStyle : uint8_t {
    Standard = 0, // Classic 4 DIP thin track + pearl thumb
    Capsule  = 1, // Modern Apple Bento filled thick pill track (zero stroke tessellation)
};

class SliderControl : public Widget {
public:
    using ValueChangedCallback = std::function<void(SliderControl* sender, float value, bool from_user_input)>;
    using ButtonClickCallback = std::function<void(SliderControl* sender)>;
    using ValueFormatter = std::function<std::wstring(float value)>;

    inline static constexpr float kTrackHeightDip = 4.0f;
    inline static constexpr float kCapsuleHeightDip = 36.0f;
    inline static constexpr float kThumbOuterRadiusDip = 7.0f;
    inline static constexpr float kThumbRadiusRestDip = 6.0f;
    inline static constexpr float kThumbRadiusHoverDip = 7.0f;
    inline static constexpr float kThumbRadiusDragDip = 6.5f;
    inline static constexpr float kSideButtonSizeDip = 32.0f;

    SliderControl(float min_value = 0.0f, float max_value = 100.0f, float initial_value = 50.0f);
    ~SliderControl() override = default;

    void SetVisualStyle(SliderVisualStyle style) noexcept {
        visual_style_ = style;
        Invalidate();
    }
    [[nodiscard]] SliderVisualStyle GetVisualStyle() const noexcept { return visual_style_; }

    void SetCapsuleSurfaceElevated(bool elevated) noexcept {
        capsule_elevated_surface_ = elevated;
        Invalidate();
    }

    void SetShowInlineValueText(bool show) noexcept {
        show_inline_value_text_ = show;
        Invalidate();
    }
    void SetInlineValueOnlyOnInteract(bool only_on_interact) noexcept {
        inline_value_only_on_interact_ = only_on_interact;
        if (!only_on_interact) {
            inline_value_opacity_ = 1.0f;
        } else if (!is_dragging_) {
            inline_value_opacity_ = 0.0f;
        }
        Invalidate();
    }
    void SetTrackEnabled(bool enabled) noexcept {
        track_enabled_ = enabled;
        if (!enabled && is_dragging_) {
            is_dragging_ = false;
        }
        Invalidate();
    }
    [[nodiscard]] bool IsTrackEnabled() const noexcept { return track_enabled_; }
    void SetMutedAppearance(bool muted) noexcept {
        muted_appearance_ = muted;
        Invalidate();
    }

    void SetRange(float min_value, float max_value);
    [[nodiscard]] float GetMinValue() const noexcept { return min_value_; }
    [[nodiscard]] float GetMaxValue() const noexcept { return max_value_; }

    void SetValue(float value, bool notify_callback = false, bool from_user = false);
    [[nodiscard]] float GetValue() const noexcept { return value_; }
    [[nodiscard]] float GetNormalizedValue() const noexcept;

    void SetPeakMeterLevel(float level_0_to_1);
    [[nodiscard]] float GetPeakMeterLevel() const noexcept { return peak_meter_level_; }

    void SetWheelStep(float step) noexcept { wheel_step_ = (std::max)(0.01f, step); }
    [[nodiscard]] float GetWheelStep() const noexcept { return wheel_step_; }

    void SetShowValueBubble(bool show_bubble) noexcept { show_value_bubble_ = show_bubble; }
    [[nodiscard]] bool GetShowValueBubble() const noexcept { return show_value_bubble_; }
    void SetValueFormatter(ValueFormatter formatter) { value_formatter_ = std::move(formatter); }

    // Optional leading icon button (e.g., Volume Mute toggle or Brightness sun icon)
    void SetLeadingIcon(FluentIconGlyph glyph, bool clickable = true);
    void ClearLeadingIcon() noexcept { has_leading_icon_ = false; Invalidate(); }
    void SetLeadingIconTooltip(std::wstring text) { leading_tooltip_ = std::move(text); }
    void SetOnLeadingIconClicked(ButtonClickCallback callback) {
        on_leading_clicked_ = std::move(callback);
    }

    // Optional trailing icon button (e.g., Audio Output Endpoint / Mixer trigger)
    void SetTrailingIcon(FluentIconGlyph glyph);
    void ClearTrailingIcon() noexcept { has_trailing_icon_ = false; Invalidate(); }
    void SetTrailingIconTooltip(std::wstring text) { trailing_tooltip_ = std::move(text); }
    void SetOnTrailingIconClicked(ButtonClickCallback callback) {
        on_trailing_clicked_ = std::move(callback);
    }

    void SetOnValueChanged(ValueChangedCallback callback) {
        on_value_changed_ = std::move(callback);
    }

    [[nodiscard]] bool IsDraggingThumb() const noexcept { return is_dragging_; }

    // Geometry helpers in local DIP coordinates
    [[nodiscard]] RectF GetLeadingButtonRectLocal() const noexcept;
    [[nodiscard]] RectF GetTrailingButtonRectLocal() const noexcept;
    [[nodiscard]] RectF GetTrackBoundsLocal() const noexcept;
    [[nodiscard]] PointF GetThumbCenterLocal() const noexcept;

    // Widget overrides
    void Invalidate() override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    [[nodiscard]] bool WantsDirectTouchPointer(PointF local_pos_dip) const noexcept override {
        (void)local_pos_dip;
        return true;
    }
    SizeF Measure(const SizeF& available_size_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnPaintOverlay(const PaintContext& ctx) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;

private:
    [[nodiscard]] bool IsTrailingButtonInteractive() const noexcept;
    void UpdateValueFromTrackX(float local_x_dip, bool from_user);
    void ShowInlineValueTransient(bool hold_until_drag_end, float hold_ms = 800.0f);
    void CancelInlineValueFade() noexcept;

    float min_value_ = 0.0f;
    float max_value_ = 100.0f;
    float value_ = 50.0f;
    float wheel_step_ = 2.0f;
    float peak_meter_level_{0.0f};

    bool show_value_bubble_ = true;
    bool show_inline_value_text_ = true;
    bool inline_value_only_on_interact_ = false;
    bool track_enabled_ = true;
    float inline_value_opacity_ = 1.0f;
    AnimationHandle inline_value_anim_ = kInvalidAnimationHandle;
    bool muted_appearance_ = false;
    bool capsule_elevated_surface_ = false;
    SliderVisualStyle visual_style_ = SliderVisualStyle::Standard;
    bool is_dragging_ = false;
    bool is_thumb_hovered_ = false;
    bool is_leading_hovered_ = false;
    bool is_trailing_hovered_ = false;
    bool is_leading_pressed_ = false;
    bool is_trailing_pressed_ = false;

    bool has_leading_icon_ = false;
    bool leading_icon_clickable_ = true;
    FluentIconGlyph leading_glyph_ = FluentIconGlyph::Volume3;
    std::wstring leading_tooltip_;

    bool has_trailing_icon_ = false;
    FluentIconGlyph trailing_glyph_ = FluentIconGlyph::ChevronRight;
    std::wstring trailing_tooltip_;

    ValueFormatter value_formatter_;
    ValueChangedCallback on_value_changed_;
    ButtonClickCallback on_leading_clicked_;
    ButtonClickCallback on_trailing_clicked_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::SliderControl;
} // namespace liteshell
