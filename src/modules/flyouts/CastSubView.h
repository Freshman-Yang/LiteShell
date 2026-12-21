#pragma once

#include "os/pch.h"
#include "os/services/CastService.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"
#include "ProjectionSubView.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 投放" (Cast / Win+K) Sub-View inside Quick Settings
// - Apple Bento Glass layout: fill-first (FillRoundedRectangle), zero batched
// DrawRoundedRectangle strokes, zero nested PushLayer
// - Header (48 DIP): Back arrow + "投放" title + Refresh button
// - Scrollable Body:
//   * Active Session Card (Disconnect + Quick Topology pills + UIBC toggle)
//   * Pairing Ceremony Banner (PinDisplay / PushButton / PinEntry InlineEditBox)
//   * Status / Error Banner
//   * Available Wireless Displays list (48 DIP Bento rows) & empty states
// ============================================================================

class CastSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;
    using TextInputActiveCallback = std::function<void(bool active)>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kBodyTopPaddingDip = 10.0f;
    inline static constexpr float kBodyBottomPaddingDip = 12.0f;
    inline static constexpr float kCardInnerPaddingDip = 12.0f;
    inline static constexpr float kSectionGapDip = 10.0f;
    inline static constexpr float kSectionHeaderHeightDip = 20.0f;
    inline static constexpr float kDeviceRowHeightDip = 48.0f;
    inline static constexpr float kDeviceRowGapDip = 6.0f;

    CastSubView();
    ~CastSubView() override;

    void Initialize(const ShellHostContext& ctx);
    void OnSubViewShown();
    void OnSubViewHidden();
    void OnCastStateChanged(const CastSnapshot& snapshot);

    [[nodiscard]] bool IsTextInputActive() const noexcept {
        return text_input_active_;
    }

    void SetOnBackRequested(SimpleCallback cb) {
        on_back_requested_ = std::move(cb);
    }
    void SetOnTextInputActiveChanged(TextInputActiveCallback cb) {
        text_input_active_cb_ = std::move(cb);
    }
    void SetOnProjectionModeClicked(SimpleCallback cb) {
        on_projection_mode_clicked_ = std::move(cb);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class KbFocusKind : uint8_t {
        None = 0,
        UibcRow = 1,
        DeviceRow = 2,
    };

    class BodyViewportWidget;
    class PinEditBox;
    friend class BodyViewportWidget;
    friend class PinEditBox;

    struct BodyLayout {
        float card_left = 0.0f;
        float card_width = 0.0f;
        bool has_active_card = false;
        RectF active_card_rc{};
        RectF uibc_row_rc{};
        bool has_uibc_row = false;
        bool has_ceremony_card = false;
        RectF ceremony_card_rc{};
        bool has_status_banner = false;
        RectF status_banner_rc{};
        float devices_header_y = 0.0f;
        float devices_list_y = 0.0f;
        float total_content_height = 0.0f;
    };

    [[nodiscard]] bool HasActiveSessionCard() const noexcept;
    [[nodiscard]] RectF GetBodyViewportRectLocal() const noexcept;
    [[nodiscard]] BodyLayout ComputeBodyLayout() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] RectF GetDeviceRowRectInViewport(const BodyLayout& layout, size_t index) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestDeviceRowInViewport(PointF viewport_pt) const noexcept;
    [[nodiscard]] bool HitTestUibcRowInViewport(PointF viewport_pt) const noexcept;

    void SetTextInputActiveInternal(bool active);
    void CancelPinInput(bool restore_focus_to_self);
    void SubmitCeremonyPin();
    void ApplyQuickTopologyMode(ProjectionTopologyMode mode);
    void RefreshTopologyIndicator() noexcept;
    void ArrangeBodyControls();
    void ScrollViewportRectIntoView(const RectF& vp_rc);
    void ScrollBodyWidgetIntoView(Widget* w);
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void EnsureValidKbFocus() noexcept;
    void FocusCustomTarget(KbFocusKind kind, size_t idx = 0, bool from_kb = true);
    void PaintBodyContent(const PaintContext& ctx);

    ShellHostContext ctx_{};
    CastSnapshot snapshot_{};
    ProjectionTopologyMode active_topology_mode_ = ProjectionTopologyMode::Extend;

    bool subview_visible_ = false;
    bool text_input_active_ = false;
    bool uibc_hovered_ = false;
    bool uibc_pressed_ = false;
    std::optional<size_t> hovered_device_index_;
    std::optional<size_t> pressed_device_index_;
    KbFocusKind kb_focus_kind_ = KbFocusKind::None;
    size_t kb_focus_index_ = 0;

    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;

    // Header child controls
    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;

    // Clipped scrollable body viewport & child controls
    std::shared_ptr<BodyViewportWidget> body_viewport_;
    std::shared_ptr<ButtonControl> disconnect_btn_;
    std::array<std::shared_ptr<ButtonControl>, 3> topology_btns_{};
    std::shared_ptr<PinEditBox> pin_edit_;
    std::shared_ptr<ButtonControl> pin_submit_btn_;

    SimpleCallback on_back_requested_;
    TextInputActiveCallback text_input_active_cb_;
    SimpleCallback on_projection_mode_clicked_;
};

} // namespace liteshell::modules
