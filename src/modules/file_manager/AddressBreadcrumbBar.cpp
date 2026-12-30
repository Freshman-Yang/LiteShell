#include "os/pch.h"
#include "modules/file_manager/AddressBreadcrumbBar.h"
#include "shell_view/PortableDeviceManager.h"
#include "modules/file_manager/ExplorerSurfacePalette.h"
#include "modules/file_manager/TabBarController.h"
#include "modules/file_manager/ZipArchiveReader.h"
#include "common/Hash.h"
#include "common/I18n.h"
#include "os/system/FileSystemUtils.h"
#include "os/system/ProcessLauncher.h"
#include "shell_view/CloudSyncRootManager.h"
#include <cwctype>
#include <shlobj.h>

namespace liteshell::modules::file_manager {

namespace {

[[nodiscard]] std::wstring TrimWideWhitespace(std::wstring_view sv) {
    while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n')) {
        sv.remove_suffix(1);
    }
    return std::wstring(sv);
}

[[nodiscard]] std::wstring ToLowerWide(std::wstring_view sv) {
    std::wstring res(sv);
    for (wchar_t& ch : res) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return res;
}

[[nodiscard]] bool ContainsControlChars(std::wstring_view sv) noexcept {
    for (wchar_t ch : sv) {
        if (ch < 0x20 && ch != L'\t') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::wstring ResolvePhysicalWorkingDirectoryForTerminal(std::wstring_view current_path) {
    if (current_path == shell_view::kVirtualPathDesktop) {
        PWSTR desk_ptr = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &desk_ptr)) &&
            desk_ptr != nullptr) {
            std::wstring resolved(desk_ptr);
            ::CoTaskMemFree(desk_ptr);
            if (!resolved.empty()) {
                return resolved;
            }
        }
        return os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%\\Desktop");
    }

    std::wstring work_dir = os::FileSystemUtils::StripExtendedLengthPrefix(current_path);
    if (work_dir.empty() || work_dir.starts_with(L"shell:") || work_dir.starts_with(L"::{") ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(work_dir) ||
        shell_view::IsLinuxWslRootPath(work_dir) ||
        shell_view::IsUncHostRootPath(work_dir)) {
        return os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
    }
    return work_dir;
}

[[nodiscard]] std::wstring EscapeForWindowsTerminalArg(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size() + 4);
    for (const wchar_t ch : raw) {
        if (ch == L';') {
            out += L"\\;";
        } else {
            out.push_back(ch);
        }
    }
    if (out.ends_with(L'\\')) {
        out.push_back(L'.');
    }
    return out;
}

[[nodiscard]] std::wstring QuoteWin32CommandLineArg(
    std::wstring_view raw,
    bool escape_wt_semicolon) {
    std::wstring out;
    out.reserve(raw.size() + 8);
    out.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t ch : raw) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else if (escape_wt_semicolon && ch == L';') {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out += L"\\;";
        } else {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(ch);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

[[nodiscard]] std::wstring CollapseAndCanonicalizeLinuxWslPath(std::wstring_view raw_path) {
    if (shell_view::IsLinuxWslRootPath(raw_path)) {
        return std::wstring(shell_view::kVirtualPathLinux);
    }
    std::wstring path(raw_path);
    for (wchar_t& ch : path) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (path.size() >= 8 &&
        path[0] == L'\\' && path[1] == L'\\' && path[2] == L'?' && path[3] == L'\\' &&
        (path[4] == L'U' || path[4] == L'u') &&
        (path[5] == L'N' || path[5] == L'n') &&
        (path[6] == L'C' || path[6] == L'c') &&
        path[7] == L'\\') {
        path = L"\\\\" + path.substr(8);
    }
    if (!path.starts_with(L"\\\\")) {
        return path;
    }
    const size_t host_end = path.find(L'\\', 2);
    if (host_end == std::wstring::npos) {
        return std::wstring(shell_view::kVirtualPathLinux);
    }

    std::vector<std::wstring> parts;
    size_t pos = host_end + 1;
    while (pos < path.size()) {
        size_t next = path.find(L'\\', pos);
        if (next == std::wstring::npos) {
            next = path.size();
        }
        const std::wstring_view seg(path.data() + pos, next - pos);
        if (!seg.empty() && seg != L".") {
            if (seg == L"..") {
                if (!parts.empty()) {
                    parts.pop_back();
                }
            } else {
                parts.emplace_back(seg);
            }
        }
        pos = next + 1;
    }

    std::wstring out(shell_view::kVirtualPathLinux);
    for (const auto& seg : parts) {
        out.push_back(L'\\');
        out.append(seg);
    }
    return out;
}

[[nodiscard]] bool StartsWithCaseInsensitiveAsciiW(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (str.size() < prefix.size()) {
        return false;
    }
    return EqualsCaseInsensitiveAsciiW(str.substr(0, prefix.size()), prefix);
}

[[nodiscard]] bool StartsWithOrdinalIgnoreCaseW(
    std::wstring_view str,
    std::wstring_view prefix) noexcept {
    if (prefix.empty()) {
        return true;
    }
    if (str.size() < prefix.size()) {
        return false;
    }
    return ::CompareStringOrdinal(
               str.data(),
               static_cast<int>(prefix.size()),
               prefix.data(),
               static_cast<int>(prefix.size()),
               TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool EqualsOrdinalIgnoreCaseW(
    std::wstring_view a,
    std::wstring_view b) noexcept {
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

[[nodiscard]] bool IsSafeLocalDriveForAutocomplete(std::wstring_view path) noexcept {
    if (path.size() < 3 || !std::iswalpha(path[0]) || path[1] != L':' ||
        (path[2] != L'\\' && path[2] != L'/')) {
        return false;
    }
    const wchar_t root[4] = {
        static_cast<wchar_t>(std::towupper(path[0])), L':', L'\\', L'\0'};
    const UINT dtype = ::GetDriveTypeW(root);
    return dtype != DRIVE_UNKNOWN &&
           dtype != DRIVE_NO_ROOT_DIR &&
           dtype != DRIVE_REMOTE;
}

[[nodiscard]] bool IsAutocompleteParentPathSafe(std::wstring_view normalized_parent) {
    if (normalized_parent.empty()) {
        return false;
    }
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(normalized_parent)) {
        return false;
    }
    if (normalized_parent.starts_with(L"\\\\")) {
        std::wstring distro;
        return shell_view::TryParseLinuxWslPath(normalized_parent, &distro, nullptr) &&
               !distro.empty();
    }
    // Local drive check (zero I/O) also covers local ZIP virtual paths (e.g. "C:\a.zip\sub"),
    // whose archive boundary is resolved off the UI thread in EnumerateSubfoldersAsync.
    return IsSafeLocalDriveForAutocomplete(normalized_parent);
}

[[nodiscard]] std::wstring ResolveWslPosixAbsolutePath(
    std::wstring_view wsl_distro_root,
    std::wstring_view posix_bs_path) {
    std::vector<std::wstring> posix_parts;
    size_t p = 1;
    while (p < posix_bs_path.size()) {
        size_t next = posix_bs_path.find(L'\\', p);
        if (next == std::wstring_view::npos) {
            next = posix_bs_path.size();
        }
        const std::wstring_view seg(posix_bs_path.data() + p, next - p);
        if (!seg.empty() && seg != L".") {
            if (seg == L"..") {
                if (!posix_parts.empty()) {
                    posix_parts.pop_back();
                }
            } else {
                posix_parts.emplace_back(seg);
            }
        }
        p = next + 1;
    }
    std::wstring result(wsl_distro_root);
    for (const auto& seg : posix_parts) {
        result.push_back(L'\\');
        result.append(seg);
    }
    return result;
}

constexpr std::wstring_view kAutocompleteEnvVars[] = {
    L"%USERPROFILE%",
    L"%APPDATA%",
    L"%LOCALAPPDATA%",
    L"%TEMP%",
    L"%PROGRAMFILES%",
    L"%PROGRAMFILES(X86)%",
    L"%PROGRAMDATA%",
    L"%SYSTEMROOT%",
    L"%PUBLIC%",
    L"%ONEDRIVE%",
};

constexpr std::wstring_view kAutocompleteShellAliases[] = {
    L"shell:Desktop",
    L"shell:downloads",
    L"shell:Personal",
    L"shell:My Pictures",
    L"shell:Music",
    L"shell:Videos",
    L"shell:Startup",
    L"shell:Common Startup",
    L"shell:AppData",
    L"shell:Local AppData",
    L"shell:Profile",
    L"shell:Recent",
    L"shell:SendTo",
    L"shell:RecycleBinFolder",
    L"shell:MyComputerFolder",
    L"shell:NetworkPlacesFolder",
};

constexpr size_t kMaxAutocompleteResults = 64;
constexpr size_t kMaxAutocompleteParentCacheEntries = 4;
constexpr uint64_t kAutocompleteParentCacheTtlMs = 15000;
constexpr uint32_t kAutocompleteEnumTimeoutMs = 600;
constexpr size_t kAutocompleteEnumMaxSubfolders = 512;

[[nodiscard]] bool IsExternalAddressUri(std::wstring_view path) noexcept {
    const size_t colon = path.find(L':');
    if (colon == std::wstring_view::npos || colon < 2) {
        return false;
    }
    const std::wstring_view scheme = path.substr(0, colon);
    if (!((scheme[0] >= L'a' && scheme[0] <= L'z') || (scheme[0] >= L'A' && scheme[0] <= L'Z'))) {
        return false;
    }
    for (wchar_t ch : scheme) {
        const bool ok = (ch >= L'a' && ch <= L'z') ||
                        (ch >= L'A' && ch <= L'Z') ||
                        (ch >= L'0' && ch <= L'9') ||
                        ch == L'+' || ch == L'-' || ch == L'.';
        if (!ok) {
            return false;
        }
    }
    if (EqualsCaseInsensitiveAsciiW(scheme, L"shell") ||
        EqualsCaseInsensitiveAsciiW(scheme, L"file") ||
        EqualsCaseInsensitiveAsciiW(scheme, L"wpd")) {
        return false;
    }
    if (colon + 2 < path.size() && path[colon + 1] == L'/' && path[colon + 2] == L'/') {
        return true;
    }
    return EqualsCaseInsensitiveAsciiW(scheme, L"ms-settings") ||
           EqualsCaseInsensitiveAsciiW(scheme, L"ms-windows-store") ||
           EqualsCaseInsensitiveAsciiW(scheme, L"mailto") ||
           EqualsCaseInsensitiveAsciiW(scheme, L"microsoft-edge") ||
           EqualsCaseInsensitiveAsciiW(scheme, L"tel");
}

[[nodiscard]] std::wstring ResolveCurrentPhysicalBaseDir(std::wstring_view current_path) {
    if (current_path == shell_view::kVirtualPathDesktop) {
        PWSTR desk_ptr = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &desk_ptr)) &&
            desk_ptr != nullptr) {
            std::wstring resolved(desk_ptr);
            ::CoTaskMemFree(desk_ptr);
            if (!resolved.empty()) {
                return resolved;
            }
        }
        return os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%\\Desktop");
    }
    std::wstring base = os::FileSystemUtils::StripExtendedLengthPrefix(current_path);
    if (base.empty() || base.starts_with(L"shell:") || base.starts_with(L"::{") ||
        shell_view::PortableDeviceManager::IsPortableDevicePath(base)) {
        return {};
    }
    return base;
}

[[nodiscard]] bool ContainsDotPathSegment(std::wstring_view path) noexcept {
    size_t pos = 0;
    while (pos < path.size()) {
        const size_t sep = path.find(L'\\', pos);
        const std::wstring_view seg = (sep == std::wstring_view::npos)
            ? path.substr(pos)
            : path.substr(pos, sep - pos);
        if (seg == L"." || seg == L"..") {
            return true;
        }
        if (sep == std::wstring_view::npos) {
            break;
        }
        pos = sep + 1;
    }
    return false;
}

[[nodiscard]] bool IsExternalShellAddressPath(std::wstring_view raw_path) noexcept {
    std::wstring_view path = raw_path;
    while (!path.empty() &&
           (path.front() == L' ' || path.front() == L'\t' || path.front() == L'"')) {
        path.remove_prefix(1);
    }
    while (!path.empty() &&
           (path.back() == L' ' || path.back() == L'\t' || path.back() == L'"')) {
        path.remove_suffix(1);
    }
    if (path.empty()) {
        return false;
    }
    return shell_view::IsControlPanelVirtualPath(path) ||
           StartsWithCaseInsensitiveAsciiW(path, L"shell:AppsFolder") ||
           StartsWithCaseInsensitiveAsciiW(path, L"shell:ControlPanelFolder") ||
           StartsWithCaseInsensitiveAsciiW(path, shell_view::kClsidControlPanel) ||
           StartsWithCaseInsensitiveAsciiW(path, shell_view::kClsidControlPanelIcons) ||
           StartsWithCaseInsensitiveAsciiW(path, shell_view::kClsidControlPanelCategory) ||
           StartsWithCaseInsensitiveAsciiW(path, L"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}") ||
           StartsWithCaseInsensitiveAsciiW(path, L"shell:::{21EC2020-3AEA-1069-A2DD-08002B30309D}") ||
           StartsWithCaseInsensitiveAsciiW(path, L"shell:::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}");
}

} // namespace

// ============================================================================
// Lightweight Self-Drawn Virtualized '>' Subfolder Dropdown Overlay
// ============================================================================

class AddressBreadcrumbBar::SubfolderDropdownOverlay final : public ui::Widget {
public:
    using SelectCallback = std::function<void(const std::wstring& folder_path, bool open_in_new_tab, bool from_keyboard)>;
    using DismissCallback = std::function<void(bool from_keyboard)>;

    SubfolderDropdownOverlay() {
        SetId("filemgr.breadcrumb_subfolder_popup");
        SetFocusable(true);
        SetVisible(false);

        viewport_ = std::make_shared<ui::VirtualizedViewport>();
        viewport_->SetFocusable(false);
        viewport_->SetViewMode(ui::VirtualizedViewMode::List);
        viewport_->SetListRowHeight(kRowHeightDip, 0.0f);
        viewport_->SetOverscanRows(2);
        viewport_->SetClickOnMouseUpOnly(true);
        viewport_->SetItemPaintCallback(
            [this](const ui::PaintContext& ctx, size_t idx, const RectF& item_rc, ui::WidgetStateFlags state) {
                PaintSubfolderRow(ctx, idx, item_rc, state);
            });
        viewport_->SetItemClickCallback(
            [this](size_t idx, const ui::MouseEvent& ev) {
                if ((ev.button == ui::MouseButton::Left || ev.button == ui::MouseButton::Middle) &&
                    idx < items_.size()) {
                    const std::wstring target = items_[idx].second;
                    const bool open_in_new_tab =
                        (ev.button == ui::MouseButton::Middle) ||
                        ui::HasKeyModifier(ev.modifiers, ui::KeyModifiers::Ctrl);
                    Dismiss(false);
                    if (on_select_) {
                        on_select_(target, open_in_new_tab, false);
                    }
                }
            });
        AddChild(viewport_);
    }

    void BindIconPipeline(shell_view::IconExtractionPipeline* icon_pipeline) noexcept {
        icon_pipeline_ = icon_pipeline;
    }

    void SetOnSelect(SelectCallback cb) {
        on_select_ = std::move(cb);
    }

    void SetOnDismiss(DismissCallback cb) {
        on_dismiss_ = std::move(cb);
    }

    void OpenAtAnchor(
        PointF anchor_window_dip,
        std::vector<std::pair<std::wstring, std::wstring>> subfolders,
        bool from_keyboard = false) {
        if (subfolders.empty() || GetParent() == nullptr) {
            Dismiss(false);
            return;
        }

        items_ = std::move(subfolders);
        keyboard_nav_active_ = from_keyboard;
        focused_index_ = from_keyboard ? std::optional<size_t>{0} : std::nullopt;
        const RectF host_rc = GetParent()->GetLocalBounds();
        Arrange(host_rc);

        const float desired_h =
            static_cast<float>(items_.size()) * kRowHeightDip + kCardPaddingDip * 2.0f;
        const float max_avail_h =
            (std::max)(80.0f, (std::min)(kMaxCardHeightDip, host_rc.Height() - anchor_window_dip.y - 10.0f));
        const float card_h = std::clamp(desired_h, kRowHeightDip + kCardPaddingDip * 2.0f, max_avail_h);
        const float card_w = (std::min)(kCardWidthDip, (std::max)(160.0f, host_rc.Width() - 16.0f));
        const float card_x = std::clamp(anchor_window_dip.x, 8.0f, (std::max)(8.0f, host_rc.Width() - card_w - 8.0f));
        const float card_y = std::clamp(anchor_window_dip.y, 8.0f, (std::max)(8.0f, host_rc.Height() - card_h - 8.0f));

        card_rect_local_ = RectF::FromXYWH(card_x, card_y, card_w, card_h);
        viewport_->Arrange(RectF::FromXYWH(
            card_rect_local_.left + kCardPaddingDip,
            card_rect_local_.top + kCardPaddingDip,
            card_rect_local_.Width() - kCardPaddingDip * 2.0f,
            card_rect_local_.Height() - kCardPaddingDip * 2.0f));
        viewport_->SetItemCount(items_.size());
        viewport_->ScrollToOffset(0.0f, false);

        SetVisible(true);
        RequestFocus(from_keyboard);
        Invalidate();
    }

    void Dismiss(bool notify_keyboard_dismiss = false) {
        if (IsVisible()) {
            const bool was_kb = keyboard_nav_active_;
            SetVisible(false);
            items_.clear();
            focused_index_.reset();
            keyboard_nav_active_ = false;
            viewport_->SetItemCount(0);
            if (GetParent() != nullptr) {
                GetParent()->Invalidate();
            }
            if (notify_keyboard_dismiss && was_kb && on_dismiss_) {
                auto cb = on_dismiss_;
                cb(true);
            }
        }
    }

    void OnFocusLost() override {
        if (IsVisible()) {
            Dismiss(false);
        }
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!IsVisible() || ctx.dc == nullptr || ctx.brushes == nullptr || card_rect_local_.IsEmpty()) {
            return;
        }
        const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
            D2D1::RectF(
                card_rect_local_.left,
                card_rect_local_.top,
                card_rect_local_.right,
                card_rect_local_.bottom),
            8.0f,
            8.0f);

        if (auto* base_bg = ctx.brushes->GetBrush(ThemeBrushRole::BgPrimary)) {
            const D2D1_PRIMITIVE_BLEND prev_blend = ctx.dc->GetPrimitiveBlend();
            ctx.dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            ctx.dc->FillRoundedRectangle(rrect, base_bg);
            ctx.dc->SetPrimitiveBlend(prev_blend);
        }

        const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
        if (auto* bar_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
            ctx.dc->FillRoundedRectangle(rrect, bar_br);
        }
        if (auto* box_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.address_well)) {
            ctx.dc->FillRoundedRectangle(rrect, box_br);
        }

        if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
            const RectF stroke_rc = card_rect_local_.Deflate(ThicknessF{0.5f, 0.5f, 0.5f, 0.5f});
            const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
                D2D1::RectF(stroke_rc.left, stroke_rc.top, stroke_rc.right, stroke_rc.bottom),
                7.5f,
                7.5f);
            ctx.dc->DrawRoundedRectangle(stroke_rr, border, 1.0f);
        }
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (keyboard_nav_active_) {
            keyboard_nav_active_ = false;
            Invalidate();
        }
        if (!card_rect_local_.Contains(event.local_pos_dip)) {
            Dismiss(false);
        }
        event.handled = true;
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        event.handled = true;
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        event.handled = true;
    }

    void OnKeyDown(ui::KeyEvent& event) override {
        if (event.virtual_key == VK_ESCAPE || event.virtual_key == VK_LEFT) {
            Dismiss(true);
            event.handled = true;
            return;
        }
        const bool is_modifier_only =
            event.virtual_key == VK_SHIFT || event.virtual_key == VK_LSHIFT ||
            event.virtual_key == VK_RSHIFT || event.virtual_key == VK_CONTROL ||
            event.virtual_key == VK_LCONTROL || event.virtual_key == VK_RCONTROL ||
            event.virtual_key == VK_MENU || event.virtual_key == VK_LMENU ||
            event.virtual_key == VK_RMENU || event.virtual_key == VK_LWIN ||
            event.virtual_key == VK_RWIN;
        if (is_modifier_only) {
            return;
        }
        if (items_.empty()) {
            event.handled = true;
            return;
        }

        auto move_focus = [&](size_t next_idx) {
            keyboard_nav_active_ = true;
            focused_index_ = (std::min)(next_idx, items_.size() - 1);
            if (viewport_) {
                viewport_->EnsureItemVisible(*focused_index_, false);
            }
            Invalidate();
            event.handled = true;
        };

        switch (event.virtual_key) {
            case VK_DOWN: {
                if (!focused_index_.has_value()) {
                    move_focus(0);
                } else {
                    move_focus((*focused_index_ + 1) % items_.size());
                }
                break;
            }
            case VK_UP: {
                if (!focused_index_.has_value()) {
                    move_focus(items_.size() - 1);
                } else {
                    move_focus((*focused_index_ + items_.size() - 1) % items_.size());
                }
                break;
            }
            case VK_HOME:
                move_focus(0);
                break;
            case VK_END:
                move_focus(items_.size() - 1);
                break;
            case VK_PRIOR: {
                const size_t cur = focused_index_.value_or(0);
                move_focus(cur > 8 ? (cur - 8) : 0);
                break;
            }
            case VK_NEXT: {
                const size_t cur = focused_index_.value_or(0);
                move_focus((std::min)(items_.size() - 1, cur + 8));
                break;
            }
            case VK_RETURN:
            case VK_SPACE: {
                if (focused_index_.has_value() && *focused_index_ < items_.size()) {
                    const std::wstring target = items_[*focused_index_].second;
                    const bool open_in_new_tab = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
                    Dismiss(false);
                    if (on_select_) {
                        on_select_(target, open_in_new_tab, true);
                    }
                }
                event.handled = true;
                break;
            }
            default:
                event.handled = true;
                break;
        }
    }

    void OnChar(ui::CharEvent& event) override {
        if (IsVisible()) {
            event.handled = true;
        }
    }

