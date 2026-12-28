#pragma once

#include "os/pch.h"
#include "ui/Widget.h"
#include "ui/VirtualizedViewport.h"
#include "ui/controls/ButtonControl.h"
#include "ui/controls/InlineEditBox.h"
#include "ui/controls/PopupMenuWindow.h"
#include "shell_view/IconExtractionPipeline.h"
#include "modules/file_manager/DirectoryEnumerator.h"

namespace liteshell::modules::file_manager {

struct BreadcrumbSegment {
    std::wstring label;
    std::wstring target_path;
    RectF capsule_rect_local{};
    RectF chevron_rect_local{};
    bool has_chevron = true;
};

// ============================================================================
// 3.5.1 AddressBreadcrumbBar: Nav Buttons, Dual-Mode Breadcrumb/Path Input,
// Async Subfolder Chevron Popup, Terminal Launcher, Search Box & Preview Toggle
// ============================================================================

class AddressBreadcrumbBar : public ui::Widget {
public:
    using SimpleActionCallback = std::function<void()>;
    using NavigatePathCallback = std::function<void(const std::wstring& target_path)>;
    using SearchQueryCallback = std::function<void(const std::wstring& query, bool committed)>;
    using PreviewToggleCallback = std::function<void(bool open)>;
    using ActionsButtonCallback = std::function<void(const ui::PopupMenuPlacement& placement)>;
    using EjectDriveCallback = std::function<void(wchar_t drive_letter)>;

    inline static constexpr float kBarHeightDip = 42.0f;
    inline static constexpr float kInnerControlHeightDip = 34.0f;
    inline static constexpr float kNavButtonSizeDip = 32.0f;
    inline static constexpr float kActionsButtonWidthDip = 68.0f;
    inline static constexpr float kSearchBoxWidthDip = 236.0f;

    AddressBreadcrumbBar();
    ~AddressBreadcrumbBar() override;

    void BindEnumerator(DirectoryEnumerator* enumerator) noexcept {
        enumerator_ = enumerator;
    }
    void BindIconPipeline(shell_view::IconExtractionPipeline* icon_pipeline) noexcept;

    // Binds the top-level window root container so the virtualized '>' subfolder
    // dropdown overlay can float cleanly above all five layout zones.
    void BindPopupOverlayContainer(ui::Widget* root_overlay_container);
    void DismissSubfolderPopup(bool return_keyboard_focus = false);
    [[nodiscard]] bool IsSubfolderPopupOpen() const noexcept;
    void DismissAutocompletePopup(bool restore_original_text = false);
    [[nodiscard]] bool IsAutocompletePopupOpen() const noexcept;

    // ------------------------------------------------------------------------
    // Path, Navigation State & Preview Pane State Sync
    // ------------------------------------------------------------------------

    void SetCurrentPath(std::wstring path, std::wstring folder_display_title = {});
    [[nodiscard]] const std::wstring& GetCurrentPath() const noexcept { return current_path_; }

    void SetNavigationCapabilities(bool can_back, bool can_forward, bool can_up);
    void SetPreviewPaneOpen(bool is_open);
    [[nodiscard]] bool IsPreviewPaneOpen() const noexcept { return preview_pane_open_; }

    // Controls whether legacy inline Actions/Preview buttons are shown on the right of the address row
    // (hidden by default when ExplorerCommandBar provides the dedicated Win11 Command Bar row below).
    void SetShowInlineActionsControls(bool show);
    [[nodiscard]] bool GetShowInlineActionsControls() const noexcept { return show_inline_actions_; }

    // Controls contextual Recycle Bin actions ("Restore" / "Empty Recycle Bin") inside the address row.
    void SetRecycleBinActionsState(bool visible, bool has_items, bool has_selection);
    // Controls contextual removable-drive "Eject" action inside the address row when command bar is hidden.
    void SetEjectDriveActionState(wchar_t drive_letter);
    void RefreshLocalizedText();

    // ------------------------------------------------------------------------
    // Dual-Mode Address Bar & Search Box Focus Control
    // ------------------------------------------------------------------------

    // Enters text-editing mode on the address bar (Alt+D / Ctrl+L / F4 or click blank area).
    void EnterAddressEditMode();
    void ExitAddressEditMode(bool commit_input, bool return_focus_to_content = true);
    [[nodiscard]] bool IsInAddressEditMode() const noexcept { return address_edit_mode_; }

    // Focuses the right-side search input box (Ctrl+F).
    void FocusSearchBox();
    void FocusBreadcrumbFromKeyboard();
    void SetSearchQueryText(std::wstring query, bool notify = false);
    [[nodiscard]] std::wstring GetSearchQueryText() const;
    void SetSearchControlsEnabled(bool enabled);
    [[nodiscard]] bool AreSearchControlsEnabled() const noexcept { return search_controls_enabled_; }

