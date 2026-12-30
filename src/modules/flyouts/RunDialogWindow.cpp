#include "os/pch.h"
#include "RunDialogWindow.h"
#include "ui/SmoothScrollController.h"
#include "ui/controls/ScrollBarControl.h"

namespace liteshell::modules {

namespace {

constexpr wchar_t kRunDialogWindowClassName[] = L"LiteShell_RunDialogFlyoutWnd";
constexpr wchar_t kRunMruRegistrySubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\RunMRU";

constexpr UINT_PTR kModifierPollTimerId = 0x3421;
constexpr UINT kModifierPollIntervalMs = 75;

constexpr float kHorizontalPaddingDip = 16.0f;
constexpr float kHeaderHeightDip = 36.0f;
constexpr float kEditTopDip = 38.0f;
constexpr float kEditHeightDip = 34.0f;
constexpr float kHistoryBoxTopDip = 76.0f;
constexpr float kHistoryBoxVertPadDip = 4.0f;
constexpr float kFooterHeightDip = 46.0f;
constexpr float kFooterButtonHeightDip = 28.0f;
constexpr float kFooterButtonGapDip = 8.0f;

constexpr size_t kMaxRunCommandChars = 2048;
constexpr size_t kMaxMruItems = 26;

constexpr std::array<std::wstring_view, 11> kBuiltinShellCommands = {
    L"shell:startup",
    L"shell:common startup",
    L"shell:sendto",
    L"shell:recent",
    L"shell:personal",
    L"shell:programs",
    L"shell:Desktop",
    L"shell:MyComputerFolder",
    L"shell:RecycleBinFolder",
    L"shell:AppsFolder",
    L"shell:ControlPanelFolder",
};

[[nodiscard]] constexpr bool IsAsciiAlpha(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

[[nodiscard]] std::wstring_view TrimWideWhitespace(std::wstring_view sv) noexcept {
    while (!sv.empty() &&
           (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() &&
           (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool HasControlChars(std::wstring_view sv) noexcept {
    for (wchar_t ch : sv) {
        if (ch < 0x20 || ch == 0x7F) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool EqualsOrdinalIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    if (a.empty()) {
        return true;
    }
    return ::CompareStringOrdinal(
               a.data(),
               static_cast<int>(a.size()),
               b.data(),
               static_cast<int>(b.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool StartsWithOrdinalIgnoreCase(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return EqualsOrdinalIgnoreCase(str.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool EndsWithOrdinalIgnoreCase(
    std::wstring_view str,
    std::wstring_view suffix) noexcept {
    if (str.size() < suffix.size()) {
        return false;
    }
    return EqualsOrdinalIgnoreCase(str.substr(str.size() - suffix.size()), suffix);
}

// Strips matching outer double quotes ONLY when there are no interior quotes
// (so `"C:\a.exe" "D:\b"` is never mistakenly unwrapped as a single string).
[[nodiscard]] std::wstring UnquoteSingleToken(std::wstring_view sv) {
    sv = TrimWideWhitespace(sv);
    if (sv.size() >= 2 && sv.front() == L'"' && sv.back() == L'"') {
        const std::wstring_view inner = sv.substr(1, sv.size() - 2);
        if (inner.find(L'"') == std::wstring_view::npos) {
            return std::wstring(TrimWideWhitespace(inner));
        }
    }
    return std::wstring(sv);
}

struct SplitCommandParts {
    std::wstring first_token;
    std::wstring rest_args;
};

[[nodiscard]] SplitCommandParts SplitFirstTokenAndRest(std::wstring_view raw_cmd) {
    SplitCommandParts parts{};
    const std::wstring_view trimmed = TrimWideWhitespace(raw_cmd);
    if (trimmed.empty()) {
        return parts;
    }

    if (trimmed.front() == L'"') {
        const size_t close_q = trimmed.find(L'"', 1);
        if (close_q != std::wstring_view::npos) {
            parts.first_token.assign(TrimWideWhitespace(trimmed.substr(1, close_q - 1)));
            parts.rest_args.assign(TrimWideWhitespace(trimmed.substr(close_q + 1)));
        } else {
            parts.first_token.assign(TrimWideWhitespace(trimmed.substr(1)));
        }
        return parts;
    }

    const size_t sp = trimmed.find_first_of(L" \t");
    if (sp == std::wstring_view::npos) {
        parts.first_token.assign(trimmed);
    } else {
        parts.first_token.assign(trimmed.substr(0, sp));
        parts.rest_args.assign(TrimWideWhitespace(trimmed.substr(sp + 1)));
    }
    return parts;
}

[[nodiscard]] bool LooksLikeUriScheme(std::wstring_view target) noexcept {
    if (StartsWithOrdinalIgnoreCase(target, L"::")) {
        return true;
    }
    const size_t colon = target.find(L':');
    if (colon == std::wstring_view::npos || colon <= 1) {
        return false;
    }
    for (size_t i = 0; i < colon; ++i) {
        const wchar_t ch = target[i];
        const bool valid = IsAsciiAlpha(ch) ||
                           (ch >= L'0' && ch <= L'9') ||
                           ch == L'+' || ch == L'-' || ch == L'.';
        if (!valid) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::wstring NormalizeBackslashes(std::wstring_view sv) {
    std::wstring out(sv);
    for (wchar_t& ch : out) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    return out;
}

[[nodiscard]] const std::wstring& GetCachedWindowsDir() {
    static const std::wstring s_win_dir = []() {
        wchar_t buf[MAX_PATH]{};
        const UINT len = ::GetWindowsDirectoryW(buf, MAX_PATH);
        return (len > 0 && len < MAX_PATH) ? std::wstring(buf, len) : std::wstring(L"C:\\Windows");
    }();
    return s_win_dir;
}

[[nodiscard]] bool IsExplorerExecutableToken(
    std::wstring_view raw_token,
    std::wstring_view expanded_token) {
    const std::wstring norm_raw = NormalizeBackslashes(TrimWideWhitespace(raw_token));
    const std::wstring norm_exp = NormalizeBackslashes(TrimWideWhitespace(expanded_token));

    if (EqualsOrdinalIgnoreCase(norm_raw, L"explorer") ||
        EqualsOrdinalIgnoreCase(norm_raw, L"explorer.exe") ||
        EqualsOrdinalIgnoreCase(norm_raw, L"%windir%\\explorer.exe") ||
        EqualsOrdinalIgnoreCase(norm_raw, L"%systemroot%\\explorer.exe") ||
        EqualsOrdinalIgnoreCase(norm_exp, L"explorer") ||
        EqualsOrdinalIgnoreCase(norm_exp, L"explorer.exe") ||
        EqualsOrdinalIgnoreCase(norm_exp, L"c:\\windows\\explorer.exe")) {
        return true;
    }

    const std::wstring win_explorer = GetCachedWindowsDir() + L"\\explorer.exe";
    return EqualsOrdinalIgnoreCase(norm_exp, win_explorer);
}

[[nodiscard]] std::wstring ResolveSystemDriveRoot(std::wstring_view user_home) {
    std::wstring sys_drive = os::ProcessLauncher::ExpandEnvStrings(L"%SystemDrive%");
    sys_drive = std::wstring(TrimWideWhitespace(sys_drive));
    if (sys_drive.size() == 2 && IsAsciiAlpha(sys_drive[0]) && sys_drive[1] == L':') {
        sys_drive.push_back(L'\\');
        return sys_drive;
    }
    if (user_home.size() >= 3 && IsAsciiAlpha(user_home[0]) && user_home[1] == L':') {
        return std::wstring(user_home.substr(0, 2)) + L"\\";
    }
    return L"C:\\";
}

[[nodiscard]] bool IsRunnableAutocompleteExtension(std::wstring_view filename) noexcept {
    return EndsWithOrdinalIgnoreCase(filename, L".exe") ||
           EndsWithOrdinalIgnoreCase(filename, L".bat") ||
           EndsWithOrdinalIgnoreCase(filename, L".cmd") ||
           EndsWithOrdinalIgnoreCase(filename, L".com") ||
           EndsWithOrdinalIgnoreCase(filename, L".msc") ||
           EndsWithOrdinalIgnoreCase(filename, L".cpl") ||
           EndsWithOrdinalIgnoreCase(filename, L".lnk") ||
           EndsWithOrdinalIgnoreCase(filename, L".msi");
}

[[nodiscard]] std::wstring QueryAppPathsEntry(HKEY root_key, const std::wstring& exe_key_name) {
    std::wstring subkey = L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\";
    subkey += exe_key_name;

    wchar_t buf[MAX_PATH * 2]{};
    DWORD cb = sizeof(buf);
    const LSTATUS st = ::RegGetValueW(
        root_key,
        subkey.c_str(),
        nullptr,
        RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND,
        nullptr,
        buf,
        &cb);
    if (st != ERROR_SUCCESS || buf[0] == L'\0') {
        return {};
    }

    std::wstring resolved = UnquoteSingleToken(os::ProcessLauncher::ExpandEnvStrings(buf));
    if (resolved.empty()) {
        return {};
    }
    const DWORD attrs = ::GetFileAttributesW(resolved.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return resolved;
    }
    return {};
}

// Resolves App Paths registry aliases (e.g. "chrome", "winword"), PATHEXT scripts (.cmd/.bat),
// or files inside user_home when a bare command name is entered.
[[nodiscard]] std::wstring TryResolveBareCommandAlias(
    std::wstring_view target,
    std::wstring_view user_home) {
    if (target.empty() ||
        target.find_first_of(L"\\/:!") != std::wstring_view::npos) {
        return {};
    }

    const bool has_dot = (target.find(L'.') != std::wstring_view::npos);
    std::wstring key_with_exe(target);
    if (!has_dot) {
        key_with_exe += L".exe";
    }

    // 1. Standard PATH / System32 lookup for .exe (ProcessLauncher handles directly if present)
    if (::SearchPathW(
            nullptr,
            std::wstring(target).c_str(),
            has_dot ? nullptr : L".exe",
            0,
            nullptr,
            nullptr) > 0) {
        return {};
    }

    // 2. HKCU / HKLM App Paths registry lookup
    if (std::wstring hkcu_hit = QueryAppPathsEntry(HKEY_CURRENT_USER, key_with_exe);
        !hkcu_hit.empty()) {
        return hkcu_hit;
    }
    if (std::wstring hklm_hit = QueryAppPathsEntry(HKEY_LOCAL_MACHINE, key_with_exe);
        !hklm_hit.empty()) {
        return hklm_hit;
    }
    if (!has_dot) {
        const std::wstring raw_name(target);
        if (std::wstring hkcu_raw = QueryAppPathsEntry(HKEY_CURRENT_USER, raw_name);
            !hkcu_raw.empty()) {
            return hkcu_raw;
        }
        if (std::wstring hklm_raw = QueryAppPathsEntry(HKEY_LOCAL_MACHINE, raw_name);
            !hklm_raw.empty()) {
            return hklm_raw;
        }
    }

    // 3. Secondary PATHEXT lookup (.cmd, .bat, .com, .msc, .cpl)
    if (!has_dot) {
        static constexpr std::array<const wchar_t*, 5> kExts = {
            L".cmd", L".bat", L".com", L".msc", L".cpl"
        };
        const std::wstring target_str(target);
        for (const wchar_t* ext : kExts) {
            wchar_t path_buf[MAX_PATH * 2]{};
            const DWORD len = ::SearchPathW(
                nullptr,
                target_str.c_str(),
                ext,
                static_cast<DWORD>(std::size(path_buf)),
                path_buf,
                nullptr);
            if (len > 0 && len < std::size(path_buf)) {
                return std::wstring(path_buf, len);
            }
        }
    }

    // 4. Working directory (%USERPROFILE%) local file lookup
    if (!user_home.empty()) {
        std::filesystem::path base(user_home);
        auto check_file = [](const std::filesystem::path& p) -> std::wstring {
            const std::wstring ws = p.wstring();
            const DWORD attr = ::GetFileAttributesW(ws.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return ws;
            }
            return {};
        };

        if (std::wstring hit = check_file(base / target); !hit.empty()) {
            return hit;
        }
        if (!has_dot) {
            for (const wchar_t* ext : {L".exe", L".cmd", L".bat", L".lnk"}) {
                if (std::wstring hit = check_file(base / (std::wstring(target) + ext));
                    !hit.empty()) {
                    return hit;
                }
            }
        }
    }

    return {};
}

[[nodiscard]] std::wstring FormatSinglePlaceholder(
    std::wstring_view fmt_template,
    std::wstring_view argument) {
    const size_t pos = fmt_template.find(L"{}");
    if (pos == std::wstring_view::npos) {
        std::wstring out(fmt_template);
        if (!argument.empty()) {
            out += L" ";
            out += argument;
        }
        return out;
    }
    std::wstring out;
    out.reserve(fmt_template.size() + argument.size());
    out.append(fmt_template.substr(0, pos));
    out.append(argument);
    out.append(fmt_template.substr(pos + 2));
    return out;
}

[[nodiscard]] bool IsCtrlAndShiftDown() noexcept {
    return ((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) &&
           ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
}

struct MruRegRecord {
    wchar_t letter = L'a';
    std::wstring command;
};

[[nodiscard]] std::vector<MruRegRecord> ReadMruRecordsFromKey(HKEY hkey) {
    std::vector<MruRegRecord> records;
    if (hkey == nullptr) {
        return records;
    }

    wchar_t mru_order[64]{};
    DWORD order_bytes = sizeof(mru_order);
    DWORD order_type = 0;
    if (::RegQueryValueExW(
            hkey,
            L"MRUList",
            nullptr,
            &order_type,
            reinterpret_cast<LPBYTE>(mru_order),
            &order_bytes) != ERROR_SUCCESS ||
        (order_type != REG_SZ && order_type != REG_EXPAND_SZ)) {
        return records;
    }

    mru_order[std::size(mru_order) - 1] = L'\0';
    uint32_t seen_letters_mask = 0;

    for (size_t i = 0; mru_order[i] != L'\0' && records.size() < kMaxMruItems; ++i) {
        wchar_t letter = mru_order[i];
        if (letter >= L'A' && letter <= L'Z') {
            letter = static_cast<wchar_t>(letter - L'A' + L'a');
        }
        if (letter < L'a' || letter > L'z') {
            continue;
        }
        const uint32_t bit = 1u << static_cast<uint32_t>(letter - L'a');
        if ((seen_letters_mask & bit) != 0) {
            continue;
        }
        seen_letters_mask |= bit;

        const wchar_t val_name[2] = {letter, L'\0'};
        DWORD val_type = 0;
        DWORD val_bytes = 0;
        if (::RegQueryValueExW(hkey, val_name, nullptr, &val_type, nullptr, &val_bytes) != ERROR_SUCCESS ||
            (val_type != REG_SZ && val_type != REG_EXPAND_SZ) ||
            val_bytes < sizeof(wchar_t) ||
            val_bytes > (kMaxRunCommandChars + 8) * sizeof(wchar_t)) {
            continue;
        }

        std::wstring val_str(val_bytes / sizeof(wchar_t), L'\0');
        if (::RegQueryValueExW(
                hkey,
                val_name,
                nullptr,
                &val_type,
                reinterpret_cast<LPBYTE>(val_str.data()),
                &val_bytes) != ERROR_SUCCESS) {
            continue;
        }

        const size_t nul_pos = val_str.find(L'\0');
        if (nul_pos != std::wstring::npos) {
            val_str.erase(nul_pos);
        }
        if (val_str.size() >= 2 && val_str.ends_with(L"\\1")) {
            val_str.erase(val_str.size() - 2);
        }

        const std::wstring_view trimmed = TrimWideWhitespace(val_str);
        if (trimmed.empty() || HasControlChars(trimmed)) {
            continue;
        }

        records.push_back(MruRegRecord{letter, std::wstring(trimmed)});
    }

    return records;
}

[[nodiscard]] bool WriteRegSzValue(HKEY hkey, const wchar_t* name, std::wstring_view value) noexcept {
    std::wstring nul_terminated(value);
    const DWORD bytes = static_cast<DWORD>((nul_terminated.size() + 1) * sizeof(wchar_t));
    return ::RegSetValueExW(
               hkey,
               name,
               0,
               REG_SZ,
               reinterpret_cast<const BYTE*>(nul_terminated.c_str()),
               bytes) == ERROR_SUCCESS;
}

} // namespace

// ============================================================================
// RunCardWidget: Three-Section Frosted-Glass Run Card + Upward History List
// ============================================================================

class RunDialogWindow::RunCardWidget final : public Widget {
public:
    explicit RunCardWidget(RunDialogWindow* owner)
        : owner_(owner) {
        SetFocusable(false);
    }

    void ResetInteractionState() noexcept {
        hovered_row_index_.reset();
        hovered_delete_btn_ = false;
        pressed_row_index_.reset();
        pressed_delete_btn_ = false;
        history_scroll_y_ = 0.0f;
        smooth_scroll_.Cancel(GetHost(), 0.0f);
        scrollbar_.Reset();
    }

    void ClampScrollOffset() noexcept {
        const float max_scroll = GetMaxHistoryScrollDip();
        history_scroll_y_ = std::clamp(history_scroll_y_, 0.0f, max_scroll);
        smooth_scroll_.UpdateBounds(GetHost(), history_scroll_y_, max_scroll);
    }

    void ScrollRowIntoView(size_t index) noexcept {
        if (owner_ == nullptr || !owner_->history_expanded_ || index >= owner_->mru_items_.size()) {
            return;
        }
        const RectF viewport = GetHistoryItemsViewportLocal();
        if (viewport.IsEmpty()) {
            return;
        }
        const float viewport_h = viewport.Height();
        const float item_top = static_cast<float>(index) * kHistoryItemHeightDip;
        const float item_bottom = item_top + kHistoryItemHeightDip;

        if (item_top < history_scroll_y_) {
            history_scroll_y_ = item_top;
        } else if (item_bottom > history_scroll_y_ + viewport_h) {
            history_scroll_y_ = item_bottom - viewport_h;
        }
        ClampScrollOffset();
        smooth_scroll_.Cancel(GetHost(), history_scroll_y_);
        InvalidateLocalRect(GetHistoryListBoxRectLocal());
    }

    [[nodiscard]] RectF GetHistoryListBoxRectLocal() const noexcept {
        if (owner_ == nullptr || !owner_->history_expanded_ || owner_->mru_items_.empty()) {
            return {};
        }
        const RectF local = GetLocalBounds();
        constexpr float kHistoryFooterGapDip = 4.0f;
        const float max_box_h =
            local.Height() - kFooterHeightDip - kHistoryFooterGapDip - kHistoryBoxTopDip;
        if (max_box_h < kHistoryBoxVertPadDip * 2.0f + 12.0f) {
            return {};
        }
        const size_t vis_count = (std::min)(owner_->mru_items_.size(), kMaxVisibleHistoryItems);
        const float desired_box_h =
            static_cast<float>(vis_count) * kHistoryItemHeightDip + kHistoryBoxVertPadDip * 2.0f;
        const float box_h = (std::min)(desired_box_h, max_box_h);
        return RectF::FromXYWH(
            kHorizontalPaddingDip,
            kHistoryBoxTopDip,
            (std::max)(80.0f, local.Width() - kHorizontalPaddingDip * 2.0f),
            box_h);
    }

    [[nodiscard]] RectF GetHistoryItemsViewportLocal() const noexcept {
        const RectF box = GetHistoryListBoxRectLocal();
        if (box.IsEmpty()) {
            return {};
        }
        return box.Deflate(ThicknessF{2.0f, kHistoryBoxVertPadDip, 2.0f, kHistoryBoxVertPadDip});
    }

    void Arrange(const RectF& final_rect_dip) override {
        SetBounds(final_rect_dip);
        ArrangeControls();
    }

    void ArrangeControls() {
        if (owner_ == nullptr) {
            return;
        }
        const RectF local = GetLocalBounds();
        const float w = local.Width();
        const float h = local.Height();

        // 1. Input Box + Right-Side Embedded History Chevron
        const float edit_w = (std::max)(120.0f, w - kHorizontalPaddingDip * 2.0f);
        if (owner_->edit_box_) {
            owner_->edit_box_->Arrange(RectF::FromXYWH(
                kHorizontalPaddingDip,
                kEditTopDip,
                edit_w,
                kEditHeightDip));
        }
        if (owner_->history_toggle_btn_) {
            constexpr float kChevronBtnSize = 26.0f;
            const float chevron_x = kHorizontalPaddingDip + edit_w - kChevronBtnSize - 4.0f;
            const float chevron_y = kEditTopDip + (kEditHeightDip - kChevronBtnSize) * 0.5f;
            owner_->history_toggle_btn_->Arrange(
                RectF::FromXYWH(chevron_x, chevron_y, kChevronBtnSize, kChevronBtnSize));
        }

        // 2. Bottom Footer Action Buttons (Browse... / OK / Cancel)
        const float footer_top = h - kFooterHeightDip;
        const float btn_y = footer_top + (kFooterHeightDip - kFooterButtonHeightDip) * 0.5f;

        constexpr float kBrowseW = 70.0f;
        constexpr float kOkW = 54.0f;
        constexpr float kCancelW = 56.0f;

        const float cancel_x = w - kHorizontalPaddingDip - kCancelW;
        const float ok_x = cancel_x - kFooterButtonGapDip - kOkW;
        const float browse_x = ok_x - kFooterButtonGapDip - kBrowseW;
        browse_button_left_dip_ = browse_x;

        if (owner_->browse_btn_) {
            owner_->browse_btn_->Arrange(RectF::FromXYWH(browse_x, btn_y, kBrowseW, kFooterButtonHeightDip));
        }
        if (owner_->ok_btn_) {
            owner_->ok_btn_->Arrange(RectF::FromXYWH(ok_x, btn_y, kOkW, kFooterButtonHeightDip));
        }
        if (owner_->cancel_btn_) {
            owner_->cancel_btn_->Arrange(RectF::FromXYWH(cancel_x, btn_y, kCancelW, kFooterButtonHeightDip));
        }
        ClampScrollOffset();
    }

    void OnPaint(const PaintContext& ctx) override {
        if (!ctx.IsValid() || owner_ == nullptr) {
            return;
        }

        // Explicit transparent clear to guarantee zero ghosting on glass backdrop
        ctx.dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

        const RectF local = GetLocalBounds();
        if (local.IsEmpty()) {
            return;
        }

        const float radius = owner_->corner_radius_dip_;
        const float op = ctx.accumulated_opacity;

        bool is_dark_theme = true;
        bool is_glass_mode = false;
        ColorRgba bg_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BgPrimary);
        if (owner_->ctx_.themeManager != nullptr) {
            const ResolvedTheme theme = owner_->ctx_.themeManager->GetResolvedTheme();
            is_dark_theme = theme.is_dark_mode;
            is_glass_mode = ThemeManager::IsGlassStyleActive(
                theme, owner_->backdrop_active_);
            bg_col = ThemeManager::ResolveWindowSurfaceTint(
                theme, core::ShellSurfaceKind::Flyout, owner_->backdrop_active_, false);
        }
        bg_col.a *= op;

        const D2D1_ROUNDED_RECT card_rr = D2D1::RoundedRect(
            D2D1::RectF(local.left, local.top, local.right, local.bottom),
            radius,
            radius);
        if (ID2D1SolidColorBrush* bg_brush = ctx.brushes->GetOrCreateSolidBrush(bg_col)) {
            ctx.dc->FillRoundedRectangle(card_rr, bg_brush);
        }

        // Subtle 1px inner border stroke (8 DIP rounded)
        ColorRgba border_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        border_col.a *= op;
        if (ID2D1SolidColorBrush* border_brush = ctx.brushes->GetOrCreateSolidBrush(border_col)) {
            const float stroke_r = (std::max)(0.0f, radius - 0.5f);
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(local.left + 0.5f, local.top + 0.5f, local.right - 0.5f, local.bottom - 0.5f),
                    stroke_r,
                    stroke_r),
                border_brush,
                1.0f);
        }

        core::PushPixelSnappedClip(
            ctx.dc,
            D2D1::RectF(local.left + 1.0f, local.top + 1.0f, local.right - 1.0f, local.bottom - 1.0f),
            ctx.scale_factor);

        // 1. Top Header Bar (Icon + Title)
        const bool is_admin = owner_->admin_mod_active_;
        const ThemeBrushRole header_fg_role = is_admin ? ThemeBrushRole::AccentTextFill : ThemeBrushRole::TextPrimary;
        ColorRgba header_fg_col = ctx.brushes->GetBrushColor(header_fg_role);
        header_fg_col.a *= op;
        if (ID2D1SolidColorBrush* hdr_brush = ctx.brushes->GetOrCreateSolidBrush(header_fg_col)) {
            const RectF icon_rc = RectF::FromXYWH(
                kHorizontalPaddingDip,
                (kHeaderHeightDip - 16.0f) * 0.5f,
                16.0f,
                16.0f);
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                is_admin ? FluentIconGlyph::ShieldAdmin : FluentIconGlyph::MediaPlay,
                icon_rc,
                hdr_brush,
                15.0f);

            const std::wstring_view title_sv = Tr(
                is_admin ? StringId::RunDialogAdminTitle : StringId::RunDialogTitle);
            IDWriteTextFormat* title_fmt = ctx.brushes->GetOrCreateTextFormat(
                L"",
                13.5f,
                DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL,
                DWRITE_TEXT_ALIGNMENT_LEADING,
                DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const float title_x = kHorizontalPaddingDip + 24.0f;
            const float title_max_w = (std::max)(60.0f, local.Width() - title_x - kHorizontalPaddingDip);
            if (auto title_layout = ctx.brushes->GetOrCreateTextLayout(
                    title_sv, title_fmt, title_max_w, kHeaderHeightDip, true)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(title_x, 0.0f),
                    title_layout.Get(),
                    hdr_brush);
            }
        }

        // 2. Expanded History List (immediately below InlineEditBox)
        if (owner_->history_expanded_ && !owner_->mru_items_.empty()) {
            PaintHistoryDropdown(ctx, op, is_dark_theme, is_glass_mode);
        }

        ctx.dc->PopAxisAlignedClip();
    }

    [[nodiscard]] CursorType GetCursorAt(PointF local_pos_dip) const noexcept override {
        if (owner_ != nullptr && owner_->history_expanded_) {
            if (HasHistoryScrollbar() && GetHistoryScrollbarTrackRectLocal().Contains(local_pos_dip)) {
                return CursorType::Arrow;
            }
            if (HitTestHistoryRow(local_pos_dip).has_value()) {
                return CursorType::Hand;
            }
        }
        return CursorType::Arrow;
    }

    void OnMouseMove(MouseEvent& event) override {
        if (owner_ == nullptr || !owner_->history_expanded_ || owner_->mru_items_.empty()) {
            return;
        }
        const RectF viewport = GetHistoryItemsViewportLocal();
        const RectF sb_track = GetHistoryScrollbarTrackRectLocal();
        const float content_h = static_cast<float>(owner_->mru_items_.size()) * kHistoryItemHeightDip;
        bool sb_changed = false;
        if (scrollbar_.HandleMouseMove(
                sb_track,
                content_h,
                viewport.Height(),
                event.local_pos_dip,
                history_scroll_y_,
                &sb_changed,
                18.0f)) {
            if (sb_changed) {
                ClampScrollOffset();
                smooth_scroll_.Cancel(GetHost(), history_scroll_y_);
                InvalidateLocalRect(GetHistoryListBoxRectLocal());
            }
            event.handled = true;
            return;
        }

        const bool sb_hov_changed =
            scrollbar_.UpdateHover(HasHistoryScrollbar(), sb_track, event.local_pos_dip);
        bool on_delete = false;
        const std::optional<size_t> hit_row =
            scrollbar_.hovered ? std::nullopt : HitTestHistoryRow(event.local_pos_dip, &on_delete);
        if (sb_hov_changed || hit_row != hovered_row_index_ || on_delete != hovered_delete_btn_) {
            hovered_row_index_ = hit_row;
            hovered_delete_btn_ = on_delete;
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
        }
    }

    void OnMouseLeave(MouseEvent& /*event*/) override {
        if (scrollbar_.hovered || hovered_row_index_.has_value() || hovered_delete_btn_) {
            scrollbar_.hovered = false;
            hovered_row_index_.reset();
            hovered_delete_btn_ = false;
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
        }
    }

    void OnMouseDown(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }

        if (owner_->history_expanded_ && GetHistoryListBoxRectLocal().Contains(event.local_pos_dip)) {
            if (HasHistoryScrollbar()) {
                const RectF viewport = GetHistoryItemsViewportLocal();
                const float content_h =
                    static_cast<float>(owner_->mru_items_.size()) * kHistoryItemHeightDip;
                if (scrollbar_.HandleMouseDown(
                        GetHistoryScrollbarTrackRectLocal(),
                        content_h,
                        viewport.Height(),
                        event.local_pos_dip,
                        history_scroll_y_,
                        18.0f)) {
                    ClampScrollOffset();
                    smooth_scroll_.Cancel(GetHost(), history_scroll_y_);
                    pressed_row_index_.reset();
                    pressed_delete_btn_ = false;
                    CaptureMouse();
                    InvalidateLocalRect(GetHistoryListBoxRectLocal());
                    event.handled = true;
                    return;
                }
            }
            bool on_delete = false;
            pressed_row_index_ = HitTestHistoryRow(event.local_pos_dip, &on_delete);
            pressed_delete_btn_ = on_delete;
            CaptureMouse();
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
            event.handled = true;
            return;
        }

        if (owner_->history_expanded_) {
            pending_collapse_history_ = true;
            CaptureMouse();
        }
        if (owner_->edit_box_) {
            owner_->edit_box_->RequestFocus();
        }
        event.handled = true;
    }

    void OnMouseUp(MouseEvent& event) override {
        if (owner_ == nullptr || event.button != MouseButton::Left) {
            return;
        }
        if (scrollbar_.HandleMouseUp(
                HasHistoryScrollbar(), GetHistoryScrollbarTrackRectLocal(), event.local_pos_dip)) {
            ReleaseMouseCapture();
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
            event.handled = true;
            return;
        }
        if (pending_collapse_history_) {
            pending_collapse_history_ = false;
            ReleaseMouseCapture();
            if (owner_->history_expanded_) {
                owner_->SetHistoryExpanded(false);
            }
            event.handled = true;
            return;
        }
        if (!pressed_row_index_.has_value()) {
            return;
        }

        const size_t pressed_idx = *pressed_row_index_;
        const bool was_delete = pressed_delete_btn_;
        pressed_row_index_.reset();
        pressed_delete_btn_ = false;
        ReleaseMouseCapture();

        bool released_on_delete = false;
        const std::optional<size_t> released_idx =
            HitTestHistoryRow(event.local_pos_dip, &released_on_delete);

        if (released_idx.has_value() && *released_idx == pressed_idx) {
            if (was_delete && released_on_delete) {
                owner_->DeleteMruEntry(pressed_idx);
            } else if (!was_delete && !released_on_delete) {
                owner_->SelectHistoryItem(pressed_idx);
            } else {
                InvalidateLocalRect(GetHistoryListBoxRectLocal());
            }
        } else {
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
        }
        event.handled = true;
    }

    void OnMouseCaptureLost() override {
        pending_collapse_history_ = false;
        if (scrollbar_.dragging || pressed_row_index_.has_value() || pressed_delete_btn_) {
            scrollbar_.dragging = false;
            pressed_row_index_.reset();
            pressed_delete_btn_ = false;
            InvalidateLocalRect(GetHistoryListBoxRectLocal());
        }
    }

    void OnMouseWheel(MouseEvent& event) override {
        if (owner_ == nullptr || !owner_->history_expanded_ ||
            !HasHistoryScrollbar() ||
            std::abs(event.wheel_delta) <= 0.005f) {
            return;
        }

        const PointF cursor_pt = event.local_pos_dip;
        const float notch_dist = ui::SmoothScrollController::ComputeWheelNotchDistanceDip(
            18.0f, GetHistoryItemsViewportLocal().Height());
        smooth_scroll_.HandleWheel(
            this,
            history_scroll_y_,
            GetMaxHistoryScrollDip(),
            event.wheel_delta,
            notch_dist,
            [this, cursor_pt](float new_y) {
                if (std::abs(new_y - history_scroll_y_) > 0.05f) {
                    history_scroll_y_ = new_y;
                    bool on_delete = false;
                    hovered_row_index_ = HitTestHistoryRow(cursor_pt, &on_delete);
                    hovered_delete_btn_ = on_delete;
                    InvalidateLocalRect(GetHistoryListBoxRectLocal());
                }
            },
            event.raw_wheel_delta);
        event.handled = true;
    }

private:
    [[nodiscard]] bool HasHistoryScrollbar() const noexcept {
        return owner_ != nullptr && owner_->history_expanded_ &&
               GetMaxHistoryScrollDip() > 0.5f;
    }

    [[nodiscard]] RectF GetHistoryScrollbarTrackRectLocal() const noexcept {
        const RectF box_rc = GetHistoryListBoxRectLocal();
        const RectF viewport = GetHistoryItemsViewportLocal();
        return ui::InlineVerticalScrollbar::MakeRightTrackRect(
            box_rc.right, viewport.top + 2.0f, viewport.bottom - 2.0f, 10.0f);
    }

    [[nodiscard]] float GetMaxHistoryScrollDip() const noexcept {
        if (owner_ == nullptr || !owner_->history_expanded_ || owner_->mru_items_.empty()) {
            return 0.0f;
        }
        const RectF viewport = GetHistoryItemsViewportLocal();
        if (viewport.IsEmpty()) {
            return 0.0f;
        }
        const float content_h =
            static_cast<float>(owner_->mru_items_.size()) * kHistoryItemHeightDip;
        return (std::max)(0.0f, content_h - viewport.Height());
    }

    [[nodiscard]] RectF GetRowBoundsInViewport(const RectF& viewport, size_t idx) const noexcept {
        const float y = viewport.top + static_cast<float>(idx) * kHistoryItemHeightDip - history_scroll_y_;
        const bool has_scrollbar = HasHistoryScrollbar();
        const float right_pad = has_scrollbar ? 10.0f : 2.0f;
        return RectF::FromXYWH(
            viewport.left + 2.0f,
            y,
            (std::max)(40.0f, viewport.Width() - 2.0f - right_pad),
            kHistoryItemHeightDip);
    }

    [[nodiscard]] static RectF GetRowDeleteButtonRect(const RectF& row_rc) noexcept {
        constexpr float kDelSize = 22.0f;
        return RectF::FromXYWH(
            row_rc.right - kDelSize - 4.0f,
            row_rc.top + (row_rc.Height() - kDelSize) * 0.5f,
            kDelSize,
            kDelSize);
    }

    [[nodiscard]] std::optional<size_t> HitTestHistoryRow(
        PointF local_pt,
        bool* out_on_delete = nullptr) const noexcept {
        if (out_on_delete != nullptr) {
            *out_on_delete = false;
        }
        if (owner_ == nullptr || !owner_->history_expanded_ || owner_->mru_items_.empty()) {
            return std::nullopt;
        }
        const RectF viewport = GetHistoryItemsViewportLocal();
        if (!viewport.Contains(local_pt)) {
            return std::nullopt;
        }

        const float rel_y = (local_pt.y - viewport.top) + history_scroll_y_;
        if (rel_y < 0.0f) {
            return std::nullopt;
        }
        const auto idx = static_cast<size_t>(rel_y / kHistoryItemHeightDip);
        if (idx >= owner_->mru_items_.size()) {
            return std::nullopt;
        }

        if (out_on_delete != nullptr) {
            const RectF row_rc = GetRowBoundsInViewport(viewport, idx);
            *out_on_delete = GetRowDeleteButtonRect(row_rc).Contains(local_pt);
        }
        return idx;
    }

    void PaintHistoryDropdown(
        const PaintContext& ctx,
        float op,
        bool is_dark_theme,
        bool is_glass_mode) const {
        const RectF box_rc = GetHistoryListBoxRectLocal();
        if (box_rc.IsEmpty()) {
            return;
        }

        // Container background & border
        ColorRgba list_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::BgElevated);
        if (is_glass_mode) {
            list_bg = is_dark_theme
                          ? ColorRgba{0.08f, 0.09f, 0.11f, 0.58f}
                          : ColorRgba{1.0f, 1.0f, 1.0f, 0.68f};
        }
        list_bg.a *= op;

        const D2D1_ROUNDED_RECT box_rr = D2D1::RoundedRect(
            D2D1::RectF(box_rc.left, box_rc.top, box_rc.right, box_rc.bottom),
            6.0f,
            6.0f);
        if (ID2D1SolidColorBrush* bg_b = ctx.brushes->GetOrCreateSolidBrush(list_bg)) {
            ctx.dc->FillRoundedRectangle(box_rr, bg_b);
        }

        ColorRgba list_border = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderSubtle);
        list_border.a *= op;
        if (ID2D1SolidColorBrush* bd_b = ctx.brushes->GetOrCreateSolidBrush(list_border)) {
            ctx.dc->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(box_rc.left + 0.5f, box_rc.top + 0.5f, box_rc.right - 0.5f, box_rc.bottom - 0.5f),
                    5.5f,
                    5.5f),
                bd_b,
                1.0f);
        }

        const RectF viewport = GetHistoryItemsViewportLocal();
        core::PushPixelSnappedClip(ctx.dc, viewport, ctx.scale_factor);

        IDWriteTextFormat* item_fmt = ctx.brushes->GetOrCreateTextFormat(
            L"",
            13.0f,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_TEXT_ALIGNMENT_LEADING,
            DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        ColorRgba text_col = ctx.brushes->GetBrushColor(ThemeBrushRole::TextPrimary);
        text_col.a *= op;
        ID2D1SolidColorBrush* text_brush = ctx.brushes->GetOrCreateSolidBrush(text_col);

        for (size_t idx = 0; idx < owner_->mru_items_.size(); ++idx) {
            const RectF row_rc = GetRowBoundsInViewport(viewport, idx);
            if (row_rc.bottom <= viewport.top || row_rc.top >= viewport.bottom) {
                continue;
            }

            const bool is_hovered = hovered_row_index_.has_value() && (*hovered_row_index_ == idx);
            const bool is_pressed = pressed_row_index_.has_value() && (*pressed_row_index_ == idx);
            const bool is_selected = (static_cast<int32_t>(idx) == owner_->mru_nav_index_);

            if (is_pressed || is_hovered || is_selected) {
                ColorRgba pill_col{};
                if (is_pressed && !pressed_delete_btn_) {
                    pill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::PressedOverlay);
                } else if (is_hovered) {
                    pill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
                } else {
                    pill_col = ctx.brushes->GetBrushColor(ThemeBrushRole::SelectionFill);
                }
                pill_col.a *= op;
                if (ID2D1SolidColorBrush* pill_b = ctx.brushes->GetOrCreateSolidBrush(pill_col)) {
                    const RectF pill_rc = row_rc.Deflate(ThicknessF{0.0f, 1.0f});
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(pill_rc.left, pill_rc.top, pill_rc.right, pill_rc.bottom),
                            4.0f,
                            4.0f),
                        pill_b);
                }
            }

            const float right_reserve = is_hovered ? 30.0f : 10.0f;
            const float text_x = row_rc.left + 10.0f;
            const float text_w = (std::max)(20.0f, row_rc.Width() - 10.0f - right_reserve);
            if (text_brush != nullptr) {
                if (auto item_layout = ctx.brushes->GetOrCreateTextLayout(
                        owner_->mru_items_[idx],
                        item_fmt,
                        text_w,
                        row_rc.Height(),
                        true)) {
                    ctx.dc->DrawTextLayout(
                        D2D1::Point2F(text_x, row_rc.top),
                        item_layout.Get(),
                        text_brush);
                }
            }

            if (is_hovered) {
                const RectF del_rc = GetRowDeleteButtonRect(row_rc);
                if (hovered_delete_btn_) {
                    ColorRgba del_bg = ctx.brushes->GetBrushColor(ThemeBrushRole::Danger);
                    del_bg.a = (is_pressed && pressed_delete_btn_) ? (0.30f * op) : (0.18f * op);
                    if (ID2D1SolidColorBrush* del_bg_b = ctx.brushes->GetOrCreateSolidBrush(del_bg)) {
                        ctx.dc->FillRoundedRectangle(
                            D2D1::RoundedRect(
                                D2D1::RectF(del_rc.left, del_rc.top, del_rc.right, del_rc.bottom),
                                4.0f,
                                4.0f),
                            del_bg_b);
                    }
                }
                ColorRgba x_col = ctx.brushes->GetBrushColor(
                    hovered_delete_btn_ ? ThemeBrushRole::Danger : ThemeBrushRole::TextSecondary);
                x_col.a *= op;
                if (ID2D1SolidColorBrush* x_b = ctx.brushes->GetOrCreateSolidBrush(x_col)) {
                    ctx.brushes->DrawIconGlyph(
                        ctx.dc,
                        FluentIconGlyph::Cancel,
                        del_rc,
                        x_b,
                        9.5f);
                }
            }
        }

        ctx.dc->PopAxisAlignedClip();

        // Unified Modern Scrollbar when history exceeds 6 items
        if (HasHistoryScrollbar()) {
            const float content_h =
                static_cast<float>(owner_->mru_items_.size()) * kHistoryItemHeightDip;
            scrollbar_.Paint(
                ctx,
                GetHistoryScrollbarTrackRectLocal(),
                content_h,
                viewport.Height(),
                history_scroll_y_,
                box_rc.right,
                ui::ScrollbarStyle::kFlyoutRightInsetDip,
                18.0f);
        }
    }

    RunDialogWindow* owner_ = nullptr;
    float browse_button_left_dip_ = 208.0f;
    float history_scroll_y_ = 0.0f;
    std::optional<size_t> hovered_row_index_;
    bool hovered_delete_btn_ = false;
    std::optional<size_t> pressed_row_index_;
    bool pressed_delete_btn_ = false;
    bool pending_collapse_history_ = false;
    ui::InlineVerticalScrollbar scrollbar_;
    ui::SmoothScrollController smooth_scroll_;
};

// ============================================================================
// RunDialogWindow Implementation
// ============================================================================

RunDialogWindow::RunDialogWindow() = default;

RunDialogWindow::~RunDialogWindow() noexcept {
    Shutdown();
}

bool RunDialogWindow::Initialize(const ShellHostContext& ctx) {
    ctx_ = ctx;
    alive_token_ = std::make_shared<AsyncLifetime>();

    if (ctx_.configCenter != nullptr) {
        const int32_t cfg_toast_ms = ctx_.configCenter->GetConfig().flyouts.osd_toast_timeout_ms;
        if (cfg_toast_ms >= 500) {
            toast_timeout_ms_ = static_cast<uint32_t>(cfg_toast_ms);
        }
    }
    return true;
}

bool RunDialogWindow::EnsureWindowAndSurface(
    const RectI& initial_bounds_px,
    uint32_t initial_dpi) {
    if (IsValid() && surface_.IsValid() && root_widget_ != nullptr) {
        return true;
    }

    const uint32_t fallback_dpi = (initial_dpi > 0) ? initial_dpi : kDefaultSystemDpi;

    if (!IsValid()) {
        WindowCreateParams params{};
        params.class_name = kRunDialogWindowClassName;
        params.window_name = std::wstring(Tr(StringId::RunDialogTitle));
        params.style = WS_POPUP;
        params.ex_style = WS_EX_TOPMOST | WS_EX_TOOLWINDOW;
        params.bounds = !initial_bounds_px.IsEmpty()
                            ? initial_bounds_px
                            : RectI::FromXYWH(
                                  0,
                                  0,
                                  DipToPhysical(kFlyoutWidthDip, fallback_dpi),
                                  DipToPhysical(kCollapsedHeightDip, fallback_dpi));

        if (!Create(params)) {
            return false;
        }
        (void)SetCornerPreference(WindowCornerMode::Round);
    }

    if (!surface_.IsValid()) {
        const SizeI client_px = GetClientSizePx();
        const uint32_t surf_dpi = (initial_dpi > 0) ? initial_dpi : GetDpi();
        if (!surface_.Initialize(
                ctx_.renderEngine,
                GetHwnd(),
                (std::max)(1, client_px.width),
                (std::max)(1, client_px.height),
                surf_dpi)) {
            Destroy();
            return false;
        }
    }

    widget_host_.BindWindowAndSurface(
        GetHwnd(),
        &surface_,
        ctx_.renderEngine,
        ctx_.brushFontCache,
        ctx_.texturePool);
    widget_host_.SetDpi(surface_.GetDpi());

    widget_host_.SetInvalidateCallback([this](const RectF&) {
        if (IsValid() && is_flyout_visible_) {
            ::InvalidateRect(GetHwnd(), nullptr, FALSE);
        }
    });

    if (!root_widget_) {
        BuildWidgetTree();
    }

    return true;
}

void RunDialogWindow::ReleaseIdleWindowAndWidgets() noexcept {
    if (is_flyout_visible_ || is_opening_ || browse_modal_open_ ||
        is_dragging_window_ || in_paint_) {
        return;
    }

    DisarmModifierPollTimer();
    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    history_toggle_btn_.reset();
    edit_box_.reset();
    browse_btn_.reset();
    ok_btn_.reset();
    cancel_btn_.reset();
    widget_host_.SetInvalidateCallback(nullptr);
    widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    const bool had_active_surface = surface_.IsValid() && !surface_.IsSuspended();
    surface_.Shutdown();
    Destroy();
    backdrop_active_ = false;

    if (had_active_surface && ctx_.renderEngine != nullptr) {
        ctx_.renderEngine->TrimDxgiDevice();
    }
    if (ctx_.eventBus != nullptr) {
        ctx_.eventBus->Publish(events::RequestIdleMemoryTrimEvent{});
    }
}

void RunDialogWindow::BuildWidgetTree() {
    root_widget_ = std::make_shared<RunCardWidget>(this);

    history_toggle_btn_ = std::make_shared<ui::ButtonControl>(L"", ui::ButtonVisualStyle::Subtle);
    history_toggle_btn_->SetContentLayout(ui::ButtonContentLayout::IconOnly);
    history_toggle_btn_->SetIconGlyph(FluentIconGlyph::ChevronDown, 11.5f);
    history_toggle_btn_->SetCornerRadius(5.0f);
    history_toggle_btn_->SetPadding(ThicknessF{0.0f});
    history_toggle_btn_->MutableLayoutConstraint().min_height_dip = 22.0f;
    history_toggle_btn_->SetFocusable(false);
    history_toggle_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent&) {
        if (!mru_items_.empty()) {
            SetHistoryExpanded(!history_expanded_);
        }
        if (edit_box_) {
            edit_box_->RequestFocus();
        }
    });

    edit_box_ = std::make_shared<ui::InlineEditBox>(
        L"",
        std::wstring(Tr(StringId::RunDialogPlaceholder)));
    edit_box_->SetShowClearButton(false);
    edit_box_->SetCommitOnFocusLost(false);
    edit_box_->SetCancelOnFocusLost(false);
    edit_box_->SetMaxLength(kMaxRunCommandChars);
    edit_box_->SetTextFormatRole(TextFormatRole::Body);
    edit_box_->MutableLayoutConstraint().padding = ThicknessF{10.0f, 4.0f, 34.0f, 4.0f};
    edit_box_->MutableLayoutConstraint().preferred_height_dip = kEditHeightDip;
    edit_box_->SetFocusable(true, 0);

    edit_box_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring& text) {
        if (suppress_text_changed_) {
            return;
        }
        mru_nav_index_ = -1;
        UpdateControlsState();
        UpdateAutocompletePrediction(text);
    });

