#pragma once

#include "os/pch.h"
#include "os/services/BluetoothService.h"
#include "os/system/ProcessLauncher.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- 蓝牙" Sub-View inside Quick Settings (360 x 368 DIP)
// - Modes: DeviceList, DeviceDetails
// - Header: Back arrow + Mode title + status/discoverable hint + Refresh + Toggle
// - Body: Scrollable paired & discovered Bluetooth devices with category glyph,
//         peripheral battery badge, unpaired click-to-pair, inline expandable
//         Properties / Connect / Disconnect / two-step Unpair, or Device Details
//         click-to-copy property view
// - Footer: Split actions ("蓝牙传文件" / "硬件与设备") or "复制全部" in Details
// - Overlay: In-card modal pairing dialog (ConfirmPinMatch / DisplayPin / ProvidePin)
// ============================================================================

class BluetoothSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    enum class ViewMode : uint8_t {
        DeviceList = 0,
        DeviceDetails = 1,
    };

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kFooterHeightDip = 40.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kCollapsedRowHeightDip = 56.0f;
    inline static constexpr float kExpandedRowHeightDip = 96.0f;
    inline static constexpr float kExpandedMultiBatteryRowHeightDip = 124.0f;
    inline static constexpr float kRowGapDip = 6.0f;
    inline static constexpr float kDetailsHeaderCardHeightDip = 56.0f;
    inline static constexpr float kDetailDividerHeightDip = 10.0f;
    inline static constexpr float kDetailRowHeightDip = 44.0f;
    inline static constexpr float kDetailRowGapDip = 4.0f;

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
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class KbFocusKind : uint8_t {
        None = 0,
        HeaderToggle = 1,
        DeviceRow = 2,
        InlineAction = 3,
        DetailRow = 4,
    };

    enum class InlineActionKind : uint8_t {
        None = 0,
        Primary = 1,
        Unpair = 2,
        Properties = 3,
    };

    struct InlineActionHit {
        size_t row_index = 0;
        InlineActionKind kind = InlineActionKind::None;

        [[nodiscard]] bool operator==(const InlineActionHit&) const noexcept = default;
    };

    struct DetailPropertyRow {
        std::wstring label;
        std::wstring value;
    };

    class PairingModalOverlayWidget;
    friend class PairingModalOverlayWidget;

    [[nodiscard]] bool CanToggleRadioSwitch() const noexcept;
    [[nodiscard]] bool IsDeviceInteractionBusy() const noexcept;
    [[nodiscard]] std::wstring ResolveHeaderStatusText() const;
    [[nodiscard]] const BluetoothDeviceEntry* FindDetailsDevice() const noexcept;
    [[nodiscard]] std::vector<DetailPropertyRow> BuildDeviceDetailRows(
        const BluetoothDeviceEntry& dev) const;
    [[nodiscard]] RectF GetToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetHeaderStatusRectLocal() const noexcept;
    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept;
    [[nodiscard]] float GetRowHeightForEntry(const BluetoothDeviceEntry& dev) const noexcept;
    [[nodiscard]] float GetDetailRowsStartOffsetInContent() const noexcept;
    [[nodiscard]] float GetTotalListContentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    static void ComputeCardActionRects(
        const RectF& row_rc,
        bool is_en,
        bool show_primary_action,
        RectF& out_props_rc,
        RectF& out_primary_rc,
        RectF& out_unpair_rc) noexcept;
    [[nodiscard]] std::optional<InlineActionHit> HitTestInlineActionButton(PointF local_pt) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestDeviceRow(PointF local_pt) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestDetailRow(PointF local_pt) const noexcept;
    [[nodiscard]] static FluentIconGlyph SelectCategoryGlyph(BluetoothDeviceCategory cat) noexcept;
    [[nodiscard]] static FluentIconGlyph SelectPeripheralBatteryGlyph(
        uint8_t battery_percent,
        bool is_charging = false) noexcept;
    [[nodiscard]] static std::wstring_view ResolveCategoryLabel(BluetoothDeviceCategory cat) noexcept;
    [[nodiscard]] static std::wstring_view ResolveConnectedStatusLabel(const BluetoothDeviceEntry& dev) noexcept;
    [[nodiscard]] static std::wstring_view ResolveAudioProfileDetailLabel(const BluetoothDeviceEntry& dev) noexcept;
    [[nodiscard]] static std::wstring ResolveBatteryRoleShortLabel(const BluetoothBatteryReading& reading);
    [[nodiscard]] static std::wstring ResolveBatteryRoleDetailLabel(const BluetoothBatteryReading& reading);
    [[nodiscard]] static std::wstring FormatBatteryValueWithCharging(const BluetoothBatteryReading& reading);
    [[nodiscard]] static std::wstring FormatMultiBatterySummary(
        const std::vector<BluetoothBatteryReading>& batteries);
    [[nodiscard]] static std::wstring_view ResolveTransportModeLabel(const BluetoothDeviceEntry& dev) noexcept;
    [[nodiscard]] static std::wstring FormatBluetoothAddress(uint64_t address);

    void SwitchViewMode(ViewMode mode, bool restore_focus = false);
    void OpenDeviceDetails(const std::wstring& device_id);
    void UpdateModeChrome();
    void ShowPairedDeviceContextMenu(const std::wstring& device_id);
    [[nodiscard]] bool CopyTextToClipboard(std::wstring_view text) const noexcept;
    void CopyAllDeviceDetails();
    void ScheduleCopiedFeedbackReset();
    void ClearCopiedFeedback(bool update_button = true);
    void PaintDeviceDetailsBody(const PaintContext& ctx, const RectF& vp);

    void SyncRefreshSpinAnimation();
    void StartRefreshSpinRevolution();
    void StopRefreshSpinAnimation();
    void RefreshHoverState(PointF local_pt);
    void ArrangeFooterButton();
    void ArrangePairingModalControls();
    void EnsureExpandedRowVisible();
    void ScrollDeviceRowIntoView(size_t idx);
    void ScrollDetailRowIntoView(size_t idx);
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void EnsureValidKbFocus() noexcept;
    void FocusCustomTarget(
        KbFocusKind kind,
        size_t idx = 0,
        InlineActionKind action = InlineActionKind::Properties,
        bool from_kb = true);
    void ExecuteInlineAction(size_t row_index, InlineActionKind kind);
    void SubmitPairingAccept();
    void SubmitPairingCancel();

    ShellHostContext ctx_{};
    BluetoothSnapshot snapshot_{};
    std::shared_ptr<bool> lifetime_token_ = std::make_shared<bool>(true);

    ViewMode view_mode_{ViewMode::DeviceList};
    std::wstring details_device_id_;
    std::wstring selected_device_id_;
    std::wstring confirming_unpair_id_;
    uint64_t active_modal_request_id_ = 0;

    bool subview_active_ = false;
    bool refresh_spin_active_ = false;
    float refresh_spin_deg_ = 0.0f;
    AnimationHandle refresh_spin_anim_handle_ = kInvalidAnimationHandle;

    std::optional<size_t> copied_row_index_;
    bool copied_all_ = false;
    uint64_t copied_until_tick_ms_ = 0;
    AnimationHandle copied_anim_handle_ = kInvalidAnimationHandle;

    std::optional<InlineActionHit> hovered_action_;
    std::optional<InlineActionHit> pressed_action_;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> right_pressed_index_;
    KbFocusKind kb_focus_kind_ = KbFocusKind::None;
    size_t kb_focus_index_ = 0;
    InlineActionKind kb_focus_action_ = InlineActionKind::Properties;
    bool switch_hovered_ = false;
    bool switch_pressed_ = false;
    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<ButtonControl> file_transfer_btn_;
    std::shared_ptr<ButtonControl> hardware_devices_btn_;
    std::shared_ptr<ButtonControl> copy_all_btn_;

    std::shared_ptr<PairingModalOverlayWidget> pairing_modal_;
    std::shared_ptr<InlineEditBox> pin_edit_;
    std::shared_ptr<ButtonControl> modal_accept_btn_;
    std::shared_ptr<ButtonControl> modal_cancel_btn_;

    SimpleCallback on_back_requested_;
    SimpleCallback on_external_settings_;
};

} // namespace liteshell::modules
