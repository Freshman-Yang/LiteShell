#include "os/pch.h"
#include "ui/controls/InlineEditBox.h"

namespace liteshell::ui {

namespace {

constexpr size_t kMaxImeCompositionUnits = 512;
constexpr size_t kMaxUndoSnapshots = 12;

[[nodiscard]] constexpr bool IsHighSurrogateUnit(wchar_t ch) noexcept {
    return ch >= 0xD800 && ch <= 0xDBFF;
}

[[nodiscard]] constexpr bool IsLowSurrogateUnit(wchar_t ch) noexcept {
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

// Ensures index never splits a valid UTF-16 surrogate pair [high, low].
[[nodiscard]] constexpr size_t SnapIndexToCodePointBoundary(std::wstring_view str, size_t idx) noexcept {
    idx = (std::min)(idx, str.size());
    if (idx > 0 && idx < str.size() && IsHighSurrogateUnit(str[idx - 1]) && IsLowSurrogateUnit(str[idx])) {
        --idx;
    }
    return idx;
}

[[nodiscard]] constexpr size_t PrevCodePointIndex(std::wstring_view str, size_t idx) noexcept {
    idx = (std::min)(idx, str.size());
    if (idx == 0) {
        return 0;
    }
    --idx;
    if (idx > 0 && IsLowSurrogateUnit(str[idx]) && IsHighSurrogateUnit(str[idx - 1])) {
        --idx;
    }
    return idx;
}

[[nodiscard]] constexpr size_t NextCodePointIndex(std::wstring_view str, size_t idx) noexcept {
    if (idx >= str.size()) {
        return str.size();
    }
    if (idx + 1 < str.size() && IsHighSurrogateUnit(str[idx]) && IsLowSurrogateUnit(str[idx + 1])) {
        return idx + 2;
    }
    return idx + 1;
}

// Filters single-line control characters (CR/LF/Tab/DEL) and invalid isolated surrogates,
// truncating cleanly at UTF-16 code point boundary up to max_code_units.
[[nodiscard]] std::wstring SanitizeSingleLineUtf16(std::wstring_view input, size_t max_code_units) {
    std::wstring clean;
    if (max_code_units == 0 || input.empty()) {
        return clean;
    }
    clean.reserve((std::min)(input.size(), max_code_units));

    for (size_t i = 0; i < input.size();) {
        const wchar_t ch = input[i];
        if (IsHighSurrogateUnit(ch)) {
            if (i + 1 < input.size() && IsLowSurrogateUnit(input[i + 1])) {
                if (clean.size() + 2 > max_code_units) {
                    break;
                }
                clean.push_back(ch);
                clean.push_back(input[i + 1]);
                i += 2;
            } else {
                ++i; // Skip isolated high surrogate
            }
            continue;
        }
        if (IsLowSurrogateUnit(ch)) {
            ++i; // Skip isolated low surrogate
            continue;
        }
        if (ch >= 0x20 && ch != 0x7F) {
            if (clean.size() + 1 > max_code_units) {
                break;
            }
            clean.push_back(ch);
        }
        ++i;
    }
    return clean;
}

[[nodiscard]] constexpr uint8_t ClassifyWordChar(wchar_t ch) noexcept {
    if (ch <= L' ' || ch == 0x3000) {
        return 0; // Whitespace
    }
    switch (ch) {
        case L'\\':
        case L'/':
        case L'.':
        case L'-':
        case L'_':
        case L':':
        case L';':
        case L',':
        case L'(':
        case L')':
        case L'[':
        case L']':
        case L'{':
        case L'}':
        case L'"':
        case L'\'':
        case L'=':
        case L'+':
        case L'&':
        case L'|':
            return 1; // Path / command delimiters
        default:
            return 2; // Word / identifier / CJK characters
    }
}

[[nodiscard]] size_t PrevWordBoundaryIndex(std::wstring_view str, size_t idx) noexcept {
    size_t cur = SnapIndexToCodePointBoundary(str, idx);
    while (cur > 0) {
        const size_t prev = PrevCodePointIndex(str, cur);
        if (ClassifyWordChar(str[prev]) != 0) {
            break;
        }
        cur = prev;
    }
    if (cur == 0) {
        return 0;
    }
    const size_t first_prev = PrevCodePointIndex(str, cur);
    const uint8_t target_cat = ClassifyWordChar(str[first_prev]);
    cur = first_prev;
    while (cur > 0) {
        const size_t prev = PrevCodePointIndex(str, cur);
        if (ClassifyWordChar(str[prev]) != target_cat) {
            break;
        }
        cur = prev;
    }
    return cur;
}

[[nodiscard]] size_t NextWordBoundaryIndex(std::wstring_view str, size_t idx) noexcept {
    size_t cur = SnapIndexToCodePointBoundary(str, idx);
    while (cur < str.size() && ClassifyWordChar(str[cur]) == 0) {
        cur = NextCodePointIndex(str, cur);
    }
    if (cur >= str.size()) {
        return str.size();
    }
    const uint8_t target_cat = ClassifyWordChar(str[cur]);
    while (cur < str.size() && ClassifyWordChar(str[cur]) == target_cat) {
        cur = NextCodePointIndex(str, cur);
    }
    return cur;
}

} // namespace

InlineEditBox::InlineEditBox(std::wstring initial_text, std::wstring placeholder)
    : text_(SanitizeSingleLineUtf16(initial_text, kDefaultMaxLength)),
      placeholder_(std::move(placeholder)),
      selection_anchor_(text_.size()),
      caret_index_(text_.size()) {
    corner_radius_dip_ = 6.0f;
    focusable_ = true;
    clip_to_bounds_ = true;
    cursor_ = CursorType::IBeam;
    layout_constraint_.padding = ThicknessF{10.0f, 4.0f};
    layout_constraint_.preferred_height_dip = 32.0f;
    layout_constraint_.min_height_dip = 26.0f;
}

BrushAndFontCache* InlineEditBox::ResolveBrushes() const noexcept {
    return (GetHost() != nullptr) ? GetHost()->GetBrushes() : nullptr;
}

bool InlineEditBox::ShouldShowCaret() const noexcept {
    return IsFocused() && (!HasSelection() || !ime_composition_.empty());
}

bool InlineEditBox::WantsCaretBlinkTimer() const noexcept {
    return ShouldShowCaret();
}

void InlineEditBox::ResetCaretBlink() noexcept {
    if (!ShouldShowCaret()) {
        caret_visible_ = false;
        if (auto* host = GetHost()) {
            host->StopCaretBlinkTimer();
        }
        return;
    }
    caret_visible_ = true;
    if (auto* host = GetHost()) {
        host->RestartCaretBlinkTimer();
    }
}

void InlineEditBox::OnCaretBlinkTimer() {
    if (!ShouldShowCaret()) {
        if (caret_visible_) {
            caret_visible_ = false;
            Invalidate();
        }
        if (auto* host = GetHost()) {
            host->StopCaretBlinkTimer();
        }
        return;
    }
    caret_visible_ = !caret_visible_;
    Invalidate();
}

void InlineEditBox::PushUndoSnapshot(UndoEditKind kind) {
    if (password_mode_) {
        return;
    }
    if (kind != UndoEditKind::Discrete && kind == last_undo_kind_ && !undo_stack_.empty()) {
        return;
    }
    if (!undo_stack_.empty() && undo_stack_.back().text == text_) {
        undo_stack_.back().selection_anchor = selection_anchor_;
        undo_stack_.back().caret_index = caret_index_;
        last_undo_kind_ = kind;
        return;
    }
    if (undo_stack_.size() >= kMaxUndoSnapshots) {
        undo_stack_.erase(undo_stack_.begin());
    }
    undo_stack_.push_back(UndoSnapshot{text_, selection_anchor_, caret_index_});
    last_undo_kind_ = kind;
}

void InlineEditBox::ClearUndoHistory() noexcept {
    undo_stack_.clear();
    undo_stack_.shrink_to_fit();
    last_undo_kind_ = UndoEditKind::None;
}

void InlineEditBox::PerformUndo() {
    if (password_mode_ || undo_stack_.empty()) {
        return;
    }
    CancelActiveImeComposition();
    UndoSnapshot snap = std::move(undo_stack_.back());
    undo_stack_.pop_back();
    last_undo_kind_ = UndoEditKind::None;

    text_ = SanitizeSingleLineUtf16(snap.text, max_length_);
    prediction_suffix_.clear();
    selection_anchor_ = SnapIndexToCodePointBoundary(text_, snap.selection_anchor);
    caret_index_ = SnapIndexToCodePointBoundary(text_, snap.caret_index);
    session_settled_ = false;
    RefreshAutoHeight();
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
    NotifyTextChanged();
}

void InlineEditBox::SetChromeless(bool chromeless) noexcept {
    if (chromeless_ != chromeless) {
        chromeless_ = chromeless;
        Invalidate();
    }
}

void InlineEditBox::SetCustomFontSizeDip(float font_size_dip) noexcept {
    const float clamped = (font_size_dip > 0.0f) ? std::clamp(font_size_dip, 8.0f, 72.0f) : 0.0f;
    if (std::abs(custom_font_size_dip_ - clamped) > 0.05f) {
        custom_font_size_dip_ = clamped;
        RefreshAutoHeight();
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::SetMaxLength(size_t max_length) {
    max_length_ = (std::max)(size_t{1}, max_length);
    if (text_.size() > max_length_) {
        const size_t cut = SnapIndexToCodePointBoundary(text_, max_length_);
        text_.erase(cut);
        selection_anchor_ = SnapIndexToCodePointBoundary(text_, selection_anchor_);
        caret_index_ = SnapIndexToCodePointBoundary(text_, caret_index_);
        RefreshAutoHeight();
        EnsureCaretVisible(ResolveBrushes());
        ResetCaretBlink();
        Invalidate();
    }
}

void InlineEditBox::SetText(std::wstring text, bool notify_callback) {
    std::wstring sanitized = SanitizeSingleLineUtf16(text, max_length_);
    session_settled_ = false;
    if (!notify_callback) {
        ClearUndoHistory();
    }
    if (text_ == sanitized && ime_composition_.empty() && prediction_suffix_.empty()) {
        if (selection_anchor_ != text_.size() || caret_index_ != text_.size()) {
            caret_index_ = text_.size();
            selection_anchor_ = caret_index_;
            EnsureCaretVisible(ResolveBrushes());
            ResetCaretBlink();
            Invalidate();
        }
        return;
    }
    if (notify_callback && !text_.empty()) {
        PushUndoSnapshot(UndoEditKind::Discrete);
    }
    text_ = std::move(sanitized);
    prediction_suffix_.clear();
    ime_composition_.clear();
    ime_cursor_offset_ = 0;
    pending_high_surrogate_ = 0;
    session_settled_ = false;
    caret_index_ = text_.size();
    selection_anchor_ = caret_index_;
    horizontal_scroll_dip_ = 0.0f;
    vertical_scroll_dip_ = 0.0f;
    RefreshAutoHeight();
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
    if (notify_callback) {
        NotifyTextChanged();
    }
}

void InlineEditBox::SetPlaceholderText(std::wstring placeholder) {
    if (placeholder_ != placeholder) {
        placeholder_ = std::move(placeholder);
        Invalidate();
    }
}

void InlineEditBox::SetPredictionSuffix(std::wstring suffix) {
    std::wstring clean = SanitizeSingleLineUtf16(suffix, 256);
    if (prediction_suffix_ != clean) {
        prediction_suffix_ = std::move(clean);
        Invalidate();
    }
}

void InlineEditBox::SetShowClearButton(bool show) {
    if (show_clear_button_ != show) {
        show_clear_button_ = show;
        clear_button_hovered_ = false;
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::SetShowPasswordRevealButton(bool show) {
    if (show_password_reveal_button_ != show) {
        show_password_reveal_button_ = show;
        reveal_button_hovered_ = false;
        if (show) {
            clear_button_hovered_ = false;
        }
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::SetPasswordMode(bool enabled) noexcept {
    if (password_mode_ != enabled) {
        password_mode_ = enabled;
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::CancelActiveImeComposition() noexcept {
    HWND hwnd = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
    if (hwnd != nullptr && ::IsWindow(hwnd)) {
        if (HIMC himc = ::ImmGetContext(hwnd)) {
            ::ImmNotifyIME(himc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(hwnd, himc);
        }
    }
    if (!ime_composition_.empty() || ime_cursor_offset_ != 0) {
        ime_composition_.clear();
        ime_cursor_offset_ = 0;
        ResetCaretBlink();
        Invalidate();
        if (on_composition_changed_) {
            auto self_guard = weak_from_this().lock();
            auto cb = on_composition_changed_;
            cb(this);
        }
    }
}

void InlineEditBox::SetLeadingIcon(FluentIconGlyph glyph) {
    has_leading_icon_ = true;
    leading_glyph_ = glyph;
    EnsureCaretVisible(ResolveBrushes());
    Invalidate();
}

void InlineEditBox::SetWordWrap(bool enabled) noexcept {
    if (word_wrap_ != enabled) {
        word_wrap_ = enabled;
        horizontal_scroll_dip_ = 0.0f;
        vertical_scroll_dip_ = 0.0f;
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::SetTextAlignment(DWRITE_TEXT_ALIGNMENT alignment) noexcept {
    if (text_alignment_ != alignment) {
        text_alignment_ = alignment;
        EnsureCaretVisible(ResolveBrushes());
        Invalidate();
    }
}

void InlineEditBox::SetAutoHeightBounds(float min_height_dip, float max_height_dip) noexcept {
    auto_min_height_dip_ = (std::max)(0.0f, min_height_dip);
    auto_max_height_dip_ = (max_height_dip > 0.0f)
        ? (std::max)(auto_min_height_dip_, max_height_dip)
        : 0.0f;
}

void InlineEditBox::RefreshAutoHeight() {
    if (!word_wrap_ || auto_max_height_dip_ <= 0.0f || bounds_dip_.Width() <= 4.0f) {
        return;
    }

    const float wrap_w = (std::max)(16.0f, GetTextViewportLocalRect().Width());
    const std::wstring display_str = BuildDisplayString();
    auto* brushes = ResolveBrushes();

    float measured_text_h = 16.0f;
    if (brushes != nullptr) {
        const std::wstring_view measure_str = display_str.empty()
            ? std::wstring_view{L" "}
            : std::wstring_view{display_str};
        if (auto layout = CreateWrappedLayout(brushes, measure_str, wrap_w)) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                measured_text_h = (std::max)(12.0f, tm.height);
            }
            if (!display_str.empty()) {
                const size_t effective_caret = ime_composition_.empty()
                    ? caret_index_
                    : (GetOrderedSelectionRange().first + ime_cursor_offset_);
                float cx = 0.0f;
                float cy = 0.0f;
                DWRITE_HIT_TEST_METRICS htm{};
                if (SUCCEEDED(layout->HitTestTextPosition(
                        static_cast<UINT32>((std::min)(effective_caret, display_str.size())),
                        FALSE,
                        &cx,
                        &cy,
                        &htm))) {
                    measured_text_h = (std::max)(measured_text_h, cy + htm.height);
                }
            }
        }
    } else {
        const size_t approx_cols = (std::max)(size_t{4}, static_cast<size_t>(wrap_w / 10.0f));
        const size_t lines = display_str.empty()
            ? size_t{1}
            : ((display_str.size() + approx_cols - 1) / approx_cols);
        measured_text_h = static_cast<float>(lines) * 16.0f;
    }

    const float raw_h = std::ceil(measured_text_h + layout_constraint_.padding.Vertical());
    const float min_h = (std::max)(layout_constraint_.min_height_dip, auto_min_height_dip_);
    const float max_h = (std::max)(min_h, auto_max_height_dip_);
    const float clamped_h = std::clamp(raw_h, min_h, max_h);
    if (std::abs(bounds_dip_.Height() - clamped_h) >= 0.5f) {
        const RectF old_bounds = bounds_dip_;
        if (auto* parent = GetParent()) {
            parent->InvalidateLocalRect(old_bounds.Inflate(4.0f, 4.0f));
        } else {
            Invalidate();
        }
        SetBounds(RectF::FromXYWH(bounds_dip_.left, bounds_dip_.top, bounds_dip_.Width(), clamped_h));
        Invalidate();
    }
}

void InlineEditBox::SetSelection(size_t anchor_index, size_t caret_index) {
    last_undo_kind_ = UndoEditKind::None;
    selection_anchor_ = SnapIndexToCodePointBoundary(text_, anchor_index);
    caret_index_ = SnapIndexToCodePointBoundary(text_, caret_index);
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
}

void InlineEditBox::SelectAll() {
    SetSelection(0, text_.size());
}

void InlineEditBox::ClearSelection() {
    SetSelection(caret_index_, caret_index_);
}

void InlineEditBox::SelectFileNameStem(bool is_directory) {
    if (text_.empty()) {
        SetSelection(0, 0);
        return;
    }
    if (is_directory) {
        SelectAll();
        return;
    }
    const size_t dot_pos = text_.find_last_of(L'.');
    if (dot_pos != std::wstring::npos && dot_pos > 0) {
        SetSelection(0, dot_pos);
    } else {
        SelectAll();
    }
}

std::pair<size_t, size_t> InlineEditBox::GetOrderedSelectionRange() const noexcept {
    return {
        (std::min)(selection_anchor_, caret_index_),
        (std::max)(selection_anchor_, caret_index_),
    };
}

std::wstring InlineEditBox::GetSelectedText() const {
    const auto [sel_start, sel_end] = GetOrderedSelectionRange();
    if (sel_end <= sel_start || sel_start >= text_.size()) {
        return {};
    }
    return text_.substr(sel_start, sel_end - sel_start);
}

void InlineEditBox::ReplaceSelection(std::wstring_view replacement, bool notify_callback) {
    const auto [sel_start_raw, sel_end_raw] = GetOrderedSelectionRange();
    const size_t sel_start = SnapIndexToCodePointBoundary(text_, sel_start_raw);
    const size_t sel_end = SnapIndexToCodePointBoundary(text_, sel_end_raw);
    const size_t selected_len = sel_end - sel_start;
    const size_t kept_len = text_.size() - selected_len;
    const size_t remaining_capacity = (kept_len < max_length_) ? (max_length_ - kept_len) : 0;

    const std::wstring clean = SanitizeSingleLineUtf16(replacement, remaining_capacity);
    if (clean.empty() && selected_len == 0) {
        return;
    }

    const UndoEditKind undo_kind =
        (selected_len > 0 || clean.size() > 2)
            ? UndoEditKind::Discrete
            : (clean.empty() ? UndoEditKind::Deleting : UndoEditKind::Typing);
    PushUndoSnapshot(undo_kind);

    session_settled_ = false;
    text_.replace(sel_start, selected_len, clean);
    caret_index_ = sel_start + clean.size();
    selection_anchor_ = caret_index_;
    RefreshAutoHeight();
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
    if (notify_callback) {
        NotifyTextChanged();
    }
}

void InlineEditBox::CopySelectionToClipboard() const {
    if (password_mode_) {
        return;
    }
    const std::wstring selected = GetSelectedText();
    if (selected.empty()) {
        return;
    }

    HWND owner = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
    if (::OpenClipboard(owner) == FALSE) {
        return;
    }
    ::EmptyClipboard();

    const size_t bytes = (selected.size() + 1) * sizeof(wchar_t);
    HGLOBAL hmem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hmem != nullptr) {
        void* ptr = ::GlobalLock(hmem);
        if (ptr != nullptr) {
            std::memcpy(ptr, selected.c_str(), bytes);
            ::GlobalUnlock(hmem);
            if (::SetClipboardData(CF_UNICODETEXT, hmem) == nullptr) {
                ::GlobalFree(hmem);
            }
        } else {
            ::GlobalFree(hmem);
        }
    }
    ::CloseClipboard();
}

void InlineEditBox::CutSelectionToClipboard() {
    if (password_mode_ || !HasSelection()) {
        return;
    }
    CopySelectionToClipboard();
    ReplaceSelection(L"", true);
}

void InlineEditBox::PasteFromClipboard() {
    HWND owner = (GetHost() != nullptr) ? GetHost()->GetHwnd() : nullptr;
    if (::IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
        return;
    }
    if (::OpenClipboard(owner) == FALSE) {
        return;
    }

    const auto [sel_start_raw, sel_end_raw] = GetOrderedSelectionRange();
    const size_t sel_start = SnapIndexToCodePointBoundary(text_, sel_start_raw);
    const size_t sel_end = SnapIndexToCodePointBoundary(text_, sel_end_raw);
    const size_t kept_len = text_.size() - (sel_end - sel_start);
    const size_t remaining_capacity = (kept_len < max_length_) ? (max_length_ - kept_len) : 0;

    std::wstring pasted;
    if (remaining_capacity > 0) {
        HANDLE hdata = ::GetClipboardData(CF_UNICODETEXT);
        if (hdata != nullptr) {
            const SIZE_T byte_size = ::GlobalSize(hdata);
            const size_t max_avail_units = byte_size / sizeof(wchar_t);
            const auto* wstr = static_cast<const wchar_t*>(::GlobalLock(hdata));
            if (wstr != nullptr && max_avail_units > 0) {
                pasted.reserve((std::min)(remaining_capacity, max_avail_units));
                for (size_t i = 0; i < max_avail_units && wstr[i] != L'\0';) {
                    const wchar_t ch = wstr[i];
                    if (IsHighSurrogateUnit(ch)) {
                        if (i + 1 < max_avail_units && IsLowSurrogateUnit(wstr[i + 1])) {
                            if (pasted.size() + 2 > remaining_capacity) {
                                break;
                            }
                            pasted.push_back(ch);
                            pasted.push_back(wstr[i + 1]);
                            i += 2;
                        } else {
                            ++i;
                        }
                        continue;
                    }
                    if (IsLowSurrogateUnit(ch)) {
                        ++i;
                        continue;
                    }
                    if (ch >= 0x20 && ch != 0x7F) {
                        if (pasted.size() + 1 > remaining_capacity) {
                            break;
                        }
                        pasted.push_back(ch);
                    }
                    ++i;
                }
                ::GlobalUnlock(hdata);
            } else if (wstr != nullptr) {
                ::GlobalUnlock(hdata);
            }
        }
    }
    ::CloseClipboard();

    if (!pasted.empty()) {
        ReplaceSelection(pasted, true);
    }
}

RectF InlineEditBox::GetTextViewportLocalRect() const noexcept {
    RectF rc = GetContentLocalBounds();
    if (has_leading_icon_) {
        rc.left = (std::min)(rc.right, rc.left + 24.0f);
    }
    const float clear_reserve = (custom_font_size_dip_ >= 22.0f) ? 40.0f : 28.0f;
    if (show_password_reveal_button_) {
        if (IsEffectivelyEnabled()) {
            rc.right = (std::max)(rc.left, rc.right - 28.0f);
        }
    } else if (show_clear_button_ && (!text_.empty() || !ime_composition_.empty())) {
        rc.right = (std::max)(rc.left, rc.right - clear_reserve);
    }
    return rc;
}

std::optional<RectF> InlineEditBox::GetClearButtonLocalRect() const noexcept {
    if (show_password_reveal_button_ || !show_clear_button_ || (text_.empty() && ime_composition_.empty())) {
        return std::nullopt;
    }
    const RectF content_rc = GetContentLocalBounds();
    const float target_btn_size = (custom_font_size_dip_ >= 22.0f) ? 32.0f : 24.0f;
    const float btn_size = (std::min)(target_btn_size, content_rc.Height());
    if (btn_size <= 4.0f || content_rc.Width() <= btn_size) {
        return std::nullopt;
    }
    return RectF::FromXYWH(
        content_rc.right - btn_size,
        content_rc.top + (content_rc.Height() - btn_size) * 0.5f,
        btn_size,
        btn_size);
}

std::optional<RectF> InlineEditBox::GetRevealButtonLocalRect() const noexcept {
    if (!show_password_reveal_button_ || !IsEffectivelyEnabled()) {
        return std::nullopt;
    }
    const RectF local_rc = GetLocalBounds();
    const RectF content_rc = GetContentLocalBounds();
    const float btn_size = (std::min)(24.0f, local_rc.Height() - 6.0f);
    if (btn_size <= 4.0f || content_rc.Width() <= btn_size) {
        return std::nullopt;
    }
    return RectF::FromXYWH(
        content_rc.right - btn_size,
        content_rc.Center().y - btn_size * 0.5f,
        btn_size,
        btn_size);
}

std::wstring InlineEditBox::BuildDisplayString() const {
    std::wstring display;
    if (ime_composition_.empty()) {
        display = text_;
    } else {
        const auto [sel_start, sel_end] = GetOrderedSelectionRange();
        display = text_.substr(0, sel_start);
        display.append(ime_composition_);
        if (sel_end < text_.size()) {
            display.append(text_.substr(sel_end));
        }
    }
    if (password_mode_ && !display.empty()) {
        display.assign(display.size(), L'\u2022');
    }
    return display;
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> InlineEditBox::CreateSingleLineLayout(
    BrushAndFontCache* brushes,
    std::wstring_view str,
    float max_width_dip,
    float max_height_dip,
    bool enable_ellipsis_trimming,
    bool allow_cache) const {
    if (brushes == nullptr) {
        return nullptr;
    }
    if (custom_font_size_dip_ > 0.0f) {
        auto* fmt = brushes->GetOrCreateTextFormat(
            L"",
            custom_font_size_dip_,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            text_alignment_,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            DWRITE_WORD_WRAPPING_NO_WRAP);
        return allow_cache
            ? brushes->GetOrCreateTextLayout(str, fmt, max_width_dip, max_height_dip, enable_ellipsis_trimming)
            : brushes->CreateTextLayout(str, fmt, max_width_dip, max_height_dip, enable_ellipsis_trimming);
    }
    if (allow_cache && text_alignment_ == DWRITE_TEXT_ALIGNMENT_LEADING) {
        return brushes->GetOrCreateTextLayout(
            str, text_role_, max_width_dip, max_height_dip, enable_ellipsis_trimming);
    }
    auto layout = brushes->CreateTextLayout(
        str, text_role_, max_width_dip, max_height_dip, enable_ellipsis_trimming);
    if (layout && text_alignment_ != DWRITE_TEXT_ALIGNMENT_LEADING) {
        (void)layout->SetTextAlignment(text_alignment_);
    }
    return layout;
}

Microsoft::WRL::ComPtr<IDWriteTextLayout> InlineEditBox::CreateWrappedLayout(
    BrushAndFontCache* brushes,
    std::wstring_view str,
    float wrap_width_dip) const {
    if (brushes == nullptr) {
        return nullptr;
    }
    const float safe_w = (std::max)(16.0f, wrap_width_dip);
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (custom_font_size_dip_ > 0.0f) {
        auto* fmt = brushes->GetOrCreateTextFormat(
            L"",
            custom_font_size_dip_,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            text_alignment_,
            DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
            DWRITE_WORD_WRAPPING_WRAP);
        layout = brushes->CreateTextLayout(str, fmt, safe_w, 10000.0f, false);
    } else {
        layout = brushes->CreateTextLayout(str, text_role_, safe_w, 10000.0f, false);
        if (layout) {
            (void)layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            (void)layout->SetTextAlignment(text_alignment_);
            (void)layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    }
    return layout;
}

float InlineEditBox::MeasureSubstringWidthDip(
    BrushAndFontCache* brushes,
    std::wstring_view str,
    size_t char_count) const {
    char_count = (std::min)(char_count, str.size());
    if (char_count == 0) {
        return 0.0f;
    }

    if (brushes != nullptr) {
        auto layout = CreateSingleLineLayout(brushes, str, 10000.0f, 100.0f, false);
        if (layout) {
            float x = 0.0f;
            float y = 0.0f;
            DWRITE_HIT_TEST_METRICS htm{};
            if (SUCCEEDED(layout->HitTestTextPosition(
                    static_cast<UINT32>(char_count), FALSE, &x, &y, &htm))) {
                return x;
            }
        }
    }

    return static_cast<float>(char_count) * 8.0f;
}

size_t InlineEditBox::HitTestCharacterIndex(
    BrushAndFontCache* brushes,
    PointF local_pos_dip) const {
    const RectF text_rc = GetTextViewportLocalRect();
    if (text_.empty()) {
        return 0;
    }

    if (word_wrap_) {
        const float doc_x = local_pos_dip.x - text_rc.left;
        const float doc_y = local_pos_dip.y - (text_rc.top + cached_wrapped_text_offset_y_dip_);
        if (brushes != nullptr) {
            const std::wstring hit_str =
                password_mode_ ? std::wstring(text_.size(), L'\u2022') : text_;
            if (auto layout = CreateWrappedLayout(
                    brushes,
                    hit_str,
                    (std::max)(16.0f, text_rc.Width()))) {
                BOOL is_trailing = FALSE;
                BOOL is_inside = FALSE;
                DWRITE_HIT_TEST_METRICS htm{};
                if (SUCCEEDED(layout->HitTestPoint(doc_x, doc_y, &is_trailing, &is_inside, &htm))) {
                    const size_t idx = static_cast<size_t>(htm.textPosition) +
                                       (is_trailing ? static_cast<size_t>(htm.length) : 0u);
                    return SnapIndexToCodePointBoundary(text_, idx);
                }
            }
        }
        return text_.size();
    }

    const float doc_x = (std::max)(0.0f, local_pos_dip.x - text_rc.left + horizontal_scroll_dip_);

    if (brushes != nullptr) {
        const std::wstring hit_str = password_mode_ ? std::wstring(text_.size(), L'\u2022') : text_;
        auto layout = CreateSingleLineLayout(brushes, hit_str, 10000.0f, 100.0f, false);
        if (layout) {
            BOOL is_trailing = FALSE;
            BOOL is_inside = FALSE;
            DWRITE_HIT_TEST_METRICS htm{};
            if (SUCCEEDED(layout->HitTestPoint(doc_x, 4.0f, &is_trailing, &is_inside, &htm))) {
                const size_t idx = static_cast<size_t>(htm.textPosition) +
                                   (is_trailing ? static_cast<size_t>(htm.length) : 0u);
                return SnapIndexToCodePointBoundary(text_, idx);
            }
        }
    }

    const size_t approx = static_cast<size_t>(std::lround(doc_x / 8.0f));
    return SnapIndexToCodePointBoundary(text_, approx);
}

void InlineEditBox::EnsureCaretVisible(BrushAndFontCache* brushes) {
    const RectF text_rc = GetTextViewportLocalRect();
    const std::wstring display_str = BuildDisplayString();
    const size_t effective_caret = ime_composition_.empty()
                                       ? caret_index_
                                       : (GetOrderedSelectionRange().first + ime_cursor_offset_);

    if (word_wrap_) {
        horizontal_scroll_dip_ = 0.0f;
        const float wrap_w = (std::max)(16.0f, text_rc.Width());
        const float view_h = (std::max)(12.0f, text_rc.Height());
        float caret_x = (text_alignment_ == DWRITE_TEXT_ALIGNMENT_CENTER) ? (wrap_w * 0.5f) : 0.0f;
        float caret_y = 0.0f;
        float caret_h = (std::min)(16.0f, view_h);
        float total_h = caret_h;

        if (brushes != nullptr) {
            if (auto layout = CreateWrappedLayout(brushes, display_str, wrap_w)) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm)) && tm.height > 1.0f) {
                    total_h = tm.height;
                }
                DWRITE_HIT_TEST_METRICS htm{};
                if (SUCCEEDED(layout->HitTestTextPosition(
                        static_cast<UINT32>((std::min)(effective_caret, display_str.size())),
                        FALSE,
                        &caret_x,
                        &caret_y,
                        &htm))) {
                    if (htm.height > 1.0f) {
                        caret_h = htm.height;
                    }
                    total_h = (std::max)(total_h, caret_y + caret_h);
                }
            }
        }

        if (caret_y < vertical_scroll_dip_) {
            vertical_scroll_dip_ = caret_y;
        } else if (caret_y + caret_h > vertical_scroll_dip_ + view_h) {
            vertical_scroll_dip_ = (caret_y + caret_h) - view_h;
        }

        if (total_h <= view_h) {
            vertical_scroll_dip_ = 0.0f;
        } else {
            vertical_scroll_dip_ = std::clamp(vertical_scroll_dip_, 0.0f, total_h - view_h);
        }

        const float center_y_offset = (total_h < view_h) ? (view_h - total_h) * 0.5f : 0.0f;
        cached_wrapped_text_offset_y_dip_ = center_y_offset - vertical_scroll_dip_;
        cached_caret_local_x_dip_ = text_rc.left + caret_x;
        cached_caret_local_y_dip_ = text_rc.top + cached_wrapped_text_offset_y_dip_ + caret_y;
        cached_caret_height_dip_ = caret_h;
        return;
    }

    vertical_scroll_dip_ = 0.0f;
    cached_wrapped_text_offset_y_dip_ = 0.0f;
    const float view_w = (std::max)(16.0f, text_rc.Width() - 4.0f);
    const float caret_doc_x = MeasureSubstringWidthDip(brushes, display_str, effective_caret);

    if (caret_doc_x < horizontal_scroll_dip_) {
        horizontal_scroll_dip_ = caret_doc_x;
    } else if (caret_doc_x > horizontal_scroll_dip_ + view_w) {
        horizontal_scroll_dip_ = caret_doc_x - view_w;
    }

    const float total_w = MeasureSubstringWidthDip(brushes, display_str, display_str.size());
    if (total_w <= view_w) {
        horizontal_scroll_dip_ = 0.0f;
    } else {
        horizontal_scroll_dip_ = std::clamp(horizontal_scroll_dip_, 0.0f, total_w - view_w);
    }

    const float nominal_font_dip = (custom_font_size_dip_ > 0.0f) ? custom_font_size_dip_ : 14.0f;
    const float max_caret_h = (std::max)(1.0f, text_rc.Height() - 6.0f);
    const float caret_h = (std::min)(max_caret_h, std::ceil(nominal_font_dip * 1.25f));
    cached_caret_local_x_dip_ = text_rc.left + caret_doc_x - horizontal_scroll_dip_;
    cached_caret_local_y_dip_ = text_rc.Center().y - caret_h * 0.5f;
    cached_caret_height_dip_ = (std::max)(1.0f, caret_h);
}

void InlineEditBox::NotifyTextChanged() {
    if (on_text_changed_) {
        auto self_guard = weak_from_this().lock();
        const std::wstring snapshot = text_;
        auto cb = on_text_changed_;
        cb(this, snapshot);
    }
}

SizeF InlineEditBox::Measure(const SizeF& available_size_dip) {
    const float w = (layout_constraint_.preferred_width_dip > 0.0f)
                        ? layout_constraint_.preferred_width_dip
                        : (std::max)(120.0f, available_size_dip.width);
    const float h = (layout_constraint_.preferred_height_dip > 0.0f)
                        ? layout_constraint_.preferred_height_dip
                        : 32.0f;
    desired_size_dip_ = layout_constraint_.ClampSize(SizeF{w, h});
    return desired_size_dip_;
}

void InlineEditBox::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);
    EnsureCaretVisible(ResolveBrushes());
}

void InlineEditBox::OnPaint(const PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    const RectF local_rc = GetLocalBounds();
    if (local_rc.IsEmpty()) {
        return;
    }

    const bool is_focused = IsFocused();
    const bool is_hovered = IsHovered();
    const D2D1_ROUNDED_RECT box_rrect = D2D1::RoundedRect(
        D2D1::RectF(local_rc.left, local_rc.top, local_rc.right, local_rc.bottom),
        corner_radius_dip_,
        corner_radius_dip_);

    // 1. Box Background & Crisp Neutral Border (inset by 0.5 DIP so clip_to_bounds_ never shaves edges)
    if (!chromeless_) {
        const ColorRgba bg_pri = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        const bool is_glass_mode = (bg_pri.a < 0.95f);
        const bool is_dark_mode = (bg_pri.r < 0.5f);

        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        if (!commit_on_focus_lost_) {
            if (is_glass_mode) {
                if (is_dark_mode) {
                    if (is_focused) {
                        bg_col = ColorRgba{0.10f, 0.11f, 0.13f, 0.68f};
                    } else if (is_hovered) {
                        bg_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.085f};
                    } else {
                        bg_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.055f};
                    }
                } else {
                    if (is_focused) {
                        bg_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.84f};
                    } else if (is_hovered) {
                        bg_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.62f};
                    } else {
                        bg_col = ColorRgba{1.0f, 1.0f, 1.0f, 0.48f};
                    }
                }
            } else {
                bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
                if (!is_focused && is_hovered) {
                    const ColorRgba hov = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
                    const float blend = std::clamp(hov.a * 0.5f, 0.0f, 0.08f);
                    bg_col = ColorRgba{
                        LerpFloat(bg_col.r, hov.r, blend),
                        LerpFloat(bg_col.g, hov.g, blend),
                        LerpFloat(bg_col.b, hov.b, blend),
                        bg_col.a,
                    };
                }
            }
        } else {
            // Inline rename box: render a solid, non-translucent surface without glass bleed-through
            bg_col.a = 1.0f;
            if (!is_focused && is_hovered) {
                const ColorRgba hov = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
                const float blend = std::clamp(hov.a * 0.65f, 0.0f, 0.15f);
                bg_col = ColorRgba{
                    LerpFloat(bg_col.r, hov.r, blend),
                    LerpFloat(bg_col.g, hov.g, blend),
                    LerpFloat(bg_col.b, hov.b, blend),
                    1.0f,
                };
            }
        }
        bg_col.a *= ctx.accumulated_opacity;
        if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            if (fill_only_border_) {
                // Zero-curve FillRectangle for modal/multi-input fields (stays well below Adreno 20-curve VB cliff)
                ctx.dc->FillRectangle(
                    D2D1::RectF(local_rc.left, local_rc.top, local_rc.right, local_rc.bottom),
                    bg_brush);
            } else {
                ctx.dc->FillRoundedRectangle(box_rrect, bg_brush);
            }
        }

        if (fill_only_border_) {
            // Fill-only Fluent bottom hairline / accent focus bar (zero curved primitives)
            const float line_h = is_focused ? 2.0f : 1.0f;
            ColorRgba line_col = is_focused
                                     ? ctx.brushes->GetBrushColor(ThemeBrushRole::Accent)
                                     : ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
            line_col.a = (is_focused ? 0.92f : (std::max)(0.26f, line_col.a)) * ctx.accumulated_opacity;
            if (auto* line_brush = ctx.brushes->GetOrCreateSolidBrush(line_col)) {
                ctx.dc->FillRectangle(
                    D2D1::RectF(
                        local_rc.left,
                        local_rc.bottom - line_h,
                        local_rc.right,
                        local_rc.bottom),
                    line_brush);
            }
        } else {
            const RectF stroke_rc = local_rc.Deflate(ThicknessF{0.5f, 0.5f, 0.5f, 0.5f});
            if (!stroke_rc.IsEmpty()) {
                const float stroke_radius = (std::max)(0.0f, corner_radius_dip_ - 0.5f);
                const D2D1_ROUNDED_RECT stroke_rrect = D2D1::RoundedRect(
                    D2D1::RectF(stroke_rc.left, stroke_rc.top, stroke_rc.right, stroke_rc.bottom),
                    stroke_radius,
                    stroke_radius);
                ColorRgba border_col = ctx.brushes->GetBrushColor(
                    (commit_on_focus_lost_ && is_focused) ? ThemeBrushRole::BorderFocus
                                                          : ThemeBrushRole::BorderSubtle);
                if (commit_on_focus_lost_) {
                    border_col.a = is_focused ? 0.85f : (std::max)(0.45f, border_col.a);
                } else if (is_focused) {
                    border_col.a = (std::min)(0.20f, border_col.a * 1.65f);
                }
                border_col.a *= ctx.accumulated_opacity;
                if (auto* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
                    ctx.dc->DrawRoundedRectangle(stroke_rrect, border_brush, 1.0f);
                }
            }
        }
    }

