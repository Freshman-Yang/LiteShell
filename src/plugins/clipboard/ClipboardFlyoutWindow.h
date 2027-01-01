#pragma once

#include "core/bus/IShellModule.h"
#include "core/config/ConfigCenter.h"
#include "core/render/SwapChainSurface.h"
#include "os/window/Win32Window.h"
#include "plugins/clipboard/clipboard/ClipboardMonitor.h"
#include "plugins/clipboard/interaction/InputInjector.h"
#include "plugins/clipboard/storage/StorageManager.h"
#include "plugins/clipboard/ui/ThemeAndLayout.h"
#include "plugins/clipboard/ui/VirtualListLayout.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace liteshell::plugins::clipboard {

class ClipboardFlyoutWindow final : public os::Win32Window {
public:
    ClipboardFlyoutWindow();
    ~ClipboardFlyoutWindow() override;

    bool Initialize(const ShellHostContext& ctx);
    void Shutdown() noexcept;

    void ShowFlyout(HMONITOR anchor_monitor = nullptr);
    void HideFlyout(bool publish_event = true, bool hide_without_activate = false);
    void Toggle(
        events::FlyoutToggleMode mode = events::FlyoutToggleMode::Toggle,
        HMONITOR anchor_monitor = nullptr);
    [[nodiscard]] bool IsVisible() const noexcept { return visible_; }

    // Lazy surface & background listener inspection (used by Phase 6B tests & diagnostics)
    [[nodiscard]] bool HasFlyoutWindow() const noexcept { return GetHwnd() != nullptr; }
    [[nodiscard]] bool HasAllocatedSurface() const noexcept { return surface_.IsValid(); }
    [[nodiscard]] HWND GetListenerHwnd() const noexcept { return listener_hwnd_; }
    [[nodiscard]] StorageManager& GetStorage() noexcept { return storage_; }
    [[nodiscard]] const StorageManager& GetStorage() const noexcept { return storage_; }
    [[nodiscard]] size_t GetUploadedDynamicTextureCount() const noexcept {
        return uploaded_thumbs_.size();
    }

    void ApplyConfig(const core::ClipboardPluginConfig& cfg);
    void OnThemeChanged();
    void OnDeviceLostRecovered();
    void TrimResources();

protected:
    std::optional<LRESULT> HandleMessage(UINT msg, WPARAM wparam, LPARAM lparam) override;
    void OnPaint() override;
    void OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) override;

