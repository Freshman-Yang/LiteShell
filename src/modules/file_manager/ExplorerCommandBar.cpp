#include "os/pch.h"
#include "os/system/DriveStorageUtils.h"
#include "modules/file_manager/ExplorerCommandBar.h"
#include "modules/file_manager/DualTrackSearchEngine.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "shell_view/PortableDeviceManager.h"

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] std::shared_ptr<ui::ButtonControl> MakeIconCmdButton(
    FluentIconGlyph glyph,
    std::wstring tooltip) {
    auto btn = std::make_shared<ui::ButtonControl>(L"", ui::ButtonVisualStyle::Subtle);
    btn->SetContentLayout(ui::ButtonContentLayout::IconOnly);
    btn->SetIconGlyph(glyph, 16.0f);
    btn->SetCornerRadius(6.0f);
    btn->SetFocusable(false);
    btn->SetTooltipText(std::move(tooltip));
    return btn;
}

[[nodiscard]] std::shared_ptr<ui::ButtonControl> MakeDropdownCmdButton(
    FluentIconGlyph glyph,
    std::wstring label,
    std::wstring tooltip,
    bool reserve_right_chevron = true) {
    auto btn = std::make_shared<ui::ButtonControl>(std::move(label), ui::ButtonVisualStyle::Subtle);
    btn->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn->SetIconGlyph(glyph, 15.0f);
    btn->SetIconTextGap(6.0f);
    btn->SetCornerRadius(6.0f);
    // Reserve right padding for the crisp trailing 'v' chevron drawn in OnPaintOverlay
    btn->SetPadding(ThicknessF{10.0f, 0.0f, reserve_right_chevron ? 24.0f : 10.0f, 0.0f});
    btn->SetFocusable(false);
    btn->SetTooltipText(std::move(tooltip));
    return btn;
}

} // namespace

ExplorerLocationKind ExplorerCommandBar::ClassifyLocationPath(
    std::wstring_view path,
    bool is_search_results) noexcept {
    if (is_search_results) {
        return ExplorerLocationKind::SearchResults;
    }
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);
    if (stripped.empty() ||
        stripped == shell_view::kVirtualPathThisPc ||
        stripped == shell_view::kClsidThisPc ||
        stripped == L"shell:ThisPCDesktopFolder" ||
        stripped == L"此电脑" ||
        stripped == L"本機" ||
        stripped == L"此電腦" ||
        stripped == L"This PC") {
        return ExplorerLocationKind::ThisPc;
    }
    if (stripped == shell_view::kVirtualPathRecycleBin ||
        stripped == shell_view::kClsidRecycleBin ||
        stripped == L"回收站" ||
        stripped == L"資源回收筒" ||
        stripped == L"Recycle Bin") {
        return ExplorerLocationKind::RecycleBin;
    }
    if (stripped == shell_view::kVirtualPathNetwork ||
        stripped == shell_view::kClsidNetwork ||
        shell_view::IsLinuxWslRootPath(stripped) ||
        shell_view::IsUncHostRootPath(stripped) ||
        shell_view::PortableDeviceManager::IsPortableDeviceRootPath(stripped)) {
        return ExplorerLocationKind::ThisPc;
    }
    return ExplorerLocationKind::NormalFolder;
}

ExplorerCommandBar::ExplorerCommandBar() {
    SetId("filemgr.command_bar");
    SetFocusable(true);
    MutableLayoutConstraint().preferred_height_dip = kBarHeightDip;

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // 1. '+ 新建 ▾' ('New') dropdown button (unified Fluent line icon style)
    btn_new_ = MakeDropdownCmdButton(
        FluentIconGlyph::Add,
        is_en ? L"New" : ZhUiC(L"新建"),
        is_en ? L"Create a new item in the current location" : ZhUiC(L"在当前位置新建项目"));
    btn_new_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildNewMenuItems());
    });

    // 2. Crisp Fluent Icon Edit Buttons
    btn_cut_ = MakeIconCmdButton(FluentIconGlyph::Cut, is_en ? L"Cut (Ctrl+X)" : ZhUiC(L"剪切 (Ctrl+X)"));
    btn_copy_ = MakeIconCmdButton(FluentIconGlyph::Copy, is_en ? L"Copy (Ctrl+C)" : ZhUiC(L"复制 (Ctrl+C)"));
    btn_paste_ = MakeIconCmdButton(FluentIconGlyph::Paste, is_en ? L"Paste (Ctrl+V)" : ZhUiC(L"粘贴 (Ctrl+V)"));
    btn_rename_ = MakeIconCmdButton(FluentIconGlyph::Rename, is_en ? L"Rename (F2)" : ZhUiC(L"重命名 (F2)"));
    btn_delete_ = MakeIconCmdButton(FluentIconGlyph::Delete, is_en ? L"Delete (Del)" : ZhUiC(L"删除 (Del)"));

    btn_cut_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_cut_) on_cut_();
    });
    btn_copy_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_copy_) on_copy_();
    });
    btn_paste_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_paste_) on_paste_();
    });
    btn_rename_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_rename_) on_rename_();
    });
    btn_delete_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_delete_) on_delete_();
    });

    // 3. '排序 ▾' ('Sort') & '查看 ▾' ('View') dropdown buttons
    btn_sort_ = MakeDropdownCmdButton(
        FluentIconGlyph::Sort,
        is_en ? L"Sort" : ZhUiC(L"排序"),
        is_en ? L"Sort and group options" : ZhUiC(L"排序方式与顺序"));
    btn_sort_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildSortMenuItems());
    });

    btn_view_ = MakeDropdownCmdButton(
        FluentIconGlyph::ViewList,
        is_en ? L"View" : ZhUiC(L"查看"),
        is_en ? L"Layout and view options" : ZhUiC(L"布局与显示选项"));
    btn_view_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildViewMenuItems());
    });

    // 4. Contextual USB / Recycle Bin buttons (positioned after 'View')
    btn_eject_ = MakeDropdownCmdButton(
        FluentIconGlyph::Eject,
        is_en ? L"Eject" : ZhUiC(L"弹出"),
        is_en ? L"Eject removable drive" : ZhUiC(L"弹出可移动驱动器"),
        false);
    btn_eject_->SetVisible(false);
    btn_eject_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_eject_drive_ && state_.ejectable_drive_letter != 0) {
            on_eject_drive_(state_.ejectable_drive_letter);
        }
    });

    btn_mount_ = MakeDropdownCmdButton(
        FluentIconGlyph::OpticalDisc,
        is_en ? L"Mount" : ZhUiC(L"装载"),
        is_en ? L"Mount disc image" : ZhUiC(L"装载磁盘镜像"),
        false);
    btn_mount_->SetVisible(false);
    btn_mount_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_mount_image_ && !state_.mountable_image_path.empty()) {
            on_mount_image_(state_.mountable_image_path);
        }
    });

    btn_empty_bin_ = MakeDropdownCmdButton(
        FluentIconGlyph::Delete,
        std::wstring(Tr(StringId::FileMgrEmptyRecycleBin)),
        is_en ? L"Permanently delete all items in the Recycle Bin" : ZhUiC(L"永久清空回收站中的所有项目"),
        false);
    btn_empty_bin_->SetVisible(false);
    btn_empty_bin_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_empty_bin_) on_empty_bin_();
    });

    btn_restore_bin_ = MakeDropdownCmdButton(
        FluentIconGlyph::Revert,
        is_en ? L"Restore all items" : ZhUiC(L"还原所有项目"),
        is_en ? L"Restore items to their original locations" : ZhUiC(L"将项目还原到原始位置"),
        false);
    btn_restore_bin_->SetVisible(false);
    btn_restore_bin_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_restore_bin_) on_restore_bin_(state_.selected_count > 0);
    });

    btn_search_options_ = MakeDropdownCmdButton(
        FluentIconGlyph::Filter,
        is_en ? L"Search options" : ZhUiC(L"搜索选项"),
        is_en ? L"Filter search results" : ZhUiC(L"按范围、类型、日期与大小筛选结果"));
    btn_search_options_->SetVisible(false);
    btn_search_options_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildSearchOptionsMenuItems());
    });

    btn_close_search_ = MakeDropdownCmdButton(
        FluentIconGlyph::Cancel,
        is_en ? L"Close search" : ZhUiC(L"关闭搜索"),
        is_en ? L"Clear search and return to folder" : ZhUiC(L"清除搜索并返回当前位置"),
        false);
    btn_close_search_->SetVisible(false);
    btn_close_search_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_close_search_) on_close_search_();
    });

    // 5. Trailing '...' ('See more') button after left groups (holds overflow + curated actions)
    btn_more_ = MakeIconCmdButton(
        FluentIconGlyph::More,
        is_en ? L"See more" : ZhUiC(L"查看更多"));
    btn_more_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildMoreMenuItems());
    });

    // 6. Far-right '预览窗格' ('Preview pane') toggle button
    btn_details_pane_ = MakeDropdownCmdButton(
        FluentIconGlyph::PreviewPane,
        is_en ? L"Preview pane" : ZhUiC(L"预览窗格"),
        is_en ? L"Preview pane (Alt+P)" : ZhUiC(L"预览窗格 (Alt+P)"),
        false);
    btn_details_pane_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_toggle_preview_) {
            on_toggle_preview_(!state_.preview_pane_open);
        }
    });

    AddChild(btn_new_);
    AddChild(btn_cut_);
    AddChild(btn_copy_);
    AddChild(btn_paste_);
    AddChild(btn_rename_);
    AddChild(btn_delete_);
    AddChild(btn_sort_);
    AddChild(btn_view_);
    AddChild(btn_eject_);
    AddChild(btn_mount_);
    AddChild(btn_empty_bin_);
    AddChild(btn_restore_bin_);
    AddChild(btn_search_options_);
    AddChild(btn_close_search_);
    AddChild(btn_more_);
    AddChild(btn_details_pane_);

    ApplyStateToButtons();
}

