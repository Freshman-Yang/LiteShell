#include "os/pch.h"
#include "modules/file_manager/ExplorerCommandBar.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"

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
        stripped == shell_view::kClsidNetwork) {
        return ExplorerLocationKind::ThisPc;
    }
    return ExplorerLocationKind::NormalFolder;
}

ExplorerCommandBar::ExplorerCommandBar() {
    SetId("filemgr.command_bar");
    MutableLayoutConstraint().preferred_height_dip = kBarHeightDip;

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    // 1. '+ 新建 ▾' ('New') split/dropdown button with Win11 circular Accent '+' badge
    btn_new_ = std::make_shared<ui::ButtonControl>(
        is_en ? L"New" : ZhUiC(L"新建"),
        ui::ButtonVisualStyle::Subtle);
    btn_new_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    btn_new_->SetCornerRadius(6.0f);
    btn_new_->SetPadding(ThicknessF{28.0f, 0.0f, 20.0f, 0.0f});
    btn_new_->SetFocusable(false);
    btn_new_->SetTooltipText(
        is_en ? L"Create a new item in the current location" : ZhUiC(L"在当前位置新建项目"));
    btn_new_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        OpenDropdownForButton(sender, BuildNewMenuItems());
    });

    // 2. Crisp Fluent Icon Action Buttons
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

    // 3. Contextual Recycle Bin buttons ('清空回收站' & '还原所有项目' / '还原选定项目')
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
        FluentIconGlyph::Refresh,
        is_en ? L"Restore all items" : ZhUiC(L"还原所有项目"),
        is_en ? L"Restore items to their original locations" : ZhUiC(L"将项目还原到原始位置"),
        false);
    btn_restore_bin_->SetVisible(false);
    btn_restore_bin_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_restore_bin_) on_restore_bin_(state_.selected_count > 0);
    });

    // 4. '排序 ▾' ('Sort') & '查看 ▾' ('View') dropdown buttons + '••• 操作' ('Actions')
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

    btn_actions_ = MakeDropdownCmdButton(
        FluentIconGlyph::More,
        is_en ? L"Actions" : ZhUiC(L"操作"),
        is_en ? L"See more actions (Shift+F10)" : ZhUiC(L"更多操作 (Shift+F10)"),
        false);
    btn_actions_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        if (on_actions_) {
            on_actions_(ComputeButtonPopupPlacement(sender, ui::PopupMenuAlignHorizontal::RightAlign));
        }
    });

    AddChild(btn_new_);
    AddChild(btn_cut_);
    AddChild(btn_copy_);
    AddChild(btn_paste_);
    AddChild(btn_rename_);
    AddChild(btn_delete_);
    AddChild(btn_empty_bin_);
    AddChild(btn_restore_bin_);
    AddChild(btn_sort_);
    AddChild(btn_view_);
    AddChild(btn_actions_);

    ApplyStateToButtons();
}