private:
    inline static constexpr float kRowHeightDip = 30.0f;
    inline static constexpr float kCardWidthDip = 248.0f;
    inline static constexpr float kMaxCardHeightDip = 320.0f;
    inline static constexpr float kCardPaddingDip = 4.0f;

    void PaintSubfolderRow(
        const ui::PaintContext& ctx,
        size_t idx,
        const RectF& item_rc,
        ui::WidgetStateFlags state) {
        if (idx >= items_.size() || ctx.dc == nullptr || ctx.brushes == nullptr) {
            return;
        }
        const bool hovered = ui::HasWidgetState(state, ui::WidgetStateFlags::Hovered);
        const bool pressed = ui::HasWidgetState(state, ui::WidgetStateFlags::Pressed);
        const bool kb_focused = keyboard_nav_active_ && focused_index_.has_value() && *focused_index_ == idx;
        if (hovered || pressed || kb_focused) {
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                D2D1::RectF(item_rc.left + 2.0f, item_rc.top + 1.0f, item_rc.right - 2.0f, item_rc.bottom - 1.0f),
                5.0f,
                5.0f);
            if (auto* b = ctx.brushes->GetBrush(
                    pressed ? ThemeBrushRole::PressedOverlay
                            : (kb_focused ? ThemeBrushRole::SelectionFill : ThemeBrushRole::HoverOverlay))) {
                ctx.dc->FillRoundedRectangle(pill, b);
            }
            if (kb_focused) {
                ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
                focus_col.a *= 0.90f;
                if (auto* fb = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                    const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                        D2D1::RectF(item_rc.left + 2.75f, item_rc.top + 1.75f, item_rc.right - 2.75f, item_rc.bottom - 1.75f),
                        4.25f,
                        4.25f);
                    ctx.dc->DrawRoundedRectangle(focus_rr, fb, 1.5f);
                }
            }
        }

        const RectF icon_rc = RectF::FromXYWH(
            item_rc.left + 8.0f,
            item_rc.top + (item_rc.Height() - 16.0f) * 0.5f,
            16.0f,
            16.0f);
        const std::wstring_view target_path = items_[idx].second;
        FluentIconGlyph icon_glyph = FluentIconGlyph::Folder;
        if (target_path == shell_view::kVirtualPathDesktop) {
            icon_glyph = FluentIconGlyph::DesktopMonitor;
        } else if (target_path.starts_with(L"\\\\?\\")) {
            const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(target_path);
            icon_glyph = (stripped == shell_view::kVirtualPathDesktop)
                ? FluentIconGlyph::DesktopMonitor
                : TabBarController::ResolvePathIconGlyph(stripped);
        } else {
            icon_glyph = TabBarController::ResolvePathIconGlyph(target_path);
        }
        if (!TabBarController::TryDrawSystemPathIcon(
                ctx, icon_pipeline_, this, target_path, icon_rc, 14.0f, ctx.accumulated_opacity)) {
            const ThemeBrushRole icon_role =
                (icon_glyph == FluentIconGlyph::Folder || icon_glyph == FluentIconGlyph::FolderOpen)
                    ? ThemeBrushRole::AccentTextFill
                    : (hovered ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rc, icon_role, 14.0f);
        }

        const float text_x = icon_rc.right + 8.0f;
        const float text_w = (std::max)(8.0f, item_rc.right - 8.0f - text_x);
        auto layout = ctx.brushes->GetOrCreateTextLayout(
            items_[idx].first,
            TextFormatRole::Body,
            text_w,
            item_rc.Height(),
            true);
        if (layout) {
            if (auto* tb = ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, item_rc.top), layout.Get(), tb);
            }
        }
    }

    RectF card_rect_local_{};
    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    std::shared_ptr<ui::VirtualizedViewport> viewport_;
    std::vector<std::pair<std::wstring, std::wstring>> items_;
    std::optional<size_t> focused_index_;
    bool keyboard_nav_active_ = false;
    SelectCallback on_select_;
    DismissCallback on_dismiss_;
};

// ============================================================================
// Lightweight Self-Drawn Virtualized Path Autocomplete Dropdown Overlay
// ============================================================================

class AddressBreadcrumbBar::AutocompleteDropdownOverlay final : public ui::Widget {
public:
    using SelectCallback = std::function<void(const AutocompleteSuggestion& item, bool open_in_new_tab)>;
    using KeyForwardCallback = std::function<bool(ui::KeyEvent& event)>;
    using SimpleCallback = std::function<void()>;

    AutocompleteDropdownOverlay() {
        SetId("filemgr.address_autocomplete_popup");
        SetFocusable(true);
        SetVisible(false);

        viewport_ = std::make_shared<ui::VirtualizedViewport>();
        viewport_->SetFocusable(false);
        viewport_->SetViewMode(ui::VirtualizedViewMode::List);
        viewport_->SetListRowHeight(kRowHeightDip, 0.0f);
        viewport_->SetOverscanRows(2);
        viewport_->SetClickOnMouseUpOnly(true);
        viewport_->SetItemPaintCallback(
            [this](const ui::PaintContext& ctx, size_t idx, const RectF& item_rc, ui::WidgetStateFlags state) {
                PaintSuggestionRow(ctx, idx, item_rc, state);
            });
        viewport_->SetItemClickCallback(
            [this](size_t idx, const ui::MouseEvent& ev) {
                if ((ev.button == ui::MouseButton::Left || ev.button == ui::MouseButton::Middle) &&
                    idx < items_.size()) {
                    auto self_guard = weak_from_this().lock();
                    const AutocompleteSuggestion chosen = items_[idx];
                    const bool open_in_new_tab =
                        (ev.button == ui::MouseButton::Middle) ||
                        ui::HasKeyModifier(ev.modifiers, ui::KeyModifiers::Ctrl);
                    auto cb = on_select_;
                    if (cb) {
                        cb(chosen, open_in_new_tab);
                    }
                    Dismiss();
                }
            });
        AddChild(viewport_);
    }

    void BindIconPipeline(shell_view::IconExtractionPipeline* icon_pipeline) noexcept {
        icon_pipeline_ = icon_pipeline;
    }

    void SetOnSelect(SelectCallback cb) { on_select_ = std::move(cb); }
    void SetOnFocusLostOutside(SimpleCallback cb) { on_focus_lost_outside_ = std::move(cb); }
    void SetOnKeyForward(KeyForwardCallback cb) { on_key_forward_ = std::move(cb); }
    void SetOnReturnFocusToEdit(SimpleCallback cb) { on_return_focus_to_edit_ = std::move(cb); }

    void OpenForAnchor(
        const RectF& anchor_window_rect_dip,
        std::vector<AutocompleteSuggestion> items,
        std::optional<size_t> selected_index) {
        if (items.empty() || GetParent() == nullptr) {
            Dismiss();
            return;
        }
        items_ = std::move(items);
        selected_index_ = (selected_index.has_value() && *selected_index < items_.size())
            ? selected_index
            : std::nullopt;
        ApplyLayoutForAnchor(anchor_window_rect_dip);
        viewport_->SetItemCount(items_.size());
        if (selected_index_.has_value()) {
            viewport_->EnsureItemVisible(*selected_index_, false);
        } else {
            viewport_->ScrollToOffset(0.0f, false);
        }
        SetVisible(true);
        Invalidate();
    }

    void Reposition(const RectF& anchor_window_rect_dip) {
        if (!IsVisible() || items_.empty() || GetParent() == nullptr) {
            return;
        }
        ApplyLayoutForAnchor(anchor_window_rect_dip);
        Invalidate();
    }

    void SetSelectedIndex(std::optional<size_t> selected_index) {
        selected_index_ = (selected_index.has_value() && *selected_index < items_.size())
            ? selected_index
            : std::nullopt;
        if (selected_index_.has_value() && viewport_) {
            viewport_->EnsureItemVisible(*selected_index_, false);
        }
        Invalidate();
    }

    void Dismiss() {
        if (IsVisible() || !items_.empty()) {
            SetVisible(false);
            items_.clear();
            selected_index_.reset();
            if (viewport_) {
                viewport_->SetItemCount(0);
            }
            if (GetParent() != nullptr) {
                GetParent()->Invalidate();
            }
        }
    }

    void OnFocusLost() override {
        if (IsVisible() && on_focus_lost_outside_) {
            auto cb = on_focus_lost_outside_;
            cb();
        }
    }

    void OnMouseDown(ui::MouseEvent& event) override {
        if (IsVisible()) {
            event.handled = true;
        }
    }

    void OnMouseUp(ui::MouseEvent& event) override {
        if (IsVisible()) {
            event.handled = true;
        }
    }

    void OnMouseWheel(ui::MouseEvent& event) override {
        if (IsVisible()) {
            event.handled = true;
        }
    }

    void OnKeyDown(ui::KeyEvent& event) override {
        if (on_key_forward_ && on_key_forward_(event)) {
            return;
        }
        if (on_return_focus_to_edit_) {
            on_return_focus_to_edit_();
            if (auto* host = GetHost(); host != nullptr) {
                if (auto* focused = host->GetFocusedWidget();
                    focused != nullptr && focused != this) {
                    focused->OnKeyDown(event);
                }
            }
        }
    }

    void OnChar(ui::CharEvent& event) override {
        if (on_return_focus_to_edit_) {
            on_return_focus_to_edit_();
            if (auto* host = GetHost(); host != nullptr) {
                if (auto* focused = host->GetFocusedWidget(); focused != nullptr && focused != this) {
                    focused->OnChar(event);
                }
            }
        }
    }

    void OnPaint(const ui::PaintContext& ctx) override {
        if (!IsVisible() || ctx.dc == nullptr || ctx.brushes == nullptr) {
            return;
        }
        const RectF local_rc = GetLocalBounds();
        if (local_rc.IsEmpty()) {
            return;
        }
        const D2D1_ROUNDED_RECT rrect = D2D1::RoundedRect(
            D2D1::RectF(local_rc.left, local_rc.top, local_rc.right, local_rc.bottom),
            8.0f,
            8.0f);

        if (auto* base_bg = ctx.brushes->GetBrush(ThemeBrushRole::BgPrimary)) {
            const D2D1_PRIMITIVE_BLEND prev_blend = ctx.dc->GetPrimitiveBlend();
            ctx.dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
            ctx.dc->FillRoundedRectangle(rrect, base_bg);
            ctx.dc->SetPrimitiveBlend(prev_blend);
        }

        const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
        if (auto* bar_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
            ctx.dc->FillRoundedRectangle(rrect, bar_br);
        }
        if (auto* box_br = ctx.brushes->GetOrCreateSolidBrush(surf_pal.address_well)) {
            ctx.dc->FillRoundedRectangle(rrect, box_br);
        }

        if (auto* border = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
            const RectF stroke_rc = local_rc.Deflate(ThicknessF{0.5f, 0.5f, 0.5f, 0.5f});
            const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
                D2D1::RectF(stroke_rc.left, stroke_rc.top, stroke_rc.right, stroke_rc.bottom),
                7.5f,
                7.5f);
            ctx.dc->DrawRoundedRectangle(stroke_rr, border, 1.0f);
        }
    }

private:
    inline static constexpr float kRowHeightDip = 30.0f;
    inline static constexpr size_t kMaxVisibleRows = 8;
    inline static constexpr float kCardPaddingDip = 4.0f;
    inline static constexpr float kMaxCardHeightDip =
        static_cast<float>(kMaxVisibleRows) * kRowHeightDip + kCardPaddingDip * 2.0f;

    void ApplyLayoutForAnchor(const RectF& anchor_window_rect_dip) {
        const RectF host_rc = GetParent()->GetLocalBounds();
        const float desired_h =
            static_cast<float>(items_.size()) * kRowHeightDip + kCardPaddingDip * 2.0f;
        const float min_h = kRowHeightDip + kCardPaddingDip * 2.0f;
        const float below_y = anchor_window_rect_dip.bottom + 4.0f;
        const float avail_below = host_rc.Height() - below_y - 8.0f;
        const float avail_above = anchor_window_rect_dip.top - 12.0f;

        float card_y = below_y;
        float max_avail_h = (std::min)(kMaxCardHeightDip, avail_below);
        if (avail_below < min_h && avail_above > avail_below) {
            max_avail_h = (std::min)(kMaxCardHeightDip, avail_above);
            const float tmp_h = std::clamp(desired_h, min_h, (std::max)(min_h, max_avail_h));
            card_y = (std::max)(8.0f, anchor_window_rect_dip.top - 4.0f - tmp_h);
        }
        const float card_h = std::clamp(desired_h, min_h, (std::max)(min_h, max_avail_h));
        const float max_w = (std::max)(200.0f, host_rc.Width() - 16.0f);
        const float card_w = std::clamp(anchor_window_rect_dip.Width(), (std::min)(240.0f, max_w), max_w);
        const float card_x = std::clamp(
            anchor_window_rect_dip.left,
            8.0f,
            (std::max)(8.0f, host_rc.Width() - card_w - 8.0f));
        card_y = std::clamp(card_y, 8.0f, (std::max)(8.0f, host_rc.Height() - card_h - 8.0f));

        Arrange(RectF::FromXYWH(card_x, card_y, card_w, card_h));
        viewport_->Arrange(RectF::FromXYWH(
            kCardPaddingDip,
            kCardPaddingDip,
            (std::max)(8.0f, card_w - kCardPaddingDip * 2.0f),
            (std::max)(8.0f, card_h - kCardPaddingDip * 2.0f)));
        if (GetParent() != nullptr) {
            GetParent()->Invalidate();
        }
    }

    void PaintSuggestionRow(
        const ui::PaintContext& ctx,
        size_t idx,
        const RectF& item_rc,
        ui::WidgetStateFlags state) {
        if (idx >= items_.size() || ctx.dc == nullptr || ctx.brushes == nullptr) {
            return;
        }
        const auto& item = items_[idx];
        const bool hovered = ui::HasWidgetState(state, ui::WidgetStateFlags::Hovered);
        const bool pressed = ui::HasWidgetState(state, ui::WidgetStateFlags::Pressed);
        const bool selected = selected_index_.has_value() && *selected_index_ == idx;

        if (hovered || pressed || selected) {
            const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
                D2D1::RectF(item_rc.left + 2.0f, item_rc.top + 1.0f, item_rc.right - 2.0f, item_rc.bottom - 1.0f),
                5.0f,
                5.0f);
            if (auto* b = ctx.brushes->GetBrush(
                    pressed ? ThemeBrushRole::PressedOverlay
                            : (selected ? ThemeBrushRole::SelectionFill : ThemeBrushRole::HoverOverlay))) {
                ctx.dc->FillRoundedRectangle(pill, b);
            }
            if (selected) {
                if (auto* accent_br = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                    const float ind_h = 14.0f;
                    const float ind_y = item_rc.top + (item_rc.Height() - ind_h) * 0.5f;
                    const D2D1_ROUNDED_RECT ind_rr = D2D1::RoundedRect(
                        D2D1::RectF(item_rc.left + 3.0f, ind_y, item_rc.left + 6.0f, ind_y + ind_h),
                        1.5f,
                        1.5f);
                    ctx.dc->FillRoundedRectangle(ind_rr, accent_br);
                }
            }
        }

        const RectF icon_rc = RectF::FromXYWH(
            item_rc.left + 10.0f,
            item_rc.top + (item_rc.Height() - 16.0f) * 0.5f,
            16.0f,
            16.0f);
        const std::wstring_view target_path = item.target_path;
        FluentIconGlyph icon_glyph = item.is_directory
            ? TabBarController::ResolvePathIconGlyph(target_path)
            : FluentIconGlyph::Folder;
        if (EqualsCaseInsensitiveAsciiW(target_path, shell_view::kVirtualPathDesktop)) {
            icon_glyph = FluentIconGlyph::DesktopMonitor;
        } else if (StartsWithCaseInsensitiveAsciiW(target_path, L"shell:")) {
            icon_glyph = FluentIconGlyph::Folder;
        }
        const bool can_query_sys_icon =
            !target_path.empty() &&
            !StartsWithCaseInsensitiveAsciiW(target_path, L"shell:") &&
            !target_path.starts_with(L"::{");
        if (!can_query_sys_icon ||
            !TabBarController::TryDrawSystemPathIcon(
                ctx, icon_pipeline_, this, target_path, icon_rc, 14.0f, ctx.accumulated_opacity)) {
            const ThemeBrushRole icon_role =
                (icon_glyph == FluentIconGlyph::Folder || icon_glyph == FluentIconGlyph::FolderOpen)
                    ? ThemeBrushRole::AccentTextFill
                    : (hovered || selected ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary);
            ctx.brushes->DrawIconGlyph(ctx.dc, icon_glyph, icon_rc, icon_role, 14.0f);
        }

        const float text_x = icon_rc.right + 8.0f;
        const float text_w = (std::max)(8.0f, item_rc.right - 10.0f - text_x);
        const bool has_match_span =
            item.match_length > 0 && item.match_start < item.display_text.size();
        auto layout = has_match_span
            ? ctx.brushes->CreateTextLayout(
                  item.display_text,
                  TextFormatRole::Body,
                  text_w,
                  item_rc.Height(),
                  true)
            : ctx.brushes->GetOrCreateTextLayout(
                  item.display_text,
                  TextFormatRole::Body,
                  text_w,
                  item_rc.Height(),
                  true);
        if (layout) {
            if (has_match_span) {
                const size_t clamped_len = (std::min)(
                    item.match_length,
                    item.display_text.size() - item.match_start);
                if (clamped_len > 0) {
                    const DWRITE_TEXT_RANGE range{
                        static_cast<UINT32>(item.match_start),
                        static_cast<UINT32>(clamped_len)};
                    (void)layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
                    if (auto* accent_br = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
                        (void)layout->SetDrawingEffect(accent_br, range);
                    }
                }
            }
            if (auto* tb = ctx.brushes->GetBrush(ThemeBrushRole::TextPrimary)) {
                ctx.dc->DrawTextLayout(D2D1::Point2F(text_x, item_rc.top), layout.Get(), tb);
            }
        }
    }

    shell_view::IconExtractionPipeline* icon_pipeline_ = nullptr;
    std::shared_ptr<ui::VirtualizedViewport> viewport_;
    std::vector<AutocompleteSuggestion> items_;
    std::optional<size_t> selected_index_;
    SelectCallback on_select_;
    SimpleCallback on_focus_lost_outside_;
    KeyForwardCallback on_key_forward_;
    SimpleCallback on_return_focus_to_edit_;
};

