#pragma once

#include "os/pch.h"
#include "os/services/RadioNetworkService.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 移动热点" Sub-View inside Quick Settings (360 x 368 DIP, No Footer)
// - Header (48 DIP): Back arrow + Title + Inline status + Refresh + Toggle switch
// - Body Section 1: Properties Card (Read-Only summary <-> Inline Edit SSID/Password/Band)
// - Body Section 2: Connected Devices header (X / Max) + live client rows
// ============================================================================

class HotspotSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kBodyTopPaddingDip = 10.0f;
    inline static constexpr float kBodyBottomPaddingDip = 12.0f;
    inline static constexpr float kCardInnerPaddingDip = 12.0f;
    inline static constexpr float kSectionGapDip = 14.0f;
    inline static constexpr float kClientHeaderHeightDip = 20.0f;
    inline static constexpr float kClientRowHeightDip = 50.0f;
    inline static constexpr float kClientRowGapDip = 6.0f;
    inline static constexpr float kEmptyStateBoxHeightDip = 54.0f;
    inline static constexpr size_t kMaxBandButtons = 4;

    HotspotSubView();
    ~HotspotSubView() override = default;

    void Initialize(const ShellHostContext& ctx);
    void UpdateSnapshot(const RadioNetworkSnapshot& snapshot);
    void OnSubViewShown();
    void OnSubViewHidden();

    void SetOnBackRequested(SimpleCallback callback) {
        on_back_requested_ = std::move(callback);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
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
    class BodyViewportWidget;
    friend class BodyViewportWidget;

    [[nodiscard]] bool CanToggleHotspotSwitch() const noexcept;
    [[nodiscard]] RectF GetToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetBodyViewportRectLocal() const noexcept;
    [[nodiscard]] float GetPropertiesCardHeight() const noexcept;
    [[nodiscard]] size_t GetPlaceholderClientCount() const noexcept;
    [[nodiscard]] float GetTotalBodyContentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] std::vector<HotspotBand> GetEditableBands() const;

    [[nodiscard]] static std::wstring FormatBandDisplayName(HotspotBand band, bool is_en);
    [[nodiscard]] static std::wstring FormatBandShortLabel(HotspotBand band, bool is_en);
    [[nodiscard]] static bool ValidateSsidUtf8(std::wstring_view ssid) noexcept;
    [[nodiscard]] static bool ValidateWpa2Passphrase(std::wstring_view passphrase) noexcept;

    void EnterEditMode();
    void ExitEditMode(bool restore_focus_to_self);
    void SubmitEditSave();
    void ArrangeBodyControls();
    void ScrollBodyWidgetIntoView(Widget* w);
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void PaintBodyContent(const PaintContext& ctx);

    ShellHostContext ctx_{};
    RadioNetworkSnapshot snapshot_{};

    bool is_editing_ = false;
    bool show_password_ = false;
    HotspotBand editing_band_ = HotspotBand::Auto;
    std::vector<HotspotBand> active_band_options_;
    std::wstring validation_error_;

    bool switch_hovered_ = false;
    bool switch_pressed_ = false;
    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
    RectF header_status_rect_{};

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<BodyViewportWidget> body_viewport_;

    // Child controls inside body_viewport_ (clipped to scrollable body area)
    std::shared_ptr<InlineEditBox> ssid_edit_;
    std::shared_ptr<InlineEditBox> password_edit_;
    std::shared_ptr<ButtonControl> toggle_pwd_btn_;
    std::shared_ptr<ButtonControl> edit_btn_;
    std::array<std::shared_ptr<ButtonControl>, kMaxBandButtons> band_btns_{};
    std::shared_ptr<ButtonControl> save_btn_;
    std::shared_ptr<ButtonControl> cancel_btn_;

    SimpleCallback on_back_requested_;
};

} // namespace liteshell::modules
