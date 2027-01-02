#pragma once

#include "os/pch.h"
#include "os/services/RadioNetworkService.h"
#include "os/system/ProcessLauncher.h"
#include "core/bus/IShellModule.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- WLAN" Sub-View inside Quick Settings
// - Modes: NetworkList, KnownNetworks, ConnectionDetails
// - Header: Back arrow + Mode title + Refresh button + Radio toggle switch
// - Body: Scrollable Wi-Fi network list (PSK / Enterprise 802.1X / Hidden /
//         Captive Portal), Known Networks manager, or Connection Properties
// - Footer: Mode-aware actions ("已知网络" / "更多设置" / "复制全部")
// ============================================================================

class WifiSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    enum class ViewMode : uint8_t {
        NetworkList = 0,
        KnownNetworks,
        ConnectionDetails,
    };

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kFooterHeightDip = 40.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kCollapsedRowHeightDip = 56.0f;
    inline static constexpr float kExpandedSimpleHeightDip = 96.0f;
    inline static constexpr float kExpandedPasswordHeightDip = 134.0f;
    inline static constexpr float kExpandedPasswordAutoHeightDip = 158.0f;
    inline static constexpr float kExpandedEnterpriseHeightDip = 166.0f;
    inline static constexpr float kExpandedEnterpriseAutoHeightDip = 192.0f;
    inline static constexpr float kErrorRowHeightDip = 20.0f;
    inline static constexpr float kLocationBannerHeightDip = 32.0f;
    inline static constexpr float kRowGapDip = 6.0f;
    inline static constexpr float kDetailsHeaderCardHeightDip = 56.0f;
    inline static constexpr float kDetailSettingRowHeightDip = 54.0f;
    inline static constexpr float kDetailSettingsSeparatorHeightDip = 12.0f;
    inline static constexpr float kDetailRowHeightDip = 44.0f;
    inline static constexpr float kDetailRowGapDip = 4.0f;

    WifiSubView();
    ~WifiSubView() override;

    void Initialize(const ShellHostContext& ctx);
    void UpdateSnapshot(const RadioNetworkSnapshot& snapshot);
    void OnSubViewShown();

    void SetOnBackRequested(SimpleCallback callback) {
        on_back_requested_ = std::move(callback);
    }
    void SetOnExternalSettingsOpened(SimpleCallback callback) {
        on_external_settings_ = std::move(callback);
    }

    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;