AddressBreadcrumbBar::AddressBreadcrumbBar()
    : alive_token_(std::make_shared<std::atomic<bool>>(true)) {
    SetId("filemgr.address_bar");
    SetFocusable(true);
    MutableLayoutConstraint().preferred_height_dip = kBarHeightDip;

    auto make_nav_btn = [](FluentIconGlyph glyph, std::wstring tooltip) {
        auto btn = std::make_shared<ui::ButtonControl>(L"", ui::ButtonVisualStyle::Subtle);
        btn->SetContentLayout(ui::ButtonContentLayout::IconOnly);
        btn->SetIconGlyph(glyph, 15.0f);
        btn->SetCornerRadius(6.0f);
        btn->SetFocusable(false);
        btn->SetTooltipText(std::move(tooltip));
        return btn;
    };

    last_applied_lang_ = I18n::GetLanguage();
    const bool is_en = (last_applied_lang_ == Language::EnUS);
    btn_back_ = make_nav_btn(FluentIconGlyph::ArrowLeft, is_en ? L"Back (Alt+Left)" : ZhUiC(L"后退 (Alt+←)"));
    btn_forward_ = make_nav_btn(FluentIconGlyph::ArrowRight, is_en ? L"Forward (Alt+Right)" : ZhUiC(L"前进 (Alt+→)"));
    btn_up_ = make_nav_btn(FluentIconGlyph::ArrowUp, is_en ? L"Up one level (Alt+Up)" : ZhUiC(L"向上一级 (Alt+↑)"));
    btn_refresh_ = make_nav_btn(FluentIconGlyph::Refresh, is_en ? L"Refresh (F5)" : ZhUiC(L"刷新 (F5)"));

    btn_back_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_back_) {
            on_back_();
        }
    });
    btn_forward_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_forward_) {
            on_forward_();
        }
    });
    btn_up_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_up_) {
            on_up_();
        }
    });
    btn_refresh_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_refresh_) {
            on_refresh_();
        }
    });

    address_edit_box_ = std::make_shared<ui::InlineEditBox>(L"", is_en ? L"Enter path or command..." : ZhUiC(L"输入路径或终端命令..."));
    address_edit_box_->SetCornerRadius(6.0f);
    address_edit_box_->SetVisible(false);
    address_edit_box_->SetCommitOnFocusLost(false);
    address_edit_box_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring& text) {
        if (!address_edit_mode_ || autocomplete_suppressed_) {
            return;
        }
        autocomplete_original_text_ = text;
        autocomplete_selected_index_.reset();
        UpdateAddressAutocomplete(text, true);
    });
    address_edit_box_->SetOnCompositionChanged([this](ui::InlineEditBox* sender) {
        if (!address_edit_mode_ || sender == nullptr) {
            return;
        }
        if (!sender->GetImeCompositionText().empty()) {
            sender->SetPredictionSuffix(L"");
            DismissAutocompletePopup(false);
        }
    });
    address_edit_box_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring& committed) {
        CommitAddressInput(committed);
    });
    address_edit_box_->SetOnCancel([this](ui::InlineEditBox*) {
        if (!address_edit_mode_) {
            return;
        }
        if (auto* host = GetHost();
            host != nullptr && autocomplete_overlay_ &&
            host->GetFocusedWidget() == autocomplete_overlay_.get()) {
            return;
        }
        if (address_edit_box_ && address_edit_box_->IsFocused() && IsAutocompletePopupOpen()) {
            DismissAutocompletePopup(true);
            // Re-arm focus-lost cancel when InlineEditBox::OnKeyDown(VK_ESCAPE) set session_settled_
            // (e.g. Shift+Esc) and DismissAutocompletePopup did not overwrite the text.
            autocomplete_suppressed_ = true;
            address_edit_box_->SetText(address_edit_box_->GetText(), false);
            autocomplete_suppressed_ = false;
            return;
        }
        ExitAddressEditMode(false);
    });

    search_edit_box_ = std::make_shared<ui::InlineEditBox>(
        L"",
        std::wstring(Tr(StringId::FileMgrSearchPlaceholder)));
    search_edit_box_->SetLeadingIcon(FluentIconGlyph::Search);
    search_edit_box_->SetShowClearButton(true);
    search_edit_box_->SetCornerRadius(6.0f);
    search_edit_box_->SetCancelOnFocusLost(false);
    search_edit_box_->SetOnTextChanged([this](ui::InlineEditBox*, const std::wstring& text) {
        if (on_search_changed_) {
            on_search_changed_(text, false);
        }
    });
    search_edit_box_->SetOnCommit([this](ui::InlineEditBox*, const std::wstring& text) {
        if (on_search_changed_) {
            on_search_changed_(text, true);
        }
    });
    search_edit_box_->SetOnCancel([this](ui::InlineEditBox* sender) {
        const bool was_empty = sender->GetText().empty();
        sender->CancelActiveImeComposition();
        if (!was_empty) {
            sender->SetText(L"", true);
        } else if (on_return_focus_to_content_) {
            on_return_focus_to_content_(true);
        }
    });

    btn_actions_ = std::make_shared<ui::ButtonControl>(
        is_en ? L"Actions" : ZhUiC(L"操作"),
        ui::ButtonVisualStyle::Subtle);
    btn_actions_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_actions_->SetIconGlyph(FluentIconGlyph::More, 13.0f);
    btn_actions_->SetCornerRadius(6.0f);
    btn_actions_->SetFocusable(false);
    btn_actions_->SetTooltipText(is_en ? L"Actions (Shift+F10)" : ZhUiC(L"操作菜单 (Shift+F10)"));
    btn_actions_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        if (!on_actions_clicked_ || sender == nullptr || GetHost() == nullptr ||
            GetHost()->GetHwnd() == nullptr) {
            return;
        }
        const HWND hwnd = GetHost()->GetHwnd();
        const uint32_t dpi = GetHost()->GetDpi();
        const RectF local_b = sender->GetLocalBounds();
        const PointF win_tl = sender->LocalToWindow(PointF{local_b.left, local_b.top});
        const PointF win_br = sender->LocalToWindow(PointF{local_b.right, local_b.bottom});
        POINT tl{DipToPhysical(win_tl.x, dpi), DipToPhysical(win_tl.y, dpi)};
        POINT br{DipToPhysical(win_br.x, dpi), DipToPhysical(win_br.y, dpi)};
        ::ClientToScreen(hwnd, &tl);
        ::ClientToScreen(hwnd, &br);

        ui::PopupMenuPlacement placement{};
        placement.anchor_pt = PointI{br.x, br.y + 4};
        placement.exclude_rect = RectI{tl.x, tl.y, br.x, br.y};
        placement.h_align = ui::PopupMenuAlignHorizontal::RightAlign;
        placement.v_align = ui::PopupMenuAlignVertical::TopAlign;
        placement.monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        on_actions_clicked_(placement);
    });

    btn_preview_toggle_ = make_nav_btn(
        FluentIconGlyph::PreviewPane,
        is_en ? L"Toggle preview pane (Alt+P)" : ZhUiC(L"预览窗格开关 (Alt+P)"));
    btn_preview_toggle_->SetToggleMode(true);
    btn_preview_toggle_->SetOnClick([this](ui::ButtonControl* sender, const ui::MouseEvent&) {
        preview_pane_open_ = sender->IsChecked();
        if (on_preview_toggled_) {
            on_preview_toggled_(preview_pane_open_);
        }
    });

    btn_recycle_empty_ = std::make_shared<ui::ButtonControl>(
        L"",
        ui::ButtonVisualStyle::Subtle);
    btn_recycle_empty_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_recycle_empty_->SetIconGlyph(FluentIconGlyph::Delete, 13.5f);
    btn_recycle_empty_->SetPadding(ThicknessF{10.0f, 6.0f});
    btn_recycle_empty_->SetIconTextGap(6.0f);
    btn_recycle_empty_->SetCornerRadius(6.0f);
    btn_recycle_empty_->SetFocusable(false);
    btn_recycle_empty_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_recycle_empty_) {
            on_recycle_empty_();
        }
    });

    btn_recycle_restore_ = std::make_shared<ui::ButtonControl>(
        L"",
        ui::ButtonVisualStyle::Subtle);
    btn_recycle_restore_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_recycle_restore_->SetIconGlyph(FluentIconGlyph::Revert, 13.5f);
    btn_recycle_restore_->SetPadding(ThicknessF{10.0f, 6.0f});
    btn_recycle_restore_->SetIconTextGap(6.0f);
    btn_recycle_restore_->SetCornerRadius(6.0f);
    btn_recycle_restore_->SetFocusable(false);
    btn_recycle_restore_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_recycle_restore_) {
            on_recycle_restore_();
        }
    });
    UpdateRecycleBinActionTexts();

    btn_eject_drive_ = std::make_shared<ui::ButtonControl>(
        L"",
        ui::ButtonVisualStyle::Subtle);
    btn_eject_drive_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
    btn_eject_drive_->SetIconGlyph(FluentIconGlyph::Eject, 13.5f);
    btn_eject_drive_->SetPadding(ThicknessF{10.0f, 6.0f});
    btn_eject_drive_->SetIconTextGap(6.0f);
    btn_eject_drive_->SetCornerRadius(6.0f);
    btn_eject_drive_->SetFocusable(false);
    btn_eject_drive_->SetOnClick([this](ui::ButtonControl*, const ui::MouseEvent&) {
        if (on_eject_drive_ && eject_drive_letter_ != 0) {
            on_eject_drive_(eject_drive_letter_);
        }
    });
    UpdateEjectActionText();

    AddChild(btn_back_);
    AddChild(btn_forward_);
    AddChild(btn_up_);
    AddChild(btn_refresh_);
    AddChild(btn_recycle_empty_);
    AddChild(btn_recycle_restore_);
    AddChild(btn_eject_drive_);
    AddChild(address_edit_box_);
    AddChild(search_edit_box_);
    AddChild(btn_actions_);
    AddChild(btn_preview_toggle_);

    btn_recycle_restore_->SetVisible(false);
    btn_recycle_empty_->SetVisible(false);
    btn_eject_drive_->SetVisible(false);
    btn_actions_->SetVisible(show_inline_actions_);
    btn_preview_toggle_->SetVisible(show_inline_actions_);

    SetNavigationCapabilities(false, false, false);
}

AddressBreadcrumbBar::~AddressBreadcrumbBar() {
    if (alive_token_) {
        alive_token_->store(false, std::memory_order_release);
    }
    if (overlay_container_ != nullptr) {
        if (subfolder_overlay_) {
            overlay_container_->RemoveChild(subfolder_overlay_);
        }
        if (autocomplete_overlay_) {
            overlay_container_->RemoveChild(autocomplete_overlay_);
        }
    }
}

void AddressBreadcrumbBar::BindIconPipeline(
    shell_view::IconExtractionPipeline* icon_pipeline) noexcept {
    icon_pipeline_ = icon_pipeline;
    if (subfolder_overlay_) {
        subfolder_overlay_->BindIconPipeline(icon_pipeline);
    }
    if (autocomplete_overlay_) {
        autocomplete_overlay_->BindIconPipeline(icon_pipeline);
    }
}

void AddressBreadcrumbBar::BindPopupOverlayContainer(ui::Widget* root_overlay_container) {
    if (overlay_container_ == root_overlay_container) {
        return;
    }
    if (overlay_container_ != nullptr) {
        if (subfolder_overlay_) {
            overlay_container_->RemoveChild(subfolder_overlay_);
        }
        if (autocomplete_overlay_) {
            overlay_container_->RemoveChild(autocomplete_overlay_);
        }
    }
    overlay_container_ = root_overlay_container;
    if (overlay_container_ != nullptr) {
        if (!subfolder_overlay_) {
            subfolder_overlay_ = std::make_shared<SubfolderDropdownOverlay>();
            subfolder_overlay_->BindIconPipeline(icon_pipeline_);
            subfolder_overlay_->SetOnSelect([this](const std::wstring& path, bool open_in_new_tab, bool from_keyboard) {
                if (open_in_new_tab && on_navigate_new_tab_) {
                    on_navigate_new_tab_(path);
                } else if (on_navigate_) {
                    on_navigate_(path);
                }
                if (from_keyboard && on_return_focus_to_content_) {
                    on_return_focus_to_content_(true);
                }
            });
            subfolder_overlay_->SetOnDismiss([this](bool from_keyboard) {
                if (from_keyboard) {
                    RequestFocus(true);
                    Invalidate();
                }
            });
        }
        if (!autocomplete_overlay_) {
            autocomplete_overlay_ = std::make_shared<AutocompleteDropdownOverlay>();
            autocomplete_overlay_->BindIconPipeline(icon_pipeline_);
            autocomplete_overlay_->SetOnSelect([this](const AutocompleteSuggestion& item, bool open_in_new_tab) {
                const std::wstring target = !item.target_path.empty() ? item.target_path : item.display_text;
                CommitAddressInput(target, open_in_new_tab);
            });
            autocomplete_overlay_->SetOnFocusLostOutside([this]() {
                if (!address_edit_mode_) {
                    return;
                }
                if (auto* host = GetHost();
                    host != nullptr && address_edit_box_ &&
                    host->GetFocusedWidget() == address_edit_box_.get()) {
                    return;
                }
                ExitAddressEditMode(false, false);
            });
            autocomplete_overlay_->SetOnKeyForward([this](ui::KeyEvent& ev) -> bool {
                return HandleAddressEditAutocompleteKeyDown(ev);
            });
            autocomplete_overlay_->SetOnReturnFocusToEdit([this]() {
                if (address_edit_mode_ && address_edit_box_) {
                    address_edit_box_->RequestFocus();
                }
            });
        }
        overlay_container_->AddChild(subfolder_overlay_);
        overlay_container_->AddChild(autocomplete_overlay_);
    }
}

void AddressBreadcrumbBar::DismissSubfolderPopup(bool return_keyboard_focus) {
    ++pending_chevron_request_id_;
    if (subfolder_overlay_) {
        subfolder_overlay_->Dismiss(return_keyboard_focus);
    }
}

bool AddressBreadcrumbBar::IsSubfolderPopupOpen() const noexcept {
    return subfolder_overlay_ && subfolder_overlay_->IsVisible();
}

void AddressBreadcrumbBar::DismissAutocompletePopup(bool restore_original_text) {
    ++autocomplete_request_id_;
    autocomplete_in_flight_parent_hash_ = 0;
    const bool had_selection = autocomplete_selected_index_.has_value();
    autocomplete_selected_index_.reset();
    if (autocomplete_overlay_) {
        autocomplete_overlay_->Dismiss();
    }
    if (address_edit_box_) {
        address_edit_box_->SetPredictionSuffix(L"");
        if (restore_original_text && address_edit_mode_) {
            if (had_selection && !autocomplete_original_text_.empty()) {
                autocomplete_suppressed_ = true;
                address_edit_box_->SetText(autocomplete_original_text_, false);
                autocomplete_suppressed_ = false;
            }
            if (!address_edit_box_->IsFocused()) {
                address_edit_box_->RequestFocus();
            }
        }
    }
}

bool AddressBreadcrumbBar::IsAutocompletePopupOpen() const noexcept {
    return autocomplete_overlay_ && autocomplete_overlay_->IsVisible();
}

void AddressBreadcrumbBar::SetCurrentPath(
    std::wstring path,
    std::wstring folder_display_title) {
    ++pending_chevron_request_id_;
    DismissSubfolderPopup();
    current_path_ = std::move(path);
    current_title_ = folder_display_title.empty()
        ? TabBarController::ResolvePathDisplayTitle(current_path_)
        : std::move(folder_display_title);

    if (address_edit_mode_) {
        ExitAddressEditMode(false);
    }

    auto format_search_placeholder = [](std::wstring_view target_title) -> std::wstring {
        if (target_title.empty()) {
            return std::wstring(Tr(StringId::FileMgrSearchPlaceholder));
        }
        if (I18n::GetLanguage() == Language::EnUS) {
            return std::wstring(L"Search in ") + std::wstring(target_title);
        }
        return ZhUiStr(std::wstring(L"在 ") + std::wstring(target_title) + L" 中搜索");
    };
    search_edit_box_->SetPlaceholderText(format_search_placeholder(current_title_));

    const bool is_recycle_path =
        (current_path_ == shell_view::kVirtualPathRecycleBin ||
         current_path_ == shell_view::kClsidRecycleBin);
    if (recycle_actions_visible_ && !is_recycle_path) {
        SetRecycleBinActionsState(false, false, false);
    }
    if (eject_drive_letter_ != 0 && is_recycle_path) {
        SetEjectDriveActionState(0);
    }

    hovered_segment_index_.reset();
    hovered_segment_chevron_ = false;
    hovered_overflow_capsule_ = false;
    segments_ = BuildBreadcrumbSegments(current_path_);
    RebuildSegmentLayout((GetHost() != nullptr) ? GetHost()->GetBrushes() : nullptr);
    Invalidate();
}

void AddressBreadcrumbBar::SetNavigationCapabilities(
    bool can_back,
    bool can_forward,
    bool can_up) {
    can_go_back_ = can_back;
    can_go_forward_ = can_forward;
    can_go_up_ = can_up;
    if (btn_back_) {
        btn_back_->SetEnabled(can_back);
    }
    if (btn_forward_) {
        btn_forward_->SetEnabled(can_forward);
    }
    if (btn_up_) {
        btn_up_->SetEnabled(can_up);
    }
}

void AddressBreadcrumbBar::SetPreviewPaneOpen(bool is_open) {
    preview_pane_open_ = is_open;
    if (btn_preview_toggle_) {
        btn_preview_toggle_->SetChecked(is_open);
    }
}