    // ------------------------------------------------------------------------
    // Drop Target Hit-Testing on Breadcrumb Parent Capsules
    // ------------------------------------------------------------------------

    // If window_pos_dip hits a breadcrumb folder segment capsule, returns its target folder path
    // so dragged files can be dropped directly onto any ancestor folder node.
    [[nodiscard]] std::optional<std::wstring> HitTestBreadcrumbDropTarget(
        PointF window_pos_dip) const;

    // Static Path Decomposition & Terminal Command Detection
    [[nodiscard]] static std::vector<BreadcrumbSegment> BuildBreadcrumbSegments(
        std::wstring_view path);

    [[nodiscard]] static bool IsTerminalLaunchCommand(
        std::wstring_view trimmed_input,
        std::wstring* out_executable = nullptr);

    // Callbacks
    void SetOnBackClicked(SimpleActionCallback cb) { on_back_ = std::move(cb); }
    void SetOnForwardClicked(SimpleActionCallback cb) { on_forward_ = std::move(cb); }
    void SetOnUpClicked(SimpleActionCallback cb) { on_up_ = std::move(cb); }
    void SetOnRefreshClicked(SimpleActionCallback cb) { on_refresh_ = std::move(cb); }
    void SetOnNavigateRequested(NavigatePathCallback cb) { on_navigate_ = std::move(cb); }
    void SetOnNavigateNewTabRequested(NavigatePathCallback cb) { on_navigate_new_tab_ = std::move(cb); }
    void SetOnAddressSubmitted(NavigatePathCallback cb) { on_address_submitted_ = std::move(cb); }
    void SetOnSearchQueryChanged(SearchQueryCallback cb) { on_search_changed_ = std::move(cb); }
    void SetOnPreviewPaneToggled(PreviewToggleCallback cb) { on_preview_toggled_ = std::move(cb); }
    void SetOnActionsClicked(ActionsButtonCallback cb) { on_actions_clicked_ = std::move(cb); }
    void SetOnRecycleBinEmptyClicked(SimpleActionCallback cb) { on_recycle_empty_ = std::move(cb); }
    void SetOnRecycleBinRestoreClicked(SimpleActionCallback cb) { on_recycle_restore_ = std::move(cb); }
    void SetOnEjectDriveClicked(EjectDriveCallback cb) { on_eject_drive_ = std::move(cb); }
    void SetOnReturnFocusToContent(std::function<void(bool from_keyboard)> cb) {
        on_return_focus_to_content_ = std::move(cb);
    }