void ExplorerCommandBar::SyncState(const ExplorerCommandBarState& state) {
    const bool layout_changed = (state_.location_kind != state.location_kind) ||
                                ((state_.selected_count > 0) != (state.selected_count > 0));
    state_ = state;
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

void ExplorerCommandBar::ApplyStateToButtons() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const ExplorerLocationKind loc = state_.location_kind;
    const bool is_normal = (loc == ExplorerLocationKind::NormalFolder);
    const bool is_search = (loc == ExplorerLocationKind::SearchResults);
    const bool is_recycle = (loc == ExplorerLocationKind::RecycleBin);
    const bool has_sel = (state_.selected_count > 0);

    if (btn_new_) {
        btn_new_->SetEnabled(is_normal);
    }
    if (btn_cut_) {
        btn_cut_->SetEnabled((is_normal || is_search || is_recycle) && has_sel);
    }
    if (btn_copy_) {
        btn_copy_->SetEnabled((is_normal || is_search) && has_sel);
    }
    if (btn_paste_) {
        btn_paste_->SetEnabled(is_normal && state_.can_paste);
    }
    if (btn_rename_) {
        btn_rename_->SetEnabled(state_.can_rename);
    }
    if (btn_delete_) {
        btn_delete_->SetEnabled((is_normal || is_search || is_recycle) && has_sel);
    }

    if (btn_empty_bin_) {
        btn_empty_bin_->SetVisible(is_recycle);
        btn_empty_bin_->SetEnabled(is_recycle && state_.total_items > 0);
    }
    if (btn_restore_bin_) {
        btn_restore_bin_->SetVisible(is_recycle);
        btn_restore_bin_->SetEnabled(is_recycle && state_.total_items > 0);
        btn_restore_bin_->SetText(
            has_sel
                ? (is_en ? L"Restore selected" : ZhUiC(L"还原选定项目"))
                : (is_en ? L"Restore all items" : ZhUiC(L"还原所有项目")));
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
}

std::vector<ui::PopupMenuItem> ExplorerCommandBar::BuildNewMenuItems() {
    std::vector<ui::PopupMenuItem> items;
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const bool enabled = (state_.location_kind == ExplorerLocationKind::NormalFolder);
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
    items.push_back(ui::PopupMenuItem::Separator());
    items.push_back(make_item(
        is_en ? L"Text Document (.txt)" : ZhUiC(L"文本文档 (.txt)"),
        {},
        FluentIconGlyph::Document,
        ExplorerNewItemKind::TextDocument));
    items.push_back(make_item(
        is_en ? L"Markdown (.md)" : L"Markdown (.md)",
        {},
        FluentIconGlyph::Document,
        ExplorerNewItemKind::MarkdownDocument));
    items.push_back(ui::PopupMenuItem::Separator());
    items.push_back(make_item(
        is_en ? L"Shortcut..." : ZhUiC(L"快捷方式..."),
        {},
        FluentIconGlyph::ShortcutArrow,
        ExplorerNewItemKind::Shortcut));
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

    struct FolderSortSpec {
        shell_view::ShellSortField field;
        std::wstring label;
    };
    const std::array<FolderSortSpec, 5> fields = {{
        {shell_view::ShellSortField::Name, std::wstring(Tr(StringId::FileMgrColName))},
        {shell_view::ShellSortField::DateAdded, std::wstring(Tr(StringId::FileMgrColDateAdded))},
        {shell_view::ShellSortField::DateModified, std::wstring(Tr(StringId::FileMgrColDateModified))},
        {shell_view::ShellSortField::ItemType, std::wstring(Tr(StringId::FileMgrColType))},
        {shell_view::ShellSortField::Size, std::wstring(Tr(StringId::FileMgrColSize))},
    }};

    for (const auto& spec : fields) {
        ui::PopupMenuItem item{};
        item.label = spec.label;
        item.is_enabled = can_sort;
        item.is_checked = can_sort && (state_.sort_field == spec.field);
        item.is_radio_check = true;
        const shell_view::ShellSortField target_field = spec.field;
        const shell_view::ShellSortField cur_field = state_.sort_field;
        const bool cur_asc = state_.sort_ascending;
        item.on_invoke = [this, weak_self, target_field, cur_field, cur_asc]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_folder_sort_) {
                    const bool next_asc = (cur_field == target_field)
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
        dir_item.is_enabled = can_sort;
        dir_item.is_checked = can_sort && (state_.sort_ascending == asc);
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

    {
        ui::PopupMenuItem ext_item{};
        ext_item.label = is_en ? L"File name extensions" : ZhUiC(L"显示文件扩展名");
        ext_item.shortcut_hint = L"Ctrl+Shift+E";
        ext_item.is_checked = state_.show_file_extensions;
        const bool next_ext = !state_.show_file_extensions;
        ext_item.on_invoke = [this, weak_self, next_ext]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_toggle_ext_) {
                    on_toggle_ext_(next_ext);
                }
            }
        };
        items.push_back(std::move(ext_item));
    }
    {
        ui::PopupMenuItem hid_item{};
        hid_item.label = is_en ? L"Hidden items" : ZhUiC(L"显示隐藏的项目");
        hid_item.shortcut_hint = L"Ctrl+Shift+H";
        hid_item.is_checked = state_.show_hidden_files;
        const bool next_hid = !state_.show_hidden_files;
        hid_item.on_invoke = [this, weak_self, next_hid]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_toggle_hidden_) {
                    on_toggle_hidden_(next_hid);
                }
            }
        };
        items.push_back(std::move(hid_item));
    }
    {
        ui::PopupMenuItem prev_item{};
        prev_item.label = is_en ? L"Preview pane" : ZhUiC(L"预览窗格");
        prev_item.shortcut_hint = L"Alt+P";
        prev_item.icon = FluentIconGlyph::PreviewPane;
        prev_item.is_checked = state_.preview_pane_open;
        const bool next_prev = !state_.preview_pane_open;
        prev_item.on_invoke = [this, weak_self, next_prev]() {
            if (!weak_self.expired() || GetHost() == nullptr) {
                if (on_toggle_preview_) {
                    on_toggle_preview_(next_prev);
                }
            }
        };
        items.push_back(std::move(prev_item));
    }

    return items;
}

