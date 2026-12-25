#include "shell_view/InlineRenameController.h"
#include "shell_view/PortableDeviceManager.h"
#include "common/I18n.h"
#include "ui/controls/MessageDialogWindow.h"

namespace liteshell::shell_view {

namespace {

[[nodiscard]] std::wstring_view ExtractExtensionView(std::wstring_view file_name) noexcept {
    const size_t dot_pos = file_name.find_last_of(L'.');
    if (dot_pos == std::wstring_view::npos || dot_pos == 0) {
        return {};
    }
    return file_name.substr(dot_pos);
}

[[nodiscard]] bool EqualsIgnoreCaseW(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring TrimLeadingAndTrailingSpacesAndTrailingDots(std::wstring_view input) {
    while (!input.empty() && (input.front() == L' ' || input.front() == L'\t')) {
        input.remove_prefix(1);
    }
    while (!input.empty() && (input.back() == L' ' || input.back() == L'\t' || input.back() == L'.')) {
        input.remove_suffix(1);
    }
    return std::wstring(input);
}

// Custom InlineEditBox subclass that intercepts Tab / Shift+Tab before WidgetHost focus traversal
class RenameInlineEditBox final : public ui::InlineEditBox {
public:
    using TabJumpCallback = std::function<void(int32_t delta)>;

    explicit RenameInlineEditBox(TabJumpCallback on_tab_jump)
        : ui::InlineEditBox(), on_tab_jump_(std::move(on_tab_jump)) {
        SetCommitOnFocusLost(true);
        SetVisible(false);
    }

    void OnKeyDown(ui::KeyEvent& event) override {
        if (event.virtual_key == VK_TAB) {
            const int32_t delta =
                ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) ? -1 : 1;
            event.handled = true;
            if (on_tab_jump_) {
                on_tab_jump_(delta);
            }
            return;
        }
        ui::InlineEditBox::OnKeyDown(event);
    }

private:
    TabJumpCallback on_tab_jump_;
};

void ApplyEditBoxPresentationForTarget(
    ui::InlineEditBox& edit_box,
    const InlineRenameTarget& target) {
    if (target.multiline_icon_mode) {
        edit_box.SetTextFormatRole(core::TextFormatRole::Caption);
        edit_box.SetWordWrap(true);
        edit_box.SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        edit_box.SetCornerRadius(5.0f);
        edit_box.MutableLayoutConstraint().padding = ThicknessF{4.0f, 3.0f};
        edit_box.MutableLayoutConstraint().min_height_dip = 22.0f;
        edit_box.SetAutoHeightBounds(22.0f, (std::max)(22.0f, target.max_edit_height_dip));
    } else {
        edit_box.SetTextFormatRole(core::TextFormatRole::Body);
        edit_box.SetWordWrap(false);
        edit_box.SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        edit_box.SetCornerRadius(6.0f);
        edit_box.MutableLayoutConstraint().padding = ThicknessF{10.0f, 4.0f};
        edit_box.MutableLayoutConstraint().min_height_dip = 26.0f;
        edit_box.SetAutoHeightBounds(0.0f, 0.0f);
    }
}

[[nodiscard]] RectF CombineDirtyEditBounds(const RectF& a, const RectF& b) noexcept {
    if (a.IsEmpty()) {
        return b;
    }
    if (b.IsEmpty()) {
        return a;
    }
    return RectF{
        (std::min)(a.left, b.left),
        (std::min)(a.top, b.top),
        (std::max)(a.right, b.right),
        (std::max)(a.bottom, b.bottom),
    };
}

// Ensure Win32 keyboard focus is mounted on the host HWND before focusing the virtual edit box
// (skip WS_EX_NOACTIVATE flyouts such as Start Menu, which manage activation via
// WidgetHost::SetTextInputFocusCallback).
void EnsureHostWindowKeyboardFocus(HWND host_hwnd) noexcept {
    if (host_hwnd == nullptr ||
        ::IsWindow(host_hwnd) == FALSE ||
        ::IsWindowVisible(host_hwnd) == FALSE ||
        ::IsWindowEnabled(host_hwnd) == FALSE ||
        ::IsIconic(host_hwnd) != FALSE ||
        (::GetWindowLongPtrW(host_hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0) {
        return;
    }
    const HWND cur_fg = ::GetForegroundWindow();
    if (cur_fg == host_hwnd) {
        if (::GetFocus() != host_hwnd) {
            (void)::SetFocus(host_hwnd);
        }
        return;
    }
    DWORD fg_pid = 0;
    if (cur_fg != nullptr) {
        (void)::GetWindowThreadProcessId(cur_fg, &fg_pid);
    }
    if (cur_fg == nullptr || fg_pid == ::GetCurrentProcessId()) {
        (void)::SetForegroundWindow(host_hwnd);
        if (::GetFocus() != host_hwnd) {
            (void)::SetFocus(host_hwnd);
        }
    }
}

} // namespace

InlineRenameController::InlineRenameController() {
    edit_box_ = std::make_shared<RenameInlineEditBox>(
        [this](int32_t delta) {
            AdvanceRenameByTab(delta);
        });

    edit_box_->SetOnTextChanged(
        [this](ui::InlineEditBox* sender, const std::wstring& text) {
            OnEditTextChanged(sender, text);
        });

    edit_box_->SetOnCommit(
        [this](ui::InlineEditBox* /*sender*/, const std::wstring& /*committed_text*/) {
            if (!committing_in_progress_) {
    (void)CommitCurrentRename();
    if (active_) {
        // Validation warning or user declined extension change -> stay on current item
        return;
    }
            }
        });

    edit_box_->SetOnCancel(
        [this](ui::InlineEditBox* /*sender*/) {
            CancelRename();
        });
}

InlineRenameController::~InlineRenameController() {
    CancelRename();
}

void InlineRenameController::BindServices(
    FileOperationEngine* file_op_engine,
    core::ConfigCenter* config_center,
    core::EventBus* event_bus,
    HWND owner_hwnd) {
    file_op_engine_ = file_op_engine;
    config_center_ = config_center;
    event_bus_ = event_bus;
    owner_hwnd_ = owner_hwnd;
}

bool InlineRenameController::BeginRename(
    const InlineRenameTarget& target,
    ui::Widget* parent_container) {
    if (target.raw_file_name.empty()) {
        return false;
    }

    // Refuse to rename any system virtual node (This PC / User Folder / Recycle Bin / Network) unless it's a pinned item
    if (!target.is_pinned_item_only &&
        (target.full_path_or_id.starts_with(L"shell:") ||
         target.full_path_or_id.starts_with(L"::{") ||
         target.full_path_or_id == kVirtualPathRecycleBin ||
         target.full_path_or_id == kClsidRecycleBin ||
         target.full_path_or_id == kVirtualPathThisPc ||
         target.full_path_or_id == kClsidThisPc ||
         target.full_path_or_id == kVirtualPathUserFiles ||
         target.full_path_or_id == kClsidUserFiles ||
         target.full_path_or_id == kVirtualPathNetwork ||
         target.full_path_or_id == kClsidNetwork ||
         IsLinuxWslRootPath(target.full_path_or_id) ||
         IsLinuxWslDistroRootPath(target.full_path_or_id) ||
         IsUncHostRootPath(target.full_path_or_id) ||
         IsUncShareRootPath(target.full_path_or_id) ||
         [&]() {
             PortableDeviceParsedPath wp{};
             return PortableDeviceManager::TryParsePath(target.full_path_or_id, wp) &&
                    (wp.is_device_root || wp.is_storage_root);
         }())) {
        return false;
    }

    if (active_) {
        (void)CommitCurrentRename();
    }

    if (parent_container != nullptr && edit_box_->GetParent() != parent_container) {
        if (edit_box_->GetParent() != nullptr) {
            (void)edit_box_->GetParent()->RemoveChild(edit_box_);
        }
        parent_container->AddChild(edit_box_);
    }

    current_target_ = target;
    preserved_hidden_extension_.clear();

    bool show_extensions = true;
    if (config_center_ != nullptr) {
        show_extensions = config_center_->GetConfig().file_manager.show_file_extensions;
    }

    std::wstring editable_text = target.raw_file_name;
    if (!target.is_directory && !target.is_pinned_item_only) {
        const std::wstring_view ext = ExtractExtensionView(target.raw_file_name);
        if (!ext.empty()) {
            // If NeverShowExt (.lnk/.url) or global show_file_extensions == false,
            // hide the extension in the edit box and preserve it for automatic re-attachment on commit!
            if (DesktopNamespaceModel::IsNeverShowExtension(ext) || !show_extensions) {
                preserved_hidden_extension_ = std::wstring(ext);
                editable_text = target.raw_file_name.substr(
                    0, target.raw_file_name.size() - ext.size());
            }
        }
    }

    EnsureHostWindowKeyboardFocus(
        (edit_box_->GetHost() != nullptr) ? edit_box_->GetHost()->GetHwnd() : owner_hwnd_);

    active_ = true;
    suppress_text_change_recursion_ = true;
    ApplyEditBoxPresentationForTarget(*edit_box_, target);
    edit_box_->SetBounds(target.edit_bounds_dip);
    edit_box_->SetText(editable_text, false);
    edit_box_->RefreshAutoHeight();
    suppress_text_change_recursion_ = false;

    edit_box_->SetVisible(true);
    edit_box_->RequestFocus();

    // Smart stem selection: if extension is visible in edit_box_, select only the stem before '.ext';
    // if extension is already stripped into preserved_hidden_extension_ or is a directory, select all!
    const bool select_entire_box =
        target.is_directory || target.is_pinned_item_only || !preserved_hidden_extension_.empty();
    edit_box_->SelectFileNameStem(select_entire_box);
    edit_box_->Invalidate();
    return true;
}

bool InlineRenameController::CommitCurrentRename() {
    if (!active_ || committing_in_progress_) {
        return false;
    }

    committing_in_progress_ = true;
    const InlineRenameTarget target_snapshot = current_target_;
    const std::wstring hidden_ext_snapshot = preserved_hidden_extension_;
    const std::wstring raw_edited = edit_box_->GetText();
    const RectF dirty_bounds = CombineDirtyEditBounds(
        target_snapshot.edit_bounds_dip,
        edit_box_ ? edit_box_->GetBounds() : RectF{});

    edit_box_->SetVisible(false);
    active_ = false;

    auto invalidate_parent_around_target = [&]() {
        if (edit_box_ != nullptr) {
            if (auto* parent = edit_box_->GetParent()) {
                parent->InvalidateLocalRect(dirty_bounds.Inflate(32.0f, 120.0f));
            }
        }
    };

    const std::wstring trimmed_stem = TrimLeadingAndTrailingSpacesAndTrailingDots(raw_edited);
    if (trimmed_stem.empty() && !target_snapshot.is_volume_label) {
        // Empty input cancels and restores original name
        preserved_hidden_extension_.clear();
        invalidate_parent_around_target();
        committing_in_progress_ = false;
        return false;
    }

    const std::wstring final_raw_name =
        target_snapshot.is_pinned_item_only
            ? trimmed_stem
            : BuildFinalRawFileName(trimmed_stem, hidden_ext_snapshot);

    if (final_raw_name == target_snapshot.raw_file_name) {
        preserved_hidden_extension_.clear();
        invalidate_parent_around_target();
        committing_in_progress_ = false;
        return true;
    }

    auto reopen_edit_session_for_revision = [&]() {
        current_target_ = target_snapshot;
        preserved_hidden_extension_ = hidden_ext_snapshot;
        EnsureHostWindowKeyboardFocus(
            (edit_box_->GetHost() != nullptr) ? edit_box_->GetHost()->GetHwnd() : owner_hwnd_);
        active_ = true;
        suppress_text_change_recursion_ = true;
        ApplyEditBoxPresentationForTarget(*edit_box_, target_snapshot);
        edit_box_->SetBounds(target_snapshot.edit_bounds_dip);
        edit_box_->SetText(raw_edited, false);
        edit_box_->RefreshAutoHeight();
        suppress_text_change_recursion_ = false;
        edit_box_->SetVisible(true);
        edit_box_->RequestFocus();
        edit_box_->SelectFileNameStem(
            target_snapshot.is_directory ||
            target_snapshot.is_pinned_item_only ||
            !hidden_ext_snapshot.empty());
        edit_box_->Invalidate();
    };

    // Guard against reserved DOS/Win32 device names (CON, PRN, AUX, NUL, COM1..9, LPT1..9)
    // and NTFS 255-character filename component limit.
    if (!target_snapshot.is_pinned_item_only && !target_snapshot.is_volume_label) {
        if (IsReservedDeviceFileName(final_raw_name)) {
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            TriggerValidationWarning(
                is_en ? L"The specified device name is invalid (CON, PRN, AUX, NUL, COM1-9, LPT1-9)."
                      : ZhUiC(L"指定的设备名无效（不可使用系统保留名称 CON / PRN / AUX / NUL / COM1-9 / LPT1-9）。"));
            reopen_edit_session_for_revision();
            committing_in_progress_ = false;
            return false;
        }
        if (final_raw_name.size() > 255) {
            const bool is_en = (I18n::GetLanguage() == Language::EnUS);
            TriggerValidationWarning(
                is_en ? L"The file name is too long (maximum 255 characters)."
                      : ZhUiC(L"文件名过长（单个文件名最长不超过 255 个字符）。"));
            reopen_edit_session_for_revision();
            committing_in_progress_ = false;
            return false;
        }
    }

    // Extension change confirmation prompt when extension was visible and modified by user
    if (!target_snapshot.is_directory &&
        !target_snapshot.is_pinned_item_only &&
        hidden_ext_snapshot.empty()) {
        if (!ConfirmExtensionChangeIfNeeded(target_snapshot.raw_file_name, final_raw_name)) {
            // User declined extension change ("No" / IDNO): cancel this rename, keep original file name
            // unchanged, and cleanly exit the rename state without re-opening or looping the dialog.
            preserved_hidden_extension_.clear();
            invalidate_parent_around_target();
            committing_in_progress_ = false;
            return false;
        }
    }

    bool handled_by_callback = false;
    if (on_commit_rename_) {
        handled_by_callback = on_commit_rename_(target_snapshot, final_raw_name);
    }

    if (!handled_by_callback && !target_snapshot.is_pinned_item_only && file_op_engine_ != nullptr) {
        HWND parent_hwnd = owner_hwnd_;
        if ((parent_hwnd == nullptr || ::IsWindow(parent_hwnd) == FALSE) &&
            edit_box_ != nullptr && edit_box_->GetHost() != nullptr) {
            parent_hwnd = edit_box_->GetHost()->GetHwnd();
        }
        file_op_engine_->RenameItemAsync(
            target_snapshot.full_path_or_id,
            final_raw_name,
            parent_hwnd);
    }

    preserved_hidden_extension_.clear();
    invalidate_parent_around_target();
    committing_in_progress_ = false;
    return true;
}

void InlineRenameController::CancelRename() {
    if (!active_ || committing_in_progress_) {
        return;
    }
    const InlineRenameTarget target_snapshot = current_target_;
    const RectF dirty_bounds = CombineDirtyEditBounds(
        target_snapshot.edit_bounds_dip,
        edit_box_ ? edit_box_->GetBounds() : RectF{});
    active_ = false;
    preserved_hidden_extension_.clear();
    if (edit_box_) {
        edit_box_->SetVisible(false);
        edit_box_->Invalidate();
        if (auto* parent = edit_box_->GetParent()) {
            parent->InvalidateLocalRect(dirty_bounds.Inflate(32.0f, 120.0f));
        }
    }
}

bool InlineRenameController::HandleKeyDown(ui::KeyEvent& event) {
    if (!active_ || !edit_box_ || !edit_box_->IsVisible()) {
        return false;
    }

    if (event.virtual_key == VK_TAB) {
        const int32_t delta =
            ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift) ? -1 : 1;
        event.handled = true;
        AdvanceRenameByTab(delta);
        return true;
    }

    edit_box_->OnKeyDown(event);
    return event.handled;
}

std::wstring InlineRenameController::SanitizeFileNameInput(
    std::wstring_view input_text,
    bool* out_had_illegal) {
    std::wstring clean;
    clean.reserve(input_text.size());
    bool had_illegal = false;

    for (wchar_t ch : input_text) {
        if (IsIllegalFileNameChar(ch)) {
            had_illegal = true;
        } else {
            clean.push_back(ch);
        }
    }

    if (out_had_illegal != nullptr) {
        *out_had_illegal = had_illegal;
    }
    return clean;
}

std::wstring InlineRenameController::BuildFinalRawFileName(
    std::wstring_view edited_text,
    std::wstring_view hidden_suffix) {
    std::wstring base = TrimLeadingAndTrailingSpacesAndTrailingDots(edited_text);
    if (base.empty()) {
        return {};
    }
    if (!hidden_suffix.empty()) {
        // Avoid duplicating suffix if the user manually typed the same extension while hidden
        if (!EqualsIgnoreCaseW(ExtractExtensionView(base), hidden_suffix)) {
            base.append(hidden_suffix);
        }
    }
    return base;
}

bool InlineRenameController::IsReservedDeviceFileName(std::wstring_view file_name) noexcept {
    // Win32 treats "CON", "CON.txt", "NUL.tar.gz", "COM1 " all as reserved device names:
    // extract everything before the first '.' and trim spaces.
    const size_t first_dot = file_name.find(L'.');
    std::wstring_view stem =
        (first_dot == std::wstring_view::npos) ? file_name : file_name.substr(0, first_dot);
    while (!stem.empty() && (stem.front() == L' ' || stem.front() == L'\t')) {
        stem.remove_prefix(1);
    }
    while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'\t')) {
        stem.remove_suffix(1);
    }