void AddressBreadcrumbBar::SetShowInlineActionsControls(bool show) {
    if (show_inline_actions_ == show) {
        return;
    }
    show_inline_actions_ = show;
    if (btn_actions_) {
        btn_actions_->SetVisible(show);
    }
    if (btn_preview_toggle_) {
        btn_preview_toggle_->SetVisible(show);
    }
    if (!GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void AddressBreadcrumbBar::UpdateRecycleBinActionTexts() {
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    if (btn_recycle_empty_) {
        btn_recycle_empty_->SetText(std::wstring(Tr(StringId::FileMgrEmptyRecycleBin)));
        btn_recycle_empty_->SetTooltipText(
            is_en ? L"Permanently delete all items in the Recycle Bin"
                  : ZhUiC(L"永久清空回收站中的所有项目"));
    }
    if (btn_recycle_restore_) {
        btn_recycle_restore_->SetText(
            recycle_has_selection_
                ? (is_en ? L"Restore selected" : ZhUiC(L"还原选定项"))
                : (is_en ? L"Restore all items" : ZhUiC(L"还原所有项目")));
        btn_recycle_restore_->SetTooltipText(
            recycle_has_selection_
                ? (is_en ? L"Restore the selected items to their original locations"
                         : ZhUiC(L"将选定项目还原到原始位置"))
                : (is_en ? L"Restore all items to their original locations"
                         : ZhUiC(L"将所有项目还原到原始位置")));
    }
}

void AddressBreadcrumbBar::UpdateEjectActionText() {
    if (!btn_eject_drive_) {
        return;
    }
    const bool is_en = (I18n::GetLanguage() == Language::EnUS);
    btn_eject_drive_->SetText(is_en ? L"Eject" : ZhUiC(L"弹出"));
    if (eject_drive_letter_ != 0) {
        btn_eject_drive_->SetTooltipText(
            is_en
                ? (std::wstring(L"Eject drive (") + eject_drive_letter_ + L":)")
                : (std::wstring(ZhUiC(L"弹出驱动器 (")) + eject_drive_letter_ + L":)"));
    } else {
        btn_eject_drive_->SetTooltipText(
            is_en ? L"Eject removable drive" : ZhUiC(L"弹出可移动驱动器"));
    }
}

void AddressBreadcrumbBar::RefreshLocalizedText() {
    last_applied_lang_ = I18n::GetLanguage();
    const bool is_en = (last_applied_lang_ == Language::EnUS);

    if (btn_back_) {
        btn_back_->SetTooltipText(is_en ? L"Back (Alt+Left)" : ZhUiC(L"后退 (Alt+←)"));
    }
    if (btn_forward_) {
        btn_forward_->SetTooltipText(is_en ? L"Forward (Alt+Right)" : ZhUiC(L"前进 (Alt+→)"));
    }
    if (btn_up_) {
        btn_up_->SetTooltipText(is_en ? L"Up one level (Alt+Up)" : ZhUiC(L"向上一级 (Alt+↑)"));
    }
    if (btn_refresh_) {
        btn_refresh_->SetTooltipText(is_en ? L"Refresh (F5)" : ZhUiC(L"刷新 (F5)"));
    }
    if (address_edit_box_) {
        address_edit_box_->SetPlaceholderText(
            is_en ? L"Enter path or command..." : ZhUiC(L"输入路径或终端命令..."));
    }
    if (btn_actions_) {
        btn_actions_->SetText(is_en ? L"Actions" : ZhUiC(L"操作"));
        btn_actions_->SetTooltipText(is_en ? L"Actions (Shift+F10)" : ZhUiC(L"操作菜单 (Shift+F10)"));
    }
    if (btn_preview_toggle_) {
        btn_preview_toggle_->SetTooltipText(
            is_en ? L"Toggle preview pane (Alt+P)" : ZhUiC(L"预览窗格开关 (Alt+P)"));
    }

    UpdateRecycleBinActionTexts();
    UpdateEjectActionText();

    if (!current_path_.empty()) {
        current_title_ = TabBarController::ResolvePathDisplayTitle(current_path_);
        segments_ = BuildBreadcrumbSegments(current_path_);
    }
    if (search_edit_box_) {
        std::wstring placeholder;
        if (current_title_.empty()) {
            placeholder = std::wstring(Tr(StringId::FileMgrSearchPlaceholder));
        } else if (I18n::GetLanguage() == Language::EnUS) {
            placeholder = std::wstring(L"Search in ") + current_title_;
        } else {
            placeholder = ZhUiStr(std::wstring(L"在 ") + current_title_ + L" 中搜索");
        }
        search_edit_box_->SetPlaceholderText(std::move(placeholder));
    }

    if (!GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void AddressBreadcrumbBar::SetRecycleBinActionsState(
    bool visible,
    bool has_items,
    bool has_selection) {
    const bool is_recycle_path =
        (current_path_ == shell_view::kVirtualPathRecycleBin ||
         current_path_ == shell_view::kClsidRecycleBin);
    if (visible && !is_recycle_path) {
        visible = false;
        has_items = false;
        has_selection = false;
    }

    const Language cur_lang = I18n::GetLanguage();
    const bool lang_changed = (last_applied_lang_ != cur_lang);
    const bool visibility_changed = (recycle_actions_visible_ != visible);
    const bool state_changed =
        visibility_changed ||
        lang_changed ||
        (recycle_has_items_ != has_items) ||
        (recycle_has_selection_ != has_selection);
    if (!state_changed) {
        return;
    }

    recycle_actions_visible_ = visible;
    recycle_has_items_ = has_items;
    recycle_has_selection_ = has_selection;
    if (visible && eject_drive_letter_ != 0) {
        eject_drive_letter_ = 0;
        if (btn_eject_drive_) {
            btn_eject_drive_->SetEnabled(false);
            btn_eject_drive_->SetVisible(false);
        }
    }
    last_applied_lang_ = cur_lang;

    UpdateRecycleBinActionTexts();
    if (btn_recycle_restore_) {
        btn_recycle_restore_->SetEnabled(visible && has_items);
        btn_recycle_restore_->SetVisible(visible);
    }
    if (btn_recycle_empty_) {
        btn_recycle_empty_->SetEnabled(visible && has_items);
        btn_recycle_empty_->SetVisible(visible);
    }

    if ((visibility_changed || visible || lang_changed) && !GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void AddressBreadcrumbBar::SetEjectDriveActionState(wchar_t drive_letter) {
    if (drive_letter != 0) {
        drive_letter = static_cast<wchar_t>(::towupper(drive_letter));
        if (drive_letter < L'A' || drive_letter > L'Z') {
            drive_letter = 0;
        }
    }
    const bool is_recycle_path =
        (current_path_ == shell_view::kVirtualPathRecycleBin ||
         current_path_ == shell_view::kClsidRecycleBin);
    if (drive_letter != 0 && (recycle_actions_visible_ || is_recycle_path)) {
        drive_letter = 0;
    }

    const Language cur_lang = I18n::GetLanguage();
    const bool lang_changed = (last_applied_lang_ != cur_lang);
    const bool was_visible = (eject_drive_letter_ != 0);
    const bool visible = (drive_letter != 0);
    const bool visibility_changed = (was_visible != visible);
    const bool state_changed =
        (eject_drive_letter_ != drive_letter) || lang_changed;
    if (!state_changed) {
        return;
    }

    eject_drive_letter_ = drive_letter;
    last_applied_lang_ = cur_lang;

    UpdateEjectActionText();
    if (btn_eject_drive_) {
        btn_eject_drive_->SetEnabled(visible);
        btn_eject_drive_->SetVisible(visible);
    }

    if ((visibility_changed || visible || lang_changed) && !GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

void AddressBreadcrumbBar::EnterAddressEditMode() {
    ++pending_chevron_request_id_;
    DismissSubfolderPopup();
    ResetAutocompleteState();
    hovered_segment_index_.reset();
    hovered_segment_chevron_ = false;
    hovered_overflow_capsule_ = false;
    if (address_edit_mode_) {
        address_edit_box_->RequestFocus();
        address_edit_box_->SelectAll();
        return;
    }

    address_edit_mode_ = true;
    std::wstring editable_text = os::FileSystemUtils::StripExtendedLengthPrefix(current_path_);
    if (editable_text == shell_view::kVirtualPathThisPc ||
        editable_text == shell_view::kClsidThisPc) {
        editable_text = std::wstring(Tr(StringId::FileMgrThisPc));
    } else if (editable_text == shell_view::kVirtualPathRecycleBin ||
               editable_text == shell_view::kClsidRecycleBin) {
        editable_text = std::wstring(Tr(StringId::FileMgrRecycleBin));
    }

    address_edit_box_->SetBounds(breadcrumb_box_rect_local_);
    autocomplete_suppressed_ = true;
    address_edit_box_->SetText(std::move(editable_text), false);
    autocomplete_suppressed_ = false;
    address_edit_box_->SetVisible(true);
    address_edit_box_->RequestFocus();
    address_edit_box_->SelectAll();
    Invalidate();
}

void AddressBreadcrumbBar::ExitAddressEditMode(bool commit_input, bool return_focus_to_content) {
    if (!address_edit_mode_) {
        return;
    }
    const bool had_edit_focus =
        (address_edit_box_ && address_edit_box_->IsFocused()) ||
        (autocomplete_overlay_ && autocomplete_overlay_->IsFocused());
    const std::wstring text_copy = address_edit_box_->GetText();
    ResetAutocompleteState();
    address_edit_mode_ = false;
    address_edit_box_->SetVisible(false);
    Invalidate();

    if (commit_input) {
        CommitAddressInput(text_copy);
    }
    if (return_focus_to_content && had_edit_focus && on_return_focus_to_content_) {
        on_return_focus_to_content_(true);
    }
}

void AddressBreadcrumbBar::FocusSearchBox() {
    if (search_edit_box_ && search_controls_enabled_ && search_edit_box_->IsVisible()) {
        search_edit_box_->RequestFocus(true);
        search_edit_box_->SelectAll();
    }
}

void AddressBreadcrumbBar::FocusBreadcrumbFromKeyboard() {
    if (address_edit_mode_) {
        ExitAddressEditMode(false, false);
    }
    focused_stop_.reset();
    EnsureValidFocusStop(true);
    RequestFocus(true);
    Invalidate();
}

void AddressBreadcrumbBar::SetSearchQueryText(std::wstring query, bool notify) {
    if (search_edit_box_) {
        search_edit_box_->SetText(std::move(query), notify);
    }
}

std::wstring AddressBreadcrumbBar::GetSearchQueryText() const {
    return search_edit_box_ ? search_edit_box_->GetText() : std::wstring{};
}

void AddressBreadcrumbBar::SetSearchControlsEnabled(bool enabled) {
    if (search_controls_enabled_ == enabled) {
        return;
    }
    search_controls_enabled_ = enabled;
    if (search_edit_box_) {
        search_edit_box_->SetEnabled(enabled);
        search_edit_box_->SetVisible(enabled);
    }
    if (!GetLocalBounds().IsEmpty()) {
        Arrange(GetBounds());
    }
    Invalidate();
}

// ============================================================================
// Breadcrumb Path Decomposition & Terminal Command Detection
// ============================================================================

std::vector<BreadcrumbSegment> AddressBreadcrumbBar::BuildBreadcrumbSegments(
    std::wstring_view path) {
    std::vector<BreadcrumbSegment> out;
    const std::wstring stripped = os::FileSystemUtils::StripExtendedLengthPrefix(path);

    BreadcrumbSegment root_seg{};
    root_seg.label = std::wstring(Tr(StringId::FileMgrThisPc));
    root_seg.target_path = shell_view::kVirtualPathThisPc;
    root_seg.has_chevron = true;

    if (stripped.empty() ||
        stripped == shell_view::kVirtualPathThisPc ||
        stripped == shell_view::kClsidThisPc) {
        out.push_back(std::move(root_seg));
        return out;
    }

    if (stripped == shell_view::kVirtualPathRecycleBin ||
        stripped == shell_view::kClsidRecycleBin) {
        BreadcrumbSegment rb_seg{};
        rb_seg.label = std::wstring(Tr(StringId::FileMgrRecycleBin));
        rb_seg.target_path = shell_view::kVirtualPathRecycleBin;
        rb_seg.has_chevron = false;
        out.push_back(std::move(rb_seg));
        return out;
    }

    if (stripped == shell_view::kVirtualPathDesktop) {
        BreadcrumbSegment desk_seg{};
        desk_seg.label = TrZhEn(L"桌面", L"Desktop");
        desk_seg.target_path = shell_view::kVirtualPathDesktop;
        desk_seg.has_chevron = true;
        out.push_back(std::move(desk_seg));
        return out;
    }

    // OS-standard Cloud Sync Root path (e.g. "C:\Users\Name\OneDrive\Documents" -> "OneDrive - Personal > Documents")
    if (const auto sync_root = shell_view::CloudSyncRootManager::MatchSyncRoot(stripped)) {
        BreadcrumbSegment cloud_seg{};
        cloud_seg.label = sync_root->display_name;
        cloud_seg.target_path = sync_root->root_path;
        cloud_seg.has_chevron = true;
        out.push_back(std::move(cloud_seg));

        size_t pos = sync_root->root_path.size();
        while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
            ++pos;
        }

        std::wstring accum = sync_root->root_path;
        while (pos < stripped.size()) {
            size_t next_sep = stripped.find_first_of(L"\\/", pos);
            if (next_sep == std::wstring::npos) {
                next_sep = stripped.size();
            }
            const std::wstring part = stripped.substr(pos, next_sep - pos);
            if (!part.empty()) {
                if (!accum.empty() && accum.back() != L'\\') {
                    accum.push_back(L'\\');
                }
                accum.append(part);

                BreadcrumbSegment folder_seg{};
                folder_seg.label = part;
                folder_seg.target_path = accum;
                folder_seg.has_chevron = true;
                out.push_back(std::move(folder_seg));
            }
            pos = next_sep + 1;
        }
        return out;
    }

    // Standard WPD (MTP / PTP) portable device path:
    // "wpd:\<token>\Internal Storage\DCIM" -> "This PC > vivo X200 Ultra > Internal Storage > DCIM"
    if (shell_view::PortableDeviceParsedPath wpd_parsed{};
        shell_view::PortableDeviceManager::TryParsePath(stripped, wpd_parsed)) {
        out.push_back(root_seg);

        const std::wstring dev_root =
            shell_view::PortableDeviceManager::BuildDeviceRootPath(wpd_parsed.device_token);
        BreadcrumbSegment dev_seg{};
        dev_seg.label = shell_view::PortableDeviceManager::GetLeafDisplayName(dev_root);
        dev_seg.target_path = dev_root;
        dev_seg.has_chevron = true;
        out.push_back(std::move(dev_seg));

        std::wstring accum = dev_root;
        for (const auto& part : wpd_parsed.segments) {
            if (!part.empty()) {
                accum.push_back(L'\\');
                accum.append(part);

                BreadcrumbSegment folder_seg{};
                folder_seg.label = part;
                folder_seg.target_path = accum;
                folder_seg.has_chevron = true;
                out.push_back(std::move(folder_seg));
            }
        }
        return out;
    }

    // Physical drive path (e.g. "C:\Users\Downloads")
    if (stripped.size() >= 2 && stripped[1] == L':') {
        out.push_back(root_seg);

        const wchar_t drive_letter = static_cast<wchar_t>(std::towupper(stripped[0]));
        std::wstring drive_root = {drive_letter, L':', L'\\'};

        BreadcrumbSegment drive_seg{};
        drive_seg.label = TabBarController::ResolvePathDisplayTitle(drive_root);
        drive_seg.target_path = drive_root;
        drive_seg.has_chevron = true;
        out.push_back(std::move(drive_seg));

        size_t pos = 2;
        while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
            ++pos;
        }

        std::wstring accum = drive_root;
        while (pos < stripped.size()) {
            size_t next_sep = stripped.find_first_of(L"\\/", pos);
            if (next_sep == std::wstring::npos) {
                next_sep = stripped.size();
            }
            const std::wstring part = stripped.substr(pos, next_sep - pos);
            if (!part.empty()) {
                if (!accum.empty() && accum.back() != L'\\') {
                    accum.push_back(L'\\');
                }
                accum.append(part);

                BreadcrumbSegment folder_seg{};
                folder_seg.label = part;
                folder_seg.target_path = accum;
                folder_seg.has_chevron = true;
                out.push_back(std::move(folder_seg));
            }
            pos = next_sep + 1;
        }
        return out;
    }

    if (shell_view::IsLinuxWslPath(stripped)) {
        BreadcrumbSegment linux_seg{};
        linux_seg.label = L"Linux";
        linux_seg.target_path = shell_view::kVirtualPathLinux;
        linux_seg.has_chevron = true;
        out.push_back(std::move(linux_seg));

        if (shell_view::IsLinuxWslRootPath(stripped)) {
            return out;
        }

        // Canonicalize to \\wsl.localhost prefix and split distro + subfolders
        const std::wstring canonical_wsl = shell_view::CanonicalizeLinuxWslPath(stripped);
        const size_t root_len = std::wstring_view(shell_view::kVirtualPathLinux).size();
        if (canonical_wsl.size() <= root_len + 1) {
            return out;
        }
        std::wstring accum(shell_view::kVirtualPathLinux);
        size_t pos = root_len + 1;
        while (pos < canonical_wsl.size()) {
            size_t next_sep = canonical_wsl.find(L'\\', pos);
            if (next_sep == std::wstring::npos) {
                next_sep = canonical_wsl.size();
            }
            const std::wstring part = canonical_wsl.substr(pos, next_sep - pos);
            if (!part.empty()) {
                accum.push_back(L'\\');
                accum.append(part);

                BreadcrumbSegment seg{};
                seg.label = part;
                seg.target_path = accum;
                seg.has_chevron = true;
                out.push_back(std::move(seg));
            }
            pos = next_sep + 1;
        }
        return out;
    }

    // UNC Share Path ("\\Server\Share\Folder")
    if (stripped.size() >= 2 && stripped[0] == L'\\' && stripped[1] == L'\\') {
        size_t pos = 2;
        std::wstring accum = L"\\";
        while (pos < stripped.size()) {
            size_t next_sep = stripped.find_first_of(L"\\/", pos);
            if (next_sep == std::wstring::npos) {
                next_sep = stripped.size();
            }
            const std::wstring part = stripped.substr(pos, next_sep - pos);
            if (!part.empty()) {
                accum.push_back(L'\\');
                accum.append(part);

                BreadcrumbSegment seg{};
                seg.label = part;
                seg.target_path = accum;
                seg.has_chevron = true;
                out.push_back(std::move(seg));
            }
            pos = next_sep + 1;
        }
        return out;
    }

    // Fallback single segment
    BreadcrumbSegment single{};
    single.label = TabBarController::ResolvePathDisplayTitle(stripped);
    single.target_path = stripped;
    single.has_chevron = false;
    out.push_back(std::move(single));
    return out;
}

bool AddressBreadcrumbBar::IsTerminalLaunchCommand(
    std::wstring_view trimmed_input,
    std::wstring* out_executable) {
    if (trimmed_input.empty() || ContainsControlChars(trimmed_input)) {
        return false;
    }
    // Strictly allowlist bare terminal executable tokens only (zero extra arguments/metacharacters).
    const std::wstring lower = ToLowerWide(trimmed_input);
    if (lower == L"cmd" || lower == L"cmd.exe") {
        if (out_executable) *out_executable = L"cmd.exe";
        return true;
    }
    if (lower == L"powershell" || lower == L"powershell.exe") {
        if (out_executable) *out_executable = L"powershell.exe";
        return true;
    }
    if (lower == L"pwsh" || lower == L"pwsh.exe") {
        if (out_executable) *out_executable = L"pwsh.exe";
        return true;
    }
    if (lower == L"wt" || lower == L"wt.exe") {
        if (out_executable) *out_executable = L"wt.exe";
        return true;
    }
    if (lower == L"wsl" || lower == L"wsl.exe" || lower == L"bash" || lower == L"bash.exe") {
        if (out_executable) *out_executable = L"wsl.exe";
        return true;
    }
    return false;
}

void AddressBreadcrumbBar::CommitAddressInput(
    const std::wstring& raw_input,
    bool open_in_new_tab) {
    ExitAddressEditMode(false);
    DismissSubfolderPopup();

    auto dispatch_nav = [&](std::wstring_view dest) {
        if (open_in_new_tab && on_navigate_new_tab_) {
            on_navigate_new_tab_(std::wstring(dest));
        } else if (on_navigate_) {
            on_navigate_(std::wstring(dest));
        }
    };

    std::wstring trimmed = TrimWideWhitespace(raw_input);
    if (trimmed.empty() || trimmed.size() > 32767 || ContainsControlChars(trimmed)) {
        return;
    }

    // 1. Check Strict Bare-Command Terminal Launch (cmd / powershell / pwsh / wt / wsl / bash)
    std::wstring term_exe;
    if (IsTerminalLaunchCommand(trimmed, &term_exe)) {
        std::wstring work_dir = ResolvePhysicalWorkingDirectoryForTerminal(current_path_);
        // Guard against embedded quotes or control chars in working directory
        if (work_dir.find(L'"') != std::wstring::npos || ContainsControlChars(work_dir)) {
            work_dir = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
        }

        os::LaunchRequest req{};
        req.target = term_exe;
        req.kind = os::LaunchTargetKind::Win32App;

        if (term_exe == L"wsl.exe") {
            const std::wstring user_profile = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
            std::wstring wsl_distro;
            std::wstring wsl_posix;
            const bool in_wsl_distro =
                shell_view::TryParseLinuxWslPath(current_path_, &wsl_distro, &wsl_posix);
            const bool safe_wsl =
                in_wsl_distro &&
                !ContainsControlChars(wsl_distro) &&
                !ContainsControlChars(wsl_posix);

            wchar_t wt_path[MAX_PATH]{};
            const DWORD wt_found =
                ::SearchPathW(nullptr, L"wt.exe", nullptr, MAX_PATH, wt_path, nullptr);
            const bool use_wt = (wt_found > 0 && wt_found < MAX_PATH);
            req.working_dir = user_profile;
            if (use_wt) {
                req.target = wt_path;
                if (safe_wsl) {
                    req.arguments = L"wsl.exe --distribution " +
                                    QuoteWin32CommandLineArg(wsl_distro, true) +
                                    L" --cd " +
                                    QuoteWin32CommandLineArg(wsl_posix, true);
                } else if (!shell_view::IsLinuxWslRootPath(current_path_) &&
                           !shell_view::IsUncHostRootPath(current_path_) &&
                           !shell_view::PortableDeviceManager::IsPortableDevicePath(current_path_) &&
                           !work_dir.empty() && !work_dir.starts_with(L"\\\\")) {
                    req.arguments = L"wsl.exe --cd \"" + EscapeForWindowsTerminalArg(work_dir) + L"\"";
                } else {
                    req.arguments = L"wsl.exe";
                }
            } else {
                if (safe_wsl) {
                    req.arguments = L"--distribution " +
                                    QuoteWin32CommandLineArg(wsl_distro, false) +
                                    L" --cd " +
                                    QuoteWin32CommandLineArg(wsl_posix, false);
                } else if (!shell_view::IsLinuxWslRootPath(current_path_) &&
                           !shell_view::IsUncHostRootPath(current_path_) &&
                           !shell_view::PortableDeviceManager::IsPortableDevicePath(current_path_) &&
                           !work_dir.empty() && !work_dir.starts_with(L"\\\\")) {
                    std::wstring cd_dir = work_dir;
                    if (cd_dir.ends_with(L'\\')) {
                        cd_dir.push_back(L'.');
                    }
                    req.arguments = L"--cd \"" + cd_dir + L"\"";
                }
            }
        } else if (term_exe == L"wt.exe") {
            // Escape ';' as '\;' (wt.exe splits subcommands on ';' even inside quotes) and
            // append '.' if work_dir ends with '\' so CommandLineToArgvW won't escape '\"'.
            req.working_dir = work_dir;
            req.arguments = L"-d \"" + EscapeForWindowsTerminalArg(work_dir) + L"\"";
        } else if (term_exe == L"cmd.exe" && work_dir.starts_with(L"\\\\")) {
            if (shell_view::IsLinuxWslPath(work_dir)) {
                // cmd.exe does not support UNC working directories; never mount a lingering Z:
                // drive via pushd for WSL paths (use 'wsl'/'wt'/'powershell' for WSL cwd).
                req.working_dir = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
            } else {
                // Non-WSL UNC share: mount via pushd unless '%' could trigger env expansion.
                std::wstring unc_dir = work_dir;
                while (unc_dir.size() > 2 && unc_dir.back() == L'\\') {
                    unc_dir.pop_back();
                }
                if (unc_dir.find(L'%') == std::wstring::npos) {
                    req.working_dir = os::ProcessLauncher::ExpandEnvStrings(L"%SystemRoot%\\System32");
                    req.arguments = L"/k pushd \"" + unc_dir + L"\"";
                } else {
                    req.working_dir = os::ProcessLauncher::ExpandEnvStrings(L"%USERPROFILE%");
                }
            }
        } else {
            req.working_dir = std::move(work_dir);
        }

        os::ProcessLauncher::LaunchAsync(std::move(req));
        return;
    }

    // Strip matching outer double quotes (e.g. paths copied via Ctrl+Shift+C and pasted here)
    if (trimmed.size() >= 2 && trimmed.front() == L'"' && trimmed.back() == L'"') {
        trimmed = TrimWideWhitespace(std::wstring_view(trimmed).substr(1, trimmed.size() - 2));
        if (trimmed.empty()) {
            return;
        }
    }

    // 2. Check Virtual Aliases & Known Shell Paths
    const std::wstring lower = ToLowerWide(trimmed);
    if (lower == L"此电脑" || lower == L"本機" || lower == L"此電腦" ||
        lower == L"this pc" || lower == L"shell:mycomputerfolder" ||
        lower == L"shell:thispcdesktopfolder" ||
        EqualsCaseInsensitiveAsciiW(trimmed, shell_view::kClsidThisPc)) {
        dispatch_nav(shell_view::kVirtualPathThisPc);
        return;
    }
    if (lower == L"回收站" || lower == L"資源回收筒" ||
        lower == L"recycle bin" || lower == L"shell:recyclebinfolder" ||
        EqualsCaseInsensitiveAsciiW(trimmed, shell_view::kClsidRecycleBin)) {
        dispatch_nav(shell_view::kVirtualPathRecycleBin);
        return;
    }
    if (lower == L"桌面" || lower == L"desktop" || lower == L"shell:desktop") {
        dispatch_nav(shell_view::kVirtualPathDesktop);
        return;
    }
    if (lower == L"网络" || lower == L"網路" || lower == L"network" ||
        lower == L"shell:networkplacesfolder" ||
        EqualsCaseInsensitiveAsciiW(trimmed, shell_view::kClsidNetwork)) {
        dispatch_nav(shell_view::kVirtualPathNetwork);
        return;
    }
    if (lower == L"linux") {
        dispatch_nav(shell_view::kVirtualPathLinux);
        return;
    }

    // 3. Expand Environment Variables (%appdata%, %temp%, %userprofile%, etc.)
    std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(trimmed);

    // Convert file:// URLs (e.g. file:///C:/Users/...) into local/UNC paths
    if (StartsWithCaseInsensitiveAsciiW(expanded, L"file:")) {
        wchar_t path_buf[4096]{};
        DWORD path_len = static_cast<DWORD>(std::size(path_buf));
        if (SUCCEEDED(::PathCreateFromUrlW(expanded.c_str(), path_buf, &path_len, 0)) &&
            path_len > 0) {
            expanded.assign(path_buf, path_len);
        }
    }

    if (expanded.size() == 2 && std::iswalpha(expanded[0]) && expanded[1] == L':') {
        expanded.push_back(L'\\');
    }

    // 4. Resolve general shell:* / ::{...} namespace aliases & external system hosts
    if (IsExternalShellAddressPath(expanded)) {
        os::ProcessLauncher::OpenUriAsync(expanded);
        return;
    }

    if (StartsWithCaseInsensitiveAsciiW(expanded, L"shell:") || expanded.starts_with(L"::{")) {
        if (EqualsCaseInsensitiveAsciiW(expanded, shell_view::kVirtualPathDesktop)) {
            dispatch_nav(shell_view::kVirtualPathDesktop);
            return;
        }
        if (EqualsCaseInsensitiveAsciiW(expanded, shell_view::kVirtualPathThisPc) ||
            EqualsCaseInsensitiveAsciiW(expanded, L"shell:ThisPCDesktopFolder") ||
            EqualsCaseInsensitiveAsciiW(expanded, shell_view::kClsidThisPc) ||
            EqualsCaseInsensitiveAsciiW(expanded, L"shell:::{20D04FE0-3AEA-1069-A2D8-08002B30309D}")) {
            dispatch_nav(shell_view::kVirtualPathThisPc);
            return;
        }
        if (EqualsCaseInsensitiveAsciiW(expanded, shell_view::kVirtualPathRecycleBin) ||
            EqualsCaseInsensitiveAsciiW(expanded, shell_view::kClsidRecycleBin) ||
            EqualsCaseInsensitiveAsciiW(expanded, L"shell:::{645FF040-5081-101B-9F08-00AA002F954E}")) {
            dispatch_nav(shell_view::kVirtualPathRecycleBin);
            return;
        }
        if (EqualsCaseInsensitiveAsciiW(expanded, shell_view::kVirtualPathNetwork) ||
            EqualsCaseInsensitiveAsciiW(expanded, shell_view::kClsidNetwork) ||
            EqualsCaseInsensitiveAsciiW(expanded, L"shell:::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}")) {
            dispatch_nav(shell_view::kVirtualPathNetwork);
            return;
        }
        if (shell_view::IsLinuxWslRootPath(expanded)) {
            dispatch_nav(shell_view::kVirtualPathLinux);
            return;
        }

        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(::SHParseDisplayName(expanded.c_str(), nullptr, &pidl, 0, nullptr)) &&
            pidl != nullptr) {
            PWSTR psz_parsing = nullptr;
            std::wstring parsing_name;
            if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &psz_parsing)) &&
                psz_parsing != nullptr) {
                parsing_name.assign(psz_parsing);
                ::CoTaskMemFree(psz_parsing);
            }

            if (EqualsCaseInsensitiveAsciiW(parsing_name, shell_view::kClsidThisPc)) {
                ::CoTaskMemFree(pidl);
                dispatch_nav(shell_view::kVirtualPathThisPc);
                return;
            }
            if (EqualsCaseInsensitiveAsciiW(parsing_name, shell_view::kClsidRecycleBin)) {
                ::CoTaskMemFree(pidl);
                dispatch_nav(shell_view::kVirtualPathRecycleBin);
                return;
            }
            if (EqualsCaseInsensitiveAsciiW(parsing_name, shell_view::kClsidNetwork)) {
                ::CoTaskMemFree(pidl);
                dispatch_nav(shell_view::kVirtualPathNetwork);
                return;
            }
            if (shell_view::IsLinuxWslRootPath(parsing_name)) {
                ::CoTaskMemFree(pidl);
                dispatch_nav(shell_view::kVirtualPathLinux);
                return;
            }
            if (IsExternalShellAddressPath(parsing_name)) {
                ::CoTaskMemFree(pidl);
                os::ProcessLauncher::OpenUriAsync(expanded);
                return;
            }

            PWSTR psz_fs_path = nullptr;
            std::wstring fs_path;
            if (SUCCEEDED(::SHGetNameFromIDList(pidl, SIGDN_FILESYSPATH, &psz_fs_path)) &&
                psz_fs_path != nullptr) {
                fs_path.assign(psz_fs_path);
                ::CoTaskMemFree(psz_fs_path);
            }
            ::CoTaskMemFree(pidl);

            if (!fs_path.empty()) {
                PWSTR desk_ptr = nullptr;
                if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Desktop, KF_FLAG_DEFAULT, nullptr, &desk_ptr)) &&
                    desk_ptr != nullptr) {
                    const std::wstring personal_desk(desk_ptr);
                    ::CoTaskMemFree(desk_ptr);
                    if (!personal_desk.empty() &&
                        HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(fs_path)) ==
                            HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(personal_desk))) {
                        dispatch_nav(shell_view::kVirtualPathDesktop);
                        return;
                    }
                }
                expanded = std::move(fs_path);
            }
        }
    }

    // 5. External URI schemes (https://, http://, ms-settings:, etc.)
    if (IsExternalAddressUri(expanded)) {
        os::ProcessLauncher::OpenUriAsync(expanded);
        return;
    }

    // 6. Normalize separators, resolve relative paths against current folder, and collapse '.'/'..'
    if (shell_view::PortableDeviceManager::IsPortableDevicePath(expanded)) {
        expanded = shell_view::PortableDeviceManager::CanonicalizePath(expanded);
    } else if (!expanded.starts_with(L"shell:") && !expanded.starts_with(L"::{")) {
        // Inside WSL, collapse repeated leading POSIX slashes (e.g. "//etc" -> "/etc")
        // unless the user explicitly typed a WSL UNC prefix ("//wsl.localhost/..." or "//wsl$/...").
        if (shell_view::IsLinuxWslPath(current_path_) &&
            expanded.size() >= 2 && expanded[0] == L'/' && expanded[1] == L'/' &&
            !shell_view::IsLinuxWslPath(expanded)) {
            size_t first_non_slash = 0;
            while (first_non_slash < expanded.size() && expanded[first_non_slash] == L'/') {
                ++first_non_slash;
            }
            expanded = L"/" + expanded.substr(first_non_slash);
        }
        for (wchar_t& ch : expanded) {
            if (ch == L'/') {
                ch = L'\\';
            }
        }
        const bool is_drive_abs =
            expanded.size() >= 3 && std::iswalpha(expanded[0]) &&
            expanded[1] == L':' && expanded[2] == L'\\';
        const bool is_drive_rel =
            expanded.size() >= 2 && std::iswalpha(expanded[0]) &&
            expanded[1] == L':' && (expanded.size() == 2 || expanded[2] != L'\\');
        const bool is_unc = expanded.starts_with(L"\\\\");

        if (!is_drive_abs && !is_unc) {
            const std::wstring base_dir = ResolveCurrentPhysicalBaseDir(current_path_);
            if (!base_dir.empty()) {
                if (is_drive_rel) {
                    if (expanded.size() == 2) {
                        expanded.push_back(L'\\');
                    } else if (base_dir.size() >= 3 &&
                               std::towupper(base_dir[0]) == std::towupper(expanded[0]) &&
                               base_dir[1] == L':') {
                        std::wstring joined = base_dir;
                        if (!joined.ends_with(L'\\')) {
                            joined.push_back(L'\\');
                        }
                        joined.append(expanded.substr(2));
                        expanded = std::move(joined);
                    }
                } else if (expanded.starts_with(L"\\")) {
                    std::wstring wsl_distro_root;
                    if (shell_view::TryParseLinuxWslPath(
                            base_dir, nullptr, nullptr, &wsl_distro_root)) {
                        // POSIX absolute path (e.g. "/etc", "/", or "/../etc") inside a WSL distro:
                        // clamp '..' at the distro root so "/../etc" never pops the distro name.
                        expanded = ResolveWslPosixAbsolutePath(wsl_distro_root, expanded);
                    } else if (shell_view::IsLinuxWslRootPath(base_dir)) {
                        expanded = (expanded.size() <= 1)
                            ? std::wstring(shell_view::kVirtualPathLinux)
                            : (std::wstring(shell_view::kVirtualPathLinux) + expanded);
                    } else if (shell_view::IsUncHostRootPath(base_dir)) {
                        const std::wstring unc_host_root =
                            shell_view::CanonicalizeUncHostRootPath(base_dir);
                        expanded = (expanded.size() <= 1)
                            ? unc_host_root
                            : (unc_host_root + expanded);
                    } else if (base_dir.size() >= 2 && std::iswalpha(base_dir[0]) && base_dir[1] == L':') {
                        expanded = base_dir.substr(0, 2) + expanded;
                    }
                } else {
                    std::wstring joined = base_dir;
                    if (!joined.ends_with(L'\\')) {
                        joined.push_back(L'\\');
                    }
                    joined.append(expanded);
                    expanded = std::move(joined);
                }
            }
        }

        if (shell_view::IsLinuxWslPath(expanded)) {
            expanded = CollapseAndCanonicalizeLinuxWslPath(expanded);
        } else {
            const bool is_rooted =
                (expanded.size() >= 3 && std::iswalpha(expanded[0]) &&
                 expanded[1] == L':' && expanded[2] == L'\\') ||
                (expanded.starts_with(L"\\\\") && !expanded.starts_with(L"\\\\?\\"));
            if (is_rooted && ContainsDotPathSegment(expanded)) {
                const DWORD full_len = ::GetFullPathNameW(expanded.c_str(), 0, nullptr, nullptr);
                if (full_len > 0 && full_len < 32768) {
                    std::wstring resolved(static_cast<size_t>(full_len), L'\0');
                    const DWORD copied =
                        ::GetFullPathNameW(expanded.c_str(), full_len, resolved.data(), nullptr);
                    if (copied > 0 && copied < full_len) {
                        resolved.resize(static_cast<size_t>(copied));
                        expanded = std::move(resolved);
                    }
                }
            }
        }
    }

    if (open_in_new_tab && on_navigate_new_tab_) {
        on_navigate_new_tab_(expanded);
    } else if (on_address_submitted_) {
        on_address_submitted_(expanded);
    } else if (on_navigate_) {
        on_navigate_(expanded);
    }
}

