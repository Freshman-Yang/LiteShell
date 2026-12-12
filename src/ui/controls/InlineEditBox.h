#pragma once

#include "os/pch.h"
#include "ui/Widget.h"

namespace liteshell::ui {

// ============================================================================
// 4.1.3 InlineEditBox: Windowless Text Edit Box with IME Caret Following,
// Selection Highlighting & Clipboard Shortcuts
// ============================================================================

class InlineEditBox : public Widget {
public:
    using TextChangedCallback = std::function<void(InlineEditBox* sender, const std::wstring& text)>;
    using CommitCallback = std::function<void(InlineEditBox* sender, const std::wstring& committed_text)>;
    using CancelCallback = std::function<void(InlineEditBox* sender)>;
    using CompositionChangedCallback = std::function<void(InlineEditBox* sender)>;

    inline static constexpr size_t kDefaultMaxLength = 2048;

    explicit InlineEditBox(std::wstring initial_text = {}, std::wstring placeholder = {});
    ~InlineEditBox() override = default;

    void SetText(std::wstring text, bool notify_callback = false);
    [[nodiscard]] const std::wstring& GetText() const noexcept { return text_; }

    void SetMaxLength(size_t max_length);
    [[nodiscard]] size_t GetMaxLength() const noexcept { return max_length_; }

    void SetPlaceholderText(std::wstring placeholder);
    [[nodiscard]] const std::wstring& GetPlaceholderText() const noexcept { return placeholder_; }

    // Optional inline ghost-text autocomplete suffix (completed via Right Arrow at end of text).
    void SetPredictionSuffix(std::wstring suffix);
    [[nodiscard]] const std::wstring& GetPredictionSuffix() const noexcept { return prediction_suffix_; }

    // Optional trailing 'X' clear button inside the edit box when non-empty.
    void SetShowClearButton(bool show);
    [[nodiscard]] bool GetShowClearButton() const noexcept { return show_clear_button_; }

    // Optional trailing eye reveal button inside the edit box for password entry.
    void SetShowPasswordRevealButton(bool show);
    [[nodiscard]] bool GetShowPasswordRevealButton() const noexcept { return show_password_reveal_button_; }

    // Masks displayed characters with bullets ('\u2022') for password/security key entry.
    void SetPasswordMode(bool enabled) noexcept;
    [[nodiscard]] bool IsPasswordMode() const noexcept { return password_mode_; }

    // Cancels any active OS IME composition string & candidate window on the host HWND.
    void CancelActiveImeComposition() noexcept;
    [[nodiscard]] const std::wstring& GetImeCompositionText() const noexcept { return ime_composition_; }

    // Chromeless mode omits the rounded box background & border for embedded header/search bars.
    void SetChromeless(bool chromeless) noexcept;
    [[nodiscard]] bool IsChromeless() const noexcept { return chromeless_; }

    // Overrides TextFormatRole size when > 0 (e.g. 28 DIP Spotlight search bar).
    void SetCustomFontSizeDip(float font_size_dip) noexcept;
    [[nodiscard]] float GetCustomFontSizeDip() const noexcept { return custom_font_size_dip_; }

    void ClearUndoHistory() noexcept;

    void SetLeadingIcon(FluentIconGlyph glyph);
    void ClearLeadingIcon() noexcept { has_leading_icon_ = false; Invalidate(); }

    void SetTextFormatRole(TextFormatRole role) noexcept { text_role_ = role; Invalidate(); }
    [[nodiscard]] TextFormatRole GetTextFormatRole() const noexcept { return text_role_; }

    void SetWordWrap(bool enabled) noexcept;
    [[nodiscard]] bool GetWordWrap() const noexcept { return word_wrap_; }

    void SetTextAlignment(DWRITE_TEXT_ALIGNMENT alignment) noexcept;
    [[nodiscard]] DWRITE_TEXT_ALIGNMENT GetTextAlignment() const noexcept { return text_alignment_; }

    // When word_wrap is enabled and max_height_dip > 0, automatically resizes widget height
    // within [min_height_dip, max_height_dip] to fit wrapped text lines.
    void SetAutoHeightBounds(float min_height_dip, float max_height_dip) noexcept;
    void RefreshAutoHeight();

    void SetCommitOnFocusLost(bool commit_on_blur) noexcept { commit_on_focus_lost_ = commit_on_blur; }
    [[nodiscard]] bool GetCommitOnFocusLost() const noexcept { return commit_on_focus_lost_; }

    void SetCancelOnFocusLost(bool cancel_on_blur) noexcept { cancel_on_focus_lost_ = cancel_on_blur; }
    [[nodiscard]] bool GetCancelOnFocusLost() const noexcept { return cancel_on_focus_lost_; }

    // Fill-only border style (omits DrawRoundedRectangle stroke tessellation
    // and uses a crisp Fluent bottom hairline / focus accent bar instead).
    void SetFillOnlyBorder(bool enabled) noexcept {
        if (fill_only_border_ != enabled) {
            fill_only_border_ = enabled;
            Invalidate();
        }
    }
    [[nodiscard]] bool IsFillOnlyBorder() const noexcept { return fill_only_border_; }

    // Selection & Caret Manipulation
    void SetSelection(size_t anchor_index, size_t caret_index);
    void SelectAll();
    void ClearSelection();

    // Selects the filename stem excluding extension (for F2 inline file rename).
    void SelectFileNameStem(bool is_directory = false);

    [[nodiscard]] bool HasSelection() const noexcept { return selection_anchor_ != caret_index_; }
    [[nodiscard]] std::pair<size_t, size_t> GetOrderedSelectionRange() const noexcept;
    [[nodiscard]] std::wstring GetSelectedText() const;
    [[nodiscard]] size_t GetCaretIndex() const noexcept { return caret_index_; }

