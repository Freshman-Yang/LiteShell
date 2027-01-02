#pragma once

#include "os/pch.h"
#include "core/render/BrushAndFontCache.h"
#include "core/render/RenderEngine.h"
#include "core/render/SwapChainSurface.h"
#include "core/render/TextureResourcePool.h"
#include "ui/AnimationScheduler.h"
#include "ui/LayoutEngine.h"

namespace liteshell::ui {

class Widget;
class WidgetHost;
class TooltipOverlay;

// ============================================================================
// 4.1.3 Input Event Primitives & Widget Pseudo-States
// ============================================================================

enum class MouseButton : uint8_t {
    None = 0,
    Left = 1,
    Right = 2,
    Middle = 3,
    XButton1 = 4,
    XButton2 = 5,
};

enum class KeyModifiers : uint16_t {
    None         = 0,
    Ctrl         = 1u << 0,
    Shift        = 1u << 1,
    Alt          = 1u << 2,
    Win          = 1u << 3,
    LeftButton   = 1u << 4,
    RightButton  = 1u << 5,
    MiddleButton = 1u << 6,
};

[[nodiscard]] constexpr KeyModifiers operator|(KeyModifiers lhs, KeyModifiers rhs) noexcept {
    return static_cast<KeyModifiers>(static_cast<uint16_t>(lhs) | static_cast<uint16_t>(rhs));
}

[[nodiscard]] constexpr KeyModifiers operator&(KeyModifiers lhs, KeyModifiers rhs) noexcept {
    return static_cast<KeyModifiers>(static_cast<uint16_t>(lhs) & static_cast<uint16_t>(rhs));
}

[[nodiscard]] constexpr bool HasKeyModifier(KeyModifiers mods, KeyModifiers flag) noexcept {
    return (static_cast<uint16_t>(mods) & static_cast<uint16_t>(flag)) != 0;
}

[[nodiscard]] KeyModifiers QueryCurrentKeyModifiers() noexcept;

enum class CursorType : uint8_t {
    Arrow = 0,
    Hand,
    IBeam,
    SizeWE,
    SizeNS,
    SizeNWSE,
    SizeNESW,
    SizeAll,
    No,
};

enum class WidgetStateFlags : uint16_t {
    None     = 0,
    Hovered  = 1u << 0,
    Pressed  = 1u << 1,
    Focused  = 1u << 2,
    Selected = 1u << 3,
    Disabled = 1u << 4,
    Checked  = 1u << 5,
    Dragging = 1u << 6,
    CutGhost = 1u << 7, // Ctrl+X pending paste 50% translucent ghost state
};

[[nodiscard]] constexpr WidgetStateFlags operator|(WidgetStateFlags a, WidgetStateFlags b) noexcept {
    return static_cast<WidgetStateFlags>(static_cast<uint16_t>(a) | static_cast<uint16_t>(b));
}

[[nodiscard]] constexpr WidgetStateFlags operator&(WidgetStateFlags a, WidgetStateFlags b) noexcept {
    return static_cast<WidgetStateFlags>(static_cast<uint16_t>(a) & static_cast<uint16_t>(b));
}

[[nodiscard]] constexpr WidgetStateFlags operator~(WidgetStateFlags a) noexcept {
    return static_cast<WidgetStateFlags>(~static_cast<uint16_t>(a));
}

[[nodiscard]] constexpr bool HasWidgetState(WidgetStateFlags flags, WidgetStateFlags test) noexcept {
    return (static_cast<uint16_t>(flags) & static_cast<uint16_t>(test)) != 0;
}

struct MouseEvent {
    PointF window_pos_dip{}; // Position relative to top-level window client area (in DIP)
    PointF local_pos_dip{};  // Position relative to target widget's top-left corner (in DIP)
    MouseButton button = MouseButton::None;
    KeyModifiers modifiers = KeyModifiers::None;
    float wheel_delta = 0.0f; // Normalized wheel notches (1.0f = +120 WHEEL_DELTA)
    int16_t raw_wheel_delta = 0; // Raw Win32 GET_WHEEL_DELTA_WPARAM (120 = 1 discrete notch)
    bool is_horizontal_wheel = false;
    int32_t click_count = 1;
    bool handled = false;
};

struct KeyEvent {
    uint32_t virtual_key = 0;
    uint32_t scan_code = 0;
    KeyModifiers modifiers = KeyModifiers::None;
    bool is_repeat = false;
    bool handled = false;
};

struct CharEvent {
    wchar_t ch = 0;
    KeyModifiers modifiers = KeyModifiers::None;
    bool handled = false;
};

struct ImeCompositionEvent {
    std::wstring composition_text;
    std::wstring result_text;
    size_t cursor_pos = 0;
    bool has_composition_update = false;
    bool is_committed = false;
    bool is_cancelled = false;
    bool handled = false;
};

// ============================================================================
// 4.1.3 PaintContext & Polymorphic Label / Shadowed Text Rendering Helpers
// ============================================================================

struct PaintContext {
    ID2D1DeviceContext* dc = nullptr;
    BrushAndFontCache* brushes = nullptr;
    TextureResourcePool* textures = nullptr;
    RenderEngine* engine = nullptr;
    uint32_t dpi = kDefaultSystemDpi;
    float scale_factor = 1.0f;
    RectF clip_rect_dip{};
    float accumulated_opacity = 1.0f;
    bool force_opaque_surface = false;

