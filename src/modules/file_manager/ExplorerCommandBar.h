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
    bool can_paste = false;
    bool can_rename = false;

    FileExplorerViewMode view_mode = FileExplorerViewMode::Details;
    shell_view::ShellSortField sort_field = shell_view::ShellSortField::Name;
    RecycleBinSortColumn recycle_sort_column = RecycleBinSortColumn::DateDeleted;
    bool sort_ascending = true;

    bool show_file_extensions = true;
    bool show_hidden_files = false;
    bool preview_pane_open = false;

    bool operator==(const ExplorerCommandBarState&) const noexcept = default;
};

// ============================================================================
// ExplorerCommandBar: Windows 11 24H2 Fluent Command Bar Row (42 DIP)
//   [+ 新建 ▾] | [剪切][复制][粘贴][重命名][删除] | [清空回收站][还原...] | [排序 ▾][查看 ▾] ... [••• 操作]
// ============================================================================

class ExplorerCommandBar : public ui::Widget {
public:
    using NewItemCallback = std::function<void(ExplorerNewItemKind kind)>;
    using SimpleCommandCallback = std::function<void()>;
    using RestoreRecycleCallback = std::function<void(bool selected_only)>;
    using FolderSortCallback = std::function<void(shell_view::ShellSortField field, bool ascending)>;
    using RecycleSortCallback = std::function<void(RecycleBinSortColumn column, bool ascending)>;
    using ViewModeCallback = std::function<void(FileExplorerViewMode mode)>;
    using BoolToggleCallback = std::function<void(bool enabled)>;
    using ActionsMenuCallback = std::function<void(const ui::PopupMenuPlacement& placement)>;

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

    // Testable menu builders (also used directly by dropdown buttons).
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildNewMenuItems();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildSortMenuItems();
    [[nodiscard]] std::vector<ui::PopupMenuItem> BuildViewMenuItems();

    // Direct button accessors for unit tests & keyboard automation
    [[nodiscard]] ui::ButtonControl* GetNewButton() const noexcept { return btn_new_.get(); }
    [[nodiscard]] ui::ButtonControl* GetCutButton() const noexcept { return btn_cut_.get(); }
    [[nodiscard]] ui::ButtonControl* GetCopyButton() const noexcept { return btn_copy_.get(); }
    [[nodiscard]] ui::ButtonControl* GetPasteButton() const noexcept { return btn_paste_.get(); }
    [[nodiscard]] ui::ButtonControl* GetRenameButton() const noexcept { return btn_rename_.get(); }
    [[nodiscard]] ui::ButtonControl* GetDeleteButton() const noexcept { return btn_delete_.get(); }
    [[nodiscard]] ui::ButtonControl* GetSortButton() const noexcept { return btn_sort_.get(); }
    [[nodiscard]] ui::ButtonControl* GetViewButton() const noexcept { return btn_view_.get(); }
    [[nodiscard]] ui::ButtonControl* GetActionsButton() const noexcept { return btn_actions_.get(); }
    [[nodiscard]] ui::ButtonControl* GetEmptyRecycleBinButton() const noexcept { return btn_empty_bin_.get(); }
    [[nodiscard]] ui::ButtonControl* GetRestoreRecycleBinButton() const noexcept { return btn_restore_bin_.get(); }

    // Callbacks
    void SetOnNewItemRequested(NewItemCallback cb) { on_new_item_ = std::move(cb); }
    void SetOnCutClicked(SimpleCommandCallback cb) { on_cut_ = std::move(cb); }
    void SetOnCopyClicked(SimpleCommandCallback cb) { on_copy_ = std::move(cb); }
    void SetOnPasteClicked(SimpleCommandCallback cb) { on_paste_ = std::move(cb); }
    void SetOnRenameClicked(SimpleCommandCallback cb) { on_rename_ = std::move(cb); }
    void SetOnDeleteClicked(SimpleCommandCallback cb) { on_delete_ = std::move(cb); }
    void SetOnEmptyRecycleBinClicked(SimpleCommandCallback cb) { on_empty_bin_ = std::move(cb); }
    void SetOnRestoreRecycleBinClicked(RestoreRecycleCallback cb) { on_restore_bin_ = std::move(cb); }
    void SetOnFolderSortChanged(FolderSortCallback cb) { on_folder_sort_ = std::move(cb); }
    void SetOnRecycleSortChanged(RecycleSortCallback cb) { on_recycle_sort_ = std::move(cb); }
    void SetOnViewModeChanged(ViewModeCallback cb) { on_view_mode_ = std::move(cb); }
    void SetOnToggleFileExtensions(BoolToggleCallback cb) { on_toggle_ext_ = std::move(cb); }
    void SetOnToggleHiddenFiles(BoolToggleCallback cb) { on_toggle_hidden_ = std::move(cb); }
    void SetOnTogglePreviewPane(BoolToggleCallback cb) { on_toggle_preview_ = std::move(cb); }
    void SetOnActionsClicked(ActionsMenuCallback cb) { on_actions_ = std::move(cb); }

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnPaintOverlay(const ui::PaintContext& ctx) override;

private:
    void ApplyStateToButtons();
    void OpenDropdownForButton(ui::ButtonControl* anchor_btn, std::vector<ui::PopupMenuItem> items);
    [[nodiscard]] ui::PopupMenuPlacement ComputeButtonPopupPlacement(
        ui::ButtonControl* anchor_btn,
        ui::PopupMenuAlignHorizontal h_align) const noexcept;

    ExplorerCommandBarState state_{};

    std::shared_ptr<ui::ButtonControl> btn_new_;
    std::shared_ptr<ui::ButtonControl> btn_cut_;
    std::shared_ptr<ui::ButtonControl> btn_copy_;
    std::shared_ptr<ui::ButtonControl> btn_paste_;
    std::shared_ptr<ui::ButtonControl> btn_rename_;
    std::shared_ptr<ui::ButtonControl> btn_delete_;

    // Contextual Recycle Bin buttons
    std::shared_ptr<ui::ButtonControl> btn_empty_bin_;
    std::shared_ptr<ui::ButtonControl> btn_restore_bin_;

    std::shared_ptr<ui::ButtonControl> btn_sort_;
    std::shared_ptr<ui::ButtonControl> btn_view_;
    std::shared_ptr<ui::ButtonControl> btn_actions_;

    std::vector<float> divider_x_positions_;

    NewItemCallback on_new_item_;
    SimpleCommandCallback on_cut_;
    SimpleCommandCallback on_copy_;
    SimpleCommandCallback on_paste_;
    SimpleCommandCallback on_rename_;
    SimpleCommandCallback on_delete_;
    SimpleCommandCallback on_empty_bin_;
    RestoreRecycleCallback on_restore_bin_;
    FolderSortCallback on_folder_sort_;
    RecycleSortCallback on_recycle_sort_;
    ViewModeCallback on_view_mode_;
    BoolToggleCallback on_toggle_ext_;
    BoolToggleCallback on_toggle_hidden_;
    BoolToggleCallback on_toggle_preview_;
    ActionsMenuCallback on_actions_;
};

} // namespace liteshell::modules::file_manager