ui::PopupMenuPlacement ExplorerCommandBar::ComputeButtonPopupPlacement(
    ui::ButtonControl* anchor_btn,
    ui::PopupMenuAlignHorizontal h_align) const noexcept {
    ui::PopupMenuPlacement placement{};
    placement.h_align = h_align;
    placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
    placement.min_width_dip = 200.0f;

    if (anchor_btn == nullptr || GetHost() == nullptr || GetHost()->GetHwnd() == nullptr) {
        return placement;
    }

    const HWND hwnd = GetHost()->GetHwnd();
    const uint32_t dpi = GetHost()->GetDpi();
    const RectF local_b = anchor_btn->GetLocalBounds();
    const PointF win_tl = anchor_btn->LocalToWindow(PointF{local_b.left, local_b.top});
    const PointF win_br = anchor_btn->LocalToWindow(PointF{local_b.right, local_b.bottom});
    POINT tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
    POINT br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
    ::ClientToScreen(hwnd, &tl);
    ::ClientToScreen(hwnd, &br);

    placement.anchor_pt = PointI{
        (h_align == ui::PopupMenuAlignHorizontal::RightAlign) ? br.x : tl.x,
        br.y + 4};
    placement.exclude_rect = RectI{tl.x, tl.y, br.x, br.y};
    placement.monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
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
    (void)popup.ShowWithPlacement(GetHost()->GetHwnd(), placement, std::move(items));
}

void ExplorerCommandBar::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);
    divider_x_positions_.clear();

    const RectF local = GetLocalBounds();
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const float y = (local.Height() - kControlHeightDip) * 0.5f;

    float x = 10.0f;
    auto place_w = [&](const std::shared_ptr<ui::ButtonControl>& btn, float w) {
        if (btn && btn->IsVisible()) {
            btn->Arrange(RectF::FromXYWH(x, y, w, kControlHeightDip));
            x += w + 3.0f;
        }
    };
    auto add_divider = [&]() {
        x += 4.0f;
        divider_x_positions_.push_back(x);
        x += 7.0f;
    };

    place_w(btn_new_, is_en ? 88.0f : 90.0f);
    add_divider();

    place_w(btn_cut_, kIconBtnWidthDip);
    place_w(btn_copy_, kIconBtnWidthDip);
    place_w(btn_paste_, kIconBtnWidthDip);
    place_w(btn_rename_, kIconBtnWidthDip);
    place_w(btn_delete_, kIconBtnWidthDip);

    if (state_.location_kind == ExplorerLocationKind::RecycleBin) {
        add_divider();
        place_w(btn_empty_bin_, is_en ? 148.0f : 112.0f);
        const float restore_w = (state_.selected_count > 0)
            ? (is_en ? 140.0f : 124.0f)
            : (is_en ? 142.0f : 124.0f);
        place_w(btn_restore_bin_, restore_w);
    }

    add_divider();
    place_w(btn_sort_, is_en ? 82.0f : 84.0f);
    place_w(btn_view_, is_en ? 84.0f : 84.0f);

    const float actions_w = is_en ? 82.0f : 72.0f;
    const float right_actions_x = (std::max)(x + 6.0f, local.Width() - 10.0f - actions_w);
    if (btn_actions_) {
        btn_actions_->Arrange(RectF::FromXYWH(right_actions_x, y, actions_w, kControlHeightDip));
    }
}

void ExplorerCommandBar::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }

    const RectF local = GetLocalBounds();
    const ColorRgba bg_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
    if (bg_pri.a >= 0.95f) {
        const bool is_dark_mode = (bg_pri.r < 0.5f);
        const ColorRgba cmd_col = is_dark_mode ? ColorRgba::FromHex("#202125") : bg_pri;
        if (auto* surf = ctx.brushes->GetOrCreateSolidBrush(cmd_col)) {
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

    // Draw crisp trailing '▾' chevrons on dropdown buttons (New, Sort, View) and Accent '+' tint on New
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

    // Draw authentic Win11 circular Accent '+' badge on the left of 'New' ('新建')
    if (btn_new_ && btn_new_->IsVisible()) {
        const RectF b = btn_new_->GetBounds();
        const bool enabled = btn_new_->IsEffectivelyEnabled();
        const float press_y = (btn_new_->IsPressed() && enabled) ? 0.5f : 0.0f;
        const PointF badge_center{b.left + 17.0f, b.Center().y + press_y};
        if (enabled) {
            if (auto* accent_b = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                ctx.dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(badge_center.x, badge_center.y), 8.5f, 8.5f), accent_b);
            }
            const RectF plus_rc = RectF::FromXYWH(badge_center.x - 8.0f, badge_center.y - 8.0f, 16.0f, 16.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Add, plus_rc, ThemeBrushRole::AccentText, 9.5f);
        } else {
            if (auto* dis_b = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
                ctx.dc->DrawEllipse(
                    D2D1::Ellipse(D2D1::Point2F(badge_center.x, badge_center.y), 8.0f, 8.0f),
                    dis_b,
                    1.0f);
            }
            const RectF plus_rc = RectF::FromXYWH(badge_center.x - 8.0f, badge_center.y - 8.0f, 16.0f, 16.0f);
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Add, plus_rc, ThemeBrushRole::TextDisabled, 9.5f);
        }
    }
}

} // namespace liteshell::modules::file_manager
