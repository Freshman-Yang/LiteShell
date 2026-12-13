#pragma once

#include "os/pch.h"
#include "ui/controls/InlineEditBox.h"
#include "shell_view/DesktopNamespaceModel.h"
#include "shell_view/FileOperationEngine.h"

namespace liteshell::shell_view {

// ============================================================================
// 3.1.4 & 3.5 InlineRenameController: Shared F2 + Tab Inline Rename Lifecycle
// Features smart stem selection (excluding .ext), hidden suffix preservation,
// real-time illegal character filtering (\ / : * ? " < > |), extension change
// confirmation, and Tab / Shift+Tab continuous adjacent item rename.
// ============================================================================

struct InlineRenameTarget {
    std::wstring full_path_or_id;
    std::wstring raw_file_name; // Full on-disk filename including extension (e.g. "Report.docx")
    RectF edit_bounds_dip{};    // Bounds in parent widget coordinates where the edit box is placed
    float max_edit_height_dip = 0.0f; // > 0 enables dynamic multi-line height growth up to this limit
    bool is_directory = false;
    bool is_pinned_item_only = false; // True when renaming a Start Menu / Quick Access item in pinned.toml
    bool multiline_icon_mode = false; // True in Desktop / File Manager icon grid views (12 DIP wrapped)
    bool is_volume_label = false;     // True for drive volume labels (allows empty to reset default, skips Win32 filename checks)
};

class InlineRenameController {
public:
    // Commit callback: invoked when user commits a valid new raw filename (with preserved extension).
    // Return true if the caller handled the rename itself, or false to let FileOperationEngine execute it.
    using CommitRenameCallback = std::function<bool(
        const InlineRenameTarget& target,
        const std::wstring& new_raw_file_name)>;

    // Adjacent item lookup callback for Tab (+1) / Shift+Tab (-1) continuous rename navigation.
    using AdjacentTargetResolver = std::function<std::optional<InlineRenameTarget>(
        const std::wstring& current_path_or_id,
        int32_t direction_delta)>;

    using IllegalCharWarningCallback = std::function<void(
        const RectF& edit_bounds_dip,
        std::wstring_view warning_message)>;

    using ExtensionChangeConfirmCallback = std::function<bool(
        std::wstring_view old_ext,
        std::wstring_view new_ext)>;

    InlineRenameController();
    ~InlineRenameController();

    InlineRenameController(const InlineRenameController&) = delete;
    InlineRenameController& operator=(const InlineRenameController&) = delete;

    void BindServices(
        FileOperationEngine* file_op_engine,
        core::ConfigCenter* config_center = nullptr,
        core::EventBus* event_bus = nullptr,
        HWND owner_hwnd = nullptr);

    // Returns the underlying LiteUI InlineEditBox widget (can be added as an overlay child to the host view).
    [[nodiscard]] const std::shared_ptr<ui::InlineEditBox>& GetEditBoxWidget() const noexcept {
        return edit_box_;
    }

    [[nodiscard]] bool IsRenaming() const noexcept { return active_; }
    [[nodiscard]] const InlineRenameTarget& GetActiveTarget() const noexcept { return current_target_; }

    // ------------------------------------------------------------------------
    // Lifecycle Control (Strictly F2 or Context Menu "Rename" — No Slow Double-Click)
    // ------------------------------------------------------------------------

    // Begins inline rename for the specified target, computing visible editable text
    // and selecting the filename stem (excluding extension).
    bool BeginRename(
        const InlineRenameTarget& target,
        ui::Widget* parent_container = nullptr);

    // Commits the current edit (validating illegal chars, re-attaching hidden extension,
    // and checking extension change confirmation).
    bool CommitCurrentRename();

    // Cancels the active rename session and hides the edit box without modifying the file.
    void CancelRename();

    // Intercepts Tab / Shift+Tab / Enter / Esc when active; call from host view's OnKeyDown if needed.
    bool HandleKeyDown(ui::KeyEvent& event);

    // ------------------------------------------------------------------------
    // Callbacks Configuration
    // ------------------------------------------------------------------------

    void SetOnCommitRename(CommitRenameCallback callback) {
        on_commit_rename_ = std::move(callback);
    }

    void SetAdjacentTargetResolver(AdjacentTargetResolver resolver) {
        adjacent_resolver_ = std::move(resolver);
    }

    void SetOnIllegalCharWarning(IllegalCharWarningCallback callback) {
        on_illegal_char_warning_ = std::move(callback);
    }

    void SetExtensionChangeConfirmCallback(ExtensionChangeConfirmCallback callback) {
        extension_confirm_callback_ = std::move(callback);
    }

    // ------------------------------------------------------------------------
    // Static Validation & Extension Protection Utilities
    // ------------------------------------------------------------------------

    // Returns true if ch is one of the 9 illegal Windows filename characters: \ / : * ? " < > |
    // or a control character (< 0x20).
    [[nodiscard]] static constexpr bool IsIllegalFileNameChar(wchar_t ch) noexcept {
        if (ch < 0x20) {
            return true;
        }
        switch (ch) {
            case L'\\':
            case L'/':
            case L':':
            case L'*':
            case L'?':
            case L'"':
            case L'<':
            case L'>':
            case L'|':
                return true;
            default:
                return false;
        }
    }

    // Strips all illegal characters from input_text and sets *out_had_illegal = true if any were removed.
    [[nodiscard]] static std::wstring SanitizeFileNameInput(
        std::wstring_view input_text,
        bool* out_had_illegal = nullptr);

    // Reconstructs the final on-disk raw filename from user-edited text and hidden extension state.
    [[nodiscard]] static std::wstring BuildFinalRawFileName(
        std::wstring_view edited_text,
        std::wstring_view hidden_suffix);

    // Returns true if file_name collides with a legacy Win32/DOS reserved device name
    // (CON, PRN, AUX, NUL, COM1..COM9, LPT1..LPT9, including CON.txt, NUL.tar.gz, etc.).
    [[nodiscard]] static bool IsReservedDeviceFileName(std::wstring_view file_name) noexcept;

private:
    void OnEditTextChanged(ui::InlineEditBox* sender, const std::wstring& new_text);
    void TriggerIllegalCharFeedback();
    void TriggerValidationWarning(std::wstring_view msg);
    bool ConfirmExtensionChangeIfNeeded(
        std::wstring_view old_raw_name,
        std::wstring_view new_raw_name) const;
    void AdvanceRenameByTab(int32_t direction_delta);

    FileOperationEngine* file_op_engine_{nullptr};
    core::ConfigCenter* config_center_{nullptr};
    core::EventBus* event_bus_{nullptr};
    HWND owner_hwnd_{nullptr};

    std::shared_ptr<ui::InlineEditBox> edit_box_;
    bool active_{false};
    bool suppress_text_change_recursion_{false};
    bool committing_in_progress_{false};

    InlineRenameTarget current_target_{};
    std::wstring preserved_hidden_extension_; // Non-empty when extension is hidden (.lnk/.url or show_file_extensions == false)

    CommitRenameCallback on_commit_rename_;
    AdjacentTargetResolver adjacent_resolver_;
    IllegalCharWarningCallback on_illegal_char_warning_;
    ExtensionChangeConfirmCallback extension_confirm_callback_;
};

} // namespace liteshell::shell_view

namespace liteshell {
using shell_view::InlineRenameController;
using shell_view::InlineRenameTarget;
} // namespace liteshell