private:
    enum class KbFocusKind : uint8_t {
        None = 0,
        HeaderToggle = 1,
        NetworkRow = 2,
        HiddenSecurityPill = 3,
        AutoConnectCheckbox = 4,
        KnownRow = 5,
        DetailCategory = 6,
        DetailMetered = 7,
        DetailRow = 8,
    };

    struct DetailPropertyRow {
        std::wstring label;
        std::wstring value;
    };

    [[nodiscard]] RectF GetToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept;
    [[nodiscard]] bool HasHiddenNetworkRow() const noexcept;
    [[nodiscard]] bool ShowLocationPermissionBanner() const noexcept;
    [[nodiscard]] float GetLocationBannerOffset() const noexcept;
    [[nodiscard]] size_t GetNetworkListRowCount() const noexcept;
    [[nodiscard]] bool NeedsPasswordInputForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] bool NeedsEnterpriseCredentialsForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] std::wstring GetErrorMessageForEntry(const WifiNetworkEntry& entry) const;
    [[nodiscard]] std::wstring GetHiddenRowErrorMessage() const;
    [[nodiscard]] bool ShouldShowAutoConnectForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] std::optional<RectF> GetAutoConnectCheckboxRectForRow(
        const WifiNetworkEntry& entry,
        const RectF& row_rc) const noexcept;
    [[nodiscard]] RectF GetHiddenSecurityPillRectForRow(const RectF& row_rc) const noexcept;
    [[nodiscard]] RectF GetHiddenAutoConnectCheckboxRectForRow(const RectF& row_rc) const noexcept;
    [[nodiscard]] std::optional<RectF> GetActiveAutoConnectCheckboxRectLocal() const noexcept;
    [[nodiscard]] std::optional<RectF> GetActiveHiddenSecurityPillRectLocal() const noexcept;
    [[nodiscard]] float GetHiddenRowHeight() const noexcept;
    [[nodiscard]] float GetRowHeightForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] RectF GetNetworkRowRectLocal(size_t index) const noexcept;
    [[nodiscard]] float GetKnownProfileRowHeight(const SavedWifiProfileEntry& entry) const noexcept;
    [[nodiscard]] RectF GetKnownProfileRowRectLocal(size_t index) const noexcept;
    [[nodiscard]] std::optional<RectF> GetKnownAutoConnectCheckboxRectForRow(
        const SavedWifiProfileEntry& entry,
        const RectF& row_rc) const noexcept;
    [[nodiscard]] std::vector<DetailPropertyRow> BuildConnectionDetailRows() const;
    [[nodiscard]] float GetDetailRowsStartOffsetInContent() const noexcept;
    [[nodiscard]] std::optional<RectF> GetDetailCategoryButtonRectLocal() const noexcept;
    [[nodiscard]] std::optional<RectF> GetDetailMeteredRowRectLocal() const noexcept;
    [[nodiscard]] std::optional<RectF> GetDetailMeteredSwitchRectLocal() const noexcept;
    [[nodiscard]] float GetTotalListContentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestNetworkRow(PointF local_pt) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestKnownProfileRow(PointF local_pt) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestDetailRow(PointF local_pt) const noexcept;

    void SwitchViewMode(ViewMode mode, bool restore_focus = false);
    void OpenConnectionDetails();
    void UpdateModeChrome();
    void ArrangeHeaderAndFooter();
    void HideAllInlineControls();
    void EnsureSelectedRowVisible() noexcept;
    [[nodiscard]] bool IsKbFocusRingVisible() const noexcept;
    void EnsureValidKbFocus() noexcept;
    void ScrollNetworkRowIntoView(size_t idx);
    void ScrollKnownRowIntoView(size_t idx);
    void ScrollDetailRowIntoView(size_t idx);
    void ScrollRectIntoView(const RectF& rc);
    void FocusCustomTarget(KbFocusKind kind, size_t idx = 0, bool from_kb = true);
    void CollapseSelection();
    void ArrangeInlineControls();
    void SubmitConnectForSelected();
    void SubmitHiddenNetworkConnect();
    void HandlePrimaryActionClicked();
    void ShowNetworkContextMenu(const std::wstring& profile_or_ssid, bool include_properties);
    [[nodiscard]] bool CopyTextToClipboard(std::wstring_view text) const noexcept;
    void CopyAllConnectionDetails();
    void ScheduleCopiedFeedbackReset();
    void ClearCopiedFeedback(bool update_button = true);
    void PaintAutoConnectCheckbox(
        const PaintContext& ctx,
        const RectF& cb_rc,
        bool checked,
        bool hovered,
        bool pressed,
        bool disabled,
        float opacity) const;
    void PaintNetworkListBody(const PaintContext& ctx, const RectF& vp);
    void PaintKnownNetworksBody(const PaintContext& ctx, const RectF& vp);
    void PaintConnectionDetailsBody(const PaintContext& ctx, const RectF& vp);

    ShellHostContext ctx_{};
    RadioNetworkSnapshot snapshot_{};
    std::shared_ptr<bool> lifetime_token_ = std::make_shared<bool>(true);

    ViewMode view_mode_ = ViewMode::NetworkList;
    std::wstring selected_ssid_;
    std::wstring selected_known_profile_;
    bool hidden_row_selected_ = false;
    HiddenWifiSecurity hidden_security_ = HiddenWifiSecurity::Wpa2Personal;
    std::wstring hidden_connecting_ssid_;
    std::wstring local_error_ssid_;
    std::wstring local_error_message_;
    bool needs_password_input_ = false;
    bool auto_connect_checked_ = true;
    bool auto_connect_hovered_ = false;
    bool auto_connect_pressed_ = false;
    bool security_pill_hovered_ = false;
    bool security_pill_pressed_ = false;
    bool detail_category_hovered_ = false;
    bool detail_category_pressed_ = false;
    bool detail_metered_hovered_ = false;
    bool detail_metered_pressed_ = false;
    bool hide_auto_connect_for_selection_ = false;
    bool was_selected_connecting_ = false;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> right_pressed_index_;
    KbFocusKind kb_focus_kind_ = KbFocusKind::None;
    size_t kb_focus_index_ = 0;
    bool switch_hovered_ = false;
    bool switch_pressed_ = false;
    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;

    std::optional<size_t> copied_detail_index_;
    bool copied_all_ = false;
    uint64_t copied_until_tick_ms_ = 0;
    AnimationHandle copied_anim_handle_ = kInvalidAnimationHandle;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<InlineEditBox> secondary_edit_;
    std::shared_ptr<InlineEditBox> password_edit_;
    std::shared_ptr<ButtonControl> primary_action_btn_;
    std::shared_ptr<ButtonControl> cancel_btn_;
    std::shared_ptr<ButtonControl> portal_btn_;
    std::shared_ptr<ButtonControl> details_btn_;
    std::shared_ptr<ButtonControl> known_networks_btn_;
    std::shared_ptr<ButtonControl> more_settings_btn_;
    std::shared_ptr<ButtonControl> copy_all_btn_;

    SimpleCallback on_back_requested_;
    SimpleCallback on_external_settings_;
};

} // namespace liteshell::modules
