#pragma once

#include "os/pch.h"
#include "os/services/BluetoothService.h"
#include "os/system/ProcessLauncher.h"
#include "core/bus/IShellModule.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 蓝牙" Sub-View inside Quick Settings (360 x 368 DIP)
// - Header: Back arrow + "蓝牙" title + status text + Refresh scan button + Toggle switch
// - Body: Scrollable paired & discovered Bluetooth devices with category glyph,
//         peripheral battery badge, unpaired click-to-pair, and inline expandable
//         Connect / Disconnect + two-step Unpair confirmation for paired devices
// - Footer: Bottom-right "设备和打印机" classic Control Panel entry
// - Overlay: In-card modal pairing dialog (ConfirmPinMatch / DisplayPin / ProvidePin)
// ============================================================================

class BluetoothSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kFooterHeightDip = 40.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kCollapsedRowHeightDip = 50.0f;
    inline static constexpr float kExpandedRowHeightDip = 88.0f;
    inline static constexpr float kRowGapDip = 4.0f;

    BluetoothSubView();
    ~BluetoothSubView() override;

    void Initialize(const ShellHostContext& ctx);
    void UpdateSnapshot(const BluetoothSnapshot& snapshot);
    void OnSubViewShown();
    void OnSubViewHidden();

    [[nodiscard]] bool HasActivePairingModal() const noexcept {
        return snapshot_.pairing_prompt.IsActive();
    }

    [[nodiscard]] bool IsPairingInteractionLocked() const noexcept {
        return snapshot_.pairing_prompt.IsActive() || snapshot_.pairing_in_progress;
    }

    void SetOnBackRequested(SimpleCallback callback) {
        on_back_requested_ = std::move(callback);
    }
    void SetOnExternalSettingsOpened(SimpleCallback callback) {
        on_external_settings_ = std::move(callback);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnPaintOverlay(const PaintContext& ctx) override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnKeyDown(KeyEvent& event) override;

private:
    enum class InlineActionKind : uint8_t {
        None = 0,
        Primary = 1,
        Unpair = 2,
    };

    struct InlineActionHit {
        size_t row_index = 0;
        InlineActionKind kind = InlineActionKind::None;

        [[nodiscard]] bool operator==(const InlineActionHit&) const noexcept = default;
    };

    class PairingModalOverlayWidget;
    friend class PairingModalOverlayWidget;

    [[nodiscard]] bool CanToggleRadioSwitch() const noexcept;
    [[nodiscard]] bool IsDeviceInteractionBusy() const noexcept;
    [[nodiscard]] RectF GetToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetHeaderStatusRectLocal() const noexcept;
    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept;
    [[nodiscard]] float GetRowHeightForEntry(const BluetoothDeviceEntry& dev) const noexcept;
    [[nodiscard]] float GetTotalListContentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    static void ComputeCardActionRects(
        const RectF& row_rc,
        bool is_en,
        RectF& out_primary_rc,
        RectF& out_unpair_rc) noexcept;
    [[nodiscard]] std::optional<InlineActionHit> HitTestInlineActionButton(PointF local_pt) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestDeviceRow(PointF local_pt) const noexcept;
    [[nodiscard]] static FluentIconGlyph SelectCategoryGlyph(BluetoothDeviceCategory cat) noexcept;
    [[nodiscard]] static FluentIconGlyph SelectPeripheralBatteryGlyph(uint8_t battery_percent) noexcept;

    void SyncRefreshSpinAnimation();
    void StartRefreshSpinRevolution();
    void StopRefreshSpinAnimation();
    void RefreshHoverState(PointF local_pt);
    void ArrangeFooterButton();
    void ArrangePairingModalControls();
    void EnsureExpandedRowVisible();
    void SubmitPairingAccept();
    void SubmitPairingCancel();

    ShellHostContext ctx_{};
    BluetoothSnapshot snapshot_{};

    std::wstring selected_device_id_;
    std::wstring confirming_unpair_id_;
    uint64_t active_modal_request_id_ = 0;

    bool subview_active_ = false;
    bool refresh_spin_active_ = false;
    float refresh_spin_deg_ = 0.0f;
    AnimationHandle refresh_spin_anim_handle_ = kInvalidAnimationHandle;

    std::optional<InlineActionHit> hovered_action_;
    std::optional<InlineActionHit> pressed_action_;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    bool switch_hovered_ = false;
    bool switch_pressed_ = false;
    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<ButtonControl> devices_printers_btn_;

    std::shared_ptr<PairingModalOverlayWidget> pairing_modal_;
    std::shared_ptr<InlineEditBox> pin_edit_;
    std::shared_ptr<ButtonControl> modal_accept_btn_;
    std::shared_ptr<ButtonControl> modal_cancel_btn_;

    SimpleCallback on_back_requested_;
    SimpleCallback on_external_settings_;
};

} // namespace liteshell::modules