    // Clipboard & Editing Operations
    void ReplaceSelection(std::wstring_view replacement, bool notify_callback = true);
    void CopySelectionToClipboard() const;
    void CutSelectionToClipboard();
    void PasteFromClipboard();

    // Callbacks
    void SetOnTextChanged(TextChangedCallback callback) { on_text_changed_ = std::move(callback); }
    void SetOnCommit(CommitCallback callback) { on_commit_ = std::move(callback); }
    void SetOnCancel(CancelCallback callback) { on_cancel_ = std::move(callback); }
    void SetOnCompositionChanged(CompositionChangedCallback callback) {
        on_composition_changed_ = std::move(callback);
    }

    // Widget overrides
    SizeF Measure(const SizeF& available_size_dip) override;
    void Arrange(const RectF& final_rect_dip) override;
    void OnPaint(const PaintContext& ctx) override;
    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override;
    void OnMouseLeave(MouseEvent& event) override;
    void OnMouseDown(MouseEvent& event) override;
    void OnMouseMove(MouseEvent& event) override;
    void OnMouseUp(MouseEvent& event) override;
    void OnMouseDoubleClick(MouseEvent& event) override;
    void OnMouseWheel(MouseEvent& event) override;
    void OnMouseCaptureLost() override;
    void OnKeyDown(KeyEvent& event) override;
    void OnChar(CharEvent& event) override;
    void OnImeComposition(ImeCompositionEvent& event) override;
    void OnFocusGained() override;
    void OnFocusLost() override;
    [[nodiscard]] std::optional<RectF> GetImeCaretRectDip() const noexcept override;
    [[nodiscard]] bool WantsCaretBlinkTimer() const noexcept override;
    void OnCaretBlinkTimer() override;

private:
    enum class UndoEditKind : uint8_t {
        None = 0,
        Typing,
        Deleting,
        Discrete,
    };

    struct UndoSnapshot {
        std::wstring text;
        size_t selection_anchor = 0;
        size_t caret_index = 0;
    };

    [[nodiscard]] BrushAndFontCache* ResolveBrushes() const noexcept;
    [[nodiscard]] bool ShouldShowCaret() const noexcept;
    void ResetCaretBlink() noexcept;
    void PushUndoSnapshot(UndoEditKind kind);
    void PerformUndo();
    [[nodiscard]] RectF GetTextViewportLocalRect() const noexcept;
    [[nodiscard]] std::optional<RectF> GetClearButtonLocalRect() const noexcept;
    [[nodiscard]] std::optional<RectF> GetRevealButtonLocalRect() const noexcept;
    [[nodiscard]] std::wstring BuildDisplayString() const;
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> CreateSingleLineLayout(
        BrushAndFontCache* brushes,
        std::wstring_view str,
        float max_width_dip,
        float max_height_dip,
        bool enable_ellipsis_trimming,
        bool allow_cache = false) const;
    [[nodiscard]] Microsoft::WRL::ComPtr<IDWriteTextLayout> CreateWrappedLayout(
        BrushAndFontCache* brushes,
        std::wstring_view str,
        float wrap_width_dip) const;
    [[nodiscard]] float MeasureSubstringWidthDip(
        BrushAndFontCache* brushes,
        std::wstring_view str,
        size_t char_count) const;
    [[nodiscard]] size_t HitTestCharacterIndex(
        BrushAndFontCache* brushes,
        PointF local_pos_dip) const;
    void EnsureCaretVisible(BrushAndFontCache* brushes);
    void NotifyTextChanged();

    std::wstring text_;
    std::wstring placeholder_;
    std::wstring prediction_suffix_;
    std::wstring ime_composition_;
    size_t ime_cursor_offset_ = 0;
    size_t max_length_ = kDefaultMaxLength;
    wchar_t pending_high_surrogate_ = 0;

    size_t selection_anchor_ = 0;
    size_t caret_index_ = 0;
    mutable float horizontal_scroll_dip_ = 0.0f;
    mutable float vertical_scroll_dip_ = 0.0f;
    mutable float cached_wrapped_text_offset_y_dip_ = 0.0f;
    mutable float cached_caret_local_x_dip_ = 8.0f;
    mutable float cached_caret_local_y_dip_ = 4.0f;
    mutable float cached_caret_height_dip_ = 16.0f;
    float auto_min_height_dip_ = 0.0f;
    float auto_max_height_dip_ = 0.0f;
    float custom_font_size_dip_ = 0.0f;

    std::vector<UndoSnapshot> undo_stack_;
    UndoEditKind last_undo_kind_ = UndoEditKind::None;

    TextFormatRole text_role_ = TextFormatRole::Body;
    DWRITE_TEXT_ALIGNMENT text_alignment_ = DWRITE_TEXT_ALIGNMENT_LEADING;
    bool chromeless_ = false;
    bool fill_only_border_ = false;
    bool word_wrap_ = false;
    bool has_leading_icon_ = false;
    FluentIconGlyph leading_glyph_ = FluentIconGlyph::Search;
    bool show_clear_button_ = false;
    bool show_password_reveal_button_ = false;
    bool password_mode_ = false;
    bool clear_button_hovered_ = false;
    bool reveal_button_hovered_ = false;
    bool is_selecting_with_mouse_ = false;
    bool commit_on_focus_lost_ = false;
    bool cancel_on_focus_lost_ = true;
    bool session_settled_ = false;
    bool caret_visible_ = false;

    TextChangedCallback on_text_changed_;
    CommitCallback on_commit_;
    CancelCallback on_cancel_;
    CompositionChangedCallback on_composition_changed_;
};

} // namespace liteshell::ui

namespace liteshell {
using ui::InlineEditBox;
} // namespace liteshell