    // 2. Optional Leading Icon (e.g., Search Magnifier)
    if (has_leading_icon_) {
        const RectF content_rc = GetContentLocalBounds();
        const RectF icon_rc = RectF::FromXYWH(content_rc.left, content_rc.top, 20.0f, content_rc.Height());
        ColorRgba icon_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextSecondary);
        icon_col.a *= ctx.accumulated_opacity;
        if (auto* icon_b = ctx.brushes->GetOrCreateSolidBrush(icon_col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, leading_glyph_, icon_rc, icon_b, 14.0f);
        }
    }

    // 3. Text Viewport Clip, Selection Highlight, IME Preedit & Caret
    const RectF text_rc = GetTextViewportLocalRect();
    if (text_rc.IsEmpty()) {
        return;
    }

    EnsureCaretVisible(ctx.brushes);

    // Pixel-snapped hardware scissor clip (keeps D2D on RSSetScissorRects and avoids
    // CPU Private Commit retention from repeated fractional-pixel PER_PRIMITIVE clips; Design.md §4.2)
    {
        const float scale = (ctx.scale_factor > 0.1f) ? ctx.scale_factor : 1.0f;
        D2D1_MATRIX_3X2_F clip_xf{};
        ctx.dc->GetTransform(&clip_xf);
        const float cl = (std::floor((clip_xf.dx + text_rc.left) * scale) / scale) - clip_xf.dx;
        const float ct = (std::floor((clip_xf.dy + text_rc.top) * scale) / scale) - clip_xf.dy;
        const float cr = (std::ceil((clip_xf.dx + text_rc.right) * scale) / scale) - clip_xf.dx;
        const float cb = (std::ceil((clip_xf.dy + text_rc.bottom) * scale) / scale) - clip_xf.dy;
        ctx.dc->PushAxisAlignedClip(
            D2D1::RectF(cl, ct, (std::max)(cl, cr), (std::max)(ct, cb)),
            D2D1_ANTIALIAS_MODE_ALIASED);
    }

