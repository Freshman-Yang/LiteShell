#pragma once

#include "os/pch.h"
#include "ui/Widget.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/PopupMenuWindow.h"
#include "modules/file_manager/FileManagerStateStore.h"
#include "modules/file_manager/RecycleBinView.h"

namespace liteshell::modules::file_manager {

enum class ExplorerLocationKind : uint8_t {
    NormalFolder = 0,  // Writable physical folder or virtual Desktop folder
    SearchResults = 1, // Active DualTrackSearchEngine result view
    ThisPc = 2,        // Virtual "This PC" drives view
    RecycleBin = 3,    // Virtual "Recycle Bin" view
};

enum class ExplorerNewItemKind : uint8_t {
    Folder = 0,
    TextDocument = 1,
    MarkdownDocument = 2,
    Shortcut = 3,
};

struct ExplorerCommandBarState {
    ExplorerLocationKind location_kind = ExplorerLocationKind::NormalFolder;
    std::wstring current_path;
    size_t total_items = 0;
    size_t selected_count = 0;
    bool recycle_bin_has_any_items = false;
    std::wstring recycle_bin_original_drives;
    bool is_search_active = false;
    bool can_paste = false;
    bool can_rename = false;
    bool is_zip_archive = false;
    bool is_portable_device = false;
    bool is_read_only_volume = false;
    bool is_cloud_sync_scope = false;
    wchar_t ejectable_drive_letter = 0;
    std::wstring mountable_image_path;

    FileExplorerViewMode view_mode = FileExplorerViewMode::Details;
    shell_view::ShellSortField sort_field = shell_view::ShellSortField::Name;
    RecycleBinSortColumn recycle_sort_column = RecycleBinSortColumn::DateDeleted;
    bool sort_ascending = true;
    bool search_using_relevance_order = false;
    std::wstring search_query;

    bool show_item_checkboxes = false;
    bool show_file_extensions = true;
    bool show_hidden_files = false;
    bool preview_pane_open = false;
    bool show_command_bar = true;
    bool show_nav_pane = true;
    bool show_this_pc_quick_access = true;

    bool operator==(const ExplorerCommandBarState&) const noexcept = default;
};

// ============================================================================
// ExplorerCommandBar: Windows 11 24H2 Fluent Command Bar Row (42 DIP)
//   [+ 新建 ▾] | [剪切][复制][粘贴][重命名][删除] | [排序 ▾][查看 ▾] | [语境操作] | […]     [详细信息]
// ============================================================================

class ExplorerCommandBar : public ui::Widget {
public:
    using NewItemCallback = std::function<void(ExplorerNewItemKind kind)>;
    using MenuItemsBuilderCallback = std::function<std::vector<ui::PopupMenuItem>()>;
    using SimpleCommandCallback = std::function<void()>;
    using RestoreRecycleCallback = std::function<void(bool selected_only)>;
    using FolderSortCallback = std::function<void(shell_view::ShellSortField field, bool ascending)>;
    using RecycleSortCallback = std::function<void(RecycleBinSortColumn column, bool ascending)>;
    using ViewModeCallback = std::function<void(FileExplorerViewMode mode)>;
    using BoolToggleCallback = std::function<void(bool enabled)>;
    using EjectDriveCallback = std::function<void(wchar_t drive_letter)>;
    using MountImageCallback = std::function<void(const std::wstring& image_path)>;
    using SearchQueryCallback = std::function<void(std::wstring next_query)>;

    inline static constexpr float kBarHeightDip = 42.0f;
    inline static constexpr float kControlHeightDip = 32.0f;
    inline static constexpr float kIconBtnWidthDip = 34.0f;
    inline static constexpr float kDividerHeightDip = 18.0f;

    ExplorerCommandBar();
    ~ExplorerCommandBar() override = default;

    // Classifies any folder / virtual path into NormalFolder, ThisPc, or RecycleBin.
    [[nodiscard]] static ExplorerLocationKind ClassifyLocationPath(
        std::wstring_view path,
        bool is_search_results = false) noexcept;

    // Synchronizes toolbar enablement, labels, icons, and checkmarks.
    void SyncState(const ExplorerCommandBarState& state);
    [[nodiscard]] const ExplorerCommandBarState& GetState() const noexcept { return state_; }

    // Updates live clipboard paste capability (e.g. on WM_ACTIVATE or before painting).
    void RefreshPasteCapability(bool can_paste_files);
    void RefreshLocalizedText();

    // Menu builders (also used directly by dropdown & overflow menus).
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildNewMenuItems();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildSortMenuItems();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildViewMenuItems();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildSearchOptionsMenuItems();

    // Direct button accessors
    [[nodiscard]] ui::ButtonControl* GetNewButton() const noexcept { return btn_new_.get(); }
    [[nodiscard]] ui::ButtonControl* GetCutButton() const noexcept { return btn_cut_.get(); }
    [[nodiscard]] ui::ButtonControl* GetCopyButton() const noexcept { return btn_copy_.get(); }
    [[nodiscard]] ui::ButtonControl* GetPasteButton() const noexcept { return btn_paste_.get(); }
    [[nodiscard]] ui::ButtonControl* GetRenameButton() const noexcept { return btn_rename_.get(); }
    [[nodiscard]] ui::ButtonControl* GetDeleteButton() const noexcept { return btn_delete_.get(); }
    [[nodiscard]] ui::ButtonControl* GetSortButton() const noexcept { return btn_sort_.get(); }
    [[nodiscard]] ui::ButtonControl* GetViewButton() const noexcept { return btn_view_.get(); }
    [[nodiscard]] ui::ButtonControl* GetMoreButton() const noexcept { return btn_more_.get(); }
    [[nodiscard]] ui::ButtonControl* GetDetailsPaneButton() const noexcept { return btn_details_pane_.get(); }
    [[nodiscard]] ui::ButtonControl* GetEmptyRecycleBinButton() const noexcept { return btn_empty_bin_.get(); }
    [[nodiscard]] ui::ButtonControl* GetRestoreRecycleBinButton() const noexcept { return btn_restore_bin_.get(); }
    [[nodiscard]] ui::ButtonControl* GetEjectDriveButton() const noexcept { return btn_eject_.get(); }
    [[nodiscard]] ui::ButtonControl* GetMountImageButton() const noexcept { return btn_mount_.get(); }
    [[nodiscard]] ui::ButtonControl* GetSearchOptionsButton() const noexcept { return btn_search_options_.get(); }
    [[nodiscard]] ui::ButtonControl* GetCloseSearchButton() const noexcept { return btn_close_search_.get(); }
    [[nodiscard]] bool HasOverflowItems() const noexcept { return !overflow_slots_.empty(); }

    // Callbacks
    void SetNewMenuItemsBuilder(MenuItemsBuilderCallback cb) { new_menu_builder_ = std::move(cb); }
    void SetMoreMenuItemsBuilder(MenuItemsBuilderCallback cb) { more_menu_builder_ = std::move(cb); }
    void SetNavPaneDisplayMenuItemsBuilder(MenuItemsBuilderCallback cb) {
        nav_pane_display_menu_builder_ = std::move(cb);
    }
    void SetThisPcDisplayMenuItemsBuilder(MenuItemsBuilderCallback cb) {
        this_pc_display_menu_builder_ = std::move(cb);
    }
    void SetOnNewItemRequested(NewItemCallback cb) { on_new_item_ = std::move(cb); }
    void SetOnCutClicked(SimpleCommandCallback cb) { on_cut_ = std::move(cb); }
    void SetOnCopyClicked(SimpleCommandCallback cb) { on_copy_ = std::move(cb); }
    void SetOnPasteClicked(SimpleCommandCallback cb) { on_paste_ = std::move(cb); }
    void SetOnRenameClicked(SimpleCommandCallback cb) { on_rename_ = std::move(cb); }
    void SetOnDeleteClicked(SimpleCommandCallback cb) { on_delete_ = std::move(cb); }
    void SetOnEmptyRecycleBinClicked(SimpleCommandCallback cb) { on_empty_bin_ = std::move(cb); }
    void SetOnRestoreRecycleBinClicked(RestoreRecycleCallback cb) { on_restore_bin_ = std::move(cb); }
    void SetOnFolderSortChanged(FolderSortCallback cb) { on_folder_sort_ = std::move(cb); }
    void SetOnFolderSortRelevance(SimpleCommandCallback cb) { on_folder_sort_relevance_ = std::move(cb); }
    void SetOnRecycleSortChanged(RecycleSortCallback cb) { on_recycle_sort_ = std::move(cb); }
    void SetOnViewModeChanged(ViewModeCallback cb) { on_view_mode_ = std::move(cb); }
    void SetOnToggleItemCheckboxes(BoolToggleCallback cb) { on_toggle_checkboxes_ = std::move(cb); }
    void SetOnToggleFileExtensions(BoolToggleCallback cb) { on_toggle_ext_ = std::move(cb); }
    void SetOnToggleHiddenFiles(BoolToggleCallback cb) { on_toggle_hidden_ = std::move(cb); }
    void SetOnTogglePreviewPane(BoolToggleCallback cb) { on_toggle_preview_ = std::move(cb); }
    void SetOnToggleCommandBar(BoolToggleCallback cb) { on_toggle_command_bar_ = std::move(cb); }
    void SetOnToggleNavPane(BoolToggleCallback cb) { on_toggle_nav_pane_ = std::move(cb); }
    void SetOnToggleThisPcQuickAccess(BoolToggleCallback cb) {
        on_toggle_this_pc_quick_access_ = std::move(cb);
    }
    void SetOnEjectDriveClicked(EjectDriveCallback cb) { on_eject_drive_ = std::move(cb); }
    void SetOnMountImageClicked(MountImageCallback cb) { on_mount_image_ = std::move(cb); }
    void SetOnSearchQueryModified(SearchQueryCallback cb) { on_search_query_modified_ = std::move(cb); }
    void SetOnCloseSearchClicked(SimpleCommandCallback cb) { on_close_search_ = std::move(cb); }
    void SetOnEscapeToContent(SimpleCommandCallback cb) { on_escape_to_content_ = std::move(cb); }