void ExplorerCommandBar::SyncState(const ExplorerCommandBarState& state) {
    const bool layout_changed =
        (state_.location_kind != state.location_kind) ||
        (state_.is_search_active != state.is_search_active) ||
        ((state_.location_kind == ExplorerLocationKind::RecycleBin) &&
         ((state_.selected_count > 0) != (state.selected_count > 0))) ||
        (state_.ejectable_drive_letter != state.ejectable_drive_letter) ||
        (state_.mountable_image_path.empty() != state.mountable_image_path.empty()) ||
        (state_.is_zip_archive != state.is_zip_archive);
    const bool visual_changed =
        layout_changed ||
        (state_.mountable_image_path != state.mountable_image_path) ||
        ((state_.selected_count > 0) != (state.selected_count > 0)) ||
        (state_.can_paste != state.can_paste) ||
        (state_.can_rename != state.can_rename) ||
        (state_.is_read_only_volume != state.is_read_only_volume) ||
        ((state_.view_mode == FileExplorerViewMode::Details) !=
         (state.view_mode == FileExplorerViewMode::Details)) ||
        ((state_.location_kind == ExplorerLocationKind::RecycleBin) &&
         (((state_.total_items > 0) != (state.total_items > 0)) ||
          (state_.recycle_bin_has_any_items != state.recycle_bin_has_any_items))) ||
        ((state_.is_search_active || state.is_search_active) &&
         (state_.search_query != state.search_query)) ||
        (state_.preview_pane_open != state.preview_pane_open);
    state_ = state;
    if (!visual_changed) {
        return;
    }
    ApplyStateToButtons();
    if (layout_changed && !GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void ExplorerCommandBar::RefreshPasteCapability(bool can_paste_files) {
    if (state_.can_paste != can_paste_files) {
        state_.can_paste = can_paste_files;
        ApplyStateToButtons();
        Invalidate();
    }
}

void ExplorerCommandBar::RefreshLocalizedText() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    if (btn_new_) {
        btn_new_->SetText(is_en ? L"New" : ZhUiC(L"新建"));
        btn_new_->SetTooltipText(
            is_en ? L"Create a new item in the current location" : ZhUiC(L"在当前位置新建项目"));
    }
    if (btn_cut_) btn_cut_->SetTooltipText(is_en ? L"Cut (Ctrl+X)" : ZhUiC(L"剪切 (Ctrl+X)"));
    if (btn_copy_) btn_copy_->SetTooltipText(is_en ? L"Copy (Ctrl+C)" : ZhUiC(L"复制 (Ctrl+C)"));
    if (btn_paste_) btn_paste_->SetTooltipText(is_en ? L"Paste (Ctrl+V)" : ZhUiC(L"粘贴 (Ctrl+V)"));
    if (btn_rename_) btn_rename_->SetTooltipText(is_en ? L"Rename (F2)" : ZhUiC(L"重命名 (F2)"));
    if (btn_delete_) btn_delete_->SetTooltipText(is_en ? L"Delete (Del)" : ZhUiC(L"删除 (Del)"));
    if (btn_sort_) {
        btn_sort_->SetText(is_en ? L"Sort" : ZhUiC(L"排序"));
        btn_sort_->SetTooltipText(is_en ? L"Sort and group options" : ZhUiC(L"排序方式与顺序"));
    }
    if (btn_view_) {
        btn_view_->SetText(is_en ? L"View" : ZhUiC(L"查看"));
        btn_view_->SetTooltipText(is_en ? L"Layout and view options" : ZhUiC(L"布局与显示选项"));
    }
    if (btn_eject_) {
        btn_eject_->SetText(is_en ? L"Eject" : ZhUiC(L"弹出"));
    }
    if (btn_mount_) {
        btn_mount_->SetText(is_en ? L"Mount" : ZhUiC(L"装载"));
        btn_mount_->SetTooltipText(
            is_en ? L"Mount disc image" : ZhUiC(L"装载磁盘镜像"));
    }
    if (btn_empty_bin_) {
        btn_empty_bin_->SetText(std::wstring(Tr(StringId::FileMgrEmptyRecycleBin)));
        btn_empty_bin_->SetTooltipText(
            is_en ? L"Permanently delete all items in the Recycle Bin" : ZhUiC(L"永久清空回收站中的所有项目"));
    }
    if (btn_restore_bin_) {
        btn_restore_bin_->SetTooltipText(
            is_en ? L"Restore items to their original locations" : ZhUiC(L"将项目还原到原始位置"));
    }
    if (btn_search_options_) {
        btn_search_options_->SetText(is_en ? L"Search options" : ZhUiC(L"搜索选项"));
        btn_search_options_->SetTooltipText(
            is_en ? L"Filter search results" : ZhUiC(L"按范围、类型、日期与大小筛选结果"));
    }
    if (btn_close_search_) {
        btn_close_search_->SetText(is_en ? L"Close search" : ZhUiC(L"关闭搜索"));
        btn_close_search_->SetTooltipText(
            is_en ? L"Clear search and return to folder" : ZhUiC(L"清除搜索并返回当前位置"));
    }
    if (btn_more_) {
        btn_more_->SetTooltipText(is_en ? L"See more" : ZhUiC(L"查看更多"));
    }
    if (btn_details_pane_) {
        btn_details_pane_->SetText(is_en ? L"Preview pane" : ZhUiC(L"预览窗格"));
        btn_details_pane_->SetTooltipText(
            is_en ? L"Preview pane (Alt+P)" : ZhUiC(L"预览窗格 (Alt+P)"));
    }
    ApplyStateToButtons();
    if (!GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void ExplorerCommandBar::ApplyStateToButtons() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const ExplorerLocationKind loc = state_.location_kind;
    const bool is_normal = (loc == ExplorerLocationKind::NormalFolder);
    const bool is_search = (loc == ExplorerLocationKind::SearchResults);
    const bool is_recycle = (loc == ExplorerLocationKind::RecycleBin);
    const bool is_writable_normal = is_normal && !state_.is_zip_archive && !state_.is_read_only_volume;
    const bool has_sel = (state_.selected_count > 0);
    const bool has_eject = (state_.ejectable_drive_letter != 0);
    const bool has_mount = !state_.mountable_image_path.empty();
    const bool supports_preview = (is_normal || is_search);

    if (btn_new_) {
        btn_new_->SetEnabled(is_writable_normal);
    }
    if (btn_cut_) {
        btn_cut_->SetEnabled(((is_writable_normal && !state_.is_portable_device) || is_search || is_recycle) && has_sel);
    }
    if (btn_copy_) {
        btn_copy_->SetEnabled((is_normal || is_search) && has_sel);
    }
    if (btn_paste_) {
        btn_paste_->SetEnabled(is_writable_normal && state_.can_paste);
    }
    if (btn_rename_) {
        btn_rename_->SetEnabled(!state_.is_zip_archive && !state_.is_read_only_volume && state_.can_rename);
    }
    if (btn_delete_) {
        btn_delete_->SetEnabled((is_writable_normal || is_search || is_recycle) && has_sel);
    }

    if (btn_sort_) {
        btn_sort_->SetEnabled(is_normal || is_search || is_recycle);
    }
    if (btn_view_) {
        btn_view_->SetEnabled(true);
        btn_view_->SetIconGlyph(
            (state_.view_mode == FileExplorerViewMode::Details)
                ? FluentIconGlyph::ViewList
                : FluentIconGlyph::ViewGrid,
            15.0f);
    }

    if (btn_eject_) {
        btn_eject_->SetEnabled(has_eject);
        if (has_eject) {
            const wchar_t drv = state_.ejectable_drive_letter;
            btn_eject_->SetTooltipText(
                is_en
                    ? (std::wstring(L"Eject drive (") + drv + L":)")
                    : (std::wstring(ZhUiC(L"弹出驱动器 (")) + drv + L":)"));
        }
    }
    if (btn_mount_) {
        btn_mount_->SetEnabled(has_mount);
        if (has_mount) {
            const bool is_vhd = os::DriveStorageUtils::IsVhdImagePath(state_.mountable_image_path);
            btn_mount_->SetIconGlyph(
                is_vhd ? FluentIconGlyph::HardDrive : FluentIconGlyph::OpticalDisc,
                15.0f);
            btn_mount_->SetTooltipText(
                is_en
                    ? (is_vhd ? L"Mount virtual hard disk" : L"Mount disc image")
                    : std::wstring(ZhUiC(is_vhd ? L"装载虚拟硬盘" : L"装载磁盘镜像")));
        }
    }
    if (btn_empty_bin_) {
        btn_empty_bin_->SetEnabled(is_recycle && state_.recycle_bin_has_any_items);
    }
    if (btn_restore_bin_) {
        btn_restore_bin_->SetEnabled(is_recycle && state_.total_items > 0);
        btn_restore_bin_->SetText(
            has_sel
                ? (is_en ? L"Restore selected" : ZhUiC(L"还原选定项目"))
                : (is_en ? L"Restore all items" : ZhUiC(L"还原所有项目")));
    }
    const bool has_search_actions = is_search || (is_recycle && state_.is_search_active);
    if (btn_search_options_) {
        btn_search_options_->SetEnabled(has_search_actions);
        const auto summary = has_search_actions
            ? DualTrackSearchEngine::SummarizeFiltersForUi(state_.search_query, is_recycle)
            : SearchFilterUiSummary{};
        const bool active = summary.HasAnyFilter();
        btn_search_options_->SetChecked(active);
        btn_search_options_->SetIconBrushRole(
            active ? std::optional<ThemeBrushRole>(ThemeBrushRole::AccentTextFill) : std::nullopt);
        if (active) {
            btn_search_options_->SetTooltipText(
                is_en
                    ? (L"Search options (" + std::to_wstring(summary.active_filter_count) + L" active)")
                    : (std::wstring(ZhUiC(L"搜索选项（已启用 ")) +
                       std::to_wstring(summary.active_filter_count) +
                       ZhUiC(L" 项）")));
        } else if (is_recycle) {
            btn_search_options_->SetTooltipText(
                is_en
                    ? L"Filter by kind, date deleted, and size"
                    : ZhUiC(L"按类型、删除日期与大小筛选结果"));
        } else {
            btn_search_options_->SetTooltipText(
                is_en ? L"Filter search results" : ZhUiC(L"按范围、类型、日期与大小筛选结果"));
        }
    }
    if (btn_close_search_) {
        btn_close_search_->SetEnabled(has_search_actions);
        btn_close_search_->SetTooltipText(
            is_recycle
                ? (is_en ? L"Clear search and return to Recycle Bin" : ZhUiC(L"清除搜索并返回回收站"))
                : (is_en ? L"Clear search and return to folder" : ZhUiC(L"清除搜索并返回当前位置")));
    }

    if (btn_details_pane_) {
        btn_details_pane_->SetEnabled(supports_preview);
        btn_details_pane_->SetChecked(supports_preview && state_.preview_pane_open);
    }
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildNewMenuItems() {
    const bool enabled = (state_.location_kind == ExplorerLocationKind::NormalFolder) && !state_.is_zip_archive;
    if (enabled && new_menu_builder_) {
        auto rich_items = new_menu_builder_();
        if (!rich_items.empty()) {
            return rich_items;
        }
    }

    // Fallback when no external NativeContextMenuHost builder is bound
    std::vector<ui::PopupMenuItem> items;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    auto make_item = [&](std::wstring label,
                         std::wstring hint,
                         FluentIconGlyph icon,
                         ExplorerNewItemKind kind) {
        ui::PopupMenuItem item{};
        item.label = std::move(label);
        item.shortcut_hint = std::move(hint);
        item.icon = icon;
        item.is_enabled = enabled;
        item.on_invoke = [this, weak_self, kind]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_new_item_) {
                    on_new_item_(kind);
                }
            }
        };
        return item;
    };

    items.push_back(make_item(
        is_en ? L"Folder" : ZhUiC(L"文件夹"),
        L"Ctrl+Shift+N",
        FluentIconGlyph::NewFolder,
        ExplorerNewItemKind::Folder));
    items.push_back(make_item(
        is_en ? L"Shortcut" : ZhUiC(L"快捷方式"),
        {},
        FluentIconGlyph::ShortcutArrow,
        ExplorerNewItemKind::Shortcut));
    items.push_back(ui::PopupMenuItem::Separator());
    items.push_back(make_item(
        is_en ? L"Text Document" : ZhUiC(L"文本文档"),
        L".txt",
        FluentIconGlyph::Document,
        ExplorerNewItemKind::TextDocument));
    return items;
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildSortMenuItems() {
    std::vector<ui::PopupMenuItem> items;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    if (state_.location_kind == ExplorerLocationKind::RecycleBin) {
        struct RbColSpec {
            RecycleBinSortColumn col;
            std::wstring label;
        };
        const std::array<RbColSpec, 5> rb_cols = {{
            {RecycleBinSortColumn::Name, std::wstring(Tr(StringId::FileMgrColName))},
            {RecycleBinSortColumn::OriginalLocation, is_en ? L"Original location" : ZhUiC(L"原位置")},
            {RecycleBinSortColumn::DateDeleted, is_en ? L"Date deleted" : ZhUiC(L"删除日期")},
            {RecycleBinSortColumn::Size, std::wstring(Tr(StringId::FileMgrColSize))},
            {RecycleBinSortColumn::ItemType, is_en ? L"Item type" : ZhUiC(L"项目类型")},
        }};

        for (const auto& spec : rb_cols) {
            ui::PopupMenuItem item{};
            item.label = spec.label;
            item.is_checked = (state_.recycle_sort_column == spec.col);
            item.is_radio_check = true;
            const RecycleBinSortColumn target_col = spec.col;
            const bool cur_asc = state_.sort_ascending;
            item.on_invoke = [this, weak_self, target_col, cur_asc]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_recycle_sort_) {
                        on_recycle_sort_(target_col, cur_asc);
                    }
                }
            };
            items.push_back(std::move(item));
        }

        items.push_back(ui::PopupMenuItem::Separator());
        for (bool asc : {true, false}) {
            ui::PopupMenuItem dir_item{};
            dir_item.label = asc ? (is_en ? L"Ascending" : ZhUiC(L"递增"))
                                 : (is_en ? L"Descending" : ZhUiC(L"递减"));
            dir_item.is_checked = (state_.sort_ascending == asc);
            dir_item.is_radio_check = true;
            const RecycleBinSortColumn cur_col = state_.recycle_sort_column;
            dir_item.on_invoke = [this, weak_self, cur_col, asc]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_recycle_sort_) {
                        on_recycle_sort_(cur_col, asc);
                    }
                }
            };
            items.push_back(std::move(dir_item));
        }
        return items;
    }

    const bool can_sort =
        (state_.location_kind == ExplorerLocationKind::NormalFolder ||
         state_.location_kind == ExplorerLocationKind::SearchResults);
    const bool is_search_view = (state_.location_kind == ExplorerLocationKind::SearchResults);
    const bool using_relevance = is_search_view && state_.search_using_relevance_order;

    if (is_search_view) {
        ui::PopupMenuItem rel_item{};
        rel_item.label = is_en ? L"Relevance" : ZhUiC(L"相关性");
        rel_item.is_enabled = true;
        rel_item.is_checked = using_relevance;
        rel_item.is_radio_check = true;
        rel_item.on_invoke = [this, weak_self]() {
            if (auto locked = weak_self.lock()) {
                if (on_folder_sort_relevance_) {
                    on_folder_sort_relevance_();
                }
            }
        };
        items.push_back(std::move(rel_item));
    }

    struct FolderSortSpec {
        shell_view::ShellSortField field;
        std::wstring label;
    };
    const bool is_cloud_scope = state_.is_cloud_sync_scope && !state_.is_zip_archive;
    std::vector<FolderSortSpec> fields;
    fields.reserve(7);
    fields.push_back({shell_view::ShellSortField::Name, std::wstring(Tr(StringId::FileMgrColName))});
    if (is_cloud_scope || state_.sort_field == shell_view::ShellSortField::CloudStatus) {
        fields.push_back(
            {shell_view::ShellSortField::CloudStatus, std::wstring(Tr(StringId::FileMgrColStatus))});
    }
    if (is_search_view) {
        fields.push_back(
            {shell_view::ShellSortField::Location, std::wstring(Tr(StringId::FileMgrColLocation))});
    }
    fields.push_back(
        {shell_view::ShellSortField::DateAdded, std::wstring(Tr(StringId::FileMgrColDateAdded))});
    fields.push_back(
        {shell_view::ShellSortField::DateModified, std::wstring(Tr(StringId::FileMgrColDateModified))});
    fields.push_back({shell_view::ShellSortField::ItemType, std::wstring(Tr(StringId::FileMgrColType))});
    fields.push_back({shell_view::ShellSortField::Size, std::wstring(Tr(StringId::FileMgrColSize))});

    for (const auto& spec : fields) {
        ui::PopupMenuItem item{};
        item.label = spec.label;
        item.is_enabled = can_sort;
        item.is_checked = can_sort && !using_relevance && (state_.sort_field == spec.field);
        item.is_radio_check = true;
        const shell_view::ShellSortField target_field = spec.field;
        const shell_view::ShellSortField cur_field = state_.sort_field;
        const bool cur_asc = state_.sort_ascending;
        item.on_invoke = [this, weak_self, target_field, cur_field, cur_asc, using_relevance]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_folder_sort_) {
                    const bool next_asc = (!using_relevance && cur_field == target_field)
                        ? !cur_asc
                        : shell_view::DefaultSortAscendingForField(target_field);
                    on_folder_sort_(target_field, next_asc);
                }
            }
        };
        items.push_back(std::move(item));
    }

    items.push_back(ui::PopupMenuItem::Separator());
    for (bool asc : {true, false}) {
        ui::PopupMenuItem dir_item{};
        dir_item.label = asc ? (is_en ? L"Ascending" : ZhUiC(L"递增"))
                             : (is_en ? L"Descending" : ZhUiC(L"递减"));
        dir_item.is_enabled = can_sort && !using_relevance;
        dir_item.is_checked = can_sort && !using_relevance && (state_.sort_ascending == asc);
        dir_item.is_radio_check = true;
        const shell_view::ShellSortField cur_field = state_.sort_field;
        dir_item.on_invoke = [this, weak_self, cur_field, asc]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_folder_sort_) {
                    on_folder_sort_(cur_field, asc);
                }
            }
        };
        items.push_back(std::move(dir_item));
    }
    return items;
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildViewMenuItems() {
    std::vector<ui::PopupMenuItem> items;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool supports_view_modes =
        (state_.location_kind == ExplorerLocationKind::NormalFolder ||
         state_.location_kind == ExplorerLocationKind::SearchResults);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    struct ViewSpec {
        FileExplorerViewMode mode;
        FluentIconGlyph icon;
        const wchar_t* zh;
        const wchar_t* en;
    };
    const std::array<ViewSpec, 5> modes = {{
        {FileExplorerViewMode::ExtraLargeIcons, FluentIconGlyph::ViewGrid, L"超大图标", L"Extra large icons"},
        {FileExplorerViewMode::LargeIcons, FluentIconGlyph::ViewGrid, L"大图标", L"Large icons"},
        {FileExplorerViewMode::MediumIcons, FluentIconGlyph::ViewGrid, L"中等图标", L"Medium icons"},
        {FileExplorerViewMode::SmallIcons, FluentIconGlyph::ViewGrid, L"小图标", L"Small icons"},
        {FileExplorerViewMode::Details, FluentIconGlyph::ViewList, L"详细信息", L"Details"},
    }};

    for (const auto& m : modes) {
        ui::PopupMenuItem item{};
        item.label = is_en ? m.en : ZhUi(m.zh);
        item.icon = m.icon;
        item.is_enabled = supports_view_modes;
        item.is_checked = supports_view_modes && (state_.view_mode == m.mode);
        item.is_radio_check = true;
        const FileExplorerViewMode target_mode = m.mode;
        item.on_invoke = [this, weak_self, target_mode]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_view_mode_) {
                    on_view_mode_(target_mode);
                }
            }
        };
        items.push_back(std::move(item));
    }

    items.push_back(ui::PopupMenuItem::Separator());

    // 'Show' submenu (Win11 24H2 View -> Show hierarchy):
    //   Group 1 (Window chrome / panes): Navigation pane, Command bar
    //   Group 2 (Item presentation):     Item check boxes, File name extensions, Hidden items
    {
        ui::PopupMenuItem show_sub{};
        show_sub.label = is_en ? L"Show" : ZhUiC(L"显示");
        show_sub.icon = FluentIconGlyph::RedEye;

        bool has_pane_group = false;
        if (on_toggle_nav_pane_) {
            ui::PopupMenuItem nav_item{};
            nav_item.label = is_en ? L"Navigation pane" : ZhUiC(L"导航窗格");
            nav_item.is_checked = state_.show_nav_pane;
            const bool next_nav = !state_.show_nav_pane;
            nav_item.on_invoke = [this, weak_self, next_nav]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_toggle_nav_pane_) {
                        on_toggle_nav_pane_(next_nav);
                    }
                }
            };
            show_sub.submenu_items.push_back(std::move(nav_item));
            has_pane_group = true;
        }
        if (on_toggle_command_bar_) {
            ui::PopupMenuItem cmd_item{};
            cmd_item.label = is_en ? L"Command bar" : ZhUiC(L"命令栏");
            cmd_item.is_checked = state_.show_command_bar;
            const bool next_cmd = !state_.show_command_bar;
            cmd_item.on_invoke = [this, weak_self, next_cmd]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_toggle_command_bar_) {
                        on_toggle_command_bar_(next_cmd);
                    }
                }
            };
            show_sub.submenu_items.push_back(std::move(cmd_item));
            has_pane_group = true;
        }

        if (has_pane_group) {
            show_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());
        }

        if (on_toggle_checkboxes_) {
            ui::PopupMenuItem cb_item{};
            cb_item.label = is_en ? L"Item check boxes" : ZhUiC(L"项目复选框");
            cb_item.is_checked = state_.show_item_checkboxes;
            const bool next_cb = !state_.show_item_checkboxes;
            cb_item.on_invoke = [this, weak_self, next_cb]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_toggle_checkboxes_) {
                        on_toggle_checkboxes_(next_cb);
                    }
                }
            };
            show_sub.submenu_items.push_back(std::move(cb_item));
        }
        {
            ui::PopupMenuItem ext_item{};
            ext_item.label = is_en ? L"File name extensions" : ZhUiC(L"文件扩展名");
            ext_item.is_checked = state_.show_file_extensions;
            const bool next_ext = !state_.show_file_extensions;
            ext_item.on_invoke = [this, weak_self, next_ext]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_toggle_ext_) {
                        on_toggle_ext_(next_ext);
                    }
                }
            };
            show_sub.submenu_items.push_back(std::move(ext_item));
        }
        {
            ui::PopupMenuItem hid_item{};
            hid_item.label = is_en ? L"Hidden items" : ZhUiC(L"隐藏的项目");
            hid_item.is_checked = state_.show_hidden_files;
            const bool next_hid = !state_.show_hidden_files;
            hid_item.on_invoke = [this, weak_self, next_hid]() {
                if (!weak_self.expired() || GetHost() == nullptr) {
                    if (on_toggle_hidden_) {
                        on_toggle_hidden_(next_hid);
                    }
                }
            };
            show_sub.submenu_items.push_back(std::move(hid_item));
        }

        items.push_back(std::move(show_sub));
    }

    // Symmetric container display submenus (sibling of 'Show'):
    //   - Navigation pane display (only shown when the navigation pane itself is visible)
    //   - This PC display (Quick access + mounted virtual filesystem drives)
    std::vector<ui::PopupMenuItem> nav_display_items;
    if (state_.show_nav_pane && nav_pane_display_menu_builder_) {
        nav_display_items = nav_pane_display_menu_builder_();
    }
    std::vector<ui::PopupMenuItem> this_pc_display_items;
    if (this_pc_display_menu_builder_) {
        this_pc_display_items = this_pc_display_menu_builder_();
    }
    const bool has_nav_display = !nav_display_items.empty();
    const bool has_this_pc_display =
        !this_pc_display_items.empty() || static_cast<bool>(on_toggle_this_pc_quick_access_);

    if (has_nav_display || has_this_pc_display) {
        items.push_back(ui::PopupMenuItem::Separator());
    }

    if (has_nav_display) {
        ui::PopupMenuItem nav_sub{};
        nav_sub.label = is_en ? L"Navigation pane display" : ZhUiC(L"导航窗格显示");
        nav_sub.icon = FluentIconGlyph::GlobalNavButton;
        nav_sub.submenu_items = std::move(nav_display_items);
        items.push_back(std::move(nav_sub));
    }

    if (has_this_pc_display) {
        ui::PopupMenuItem this_pc_sub{};
        this_pc_sub.label = is_en ? L"This PC display" : ZhUiC(L"此电脑显示");
        this_pc_sub.icon = FluentIconGlyph::ThisPC;

        if (!this_pc_display_items.empty()) {
            this_pc_sub.submenu_items = std::move(this_pc_display_items);
        } else {
            ui::PopupMenuItem qa_item{};
            qa_item.label = is_en ? L"Quick access" : ZhUiC(L"快速访问");
            qa_item.is_checked = state_.show_this_pc_quick_access;
            const bool next_qa = !state_.show_this_pc_quick_access;
            qa_item.on_invoke = [weak_self, next_qa]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ExplorerCommandBar*>(locked.get());
                    if (self->on_toggle_this_pc_quick_access_) {
                        self->on_toggle_this_pc_quick_access_(next_qa);
                    }
                }
            };
            this_pc_sub.submenu_items.push_back(std::move(qa_item));
        }

        items.push_back(std::move(this_pc_sub));
    }

    return items;
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildSearchOptionsMenuItems() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool is_recycle = (state_.location_kind == ExplorerLocationKind::RecycleBin);
    const SearchFilterUiSummary summary =
        DualTrackSearchEngine::SummarizeFiltersForUi(state_.search_query, is_recycle);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    auto make_token_item =
        [weak_self](std::wstring label, std::wstring key, std::wstring val, bool checked) {
            ui::PopupMenuItem item{};
            item.label = std::move(label);
            item.is_checked = checked;
            item.is_radio_check = true;
            item.on_invoke = [weak_self, key = std::move(key), val = std::move(val)]() {
                if (auto locked = weak_self.lock()) {
                    auto* self = static_cast<ExplorerCommandBar*>(locked.get());
                    if (self->on_search_query_modified_) {
                        self->on_search_query_modified_(
                            DualTrackSearchEngine::ApplyFilterTokenToQuery(
                                self->state_.search_query, key, val));
                    }
                }
            };
            return item;
        };

    std::vector<ui::PopupMenuItem> root_items;
    root_items.reserve(7);

    // 1. Search scope (normal folders & This PC only; Recycle Bin is a flat virtual list)
    if (!is_recycle) {
        ui::PopupMenuItem scope_sub{};
        scope_sub.label = is_en ? L"Search scope" : ZhUiC(L"搜索范围");
        scope_sub.icon = FluentIconGlyph::Folder;
        scope_sub.submenu_items.push_back(make_token_item(
            is_en ? L"Include subfolders" : ZhUiC(L"包含子文件夹"),
            L"scope",
            L"",
            !summary.scope_current_only));
        scope_sub.submenu_items.push_back(make_token_item(
            is_en ? L"Current folder only" : ZhUiC(L"仅当前文件夹"),
            L"scope",
            L"current",
            summary.scope_current_only));
        root_items.push_back(std::move(scope_sub));
    }

    // 2. Kind / Type
    {
        ui::PopupMenuItem kind_sub{};
        kind_sub.label = is_en ? L"Kind" : ZhUiC(L"类型");
        kind_sub.icon = FluentIconGlyph::Document;
        kind_sub.submenu_items.push_back(make_token_item(
            is_en ? L"All" : ZhUiC(L"全部"),
            L"kind",
            L"",
            summary.active_kind == SearchKindFilter::Any));
        kind_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());

        struct KindOption {
            SearchKindFilter kind;
            const wchar_t* token;
            const wchar_t* en;
            const wchar_t* zh;
        };
        const std::array<KindOption, 9> kKindOpts = {{
            {SearchKindFilter::Folder, L"folder", L"Folder", L"文件夹"},
            {SearchKindFilter::File, L"file", L"File", L"文件"},
            {SearchKindFilter::Image, L"image", L"Images", L"图片"},
            {SearchKindFilter::Video, L"video", L"Videos", L"视频"},
            {SearchKindFilter::Audio, L"audio", L"Audio", L"音频"},
            {SearchKindFilter::Document, L"doc", L"Documents", L"文档"},
            {SearchKindFilter::Code, L"code", L"Code", L"代码"},
            {SearchKindFilter::Archive, L"archive", L"Archives", L"压缩包"},
            {SearchKindFilter::Executable, L"exe", L"Executables", L"可执行程序"},
        }};
        for (const auto& opt : kKindOpts) {
            kind_sub.submenu_items.push_back(make_token_item(
                is_en ? std::wstring(opt.en) : std::wstring(ZhUiC(opt.zh)),
                L"kind",
                opt.token,
                summary.active_kind == opt.kind));
        }
        root_items.push_back(std::move(kind_sub));
    }

    // 3. Date (Date deleted in Recycle Bin; Date modified in normal folders)
    {
        ui::PopupMenuItem date_sub{};
        date_sub.label = is_recycle
            ? (is_en ? L"Date deleted" : ZhUiC(L"删除日期"))
            : (is_en ? L"Date modified" : ZhUiC(L"修改日期"));
        date_sub.icon = FluentIconGlyph::Calendar;
        date_sub.submenu_items.push_back(make_token_item(
            is_en ? L"Any time" : ZhUiC(L"不限"),
            L"date",
            L"",
            summary.active_date_preset == SearchDatePreset::Any));
        date_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());

        struct DateOption {
            SearchDatePreset preset;
            const wchar_t* token;
            const wchar_t* en;
            const wchar_t* zh;
        };
        const std::array<DateOption, 5> kDateOpts = {{
            {SearchDatePreset::Today, L"today", L"Today", L"今天"},
            {SearchDatePreset::Yesterday, L"yesterday", L"Yesterday", L"昨天"},
            {SearchDatePreset::Week, L"week", L"Past 7 days", L"最近 7 天"},
            {SearchDatePreset::Month, L"month", L"Past 30 days", L"最近 30 天"},
            {SearchDatePreset::Year, L"year", L"Past year", L"最近一年"},
        }};
        for (const auto& opt : kDateOpts) {
            date_sub.submenu_items.push_back(make_token_item(
                is_en ? std::wstring(opt.en) : std::wstring(ZhUiC(opt.zh)),
                L"date",
                opt.token,
                summary.active_date_preset == opt.preset));
        }
        root_items.push_back(std::move(date_sub));
    }

    // 4. Size
    {
        ui::PopupMenuItem size_sub{};
        size_sub.label = is_en ? L"Size" : ZhUiC(L"大小");
        size_sub.icon = FluentIconGlyph::HardDrive;
        size_sub.submenu_items.push_back(make_token_item(
            is_en ? L"Any size" : ZhUiC(L"不限"),
            L"size",
            L"",
            summary.active_size_preset == SearchSizePreset::Any));
        size_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());

        struct SizeOption {
            SearchSizePreset preset;
            const wchar_t* token;
            const wchar_t* en;
            const wchar_t* zh;
        };
        const std::array<SizeOption, 6> kSizeOpts = {{
            {SearchSizePreset::Empty, L"empty", L"Empty (0 B)", L"空 (0 B)"},
            {SearchSizePreset::Tiny, L"tiny", L"Tiny (<= 16 KB)", L"极小 (<= 16 KB)"},
            {SearchSizePreset::Small, L"small", L"Small (<= 1 MB)", L"较小 (<= 1 MB)"},
            {SearchSizePreset::Medium, L"medium", L"Medium (1 - 128 MB)", L"中等 (1 - 128 MB)"},
            {SearchSizePreset::Large, L"large", L"Large (128 MB - 1 GB)", L"较大 (128 MB - 1 GB)"},
            {SearchSizePreset::Huge, L"huge", L"Huge (> 1 GB)", L"巨大 (> 1 GB)"},
        }};
        for (const auto& opt : kSizeOpts) {
            size_sub.submenu_items.push_back(make_token_item(
                is_en ? std::wstring(opt.en) : std::wstring(ZhUiC(opt.zh)),
                L"size",
                opt.token,
                summary.active_size_preset == opt.preset));
        }
        root_items.push_back(std::move(size_sub));
    }

    // 4b. Original drive (Recycle Bin only, when items span multiple drives or a path: filter is active)
    if (is_recycle &&
        (state_.recycle_bin_original_drives.size() >= 2 || summary.has_path_filter)) {
        ui::PopupMenuItem orig_sub{};
        orig_sub.label = is_en ? L"Original drive" : ZhUiC(L"原驱动器");
        orig_sub.icon = FluentIconGlyph::Folder;
        orig_sub.submenu_items.push_back(make_token_item(
            is_en ? L"Any location" : ZhUiC(L"不限"),
            L"path",
            L"",
            !summary.has_path_filter));
        if (!state_.recycle_bin_original_drives.empty()) {
            orig_sub.submenu_items.push_back(ui::PopupMenuItem::Separator());
            for (wchar_t drv : state_.recycle_bin_original_drives) {
                std::wstring drv_tok;
                drv_tok.push_back(drv);
                drv_tok.append(L":\\");
                std::wstring drv_lower;
                drv_lower.push_back(static_cast<wchar_t>(
                    (drv >= L'A' && drv <= L'Z') ? (drv - L'A' + L'a') : drv));
                drv_lower.append(L":\\");
                orig_sub.submenu_items.push_back(make_token_item(
                    drv_tok,
                    L"path",
                    drv_tok,
                    summary.active_path_filter_lower == drv_lower));
            }
        }
        root_items.push_back(std::move(orig_sub));
    }

    root_items.push_back(ui::PopupMenuItem::Separator());

    // 5. Clear all filters
    {
        ui::PopupMenuItem clear_item{};
        clear_item.label = is_en ? L"Clear all filters" : ZhUiC(L"清除所有筛选");
        clear_item.icon = FluentIconGlyph::Cancel;
        clear_item.is_enabled = summary.HasAnyFilter();
        clear_item.on_invoke = [weak_self]() {
            if (auto locked = weak_self.lock()) {
                auto* self = static_cast<ExplorerCommandBar*>(locked.get());
                if (self->on_search_query_modified_) {
                    self->on_search_query_modified_(
                        DualTrackSearchEngine::ClearAllFiltersFromQuery(self->state_.search_query));
                }
            }
        };
        root_items.push_back(std::move(clear_item));
    }

    return root_items;
}