    edit_box_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring&) {
        ExecuteCurrentInput(IsCtrlAndShiftDown());
    });

    edit_box_->SetOnCancel([this](ui::InlineEditBox*) {
        if (history_expanded_) {
            SetHistoryExpanded(false);
        } else {
            HideFlyout(true, false, false, true);
        }
    });

    browse_btn_ = std::make_shared<ui::ButtonControl>(
        std::wstring(Tr(StringId::RunDialogBrowse)),
        ui::ButtonVisualStyle::Standard);
    browse_btn_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    browse_btn_->SetTextFormatRole(TextFormatRole::Caption);
    browse_btn_->SetCornerRadius(6.0f);
    browse_btn_->SetPadding(ThicknessF{6.0f, 2.0f});
    browse_btn_->MutableLayoutConstraint().min_height_dip = kFooterButtonHeightDip;
    browse_btn_->MutableLayoutConstraint().preferred_height_dip = kFooterButtonHeightDip;
    browse_btn_->SetFocusable(true, 1);
    browse_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent&) {
        OnBrowseClicked();
    });

    ok_btn_ = std::make_shared<ui::ButtonControl>(
        std::wstring(Tr(StringId::RunDialogOk)),
        ui::ButtonVisualStyle::Accent);
    ok_btn_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    ok_btn_->SetTextFormatRole(TextFormatRole::Caption);
    ok_btn_->SetCornerRadius(6.0f);
    ok_btn_->SetPadding(ThicknessF{6.0f, 2.0f});
    ok_btn_->MutableLayoutConstraint().min_height_dip = kFooterButtonHeightDip;
    ok_btn_->MutableLayoutConstraint().preferred_height_dip = kFooterButtonHeightDip;
    ok_btn_->SetFocusable(true, 2);
    ok_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent& ev) {
        const bool run_admin =
            (HasKeyModifier(ev.modifiers, KeyModifiers::Ctrl) &&
             HasKeyModifier(ev.modifiers, KeyModifiers::Shift)) ||
            IsCtrlAndShiftDown();
        ExecuteCurrentInput(run_admin);
    });

    cancel_btn_ = std::make_shared<ui::ButtonControl>(
        std::wstring(Tr(StringId::RunDialogCancel)),
        ui::ButtonVisualStyle::Standard);
    cancel_btn_->SetContentLayout(ui::ButtonContentLayout::TextOnly);
    cancel_btn_->SetTextFormatRole(TextFormatRole::Caption);
    cancel_btn_->SetCornerRadius(6.0f);
    cancel_btn_->SetPadding(ThicknessF{6.0f, 2.0f});
    cancel_btn_->MutableLayoutConstraint().min_height_dip = kFooterButtonHeightDip;
    cancel_btn_->MutableLayoutConstraint().preferred_height_dip = kFooterButtonHeightDip;
    cancel_btn_->SetFocusable(true, 3);
    cancel_btn_->SetOnClick([this](ui::ButtonControl*, const MouseEvent&) {
        HideFlyout(true, false, false, true);
    });

    // Add edit_box_ before history_toggle_btn_ so the right-side chevron renders and hit-tests cleanly on top
    root_widget_->AddChild(edit_box_);
    root_widget_->AddChild(history_toggle_btn_);
    root_widget_->AddChild(browse_btn_);
    root_widget_->AddChild(ok_btn_);
    root_widget_->AddChild(cancel_btn_);

    widget_host_.SetRootWidget(root_widget_);
    widget_host_.UpdateLayout(surface_.GetSizeDip());
    UpdateControlsState();
}