    if (stem.size() == 3) {
        return EqualsIgnoreCaseW(stem, L"CON") ||
               EqualsIgnoreCaseW(stem, L"PRN") ||
               EqualsIgnoreCaseW(stem, L"AUX") ||
               EqualsIgnoreCaseW(stem, L"NUL");
    }
    if (stem.size() == 4) {
        const std::wstring_view prefix = stem.substr(0, 3);
        const wchar_t digit = stem[3];
        const bool is_1_to_9 =
            (digit >= L'1' && digit <= L'9') ||
            digit == 0x00B9 || digit == 0x00B2 || digit == 0x00B3; // Superscript 1, 2, 3
        if (is_1_to_9 &&
            (EqualsIgnoreCaseW(prefix, L"COM") || EqualsIgnoreCaseW(prefix, L"LPT"))) {
            return true;
        }
    }
    return false;
}

void InlineRenameController::OnEditTextChanged(
    ui::InlineEditBox* sender,
    const std::wstring& new_text) {
    if (suppress_text_change_recursion_ || sender == nullptr) {
        return;
    }

    bool had_illegal = false;
    std::wstring sanitized = SanitizeFileNameInput(new_text, &had_illegal);
    const size_t max_editable_len =
        (preserved_hidden_extension_.size() < 255)
            ? (255 - preserved_hidden_extension_.size())
            : 255;

    if (had_illegal || sanitized.size() > max_editable_len) {
        const size_t prev_caret = (std::min)(sender->GetCaretIndex(), new_text.size());
        size_t removed_before_caret = 0;
        for (size_t i = 0; i < prev_caret; ++i) {
            if (IsIllegalFileNameChar(new_text[i])) {
                ++removed_before_caret;
            }
        }
        if (sanitized.size() > max_editable_len) {
            sanitized.resize(max_editable_len);
        }

        suppress_text_change_recursion_ = true;
        sender->SetText(sanitized, false);
        const size_t adjusted_caret =
            (prev_caret >= removed_before_caret) ? (prev_caret - removed_before_caret) : 0;
        const size_t clamped_caret = (std::min)(adjusted_caret, sanitized.size());
        sender->SetSelection(clamped_caret, clamped_caret);
        suppress_text_change_recursion_ = false;

        if (had_illegal) {
            TriggerIllegalCharFeedback();
        }
    }
}

