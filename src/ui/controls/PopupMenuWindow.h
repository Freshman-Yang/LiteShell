#pragma once

#include "os/pch.h"
#include "os/window/Win32Window.h"
#include "core/bus/EventBus.h"
#include "core/config/ThemeManager.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/TextureResourcePool.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// Shared D2D Frosted-Glass Popup Menu Component (Task 4.2)
// Supports icons (Segoe Fluent Icons + D2D bitmaps), shortcut hints, checkmarks,
// radio dots, disabled items, danger actions, cascading submenus, scrolling,
// keyboard navigation (Up/Down/Left/Right/Home/End/Enter/Esc), and non-blocking
// invocation without Win32 GDI HMENU / TrackPopupMenuEx.
// ============================================================================

enum class PopupMenuAlignHorizontal : uint8_t {
    LeftAlign = 0,
    CenterAlign = 1,
    RightAlign = 2,
};

enum class PopupMenuAlignVertical : uint8_t {
    TopAlign = 0,
    BottomAlign = 1,
};

struct PopupMenuServices {
    core::RenderEngine* render_engine = nullptr;
    core::BrushAndFontCache* brush_cache = nullptr;
    core::TextureResourcePool* texture_pool = nullptr;
    core::ThemeManager* theme_manager = nullptr;
    core::EventBus* event_bus = nullptr;
};

struct PopupMenuPlacement {
    PointI anchor_pt{0, 0};
    RectI exclude_rect{};
    std::vector<RectI> sibling_passthrough_rects;
    HMONITOR monitor = nullptr;
    PopupMenuAlignHorizontal h_align = PopupMenuAlignHorizontal::LeftAlign;
    PopupMenuAlignVertical v_align = PopupMenuAlignVertical::TopAlign;
    float min_width_dip = 204.0f;
    float max_width_dip = 340.0f;
    bool dismiss_other_flyouts = true;
    bool toggle_on_right_click = false;
};

struct PopupMenuItem {
    std::wstring label;
    std::wstring shortcut_hint;
    core::FluentIconGlyph icon = core::FluentIconGlyph::None;
    std::optional<core::ThemeBrushRole> icon_badge_role;
    ID2D1Bitmap1* bitmap_icon = nullptr;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> owned_bitmap_icon;
    bool is_separator = false;
    bool is_checked = false;
    bool is_radio_check = false;
    bool is_enabled = true;
    bool is_danger = false;
    bool is_default = false;
    std::vector<PopupMenuItem> submenu_items;
    std::function<std::vector<PopupMenuItem>()> submenu_builder;
    std::function<void()> on_invoke;

    [[nodiscard]] bool HasSubmenu() const noexcept {
        return !submenu_items.empty() || static_cast<bool>(submenu_builder);
    }

    [[nodiscard]] static PopupMenuItem Separator() {
        PopupMenuItem item{};
        item.is_separator = true;
        return item;
    }
};

class PopupMenuWindow : public os::Win32Window {
public:
    using ClosedCallback = std::function<void()>;

    inline static constexpr float kItemHeightDip = 32.0f;
    inline static constexpr float kSeparatorHeightDip = 8.0f;
    inline static constexpr float kOuterPaddingDip = 5.0f;
    inline static constexpr float kItemHorzMarginDip = 5.0f;
    inline static constexpr float kItemCornerRadiusDip = 5.0f;
    inline static constexpr float kWindowCornerRadiusDip = 8.0f;
    inline static constexpr float kSubmenuOverlapGapDip = 4.0f;

    PopupMenuWindow();
    ~PopupMenuWindow() noexcept override;

    PopupMenuWindow(const PopupMenuWindow&) = delete;
    PopupMenuWindow& operator=(const PopupMenuWindow&) = delete;

    // Process-wide shared D2D popup menu instance (lazy surface creation on first right-click).
    [[nodiscard]] static PopupMenuWindow& Shared();
    [[nodiscard]] static bool IsSharedMenuOpenForOwner(HWND owner_hwnd) noexcept;
    [[nodiscard]] static uint64_t GetSharedDismissInfoForOwner(
        HWND owner_hwnd,
        PointI& out_cursor_screen_pt) noexcept;
    static void InitializeShared(const PopupMenuServices& services);
    static void ShutdownShared() noexcept;

    bool Initialize(const PopupMenuServices& services);
    void BindServicesFromHostIfUnset(WidgetHost* host) noexcept;
    void Shutdown() noexcept;

    // Non-blocking popup display at screen point or custom placement.
    bool ShowAtScreenPoint(
        HWND owner_hwnd,
        PointI screen_pt,
        std::vector<PopupMenuItem> items,
        ClosedCallback on_closed = nullptr);

    bool ShowWithPlacement(
        HWND owner_hwnd,
        const PopupMenuPlacement& placement,
        std::vector<PopupMenuItem> items,
        ClosedCallback on_closed = nullptr);

    void Dismiss() noexcept;
    void DismissIfOwnedBy(HWND owner_hwnd) noexcept;

    [[nodiscard]] bool IsMenuOpen() const noexcept { return is_open_ && IsVisible(); }
    [[nodiscard]] HWND GetOwnerMenuHwnd() const noexcept { return owner_hwnd_; }
    bool HandleKeyboardNavigation(uint32_t vk);
    bool HandleKeyboardInput(uint32_t vk, bool ctrl, bool alt, bool shift, bool is_repeat);
    bool HandleOwnerWindowKeyboardMessage(UINT msg, WPARAM wparam, LPARAM lparam);