RectI ExplorerCommandBar::ComputeButtonScreenRect(const ui::ButtonControl* btn) const noexcept {
    if (btn == nullptr || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return RectI{};
    }
    const HWND hwnd = GetHost()->GetHwnd();
    const uint32_t dpi = GetHost()->GetDpi();
    const RectF local_b = btn->GetLocalBounds();
    if (local_b.IsEmpty()) {
        return RectI{};
    }
    const PointF win_tl = btn->LocalToWindow(PointF{local_b.left, local_b.top});
    const PointF win_br = btn->LocalToWindow(PointF{local_b.right, local_b.bottom});
    POINT tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(hwnd, &tl);
    ::ClientToScreen(hwnd, &br);
    return RectI{tl.x, tl.y, br.x, br.y};
}

ui::PopupMenuPlacement ExplorerCommandBar::ComputeButtonPopupPlacement(
    ui::ButtonControl* anchor_btn,
    ui::PopupMenuAlignHorizontal h_align) const {
    ui::PopupMenuPlacement placement{};
    placement.h_align = h_align;
    placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
    placement.min_width_dip = 200.0f;

    if (anchor_btn == nullptr || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return placement;
    }

    const HWND hwnd = GetHost()->GetHwnd();
    const RectI anchor_rc = ComputeButtonScreenRect(anchor_btn);
    placement.anchor_pt = PointI{
        (h_align == ui::PopupMenuAlignHorizontal::RightAlign) ? anchor_rc.right : anchor_rc.left,
        anchor_rc.bottom + 4};
    placement.exclude_rect = anchor_rc;
    placement.monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

    const std::array<ui::ButtonControl*, 5> dropdown_siblings = {
        btn_new_.get(),
        btn_sort_.get(),
        btn_view_.get(),
        btn_search_options_.get(),
        btn_more_.get(),
    };
    for (ui::ButtonControl* sibling : dropdown_siblings) {
        if (sibling == nullptr || sibling == anchor_btn ||
            !sibling->IsEffectivelyVisible() || !sibling->IsEffectivelyEnabled()) {
            continue;
        }
        const RectI sib_rc = ComputeButtonScreenRect(sibling);
        if (!sib_rc.IsEmpty()) {
            placement.sibling_passthrough_rects.push_back(sib_rc);
        }
    }
    return placement;
}