    [[nodiscard]] bool IsValid() const noexcept {
        return dc != nullptr && brushes != nullptr;
    }
};

// Multi-state icon & filename label rendering descriptor
struct IconLabelRenderParams {
    RectF cell_bounds_dip{};
    ID2D1Bitmap1* icon_bitmap = nullptr;
    FluentIconGlyph fallback_glyph = FluentIconGlyph::Document;
    bool show_shortcut_arrow = false;
    std::wstring_view label_text;
    WidgetStateFlags state_flags = WidgetStateFlags::None;
    bool draw_desktop_text_shadow = false;
    float icon_size_dip = 48.0f;
    float corner_radius_dip = 6.0f;
    uint32_t collapsed_max_lines = 2;
    IDWriteTextFormat* pre_resolved_text_format = nullptr;
    bool selection_inactive = false;
};

// ============================================================================
// 4.1.3 Widget: Windowless UI Node Base Class
// ============================================================================

class Widget : public std::enable_shared_from_this<Widget> {
public:
    using Ptr = std::shared_ptr<Widget>;

    Widget();
    virtual ~Widget();

    Widget(const Widget&) = delete;
    Widget& operator=(const Widget&) = delete;

    // ------------------------------------------------------------------------
    // Identity & Tree Hierarchy
    // ------------------------------------------------------------------------

    void SetId(std::string_view id_str);
    void SetNumericId(uint64_t id) noexcept { id_ = id; }
    [[nodiscard]] uint64_t GetId() const noexcept { return id_; }
    [[nodiscard]] const std::string& GetDebugName() const noexcept { return debug_name_; }

    void AddChild(const Ptr& child);
    void InsertChild(size_t index, const Ptr& child);
    bool RemoveChild(const Ptr& child);
    bool RemoveChildAt(size_t index);
    void ClearChildren();

    [[nodiscard]] Widget* GetParent() const noexcept { return parent_; }
    [[nodiscard]] WidgetHost* GetHost() const noexcept;
    [[nodiscard]] const std::vector<Ptr>& GetChildren() const noexcept { return children_; }
    [[nodiscard]] Widget* FindChildById(uint64_t id, bool recursive = true) noexcept;
    [[nodiscard]] Widget* FindChildById(std::string_view id_str, bool recursive = true) noexcept;

    // ------------------------------------------------------------------------
    // Geometry & Coordinate Mapping (DIP)
    // ------------------------------------------------------------------------