    // Checks whether a screen point lies within the connected keep-alive region of an open submenu:
    // the triggering parent item row, the child submenu window, or the facing transition bridge gap.
    [[nodiscard]] static bool IsScreenPointInSubmenuConnectedRegion(
        const RectI& parent_window_bounds,
        const RectI& parent_item_screen_rect,
        const RectI& child_submenu_bounds,
        PointI screen_pt) noexcept;

    void ApplyThemeAndMaterial();
    void OnDeviceLostRecovered();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;
    void OnPaint() override;

private:
    struct LayoutItemSlot {
        PopupMenuItem data;
        RectF logical_rect_dip{}; // Relative to content origin before scroll_offset_y_dip_
    };

    class MenuCanvasWidget;

    explicit PopupMenuWindow(PopupMenuWindow* root_menu, PopupMenuWindow* parent_menu);

    bool EnsureWindowAndSurface();
    bool EnsureChildSubmenuWindow();

    bool ShowAsSubmenu(
        std::vector<PopupMenuItem> items,
        const RectI& parent_window_bounds,
        const RectI& parent_item_screen_rect,
        HMONITOR monitor);

    void LayoutAndPositionRoot(const PopupMenuPlacement& placement);
    void LayoutAndPositionSubmenu(
        const RectI& parent_window_bounds,
        const RectI& parent_item_screen_rect,
        HMONITOR monitor);
    [[nodiscard]] bool ComputeHasLeadingColumn() const noexcept;
    float MeasureIdealMenuWidthDip(uint32_t dpi, float min_w_dip, float max_w_dip) const;

    void OpenSubmenuForIndex(size_t index, bool select_first_item);
    void CloseChildSubmenu() noexcept;

    void PaintMenuFrame();
    void ScrollByDip(float delta_y_dip);
    void HandleWheelInput(float wheel_delta, int16_t raw_wheel_delta);
    void EnsureItemVisible(size_t index);

    [[nodiscard]] RectF GetItemVisualRectDip(size_t index) const noexcept;
    [[nodiscard]] RectI GetItemScreenRectPx(size_t index) const noexcept;
    [[nodiscard]] std::optional<size_t> HitTestItemAtLocalDip(PointF pt_dip) const noexcept;
    [[nodiscard]] bool ContainsScreenPointInHierarchy(PointI screen_pt) const noexcept;
    [[nodiscard]] bool ContainsHwndInHierarchy(HWND hwnd) const noexcept;
    [[nodiscard]] bool IsScreenPointInOpenSubmenuKeepAliveRegion(PointI screen_pt) const noexcept;
    void ReconcileSubmenuWithCursorScreenPoint(PointI screen_pt);
    [[nodiscard]] PopupMenuWindow* FindMenuContainingScreenPoint(PointI screen_pt) noexcept;
    [[nodiscard]] PopupMenuWindow* FindDeepestOpenMenu() noexcept;

    void MoveKeyboardHighlight(int32_t step);
    void MoveKeyboardHighlightToEdge(bool first);
    void InvokeItemAtIndex(size_t index);
    bool TryInvokeDefaultItem();
    bool TryInvokeShortcut(uint32_t vk, bool ctrl, bool alt, bool shift);

    void InstallThreadInputHooks() noexcept;
    void RemoveThreadInputHooks() noexcept;
    static LRESULT CALLBACK ThreadKeyboardHookProc(int code, WPARAM wparam, LPARAM lparam) noexcept;
    static LRESULT CALLBACK ThreadMouseHookProc(int code, WPARAM wparam, LPARAM lparam) noexcept;
    [[nodiscard]] static uint32_t QueryPhysicalMouseMask() noexcept;

    PopupMenuServices services_{};
    PopupMenuWindow* root_menu_ = nullptr;
    PopupMenuWindow* parent_menu_ = nullptr;
    bool is_submenu_ = false;
    bool is_open_ = false;
    bool is_applying_geometry_ = false;
    bool backdrop_active_ = false;
    bool publishing_own_dismiss_ = false;
    bool reconciling_submenu_ = false;
    bool has_leading_column_ = false;
    RectI target_bounds_px_{};

    HWND owner_hwnd_ = nullptr;
    HWND last_dismissed_owner_hwnd_ = nullptr;
    PointI last_dismiss_cursor_screen_pt_{-32000, -32000};
    uint64_t dismiss_seq_ = 0;
    HWND initial_foreground_hwnd_ = nullptr;
    HMONITOR active_monitor_ = nullptr;
    PopupMenuPlacement active_placement_{};
    ClosedCallback on_closed_cb_;

    std::vector<LayoutItemSlot> slots_;
    std::optional<size_t> hovered_index_;
    std::optional<size_t> pressed_index_;
    std::optional<size_t> open_submenu_index_;

    float total_content_height_dip_ = 0.0f;
    float viewport_height_dip_ = 0.0f;
    float scroll_offset_y_dip_ = 0.0f;
    float max_scroll_y_dip_ = 0.0f;
    SmoothScrollController smooth_scroll_;

    uint32_t prev_mouse_mask_ = 0;
    PointI last_observed_cursor_pt_{-32000, -32000};

    std::unique_ptr<PopupMenuWindow> child_submenu_;
    core::SwapChainSurface surface_;
    WidgetHost widget_host_;
    std::shared_ptr<MenuCanvasWidget> canvas_widget_;

    core::EventBus::ScopedSubscription theme_sub_;
    core::EventBus::ScopedSubscription device_lost_sub_;
    core::EventBus::ScopedSubscription dismiss_all_sub_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::PopupMenuAlignHorizontal;
using ui::PopupMenuAlignVertical;
using ui::PopupMenuItem;
using ui::PopupMenuPlacement;
using ui::PopupMenuServices;
using ui::PopupMenuWindow;
} // namespace liteshell