void RunDialogWindow::Shutdown() noexcept {
    if (alive_token_) {
        alive_token_->alive.store(false, std::memory_order_release);
    }
    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    DisarmModifierPollTimer();
    is_flyout_visible_ = false;
    is_opening_ = false;
    is_dragging_window_ = false;
    user_dragged_position_ = false;
    outside_mouse_was_down_ = false;
    history_expanded_ = false;
    admin_mod_active_ = false;
    backdrop_active_ = false;

    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    widget_host_.SetFocusedWidget(nullptr);
    widget_host_.SetRootWidget(nullptr);
    root_widget_.reset();
    history_toggle_btn_.reset();
    edit_box_.reset();
    browse_btn_.reset();
    ok_btn_.reset();
    cancel_btn_.reset();
    widget_host_.SetInvalidateCallback(nullptr);
    widget_host_.BindWindowAndSurface(nullptr, nullptr, nullptr, nullptr, nullptr);

    mru_items_.clear();
    mru_items_.shrink_to_fit();
    mru_nav_index_ = -1;

    surface_.Shutdown();
    if (!browse_modal_open_) {
        Destroy();
    }
}

void RunDialogWindow::UpdateLocalizedStrings() {
    if (IsValid()) {
        ::SetWindowTextW(GetHwnd(), std::wstring(Tr(StringId::RunDialogTitle)).c_str());
    }
    if (edit_box_) {
        edit_box_->SetPlaceholderText(std::wstring(Tr(StringId::RunDialogPlaceholder)));
    }
    if (browse_btn_) {
        browse_btn_->SetText(std::wstring(Tr(StringId::RunDialogBrowse)));
    }
    if (ok_btn_) {
        ok_btn_->SetText(std::wstring(Tr(StringId::RunDialogOk)));
    }
    if (cancel_btn_) {
        cancel_btn_->SetText(std::wstring(Tr(StringId::RunDialogCancel)));
    }
}