    // Bounds relative to parent's top-left corner (in DIP).
    void SetBounds(const RectF& bounds_dip);
    void SetPosition(float x_dip, float y_dip);
    void SetSize(float width_dip, float height_dip);

    [[nodiscard]] const RectF& GetBounds() const noexcept { return bounds_dip_; }
    [[nodiscard]] RectF GetLocalBounds() const noexcept {
        return RectF{
            0.0f,
            0.0f,
            (std::max)(0.0f, bounds_dip_.Width()),
            (std::max)(0.0f, bounds_dip_.Height()),
        };
    }
    [[nodiscard]] RectF GetContentLocalBounds() const noexcept {
        const RectF local_rc = GetLocalBounds();
        const float l = (std::min)(local_rc.right, local_rc.left + layout_constraint_.padding.left);
        const float t = (std::min)(local_rc.bottom, local_rc.top + layout_constraint_.padding.top);
        const float r = (std::max)(l, local_rc.right - layout_constraint_.padding.right);
        const float b = (std::max)(t, local_rc.bottom - layout_constraint_.padding.bottom);
        return RectF{l, t, r, b};
    }
    [[nodiscard]] RectF GetWindowBounds() const noexcept;
    [[nodiscard]] PointF LocalToWindow(PointF local_pt_dip) const noexcept;
    [[nodiscard]] PointF WindowToLocal(PointF window_pt_dip) const noexcept;

    // ------------------------------------------------------------------------
    // Layout Configuration & Two-Pass Measure / Arrange
    // ------------------------------------------------------------------------

    void SetLayoutMode(LayoutMode mode) noexcept { layout_mode_ = mode; }
    [[nodiscard]] LayoutMode GetLayoutMode() const noexcept { return layout_mode_; }

    void SetLayoutConstraint(const LayoutConstraint& constraint) noexcept {
        layout_constraint_ = constraint;
    }
    [[nodiscard]] const LayoutConstraint& GetLayoutConstraint() const noexcept {
        return layout_constraint_;
    }
    [[nodiscard]] LayoutConstraint& MutableLayoutConstraint() noexcept {
        return layout_constraint_;
    }

    void SetFlexBoxParams(const FlexBoxParams& params) noexcept {
        layout_mode_ = LayoutMode::FlexBox;
        flex_params_ = params;
    }
    [[nodiscard]] const FlexBoxParams& GetFlexBoxParams() const noexcept { return flex_params_; }

    void SetGridParams(const GridParams& params) noexcept {
        layout_mode_ = LayoutMode::Grid;
        grid_params_ = params;
    }
    [[nodiscard]] const GridParams& GetGridParams() const noexcept { return grid_params_; }

    virtual SizeF Measure(const SizeF& available_size_dip);
    virtual void Arrange(const RectF& final_rect_dip);
    [[nodiscard]] SizeF GetDesiredSize() const noexcept { return desired_size_dip_; }

    // ------------------------------------------------------------------------
    // Visibility, Visual Attributes & Pseudo-State Machine
    // ------------------------------------------------------------------------

    void SetVisible(bool visible);
    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }
    [[nodiscard]] bool IsEffectivelyVisible() const noexcept;

    void SetEnabled(bool enabled);
    [[nodiscard]] bool IsEnabled() const noexcept {
        return !HasWidgetState(state_flags_, WidgetStateFlags::Disabled);
    }
    [[nodiscard]] bool IsEffectivelyEnabled() const noexcept;

    void SetHitTestVisible(bool hit_test_visible) noexcept {
        hit_test_visible_ = hit_test_visible;
    }
    [[nodiscard]] bool IsHitTestVisible() const noexcept { return hit_test_visible_; }

    void SetClipToBounds(bool clip) noexcept { clip_to_bounds_ = clip; }
    [[nodiscard]] bool GetClipToBounds() const noexcept { return clip_to_bounds_; }

    void SetOpacity(float opacity);
    [[nodiscard]] float GetOpacity() const noexcept { return opacity_; }