std::optional<std::wstring> AddressBreadcrumbBar::HitTestBreadcrumbDropTarget(
    PointF window_pos_dip) const {
    if (address_edit_mode_) {
        return std::nullopt;
    }
    const PointF local_pt = WindowToLocal(window_pos_dip);
    if (breadcrumb_box_rect_local_.IsEmpty() || !breadcrumb_box_rect_local_.Contains(local_pt)) {
        return std::nullopt;
    }

    for (size_t i = first_visible_segment_index_; i < segments_.size(); ++i) {
        const auto& seg = segments_[i];
        if (!seg.capsule_rect_local.IsEmpty() && seg.capsule_rect_local.Contains(local_pt)) {
            if (!seg.target_path.empty() &&
                seg.target_path != shell_view::kVirtualPathThisPc &&
                seg.target_path != shell_view::kClsidThisPc &&
                seg.target_path != shell_view::kVirtualPathRecycleBin &&
                !shell_view::IsLinuxWslRootPath(seg.target_path) &&
                !shell_view::IsUncHostRootPath(seg.target_path) &&
                !shell_view::PortableDeviceManager::IsPortableDevicePath(seg.target_path) &&
                !ZipArchiveReader::SplitZipVirtualPath(seg.target_path).has_value()) {
                return seg.target_path;
            }
        }
    }
    return std::nullopt;
}

// ============================================================================
// Layout & Rendering
// ============================================================================