void RunDialogWindow::UpdateControlsState() {
    const bool has_mru = !mru_items_.empty();
    if (history_toggle_btn_) {
        history_toggle_btn_->SetEnabled(has_mru);
        history_toggle_btn_->SetOpacity(has_mru ? 1.0f : 0.35f);
        history_toggle_btn_->SetIconGlyph(
            (history_expanded_ && has_mru)
                ? FluentIconGlyph::ChevronUp
                : FluentIconGlyph::ChevronDown,
            11.5f);
    }

    bool has_command = false;
    if (edit_box_) {
        has_command = !TrimWideWhitespace(edit_box_->GetText()).empty();
    }
    if (ok_btn_) {
        ok_btn_->SetEnabled(has_command);
        ok_btn_->SetOpacity(has_command ? 1.0f : 0.45f);
    }
}

void RunDialogWindow::SyncAdminModifierState() noexcept {
    const bool now_active =
        is_flyout_visible_ &&
        IsValid() &&
        (::GetForegroundWindow() == GetHwnd()) &&
        IsCtrlAndShiftDown();
    if (admin_mod_active_ != now_active) {
        admin_mod_active_ = now_active;
        if (root_widget_) {
            root_widget_->Invalidate();
        }
        if (is_flyout_visible_ && surface_.IsValid()) {
            widget_host_.RenderToSurface();
        }
    }
}

void RunDialogWindow::ArmModifierPollTimer() noexcept {
    if (!modifier_timer_armed_ && IsValid() && is_flyout_visible_) {
        if (::SetTimer(GetHwnd(), kModifierPollTimerId, kModifierPollIntervalMs, nullptr) != 0) {
            modifier_timer_armed_ = true;
        }
    }
}

void RunDialogWindow::DisarmModifierPollTimer() noexcept {
    if (modifier_timer_armed_ && IsValid()) {
        ::KillTimer(GetHwnd(), kModifierPollTimerId);
    }
    modifier_timer_armed_ = false;
}

HMONITOR RunDialogWindow::ResolveTargetMonitor(HMONITOR preferred_monitor) const noexcept {
    if (preferred_monitor != nullptr) {
        MONITORINFO mi{sizeof(mi)};
        if (::GetMonitorInfoW(preferred_monitor, &mi) != FALSE) {
            return preferred_monitor;
        }
    }

    const HWND fg = ::GetForegroundWindow();
    if (fg != nullptr && fg != GetHwnd() && ::IsWindow(fg) != FALSE) {
        const HMONITOR mon = ::MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
        if (mon != nullptr) {
            return mon;
        }
    }

    POINT pt{};
    if (::GetCursorPos(&pt) != FALSE) {
        return ::MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    }

    const POINT origin{0, 0};
    return ::MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

float RunDialogWindow::GetCurrentFlyoutHeightDip() const noexcept {
    if (!history_expanded_ || mru_items_.empty()) {
        return kCollapsedHeightDip;
    }
    const size_t vis_count = (std::min)(mru_items_.size(), kMaxVisibleHistoryItems);
    const float extra_dip =
        static_cast<float>(vis_count) * kHistoryItemHeightDip + kHistoryBoxVertPadDip * 2.0f;
    return kCollapsedHeightDip + extra_dip;
}

RectI RunDialogWindow::ComputeFlyoutBoundsForHeightDip(
    HMONITOR target_monitor,
    float desired_height_dip,
    uint32_t& out_dpi) const noexcept {
    out_dpi = GetDpiForMonitorSafe(target_monitor);

    RectI mon_rect{};
    RectI work_rect{};
    bool have_monitor_geometry = false;

    if (ctx_.workAreaMgr != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(target_monitor)) {
            mon_rect = mon->monitor_rect;
            work_rect = mon->work_area_rect;
            out_dpi = mon->dpi;
            have_monitor_geometry = !mon_rect.IsEmpty();
        }
    }
    if (!have_monitor_geometry && target_monitor != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(target_monitor, &mi) != FALSE) {
            mon_rect = FromWin32Rect(mi.rcMonitor);
            work_rect = FromWin32Rect(mi.rcWork);
            have_monitor_geometry = !mon_rect.IsEmpty();
        }
    }
    if (!have_monitor_geometry) {
        RECT spi_rc{};
        if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &spi_rc, 0) != FALSE) {
            work_rect = FromWin32Rect(spi_rc);
            mon_rect = work_rect;
        } else {
            mon_rect = RectI{0, 0, 1920, 1080};
            work_rect = RectI{0, 0, 1920, 1032};
        }
    }

    const int32_t left_margin_px = DipToPhysical(kLeftEdgeMarginDip, out_dpi);
    const int32_t bottom_gap_px = DipToPhysical(kBottomTaskbarGapDip, out_dpi);
    const int32_t top_margin_px = DipToPhysical(16.0f, out_dpi);
    const int32_t width_px = DipToPhysical(kFlyoutWidthDip, out_dpi);
    const int32_t min_h_px = DipToPhysical(kCollapsedHeightDip, out_dpi);
    const int32_t anchor_bottom = work_rect.bottom;
    const int32_t max_avail_h =
        (std::max)(min_h_px, anchor_bottom - work_rect.top - bottom_gap_px - top_margin_px);
    const int32_t height_px = std::clamp(
        DipToPhysical(desired_height_dip, out_dpi),
        min_h_px,
        max_avail_h);

    const int32_t anchor_left = (std::max)(mon_rect.left, work_rect.left);
    const int32_t left_px = anchor_left + left_margin_px;
    const int32_t bottom_px = anchor_bottom - bottom_gap_px;
    return RectI{left_px, bottom_px - height_px, left_px + width_px, bottom_px};
}