    const std::wstring display_str = BuildDisplayString();

    auto draw_crisp_caret = [&](float raw_x_dip, float raw_top_dip, float raw_bottom_dip) {
        const float scale = (ctx.scale_factor > 0.1f) ? ctx.scale_factor : 1.0f;
        D2D1_MATRIX_3X2_F xform{};
        ctx.dc->GetTransform(&xform);
        const float thickness_dip = (custom_font_size_dip_ >= 22.0f) ? 1.5f : 1.0f;
        const float width_px = (std::max)(1.0f, std::round(thickness_dip * scale));
        const float left_px = std::round((xform.dx + raw_x_dip) * scale - (width_px * 0.5f));
        const float top_px = std::round((xform.dy + raw_top_dip) * scale);
        const float bottom_px =
            (std::max)(top_px + 2.0f, std::round((xform.dy + raw_bottom_dip) * scale));

        const float snapped_left = (left_px / scale) - xform.dx;
        const float snapped_right = ((left_px + width_px) / scale) - xform.dx;
        const float snapped_top = (top_px / scale) - xform.dy;
        const float snapped_bottom = (bottom_px / scale) - xform.dy;

        ColorRgba caret_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        caret_col.a *= ctx.accumulated_opacity;
        if (auto* caret_brush = ctx.brushes->GetOrCreateSolidBrush(caret_col)) {
            const D2D1_ANTIALIAS_MODE prev_aa = ctx.dc->GetAntialiasMode();
            ctx.dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            ctx.dc->FillRectangle(
                D2D1::RectF(snapped_left, snapped_top, snapped_right, snapped_bottom),
                caret_brush);
            ctx.dc->SetAntialiasMode(prev_aa);
        }
    };

