#pragma once

#include "os/pch.h"
#include "StartMenuState.h"
#include "core/config/ConfigCenter.h"
#include "core/render/TextureResourcePool.h"
#include "shell_view/AppCatalogBridge.h"
#include "shell_view/IconExtractionPipeline.h"
#include "ui/SmoothScrollController.h"
#include "ui/Widget.h"
#include "ui/controls/ScrollBarControl.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace liteshell::modules {

// ============================================================================
// StartHeaderBarView: Win11-style Top Header ("已固定" + "全部应用 >" /
// "全部应用" + "< 返回")
// ============================================================================

class StartHeaderBarView final : public ui::Widget {
public:
    using ToggleSubViewCallback = std::function<void(bool from_keyboard)>;
    using TabNavigateOutCallback = std::function<void(bool forward)>;
    using NavigateDownCallback = std::function<void()>;

    inline static constexpr float kHorizontalPaddingDip = 52.0f;
    inline static constexpr float kButtonHeightDip = 30.0f;

    StartHeaderBarView();
    ~StartHeaderBarView() override = default;

    void SetActiveView(StartMenuSubView view);
    [[nodiscard]] StartMenuSubView GetActiveView() const noexcept { return active_view_; }

    void FocusButtonFromKeyboard();
    void SetShowKeyboardFocusRing(bool show);

    void SetOnToggleSubView(ToggleSubViewCallback cb) { on_toggle_subview_ = std::move(cb); }
    void SetOnTabNavigateOut(TabNavigateOutCallback cb) { on_tab_navigate_out_ = std::move(cb); }
    void SetOnNavigateDown(NavigateDownCallback cb) { on_navigate_down_ = std::move(cb); }

    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    [[nodiscard]] RectF ComputeButtonRectLocal() const noexcept;

    StartMenuSubView active_view_ = StartMenuSubView::Pinned;
    bool button_hovered_ = false;
    bool button_pressed_ = false;
    bool show_keyboard_focus_ring_ = false;
    ToggleSubViewCallback on_toggle_subview_;
    TabNavigateOutCallback on_tab_navigate_out_;
    NavigateDownCallback on_navigate_down_;
};

// ============================================================================
// StartAllAppsView: On-Demand Virtualized All Apps List with Subfolder Folding,
// Alphabet Jump Matrix, and Shared AppIconLru Resource Management
// ============================================================================

class StartAllAppsView final : public ui::Widget {
public:
    using ActivateAppCallback =
        std::function<void(const shell_view::CatalogAppEntry& entry, bool run_as_admin)>;
    using AppContextMenuCallback =
        std::function<void(const shell_view::CatalogAppEntry& entry, PointI screen_pt)>;
    using TabNavigateOutCallback = std::function<void(bool forward)>;
    using NavigateUpCallback = std::function<void()>;
    using RequestBackCallback = std::function<void()>;

    inline static constexpr float kHorizontalPaddingDip = 42.0f;
    inline static constexpr float kSectionHeaderHeightDip = 32.0f;
    inline static constexpr float kSectionHeaderPillWidthDip = 34.0f;
    inline static constexpr float kSectionHeaderPillInsetYDip = 2.0f;
    inline static constexpr float kItemRowHeightDip = 40.0f;
    inline static constexpr float kFolderIndentDip = 22.0f;
    inline static constexpr float kIconSizeDip = 24.0f;

    StartAllAppsView();
    ~StartAllAppsView() override;

    void BindServices(
        shell_view::AppCatalogBridge* app_catalog,
        shell_view::IconExtractionPipeline* icon_pipeline,
        core::TextureResourcePool* texture_pool,
        core::ConfigCenter* config_center);

    // Lazy load on first entry or after catalog invalidation; no preloading at startup.
    void EnsureLoaded();

    // Builds/refreshes the view model from AppCatalogBridge.
    void LoadFromCatalog(bool preserve_state = false);

    // Marks the cached catalog model stale while hidden so next EnsureLoaded() refreshes.
    void MarkCatalogDirty() noexcept { catalog_dirty_ = true; }

    // Resets scroll, folder expansion, hover/selection, and pending icon tracking on hide/trim
    // while retaining the lightweight list model and shared AppIconLru GPU icons.
    void ResetTransientUiState() noexcept;

    // Full release of view model and tracking state (called on Shutdown).
    void ReleaseAllMemory() noexcept;

    // Clears pending icon tracking on D2D device loss (TextureResourcePool purges stale GPU bitmaps).
    void OnDeviceLost() noexcept;

    [[nodiscard]] bool IsJumpOverlayActive() const noexcept { return jump_overlay_active_; }
    void CloseJumpOverlay();

