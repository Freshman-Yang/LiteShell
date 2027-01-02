#pragma once

#include "os/pch.h"
#include "os/services/AccessibilityAndInputService.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"

#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <vector>

namespace liteshell::modules {

// ============================================================================
// Inline "<- 辅助功能" Sub-View inside Quick Settings
// - Header (48 DIP): Back button + Title + optional status caption
// - Switch List: Native Win11 quick accessibility switches (dynamically hides
//   any feature missing or unavailable on the current device):
//   Magnifier, Color filters, Narrator, Mono audio, Live captions, Sticky keys,
//   Voice access
// ============================================================================

class AccessibilitySubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kRowHeightDip = 40.0f;
    inline static constexpr float kRowGapDip = 4.0f;

    AccessibilitySubView();
    ~AccessibilitySubView() override;

    void Initialize(const ShellHostContext& ctx);
    void OnSubViewShown();
    void OnSubViewHidden();
    void RefreshStateNow();

    void SetOnBackRequested(SimpleCallback callback) {
        on_back_requested_ = std::move(callback);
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
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    static constexpr size_t kFeatureCount = 7;

    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] RectF GetRowRectLocal(size_t visible_idx) const noexcept;
    [[nodiscard]] RectF GetSwitchRectLocal(size_t visible_idx) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestSwitch(PointF local_pt) const noexcept;
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void RebuildVisibleItems();
    void ScrollRowIntoView(size_t visible_idx);
    void FocusRow(size_t visible_idx, bool from_kb = true);
    void ToggleVisibleRow(size_t visible_idx);

    ShellHostContext ctx_{};
    std::shared_ptr<std::atomic<bool>> alive_token_;

    os::QuickAccessibilitySnapshot snapshot_{};
    std::vector<os::QuickAccessibilityFeature> visible_items_;
    std::array<uint64_t, kFeatureCount> feature_seq_{};
    std::array<uint32_t, kFeatureCount> feature_in_flight_{};
    std::wstring status_text_;

    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    size_t kb_focus_index_ = 0;
    ui::SmoothScrollController smooth_scroll_;
    float scroll_offset_y_ = 0.0f;

    std::shared_ptr<ButtonControl> back_btn_;

    SimpleCallback on_back_requested_;
};

} // namespace liteshell::modules