    if (display_str.empty() && !placeholder_.empty()) {
        auto layout = CreateSingleLineLayout(
            ctx.brushes, placeholder_, text_rc.Width(), text_rc.Height(), true, true);
        if (layout) {
            ColorRgba ph_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextDisabled);
            ph_col.a *= ctx.accumulated_opacity;
            if (auto* ph_brush = ctx.brushes->GetOrCreateSolidBrush(ph_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_rc.left, text_rc.top),
                    layout.Get(),
                    ph_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }
        if (caret_visible_ && ShouldShowCaret()) {
            const float min_caret_x = text_rc.left + 0.5f;
            const float max_caret_x = (std::max)(min_caret_x, text_rc.right - 1.0f);
            const float caret_x = std::clamp(cached_caret_local_x_dip_, min_caret_x, max_caret_x);
            const float top_y =
                word_wrap_ ? (cached_caret_local_y_dip_ + 1.5f) : cached_caret_local_y_dip_;
            const float bottom_y = word_wrap_
                ? (std::max)(top_y + 1.0f, cached_caret_local_y_dip_ + cached_caret_height_dip_ - 1.5f)
                : (std::max)(top_y + 1.0f, top_y + cached_caret_height_dip_);
            draw_crisp_caret(caret_x, top_y, bottom_y);
        }
    } else if (word_wrap_) {
        const float wrap_w = (std::max)(16.0f, text_rc.Width());
        const float text_draw_x = text_rc.left;
        const float text_draw_y = text_rc.top + cached_wrapped_text_offset_y_dip_;
        auto layout = CreateWrappedLayout(ctx.brushes, display_str, wrap_w);

        if (is_focused && HasSelection() && ime_composition_.empty() && layout) {
            const auto [sel_start, sel_end] = GetOrderedSelectionRange();
            if (sel_end > sel_start) {
                UINT32 range_count = 0;
                (void)layout->HitTestTextRange(
                    static_cast<UINT32>(sel_start),
                    static_cast<UINT32>(sel_end - sel_start),
                    text_draw_x,
                    text_draw_y,
                    nullptr,
                    0,
                    &range_count);
                if (range_count > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> metrics(range_count);
                    if (SUCCEEDED(layout->HitTestTextRange(
                            static_cast<UINT32>(sel_start),
                            static_cast<UINT32>(sel_end - sel_start),
                            text_draw_x,
                            text_draw_y,
                            metrics.data(),
                            range_count,
                            &range_count))) {
                        ColorRgba sel_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
                        sel_col.a *= (0.38f * ctx.accumulated_opacity);
                        if (auto* sel_brush = ctx.brushes->GetOrCreateSolidBrush(sel_col)) {
                            for (UINT32 i = 0; i < range_count; ++i) {
                                const auto& m = metrics[i];
                                if (m.width <= 0.1f || m.height <= 0.1f) {
                                    continue;
                                }
                                const D2D1_ROUNDED_RECT sel_rrect = D2D1::RoundedRect(
                                    D2D1::RectF(
                                        m.left,
                                        m.top + 0.5f,
                                        m.left + m.width,
                                        (std::max)(m.top + 1.0f, m.top + m.height - 0.5f)),
                                    3.0f,
                                    3.0f);
                                ctx.dc->FillRoundedRectangle(sel_rrect, sel_brush);
                            }
                        }
                    }
                }
            }
        }

        if (!display_str.empty() && layout) {
            if (!ime_composition_.empty()) {
                const DWRITE_TEXT_RANGE comp_range{
                    static_cast<UINT32>(GetOrderedSelectionRange().first),
                    static_cast<UINT32>(ime_composition_.size()),
                };
                (void)layout->SetUnderline(TRUE, comp_range);
            }
            ColorRgba txt_col = ctx.brushes->GetBrushColor(
                IsEffectivelyEnabled() ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);
            txt_col.a *= ctx.accumulated_opacity;
            if (auto* txt_brush = ctx.brushes->GetOrCreateSolidBrush(txt_col)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(text_draw_x, text_draw_y),
                    layout.Get(),
                    txt_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }

        if (caret_visible_ && ShouldShowCaret()) {
            const float min_caret_x = text_rc.left + 0.5f;
            const float max_caret_x = (std::max)(min_caret_x, text_rc.right - 1.0f);
            const float caret_x = std::clamp(cached_caret_local_x_dip_, min_caret_x, max_caret_x);
            const float top_y = cached_caret_local_y_dip_ + 1.5f;
            const float bottom_y = (std::max)(
                top_y + 1.0f,
                cached_caret_local_y_dip_ + cached_caret_height_dip_ - 1.5f);
            draw_crisp_caret(caret_x, top_y, bottom_y);
        }
    } else {
        const float text_draw_x = text_rc.left - horizontal_scroll_dip_;
        const float nominal_font_dip = (custom_font_size_dip_ > 0.0f) ? custom_font_size_dip_ : 14.0f;

        // Selection background highlight
        if (is_focused && HasSelection() && ime_composition_.empty()) {
            const auto [sel_start, sel_end] = GetOrderedSelectionRange();
            const float sel_x0 = text_draw_x + MeasureSubstringWidthDip(ctx.brushes, display_str, sel_start);
            const float sel_x1 = text_draw_x + MeasureSubstringWidthDip(ctx.brushes, display_str, sel_end);
            const float max_band_h = (std::max)(2.0f, text_rc.Height() - 4.0f);
            const float band_h = (std::min)(max_band_h, std::ceil(nominal_font_dip * 1.42f));
            const float sel_top = text_rc.Center().y - band_h * 0.5f;
            const float sel_bottom = sel_top + band_h;
            const float sel_radius = (custom_font_size_dip_ >= 22.0f) ? 4.0f : 3.0f;
            const D2D1_ROUNDED_RECT sel_rrect = D2D1::RoundedRect(
                D2D1::RectF(sel_x0, sel_top, sel_x1, sel_bottom),
                sel_radius,
                sel_radius);
            ColorRgba sel_col = ctx.brushes->GetBrushColor(ThemeBrushRole::Accent);
            sel_col.a *= (0.38f * ctx.accumulated_opacity);
            if (auto* sel_brush = ctx.brushes->GetOrCreateSolidBrush(sel_col)) {
                ctx.dc->FillRoundedRectangle(sel_rrect, sel_brush);
            }
        }

        // Single-pass text layout including optional inline prediction ghost suffix
        const bool show_prediction =
            is_focused && !prediction_suffix_.empty() && ime_composition_.empty() &&
            !HasSelection() && caret_index_ == text_.size() &&
            horizontal_scroll_dip_ <= 0.5f && !display_str.empty();

        if (!display_str.empty()) {
            std::wstring combined_str;
            const std::wstring_view layout_view = show_prediction
                ? std::wstring_view{combined_str = display_str + prediction_suffix_}
                : std::wstring_view{display_str};
            const float layout_max_w = show_prediction
                ? (std::max)(8.0f, text_rc.right - text_draw_x)
                : 10000.0f;

            const bool can_cache_layout = ime_composition_.empty() && !show_prediction;
            auto layout = CreateSingleLineLayout(
                ctx.brushes, layout_view, layout_max_w, text_rc.Height(), show_prediction, can_cache_layout);
            if (layout) {
                if (!ime_composition_.empty()) {
                    const DWRITE_TEXT_RANGE comp_range{
                        static_cast<UINT32>(GetOrderedSelectionRange().first),
                        static_cast<UINT32>(ime_composition_.size()),
                    };
                    (void)layout->SetUnderline(TRUE, comp_range);
                } else if (show_prediction) {
                    ColorRgba ghost_col =
                        ctx.brushes->GetBrushColor(ThemeBrushRole::TextDisabled);
                    ghost_col.a *= ctx.accumulated_opacity;
                    if (auto* ghost_brush = ctx.brushes->GetOrCreateSolidBrush(ghost_col)) {
                        const DWRITE_TEXT_RANGE pred_range{
                            static_cast<UINT32>(display_str.size()),
                            static_cast<UINT32>(prediction_suffix_.size()),
                        };
                        (void)layout->SetDrawingEffect(ghost_brush, pred_range);
                    }
                }

                ColorRgba txt_col = ctx.brushes->GetBrushColor(
                    IsEffectivelyEnabled() ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextDisabled);
                txt_col.a *= ctx.accumulated_opacity;
                if (auto* txt_brush = ctx.brushes->GetOrCreateSolidBrush(txt_col)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_draw_x, text_rc.top),
                        layout.Get(),
                        txt_brush,
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                }
            }
        }

        // Caret vertical bar when focused without active selection
        if (caret_visible_ && ShouldShowCaret()) {
            const float min_caret_x = text_rc.left + 0.5f;
            const float max_caret_x = (std::max)(min_caret_x, text_rc.right - 1.0f);
            const float caret_x = std::clamp(cached_caret_local_x_dip_, min_caret_x, max_caret_x);
            const float top_y = cached_caret_local_y_dip_;
            const float bottom_y = (std::max)(top_y + 1.0f, top_y + cached_caret_height_dip_);
            draw_crisp_caret(caret_x, top_y, bottom_y);
        }
    }

