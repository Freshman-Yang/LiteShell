#pragma once

#include "os/pch.h"
#include "os/system/PowerAndSession.h"
#include "core/async/ThreadPool.h"
#include "core/bus/EventBus.h"
#include "core/render/TextureResourcePool.h"
#include "ui/Widget.h"

namespace liteshell::modules {

// ============================================================================
// Phase 5 StartBottomBarView:
// - Left: User Profile Pill Button (circular user avatar / initial badge + display name)
//         -> User Menu (锁定, 注销, 切换用户, 账户设置 ms-settings:yourinfo)
// - Bottom-Right:
//   电源/关机 (Power Button -> Power Menu: 睡眠, 休眠, 关机, 重启)
// ============================================================================

enum class BottomBarFocusStop : uint8_t {
    UserCard = 0,
    PowerButton = 1,
};

enum class AccountMenuAction : uint8_t {
    Lock = 1,
    SignOut = 2,
    SwitchUser = 3,
    DisconnectRemote = 4,
    AccountSettings = 5,
};

enum class PowerMenuAction : uint8_t {
    Sleep = 1,
    Hibernate = 2,
    Shutdown = 3,
    Restart = 4,
    UpdateAndShutdown = 5,
    UpdateAndRestart = 6,
};

class StartBottomBarView : public ui::Widget {
public:
    using OpenMenuCallback =
        std::function<void(BottomBarFocusStop source_stop, const RectI& anchor_screen_rect)>;
    using DismissStartMenuCallback = std::function<void()>;
    using TabNavigationCallback = std::function<void(bool forward)>;
    using QuickFolderCallback =
        std::function<void(BottomBarFocusStop stop, const std::wstring& resolved_folder_path)>;
    using AccountActionCallback = std::function<void(AccountMenuAction action)>;
    using PowerActionCallback = std::function<void(PowerMenuAction action, bool shift_pressed)>;

    inline static constexpr float kPreferredHeightDip = 64.0f;
    inline static constexpr float kHorizontalPaddingDip = 32.0f;
    inline static constexpr float kAvatarDiameterDip = 32.0f;
    inline static constexpr float kRightIconButtonSizeDip = 36.0f;

    StartBottomBarView();
    ~StartBottomBarView() override = default;

    void BindServices(
        core::ThreadPool* thread_pool,
        core::TextureResourcePool* texture_pool,
        core::EventBus* event_bus);

    // Queries current user display name, SID, and decodes circular avatar asynchronously on demand.
    void RefreshUserProfileAsync();

    [[nodiscard]] const os::UserProfileInfo& GetUserProfile() const noexcept { return user_profile_; }
    void SetPaintTopDivider(bool paint_divider) noexcept { paint_top_divider_ = paint_divider; }
    void SetUserDisplayOptions(bool hide_avatar, bool hide_name);
    [[nodiscard]] bool IsUserAvatarHidden() const noexcept { return hide_user_avatar_; }
    [[nodiscard]] bool IsUserNameHidden() const noexcept { return hide_user_name_; }
    void SetPendingUpdateReboot(bool pending) noexcept {
        if (pending_update_reboot_ != pending) {
            pending_update_reboot_ = pending;
            Invalidate();
        }
    }
    [[nodiscard]] bool IsPendingUpdateReboot() const noexcept { return pending_update_reboot_; }

    // Extracts 1-character uppercase avatar initial for fallback circular badge.
    [[nodiscard]] static std::wstring ExtractUserInitial(std::wstring_view display_name);

    // Resolves physical or virtual target folder for quick-access buttons.
    [[nodiscard]] static std::wstring ResolveQuickAccessFolderTarget(BottomBarFocusStop stop);

    // Focus stop management for Tab / Shift+Tab / Arrow cycling
    void FocusStop(BottomBarFocusStop stop);
    [[nodiscard]] BottomBarFocusStop GetFocusedStop() const noexcept { return focused_stop_; }

    void SetActiveMenuStop(std::optional<BottomBarFocusStop> stop) noexcept {
        if (active_menu_stop_ != stop) {
            active_menu_stop_ = stop;
            Invalidate();
        }
    }
    void ClearActiveMenuStopIf(BottomBarFocusStop stop) noexcept {
        if (active_menu_stop_ == stop) {
            active_menu_stop_.reset();
            Invalidate();
        }
    }

