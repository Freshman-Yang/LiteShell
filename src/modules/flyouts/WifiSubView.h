#pragma once

#include "os/pch.h"
#include "os/services/RadioNetworkService.h"
#include "os/system/ProcessLauncher.h"
#include "core/bus/IShellModule.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

// ============================================================================
// Inline "<- WLAN" Sub-View inside Quick Settings
// - Header: Back arrow + "WLAN" title + Refresh scan button + Radio toggle switch
// - Body: Scrollable Wi-Fi network list with signal bars, lock badge, "已连接"
//         subtitle, and inline password prompt (InlineEditBox) + Connect/Disconnect
// - Footer: "更多 WLAN 设置" link
// ============================================================================

class WifiSubView : public Widget {
public:
    using SimpleCallback = std::function<void()>;

    inline static constexpr float kHeaderHeightDip = 48.0f;
    inline static constexpr float kFooterHeightDip = 40.0f;
    inline static constexpr float kHorizontalPaddingDip = 16.0f;
    inline static constexpr float kCollapsedRowHeightDip = 48.0f;
    inline static constexpr float kExpandedSimpleHeightDip = 88.0f;
    inline static constexpr float kExpandedPasswordHeightDip = 126.0f;
    inline static constexpr float kExpandedPasswordAutoHeightDip = 150.0f;
    inline static constexpr float kErrorRowHeightDip = 20.0f;
    inline static constexpr float kRowGapDip = 4.0f;

    WifiSubView();
    ~WifiSubView() override = default;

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

private:
    [[nodiscard]] RectF GetToggleSwitchRectLocal() const noexcept;
    [[nodiscard]] RectF GetListViewportRectLocal() const noexcept;
    [[nodiscard]] RectF GetScrollbarTrackRectLocal() const noexcept;
    [[nodiscard]] bool NeedsPasswordInputForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] std::wstring GetErrorMessageForEntry(const WifiNetworkEntry& entry) const;
    [[nodiscard]] bool ShouldShowAutoConnectForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] std::optional<RectF> GetAutoConnectCheckboxRectForRow(
        const WifiNetworkEntry& entry,
        const RectF& row_rc) const noexcept;
    [[nodiscard]] std::optional<RectF> GetActiveAutoConnectCheckboxRectLocal() const noexcept;
    [[nodiscard]] float GetRowHeightForEntry(const WifiNetworkEntry& entry) const noexcept;
    [[nodiscard]] RectF GetNetworkRowRectLocal(size_t index) const noexcept;
    [[nodiscard]] float GetTotalListContentHeight() const noexcept;
    [[nodiscard]] float GetMaxScrollY() const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestNetworkRow(PointF local_pt) const noexcept;
    void EnsureSelectedRowVisible() noexcept;
    void CollapseSelection();
    void ArrangeInlineControls();
    void SubmitConnectForSelected();
    void ShowForgetContextMenu(const std::wstring& ssid);

    ShellHostContext ctx_{};
    RadioNetworkSnapshot snapshot_{};
    std::shared_ptr<bool> lifetime_token_ = std::make_shared<bool>(true);

    std::wstring selected_ssid_;
    std::wstring local_error_ssid_;
    std::wstring local_error_message_;
    bool needs_password_input_ = false;
    bool auto_connect_checked_ = true;
    bool auto_connect_hovered_ = false;
    bool auto_connect_pressed_ = false;
    bool hide_auto_connect_for_selection_ = false;
    bool was_selected_connecting_ = false;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> right_pressed_index_;
    bool switch_hovered_ = false;
    bool switch_pressed_ = false;
    float scroll_offset_y_ = 0.0f;
    ui::InlineVerticalScrollbar scrollbar_;

    std::shared_ptr<ButtonControl> back_btn_;
    std::shared_ptr<ButtonControl> refresh_btn_;
    std::shared_ptr<InlineEditBox> password_edit_;
    std::shared_ptr<ButtonControl> primary_action_btn_;
    std::shared_ptr<ButtonControl> cancel_btn_;
    std::shared_ptr<ButtonControl> more_settings_btn_;

    SimpleCallback on_back_requested_;
    SimpleCallback on_external_settings_;
};

} // namespace liteshell::modules