void ExplorerCommandBar::OpenDropdownForButton(
    ui::ButtonControl* anchor_btn,
    std::vector<ui::PopupMenuItem> items) {
    if (anchor_btn == nullptr || items.empty() || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return;
    }
    auto& popup = ui::PopupMenuWindow::Shared();
    popup.BindServicesFromHostIfUnset(GetHost());
    const auto placement = ComputeButtonPopupPlacement(anchor_btn, ui::PopupMenuAlignHorizontal::LeftAlign);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();
    std::weak_ptr<ui::Widget> weak_btn = anchor_btn->weak_from_this();
    const bool shown = popup.ShowWithPlacement(
        GetHost()->GetHwnd(),
        placement,
        std::move(items),
        [weak_self, weak_btn]() {
            auto btn_locked = weak_btn.lock();
            if (btn_locked) {
                static_cast<ui::ButtonControl*>(btn_locked.get())->SetPopupOpen(false);
            }
            auto self_locked = weak_self.lock();
            if (self_locked && btn_locked) {
                auto* bar = static_cast<ExplorerCommandBar*>(self_locked.get());
                if (bar->active_dropdown_btn_ == btn_locked.get()) {
                    bar->active_dropdown_btn_ = nullptr;
                }
            }
        });
    if (shown) {
        if (active_dropdown_btn_ != nullptr && active_dropdown_btn_ != anchor_btn) {
            active_dropdown_btn_->SetPopupOpen(false);
        }
        active_dropdown_btn_ = anchor_btn;
        anchor_btn->SetPopupOpen(true);
    }
}