    // Executes Account, Power, or Quick-Folder actions
    void ExecuteAccountAction(AccountMenuAction action);
    void ExecutePowerAction(PowerMenuAction action, bool shift_pressed);
    void TriggerQuickFolderButton(BottomBarFocusStop stop);

    // Callbacks
    void SetOnRequestOpenMenu(OpenMenuCallback callback) { on_open_menu_ = std::move(callback); }
    void SetOnRequestDismissStartMenu(DismissStartMenuCallback callback) {
        on_dismiss_start_menu_ = std::move(callback);
    }
    void SetOnTabNavigateOut(TabNavigationCallback callback) {
        on_tab_navigate_out_ = std::move(callback);
    }
    void SetOnQuickFolderInvoked(QuickFolderCallback callback) {
        on_quick_folder_invoked_ = std::move(callback);
    }
    void SetOnAccountActionOverride(AccountActionCallback callback) {
        on_account_action_override_ = std::move(callback);
    }
    void SetOnPowerActionOverride(PowerActionCallback callback) {
        on_power_action_override_ = std::move(callback);
    }

    // Geometry queries in local DIP & screen physical coordinates
    [[nodiscard]] RectF GetStopRectLocal(BottomBarFocusStop stop) const noexcept;
    [[nodiscard]] RectF GetUserCardRectLocal() const noexcept;
    [[nodiscard]] RectF GetPowerButtonRectLocal() const noexcept;
    [[nodiscard]] RectI GetStopScreenRect(BottomBarFocusStop stop) const noexcept;
    [[nodiscard]] PointI GetStopTopLeftScreenPoint(BottomBarFocusStop stop) const noexcept;

    [[nodiscard]] std::optional<BottomBarFocusStop> HitTestStopAt(PointF local_pos_dip) const noexcept {
        return HitTestStop(local_pos_dip);
    }

    // Static helper: crops an arbitrary CPU bitmap into an anti-aliased circular bitmap.
    [[nodiscard]] static core::CpuBitmapData CropBitmapToAntialiasedCircle(
        const core::CpuBitmapData& src,
        uint32_t target_diameter_px);

    // Widget overrides
    SizeF Measure(const SizeF& available_size_dip) override;
    [[nodiscard]] std::wstring GetTooltipTextAt(PointF local_pos_dip) const override;
    void OnPaint(const PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    [[nodiscard]] std::optional<BottomBarFocusStop> HitTestStop(PointF local_pos_dip) const noexcept;
    void ActivateStop(BottomBarFocusStop stop);

    core::ThreadPool* thread_pool_ = nullptr;
    core::TextureResourcePool* texture_pool_ = nullptr;
    core::EventBus* event_bus_ = nullptr;

    os::UserProfileInfo user_profile_{};
    uint64_t avatar_texture_key_ = 0;
    uint32_t avatar_loaded_px_ = 0;
    std::atomic<bool> profile_query_in_flight_{false};
    bool profile_loaded_once_ = false;
    bool paint_top_divider_ = false;
    bool hide_user_avatar_ = false;
    bool hide_user_name_ = false;
    bool pending_update_reboot_ = false;

    mutable std::wstring cached_measured_name_;
    mutable uint32_t cached_measured_dpi_ = 0;
    mutable uint64_t cached_measured_typography_gen_ = 0;
    mutable float cached_name_width_dip_ = -1.0f;

    BottomBarFocusStop focused_stop_ = BottomBarFocusStop::UserCard;
    bool show_keyboard_focus_ring_ = false;
    std::optional<BottomBarFocusStop> hovered_stop_;
    std::optional<BottomBarFocusStop> pressed_stop_;
    std::optional<BottomBarFocusStop> active_menu_stop_;
    std::optional<ui::MouseButton> pressed_button_;

    OpenMenuCallback on_open_menu_;
    DismissStartMenuCallback on_dismiss_start_menu_;
    TabNavigationCallback on_tab_navigate_out_;
    QuickFolderCallback on_quick_folder_invoked_;
    AccountActionCallback on_account_action_override_;
    PowerActionCallback on_power_action_override_;
};

} // namespace liteshell::modules
