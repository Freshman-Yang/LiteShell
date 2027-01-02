#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

enum class ButtonVisualStyle : uint8_t {
    Standard = 0, // Surface background + subtle border + hover/press highlight
    Subtle = 1,   // Transparent normal background, hover/pressed rounded overlay
    Accent = 2,   // Solid theme Accent background + AccentText foreground
    Capsule = 3,  // Pill-shaped (height / 2 corner radius) button
    Danger = 4,   // Hover/Active fills with Danger red (e.g., ChromeClose button)
};

enum class ButtonContentLayout : uint8_t {
    IconAndTextHorizontal = 0,
    IconAndTextVertical = 1,
    IconOnly = 2,
    TextOnly = 3,
};

// ============================================================================
// 4.1.3 ButtonControl: Icon Button, Text Button & Capsule Pill Button
// ============================================================================

class ButtonControl : public Widget {
public:
    using ClickCallback = std::function<void(ButtonControl* sender, const MouseEvent& event)>;

    explicit ButtonControl(
        std::wstring text = {},
        ButtonVisualStyle style = ButtonVisualStyle::Standard);
    ~ButtonControl() override = default;

    void SetText(std::wstring text);
    [[nodiscard]] const std::wstring& GetText() const noexcept { return text_; }

    void SetSubText(std::wstring sub_text);
    [[nodiscard]] const std::wstring& GetSubText() const noexcept { return sub_text_; }

    void SetIconGlyph(FluentIconGlyph glyph, float icon_size_dip = 16.0f);
    void SetIconBrushRole(std::optional<ThemeBrushRole> role) noexcept {
        if (icon_brush_role_ != role) {
            icon_brush_role_ = role;
            Invalidate();
        }
    }
    void ClearIconGlyph() noexcept { has_icon_glyph_ = false; Invalidate(); }
    [[nodiscard]] bool HasIconGlyph() const noexcept { return has_icon_glyph_; }
    [[nodiscard]] FluentIconGlyph GetIconGlyph() const noexcept { return icon_glyph_; }

    void SetIconBitmap(ID2D1Bitmap1* bitmap, float icon_size_dip = 20.0f);
    [[nodiscard]] ID2D1Bitmap1* GetIconBitmap() const noexcept { return icon_bitmap_; }

    void SetBatteryIcon(const os::BatteryStatusSnapshot& snapshot, SizeF icon_box_dip = {20.0f, 13.0f}) noexcept {
        battery_icon_snapshot_ = snapshot;
        custom_icon_width_dip_ = icon_box_dip.width;
        icon_size_dip_ = icon_box_dip.height;
        has_icon_glyph_ = false;
        icon_bitmap_ = nullptr;
        Invalidate();
    }
    void ClearBatteryIcon() noexcept {
        if (battery_icon_snapshot_.has_value()) {
            battery_icon_snapshot_.reset();
            custom_icon_width_dip_ = 0.0f;
            Invalidate();
        }
    }

    void SetVisualStyle(ButtonVisualStyle style);
    [[nodiscard]] ButtonVisualStyle GetVisualStyle() const noexcept { return visual_style_; }

    void SetContentLayout(ButtonContentLayout layout);
    [[nodiscard]] ButtonContentLayout GetContentLayout() const noexcept { return content_layout_; }

    void SetTextFormatRole(TextFormatRole role) noexcept { text_role_ = role; Invalidate(); }
    [[nodiscard]] TextFormatRole GetTextFormatRole() const noexcept { return text_role_; }

    void SetToggleMode(bool is_toggle) noexcept { is_toggle_ = is_toggle; }
    [[nodiscard]] bool IsToggleMode() const noexcept { return is_toggle_; }

    void SetPopupOpen(bool open) noexcept {
        if (popup_open_ != open) {
            popup_open_ = open;
            Invalidate();
        }
    }
    [[nodiscard]] bool IsPopupOpen() const noexcept { return popup_open_; }

    void SetIconTextGap(float gap_dip) noexcept { icon_text_gap_dip_ = gap_dip; Invalidate(); }
    [[nodiscard]] float GetIconTextGap() const noexcept { return icon_text_gap_dip_; }

    void SetPadding(const ThicknessF& padding) noexcept {
        layout_constraint_.padding = padding;
        Invalidate();
    }
    [[nodiscard]] const ThicknessF& GetPadding() const noexcept { return layout_constraint_.padding; }

    // Optional bottom indicator pill (e.g., Taskbar running app indicator: 6 DIP idle -> 16 DIP active)
    void SetBottomIndicatorWidth(float width_dip, bool use_accent_color = true);
    [[nodiscard]] float GetBottomIndicatorWidth() const noexcept { return bottom_indicator_width_dip_; }

    void SetOnClick(ClickCallback callback) { on_click_ = std::move(callback); }
    void SetOnRightClick(ClickCallback callback) { on_right_click_ = std::move(callback); }
    void TriggerClickFromKeyboard(KeyModifiers modifiers = KeyModifiers::None);

    // Widget overrides
    [[nodiscard]] bool WantsDirectTouchPointer(PointF /*local_pos_dip*/) const noexcept override {
        return true;
    }
    SizeF Measure(const SizeF& available_size_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;

private:
    std::wstring text_;
    std::wstring sub_text_;
    FluentIconGlyph icon_glyph_ = FluentIconGlyph::WindowsLogo;
    std::optional<ThemeBrushRole> icon_brush_role_;
    std::optional<os::BatteryStatusSnapshot> battery_icon_snapshot_;
    bool has_icon_glyph_ = false;
    ID2D1Bitmap1* icon_bitmap_ = nullptr;
    float icon_size_dip_ = 16.0f;
    float custom_icon_width_dip_ = 0.0f;
    float icon_text_gap_dip_ = 8.0f;

    ButtonVisualStyle visual_style_ = ButtonVisualStyle::Standard;
    ButtonContentLayout content_layout_ = ButtonContentLayout::TextOnly;
    TextFormatRole text_role_ = TextFormatRole::Body;

    bool is_toggle_ = false;
    bool popup_open_ = false;
    bool left_pressed_ = false;
    bool right_pressed_ = false;
    float bottom_indicator_width_dip_ = 0.0f;
    bool bottom_indicator_accent_ = true;

    float hover_progress_ = 0.0f;
    AnimationHandle hover_anim_handle_ = kInvalidAnimationHandle;

    ClickCallback on_click_;
    ClickCallback on_right_click_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::ButtonContentLayout;
using ui::ButtonControl;
using ui::ButtonVisualStyle;
} // namespace liteshell