float ExplorerCommandBar::MeasureButtonWidthDip(
    const std::shared_ptr<ui::ButtonControl>& btn,
    bool icon_only,
    float icon_glyph_dip) const {
    if (!btn) {
        return 0.0f;
    }
    if (icon_only) {
        return kIconBtnWidthDip;
    }
    const std::wstring& text = btn->GetText();
    BrushAndFontCache* brushes = (GetHost() != nullptr) ? GetHost()->GetBrushes() : nullptr;
    const float text_w = std::ceil(core::BrushAndFontCache::MeasureSingleLineWidthDip(
        brushes, text, btn->GetTextFormatRole(), 600.0f));

    float content_w = btn->GetPadding().Horizontal() + text_w + 4.0f;
    if (btn->GetContentLayout() == ui::ButtonContentLayout::IconAndTextHorizontal) {
        content_w += icon_glyph_dip + btn->GetIconTextGap();
    }
    return std::clamp(content_w, 48.0f, 240.0f);
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildMoreMenuItems() {
    std::vector<ui::PopupMenuItem> items;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    std::weak_ptr<ui::Widget> weak_self = weak_from_this();

    // 1. Overflowed command bar buttons at the top (only when narrow)
    for (CommandSlot slot : overflow_slots_) {
        switch (slot) {
            case CommandSlot::New: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"New" : ZhUiC(L"新建");
                it.icon = FluentIconGlyph::Add;
                it.is_enabled = btn_new_ && btn_new_->IsEnabled();
                it.submenu_items = BuildNewMenuItems();
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Cut: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Cut" : ZhUiC(L"剪切");
                it.shortcut_hint = L"Ctrl+X";
                it.icon = FluentIconGlyph::Cut;
                it.is_enabled = btn_cut_ && btn_cut_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_cut_) on_cut_();
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Copy: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Copy" : ZhUiC(L"复制");
                it.shortcut_hint = L"Ctrl+C";
                it.icon = FluentIconGlyph::Copy;
                it.is_enabled = btn_copy_ && btn_copy_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_copy_) on_copy_();
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Paste: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Paste" : ZhUiC(L"粘贴");
                it.shortcut_hint = L"Ctrl+V";
                it.icon = FluentIconGlyph::Paste;
                it.is_enabled = btn_paste_ && btn_paste_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_paste_) on_paste_();
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Rename: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Rename" : ZhUiC(L"重命名");
                it.shortcut_hint = L"F2";
                it.icon = FluentIconGlyph::Rename;
                it.is_enabled = btn_rename_ && btn_rename_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_rename_) on_rename_();
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Delete: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Delete" : ZhUiC(L"删除");
                it.shortcut_hint = L"Del";
                it.icon = FluentIconGlyph::Delete;
                it.is_enabled = btn_delete_ && btn_delete_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_delete_) on_delete_();
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Sort: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Sort" : ZhUiC(L"排序");
                it.icon = FluentIconGlyph::Sort;
                it.is_enabled = btn_sort_ && btn_sort_->IsEnabled();
                it.submenu_items = BuildSortMenuItems();
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::View: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"View" : ZhUiC(L"查看");
                it.icon = (state_.view_mode == FileExplorerViewMode::Details)
                    ? FluentIconGlyph::ViewList
                    : FluentIconGlyph::ViewGrid;
                it.is_enabled = true;
                it.submenu_items = BuildViewMenuItems();
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Eject: {
                ui::PopupMenuItem it{};
                const wchar_t drv = state_.ejectable_drive_letter;
                it.label = (drv != 0)
                    ? (is_en
                           ? (std::wstring(L"Eject (") + drv + L":)")
                           : (std::wstring(ZhUiC(L"弹出 (")) + drv + L":)"))
                    : (is_en ? L"Eject" : ZhUiC(L"弹出"));
                it.icon = FluentIconGlyph::Eject;
                it.is_enabled = btn_eject_ && btn_eject_->IsEnabled() && drv != 0;
                it.on_invoke = [this, weak_self, drv]() {
                    if (!weak_self.expired() && on_eject_drive_ && drv != 0) {
                        on_eject_drive_(drv);
                    }
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::Mount: {
                ui::PopupMenuItem it{};
                const std::wstring img_path = state_.mountable_image_path;
                it.label = is_en ? L"Mount" : ZhUiC(L"装载");
                it.icon = os::DriveStorageUtils::IsVhdImagePath(img_path)
                    ? FluentIconGlyph::HardDrive
                    : FluentIconGlyph::OpticalDisc;
                it.is_enabled = btn_mount_ && btn_mount_->IsEnabled() && !img_path.empty();
                it.on_invoke = [this, weak_self, img_path]() {
                    if (!weak_self.expired() && on_mount_image_ && !img_path.empty()) {
                        on_mount_image_(img_path);
                    }
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::EmptyBin: {
                ui::PopupMenuItem it{};
                it.label = std::wstring(Tr(StringId::FileMgrEmptyRecycleBin));
                it.icon = FluentIconGlyph::Delete;
                it.is_enabled = btn_empty_bin_ && btn_empty_bin_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_empty_bin_) {
                        on_empty_bin_();
                    }
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::RestoreBin: {
                ui::PopupMenuItem it{};
                const bool sel_only = (state_.selected_count > 0);
                it.label = sel_only
                    ? (is_en ? L"Restore selected" : ZhUiC(L"还原选定项目"))
                    : (is_en ? L"Restore all items" : ZhUiC(L"还原所有项目"));
                it.icon = FluentIconGlyph::Revert;
                it.is_enabled = btn_restore_bin_ && btn_restore_bin_->IsEnabled();
                it.on_invoke = [this, weak_self, sel_only]() {
                    if (!weak_self.expired() && on_restore_bin_) {
                        on_restore_bin_(sel_only);
                    }
                };
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::SearchOptions: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Search options" : ZhUiC(L"搜索选项");
                it.icon = FluentIconGlyph::Filter;
                it.is_enabled = btn_search_options_ && btn_search_options_->IsEnabled();
                it.submenu_items = BuildSearchOptionsMenuItems();
                items.push_back(std::move(it));
                break;
            }
            case CommandSlot::CloseSearch: {
                ui::PopupMenuItem it{};
                it.label = is_en ? L"Close search" : ZhUiC(L"关闭搜索");
                it.icon = FluentIconGlyph::Cancel;
                it.is_enabled = btn_close_search_ && btn_close_search_->IsEnabled();
                it.on_invoke = [this, weak_self]() {
                    if (!weak_self.expired() && on_close_search_) {
                        on_close_search_();
                    }
                };
                items.push_back(std::move(it));
                break;
            }
        }
    }

    // 2. Curated common actions for the current location & selection
    if (more_menu_builder_) {
        auto extra_items = more_menu_builder_();
        if (!extra_items.empty()) {
            if (!items.empty()) {
                items.push_back(ui::PopupMenuItem::Separator());
            }
            for (auto& extra : extra_items) {
                items.push_back(std::move(extra));
            }
        }
    }

    return items;
}

void ExplorerCommandBar::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);
    divider_x_positions_.clear();
    overflow_slots_.clear();

    const RectF local = GetLocalBounds();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    auto hide_btn = [](const std::shared_ptr<ui::ButtonControl>& btn) {
        if (btn) {
            btn->SetVisible(false);
            btn->Arrange({});
        }
    };

    hide_btn(btn_new_);
    hide_btn(btn_cut_);
    hide_btn(btn_copy_);
    hide_btn(btn_paste_);
    hide_btn(btn_rename_);
    hide_btn(btn_delete_);
    hide_btn(btn_sort_);
    hide_btn(btn_view_);
    hide_btn(btn_eject_);
    hide_btn(btn_mount_);
    hide_btn(btn_empty_bin_);
    hide_btn(btn_restore_bin_);
    hide_btn(btn_search_options_);
    hide_btn(btn_close_search_);
    hide_btn(btn_more_);

    if (local.Width() <= 4.0f || local.Height() <= 4.0f) {
        hide_btn(btn_details_pane_);
        return;
    }

    const float y = (local.Height() - kControlHeightDip) * 0.5f;

    struct EligibleItem {
        CommandSlot slot;
        int group_id;
        std::shared_ptr<ui::ButtonControl> btn;
        float width_dip = 0.0f;
    };

    std::vector<EligibleItem> eligible;
    eligible.reserve(10);
    auto push_item = [&](CommandSlot slot, int group_id, const std::shared_ptr<ui::ButtonControl>& btn, bool icon_only) {
        if (btn) {
            eligible.push_back(EligibleItem{slot, group_id, btn, MeasureButtonWidthDip(btn, icon_only)});
        }
    };

    const bool has_eject = (state_.ejectable_drive_letter != 0);
    const bool has_mount = !state_.mountable_image_path.empty();
    switch (state_.location_kind) {
        case ExplorerLocationKind::RecycleBin:
            push_item(CommandSlot::Cut, 1, btn_cut_, true);
            push_item(CommandSlot::Delete, 1, btn_delete_, true);
            push_item(CommandSlot::Sort, 2, btn_sort_, false);
            push_item(CommandSlot::View, 2, btn_view_, false);
            push_item(CommandSlot::EmptyBin, 3, btn_empty_bin_, false);
            push_item(CommandSlot::RestoreBin, 3, btn_restore_bin_, false);
            if (state_.is_search_active) {
                push_item(CommandSlot::SearchOptions, 4, btn_search_options_, false);
                push_item(CommandSlot::CloseSearch, 4, btn_close_search_, false);
            }
            break;

        case ExplorerLocationKind::ThisPc:
            push_item(CommandSlot::Rename, 1, btn_rename_, true);
            push_item(CommandSlot::View, 2, btn_view_, false);
            if (has_mount) {
                push_item(CommandSlot::Mount, 3, btn_mount_, false);
            } else if (has_eject) {
                push_item(CommandSlot::Eject, 3, btn_eject_, false);
            }
            break;

        case ExplorerLocationKind::NormalFolder:
        case ExplorerLocationKind::SearchResults:
        default:
            push_item(CommandSlot::New, 0, btn_new_, false);
            push_item(CommandSlot::Cut, 1, btn_cut_, true);
            push_item(CommandSlot::Copy, 1, btn_copy_, true);
            push_item(CommandSlot::Paste, 1, btn_paste_, true);
            push_item(CommandSlot::Rename, 1, btn_rename_, true);
            push_item(CommandSlot::Delete, 1, btn_delete_, true);
            push_item(CommandSlot::Sort, 2, btn_sort_, false);
            push_item(CommandSlot::View, 2, btn_view_, false);
            if (state_.location_kind == ExplorerLocationKind::SearchResults) {
                push_item(CommandSlot::SearchOptions, 3, btn_search_options_, false);
                push_item(CommandSlot::CloseSearch, 3, btn_close_search_, false);
            }
            if (has_mount) {
                push_item(CommandSlot::Mount, 3, btn_mount_, false);
            } else if (has_eject) {
                push_item(CommandSlot::Eject, 3, btn_eject_, false);
            }
            break;
    }

    constexpr float kEdgePad = 10.0f;
    constexpr float kBtnGap = 3.0f;
    constexpr float kDivLead = 4.0f;
    constexpr float kDivTrail = 7.0f;
    constexpr float kDivSpan = kDivLead + kDivTrail;
    constexpr float kRightGap = 8.0f;
    constexpr float kMoreBtnW = kIconBtnWidthDip;

    float total_left_with_more_w = kMoreBtnW;
    if (!eligible.empty()) {
        float left_w = 0.0f;
        int prev_g = -1;
        for (size_t i = 0; i < eligible.size(); ++i) {
            if (prev_g != -1 && prev_g != eligible[i].group_id) {
                left_w += kDivSpan;
            }
            left_w += eligible[i].width_dip + kBtnGap;
            prev_g = eligible[i].group_id;
        }
        total_left_with_more_w = left_w + kDivSpan + kMoreBtnW;
    }

    // Anchor far-right '详细信息' ('Details') toggle button: full label when room permits, icon-only when tight
    float details_w = kIconBtnWidthDip;
    if (btn_details_pane_) {
        btn_details_pane_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
        btn_details_pane_->SetPadding(ThicknessF{10.0f, 0.0f, 10.0f, 0.0f});
        const float full_details_w = MeasureButtonWidthDip(btn_details_pane_, false);
        const bool fits_full =
            (kEdgePad + total_left_with_more_w + kRightGap + full_details_w + kEdgePad <= local.Width());
        if (fits_full) {
            details_w = full_details_w;
        } else {
            btn_details_pane_->SetContentLayout(ui::ButtonContentLayout::IconOnly);
            btn_details_pane_->SetPadding(ThicknessF{0.0f, 0.0f, 0.0f, 0.0f});
            details_w = kIconBtnWidthDip;
        }
    }

    const float clamped_details_w = (std::min)(details_w, (std::max)(0.0f, local.Width() - 8.0f));
    const float details_x = (std::max)(4.0f, local.Width() - kEdgePad - clamped_details_w);
    if (btn_details_pane_) {
        btn_details_pane_->SetVisible(clamped_details_w >= 16.0f);
        btn_details_pane_->Arrange(RectF::FromXYWH(details_x, y, clamped_details_w, kControlHeightDip));
    }

    const float max_more_right = details_x - kRightGap;
    float x = kEdgePad;
    int last_placed_group = -1;
    bool overflowed = false;

    for (const auto& item : eligible) {
        if (overflowed) {
            overflow_slots_.push_back(item.slot);
            continue;
        }

        const float div_extra =
            (last_placed_group != -1 && last_placed_group != item.group_id) ? kDivSpan : 0.0f;
        const float x_after_item = x + div_extra + item.width_dip + kBtnGap;
        const float needed_right_with_more = x_after_item + kDivSpan + kMoreBtnW;
        if (needed_right_with_more <= max_more_right) {
            if (div_extra > 0.0f) {
                divider_x_positions_.push_back(x + kDivLead);
                x += kDivSpan;
            }
            item.btn->SetVisible(true);
            item.btn->Arrange(RectF::FromXYWH(x, y, item.width_dip, kControlHeightDip));
            x = x_after_item;
            last_placed_group = item.group_id;
        } else {
            overflowed = true;
            overflow_slots_.push_back(item.slot);
        }
    }

    // Place '...' immediately after the last visible left group
    if (btn_more_) {
        if (last_placed_group != -1) {
            divider_x_positions_.push_back(x + kDivLead);
            x += kDivSpan;
            btn_more_->SetVisible(true);
            btn_more_->Arrange(RectF::FromXYWH(x, y, kMoreBtnW, kControlHeightDip));
        } else {
            const float fallback_w = (std::min)(kMoreBtnW, (std::max)(0.0f, max_more_right - kEdgePad));
            if (fallback_w >= 16.0f) {
                btn_more_->SetVisible(true);
                btn_more_->Arrange(RectF::FromXYWH(kEdgePad, y, fallback_w, kControlHeightDip));
            }
        }
        btn_more_->SetTooltipText(
            !overflow_slots_.empty()
                ? (is_en ? L"See more commands" : ZhUiC(L"查看更多命令"))
                : (is_en ? L"See more" : ZhUiC(L"查看更多")));
    }
}