    void SetRenderOffsetDip(PointF offset_dip);
    [[nodiscard]] PointF GetRenderOffsetDip() const noexcept { return render_offset_dip_; }

    void SetCornerRadius(float radius_dip) noexcept { corner_radius_dip_ = radius_dip; }
    [[nodiscard]] float GetCornerRadius() const noexcept { return corner_radius_dip_; }

    void SetCursor(CursorType cursor) noexcept { cursor_ = cursor; }
    [[nodiscard]] virtual CursorType GetCursorAt(PointF local_pos_dip) const noexcept {
        (void)local_pos_dip;
        return cursor_;
    }

    void SetTooltipText(std::wstring text) { tooltip_text_ = std::move(text); }
    [[nodiscard]] virtual std::wstring GetTooltipTextAt(PointF local_pos_dip) const {
        (void)local_pos_dip;
        return tooltip_text_;
    }

    void SetFocusable(bool focusable, int32_t tab_index = 0) noexcept {
        focusable_ = focusable;
        tab_index_ = tab_index;
    }
    [[nodiscard]] bool IsFocusable() const noexcept {
        return focusable_ && IsVisible() && IsEnabled();
    }
    // When true, mouse-down on this widget (or its non-focusable descendants) preserves
    // the currently focused widget unless it is an active text/IME editor.
    [[nodiscard]] virtual bool PreservesFocusOnMouseDown() const noexcept { return false; }
    [[nodiscard]] int32_t GetTabIndex() const noexcept { return tab_index_; }

    void SetStateFlags(WidgetStateFlags flags);
    void ModifyStateFlags(WidgetStateFlags add_flags, WidgetStateFlags remove_flags);
    [[nodiscard]] WidgetStateFlags GetStateFlags() const noexcept { return state_flags_; }

