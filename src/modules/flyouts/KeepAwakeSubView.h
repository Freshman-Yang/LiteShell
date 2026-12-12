#pragma once

#include "os/pch.h"
#include "os/services/KeepAwakeService.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 保持唤醒" Sub-View inside Quick Settings (Apple Bento Fill-First)
// - Header (48 DIP): Back button + Title
// - Keep Screen On Bento Card (50 DIP, radius 12 DIP): Monitor icon + Pill Toggle
// - Mode List: 5 compact 42 DIP Bento radio rows (radius 10 DIP) with live
//   remaining time badge on active Interval mode and trailing CheckMark
// ============================================================================

class KeepAwakeSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kBodyTopGapDip = 10.0f;
    inline static constexpr float kScreenCardHeightDip = 50.0f;
    inline static constexpr float kSectionGapDip = 10.0f;
    inline static constexpr float kModeRowHeightDip = 42.0f;
    inline static constexpr float kModeRowGapDip = 6.0f;

    KeepAwakeSubView();
    ~KeepAwakeSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void OnSubViewShown();
    void OnKeepAwakeStateChanged(const KeepAwakeSnapshot& snapshot);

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
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;

private:
    enum class HitZone : uint8_t {
        None = 0,
        KeepScreenOnCard,
        ModeRow0,
        ModeRow1,
        ModeRow2,
        ModeRow3,
        ModeRow4,
    };

    [[nodiscard]] RectF GetBodyViewportRectLocal() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] RectF GetScreenToggleCardRectLocal() const noexcept;
    [[nodiscard]] RectF GetModeRowRectLocal(size_t index) const noexcept;
    [[nodiscard]] HitZone HitTestLocal(PointF local_pt) const noexcept;
    [[nodiscard]] bool IsModeRowActive(size_t index) const noexcept;
    [[nodiscard]] size_t GetActiveModeRowIndex() const noexcept;

    void ToggleKeepScreenOn();
    void ApplyModeRow(size_t index);

    ShellHostContext ctx_{};
    KeepAwakeSnapshot snapshot_{};

    HitZone hovered_zone_ = HitZone::None;
    HitZone pressed_zone_ = HitZone::None;
    ui::SmoothScrollController smooth_scroll_;
    float scroll_offset_y_ = 0.0f;

    std::shared_ptr<ButtonControl> back_btn_;

    SimpleCallback on_back_requested_;
};

} // namespace liteshell::modules