void ExplorerCommandBar::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    const RectF local = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    if (surf_pal.toolbar_deck.a > 0.001f) {
        if (auto* surf = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
            ctx.dc->FillRectangle(D2D1::RectF(local.left, local.top, local.right, local.bottom), surf);
        }
    }

    if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
        // 1px BorderSubtle bottom hairline
        ctx.dc->DrawLine(
            D2D1::Point2F(local.left, local.bottom - 0.5f),
            D2D1::Point2F(local.right, local.bottom - 0.5f),
            border,
            1.0f);

        // Subtle 18 DIP vertical dividers between logical command groups
        const float div_top = (local.Height() - kDividerHeightDip) * 0.5f;
        for (float dx : divider_x_positions_) {
            if (dx < local.Width() - 12.0f) {
                ctx.dc->DrawLine(
                    D2D1::Point2F(dx, div_top),
                    D2D1::Point2F(dx, div_top + kDividerHeightDip),
                    border,
                    1.0f);
            }
        }
    }
}

void ExplorerCommandBar::OnPaintOverlay(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    // Draw crisp trailing '▾' chevrons on dropdown buttons (New, Sort, View)
    auto draw_trailing_chevron = [&](const std::shared_ptr<ui::ButtonControl>& btn) {
        if (!btn || !btn->IsVisible()) {
            return;
        }
        const RectF b = btn->GetBounds();
        if (b.IsEmpty()) {
            return;
        }
        const RectF chev_rc = RectF::FromXYWH(b.right - 20.0f, b.top + 1.0f, 14.0f, b.Height());
        const ThemeBrushRole role = btn->IsEffectivelyEnabled()
            ? ThemeBrushRole::TextSecondary
            : ThemeBrushRole::TextDisabled;
        ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::ChevronDown, chev_rc, role, 9.0f);
    };

    draw_trailing_chevron(btn_new_);
    draw_trailing_chevron(btn_sort_);
    draw_trailing_chevron(btn_view_);
    draw_trailing_chevron(btn_search_options_);

    // Draw crisp keyboard-only focus ring around the active command bar button
    // (strictly gated on IsFocusFromKeyboard so mouse clicks never show a focus box).
    if (IsFocused() && GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
        EnsureValidFocusedButton(false);
        if (focused_button_ != nullptr &&
            focused_button_->IsVisible() &&
            focused_button_->IsEffectivelyEnabled()) {
            const RectF b = focused_button_->GetBounds();
            if (!b.IsEmpty()) {
                ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
                focus_col.a *= (0.90f * ctx.accumulated_opacity);
                if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                    const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                        D2D1::RectF(b.left + 0.75f, b.top + 0.75f, b.right - 0.75f, b.bottom - 0.75f),
                        5.25f,
                        5.25f);
                    ctx.dc->DrawRoundedRectangle(focus_rr, focus_brush, 1.5f);
                }
            }
        }
    }
}

