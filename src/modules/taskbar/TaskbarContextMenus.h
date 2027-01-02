#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/bus/IShellModule.h"
#include "core/render/SwapChainSurface.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "JumpListReader.h"
#include "WindowTracker.h"

namespace liteshell::modules::taskbar {

class WorkspaceManager;

// ============================================================================
// 3.2.4 TaskbarContextMenus: Four-Area Taskbar Context Menu System
// 1. Start Button Right-Click / Win+X Super Menu (3 groups + Power/Session)
// 2. App Icon Right-Click Menu (Strictly distinguishes Running vs Not-Running)
// 3. Taskbar Blank Area Right-Click Menu (Task Manager + 3-State Mutual Exclusion)
// ============================================================================

class TaskbarContextMenus : public os::Win32Window {
public:
    using VisibilityModeChangedCallback =
        std::function<void(events::TaskbarVisibilityMode new_mode)>;
    using VisibilityChangedCallback = std::function<void(bool visible)>;
    using HoverStateChangedCallback = std::function<void(bool hovered)>;
    using StartAnchorProviderCallback = std::function<RectI(HMONITOR* out_monitor)>;

    inline static constexpr float kMenuWidthWinXDip = 156.0f;
    inline static constexpr float kMenuWidthSubmenuDip = 96.0f;
    inline static constexpr float kMenuWidthAppDip = 160.0f;
    inline static constexpr float kMenuWidthBlankDip = 96.0f;
    inline static constexpr float kItemHeightDip = 32.0f;
    inline static constexpr float kHeaderHeightDip = 24.0f;
    inline static constexpr float kSeparatorHeightDip = 9.0f;
    inline static constexpr float kOuterPaddingDip = 6.0f;
    inline static constexpr float kItemCornerRadiusDip = 5.0f;
    inline static constexpr float kFlyoutGapFromTaskbarDip = 8.0f;

    TaskbarContextMenus();
    ~TaskbarContextMenus() noexcept override;

    bool Initialize(
        const ShellHostContext& ctx,
        WindowTracker* window_tracker);

    void Shutdown() noexcept;

    // 1. Start Button Right-Click / Win+X Super Menu
    void ShowStartWinXMenu(
        const RectI& start_button_screen_rect,
        PointI screen_pt,
        HMONITOR monitor,
        bool toggle_if_open = false);

    // 2. Application Icon Right-Click Menu
    void ShowAppGroupMenu(
        const TaskbarAppGroup& group,
        const RectI& button_screen_rect,
        PointI screen_pt,
        HMONITOR monitor);

    enum class StatusAreaMenuTarget : uint8_t {
        Network = 0,
        Volume,
        Battery,
        Clock,
        Dnd,
        Ime,
        PrivacyLocation,
        PrivacyMicrophone,
        PrivacyCamera,
    };

    // 3. Taskbar Blank Area Right-Click Menu
    void ShowBlankAreaMenu(
        PointI screen_pt,
        HMONITOR monitor,
        events::TaskbarVisibilityMode current_mode);

    // 4. Status Area Right-Click Menu (Network / Volume / Battery / Clock)
    void ShowStatusAreaMenu(
        StatusAreaMenuTarget target,
        const RectI& anchor_screen_rect,
        PointI screen_pt,
        HMONITOR monitor);

    void DismissMenu() noexcept;
    [[nodiscard]] bool IsMenuOpen() const noexcept { return is_open_ && IsVisible(); }
    [[nodiscard]] HMONITOR GetActiveMonitor() const noexcept { return active_monitor_; }

    // Pure helper implementing the 3-state mutually exclusive checkbox logic
    [[nodiscard]] static constexpr events::TaskbarVisibilityMode ComputeNextVisibilityMode(
        events::TaskbarVisibilityMode current_mode,
        events::TaskbarVisibilityMode clicked_toggle) noexcept {
        if (clicked_toggle == events::TaskbarVisibilityMode::AutoHide) {
            return (current_mode == events::TaskbarVisibilityMode::AutoHide)
                       ? events::TaskbarVisibilityMode::AlwaysVisible
                       : events::TaskbarVisibilityMode::AutoHide;
        }
        if (clicked_toggle == events::TaskbarVisibilityMode::HalfHidden) {
            return (current_mode == events::TaskbarVisibilityMode::HalfHidden)
                       ? events::TaskbarVisibilityMode::AlwaysVisible
                       : events::TaskbarVisibilityMode::HalfHidden;
        }
        return events::TaskbarVisibilityMode::AlwaysVisible;
    }

    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();

    void SetVisibilityModeChangedCallback(VisibilityModeChangedCallback cb) {
        vis_mode_changed_cb_ = std::move(cb);
    }
    void SetVisibilityChangedCallback(VisibilityChangedCallback cb) {
        visibility_changed_cb_ = std::move(cb);
    }
    void SetHoverStateChangedCallback(HoverStateChangedCallback cb) {
        hover_changed_cb_ = std::move(cb);
    }
    void SetStartAnchorProviderCallback(StartAnchorProviderCallback cb) {
        start_anchor_provider_cb_ = std::move(cb);
    }
    void SetWorkspaceManager(WorkspaceManager* workspace_manager) noexcept {
        workspace_manager_ = workspace_manager;
    }

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    enum class ActiveMenuKind : uint8_t {
        None = 0,
        WinXMenu,
        AppGroupMenu,
        BlankAreaMenu,
        StatusAreaMenu,
    };