    ctx.dc->PopAxisAlignedClip();

    // 4. Optional Trailing Eye Reveal Button or Clear Button
    if (const auto reveal_rc = GetRevealButtonLocalRect(); reveal_rc.has_value()) {
        if (reveal_button_hovered_) {
            const D2D1_ROUNDED_RECT btn_rr = D2D1::RoundedRect(
                D2D1::RectF(reveal_rc->left, reveal_rc->top, reveal_rc->right, reveal_rc->bottom),
                4.0f,
                4.0f);
            ColorRgba hov_col = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            hov_col.a *= ctx.accumulated_opacity;
            if (auto* hov_b = ctx.brushes->GetOrCreateSolidBrush(hov_col)) {
                ctx.dc->FillRoundedRectangle(btn_rr, hov_b);
            }
        }
        ColorRgba eye_col = ctx.brushes->GetBrushColor(
            reveal_button_hovered_ ? ThemeBrushRole::TextPrimary
                                   : ThemeBrushRole::TextSecondary);
        eye_col.a *= ctx.accumulated_opacity;
        if (auto* eye_brush = ctx.brushes->GetOrCreateSolidBrush(eye_col)) {
            const FluentIconGlyph glyph =
                password_mode_ ? FluentIconGlyph::RedEye : FluentIconGlyph::Hide;
            ctx.brushes->DrawIconGlyph(ctx.dc, glyph, *reveal_rc, eye_brush, 13.5f);
        }
    } else if (const auto clear_rc = GetClearButtonLocalRect(); clear_rc.has_value()) {
        const bool large_bar = (custom_font_size_dip_ >= 22.0f);
        const float clear_radius = (chromeless_ && large_bar) ? (clear_rc->Height() * 0.5f) : 4.0f;
        const float clear_glyph_dip = large_bar ? 15.0f : 11.0f;
        if (clear_button_hovered_) {
            const D2D1_ROUNDED_RECT btn_rr = D2D1::RoundedRect(
                D2D1::RectF(clear_rc->left, clear_rc->top, clear_rc->right, clear_rc->bottom),
                clear_radius,
                clear_radius);
            ColorRgba hov_col = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            hov_col.a *= ctx.accumulated_opacity;
            if (auto* hov_b = ctx.brushes->GetOrCreateSolidBrush(hov_col)) {
                ctx.dc->FillRoundedRectangle(btn_rr, hov_b);
            }
        }
        ColorRgba x_col = ctx.brushes->GetBrushColor(
            clear_button_hovered_ ? ThemeBrushRole::TextPrimary
                                  : ThemeBrushRole::TextSecondary);
        x_col.a *= ctx.accumulated_opacity;
        if (auto* x_brush = ctx.brushes->GetOrCreateSolidBrush(x_col)) {
            ctx.brushes->DrawIconGlyph(ctx.dc, FluentIconGlyph::Cancel, *clear_rc, x_brush, clear_glyph_dip);
        }
    }
}