    [[nodiscard]] bool IsHovered() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::Hovered);
    }
    [[nodiscard]] bool IsPressed() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::Pressed);
    }
    [[nodiscard]] bool IsFocused() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::Focused);
    }
    [[nodiscard]] bool IsSelected() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::Selected);
    }
    [[nodiscard]] bool IsChecked() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::Checked);
    }
    [[nodiscard]] bool IsCutGhost() const noexcept {
        return HasWidgetState(state_flags_, WidgetStateFlags::CutGhost);
    }

    void SetSelected(bool selected) {
        ModifyStateFlags(
            selected ? WidgetStateFlags::Selected : WidgetStateFlags::None,
            selected ? WidgetStateFlags::None : WidgetStateFlags::Selected);
    }

    void SetChecked(bool checked) {
        ModifyStateFlags(
            checked ? WidgetStateFlags::Checked : WidgetStateFlags::None,
            checked ? WidgetStateFlags::None : WidgetStateFlags::Checked);
    }

    void SetCutGhost(bool cut_ghost) {
        ModifyStateFlags(
            cut_ghost ? WidgetStateFlags::CutGhost : WidgetStateFlags::None,
            cut_ghost ? WidgetStateFlags::None : WidgetStateFlags::CutGhost);
    }

    void RequestFocus(bool from_keyboard = false);
    void CaptureMouse();
    void ReleaseMouseCapture();

    // Marks this widget's window bounds dirty on the owning WidgetHost / SwapChainSurface.
    virtual void Invalidate();
    void InvalidateLocalRect(const RectF& local_rect_dip);

    // ------------------------------------------------------------------------
    // Hit-Testing, Rendering & Input Event Virtuals
    // ------------------------------------------------------------------------

    [[nodiscard]] virtual Widget* HitTest(PointF window_pos_dip);
    [[nodiscard]] virtual bool ContainsLocalPoint(PointF local_pos_dip) const noexcept;
    [[nodiscard]] virtual bool WantsDirectTouchPointer(PointF local_pos_dip) const noexcept {
        (void)local_pos_dip;
        return false;
    }

    void Paint(const PaintContext& ctx);

    virtual void OnPaint(const PaintContext& ctx);
    virtual void OnPaintOverlay(const PaintContext& ctx) { (void)ctx; }

    virtual void OnMouseEnter(MouseEvent& event) { (void)event; }
    virtual void OnMouseLeave(MouseEvent& event) { (void)event; }
    virtual void OnMouseMove(MouseEvent& event) { (void)event; }
    virtual void OnMouseDown(MouseEvent& event) { (void)event; }
    virtual void OnMouseUp(MouseEvent& event) { (void)event; }
    virtual void OnMouseDoubleClick(MouseEvent& event) { (void)event; }
    virtual void OnMouseWheel(MouseEvent& event) { (void)event; }
    virtual void OnMouseCaptureLost() {}

    virtual void OnKeyDown(KeyEvent& event) { (void)event; }
    virtual void OnKeyUp(KeyEvent& event) { (void)event; }
    virtual void OnChar(CharEvent& event) { (void)event; }
    virtual void OnImeComposition(ImeCompositionEvent& event) { (void)event; }

    virtual void OnFocusGained() {}
    virtual void OnFocusLost() {}
    virtual void OnStateChanged(WidgetStateFlags old_flags, WidgetStateFlags new_flags) {
        (void)old_flags;
        (void)new_flags;
    }

    // Returns caret rect in local DIP coordinates for IME candidate window placement.
    [[nodiscard]] virtual std::optional<RectF> GetImeCaretRectDip() const noexcept {
        return std::nullopt;
    }

    // Caret blink timer hooks for text input controls.
    [[nodiscard]] virtual bool WantsCaretBlinkTimer() const noexcept { return false; }
    virtual void OnCaretBlinkTimer() {}

    // ------------------------------------------------------------------------
    // Static Drawing Utilities (Shadow Text & Expandable Icon Cell)
    // ------------------------------------------------------------------------

    // Renders crisp text with a dark drop shadow for legibility over arbitrary desktop wallpapers.
    static void DrawShadowedText(
        const PaintContext& ctx,
        IDWriteTextLayout* layout,
        PointF origin_dip,
        ID2D1Brush* foreground_brush,
        float shadow_offset_dip = 1.0f,
        float shadow_alpha = 0.72f);

    // Renders an icon + label cell:
    // - Normal: max 2 lines with ellipsis ('...');
    // - Hovered or Selected: draws rounded semi-transparent highlight plate and expands
    //   downward to show the full multi-line filename;
    // - CutGhost (Ctrl+X): renders at 50% opacity.
    // Returns the actual drawn bounding box in local coordinates (including expanded label height).
    // Unified fill-only unfocused selection color (neutral-anchored muted accent tint,
    // high readability across Light/Dark & Opaque/Glass without extra stroke primitives).
    [[nodiscard]] static ColorRgba ResolveInactiveSelectionFill(
        const core::BrushAndFontCache* brushes,
        bool is_hovered) noexcept;

    static RectF DrawExpandableIconLabelCell(
        const PaintContext& ctx,
        const IconLabelRenderParams& params);

protected:
    friend class WidgetHost;

    void SetHostRecursive(WidgetHost* host) noexcept;

    uint64_t id_ = 0;
    std::string debug_name_;
    Widget* parent_ = nullptr;
    WidgetHost* host_ = nullptr;
    std::vector<Ptr> children_;

    RectF bounds_dip_{0.0f, 0.0f, 0.0f, 0.0f};
    SizeF desired_size_dip_{0.0f, 0.0f};

    LayoutMode layout_mode_ = LayoutMode::None;
    LayoutConstraint layout_constraint_{};
    FlexBoxParams flex_params_{};
    GridParams grid_params_{};

    WidgetStateFlags state_flags_ = WidgetStateFlags::None;
    bool visible_ = true;
    bool hit_test_visible_ = true;
    bool clip_to_bounds_ = false;
    bool focusable_ = false;
    int32_t tab_index_ = 0;
    float opacity_ = 1.0f;
    PointF render_offset_dip_{0.0f, 0.0f};
    float corner_radius_dip_ = 0.0f;
    CursorType cursor_ = CursorType::Arrow;
    std::wstring tooltip_text_;
};