    void SetShowKeyboardFocusRing(bool show);
    void FocusFromKeyboard(bool first_item);

    void SetOnActivateApp(ActivateAppCallback cb) { on_activate_app_ = std::move(cb); }
    void SetOnAppContextMenu(AppContextMenuCallback cb) { on_app_context_menu_ = std::move(cb); }
    void SetOnTabNavigateOut(TabNavigateOutCallback cb) { on_tab_navigate_out_ = std::move(cb); }
    void SetOnNavigateUp(NavigateUpCallback cb) { on_navigate_up_ = std::move(cb); }
    void SetOnRequestBack(RequestBackCallback cb) { on_request_back_ = std::move(cb); }

    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnMouseWheel(ui::MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    struct FolderNode {
        std::wstring key_lower;
        std::wstring name;
        bool expanded = false;
        size_t primary_child_index = 0;
        std::vector<shell_view::CatalogAppEntry> children;
    };

    struct TopEntry {
        bool is_folder = false;
        wchar_t bucket = L'#';
        std::wstring sort_key_lower;
        std::wstring name_lower;
        size_t folder_index = 0;
        shell_view::CatalogAppEntry app;
    };

    enum class RowKind : uint8_t {
        SectionHeader = 0,
        AppItem = 1,
        FolderItem = 2,
    };

    struct DisplayRow {
        RowKind kind = RowKind::AppItem;
        wchar_t bucket = L'#';
        size_t top_index = 0;
        size_t child_index = 0;
        float top_dip = 0.0f;
        float height_dip = kItemRowHeightDip;
        bool is_folder_child = false;
    };

    void RebuildDisplayRows();
    [[nodiscard]] const shell_view::CatalogAppEntry* GetRowAppEntry(const DisplayRow& row) const noexcept;
    [[nodiscard]] const shell_view::CatalogAppEntry* GetRowIconSourceApp(const DisplayRow& row) const noexcept;
    [[nodiscard]] float GetMaxScrollDip() const noexcept;
    void ClampScrollOffset() noexcept;
    [[nodiscard]] int32_t HitTestRowAt(PointF local_pos_dip) const noexcept;
    [[nodiscard]] int32_t HitTestJumpTileAt(PointF local_pos_dip) const noexcept;
    [[nodiscard]] RectF GetJumpTileRect(int32_t tile_index) const noexcept;
    [[nodiscard]] RectF GetScrollTrackRect() const noexcept;
    void EnsureRowVisible(int32_t row_index);

    [[nodiscard]] ID2D1Bitmap1* FindCachedIcon(const shell_view::CatalogAppEntry& app) const noexcept;
    void ScheduleVisibleIcons(size_t first_row, size_t last_row);
    void PaintListView(const ui::PaintContext& ctx);
    void PaintJumpOverlay(const ui::PaintContext& ctx);
    void PaintScrollBar(const ui::PaintContext& ctx);

    shell_view::AppCatalogBridge* app_catalog_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    core::TextureResourcePool* texture_pool_ = nullptr;
    core::ConfigCenter* config_center_ = nullptr;

    bool is_loaded_ = false;
    bool catalog_dirty_ = true;
    bool is_indexing_ = false;
    bool in_paint_pass_ = false;

    std::vector<FolderNode> folders_;
    std::vector<TopEntry> top_entries_;
    std::vector<DisplayRow> rows_;
    std::array<int32_t, 27> bucket_row_index_{};
    std::unordered_set<std::wstring> expanded_folder_keys_;

    float total_content_height_dip_ = 0.0f;
    float scroll_offset_dip_ = 0.0f;
    int32_t hovered_row_ = -1;
    int32_t pressed_row_ = -1;
    std::optional<ui::MouseButton> pressed_row_button_;
    int32_t selected_row_ = -1;
    size_t last_visible_first_ = 0;
    size_t last_visible_last_ = 0;

    bool jump_overlay_active_ = false;
    int32_t hovered_jump_tile_ = -1;
    int32_t pressed_jump_tile_ = -1;

    ui::InlineVerticalScrollbar scrollbar_;
    bool pointer_inside_ = false;
    PointF last_pointer_local_pos_dip_{};
    ui::SmoothScrollController smooth_scroll_;

    std::unordered_set<uint64_t> pending_icon_keys_;
    bool icon_repaint_queued_ = false;
    bool show_keyboard_focus_ring_ = false;

    ActivateAppCallback on_activate_app_;
    AppContextMenuCallback on_app_context_menu_;
    TabNavigateOutCallback on_tab_navigate_out_;
    NavigateUpCallback on_navigate_up_;
    RequestBackCallback on_request_back_;
};

} // namespace liteshell::modules