RectI RunDialogWindow::ComputeDraggedFlyoutBoundsForHeightDip(
    float desired_height_dip,
    uint32_t& out_dpi) const noexcept {
    const RectI cur_bounds = GetWindowBounds();
    const RECT win_rc = ToWin32Rect(cur_bounds);
    HMONITOR drag_mon = ::MonitorFromRect(&win_rc, MONITOR_DEFAULTTONEAREST);
    if (drag_mon == nullptr) {
        drag_mon = active_monitor_;
    }

    out_dpi = (drag_mon != nullptr) ? GetDpiForMonitorSafe(drag_mon) : GetDpi();
    RectI work_rect{};
    if (ctx_.workAreaMgr != nullptr && drag_mon != nullptr) {
        if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(drag_mon)) {
            work_rect = mon->work_area_rect;
            out_dpi = mon->dpi;
        }
    }
    if (work_rect.IsEmpty() && drag_mon != nullptr) {
        MONITORINFO mi{sizeof(mi)};
        if (::GetMonitorInfoW(drag_mon, &mi) != FALSE) {
            work_rect = FromWin32Rect(mi.rcWork);
        }
    }
    if (work_rect.IsEmpty()) {
        RECT spi_rc{};
        if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &spi_rc, 0) != FALSE) {
            work_rect = FromWin32Rect(spi_rc);
        }
    }

    const int32_t width_px = DipToPhysical(kFlyoutWidthDip, out_dpi);
    const int32_t min_h_px = DipToPhysical(kCollapsedHeightDip, out_dpi);
    const int32_t desired_h_px = DipToPhysical(desired_height_dip, out_dpi);
    const int32_t max_avail_h = !work_rect.IsEmpty()
        ? (std::max)(min_h_px, work_rect.Height() - DipToPhysical(16.0f, out_dpi))
        : (std::max)(min_h_px, desired_h_px);
    const int32_t height_px = std::clamp(desired_h_px, min_h_px, max_avail_h);

    int32_t left_px = cur_bounds.left;
    int32_t top_px = cur_bounds.top;

    if (!work_rect.IsEmpty()) {
        const int32_t min_visible_x = DipToPhysical(64.0f, out_dpi);
        const int32_t min_left = work_rect.left - width_px + min_visible_x;
        const int32_t max_left = (std::max)(min_left, work_rect.right - min_visible_x);
        left_px = std::clamp(left_px, min_left, max_left);

        const int32_t min_visible_y =
            history_expanded_ ? height_px : DipToPhysical(kHeaderHeightDip, out_dpi);
        const int32_t max_top = (std::max)(work_rect.top, work_rect.bottom - min_visible_y);
        top_px = std::clamp(top_px, work_rect.top, max_top);
    }

    return RectI::FromXYWH(left_px, top_px, width_px, height_px);
}