// ============================================================================
// 4.1.3 WidgetHost: Top-Level Windowless UI Tree Dispatcher & Input Router
// ============================================================================

class WidgetHost {
public:
    using InvalidateCallback = std::function<void(const RectF& dirty_dip_rect)>;
    using TextInputFocusCallback = std::function<void(bool wants_text_input)>;

    WidgetHost();
    ~WidgetHost();

    WidgetHost(const WidgetHost&) = delete;
    WidgetHost& operator=(const WidgetHost&) = delete;

    void BindWindowAndSurface(
        HWND hwnd,
        SwapChainSurface* surface,
        RenderEngine* engine,
        BrushAndFontCache* brushes,
        TextureResourcePool* textures = nullptr);

    void SetRootWidget(const Widget::Ptr& root);
    [[nodiscard]] Widget* GetRootWidget() const noexcept { return root_.get(); }
    [[nodiscard]] const Widget::Ptr& GetRootWidgetPtr() const noexcept { return root_; }

    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }
    [[nodiscard]] uint32_t GetDpi() const noexcept { return dpi_; }
    [[nodiscard]] float GetScaleFactor() const noexcept { return GetDpiScaleFactor(dpi_); }
    [[nodiscard]] RenderEngine* GetRenderEngine() const noexcept { return engine_; }
    [[nodiscard]] BrushAndFontCache* GetBrushes() const noexcept { return brushes_; }
    [[nodiscard]] TextureResourcePool* GetTextures() const noexcept { return textures_; }
    [[nodiscard]] AnimationScheduler& GetAnimations() noexcept { return animations_; }
    [[nodiscard]] const AnimationScheduler& GetAnimations() const noexcept { return animations_; }
    [[nodiscard]] TooltipOverlay* GetTooltipOverlay() const noexcept { return tooltip_.get(); }
    void SetInternalTooltipEnabled(bool enabled);
    [[nodiscard]] bool IsInternalTooltipEnabled() const noexcept { return tooltip_ != nullptr; }
    void SetExternalFrameDriver(bool external) noexcept;
    [[nodiscard]] bool HasExternalFrameDriver() const noexcept { return external_frame_driver_; }
    [[nodiscard]] float GetEstimatedFrameIntervalMs() const noexcept { return smoothed_present_interval_ms_; }
    void DismissTooltipWithInvalidate(bool clear_suppression = false) noexcept;
    void SuppressTooltipWithInvalidate(Widget* target_widget, std::wstring text) noexcept;
    [[nodiscard]] bool HasActiveFrameWork() const noexcept;

    void SetDpi(uint32_t dpi) noexcept;
    void SetInvalidateCallback(InvalidateCallback callback);
    void SetTextInputFocusCallback(TextInputFocusCallback callback);

    // Performs two-pass Measure + Arrange over the root widget tree for the given viewport size.
    void UpdateLayout(const SizeF& viewport_size_dip);

    // Advances VSync animations and hover timers; returns true if surface needs repainting.
    bool TickFrame(float delta_ms);
    bool TickVSyncFrame();
    void SuspendAnimationTimer() noexcept;
    void RestartCaretBlinkTimer() noexcept;
    void StopCaretBlinkTimer() noexcept;

    // Renders the root widget tree and active tooltip overlay onto the given PaintContext or SwapChainSurface.
    void SetForceOpaqueSurface(bool force_opaque) noexcept { force_opaque_surface_ = force_opaque; }
    [[nodiscard]] bool IsForceOpaqueSurface() const noexcept { return force_opaque_surface_; }
    void PaintTree(const PaintContext& ctx);
    bool RenderToSurface(
        std::optional<ColorRgba> clear_color = ColorRgba{0.0f, 0.0f, 0.0f, 0.0f},
        bool wait_for_vblank = false);

    // Marks a DIP rectangle dirty on the bound SwapChainSurface and invokes InvalidateCallback.
    void InvalidateRectDip(const RectF& dirty_rect_dip);
    void InvalidateAll();

    // Focus & Mouse Capture Management
    void SetFocusedWidget(Widget* widget, bool from_keyboard = false);
    void SetFocusFromKeyboard(bool from_keyboard);
    [[nodiscard]] Widget* GetFocusedWidget() const noexcept { return focused_widget_; }
    [[nodiscard]] bool IsFocusFromKeyboard() const noexcept { return focus_from_keyboard_; }
    bool MoveFocusByTab(bool forward = true);
    bool MoveFocusByDirection(uint32_t arrow_vk);

    void SetCapturedWidget(Widget* widget);
    void ReleaseCapturedWidget(Widget* widget = nullptr);
    void ResetPointerState(bool release_os_capture = true) noexcept;
    [[nodiscard]] Widget* GetCapturedWidget() const noexcept { return captured_widget_; }
    [[nodiscard]] Widget* GetHoveredWidget() const noexcept { return hovered_widget_; }

    // Routes a raw Win32 window message into the windowless Widget tree.
    // Returns std::optional<LRESULT> if consumed by the UI framework.
    std::optional<LRESULT> HandleWin32Message(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    // Called before a Widget is destroyed or detached from the tree to clear dangling pointers.
    void NotifyWidgetDetaching(Widget* widget) noexcept;

private:
    inline static constexpr UINT_PTR kInternalFrameTimerId = 0x4C554956u; // 'LUIV'
    inline static constexpr UINT_PTR kInternalCaretTimerId = 0x4C554943u; // 'LUIC'
    inline static constexpr UINT_PTR kInternalTooltipTimerId = 0x4C554954u; // 'LUIT'

    void UpdateHoveredWidget(Widget* new_hovered, const MouseEvent& base_event);
    [[nodiscard]] int32_t ResolveEffectiveClickCountOnDown(
        MouseButton button,
        WPARAM wparam,
        LPARAM lparam,
        bool is_dblclk_msg) noexcept;
    void NotifyMouseButtonUpForPhantomGuard(MouseButton button) noexcept;
    bool DispatchMouseButtonDown(MouseButton button, PointF window_pos_dip, int32_t click_count);
    bool DispatchMouseButtonUp(MouseButton button, PointF window_pos_dip, bool allow_hover_sync = true);
    void CancelMouseCaptureAndPress(bool release_os_capture) noexcept;
    void CancelSubtreeAnimations(Widget* subtree_root) noexcept;
    void SyncFrameTimerState(std::optional<bool> visibility_override = std::nullopt) noexcept;
    void StopFramePacing(HWND target_hwnd) noexcept;
    void StopTooltipDelayTimer(HWND target_hwnd) noexcept;
    void SyncCaretTimerState(std::optional<bool> visibility_override = std::nullopt) noexcept;
    [[nodiscard]] uint32_t QueryMonitorFrameIntervalMs() const noexcept;
    [[nodiscard]] float QueryMonitorFramePeriodMs() const noexcept;
    void UpdateImeCandidateWindowPosition() noexcept;
    void ApplyWidgetCursor(Widget* target, PointF window_pos_dip) noexcept;
    void CollectFocusableWidgets(Widget* node, std::vector<Widget*>& out_list);

    HWND hwnd_ = nullptr;
    SwapChainSurface* surface_ = nullptr;
    RenderEngine* engine_ = nullptr;
    BrushAndFontCache* brushes_ = nullptr;
    TextureResourcePool* textures_ = nullptr;
    uint32_t dpi_ = kDefaultSystemDpi;
    bool force_opaque_surface_ = false;

    Widget::Ptr root_;
    Widget* hovered_widget_ = nullptr;
    Widget* pressed_widget_ = nullptr;
    Widget* captured_widget_ = nullptr;
    Widget* focused_widget_ = nullptr;
    bool focus_from_keyboard_ = false;
    uint8_t suppressed_mouse_up_mask_ = 0;

    struct PhantomDblClkGuard {
        enum class Stage : uint8_t {
            Idle,
            AwaitPhantomDblClk,
            AwaitPhantomDblClkNoPromote,
            AwaitButtonUp,
            AwaitSecondDown,
        };

        Stage stage = Stage::Idle;
        MouseButton button = MouseButton::None;
        LONG down_msg_time = 0;
        LPARAM down_lparam = 0;

        void Reset() noexcept {
            *this = {};
        }

        // Preserve in-flight phantom DBLCLK suppression across synchronous focus/mode
        // loss during DispatchMouseButtonDown, while preventing later promotion.
        void CancelPromotion() noexcept {
            if (stage == Stage::AwaitPhantomDblClk ||
                stage == Stage::AwaitPhantomDblClkNoPromote) {
                stage = Stage::AwaitPhantomDblClkNoPromote;
            } else {
                Reset();
            }
        }
    } phantom_dblclk_guard_{};

    uint32_t active_pointer_id_ = 0;
    bool external_frame_driver_ = false;
    bool internal_timer_running_ = false;
    bool using_fallback_wm_timer_ = false;
    bool tooltip_delay_timer_running_ = false;
    bool caret_timer_running_ = false;
    std::shared_ptr<std::atomic<bool>> vsync_tick_pending_;
    bool in_render_pass_ = false;
    bool in_animation_tick_ = false;
    bool frame_dirty_rect_recorded_ = false;
    bool tracking_mouse_leave_ = false;
    PointF last_mouse_pos_dip_{-10000.0f, -10000.0f};
    CursorType current_cursor_ = CursorType::Arrow;

    std::chrono::steady_clock::time_point last_vsync_tick_time_{};
    bool has_last_vsync_tick_time_ = false;
    std::chrono::steady_clock::time_point last_present_time_{};
    bool has_last_present_time_ = false;
    bool skipped_present_since_last_render_ = false;
    float smoothed_present_interval_ms_ = 16.667f;
    std::chrono::steady_clock::time_point last_tooltip_timer_time_{};
    bool has_last_tooltip_timer_time_ = false;

    AnimationScheduler animations_;
    std::unique_ptr<TooltipOverlay> tooltip_;
    uint64_t last_seen_popup_dismiss_seq_ = 0;
    InvalidateCallback invalidate_callback_;
    TextInputFocusCallback text_input_focus_callback_;
};