    void FocusFromKeyboard(bool from_end = false);

    // Widget overrides
    [[nodiscard]] bool PreservesFocusOnMouseDown() const noexcept override { return true; }
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnPaintOverlay(const ui::PaintContext& ctx) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    enum class CommandSlot : uint8_t {
        New = 0,
        Cut = 1,
        Copy = 2,
        Paste = 3,
        Rename = 4,
        Delete = 5,
        Sort = 6,
        View = 7,
        Eject = 8,
        Mount = 9,
        EmptyBin = 10,
        RestoreBin = 11,
        SearchOptions = 12,
        CloseSearch = 13,
    };

    void ApplyStateToButtons();
    [[nodiscard]] std::vector<ui::ButtonControl*> CollectNavigableButtons() const;
    void EnsureValidFocusedButton(bool prefer_last = false);
    [[nodiscard]] float MeasureButtonWidthDip(
        const std::shared_ptr<ui::ButtonControl>& btn,
        bool icon_only,
        float icon_glyph_dip = 15.0f) const;
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildMoreMenuItems();
    [[nodiscard]] RectI ComputeButtonScreenRect(const ui::ButtonControl* btn) const noexcept;
    void OpenDropdownForButton(ui::ButtonControl* anchor_btn, std::vector<ui::PopupMenuItem> items);
    [[nodiscard]] ui::PopupMenuPlacement ComputeButtonPopupPlacement(
        ui::ButtonControl* anchor_btn,
        ui::PopupMenuAlignHorizontal h_align) const;

    ExplorerCommandBarState state_{};

    std::shared_ptr<ui::ButtonControl> btn_new_;
    std::shared_ptr<ui::ButtonControl> btn_cut_;
    std::shared_ptr<ui::ButtonControl> btn_copy_;
    std::shared_ptr<ui::ButtonControl> btn_paste_;
    std::shared_ptr<ui::ButtonControl> btn_rename_;
    std::shared_ptr<ui::ButtonControl> btn_delete_;

    std::shared_ptr<ui::ButtonControl> btn_sort_;
    std::shared_ptr<ui::ButtonControl> btn_view_;

    // Contextual actions (placed after View)
    std::shared_ptr<ui::ButtonControl> btn_eject_;
    std::shared_ptr<ui::ButtonControl> btn_mount_;
    std::shared_ptr<ui::ButtonControl> btn_empty_bin_;
    std::shared_ptr<ui::ButtonControl> btn_restore_bin_;
    std::shared_ptr<ui::ButtonControl> btn_search_options_;
    std::shared_ptr<ui::ButtonControl> btn_close_search_;

    // Trailing '...' (curated common actions + narrow overflow) and far-right Details/Preview toggle
    std::shared_ptr<ui::ButtonControl> btn_more_;
    std::shared_ptr<ui::ButtonControl> btn_details_pane_;

    std::vector<float> divider_x_positions_;
    std::vector<CommandSlot> overflow_slots_;
    ui::ButtonControl* focused_button_ = nullptr;
    ui::ButtonControl* active_dropdown_btn_ = nullptr;

    MenuItemsBuilderCallback new_menu_builder_;
    MenuItemsBuilderCallback more_menu_builder_;
    MenuItemsBuilderCallback nav_pane_display_menu_builder_;
    MenuItemsBuilderCallback this_pc_display_menu_builder_;
    NewItemCallback on_new_item_;
    SimpleCommandCallback on_cut_;
    SimpleCommandCallback on_copy_;
    SimpleCommandCallback on_paste_;
    SimpleCommandCallback on_rename_;
    SimpleCommandCallback on_delete_;
    SimpleCommandCallback on_empty_bin_;
    RestoreRecycleCallback on_restore_bin_;
    FolderSortCallback on_folder_sort_;
    SimpleCommandCallback on_folder_sort_relevance_;
    RecycleSortCallback on_recycle_sort_;
    ViewModeCallback on_view_mode_;
    BoolToggleCallback on_toggle_checkboxes_;
    BoolToggleCallback on_toggle_ext_;
    BoolToggleCallback on_toggle_hidden_;
    BoolToggleCallback on_toggle_preview_;
    BoolToggleCallback on_toggle_command_bar_;
    BoolToggleCallback on_toggle_nav_pane_;
    BoolToggleCallback on_toggle_this_pc_quick_access_;
    EjectDriveCallback on_eject_drive_;
    MountImageCallback on_mount_image_;
    SearchQueryCallback on_search_query_modified_;
    SimpleCommandCallback on_close_search_;
    SimpleCommandCallback on_escape_to_content_;
};

} // namespace liteshell::modules::file_manager