private:
    struct TextLayoutCacheEntry {
        uint64_t content_hash = 0;
        float layout_width = 0.0f;
        float layout_height = 0.0f;
        uint32_t max_lines = 0;
        bool no_wrap = false;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        std::list<uint64_t>::iterator lru_it;
    };

    struct UploadedThumbEntry {
        uint64_t item_id = 0;
        std::list<uint64_t>::iterator lru_it;
    };

    // Background HWND_MESSAGE listener lifecycle (active from startup with 0 GPU/DWM overhead)
    bool CreateListenerWindow();
    void DestroyListenerWindow() noexcept;
    static LRESULT CALLBACK ListenerWndProcStatic(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
    LRESULT HandleListenerMessage(UINT msg, WPARAM wparam, LPARAM lparam);

    // On-demand lazy flyout window + SwapChainSurface creation (sharing RenderEngine D2D1/DWrite factories)
    bool EnsureFlyoutWindowCreated();
    bool EnsureTextFormats();
    void ApplyWindowBackdropAndPalette();
    void RefreshMonitoringState() noexcept;

    // Target foreground tracking
    HWND ResolveBestTargetForeground(HWND candidate_fg) const noexcept;

    // Filtering, selection, scrolling & mutations
    void ReloadActiveItems(bool reset_selection = false);
    float ClampScrollOffset(float candidate_offset) const;
    void ScrollSelectedIntoView();
    void MoveSelectionBy(int delta);
    void PasteItem(uint64_t id, bool plain_text_only, bool inject_paste_command = true);
    bool CopyItemOnlyToSystemClipboard(uint64_t id, bool plain_text_only = false);
    void PasteSelectedItem(bool plain_text_only);
    void ToggleSelectedOrIdPin(uint64_t id);
    void DeleteSelectedOrId(uint64_t id);
    void ClearActiveTabAll();

    // Unified TextureResourcePool (DynamicLru) thumbnail lookup/upload & eviction
    [[nodiscard]] static uint64_t ComputeClipThumbKey(
        uint64_t item_id, uint32_t target_w_px, uint32_t target_h_px) noexcept;
    void TrackUploadedThumbnail(uint64_t key, uint64_t item_id);
    ID2D1Bitmap1* ResolveOrUploadThumbnail(
        const ClipItem& item, float target_dip_w, float target_dip_h);
    void EvictUploadedThumbnails() noexcept;
    void ReleaseCachedBitmaps() noexcept { EvictUploadedThumbnails(); }
    bool EvictItemThumbnails(uint64_t item_id) noexcept;

    // Cached DirectWrite text layout
    IDWriteTextLayout* GetOrCreateCardTextLayout(
        const ClipItem& item,
        float max_width,
        float max_height,
        uint32_t max_lines);

    // Drag-reordering within Pinned list (via OLE IDropTarget) & external OLE drag-and-drop
    bool OnInternalDragOver(POINT screen_pt);
    void OnInternalDragLeave();
    bool OnInternalDrop(POINT screen_pt);
    void UpdateReorderingAtClientPoint(int px_x, int px_y);
    void FinishReorderingDrop(int px_x, int px_y);
    void CancelReordering(bool redraw = true);
    void StartExternalOleDrag(uint64_t drag_id);
    void OnDragScrollTimer();

    // Direct2D Rendering (1:1 LiteClip-main: Top Bar + Nav Bar + Text/Image/Mixed Cards + 3-Button Strip + Tooltip)
    void RenderFrame();
    void DrawTopBar(
        ID2D1DeviceContext* dc,
        ID2D1SolidColorBrush* brush,
        const ClipLocalizedStrings& strings);
    void DrawNavBar(
        ID2D1DeviceContext* dc,
        ID2D1SolidColorBrush* brush,
        const ClipLocalizedStrings& strings);
    void DrawClipboardCard(
        ID2D1DeviceContext* dc,
        ID2D1SolidColorBrush* brush,
        const ClipItem& item,
        float card_top,
        float card_height,
        const ClipLocalizedStrings& strings);
    void DrawRoundedThumbnail(
        ID2D1DeviceContext* dc,
        ID2D1Bitmap1* bmp,
        const D2D1_RECT_F& container_rect,
        float radius);
    void DrawScrollbarAndDropIndicator(
        ID2D1DeviceContext* dc,
        ID2D1SolidColorBrush* brush,
        float total_content_height);
    void UpdateActionTooltip(const ClipLocalizedStrings& strings);
    void HideActionTooltip() noexcept;
    void DestroyActionTooltipWindow() noexcept;
    void PaintActionTooltipWindow() noexcept;
    static LRESULT CALLBACK TooltipWndProcStatic(
        HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    ShellHostContext ctx_{};
    core::ClipboardPluginConfig config_{};

    HWND listener_hwnd_{nullptr};
    StorageManager storage_;
    ClipboardMonitor monitor_;
    InputInjector input_injector_;

    core::SwapChainSurface surface_;
    ClipboardThemePalette palette_{};
    bool backdrop_active_{false};

    VirtualListLayout list_layout_;
    UIViewState view_state_{};
    ClipItems active_items_;

    // Entrance 140ms EaseOutExpo animation state
    bool entrance_anim_active_{false};
    ULONGLONG entrance_anim_start_tick_{0};
    float entrance_anim_progress_{1.0f};

    HWND target_foreground_hwnd_{nullptr};
    bool visible_{false};

    // Pointer / drag state (OLE drag-and-drop + Pinned internal drop target)
    bool is_dragging_window_{false};
    bool is_edge_snapped_{false};
    bool has_custom_position_{false};
    bool drop_target_registered_{false};
    float scroll_offset_y_{0.0f};
    float target_scroll_offset_y_{0.0f};
    ui::WidgetHost anim_host_;
    std::shared_ptr<ui::Widget> anim_owner_;
    ui::SmoothScrollController smooth_scroll_;
    bool in_wheel_dispatch_{false};
    bool wheel_frame0_changed_{false};
    uint64_t selected_item_id_{0};
    uint64_t last_restored_item_id_{0};
    POINT drag_start_cursor_pt_{0, 0};
    POINT drag_start_win_pos_{0, 0};

    float scrollbar_drag_grab_offset_dip_{0.0f};
    HitTestResult pressed_hit_{};
    POINT press_client_pt_{0, 0};
    bool tracking_mouse_leave_{false};
    bool is_reordering_{false};
    bool is_starting_ole_drag_{false};

    // Typography formats (created via shared RenderEngine IDWriteFactory)
    Microsoft::WRL::ComPtr<IDWriteTextFormat> title_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> tab_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> body_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> body_nowrap_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> empty_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> small_btn_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> tooltip_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> icon_format_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> icon_small_format_;
    std::wstring cached_locale_name_;

    // Bounded text layout LRU & TextureResourcePool DynamicLru key tracker
    static constexpr size_t kMaxTextLayoutCache = 96;
    static constexpr size_t kMaxActiveClipThumbnails = 12;
    std::list<uint64_t> text_layout_lru_;
    std::unordered_map<uint64_t, TextLayoutCacheEntry> text_layout_cache_;
    std::list<uint64_t> uploaded_thumb_lru_;
    std::unordered_map<uint64_t, UploadedThumbEntry> uploaded_thumbs_;

    bool EnsureSurfaceBrushes();
    void StartEntranceAnimation() noexcept;
    void StopEntranceAnimation() noexcept;
    void SwitchActiveTab(Tab tab);
    void OnMouseMove(int px_x, int px_y, WPARAM wparam);
    void OnMouseLeave();
    void OnLButtonDown(int px_x, int px_y);
    void OnLButtonUp(int px_x, int px_y);
    void OnRButtonUp(int px_x, int px_y);
    void OnMouseWheel(short wheel_delta);
    void CancelSmoothScroll(float synced_offset_y) noexcept;
    void UpdateHoverAfterScroll();
    void EnqueueUiCompletion(std::function<void()> fn);
    void DrainUiCompletions();

    struct AliveToken {
        std::atomic<bool> alive{true};
    };
    std::shared_ptr<AliveToken> alive_token_;
    bool initialized_{false};
    bool is_showing_popup_{false};
    bool is_mouse_down_{false};
    bool paste_pending_{false};
    UINT_PTR drag_scroll_timer_{0};
    float drag_auto_scroll_speed_dip_{0.0f};
    POINT last_reorder_client_pt_{0, 0};
    HMONITOR active_monitor_{nullptr};

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> local_brush_;
    Microsoft::WRL::ComPtr<ID2D1BitmapBrush1> bitmap_brush_;
    uint64_t brush_generation_id_{0};

    HWND tooltip_hwnd_{nullptr};
    bool tooltip_visible_{false};
    std::wstring tooltip_text_;
    float tooltip_w_dip_{0.0f};
    float tooltip_h_dip_{0.0f};
    core::SwapChainSurface tooltip_surface_;

    std::mutex completion_mutex_;
    std::deque<std::function<void()>> completions_;
};

} // namespace liteshell::plugins::clipboard