void AddressBreadcrumbBar::Arrange(const RectF& final_rect_dip) {
    Widget::Arrange(final_rect_dip);

    const RectF local = GetLocalBounds();
    const float nav_y = (local.Height() - kNavButtonSizeDip) * 0.5f;
    const float box_y = (local.Height() - kInnerControlHeightDip) * 0.5f;

    float x = 10.0f;
    auto place_btn = [&](const std::shared_ptr<ui::ButtonControl>& btn) {
        if (btn) {
            btn->Arrange(RectF::FromXYWH(x, nav_y, kNavButtonSizeDip, kNavButtonSizeDip));
            x += kNavButtonSizeDip + 4.0f;
        }
    };

    place_btn(btn_back_);
    place_btn(btn_forward_);
    place_btn(btn_up_);
    place_btn(btn_refresh_);

    float right_cursor = local.Width() - 10.0f;
    if (show_inline_actions_) {
        const float right_preview_x = right_cursor - kNavButtonSizeDip;
        if (btn_preview_toggle_) {
            btn_preview_toggle_->Arrange(
                RectF::FromXYWH(right_preview_x, nav_y, kNavButtonSizeDip, kNavButtonSizeDip));
        }
        const float actions_w =
            (I18n::GetLanguage() == Language::EnUS) ? 78.0f : kActionsButtonWidthDip;
        const float actions_x = right_preview_x - 4.0f - actions_w;
        if (btn_actions_) {
            btn_actions_->Arrange(
                RectF::FromXYWH(actions_x, box_y, actions_w, kInnerControlHeightDip));
        }
        right_cursor = actions_x - 8.0f;
    }

    float bc_right_limit = right_cursor;
    if (search_controls_enabled_) {
        const float search_w = std::clamp(local.Width() * 0.25f, 176.0f, 300.0f);
        const float search_x = right_cursor - search_w;
        if (search_edit_box_) {
            search_edit_box_->Arrange(
                RectF::FromXYWH(search_x, box_y, search_w, kInnerControlHeightDip));
        }
        bc_right_limit = search_x - 8.0f;
    } else {
        if (search_edit_box_) {
            search_edit_box_->Arrange(RectF{});
        }
    }
    context_divider_x_ = 0.0f;
    BrushAndFontCache* brushes = (GetHost() != nullptr) ? GetHost()->GetBrushes() : nullptr;

    auto measure_action_btn_w = [&](const std::shared_ptr<ui::ButtonControl>& btn) -> float {
        const std::wstring& text = btn->GetText();
        float text_w = 0.0f;
        if (brushes != nullptr && !text.empty()) {
            auto layout = brushes->GetOrCreateTextLayout(
                text,
                btn->GetTextFormatRole(),
                600.0f,
                kInnerControlHeightDip,
                false);
            if (layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    text_w = std::ceil(tm.widthIncludingTrailingWhitespace);
                }
            }
        }
        if (text_w <= 1.0f && !text.empty()) {
            text_w = static_cast<float>(DirectoryEnumerator::ComputeVisualLengthWeight(text)) * 8.0f + 6.0f;
        }
        constexpr float kActionIconDip = 13.5f;
        return btn->GetPadding().Horizontal() + kActionIconDip + btn->GetIconTextGap() + text_w + 4.0f;
    };

    constexpr float kDividerLead = 2.0f;
    constexpr float kDividerTrail = 6.0f;
    constexpr float kBtnGap = 4.0f;
    constexpr float kAfterActionsGap = 8.0f;
    constexpr float kMinBreadcrumbForActions = 104.0f;
    const float avail_for_actions = bc_right_limit - (x + kMinBreadcrumbForActions);

    if (recycle_actions_visible_ && btn_recycle_empty_ && btn_recycle_restore_) {
        if (btn_eject_drive_) {
            btn_eject_drive_->SetVisible(false);
        }
        const float empty_full_w = measure_action_btn_w(btn_recycle_empty_);
        const float restore_full_w = measure_action_btn_w(btn_recycle_restore_);
        const float full_group_w =
            kDividerLead + kDividerTrail + empty_full_w + kBtnGap + restore_full_w + kAfterActionsGap;
        const float compact_group_w =
            kDividerLead + kDividerTrail + kNavButtonSizeDip * 2.0f + kBtnGap + kAfterActionsGap;

        if (avail_for_actions >= full_group_w) {
            context_divider_x_ = x + kDividerLead;
            float act_x = context_divider_x_ + kDividerTrail;
            btn_recycle_empty_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
            btn_recycle_restore_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
            btn_recycle_empty_->SetVisible(true);
            btn_recycle_restore_->SetVisible(true);

            btn_recycle_empty_->Arrange(
                RectF::FromXYWH(act_x, box_y, empty_full_w, kInnerControlHeightDip));
            act_x += empty_full_w + kBtnGap;
            btn_recycle_restore_->Arrange(
                RectF::FromXYWH(act_x, box_y, restore_full_w, kInnerControlHeightDip));
            x = act_x + restore_full_w + kAfterActionsGap;
        } else if (avail_for_actions >= compact_group_w) {
            context_divider_x_ = x + kDividerLead;
            float act_x = context_divider_x_ + kDividerTrail;
            btn_recycle_empty_->SetContentLayout(ui::ButtonContentLayout::IconOnly);
            btn_recycle_restore_->SetContentLayout(ui::ButtonContentLayout::IconOnly);
            btn_recycle_empty_->SetVisible(true);
            btn_recycle_restore_->SetVisible(true);

            btn_recycle_empty_->Arrange(
                RectF::FromXYWH(act_x, nav_y, kNavButtonSizeDip, kNavButtonSizeDip));
            act_x += kNavButtonSizeDip + kBtnGap;
            btn_recycle_restore_->Arrange(
                RectF::FromXYWH(act_x, nav_y, kNavButtonSizeDip, kNavButtonSizeDip));
            x = act_x + kNavButtonSizeDip + kAfterActionsGap;
        } else {
            btn_recycle_empty_->SetVisible(false);
            btn_recycle_restore_->SetVisible(false);
            x += 6.0f;
        }
    } else if (eject_drive_letter_ != 0 && btn_eject_drive_) {
        if (btn_recycle_empty_) {
            btn_recycle_empty_->SetVisible(false);
        }
        if (btn_recycle_restore_) {
            btn_recycle_restore_->SetVisible(false);
        }
        const float eject_full_w = measure_action_btn_w(btn_eject_drive_);
        const float full_group_w =
            kDividerLead + kDividerTrail + eject_full_w + kAfterActionsGap;
        const float compact_group_w =
            kDividerLead + kDividerTrail + kNavButtonSizeDip + kAfterActionsGap;

        if (avail_for_actions >= full_group_w) {
            context_divider_x_ = x + kDividerLead;
            const float act_x = context_divider_x_ + kDividerTrail;
            btn_eject_drive_->SetContentLayout(ui::ButtonContentLayout::IconAndTextHorizontal);
            btn_eject_drive_->SetVisible(true);
            btn_eject_drive_->Arrange(
                RectF::FromXYWH(act_x, box_y, eject_full_w, kInnerControlHeightDip));
            x = act_x + eject_full_w + kAfterActionsGap;
        } else if (avail_for_actions >= compact_group_w) {
            context_divider_x_ = x + kDividerLead;
            const float act_x = context_divider_x_ + kDividerTrail;
            btn_eject_drive_->SetContentLayout(ui::ButtonContentLayout::IconOnly);
            btn_eject_drive_->SetVisible(true);
            btn_eject_drive_->Arrange(
                RectF::FromXYWH(act_x, nav_y, kNavButtonSizeDip, kNavButtonSizeDip));
            x = act_x + kNavButtonSizeDip + kAfterActionsGap;
        } else {
            btn_eject_drive_->SetVisible(false);
            x += 6.0f;
        }
    } else {
        if (btn_recycle_empty_) {
            btn_recycle_empty_->SetVisible(false);
        }
        if (btn_recycle_restore_) {
            btn_recycle_restore_->SetVisible(false);
        }
        if (btn_eject_drive_) {
            btn_eject_drive_->SetVisible(false);
        }
        x += 6.0f;
    }

    const float bc_right = (std::max)(x + 88.0f, bc_right_limit);
    breadcrumb_box_rect_local_ = RectF::FromXYWH(x, box_y, bc_right - x, kInnerControlHeightDip);

    if (address_edit_box_) {
        address_edit_box_->Arrange(breadcrumb_box_rect_local_);
    }
    if (IsAutocompletePopupOpen()) {
        RepositionAutocompleteOverlay();
    }

    RebuildSegmentLayout(brushes);
}

void AddressBreadcrumbBar::RebuildSegmentLayout(BrushAndFontCache* brushes) {
    overflow_capsule_rect_local_ = {};
    overflow_separator_rect_local_ = {};
    first_visible_segment_index_ = 0;

    if (segments_.empty() || breadcrumb_box_rect_local_.IsEmpty()) {
        for (auto& seg : segments_) {
            seg.capsule_rect_local = {};
            seg.chevron_rect_local = {};
        }
        hovered_segment_index_.reset();
        hovered_segment_chevron_ = false;
        hovered_overflow_capsule_ = false;
        return;
    }

    constexpr float kLeftPad = 32.0f; // Leave space for leading 16 DIP folder/location icon
    constexpr float kChevronWidth = 18.0f;
    constexpr float kOverflowCapsuleWidth = 28.0f;
    constexpr float kMinSingleCapsuleWidth = 24.0f;

    const float start_x = breadcrumb_box_rect_local_.left + kLeftPad;
    const float top_y = breadcrumb_box_rect_local_.top + 3.0f;
    const float pill_h = (std::max)(0.0f, breadcrumb_box_rect_local_.Height() - 6.0f);
    const float max_right = breadcrumb_box_rect_local_.right - 22.0f;
    const float hard_right = breadcrumb_box_rect_local_.right - 6.0f;

    const size_t n = segments_.size();
    std::vector<float> cap_widths(n, 28.0f);
    for (size_t i = 0; i < n; ++i) {
        float text_w = 0.0f;
        if (brushes != nullptr) {
            auto layout = brushes->GetOrCreateTextLayout(
                segments_[i].label,
                TextFormatRole::Body,
                400.0f,
                (std::max)(1.0f, pill_h),
                false);
            if (layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    text_w = tm.widthIncludingTrailingWhitespace;
                }
            }
        }
        if (text_w <= 1.0f) {
            text_w = static_cast<float>(
                         DirectoryEnumerator::ComputeVisualLengthWeight(segments_[i].label)) *
                     7.2f;
        }
        cap_widths[i] = std::clamp(text_w + 16.0f, 28.0f, 210.0f);
    }

    auto compute_suffix_width = [&](size_t first_idx) noexcept -> float {
        float w = 0.0f;
        for (size_t i = first_idx; i < n; ++i) {
            w += cap_widths[i];
            if (i + 1 < n && segments_[i].has_chevron) {
                w += kChevronWidth;
            }
        }
        return w;
    };

    float cur_x = start_x;
    if (n > 1 && start_x + compute_suffix_width(0) > max_right) {
        const float full_prefix_end_x = start_x + kOverflowCapsuleWidth + kChevronWidth;
        size_t first_visible = n - 1;
        for (size_t k = n - 1; k >= 1; --k) {
            if (full_prefix_end_x + compute_suffix_width(k) <= max_right) {
                first_visible = k;
            } else {
                break;
            }
        }
        first_visible_segment_index_ = first_visible;

        for (size_t i = 0; i < first_visible; ++i) {
            segments_[i].capsule_rect_local = {};
            segments_[i].chevron_rect_local = {};
        }

        if (max_right - full_prefix_end_x >= kMinSingleCapsuleWidth) {
            overflow_capsule_rect_local_ =
                RectF::FromXYWH(cur_x, top_y, kOverflowCapsuleWidth, pill_h);
            cur_x += kOverflowCapsuleWidth;
            overflow_separator_rect_local_ =
                RectF::FromXYWH(cur_x, top_y, kChevronWidth, pill_h);
            cur_x += kChevronWidth;
        } else {
            const float compact_overflow_w = std::clamp(
                hard_right - cur_x - kMinSingleCapsuleWidth,
                18.0f,
                kOverflowCapsuleWidth);
            overflow_capsule_rect_local_ =
                RectF::FromXYWH(cur_x, top_y, compact_overflow_w, pill_h);
            cur_x += compact_overflow_w;
            overflow_separator_rect_local_ = {};
        }
    }

    for (size_t i = first_visible_segment_index_; i < n; ++i) {
        auto& seg = segments_[i];
        float cap_w = cap_widths[i];

        if (i == first_visible_segment_index_ && i + 1 == n) {
            if (cur_x + cap_w > max_right) {
                cap_w = (std::max)(kMinSingleCapsuleWidth, max_right - cur_x);
            }
            if (cur_x + cap_w > hard_right) {
                cap_w = (std::max)(0.0f, hard_right - cur_x);
            }
        }

        if (cap_w <= 0.0f) {
            seg.capsule_rect_local = {};
            seg.chevron_rect_local = {};
            continue;
        }

        seg.capsule_rect_local = RectF::FromXYWH(cur_x, top_y, cap_w, pill_h);
        cur_x += cap_w;

        if (seg.has_chevron && cur_x + kChevronWidth <= hard_right) {
            seg.chevron_rect_local = RectF::FromXYWH(cur_x, top_y, kChevronWidth, pill_h);
            cur_x += kChevronWidth;
        } else {
            seg.chevron_rect_local = {};
        }
    }

    if (overflow_capsule_rect_local_.IsEmpty()) {
        hovered_overflow_capsule_ = false;
    }
    if (hovered_segment_index_.has_value()) {
        const size_t hov_idx = *hovered_segment_index_;
        if (hov_idx < first_visible_segment_index_ ||
            hov_idx >= n ||
            segments_[hov_idx].capsule_rect_local.IsEmpty()) {
            hovered_segment_index_.reset();
            hovered_segment_chevron_ = false;
        } else if (hovered_segment_chevron_ &&
                   segments_[hov_idx].chevron_rect_local.IsEmpty()) {
            hovered_segment_index_.reset();
            hovered_segment_chevron_ = false;
        }
    }
}

void AddressBreadcrumbBar::OnPaint(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    const RectF local_bounds = GetLocalBounds();
    const ExplorerSurfacePalette surf_pal = ExplorerSurfacePalette::ResolveForContext(ctx);
    const bool is_dark_theme = surf_pal.is_dark_mode;
    const bool is_glass_mode = surf_pal.is_glass_mode;

    // Unified navigation deck surface matching the active tab in TabBarController above
    // and ExplorerCommandBar below, finished with a crisp 1px BorderSubtle bottom hairline.
    if (auto* elev_brush = ctx.brushes->GetOrCreateSolidBrush(surf_pal.toolbar_deck)) {
        ctx.dc->FillRectangle(
            D2D1::RectF(local_bounds.left, local_bounds.top, local_bounds.right, local_bounds.bottom),
            elev_brush);
    }
    if (auto* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
        ctx.dc->DrawLine(
            D2D1::Point2F(local_bounds.left, local_bounds.bottom - 0.5f),
            D2D1::Point2F(local_bounds.right, local_bounds.bottom - 0.5f),
            border_brush,
            1.0f);
        if (context_divider_x_ > 0.0f) {
            constexpr float kDividerH = 18.0f;
            const float div_top = (local_bounds.Height() - kDividerH) * 0.5f;
            ctx.dc->DrawLine(
                D2D1::Point2F(context_divider_x_, div_top),
                D2D1::Point2F(context_divider_x_, div_top + kDividerH),
                border_brush,
                1.0f);
        }
    }

    if (address_edit_mode_) {
        return;
    }

    RebuildSegmentLayout(ctx.brushes);

    // Draw sleek 34 DIP-tall rounded (6 DIP) Breadcrumb Address Box (translucent glass well + 1px BorderSubtle stroke)
    const D2D1_ROUNDED_RECT box_rr = D2D1::RoundedRect(
        D2D1::RectF(
            breadcrumb_box_rect_local_.left,
            breadcrumb_box_rect_local_.top,
            breadcrumb_box_rect_local_.right,
            breadcrumb_box_rect_local_.bottom),
        6.0f,
        6.0f);

    ColorRgba box_fill = surf_pal.address_well;
    if (breadcrumb_box_hovered_) {
        if (is_glass_mode) {
            box_fill = surf_pal.address_well_hover;
        } else {
            const ColorRgba hov = ctx.brushes->GetBrushColor(ThemeBrushRole::HoverOverlay);
            box_fill = ColorRgba{
                LerpFloat(box_fill.r, hov.r, std::clamp(hov.a * 0.5f, 0.0f, 0.08f)),
                LerpFloat(box_fill.g, hov.g, std::clamp(hov.a * 0.5f, 0.0f, 0.08f)),
                LerpFloat(box_fill.b, hov.b, std::clamp(hov.a * 0.5f, 0.0f, 0.08f)),
                box_fill.a,
            };
        }
    }
    if (auto* bg_brush = ctx.brushes->GetOrCreateSolidBrush(box_fill)) {
        ctx.dc->FillRoundedRectangle(box_rr, bg_brush);
    }
    if (auto* border_brush = ctx.brushes->GetBrush(ThemeBrushRole::BorderSubtle)) {
        const RectF stroke_rc = breadcrumb_box_rect_local_.Deflate(ThicknessF{0.5f, 0.5f, 0.5f, 0.5f});
        const D2D1_ROUNDED_RECT stroke_rr = D2D1::RoundedRect(
            D2D1::RectF(stroke_rc.left, stroke_rc.top, stroke_rc.right, stroke_rc.bottom),
            5.5f,
            5.5f);
        ctx.dc->DrawRoundedRectangle(stroke_rr, border_brush, 1.0f);
    }

    // Draw crisp leading 16 DIP path icon inside breadcrumb box
    const RectF lead_icon_rc = RectF::FromXYWH(
        breadcrumb_box_rect_local_.left + 8.0f,
        breadcrumb_box_rect_local_.top,
        20.0f,
        breadcrumb_box_rect_local_.Height());
    const FluentIconGlyph lead_glyph = TabBarController::ResolvePathIconGlyph(current_path_);
    if (!TabBarController::TryDrawSystemPathIcon(
            ctx, icon_pipeline_, this, current_path_, lead_icon_rc, 15.0f, ctx.accumulated_opacity)) {
        ID2D1Brush* lead_icon_brush = ctx.brushes->GetBrush(ThemeBrushRole::AccentTextFill);
        if (lead_glyph == FluentIconGlyph::Folder || lead_glyph == FluentIconGlyph::FolderOpen) {
            lead_icon_brush = ctx.brushes->GetOrCreateSolidBrush(
                is_dark_theme ? ColorRgba::FromHex("#F5BA45") : ColorRgba::FromHex("#D9961A"));
        }
        if (lead_icon_brush != nullptr) {
            ctx.brushes->DrawIconGlyph(ctx.dc, lead_glyph, lead_icon_rc, lead_icon_brush, 15.0f);
        }
    }

    // Draw leading '...' overflow capsule and '>' separator when ancestor segments are elided
    if (!overflow_capsule_rect_local_.IsEmpty()) {
        if (hovered_overflow_capsule_) {
            if (auto* hov_brush = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            overflow_capsule_rect_local_.left,
                            overflow_capsule_rect_local_.top,
                            overflow_capsule_rect_local_.right,
                            overflow_capsule_rect_local_.bottom),
                        5.0f,
                        5.0f),
                    hov_brush);
            }
        }
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            FluentIconGlyph::More,
            overflow_capsule_rect_local_,
            hovered_overflow_capsule_ ? ThemeBrushRole::TextPrimary : ThemeBrushRole::TextSecondary,
            13.5f);
    }
    if (!overflow_separator_rect_local_.IsEmpty()) {
        ctx.brushes->DrawIconGlyph(
            ctx.dc,
            FluentIconGlyph::ChevronRight,
            overflow_separator_rect_local_,
            ThemeBrushRole::TextSecondary,
            9.5f);
    }

    // Draw each visible breadcrumb capsule and '>' chevron
    for (size_t i = first_visible_segment_index_; i < segments_.size(); ++i) {
        const auto& seg = segments_[i];
        if (seg.capsule_rect_local.IsEmpty()) {
            continue;
        }

        const bool is_seg_hov = (hovered_segment_index_.has_value() && *hovered_segment_index_ == i);
        if (is_seg_hov && !hovered_segment_chevron_) {
            if (auto* hov_brush = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                ctx.dc->FillRoundedRectangle(
                    D2D1::RoundedRect(
                        D2D1::RectF(
                            seg.capsule_rect_local.left,
                            seg.capsule_rect_local.top,
                            seg.capsule_rect_local.right,
                            seg.capsule_rect_local.bottom),
                        5.0f,
                        5.0f),
                    hov_brush);
            }
        }

        const bool is_last = (i + 1 == segments_.size());
        auto layout = ctx.brushes->GetOrCreateTextLayout(
            seg.label,
            TextFormatRole::Body,
            (std::max)(8.0f, seg.capsule_rect_local.Width() - 14.0f),
            seg.capsule_rect_local.Height(),
            true);
        if (layout) {
            if (auto* txt_brush = ctx.brushes->GetBrush(
                    (is_last || (is_seg_hov && !hovered_segment_chevron_))
                        ? ThemeBrushRole::TextPrimary
                        : ThemeBrushRole::TextSecondary)) {
                ctx.dc->DrawTextLayout(
                    D2D1::Point2F(seg.capsule_rect_local.left + 8.0f, seg.capsule_rect_local.top),
                    layout.Get(),
                    txt_brush,
                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
        }

        if (!seg.chevron_rect_local.IsEmpty()) {
            if (is_seg_hov && hovered_segment_chevron_) {
                if (auto* hov_brush = ctx.brushes->GetBrush(ThemeBrushRole::HoverOverlay)) {
                    ctx.dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(
                                seg.chevron_rect_local.left,
                                seg.chevron_rect_local.top,
                                seg.chevron_rect_local.right,
                                seg.chevron_rect_local.bottom),
                            5.0f,
                            5.0f),
                        hov_brush);
                }
            }
            ctx.brushes->DrawIconGlyph(
                ctx.dc,
                FluentIconGlyph::ChevronRight,
                seg.chevron_rect_local,
                (is_seg_hov && hovered_segment_chevron_)
                    ? ThemeBrushRole::TextPrimary
                    : ThemeBrushRole::TextSecondary,
                9.5f);
        }
    }
}

void AddressBreadcrumbBar::OnPaintOverlay(const ui::PaintContext& ctx) {
    if (!ctx.IsValid()) {
        return;
    }
    if (!ctx.clip_rect_dip.IsEmpty() &&
        !GetWindowBounds().Inflate(2.0f, 2.0f).Intersects(ctx.clip_rect_dip)) {
        return;
    }

    auto draw_win11_focus_bottom_bar = [&](const RectF& box_rc) {
        if (box_rc.Width() <= 12.0f) {
            return;
        }
        if (auto* accent = ctx.brushes->GetBrush(ThemeBrushRole::Accent)) {
            const D2D1_ROUNDED_RECT focus_pill = D2D1::RoundedRect(
                D2D1::RectF(
                    box_rc.left + 3.0f,
                    box_rc.bottom - 2.0f,
                    box_rc.right - 3.0f,
                    box_rc.bottom),
                1.0f,
                1.0f);
            ctx.dc->FillRoundedRectangle(focus_pill, accent);
        }
    };

    if (address_edit_mode_ && address_edit_box_ && address_edit_box_->IsVisible()) {
        draw_win11_focus_bottom_bar(breadcrumb_box_rect_local_);
    }
    if (search_edit_box_ && search_edit_box_->IsVisible() && search_edit_box_->IsFocused()) {
        draw_win11_focus_bottom_bar(search_edit_box_->GetBounds());
    }

    // Draw crisp keyboard-only focus ring around the active address bar control/segment
    // (strictly gated on IsFocusFromKeyboard so mouse clicks never show a focus box).
    if (!address_edit_mode_ && IsFocused() &&
        GetHost() != nullptr && GetHost()->IsFocusFromKeyboard()) {
        EnsureValidFocusStop(true);
        if (focused_stop_.has_value() && !focused_stop_->rect_local.IsEmpty()) {
            const RectF r = focused_stop_->rect_local;
            ColorRgba focus_col = ctx.brushes->GetBrushColor(ThemeBrushRole::BorderFocus);
            focus_col.a *= (0.90f * ctx.accumulated_opacity);
            if (auto* focus_brush = ctx.brushes->GetOrCreateSolidBrush(focus_col)) {
                const float rad = (focused_stop_->kind == FocusStopKind::SegmentCapsule ||
                                   focused_stop_->kind == FocusStopKind::OverflowCapsule)
                    ? 4.75f
                    : 5.25f;
                const D2D1_ROUNDED_RECT focus_rr = D2D1::RoundedRect(
                    D2D1::RectF(r.left + 0.75f, r.top + 0.75f, r.right - 0.75f, r.bottom - 0.75f),
                    rad,
                    rad);
                ctx.dc->DrawRoundedRectangle(focus_rr, focus_brush, 1.5f);
            }
        }
    }
}