std::vector<ui::ButtonControl*> ExplorerCommandBar::CollectNavigableButtons() const {
    const std::array<ui::ButtonControl*, 16> ordered = {
        btn_new_.get(),
        btn_cut_.get(),
        btn_copy_.get(),
        btn_paste_.get(),
        btn_rename_.get(),
        btn_delete_.get(),
        btn_sort_.get(),
        btn_view_.get(),
        btn_search_options_.get(),
        btn_close_search_.get(),
        btn_mount_.get(),
        btn_eject_.get(),
        btn_empty_bin_.get(),
        btn_restore_bin_.get(),
        btn_more_.get(),
        btn_details_pane_.get(),
    };
    std::vector<ui::ButtonControl*> out;
    out.reserve(ordered.size());
    for (ui::ButtonControl* btn : ordered) {
        if (btn != nullptr && btn->IsVisible() && btn->IsEffectivelyEnabled() && !btn->GetBounds().IsEmpty()) {
            out.push_back(btn);
        }
    }
    std::stable_sort(
        out.begin(),
        out.end(),
        [](const ui::ButtonControl* a, const ui::ButtonControl* b) noexcept {
            return a->GetBounds().left < b->GetBounds().left;
        });
    return out;
}

void ExplorerCommandBar::EnsureValidFocusedButton(bool prefer_last) {
    const auto nav = CollectNavigableButtons();
    if (nav.empty()) {
        focused_button_ = nullptr;
        return;
    }
    if (focused_button_ != nullptr &&
        std::find(nav.begin(), nav.end(), focused_button_) != nav.end()) {
        return;
    }
    focused_button_ = prefer_last ? nav.back() : nav.front();
}