void RunDialogWindow::ApplyWindowGeometryForCurrentState() {
    if (!IsValid() || !surface_.IsValid()) {
        return;
    }

    uint32_t target_dpi = GetDpi();
    const float desired_height_dip = GetCurrentFlyoutHeightDip();
    const RectI frame_bounds = user_dragged_position_
        ? ComputeDraggedFlyoutBoundsForHeightDip(desired_height_dip, target_dpi)
        : ComputeFlyoutBoundsForHeightDip(active_monitor_, desired_height_dip, target_dpi);
    target_bounds_px_ = frame_bounds;

    const bool growing = (frame_bounds.Height() > GetWindowBounds().Height());
    auto resize_and_paint = [&]() {
        if (surface_.IsSuspended() ||
            surface_.GetSizePx() != frame_bounds.Size() ||
            surface_.GetDpi() != target_dpi) {
            surface_.Resize(frame_bounds.Width(), frame_bounds.Height(), target_dpi);
            widget_host_.SetDpi(target_dpi);
        }
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->ClampScrollOffset();
            root_widget_->ArrangeControls();
            root_widget_->Invalidate();
        }
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    };

    if (growing) {
        resize_and_paint();
        is_applying_geometry_ = true;
        SetBounds(frame_bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        is_applying_geometry_ = false;
    } else {
        is_applying_geometry_ = true;
        SetBounds(frame_bounds, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
        is_applying_geometry_ = false;
        resize_and_paint();
    }
}

void RunDialogWindow::SetHistoryExpanded(bool expanded) {
    const bool effective = expanded && !mru_items_.empty();
    if (history_expanded_ == effective) {
        return;
    }
    history_expanded_ = effective;
    if (root_widget_) {
        root_widget_->ResetInteractionState();
    }
    UpdateControlsState();
    ApplyWindowGeometryForCurrentState();
}

void RunDialogWindow::ShowFlyout(HMONITOR target_monitor, bool from_keyboard) {
    (void)from_keyboard;
    if (browse_modal_open_) {
        (void)ForceActivateWindow();
        return;
    }

    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    is_dragging_window_ = false;
    user_dragged_position_ = false;

    const HWND fg_before_show = ::GetForegroundWindow();
    if (fg_before_show != nullptr && fg_before_show != GetHwnd() &&
        ::IsWindow(fg_before_show) != FALSE) {
        previous_foreground_hwnd_ = fg_before_show;
    } else if (!is_flyout_visible_) {
        previous_foreground_hwnd_ = nullptr;
    }

    active_monitor_ = ResolveTargetMonitor(target_monitor);
    ++autocomplete_seq_;
    history_expanded_ = false;
    admin_mod_active_ = IsCtrlAndShiftDown();

    uint32_t target_dpi = kDefaultSystemDpi;
    const RectI bounds_px = ComputeFlyoutBoundsForHeightDip(
        active_monitor_,
        GetCurrentFlyoutHeightDip(),
        target_dpi);
    target_bounds_px_ = bounds_px;

    if (!EnsureWindowAndSurface(bounds_px, target_dpi)) {
        return;
    }

    if (root_widget_) {
        root_widget_->ResetInteractionState();
    }

    LoadMruFromRegistry();
    UpdateLocalizedStrings();

    if (edit_box_) {
        suppress_text_changed_ = true;
        edit_box_->CancelActiveImeComposition();
        if (!mru_items_.empty()) {
            edit_box_->SetText(mru_items_.front(), false);
            edit_box_->SelectAll();
            mru_nav_index_ = 0;
        } else {
            edit_box_->SetText(L"", false);
            mru_nav_index_ = -1;
        }
        edit_box_->SetPredictionSuffix(L"");
        suppress_text_changed_ = false;
    }

    UpdateControlsState();

    is_applying_geometry_ = true;
    SetBounds(bounds_px, SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOCOPYBITS);
    SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    is_applying_geometry_ = false;

    if (surface_.IsSuspended() ||
        surface_.GetSizePx() != bounds_px.Size() ||
        surface_.GetDpi() != target_dpi) {
        if (!surface_.Resize(bounds_px.Width(), bounds_px.Height(), target_dpi)) {
            return;
        }
    }
    widget_host_.SetDpi(target_dpi);
    widget_host_.UpdateLayout(surface_.GetSizeDip());

    RefreshThemeAndMaterial();

    struct ScopedOpeningGuard {
        bool& flag;
        explicit ScopedOpeningGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedOpeningGuard() noexcept { flag = false; }
    } opening_guard(is_opening_);

    last_open_tick_ms_ = ::GetTickCount64();
    outside_mouse_was_down_ =
        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
    is_flyout_visible_ = true;
    Show(SW_SHOW);
    (void)ForceActivateWindow();
    if (edit_box_) {
        edit_box_->RequestFocus();
        edit_box_->SelectAll();
    }

    surface_.Invalidate();
    widget_host_.RenderToSurface();
    ArmModifierPollTimer();

    if (visibility_changed_cb_) {
        visibility_changed_cb_(true, active_monitor_);
    }
}

void RunDialogWindow::HideFlyout(
    bool notify_bus,
    bool preserve_foreground_for_launch,
    bool hide_without_activate,
    bool restore_previous_focus) {
    DisarmModifierPollTimer();
    ++autocomplete_seq_;

    if (!is_flyout_visible_) {
        TrimResources();
        return;
    }

    const bool owned_foreground = IsValid() && (::GetForegroundWindow() == GetHwnd());

    ++lifecycle_seq_;
    pending_teardown_seq_ = 0;
    is_flyout_visible_ = false;
    is_dragging_window_ = false;
    user_dragged_position_ = false;
    outside_mouse_was_down_ = false;
    history_expanded_ = false;
    admin_mod_active_ = false;

    widget_host_.SuspendAnimationTimer();
    widget_host_.GetAnimations().CancelAll(false);
    if (edit_box_) {
        edit_box_->CancelActiveImeComposition();
        edit_box_->SetPredictionSuffix(L"");
    }
    widget_host_.SetFocusedWidget(nullptr);
    if (root_widget_) {
        root_widget_->ResetInteractionState();
    }

    if (IsValid()) {
        if (preserve_foreground_for_launch && owned_foreground) {
            const HWND shell_wnd = ::GetShellWindow();
            if (shell_wnd != nullptr && shell_wnd != GetHwnd() &&
                ::IsWindow(shell_wnd) != FALSE && ::IsWindowVisible(shell_wnd) != FALSE) {
                DWORD shell_pid = 0;
                (void)::GetWindowThreadProcessId(shell_wnd, &shell_pid);
                if (shell_pid == ::GetCurrentProcessId()) {
                    (void)::SetForegroundWindow(shell_wnd);
                }
            }
        }
        if (hide_without_activate) {
            HideNoActivate();
        } else {
            Hide();
        }
        if (preserve_foreground_for_launch) {
            (void)::AllowSetForegroundWindow(ASFW_ANY);
        }
    }

    const HWND prev_fg = previous_foreground_hwnd_;
    previous_foreground_hwnd_ = nullptr;
    if (restore_previous_focus && !hide_without_activate && !preserve_foreground_for_launch &&
        owned_foreground && prev_fg != nullptr && prev_fg != GetHwnd() &&
        ::IsWindow(prev_fg) != FALSE && ::IsWindowVisible(prev_fg) != FALSE &&
        !::IsIconic(prev_fg)) {
        (void)::SetForegroundWindow(prev_fg);
    }
    TrimResources();

    if (notify_bus && visibility_changed_cb_) {
        visibility_changed_cb_(false, active_monitor_);
    }
}

void RunDialogWindow::ToggleFlyout(
    HMONITOR target_monitor,
    const RECT& /*anchor_btn_rect*/,
    bool from_keyboard) {
    if (!is_flyout_visible_) {
        ShowFlyout(target_monitor, from_keyboard);
        return;
    }

    if (browse_modal_open_) {
        (void)ForceActivateWindow();
        return;
    }

    if (::GetForegroundWindow() != GetHwnd()) {
        if (target_monitor != nullptr && target_monitor != active_monitor_) {
            user_dragged_position_ = false;
            active_monitor_ = ResolveTargetMonitor(target_monitor);
            ApplyWindowGeometryForCurrentState();
        }
        SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        (void)ForceActivateWindow();
        if (edit_box_) {
            edit_box_->RequestFocus();
            edit_box_->SelectAll();
        }
        SyncAdminModifierState();
        ArmModifierPollTimer();
        surface_.Invalidate();
        widget_host_.RenderToSurface();
        if (visibility_changed_cb_) {
            visibility_changed_cb_(true, active_monitor_);
        }
        return;
    }

    HideFlyout(true, false, false, true);
}

void RunDialogWindow::RefreshThemeAndMaterial() {
    if (ctx_.configCenter != nullptr) {
        const int32_t cfg_toast_ms = ctx_.configCenter->GetConfig().flyouts.osd_toast_timeout_ms;
        if (cfg_toast_ms >= 500) {
            toast_timeout_ms_ = static_cast<uint32_t>(cfg_toast_ms);
        }
    }

    if (!IsValid()) {
        return;
    }

    if (ctx_.themeManager != nullptr) {
        const ResolvedTheme theme = ctx_.themeManager->GetResolvedTheme();
        corner_radius_dip_ = std::clamp(theme.corner_radius_dip, 0.0f, 24.0f);
        backdrop_active_ = ctx_.themeManager->ApplyWindowMaterial(GetHwnd(), core::ShellSurfaceKind::Flyout, true);
    } else {
        (void)SetCornerPreference(WindowCornerMode::Round);
    }

    UpdateLocalizedStrings();
    UpdateControlsState();

    if (root_widget_) {
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

void RunDialogWindow::OnDeviceLostRecovered() {
    if (surface_.IsValid()) {
        surface_.RecreateSurfaceResources();
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void RunDialogWindow::RepositionOnActiveMonitor() {
    if (!is_flyout_visible_ || !IsValid() || is_dragging_window_) {
        return;
    }

    if (user_dragged_position_) {
        const RectI cur_bounds = GetWindowBounds();
        const RECT win_rc = ToWin32Rect(cur_bounds);
        const HMONITOR drag_mon = ::MonitorFromRect(&win_rc, MONITOR_DEFAULTTONULL);
        if (drag_mon != nullptr) {
            uint32_t mon_dpi = GetDpiForMonitorSafe(drag_mon);
            if (ctx_.workAreaMgr != nullptr) {
                if (const MonitorInfo* mon = ctx_.workAreaMgr->FindMonitor(drag_mon)) {
                    mon_dpi = mon->dpi;
                }
            }
            if (mon_dpi == GetDpi()) {
                active_monitor_ = drag_mon;
                ApplyWindowGeometryForCurrentState();
                return;
            }
        }
        user_dragged_position_ = false;
    }

    active_monitor_ = ResolveTargetMonitor(active_monitor_);
    ApplyWindowGeometryForCurrentState();
}

void RunDialogWindow::TrimResources() {
    if (!is_flyout_visible_ && !is_opening_ && !browse_modal_open_) {
        DisarmModifierPollTimer();
        widget_host_.SuspendAnimationTimer();
        if (edit_box_) {
            suppress_text_changed_ = true;
            edit_box_->SetText(L"", false);
            edit_box_->SetPredictionSuffix(L"");
            suppress_text_changed_ = false;
        }
        mru_items_.clear();
        mru_items_.shrink_to_fit();
        mru_nav_index_ = -1;
        if (root_widget_) {
            root_widget_->ResetInteractionState();
        }
        if (!in_paint_) {
            surface_.SuspendSurfaceResources();
        }

        if ((IsValid() || root_widget_ != nullptr || surface_.IsValid()) &&
            ctx_.eventBus != nullptr && alive_token_) {
            if (lifecycle_seq_ == 0) {
                ++lifecycle_seq_;
            }
            if (pending_teardown_seq_ != lifecycle_seq_) {
                const uint64_t expected_seq = lifecycle_seq_;
                pending_teardown_seq_ = expected_seq;
                ctx_.eventBus->PostCallbackToMainThread(
                    [this, alive = alive_token_, expected_seq]() noexcept {
                        if (alive && alive->alive.load(std::memory_order_acquire) &&
                            expected_seq == lifecycle_seq_) {
                            ReleaseIdleWindowAndWidgets();
                        }
                    });
            }
        }
    }
}

// ============================================================================
// Registry RunMRU Read / Write / Single-Entry Deletion
// ============================================================================

void RunDialogWindow::LoadMruFromRegistry() {
    mru_items_.clear();

    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            kRunMruRegistrySubKey,
            0,
            KEY_QUERY_VALUE,
            &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return;
    }

    const std::vector<MruRegRecord> records = ReadMruRecordsFromKey(hkey);
    ::RegCloseKey(hkey);

    mru_items_.reserve(records.size());
    for (const MruRegRecord& rec : records) {
        bool duplicate = false;
        for (const std::wstring& existing : mru_items_) {
            if (EqualsOrdinalIgnoreCase(existing, rec.command)) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            mru_items_.push_back(rec.command);
        }
    }
}

void RunDialogWindow::RecordMruEntry(std::wstring_view raw_trimmed_command) {
    const std::wstring_view cmd = TrimWideWhitespace(raw_trimmed_command);
    if (cmd.empty() || cmd.size() > kMaxRunCommandChars || HasControlChars(cmd)) {
        return;
    }

    HKEY hkey = nullptr;
    if (::RegCreateKeyExW(
            HKEY_CURRENT_USER,
            kRunMruRegistrySubKey,
            0,
            nullptr,
            REG_OPTION_NON_VOLATILE,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            nullptr,
            &hkey,
            nullptr) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return;
    }

    std::vector<MruRegRecord> records = ReadMruRecordsFromKey(hkey);

    wchar_t chosen_letter = L'\0';
    for (auto it = records.begin(); it != records.end();) {
        if (EqualsOrdinalIgnoreCase(it->command, cmd)) {
            if (chosen_letter == L'\0') {
                chosen_letter = it->letter;
            } else {
                const wchar_t dup_name[2] = {it->letter, L'\0'};
                (void)::RegDeleteValueW(hkey, dup_name);
            }
            it = records.erase(it);
        } else {
            ++it;
        }
    }

    if (chosen_letter == L'\0') {
        uint32_t used_mask = 0;
        for (const MruRegRecord& r : records) {
            if (r.letter >= L'a' && r.letter <= L'z') {
                used_mask |= (1u << static_cast<uint32_t>(r.letter - L'a'));
            }
        }
        for (uint32_t idx = 0; idx < kMaxMruItems; ++idx) {
            if ((used_mask & (1u << idx)) == 0) {
                chosen_letter = static_cast<wchar_t>(L'a' + idx);
                break;
            }
        }
        if (chosen_letter == L'\0' && !records.empty()) {
            chosen_letter = records.back().letter;
            records.pop_back();
        }
        if (chosen_letter == L'\0') {
            chosen_letter = L'a';
        }
    }

    std::wstring reg_payload(cmd);
    reg_payload += L"\\1";
    const wchar_t val_name[2] = {chosen_letter, L'\0'};
    (void)WriteRegSzValue(hkey, val_name, reg_payload);

    std::wstring new_order;
    new_order.reserve(records.size() + 1);
    new_order.push_back(chosen_letter);
    for (const MruRegRecord& r : records) {
        if (r.letter != chosen_letter && new_order.size() < kMaxMruItems) {
            new_order.push_back(r.letter);
        }
    }
    (void)WriteRegSzValue(hkey, L"MRUList", new_order);
    ::RegCloseKey(hkey);

    if (is_flyout_visible_) {
        LoadMruFromRegistry();
        UpdateControlsState();
    }
}

void RunDialogWindow::DeleteMruEntry(size_t index) {
    if (index >= mru_items_.size()) {
        return;
    }

    const std::wstring target_cmd = mru_items_[index];

    HKEY hkey = nullptr;
    if (::RegOpenKeyExW(
            HKEY_CURRENT_USER,
            kRunMruRegistrySubKey,
            0,
            KEY_QUERY_VALUE | KEY_SET_VALUE,
            &hkey) == ERROR_SUCCESS &&
        hkey != nullptr) {
        const std::vector<MruRegRecord> records = ReadMruRecordsFromKey(hkey);
        std::wstring kept_order;
        kept_order.reserve(records.size());

        for (const MruRegRecord& r : records) {
            if (EqualsOrdinalIgnoreCase(r.command, target_cmd)) {
                const wchar_t val_name[2] = {r.letter, L'\0'};
                (void)::RegDeleteValueW(hkey, val_name);
            } else {
                kept_order.push_back(r.letter);
            }
        }
        (void)WriteRegSzValue(hkey, L"MRUList", kept_order);
        ::RegCloseKey(hkey);
    }

    mru_items_.erase(mru_items_.begin() + static_cast<std::ptrdiff_t>(index));
    if (mru_nav_index_ == static_cast<int32_t>(index)) {
        mru_nav_index_ = -1;
    } else if (mru_nav_index_ > static_cast<int32_t>(index)) {
        --mru_nav_index_;
    }

    if (mru_items_.empty()) {
        SetHistoryExpanded(false);
    } else {
        UpdateControlsState();
        ApplyWindowGeometryForCurrentState();
    }

    if (edit_box_) {
        edit_box_->RequestFocus();
    }
}

void RunDialogWindow::NavigateMruByArrow(int32_t delta) {
    if (mru_items_.empty() || !edit_box_ || delta == 0) {
        return;
    }

    int32_t next_idx = mru_nav_index_;
    if (next_idx < 0) {
        next_idx = 0;
    } else {
        next_idx = std::clamp(
            next_idx + delta,
            0,
            static_cast<int32_t>(mru_items_.size()) - 1);
    }

    mru_nav_index_ = next_idx;
    ++autocomplete_seq_;

    suppress_text_changed_ = true;
    edit_box_->CancelActiveImeComposition();
    edit_box_->SetText(mru_items_[static_cast<size_t>(next_idx)], false);
    edit_box_->SelectAll();
    edit_box_->SetPredictionSuffix(L"");
    suppress_text_changed_ = false;

    UpdateControlsState();
    if (root_widget_) {
        if (history_expanded_) {
            root_widget_->ScrollRowIntoView(static_cast<size_t>(next_idx));
        }
        root_widget_->Invalidate();
    }
    if (is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
}

void RunDialogWindow::SelectHistoryItem(size_t index) {
    if (index >= mru_items_.size() || !edit_box_) {
        return;
    }

    const std::wstring chosen = mru_items_[index];
    mru_nav_index_ = static_cast<int32_t>(index);
    ++autocomplete_seq_;

    suppress_text_changed_ = true;
    edit_box_->CancelActiveImeComposition();
    edit_box_->SetText(chosen, false);
    edit_box_->SelectAll();
    edit_box_->SetPredictionSuffix(L"");
    suppress_text_changed_ = false;

    SetHistoryExpanded(false);
    UpdateControlsState();
    edit_box_->RequestFocus();
    edit_box_->SelectAll();

    if (is_flyout_visible_ && surface_.IsValid()) {
        surface_.Invalidate();
        widget_host_.RenderToSurface();
    }
}

// ============================================================================
// Lightweight Non-Intrusive Inline Autocomplete Prediction
// ============================================================================

void RunDialogWindow::UpdateAutocompletePrediction(const std::wstring& text) {
    const uint64_t seq = ++autocomplete_seq_;
    if (!edit_box_) {
        return;
    }

    if (text.empty() || edit_box_->HasSelection() || edit_box_->GetCaretIndex() != text.size()) {
        edit_box_->SetPredictionSuffix(L"");
        return;
    }

    // 1. Priority 1: RunMRU history case-insensitive prefix match
    for (const std::wstring& item : mru_items_) {
        if (item.size() > text.size() && StartsWithOrdinalIgnoreCase(item, text)) {
            edit_box_->SetPredictionSuffix(item.substr(text.size()));
            return;
        }
    }

    // 2. Priority 2: Built-in high-frequency shell: namespace prefix match
    if (StartsWithOrdinalIgnoreCase(text, L"shell:")) {
        for (std::wstring_view cand : kBuiltinShellCommands) {
            if (cand.size() > text.size() && StartsWithOrdinalIgnoreCase(cand, text)) {
                edit_box_->SetPredictionSuffix(std::wstring(cand.substr(text.size())));
                return;
            }
        }
        edit_box_->SetPredictionSuffix(L"");
        return;
    }

    // 3. Priority 3: Async MTA filesystem prefix match for unquoted local paths
    edit_box_->SetPredictionSuffix(L"");

    if (text.find(L'"') != std::wstring::npos ||
        text.starts_with(L"\\\\") ||
        text.starts_with(L"//")) {
        return;
    }

    const size_t sep_pos = text.find_last_of(L"\\/");
    if (sep_pos == std::wstring::npos || sep_pos + 1 >= text.size()) {
        return;
    }

    const std::wstring raw_dir = text.substr(0, sep_pos + 1);
    const std::wstring prefix = text.substr(sep_pos + 1);
    if (prefix.empty() || prefix == L"." || prefix == L".." ||
        prefix.find_first_of(L"*?<>|:") != std::wstring::npos) {
        return;
    }

    if (ctx_.threadPool == nullptr || !ctx_.threadPool->IsRunning() || ctx_.eventBus == nullptr) {
        return;
    }

    ctx_.threadPool->SubmitMta([this,
                                alive = alive_token_,
                                bus = ctx_.eventBus,
                                seq,
                                typed_text = text,
                                raw_dir,
                                prefix]() {
        if (!alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::wstring expanded_dir = NormalizeBackslashes(os::ProcessLauncher::ExpandEnvStrings(raw_dir));
        if (expanded_dir.empty() || expanded_dir.starts_with(L"\\\\")) {
            return;
        }
        if (expanded_dir.back() != L'\\') {
            expanded_dir.push_back(L'\\');
        }

        const std::wstring pattern = expanded_dir + prefix + L"*";
        WIN32_FIND_DATAW ffd{};
        const HANDLE hfind = ::FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &ffd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hfind == INVALID_HANDLE_VALUE) {
            return;
        }

        std::wstring best_match;
        int best_rank = 99;
        size_t scanned = 0;

        do {
            if (++scanned > 256) {
                break;
            }
            const std::wstring_view name(ffd.cFileName);
            if (name == L"." || name == L".." || name.size() <= prefix.size()) {
                continue;
            }
            if ((ffd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
                continue;
            }
            if (!StartsWithOrdinalIgnoreCase(name, prefix)) {
                continue;
            }

            const bool is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool is_runnable = !is_dir && IsRunnableAutocompleteExtension(name);
            if (!is_dir && !is_runnable) {
                continue;
            }

            const int rank = is_dir ? 0 : 1;
            if (rank < best_rank ||
                (rank == best_rank &&
                 ::CompareStringOrdinal(
                     name.data(),
                     static_cast<int>(name.size()),
                     best_match.data(),
                     static_cast<int>(best_match.size()),
                     TRUE) == CSTR_LESS_THAN)) {
                best_rank = rank;
                best_match.assign(name);
            }
        } while (::FindNextFileW(hfind, &ffd) != FALSE);

        ::FindClose(hfind);

        if (best_match.size() <= prefix.size()) {
            return;
        }

        std::wstring suffix = best_match.substr(prefix.size());
        bus->PostCallbackToMainThread(
            [this, alive, seq, typed_text, suffix = std::move(suffix)]() mutable {
                if (!alive->alive.load(std::memory_order_acquire) ||
                    !is_flyout_visible_ ||
                    seq != autocomplete_seq_ ||
                    !edit_box_) {
                    return;
                }
                if (edit_box_->GetText() == typed_text &&
                    !edit_box_->HasSelection() &&
                    edit_box_->GetCaretIndex() == typed_text.size()) {
                    edit_box_->SetPredictionSuffix(std::move(suffix));
                    if (surface_.HasDirtyRegion()) {
                        widget_host_.RenderToSurface();
                    }
                }
            });
    });
}

bool RunDialogWindow::AcceptPredictionSuffixIfPresent() {
    if (!edit_box_ || !edit_box_->IsFocused()) {
        return false;
    }
    const std::wstring suffix = edit_box_->GetPredictionSuffix();
    if (suffix.empty()) {
        return false;
    }
    edit_box_->SetPredictionSuffix(L"");
    const size_t end_pos = edit_box_->GetText().size();
    edit_box_->SetSelection(end_pos, end_pos);
    edit_box_->ReplaceSelection(suffix, true);
    if (is_flyout_visible_ && surface_.HasDirtyRegion()) {
        widget_host_.RenderToSurface();
    }
    return true;
}

// ============================================================================
// Command Parsing, Explorer-Free Interception & Launch Routing
// ============================================================================

void RunDialogWindow::NavigateInLiteShell(
    std::wstring_view raw_cmd,
    std::wstring folder_or_virtual_path) {
    const HMONITOR launch_mon = active_monitor_;
    const std::wstring cmd_copy(raw_cmd);
    HideFlyout(true, true);
    RecordMruEntry(cmd_copy);

    if (ctx_.eventBus != nullptr) {
        events::RequestNavigateAndSelectEvent nav{};
        nav.folderOrVirtualPath = std::move(folder_or_virtual_path);
        nav.openInNewTab = true;
        nav.preferredMonitor = launch_mon;
        ctx_.eventBus->Publish(nav);
    }
}

void RunDialogWindow::ExecuteCurrentInput(bool run_as_admin) {
    if (!edit_box_) {
        return;
    }

    const std::wstring_view trimmed_input = TrimWideWhitespace(edit_box_->GetText());
    if (trimmed_input.empty() || HasControlChars(trimmed_input)) {
        return;
    }

    const std::wstring raw_cmd(trimmed_input);
    std::wstring user_home = std::wstring(TrimWideWhitespace(
        os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%")));
    if (user_home.empty()) {
        user_home = L"C:\\";
    }

    const std::wstring expanded = std::wstring(TrimWideWhitespace(
        os::ProcessLauncher::ExpandEnvStrings(raw_cmd)));
    if (expanded.empty()) {
        return;
    }
    const std::wstring unquoted = UnquoteSingleToken(expanded);
    const std::wstring sys_drive_root = ResolveSystemDriveRoot(user_home);

    // ------------------------------------------------------------------------
    // Rule A: Special Relative Paths (".", "..", "\", "/")
    // ------------------------------------------------------------------------
    if (unquoted == L".") {
        NavigateInLiteShell(raw_cmd, user_home);
        return;
    }
    if (unquoted == L"..") {
        std::wstring parent_dir = std::filesystem::path(user_home).parent_path().wstring();
        NavigateInLiteShell(raw_cmd, parent_dir.empty() ? user_home : std::move(parent_dir));
        return;
    }
    if (unquoted == L"\\" || unquoted == L"/") {
        NavigateInLiteShell(raw_cmd, sys_drive_root);
        return;
    }

    // ------------------------------------------------------------------------
    // Rule B: Explicit "explorer" / "explorer.exe" Commands (Never launch OS Explorer!)
    // ------------------------------------------------------------------------
    const SplitCommandParts raw_split = SplitFirstTokenAndRest(raw_cmd);
    const std::wstring first_expanded =
        os::ProcessLauncher::ExpandEnvStrings(raw_split.first_token);
    if (IsExplorerExecutableToken(raw_split.first_token, first_expanded)) {
        if (raw_split.rest_args.empty()) {
            NavigateInLiteShell(raw_cmd, {});
            return;
        }

        std::wstring rest_expanded = std::wstring(TrimWideWhitespace(
            os::ProcessLauncher::ExpandEnvStrings(raw_split.rest_args)));
        const std::wstring rest_unquoted = UnquoteSingleToken(rest_expanded);

        if (shell_view::IsControlPanelVirtualPath(rest_unquoted)) {
            const HMONITOR launch_mon = active_monitor_;
            HideFlyout(true, true);
            os::LaunchRequest cp_req{};
            cp_req.target = rest_unquoted;
            cp_req.working_dir = user_home;
            cp_req.run_as_admin = run_as_admin;
            cp_req.target_monitor = launch_mon;
            os::ProcessLauncher::LaunchAsync(
                std::move(cp_req),
                [this, alive = alive_token_, bus = ctx_.eventBus, raw_cmd, rest_unquoted](
                    const Result<os::LaunchOutcome>& res) {
                    if (bus == nullptr || !alive || !alive->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    bus->PostCallbackToMainThread([this, alive, res, raw_cmd, rest_unquoted]() {
                        if (alive->alive.load(std::memory_order_acquire)) {
                            OnLaunchCompleted(res, raw_cmd, rest_unquoted);
                        }
                    });
                });
            return;
        }

        if (rest_unquoted == L".") {
            rest_expanded = user_home;
        } else if (rest_unquoted == L"..") {
            std::wstring p = std::filesystem::path(user_home).parent_path().wstring();
            rest_expanded = p.empty() ? user_home : std::move(p);
        } else if (rest_unquoted == L"\\" || rest_unquoted == L"/") {
            rest_expanded = sys_drive_root;
        } else if (rest_unquoted.size() == 2 && IsAsciiAlpha(rest_unquoted[0]) && rest_unquoted[1] == L':') {
            rest_expanded = rest_unquoted + L"\\";
        } else if (StartsWithOrdinalIgnoreCase(rest_unquoted, L"shell:") &&
                   !EqualsOrdinalIgnoreCase(rest_unquoted, shell_view::kVirtualPathDesktop) &&
                   !EqualsOrdinalIgnoreCase(rest_unquoted, shell_view::kVirtualPathThisPc) &&
                   !EqualsOrdinalIgnoreCase(rest_unquoted, L"shell:ThisPCDesktopFolder") &&
                   !EqualsOrdinalIgnoreCase(rest_unquoted, shell_view::kVirtualPathRecycleBin)) {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(::SHParseDisplayName(rest_unquoted.c_str(), nullptr, &pidl, 0, nullptr)) &&
                pidl != nullptr) {
                PWSTR psz_fs = nullptr;
                if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &psz_fs)) &&
                    psz_fs != nullptr) {
                    const DWORD attr = ::GetFileAttributesW(psz_fs);
                    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        rest_expanded.assign(psz_fs);
                    }
                    ::CoTaskMemFree(psz_fs);
                }
                ::CoTaskMemFree(pidl);
            }
        }

        NavigateInLiteShell(raw_cmd, std::move(rest_expanded));
        return;
    }

    // ------------------------------------------------------------------------
    // Rule C: "shell:" & "::{CLSID}" Virtual Namespaces
    // ------------------------------------------------------------------------
    if (StartsWithOrdinalIgnoreCase(unquoted, L"shell:") ||
        StartsWithOrdinalIgnoreCase(unquoted, L"::{")) {
        const bool pass_to_launcher =
            StartsWithOrdinalIgnoreCase(unquoted, L"shell:AppsFolder") ||
            shell_view::IsControlPanelVirtualPath(unquoted);

        if (!pass_to_launcher) {
            if (EqualsOrdinalIgnoreCase(unquoted, shell_view::kVirtualPathDesktop)) {
                NavigateInLiteShell(raw_cmd, shell_view::kVirtualPathDesktop);
                return;
            }
            if (EqualsOrdinalIgnoreCase(unquoted, shell_view::kVirtualPathThisPc) ||
                EqualsOrdinalIgnoreCase(unquoted, L"shell:ThisPCDesktopFolder") ||
                EqualsOrdinalIgnoreCase(unquoted, shell_view::kClsidThisPc)) {
                NavigateInLiteShell(raw_cmd, shell_view::kVirtualPathThisPc);
                return;
            }
            if (EqualsOrdinalIgnoreCase(unquoted, shell_view::kVirtualPathRecycleBin) ||
                EqualsOrdinalIgnoreCase(unquoted, shell_view::kClsidRecycleBin)) {
                NavigateInLiteShell(raw_cmd, shell_view::kVirtualPathRecycleBin);
                return;
            }

            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(::SHParseDisplayName(unquoted.c_str(), nullptr, &pidl, 0, nullptr)) &&
                pidl != nullptr) {
                bool is_control_panel = false;
                PWSTR psz_parsing = nullptr;
                if (SUCCEEDED(::SHGetNameFromIDList(
                        pidl, SIGDN_DESKTOPABSOLUTEPARSING, &psz_parsing)) &&
                    psz_parsing != nullptr) {
                    is_control_panel = shell_view::IsControlPanelVirtualPath(psz_parsing);
                    ::CoTaskMemFree(psz_parsing);
                }

                std::wstring resolved_fs_dir;
                if (!is_control_panel) {
                    PWSTR psz_fs = nullptr;
                    if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &psz_fs)) &&
                        psz_fs != nullptr) {
                        const DWORD attr = ::GetFileAttributesW(psz_fs);
                        if (attr != INVALID_FILE_ATTRIBUTES &&
                            (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                            resolved_fs_dir.assign(psz_fs);
                        }
                        ::CoTaskMemFree(psz_fs);
                    }
                }
                ::CoTaskMemFree(pidl);

                if (!resolved_fs_dir.empty()) {
                    NavigateInLiteShell(raw_cmd, std::move(resolved_fs_dir));
                    return;
                }
            }
        }
    }

    // ------------------------------------------------------------------------
    // Rule D: Drive Root ("C:" -> "C:\") & Existing Local/UNC Directories
    // ------------------------------------------------------------------------
    if (unquoted.size() == 2 && IsAsciiAlpha(unquoted[0]) && unquoted[1] == L':') {
        std::wstring drive_root = unquoted + L"\\";
        if (::GetFileAttributesW(drive_root.c_str()) != INVALID_FILE_ATTRIBUTES) {
            NavigateInLiteShell(raw_cmd, std::move(drive_root));
            return;
        }
    } else if (!LooksLikeUriScheme(unquoted)) {
        if (unquoted.find_first_of(L":\\/") != std::wstring::npos) {
            const DWORD attr = ::GetFileAttributesW(unquoted.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                NavigateInLiteShell(raw_cmd, unquoted);
                return;
            }
        } else if (unquoted.find_first_of(L" \t") == std::wstring::npos &&
                   !os::ProcessLauncher::TargetExists(unquoted, os::LaunchTargetKind::Win32App) &&
                   TryResolveBareCommandAlias(unquoted, user_home).empty()) {
            // Bare folder inside %USERPROFILE% (e.g. "Desktop", "Downloads", "Documents")
            const std::wstring home_sub = (std::filesystem::path(user_home) / unquoted).wstring();
            const DWORD sub_attr = ::GetFileAttributesW(home_sub.c_str());
            if (sub_attr != INVALID_FILE_ATTRIBUTES && (sub_attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                NavigateInLiteShell(raw_cmd, home_sub);
                return;
            }
        }
    }

    // ------------------------------------------------------------------------
    // Rule E: Programs / App Paths / .msc / .cpl / Documents / URIs
    // ------------------------------------------------------------------------
    std::wstring target;
    std::wstring args;

    if (!LooksLikeUriScheme(unquoted)) {
        PWSTR psz_exe = nullptr;
        PWSTR psz_params = nullptr;
        const HRESULT eval_hr =
            ::SHEvaluateSystemCommandTemplate(expanded.c_str(), &psz_exe, nullptr, &psz_params);
        if (SUCCEEDED(eval_hr) && psz_exe != nullptr && psz_exe[0] != L'\0') {
            target.assign(TrimWideWhitespace(psz_exe));
            if (psz_params != nullptr) {
                args.assign(TrimWideWhitespace(psz_params));
            }
        }
        if (psz_exe != nullptr) {
            ::CoTaskMemFree(psz_exe);
        }
        if (psz_params != nullptr) {
            ::CoTaskMemFree(psz_params);
        }
    }

    if (target.empty()) {
        if (expanded.front() == L'"') {
            const SplitCommandParts q_parts = SplitFirstTokenAndRest(expanded);
            target = q_parts.first_token;
            args = q_parts.rest_args;
        } else {
            const DWORD full_attr = ::GetFileAttributesW(expanded.c_str());
            const bool whole_is_file =
                (full_attr != INVALID_FILE_ATTRIBUTES && (full_attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
            if (whole_is_file || LooksLikeUriScheme(expanded)) {
                target = expanded;
            } else {
                const SplitCommandParts u_parts = SplitFirstTokenAndRest(expanded);
                target = u_parts.first_token;
                args = u_parts.rest_args;
            }
        }
    }

    if (target.empty()) {
        return;
    }

    // Extra defense-in-depth: if template evaluation resolved explorer.exe, keep inside LiteShell
    if (IsExplorerExecutableToken(target, target)) {
        NavigateInLiteShell(raw_cmd, args);
        return;
    }

    const std::wstring display_target = target;
    if (std::wstring alias_path = TryResolveBareCommandAlias(target, user_home);
        !alias_path.empty()) {
        target = std::move(alias_path);
    }

    // Hide & reclaim surface/GPU resources immediately on Enter/OK
    const HMONITOR launch_mon = active_monitor_;
    HideFlyout(true, true);

    os::LaunchRequest req{};
    req.target = std::move(target);
    req.arguments = std::move(args);
    req.working_dir = user_home;
    req.run_as_admin = run_as_admin;
    req.target_monitor = launch_mon;

    os::ProcessLauncher::LaunchAsync(
        std::move(req),
        [this, alive = alive_token_, bus = ctx_.eventBus, raw_cmd, display_target](
            const Result<os::LaunchOutcome>& res) {
            if (bus == nullptr || !alive || !alive->alive.load(std::memory_order_acquire)) {
                return;
            }
            bus->PostCallbackToMainThread([this, alive, res, raw_cmd, display_target]() {
                if (alive->alive.load(std::memory_order_acquire)) {
                    OnLaunchCompleted(res, raw_cmd, display_target);
                }
            });
        });
}

void RunDialogWindow::OnLaunchCompleted(
    const Result<os::LaunchOutcome>& res,
    const std::wstring& raw_cmd,
    const std::wstring& display_target) {
    if (res.IsOk()) {
        RecordMruEntry(raw_cmd);
        return;
    }

    if (res.Code() == ErrorCode::Cancelled) {
        return;
    }

    if (ctx_.eventBus != nullptr) {
        events::ShowMiniOsdEvent osd{};
        osd.kind = events::MiniOsdKind::ToastError;
        osd.messageText = FormatSinglePlaceholder(
            Tr(StringId::RunDialogLaunchNotFoundFmt),
            display_target);
        osd.durationMs = toast_timeout_ms_;
        ctx_.eventBus->Publish(osd);
    }
}

// ============================================================================
// STA Modal File Browser ("Browse..." -> CLSID_FileOpenDialog)
// ============================================================================

void RunDialogWindow::OnBrowseClicked() {
    if (browse_modal_open_ ||
        ctx_.threadPool == nullptr ||
        !ctx_.threadPool->IsRunning() ||
        ctx_.eventBus == nullptr) {
        return;
    }

    if (history_expanded_) {
        SetHistoryExpanded(false);
    }

    browse_modal_open_ = true;

    std::wstring initial_dir;
    bool explicit_input_dir = false;
    if (edit_box_) {
        const std::wstring unq = UnquoteSingleToken(
            os::ProcessLauncher::ExpandEnvStrings(edit_box_->GetText()));
        if (!unq.empty() && !unq.starts_with(L"\\\\") && !LooksLikeUriScheme(unq)) {
            const DWORD attr = ::GetFileAttributesW(unq.c_str());
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                initial_dir = unq;
                explicit_input_dir = true;
            } else {
                const std::wstring parent = std::filesystem::path(unq).parent_path().wstring();
                if (!parent.empty()) {
                    const DWORD p_attr = ::GetFileAttributesW(parent.c_str());
                    if (p_attr != INVALID_FILE_ATTRIBUTES && (p_attr & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                        initial_dir = parent;
                        explicit_input_dir = true;
                    }
                }
            }
        }
    }
    if (initial_dir.empty()) {
        initial_dir = os::ProcessLauncher::ExpandEnvStrings(L"%ProgramFiles%");
    }

    const HWND owner_hwnd = GetHwnd();
    std::wstring prog_label(Tr(StringId::RunDialogBrowseFilterPrograms));
    std::wstring all_label(Tr(StringId::RunDialogBrowseFilterAll));

    ctx_.threadPool->SubmitSta([this,
                                alive = alive_token_,
                                bus = ctx_.eventBus,
                                owner_hwnd,
                                initial_dir = std::move(initial_dir),
                                explicit_input_dir,
                                prog_label = std::move(prog_label),
                                all_label = std::move(all_label)]() {
        if (!alive || !alive->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::optional<std::wstring> selected_file;
        Microsoft::WRL::ComPtr<IFileOpenDialog> dlg;
        if (SUCCEEDED(::CoCreateInstance(
                CLSID_FileOpenDialog,
                nullptr,
                CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(&dlg))) &&
            dlg != nullptr) {
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts))) {
                (void)dlg->SetOptions(
                    opts | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST);
            }

            const COMDLG_FILTERSPEC filters[2] = {
                {prog_label.c_str(), L"*.exe;*.pif;*.com;*.bat;*.cmd;*.msc;*.cpl;*.lnk"},
                {all_label.c_str(), L"*.*"},
            };
            (void)dlg->SetFileTypes(2, filters);
            (void)dlg->SetFileTypeIndex(1);

            if (!initial_dir.empty()) {
                Microsoft::WRL::ComPtr<IShellItem> folder_item;
                if (SUCCEEDED(::SHCreateItemFromParsingName(
                        initial_dir.c_str(), nullptr, IID_PPV_ARGS(&folder_item))) &&
                    folder_item != nullptr) {
                    if (explicit_input_dir) {
                        (void)dlg->SetFolder(folder_item.Get());
                    } else {
                        (void)dlg->SetDefaultFolder(folder_item.Get());
                    }
                }
            }

            ::AllowSetForegroundWindow(ASFW_ANY);
            const HWND modal_parent =
                (owner_hwnd != nullptr && ::IsWindow(owner_hwnd) != FALSE) ? owner_hwnd : nullptr;
            if (SUCCEEDED(dlg->Show(modal_parent))) {
                Microsoft::WRL::ComPtr<IShellItem> result_item;
                if (SUCCEEDED(dlg->GetResult(&result_item)) && result_item != nullptr) {
                    PWSTR psz_path = nullptr;
                    if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &psz_path)) &&
                        psz_path != nullptr) {
                        selected_file.emplace(psz_path);
                        ::CoTaskMemFree(psz_path);
                    }
                }
            }
        }

        bus->PostCallbackToMainThread(
            [this, alive, selected_file = std::move(selected_file)]() mutable {
                if (!alive->alive.load(std::memory_order_acquire)) {
                    return;
                }
                browse_modal_open_ = false;
                if (!is_flyout_visible_ || !IsValid()) {
                    TrimResources();
                    return;
                }

                if (selected_file.has_value() && !selected_file->empty() && edit_box_) {
                    std::wstring formatted = *selected_file;
                    if (formatted.find(L' ') != std::wstring::npos) {
                        formatted = L"\"" + formatted + L"\"";
                    }
                    ++autocomplete_seq_;
                    mru_nav_index_ = -1;
                    suppress_text_changed_ = true;
                    edit_box_->CancelActiveImeComposition();
                    edit_box_->SetText(std::move(formatted), false);
                    edit_box_->SelectAll();
                    edit_box_->SetPredictionSuffix(L"");
                    suppress_text_changed_ = false;
                    UpdateControlsState();
                }

                last_open_tick_ms_ = ::GetTickCount64();
                outside_mouse_was_down_ = false;
                SetZOrder(HWND_TOPMOST, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                (void)ForceActivateWindow();
                if (edit_box_) {
                    edit_box_->RequestFocus();
                }
                ArmModifierPollTimer();
                surface_.Invalidate();
                widget_host_.RenderToSurface();
            });
    });
}