void AddressBreadcrumbBar::OnMouseMove(ui::MouseEvent& event) {
    if (address_edit_mode_) {
        return;
    }

    const PointF pt = event.local_pos_dip;
    std::optional<size_t> new_hov_idx;
    bool new_hov_chev = false;
    bool new_hov_overflow = false;
    const bool new_box_hov =
        !breadcrumb_box_rect_local_.IsEmpty() && breadcrumb_box_rect_local_.Contains(pt);

    if (new_box_hov) {
        if (!overflow_capsule_rect_local_.IsEmpty() &&
            overflow_capsule_rect_local_.Contains(pt)) {
            new_hov_overflow = true;
        } else {
            for (size_t i = first_visible_segment_index_; i < segments_.size(); ++i) {
                if (!segments_[i].capsule_rect_local.IsEmpty() &&
                    segments_[i].capsule_rect_local.Contains(pt)) {
                    new_hov_idx = i;
                    new_hov_chev = false;
                    break;
                }
                if (!segments_[i].chevron_rect_local.IsEmpty() &&
                    segments_[i].chevron_rect_local.Contains(pt)) {
                    new_hov_idx = i;
                    new_hov_chev = true;
                    break;
                }
            }
        }

        const bool over_non_edit_zone =
            new_hov_overflow ||
            new_hov_idx.has_value() ||
            (!overflow_separator_rect_local_.IsEmpty() &&
             overflow_separator_rect_local_.Contains(pt));
        SetCursor(over_non_edit_zone ? ui::CursorType::Arrow : ui::CursorType::IBeam);
    } else {
        SetCursor(ui::CursorType::Arrow);
    }

    if (new_hov_idx != hovered_segment_index_ ||
        new_hov_chev != hovered_segment_chevron_ ||
        new_hov_overflow != hovered_overflow_capsule_ ||
        new_box_hov != breadcrumb_box_hovered_) {
        hovered_segment_index_ = new_hov_idx;
        hovered_segment_chevron_ = new_hov_chev;
        hovered_overflow_capsule_ = new_hov_overflow;
        breadcrumb_box_hovered_ = new_box_hov;
        Invalidate();
    }
}

void AddressBreadcrumbBar::OnMouseLeave(ui::MouseEvent& event) {
    (void)event;
    if (hovered_segment_index_.has_value() ||
        hovered_overflow_capsule_ ||
        breadcrumb_box_hovered_) {
        hovered_segment_index_.reset();
        hovered_segment_chevron_ = false;
        hovered_overflow_capsule_ = false;
        breadcrumb_box_hovered_ = false;
        Invalidate();
    }
    SetCursor(ui::CursorType::Arrow);
}

void AddressBreadcrumbBar::OnMouseDown(ui::MouseEvent& event) {
    if (address_edit_mode_ ||
        (event.button != ui::MouseButton::Left && event.button != ui::MouseButton::Middle)) {
        return;
    }

    const PointF pt = event.local_pos_dip;
    if (breadcrumb_box_rect_local_.IsEmpty() || !breadcrumb_box_rect_local_.Contains(pt)) {
        return;
    }

    if (!overflow_capsule_rect_local_.IsEmpty() && overflow_capsule_rect_local_.Contains(pt)) {
        if (event.button == ui::MouseButton::Left) {
            OpenOverflowPopup();
        }
        event.handled = true;
        return;
    }

    if (!overflow_separator_rect_local_.IsEmpty() && overflow_separator_rect_local_.Contains(pt)) {
        event.handled = true;
        return;
    }

    const bool open_in_new_tab =
        (event.button == ui::MouseButton::Middle) ||
        ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);

    for (size_t i = first_visible_segment_index_; i < segments_.size(); ++i) {
        if (!segments_[i].capsule_rect_local.IsEmpty() &&
            segments_[i].capsule_rect_local.Contains(pt)) {
            if (!segments_[i].target_path.empty()) {
                if (open_in_new_tab && on_navigate_new_tab_) {
                    on_navigate_new_tab_(segments_[i].target_path);
                } else if (on_navigate_) {
                    on_navigate_(segments_[i].target_path);
                }
            }
            event.handled = true;
            return;
        }
        if (event.button == ui::MouseButton::Left &&
            !segments_[i].chevron_rect_local.IsEmpty() &&
            segments_[i].chevron_rect_local.Contains(pt)) {
            RequestChevronSubfolderPopup(i);
            event.handled = true;
            return;
        }
    }

    if (event.button == ui::MouseButton::Left) {
        // Clicked blank space inside the breadcrumb box -> switch to text edit mode
        EnterAddressEditMode();
        event.handled = true;
    }
}

void AddressBreadcrumbBar::OnMouseUp(ui::MouseEvent& event) {
    (void)event;
}

std::vector<AddressBreadcrumbBar::FocusStop> AddressBreadcrumbBar::CollectFocusStops() const {
    std::vector<FocusStop> out;
    auto push_btn = [&](const std::shared_ptr<ui::ButtonControl>& btn) {
        if (btn && btn->IsVisible() && btn->IsEffectivelyEnabled() && !btn->GetBounds().IsEmpty()) {
            FocusStop st{};
            st.kind = FocusStopKind::Button;
            st.button = btn.get();
            st.rect_local = btn->GetBounds();
            out.push_back(st);
        }
    };

    push_btn(btn_back_);
    push_btn(btn_forward_);
    push_btn(btn_up_);
    push_btn(btn_refresh_);

    if (!overflow_capsule_rect_local_.IsEmpty()) {
        FocusStop st{};
        st.kind = FocusStopKind::OverflowCapsule;
        st.rect_local = overflow_capsule_rect_local_;
        out.push_back(st);
    }

    bool added_any_segment = false;
    for (size_t i = first_visible_segment_index_; i < segments_.size(); ++i) {
        if (!segments_[i].capsule_rect_local.IsEmpty()) {
            FocusStop st{};
            st.kind = FocusStopKind::SegmentCapsule;
            st.segment_index = i;
            st.rect_local = segments_[i].capsule_rect_local;
            out.push_back(st);
            added_any_segment = true;
        }
    }
    if (!added_any_segment && !breadcrumb_box_rect_local_.IsEmpty()) {
        FocusStop st{};
        st.kind = FocusStopKind::AddressWell;
        st.rect_local = breadcrumb_box_rect_local_;
        out.push_back(st);
    }

    push_btn(btn_recycle_restore_);
    push_btn(btn_recycle_empty_);
    push_btn(btn_eject_drive_);
    push_btn(btn_actions_);
    push_btn(btn_preview_toggle_);

    return out;
}

void AddressBreadcrumbBar::EnsureValidFocusStop(bool prefer_breadcrumb) {
    const auto stops = CollectFocusStops();
    if (stops.empty()) {
        focused_stop_.reset();
        return;
    }
    if (focused_stop_.has_value()) {
        for (const auto& st : stops) {
            if (st.SameTarget(*focused_stop_)) {
                focused_stop_ = st; // refresh rect_local
                return;
            }
        }
    }
    if (prefer_breadcrumb) {
        for (size_t i = stops.size(); i > 0; --i) {
            if (stops[i - 1].kind == FocusStopKind::SegmentCapsule ||
                stops[i - 1].kind == FocusStopKind::AddressWell) {
                focused_stop_ = stops[i - 1];
                return;
            }
        }
    }
    focused_stop_ = stops.front();
}

void AddressBreadcrumbBar::OnFocusGained() {
    EnsureValidFocusStop(true);
    Invalidate();
}

void AddressBreadcrumbBar::OnFocusLost() {
    ++pending_chevron_request_id_;
    Invalidate();
}