    // Widget overrides
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const ui::PaintContext& ctx) override;
    void OnPaintOverlay(const ui::PaintContext& ctx) override;
    void OnMouseMove(ui::MouseEvent& event) override;
    void OnMouseLeave(ui::MouseEvent& event) override;
    void OnMouseDown(ui::MouseEvent& event) override;
    void OnMouseUp(ui::MouseEvent& event) override;
    void OnKeyDown(ui::KeyEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;

private:
    class SubfolderDropdownOverlay;
    class AutocompleteDropdownOverlay;

    struct AutocompleteSuggestion {
        std::wstring display_text;
        std::wstring target_path;
        size_t match_start = 0;
        size_t match_length = 0;
        bool is_directory = true;
    };

    struct AutocompleteParentCacheEntry {
        uint64_t normalized_path_hash = 0;
        std::wstring normalized_parent_path;
        std::vector<std::pair<std::wstring, std::wstring>> subfolders;
        uint64_t populated_tick_ms = 0;
    };

    enum class FocusStopKind : uint8_t {
        Button = 0,
        OverflowCapsule = 1,
        SegmentCapsule = 2,
        AddressWell = 3,
    };

    struct FocusStop {
        FocusStopKind kind = FocusStopKind::AddressWell;
        ui::ButtonControl* button = nullptr;
        size_t segment_index = 0;
        RectF rect_local{};

        bool SameTarget(const FocusStop& other) const noexcept {
            return kind == other.kind && button == other.button && segment_index == other.segment_index;
        }
    };

    [[nodiscard]] std::vector<FocusStop> CollectFocusStops() const;
    void EnsureValidFocusStop(bool prefer_breadcrumb = true);
    void RebuildSegmentLayout(BrushAndFontCache* brushes = nullptr);
    void UpdateRecycleBinActionTexts();
    void UpdateEjectActionText();
    void CommitAddressInput(const std::wstring& raw_input, bool open_in_new_tab = false);
    void OpenOverflowPopup(bool from_keyboard = false);
    void RequestChevronSubfolderPopup(size_t segment_index, bool from_keyboard = false);
    void ShowSubfolderPopupOverlay(
        size_t segment_index,
        std::vector<std::pair<std::wstring, std::wstring>> subfolders,
        bool from_keyboard = false);
    void ResetAutocompleteState() noexcept;
    void UpdateAddressAutocomplete(const std::wstring& raw_text, bool open_dropdown);
    void ApplyAutocompleteResults(
        const std::wstring& typed_text,
        std::vector<AutocompleteSuggestion> items,
        bool allow_inline_prediction,
        bool open_dropdown);
    void ShowAutocompleteOverlay();
    void RepositionAutocompleteOverlay();
    void ApplyAutocompleteSelectionIndex(std::optional<size_t> next_index);
    bool HandleAddressEditAutocompleteKeyDown(ui::KeyEvent& event);

    std::shared_ptr<std::atomic<bool>> alive_token_;
    DirectoryEnumerator* enumerator_ = nullptr;
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    ui::Widget* overlay_container_ = nullptr;
    std::shared_ptr<SubfolderDropdownOverlay> subfolder_overlay_;
    std::shared_ptr<AutocompleteDropdownOverlay> autocomplete_overlay_;
    std::wstring current_path_;
    std::wstring current_title_;

    bool can_go_back_ = false;
    bool can_go_forward_ = false;
    bool can_go_up_ = false;
    bool preview_pane_open_ = false;
    bool show_inline_actions_ = false;
    bool recycle_actions_visible_ = false;
    bool recycle_has_items_ = false;
    bool recycle_has_selection_ = false;
    wchar_t eject_drive_letter_ = 0;
    Language last_applied_lang_ = Language::ZhCN;
    float context_divider_x_ = 0.0f;
    bool address_edit_mode_ = false;
    bool breadcrumb_box_hovered_ = false;
    bool search_controls_enabled_ = true;

    std::shared_ptr<ui::ButtonControl> btn_back_;
    std::shared_ptr<ui::ButtonControl> btn_forward_;
    std::shared_ptr<ui::ButtonControl> btn_up_;
    std::shared_ptr<ui::ButtonControl> btn_refresh_;
    std::shared_ptr<ui::InlineEditBox> address_edit_box_;
    std::shared_ptr<ui::InlineEditBox> search_edit_box_;
    std::shared_ptr<ui::ButtonControl> btn_recycle_restore_;
    std::shared_ptr<ui::ButtonControl> btn_recycle_empty_;
    std::shared_ptr<ui::ButtonControl> btn_eject_drive_;
    std::shared_ptr<ui::ButtonControl> btn_actions_;
    std::shared_ptr<ui::ButtonControl> btn_preview_toggle_;

    RectF breadcrumb_box_rect_local_{};
    RectF overflow_capsule_rect_local_{};
    RectF overflow_separator_rect_local_{};
    std::vector<BreadcrumbSegment> segments_;
    size_t first_visible_segment_index_ = 0;
    std::optional<size_t> hovered_segment_index_;
    bool hovered_segment_chevron_ = false;
    bool hovered_overflow_capsule_ = false;
    std::optional<FocusStop> focused_stop_;
    uint64_t pending_chevron_request_id_ = 0;

    // Session-scoped address bar path autocomplete state (cleared on ExitAddressEditMode)
    uint64_t autocomplete_request_id_ = 0;
    uint64_t autocomplete_in_flight_parent_hash_ = 0;
    bool autocomplete_suppressed_ = false;
    std::wstring autocomplete_original_text_;
    std::vector<AutocompleteSuggestion> autocomplete_items_;
    std::optional<size_t> autocomplete_selected_index_;
    std::vector<AutocompleteParentCacheEntry> autocomplete_parent_cache_;

    SimpleActionCallback on_back_;
    SimpleActionCallback on_forward_;
    SimpleActionCallback on_up_;
    SimpleActionCallback on_refresh_;
    NavigatePathCallback on_navigate_;
    NavigatePathCallback on_navigate_new_tab_;
    NavigatePathCallback on_address_submitted_;
    SearchQueryCallback on_search_changed_;
    PreviewToggleCallback on_preview_toggled_;
    ActionsButtonCallback on_actions_clicked_;
    SimpleActionCallback on_recycle_empty_;
    SimpleActionCallback on_recycle_restore_;
    EjectDriveCallback on_eject_drive_;
    std::function<void(bool from_keyboard)> on_return_focus_to_content_;
};

} // namespace liteshell::modules::file_manager
