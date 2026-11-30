#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// 4.1.3 SplitTileControl: Win11 Quick Settings Split Dual-Zone Capsule Tile
// - Upper zone: 48 DIP high, 8 DIP corner radius rounded rectangle button body
//   (Off = translucent surface + subtle border; On = solid Accent fill;
//    optional right-half ChevronRight sub-page zone with vertical divider).
// - Lower zone: 12 DIP centered single-line text label directly below button body.
// ============================================================================

class SplitTileControl : public Widget {
public:
    using ActionCallback = std::function<void(SplitTileControl* sender)>;

    inline static constexpr float kButtonPillHeightDip = 48.0f; // Win11 Quick Settings 48 DIP pill height
    inline static constexpr float kBodyHeightDip = kButtonPillHeightDip;
    inline static constexpr float kCornerRadiusDip = 8.0f;      // Crisp 8 DIP rounded corners
    inline static constexpr float kBodyCornerRadiusDip = kCornerRadiusDip;
    inline static constexpr float kIconGlyphSizeDip = 18.0f;    // 18 DIP primary icon glyph
    inline static constexpr float kChevronGlyphSizeDip = 10.0f; // 10 DIP split chevron glyph
    inline static constexpr float kChevronZoneWidthDip = 30.0f; // Sleek compact right sub-page zone
    inline static constexpr float kLabelFontSizeDip = 12.0f;    // 12 DIP
    inline static constexpr float kLabelTopGapDip = 6.0f;
    inline static constexpr float kLabelHeightDip = 18.0f;
    inline static constexpr float kTotalPreferredHeightDip =
        kButtonPillHeightDip + kLabelTopGapDip + kLabelHeightDip; // 72 DIP total tile height

    explicit SplitTileControl(
        std::wstring label_text = {},
        FluentIconGlyph icon_glyph = FluentIconGlyph::Wifi,
        bool has_split_chevron = false);
    ~SplitTileControl() override = default;

    // External bottom centered label text (switch name or real-time connection status)
    void SetLabelText(std::wstring label_text);
    [[nodiscard]] const std::wstring& GetLabelText() const noexcept { return label_text_; }

    // Icon glyph displayed in the upper button body
    void SetIconGlyph(FluentIconGlyph glyph) noexcept;
    [[nodiscard]] FluentIconGlyph GetIconGlyph() const noexcept { return icon_glyph_; }

    // Whether the upper 48 DIP button body is split into [Toggle Left | Chevron Right]
    void SetSplitChevronEnabled(bool enabled) noexcept;
    [[nodiscard]] bool IsSplitChevronEnabled() const noexcept { return has_split_chevron_; }

    void SetChevronAlwaysInteractive(bool enabled) noexcept { chevron_always_interactive_ = enabled; }
    [[nodiscard]] bool IsChevronAlwaysInteractive() const noexcept { return chevron_always_interactive_; }

    // Toggle On/Off state (drives smooth transition between BgSurface and solid Accent fill)
    void SetToggled(bool toggled, bool animate = true);
    [[nodiscard]] bool IsToggled() const noexcept { return IsChecked(); }

    void SetOnToggleClicked(ActionCallback callback) { on_toggle_clicked_ = std::move(callback); }
    void SetOnChevronClicked(ActionCallback callback) { on_chevron_clicked_ = std::move(callback); }
    void SetOnRightClick(ActionCallback callback) { on_right_click_ = std::move(callback); }

    // Geometry queries in local DIP coordinates
    [[nodiscard]] RectF GetBodyRectLocal() const noexcept;
    [[nodiscard]] RectF GetLeftToggleZoneRectLocal() const noexcept;
    [[nodiscard]] RectF GetRightChevronZoneRectLocal() const noexcept;
    [[nodiscard]] RectF GetBottomLabelRectLocal() const noexcept;

    // Widget overrides
    SizeF Measure(const SizeF& available_size_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;
    void OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) override;

private:
    enum class ActiveSubZone : uint8_t {
        None = 0,
        LeftToggle = 1,
        RightChevron = 2,
    };

    [[nodiscard]] ActiveSubZone HitTestSubZone(PointF local_pos_dip) const noexcept;

    std::wstring label_text_;
    FluentIconGlyph icon_glyph_ = FluentIconGlyph::Wifi;
    bool has_split_chevron_ = false;
    bool chevron_always_interactive_ = false;
    bool right_pressed_ = false;

    ActiveSubZone hovered_zone_ = ActiveSubZone::None;
    ActiveSubZone pressed_zone_ = ActiveSubZone::None;

    float toggle_blend_ = 0.0f; // 0.0 = Off (Surface), 1.0 = On (Accent)
    AnimationHandle toggle_anim_handle_ = kInvalidAnimationHandle;

    ActionCallback on_toggle_clicked_;
    ActionCallback on_chevron_clicked_;
    ActionCallback on_right_click_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::SplitTileControl;
} // namespace liteshell