CursorType InlineEditBox::GetCursorAt(PointF local_pos_dip) const noexcept {
    if (const auto reveal_rc = GetRevealButtonLocalRect();
        reveal_rc.has_value() && reveal_rc->Contains(local_pos_dip)) {
        return CursorType::Arrow;
    }
    if (const auto clear_rc = GetClearButtonLocalRect();
        clear_rc.has_value() && clear_rc->Contains(local_pos_dip)) {
        return CursorType::Arrow;
    }
    return cursor_;
}

void InlineEditBox::OnMouseLeave(MouseEvent& /*event*/) {
    if (clear_button_hovered_ || reveal_button_hovered_) {
        clear_button_hovered_ = false;
        reveal_button_hovered_ = false;
        Invalidate();
    }
}

void InlineEditBox::OnMouseDown(MouseEvent& event) {
    if (!IsEffectivelyEnabled() || event.button != MouseButton::Left) {
        return;
    }

    if (const auto reveal_rc = GetRevealButtonLocalRect();
        reveal_rc.has_value() && reveal_rc->Contains(event.local_pos_dip)) {
        is_selecting_with_mouse_ = false;
        password_mode_ = !password_mode_;
        EnsureCaretVisible(ResolveBrushes());
        ResetCaretBlink();
        Invalidate();
        event.handled = true;
        return;
    }

    if (const auto clear_rc = GetClearButtonLocalRect();
        clear_rc.has_value() && clear_rc->Contains(event.local_pos_dip)) {
        clear_button_hovered_ = false;
        CancelActiveImeComposition();
        SetText(L"", true);
        RequestFocus();
        ResetCaretBlink();
        event.handled = true;
        return;
    }

    pending_high_surrogate_ = 0;
    session_settled_ = false;
    last_undo_kind_ = UndoEditKind::None;
    auto* brushes = ResolveBrushes();
    const size_t hit_idx = HitTestCharacterIndex(brushes, event.local_pos_dip);
    if (HasKeyModifier(event.modifiers, KeyModifiers::Shift)) {
        caret_index_ = hit_idx;
    } else {
        selection_anchor_ = hit_idx;
        caret_index_ = hit_idx;
    }

    is_selecting_with_mouse_ = true;
    CaptureMouse();
    EnsureCaretVisible(brushes);
    ResetCaretBlink();
    Invalidate();
    event.handled = true;
}