// ============================================================================
// Win32 Message Handling & DPI / Paint Overrides
// ============================================================================

std::optional<LRESULT> RunDialogWindow::HandleMessage(
    UINT msg,
    WPARAM wparam,
    LPARAM lparam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (is_flyout_visible_ && !browse_modal_open_ &&
                widget_host_.GetCapturedWidget() == nullptr && IsValid()) {
                POINT pt_client{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
                if (::ScreenToClient(GetHwnd(), &pt_client) != FALSE) {
                    const SizeI client_px = GetClientSizePx();
                    const uint32_t hit_dpi = surface_.IsValid() ? surface_.GetDpi() : GetDpi();
                    const int32_t header_px = DipToPhysical(kHeaderHeightDip, hit_dpi);
                    if (pt_client.x >= 0 && pt_client.x < client_px.width &&
                        pt_client.y >= 0 && pt_client.y < header_px) {
                        return HTCAPTION;
                    }
                }
            }
            break;
        }

        case WM_NCLBUTTONDOWN: {
            if (wparam == HTCAPTION) {
                outside_mouse_was_down_ = true;
                if (edit_box_) {
                    edit_box_->CancelActiveImeComposition();
                }
            }
            break;
        }

        case WM_NCLBUTTONDBLCLK:
        case WM_NCRBUTTONDOWN:
        case WM_NCRBUTTONUP: {
            if (wparam == HTCAPTION) {
                return 0;
            }
            break;
        }

        case WM_ENTERSIZEMOVE: {
            is_dragging_window_ = true;
            outside_mouse_was_down_ = true;
            return 0;
        }

        case WM_EXITSIZEMOVE: {
            is_dragging_window_ = false;
            outside_mouse_was_down_ =
                ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
            if (IsValid()) {
                user_dragged_position_ = true;
                target_bounds_px_ = GetWindowBounds();
                active_monitor_ = ::MonitorFromWindow(GetHwnd(), MONITOR_DEFAULTTONEAREST);
                if (is_flyout_visible_ && !browse_modal_open_ &&
                    ::GetForegroundWindow() != GetHwnd()) {
                    HideFlyout(true);
                } else if (is_flyout_visible_) {
                    SyncAdminModifierState();
                }
            }
            return 0;
        }

        case WM_ACTIVATE: {
            if (LOWORD(wparam) == WA_INACTIVE) {
                if (is_opening_ || browse_modal_open_ || is_dragging_window_) {
                    return 0;
                }
                if (is_flyout_visible_) {
                    const uint64_t now_ms = ::GetTickCount64();
                    const bool in_open_grace =
                        (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                         (now_ms - last_open_tick_ms_) < 160ULL);
                    const bool any_btn_down =
                        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                    POINT pt{};
                    ::GetCursorPos(&pt);
                    const bool in_self = GetWindowBounds().Contains(PointI{pt.x, pt.y});
                    if (in_open_grace && (!any_btn_down || in_self)) {
                        return 0;
                    }
                    HideFlyout(true, false, true);
                    return 0;
                }
            } else if (is_flyout_visible_) {
                ArmModifierPollTimer();
                SyncAdminModifierState();
                if (LOWORD(wparam) == WA_ACTIVE &&
                    widget_host_.GetFocusedWidget() == nullptr &&
                    edit_box_) {
                    edit_box_->RequestFocus();
                }
                if (surface_.HasDirtyRegion()) {
                    widget_host_.RenderToSurface();
                }
            }
            break;
        }

        case WM_SETFOCUS: {
            if (is_flyout_visible_ && widget_host_.GetFocusedWidget() == nullptr && edit_box_) {
                edit_box_->RequestFocus();
                if (surface_.HasDirtyRegion()) {
                    widget_host_.RenderToSurface();
                }
            }
            break;
        }

        case WM_TIMER: {
            if (wparam == kModifierPollTimerId) {
                if (!is_flyout_visible_ || !IsValid()) {
                    DisarmModifierPollTimer();
                    return 0;
                }
                if (!is_opening_ && !browse_modal_open_ && !is_dragging_window_) {
                    const bool mouse_down =
                        ((::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                        ((::GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
                    const bool new_press_edge = mouse_down && !outside_mouse_was_down_;
                    outside_mouse_was_down_ = mouse_down;

                    if (new_press_edge) {
                        POINT pt{};
                        ::GetCursorPos(&pt);
                        if (!GetWindowBounds().Contains(PointI{pt.x, pt.y})) {
                            HideFlyout(true);
                            return 0;
                        }
                    }

                    const uint64_t now_ms = ::GetTickCount64();
                    if (last_open_tick_ms_ != 0 && now_ms >= last_open_tick_ms_ &&
                        (now_ms - last_open_tick_ms_) >= 250ULL &&
                        ::GetForegroundWindow() != GetHwnd()) {
                        HideFlyout(true);
                        return 0;
                    }
                }
                SyncAdminModifierState();
                return 0;
            }
            break;
        }

        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            SyncAdminModifierState();
            if (!is_flyout_visible_ || wparam == VK_PROCESSKEY) {
                break;
            }

            const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;

            if (wparam == VK_ESCAPE) {
                if (edit_box_) {
                    edit_box_->CancelActiveImeComposition();
                }
                if (history_expanded_) {
                    SetHistoryExpanded(false);
                } else {
                    HideFlyout(true, false, false, true);
                }
                return 0;
            }

            if (wparam == VK_RETURN && !alt) {
                Widget* focused = widget_host_.GetFocusedWidget();
                const bool execute_cmd =
                    (ctrl && shift) ||
                    focused == nullptr ||
                    focused == edit_box_.get() ||
                    focused == ok_btn_.get() ||
                    focused == root_widget_.get();
                if (execute_cmd) {
                    ExecuteCurrentInput(ctrl && shift);
                    return 0;
                }
            }

            if (wparam == VK_UP || wparam == VK_DOWN) {
                if (alt) {
                    if (!mru_items_.empty()) {
                        SetHistoryExpanded(!history_expanded_);
                    }
                    return 0;
                }
                if (!ctrl && !shift) {
                    NavigateMruByArrow(wparam == VK_UP ? -1 : +1);
                    return 0;
                }
            }

            if (wparam == VK_TAB && !ctrl && !shift && !alt) {
                if (AcceptPredictionSuffixIfPresent()) {
                    return 0;
                }
            }
            break;
        }

        case WM_KEYUP:
        case WM_SYSKEYUP: {
            SyncAdminModifierState();
            break;
        }

        case WM_CLOSE: {
            if (!browse_modal_open_) {
                HideFlyout(true);
            }
            return 0;
        }

        default:
            break;
    }

    if (is_flyout_visible_ || msg == WM_TIMER || msg == WM_SHOWWINDOW ||
        msg == WM_WINDOWPOSCHANGED || msg == WM_DESTROY) {
        if (auto ui_res = widget_host_.HandleWin32Message(GetHwnd(), msg, wparam, lparam)) {
            if (is_flyout_visible_ && surface_.HasDirtyRegion()) {
                const bool defer_to_wm_paint =
                    ((msg == WM_MOUSEMOVE) &&
                     ((wparam & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) == 0)) ||
                    (msg == WM_MOUSEWHEEL) ||
                    (msg == WM_MOUSEHWHEEL) ||
                    (msg == WM_TIMER);
                if (!defer_to_wm_paint) {
                    (void)widget_host_.RenderToSurface();
                }
            }
            return ui_res;
        }
    }

    return Win32Window::HandleMessage(msg, wparam, lparam);
}

void RunDialogWindow::OnDpiChanged(uint32_t new_dpi, const RectI& suggested_rect) {
    if (is_applying_geometry_) {
        widget_host_.SetDpi(new_dpi);
        return;
    }
    Win32Window::OnDpiChanged(new_dpi, suggested_rect);
    target_bounds_px_ = suggested_rect;
    if (surface_.IsValid()) {
        surface_.Resize(suggested_rect.Width(), suggested_rect.Height(), new_dpi);
        widget_host_.SetDpi(new_dpi);
        widget_host_.UpdateLayout(surface_.GetSizeDip());
        if (root_widget_) {
            root_widget_->ClampScrollOffset();
            root_widget_->ArrangeControls();
            root_widget_->Invalidate();
        }
        surface_.Invalidate();
        if (is_flyout_visible_) {
            widget_host_.RenderToSurface();
        }
    }
}

void RunDialogWindow::OnPaint() {
    struct ScopedPaintGuard {
        bool& flag;
        explicit ScopedPaintGuard(bool& f) noexcept : flag(f) { flag = true; }
        ~ScopedPaintGuard() noexcept { flag = false; }
    } paint_guard(in_paint_);

    PAINTSTRUCT ps{};
    ::BeginPaint(GetHwnd(), &ps);
    if (is_flyout_visible_ && surface_.IsValid()) {
        widget_host_.RenderToSurface();
    }
    ::EndPaint(GetHwnd(), &ps);
}

} // namespace liteshell::modules