void AddressBreadcrumbBar::OnKeyDown(ui::KeyEvent& event) {
    // Handle bubbled keys from search_edit_box_ (e.g. Down jumps straight to content results)
    if (search_edit_box_ && search_edit_box_->IsFocused()) {
        if (event.virtual_key == VK_DOWN && on_return_focus_to_content_) {
            on_return_focus_to_content_(true);
            event.handled = true;
        }
        return;
    }
    if (address_edit_mode_) {
        (void)HandleAddressEditAutocompleteKeyDown(event);
        return;
    }

    if (event.virtual_key == VK_ESCAPE) {
        if (on_return_focus_to_content_) {
            on_return_focus_to_content_(true);
            event.handled = true;
        }
        return;
    }

    const auto stops = CollectFocusStops();
    if (stops.empty()) {
        return;
    }
    EnsureValidFocusStop(true);

    auto find_index = [&]() -> size_t {
        if (focused_stop_.has_value()) {
            for (size_t i = 0; i < stops.size(); ++i) {
                if (stops[i].SameTarget(*focused_stop_)) {
                    return i;
                }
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
            ? ((cur + 1) % stops.size())
            : ((cur + stops.size() - 1) % stops.size());
        focused_stop_ = stops[next];
        Invalidate();
        event.handled = true;
        return;
    }

    if (event.virtual_key == VK_HOME || event.virtual_key == VK_END) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        focused_stop_ = (event.virtual_key == VK_HOME) ? stops.front() : stops.back();
        Invalidate();
        event.handled = true;
        return;
    }

    if (!focused_stop_.has_value()) {
        return;
    }
    const FocusStop cur_stop = *focused_stop_;

    if (event.virtual_key == VK_DOWN) {
        if (cur_stop.kind == FocusStopKind::OverflowCapsule) {
            OpenOverflowPopup(true);
            event.handled = true;
        } else if (cur_stop.kind == FocusStopKind::SegmentCapsule &&
                   cur_stop.segment_index < segments_.size() &&
                   segments_[cur_stop.segment_index].has_chevron &&
                   !segments_[cur_stop.segment_index].chevron_rect_local.IsEmpty()) {
            RequestChevronSubfolderPopup(cur_stop.segment_index, true);
            event.handled = true;
        }
        return;
    }

    if (event.virtual_key == VK_RETURN || event.virtual_key == VK_SPACE) {
        if (auto* h = GetHost()) {
            h->SetFocusFromKeyboard(true);
        }
        if (cur_stop.kind == FocusStopKind::Button && cur_stop.button != nullptr) {
            cur_stop.button->TriggerClickFromKeyboard(event.modifiers);
            event.handled = true;
            return;
        }
        if (cur_stop.kind == FocusStopKind::OverflowCapsule) {
            OpenOverflowPopup(true);
            event.handled = true;
            return;
        }
        if (cur_stop.kind == FocusStopKind::AddressWell) {
            EnterAddressEditMode();
            event.handled = true;
            return;
        }
        if (cur_stop.kind == FocusStopKind::SegmentCapsule && cur_stop.segment_index < segments_.size()) {
            const auto& seg = segments_[cur_stop.segment_index];
            if (event.virtual_key == VK_SPACE && seg.has_chevron && !seg.chevron_rect_local.IsEmpty()) {
                RequestChevronSubfolderPopup(cur_stop.segment_index, true);
                event.handled = true;
                return;
            }
            if (cur_stop.segment_index + 1 == segments_.size()) {
                EnterAddressEditMode();
            } else {
                const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
                if (ctrl && on_navigate_new_tab_) {
                    on_navigate_new_tab_(seg.target_path);
                } else if (on_navigate_) {
                    on_navigate_(seg.target_path);
                }
                if (on_return_focus_to_content_) {
                    on_return_focus_to_content_(true);
                }
            }
            event.handled = true;
            return;
        }
    }
}

void AddressBreadcrumbBar::OpenOverflowPopup(bool from_keyboard) {
    ++pending_chevron_request_id_;
    if (first_visible_segment_index_ == 0 ||
        segments_.empty() ||
        overflow_capsule_rect_local_.IsEmpty()) {
        DismissSubfolderPopup();
        return;
    }

    const size_t omitted_count = (std::min)(first_visible_segment_index_, segments_.size());
    std::vector<std::pair<std::wstring, std::wstring>> omitted_items;
    omitted_items.reserve(omitted_count);
    for (size_t i = 0; i < omitted_count; ++i) {
        if (!segments_[i].target_path.empty()) {
            omitted_items.emplace_back(segments_[i].label, segments_[i].target_path);
        }
    }
    if (omitted_items.empty()) {
        DismissSubfolderPopup();
        return;
    }

    if (overlay_container_ == nullptr && GetParent() != nullptr) {
        BindPopupOverlayContainer(GetParent());
    }
    if (!subfolder_overlay_ || overlay_container_ == nullptr) {
        return;
    }

    const RectF window_bounds = GetWindowBounds();
    const PointF anchor_win{
        window_bounds.left + overflow_capsule_rect_local_.left,
        window_bounds.bottom + 2.0f,
    };
    subfolder_overlay_->OpenAtAnchor(anchor_win, std::move(omitted_items), from_keyboard);
}

void AddressBreadcrumbBar::RequestChevronSubfolderPopup(size_t segment_index, bool from_keyboard) {
    if (segment_index < first_visible_segment_index_ ||
        segment_index >= segments_.size() ||
        segments_[segment_index].chevron_rect_local.IsEmpty() ||
        enumerator_ == nullptr) {
        return;
    }
    const std::wstring parent_path = segments_[segment_index].target_path;
    const uint64_t req_id = ++pending_chevron_request_id_;
    const auto alive = alive_token_;

    enumerator_->EnumerateSubfoldersAsync(
        parent_path,
        [this, alive, req_id, segment_index, from_keyboard](
            const std::wstring&,
            std::vector<std::pair<std::wstring, std::wstring>> subfolders) {
            if (!alive || !alive->load(std::memory_order_acquire)) {
                return;
            }
            if (req_id != pending_chevron_request_id_) {
                return;
            }
            ShowSubfolderPopupOverlay(segment_index, std::move(subfolders), from_keyboard);
        });
}

void AddressBreadcrumbBar::ShowSubfolderPopupOverlay(
    size_t segment_index,
    std::vector<std::pair<std::wstring, std::wstring>> subfolders,
    bool from_keyboard) {
    if (address_edit_mode_ || !IsEffectivelyVisible() || (from_keyboard && !IsFocused())) {
        return;
    }
    if (segment_index < first_visible_segment_index_ ||
        segment_index >= segments_.size() ||
        segments_[segment_index].chevron_rect_local.IsEmpty() ||
        subfolders.empty()) {
        DismissSubfolderPopup();
        return;
    }

    if (overlay_container_ == nullptr && GetParent() != nullptr) {
        BindPopupOverlayContainer(GetParent());
    }
    if (!subfolder_overlay_ || overlay_container_ == nullptr) {
        return;
    }

    const RectF chev_rc = segments_[segment_index].chevron_rect_local;
    const PointF anchor_win = LocalToWindow(PointF{chev_rc.left, chev_rc.bottom + 4.0f});
    subfolder_overlay_->OpenAtAnchor(anchor_win, std::move(subfolders), from_keyboard);
}

// ============================================================================
// Address Bar Path Autocomplete (Session-Cached Async Folder Matching)
// ============================================================================

void AddressBreadcrumbBar::ResetAutocompleteState() noexcept {
    ++autocomplete_request_id_;
    autocomplete_in_flight_parent_hash_ = 0;
    autocomplete_selected_index_.reset();
    autocomplete_items_.clear();
    autocomplete_original_text_.clear();
    autocomplete_parent_cache_.clear();
    if (autocomplete_overlay_) {
        autocomplete_overlay_->Dismiss();
    }
    if (address_edit_box_) {
        address_edit_box_->SetPredictionSuffix(L"");
    }
}

void AddressBreadcrumbBar::ShowAutocompleteOverlay() {
    if (!address_edit_mode_ || !IsEffectivelyVisible() || autocomplete_items_.empty()) {
        if (autocomplete_overlay_) {
            autocomplete_overlay_->Dismiss();
        }
        return;
    }
    if (overlay_container_ == nullptr && GetParent() != nullptr) {
        BindPopupOverlayContainer(GetParent());
    }
    if (!autocomplete_overlay_ || overlay_container_ == nullptr) {
        return;
    }

    const PointF tl_win = LocalToWindow(PointF{
        breadcrumb_box_rect_local_.left,
        breadcrumb_box_rect_local_.top});
    const RectF anchor_win = RectF::FromXYWH(
        tl_win.x,
        tl_win.y,
        breadcrumb_box_rect_local_.Width(),
        breadcrumb_box_rect_local_.Height());
    autocomplete_overlay_->OpenForAnchor(
        anchor_win,
        autocomplete_items_,
        autocomplete_selected_index_);
}

void AddressBreadcrumbBar::RepositionAutocompleteOverlay() {
    if (!autocomplete_overlay_ || !autocomplete_overlay_->IsVisible() ||
        breadcrumb_box_rect_local_.IsEmpty()) {
        return;
    }
    const PointF tl_win = LocalToWindow(PointF{
        breadcrumb_box_rect_local_.left,
        breadcrumb_box_rect_local_.top});
    const RectF anchor_win = RectF::FromXYWH(
        tl_win.x,
        tl_win.y,
        breadcrumb_box_rect_local_.Width(),
        breadcrumb_box_rect_local_.Height());
    autocomplete_overlay_->Reposition(anchor_win);
}

void AddressBreadcrumbBar::ApplyAutocompleteResults(
    const std::wstring& typed_text,
    std::vector<AutocompleteSuggestion> items,
    bool allow_inline_prediction,
    bool open_dropdown) {
    if (!address_edit_mode_ || !address_edit_box_) {
        return;
    }
    autocomplete_items_ = std::move(items);
    autocomplete_selected_index_.reset();

    if (allow_inline_prediction &&
        !autocomplete_items_.empty() &&
        !address_edit_box_->HasSelection() &&
        address_edit_box_->GetCaretIndex() == typed_text.size() &&
        address_edit_box_->GetImeCompositionText().empty() &&
        autocomplete_items_[0].display_text.size() > typed_text.size() &&
        StartsWithOrdinalIgnoreCaseW(autocomplete_items_[0].display_text, typed_text)) {
        address_edit_box_->SetPredictionSuffix(
            autocomplete_items_[0].display_text.substr(typed_text.size()));
    } else {
        address_edit_box_->SetPredictionSuffix(L"");
    }

    if (open_dropdown && !autocomplete_items_.empty()) {
        ShowAutocompleteOverlay();
    } else if (autocomplete_overlay_) {
        autocomplete_overlay_->Dismiss();
    }
}

void AddressBreadcrumbBar::ApplyAutocompleteSelectionIndex(std::optional<size_t> next_index) {
    if (!address_edit_mode_ || !address_edit_box_) {
        return;
    }
    if (next_index.has_value() && *next_index >= autocomplete_items_.size()) {
        next_index.reset();
    }
    autocomplete_selected_index_ = next_index;
    if (autocomplete_overlay_ && autocomplete_overlay_->IsVisible()) {
        autocomplete_overlay_->SetSelectedIndex(autocomplete_selected_index_);
    }

    autocomplete_suppressed_ = true;
    if (autocomplete_selected_index_.has_value()) {
        address_edit_box_->SetText(
            autocomplete_items_[*autocomplete_selected_index_].display_text,
            false);
        address_edit_box_->SetPredictionSuffix(L"");
    } else {
        address_edit_box_->SetText(autocomplete_original_text_, false);
        if (!autocomplete_items_.empty() &&
            !autocomplete_original_text_.empty() &&
            autocomplete_items_[0].display_text.size() > autocomplete_original_text_.size() &&
            StartsWithOrdinalIgnoreCaseW(
                autocomplete_items_[0].display_text,
                autocomplete_original_text_)) {
            address_edit_box_->SetPredictionSuffix(
                autocomplete_items_[0].display_text.substr(autocomplete_original_text_.size()));
        } else {
            address_edit_box_->SetPredictionSuffix(L"");
        }
    }
    autocomplete_suppressed_ = false;
    if (!address_edit_box_->IsFocused()) {
        address_edit_box_->RequestFocus();
    }
}

void AddressBreadcrumbBar::UpdateAddressAutocomplete(
    const std::wstring& raw_text,
    bool open_dropdown) {
    if (!address_edit_mode_ || !address_edit_box_) {
        return;
    }

    auto clear_and_hide = [this]() {
        ++autocomplete_request_id_;
        autocomplete_in_flight_parent_hash_ = 0;
        autocomplete_items_.clear();
        autocomplete_selected_index_.reset();
        if (address_edit_box_) {
            address_edit_box_->SetPredictionSuffix(L"");
        }
        if (autocomplete_overlay_) {
            autocomplete_overlay_->Dismiss();
        }
    };

    if (raw_text.empty() ||
        raw_text.size() > 1024 ||
        ContainsControlChars(raw_text) ||
        !address_edit_box_->GetImeCompositionText().empty() ||
        raw_text.find_first_of(L"\"*?<>|") != std::wstring::npos) {
        clear_and_hide();
        return;
    }

    const std::wstring trimmed = TrimWideWhitespace(raw_text);
    if (trimmed.empty() || IsExternalAddressUri(trimmed)) {
        clear_and_hide();
        return;
    }

    const size_t last_sep = raw_text.find_last_of(L"\\/");
    if (last_sep == std::wstring::npos && IsTerminalLaunchCommand(trimmed)) {
        clear_and_hide();
        return;
    }

    // 1. Environment variable name prefix or exact match (e.g. "%app", "%user", "%USERPROFILE%")
    if (last_sep == std::wstring::npos && raw_text.starts_with(L"%")) {
        ++autocomplete_request_id_;
        autocomplete_in_flight_parent_hash_ = 0;
        std::vector<AutocompleteSuggestion> results;
        for (std::wstring_view var_name : kAutocompleteEnvVars) {
            if (!StartsWithOrdinalIgnoreCaseW(var_name, raw_text)) {
                continue;
            }
            const std::wstring expanded = os::ProcessLauncher::ExpandEnvStrings(var_name);
            if (expanded.empty() || expanded.starts_with(L"%")) {
                continue;
            }
            AutocompleteSuggestion s{};
            s.display_text = std::wstring(var_name);
            s.target_path = expanded;
            s.match_start = 0;
            s.match_length = raw_text.size();
            s.is_directory = true;
            results.push_back(std::move(s));
        }
        ApplyAutocompleteResults(raw_text, std::move(results), true, open_dropdown);
        return;
    }

    // 2. Built-in shell: aliases (e.g. "shell:desk", "shell:start")
    if (last_sep == std::wstring::npos && StartsWithCaseInsensitiveAsciiW(raw_text, L"shell:")) {
        ++autocomplete_request_id_;
        autocomplete_in_flight_parent_hash_ = 0;
        std::vector<AutocompleteSuggestion> results;
        for (std::wstring_view alias : kAutocompleteShellAliases) {
            if (!StartsWithOrdinalIgnoreCaseW(alias, raw_text)) {
                continue;
            }
            AutocompleteSuggestion s{};
            s.display_text = std::wstring(alias);
            s.target_path = std::wstring(alias);
            s.match_start = 0;
            s.match_length = raw_text.size();
            s.is_directory = false;
            results.push_back(std::move(s));
        }
        ApplyAutocompleteResults(raw_text, std::move(results), true, open_dropdown);
        return;
    }

    // 3. No separator: current-directory subfolders (zero I/O) + local drive roots
    if (last_sep == std::wstring::npos) {
        ++autocomplete_request_id_;
        autocomplete_in_flight_parent_hash_ = 0;
        std::vector<AutocompleteSuggestion> results;

        const bool is_drive_only_prefix =
            (raw_text.size() == 2 && std::iswalpha(raw_text[0]) && raw_text[1] == L':');
        const bool is_single_letter =
            (raw_text.size() == 1 && std::iswalpha(raw_text[0]));

        if (!is_drive_only_prefix && enumerator_ != nullptr) {
            if (const auto snap = enumerator_->GetCurrentSnapshot();
                snap && snap->status == EnumerationStatus::Ok && !snap->is_search_result) {
                std::vector<std::pair<std::wstring, std::wstring>> matches;
                for (const auto& entry : snap->entries) {
                    if (!entry.is_directory || entry.raw_name.empty()) {
                        continue;
                    }
                    if (!StartsWithOrdinalIgnoreCaseW(entry.raw_name, raw_text)) {
                        continue;
                    }
                    matches.emplace_back(std::wstring(entry.raw_name), std::wstring(entry.full_path));
                }
                std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
                    return ::StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
                });
                for (auto& m : matches) {
                    if (results.size() >= kMaxAutocompleteResults) {
                        break;
                    }
                    AutocompleteSuggestion s{};
                    s.display_text = std::move(m.first);
                    s.target_path = std::move(m.second);
                    s.match_start = 0;
                    s.match_length = raw_text.size();
                    s.is_directory = true;
                    results.push_back(std::move(s));
                }
            }
        }

        if (is_drive_only_prefix || is_single_letter) {
            const wchar_t upper_letter = static_cast<wchar_t>(std::towupper(raw_text[0]));
            if (upper_letter >= L'A' && upper_letter <= L'Z') {
                const DWORD mask = ::GetLogicalDrives();
                if ((mask & (1u << (upper_letter - L'A'))) != 0) {
                    const wchar_t root_str[4] = {upper_letter, L':', L'\\', L'\0'};
                    const UINT dtype = ::GetDriveTypeW(root_str);
                    if (dtype != DRIVE_UNKNOWN && dtype != DRIVE_NO_ROOT_DIR) {
                        AutocompleteSuggestion s{};
                        s.display_text = std::wstring(root_str);
                        s.target_path = std::wstring(root_str);
                        s.match_start = 0;
                        s.match_length = raw_text.size();
                        s.is_directory = true;
                        results.push_back(std::move(s));
                    }
                }
            }
        }

        ApplyAutocompleteResults(raw_text, std::move(results), true, open_dropdown);
        return;
    }

    // 4. Parent directory + leaf prefix completion (local drives, expanded env vars, WSL, relative)
    const std::wstring raw_parent = raw_text.substr(0, last_sep + 1);
    const std::wstring leaf_prefix = raw_text.substr(last_sep + 1);
    if (leaf_prefix == L"." || leaf_prefix == L".." ||
        leaf_prefix.find(L':') != std::wstring::npos) {
        clear_and_hide();
        return;
    }

    // Helper to filter a list of (name, full_path) subfolders against raw_parent + leaf_prefix
    auto filter_and_apply = [&](const std::vector<std::pair<std::wstring, std::wstring>>& folders) {
        std::vector<AutocompleteSuggestion> results;
        results.reserve((std::min)(folders.size(), kMaxAutocompleteResults));
        for (const auto& [name, full_path] : folders) {
            if (!StartsWithOrdinalIgnoreCaseW(name, leaf_prefix)) {
                continue;
            }
            AutocompleteSuggestion s{};
            s.display_text = raw_parent + name;
            s.target_path = full_path;
            s.match_start = raw_parent.size();
            s.match_length = leaf_prefix.size();
            s.is_directory = true;
            results.push_back(std::move(s));
            if (results.size() >= kMaxAutocompleteResults) {
                break;
            }
        }
        ApplyAutocompleteResults(
            raw_text,
            std::move(results),
            !leaf_prefix.empty(),
            open_dropdown);
    };

    // Fast pure-memory WSL root distro completion ("\\wsl.localhost\" or "\\wsl$\")
    std::wstring parent_slash_norm = raw_parent;
    for (wchar_t& ch : parent_slash_norm) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    if (shell_view::IsLinuxWslRootPath(parent_slash_norm)) {
        ++autocomplete_request_id_;
        autocomplete_in_flight_parent_hash_ = 0;
        std::vector<std::pair<std::wstring, std::wstring>> distros;
        for (const auto& d : DirectoryEnumerator::GetCachedWslDistros()) {
            distros.emplace_back(d.name, d.root_path);
        }
        std::sort(distros.begin(), distros.end(), [](const auto& a, const auto& b) {
            return ::StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
        });
        filter_and_apply(distros);
        return;
    }

    // Resolve physical parent directory safely
    std::wstring expanded_parent = os::ProcessLauncher::ExpandEnvStrings(raw_parent);
    if (expanded_parent.empty() || expanded_parent.find(L'%') != std::wstring::npos) {
        clear_and_hide();
        return;
    }
    for (wchar_t& ch : expanded_parent) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }

    const bool is_drive_abs =
        expanded_parent.size() >= 3 && std::iswalpha(expanded_parent[0]) &&
        expanded_parent[1] == L':' && expanded_parent[2] == L'\\';
    const bool is_unc = expanded_parent.starts_with(L"\\\\");
    if (!is_drive_abs && !is_unc) {
        const std::wstring base_dir = ResolveCurrentPhysicalBaseDir(current_path_);
        if (base_dir.empty()) {
            clear_and_hide();
            return;
        }
        if (expanded_parent.starts_with(L"\\")) {
            std::wstring wsl_distro_root;
            if (shell_view::TryParseLinuxWslPath(base_dir, nullptr, nullptr, &wsl_distro_root)) {
                expanded_parent = ResolveWslPosixAbsolutePath(wsl_distro_root, expanded_parent);
            } else if (base_dir.size() >= 2 && std::iswalpha(base_dir[0]) && base_dir[1] == L':') {
                expanded_parent = base_dir.substr(0, 2) + expanded_parent;
            } else {
                clear_and_hide();
                return;
            }
        } else {
            std::wstring joined = base_dir;
            if (!joined.ends_with(L'\\')) {
                joined.push_back(L'\\');
            }
            joined.append(expanded_parent);
            expanded_parent = std::move(joined);
        }
    }

    if (shell_view::IsLinuxWslPath(expanded_parent)) {
        expanded_parent = CollapseAndCanonicalizeLinuxWslPath(expanded_parent);
    } else if (ContainsDotPathSegment(expanded_parent)) {
        const DWORD full_len = ::GetFullPathNameW(expanded_parent.c_str(), 0, nullptr, nullptr);
        if (full_len > 0 && full_len < 32768) {
            std::wstring resolved(static_cast<size_t>(full_len), L'\0');
            const DWORD copied = ::GetFullPathNameW(
                expanded_parent.c_str(), full_len, resolved.data(), nullptr);
            if (copied > 0 && copied < full_len) {
                resolved.resize(static_cast<size_t>(copied));
                expanded_parent = std::move(resolved);
            }
        }
    }

    const std::wstring norm_parent = DirectoryEnumerator::NormalizeDirectoryPath(expanded_parent);
    if (!IsAutocompleteParentPathSafe(norm_parent)) {
        clear_and_hide();
        return;
    }

    const uint64_t parent_hash = HashNormalizedPathFnv1a64(norm_parent);
    const uint64_t now_ms = ::GetTickCount64();

    // 4a. Session parent LRU cache lookup (0 disk I/O)
    for (auto it = autocomplete_parent_cache_.begin(); it != autocomplete_parent_cache_.end(); ++it) {
        if (it->normalized_path_hash == parent_hash &&
            (now_ms - it->populated_tick_ms) <= kAutocompleteParentCacheTtlMs) {
            ++autocomplete_request_id_;
            autocomplete_in_flight_parent_hash_ = 0;
            if (it != autocomplete_parent_cache_.begin()) {
                std::rotate(autocomplete_parent_cache_.begin(), it, it + 1);
            }
            filter_and_apply(autocomplete_parent_cache_.front().subfolders);
            return;
        }
    }

    // 4b. Fast zero-I/O hit if norm_parent matches the currently active DirectorySnapshot
    if (enumerator_ != nullptr) {
        if (const auto snap = enumerator_->GetCurrentSnapshot();
            snap && snap->status == EnumerationStatus::Ok && !snap->is_search_result &&
            HashNormalizedPathFnv1a64(DirectoryEnumerator::NormalizeDirectoryPath(snap->folder_path)) ==
                parent_hash) {
            std::vector<std::pair<std::wstring, std::wstring>> folders;
            for (const auto& entry : snap->entries) {
                if (entry.is_directory && !entry.raw_name.empty()) {
                    folders.emplace_back(std::wstring(entry.raw_name), std::wstring(entry.full_path));
                }
            }
            std::sort(folders.begin(), folders.end(), [](const auto& a, const auto& b) {
                return ::StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0;
            });
            AutocompleteParentCacheEntry cache_entry{};
            cache_entry.normalized_path_hash = parent_hash;
            cache_entry.normalized_parent_path = norm_parent;
            cache_entry.subfolders = std::move(folders);
            cache_entry.populated_tick_ms = now_ms;
            autocomplete_parent_cache_.insert(
                autocomplete_parent_cache_.begin(), std::move(cache_entry));
            if (autocomplete_parent_cache_.size() > kMaxAutocompleteParentCacheEntries) {
                autocomplete_parent_cache_.pop_back();
            }
            ++autocomplete_request_id_;
            autocomplete_in_flight_parent_hash_ = 0;
            filter_and_apply(autocomplete_parent_cache_.front().subfolders);
            return;
        }
    }

    // 4c. Cache miss -> Asynchronous MTA subfolder enumeration (deduplicated per parent)
    if (enumerator_ == nullptr) {
        clear_and_hide();
        return;
    }

    // Hide stale suggestions from any previous parent directory while scanning the new one
    autocomplete_items_.clear();
    autocomplete_selected_index_.reset();
    address_edit_box_->SetPredictionSuffix(L"");
    if (autocomplete_overlay_) {
        autocomplete_overlay_->Dismiss();
    }

    if (autocomplete_in_flight_parent_hash_ == parent_hash) {
        return;
    }

    const uint64_t req_id = ++autocomplete_request_id_;
    autocomplete_in_flight_parent_hash_ = parent_hash;
    const auto alive = alive_token_;

    enumerator_->EnumerateSubfoldersAsync(
        norm_parent,
        [this, alive, req_id, parent_hash, norm_parent, open_dropdown](
            const std::wstring&,
            std::vector<std::pair<std::wstring, std::wstring>> subfolders) {
            if (!alive || !alive->load(std::memory_order_acquire) || !address_edit_mode_) {
                return;
            }
            if (req_id != autocomplete_request_id_) {
                return;
            }
            autocomplete_in_flight_parent_hash_ = 0;

            // Insert or refresh parent entry in session LRU cache (even if empty, to avoid rescanning)
            std::erase_if(
                autocomplete_parent_cache_,
                [parent_hash](const AutocompleteParentCacheEntry& e) {
                    return e.normalized_path_hash == parent_hash;
                });
            AutocompleteParentCacheEntry entry{};
            entry.normalized_path_hash = parent_hash;
            entry.normalized_parent_path = norm_parent;
            entry.subfolders = std::move(subfolders);
            entry.populated_tick_ms = ::GetTickCount64();
            autocomplete_parent_cache_.insert(autocomplete_parent_cache_.begin(), std::move(entry));
            if (autocomplete_parent_cache_.size() > kMaxAutocompleteParentCacheEntries) {
                autocomplete_parent_cache_.pop_back();
            }

            if (address_edit_box_ &&
                address_edit_box_->GetImeCompositionText().empty() &&
                !autocomplete_selected_index_.has_value()) {
                UpdateAddressAutocomplete(address_edit_box_->GetText(), open_dropdown);
            }
        },
        kAutocompleteEnumTimeoutMs,
        kAutocompleteEnumMaxSubfolders);
}

bool AddressBreadcrumbBar::HandleAddressEditAutocompleteKeyDown(ui::KeyEvent& event) {
    if (!address_edit_mode_ || !address_edit_box_) {
        return false;
    }
    const bool ctrl = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Ctrl);
    const bool alt = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Alt);
    const bool shift = ui::HasKeyModifier(event.modifiers, ui::KeyModifiers::Shift);
    if (ctrl || alt) {
        return false;
    }

    switch (event.virtual_key) {
        case VK_DOWN:
        case VK_UP: {
            if (!IsAutocompletePopupOpen()) {
                if (event.virtual_key == VK_DOWN) {
                    autocomplete_original_text_ = address_edit_box_->GetText();
                    autocomplete_selected_index_.reset();
                    UpdateAddressAutocomplete(autocomplete_original_text_, true);
                    if (!autocomplete_items_.empty()) {
                        ApplyAutocompleteSelectionIndex(0);
                    }
                    event.handled = true;
                    return true;
                }
                return false;
            }
            if (autocomplete_items_.empty()) {
                return false;
            }
            const size_t count = autocomplete_items_.size();
            std::optional<size_t> next_idx;
            if (event.virtual_key == VK_DOWN) {
                if (!autocomplete_selected_index_.has_value()) {
                    next_idx = 0;
                } else if (*autocomplete_selected_index_ + 1 < count) {
                    next_idx = *autocomplete_selected_index_ + 1;
                } else {
                    next_idx = std::nullopt; // Wrap back to user's original typed text
                }
            } else {
                if (!autocomplete_selected_index_.has_value()) {
                    next_idx = count - 1;
                } else if (*autocomplete_selected_index_ > 0) {
                    next_idx = *autocomplete_selected_index_ - 1;
                } else {
                    next_idx = std::nullopt; // Wrap back to user's original typed text
                }
            }
            ApplyAutocompleteSelectionIndex(next_idx);
            event.handled = true;
            return true;
        }

        case VK_TAB: {
            if (IsAutocompletePopupOpen() && !autocomplete_items_.empty()) {
                const std::wstring cur_text = address_edit_box_->GetText();
                const AutocompleteSuggestion* exact_cand =
                    (autocomplete_items_.size() == 1) ? &autocomplete_items_[0] : nullptr;

                if (!shift &&
                    exact_cand != nullptr &&
                    exact_cand->is_directory &&
                    !exact_cand->display_text.empty() &&
                    !exact_cand->display_text.ends_with(L'\\') &&
                    !exact_cand->display_text.ends_with(L'/') &&
                    EqualsOrdinalIgnoreCaseW(cur_text, exact_cand->display_text)) {
                    // Already matched this folder: step inside by appending '\' and expanding children
                    std::wstring next_dir = exact_cand->display_text;
                    next_dir.push_back(L'\\');
                    address_edit_box_->SetText(std::move(next_dir), true);
                    if (!address_edit_box_->IsFocused()) {
                        address_edit_box_->RequestFocus();
                    }
                    event.handled = true;
                    return true;
                }

                const size_t count = autocomplete_items_.size();
                size_t next_idx = 0;
                if (autocomplete_selected_index_.has_value()) {
                    next_idx = shift
                        ? ((*autocomplete_selected_index_ + count - 1) % count)
                        : ((*autocomplete_selected_index_ + 1) % count);
                } else {
                    next_idx = shift ? (count - 1) : 0;
                }
                ApplyAutocompleteSelectionIndex(next_idx);
                event.handled = true;
                return true;
            }

            if (!shift &&
                !address_edit_box_->HasSelection() &&
                address_edit_box_->GetCaretIndex() == address_edit_box_->GetText().size() &&
                !address_edit_box_->GetPredictionSuffix().empty()) {
                const std::wstring suffix = address_edit_box_->GetPredictionSuffix();
                address_edit_box_->SetPredictionSuffix(L"");
                address_edit_box_->ReplaceSelection(suffix, true);
                event.handled = true;
                return true;
            }

            autocomplete_original_text_ = address_edit_box_->GetText();
            autocomplete_selected_index_.reset();
            UpdateAddressAutocomplete(autocomplete_original_text_, true);
            if (!autocomplete_items_.empty()) {
                ApplyAutocompleteSelectionIndex(0);
            }
            event.handled = true;
            return true;
        }

        case VK_RETURN: {
            if (autocomplete_overlay_ && autocomplete_overlay_->IsFocused()) {
                CommitAddressInput(address_edit_box_->GetText());
                event.handled = true;
                return true;
            }
            return false;
        }

        case VK_ESCAPE: {
            if (IsAutocompletePopupOpen()) {
                DismissAutocompletePopup(true);
                event.handled = true;
                return true;
            }
            return false;
        }

        default:
            return false;
    }
}

} // namespace liteshell::modules::file_manager