void InlineEditBox::OnMouseMove(MouseEvent& event) {
    if (!is_selecting_with_mouse_) {
        const auto reveal_rc = GetRevealButtonLocalRect();
        const bool now_reveal_hovered =
            reveal_rc.has_value() && reveal_rc.value().Contains(event.local_pos_dip);
        const auto clear_rc = GetClearButtonLocalRect();
        const bool now_clear_hovered =
            clear_rc.has_value() && clear_rc.value().Contains(event.local_pos_dip);
        if (reveal_button_hovered_ != now_reveal_hovered ||
            clear_button_hovered_ != now_clear_hovered) {
            reveal_button_hovered_ = now_reveal_hovered;
            clear_button_hovered_ = now_clear_hovered;
            Invalidate();
        }
        return;
    }
    auto* brushes = ResolveBrushes();
    const size_t next_idx = HitTestCharacterIndex(brushes, event.local_pos_dip);
    if (next_idx != caret_index_) {
        caret_index_ = next_idx;
        EnsureCaretVisible(brushes);
        ResetCaretBlink();
        Invalidate();
    }
    event.handled = true;
}

void InlineEditBox::OnMouseUp(MouseEvent& event) {
    if (event.button == MouseButton::Left) {
        if (is_selecting_with_mouse_) {
            is_selecting_with_mouse_ = false;
            ReleaseMouseCapture();
            event.handled = true;
            return;
        }
        if (const auto reveal_rc = GetRevealButtonLocalRect();
            reveal_rc.has_value() && reveal_rc->Contains(event.local_pos_dip)) {
            event.handled = true;
            return;
        }
        if (const auto clear_rc = GetClearButtonLocalRect();
            clear_rc.has_value() && clear_rc->Contains(event.local_pos_dip)) {
            event.handled = true;
            return;
        }
    }
}

void InlineEditBox::OnMouseDoubleClick(MouseEvent& event) {
    if (event.button == MouseButton::Left) {
        if (const auto reveal_rc = GetRevealButtonLocalRect();
            reveal_rc.has_value() && reveal_rc->Contains(event.local_pos_dip)) {
            return;
        }
        if (const auto clear_rc = GetClearButtonLocalRect();
            clear_rc.has_value() && clear_rc->Contains(event.local_pos_dip)) {
            return;
        }
        SelectAll();
        is_selecting_with_mouse_ = false;
        ReleaseMouseCapture();
        event.handled = true;
    }
}

void InlineEditBox::OnMouseWheel(MouseEvent& event) {
    if (word_wrap_ && IsEffectivelyEnabled()) {
        event.handled = true;
    }
}

void InlineEditBox::OnMouseCaptureLost() {
    is_selecting_with_mouse_ = false;
}