    struct MenuItemEntry {
        bool is_separator = false;
        bool is_header = false;
        std::wstring label;
        std::wstring shortcut_hint;
        wchar_t mnemonic_key = 0; // Uppercase ASCII 'A'..'Z' mnemonic for Win+X keyboard dispatch
        core::FluentIconGlyph icon = core::FluentIconGlyph::Document;
        bool has_icon = false;
        Microsoft::WRL::ComPtr<ID2D1Bitmap1> bitmap_icon;
        bool is_checked = false;
        bool is_danger = false;
        RectF item_rect_dip{};
        std::function<void()> on_invoke;
        std::vector<MenuItemEntry> submenu_items;

        [[nodiscard]] bool IsNonInteractive() const noexcept {
            return is_separator || is_header;
        }
    };

    class MenuListWidget;
    class SubmenuPopupWindow;

    bool EnsureWindowAndSurface();
    bool EnsureSubmenuWindow();
    void OpenSubmenuForIndex(size_t parent_index, bool select_first_item = false);
    void CloseSubmenu() noexcept;
    bool HandleKeyDown(WPARAM vk);
    [[nodiscard]] bool IsScreenPointInOpenSubmenuKeepAliveRegion(PointI screen_pt) const noexcept;
    void ReconcileSubmenuWithCursorScreenPoint(PointI screen_pt);
    void NotifyCombinedHoverState();
    void InstallThreadInputHooks() noexcept;
    void RemoveThreadInputHooks() noexcept;
    static LRESULT CALLBACK ThreadKeyboardHookProc(int code, WPARAM wparam, LPARAM lparam) noexcept;
    static LRESULT CALLBACK ThreadMouseHookProc(int code, WPARAM wparam, LPARAM lparam) noexcept;

    void OpenMenuInternal(
        ActiveMenuKind kind,
        float menu_width_dip,
        PointI anchor_pt,
        const RectI& anchor_rect,
        HMONITOR monitor);
    void LayoutItemsAndPositionWindow(
        float menu_width_dip,
        PointI anchor_pt,
        const RectI& anchor_rect,
        HMONITOR monitor);
    void PaintMenuFrame();
    [[nodiscard]] bool IsRootScrollable() const noexcept {
        return max_scroll_y_dip_ > 0.5f && list_widget_ != nullptr;
    }
    void HandleRootWheelInput(int16_t raw_delta);
    void EnsureRootItemVisible(size_t index) noexcept;

    [[nodiscard]] std::wstring ResolveGroupAppDisplayName(const TaskbarAppGroup& group) const;
    [[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ResolveGroupAppIconBitmap(
        const TaskbarAppGroup& group,
        uint32_t icon_px);
    [[nodiscard]] Microsoft::WRL::ComPtr<ID2D1Bitmap1> ResolveJumpListIconBitmap(
        const JumpListEntry& entry,
        uint32_t icon_px);
    static void InvokeJumpListEntry(const JumpListEntry& entry, HMONITOR target_monitor);

    // Action executors
    void LaunchPreferredTerminal(bool as_admin, HMONITOR target_monitor = nullptr);
    void LaunchGroupInstance(const TaskbarAppGroup& group, bool as_admin);
    void OpenGroupFileLocation(const TaskbarAppGroup& group);
    void TogglePinGroupToStartMenu(const TaskbarAppGroup& group);
    void TogglePinGroupToTaskbar(const TaskbarAppGroup& group);
    static void CloseAllGroupWindowsGracefully(const TaskbarAppGroup& group) noexcept;
    static void ForceTerminateGroupProcesses(const TaskbarAppGroup& group) noexcept;

    ShellHostContext ctx_{};
    WindowTracker* window_tracker_ = nullptr;
    WorkspaceManager* workspace_manager_ = nullptr;

    bool is_open_ = false;
    bool backdrop_active_ = false;
    bool is_mouse_inside_ = false;
    bool is_submenu_hovered_ = false;
    bool outside_watch_mouse_was_down_ = false;
    ActiveMenuKind active_kind_ = ActiveMenuKind::None;
    HMONITOR active_monitor_ = nullptr;
    RectI active_anchor_rect_{};
    RectI target_bounds_px_{};

    std::vector<MenuItemEntry> items_;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> open_submenu_parent_index_;
    float scroll_y_dip_ = 0.0f;
    float max_scroll_y_dip_ = 0.0f;
    ui::SmoothScrollController smooth_scroll_;
    PointI last_observed_cursor_pt_{-32000, -32000};
    std::unique_ptr<SubmenuPopupWindow> submenu_window_;

    core::SwapChainSurface surface_;
    ui::WidgetHost widget_host_;
    std::shared_ptr<MenuListWidget> list_widget_;

    EventBus::ScopedSubscription dismiss_all_sub_;
    EventBus::ScopedSubscription toggle_flyout_sub_;

    VisibilityModeChangedCallback vis_mode_changed_cb_;
    VisibilityChangedCallback visibility_changed_cb_;
    HoverStateChangedCallback hover_changed_cb_;
    StartAnchorProviderCallback start_anchor_provider_cb_;
};

} // namespace liteshell::modules::taskbar