void ExplorerCommandBar::FocusFromKeyboard(bool from_end) {
    EnsureValidFocusedButton(from_end);
    RequestFocus(true);
    Invalidate();
}

void ExplorerCommandBar::OnFocusGained() {
    EnsureValidFocusedButton(false);
    Invalidate();
}

void ExplorerCommandBar::OnFocusLost() {
    Invalidate();
}

void ExplorerCommandBar::OnKeyDown(ui::KeyEvent& event) {
    if (event.virtual_key == VK_ESCAPE) {
        if (on_escape_to_content_) {
            on_escape_to_content_();
            event.handled = true;
        }
        return;
    }

    const auto nav = CollectNavigableButtons();
    if (nav.empty()) {
        return;
    }

    auto find_index = [&]() -> size_t {
        for (size_t i = 0; i < nav.size(); ++i) {
            if (nav[i] == focused_button_) {
                return i;
            }
        }
        return 0;
    };

    if (event.virtual_key == VK_LEFT || event.virtual_key == VK_RIGHT) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        const size_t cur = find_index();
        const size_t next = (event.virtual_key == VK_RIGHT)
            ? ((cur + 1) % nav.size())
            : ((cur + nav.size() - 1) % nav.size());
        focused_button_ = nav[next];
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        focused_button_ = (event.virtual_key == VK_HOME) ? nav.front() : nav.back();
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE ||
        event.virtual_key == VK_DOWN) {
        EnsureValidFocusedButton(false);
        if (focused_button_ == nullptr) {
            return;
        }
        if (event.virtual_key == VK_DOWN) {
            const bool is_dropdown =
                (focused_button_ == btn_new_.get() ||
                 focused_button_ == btn_sort_.get() ||
                 focused_button_ == btn_view_.get() ||
                 focused_button_ == btn_search_options_.get() ||
                 focused_button_ == btn_more_.get());
            if (!is_dropdown) {
                return;
            }
        }
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        focused_button_->TriggerClickFromKeyboard(event.modifiers);
        event.handled = true;
    }
}

} // namespace liteshell::modules::file_manager