void InlineEditBox::OnKeyDown(KeyEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }

    pending_high_surrogate_ = 0;
    const bool ctrl = HasKeyModifier(event.modifiers, KeyModifiers::Ctrl);
    const bool shift = HasKeyModifier(event.modifiers, KeyModifiers::Shift);

    if (ctrl) {
        switch (event.virtual_key) {
            case 'A':
                SelectAll();
                event.handled = true;
                return;
            case 'C':
                CopySelectionToClipboard();
                event.handled = true;
                return;
            case 'X':
                CutSelectionToClipboard();
                event.handled = true;
                return;
            case 'V':
                PasteFromClipboard();
                event.handled = true;
                return;
            case 'Z':
                if (!shift) {
                    PerformUndo();
                    event.handled = true;
                    return;
                }
                break;
            default:
                break;
        }
    }

    switch (event.virtual_key) {
        case VK_LEFT: {
            last_undo_kind_ = UndoEditKind::None;
            if (ctrl && !password_mode_) {
                caret_index_ = PrevWordBoundaryIndex(text_, caret_index_);
                if (!shift) {
                    selection_anchor_ = caret_index_;
                }
            } else if (!shift && HasSelection()) {
                caret_index_ = SnapIndexToCodePointBoundary(text_, GetOrderedSelectionRange().first);
                selection_anchor_ = caret_index_;
            } else if (caret_index_ > 0) {
                caret_index_ = PrevCodePointIndex(text_, caret_index_);
                if (!shift) {
                    selection_anchor_ = caret_index_;
                }
            }
            EnsureCaretVisible(ResolveBrushes());
            ResetCaretBlink();
            Invalidate();
            event.handled = true;
            break;
        }

        case VK_RIGHT: {
            if (!shift && !ctrl && !HasSelection() && ime_composition_.empty() &&
                caret_index_ == text_.size() && !prediction_suffix_.empty()) {
                const std::wstring suffix_to_apply = std::move(prediction_suffix_);
                prediction_suffix_.clear();
                ReplaceSelection(suffix_to_apply, true);
                event.handled = true;
                break;
            }
            last_undo_kind_ = UndoEditKind::None;
            if (ctrl && !password_mode_) {
                caret_index_ = NextWordBoundaryIndex(text_, caret_index_);
                if (!shift) {
                    selection_anchor_ = caret_index_;
                }
            } else if (!shift && HasSelection()) {
                caret_index_ = SnapIndexToCodePointBoundary(text_, GetOrderedSelectionRange().second);
                selection_anchor_ = caret_index_;
            } else if (caret_index_ < text_.size()) {
                caret_index_ = NextCodePointIndex(text_, caret_index_);
                if (!shift) {
                    selection_anchor_ = caret_index_;
                }
            }
            EnsureCaretVisible(ResolveBrushes());
            ResetCaretBlink();
            Invalidate();
            event.handled = true;
            break;
        }

        case VK_UP:
        case VK_DOWN: {
            if (!word_wrap_) {
                break;
            }
            const bool move_up = (event.virtual_key == VK_UP);
            auto* brushes = ResolveBrushes();
            const RectF text_rc = GetTextViewportLocalRect();
            const float wrap_w = (std::max)(16.0f, text_rc.Width());
            size_t next_idx = move_up ? 0 : text_.size();
            if (!text_.empty() && brushes != nullptr) {
                const std::wstring hit_str =
                    password_mode_ ? std::wstring(text_.size(), L'\u2022') : text_;
                if (auto layout = CreateWrappedLayout(brushes, hit_str, wrap_w)) {
                    DWRITE_TEXT_METRICS tm{};
                    (void)layout->GetMetrics(&tm);
                    float cx = 0.0f;
                    float cy = 0.0f;
                    DWRITE_HIT_TEST_METRICS htm{};
                    if (SUCCEEDED(layout->HitTestTextPosition(
                            static_cast<UINT32>((std::min)(caret_index_, hit_str.size())),
                            FALSE,
                            &cx,
                            &cy,
                            &htm))) {
                        if (move_up && cy > 1.0f) {
                            BOOL is_trailing = FALSE;
                            BOOL is_inside = FALSE;
                            DWRITE_HIT_TEST_METRICS target_htm{};
                            if (SUCCEEDED(layout->HitTestPoint(
                                    cx,
                                    cy - 2.0f,
                                    &is_trailing,
                                    &is_inside,
                                    &target_htm))) {
                                next_idx = static_cast<size_t>(target_htm.textPosition) +
                                           (is_trailing ? static_cast<size_t>(target_htm.length) : 0u);
                            }
                        } else if (!move_up && (cy + htm.height + 1.0f) < tm.height) {
                            BOOL is_trailing = FALSE;
                            BOOL is_inside = FALSE;
                            DWRITE_HIT_TEST_METRICS target_htm{};
                            if (SUCCEEDED(layout->HitTestPoint(
                                    cx,
                                    cy + htm.height + 2.0f,
                                    &is_trailing,
                                    &is_inside,
                                    &target_htm))) {
                                next_idx = static_cast<size_t>(target_htm.textPosition) +
                                           (is_trailing ? static_cast<size_t>(target_htm.length) : 0u);
                            }
                        }
                    }
                }
            }
            caret_index_ = SnapIndexToCodePointBoundary(text_, next_idx);
            if (!shift) {
                selection_anchor_ = caret_index_;
            }
            EnsureCaretVisible(brushes);
            ResetCaretBlink();
            Invalidate();
            event.handled = true;
            break;
        }

        case VK_HOME: {
            caret_index_ = 0;
            if (!shift) {
                selection_anchor_ = 0;
            }
            EnsureCaretVisible(ResolveBrushes());
            ResetCaretBlink();
            Invalidate();
            event.handled = true;
            break;
        }

        case VK_END: {
            caret_index_ = text_.size();
            if (!shift) {
                selection_anchor_ = caret_index_;
            }
            EnsureCaretVisible(ResolveBrushes());
            ResetCaretBlink();
            Invalidate();
            event.handled = true;
            break;
        }

        case VK_BACK: {
            if (HasSelection()) {
                ReplaceSelection(L"", true);
            } else if (caret_index_ > 0) {
                const size_t prev_idx = (ctrl && !password_mode_)
                    ? PrevWordBoundaryIndex(text_, caret_index_)
                    : PrevCodePointIndex(text_, caret_index_);
                PushUndoSnapshot(ctrl ? UndoEditKind::Discrete : UndoEditKind::Deleting);
                session_settled_ = false;
                text_.erase(prev_idx, caret_index_ - prev_idx);
                caret_index_ = prev_idx;
                selection_anchor_ = caret_index_;
                RefreshAutoHeight();
                EnsureCaretVisible(ResolveBrushes());
                ResetCaretBlink();
                Invalidate();
                NotifyTextChanged();
            } else {
                ResetCaretBlink();
                Invalidate();
            }
            event.handled = true;
            break;
        }

        case VK_DELETE: {
            if (HasSelection()) {
                ReplaceSelection(L"", true);
            } else if (caret_index_ < text_.size()) {
                const size_t next_idx = (ctrl && !password_mode_)
                    ? NextWordBoundaryIndex(text_, caret_index_)
                    : NextCodePointIndex(text_, caret_index_);
                PushUndoSnapshot(ctrl ? UndoEditKind::Discrete : UndoEditKind::Deleting);
                session_settled_ = false;
                text_.erase(caret_index_, next_idx - caret_index_);
                RefreshAutoHeight();
                EnsureCaretVisible(ResolveBrushes());
                ResetCaretBlink();
                Invalidate();
                NotifyTextChanged();
            } else {
                ResetCaretBlink();
                Invalidate();
            }
            event.handled = true;
            break;
        }

        case VK_RETURN: {
            session_settled_ = true;
            if (on_commit_) {
                auto self_guard = weak_from_this().lock();
                const std::wstring committed = text_;
                auto cb = on_commit_;
                cb(this, committed);
            }
            event.handled = true;
            break;
        }

        case VK_ESCAPE: {
            session_settled_ = true;
            if (on_cancel_) {
                auto self_guard = weak_from_this().lock();
                auto cb = on_cancel_;
                cb(this);
            }
            event.handled = true;
            break;
        }

        default:
            break;
    }
}

void InlineEditBox::OnChar(CharEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }
    if (HasKeyModifier(event.modifiers, KeyModifiers::Ctrl)) {
        pending_high_surrogate_ = 0;
        return;
    }
    if (IsHighSurrogateUnit(event.ch)) {
        pending_high_surrogate_ = event.ch;
        event.handled = true;
        return;
    }
    if (IsLowSurrogateUnit(event.ch)) {
        if (pending_high_surrogate_ != 0) {
            const wchar_t pair[2] = {pending_high_surrogate_, event.ch};
            pending_high_surrogate_ = 0;
            ReplaceSelection(std::wstring_view(pair, 2), true);
            event.handled = true;
        }
        return;
    }
    pending_high_surrogate_ = 0;
    if (event.ch >= 0x20 && event.ch != 0x7F) {
        const std::wstring_view ch_view(&event.ch, 1);
        ReplaceSelection(ch_view, true);
        event.handled = true;
    }
}

void InlineEditBox::OnImeComposition(ImeCompositionEvent& event) {
    if (!IsEffectivelyEnabled()) {
        return;
    }

    pending_high_surrogate_ = 0;

    if (event.is_cancelled) {
        const bool had_comp = !ime_composition_.empty() || ime_cursor_offset_ != 0;
        ime_composition_.clear();
        ime_cursor_offset_ = 0;
        RefreshAutoHeight();
        EnsureCaretVisible(ResolveBrushes());
        ResetCaretBlink();
        Invalidate();
        if (had_comp && on_composition_changed_) {
            auto self_guard = weak_from_this().lock();
            auto cb = on_composition_changed_;
            cb(this);
        }
        event.handled = true;
        return;
    }

    if (event.is_committed) {
        ime_composition_.clear();
        ime_cursor_offset_ = 0;
        if (!event.result_text.empty()) {
            ReplaceSelection(event.result_text, true);
        } else if (on_composition_changed_) {
            auto self_guard = weak_from_this().lock();
            auto cb = on_composition_changed_;
            cb(this);
        }
    }

    if (event.has_composition_update) {
        ime_composition_ = SanitizeSingleLineUtf16(event.composition_text, kMaxImeCompositionUnits);
        ime_cursor_offset_ = SnapIndexToCodePointBoundary(ime_composition_, event.cursor_pos);
        if (on_composition_changed_) {
            auto self_guard = weak_from_this().lock();
            auto cb = on_composition_changed_;
            cb(this);
        }
    }

    RefreshAutoHeight();
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
    event.handled = true;
}

void InlineEditBox::OnFocusGained() {
    session_settled_ = false;
    pending_high_surrogate_ = 0;
    EnsureCaretVisible(ResolveBrushes());
    ResetCaretBlink();
    Invalidate();
}

void InlineEditBox::OnFocusLost() {
    auto self_guard = weak_from_this().lock();
    is_selecting_with_mouse_ = false;
    pending_high_surrogate_ = 0;
    ime_composition_.clear();
    ime_cursor_offset_ = 0;
    caret_visible_ = false;
    if (auto* host = GetHost()) {
        host->StopCaretBlinkTimer();
    }
    Invalidate();
    if (!IsVisible()) {
        session_settled_ = true;
        return;
    }
    if (commit_on_focus_lost_ && !session_settled_ && on_commit_) {
        session_settled_ = true;
        const std::wstring committed = text_;
        auto cb = on_commit_;
        cb(this, committed);
    } else if (!commit_on_focus_lost_ && cancel_on_focus_lost_ && !session_settled_ && on_cancel_) {
        session_settled_ = true;
        auto cb = on_cancel_;
        cb(this);
    }
}

std::optional<RectF> InlineEditBox::GetImeCaretRectDip() const noexcept {
    const RectF text_rc = GetTextViewportLocalRect();
    const float max_x = (std::max)(text_rc.left, text_rc.right);
    const float caret_x = std::clamp(cached_caret_local_x_dip_, text_rc.left, max_x);
    const float caret_y = std::clamp(
        cached_caret_local_y_dip_,
        text_rc.top,
        (std::max)(text_rc.top, text_rc.bottom - 1.0f));
    return RectF::FromXYWH(caret_x, caret_y, 2.0f, (std::max)(1.0f, cached_caret_height_dip_));
}

} // namespace liteshell::ui