void InlineRenameController::TriggerIllegalCharFeedback() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    const std::wstring_view msg =
        is_en ? L"A file name can't contain any of the following characters: \\ / : * ? \" < > |"
              : ZhUi(L"文件名不能包含下列任何字符: \\ / : * ? \" < > |");
    TriggerValidationWarning(msg);
}

void InlineRenameController::TriggerValidationWarning(std::wstring_view msg) {
    if (on_illegal_char_warning_) {
        on_illegal_char_warning_(current_target_.edit_bounds_dip, msg);
    } else if (event_bus_ != nullptr) {
        events::ShowMiniOsdEvent osd{};
        osd.kind = events::MiniOsdKind::ToastWarning;
        osd.messageText = std::wstring(msg);
        osd.durationMs = 2200;
        if (event_bus_->IsMainThread()) {
            event_bus_->Publish(osd);
        } else {
            event_bus_->PostToMainThread(std::move(osd));
        }
    } else {
        ::MessageBeep(MB_ICONWARNING);
    }
}

bool InlineRenameController::ConfirmExtensionChangeIfNeeded(
    std::wstring_view old_raw_name,
    std::wstring_view new_raw_name) const {
    const std::wstring_view old_ext = ExtractExtensionView(old_raw_name);
    const std::wstring_view new_ext = ExtractExtensionView(new_raw_name);

    if (old_ext.empty() || EqualsIgnoreCaseW(old_ext, new_ext)) {
        return true;
    }

    if (extension_confirm_callback_) {
        return extension_confirm_callback_(old_ext, new_ext);
    }

    const bool is_en = (I18n::GetLanguage() == Language::EnUS);

    HWND modal_parent = owner_hwnd_;
    if ((modal_parent == nullptr || ::IsWindow(modal_parent) == FALSE) &&
        edit_box_ != nullptr && edit_box_->GetHost() != nullptr) {
        const HWND host_hwnd = edit_box_->GetHost()->GetHwnd();
        if (host_hwnd != nullptr && ::IsWindow(host_hwnd) != FALSE) {
            modal_parent = host_hwnd;
        }
    }

    ui::MessageDialogRequest dlg{};
    dlg.owner_hwnd = modal_parent;
    dlg.tone = ui::MessageDialogTone::Warning;
    dlg.title = is_en ? L"Change File Extension" : std::wstring(ZhUiC(L"更改文件扩展名"));
    dlg.message = is_en
        ? L"If you change a file name extension, the file might become unusable. Are you sure you want to change it?"
        : std::wstring(ZhUiC(L"如果改变文件扩展名，可能会导致文件不可用。确实要更改吗？"));
    dlg.buttons = {
        {IDYES, is_en ? L"Change" : std::wstring(ZhUiC(L"更改")), ui::MessageDialogButtonStyle::Secondary},
        {IDCANCEL, is_en ? L"Cancel" : std::wstring(ZhUiC(L"取消")), ui::MessageDialogButtonStyle::Primary},
    };
    dlg.default_button_id = IDCANCEL;
    dlg.cancel_button_id = IDCANCEL;

    return ui::MessageDialogWindow::ShowModal(dlg).button_id == IDYES;
}

void InlineRenameController::AdvanceRenameByTab(int32_t direction_delta) {
    if (!active_) {
        return;
    }

    const std::wstring prev_path_or_id = current_target_.full_path_or_id;
    ui::Widget* parent_widget = edit_box_ ? edit_box_->GetParent() : nullptr;

    (void)CommitCurrentRename();

    if (adjacent_resolver_) {
        if (auto next_target = adjacent_resolver_(prev_path_or_id, direction_delta);
            next_target.has_value()) {
            (void)BeginRename(*next_target, parent_widget);
        }
    }
}

} // namespace liteshell::shell_view