// Unified keyboard focus ring painter (1.5 DIP BorderFocus stroke, inset 0.75 DIP)
inline void DrawKeyboardFocusRing(
    ID2D1DeviceContext* dc,
    BrushAndFontCache* brushes,
    const RectF& rc,
    float radius_dip,
    float opacity = 1.0f) noexcept {
    if (dc == nullptr || brushes == nullptr || rc.IsEmpty() || opacity <= 0.01f) {
        return;
    }
    const RectF r = rc.Inflate(-0.75f, -0.75f);
    if (r.IsEmpty()) {
        return;
    }
    ColorRgba col = brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
    col.a *= opacity;
    if (auto* focus_b = brushes->GetOrCreateSolidBrush(col)) {
        const float rad = (std::max)(1.0f, radius_dip);
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom), rad, rad),
            focus_b,
            1.5f);
    }
}

} // namespace liteshell::ui

namespace liteshell {
using ui::CharEvent;
using ui::CursorType;
using ui::DrawKeyboardFocusRing;
using ui::HasKeyModifier;
using ui::HasWidgetState;
using ui::IconLabelRenderParams;
using ui::ImeCompositionEvent;
using ui::KeyEvent;
using ui::KeyModifiers;
using ui::MouseButton;
using ui::MouseEvent;
using ui::PaintContext;
using ui::QueryCurrentKeyModifiers;
using ui::Widget;
using ui::WidgetHost;
using ui::WidgetStateFlags;
} // namespace liteshell
